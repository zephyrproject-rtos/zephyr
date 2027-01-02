/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <lc3.h>

#include <lc3_encode.h>

static lc3_encoder_t encoder;

int sample_bt_audio_lc3_encode_setup(uint32_t freq_hz, uint32_t frame_duration_us,
				     uint32_t pcm_freq_hz)
{
	static lc3_encoder_mem_48k_t memory;

	if (!LC3_CHECK_SR_HZ(freq_hz) || !LC3_CHECK_SR_HZ(pcm_freq_hz) ||
	    pcm_freq_hz < freq_hz || pcm_freq_hz > 48000U) {
		return -ENOTSUP;
	}

	encoder = lc3_setup_encoder((int)frame_duration_us, (int)freq_hz, (int)pcm_freq_hz,
				    &memory);
	return encoder == NULL ? -EINVAL : 0;
}

int sample_bt_audio_lc3_encode(const int16_t *pcm, uint16_t octets_per_frame, struct net_buf *buf)
{
	int err = lc3_encode(encoder, LC3_PCM_FORMAT_S16, pcm, 1, octets_per_frame,
			     net_buf_tail(buf));

	if (err != 0) {
		return -EINVAL;
	}

	(void)net_buf_add(buf, octets_per_frame);
	return 0;
}
