/** @file
 *  @brief Bluetooth Basic Audio Profile (BAP) Unicast Server role.
 *
 *  Copyright (c) 2021-2024 Nordic Semiconductor ASA
 *  Copyright (c) 2022 Codecoup
 *  Copyright (c) 2023 NXP
 *
 *  SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/ascs.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap_lc3_preset.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/audio/lc3.h>
#include <zephyr/bluetooth/audio/pacs.h>
#include <zephyr/bluetooth/audio/tbs.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

#include <audio_capture.h>
#include <audio_playback.h>
#include "tmap_peripheral.h"

/* Track the currently-configured sink stream so we can route stream_recv()
 * SDUs into the LC3 decoder / I2S playback pipeline.
 */
static struct bt_bap_stream *sink_stream;
static struct sample_bt_audio_pcm_cfg sink_pcm_cfg;

static int extract_sink_pcm_cfg(const struct bt_audio_codec_cfg *codec_cfg,
				struct sample_bt_audio_pcm_cfg *out)
{
	enum bt_audio_location alloc = 0;
	int ret;

	ret = bt_audio_codec_cfg_get_freq(codec_cfg);
	if (ret < 0) {
		return ret;
	}
	out->freq_hz = (uint32_t)bt_audio_codec_cfg_freq_to_freq_hz(ret);

	ret = bt_audio_codec_cfg_get_frame_dur(codec_cfg);
	if (ret < 0) {
		return ret;
	}
	out->frame_duration_us =
		(uint32_t)bt_audio_codec_cfg_frame_dur_to_frame_dur_us(ret);

	ret = bt_audio_codec_cfg_get_octets_per_frame(codec_cfg);
	if (ret < 0) {
		return ret;
	}
	out->octets_per_frame = (uint16_t)ret;

	ret = bt_audio_codec_cfg_get_frame_blocks_per_sdu(codec_cfg, true);
	if (ret <= 0) {
		return ret < 0 ? ret : -EBADMSG;
	}
	out->frame_blocks_per_sdu = (uint8_t)ret;

	ret = bt_audio_codec_cfg_get_chan_allocation(codec_cfg, &alloc, false);
	if (ret == -ENODATA) {
		/* No allocation LTV present: BAP defaults an absent allocation to mono. */
		alloc = BT_AUDIO_LOCATION_MONO_AUDIO;
	} else if (ret != 0) {
		return ret;
	}
	out->chan_cnt = bt_audio_get_chan_count(alloc);

	/* Reject anything outside the advertised LC3 capability (lc3_codec_cap) so ASCS
	 * responds CONF_INVALID now, instead of accepting a config the fixed-size playback
	 * pipeline would only fail to bring up asynchronously after reporting success.
	 */
	if (out->freq_hz != 16000U && out->freq_hz != 32000U && out->freq_hz != 48000U) {
		return -ENOTSUP;
	}
	if (out->frame_duration_us != 7500U && out->frame_duration_us != 10000U) {
		return -ENOTSUP;
	}
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_BIDIRECTIONAL) &&
	    out->frame_duration_us != AUDIO_CAPTURE_FRAME_DURATION_US) {
		return -ENOTSUP;
	}
	if (out->octets_per_frame < AUDIO_CAPTURE_MIN_OCTETS ||
	    out->octets_per_frame > AUDIO_CAPTURE_MAX_OCTETS) {
		return -ENOTSUP;
	}
	if (out->frame_blocks_per_sdu != 1U) {
		return -ENOTSUP;
	}
	if (out->chan_cnt == 0U || out->chan_cnt > 2U) {
		return -ENOTSUP;
	}

	return 0;
}

static const struct bt_audio_codec_cap lc3_codec_cap = BT_AUDIO_CODEC_CAP_LC3(
	BT_AUDIO_CODEC_CAP_FREQ_16KHZ | BT_AUDIO_CODEC_CAP_FREQ_32KHZ |
		BT_AUDIO_CODEC_CAP_FREQ_48KHZ,
	(IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_BIDIRECTIONAL) ? BT_AUDIO_CODEC_CAP_DURATION_10 :
	 (BT_AUDIO_CODEC_CAP_DURATION_7_5 | BT_AUDIO_CODEC_CAP_DURATION_10)),
	BT_AUDIO_CODEC_CAP_CHAN_COUNT_SUPPORT(1U, 2U), AUDIO_CAPTURE_MIN_OCTETS,
	AUDIO_CAPTURE_MAX_OCTETS, 1u, (AVAILABLE_SINK_CONTEXT | AVAILABLE_SOURCE_CONTEXT));

#define TMAP_CAPTURE_FREQS (BT_AUDIO_CODEC_CAP_FREQ_8KHZ | BT_AUDIO_CODEC_CAP_FREQ_16KHZ | \
			    BT_AUDIO_CODEC_CAP_FREQ_24KHZ | BT_AUDIO_CODEC_CAP_FREQ_32KHZ | \
			    BT_AUDIO_CODEC_CAP_FREQ_48KHZ)

static const struct bt_audio_codec_cap capture_codec_cap = BT_AUDIO_CODEC_CAP_LC3(
	TMAP_CAPTURE_FREQS, BT_AUDIO_CODEC_CAP_DURATION_10,
	BT_AUDIO_CODEC_CAP_CHAN_COUNT_SUPPORT(AUDIO_CAPTURE_CHANNELS), AUDIO_CAPTURE_MIN_OCTETS,
	AUDIO_CAPTURE_MAX_OCTETS, AUDIO_CAPTURE_FRAMES_PER_SDU, AVAILABLE_SOURCE_CONTEXT);

static struct bt_conn *default_conn;
static struct bt_bap_stream streams[CONFIG_BT_ASCS_MAX_ASE_SNK_COUNT +
				    CONFIG_BT_ASCS_MAX_ASE_SRC_COUNT];

static const struct bt_bap_qos_cfg_pref qos_pref =
	BT_BAP_QOS_CFG_PREF(true, BT_GAP_LE_PHY_2M, 0x02U, 10U, 20000U, 40000U, 20000U, 40000U);

static void print_hex(const uint8_t *ptr, size_t len)
{
	while (len != 0U) {
		printk("%02x", *ptr);
		ptr++;
		len--;
	}
}

static bool print_cb(struct bt_data *data, void *user_data)
{
	const char *str = (const char *)user_data;

	printk("%s: type 0x%02x value_len %u\n", str, data->type, data->data_len);
	print_hex(data->data, data->data_len);
	printk("\n");

	return true;
}

static void print_codec_cfg(const struct bt_audio_codec_cfg *codec_cfg)
{
	printk("codec_cfg 0x%02x cid 0x%04x vid 0x%04x count %zu\n", codec_cfg->id, codec_cfg->cid,
	       codec_cfg->vid, codec_cfg->data_len);

	if (codec_cfg->id == BT_HCI_CODING_FORMAT_LC3) {
		enum bt_audio_location chan_allocation;
		int ret;

		/* LC3 uses the generic LTV format - other codecs might do as well */

		bt_audio_data_parse(codec_cfg->data, codec_cfg->data_len, print_cb, "data");

		ret = bt_audio_codec_cfg_get_freq(codec_cfg);
		if (ret > 0) {
			printk("  Frequency: %d Hz\n", bt_audio_codec_cfg_freq_to_freq_hz(ret));
		}

		ret = bt_audio_codec_cfg_get_frame_dur(codec_cfg);
		if (ret >= 0) {
			printk("  Frame Duration: %d us\n",
			       bt_audio_codec_cfg_frame_dur_to_frame_dur_us(ret));
		}

		ret = bt_audio_codec_cfg_get_chan_allocation(codec_cfg, &chan_allocation, false);
		if (ret == 0) {
			printk("  Channel allocation: 0x%x\n", chan_allocation);
		}

		printk("  Octets per frame: %d (negative means value not present)\n",
		       bt_audio_codec_cfg_get_octets_per_frame(codec_cfg));
		printk("  Frames per SDU: %d\n",
		       bt_audio_codec_cfg_get_frame_blocks_per_sdu(codec_cfg, true));
	} else {
		print_hex(codec_cfg->data, codec_cfg->data_len);
	}

	bt_audio_data_parse(codec_cfg->meta, codec_cfg->meta_len, print_cb, "meta");
}

static void print_qos(const struct bt_bap_qos_cfg *qos)
{
	printk("QoS: interval %u framing 0x%02x phy 0x%02x sdu %u "
	       "rtn %u latency %u pd %u\n",
	       qos->interval, qos->framing, qos->phy, qos->sdu,
	       qos->rtn, qos->latency, qos->pd);
}

static struct bt_bap_stream *stream_alloc(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(streams); i++) {
		struct bt_bap_stream *stream = &streams[i];

		if (!stream->conn) {
			return stream;
		}
	}

	return NULL;
}

static int configure_capture(const struct bt_audio_codec_cfg *codec_cfg,
			     struct bt_bap_ascs_rsp *rsp)
{
	int freq = bt_audio_codec_cfg_get_freq(codec_cfg);
	int err = -ENOTSUP;

	if (freq > 0 && freq <= BT_AUDIO_CODEC_CFG_FREQ_48KHZ &&
	    (TMAP_CAPTURE_FREQS & BIT(freq - 1)) != 0U) {
		err = sample_bt_audio_capture_configure(codec_cfg);
	}
	if (err != 0) {
		*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_CONF_UNSUPPORTED,
				       BT_BAP_ASCS_REASON_CODEC_DATA);
	}

	return err;
}

static int lc3_config(struct bt_conn *conn, const struct bt_bap_ep *ep, enum bt_audio_dir dir,
		      const struct bt_audio_codec_cfg *codec_cfg, struct bt_bap_stream **stream,
		      struct bt_bap_qos_cfg_pref *const pref, struct bt_bap_ascs_rsp *rsp)
{
	struct sample_bt_audio_pcm_cfg tmp;
	int ext;

	printk("ASE Codec Config: conn %p ep %p dir %u\n", conn, ep, dir);

	print_codec_cfg(codec_cfg);

	*stream = stream_alloc();
	if (*stream == NULL) {
		printk("No streams available\n");
		*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_NO_MEM, BT_BAP_ASCS_REASON_NONE);

		return -ENOMEM;
	}

	printk("ASE Codec Config stream %p\n", *stream);

	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK) && dir == BT_AUDIO_DIR_SINK) {
		ext = extract_sink_pcm_cfg(codec_cfg, &tmp);

		if (ext != 0) {
			printk("Failed to extract PCM cfg from codec_cfg (err %d)\n", ext);
			*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_CONF_INVALID,
					       BT_BAP_ASCS_REASON_CODEC_DATA);
			return ext;
		}
		/* Commit only after a fully successful extract so a partial
		 * failure cannot leave the cached cfg half-updated.
		 */
		sink_pcm_cfg = tmp;
		sink_stream = *stream;
	}

	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_CAPTURE) && dir == BT_AUDIO_DIR_SOURCE) {
		ext = configure_capture(codec_cfg, rsp);
		if (ext != 0) {
			return ext;
		}
	}

	*pref = qos_pref;

	return 0;
}

static int lc3_reconfig(struct bt_bap_stream *stream, enum bt_audio_dir dir,
			const struct bt_audio_codec_cfg *codec_cfg,
			struct bt_bap_qos_cfg_pref *const pref, struct bt_bap_ascs_rsp *rsp)
{
	struct sample_bt_audio_pcm_cfg tmp;
	int ext;

	printk("ASE Codec Reconfig: stream %p\n", stream);
	print_codec_cfg(codec_cfg);

	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_CAPTURE) && dir == BT_AUDIO_DIR_SOURCE) {
		ext = configure_capture(codec_cfg, rsp);
		if (ext != 0) {
			return ext;
		}
	}

	/* Refresh the cached PCM format so a later start uses the reconfigured
	 * frame size/rate instead of the one captured at initial lc3_config().
	 */
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK) && dir == BT_AUDIO_DIR_SINK &&
	    stream == sink_stream) {
		ext = extract_sink_pcm_cfg(codec_cfg, &tmp);

		if (ext != 0) {
			printk("Failed to extract PCM cfg from codec_cfg (err %d)\n", ext);
			*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_CONF_INVALID,
					       BT_BAP_ASCS_REASON_CODEC_DATA);
			return ext;
		}
		/* Commit only after a fully successful extract so a partial
		 * failure cannot leave the cached cfg half-updated.
		 */
		sink_pcm_cfg = tmp;
	}

	*pref = qos_pref;

	return 0;
}

static int lc3_qos(struct bt_bap_stream *stream, const struct bt_bap_qos_cfg *qos,
		   struct bt_bap_ascs_rsp *rsp)
{
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_CAPTURE)) {
		struct bt_bap_ep_info info;
		int err = bt_bap_ep_get_info(stream->ep, &info);

		if (err != 0) {
			return err;
		}
		if (info.dir == BT_AUDIO_DIR_SOURCE) {
			int octets = bt_audio_codec_cfg_get_octets_per_frame(stream->codec_cfg);
			enum bt_bap_ascs_reason reason =
				sample_bt_audio_capture_check_qos(qos, octets);

			if (reason != BT_BAP_ASCS_REASON_NONE) {
				*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_CONF_UNSUPPORTED,
						       reason);
				return -ENOTSUP;
			}
		}
	}

	printk("QoS: stream %p qos %p\n", stream, qos);

	print_qos(qos);

	return 0;
}

static int lc3_enable(struct bt_bap_stream *stream, const uint8_t meta[], size_t meta_len,
		      struct bt_bap_ascs_rsp *rsp)
{
	ARG_UNUSED(meta);
	ARG_UNUSED(rsp);

	printk("Enable: stream %p meta_len %zu\n", stream, meta_len);

	return 0;
}

static int lc3_start(struct bt_bap_stream *stream, struct bt_bap_ascs_rsp *rsp)
{
	ARG_UNUSED(rsp);

	printk("Start: stream %p\n", stream);

	return 0;
}

struct data_func_param {
	struct bt_bap_ascs_rsp *rsp;
	bool stream_context_present;
};

static bool data_func_cb(struct bt_data *data, void *user_data)
{
	struct data_func_param *func_param = (struct data_func_param *)user_data;

	if (!BT_AUDIO_METADATA_TYPE_IS_KNOWN(data->type)) {
		printk("Invalid metadata type %u or length %u\n", data->type, data->data_len);
		*func_param->rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_METADATA_REJECTED,
						   data->type);

		return false;
	}

	if (data->type == BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT) {
		func_param->stream_context_present = true;
	}

	if (data->type == BT_AUDIO_METADATA_TYPE_CCID_LIST) {
		/* Log unknown CCIDs but do not reject: rejecting causes Pixel's
		 * Update Metadata (which advertises its own MCS CCID) to fail
		 * mid-stream. The ASCS layer already warns about unknown CCIDs.
		 */
		for (uint8_t j = 0U; j < data->data_len; j++) {
			const uint8_t ccid = data->data[j];

			if (!(IS_ENABLED(CONFIG_BT_TBS_CLIENT_CCID) &&
			      bt_tbs_client_get_by_ccid(default_conn, ccid) != NULL)) {
				printk("CCID %u is unknown (ignored)\n", ccid);
			}
		}
	}

	return true;
}

static int lc3_metadata(struct bt_bap_stream *stream, const uint8_t meta[], size_t meta_len,
			struct bt_bap_ascs_rsp *rsp)
{
	struct data_func_param func_param = {
		.rsp = rsp,
		.stream_context_present = false,
	};
	int err;

	printk("Metadata: stream %p meta_len %zu\n", stream, meta_len);

	err = bt_audio_data_parse(meta, meta_len, data_func_cb, &func_param);
	if (err != 0) {
		return err;
	}

	if (!func_param.stream_context_present) {
		printk("Stream audio context not present on peer!");
		*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_METADATA_REJECTED,
				       BT_BAP_ASCS_REASON_NONE);

		return -EINVAL;
	}

	return 0;
}

static int lc3_disable(struct bt_bap_stream *stream, struct bt_bap_ascs_rsp *rsp)
{
	ARG_UNUSED(rsp);

	printk("Disable: stream %p\n", stream);

	return 0;
}

static int lc3_stop(struct bt_bap_stream *stream, struct bt_bap_ascs_rsp *rsp)
{
	ARG_UNUSED(rsp);

	printk("Stop: stream %p\n", stream);

	return 0;
}

static int lc3_release(struct bt_bap_stream *stream, struct bt_bap_ascs_rsp *rsp)
{
	ARG_UNUSED(rsp);

	printk("Release: stream %p\n", stream);

	return 0;
}

static struct bt_bap_unicast_server_register_param param = {
	.snk_cnt = CONFIG_BT_ASCS_MAX_ASE_SNK_COUNT,
	.src_cnt = IS_ENABLED(CONFIG_TMAP_PERIPHERAL_ROLE_CT) ?
		   CONFIG_BT_ASCS_MAX_ASE_SRC_COUNT : 0U,
};

static const struct bt_bap_unicast_server_cb unicast_server_cb = {
	.config = lc3_config,
	.reconfig = lc3_reconfig,
	.qos = lc3_qos,
	.enable = lc3_enable,
	.start = lc3_start,
	.metadata = lc3_metadata,
	.disable = lc3_disable,
	.stop = lc3_stop,
	.release = lc3_release,
};

static void stream_recv_cb(struct bt_bap_stream *stream, const struct bt_iso_recv_info *info,
			   struct net_buf *buf)
{
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK) && stream == sink_stream) {
		sample_bt_audio_playback_recv(info, buf);
	}
}

static void stream_enabled_cb(struct bt_bap_stream *stream)
{
	struct bt_bap_ep_info ep_info;
	int err;

	err = bt_bap_ep_get_info(stream->ep, &ep_info);
	if (err != 0) {
		printk("Failed to get ep info: %d\n", err);
		return;
	}

	/* The unicast server is responsible for starting the sink streams */
	if (ep_info.dir == BT_AUDIO_DIR_SINK) {
		/* Defer codec/I2S bring-up to stream_ops.started so we don't
		 * block the BAP callback with WM8962 I2C traffic.
		 */
		err = bt_bap_stream_start(stream);

		if (err != 0) {
			printk("Failed to start stream %p: %d\n", stream, err);
		}
	}
}

static void stream_started_cb(struct bt_bap_stream *stream)
{
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK) && stream == sink_stream) {
		int pret = sample_bt_audio_playback_start(&sink_pcm_cfg);

		if (pret != 0 && pret != -EALREADY) {
			printk("sample_bt_audio_playback_start submit failed: %d\n", pret);
		}
	}
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_CAPTURE)) {
		struct bt_bap_ep_info info;

		if (bt_bap_ep_get_info(stream->ep, &info) == 0 &&
		    info.dir == BT_AUDIO_DIR_SOURCE) {
			sample_bt_audio_capture_start(stream);
		}
	}
}

/* Playback is stopped only here: stopped fires whenever the sink stream leaves the
 * streaming state, whether by disable, stop, release or ACL disconnect.
 */
static void stream_stopped_cb(struct bt_bap_stream *stream, uint8_t reason)
{
	ARG_UNUSED(reason);
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_CAPTURE)) {
		sample_bt_audio_capture_stop(stream);
	}
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK) && stream == sink_stream) {
		sample_bt_audio_playback_stop();
	}
}

static void stream_disconnected_cb(struct bt_bap_stream *stream, uint8_t reason)
{
	ARG_UNUSED(reason);
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_CAPTURE)) {
		sample_bt_audio_capture_reset(stream);
	}
}

/* Runs after stopped, also on ACL disconnect, so the stream is forgotten only once idle. */
static void stream_released_cb(struct bt_bap_stream *stream)
{
	if (IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_CAPTURE)) {
		sample_bt_audio_capture_reset(stream);
	}
	if (stream == sink_stream) {
		sink_stream = NULL;
	}
}

static struct bt_bap_stream_ops stream_ops = {
	.enabled      = stream_enabled_cb,
	.started      = stream_started_cb,
	.stopped      = stream_stopped_cb,
	.disconnected = stream_disconnected_cb,
	.released     = stream_released_cb,
	.recv         = stream_recv_cb,
#if defined(CONFIG_SAMPLE_BT_AUDIO_CAPTURE)
	.sent         = sample_bt_audio_capture_sent,
#endif
};

static void connected(struct bt_conn *conn, uint8_t err)
{
	ARG_UNUSED(err);

	default_conn = bt_conn_ref(conn);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(reason);

	if (conn != default_conn) {
		return;
	}

	bt_conn_drop(&default_conn);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

static struct bt_pacs_cap cap = {
	.codec_cap = &lc3_codec_cap,
};

static struct bt_pacs_cap source_cap = {
	.codec_cap = IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_CAPTURE) ?
		     &capture_codec_cap : &lc3_codec_cap,
};


int bap_unicast_sr_init(void)
{
	const struct bt_pacs_register_param pacs_param = {
		.snk_pac = true,
		.snk_loc = true,
		.src_pac = IS_ENABLED(CONFIG_TMAP_PERIPHERAL_ROLE_CT),
		.src_loc = IS_ENABLED(CONFIG_TMAP_PERIPHERAL_ROLE_CT),
	};
	int err;

	err = bt_pacs_register(&pacs_param);
	if (err != 0) {
		printk("Could not register PACS (err %d)\n", err);
		return err;
	}

	err = bt_bap_unicast_server_register(&param);
	if (err != 0) {
		printk("Could not register unicast server (err %d)\n", err);
		return err;
	}

	err = bt_bap_unicast_server_register_cb(&unicast_server_cb);
	if (err != 0) {
		printk("Could not register unicast server callbacks (err %d)\n", err);
		return err;
	}

	if (IS_ENABLED(CONFIG_BT_PAC_SNK)) {
		/* Register CT required capabilities */
		err = bt_pacs_cap_register(BT_AUDIO_DIR_SINK, &cap);
		if (err != 0) {
			printk("Could not register sink capability (err %d)\n", err);
			return err;
		}

		if (IS_ENABLED(CONFIG_TMAP_PERIPHERAL_STEREO)) {
			err = bt_pacs_set_location(BT_AUDIO_DIR_SINK,
						   BT_AUDIO_LOCATION_FRONT_LEFT |
						   BT_AUDIO_LOCATION_FRONT_RIGHT);
		} else if (IS_ENABLED(CONFIG_TMAP_PERIPHERAL_LEFT)) {
			err = bt_pacs_set_location(BT_AUDIO_DIR_SINK,
						       BT_AUDIO_LOCATION_FRONT_LEFT);
		} else {
			err = bt_pacs_set_location(BT_AUDIO_DIR_SINK,
						       BT_AUDIO_LOCATION_FRONT_RIGHT);
		}
		if (err != 0) {
			printk("Could not set sink location (err %d)\n", err);
			return err;
		}

		err = bt_pacs_set_supported_contexts(BT_AUDIO_DIR_SINK,
						     AVAILABLE_SINK_CONTEXT);
		if (err != 0) {
			printk("Could not set sink supported contexts (err %d)\n", err);
			return err;
		}

		err = bt_pacs_set_available_contexts(BT_AUDIO_DIR_SINK,
						     AVAILABLE_SINK_CONTEXT);
		if (err != 0) {
			printk("Could not set sink available contexts (err %d)\n", err);
			return err;
		}
	}

	if (IS_ENABLED(CONFIG_TMAP_PERIPHERAL_ROLE_CT) && IS_ENABLED(CONFIG_BT_PAC_SRC)) {
		/* Register CT required capabilities */
		err = bt_pacs_cap_register(BT_AUDIO_DIR_SOURCE, &source_cap);
		if (err != 0) {
			printk("Could not register source capability (err %d)\n", err);
			return err;
		}

		if (IS_ENABLED(CONFIG_TMAP_PERIPHERAL_STEREO)) {
			err = bt_pacs_set_location(BT_AUDIO_DIR_SOURCE,
						   BT_AUDIO_LOCATION_FRONT_LEFT |
						   BT_AUDIO_LOCATION_FRONT_RIGHT);
		} else if (IS_ENABLED(CONFIG_TMAP_PERIPHERAL_LEFT)) {
			err = bt_pacs_set_location(BT_AUDIO_DIR_SOURCE,
						       BT_AUDIO_LOCATION_FRONT_LEFT);
		} else {
			err = bt_pacs_set_location(BT_AUDIO_DIR_SOURCE,
						       BT_AUDIO_LOCATION_FRONT_RIGHT);
		}
		if (err != 0) {
			printk("Could not set source location (err %d)\n", err);
			return err;
		}

		err = bt_pacs_set_supported_contexts(BT_AUDIO_DIR_SOURCE,
						     AVAILABLE_SOURCE_CONTEXT);
		if (err != 0) {
			printk("Could not set source supported contexts (err %d)\n", err);
			return err;
		}

		err = bt_pacs_set_available_contexts(BT_AUDIO_DIR_SOURCE,
						     AVAILABLE_SOURCE_CONTEXT);
		if (err != 0) {
			printk("Could not set source available contexts (err %d)\n", err);
			return err;
		}
	}

	for (size_t i = 0U; i < ARRAY_SIZE(streams); i++) {
		bt_bap_stream_cb_register(&streams[i], &stream_ops);
	}

	return 0;
}
