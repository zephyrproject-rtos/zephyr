/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/classic/a2dp.h>
#include <zephyr/bluetooth/classic/a2dp_codec_sbc.h>
#include <zephyr/bluetooth/sbc.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/atomic.h>

#include <audio_capture.h>
#include <pcm_sink.h>

#include "a2dp_audio.h"

LOG_MODULE_REGISTER(a2dp_shell_audio, LOG_LEVEL_INF);

#define A2DP_PCM_RATE_HZ            48000U
#define A2DP_PCM_CHANNELS           2U
#define A2DP_PCM_SAMPLES_PER_BLOCK  (A2DP_PCM_RATE_HZ / 100U)
#define A2DP_PCM_BLOCK_SAMPLES      (A2DP_PCM_SAMPLES_PER_BLOCK * A2DP_PCM_CHANNELS)
#define A2DP_PCM_BLOCK_BYTES        (A2DP_PCM_BLOCK_SAMPLES * sizeof(int16_t))
#define A2DP_SBC_MAX_PCM_BYTES      (16U * 8U * A2DP_PCM_CHANNELS * sizeof(int16_t))
#define A2DP_RX_QUEUE_DEPTH         32U
/* The frame count field of the SBC media header is 4 bits wide */
#define A2DP_SBC_MAX_FRAMES_PER_PDU 15U
/* Decoded blocks held before the I2S transmitter starts. Sources send media in bursts tens
 * of milliseconds apart and page or inquiry scans pause the link, so 120 ms are buffered.
 * Writing them blocks while the I2S queue is full, and the rest stays in a2dp_rx_queue.
 */
#define A2DP_PREBUFFER_BLOCKS       12U

struct a2dp_rx_item {
	struct bt_a2dp_stream *stream;
	struct net_buf *buf;
};

static struct bt_a2dp_stream *sink_stream;
static struct bt_a2dp_stream *source_stream;
static bool sink_running;
static bool sink_i2s_started;
static size_t sink_blocks_ready;
static int16_t sink_blocks[A2DP_PREBUFFER_BLOCKS][A2DP_PCM_BLOCK_SAMPLES];
static atomic_t source_running;
static bool audio_ready;
static bool audio_hw_ready;
static struct sbc_decoder decoder;
static struct sbc_encoder encoder;
static uint8_t channel_count;
static uint32_t sink_input_rate;
static uint32_t sink_resample_phase;
static int16_t sink_previous[A2DP_PCM_CHANNELS];
static bool sink_previous_valid;
static uint16_t pcm_samples_per_frame;
static uint16_t encoded_frame_size;
static uint16_t source_sequence;
static uint32_t source_timestamp;
static size_t pcm_samples_in_block;
static int16_t source_frame[16U * 8U * A2DP_PCM_CHANNELS];
static size_t source_samples_in_frame;
static K_MUTEX_DEFINE(sink_lock);
K_MSGQ_DEFINE(a2dp_rx_queue, sizeof(struct a2dp_rx_item), A2DP_RX_QUEUE_DEPTH, 4);
NET_BUF_POOL_DEFINE(a2dp_audio_tx_pool, CONFIG_BT_MAX_CONN,
		    BT_L2CAP_BUF_SIZE(CONFIG_BT_L2CAP_TX_MTU), CONFIG_BT_CONN_TX_USER_DATA_SIZE,
		    NULL);
/* The host reuses the media buffer once recv returns, so the decode thread gets a copy */
NET_BUF_POOL_FIXED_DEFINE(a2dp_audio_rx_pool, A2DP_RX_QUEUE_DEPTH + 1U, BT_L2CAP_RX_MTU, 0, NULL);

static int configure_audio(struct bt_a2dp_stream *stream)
{
	struct bt_a2dp_codec_sbc_params *sbc;
	uint32_t frequency;
	struct sample_bt_audio_pcm_sink_cfg pcm_cfg = {
		.sample_rate_hz = A2DP_PCM_RATE_HZ,
		.frame_duration_us = 10000U,
		.channels = A2DP_PCM_CHANNELS,
		.bits = 16U,
		.block_bytes = A2DP_PCM_BLOCK_BYTES,
	};
	int err;

	if (stream == NULL || stream->local_ep == NULL) {
		return -EINVAL;
	}
	sbc = (struct bt_a2dp_codec_sbc_params *)stream->codec_config.codec_ie;
	frequency = bt_a2dp_sbc_get_sampling_frequency(sbc);
	if ((frequency != A2DP_PCM_RATE_HZ &&
	     (frequency != 44100U || stream->local_ep->sep.sep_info.tsep == BT_AVDTP_SOURCE)) ||
	    bt_a2dp_sbc_get_channel_num(sbc) != A2DP_PCM_CHANNELS) {
		if (stream->local_ep->sep.sep_info.tsep == BT_AVDTP_SOURCE) {
			source_stream = NULL;
		} else {
			k_mutex_lock(&sink_lock, K_FOREVER);
			sink_stream = NULL;
			k_mutex_unlock(&sink_lock);
		}
		return -ENOTSUP;
	}

	if (!audio_hw_ready) {
		err = sample_bt_audio_pcm_sink_init();
		if (err != 0) {
			return err;
		}
		err = audio_capture_init();
		if (err != 0) {
			return err;
		}
		audio_hw_ready = true;
	}
	err = sample_bt_audio_pcm_sink_configure(&pcm_cfg);
	if (err != 0) {
		return err;
	}
	err = sbc_setup_decoder(&decoder);
	if (err != 0) {
		return err;
	}

	channel_count = A2DP_PCM_CHANNELS;
	pcm_samples_per_frame =
		(uint16_t)(bt_a2dp_sbc_get_block_length(sbc) * bt_a2dp_sbc_get_subband_num(sbc));
	if (pcm_samples_per_frame == 0U || pcm_samples_per_frame > (16U * 8U)) {
		return -ENOTSUP;
	}

	if (stream->local_ep->sep.sep_info.tsep == BT_AVDTP_SOURCE) {
		struct sbc_encoder_init_param param = {
			.bit_rate = 328000U,
			.samp_freq = A2DP_PCM_RATE_HZ,
			.blk_len = bt_a2dp_sbc_get_block_length(sbc),
			.subband = bt_a2dp_sbc_get_subband_num(sbc),
			.alloc_mthd = bt_a2dp_sbc_get_allocation_method(sbc),
			.ch_mode = bt_a2dp_sbc_get_channel_mode(sbc),
			.ch_num = A2DP_PCM_CHANNELS,
			.min_bitpool = sbc->min_bitpool,
			.max_bitpool = sbc->max_bitpool,
		};
		int frame_size;

		err = sbc_setup_encoder(&encoder, &param);
		if (err != 0) {
			return err;
		}
		frame_size = sbc_frame_encoded_bytes(&encoder);
		if (frame_size <= 0 || frame_size > UINT16_MAX) {
			return -EINVAL;
		}
		encoded_frame_size = (uint16_t)frame_size;
		source_stream = stream;
		source_samples_in_frame = 0U;
		source_sequence = 0U;
		source_timestamp = 0U;
	} else {
		k_mutex_lock(&sink_lock, K_FOREVER);
		sink_stream = stream;
		sink_input_rate = frequency;
		sink_previous_valid = false;
		sink_resample_phase = 0U;
		pcm_samples_in_block = 0U;
		k_mutex_unlock(&sink_lock);
		LOG_INF("A2DP sink: %u Hz SBC; 48000 Hz I2S", frequency);
	}
	audio_ready = true;
	return 0;
}

static void source_pdu_send(struct bt_a2dp_stream *stream, struct net_buf *buf, uint8_t *sbc_hdr,
			    uint8_t frame_count)
{
	*sbc_hdr = (uint8_t)BT_A2DP_SBC_MEDIA_HDR_ENCODE(frame_count, 0U, 0U, 0U);
	if (bt_a2dp_stream_send(stream, buf, source_sequence, source_timestamp) != 0) {
		net_buf_unref(buf);
		LOG_WRN_RATELIMIT("A2DP microphone packet send failed");
	}
	source_sequence++;
	source_timestamp += (uint32_t)frame_count * pcm_samples_per_frame;
}

static bool source_pdu_has_room(struct bt_a2dp_stream *stream, const struct net_buf *buf,
				uint8_t frame_count)
{
	const uint32_t len = buf->len + encoded_frame_size;

	return frame_count < A2DP_SBC_MAX_FRAMES_PER_PDU &&
	       encoded_frame_size <= net_buf_tailroom(buf) && len <= bt_a2dp_get_mtu(stream);
}

static void source_pcm_received(const int16_t *samples, size_t frames, void *user_data)
{
	struct bt_a2dp_stream *stream = user_data;
	const size_t mic_slot = IS_ENABLED(CONFIG_SAMPLE_TMAP_AUDIO_CAPTURE_HEADSET_MIC) ? 0U : 1U;
	struct net_buf *buf = NULL;
	uint8_t *sbc_hdr = NULL;
	uint8_t frame_count = 0U;

	if (atomic_get(&source_running) == 0 || stream != source_stream) {
		return;
	}

	for (size_t i = 0U; i < frames; i++) {
		const int16_t mic_sample = samples[i * A2DP_PCM_CHANNELS + mic_slot];
		uint32_t encoded_size;

		source_frame[source_samples_in_frame * A2DP_PCM_CHANNELS] = mic_sample;
		source_frame[source_samples_in_frame * A2DP_PCM_CHANNELS + 1U] = mic_sample;
		source_samples_in_frame++;
		if (source_samples_in_frame < pcm_samples_per_frame) {
			continue;
		}
		source_samples_in_frame = 0U;

		if (buf != NULL && !source_pdu_has_room(stream, buf, frame_count)) {
			source_pdu_send(stream, buf, sbc_hdr, frame_count);
			buf = NULL;
		}
		if (buf == NULL) {
			buf = bt_a2dp_stream_create_pdu(&a2dp_audio_tx_pool, K_NO_WAIT);
			if (buf == NULL) {
				LOG_WRN_RATELIMIT("No A2DP TX buffer; dropping microphone frame");
				source_timestamp += pcm_samples_per_frame;
				continue;
			}
			sbc_hdr = net_buf_add(buf, 1U);
			frame_count = 0U;
			if (!source_pdu_has_room(stream, buf, frame_count)) {
				net_buf_unref(buf);
				buf = NULL;
				LOG_WRN_RATELIMIT("A2DP MTU too small for an SBC frame");
				source_timestamp += pcm_samples_per_frame;
				continue;
			}
		}

		encoded_size = sbc_encode(&encoder, source_frame, net_buf_tail(buf));
		if (encoded_size == 0U || encoded_size > net_buf_tailroom(buf)) {
			LOG_WRN_RATELIMIT("SBC encoding failed");
			source_timestamp += pcm_samples_per_frame;
			continue;
		}
		net_buf_add(buf, encoded_size);
		frame_count++;
	}

	if (buf != NULL) {
		if (frame_count > 0U) {
			source_pdu_send(stream, buf, sbc_hdr, frame_count);
		} else {
			net_buf_unref(buf);
		}
	}
}

static int start_audio(struct bt_a2dp_stream *stream)
{
	int err;

	if (!audio_ready || stream == NULL || stream->local_ep == NULL) {
		return -EACCES;
	}
	if (stream->local_ep->sep.sep_info.tsep == BT_AVDTP_SOURCE) {
		if (stream != source_stream) {
			return -ENOTSUP;
		}
		err = audio_capture_start_pcm(source_pcm_received, stream);
		if (err == 0) {
			atomic_set(&source_running, 1);
		}
		return err;
	}
	if (stream != sink_stream) {
		return -ENOTSUP;
	}
	/* The decode thread starts the sink once A2DP_PREBUFFER_BLOCKS are decoded */
	k_mutex_lock(&sink_lock, K_FOREVER);
	sink_running = true;
	sink_i2s_started = false;
	sink_blocks_ready = 0U;
	pcm_samples_in_block = 0U;
	sink_previous_valid = false;
	sink_resample_phase = 0U;
	k_mutex_unlock(&sink_lock);
	return 0;
}

static void stop_audio(struct bt_a2dp_stream *stream)
{
	if (stream == NULL || stream->local_ep == NULL) {
		return;
	}
	if (stream->local_ep->sep.sep_info.tsep == BT_AVDTP_SOURCE) {
		audio_capture_stop_pcm(stream);
		atomic_set(&source_running, 0);
		source_samples_in_frame = 0U;
	} else {
		bool i2s_started;

		k_mutex_lock(&sink_lock, K_FOREVER);
		sink_running = false;
		i2s_started = sink_i2s_started;
		sink_i2s_started = false;
		k_mutex_unlock(&sink_lock);
		if (i2s_started) {
			sample_bt_audio_pcm_sink_stop();
		}
	}
}

static void release_audio(struct bt_a2dp_stream *stream)
{
	stop_audio(stream);
	if (stream == sink_stream) {
		k_mutex_lock(&sink_lock, K_FOREVER);
		sink_stream = NULL;
		k_mutex_unlock(&sink_lock);
	}
	if (stream == source_stream) {
		source_stream = NULL;
	}
}

static void receive_audio(struct bt_a2dp_stream *stream, struct net_buf *buf, uint16_t seq_num,
			  uint32_t timestamp)
{
	struct a2dp_rx_item item = {.stream = stream};

	ARG_UNUSED(seq_num);
	ARG_UNUSED(timestamp);
	item.buf = net_buf_alloc(&a2dp_audio_rx_pool, K_NO_WAIT);
	if (item.buf == NULL) {
		LOG_WRN_RATELIMIT("No A2DP receive buffer; dropping packet");
		return;
	}
	if (buf->len > net_buf_tailroom(item.buf)) {
		net_buf_unref(item.buf);
		LOG_WRN_RATELIMIT("A2DP media packet too long; dropping it");
		return;
	}
	net_buf_add_mem(item.buf, buf->data, buf->len);
	if (k_msgq_put(&a2dp_rx_queue, &item, K_NO_WAIT) != 0) {
		net_buf_unref(item.buf);
		LOG_WRN_RATELIMIT("A2DP receive queue full; dropping packet");
	}
}

static int sink_block_done(void)
{
	int err;

	if (sink_i2s_started) {
		err = sample_bt_audio_pcm_sink_write(sink_blocks[0], A2DP_PCM_BLOCK_BYTES);
		if (err != -EIO) {
			return err;
		}
		/* The transmitter ran dry and stopped. Keep the block as the first one of
		 * the next prebuffer, the sink start recovers the transmitter.
		 */
		LOG_WRN_RATELIMIT("A2DP playback underrun; buffering again");
		sink_i2s_started = false;
	}

	sink_blocks_ready++;
	if (sink_blocks_ready < A2DP_PREBUFFER_BLOCKS) {
		return 0;
	}

	err = sample_bt_audio_pcm_sink_start();
	if (err != 0) {
		return err;
	}
	sink_i2s_started = true;
	for (size_t i = 0U; i < sink_blocks_ready; i++) {
		err = sample_bt_audio_pcm_sink_write(sink_blocks[i], A2DP_PCM_BLOCK_BYTES);
		if (err != 0) {
			return err;
		}
	}
	sink_blocks_ready = 0U;
	LOG_INF("A2DP playback started");
	return 0;
}

static int sink_play_pcm(const int16_t *decoded, size_t samples)
{
	for (size_t i = 0U; i < samples; i++) {
		int16_t *block = sink_blocks[sink_blocks_ready];

		block[pcm_samples_in_block * channel_count] = decoded[i * channel_count];
		block[pcm_samples_in_block * channel_count + 1U] = decoded[i * channel_count + 1U];
		pcm_samples_in_block++;
		if (pcm_samples_in_block == A2DP_PCM_SAMPLES_PER_BLOCK) {
			int err;

			pcm_samples_in_block = 0U;
			err = sink_block_done();
			if (err != 0) {
				return err;
			}
		}
	}

	return 0;
}

/* Keep the shared playback/capture clock at 48 kHz. Linear interpolation is
 * intended for sampling-rate compatibility testing, not high-fidelity conversion.
 */
static int sink_play(const int16_t *decoded, size_t samples)
{
	if (sink_input_rate == A2DP_PCM_RATE_HZ) {
		return sink_play_pcm(decoded, samples);
	}

	for (size_t i = 0U; i < samples; i++) {
		const int16_t *current = &decoded[i * A2DP_PCM_CHANNELS];
		int err;

		if (!sink_previous_valid) {
			for (size_t ch = 0U; ch < A2DP_PCM_CHANNELS; ch++) {
				sink_previous[ch] = current[ch];
			}
			sink_previous_valid = true;
			sink_resample_phase = sink_input_rate;
			err = sink_play_pcm(current, 1U);
			if (err != 0) {
				return err;
			}
			continue;
		}

		while (sink_resample_phase <= A2DP_PCM_RATE_HZ) {
			int16_t output[A2DP_PCM_CHANNELS];

			for (size_t ch = 0U; ch < A2DP_PCM_CHANNELS; ch++) {
				int64_t delta = (int32_t)current[ch] - sink_previous[ch];

				output[ch] = (int16_t)(sink_previous[ch] +
					(delta * sink_resample_phase) / A2DP_PCM_RATE_HZ);
			}
			err = sink_play_pcm(output, 1U);
			if (err != 0) {
				return err;
			}
			sink_resample_phase += sink_input_rate;
		}
		sink_resample_phase -= A2DP_PCM_RATE_HZ;
		for (size_t ch = 0U; ch < A2DP_PCM_CHANNELS; ch++) {
			sink_previous[ch] = current[ch];
		}
	}

	return 0;
}

static void a2dp_decode_thread(void *arg1, void *arg2, void *arg3)
{
	static int16_t decoded[A2DP_SBC_MAX_PCM_BYTES / sizeof(int16_t)];
	struct a2dp_rx_item item;

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);
	while (true) {
		if (k_msgq_get(&a2dp_rx_queue, &item, K_FOREVER) != 0) {
			continue;
		}
		k_mutex_lock(&sink_lock, K_FOREVER);
		if (item.stream == sink_stream && sink_running && item.buf->len > 1U) {
			const uint8_t header = net_buf_pull_u8(item.buf);
			uint8_t frame_count = BT_A2DP_SBC_MEDIA_HDR_NUM_FRAMES_GET(header);
			const void *input = item.buf->data;
			uint32_t input_size = item.buf->len;

			while (frame_count-- > 0U) {
				uint32_t decoded_size = sizeof(decoded);
				int err;

				if (!sink_running) {
					break;
				}
				err = sbc_decode(&decoder, &input, &input_size, decoded,
						 &decoded_size);

				if (err != 0 ||
				    decoded_size % (channel_count * sizeof(int16_t)) != 0U) {
					LOG_WRN_RATELIMIT("SBC decoding failed: %d", err);
					break;
				}
				err = sink_play(decoded,
						decoded_size / (channel_count * sizeof(int16_t)));
				if (err != 0) {
					LOG_ERR("A2DP playback failed: %d", err);
					sink_running = false;
				}
			}
		}
		k_mutex_unlock(&sink_lock);
		net_buf_unref(item.buf);
	}
}

K_THREAD_DEFINE(a2dp_decode_thread_id, 4096U, a2dp_decode_thread, NULL, NULL, NULL,
		K_PRIO_PREEMPT(7), 0, 0);

BT_A2DP_SBC_EP_CFG_DEFAULT(a2dp_shell_audio_sbc_cfg,
			 A2DP_SBC_SAMP_FREQ_44100 | A2DP_SBC_SAMP_FREQ_48000);

static const struct bt_shell_a2dp_audio_ops audio_ops = {
	.sbc_freq_ch_mode = A2DP_SBC_SAMP_FREQ_44100 | A2DP_SBC_SAMP_FREQ_48000 |
			    A2DP_SBC_CH_MODE_STEREO |
			    A2DP_SBC_CH_MODE_JOINT | A2DP_SBC_CH_MODE_DUAL,
	.sbc_cfg = &a2dp_shell_audio_sbc_cfg,
	.configure = configure_audio,
	.start = start_audio,
	.stop = stop_audio,
	.release = release_audio,
	.recv = receive_audio,
};

static int register_audio_ops(void)
{
	return bt_shell_a2dp_audio_register(&audio_ops);
}

SYS_INIT(register_audio_ops, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
