/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_CAPTURE_H_
#define ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_CAPTURE_H_

#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/audio/lc3.h>

#define AUDIO_CAPTURE_CHANNELS 1U
#define AUDIO_CAPTURE_FRAMES_PER_SDU 1U
#define AUDIO_CAPTURE_FRAME_DURATION_US 10000U
#define AUDIO_CAPTURE_MIN_OCTETS 30U
#define AUDIO_CAPTURE_MAX_OCTETS 155U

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

/** @brief Discard outstanding credits when the CIS disconnects or the stream is released.
 *  @param stream Stream that no longer has a transmit path.
 */
void sample_bt_audio_capture_reset(struct bt_bap_stream *stream);

#endif /* ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_CAPTURE_H_ */
