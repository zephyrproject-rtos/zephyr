/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <lc3.h>

#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/util.h>

#include <audio_capture.h>
#include <pcm_sink.h>

LOG_MODULE_REGISTER(sample_bt_audio_capture, CONFIG_SAMPLE_BT_AUDIO_CAPTURE_LOG_LEVEL);

#define CAPTURE_RATE_HZ SAMPLE_BT_AUDIO_SHARED_PCM_RATE_HZ
#define CAPTURE_CHANNELS 2U
#define CAPTURE_SAMPLE_BITS 16U
#define CAPTURE_SAMPLES (CAPTURE_RATE_HZ * AUDIO_CAPTURE_FRAME_DURATION_US / USEC_PER_SEC)
#define CAPTURE_BLOCK_SIZE (CAPTURE_SAMPLES * CAPTURE_CHANNELS * sizeof(int16_t))
#define CAPTURE_BLOCK_COUNT 8U
#define PCM_QUEUE_DEPTH 4U
#define PCM_PREFILL 2U
#define TX_WINDOW 3U

#define MIC_SLOT CONFIG_SAMPLE_BT_AUDIO_CAPTURE_I2S_SLOT

#if defined(CONFIG_SAMPLE_BT_AUDIO_BIDIRECTIONAL)
BUILD_ASSERT(DT_SAME_NODE(DT_ALIAS(i2s_rx0), DT_ALIAS(i2s_tx0)),
	     "Capture and playback must share an I2S peripheral");
#endif

K_MEM_SLAB_DEFINE_IN_SECT_STATIC(capture_slab, __nocache, CAPTURE_BLOCK_SIZE,
				 CAPTURE_BLOCK_COUNT, 4);

static const struct device *const i2s_rx = DEVICE_DT_GET(DT_ALIAS(i2s_rx0));
static K_MUTEX_DEFINE(tx_lock);
static K_MUTEX_DEFINE(encoder_lock);
static struct bt_bap_stream *tx_stream;
static sample_bt_audio_pcm_cb_t pcm_callback;
static void *pcm_user_data;
static lc3_encoder_t encoder;
static uint16_t octets_per_frame;
static uint16_t seq_num;
static uint32_t stream_generation;

/* Keep DMA blocks out of the TX path. tx_lock protects the queue and stream lifetime. */
static int16_t pcm_queue[PCM_QUEUE_DEPTH][CAPTURE_SAMPLES];
static size_t pcm_head;
static size_t pcm_count;
static bool primed;
static size_t pending_sdu;
static K_CONDVAR_DEFINE(tx_ready);

static void capture_lock_take(struct k_mutex *lock)
{
	__maybe_unused int err = k_mutex_lock(lock, K_FOREVER);

	__ASSERT_NO_MSG(err == 0);
}

static void capture_lock_give(struct k_mutex *lock)
{
	__maybe_unused int err = k_mutex_unlock(lock);

	__ASSERT_NO_MSG(err == 0);
}

static void queue_pcm(const int16_t *samples)
{
	int16_t *frame;

	capture_lock_take(&tx_lock);
	if (tx_stream == NULL && pcm_callback == NULL) {
		capture_lock_give(&tx_lock);
		return;
	}

	if (pcm_count == PCM_QUEUE_DEPTH) {
		/* Bound microphone latency when the controller falls behind. */
		pcm_head = (pcm_head + 1U) % PCM_QUEUE_DEPTH;
		pcm_count--;
		LOG_WRN_RATELIMIT("Microphone queue full; dropping oldest frame");
	}

	frame = pcm_queue[(pcm_head + pcm_count) % PCM_QUEUE_DEPTH];
	for (size_t i = 0U; i < CAPTURE_SAMPLES; i++) {
		frame[i] = samples[i * CAPTURE_CHANNELS + MIC_SLOT];
	}

	pcm_count++;
	if (pcm_callback != NULL || (!primed && pcm_count == PCM_PREFILL)) {
		primed = true;
	}
	if (primed && pending_sdu < TX_WINDOW) {
		(void)k_condvar_signal(&tx_ready);
	}
	capture_lock_give(&tx_lock);
}

static void capture_send(uint32_t generation, bool raw_pcm)
{
	NET_BUF_POOL_FIXED_DEFINE(tx_pool, MIN(CONFIG_BT_ISO_TX_BUF_COUNT, TX_WINDOW),
				  BT_ISO_SDU_BUF_SIZE(AUDIO_CAPTURE_MAX_OCTETS),
				  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);
	static int16_t pcm[CAPTURE_SAMPLES];
	struct net_buf *buf = NULL;
	bool have_pcm;
	bool active;
	int err = 0;

	/* Stop and reconfiguration must not wait for controller buffers. */
	if (!raw_pcm) {
		buf = net_buf_alloc(&tx_pool, K_FOREVER);
		if (buf == NULL) {
			LOG_ERR_RATELIMIT("ISO TX buffer allocation failed");
			k_usleep(AUDIO_CAPTURE_FRAME_DURATION_US);
			return;
		}
		net_buf_reserve(buf, BT_ISO_CHAN_SEND_RESERVE);
	}

	capture_lock_take(&encoder_lock);
	capture_lock_take(&tx_lock);
	if (generation != stream_generation ||
	    (raw_pcm ? pcm_callback == NULL : tx_stream == NULL)) {
		capture_lock_give(&tx_lock);
		capture_lock_give(&encoder_lock);
		if (buf != NULL) {
			net_buf_unref(buf);
		}
		return;
	}

	have_pcm = pcm_count > 0U;
	if (have_pcm) {
		memcpy(pcm, pcm_queue[pcm_head], sizeof(pcm));
		pcm_head = (pcm_head + 1U) % PCM_QUEUE_DEPTH;
		pcm_count--;
	}
	if (raw_pcm) {
		primed = pcm_count > 0U;
		capture_lock_give(&tx_lock);
		pcm_callback(pcm, CAPTURE_SAMPLES, pcm_user_data);
		capture_lock_give(&encoder_lock);
		return;
	}
	capture_lock_give(&tx_lock);

	/* Preserve the SDU cadence with an empty SDU during RX recovery. */
	if (have_pcm) {
		err = lc3_encode(encoder, LC3_PCM_FORMAT_S16, pcm, 1, octets_per_frame,
				 net_buf_add(buf, octets_per_frame));
	}

	capture_lock_take(&tx_lock);
	active = tx_stream != NULL && generation == stream_generation;
	if (active && err == 0) {
		err = bt_bap_stream_send(tx_stream, buf, seq_num++);
		if (err >= 0) {
			pending_sdu++;
		}
	}
	capture_lock_give(&tx_lock);
	capture_lock_give(&encoder_lock);
	if (!active || err < 0) {
		net_buf_unref(buf);
	}
	if (err < 0) {
		LOG_WRN_RATELIMIT("Microphone LC3/ISO TX failed: %d", err);
		k_usleep(AUDIO_CAPTURE_FRAME_DURATION_US);
	}
}

static void tx_thread_fn(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		uint32_t generation;
		bool raw_pcm;

		/* HCI can release a buffer before the controller completes its SDU. */
		capture_lock_take(&tx_lock);
		/* Reserve the third slot for real PCM, even immediately after prefill. */
		while (!primed || pending_sdu == TX_WINDOW ||
		       (pending_sdu >= PCM_PREFILL && pcm_count == 0U)) {
			__maybe_unused int err = k_condvar_wait(&tx_ready, &tx_lock, K_FOREVER);

			__ASSERT_NO_MSG(err == 0);
		}
		generation = stream_generation;
		raw_pcm = pcm_callback != NULL;
		capture_lock_give(&tx_lock);

		capture_send(generation, raw_pcm);
	}
}

static void restart_rx(void)
{
	int err;

	/* PREPARE leaves RX ready. Retry START before returning to reads. */
	do {
		err = i2s_trigger(i2s_rx, I2S_DIR_RX, I2S_TRIGGER_START);
		if (err != 0) {
			LOG_ERR_RATELIMIT("I2S RX START failed: %d", err);
			k_usleep(AUDIO_CAPTURE_FRAME_DURATION_US);
		}
	} while (err != 0);
}

static void capture_thread_fn(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		void *block;
		size_t size;
		int err = i2s_read(i2s_rx, &block, &size);

		if (err != 0) {
			LOG_ERR_RATELIMIT("I2S capture failed: %d", err);
			if (err == -EIO) {
				err = i2s_trigger(i2s_rx, I2S_DIR_RX, I2S_TRIGGER_PREPARE);
				if (err == 0) {
					restart_rx();
					continue;
				}

				LOG_ERR_RATELIMIT("I2S RX PREPARE failed: %d", err);
			}
			k_usleep(AUDIO_CAPTURE_FRAME_DURATION_US);
			continue;
		}

		if (size == CAPTURE_BLOCK_SIZE) {
			queue_pcm(block);
		} else {
			LOG_ERR_RATELIMIT("Unexpected capture block size: %zu", size);
		}
		k_mem_slab_free(&capture_slab, block);
	}
}

static int configure_codec(const struct i2s_config *rx_cfg)
{
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_BIDIRECTIONAL)) {
		const struct sample_bt_audio_pcm_sink_cfg sink_cfg = {
			.sample_rate_hz = rx_cfg->frame_clk_freq,
			.frame_duration_us = AUDIO_CAPTURE_FRAME_DURATION_US,
			.channels = rx_cfg->channels,
			.bits = rx_cfg->word_size,
			.block_bytes = rx_cfg->block_size,
		};

		return sample_bt_audio_pcm_sink_configure(&sink_cfg);
	}

	const struct device *codec = DEVICE_DT_GET(DT_NODELABEL(audio_codec));
	struct audio_codec_cfg cfg = {
		.dai_route = AUDIO_ROUTE_CAPTURE,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s = *rx_cfg,
	};

	if (!device_is_ready(codec)) {
		return -ENODEV;
	}

	cfg.dai_cfg.i2s.options = I2S_OPT_FRAME_CLK_CONTROLLER | I2S_OPT_BIT_CLK_CONTROLLER;
	return audio_codec_configure(codec, &cfg);
}

static int init_capture(void)
{
	static bool initialized;
	static K_THREAD_STACK_DEFINE(capture_stack, CONFIG_SAMPLE_BT_AUDIO_CAPTURE_STACK_SIZE);
	static K_THREAD_STACK_DEFINE(tx_stack, CONFIG_SAMPLE_BT_AUDIO_CAPTURE_TX_STACK_SIZE);
	static struct k_thread capture_thread;
	static struct k_thread tx_thread;
	const struct i2s_config rx_cfg = {
		.word_size = CAPTURE_SAMPLE_BITS,
		.channels = CAPTURE_CHANNELS,
		.format = I2S_FMT_DATA_FORMAT_I2S,
		.options = I2S_OPT_FRAME_CLK_TARGET | I2S_OPT_BIT_CLK_TARGET,
		.frame_clk_freq = CAPTURE_RATE_HZ,
		.mem_slab = &capture_slab,
		.block_size = CAPTURE_BLOCK_SIZE,
		.timeout = MSEC_PER_SEC,
	};
	int err;

	if (!device_is_ready(i2s_rx)) {
		return -ENODEV;
	}

	err = configure_codec(&rx_cfg);
	if (err != 0 || initialized) {
		return err;
	}

	err = i2s_configure(i2s_rx, I2S_DIR_RX, &rx_cfg);
	if (err != 0) {
		return err;
	}

	err = i2s_trigger(i2s_rx, I2S_DIR_RX, I2S_TRIGGER_START);
	if (err != 0) {
		return err;
	}

	(void)k_thread_create(&capture_thread, capture_stack, K_THREAD_STACK_SIZEOF(capture_stack),
			      capture_thread_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(6), 0, K_NO_WAIT);
	(void)k_thread_create(&tx_thread, tx_stack, K_THREAD_STACK_SIZEOF(tx_stack), tx_thread_fn,
			      NULL, NULL, NULL, K_PRIO_PREEMPT(7), 0, K_NO_WAIT);
	initialized = true;
	LOG_INF("Mono microphone on I2S slot %d", MIC_SLOT);
	return 0;
}

int sample_bt_audio_capture_init(void)
{
	static K_MUTEX_DEFINE(init_lock);
	int err;

	capture_lock_take(&init_lock);
	err = init_capture();
	capture_lock_give(&init_lock);
	return err;
}

int sample_bt_audio_capture_configure(const struct bt_audio_codec_cfg *codec_cfg)
{
	static lc3_encoder_mem_48k_t encoder_memory;
	enum bt_audio_location allocation;
	int freq = bt_audio_codec_cfg_get_freq(codec_cfg);
	int frequency = bt_audio_codec_cfg_freq_to_freq_hz(freq);
	int octets = bt_audio_codec_cfg_get_octets_per_frame(codec_cfg);

	if (codec_cfg->id != BT_HCI_CODING_FORMAT_LC3 ||
	    !LC3_CHECK_SR_HZ(frequency) || (AUDIO_CAPTURE_FREQS & BIT(freq - 1)) == 0U ||
	    bt_audio_codec_cfg_get_frame_dur(codec_cfg) != BT_AUDIO_CODEC_CFG_DURATION_10 ||
	    bt_audio_codec_cfg_get_frame_blocks_per_sdu(codec_cfg, true) !=
		    AUDIO_CAPTURE_FRAMES_PER_SDU ||
	    bt_audio_codec_cfg_get_chan_allocation(codec_cfg, &allocation, true) != 0 ||
	    bt_audio_get_chan_count(allocation) != AUDIO_CAPTURE_CHANNELS ||
	    octets < (int)AUDIO_CAPTURE_MIN_OCTETS || octets > (int)AUDIO_CAPTURE_MAX_OCTETS) {
		return -ENOTSUP;
	}

	capture_lock_take(&encoder_lock);
	capture_lock_take(&tx_lock);
	if (tx_stream != NULL || pcm_callback != NULL) {
		capture_lock_give(&tx_lock);
		capture_lock_give(&encoder_lock);
		return -EBUSY;
	}
	encoder = lc3_setup_encoder(AUDIO_CAPTURE_FRAME_DURATION_US, frequency, CAPTURE_RATE_HZ,
				    &encoder_memory);
	if (encoder == NULL) {
		capture_lock_give(&tx_lock);
		capture_lock_give(&encoder_lock);
		return -EINVAL;
	}
	octets_per_frame = (uint16_t)octets;
	capture_lock_give(&tx_lock);
	capture_lock_give(&encoder_lock);
	return 0;
}

enum bt_bap_ascs_reason sample_bt_audio_capture_check_qos(const struct bt_bap_qos_cfg *qos,
							int octets)
{
	if (qos == NULL || qos->interval != AUDIO_CAPTURE_FRAME_DURATION_US) {
		return BT_BAP_ASCS_REASON_INTERVAL;
	}

	if (octets <= 0 || (int)qos->sdu < octets) {
		return BT_BAP_ASCS_REASON_SDU;
	}

	return BT_BAP_ASCS_REASON_NONE;
}

void sample_bt_audio_capture_start(struct bt_bap_stream *stream)
{
	capture_lock_take(&tx_lock);
	if (tx_stream != NULL || pcm_callback != NULL) {
		LOG_ERR("Microphone source is already active");
		capture_lock_give(&tx_lock);
		return;
	}
	if (encoder != NULL &&
	    sample_bt_audio_capture_check_qos(stream->qos, octets_per_frame) ==
		    BT_BAP_ASCS_REASON_NONE) {
		tx_stream = stream;
		stream_generation++;
		seq_num = 0U;
	} else {
		LOG_ERR("Invalid microphone codec or QoS configuration");
	}
	capture_lock_give(&tx_lock);
}

int sample_bt_audio_capture_start_pcm(sample_bt_audio_pcm_cb_t callback, void *user_data)
{
	int err = 0;

	if (callback == NULL) {
		return -EINVAL;
	}

	capture_lock_take(&tx_lock);
	if (tx_stream != NULL || pcm_callback != NULL) {
		err = -EBUSY;
	} else {
		stream_generation++;
		pcm_callback = callback;
		pcm_user_data = user_data;
	}
	capture_lock_give(&tx_lock);
	return err;
}

void sample_bt_audio_capture_stop_pcm(void *user_data)
{
	capture_lock_take(&encoder_lock);
	capture_lock_take(&tx_lock);
	if (pcm_callback != NULL && pcm_user_data == user_data) {
		pcm_callback = NULL;
		pcm_user_data = NULL;
		pcm_count = 0U;
		primed = false;
	}
	capture_lock_give(&tx_lock);
	capture_lock_give(&encoder_lock);
}

void sample_bt_audio_capture_sent(struct bt_bap_stream *stream)
{
	capture_lock_take(&tx_lock);
	if (tx_stream == stream && pending_sdu > 0U) {
		pending_sdu--;
		(void)k_condvar_signal(&tx_ready);
	}
	capture_lock_give(&tx_lock);
}

void sample_bt_audio_capture_stop(struct bt_bap_stream *stream)
{
	capture_lock_take(&tx_lock);
	if (tx_stream == stream) {
		tx_stream = NULL;
		pcm_count = 0U;
		primed = false;
		pending_sdu = 0U;
	}
	capture_lock_give(&tx_lock);
}
