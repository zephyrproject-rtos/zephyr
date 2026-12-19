/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * LE Audio mpipe playback pipeline:
 *   SDU (bap_src) -> LC3 decode (mpipe_transform) -> PCM sink (mpipe_sink -> I2S)
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/mpipe/mpipe_bin.h>
#include <zephyr/mpipe/mpipe_message.h>
#include <zephyr/mpipe/mpipe_pipeline.h>
#include <zephyr/mpipe/mpipe_sink.h>
#include <zephyr/mpipe/mpipe_src.h>
#include <zephyr/mpipe/mpipe_transform.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/zbus/zbus.h>

#include <audio_mpipe.h>
#include <lc3_decode.h>
#include <pcm_sink.h>

LOG_MODULE_REGISTER(sample_bt_audio_playback, CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_LOG_LEVEL);

#define AUDIO_BUFFER_COUNT 4U
#define SAMPLE_MPIPE_BLOCK_BYTES CONFIG_BT_ISO_RX_MTU
#define SDU_QUEUE_DEPTH CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_PCM_QUEUE_DEPTH
#define PCM_PREBUFFER_BLOCKS 2U

struct encoded_sdu {
	uint8_t data[SAMPLE_MPIPE_BLOCK_BYTES];
	bool do_plc;
};

BUILD_ASSERT(sizeof(int16_t[SAMPLE_BT_AUDIO_PCM_SINK_MAX_SAMPLES *
			    SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN]) ==
		     SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES,
	     "PCM block size must match the worst-case decoded block");

BUILD_ASSERT(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_PRIORITY < CONFIG_NUM_PREEMPT_PRIORITIES,
	     "WORKER_PRIORITY must be a valid preemptible application priority");

NET_BUF_POOL_FIXED_DEFINE(src_buffers, AUDIO_BUFFER_COUNT, SAMPLE_MPIPE_BLOCK_BYTES,
			  sizeof(struct mpipe_buffer_meta), mpipe_buffer_destroy);
NET_BUF_POOL_FIXED_DEFINE(pcm_buffers, AUDIO_BUFFER_COUNT, SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES,
			  sizeof(struct mpipe_buffer_meta), mpipe_buffer_destroy);

static struct mpipe graph;
static struct mpipe_src source;
static struct mpipe_transform decoder;
static struct mpipe_sink sink;
static struct mpipe_buffer_pool src_pool;
static struct mpipe_buffer_pool pcm_pool;
static struct mpipe_structure encoded_caps;
static struct mpipe_structure pcm_caps;

static struct sample_bt_audio_pcm_cfg active_cfg;
static uint32_t samples_per_frame;
static uint32_t pcm_block_bytes;
static atomic_t running;
/* Copy ingress data so slow decoding or I2S never pins a Bluetooth RX buffer. */
static struct encoded_sdu pending_sdus[SDU_QUEUE_DEPTH];
static struct encoded_sdu current_sdu;
static size_t pending_head;
static size_t pending_count;
static bool notification_received;
static int64_t last_notification_ticks;
static int64_t next_fallback_ticks;
static uint8_t current_block;
static bool sink_started;
static struct k_spinlock ingress_lock;
static K_SEM_DEFINE(frame_ready, 0, 1);
static uint8_t pcm_queue[AUDIO_BUFFER_COUNT][SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES];
static size_t pcm_head;
static size_t pcm_count;
static struct k_spinlock pcm_lock;
static K_SEM_DEFINE(pcm_ready, 0, 1);
static atomic_t player_running;
static struct k_thread player_thread;
static k_tid_t player_tid;
static K_THREAD_STACK_DEFINE(player_stack, CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_STACK_SIZE);

static void bringup_work_handler(struct k_work *work);
static void teardown_work_handler(struct k_work *work);
static void teardown_session(void);

static K_WORK_DEFINE(bringup_work, bringup_work_handler);
static K_WORK_DEFINE(teardown_work, teardown_work_handler);
static K_THREAD_STACK_DEFINE(lifecycle_stack, CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_STACK_SIZE);
static struct k_work_q lifecycle_queue;
static K_MUTEX_DEFINE(pending_lock);
static struct sample_bt_audio_pcm_cfg pending_cfg;
static bool pending_valid;
static bool active_intent;
static bool fault_pending;
static K_SEM_DEFINE(flight, 1, 1);

static int (*sink_change_state)(struct mpipe_element *, enum mpipe_state_change);
static int (*decoder_change_state)(struct mpipe_element *, enum mpipe_state_change);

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

static void reset_ingress(void)
{
	pending_head = 0U;
	pending_count = 0U;
	notification_received = false;
	last_notification_ticks = 0;
	next_fallback_ticks = 0;
	current_block = 0U;
	k_sem_reset(&frame_ready);
}

static void request_teardown(void)
{
	int err;

	pending_lock_take();
	fault_pending = true;
	pending_lock_give();
	err = k_work_submit_to_queue(&lifecycle_queue, &teardown_work);

	if (err < 0) {
		LOG_ERR("Cannot submit mpipe teardown: %d", err);
	}
}

static void bus_listener(const struct zbus_channel *chan)
{
	const struct mpipe_message *msg = zbus_chan_const_msg(chan);

	if (msg->type == MPIPE_MESSAGE_ERROR && atomic_get(&running) != 0) {
		request_teardown();
	}
}

ZBUS_LISTENER_DEFINE(audio_bus_listener, bus_listener);

static int release_buffer(struct mpipe_buffer_pool *pool, struct net_buf *buf)
{
	struct mpipe_buffer_meta *meta = mpipe_buffer_get_meta(buf);

	ARG_UNUSED(pool);

	if (meta->priv != NULL) {
		meta->priv = NULL;
		k_sem_give(&flight);
	}
	return 0;
}

static int acquire_sdu(void)
{
	const uint32_t sdu_us = active_cfg.frame_duration_us * active_cfg.frame_blocks_per_sdu;
	const int64_t sdu_ticks = k_us_to_ticks_ceil64(sdu_us);

	while (true) {
		k_timeout_t timeout = K_FOREVER;
		k_spinlock_key_t key = k_spin_lock(&ingress_lock);

		if (atomic_get(&running) == 0) {
			k_spin_unlock(&ingress_lock, key);
			return -EPIPE;
		}
		if (pending_count > 0U) {
			const struct encoded_sdu *pending = &pending_sdus[pending_head];

			current_sdu.do_plc = pending->do_plc;
			if (!current_sdu.do_plc) {
				memcpy(current_sdu.data, pending->data,
				       (uint32_t)active_cfg.octets_per_frame * active_cfg.chan_cnt *
					       active_cfg.frame_blocks_per_sdu);
			}
			pending_head = (pending_head + 1U) % SDU_QUEUE_DEPTH;
			pending_count--;
			k_spin_unlock(&ingress_lock, key);
			return 0;
		}
		if (notification_received) {
			const int64_t now = k_uptime_ticks();
			const int64_t deadline =
				MAX(last_notification_ticks + 2 * sdu_ticks, next_fallback_ticks);

			if (now >= deadline) {
				current_sdu.do_plc = true;
				/* Avoid catch-up bursts after a scheduling delay. */
				next_fallback_ticks = now + sdu_ticks;
				k_spin_unlock(&ingress_lock, key);
				return 0;
			}
			timeout = K_TICKS(deadline - now);
		}
		/* Queue state is authoritative; clear stale wakeups while RX is excluded. */
		k_sem_reset(&frame_ready);
		k_spin_unlock(&ingress_lock, key);

		int err = k_sem_take(&frame_ready, timeout);

		if (err != 0 && err != -EAGAIN) {
			LOG_ERR("SDU wait failed: %d", err);
			return err;
		}
	}
}

static int source_acquire(struct mpipe_buffer_pool *pool, struct net_buf **buf)
{
	struct mpipe_buffer_meta *meta;
	k_spinlock_key_t key;
	uint32_t block_bytes;

	(void)k_sem_take(&flight, K_FOREVER);
	if (atomic_get(&running) == 0) {
		k_sem_give(&flight);
		return -EPIPE;
	}

	if (current_block == 0U) {
		int err = acquire_sdu();

		if (err != 0) {
			k_sem_give(&flight);
			return err;
		}
	}

	*buf = net_buf_alloc(pool->nb_pool, K_NO_WAIT);
	if (*buf == NULL) {
		k_sem_give(&flight);
		return -ENOBUFS;
	}

	meta = mpipe_buffer_get_meta(*buf);
	memset(meta, 0, sizeof(*meta));
	meta->pool = pool;
	meta->priv = &flight;

	key = k_spin_lock(&ingress_lock);
	if (atomic_get(&running) == 0) {
		k_spin_unlock(&ingress_lock, key);
		net_buf_unref(*buf);
		*buf = NULL;
		return -EPIPE;
	}

	block_bytes = (uint32_t)active_cfg.octets_per_frame * active_cfg.chan_cnt;
	if (!current_sdu.do_plc) {
		net_buf_add_mem(*buf, &current_sdu.data[current_block * block_bytes], block_bytes);
	}
	current_block++;
	if (current_block >= active_cfg.frame_blocks_per_sdu) {
		current_block = 0U;
	}
	k_spin_unlock(&ingress_lock, key);

	meta->bytes_used = (*buf)->len;
	return 0;
}

static int source_start(struct mpipe_buffer_pool *pool)
{
	k_spinlock_key_t key;

	ARG_UNUSED(pool);

	key = k_spin_lock(&ingress_lock);
	reset_ingress();
	(void)atomic_set(&running, 1);
	k_spin_unlock(&ingress_lock, key);

	return 0;
}

static int source_stop(struct mpipe_buffer_pool *pool)
{
	k_spinlock_key_t key;

	ARG_UNUSED(pool);

	key = k_spin_lock(&ingress_lock);
	(void)atomic_set(&running, 0);
	k_spin_unlock(&ingress_lock, key);
	k_sem_give(&frame_ready);

	return 0;
}

static int decoder_state(struct mpipe_element *element, enum mpipe_state_change transition)
{
	int ret;

	if (transition == MPIPE_STATE_CHANGE_READY_TO_PAUSED) {
		ret = sample_bt_audio_lc3_decode_setup(active_cfg.freq_hz,
						       active_cfg.frame_duration_us,
						       active_cfg.chan_cnt);
		if (ret != 0) {
			return ret;
		}
	}
	return decoder_change_state(element, transition);
}

static void play_pcm(void *p1, void *p2, void *p3)
{
	static uint8_t block[SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES];
	bool prebuffering = true;
	int ret;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ret = k_sem_take(&pcm_ready, K_FOREVER);
	if (ret != 0) {
		LOG_ERR("PCM wait failed: %d", ret);
		goto failed;
	}
	if (atomic_get(&player_running) == 0) {
		return;
	}
	ret = sample_bt_audio_pcm_sink_start();
	if (ret != 0) {
		LOG_ERR("sink start failed: %d", ret);
		goto failed;
	}
	sink_started = true;

	while (atomic_get(&player_running) != 0) {
		bool have_pcm = false;
		bool underrun = false;
		k_spinlock_key_t key = k_spin_lock(&pcm_lock);

		if (prebuffering && pcm_count >= PCM_PREBUFFER_BLOCKS) {
			prebuffering = false;
		}
		if (!prebuffering && pcm_count > 0U) {
			memcpy(block, pcm_queue[pcm_head], pcm_block_bytes);
			pcm_head = (pcm_head + 1U) % AUDIO_BUFFER_COUNT;
			pcm_count--;
			have_pcm = true;
		} else if (!prebuffering) {
			prebuffering = true;
			underrun = true;
		}
		k_spin_unlock(&pcm_lock, key);

		if (underrun) {
			LOG_WRN_RATELIMIT("PCM queue empty; feeding silence while prebuffering");
		}
		if (!have_pcm) {
			memset(block, 0, pcm_block_bytes);
		}
		/* The sink paces this thread, independently of SDU arrival and decoding. */
		ret = sample_bt_audio_pcm_sink_write(block, pcm_block_bytes);
		if (ret != 0) {
			LOG_ERR("sink write failed: %d; stopping playback", ret);
			goto failed;
		}
	}
	return;

failed:
	if (atomic_get(&player_running) != 0) {
		request_teardown();
	}
}

static int sink_state(struct mpipe_element *element, enum mpipe_state_change transition)
{
	int ret;

	if (transition == MPIPE_STATE_CHANGE_READY_TO_PAUSED) {
		const struct sample_bt_audio_pcm_sink_cfg sink_cfg = {
			.sample_rate_hz = active_cfg.freq_hz,
			.frame_duration_us = active_cfg.frame_duration_us,
			.channels = SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN,
			.bits = 16U,
			.block_bytes = pcm_block_bytes,
		};

		ret = sample_bt_audio_pcm_sink_configure(&sink_cfg);
		if (ret != 0) {
			return ret;
		}
	}
	ret = sink_change_state(element, transition);
	if (ret == 0 && transition == MPIPE_STATE_CHANGE_READY_TO_PAUSED) {
		pcm_head = 0U;
		pcm_count = 0U;
		k_sem_reset(&pcm_ready);
		atomic_set(&player_running, 1);
		player_tid = k_thread_create(
			&player_thread, player_stack, K_THREAD_STACK_SIZEOF(player_stack),
			play_pcm, NULL, NULL, NULL,
			K_PRIO_PREEMPT(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_PRIORITY), 0,
			K_NO_WAIT);
	}
	if (transition == MPIPE_STATE_CHANGE_PAUSED_TO_READY && player_tid != NULL) {
		int err;

		atomic_set(&player_running, 0);
		k_sem_give(&pcm_ready);
		err = k_thread_join(player_tid, K_FOREVER);
		if (err != 0) {
			LOG_ERR("PCM player join failed: %d", err);
			return err;
		}
		player_tid = NULL;
		if (sink_started) {
			sample_bt_audio_pcm_sink_stop();
			sink_started = false;
		}
	}
	return ret;
}

static int sample_audio_enum_caps(struct mpipe_pad *pad, uint32_t index,
			     const struct mpipe_structure *filter, struct mpipe_structure *out)
{
	ARG_UNUSED(pad);

	if (index > 0U) {
		return -ENOENT;
	}

	return mpipe_pad_enum_filter(&encoded_caps, filter, out);
}

static int pcm_enum_caps(struct mpipe_pad *pad, uint32_t index,
			 const struct mpipe_structure *filter, struct mpipe_structure *out)
{
	ARG_UNUSED(pad);

	if (index > 0U) {
		return -ENOENT;
	}

	return mpipe_pad_enum_filter(&pcm_caps, filter, out);
}

static int transform_caps(struct mpipe_transform *self, enum mpipe_pad_direction direction,
			  const struct mpipe_structure *in, uint32_t index,
			  struct mpipe_structure *out)
{
	struct mpipe_structure matched;
	int ret;

	ARG_UNUSED(self);

	if (index > 0U) {
		return -ENOENT;
	}
	if (direction != MPIPE_PAD_SRC && direction != MPIPE_PAD_SINK) {
		return -EINVAL;
	}
	ret = mpipe_structure_intersect(in, direction == MPIPE_PAD_SRC ? &encoded_caps : &pcm_caps,
					&matched);
	if (ret != 0) {
		return -EAGAIN;
	}
	*out = direction == MPIPE_PAD_SRC ? pcm_caps : encoded_caps;
	return 0;
}

static int pool_acquire(struct mpipe_buffer_pool *pool, struct net_buf **buf)
{
	struct mpipe_buffer_meta *meta;

	*buf = net_buf_alloc(pool->nb_pool, K_NO_WAIT);
	if (*buf == NULL) {
		return -ENOBUFS;
	}

	meta = mpipe_buffer_get_meta(*buf);
	memset(meta, 0, sizeof(*meta));
	meta->pool = pool;
	return 0;
}

static int decode_block(struct mpipe_pad *pad, struct net_buf *in, struct net_buf **out)
{
	struct net_buf *pcm_buf;
	int ret;

	ARG_UNUSED(pad);
	*out = NULL;

	ret = pool_acquire(&pcm_pool, &pcm_buf);
	if (ret == 0) {
		int16_t *samples = net_buf_add(pcm_buf, pcm_block_bytes);

		if (!sample_bt_audio_lc3_decode_block(in, active_cfg.octets_per_frame,
						     active_cfg.chan_cnt, samples_per_frame,
						     in->len == 0U, samples)) {
			LOG_ERR("LC3 decode failed");
			net_buf_unref(pcm_buf);
			net_buf_unref(in);
			return -EIO;
		}
		mpipe_buffer_get_meta(pcm_buf)->priv = mpipe_buffer_get_meta(in)->priv;
		mpipe_buffer_get_meta(in)->priv = NULL;
		mpipe_buffer_get_meta(pcm_buf)->bytes_used = pcm_block_bytes;
		*out = pcm_buf;
	}

	net_buf_unref(in);
	return ret;
}

static int write_pcm(struct mpipe_pad *pad, struct net_buf *in, struct net_buf **out)
{
	bool dropped = false;
	k_spinlock_key_t key;
	size_t tail;

	ARG_UNUSED(pad);
	*out = NULL;
	if (in->len != pcm_block_bytes) {
		LOG_ERR("Unexpected PCM block size %u, expected %u", in->len, pcm_block_bytes);
		net_buf_unref(in);
		return -EINVAL;
	}
	key = k_spin_lock(&pcm_lock);
	if (pcm_count == AUDIO_BUFFER_COUNT) {
		pcm_head = (pcm_head + 1U) % AUDIO_BUFFER_COUNT;
		pcm_count--;
		dropped = true;
	}
	tail = (pcm_head + pcm_count) % AUDIO_BUFFER_COUNT;
	memcpy(pcm_queue[tail], in->data, in->len);
	pcm_count++;
	k_spin_unlock(&pcm_lock, key);
	k_sem_give(&pcm_ready);
	if (dropped) {
		LOG_WRN_RATELIMIT("PCM queue full; discarded oldest block");
	}
	net_buf_unref(in);
	return 0;
}

int sample_bt_audio_mpipe_init(void)
{
	const struct mpipe_buffer_pool_config src_req = {
		.size = SAMPLE_MPIPE_BLOCK_BYTES,
		.min_buffers = 1U,
		.max_buffers = AUDIO_BUFFER_COUNT,
	};
	const struct mpipe_buffer_pool_config pcm_req = {
		.size = SAMPLE_BT_AUDIO_PCM_SINK_MAX_BLOCK_BYTES,
		.min_buffers = 1U,
		.max_buffers = AUDIO_BUFFER_COUNT,
	};
	int ret;

	ret = sample_bt_audio_pcm_sink_init();
	if (ret != 0) {
		return ret;
	}

	ret = mpipe_pipeline_init(&graph, 0U);
	if (ret != 0) {
		return ret;
	}
	ret = mpipe_src_init(&source, 1U);
	if (ret != 0) {
		return ret;
	}
	ret = mpipe_transform_init(&decoder, 2U);
	if (ret != 0) {
		return ret;
	}
	ret = mpipe_sink_init(&sink, 3U);
	if (ret != 0) {
		return ret;
	}

	sink_change_state = sink.element.change_state;
	sink.element.change_state = sink_state;
	decoder_change_state = decoder.element.change_state;
	decoder.element.change_state = decoder_state;
	graph.thread.priority = CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_PRIORITY;

	ret = zbus_chan_add_obs(mpipe_element_get_bus_chan(&graph.bin.element),
				&audio_bus_listener, K_FOREVER);
	if (ret != 0) {
		return ret;
	}

	mpipe_buffer_pool_init(&src_pool);
	src_pool.nb_pool = &src_buffers;
	src_pool.acquire_buffer = source_acquire;
	src_pool.release_buffer = release_buffer;
	src_pool.start = source_start;
	src_pool.stop = source_stop;
	ret = mpipe_buffer_pool_set_req_config(&src_pool, &src_req);
	if (ret != 0) {
		return ret;
	}

	mpipe_buffer_pool_init(&pcm_pool);
	pcm_pool.nb_pool = &pcm_buffers;
	pcm_pool.acquire_buffer = pool_acquire;
	pcm_pool.release_buffer = release_buffer;
	ret = mpipe_buffer_pool_set_req_config(&pcm_pool, &pcm_req);
	if (ret != 0) {
		return ret;
	}

	source.pool = &src_pool;
	source.src_pad.enum_caps_fn = sample_audio_enum_caps;
	decoder.mode = MPIPE_TRANSFORM_MODE_NORMAL;
	decoder.out_pool = &pcm_pool;
	decoder.transform_caps = transform_caps;
	decoder.sink_pad.enum_caps_fn = sample_audio_enum_caps;
	decoder.src_pad.enum_caps_fn = pcm_enum_caps;
	decoder.sink_pad.process_fn = decode_block;
	sink.sink_pad.enum_caps_fn = pcm_enum_caps;
	sink.sink_pad.process_fn = write_pcm;

	ret = mpipe_bin_add(&graph.bin, &source.element, &decoder.element, &sink.element, NULL);
	if (ret != 0) {
		return ret;
	}
	ret = mpipe_element_link(&source.element, &decoder.element, &sink.element, NULL);
	if (ret != 0) {
		return ret;
	}

	k_work_queue_start(&lifecycle_queue, lifecycle_stack,
			   K_THREAD_STACK_SIZEOF(lifecycle_stack),
			   K_PRIO_PREEMPT(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_WORKER_PRIORITY), NULL);
	sample_bt_audio_mpipe_set_volume(200U);
	return 0;
}

static bool pcm_cfg_eq(const struct sample_bt_audio_pcm_cfg *a,
		       const struct sample_bt_audio_pcm_cfg *b)
{
	return a->freq_hz == b->freq_hz && a->frame_duration_us == b->frame_duration_us &&
	       a->octets_per_frame == b->octets_per_frame && a->chan_cnt == b->chan_cnt &&
	       a->frame_blocks_per_sdu == b->frame_blocks_per_sdu;
}

static void teardown_session(void)
{
	struct mpipe_element *elements[] = {
		&graph.bin.element, &source.element, &decoder.element, &sink.element,
	};
	k_spinlock_key_t key;

	key = k_spin_lock(&ingress_lock);
	(void)atomic_set(&running, 0);
	k_spin_unlock(&ingress_lock, key);
	k_sem_give(&frame_ready);

	/* Retire the in-flight buffer before changing child states or stopping I2S. */
	(void)k_sem_take(&flight, K_FOREVER);
	k_sem_give(&flight);

	for (size_t i = 0U; i < ARRAY_SIZE(elements); i++) {
		int err = mpipe_element_set_state(elements[i], MPIPE_STATE_READY);

		if (err != 0) {
			LOG_ERR("mpipe element %u stop failed: %d", elements[i]->object.id, err);
		}
	}

	key = k_spin_lock(&ingress_lock);
	reset_ingress();
	k_spin_unlock(&ingress_lock, key);
}

static void bringup_work_handler(struct k_work *work)
{
	struct sample_bt_audio_pcm_cfg local_cfg;
	bool valid;
	bool still_wanted;
	int err;

	ARG_UNUSED(work);

	pending_lock_take();
	valid = pending_valid;
	if (valid) {
		local_cfg = pending_cfg;
		pending_valid = false;
	}
	valid &= active_intent;
	pending_lock_give();

	if (!valid) {
		return;
	}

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

	err = mpipe_structure_init_fields(
		&encoded_caps, MPIPE_MEDIA_AUDIO_LC3,
		MPIPE_CAPS_SAMPLE_RATE, MPIPE_TYPE_UINT, cfg->freq_hz,
		MPIPE_CAPS_NUM_CHANNELS, MPIPE_TYPE_UINT, (uint32_t)cfg->chan_cnt,
		MPIPE_CAPS_FRAME_INTERVAL, MPIPE_TYPE_UINT, cfg->frame_duration_us,
		MPIPE_CAPS_END);
	if (err != 0) {
		LOG_ERR("encoded_caps init failed: %d", err);
		return;
	}

	err = mpipe_structure_init_fields(
		&pcm_caps, MPIPE_MEDIA_AUDIO_PCM,
		MPIPE_CAPS_SAMPLE_RATE, MPIPE_TYPE_UINT, cfg->freq_hz,
		MPIPE_CAPS_NUM_CHANNELS, MPIPE_TYPE_UINT,
		(uint32_t)SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN,
		MPIPE_CAPS_FRAME_INTERVAL, MPIPE_TYPE_UINT, cfg->frame_duration_us,
		MPIPE_CAPS_BIT_WIDTH, MPIPE_TYPE_UINT, 16U,
		MPIPE_CAPS_INTERLEAVED, MPIPE_TYPE_BOOLEAN, true,
		MPIPE_CAPS_END);
	if (err != 0) {
		LOG_ERR("pcm_caps init failed: %d", err);
		return;
	}

	err = mpipe_element_set_state(&graph.bin.element, MPIPE_STATE_PLAYING);
	if (err != 0) {
		LOG_ERR("mpipe start failed: %d", err);
		teardown_session();
		return;
	}

	pending_lock_take();
	still_wanted = active_intent;
	pending_lock_give();

	if (!still_wanted) {
		teardown_session();
		return;
	}

	LOG_INF("%u Hz, %u ch, %u us frame, %u B/frame (mpipe, copied SDUs)", cfg->freq_hz,
		cfg->chan_cnt, cfg->frame_duration_us, cfg->octets_per_frame);
}

static void teardown_work_handler(struct k_work *work)
{
	bool want_teardown;

	ARG_UNUSED(work);

	pending_lock_take();
	want_teardown = !active_intent || fault_pending;
	fault_pending = false;
	pending_lock_give();

	if (!want_teardown) {
		return;
	}

	if (atomic_get(&running) == 0 && graph.bin.element.current_state == MPIPE_STATE_READY) {
		return;
	}

	teardown_session();
}

int sample_bt_audio_mpipe_start(const struct sample_bt_audio_pcm_cfg *cfg)
{
	int ret;

	if (cfg == NULL) {
		return -EINVAL;
	}

	if (cfg->chan_cnt == 0U || cfg->chan_cnt > SAMPLE_BT_AUDIO_PCM_SINK_MAX_CHAN) {
		LOG_ERR("Unsupported chan_cnt %u", cfg->chan_cnt);
		return -EINVAL;
	}

	if (cfg->frame_blocks_per_sdu == 0U) {
		LOG_ERR("Unsupported frame_blocks_per_sdu %u", cfg->frame_blocks_per_sdu);
		return -EINVAL;
	}
	if (cfg->octets_per_frame == 0U ||
	    (uint32_t)cfg->octets_per_frame * cfg->chan_cnt * cfg->frame_blocks_per_sdu >
		    SAMPLE_MPIPE_BLOCK_BYTES) {
		LOG_ERR("LC3 SDU exceeds the encoded buffer capacity");
		return -EINVAL;
	}
	if ((cfg->freq_hz != 8000U && cfg->freq_hz != 16000U && cfg->freq_hz != 24000U &&
	     cfg->freq_hz != 32000U && cfg->freq_hz != 48000U) ||
	    (cfg->frame_duration_us != 7500U && cfg->frame_duration_us != 10000U)) {
		LOG_ERR("Unsupported LC3 format: %u Hz, %u us", cfg->freq_hz,
			cfg->frame_duration_us);
		return -ENOTSUP;
	}

	pending_lock_take();
	pending_cfg = *cfg;
	pending_valid = true;
	active_intent = true;
	fault_pending = false;
	pending_lock_give();

	ret = k_work_submit_to_queue(&lifecycle_queue, &bringup_work);
	if (ret < 0) {
		LOG_ERR("Cannot submit mpipe bring-up: %d", ret);
		return ret;
	}

	return 0;
}

void sample_bt_audio_mpipe_stop(void)
{
	int ret;

	pending_lock_take();
	active_intent = false;
	pending_lock_give();

	ret = k_work_submit_to_queue(&lifecycle_queue, &teardown_work);
	if (ret < 0) {
		LOG_ERR("k_work_submit failed: %d", ret);
	}
}

void sample_bt_audio_mpipe_recv(const struct bt_iso_recv_info *info, struct net_buf *buf)
{
	struct encoded_sdu *pending;
	size_t tail;
	k_spinlock_key_t key = k_spin_lock(&ingress_lock);

	if (atomic_get(&running) == 0) {
		k_spin_unlock(&ingress_lock, key);
		return;
	}

	const uint16_t opf = active_cfg.octets_per_frame;
	const uint32_t expected =
		(uint32_t)opf * active_cfg.chan_cnt * active_cfg.frame_blocks_per_sdu;

	notification_received = true;
	last_notification_ticks = k_uptime_ticks();
	next_fallback_ticks = 0;
	if (pending_count == SDU_QUEUE_DEPTH) {
		pending_head = (pending_head + 1U) % SDU_QUEUE_DEPTH;
		pending_count--;
	}
	tail = (pending_head + pending_count) % SDU_QUEUE_DEPTH;
	pending = &pending_sdus[tail];
	pending->do_plc = (info->flags & BT_ISO_FLAGS_VALID) == 0U || buf->len != expected;
	if (!pending->do_plc) {
		memcpy(pending->data, buf->data, buf->len);
	}
	pending_count++;
	k_sem_give(&frame_ready);

	k_spin_unlock(&ingress_lock, key);
}

void sample_bt_audio_mpipe_set_volume(uint8_t vcs_volume)
{
	sample_bt_audio_pcm_sink_set_volume(vcs_volume);
}

void sample_bt_audio_mpipe_set_mute(bool mute)
{
	sample_bt_audio_pcm_sink_set_mute(mute);
}
