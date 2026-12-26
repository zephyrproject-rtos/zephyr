/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_CAPTURE_H_
#define ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_CAPTURE_H_

#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/audio/lc3.h>

#define AUDIO_CAPTURE_FREQS (BT_AUDIO_CODEC_CAP_FREQ_8KHZ | BT_AUDIO_CODEC_CAP_FREQ_16KHZ | \
			     BT_AUDIO_CODEC_CAP_FREQ_24KHZ | BT_AUDIO_CODEC_CAP_FREQ_32KHZ | \
			     BT_AUDIO_CODEC_CAP_FREQ_48KHZ)
#define AUDIO_CAPTURE_CHANNELS 1U
#define AUDIO_CAPTURE_FRAMES_PER_SDU 1
#define AUDIO_CAPTURE_FRAME_DURATION_US 10000U
#define AUDIO_CAPTURE_MIN_OCTETS 30U
#define AUDIO_CAPTURE_MAX_OCTETS 155U

#define SAMPLE_BT_AUDIO_CAPTURE_CAP(context)                                                    \
	BT_AUDIO_CODEC_CAP_LC3(AUDIO_CAPTURE_FREQS, BT_AUDIO_CODEC_CAP_DURATION_10,             \
			       BT_AUDIO_CODEC_CAP_CHAN_COUNT_SUPPORT(AUDIO_CAPTURE_CHANNELS),  \
			       AUDIO_CAPTURE_MIN_OCTETS, AUDIO_CAPTURE_MAX_OCTETS,              \
			       AUDIO_CAPTURE_FRAMES_PER_SDU, context)

/** @brief Start continuous PCM capture, discarding blocks while no stream is active.
 *  @retval 0 Capture started.
 *  @retval -ENODEV Input device or codec unavailable.
 *  @return Other negative errno from the codec or I2S driver.
 */
int sample_bt_audio_capture_init(void);

/** @brief Configure the mono LC3 encoder.
 *  @param codec_cfg Negotiated codec configuration.
 *  @retval 0 Encoder configured.
 *  @retval -ENOTSUP Unsupported codec configuration.
 *  @retval -EBUSY A stream is active.
 *  @retval -EINVAL Encoder setup failed.
 */
int sample_bt_audio_capture_configure(const struct bt_audio_codec_cfg *codec_cfg);

/**
 * @brief Check whether the source QoS can carry one encoded microphone frame.
 *
 * @param qos Proposed source QoS.
 * @param octets Negotiated frame size or a negative codec lookup error.
 *
 * @retval BT_BAP_ASCS_REASON_NONE Supported QoS.
 * @retval BT_BAP_ASCS_REASON_INTERVAL Missing QoS or incompatible interval.
 * @retval BT_BAP_ASCS_REASON_SDU Invalid frame size or insufficient SDU size.
 */
enum bt_bap_ascs_reason sample_bt_audio_capture_check_qos(const struct bt_bap_qos_cfg *qos,
							int octets);

/** @brief Start sending microphone frames.
 *  @param stream Configured BAP source stream.
 */
void sample_bt_audio_capture_start(struct bt_bap_stream *stream);

/**
 * @brief Return a transmit credit from the BAP stream sent callback.
 *
 * @param stream Stream whose controller completed an SDU.
 */
void sample_bt_audio_capture_sent(struct bt_bap_stream *stream);

/** @brief Stop sending microphone frames.
 *  @param stream BAP source stream to detach.
 */
void sample_bt_audio_capture_stop(struct bt_bap_stream *stream);

/** Receive one 10 ms block of mono 48 kHz PCM on the TX thread. */
typedef void (*sample_bt_audio_pcm_cb_t)(const int16_t *samples, size_t count, void *user_data);

/**
 * @brief Deliver microphone samples to an external encoder instead of LC3.
 * @param callback Consumer of each block, valid only for the duration of the call.
 * @param user_data Consumer context.
 * @retval 0 Capture enabled.
 * @retval -EINVAL Missing callback.
 * @retval -EBUSY Another consumer is active.
 */
int sample_bt_audio_capture_start_pcm(sample_bt_audio_pcm_cb_t callback, void *user_data);

/**
 * @brief Stop PCM delivery and wait for an active callback to finish.
 * @param user_data Consumer context passed at start.
 */
void sample_bt_audio_capture_stop_pcm(void *user_data);

#endif /* ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_CAPTURE_H_ */
