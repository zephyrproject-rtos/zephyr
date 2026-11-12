/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * LE Audio playback pump.
 *
 * Takes received LC3 SDUs off the Bluetooth RX context and hands them to a
 * worker thread that decodes them (lc3_decode.c) and writes the resulting PCM
 * to a transport-agnostic sink (pcm_sink.h, backed by pcm_sink_i2s.c or
 * pcm_sink_none.c). Keeping the decode and output stages behind those two
 * interfaces lets either be reused independently, e.g. a USB sink in place of
 * I2S.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <audio_playback.h>
#include <lc3_decode.h>
#include <pcm_sink.h>

LOG_MODULE_REGISTER(sample_bt_audio_playback, CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_LOG_LEVEL);

/* Depth of the BAP RX -> decode worker SDU handoff queue. */
#define SDU_QUEUE_DEPTH ((uint32_t)CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_PCM_QUEUE_DEPTH)

/* Compressed-SDU handoff between stream_recv() (BAP RX context) and the decode/sink
 * worker. Decoding LC3 is CPU-heavy, so it is deferred off the BT RX context: recv()
 * only takes a reference on the SDU and enqueues it, and the worker decodes it. See the
 * BAP Broadcast Sink sample (samples/bluetooth/audio/bap_broadcast_sink) for the same
 * offload pattern.
 */
struct sdu_item {
	void *fifo_reserved; /* first word reserved for the k_fifo */
	struct net_buf *buf;
	bool do_plc; /* decode as packet-loss concealment (invalid or wrong-size SDU) */
};

static K_FIFO_DEFINE(sdu_fifo);
K_MEM_SLAB_DEFINE_STATIC_TYPE(sdu_slab, struct sdu_item, SDU_QUEUE_DEPTH);

/* The worker decodes each LC3 frame block into an
 * int16_t[SAMPLE_BT_AUDIO_PCM_SINK_MAX_SAMPLES * SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN]
 * buffer and writes it to the sink, so the worst-case decoded block must match the
 * sink block size. The runtime pcm_block_bytes bound in bringup only rejects remote
 * configs whose derived block would exceed this worst-case maximum.
 */
BUILD_ASSERT(sizeof(int16_t[SAMPLE_BT_AUDIO_PCM_SINK_MAX_SAMPLES *
			    SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN]) ==
		     SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES,
	     "PCM block size must match the worst-case decoded block");

/* Shared state: active_cfg, samples_per_frame and pcm_block_bytes are mutated only by
 * bringup_work_handler and only while running == 0. Consumers (stream_recv, the worker)
 * atomic_get(&running) before reading any of the cfg fields; the atomic_set release on
 * the producer publishes cfg to the consumers via matching acquire on the reader.
 */
static struct sample_bt_audio_pcm_cfg active_cfg;
static uint32_t samples_per_frame; /* per-channel samples per LC3 frame */
static uint32_t pcm_block_bytes;   /* per-SDU decoded PCM size */
static atomic_t running;

/* The worker is preemptible. The lowest preemptible priority is reserved for the idle
 * thread, so K_PRIO_PREEMPT() accepts application values only up to
 * CONFIG_NUM_PREEMPT_PRIORITIES - 1; reject the reserved endpoint at build time.
 */
BUILD_ASSERT(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_PRIORITY < CONFIG_NUM_PREEMPT_PRIORITIES,
	     "WORKER_PRIORITY must be a valid preemptible application priority");

/* Deferred bring-up and teardown: sample_bt_audio_playback_start() and
 * sample_bt_audio_playback_stop() both run in the BAP RX workqueue context, reached
 * synchronously from ASCS control-point handling. Bring-up does codec control-bus
 * transactions and mem_slab reinit; teardown waits for a blocked I2S write and a DMA
 * drain. Doing either inline stalls the Bluetooth RX workqueue and delays all host
 * processing. Both are therefore deferred onto the system workqueue, where they run
 * serialised (one queue, FIFO) so a bring-up and a teardown never overlap. pending_lock
 * serialises the producers (start/stop on the BT RX WQ) and the consumers
 * (bringup_work_handler / teardown_work_handler on the sysworkq) against torn struct
 * reads. active_intent tracks whether the most recent start/stop call wants playback
 * running; both handlers recheck it before touching hardware so a call that raced a
 * queued handler of the other kind cannot resurrect a stopped stream or tear down a
 * restarted one.
 */
static void bringup_work_handler(struct k_work *work);
static void teardown_work_handler(struct k_work *work);
static void teardown_session(void);

static K_WORK_DEFINE(bringup_work, bringup_work_handler);
static K_WORK_DEFINE(teardown_work, teardown_work_handler);
static K_MUTEX_DEFINE(pending_lock);
static struct sample_bt_audio_pcm_cfg pending_cfg;
static bool pending_valid;
static bool active_intent;

/* Wakes the worker after stream_stop parked it on the sem. */
static K_SEM_DEFINE(resume_sem, 0, 1);
/* Given by the worker once it has parked on resume_sem, so the deferred teardown can wait
 * for the worker to be done touching the sink before issuing the drain.
 */
static K_SEM_DEFINE(worker_parked_sem, 0, 1);

static void pending_lock_take(void)
{
	__maybe_unused int err = k_mutex_lock(&pending_lock, K_FOREVER);

	__ASSERT(err == 0, "k_mutex_lock failed with %d", err);
}

static void pending_lock_give(void)
{
	__maybe_unused int err = k_mutex_unlock(&pending_lock);

	__ASSERT(err == 0, "k_mutex_unlock failed with %d", err);
}

/* Free every SDU still queued for the worker, releasing the ISO RX buffer each holds.
 * The worker is either parked or is itself the caller (running == 0), so there is no
 * concurrent consumer. Callers that race stream_recv() (teardown_work_handler,
 * worker_handle_fault) hold pending_lock and clear running under it first, so no producer
 * can enqueue a fresh SDU after the drain.
 */
static void drain_sdu_fifo(void)
{
	struct sdu_item *item = k_fifo_get(&sdu_fifo, K_NO_WAIT);

	while (item != NULL) {
		net_buf_unref(item->buf);
		k_mem_slab_free(&sdu_slab, item);
		item = k_fifo_get(&sdu_fifo, K_NO_WAIT);
	}
}

/* Tear down after a transport fault, running on the worker itself. stop() cannot be reused
 * here because it waits for the worker to park, which would deadlock the worker on itself.
 * Clearing running parks the worker via the loop below; draining the queue and stopping the
 * sink here mean a later stop() correctly early-returns instead of leaving the codec/I2S
 * active with queued SDUs still holding net_buf references. The next start() performs a
 * fresh bring-up and recovers the transport.
 */
static void worker_handle_fault(void)
{
	/* Clear running and drain under pending_lock so a concurrent stream_recv() cannot
	 * enqueue an SDU after the drain (which would leak its net_buf reference).
	 */
	pending_lock_take();
	(void)atomic_set(&running, 0);
	drain_sdu_fifo();
	pending_lock_give();

	sample_bt_audio_pcm_sink_stop();
}

/* Write one worst-case-sized block to the sink. A negative return means the transport has
 * faulted (typically an I2S DMA underrun); retrying immediately would spin at 100% CPU and
 * flood the log while starving the Bluetooth host, so stop playback. The next start()
 * recovers the transport.
 */
static int worker_write(void *block)
{
	int ret = sample_bt_audio_pcm_sink_write(block, pcm_block_bytes);

	if (ret < 0) {
		LOG_ERR("sink write failed: %d; stopping playback", ret);
		worker_handle_fault();
	}

	return ret;
}

static void playback_worker(void *a, void *b, void *c)
{
	uint32_t decoded_blocks = 0U;
	uint32_t plc_blocks = 0U;
	uint32_t silence_blocks = 0U;
	int64_t next_report_ms = 0;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	int ret;

	/* Static: sized to the worst-case block. Keeping these off the thread stack
	 * avoids overflowing the worker stack into adjacent .bss.
	 */
	static int16_t pcm[SAMPLE_BT_AUDIO_PCM_SINK_MAX_SAMPLES *
			   SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN];
	static uint8_t silence[SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES];

	while (true) {
		struct sdu_item *item;

		if (atomic_get(&running) == 0) {
			/* Signal sample_bt_audio_playback_stop() that we are done touching the
			 * sink so it can safely drain.
			 */
			k_sem_give(&worker_parked_sem);
			ret = k_sem_take(&resume_sem, K_FOREVER);

			__ASSERT_NO_MSG(ret == 0);
			continue;
		}

		/* Decoding LC3 is CPU-heavy, so it runs here rather than in the BAP RX
		 * context. pcm_sink_write() paces the loop by blocking until the transport
		 * frees a block; on SDU gaps we push a silence block so the codec keeps
		 * seeing valid frames.
		 */
		item = k_fifo_get(&sdu_fifo, K_NO_WAIT);
		if (item == NULL) {
			silence_blocks++;
			LOG_WRN_RATELIMIT("Native SDU queue empty; feeding silence (total %u)",
					 silence_blocks);
			(void)memset(silence, 0, pcm_block_bytes);
			(void)worker_write(silence);
			continue;
		}

		for (uint8_t blk = 0U; blk < active_cfg.frame_blocks_per_sdu; blk++) {
			uint32_t decode_start = k_cycle_get_32();
			uint32_t decode_us;
			int64_t now_ms;

			if (!sample_bt_audio_lc3_decode_block(
				    item->buf, active_cfg.octets_per_frame,
				    active_cfg.chan_cnt, samples_per_frame,
				    item->do_plc, pcm)) {
				break;
			}
			decode_us = k_cyc_to_us_floor32(k_cycle_get_32() - decode_start);
			decoded_blocks++;
			plc_blocks += item->do_plc;
			now_ms = k_uptime_get();
			if (now_ms >= next_report_ms) {
				uint32_t peak = 0U;

				for (size_t i = 0U; i < pcm_block_bytes / sizeof(pcm[0]); i++) {
					int32_t sample = pcm[i];
					uint32_t magnitude = sample < 0 ? -sample : sample;

					peak = MAX(peak, magnitude);
				}
				LOG_INF("Native PCM: blocks %u PLC %u silence %u "
					"peak %u decode %u us", decoded_blocks, plc_blocks,
					silence_blocks, peak, decode_us);
				next_report_ms = now_ms + 5000;
			}
			if (worker_write(pcm) < 0) {
				break;
			}
		}

		net_buf_unref(item->buf);
		k_mem_slab_free(&sdu_slab, item);
	}
}

int sample_bt_audio_playback_init(void)
{
	static K_THREAD_STACK_DEFINE(worker_stack,
				     CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_STACK_SIZE);
	static struct k_thread worker_thread;
	k_tid_t worker_tid;
	int ret;

	ret = sample_bt_audio_pcm_sink_init();
	if (ret != 0) {
		return ret;
	}

	worker_tid = k_thread_create(
		&worker_thread, worker_stack, K_THREAD_STACK_SIZEOF(worker_stack),
		playback_worker, NULL, NULL, NULL,
		K_PRIO_PREEMPT(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_PRIORITY), 0, K_NO_WAIT);

	ret = k_thread_name_set(worker_tid, "bt_audio_playback");
	if (ret != 0 && ret != -ENOSYS) {
		/* Cosmetic only; -ENOSYS just means CONFIG_THREAD_NAME is disabled. */
		LOG_WRN("k_thread_name_set failed: %d", ret);
	}

	return 0;
}

int sample_bt_audio_playback_start(const struct sample_bt_audio_pcm_cfg *cfg)
{
	int ret;

	if (cfg->chan_cnt == 0U || cfg->chan_cnt > SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN) {
		LOG_DBG("Unsupported chan_cnt %u", cfg->chan_cnt);
		return -EINVAL;
	}

	if (cfg->frame_blocks_per_sdu == 0U) {
		LOG_DBG("Unsupported frame_blocks_per_sdu %u", cfg->frame_blocks_per_sdu);
		return -EINVAL;
	}

	pending_lock_take();
	pending_cfg = *cfg;
	pending_valid = true;
	active_intent = true;
	pending_lock_give();

	ret = k_work_submit(&bringup_work);
	if (ret < 0) {
		LOG_DBG("k_work_submit failed: %d", ret);
		return ret;
	}

	return 0;
}

/* Two configs are equal when every negotiated LC3 parameter matches, so a stop()+start()
 * with an unchanged configuration need not restart the stream.
 */
static bool pcm_cfg_eq(const struct sample_bt_audio_pcm_cfg *a,
		       const struct sample_bt_audio_pcm_cfg *b)
{
	return a->freq_hz == b->freq_hz && a->frame_duration_us == b->frame_duration_us &&
	       a->octets_per_frame == b->octets_per_frame && a->chan_cnt == b->chan_cnt &&
	       a->frame_blocks_per_sdu == b->frame_blocks_per_sdu;
}

static void bringup_work_handler(struct k_work *work)
{
	struct sample_bt_audio_pcm_cfg local_cfg;
	bool valid;
	int err;

	ARG_UNUSED(work);

	pending_lock_take();
	valid = pending_valid;
	if (valid) {
		local_cfg = pending_cfg;
		pending_valid = false;
	}
	/* A stop() may have raced this queued start before we got scheduled;
	 * bail out without touching hardware so we don't resurrect a session
	 * the caller already asked us to stop.
	 */
	valid &= active_intent;
	pending_lock_give();

	if (!valid) {
		return;
	}

	/* A session may still be up: a stop()+start() reconfigure leaves it running because
	 * the interleaved teardown saw active_intent restored. If the new config matches, the
	 * stream is already in the desired state; otherwise tear the stale session down here
	 * so the new config takes effect.
	 */
	if (atomic_get(&running) != 0) {
		if (pcm_cfg_eq(&local_cfg, &active_cfg)) {
			return;
		}
		teardown_session();
	}

	const struct sample_bt_audio_pcm_cfg *cfg = &local_cfg;

	samples_per_frame = (uint32_t)(((uint64_t)cfg->freq_hz * (uint64_t)cfg->frame_duration_us) /
				       USEC_PER_SEC);
	pcm_block_bytes = samples_per_frame * SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN * sizeof(int16_t);
	if (pcm_block_bytes > SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES) {
		LOG_ERR("pcm_block_bytes %u exceeds max %u", pcm_block_bytes,
			(unsigned int)SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES);
		return;
	}

	active_cfg = *cfg;

	err = sample_bt_audio_lc3_decode_setup(cfg->freq_hz, cfg->frame_duration_us,
					       cfg->chan_cnt);
	if (err != 0) {
		LOG_ERR("LC3 decoder setup failed: %d", err);
		return;
	}

	drain_sdu_fifo();

	const struct sample_bt_audio_pcm_sink_cfg sink_cfg = {
		.sample_rate_hz = cfg->freq_hz,
		.frame_duration_us = cfg->frame_duration_us,
		.channels = SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN,
		.bits = 16U,
		.block_bytes = pcm_block_bytes,
	};

	err = sample_bt_audio_pcm_sink_configure(&sink_cfg);
	if (err != 0) {
		LOG_ERR("PCM sink configure failed: %d", err);
		return;
	}

	err = sample_bt_audio_pcm_sink_start();
	if (err != 0) {
		LOG_ERR("PCM sink start failed: %d", err);
		return;
	}

	/* Re-check intent: a stop() could have arrived while we were doing the
	 * (blocking) sink bring-up above. If so, undo what we just started
	 * instead of publishing running=1 for an already-stopped session.
	 */
	pending_lock_take();
	const bool still_wanted = active_intent;

	pending_lock_give();
	if (!still_wanted) {
		sample_bt_audio_pcm_sink_stop();
		return;
	}
	/* Clear any park signal left by a prior teardown or fault before resuming: the worker
	 * is parked on resume_sem here and cannot publish worker_parked_sem concurrently, so
	 * this is race-free. It keeps worker_parked_sem empty while running == 1, so a later
	 * teardown's take matches exactly that stop's park.
	 */
	k_sem_reset(&worker_parked_sem);

	/* Publish cfg to consumers: atomic_set release pairs with atomic_get
	 * acquire in stream_recv() / the worker.
	 */
	(void)atomic_set(&running, 1);
	k_sem_give(&resume_sem);

	LOG_INF("Native playback ready: %u Hz, %u ch, %u us, %u B/frame -> %u B PCM",
		cfg->freq_hz, cfg->chan_cnt, cfg->frame_duration_us, cfg->octets_per_frame,
		pcm_block_bytes);
}

void sample_bt_audio_playback_stop(void)
{
	int ret;

	pending_lock_take();
	active_intent = false;
	pending_lock_give();

	/* Defer the blocking teardown (worker park + DMA drain) onto the system workqueue
	 * so the ASCS/BAP callback returns immediately instead of stalling the Bluetooth
	 * RX workqueue. Runs on the same queue as bringup_work, so the two never overlap.
	 */
	ret = k_work_submit(&teardown_work);
	if (ret < 0) {
		LOG_ERR("k_work_submit failed: %d", ret);
	}
}

/* Park the worker, release any queued SDUs and stop the sink. Runs on the system
 * workqueue - from teardown_work_handler, or from bringup_work_handler when a new
 * configuration must replace a still-running session - so it never overlaps a bring-up.
 */
static void teardown_session(void)
{
	bool was_running;
	int ret;

	/* Publish the stop under pending_lock so a stream_recv() that has already observed
	 * running != 0 finishes its enqueue before the drain below, and none can enqueue
	 * afterwards. The park wait is deliberately kept outside the lock so the BT RX
	 * context is never blocked on it.
	 */
	pending_lock_take();
	was_running = atomic_set(&running, 0) != 0;
	pending_lock_give();

	/* Wait for the worker to park: it gives worker_parked_sem once it observes
	 * running == 0 and has stopped touching the sink. worker_parked_sem is empty while
	 * running == 1 (bringup clears it before resuming), so this take matches this stop's
	 * park without a reset that could erase a concurrent fault-path signal.
	 */
	ret = k_sem_take(&worker_parked_sem, K_FOREVER);
	__ASSERT_NO_MSG(ret == 0);

	/* The worker has parked; release any SDUs it never got to so their ISO RX
	 * buffers return to the stack. Hold pending_lock so a concurrent stream_recv()
	 * cannot slip an SDU past the drain.
	 */
	pending_lock_take();
	drain_sdu_fifo();
	pending_lock_give();

	/* worker_handle_fault() already stops the sink before it parks, so only stop it here
	 * when we drove the running -> 0 transition ourselves; otherwise the fault path owns
	 * the shutdown.
	 */
	if (was_running) {
		sample_bt_audio_pcm_sink_stop();
		LOG_INF("Native playback stopped");
	}
}

static void teardown_work_handler(struct k_work *work)
{
	bool want_teardown;

	ARG_UNUSED(work);

	pending_lock_take();
	want_teardown = !active_intent;
	pending_lock_give();

	/* A start() re-armed the stream after this teardown was queued; leave it running. */
	if (!want_teardown) {
		return;
	}

	if (atomic_get(&running) == 0) {
		return;
	}

	teardown_session();
}

void sample_bt_audio_playback_recv(const struct bt_iso_recv_info *info, struct net_buf *buf)
{
	struct sdu_item *item;

	/* Serialise the running check and the enqueue with the teardown/fault drain via
	 * pending_lock: without it a recv that passed the running check could be preempted,
	 * let a teardown park the worker and drain the fifo, then enqueue an SDU that no
	 * consumer would ever free - leaking its net_buf reference and queueing stale audio.
	 * running is published only after the decoder is set up, so the locked check below
	 * also guarantees the decoder is ready.
	 */
	pending_lock_take();

	if (atomic_get(&running) == 0) {
		pending_lock_give();
		return;
	}

	if (k_mem_slab_alloc(&sdu_slab, (void **)&item, K_NO_WAIT) != 0) {
		/* Worker is behind: drop this SDU (overrun) rather than block the BT RX
		 * context; the worker will catch up.
		 */
		pending_lock_give();
		LOG_WRN_RATELIMIT("Native SDU queue full, dropping seq %u", info->seq_num);
		return;
	}

	const uint16_t opf = active_cfg.octets_per_frame;
	const uint32_t expected =
		(uint32_t)opf * active_cfg.chan_cnt * active_cfg.frame_blocks_per_sdu;

	/* Only decode SDUs the controller marked valid; treat wrong-size SDUs as PLC.
	 * The heavy LC3 decode itself runs on the worker, not this BT RX context.
	 */
	item->do_plc = (info->flags & BT_ISO_FLAGS_VALID) == 0U || buf->len != expected;
	if (item->do_plc) {
		LOG_WRN_RATELIMIT("Native PLC: seq %u flags 0x%02x len %u expected %u",
				 info->seq_num, info->flags, buf->len, expected);
	}
	item->buf = net_buf_ref(buf);

	k_fifo_put(&sdu_fifo, item);

	pending_lock_give();
}

void sample_bt_audio_playback_set_volume(uint8_t vcs_volume)
{
	sample_bt_audio_pcm_sink_set_volume(vcs_volume);
}

void sample_bt_audio_playback_set_mute(bool mute)
{
	sample_bt_audio_pcm_sink_set_mute(mute);
}
