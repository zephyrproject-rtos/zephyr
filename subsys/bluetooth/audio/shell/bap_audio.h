/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_AUDIO_SHELL_BAP_AUDIO_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_AUDIO_SHELL_BAP_AUDIO_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/audio/bap.h>

/*
 * Internal interface for the Bluetooth shell test application's unicast server.
 * Register before initializing BAP. The operations and capabilities must remain
 * valid for the application's lifetime. Configuration reserves a stream until
 * release; stopping a stream must not release that reservation.
 */
struct bt_shell_audio_ops {
	const struct bt_audio_codec_cap *sink_cap;
	const struct bt_audio_codec_cap *source_cap;
	/* Optional backend preferences; NULL retains the shell defaults. */
	const struct bt_bap_qos_cfg_pref *qos_pref;
	enum bt_audio_context sink_contexts;
	enum bt_audio_context source_contexts;
	int (*init)(void);
	int (*config)(struct bt_bap_stream *stream, enum bt_audio_dir dir,
		      const struct bt_audio_codec_cfg *cfg);
	int (*qos)(struct bt_bap_stream *stream, const struct bt_bap_qos_cfg *qos,
		   struct bt_bap_ascs_rsp *rsp);
	int (*start)(struct bt_bap_stream *stream);
	void (*stop)(struct bt_bap_stream *stream);
	void (*release)(struct bt_bap_stream *stream);
	void (*recv)(struct bt_bap_stream *stream, const struct bt_iso_recv_info *info,
		     struct net_buf *buf);
	/* May be called before init, so the backend must cache the volume state. */
	void (*volume_changed)(uint8_t volume, bool mute);
};

int bt_shell_audio_register(const struct bt_shell_audio_ops *ops);
int bt_shell_audio_init(void);
void bt_shell_audio_volume_changed(uint8_t volume, bool mute);

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_AUDIO_SHELL_BAP_AUDIO_H_ */
