/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_HOST_CLASSIC_SHELL_A2DP_AUDIO_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_HOST_CLASSIC_SHELL_A2DP_AUDIO_H_

#include <zephyr/bluetooth/classic/a2dp.h>
#include <zephyr/net_buf.h>

struct bt_shell_a2dp_audio_ops {
	/* A2DP_SBC_SAMP_FREQ_* and A2DP_SBC_CH_MODE_* bits kept in the local SBC capabilities */
	uint8_t sbc_freq_ch_mode;
	/* SBC configuration used by a2dp configure and a2dp reconfigure */
	struct bt_a2dp_codec_cfg *sbc_cfg;
	int (*configure)(struct bt_a2dp_stream *stream);
	int (*start)(struct bt_a2dp_stream *stream);
	void (*stop)(struct bt_a2dp_stream *stream);
	void (*release)(struct bt_a2dp_stream *stream);
	void (*recv)(struct bt_a2dp_stream *stream, struct net_buf *buf, uint16_t seq_num,
		     uint32_t timestamp);
};

int bt_shell_a2dp_audio_register(const struct bt_shell_a2dp_audio_ops *ops);

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_HOST_CLASSIC_SHELL_A2DP_AUDIO_H_ */
