/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_LC3_ENCODE_H_
#define ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_LC3_ENCODE_H_

#include <stdint.h>
#include <zephyr/net_buf.h>

/**
 * @brief Configure the mono LC3 encoder.
 *
 * @param freq_hz Negotiated LC3 sample rate.
 * @param frame_duration_us Duration of one LC3 frame.
 * @param pcm_freq_hz Input PCM rate, at least the negotiated LC3 rate.
 * @retval 0 Encoder ready.
 * @retval -ENOTSUP Unsupported sample rate.
 * @retval -EINVAL Invalid encoder configuration.
 */
int sample_bt_audio_lc3_encode_setup(uint32_t freq_hz, uint32_t frame_duration_us,
				     uint32_t pcm_freq_hz);

/**
 * @brief Append one encoded mono frame to an SDU.
 *
 * @param pcm Packed signed 16-bit mono samples.
 * @param octets_per_frame Negotiated frame size.
 * @param buf SDU buffer with room for one frame.
 * @retval 0 Frame encoded.
 * @retval -EINVAL Encoding failed.
 */
int sample_bt_audio_lc3_encode(const int16_t *pcm, uint16_t octets_per_frame, struct net_buf *buf);

#endif /* ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_LC3_ENCODE_H_ */
