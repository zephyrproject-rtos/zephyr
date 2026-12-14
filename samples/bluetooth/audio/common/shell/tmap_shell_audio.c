/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/audio/lc3.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include <audio_capture.h>
#include <audio_playback.h>
#include <bap_audio.h>

struct audio_stream {
	struct bt_bap_stream *stream;
	struct sample_bt_audio_pcm_cfg pcm;
	uint16_t sdu_size;
	bool running;
};

static struct audio_stream sink;
static struct audio_stream source;
static bool ready;
static K_MUTEX_DEFINE(audio_lock);

#define SINK_CONTEXTS                                                                              \
	(BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED | BT_AUDIO_CONTEXT_TYPE_CONVERSATIONAL |                \
	 BT_AUDIO_CONTEXT_TYPE_MEDIA | BT_AUDIO_CONTEXT_TYPE_GAME |                                \
	 BT_AUDIO_CONTEXT_TYPE_INSTRUCTIONAL)
#define SOURCE_CONTEXTS SINK_CONTEXTS

static const struct bt_audio_codec_cap sink_cap = BT_AUDIO_CODEC_CAP_LC3(
	BT_AUDIO_CODEC_CAP_FREQ_16KHZ | BT_AUDIO_CODEC_CAP_FREQ_32KHZ |
		BT_AUDIO_CODEC_CAP_FREQ_48KHZ,
	BT_AUDIO_CODEC_CAP_DURATION_10, BT_AUDIO_CODEC_CAP_CHAN_COUNT_SUPPORT(1U, 2U), 30U,
	AUDIO_CAPTURE_MAX_OCTETS, 1U, SINK_CONTEXTS);

static const struct bt_audio_codec_cap source_cap =
	BT_AUDIO_CODEC_CAP_LC3(BT_AUDIO_CODEC_CAP_FREQ_32KHZ, BT_AUDIO_CODEC_CAP_DURATION_10,
			       BT_AUDIO_CODEC_CAP_CHAN_COUNT_SUPPORT(1U), 30U,
			       AUDIO_CAPTURE_MAX_OCTETS, 1U, SOURCE_CONTEXTS);

static const struct bt_bap_qos_cfg_pref tmap_qos_pref =
	BT_BAP_QOS_CFG_PREF(true, BT_GAP_LE_PHY_2M, 2U, 10U,
			    20000U, 40000U, 20000U, 40000U);

static void audio_lock_take(void)
{
	__maybe_unused int err = k_mutex_lock(&audio_lock, K_FOREVER);

	__ASSERT_NO_MSG(err == 0);
}

static void audio_lock_give(void)
{
	__maybe_unused int err = k_mutex_unlock(&audio_lock);

	__ASSERT_NO_MSG(err == 0);
}

static struct audio_stream *find_stream(struct bt_bap_stream *stream)
{
	if (stream == NULL) {
		return NULL;
	}
	if (stream == sink.stream) {
		return &sink;
	}
	if (stream == source.stream) {
		return &source;
	}
	return NULL;
}

static int sink_config(const struct bt_audio_codec_cfg *cfg, struct sample_bt_audio_pcm_cfg *pcm)
{
	enum bt_audio_location allocation;
	int frequency = bt_audio_codec_cfg_freq_to_freq_hz(bt_audio_codec_cfg_get_freq(cfg));
	int octets = bt_audio_codec_cfg_get_octets_per_frame(cfg);
	uint8_t channels;

	if (cfg->id != BT_HCI_CODING_FORMAT_LC3 ||
	    (frequency != 16000 && frequency != 32000 && frequency != 48000) ||
	    bt_audio_codec_cfg_get_frame_dur(cfg) != BT_AUDIO_CODEC_CFG_DURATION_10 ||
	    bt_audio_codec_cfg_get_frame_blocks_per_sdu(cfg, true) != 1 || octets < 30 ||
	    octets > AUDIO_CAPTURE_MAX_OCTETS ||
	    bt_audio_codec_cfg_get_chan_allocation(cfg, &allocation, true) != 0) {
		return -ENOTSUP;
	}

	channels = bt_audio_get_chan_count(allocation);
	if (channels == 0U || channels > 2U) {
		return -ENOTSUP;
	}

	*pcm = (struct sample_bt_audio_pcm_cfg){
		.freq_hz = (uint32_t)frequency,
		.frame_duration_us = 10000U,
		.octets_per_frame = (uint16_t)octets,
		.chan_cnt = channels,
		.frame_blocks_per_sdu = 1U,
	};
	return 0;
}

static int stream_config(struct bt_bap_stream *stream, enum bt_audio_dir dir,
			 const struct bt_audio_codec_cfg *cfg)
{
	struct sample_bt_audio_pcm_cfg pcm = {0};
	struct audio_stream *slot;
	int err;

	if (stream == NULL || cfg == NULL ||
	    (dir != BT_AUDIO_DIR_SINK && dir != BT_AUDIO_DIR_SOURCE)) {
		return -EINVAL;
	}

	audio_lock_take();
	slot = dir == BT_AUDIO_DIR_SINK ? &sink : &source;
	if (!ready) {
		err = -EACCES;
	} else if (slot->stream != NULL && slot->stream != stream) {
		err = -ENOMEM;
	} else if (slot->running || (find_stream(stream) != NULL && find_stream(stream) != slot)) {
		err = -EBUSY;
	} else {
		err = dir == BT_AUDIO_DIR_SINK ? sink_config(cfg, &pcm)
					       : audio_capture_configure(cfg);
		if (err == 0) {
			slot->pcm = pcm;
			slot->sdu_size = dir == BT_AUDIO_DIR_SINK
						 ? pcm.chan_cnt * pcm.octets_per_frame
						 : bt_audio_codec_cfg_get_octets_per_frame(cfg);
			slot->stream = stream;
		}
	}
	audio_lock_give();
	return err;
}

static int validate_qos(const struct audio_stream *slot, const struct bt_bap_qos_cfg *qos,
			struct bt_bap_ascs_rsp *rsp)
{
	if (qos == NULL) {
		return -EINVAL;
	}
	if (qos->interval != 10000U) {
		*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_CONF_UNSUPPORTED,
				       BT_BAP_ASCS_REASON_INTERVAL);
		return -ENOTSUP;
	}
	if (qos->framing != BT_BAP_QOS_CFG_FRAMING_UNFRAMED) {
		*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_CONF_UNSUPPORTED,
				       BT_BAP_ASCS_REASON_FRAMING);
		return -ENOTSUP;
	}
	if (qos->sdu < slot->sdu_size) {
		*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_CONF_INVALID, BT_BAP_ASCS_REASON_SDU);
		return -ENOTSUP;
	}
	return 0;
}

static int stream_qos(struct bt_bap_stream *stream, const struct bt_bap_qos_cfg *qos,
		      struct bt_bap_ascs_rsp *rsp)
{
	struct audio_stream *slot;
	int err;

	audio_lock_take();
	slot = find_stream(stream);
	err = slot == NULL ? -EINVAL : validate_qos(slot, qos, rsp);
	audio_lock_give();
	return err;
}

static int stream_start(struct bt_bap_stream *stream)
{
	struct bt_bap_ascs_rsp rsp;
	struct audio_stream *slot;
	int err = 0;

	audio_lock_take();
	slot = find_stream(stream);
	if (slot == NULL) {
		err = -EINVAL;
	} else if (!slot->running) {
		err = validate_qos(slot, stream->qos, &rsp);
		if (err == 0) {
			if (slot == &sink) {
				err = sample_bt_audio_playback_start(&slot->pcm);
			} else {
				audio_capture_start(stream);
			}
			slot->running = err == 0;
		}
	}
	audio_lock_give();
	return err;
}

static void stop_stream(struct audio_stream *slot)
{
	if (!slot->running) {
		return;
	}

	if (slot == &sink) {
		sample_bt_audio_playback_stop();
	} else {
		audio_capture_stop(slot->stream);
	}
	slot->running = false;
}

static void stream_stop(struct bt_bap_stream *stream)
{
	struct audio_stream *slot;

	audio_lock_take();
	slot = find_stream(stream);
	if (slot != NULL) {
		stop_stream(slot);
	}
	audio_lock_give();
}

static void stream_release(struct bt_bap_stream *stream)
{
	struct audio_stream *slot;

	audio_lock_take();
	slot = find_stream(stream);
	if (slot != NULL) {
		stop_stream(slot);
		slot->stream = NULL;
	}
	audio_lock_give();
}

static void stream_recv(struct bt_bap_stream *stream, const struct bt_iso_recv_info *info,
			struct net_buf *buf)
{
	audio_lock_take();
	if (stream == sink.stream && sink.running) {
		sample_bt_audio_playback_recv(info, buf);
	}
	audio_lock_give();
}

static void volume_changed(uint8_t volume, bool mute)
{
	sample_bt_audio_playback_set_volume(volume);
	sample_bt_audio_playback_set_mute(mute);
}

static int board_audio_init(void)
{
	static bool playback_ready;
	int err = 0;

	audio_lock_take();
	if (!ready) {
		if (!playback_ready) {
			err = sample_bt_audio_playback_init();
			playback_ready = err == 0;
		}
		if (err == 0) {
			err = audio_capture_init();
			ready = err == 0;
		}
	}
	audio_lock_give();
	return err;
}

static const struct bt_shell_audio_ops audio_ops = {
	.sink_cap = &sink_cap,
	.source_cap = &source_cap,
	.qos_pref = &tmap_qos_pref,
	.sink_contexts = SINK_CONTEXTS,
	.source_contexts = SOURCE_CONTEXTS,
	.init = board_audio_init,
	.config = stream_config,
	.qos = stream_qos,
	.start = stream_start,
	.stop = stream_stop,
	.release = stream_release,
	.recv = stream_recv,
	.volume_changed = volume_changed,
};

static int register_audio(void)
{
	return bt_shell_audio_register(&audio_ops);
}

SYS_INIT(register_audio, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
