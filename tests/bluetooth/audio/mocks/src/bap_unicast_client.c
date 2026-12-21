/*
 * Copyright (c) 2023 Codecoup
 * Copyright (c) 2024-2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/audio/ascs.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <zephyr/ztest_assert.h>

#include "audio/bap_endpoint.h"
#include "audio/bap_iso.h"
#include "bap_unicast_client.h"
#include "conn.h"

LOG_MODULE_REGISTER(bt_bap_unicast_client, CONFIG_BT_BAP_UNICAST_CLIENT_LOG_LEVEL);

static sys_slist_t unicast_client_cbs = SYS_SLIST_STATIC_INIT(&unicast_client_cbs);
static struct bt_bap_unicast_group bap_unicast_group;
static const struct bt_bap_stream *disable_err_stream;
static int disable_err;
static bool started_before_connected;
static const struct bt_bap_stream *start_rsp_code_stream;
static enum bt_bap_ascs_rsp_code start_rsp_code = BT_BAP_ASCS_RSP_CODE_SUCCESS;
static bool defer_sink_started;
static void (*start_response_hook)(struct bt_bap_stream *stream);

static struct unicast_client {
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0
	struct bt_bap_ep snks[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT];
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0 */
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0
	struct bt_bap_ep srcs[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT];
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0 */
	struct bt_conn *conn;
} uni_cli_insts[CONFIG_BT_MAX_CONN];

void mock_bap_unicast_client_set_disable_err(const struct bt_bap_stream *stream, int err)
{
	disable_err_stream = stream;
	disable_err = err;
}

void mock_bap_unicast_client_set_started_before_connected(bool enabled)
{
	started_before_connected = enabled;
}

void mock_bap_unicast_client_set_start_rsp_code(const struct bt_bap_stream *stream,
						enum bt_bap_ascs_rsp_code rsp_code)
{
	start_rsp_code_stream = stream;
	start_rsp_code = rsp_code;
}

void mock_bap_unicast_client_set_defer_sink_started(bool enabled)
{
	defer_sink_started = enabled;
}

void mock_bap_unicast_client_set_start_response_hook(void (*hook)(struct bt_bap_stream *stream))
{
	start_response_hook = hook;
}

bool bt_bap_unicast_client_has_ep(const struct bt_bap_ep *ep)
{
	ARRAY_FOR_EACH_PTR(uni_cli_insts, uni_cli) {
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0
		if (IS_ARRAY_ELEMENT(uni_cli->snks, ep)) {
			return true;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0 */

#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0
		if (IS_ARRAY_ELEMENT(uni_cli->srcs, ep)) {
			return true;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0 */
	}

	return false;
}

struct bt_conn *bt_bap_unicast_client_ep_get_conn(const struct bt_bap_ep *ep)
{
	ARRAY_FOR_EACH_PTR(uni_cli_insts, uni_cli) {
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0
		if (IS_ARRAY_ELEMENT(uni_cli->snks, ep)) {
			return uni_cli->conn == NULL ? NULL : bt_conn_ref(uni_cli->conn);
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0 */

#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0
		if (IS_ARRAY_ELEMENT(uni_cli->srcs, ep)) {
			return uni_cli->conn == NULL ? NULL : bt_conn_ref(uni_cli->conn);
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0 */
	}

	return NULL;
}

static int unicast_client_ep_set_codec_cfg(struct bt_bap_ep *ep, uint8_t id, uint16_t cid,
					   uint16_t vid, void *data, uint8_t len)
{
	if (ep == NULL) {
		return -EINVAL;
	}

	LOG_DBG("ep %p codec id 0x%02x cid 0x%04x vid 0x%04x len %u", ep, id, cid, vid, len);

	if (CONFIG_BT_AUDIO_CODEC_CFG_MAX_DATA_SIZE > 0) {
		if (len > sizeof(ep->codec_cfg.data)) {
			LOG_DBG("Cannot store %u octets of codec data", len);

			return -ENOMEM;
		}

		ep->codec_cfg.data_len = len;
		(void)memcpy(ep->codec_cfg.data, data, len);
	}

	ep->codec_cfg.id = id;
	ep->codec_cfg.cid = cid;
	ep->codec_cfg.vid = vid;

	return 0;
}

static int unicast_client_ep_set_metadata(struct bt_bap_ep *ep, const uint8_t *data, uint8_t len)
{
	if (ep == NULL) {
		return -EINVAL;
	}

	LOG_DBG("ep %p len %u", ep, len);

	if (CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE > 0) {
		if (len > sizeof(ep->codec_cfg.meta)) {
			LOG_DBG("Cannot store %u octets of metadata", len);

			return -ENOMEM;
		}

		ep->codec_cfg.meta_len = len;
		(void)memcpy(ep->codec_cfg.meta, data, len);
	}

	return 0;
}

int bt_bap_unicast_client_config(struct bt_bap_stream *stream,
				 const struct bt_audio_codec_cfg *codec_cfg)
{
	struct bt_bap_unicast_client_cb *listener, *next;
	struct bt_audio_codec_cfg *ep_codec_cfg;
	int err;

	if (stream == NULL || stream->ep == NULL || codec_cfg == NULL) {
		return -EINVAL;
	}

	switch (stream->ep->state) {
	case BT_BAP_EP_STATE_IDLE:
	case BT_BAP_EP_STATE_CODEC_CONFIGURED:
		break;
	default:
		return -EINVAL;
	}

	err = unicast_client_ep_set_codec_cfg(stream->ep, codec_cfg->id, codec_cfg->cid,
					      codec_cfg->vid, (void *)codec_cfg->data,
					      codec_cfg->data_len);
	if (err != 0) {
		return err;
	}

	stream->codec_cfg = &stream->ep->codec_cfg;

	ep_codec_cfg = &stream->ep->codec_cfg;
	ep_codec_cfg->path_id = codec_cfg->path_id;
	ep_codec_cfg->ctlr_transcode = codec_cfg->ctlr_transcode;
	ep_codec_cfg->target_latency = codec_cfg->target_latency;
	ep_codec_cfg->target_phy = codec_cfg->target_phy;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->config != NULL) {
			listener->config(stream, BT_BAP_ASCS_RSP_CODE_SUCCESS,
					 BT_BAP_ASCS_REASON_NONE);
		}
	}

	stream->ep->state = BT_BAP_EP_STATE_CODEC_CONFIGURED;

	if (stream->ops != NULL && stream->ops->codec_configured != NULL) {
		const struct bt_bap_qos_cfg_pref pref = {0};

		stream->ops->codec_configured(stream, &pref);
	}

	return 0;
}

int bt_bap_unicast_client_qos(struct bt_conn *conn, struct bt_bap_unicast_group *group)
{
	struct bt_bap_unicast_client_cb *listener, *next;
	struct bt_bap_stream *stream;

	if (conn == NULL || group == NULL) {
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&group->streams, stream, _node) {
		if (stream->conn == conn) {
			switch (stream->ep->state) {
			case BT_BAP_EP_STATE_CODEC_CONFIGURED:
			case BT_BAP_EP_STATE_QOS_CONFIGURED:
				break;
			default:
				return -EINVAL;
			}
		}
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&group->streams, stream, _node) {
		if (stream->conn == conn) {
			__maybe_unused const int err =
				bt_bap_unicast_client_qos_from_group(stream, &stream->ep->qos);

			__ASSERT(err == 0, "%d", err);
			stream->qos = &stream->ep->qos;

			SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next,
							  _node) {
				if (listener->qos != NULL) {
					listener->qos(stream, BT_BAP_ASCS_RSP_CODE_SUCCESS,
						      BT_BAP_ASCS_REASON_NONE);
				}
			}

			stream->ep->state = BT_BAP_EP_STATE_QOS_CONFIGURED;

			if (stream->ops != NULL && stream->ops->qos_configured != NULL) {
				stream->ops->qos_configured(stream);
			}
		}
	}

	return 0;
}

int bt_bap_unicast_client_enable(struct bt_bap_stream *stream, const uint8_t meta[],
				 size_t meta_len)
{
	struct bt_bap_unicast_client_cb *listener, *next;
	int err;

	ARG_UNUSED(meta);
	ARG_UNUSED(meta_len);

	if (stream == NULL) {
		return -EINVAL;
	}

	switch (stream->ep->state) {
	case BT_BAP_EP_STATE_QOS_CONFIGURED:
		break;
	default:
		return -EINVAL;
	}

	err = unicast_client_ep_set_metadata(stream->ep, meta, meta_len);
	if (err != 0) {
		return err;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->enable != NULL) {
			listener->enable(stream, BT_BAP_ASCS_RSP_CODE_SUCCESS,
					 BT_BAP_ASCS_REASON_NONE);
		}
	}

	stream->ep->state = BT_BAP_EP_STATE_ENABLING;

	if (stream->ops != NULL && stream->ops->enabled != NULL) {
		stream->ops->enabled(stream);
	}

	return 0;
}

int bt_bap_unicast_client_metadata(struct bt_bap_stream *stream, const uint8_t meta[],
				   size_t meta_len)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	ARG_UNUSED(meta);
	ARG_UNUSED(meta_len);

	if (stream == NULL) {
		return -EINVAL;
	}

	switch (stream->ep->state) {
	case BT_BAP_EP_STATE_ENABLING:
	case BT_BAP_EP_STATE_STREAMING:
		break;
	default:
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->metadata != NULL) {
			listener->metadata(stream, BT_BAP_ASCS_RSP_CODE_SUCCESS,
					   BT_BAP_ASCS_REASON_NONE);
		}
	}

	if (stream->ops != NULL && stream->ops->metadata_updated != NULL) {
		stream->ops->metadata_updated(stream);
	}

	return 0;
}

static void mock_sink_stream_started(struct bt_bap_stream *stream)
{
	stream->ep->state = BT_BAP_EP_STATE_STREAMING;

	if (stream->ops != NULL && stream->ops->started != NULL) {
		stream->ops->started(stream);
	}
}

void mock_bap_unicast_client_trigger_sink_started(struct bt_bap_stream *stream)
{
	mock_sink_stream_started(stream);
}

int bt_bap_unicast_client_connect(struct bt_bap_stream *stream)
{
	struct bt_bap_ep *ep;

	if (stream == NULL) {
		return -EINVAL;
	}

	ep = stream->ep;

	switch (ep->state) {
	case BT_BAP_EP_STATE_QOS_CONFIGURED:
	case BT_BAP_EP_STATE_ENABLING:
		break;
	default:
		return -EINVAL;
	}

	if (ep->dir == BT_AUDIO_DIR_SINK && started_before_connected && !defer_sink_started) {
		/* Mock the server notification arriving before the CIS connected event. */
		mock_sink_stream_started(stream);
	}

	ep->iso->chan.state = BT_ISO_STATE_CONNECTED;
	if (stream->ops != NULL && stream->ops->connected != NULL) {
		stream->ops->connected(stream);
	}

	if (ep->dir == BT_AUDIO_DIR_SINK && !started_before_connected && !defer_sink_started) {
		/* Mocking that the unicast server automatically starts the stream */
		mock_sink_stream_started(stream);
	}

	return 0;
}

int bt_bap_unicast_client_start(struct bt_bap_stream *stream)
{
	struct bt_bap_unicast_client_cb *listener, *next;
	enum bt_bap_ascs_rsp_code rsp_code = BT_BAP_ASCS_RSP_CODE_SUCCESS;

	/* As per the ASCS spec, only source streams can be started by the client */
	if (stream == NULL || stream->ep == NULL || stream->ep->dir == BT_AUDIO_DIR_SINK) {
		return -EINVAL;
	}

	switch (stream->ep->state) {
	case BT_BAP_EP_STATE_ENABLING:
		break;
	default:
		return -EINVAL;
	}

	if (stream == start_rsp_code_stream) {
		start_rsp_code_stream = NULL;
		rsp_code = start_rsp_code;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->start != NULL) {
			listener->start(stream, rsp_code, BT_BAP_ASCS_REASON_NONE);
		}
	}

	if (start_response_hook != NULL) {
		start_response_hook(stream);
	}

	if (rsp_code != BT_BAP_ASCS_RSP_CODE_SUCCESS) {
		/* The ASE stays wherever it was; there is no state change notification for a
		 * rejected control point operation.
		 */
		return 0;
	}

	stream->ep->state = BT_BAP_EP_STATE_STREAMING;

	if (stream->ops != NULL && stream->ops->started != NULL) {
		stream->ops->started(stream);
	}

	return 0;
}

int bt_bap_unicast_client_disable(struct bt_bap_stream *stream)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	if (stream == NULL || stream->ep == NULL) {
		return -EINVAL;
	}

	printk("%s %p %d\n", __func__, stream, stream->ep->dir);

	switch (stream->ep->state) {
	case BT_BAP_EP_STATE_ENABLING:
	case BT_BAP_EP_STATE_STREAMING:
		break;
	default:
		return -EINVAL;
	}

	if (stream == disable_err_stream) {
		disable_err_stream = NULL;

		return disable_err;
	}

	/* Even though the ASCS spec does not have the disabling state for sink ASEs, the unicast
	 * client implementation fakes the behavior of it and always calls the disabled callback
	 * when leaving the streaming state in a non-release manner
	 */

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->disable != NULL) {
			listener->disable(stream, BT_BAP_ASCS_RSP_CODE_SUCCESS,
					  BT_BAP_ASCS_REASON_NONE);
		}
	}

	/* Disabled sink ASEs go directly to the QoS configured state */
	if (stream->ep->dir == BT_AUDIO_DIR_SINK) {
		stream->ep->state = BT_BAP_EP_STATE_QOS_CONFIGURED;

		if (stream->ops != NULL && stream->ops->disabled != NULL) {
			stream->ops->disabled(stream);
		}

		if (stream->ops != NULL && stream->ops->stopped != NULL) {
			stream->ops->stopped(stream, BT_HCI_ERR_LOCALHOST_TERM_CONN);
		}

		if (stream->ops != NULL && stream->ops->qos_configured != NULL) {
			stream->ops->qos_configured(stream);
		}
	} else if (stream->ep->dir == BT_AUDIO_DIR_SOURCE) {
		stream->ep->state = BT_BAP_EP_STATE_DISABLING;

		if (stream->ops != NULL && stream->ops->disabled != NULL) {
			stream->ops->disabled(stream);
		}
	}

	return 0;
}

int bt_bap_unicast_client_stop(struct bt_bap_stream *stream)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	printk("%s %p\n", __func__, stream);

	/* As per the ASCS spec, only source streams can be stopped by the client */
	if (stream == NULL || stream->ep == NULL || stream->ep->iso == NULL ||
	    stream->ep->dir == BT_AUDIO_DIR_SINK) {
		return -EINVAL;
	}

	switch (stream->ep->state) {
	case BT_BAP_EP_STATE_DISABLING:
		break;
	default:
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->stop != NULL) {
			listener->stop(stream, BT_BAP_ASCS_RSP_CODE_SUCCESS,
				       BT_BAP_ASCS_REASON_NONE);
		}
	}

	stream->ep->state = BT_BAP_EP_STATE_QOS_CONFIGURED;

	if (stream->ops != NULL && stream->ops->stopped != NULL) {
		stream->ops->stopped(stream, BT_HCI_ERR_LOCALHOST_TERM_CONN);
	}

	if (stream->ops != NULL && stream->ops->qos_configured != NULL) {
		stream->ops->qos_configured(stream);
	}

	/* If the stream can be disconnected, BAP will disconnect the stream once it reaches the
	 * QoS Configured state. We simulator that behavior here, and if the stream is disconnected,
	 * then the Unicast Server will set any paired stream to the QoS Configured state
	 * autonomously as well.
	 */
	if (bt_bap_stream_can_disconnect(stream)) {
		struct bt_bap_ep *pair_ep = bt_bap_iso_get_paired_ep(stream->ep);
		const uint8_t reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;

		stream->ep->iso->chan.state = BT_ISO_STATE_CONNECTED;
		if (stream->ops != NULL && stream->ops->disconnected != NULL) {
			stream->ops->disconnected(stream, reason);
		}

		if (pair_ep != NULL && pair_ep->stream != NULL) {
			struct bt_bap_stream *pair_stream = pair_ep->stream;

			if (pair_stream->ops != NULL && pair_stream->ops->disconnected != NULL) {
				pair_stream->ops->disconnected(pair_stream, reason);
			}

			pair_stream->ep->state = BT_BAP_EP_STATE_QOS_CONFIGURED;

			if (pair_stream->ops != NULL && pair_stream->ops->stopped != NULL) {
				pair_stream->ops->stopped(pair_stream,
							  BT_HCI_ERR_LOCALHOST_TERM_CONN);
			}

			if (pair_stream->ops != NULL && pair_stream->ops->qos_configured != NULL) {
				pair_stream->ops->qos_configured(pair_stream);
			}
		}
	}

	return 0;
}

int bt_bap_unicast_client_release(struct bt_bap_stream *stream)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	printk("%s %p\n", __func__, stream);

	if (stream == NULL || stream->ep == NULL) {
		return -EINVAL;
	}

	switch (stream->ep->state) {
	case BT_BAP_EP_STATE_CODEC_CONFIGURED:
	case BT_BAP_EP_STATE_QOS_CONFIGURED:
	case BT_BAP_EP_STATE_ENABLING:
	case BT_BAP_EP_STATE_STREAMING:
	case BT_BAP_EP_STATE_DISABLING:
		break;
	default:
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->release != NULL) {
			listener->release(stream, BT_BAP_ASCS_RSP_CODE_SUCCESS,
					  BT_BAP_ASCS_REASON_NONE);
		}
	}

	stream->ep->state = BT_BAP_EP_STATE_IDLE;
	bt_bap_stream_reset(stream);

	if (stream->ops != NULL && stream->ops->released != NULL) {
		stream->ops->released(stream);
	}

	return 0;
}

int bt_bap_unicast_client_register_cb(struct bt_bap_unicast_client_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (sys_slist_find(&unicast_client_cbs, &cb->_node, NULL)) {
		return -EEXIST;
	}

	sys_slist_append(&unicast_client_cbs, &cb->_node);

	return 0;
}

int bt_bap_unicast_client_unregister_cb(struct bt_bap_unicast_client_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&unicast_client_cbs, &cb->_node)) {
		return -EALREADY;
	}

	return 0;
}

struct bt_bap_iso *bt_bap_unicast_client_new_audio_iso(void)
{
	static struct bt_iso_chan_ops unicast_client_iso_ops;
	struct bt_bap_iso *bap_iso;

	bap_iso = bt_bap_iso_new();
	if (bap_iso == NULL) {
		return NULL;
	}

	bt_bap_iso_init(bap_iso, &unicast_client_iso_ops);

	return bap_iso;
}

static int unicast_group_add_iso(struct bt_bap_unicast_group *group, struct bt_bap_iso *iso)
{
	struct bt_iso_chan **chan_slot = NULL;

	__ASSERT_NO_MSG(group != NULL);
	__ASSERT_NO_MSG(iso != NULL);

	/* Append iso channel to the group->cis array */
	for (size_t i = 0U; i < ARRAY_SIZE(group->cis); i++) {
		/* Return if already there */
		if (group->cis[i] == &iso->chan) {
			return 0;
		}

		if (chan_slot == NULL && group->cis[i] == NULL) {
			chan_slot = &group->cis[i];
		}
	}

	if (chan_slot == NULL) {
		return -ENOMEM;
	}

	*chan_slot = &iso->chan;

	return 0;
}

int bt_bap_unicast_client_qos_from_group(const struct bt_bap_stream *stream,
					 struct bt_bap_qos_cfg *qos)
{
	if (stream == NULL) {
		LOG_DBG("stream is NULL");
		return -EINVAL;
	}

	if (stream->group == NULL) {
		LOG_DBG("stream not in a group");
		return -EINVAL;
	}

	if (stream->iso == NULL) {
		LOG_DBG("stream not bound with an ISO chan");
		return -EINVAL;
	}

	if (qos == NULL) {
		LOG_DBG("qos is NULL");
		return -EINVAL;
	}

	/* stream->ep does not need to be set. We should be able to get dir based on bap_iso */
	const struct bt_bap_iso *bap_iso = CONTAINER_OF(stream->iso, struct bt_bap_iso, chan);
	const enum bt_audio_dir dir =
		bap_iso->tx.stream == stream ? BT_AUDIO_DIR_SINK : BT_AUDIO_DIR_SOURCE;
	const struct bt_bap_unicast_group *unicast_group = stream->group;
	const struct bt_iso_chan_io_qos *iso_qos;

	/* memset the struct since it contains padding so that it can be used with memcmp */
	(void)memset(qos, 0, sizeof(*qos));
	if (dir == BT_AUDIO_DIR_SINK) {
		qos->pd = unicast_group->sink_pd;
		qos->latency = unicast_group->cig_param.c_to_p_latency;
		qos->interval = unicast_group->cig_param.c_to_p_interval;
		iso_qos = &bap_iso->tx.qos;
	} else {
		qos->pd = unicast_group->source_pd;
		qos->latency = unicast_group->cig_param.p_to_c_latency;
		qos->interval = unicast_group->cig_param.p_to_c_interval;
		iso_qos = &bap_iso->rx.qos;
	}

	qos->framing = unicast_group->cig_param.framing;
	qos->phy = iso_qos->phy;
	qos->rtn = iso_qos->rtn;
	qos->sdu = iso_qos->sdu;
#if defined(CONFIG_BT_ISO_TEST_PARAMS)
	qos->max_pdu = iso_qos->max_pdu;
	qos->burst_number = iso_qos->burst_number;
	qos->num_subevents = bap_iso->qos.num_subevents;
#endif /* CONFIG_BT_ISO_TEST_PARAMS */

	return 0;
}

static void unicast_client_qos_cfg_to_iso_qos(struct bt_bap_iso *iso,
					      const struct bt_bap_qos_cfg *qos,
					      enum bt_audio_dir dir)
{
	struct bt_iso_chan_io_qos *io_qos;
	struct bt_iso_chan_io_qos *other_io_qos;

	if (dir == BT_AUDIO_DIR_SINK) {
		/* If the endpoint is a sink, then we need to
		 * configure our TX parameters
		 */
		io_qos = iso->chan.qos->tx;
		if (bt_bap_iso_get_ep(true, iso, BT_AUDIO_DIR_SOURCE) == NULL) {
			other_io_qos = iso->chan.qos->rx;
		} else {
			other_io_qos = NULL;
		}
	} else {
		/* If the endpoint is a source, then we need to
		 * configure our RX parameters
		 */
		io_qos = iso->chan.qos->rx;
		if (bt_bap_iso_get_ep(true, iso, BT_AUDIO_DIR_SINK) == NULL) {
			other_io_qos = iso->chan.qos->tx;
		} else {
			other_io_qos = NULL;
		}
	}

	bt_bap_qos_cfg_to_iso_qos(io_qos, qos);
#if defined(CONFIG_BT_ISO_TEST_PARAMS)
	iso->chan.qos->num_subevents = qos->num_subevents;
#endif /* CONFIG_BT_ISO_TEST_PARAMS */

	if (other_io_qos != NULL) {
		/* If the opposing ASE of the CIS is not yet configured, we
		 * still need to set the PHY value when creating the CIG.
		 */
		other_io_qos->phy = io_qos->phy;
	}
}

static void unicast_group_set_iso_stream_param(struct bt_bap_unicast_group *group,
					       struct bt_bap_iso *iso,
					       const struct bt_bap_qos_cfg *qos,
					       enum bt_audio_dir dir)
{
	/* Store the stream Codec QoS in the bap_iso */
	unicast_client_qos_cfg_to_iso_qos(iso, qos, dir);

	/* Store the group Codec QoS in the group - This assumes that the parameters have been
	 * verified first
	 */
	group->cig_param.framing = qos->framing;
	if (dir == BT_AUDIO_DIR_SOURCE) {
		group->cig_param.p_to_c_interval = qos->interval;
		group->cig_param.p_to_c_latency = qos->latency;
		group->source_pd = qos->pd;
	} else {
		group->cig_param.c_to_p_interval = qos->interval;
		group->cig_param.c_to_p_latency = qos->latency;
		group->sink_pd = qos->pd;
	}
}

static void unicast_group_add_stream(struct bt_bap_unicast_group *group,
				     struct bt_bap_unicast_group_stream_param *param,
				     struct bt_bap_iso *iso, enum bt_audio_dir dir)
{
	struct bt_bap_stream *stream = param->stream;
	const struct bt_bap_qos_cfg *qos = param->qos;

	__ASSERT_NO_MSG(stream->ep == NULL || (stream->ep != NULL && stream->ep->iso == NULL));

	stream->group = group;

	/* iso initialized already */
	bt_bap_iso_bind_stream(iso, stream, dir);
	if (stream->ep != NULL) {
		bt_bap_iso_bind_ep(iso, stream->ep);
	}

	unicast_group_set_iso_stream_param(group, iso, qos, dir);

	sys_slist_append(&group->streams, &stream->_node);
}

static int unicast_group_add_stream_pair(struct bt_bap_unicast_group *group,
					 struct bt_bap_unicast_group_stream_pair_param *param)
{
	struct bt_bap_iso *iso;
	int err;

	__ASSERT_NO_MSG(group != NULL);
	__ASSERT_NO_MSG(param != NULL);
	__ASSERT_NO_MSG(param->rx_param != NULL || param->tx_param != NULL);

	iso = bt_bap_unicast_client_new_audio_iso();
	if (iso == NULL) {
		return -ENOMEM;
	}

	err = unicast_group_add_iso(group, iso);
	if (err < 0) {
		bt_bap_iso_unref(iso);
		return err;
	}

	if (param->rx_param != NULL) {
		unicast_group_add_stream(group, param->rx_param, iso, BT_AUDIO_DIR_SOURCE);
	}

	if (param->tx_param != NULL) {
		unicast_group_add_stream(group, param->tx_param, iso, BT_AUDIO_DIR_SINK);
	}

	bt_bap_iso_unref(iso);

	return 0;
}

int bt_bap_unicast_group_create(struct bt_bap_unicast_group_param *param,
				struct bt_bap_unicast_group **unicast_group)
{
	if (bap_unicast_group.allocated) {
		return -ENOMEM;
	}

	bap_unicast_group.allocated = true;
	*unicast_group = &bap_unicast_group;

	sys_slist_init(&bap_unicast_group.streams);
	for (size_t i = 0U; i < param->params_count; i++) {
		struct bt_bap_unicast_group_stream_pair_param *stream_param;
		__maybe_unused int err;

		stream_param = &param->params[i];

		(*unicast_group)->cig_param.packing = param->packing;
		(*unicast_group)->cig_param.sca = param->sca;

		err = unicast_group_add_stream_pair(*unicast_group, stream_param);
		__ASSERT(err == 0, "%d", err);
	}

	return 0;
}

int bt_bap_unicast_group_add_streams(struct bt_bap_unicast_group *unicast_group,
				     struct bt_bap_unicast_group_stream_pair_param params[],
				     size_t num_param)
{
	if (unicast_group == NULL || params == NULL) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < num_param; i++) {
		if (params[i].rx_param != NULL) {
			sys_slist_append(&unicast_group->streams,
					 &params[i].rx_param->stream->_node);
		}

		if (params[i].tx_param != NULL) {
			sys_slist_append(&unicast_group->streams,
					 &params[i].tx_param->stream->_node);
		}
	}

	return 0;
}

int bt_bap_unicast_group_reconfig(struct bt_bap_unicast_group *unicast_group,
				  const struct bt_bap_unicast_group_param *param)
{
	if (unicast_group == NULL || param == NULL) {
		return -EINVAL;
	}

	if (unicast_group->has_been_connected) {
		LOG_DBG("Cannot modify a unicast_group where a CIS has been connected");
		return -EINVAL;
	}

	/* Update the stream and group parameters */
	for (size_t i = 0U; i < param->params_count; i++) {
		struct bt_bap_unicast_group_stream_pair_param *stream_param = &param->params[i];
		struct bt_bap_unicast_group_stream_param *rx_param = stream_param->rx_param;
		struct bt_bap_unicast_group_stream_param *tx_param = stream_param->tx_param;

		unicast_group->cig_param.sca = param->sca;

		if (rx_param != NULL) {
			struct bt_bap_iso *bap_iso =
				CONTAINER_OF(rx_param->stream->iso, struct bt_bap_iso, chan);

			unicast_group_set_iso_stream_param(unicast_group, bap_iso, rx_param->qos,
							   BT_AUDIO_DIR_SOURCE);
		}

		if (tx_param != NULL) {
			struct bt_bap_iso *bap_iso =
				CONTAINER_OF(tx_param->stream->iso, struct bt_bap_iso, chan);

			unicast_group_set_iso_stream_param(unicast_group, bap_iso, tx_param->qos,
							   BT_AUDIO_DIR_SINK);
		}
	}

	return 0;
}

static void unicast_group_free(struct bt_bap_unicast_group *group)
{
	struct bt_bap_stream *stream, *next;

	__ASSERT_NO_MSG(group != NULL);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&group->streams, stream, next, _node) {
		struct bt_bap_iso *bap_iso = CONTAINER_OF(stream->iso, struct bt_bap_iso, chan);
		struct bt_bap_ep *ep = stream->ep;

		stream->group = NULL;
		if (bap_iso != NULL) {
			if (bap_iso->rx.stream == stream) {
				bt_bap_iso_unbind_stream(stream, BT_AUDIO_DIR_SOURCE);
			} else if (bap_iso->tx.stream == stream) {
				bt_bap_iso_unbind_stream(stream, BT_AUDIO_DIR_SINK);
			} else {
				__ASSERT_PRINT("stream %p has invalid bap_iso %p", stream, bap_iso);
			}
		}

		if (ep != NULL && ep->iso != NULL) {
			bt_bap_iso_unbind_ep(ep->iso, ep);
		}

		sys_slist_remove(&group->streams, NULL, &stream->_node);
	}

	group->allocated = false;
}

int bt_bap_unicast_group_delete(struct bt_bap_unicast_group *unicast_group)
{
	if (unicast_group == NULL) {
		return -EINVAL;
	}

	unicast_group_free(unicast_group);

	return 0;
}

int bt_bap_unicast_group_foreach_stream(struct bt_bap_unicast_group *unicast_group,
					bt_bap_unicast_group_foreach_stream_func_t func,
					void *user_data)
{
	struct bt_bap_stream *stream, *next;

	if (unicast_group == NULL) {
		return -EINVAL;
	}

	if (func == NULL) {
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_group->streams, stream, next, _node) {
		if (!func(stream, user_data)) {
			return -ECANCELED;
		}
	}

	return 0;
}

int bt_bap_unicast_client_discover(struct bt_conn *conn, enum bt_audio_dir dir)
{
	struct bt_bap_unicast_client_cb *listener, *next;
	struct unicast_client *client;

	if (conn == NULL) {
		return -ENOTCONN;
	}

	client = &uni_cli_insts[conn->index];
	client->conn = conn;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->endpoint != NULL) {
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0
			if (dir == BT_AUDIO_DIR_SINK) {
				ARRAY_FOR_EACH_PTR(client->snks, snk) {
					snk->dir = BT_AUDIO_DIR_SINK;
					listener->endpoint(conn, dir, snk);
				}
			}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0 */
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0
			if (dir == BT_AUDIO_DIR_SOURCE) {
				ARRAY_FOR_EACH_PTR(client->srcs, src) {
					src->dir = BT_AUDIO_DIR_SOURCE;
					listener->endpoint(conn, dir, src);
				}
			}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0 */
		}

		if (listener->discover != NULL) {
			listener->discover(conn, 0, dir);
		}
	}

	return 0;
}
