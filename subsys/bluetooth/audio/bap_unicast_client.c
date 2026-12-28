/* @file
 * @brief Bluetooth Unicast Client
 */

/*
 * Copyright (c) 2020 Intel Corporation
 * Copyright (c) 2022-2026 Nordic Semiconductor ASA
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/audio/ascs.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/data.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

#include "../host/conn_internal.h"
#include "../host/hci_core.h"
#include "../host/iso_internal.h"

#include "ascs_internal.h"
#include "audio_internal.h"
#include "bap_endpoint.h"
#include "bap_iso.h"
#include "bap_unicast_client_internal.h"
#include "pacs_internal.h"

BUILD_ASSERT(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0 ||
		     CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0,
	     "CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT or "
	     "CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT shall be non-zero");

BUILD_ASSERT(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT == 0 ||
		     CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1,
	     "CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT shall be either 0 or > 1");

BUILD_ASSERT(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT == 0 ||
		     CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1,
	     "CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT shall be either 0 or > 1");

LOG_MODULE_REGISTER(bt_bap_unicast_client, CONFIG_BT_BAP_UNICAST_CLIENT_LOG_LEVEL);

#define BAP_HANDLE_UNUSED   0x0000U
struct bt_bap_unicast_client_ep {
	uint16_t handle;
	uint16_t cp_handle;
	struct bt_gatt_subscribe_params subscribe;
	struct bt_gatt_discover_params discover;
	struct bt_bap_ep ep;

	/* Bool to help handle different order of CP and ASE notification when releasing */
	bool release_requested;
	bool cp_ntf_pending;
};

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
static const struct bt_uuid *snk_uuid = BT_UUID_PACS_SNK;
static const struct bt_uuid *pacs_snk_loc_uuid = BT_UUID_PACS_SNK_LOC;
static const struct bt_uuid *ase_snk_uuid = BT_UUID_ASCS_ASE_SNK;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
static const struct bt_uuid *src_uuid = BT_UUID_PACS_SRC;
static const struct bt_uuid *pacs_src_loc_uuid = BT_UUID_PACS_SRC_LOC;
static const struct bt_uuid *ase_src_uuid = BT_UUID_ASCS_ASE_SRC;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
static const struct bt_uuid *pacs_supp_context_uuid = BT_UUID_PACS_SUPPORTED_CONTEXT;
static const struct bt_uuid *pacs_avail_ctx_uuid = BT_UUID_PACS_AVAILABLE_CONTEXT;
static const struct bt_uuid *cp_uuid = BT_UUID_ASCS_ASE_CP;

static struct bt_bap_unicast_group unicast_groups[UNICAST_GROUP_CNT];

enum unicast_client_flag {
	/* Held by the procedure that owns att_buf, net_buf and the GATT parameters */
	UNICAST_CLIENT_FLAG_BUSY,
	UNICAST_CLIENT_FLAG_DISCOVERY_IN_PROGRESS,
	/* UNICAST_CLIENT_FLAG_BUSY is held by a long read of a notified value */
	UNICAST_CLIENT_FLAG_LONG_READ,
	/* The long read in progress has been superseded and its result shall be discarded */
	UNICAST_CLIENT_FLAG_LONG_READ_DISCARD,

	UNICAST_CLIENT_FLAG_NUM_FLAGS, /* keep as last */
};

static struct unicast_client {
	struct bt_gatt_subscribe_params cp_subscribe;

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	struct bt_bap_unicast_client_ep snks[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT];
	struct bt_gatt_subscribe_params snk_pac_subscribe;
	struct bt_gatt_subscribe_params snk_loc_subscribe;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	struct bt_bap_unicast_client_ep srcs[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT];
	struct bt_gatt_subscribe_params src_pac_subscribe;
	struct bt_gatt_subscribe_params src_loc_subscribe;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
	struct bt_gatt_subscribe_params avail_ctx_subscribe;
	struct bt_gatt_subscribe_params supp_ctx_subscribe;

	/* TODO: We should be able to reduce the number of discover params for
	 * CCCD discovery, but requires additional work if it is to support an
	 * arbitrary number of EATT bearers, as control point and location CCCD
	 * discovery needs to be done in serial to avoid using the same discover
	 * parameters twice
	 */
	struct bt_gatt_discover_params src_pac_cc_disc;
	struct bt_gatt_discover_params snk_pac_cc_disc;
	struct bt_gatt_discover_params loc_cc_disc;
	struct bt_gatt_discover_params avail_ctx_cc_disc;
	struct bt_gatt_discover_params supp_ctx_cc_disc;

	/* Discovery parameters */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK) && defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	/* The direction is only stored if both directions are supported, as it is otherwise a
	 * constant value that can be provided by unicast_client_get_dir()
	 * Only valid when flags has UNICAST_CLIENT_FLAG_BUSY set
	 */
	enum bt_audio_dir dir;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK && CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
	union {
		struct bt_gatt_read_params read_params;
		struct bt_gatt_discover_params disc_params;
		struct bt_gatt_write_params write_params;
	};

	/* The att_buf needs to use the maximum ATT attribute size as a single
	 * PAC record may use the full size
	 */
	uint8_t att_buf[BT_ATT_MAX_ATTRIBUTE_LEN];
	struct net_buf_simple net_buf;
	struct k_work_delayable long_read_work;
	bt_gatt_read_func_t long_read_func;
	uint16_t long_read_handle;

	ATOMIC_DEFINE(flags, UNICAST_CLIENT_FLAG_NUM_FLAGS);
} uni_cli_insts[CONFIG_BT_MAX_CONN];

static sys_slist_t unicast_client_cbs = SYS_SLIST_STATIC_INIT(&unicast_client_cbs);

/* Returns the direction of the ongoing discovery procedure.
 *
 * If only a single direction is supported, then the direction is a constant value and the
 * @p client is unused.
 */
static enum bt_audio_dir unicast_client_get_dir(const struct unicast_client *client)
{
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK) && defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	return client->dir;
#elif defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	ARG_UNUSED(client);

	return BT_AUDIO_DIR_SINK;
#else
	ARG_UNUSED(client);

	return BT_AUDIO_DIR_SOURCE;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK && CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
}

static void unicast_client_set_dir(struct unicast_client *client, enum bt_audio_dir dir)
{
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK) && defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	client->dir = dir;
#else
	ARG_UNUSED(client);
	ARG_UNUSED(dir);
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK && CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
}

static void unicast_client_clear_dir(struct unicast_client *client)
{
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK) && defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	client->dir = 0U;
#else
	ARG_UNUSED(client);
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK && CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
}

/* TODO: Move the functions to avoid these prototypes */
static int unicast_client_ep_set_metadata(struct bt_bap_ep *ep, void *data, uint8_t len);

static int unicast_client_ep_set_codec_cfg(struct bt_bap_ep *ep, uint8_t id, uint16_t cid,
					   uint16_t vid, void *data, uint8_t len);
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
static int unicast_client_ep_start(struct bt_bap_ep *ep, struct net_buf_simple *buf);
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

static int unicast_client_ase_discover(struct bt_conn *conn, uint16_t start_handle);
static void reset_att_buf(struct unicast_client *client);
static void release_att_buf(struct unicast_client *client);

static void unicast_client_reset(struct bt_bap_ep *ep, uint8_t reason);

static void delayed_long_read_handler(struct k_work *work);
static void unicast_client_ep_set_status(const struct bt_conn *conn, struct bt_bap_ep *ep,
					 struct net_buf_simple *buf, bool is_notification);

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
static int unicast_client_send_start(struct bt_bap_ep *ep)
{
	if (ep->receiver_ready != true || ep->dir != BT_AUDIO_DIR_SOURCE) {
		LOG_DBG("Invalid ep %p %u %s", ep, ep->receiver_ready,
			bt_audio_dir_to_str(ep->dir));

		return -EINVAL;
	}

	struct bt_ascs_start_op *req;
	struct net_buf_simple *buf;
	int err;

	buf = bt_bap_unicast_client_ep_create_pdu(ep->stream->conn, BT_ASCS_START_OP);
	if (buf == NULL) {
		LOG_DBG("Could not create PDU");
		return -EBUSY;
	}

	req = net_buf_simple_add(buf, sizeof(*req));
	req->num_ases = 1U;

	err = unicast_client_ep_start(ep, buf);
	if (err != 0) {
		LOG_DBG("unicast_client_ep_start failed: %d", err);
		release_att_buf(&uni_cli_insts[bt_conn_index(ep->stream->conn)]);

		return err;
	}

	err = bt_bap_unicast_client_ep_send(ep->stream->conn, ep, buf);
	if (err != 0) {
		LOG_DBG("bt_bap_unicast_client_ep_send failed: %d", err);

		return err;
	}

	return 0;
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

static bool unicast_client_ep_idle_state(struct bt_bap_ep *ep);

static struct bt_bap_stream *audio_stream_by_ep_id(const struct bt_conn *conn, uint8_t id)
{
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK) || defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	const uint8_t conn_index = bt_conn_index(conn);
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK || CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	for (size_t i = 0U; i < ARRAY_SIZE(uni_cli_insts[conn_index].snks); i++) {
		const struct bt_bap_unicast_client_ep *client_ep =
			&uni_cli_insts[conn_index].snks[i];

		if (client_ep->ep.id == id) {
			return client_ep->ep.stream;
		}
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	for (size_t i = 0U; i < ARRAY_SIZE(uni_cli_insts[conn_index].srcs); i++) {
		const struct bt_bap_unicast_client_ep *client_ep =
			&uni_cli_insts[conn_index].srcs[i];

		if (client_ep->ep.id == id) {
			return client_ep->ep.stream;
		}
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	return NULL;
}

static void reset_att_buf(struct unicast_client *client)
{
	net_buf_simple_init_with_data(&client->net_buf, &client->att_buf, sizeof(client->att_buf));
	net_buf_simple_reset(&client->net_buf);
}

/* Shall only be called by the holder of UNICAST_CLIENT_FLAG_BUSY */
static void release_att_buf(struct unicast_client *client)
{
	reset_att_buf(client);
	atomic_clear_bit(client->flags, UNICAST_CLIENT_FLAG_BUSY);
}

#if defined(CONFIG_BT_AUDIO_RX)
static void unicast_client_ep_iso_recv(struct bt_iso_chan *chan,
				       const struct bt_iso_recv_info *info, struct net_buf *buf)
{
	struct bt_bap_iso *iso = CONTAINER_OF(chan, struct bt_bap_iso, chan);
	const struct bt_bap_stream_ops *ops;
	struct bt_bap_stream *stream;
	struct bt_bap_ep *ep = iso->rx.ep;

	if (ep == NULL) {
		/* In the case that the CIS has been setup as bidirectional, and
		 * only one of the directions have an ASE configured yet,
		 * we should only care about valid ISO packets when doing this
		 * check. The reason is that some controllers send HCI ISO data
		 * packets to the host, even if no SDU was sent on the remote
		 * side. This basically means that empty PDUs are sent to the
		 * host as HCI ISO data packets, which we should just ignore
		 */
		if ((info->flags & BT_ISO_FLAGS_VALID) != 0) {
			LOG_DBG("Valid ISO packet of len %zu received for iso %p not bound with ep",
				net_buf_frags_len(buf), chan);
		}

		return;
	}

	if (ep->state != BT_BAP_EP_STATE_STREAMING) {
		if (IS_ENABLED(CONFIG_BT_BAP_DEBUG_STREAM_DATA)) {
			LOG_DBG("ep %p is not in the streaming state: %s", ep,
				bt_bap_ep_state_str(ep->state));
		}

		return;
	}

	stream = ep->stream;
	if (stream == NULL) {
		LOG_ERR("No stream for ep %p", ep);
		return;
	}

	ops = stream->ops;

	if (IS_ENABLED(CONFIG_BT_BAP_DEBUG_STREAM_DATA)) {
		LOG_DBG("stream %p ep %p len %zu", stream, ep, net_buf_frags_len(buf));
	}

	if (ops != NULL && ops->recv != NULL) {
		ops->recv(stream, info, buf);
	} else {
		LOG_WRN("No callback for recv set");
	}
}
#endif /* CONFIG_BT_AUDIO_RX */

#if defined(CONFIG_BT_AUDIO_TX)
static void unicast_client_ep_iso_sent(struct bt_iso_chan *chan)
{
	struct bt_bap_iso *iso = CONTAINER_OF(chan, struct bt_bap_iso, chan);
	struct bt_bap_stream *stream;
	struct bt_bap_ep *ep = iso->tx.ep;

	if (ep == NULL) {
		LOG_ERR("iso %p not bound with ep", chan);
		return;
	}

	stream = ep->stream;
	if (stream == NULL) {
		LOG_ERR("No stream for ep %p", ep);
		return;
	}

	if (IS_ENABLED(CONFIG_BT_BAP_DEBUG_STREAM_DATA)) {
		LOG_DBG("stream %p ep %p", stream, ep);
	}

	if (stream->ops != NULL && stream->ops->sent != NULL) {
		stream->ops->sent(stream);
	}
}
#endif /* CONFIG_BT_AUDIO_TX */

static void unicast_client_ep_iso_connected(struct bt_bap_ep *ep)
{
	const struct bt_bap_stream_ops *stream_ops;
	struct bt_bap_stream *stream = ep->stream;

	if (stream == NULL) {
		LOG_ERR("No stream for ep %p", ep);
		return;
	}

	if (stream->group == NULL) {
		LOG_ERR("No group for stream %p for ep %p", stream, ep);
		return;
	}

	((struct bt_bap_unicast_group *)stream->group)->has_been_connected = true;

	if (ep->state != BT_BAP_EP_STATE_QOS_CONFIGURED && ep->state != BT_BAP_EP_STATE_ENABLING) {
		LOG_DBG("endpoint in invalid state: %s", bt_bap_ep_state_str(ep->state));
		return;
	}

	LOG_DBG("stream %p ep %p dir %s receiver_ready %u", stream, ep,
		bt_audio_dir_to_str(ep->dir), ep->receiver_ready);

#if defined(CONFIG_BT_BAP_DEBUG_STREAM_SEQ_NUM)
	/* reset sequence number */
	stream->_prev_seq_num = 0U;
#endif /* CONFIG_BT_BAP_DEBUG_STREAM_SEQ_NUM */

	stream_ops = stream->ops;
	if (stream_ops != NULL && stream_ops->connected != NULL) {
		stream_ops->connected(stream);
	}
}

static void unicast_client_iso_connected(struct bt_iso_chan *chan)
{
	struct bt_bap_iso *iso = CONTAINER_OF(chan, struct bt_bap_iso, chan);

	if (iso->rx.ep == NULL && iso->tx.ep == NULL) {
		LOG_ERR("iso %p not bound with ep", chan);
		return;
	}

	if (iso->rx.ep != NULL) {
		unicast_client_ep_iso_connected(iso->rx.ep);
	}

	if (iso->tx.ep != NULL) {
		unicast_client_ep_iso_connected(iso->tx.ep);
	}
}

static void unicast_client_ep_iso_disconnected(struct bt_bap_ep *ep, uint8_t reason)
{
	const struct bt_bap_stream_ops *stream_ops;
	struct bt_bap_stream *stream;

	stream = ep->stream;
	if (stream == NULL) {
		LOG_ERR("Stream not associated with an ep");
		return;
	}

	LOG_DBG("stream %p ep %p reason 0x%02x", stream, ep, reason);
	ep->reason = reason;

	stream_ops = stream->ops;
	if (stream_ops != NULL && stream_ops->disconnected != NULL) {
		stream_ops->disconnected(stream, reason);
	}

	/* If we were in the idle state when we started the ISO disconnection
	 * then we need to call unicast_client_ep_idle_state again when
	 * the ISO has finalized the disconnection
	 */
	if (ep->state == BT_BAP_EP_STATE_IDLE) {
		(void)unicast_client_ep_idle_state(ep);
	}
}

static void unicast_client_iso_disconnected(struct bt_iso_chan *chan, uint8_t reason)
{
	struct bt_bap_iso *iso = CONTAINER_OF(chan, struct bt_bap_iso, chan);

	if (iso->rx.ep == NULL && iso->tx.ep == NULL) {
		LOG_ERR("iso %p not bound with ep", chan);
		return;
	}

	if (iso->rx.ep != NULL) {
		unicast_client_ep_iso_disconnected(iso->rx.ep, reason);
	}

	if (iso->tx.ep != NULL) {
		unicast_client_ep_iso_disconnected(iso->tx.ep, reason);
	}
}

static struct bt_iso_chan_ops unicast_client_iso_ops = {
#if defined(CONFIG_BT_AUDIO_RX)
	.recv = unicast_client_ep_iso_recv,
#endif /* CONFIG_BT_AUDIO_RX */
#if defined(CONFIG_BT_AUDIO_TX)
	.sent = unicast_client_ep_iso_sent,
#endif /* CONFIG_BT_AUDIO_TX */
	.connected = unicast_client_iso_connected,
	.disconnected = unicast_client_iso_disconnected,
};

bool bt_bap_unicast_client_has_ep(const struct bt_bap_ep *ep)
{
	for (size_t i = 0U; i < ARRAY_SIZE(uni_cli_insts); i++) {
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
		if (PART_OF_ARRAY(uni_cli_insts[i].snks, ep)) {
			return true;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
		if (PART_OF_ARRAY(uni_cli_insts[i].srcs, ep)) {
			return true;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
	}

	return false;
}

static struct bt_conn *unicast_client_get_conn(const struct unicast_client *client)
{
	return bt_conn_lookup_index((uint8_t)ARRAY_INDEX(uni_cli_insts, client));
}

struct bt_conn *bt_bap_unicast_client_ep_get_conn(const struct bt_bap_ep *ep)
{
	for (size_t i = 0U; i < ARRAY_SIZE(uni_cli_insts); i++) {
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
		if (PART_OF_ARRAY(uni_cli_insts[i].snks, ep)) {
			struct bt_bap_unicast_client_ep *client_ep =
				CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);

			if (client_ep->handle == BAP_HANDLE_UNUSED) {
				return NULL;
			}

			return bt_conn_lookup_index((uint8_t)i);
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
		if (PART_OF_ARRAY(uni_cli_insts[i].srcs, ep)) {
			struct bt_bap_unicast_client_ep *client_ep =
				CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);

			if (client_ep->handle == BAP_HANDLE_UNUSED) {
				return NULL;
			}

			return bt_conn_lookup_index((uint8_t)i);
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
	}

	return NULL;
}

static void unicast_client_ep_init(struct bt_bap_ep *ep, uint16_t handle, uint8_t dir)
{
	struct bt_bap_unicast_client_ep *client_ep;

	LOG_DBG("ep %p dir %s handle 0x%04x", ep, bt_audio_dir_to_str(dir), handle);

	client_ep = CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);

	(void)memset(ep, 0, sizeof(*ep));
	client_ep->handle = handle;
	ep->id = 0U;
	ep->dir = dir;
	ep->reason = BT_HCI_ERR_SUCCESS;
}

static struct bt_bap_ep *unicast_client_ep_find(struct bt_conn *conn, uint16_t handle)
{
	uint8_t index;

	index = bt_conn_index(conn);

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	for (size_t i = 0U; i < ARRAY_SIZE(uni_cli_insts[index].snks); i++) {
		struct bt_bap_unicast_client_ep *client_ep = &uni_cli_insts[index].snks[i];

		if ((handle && client_ep->handle == handle) || (!handle && client_ep->handle)) {
			return &client_ep->ep;
		}
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	for (size_t i = 0U; i < ARRAY_SIZE(uni_cli_insts[index].srcs); i++) {
		struct bt_bap_unicast_client_ep *client_ep = &uni_cli_insts[index].srcs[i];

		if ((handle && client_ep->handle == handle) || (!handle && client_ep->handle)) {
			return &client_ep->ep;
		}
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	return NULL;
}

struct bt_bap_iso *bt_bap_unicast_client_new_audio_iso(void)
{
	struct bt_bap_iso *bap_iso;

	bap_iso = bt_bap_iso_new();
	if (bap_iso == NULL) {
		return NULL;
	}

	bt_bap_iso_init(bap_iso, &unicast_client_iso_ops);

	LOG_DBG("New bap_iso %p", bap_iso);

	return bap_iso;
}

static struct bt_bap_ep *unicast_client_ep_new(struct bt_conn *conn, enum bt_audio_dir dir,
					       uint16_t handle)
{
	size_t i, size;
	uint8_t index;
	struct bt_bap_unicast_client_ep *cache;

	index = bt_conn_index(conn);

	switch (dir) {
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	case BT_AUDIO_DIR_SINK:
		cache = uni_cli_insts[index].snks;
		size = ARRAY_SIZE(uni_cli_insts[index].snks);
		break;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	case BT_AUDIO_DIR_SOURCE:
		cache = uni_cli_insts[index].srcs;
		size = ARRAY_SIZE(uni_cli_insts[index].srcs);
		break;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
	default:
		return NULL;
	}

	for (i = 0U; i < size; i++) {
		struct bt_bap_unicast_client_ep *client_ep = &cache[i];

		if (!client_ep->handle) {
			unicast_client_ep_init(&client_ep->ep, handle, dir);
			return &client_ep->ep;
		}
	}

	return NULL;
}

static struct bt_bap_ep *unicast_client_ep_get(struct bt_conn *conn, enum bt_audio_dir dir,
					       uint16_t handle)
{
	struct bt_bap_ep *ep;

	ep = unicast_client_ep_find(conn, handle);
	if (ep || !handle) {
		return ep;
	}

	return unicast_client_ep_new(conn, dir, handle);
}

static void release_long_read(struct unicast_client *client)
{
	atomic_clear_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ_DISCARD);
	atomic_clear_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ);
	release_att_buf(client);
}

/**
 * @brief Clear data related to long reads
 *
 * Once we have pulled all the data from the buffer, we can release the buffer and the busy flag
 * held by the long read. This function should be called after all data from the buffer has been
 * properly applied, but before the application callbacks are called, so that an application can
 * perform a new operation in the callback
 */
static void clear_and_reset_if_long_read(const struct bt_conn *conn,
					 const struct net_buf_simple *buf)
{
	struct unicast_client *client;

	if (conn == NULL) {
		/* Local operation, no buffers used */
		return;
	}

	client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p buf %p (long_buf %p) func %p", conn, buf, &client->net_buf,
		client->long_read_func);

	/* Other users of the buffer, such as discovery, keep the busy flag until they complete */
	if (buf == &client->net_buf &&
	    atomic_test_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ)) {
		LOG_DBG("Resetting long read for %p", conn);

		client->long_read_func = NULL;
		client->long_read_handle = BAP_HANDLE_UNUSED;
		release_long_read(client);
	}
}

/**
 * @brief Release the long read in progress if it has been superseded
 *
 * The long read function and handle are not cleared, as they may describe a pending long read of
 * the newer value.
 *
 * @return true if the long read was superseded and released, else false
 */
static bool long_read_discarded(struct unicast_client *client)
{
	if (!atomic_test_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ_DISCARD)) {
		return false;
	}

	LOG_DBG("Discarding superseded long read for client %p", client);
	release_long_read(client);

	return true;
}

static void unicast_client_ep_set_local_idle_state(struct bt_bap_ep *ep)
{
	struct bt_conn *conn = ep->stream != NULL ? ep->stream->conn : NULL;
	struct bt_ascs_ase_status status = {
		.id = ep->id,
		.state = BT_BAP_EP_STATE_IDLE,
	};
	struct net_buf_simple buf;

	net_buf_simple_init_with_data(&buf, &status, sizeof(status));

	unicast_client_ep_set_status(conn, ep, &buf, false);
}

static void unicast_client_notify_location(struct bt_conn *conn, enum bt_audio_dir dir,
					   enum bt_audio_location loc)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->location != NULL) {
			listener->location(conn, dir, loc);
		}
	}
}

static void unicast_client_notify_available_contexts(struct bt_conn *conn,
						     enum bt_audio_context snk_ctx,
						     enum bt_audio_context src_ctx)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->available_contexts != NULL) {
			listener->available_contexts(conn, snk_ctx, src_ctx);
		}
	}
}

static void unicast_client_notify_pac_record(struct bt_conn *conn,
					     const struct bt_audio_codec_cap *codec_cap,
					     enum bt_audio_dir dir)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	/* TBD: Since the PAC records are optionally notifiable we may want to supply the
	 * index and total count of records in the callback, so that it easier for the
	 * upper layers to determine when a new set of PAC records is being reported.
	 */

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->pac_record != NULL) {
			listener->pac_record(conn, dir, codec_cap);
		}
	}
}

static void unicast_client_notify_endpoint(struct bt_conn *conn, struct bt_bap_ep *ep)
{
	const struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	struct bt_bap_unicast_client_cb *listener, *next;
	const enum bt_audio_dir dir = unicast_client_get_dir(client);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->endpoint != NULL) {
			listener->endpoint(conn, dir, ep);
		}
	}
}

static void unicast_client_discover_complete(struct bt_conn *conn, int err)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	struct bt_bap_unicast_client_cb *listener, *next;
	const enum bt_audio_dir dir = unicast_client_get_dir(client);

	/* Discover complete - Reset discovery values */
	__ASSERT(!atomic_test_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ),
		 "Long read in progress during discovery");
	unicast_client_clear_dir(client);
	reset_att_buf(client);
	atomic_clear(client->flags);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->discover != NULL) {
			listener->discover(conn, err, dir);
		}
	}
}

static void unicast_client_notify_ep_config(struct bt_bap_stream *stream,
					    enum bt_bap_ascs_rsp_code rsp_code,
					    enum bt_bap_ascs_reason reason)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->config != NULL) {
			listener->config(stream, rsp_code, reason);
		}
	}
}

static void unicast_client_notify_ep_qos(struct bt_bap_stream *stream,
					 enum bt_bap_ascs_rsp_code rsp_code,
					 enum bt_bap_ascs_reason reason)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->qos != NULL) {
			listener->qos(stream, rsp_code, reason);
		}
	}
}

static void unicast_client_notify_ep_enable(struct bt_bap_stream *stream,
					    enum bt_bap_ascs_rsp_code rsp_code,
					    enum bt_bap_ascs_reason reason)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->enable != NULL) {
			listener->enable(stream, rsp_code, reason);
		}
	}
}

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
static void unicast_client_notify_ep_start(struct bt_bap_stream *stream,
					   enum bt_bap_ascs_rsp_code rsp_code,
					   enum bt_bap_ascs_reason reason)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->start != NULL) {
			listener->start(stream, rsp_code, reason);
		}
	}
}

static void unicast_client_notify_ep_stop(struct bt_bap_stream *stream,
					  enum bt_bap_ascs_rsp_code rsp_code,
					  enum bt_bap_ascs_reason reason)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->stop != NULL) {
			listener->stop(stream, rsp_code, reason);
		}
	}
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

static void unicast_client_notify_ep_disable(struct bt_bap_stream *stream,
					     enum bt_bap_ascs_rsp_code rsp_code,
					     enum bt_bap_ascs_reason reason)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->disable != NULL) {
			listener->disable(stream, rsp_code, reason);
		}
	}
}

static void unicast_client_notify_ep_metadata(struct bt_bap_stream *stream,
					      enum bt_bap_ascs_rsp_code rsp_code,
					      enum bt_bap_ascs_reason reason)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->metadata != NULL) {
			listener->metadata(stream, rsp_code, reason);
		}
	}
}

static void unicast_client_notify_ep_released(struct bt_bap_stream *stream,
					      enum bt_bap_ascs_rsp_code rsp_code,
					      enum bt_bap_ascs_reason reason)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->release != NULL) {
			listener->release(stream, rsp_code, reason);
		}
	}
}

static bool unicast_client_ep_idle_state(struct bt_bap_ep *ep)
{
	struct bt_bap_unicast_client_ep *client_ep =
		CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);
	struct bt_bap_stream *stream = ep->stream;

	ep->receiver_ready = false;

	if (stream == NULL) {
		return false;
	}

	/* If CIS is connected, disconnect and wait for CIS disconnection */
	if (bt_bap_stream_can_disconnect(stream)) {
		int err;

		LOG_DBG("Disconnecting stream");
		err = bt_bap_stream_disconnect(stream);

		if (err != 0) {
			LOG_ERR("Failed to disconnect stream: %d", err);
		}

		return false;
	} else if (ep->iso != NULL && ep->iso->chan.state == BT_ISO_STATE_DISCONNECTING) {
		/* Wait for disconnection */
		return false;
	}

	bt_bap_stream_reset(stream);

	/* Notify upper layer */
	if (client_ep->release_requested) {
		client_ep->release_requested = false;

		if (client_ep->cp_ntf_pending) {
			/* In case that we get the idle state notification before the CP
			 * notification we trigger the CP callback now, as after this we won't be
			 * able to find the stream by the ASE ID
			 */
			client_ep->cp_ntf_pending = false;

			unicast_client_notify_ep_released(stream, BT_BAP_ASCS_RSP_CODE_SUCCESS,
							  BT_BAP_ASCS_REASON_NONE);
		}
	}

	return true;
}

static void unicast_client_ep_qos_update(struct bt_bap_ep *ep,
					 const struct bt_ascs_ase_status_qos *qos)
{
	struct bt_iso_chan_io_qos *iso_io_qos;

	LOG_DBG("ep %p dir %s bap_iso %p", ep, bt_audio_dir_to_str(ep->dir), ep->iso);

	if (ep->dir == BT_AUDIO_DIR_SOURCE) {
		/* If the endpoint is a source, then we need to
		 * reset our RX parameters
		 */
		iso_io_qos = &ep->iso->rx.qos;
	} else if (ep->dir == BT_AUDIO_DIR_SINK) {
		/* If the endpoint is a sink, then we need to
		 * reset our TX parameters
		 */
		iso_io_qos = &ep->iso->tx.qos;
	} else {
		__ASSERT(false, "Invalid ep->dir: %u", ep->dir);
		return;
	}

	iso_io_qos->phy = qos->phy;
	iso_io_qos->sdu = sys_le16_to_cpu(qos->sdu);
	iso_io_qos->rtn = qos->rtn;
}

static bool unicast_client_ep_config_state(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	struct bt_bap_unicast_client_ep *client_ep =
		CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);
	struct bt_ascs_ase_status_config *cfg;
	struct bt_bap_qos_cfg_pref *pref;
	struct bt_bap_stream *stream;
	void *cc;

	ep->receiver_ready = false;

	if (client_ep->release_requested) {
		LOG_DBG("Released was requested, change local state to idle");
		ep->reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;
		unicast_client_ep_set_local_idle_state(ep);
		return false;
	}

	if (buf->len < sizeof(*cfg)) {
		LOG_ERR("Config status too short");
		return false;
	}

	stream = ep->stream;
	if (stream == NULL) {
		LOG_WRN("No stream active for endpoint");
		return false;
	}

	__ASSERT(stream->codec_cfg == &ep->codec_cfg, "Stream %p not attached to ep %p", stream,
		 ep);

	cfg = net_buf_simple_pull_mem(buf, sizeof(*cfg));

	if (buf->len < cfg->cc_len) {
		LOG_ERR("Malformed ASE Config status: buf->len %u < %u cc_len", buf->len,
			cfg->cc_len);
		return false;
	}

	cc = net_buf_simple_pull_mem(buf, cfg->cc_len);

	pref = &stream->ep->qos_pref;

	/* Convert to interval representation so they can be matched by QoS */
	pref->unframed_supported = cfg->framing == BT_ASCS_QOS_FRAMING_UNFRAMED;
	pref->phy = cfg->phy;
	pref->rtn = cfg->rtn;
	pref->latency = sys_le16_to_cpu(cfg->latency);
	pref->pd_min = sys_get_le24(cfg->pd_min);
	pref->pd_max = sys_get_le24(cfg->pd_max);
	pref->pref_pd_min = sys_get_le24(cfg->prefer_pd_min);
	pref->pref_pd_max = sys_get_le24(cfg->prefer_pd_max);

	LOG_DBG("dir %s unframed_supported 0x%02x phy 0x%02x rtn %u "
		"latency %u pd_min %u pd_max %u pref_pd_min %u pref_pd_max %u codec 0x%02x ",
		bt_audio_dir_to_str(ep->dir), pref->unframed_supported, pref->phy, pref->rtn,
		pref->latency, pref->pd_min, pref->pd_max, pref->pref_pd_min, pref->pref_pd_max,
		cfg->codec.id);

	if (!bt_bap_valid_qos_pref(pref)) {
		LOG_DBG("Invalid QoS preferences");
		memset(pref, 0, sizeof(*pref));

		/* If the sever provide an invalid QoS preferences we treat it as an error and do
		 * nothing
		 */
		return false;
	}

	unicast_client_ep_set_codec_cfg(ep, cfg->codec.id, sys_le16_to_cpu(cfg->codec.cid),
					sys_le16_to_cpu(cfg->codec.vid), cc, cfg->cc_len);

	return true;
}

static bool unicast_client_ep_qos_state(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	const enum bt_audio_dir dir = ep->dir;
	struct bt_ascs_ase_status_qos *qos;
	struct bt_bap_unicast_group *group;
	struct bt_bap_stream *stream;

	ep->receiver_ready = false;

	if (buf->len < sizeof(*qos)) {
		LOG_DBG("QoS status too short");
		return false;
	}

	stream = ep->stream;
	if (stream == NULL) {
		LOG_DBG("No stream active for endpoint");
		return false;
	}

	if (stream->group == NULL) {
		LOG_DBG("Stream %p is not configured to a group", stream);
		return false;
	}

	qos = net_buf_simple_pull_mem(buf, sizeof(*qos));

	/* Update existing QoS configuration */
	unicast_client_ep_qos_update(ep, qos);

	ep->cig_id = qos->cig_id;
	ep->cis_id = qos->cis_id;
	ep->qos.interval = sys_get_le24(qos->interval);
	ep->qos.framing = qos->framing;
	ep->qos.phy = qos->phy;
	ep->qos.sdu = sys_le16_to_cpu(qos->sdu);
	ep->qos.rtn = qos->rtn;
	ep->qos.latency = sys_le16_to_cpu(qos->latency);
	ep->qos.pd = sys_get_le24(qos->pd);

	LOG_DBG("dir %s cig 0x%02x cis 0x%02x codec 0x%02x interval %u "
		"framing 0x%02x phy 0x%02x rtn %u latency %u pd %u",
		bt_audio_dir_to_str(dir), ep->cig_id, ep->cis_id, stream->codec_cfg->id,
		ep->qos.interval, ep->qos.framing, ep->qos.phy, ep->qos.rtn, ep->qos.latency,
		ep->qos.pd);

	__ASSERT_NO_MSG(stream->group != NULL);
	group = (struct bt_bap_unicast_group *)stream->group;
	if (dir == BT_AUDIO_DIR_SINK) {
		if (group->sink_pd == BT_BAP_PD_UNSET) {
			LOG_WRN("Group %p sink_pd is unset group", group);
		} else {
			if (group->sink_pd != ep->qos.pd) {
				LOG_WRN("Sink stream %p PD %u does not match the sink PD %u of the "
					"group %p",
					stream, ep->qos.pd, group->sink_pd, group);
			}
		}
	} else if (dir == BT_AUDIO_DIR_SOURCE) {
		if (group->source_pd == BT_BAP_PD_UNSET) {
			LOG_WRN("Group %p source_pd is unset group", group);
		} else {
			if (group->source_pd != ep->qos.pd) {
				LOG_WRN("Source stream %p PD %u does not match the source PD %u of "
					"the group %p",
					stream, ep->qos.pd, group->source_pd, group);
			}
		}
	} else {
		__ASSERT(false, "Invalid dir %d", dir);
	}

	/* Disconnect ISO if connected */
	if (bt_bap_stream_can_disconnect(stream)) {
		const int err = bt_bap_stream_disconnect(stream);

		if (err != 0) {
			LOG_ERR("Failed to disconnect stream: %d", err);
		}
	}

	stream->qos = &ep->qos;

	return true;
}

static bool unicast_client_ep_enabling_state(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	struct bt_ascs_ase_status_enable *enable;
	struct bt_bap_stream *stream;
	void *metadata;

	if (buf->len < sizeof(*enable)) {
		LOG_ERR("Enabling status too short");
		return false;
	}

	stream = ep->stream;
	if (stream == NULL) {
		LOG_ERR("No stream active for endpoint");
		return false;
	}

	enable = net_buf_simple_pull_mem(buf, sizeof(*enable));

	if (buf->len < enable->metadata_len) {
		LOG_ERR("Malformed PDU: remaining len %u expected %u", buf->len,
			enable->metadata_len);
		return false;
	}

	metadata = net_buf_simple_pull_mem(buf, enable->metadata_len);

	LOG_DBG("dir %s cig 0x%02x cis 0x%02x", bt_audio_dir_to_str(ep->dir), ep->cig_id,
		ep->cis_id);

	unicast_client_ep_set_metadata(ep, metadata, enable->metadata_len);

	return true;
}

static bool unicast_client_ep_streaming_state(struct bt_bap_ep *ep, struct net_buf_simple *buf,
					      bool state_changed)
{
	struct bt_ascs_ase_status_stream *stream_status;
	struct bt_bap_stream *stream;
	void *metadata;

	if (buf->len < sizeof(struct bt_ascs_ase_status_stream)) {
		LOG_ERR("Streaming status too short");
		return false;
	}

	stream = ep->stream;
	if (stream == NULL) {
		LOG_ERR("No stream active for endpoint");
		return false;
	}

	stream_status = net_buf_simple_pull_mem(buf, sizeof(*stream_status));

	if (buf->len < stream_status->metadata_len) {
		LOG_ERR("Malformed PDU: remaining len %u expected %u", buf->len,
			stream_status->metadata_len);
		return false;
	}

	metadata = net_buf_simple_pull_mem(buf, stream_status->metadata_len);

	LOG_DBG("dir %s cig 0x%02x cis 0x%02x", bt_audio_dir_to_str(ep->dir), ep->cig_id,
		ep->cis_id);

	unicast_client_ep_set_metadata(ep, metadata, stream_status->metadata_len);

	/* Notify upper layer
	 *
	 * If the state did not change then only the metadata was changed
	 */
	if (state_changed) {
		/* Setup the ISO data path when the stream is started. We could do it earlier when
		 * the CIS is connected, but then we would just receive audio data that we would
		 * then just discard
		 */
		bt_bap_setup_iso_data_path(stream);
	}

	return true;
}

static bool unicast_client_ep_disabling_state(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	struct bt_bap_stream *stream;

	ep->receiver_ready = false;

	if (buf->len < sizeof(struct bt_ascs_ase_status_disable)) {
		LOG_ERR("Disabling status too short");
		return false;
	}

	stream = ep->stream;
	if (stream == NULL) {
		LOG_ERR("No stream active for endpoint");
		return false;
	}

	LOG_DBG("dir %s cig 0x%02x cis 0x%02x", bt_audio_dir_to_str(ep->dir), ep->cig_id,
		ep->cis_id);

	return true;
}

static bool unicast_client_ep_releasing_state(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	struct bt_bap_stream *stream;

	ARG_UNUSED(buf);

	ep->receiver_ready = false;

	stream = ep->stream;
	if (stream == NULL) {
		LOG_ERR("No stream active for endpoint");
		return false;
	}

	LOG_DBG("dir %s", bt_audio_dir_to_str(ep->dir));

	if (bt_bap_stream_can_disconnect(stream)) {
		/* The Unicast Client shall terminate any CIS established for
		 * that ASE by following the Connected Isochronous Stream
		 * Terminate procedure defined in Volume 3, Part C,
		 * Section 9.3.15 in when the Unicast Client has determined
		 * that the ASE is in the Releasing state.
		 */
		const int err = bt_bap_stream_disconnect(stream);

		if (err != 0) {
			LOG_ERR("Failed to disconnect stream: %d", err);
		}
	}

	return true;
}

static void unicast_client_ep_notify_app(struct bt_bap_stream *stream, bool state_changed,
					 enum bt_bap_ep_state new_state,
					 enum bt_bap_ep_state old_state, enum bt_audio_dir dir,
					 uint8_t reason)
{
	const struct bt_bap_stream_ops *ops;

	/* Nothing more to do if there are no stream and/or no callbacks */
	if (stream == NULL) {
		return;
	}

	ops = stream->ops;
	if (ops == NULL) {
		return;
	}

	switch (new_state) {
	case BT_BAP_EP_STATE_IDLE:
		if (ops->released != NULL) {
			ops->released(stream);
		} else {
			LOG_WRN("No callback for released set");
		}
		break;
	case BT_BAP_EP_STATE_CODEC_CONFIGURED:

		/* Notify upper layer */
		if (ops->codec_configured != NULL) {
			ops->codec_configured(stream, &stream->ep->qos_pref);
		} else {
			LOG_WRN("No callback for codec_configured set");
		}
		break;
	case BT_BAP_EP_STATE_QOS_CONFIGURED:
		if (dir == BT_AUDIO_DIR_SINK) {
			/* If the old state was enabling or streaming, then the sink
			 * ASE has been disabled. Since the sink ASE does not have a
			 * disabling state, we can check if by comparing the old_state
			 */
			const bool disabled = old_state == BT_BAP_EP_STATE_ENABLING ||
					      old_state == BT_BAP_EP_STATE_STREAMING;

			if (disabled) {
				if (ops->disabled != NULL) {
					ops->disabled(stream);
				}

				if (ops->stopped != NULL) {
					ops->stopped(stream, reason);
				}
			}
		} else if (dir == BT_AUDIO_DIR_SOURCE) {
			if (old_state == BT_BAP_EP_STATE_DISABLING && ops->stopped != NULL) {
				/* We left the disabling state, let the upper layers know that the
				 * stream is stopped
				 */

				ops->stopped(stream, reason);
			}
		} else {
			__ASSERT(false, "Invalid dir: %d", dir);
		}

		if (ops->qos_configured != NULL) {
			ops->qos_configured(stream);
		} else {
			LOG_WRN("No callback for qos_configured set");
		}
		break;
	case BT_BAP_EP_STATE_ENABLING:
		/* If the state did not change then only the metadata was changed */
		if (state_changed) {
			if (ops->enabled != NULL) {
				ops->enabled(stream);
			} else {
				LOG_WRN("No callback for enabled set");
			}
		} else {
			if (ops->metadata_updated != NULL) {
				ops->metadata_updated(stream);
			} else {
				LOG_WRN("No callback for metadata_updated set");
			}
		}
		break;
	case BT_BAP_EP_STATE_STREAMING:
		/* If the state did not change then only the metadata was changed */
		if (state_changed) {
			if (ops->started != NULL) {
				ops->started(stream);
			} else {
				LOG_WRN("No callback for started set");
			}
		} else {
			if (ops->metadata_updated != NULL) {
				ops->metadata_updated(stream);
			} else {
				LOG_WRN("No callback for metadata_updated set");
			}
		}
		break;
	case BT_BAP_EP_STATE_DISABLING:
		if (ops->disabled != NULL) {
			ops->disabled(stream);
		} else {
			LOG_WRN("No callback for disabled set");
		}
		break;
	case BT_BAP_EP_STATE_RELEASING:
		/* Call the `disable` `stopped` callback if we leave the BT_BAP_EP_STATE_STREAMING
		 * state for any reason
		 */
		if (state_changed && old_state == BT_BAP_EP_STATE_STREAMING) {
			if (ops->disabled != NULL) {
				ops->disabled(stream);
			}

			if (ops->stopped != NULL) {
				ops->stopped(stream, reason);
			}
		}
		break;
	default:
		LOG_WRN("Unexpected new_state: %d", new_state);
		break;
	}
}

static void unicast_client_ep_set_status(const struct bt_conn *conn, struct bt_bap_ep *ep,
					 struct net_buf_simple *buf, bool is_notification)
{
	struct bt_bap_unicast_client_ep *client_ep;
	struct bt_ascs_ase_status *status;
	enum bt_bap_ep_state new_state;
	enum bt_bap_ep_state old_state;
	struct bt_bap_stream *stream;
	bool trigger_callback;
	bool state_changed;
	uint8_t reason;

	__ASSERT_NO_MSG(ep != NULL);
	__ASSERT_NO_MSG(buf != NULL);

	client_ep = CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);

	status = net_buf_simple_pull_mem(buf, sizeof(*status));
	new_state = status->state;

	/* Only check state changes for notifications. In the case of local changes or when we are
	 * reading the state during discovery, we do not want to compare states as that would cause
	 * a invalid state change from e.g. IDLE to IDLE
	 */
	if (is_notification && !bt_bap_stream_valid_state_transition(ep, new_state)) {
		/* TODO: We should notify the application when this happens
		 * https://github.com/zephyrproject-rtos/zephyr/issues/94353
		 */
		clear_and_reset_if_long_read(conn, buf);
		return;
	}

	/* ep and stream may be detached as part of bt_bap_stream_reset during the state machine
	 * below, so to be able to provide the stream pointer from the ep pointer, we need to store
	 * that before processing the state machine so that we can provide the stream pointer to the
	 * callbacks
	 */
	stream = ep->stream;
	reason = ep->reason;
	old_state = ep->state;
	ep->id = status->id;
	ep->state = new_state;
	state_changed = old_state != new_state;

	if (state_changed) {
		if (old_state == BT_BAP_EP_STATE_STREAMING) {
			/* We left the streaming state, let the upper layers know that the stream is
			 * stopped
			 */
			if (reason == BT_HCI_ERR_SUCCESS) {
				/* Default to BT_HCI_ERR_UNSPECIFIED if no other reason is set */
				reason = BT_HCI_ERR_UNSPECIFIED;
			} else {
				/* Reset reason */
				ep->reason = BT_HCI_ERR_SUCCESS;
			}

			if (stream != NULL) {
				if (ep->iso != NULL) {
					/* Remove the ISO data path as we no longer want to process
					 * any ISO data for this stream.
					 */
					bt_bap_remove_iso_data_path(stream);
				}

				/* Special case: If we are going from streaming to idle, that
				 * indicates a disconnect. Call `stopped` while `stream` still have
				 * a reference to the ACL
				 */
				if (ep->state == BT_BAP_EP_STATE_IDLE) {
					if (stream->ops != NULL && stream->ops->stopped != NULL) {
						stream->ops->stopped(stream, reason);
					} else {
						LOG_WRN("No callback for stopped set");
					}
				}
			}
		} else if (ep->dir == BT_AUDIO_DIR_SOURCE &&
			   old_state == BT_BAP_EP_STATE_DISABLING) {
			/* We left the disabling state */

			if (reason == BT_HCI_ERR_SUCCESS) {
				/* Default to BT_HCI_ERR_UNSPECIFIED if no other reason is set */
				reason = BT_HCI_ERR_UNSPECIFIED;
			} else {
				/* Reset reason */
				ep->reason = BT_HCI_ERR_SUCCESS;
			}
		}
	}

	LOG_DBG("ep %p handle 0x%04x id 0x%02x dir %s state %s -> %s", ep, client_ep->handle,
		ep->id, bt_audio_dir_to_str(ep->dir), bt_bap_ep_state_str(old_state),
		bt_bap_ep_state_str(ep->state));

	trigger_callback = false;
	switch (new_state) {
	case BT_BAP_EP_STATE_IDLE:
		trigger_callback = unicast_client_ep_idle_state(ep);
		break;
	case BT_BAP_EP_STATE_CODEC_CONFIGURED:
		trigger_callback = unicast_client_ep_config_state(ep, buf);
		break;
	case BT_BAP_EP_STATE_QOS_CONFIGURED:
		trigger_callback = unicast_client_ep_qos_state(ep, buf);
		break;
	case BT_BAP_EP_STATE_ENABLING:
		trigger_callback = unicast_client_ep_enabling_state(ep, buf);
		break;
	case BT_BAP_EP_STATE_STREAMING:
		trigger_callback = unicast_client_ep_streaming_state(ep, buf, state_changed);
		break;
	case BT_BAP_EP_STATE_DISABLING:
		trigger_callback = unicast_client_ep_disabling_state(ep, buf);
		break;
	case BT_BAP_EP_STATE_RELEASING:
		trigger_callback = unicast_client_ep_releasing_state(ep, buf);
		break;
	default:
		/* We verify the state change above, so this should never happen */
		__ASSERT(false, "Invalid new_state %u", new_state);
	}

	clear_and_reset_if_long_read(conn, buf);

	if (trigger_callback && stream != NULL) {
		unicast_client_ep_notify_app(stream, state_changed, ep->state, old_state, ep->dir,
					     reason);
	}
}

static bool valid_ltv_cb(struct bt_data *data, void *user_data)
{
	ARG_UNUSED(data);
	ARG_UNUSED(user_data);

	/* just return true to continue parsing as bt_data_parse will validate for us */
	return true;
}

static int unicast_client_ep_set_codec_cfg(struct bt_bap_ep *ep, uint8_t id, uint16_t cid,
					   uint16_t vid, void *data, uint8_t len)
{
	if (ep == NULL) {
		return -EINVAL;
	}

	LOG_DBG("ep %p codec id 0x%02x cid 0x%04x vid 0x%04x len %u", ep, id, cid, vid, len);

	if (len > sizeof(ep->codec_cfg.data)) {
		LOG_DBG("Cannot store %u octets of codec data", len);

		return -ENOMEM;
	}

	ep->codec_cfg.data_len = len;
	(void)memcpy(ep->codec_cfg.data, data, len);

	ep->codec_cfg.id = id;
	ep->codec_cfg.cid = cid;
	ep->codec_cfg.vid = vid;

	return 0;
}

static int unicast_client_set_codec_cap(uint8_t id, uint16_t cid, uint16_t vid, void *data,
					uint8_t data_len, void *meta, uint8_t meta_len,
					struct bt_audio_codec_cap *codec_cap)
{
	struct net_buf_simple buf;

	if (!codec_cap) {
		return -EINVAL;
	}

	LOG_DBG("codec id 0x%02x cid 0x%04x vid 0x%04x data_len %u meta_len %u", id, cid, vid,
		data_len, meta_len);

	/* Reset current data */
	(void)memset(codec_cap, 0, sizeof(*codec_cap));

	codec_cap->id = id;
	codec_cap->cid = cid;
	codec_cap->vid = vid;

	if (data_len > 0U) {
		if (data_len > sizeof(codec_cap->data)) {
			return -ENOMEM;
		}

		net_buf_simple_init_with_data(&buf, data, data_len);

		/* If codec is LC3, then it shall be LTV encoded - We verify this before storing the
		 * data For any non-LC3 codecs, we cannot verify anything
		 */
		if (id == BT_HCI_CODING_FORMAT_LC3) {
			bt_data_parse(&buf, valid_ltv_cb, NULL);

			/* Check if all entries could be parsed */
			if (buf.len) {
				LOG_ERR("Unable to parse Codec capabilities: len %u", buf.len);
				return -EINVAL;
			}
		}
		memcpy(codec_cap->data, data, data_len);
		codec_cap->data_len = data_len;
	}

	if (meta_len > 0U) {
		if (meta_len > sizeof(codec_cap->meta)) {
			return -ENOMEM;
		}

		net_buf_simple_init_with_data(&buf, meta, meta_len);

		bt_data_parse(&buf, valid_ltv_cb, NULL);

		/* Check if all entries could be parsed */
		if (buf.len) {
			LOG_ERR("Unable to parse Codec metadata: len %u", buf.len);
			return -EINVAL;
		}

		memcpy(codec_cap->meta, meta, meta_len);
		codec_cap->meta_len = meta_len;
	}

	return 0;
}

static int unicast_client_ep_set_metadata(struct bt_bap_ep *ep, void *data, uint8_t len)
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

static uint8_t unicast_client_cp_notify(struct bt_conn *conn,
					struct bt_gatt_subscribe_params *params, const void *data,
					uint16_t length)
{
	struct bt_ascs_cp_rsp *rsp;
	struct net_buf_simple buf;

	LOG_DBG("conn %p len %u", conn, length);

	if (!data) {
		LOG_DBG("Unsubscribed");
		params->value_handle = BAP_HANDLE_UNUSED;
		return BT_GATT_ITER_STOP;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);

	if (buf.len < sizeof(*rsp)) {
		LOG_ERR("Control Point Notification too small");
		return BT_GATT_ITER_STOP;
	}

	rsp = net_buf_simple_pull_mem(&buf, sizeof(*rsp));

	if (rsp->num_ase == BT_ASCS_UNSUPP_OR_LENGTH_ERR_NUM_ASE) {
		/* This is a special case where num_ase == BT_ASCS_UNSUPP_OR_LENGTH_ERR_NUM_ASE
		 * but really there is only one ASE response
		 */
		rsp->num_ase = 1U;
	}

	for (uint8_t i = 0U; i < rsp->num_ase; i++) {
		struct bt_bap_unicast_client_ep *client_ep = NULL;
		struct bt_ascs_cp_ase_rsp *ase_rsp;
		struct bt_bap_stream *stream;

		if (buf.len < sizeof(*ase_rsp)) {
			LOG_ERR("Control Point Notification too small: %u", buf.len);
			return BT_GATT_ITER_STOP;
		}

		ase_rsp = net_buf_simple_pull_mem(&buf, sizeof(*ase_rsp));

		LOG_DBG("op %s (0x%02x) id 0x%02x code %s (0x%02x) "
			"reason %s (0x%02x)",
			bt_ascs_op_str(rsp->op), rsp->op, ase_rsp->ase_id,
			bt_ascs_rsp_str(ase_rsp->code), ase_rsp->code,
			bt_ascs_reason_str(ase_rsp->reason), ase_rsp->reason);

		stream = audio_stream_by_ep_id(conn, ase_rsp->ase_id);
		if (stream == NULL) {
			LOG_DBG("Could not find stream by id %u", ase_rsp->ase_id);

			continue;
		} else {
			client_ep = CONTAINER_OF(stream->ep, struct bt_bap_unicast_client_ep, ep);
			client_ep->cp_ntf_pending = false;
		}

		switch (rsp->op) {
		case BT_ASCS_CONFIG_OP:
			unicast_client_notify_ep_config(stream, ase_rsp->code, ase_rsp->reason);
			break;
		case BT_ASCS_QOS_OP:
			unicast_client_notify_ep_qos(stream, ase_rsp->code, ase_rsp->reason);
			break;
		case BT_ASCS_ENABLE_OP:
			unicast_client_notify_ep_enable(stream, ase_rsp->code, ase_rsp->reason);
			break;
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
		case BT_ASCS_START_OP:
			unicast_client_notify_ep_start(stream, ase_rsp->code, ase_rsp->reason);
			break;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
		case BT_ASCS_DISABLE_OP:
			unicast_client_notify_ep_disable(stream, ase_rsp->code, ase_rsp->reason);
			break;
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
		case BT_ASCS_STOP_OP:
			unicast_client_notify_ep_stop(stream, ase_rsp->code, ase_rsp->reason);
			break;
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
		case BT_ASCS_METADATA_OP:
			unicast_client_notify_ep_metadata(stream, ase_rsp->code, ase_rsp->reason);
			break;
		case BT_ASCS_RELEASE_OP:
			/* client_ep->release_requested is set to false if handled by the
			 * endpoint notification handler
			 */
			if (client_ep != NULL && client_ep->release_requested) {
				/* If request was reject, do not expect endpoint notifications */
				if (ase_rsp->code != BT_BAP_ASCS_RSP_CODE_SUCCESS) {
					client_ep->cp_ntf_pending = false;
					client_ep->release_requested = false;
				}

				unicast_client_notify_ep_released(stream, ase_rsp->code,
								  ase_rsp->reason);
			}
			break;
		default:
			LOG_DBG("Unexpected response opcode 0x%02X", rsp->op);
			break;
		}
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t unicast_client_ase_ntf_read_func(struct bt_conn *conn, uint8_t err,
						struct bt_gatt_read_params *read, const void *data,
						uint16_t length)
{
	uint16_t handle = read->single.handle;
	struct unicast_client *client;
	struct net_buf_simple *buf;
	struct bt_bap_ep *ep;

	LOG_DBG("conn %p err 0x%02x len %u", conn, err, length);

	client = &uni_cli_insts[bt_conn_index(conn)];
	buf = &client->net_buf;

	if (long_read_discarded(client)) {
		return BT_GATT_ITER_STOP;
	}

	if (err != 0) {
		LOG_DBG("Failed to read ASE: %u", err);
		clear_and_reset_if_long_read(conn, buf);

		return BT_GATT_ITER_STOP;
	}

	LOG_DBG("handle 0x%04x", handle);

	if (data != NULL) {
		if (net_buf_simple_tailroom(buf) < length) {
			LOG_DBG("Buffer full, invalid server response of size %u",
				length + client->net_buf.len);
			clear_and_reset_if_long_read(conn, buf);

			return BT_GATT_ITER_STOP;
		}

		/* store data*/
		net_buf_simple_add_mem(buf, data, length);

		return BT_GATT_ITER_CONTINUE;
	}

	memset(read, 0, sizeof(*read));

	if (buf->len < sizeof(struct bt_ascs_ase_status)) {
		LOG_DBG("Read response too small (%u)", buf->len);
		clear_and_reset_if_long_read(conn, buf);

		return BT_GATT_ITER_STOP;
	}

	ep = unicast_client_ep_get(conn, unicast_client_get_dir(client), handle);
	if (!ep) {
		LOG_DBG("Unknown %s ep for handle 0x%04X",
			bt_audio_dir_to_str(unicast_client_get_dir(client)), handle);
		clear_and_reset_if_long_read(conn, buf);
	} else {
		/* Set reason in case this exits the streaming state, unless already set */
		if (ep->reason == BT_HCI_ERR_SUCCESS) {
			ep->reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;
		}

		/* Also treat long reads from notifications as notifications */
		unicast_client_ep_set_status(conn, ep, &client->net_buf, true);
	}

	return BT_GATT_ITER_STOP;
}

static void unicast_client_long_read(struct bt_conn *conn)
{
	/* Perform long read if notification is maximum size */
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	struct net_buf_simple *long_read_buf = &client->net_buf;
	int err;

	LOG_DBG("client %p func %p handle 0x%04X", client, client->long_read_func,
		client->long_read_handle);

	__ASSERT_NO_MSG(client->long_read_func != NULL);
	__ASSERT_NO_MSG(client->long_read_handle != BAP_HANDLE_UNUSED);

	client->read_params.func = client->long_read_func;
	client->read_params.handle_count = 1U;
	client->read_params.single.handle = client->long_read_handle;
	client->read_params.single.offset = long_read_buf->len;

	err = bt_gatt_read(conn, &client->read_params);
	if (err != 0) {
		LOG_DBG("Failed to read long value: %d", err);
		(void)memset(&client->read_params, 0, sizeof(client->read_params));

		clear_and_reset_if_long_read(conn, &client->net_buf);
	}
}

static void unicast_client_retry_long_read(struct bt_conn *conn)
{
	/* Perform long read if notification is maximum size */
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	int err;

	LOG_DBG("client %p", client);

	/* If the client is busy reading or writing something else, reschedule the
	 * long read.
	 */
	struct bt_conn_info conn_info;

	err = bt_conn_get_info(conn, &conn_info);
	if (err != 0) {
		LOG_DBG("Failed to get conn info, use default interval");

		conn_info.le.interval_us = BT_CONN_INTERVAL_TO_US(BT_GAP_INIT_CONN_INT_MIN);
	}

	/* Wait a connection interval to retry */
	err = k_work_reschedule(&client->long_read_work, K_USEC(conn_info.le.interval_us));
	if (err < 0) {
		LOG_DBG("Failed to reschedule ASE long read work: %d", err);
	}
}

static void unicast_client_try_long_read(struct unicast_client *client)
{
	struct bt_conn *conn = unicast_client_get_conn(client);

	/* Disconnected; just ignore */
	if (conn == NULL) {
		return;
	}

	if (atomic_test_and_set_bit(client->flags, UNICAST_CLIENT_FLAG_BUSY)) {
		unicast_client_retry_long_read(conn);
	} else if (client->long_read_func == NULL) {
		/* The long read was cancelled after this retry was scheduled */
		release_att_buf(client);
	} else {
		atomic_set_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ);
		/* The notified value was not stored, so read the entire value */
		reset_att_buf(client);
		unicast_client_long_read(conn);
	}

	bt_conn_unref(conn);
}

static void delayed_long_read_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct unicast_client *client = CONTAINER_OF(dwork, struct unicast_client, long_read_work);

	/* Try reading again */
	unicast_client_try_long_read(client);
}

/**
 * @brief Cancel a pending or ongoing long read
 *
 * A long read in progress holds the busy flag until its read callback is called, so it is marked
 * to be discarded and released by the read callback instead.
 *
 * @param client The client to cancel the long read for
 */
static void unicast_client_cancel_long_read(struct unicast_client *client)
{
	struct k_work_sync sync;

	(void)k_work_cancel_delayable_sync(&client->long_read_work, &sync);

	if (atomic_test_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ)) {
		atomic_set_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ_DISCARD);
	}

	client->long_read_func = NULL;
	client->long_read_handle = BAP_HANDLE_UNUSED;
}

/**
 * @brief Checks if a long read is necessary and triggers it
 *
 * @param conn The connection from the notification
 * @param long_read_handle The handle of the characteristic
 * @param data The receive data from the notification
 * @param length Length of @p data
 * @param long_read_func The callback function to set for the long read
 * @return true if long read was triggered, else false
 */
static bool unicast_client_check_and_do_long_read(struct bt_conn *conn, uint16_t long_read_handle,
						  const void *data, uint16_t length,
						  void *long_read_func)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	uint16_t max_ntf_size;

	max_ntf_size = bt_att_get_max_notify_size(conn, BT_ATT_CHAN_OPT_NONE);
	if (length == max_ntf_size) {
		/* use long_read_func to determine if we are already doing a long read
		 * If we are doing discovery, we cannot handle long notifications
		 */
		if (!atomic_test_bit(client->flags, UNICAST_CLIENT_FLAG_DISCOVERY_IN_PROGRESS) &&
		    client->long_read_func == NULL) {
			client->long_read_func = long_read_func;
			client->long_read_handle = long_read_handle;

			if (!atomic_test_and_set_bit(client->flags, UNICAST_CLIENT_FLAG_BUSY)) {
				struct net_buf_simple *long_read_buf = &client->net_buf;

				atomic_set_bit(client->flags, UNICAST_CLIENT_FLAG_LONG_READ);
				reset_att_buf(client);

				/* Should never happened:
				 * The length of the notification is larger than long_read_buf
				 */
				if (net_buf_simple_tailroom(long_read_buf) < length) {
					clear_and_reset_if_long_read(conn, long_read_buf);

					return false;
				}

				/* store data*/
				net_buf_simple_add_mem(long_read_buf, data, length);

				unicast_client_long_read(conn);
			} else {
				/* The buffer is in use; the retry reads the entire value */
				unicast_client_retry_long_read(conn);
			}
		} else {
			LOG_WRN("Cannot perform long read on handle 0x%04X", long_read_handle);
		}

		return true;
	}

	return false;
}

static uint8_t unicast_client_ep_notify(struct bt_conn *conn,
					struct bt_gatt_subscribe_params *params, const void *data,
					uint16_t length)
{
	struct bt_bap_unicast_client_ep *client_ep;
	struct unicast_client *client;
	struct net_buf_simple buf;
	struct bt_bap_ep *ep;

	if (conn == NULL) {
		/* conn was unpaired */
		(void)memset(params, 0, sizeof(*params));
		return BT_GATT_ITER_CONTINUE;
	}

	client = &uni_cli_insts[bt_conn_index(conn)];
	client_ep = CONTAINER_OF(params, struct bt_bap_unicast_client_ep, subscribe);
	ep = &client_ep->ep;

	LOG_DBG("conn %p ep %p len %u", conn, ep, length);

	if (client->long_read_func == unicast_client_ase_ntf_read_func &&
	    client->long_read_handle == params->value_handle) {
		/* Cancel any pending long reads for the endpoint */
		unicast_client_cancel_long_read(client);
	}

	if (!data) {
		LOG_DBG("Unsubscribed");
		params->value_handle = BAP_HANDLE_UNUSED;
		return BT_GATT_ITER_STOP;
	}

	if (unicast_client_check_and_do_long_read(conn, params->value_handle, data, length,
						  unicast_client_ase_ntf_read_func)) {
		return BT_GATT_ITER_CONTINUE;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);

	if (buf.len < sizeof(struct bt_ascs_ase_status)) {
		LOG_ERR("Notification too small");
		return BT_GATT_ITER_STOP;
	}

	/* Set reason in case this exits the streaming state, unless already set */
	if (ep->reason == BT_HCI_ERR_SUCCESS) {
		ep->reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;
	}

	unicast_client_ep_set_status(conn, ep, &buf, true);

	return BT_GATT_ITER_CONTINUE;
}

static int unicast_client_ep_subscribe(struct bt_conn *conn, struct bt_bap_ep *ep)
{
	struct bt_bap_unicast_client_ep *client_ep;
	int err;

	client_ep = CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);

	LOG_DBG("ep %p handle 0x%02x", ep, client_ep->handle);

	if (client_ep->subscribe.value_handle) {
		return 0;
	}

	client_ep->subscribe.value_handle = client_ep->handle;
	client_ep->subscribe.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
	client_ep->subscribe.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	client_ep->subscribe.disc_params = &client_ep->discover;
	client_ep->subscribe.notify = unicast_client_ep_notify;
	client_ep->subscribe.value = BT_GATT_CCC_NOTIFY;
	atomic_set_bit(client_ep->subscribe.flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);

	err = bt_gatt_subscribe(conn, &client_ep->subscribe);
	if (err != 0) {
		(void)memset(&client_ep->subscribe, 0, sizeof(client_ep->subscribe));
		return err;
	}

	return 0;
}

static void unicast_client_cp_sub_cb(struct bt_conn *conn, uint8_t err,
				     struct bt_gatt_subscribe_params *sub_params)
{
	ARG_UNUSED(sub_params);

	LOG_DBG("conn %p err %u", conn, err);

	unicast_client_discover_complete(conn, err);
}

static void unicast_client_ep_set_cp(struct bt_conn *conn, uint16_t handle)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p 0x%04x", conn, handle);

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	for (size_t i = 0U; i < ARRAY_SIZE(client->snks); i++) {
		struct bt_bap_unicast_client_ep *client_ep = &client->snks[i];

		if (client_ep->handle) {
			client_ep->cp_handle = handle;
		}
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	for (size_t i = 0U; i < ARRAY_SIZE(client->srcs); i++) {
		struct bt_bap_unicast_client_ep *client_ep = &client->srcs[i];

		if (client_ep->handle) {
			client_ep->cp_handle = handle;
		}
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	if (!client->cp_subscribe.value_handle) {
		int err;

		client->cp_subscribe.value_handle = handle;
		client->cp_subscribe.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
		client->cp_subscribe.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
		client->cp_subscribe.disc_params = &client->disc_params;
		client->cp_subscribe.notify = unicast_client_cp_notify;
		client->cp_subscribe.value = BT_GATT_CCC_NOTIFY;
		client->cp_subscribe.subscribe = unicast_client_cp_sub_cb;
		atomic_set_bit(client->cp_subscribe.flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);

		err = bt_gatt_subscribe(conn, &client->cp_subscribe);
		if (err != 0) {
			(void)memset(&client->cp_subscribe, 0, sizeof(client->cp_subscribe));
			LOG_DBG("Failed to subscribe: %d", err);

			unicast_client_discover_complete(conn, err);

			return;
		}
	} else { /* already subscribed */
		unicast_client_discover_complete(conn, 0);
	}
}

struct net_buf_simple *bt_bap_unicast_client_ep_create_pdu(struct bt_conn *conn, uint8_t op)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	struct bt_ascs_ase_cp *hdr;

	/* The busy flag is held until the PDU has been sent or discarded */
	if (atomic_test_and_set_bit(client->flags, UNICAST_CLIENT_FLAG_BUSY)) {
		return NULL;
	}

	reset_att_buf(client);

	hdr = net_buf_simple_add(&client->net_buf, sizeof(*hdr));
	hdr->op = op;

	return &client->net_buf;
}

static int unicast_client_ep_config(struct bt_bap_ep *ep, struct net_buf_simple *buf,
				    const struct bt_audio_codec_cfg *codec_cfg)
{
	struct bt_ascs_config *req;

	LOG_DBG("ep %p buf %p codec %p", ep, buf, codec_cfg);

	if (!ep) {
		return -EINVAL;
	}

	LOG_DBG("id 0x%02x dir %s codec 0x%02x", ep->id, bt_audio_dir_to_str(ep->dir),
		codec_cfg->id);

	req = net_buf_simple_add(buf, sizeof(*req));
	req->ase_id = ep->id;
	req->latency = codec_cfg->target_latency;
	req->phy = codec_cfg->target_phy;
	req->codec.id = codec_cfg->id;
	req->codec.cid = sys_cpu_to_le16(codec_cfg->cid);
	req->codec.vid = sys_cpu_to_le16(codec_cfg->vid);

	req->cc_len = codec_cfg->data_len;
	net_buf_simple_add_mem(buf, codec_cfg->data, codec_cfg->data_len);

	return 0;
}

static int unicast_client_add_qos(struct bt_bap_ep *ep, struct net_buf_simple *buf,
				  struct bt_bap_qos_cfg *qos)
{
	struct bt_ascs_qos *req;
	struct bt_conn_iso *conn_iso;

	LOG_DBG("ep %p buf %p (%u / %u) qos %p", ep, buf, buf->len, buf->size, qos);

	if (ep == NULL || ep->iso == NULL || ep->iso->chan.iso == NULL) {
		LOG_DBG("Invalid endpoint %p (%p (%p))", ep, ep == NULL ? NULL : ep->iso,
			(ep == NULL || ep->iso == NULL) ? NULL : ep->iso->chan.iso);
		return -EINVAL;
	}

	conn_iso = &ep->iso->chan.iso->iso;

	LOG_DBG("id 0x%02x cig 0x%02x cis 0x%02x interval %u framing 0x%02x "
		"phy 0x%02x sdu %u rtn %u latency %u pd %u",
		ep->id, conn_iso->info.unicast.cig_id, conn_iso->info.unicast.cis_id, qos->interval,
		qos->framing, qos->phy, qos->sdu, qos->rtn, qos->latency, qos->pd);

	if (buf->len + sizeof(*req) > buf->size) {
		return -ENOMEM;
	}

	req = net_buf_simple_add(buf, sizeof(*req));
	req->ase_id = ep->id;
	req->cig = conn_iso->info.unicast.cig_id;
	req->cis = conn_iso->info.unicast.cis_id;
	sys_put_le24(qos->interval, req->interval);
	req->framing = qos->framing;
	req->phy = qos->phy;
	req->sdu = sys_cpu_to_le16(qos->sdu);
	req->rtn = qos->rtn;
	req->latency = sys_cpu_to_le16(qos->latency);
	sys_put_le24(qos->pd, req->pd);

	return 0;
}

static int unicast_client_ep_enable(struct bt_bap_ep *ep, struct net_buf_simple *buf,
				    const uint8_t meta[], size_t meta_len)
{
	struct bt_ascs_metadata *req;

	LOG_DBG("ep %p buf %p meta_len %zu", ep, buf, meta_len);

	if (!ep) {
		return -EINVAL;
	}

	LOG_DBG("id 0x%02x", ep->id);

	req = net_buf_simple_add(buf, sizeof(*req));
	req->ase_id = ep->id;

	req->len = meta_len;
	net_buf_simple_add_mem(buf, meta, meta_len);

	return 0;
}

static int unicast_client_ep_metadata(struct bt_bap_ep *ep, struct net_buf_simple *buf,
				      const uint8_t meta[], size_t meta_len)
{
	struct bt_ascs_metadata *req;

	LOG_DBG("ep %p buf %p meta_len %zu", ep, buf, meta_len);

	if (!ep) {
		return -EINVAL;
	}

	LOG_DBG("id 0x%02x", ep->id);

	req = net_buf_simple_add(buf, sizeof(*req));
	req->ase_id = ep->id;

	req->len = meta_len;
	net_buf_simple_add_mem(buf, meta, meta_len);

	return 0;
}

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
static int unicast_client_ep_start(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	LOG_DBG("ep %p buf %p", ep, buf);

	if (!ep) {
		return -EINVAL;
	}

	LOG_DBG("id 0x%02x", ep->id);

	net_buf_simple_add_u8(buf, ep->id);

	return 0;
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

static int unicast_client_ep_disable(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	LOG_DBG("ep %p buf %p", ep, buf);

	if (!ep) {
		return -EINVAL;
	}

	LOG_DBG("id 0x%02x", ep->id);

	net_buf_simple_add_u8(buf, ep->id);

	return 0;
}

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
static int unicast_client_ep_stop(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	LOG_DBG("ep %p buf %p", ep, buf);

	if (!ep) {
		return -EINVAL;
	}

	LOG_DBG("id 0x%02x", ep->id);

	net_buf_simple_add_u8(buf, ep->id);

	return 0;
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

static int unicast_client_ep_release(struct bt_bap_ep *ep, struct net_buf_simple *buf)
{
	LOG_DBG("ep %p buf %p", ep, buf);

	if (!ep) {
		return -EINVAL;
	}

	LOG_DBG("id 0x%02x", ep->id);

	net_buf_simple_add_u8(buf, ep->id);

	return 0;
}

static void gatt_write_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p err %u", conn, err);

	memset(params, 0, sizeof(*params));
	release_att_buf(client);

	/* TBD: Should we do anything in case of error here? */
}

int bt_bap_unicast_client_ep_send(struct bt_conn *conn, struct bt_bap_ep *ep,
				  struct net_buf_simple *buf)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	struct bt_bap_unicast_client_ep *client_ep =
		CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);
	int max_write_command_size;
	int err;

	LOG_DBG("conn %p ep %p buf %p len %u", conn, ep, buf, buf->len);

	/* Write commands have the same size as notifications */
	max_write_command_size = bt_att_get_max_notify_size(conn, BT_ATT_CHAN_OPT_NONE);
	if (max_write_command_size < 0) {
		__ASSERT(max_write_command_size != -EINVAL, "Unexpected -EINVAL");
		LOG_DBG("Failed to get max write size: %d", max_write_command_size);
		release_att_buf(client);
		return max_write_command_size; /* contains errno value */
	}

	/* The busy flag taken by bt_bap_unicast_client_ep_create_pdu() is released once the PDU
	 * has been sent
	 */
	if (buf->len > max_write_command_size) {
		client->write_params.func = gatt_write_cb;
		client->write_params.handle = client_ep->cp_handle;
		client->write_params.offset = 0U;
		client->write_params.data = buf->data;
		client->write_params.length = buf->len;
#if defined(CONFIG_BT_EATT)
		client->write_params.chan_opt = BT_ATT_CHAN_OPT_NONE;
#endif /* CONFIG_BT_EATT */

		err = bt_gatt_write(conn, &client->write_params);
		if (err != 0) {
			LOG_DBG("bt_gatt_write failed: %d", err);
			release_att_buf(client);
		}
	} else {
		err = bt_gatt_write_without_response(conn, client_ep->cp_handle, buf->data,
						     buf->len, false);
		if (err != 0) {
			LOG_DBG("bt_gatt_write_without_response failed: %d", err);
		}

		/* No callback for writing without response, so release the buffer here */
		release_att_buf(client);
	}

	if (err == 0) {
		client_ep->cp_ntf_pending = true;
	}

	return err;
}

static void unicast_client_reset(struct bt_bap_ep *ep, uint8_t reason)
{
	struct bt_bap_unicast_client_ep *client_ep =
		CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);

	LOG_DBG("ep %p", ep);
	ep->reason = reason;

	/* Pretend we received an idle state notification from the server to trigger all cleanup */
	unicast_client_ep_set_local_idle_state(ep);

	__ASSERT(ep->iso == NULL, "CIS for ep %p was not disconnected before ACL", ep);

	(void)memset(ep, 0, sizeof(*ep));

	client_ep->cp_handle = BAP_HANDLE_UNUSED;
	client_ep->handle = BAP_HANDLE_UNUSED;
	(void)memset(&client_ep->discover, 0, sizeof(client_ep->discover));
	client_ep->release_requested = false;
	client_ep->cp_ntf_pending = false;
	/* Need to keep the subscribe params intact for the callback */
}

static void unicast_client_ep_reset(struct bt_conn *conn, uint8_t reason)
{
	struct unicast_client *client;
	struct k_work_sync sync;
	uint8_t index;

	LOG_DBG("conn %p", conn);

	index = bt_conn_index(conn);

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	for (size_t i = 0U; i < ARRAY_SIZE(uni_cli_insts[index].snks); i++) {
		struct bt_bap_ep *ep = &uni_cli_insts[index].snks[i].ep;

		unicast_client_reset(ep, reason);
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	for (size_t i = 0U; i < ARRAY_SIZE(uni_cli_insts[index].srcs); i++) {
		struct bt_bap_ep *ep = &uni_cli_insts[index].srcs[i].ep;

		unicast_client_reset(ep, reason);
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	client = &uni_cli_insts[index];

	/* The work handler is only assigned during discover, if it is NULL then `client` was not
	 * used by any connections
	 */
	if (client->long_read_work.work.handler != NULL) {
		(void)k_work_cancel_delayable_sync(&client->long_read_work, &sync);
	}

	client->long_read_func = NULL;
	client->long_read_handle = BAP_HANDLE_UNUSED;
	unicast_client_clear_dir(client);
	reset_att_buf(client);
	atomic_clear(client->flags);
}

static void bt_bap_qos_cfg_to_cig_param(struct bt_iso_cig_param *cig_param,
					const struct bt_bap_unicast_group *group)
{
	cig_param->framing = group->cig_param.framing;
	cig_param->c_to_p_interval = group->cig_param.c_to_p_interval;
	cig_param->p_to_c_interval = group->cig_param.p_to_c_interval;
	cig_param->c_to_p_latency = group->cig_param.c_to_p_latency;
	cig_param->p_to_c_latency = group->cig_param.p_to_c_latency;
	cig_param->packing = group->cig_param.packing;
	cig_param->sca = group->cig_param.sca;

	IF_ENABLED(CONFIG_BT_ISO_TEST_PARAMS, ({
		cig_param->c_to_p_ft = group->cig_param.c_to_p_ft;
		cig_param->p_to_c_ft = group->cig_param.p_to_c_ft;
		cig_param->iso_interval = group->cig_param.iso_interval;
	}));

	/* In the case that we only setup a single direction, we still need
	 * (as per section 7.8.97 LE Set CIG Parameters command) to set the interval and latency on
	 * both sides. The value shall be ignored, but the value may not always be ignored correctly
	 * by all controllers, so we always set it here.
	 * If it is at this point unset, then we set the opposing direction to the same value.
	 */
	if (cig_param->c_to_p_interval == 0U) {
		cig_param->c_to_p_interval = cig_param->p_to_c_interval;
	} else if (cig_param->p_to_c_interval == 0U) {
		cig_param->p_to_c_interval = cig_param->c_to_p_interval;
	}

	if (cig_param->c_to_p_latency == 0U) {
		cig_param->c_to_p_latency = cig_param->p_to_c_latency;
	} else if (cig_param->p_to_c_latency == 0U) {
		cig_param->p_to_c_latency = cig_param->c_to_p_latency;
	}
}

static void unicast_client_iso_param_to_qos_cfg(const struct bt_bap_stream *stream,
						struct bt_bap_qos_cfg *qos)
{
	const struct bt_bap_iso *bap_iso = CONTAINER_OF(stream->iso, struct bt_bap_iso, chan);
	const struct bt_bap_unicast_group *unicast_group = stream->group;
	const struct bt_iso_chan_io_qos *iso_qos;
	enum bt_audio_dir dir = stream->ep->dir;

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
}

static uint8_t unicast_group_get_cis_count(const struct bt_bap_unicast_group *unicast_group)
{
	uint8_t cis_count = 0U;

	for (size_t i = 0U; i < ARRAY_SIZE(unicast_group->cis); i++) {
		if (unicast_group->cis[i] == NULL) {
			/* A NULL CIS acts as a NULL terminator */
			break;
		}

		cis_count++;
	}

	return cis_count;
}

static int bt_audio_cig_create(struct bt_bap_unicast_group *group)
{
	struct bt_iso_cig_param param = {0};
	int err;

	LOG_DBG("group %p", group);

	param.num_cis = unicast_group_get_cis_count(group);
	param.cis_channels = group->cis;
	bt_bap_qos_cfg_to_cig_param(&param, group);

	err = bt_iso_cig_create(&param, &group->cig);
	if (err != 0) {
		LOG_ERR("bt_iso_cig_create failed: %d", err);
		return err;
	}

	return 0;
}

static int bt_audio_cig_reconfigure(struct bt_bap_unicast_group *group)
{
	struct bt_iso_cig_param param;
	uint8_t cis_count;
	int err;

	LOG_DBG("group %p ", group);

	cis_count = 0U;
	for (size_t i = 0U; i < ARRAY_SIZE(group->cis); i++) {
		if (group->cis[i] == NULL) {
			/* A NULL CIS acts as a NULL terminator */
			break;
		}

		cis_count++;
	}

	param.num_cis = cis_count;
	param.cis_channels = group->cis;
	bt_bap_qos_cfg_to_cig_param(&param, group);

	err = bt_iso_cig_reconfigure(group->cig, &param);
	if (err != 0) {
		LOG_ERR("bt_iso_cig_create failed: %d", err);
		return err;
	}

	return 0;
}

static int unicast_client_cig_terminate(struct bt_bap_unicast_group *group)
{
	LOG_DBG("group %p", group);

	return bt_iso_cig_terminate(group->cig);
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

static void unicast_group_del_iso(struct bt_bap_unicast_group *group, struct bt_bap_iso *iso)
{
	struct bt_bap_stream *stream;

	__ASSERT_NO_MSG(group != NULL);
	__ASSERT_NO_MSG(iso != NULL);

	SYS_SLIST_FOR_EACH_CONTAINER(&group->streams, stream, _node) {
		if (stream->ep->iso == iso) {
			/* still in use by some other stream */
			return;
		}
	}

	for (size_t i = 0U; i < ARRAY_SIZE(group->cis); i++) {
		if (group->cis[i] == &iso->chan) {
			group->cis[i] = NULL;
			return;
		}
	}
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

	/* Store the group Codec QoS in the group - this assumes that the
	 * parameters have been verified first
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

	LOG_DBG("group %p stream %p qos %p iso %p dir %u", group, stream, qos, iso, dir);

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
	} else {
		iso->chan.qos->rx = NULL;
	}

	if (param->tx_param != NULL) {
		unicast_group_add_stream(group, param->tx_param, iso, BT_AUDIO_DIR_SINK);
	} else {
		iso->chan.qos->tx = NULL;
	}

	bt_bap_iso_unref(iso);

	return 0;
}

static void unicast_group_del_stream(struct bt_bap_unicast_group *group,
				     struct bt_bap_stream *stream, enum bt_audio_dir dir)
{
	__ASSERT_NO_MSG(group != NULL);
	__ASSERT_NO_MSG(stream != NULL);

	if (sys_slist_find_and_remove(&group->streams, &stream->_node)) {
		struct bt_bap_ep *ep = stream->ep;

		if (stream->iso != NULL) {
			bt_bap_iso_unbind_stream(stream, dir);
		}

		if (ep != NULL && ep->iso != NULL) {
			unicast_group_del_iso(group, ep->iso);

			bt_bap_iso_unbind_ep(ep->iso, ep);
		}

		stream->group = NULL;
	}
}

static void unicast_group_del_stream_pair(struct bt_bap_unicast_group *group,
					  struct bt_bap_unicast_group_stream_pair_param *param)
{
	__ASSERT_NO_MSG(group != NULL);
	__ASSERT_NO_MSG(param != NULL);
	__ASSERT_NO_MSG(param->rx_param != NULL || param->tx_param != NULL);

	if (param->rx_param != NULL) {
		__ASSERT_NO_MSG(param->rx_param->stream);
		unicast_group_del_stream(group, param->rx_param->stream, BT_AUDIO_DIR_SOURCE);
	}

	if (param->tx_param != NULL) {
		__ASSERT_NO_MSG(param->tx_param->stream);
		unicast_group_del_stream(group, param->tx_param->stream, BT_AUDIO_DIR_SINK);
	}
}

static struct bt_bap_unicast_group *unicast_group_alloc(void)
{
	struct bt_bap_unicast_group *group = NULL;

	for (size_t i = 0U; i < ARRAY_SIZE(unicast_groups); i++) {
		if (!unicast_groups[i].allocated) {
			group = &unicast_groups[i];

			(void)memset(group, 0, sizeof(*group));

			group->allocated = true;
			group->index = i;
			group->sink_pd = BT_BAP_PD_UNSET;
			group->source_pd = BT_BAP_PD_UNSET;

			break;
		}
	}

	return group;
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
				LOG_ERR("stream %p has invalid bap_iso %p", stream, bap_iso);
			}
		}

		if (ep != NULL && ep->iso != NULL) {
			bt_bap_iso_unbind_ep(ep->iso, ep);
		}

		sys_slist_remove(&group->streams, NULL, &stream->_node);
	}

	(void)memset(&group->cig_param, 0, sizeof(group->cig_param));
	group->sink_pd = BT_BAP_PD_UNSET;
	group->source_pd = BT_BAP_PD_UNSET;
	group->allocated = false;
}

static int stream_param_check(const struct bt_bap_unicast_group_stream_param *param)
{
	if (param->stream == NULL) {
		LOG_DBG("param->stream is NULL");
		return -EINVAL;
	}

	if (param->qos == NULL) {
		LOG_DBG("param->qos is NULL");
		return -EINVAL;
	}

	if (param->stream != NULL && param->stream->group != NULL) {
		LOG_DBG("stream %p already part of group %p", param->stream, param->stream->group);
		return -EALREADY;
	}

	if (bt_audio_verify_qos(param->qos) != BT_BAP_ASCS_REASON_NONE) {
		LOG_DBG("Invalid QoS");
		return -EINVAL;
	}

	return 0;
}

static int stream_pair_param_check(const struct bt_bap_unicast_group_stream_pair_param *param)
{
	int err;

	if (param->rx_param == NULL && param->tx_param == NULL) {
		LOG_DBG("Invalid stream parameters");
		return -EINVAL;
	}

	if (param->rx_param != NULL) {
		err = stream_param_check(param->rx_param);
		if (err < 0) {
			return err;
		}
	}

	if (param->tx_param != NULL) {
		err = stream_param_check(param->tx_param);
		if (err < 0) {
			return err;
		}
	}

	return 0;
}

/** Validates that the stream parameter does not contain invalid values  */
static bool valid_unicast_group_stream_param(const struct bt_bap_unicast_group *unicast_group,
					     const struct bt_bap_unicast_group_stream_param *param,
					     struct bt_bap_unicast_group_cig_param *cig_param,
					     uint32_t *pd, enum bt_audio_dir dir)
{
	const struct bt_bap_qos_cfg *qos;

	if (param->stream == NULL) {
		LOG_DBG("param->stream is NULL");
		return false;
	}

	if (param->qos == NULL) {
		LOG_DBG("param->qos is NULL");
		return false;
	}

	/* If unicast_group is non-NULL then we are doing a reconfigure */
	if (unicast_group != NULL) {
		struct bt_bap_iso *bap_iso;

		if (param->stream->group != unicast_group) {
			LOG_DBG("stream %p not part of group %p (%p)", param->stream, unicast_group,
				param->stream->group);
			return false;
		}

		if (param->stream->iso == NULL) {
			LOG_DBG("stream %p not bound with an ISO chan", param->stream);
			return false;
		}

		bap_iso = CONTAINER_OF(param->stream->iso, struct bt_bap_iso, chan);
		if (bt_bap_iso_get_stream(bap_iso, dir) != param->stream) {
			LOG_DBG("stream %p not bound in direction %s", param->stream,
				bt_audio_dir_to_str(dir));
			return false;
		}
	} else {
		if (param->stream->group != NULL) {
			LOG_DBG("stream %p already part of group %p", param->stream,
				param->stream->group);

			return false;
		}
	}

	if (bt_audio_verify_qos(param->qos) != BT_BAP_ASCS_REASON_NONE) {
		LOG_DBG("Invalid QoS");
		return false;
	}

	qos = param->qos;

	/* If unset we set the interval else we verify that all streams use the same interval and
	 * latency in the same direction, as that is required when creating a CIG
	 */
	if (dir == BT_AUDIO_DIR_SINK) {
		if (cig_param->c_to_p_interval == 0) {
			cig_param->c_to_p_interval = qos->interval;
		} else if (cig_param->c_to_p_interval != qos->interval) {
			LOG_DBG("Group %p c_to_p_interval does not match stream %p: %u != %u",
				unicast_group, param->stream, cig_param->c_to_p_interval,
				qos->interval);
			return false;
		}

		if (cig_param->c_to_p_latency == 0) {
			cig_param->c_to_p_latency = qos->latency;
		} else if (cig_param->c_to_p_latency != qos->latency) {
			LOG_DBG("Group %p c_to_p_latency does not match stream %p: %u != %u",
				unicast_group, param->stream, cig_param->c_to_p_latency,
				qos->latency);
			return false;
		}

		if (*pd == BT_BAP_PD_UNSET) {
			*pd = qos->pd;
		} else if (*pd != qos->pd) {
			LOG_DBG("Group %p sink PD does not match stream %p: %u != %u",
				unicast_group, param->stream, *pd, qos->pd);
			return false;
		}
	} else {
		if (cig_param->p_to_c_interval == 0) {
			cig_param->p_to_c_interval = qos->interval;
		} else if (cig_param->p_to_c_interval != qos->interval) {
			LOG_DBG("Group %p p_to_c_interval does not match stream %p: %u != %u",
				unicast_group, param->stream, cig_param->p_to_c_interval,
				qos->interval);
			return false;
		}

		if (cig_param->p_to_c_latency == 0) {
			cig_param->p_to_c_latency = qos->latency;
		} else if (cig_param->p_to_c_latency != qos->latency) {
			LOG_DBG("Group %p p_to_c_latency does not match stream %p: %u != %u",
				unicast_group, param->stream, cig_param->p_to_c_latency,
				qos->latency);
			return false;
		}

		if (*pd == BT_BAP_PD_UNSET) {
			*pd = qos->pd;
		} else if (*pd != qos->pd) {
			LOG_DBG("Group %p source PD does not match stream %p: %u != %u",
				unicast_group, param->stream, *pd, qos->pd);
			return false;
		}
	}

	if (cig_param->framing == 0) {
		if (qos->framing == BT_BAP_QOS_CFG_FRAMING_UNFRAMED) {
			cig_param->framing = BT_ISO_FRAMING_UNFRAMED;
		} else if (qos->framing == BT_BAP_QOS_CFG_FRAMING_FRAMED) {
			cig_param->framing = BT_ISO_FRAMING_FRAMED;
		}
	} else if ((qos->framing == BT_BAP_QOS_CFG_FRAMING_UNFRAMED &&
		    cig_param->framing != BT_ISO_FRAMING_UNFRAMED) ||
		   (qos->framing == BT_BAP_QOS_CFG_FRAMING_FRAMED &&
		    cig_param->framing != BT_ISO_FRAMING_FRAMED)) {
		LOG_DBG("Group %p framing does not match stream %p: %u != %u", unicast_group,
			param->stream, cig_param->framing, qos->framing);
		return false;
	}

	return true;
}

static bool
valid_group_stream_pair_param(const struct bt_bap_unicast_group *unicast_group,
			      const struct bt_bap_unicast_group_stream_pair_param *pair_param,
			      struct bt_bap_unicast_group_cig_param *cig_param, uint32_t *sink_pd,
			      uint32_t *source_pd)
{

	if (pair_param == NULL) {
		LOG_DBG("pair_param is NULL");
		return false;
	}

	if (pair_param->rx_param == NULL && pair_param->tx_param == NULL) {
		LOG_DBG("pair_param->rx_param and pair_param->tx_param are NULL");
		return false;
	}

	if (pair_param->rx_param != NULL) {
		if (!valid_unicast_group_stream_param(unicast_group, pair_param->rx_param,
						      cig_param, source_pd, BT_AUDIO_DIR_SOURCE)) {
			return false;
		}
	}

	if (pair_param->tx_param != NULL) {
		if (!valid_unicast_group_stream_param(unicast_group, pair_param->tx_param,
						      cig_param, sink_pd, BT_AUDIO_DIR_SINK)) {
			return false;
		}
	}

	return true;
}

static bool valid_unicast_group_param(struct bt_bap_unicast_group *unicast_group,
				      const struct bt_bap_unicast_group_param *param)
{
	struct bt_bap_unicast_group_cig_param cig_param = {0};
	uint32_t source_pd = BT_BAP_PD_UNSET;
	uint32_t sink_pd = BT_BAP_PD_UNSET;

	if (param == NULL) {
		LOG_DBG("streams is NULL");
		return false;
	}

	if (param->params_count > UNICAST_GROUP_CIS_CNT) {
		LOG_DBG("Too many streams provided: %u/%u", param->params_count,
			UNICAST_GROUP_CIS_CNT);
		return false;
	}

	if (unicast_group != NULL) {
		const size_t group_cis_cnt = unicast_group_get_cis_count(unicast_group);

		if (param->params_count != group_cis_cnt) {
			LOG_DBG("Mismatch between group CIS count (%zu) and params_count (%zu)",
				group_cis_cnt, param->params_count);

			return false;
		}
	}

	for (size_t i = 0U; i < param->params_count; i++) {
		if (!valid_group_stream_pair_param(unicast_group, &param->params[i], &cig_param,
						   &sink_pd, &source_pd)) {
			return false;
		}
	}

	return true;
}

int bt_bap_unicast_group_create(struct bt_bap_unicast_group_param *param,
				struct bt_bap_unicast_group **out_unicast_group)
{
	struct bt_bap_unicast_group *unicast_group;
	int err;

	if (out_unicast_group == NULL) {
		LOG_DBG("out_unicast_group is NULL");
		return -EINVAL;
	}
	/* Set out_unicast_group to NULL until the source has actually been created */
	*out_unicast_group = NULL;

	unicast_group = unicast_group_alloc();
	if (unicast_group == NULL) {
		LOG_DBG("Could not allocate any more unicast groups");
		return -ENOMEM;
	}

	if (!valid_unicast_group_param(NULL, param)) {
		unicast_group_free(unicast_group);

		return -EINVAL;
	}

	for (size_t i = 0U; i < param->params_count; i++) {
		struct bt_bap_unicast_group_stream_pair_param *stream_param;

		stream_param = &param->params[i];

		unicast_group->cig_param.packing = param->packing;
		unicast_group->cig_param.sca = param->sca;
		IF_ENABLED(CONFIG_BT_ISO_TEST_PARAMS, ({
			unicast_group->cig_param.c_to_p_ft = param->c_to_p_ft;
			unicast_group->cig_param.p_to_c_ft = param->p_to_c_ft;
			unicast_group->cig_param.iso_interval = param->iso_interval;
		}));

		err = unicast_group_add_stream_pair(unicast_group, stream_param);
		if (err < 0) {
			LOG_DBG("unicast_group_add_stream failed: %d", err);
			unicast_group_free(unicast_group);

			return err;
		}
	}

	err = bt_audio_cig_create(unicast_group);
	if (err != 0) {
		LOG_DBG("bt_audio_cig_create failed: %d", err);
		unicast_group_free(unicast_group);

		return err;
	}

	*out_unicast_group = unicast_group;

	return 0;
}

int bt_bap_unicast_group_reconfig(struct bt_bap_unicast_group *unicast_group,
				  const struct bt_bap_unicast_group_param *param)
{
	struct bt_iso_chan_io_qos rx_io_qos_backup[UNICAST_GROUP_CIS_CNT];
	struct bt_iso_chan_io_qos tx_io_qos_backup[UNICAST_GROUP_CIS_CNT];
	struct bt_bap_unicast_group_cig_param cig_param_backup;
	struct bt_bap_stream *tmp_stream;
	size_t idx;
	int err;

	IF_ENABLED(CONFIG_BT_ISO_TEST_PARAMS,
		   (uint8_t num_subevents_backup[UNICAST_GROUP_CIS_CNT]));

	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	if (unicast_group->has_been_connected) {
		LOG_DBG("Cannot modify a unicast_group where a CIS has been connected");
		return -EINVAL;
	}

	if (!valid_unicast_group_param(unicast_group, param)) {
		return -EINVAL;
	}

	/* Make backups of the values in case that the reconfigure request is rejected by e.g. the
	 * controller
	 */
	idx = 0U;
	SYS_SLIST_FOR_EACH_CONTAINER(&unicast_group->streams, tmp_stream, _node) {
		const struct bt_bap_iso *bap_iso =
			CONTAINER_OF(tmp_stream->iso, struct bt_bap_iso, chan);
		const struct bt_iso_chan_qos *qos = bap_iso->chan.qos;

		if (qos->rx != NULL) {
			memcpy(&rx_io_qos_backup[idx], qos->rx, sizeof(rx_io_qos_backup[idx]));
		}
		if (qos->tx != NULL) {
			memcpy(&tx_io_qos_backup[idx], qos->tx, sizeof(tx_io_qos_backup[idx]));
		}
		IF_ENABLED(
			CONFIG_BT_ISO_TEST_PARAMS,
			(num_subevents_backup[idx] = qos->num_subevents));
		idx++;
	}
	memcpy(&cig_param_backup, &unicast_group->cig_param, sizeof(cig_param_backup));

	/* Update the stream and group parameters */
	for (size_t i = 0U; i < param->params_count; i++) {
		struct bt_bap_unicast_group_stream_pair_param *stream_param = &param->params[i];
		struct bt_bap_unicast_group_stream_param *rx_param = stream_param->rx_param;
		struct bt_bap_unicast_group_stream_param *tx_param = stream_param->tx_param;

		unicast_group->cig_param.packing = param->packing;
		unicast_group->cig_param.sca = param->sca;
		IF_ENABLED(CONFIG_BT_ISO_TEST_PARAMS, ({
			unicast_group->cig_param.c_to_p_ft = param->c_to_p_ft;
			unicast_group->cig_param.p_to_c_ft = param->p_to_c_ft;
			unicast_group->cig_param.iso_interval = param->iso_interval;
		}));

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

	/* Reconfigure the CIG based on the above new values */
	err = bt_audio_cig_reconfigure(unicast_group);
	if (err != 0) {
		LOG_DBG("bt_audio_cig_reconfigure failed: %d", err);

		/* Revert any changes above */
		memcpy(&unicast_group->cig_param, &cig_param_backup, sizeof(cig_param_backup));
		idx = 0U;
		SYS_SLIST_FOR_EACH_CONTAINER(&unicast_group->streams, tmp_stream, _node) {
			struct bt_bap_iso *bap_iso =
				CONTAINER_OF(tmp_stream->iso, struct bt_bap_iso, chan);
			struct bt_iso_chan_qos *qos = bap_iso->chan.qos;

			if (qos->rx != NULL) {
				memcpy(qos->rx, &rx_io_qos_backup[idx],
				       sizeof(rx_io_qos_backup[idx]));
			}
			if (qos->tx != NULL) {
				memcpy(qos->tx, &tx_io_qos_backup[idx],
				       sizeof(tx_io_qos_backup[idx]));
			}
			IF_ENABLED(CONFIG_BT_ISO_TEST_PARAMS,
				   (qos->num_subevents =
					    num_subevents_backup[idx]));
			idx++;
		}

		return err;
	}

	return 0;
}

int bt_bap_unicast_group_add_streams(struct bt_bap_unicast_group *unicast_group,
				     struct bt_bap_unicast_group_stream_pair_param params[],
				     size_t num_param)
{
	struct bt_bap_unicast_group_cig_param cig_param = {0};
	uint32_t source_pd = BT_BAP_PD_UNSET;
	uint32_t sink_pd = BT_BAP_PD_UNSET;
	struct bt_bap_stream *tmp_stream;
	size_t total_stream_cnt;
	struct bt_iso_cig *cig;
	size_t num_added;
	int err;

	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	if (unicast_group->has_been_connected) {
		LOG_DBG("Cannot modify a unicast_group where a CIS has been connected");
		return -EINVAL;
	}

	if (params == NULL) {
		LOG_DBG("params is NULL");
		return -EINVAL;
	}

	if (num_param == 0) {
		LOG_DBG("num_param is 0");
		return -EINVAL;
	}

	total_stream_cnt = num_param;
	SYS_SLIST_FOR_EACH_CONTAINER(&unicast_group->streams, tmp_stream, _node) {
		total_stream_cnt++;
	}

	if (total_stream_cnt > UNICAST_GROUP_CIS_CNT) {
		LOG_DBG("Too many streams provided: %u/%u", total_stream_cnt,
			UNICAST_GROUP_CIS_CNT);
		return -EINVAL;
	}

	for (size_t i = 0U; i < num_param; i++) {
		if (!valid_group_stream_pair_param(unicast_group, &params[i], &cig_param, &sink_pd,
						   &source_pd)) {
			return -EINVAL;
		}
	}

	/* We can just check the CIG state to see if any streams have started as
	 * that would start the ISO connection procedure
	 */
	cig = unicast_group->cig;
	if (cig != NULL && cig->state != BT_ISO_CIG_STATE_CONFIGURED) {
		LOG_DBG("At least one unicast group stream is started");
		return -EBADMSG;
	}

	for (num_added = 0U; num_added < num_param; num_added++) {
		struct bt_bap_unicast_group_stream_pair_param *stream_param;

		stream_param = &params[num_added];

		err = stream_pair_param_check(stream_param);
		if (err < 0) {
			return err;
		}

		err = unicast_group_add_stream_pair(unicast_group, stream_param);
		if (err < 0) {
			LOG_DBG("unicast_group_add_stream failed: %d", err);
			goto fail;
		}
	}

	err = bt_audio_cig_reconfigure(unicast_group);
	if (err != 0) {
		LOG_DBG("bt_audio_cig_reconfigure failed: %d", err);
		goto fail;
	}

	return 0;

fail:
	/* Restore group by removing the newly added streams */
	while (num_added > 0U) {
		num_added--;
		unicast_group_del_stream_pair(unicast_group, &params[num_added]);
	}

	return err;
}

int bt_bap_unicast_group_delete(struct bt_bap_unicast_group *unicast_group)
{
	struct bt_bap_stream *stream;

	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&unicast_group->streams, stream, _node) {
		/* If a stream has an endpoint, it is not ready to be removed
		 * from a group, as it is not in an idle state
		 */
		if (stream->ep != NULL) {
			LOG_DBG("stream %p is not released", stream);
			return -EINVAL;
		}
	}

	if (unicast_group->cig != NULL) {
		const int err = unicast_client_cig_terminate(unicast_group);

		if (err != 0) {
			LOG_DBG("unicast_client_cig_terminate failed with err %d", err);

			return err;
		}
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
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	if (func == NULL) {
		LOG_DBG("func is NULL");
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_group->streams, stream, next, _node) {
		if (!func(stream, user_data)) {
			return -ECANCELED;
		}
	}

	return 0;
}

int bt_bap_unicast_group_get_info(const struct bt_bap_unicast_group *unicast_group,
				  struct bt_bap_unicast_group_info *info)
{
	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	if (info == NULL) {
		LOG_DBG("info is NULL");
		return -EINVAL;
	}

	info->sink_pd = unicast_group->sink_pd;
	info->source_pd = unicast_group->source_pd;
	info->c_to_p_interval = unicast_group->cig_param.c_to_p_interval;
	info->p_to_c_interval = unicast_group->cig_param.p_to_c_interval;
	info->c_to_p_latency = unicast_group->cig_param.c_to_p_latency;
	info->p_to_c_latency = unicast_group->cig_param.p_to_c_latency;
	/* The framing is stored as the ISO value, so it is converted back to the BAP value */
	if (unicast_group->cig_param.framing == BT_ISO_FRAMING_FRAMED) {
		info->framing = BT_BAP_QOS_CFG_FRAMING_FRAMED;
	} else {
		info->framing = BT_BAP_QOS_CFG_FRAMING_UNFRAMED;
	}
	info->packing = unicast_group->cig_param.packing;
	info->sca = unicast_group->cig_param.sca;
	info->has_been_connected = unicast_group->has_been_connected;
	IF_ENABLED(CONFIG_BT_ISO_TEST_PARAMS, ({
		info->c_to_p_ft = unicast_group->cig_param.c_to_p_ft;
		info->p_to_c_ft = unicast_group->cig_param.p_to_c_ft;
		info->iso_interval = unicast_group->cig_param.iso_interval;
	}));

	return 0;
}

int bt_bap_unicast_client_config(struct bt_bap_stream *stream,
				 const struct bt_audio_codec_cfg *codec_cfg)
{
	struct bt_audio_codec_cfg *ep_codec_cfg;
	struct bt_bap_ep *ep = stream->ep;
	struct bt_ascs_config_op *op;
	struct net_buf_simple *buf;
	int err;

	LOG_DBG("stream %p", stream);

	if (stream == NULL) {
		LOG_DBG("Stream is NULL");

		return -EINVAL;
	}

	if (stream->conn == NULL) {
		LOG_DBG("Stream %p does not have a connection", stream);

		return -ENOTCONN;
	}

	if (stream->ep == NULL || &stream->ep->codec_cfg != stream->codec_cfg) {
		LOG_DBG("Invalid stream %p and stream->ep %p combination", stream, stream->ep);

		return -EINVAL;
	}

	buf = bt_bap_unicast_client_ep_create_pdu(stream->conn, BT_ASCS_CONFIG_OP);
	if (buf == NULL) {
		LOG_DBG("Could not create PDU");
		return -EBUSY;
	}

	op = net_buf_simple_add(buf, sizeof(*op));
	op->num_ases = 0x01U;

	err = unicast_client_ep_config(ep, buf, codec_cfg);
	if (err != 0) {
		release_att_buf(&uni_cli_insts[bt_conn_index(stream->conn)]);
		return err;
	}

	err = bt_bap_unicast_client_ep_send(stream->conn, ep, buf);
	if (err != 0) {
		return err;
	}

	/* Some values like path_id, ctlr_transcode, target_latency and target_phy are not updated
	 * via the notification, so store them here immediately
	 */
	ep_codec_cfg = &stream->ep->codec_cfg;
	ep_codec_cfg->path_id = codec_cfg->path_id;
	ep_codec_cfg->ctlr_transcode = codec_cfg->ctlr_transcode;
	ep_codec_cfg->target_latency = codec_cfg->target_latency;
	ep_codec_cfg->target_phy = codec_cfg->target_phy;

	return 0;
}

int bt_bap_unicast_client_qos(struct bt_conn *conn, struct bt_bap_unicast_group *group)
{
	bool source_qos_configured_on_other_conn;
	bool sink_qos_configured_on_other_conn;
	struct bt_bap_stream *stream;
	struct bt_ascs_config_op *op;
	struct net_buf_simple *buf;
	struct bt_bap_ep *ep;
	bool conn_stream_found;
	int err;

	if (conn == NULL) {
		LOG_DBG("conn is NULL");

		return -ENOTCONN;
	}

	if (group == NULL) {
		LOG_DBG("group is NULL");

		return -EINVAL;
	}

	/* Validate streams before starting the QoS execution */
	source_qos_configured_on_other_conn = false;
	sink_qos_configured_on_other_conn = false;

	/* Used to determine if a stream for the supplied connection pointer
	 * was actually found
	 */
	conn_stream_found = false;
	SYS_SLIST_FOR_EACH_CONTAINER(&group->streams, stream, _node) {
		enum bt_audio_dir dir;

		if (stream->conn == conn) {
			conn_stream_found = true;
			continue;
		}

		if (stream->ep == NULL) {
			/* Only consider configured streams */
			continue;
		}

		ep = stream->ep;
		dir = ep->dir;

		if (ep->state >= BT_BAP_EP_STATE_QOS_CONFIGURED) {
			if (dir == BT_AUDIO_DIR_SINK) {
				sink_qos_configured_on_other_conn = true;
			} else if (dir == BT_AUDIO_DIR_SOURCE) {
				source_qos_configured_on_other_conn = true;
			} else {
				__ASSERT(false, "Invalid dir %d", dir);
			}
		}
	}

	if (!conn_stream_found) {
		LOG_DBG("No streams in the group %p for conn %p", group, conn);
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&group->streams, stream, _node) {
		const struct bt_bap_ep *paired_ep;
		struct bt_bap_qos_cfg qos;

		__ASSERT_NO_MSG(stream->group == group);
		__ASSERT_NO_MSG(stream->iso != NULL);

		if (stream->conn != conn) {
			/* Channel not part of this ACL, skip */
			continue;
		}

		ep = stream->ep;
		if (ep == NULL) {
			LOG_DBG("stream->ep is NULL");
			return -EINVAL;
		}

		if (ep->iso == NULL) {
			LOG_DBG("stream->ep->iso is NULL");
			return -EINVAL;
		}

		if (ep->iso->chan.iso == NULL) {
			LOG_DBG("stream->ep->iso->chan.iso is NULL");
			return -EINVAL;
		}

		paired_ep = bt_bap_iso_get_paired_ep(ep);
		if (paired_ep != NULL && paired_ep->stream != NULL &&
		    paired_ep->stream->conn != NULL && paired_ep->stream->conn != stream->conn) {
			LOG_DBG("Misconfigured group %p: Stream %p has endpoint %p for conn %p "
				"paired with endpoint %p for conn %p",
				group, stream, ep, stream->conn, paired_ep,
				paired_ep->stream->conn);

			return -EINVAL;
		}

		unicast_client_iso_param_to_qos_cfg(stream, &qos);
		if (bt_bap_stream_verify_qos(stream, &qos) != BT_BAP_ASCS_REASON_NONE) {
			return -EINVAL;
		}

		if (stream->iso == NULL) {
			/* This can only happen if the stream was somehow added
			 * to a group without the bap_iso being bound to it
			 */
			LOG_ERR("Could not find bap_iso for stream %p", stream);
			return -EINVAL;
		}
	}

	/* Generate the control point write */
	buf = bt_bap_unicast_client_ep_create_pdu(conn, BT_ASCS_QOS_OP);
	if (buf == NULL) {
		LOG_DBG("Could not create PDU");
		return -EBUSY;
	}

	op = net_buf_simple_add(buf, sizeof(*op));

	(void)memset(op, 0, sizeof(*op));
	ep = NULL; /* Needed to find the control point handle */
	SYS_SLIST_FOR_EACH_CONTAINER(&group->streams, stream, _node) {
		struct bt_bap_qos_cfg qos;

		if (stream->conn != conn) {
			/* Channel not part of this ACL, skip */
			continue;
		}

		op->num_ases++;

		unicast_client_iso_param_to_qos_cfg(stream, &qos);
		err = unicast_client_add_qos(stream->ep, buf, &qos);
		if (err != 0) {
			LOG_DBG("[%zu] Failed to add QoS parameters for stream %p: %d",
				op->num_ases, stream, err);
			release_att_buf(&uni_cli_insts[bt_conn_index(conn)]);

			return err;
		}

		if (ep == NULL) {
			ep = stream->ep;
		}
	}

	err = bt_bap_unicast_client_ep_send(conn, ep, buf);
	if (err != 0) {
		LOG_DBG("Could not send config QoS: %d", err);

		return err;
	}

	return 0;
}

int bt_bap_unicast_client_enable(struct bt_bap_stream *stream, const uint8_t meta[],
				 size_t meta_len)
{
	struct bt_bap_ep *ep = stream->ep;
	struct net_buf_simple *buf;
	struct bt_ascs_enable_op *req;
	int err;

	LOG_DBG("stream %p", stream);

	if (stream->conn == NULL) {
		LOG_DBG("Stream %p does not have a connection", stream);

		return -ENOTCONN;
	}

	buf = bt_bap_unicast_client_ep_create_pdu(stream->conn, BT_ASCS_ENABLE_OP);
	if (buf == NULL) {
		LOG_DBG("Could not create PDU");
		return -EBUSY;
	}

	req = net_buf_simple_add(buf, sizeof(*req));
	req->num_ases = 0x01U;

	err = unicast_client_ep_enable(ep, buf, meta, meta_len);
	if (err != 0) {
		release_att_buf(&uni_cli_insts[bt_conn_index(stream->conn)]);
		return err;
	}

	return bt_bap_unicast_client_ep_send(stream->conn, ep, buf);
}

int bt_bap_unicast_client_metadata(struct bt_bap_stream *stream, const uint8_t meta[],
				   size_t meta_len)
{
	struct bt_bap_ep *ep = stream->ep;
	struct net_buf_simple *buf;
	struct bt_ascs_enable_op *req;
	int err;

	LOG_DBG("stream %p", stream);

	if (stream->conn == NULL) {
		LOG_DBG("Stream %p does not have a connection", stream);

		return -ENOTCONN;
	}

	buf = bt_bap_unicast_client_ep_create_pdu(stream->conn, BT_ASCS_METADATA_OP);
	if (buf == NULL) {
		LOG_DBG("Could not create PDU");
		return -EBUSY;
	}

	req = net_buf_simple_add(buf, sizeof(*req));
	req->num_ases = 0x01U;

	err = unicast_client_ep_metadata(ep, buf, meta, meta_len);
	if (err != 0) {
		release_att_buf(&uni_cli_insts[bt_conn_index(stream->conn)]);
		return err;
	}

	return bt_bap_unicast_client_ep_send(stream->conn, ep, buf);
}

int bt_bap_unicast_client_connect(struct bt_bap_stream *stream)
{
	struct bt_iso_connect_param param;
	struct bt_iso_chan *iso_chan;
	enum bt_iso_state iso_state;

	LOG_DBG("stream %p", stream);

	if (stream == NULL) {
		LOG_DBG("stream is NULL");

		return -EINVAL;
	}

	iso_chan = bt_bap_stream_iso_chan_get(stream);
	if (iso_chan == NULL) {
		LOG_DBG("iso_chan is NULL");

		return -EINVAL;
	}

	LOG_DBG("stream %p iso %p", stream, iso_chan);

	param.acl = stream->conn;
	param.iso_chan = iso_chan;

	iso_state = iso_chan->state;
	if (iso_state == BT_ISO_STATE_DISCONNECTED) {
		const int err = bt_iso_chan_connect(&param, 1);

		if (err == 0 || err == -EBUSY) { /* Expected / known return values */
			return err;
		}

		/* unknown return value*/
		LOG_DBG("Unexpected err %d from bt_iso_chan_connect", err);

		return -ENOEXEC;
	} else if (iso_state == BT_ISO_STATE_CONNECTING || iso_state == BT_ISO_STATE_CONNECTED) {
		LOG_DBG("iso_chan %p already connecting or connected (%u)", iso_chan, iso_state);

		return -EALREADY;
	}

	LOG_DBG("iso_chan %p in invalid state state (%u), cannot connect", iso_chan, iso_state);

	return -EBADMSG;
}

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
int bt_bap_unicast_client_start(struct bt_bap_stream *stream)
{
	struct bt_bap_ep *ep = stream->ep;
	int err;

	LOG_DBG("stream %p", stream);

	if (stream->conn == NULL) {
		LOG_DBG("Stream %p does not have a connection", stream);

		return -ENOTCONN;
	}

	/* As per the ASCS spec, only source streams can be started by the client */
	if (ep->dir == BT_AUDIO_DIR_SINK) {
		LOG_DBG("Stream %p is not a source stream", stream);

		return -EINVAL;
	}

	ep->receiver_ready = true;

	err = unicast_client_send_start(ep);
	if (err != 0) {
		LOG_DBG("Failed to send start: %d", err);

		/* TBD: Should we release the stream then? */
		ep->receiver_ready = false;

		return err;
	}

	return 0;
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

int bt_bap_unicast_client_disable(struct bt_bap_stream *stream)
{
	struct bt_bap_ep *ep = stream->ep;
	struct net_buf_simple *buf;
	struct bt_ascs_disable_op *req;
	int err;

	LOG_DBG("stream %p", stream);

	if (stream->conn == NULL) {
		LOG_DBG("Stream %p does not have a connection", stream);

		return -ENOTCONN;
	}

	buf = bt_bap_unicast_client_ep_create_pdu(stream->conn, BT_ASCS_DISABLE_OP);
	if (buf == NULL) {
		LOG_DBG("Could not create PDU");
		return -EBUSY;
	}

	req = net_buf_simple_add(buf, sizeof(*req));
	req->num_ases = 0x01U;

	err = unicast_client_ep_disable(ep, buf);
	if (err != 0) {
		release_att_buf(&uni_cli_insts[bt_conn_index(stream->conn)]);
		return err;
	}

	return bt_bap_unicast_client_ep_send(stream->conn, ep, buf);
}

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
int bt_bap_unicast_client_stop(struct bt_bap_stream *stream)
{
	struct bt_bap_ep *ep = stream->ep;
	struct net_buf_simple *buf;
	struct bt_ascs_start_op *req;
	int err;

	LOG_DBG("stream %p", stream);

	if (stream->conn == NULL) {
		LOG_DBG("Stream %p does not have a connection", stream);

		return -ENOTCONN;
	}

	buf = bt_bap_unicast_client_ep_create_pdu(stream->conn, BT_ASCS_STOP_OP);
	if (buf == NULL) {
		LOG_DBG("Could not create PDU");
		return -EBUSY;
	}

	req = net_buf_simple_add(buf, sizeof(*req));
	req->num_ases = 0x00U;

	/* When initiated by the client, valid only if Direction field
	 * parameter value = 0x02 (Server is Audio Source)
	 */
	if (ep->dir == BT_AUDIO_DIR_SOURCE) {
		err = unicast_client_ep_stop(ep, buf);
		if (err != 0) {
			release_att_buf(&uni_cli_insts[bt_conn_index(stream->conn)]);
			return err;
		}
		req->num_ases++;

		err = bt_bap_unicast_client_ep_send(stream->conn, ep, buf);
		if (err != 0) {
			/* Return expected error directly */
			if (err == -ENOTCONN || err == -ENOMEM) {
				return err;
			}

			LOG_DBG("bt_bap_unicast_client_ep_send failed with unexpected error %d",
				err);

			return -ENOEXEC;
		}

		return 0;
	}

	release_att_buf(&uni_cli_insts[bt_conn_index(stream->conn)]);

	return 0;
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

int bt_bap_unicast_client_release(struct bt_bap_stream *stream)
{
	struct bt_bap_unicast_client_ep *client_ep;
	struct bt_bap_ep *ep = stream->ep;
	struct net_buf_simple *buf;
	struct bt_ascs_disable_op *req;
	int err, len;

	LOG_DBG("stream %p", stream);

	if (ep->state == BT_BAP_EP_STATE_IDLE) {
		bt_bap_stream_reset(stream);
		return 0;
	}

	if (stream->conn == NULL) {
		LOG_DBG("Stream %p does not have a connection", stream);

		return -ENOTCONN;
	}

	buf = bt_bap_unicast_client_ep_create_pdu(stream->conn, BT_ASCS_RELEASE_OP);
	if (buf == NULL) {
		LOG_DBG("Could not create PDU");
		return -EBUSY;
	}

	req = net_buf_simple_add(buf, sizeof(*req));
	req->num_ases = 0x01U;
	len = buf->len;

	err = unicast_client_ep_release(ep, buf);
	if (err != 0) {
		release_att_buf(&uni_cli_insts[bt_conn_index(stream->conn)]);
		return err;
	}

	/* Check if anything needs to be send */
	if (len == buf->len) {
		release_att_buf(&uni_cli_insts[bt_conn_index(stream->conn)]);
		return 0;
	}

	err = bt_bap_unicast_client_ep_send(stream->conn, ep, buf);
	if (err != 0) {
		return err;
	}

	client_ep = CONTAINER_OF(ep, struct bt_bap_unicast_client_ep, ep);
	client_ep->release_requested = true;

	return 0;
}

static uint8_t unicast_client_cp_discover_func(struct bt_conn *conn,
					       const struct bt_gatt_attr *attr,
					       struct bt_gatt_discover_params *discover)
{
	struct bt_gatt_chrc *chrc;
	uint16_t value_handle;

	if (!attr) {
		LOG_ERR("Unable to find ASE Control Point");

		unicast_client_discover_complete(conn, BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
		return BT_GATT_ITER_STOP;
	}

	chrc = attr->user_data;
	value_handle = chrc->value_handle;
	memset(discover, 0, sizeof(*discover));

	LOG_DBG("conn %p attr %p handle 0x%04x", conn, attr, value_handle);

	unicast_client_ep_set_cp(conn, value_handle);

	return BT_GATT_ITER_STOP;
}

static int unicast_client_ase_cp_discover(struct bt_conn *conn)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p", conn);

	client->disc_params.uuid = cp_uuid;
	client->disc_params.func = unicast_client_cp_discover_func;
	client->disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	client->disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	client->disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	return bt_gatt_discover(conn, &client->disc_params);
}

static uint8_t unicast_client_ase_read_func(struct bt_conn *conn, uint8_t err,
					    struct bt_gatt_read_params *read, const void *data,
					    uint16_t length)
{
	uint16_t handle = read->single.handle;
	struct unicast_client *client;
	struct net_buf_simple *buf;
	struct bt_bap_ep *ep;
	int cb_err;

	LOG_DBG("conn %p err 0x%02x len %u", conn, err, length);

	if (err != 0) {
		cb_err = err;
		goto fail;
	}

	LOG_DBG("handle 0x%04x", handle);

	client = &uni_cli_insts[bt_conn_index(conn)];
	buf = &client->net_buf;

	if (data != NULL) {
		if (net_buf_simple_tailroom(buf) < length) {
			LOG_DBG("Buffer full, invalid server response of size %u",
				length + client->net_buf.len);

			cb_err = BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;

			goto fail;
		}

		/* store data*/
		net_buf_simple_add_mem(buf, data, length);

		return BT_GATT_ITER_CONTINUE;
	}

	memset(read, 0, sizeof(*read));

	if (buf->len < sizeof(struct bt_ascs_ase_status)) {
		LOG_DBG("Read response too small (%u)", buf->len);

		cb_err = BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;

		goto fail;
	}

	ep = unicast_client_ep_get(conn, unicast_client_get_dir(client), handle);
	if (!ep) {
		/* The BAP spec declares that the unicast client shall subscribe to all ASEs.
		 * In case that we cannot support this due to memory restrictions, we should
		 * consider the discovery procedure as failing.
		 */
		LOG_WRN("No space left to parse ASE");
		cb_err = -ENOMEM;

		goto fail;
	}

	unicast_client_ep_set_status(conn, ep, buf, false);
	cb_err = unicast_client_ep_subscribe(conn, ep);
	if (cb_err != 0) {
		LOG_DBG("Failed to subscribe to ep %p: %d", ep, cb_err);
		goto fail;
	}

	reset_att_buf(client);

	unicast_client_notify_endpoint(conn, ep);

	cb_err = unicast_client_ase_discover(conn, handle);
	if (cb_err != 0) {
		LOG_DBG("Failed to read ASE: %d", cb_err);
		goto fail;
	}

	return BT_GATT_ITER_STOP;

fail:
	unicast_client_discover_complete(conn, cb_err);
	return BT_GATT_ITER_STOP;
}

static bool any_ases_found(const struct unicast_client *client)
{
	/* We always allocate ases from 0 to X, so to verify if any sink or source ASEs have been
	 * found we can just check the first index
	 */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	if (unicast_client_get_dir(client) == BT_AUDIO_DIR_SINK &&
	    client->snks[0].handle == BAP_HANDLE_UNUSED) {
		LOG_DBG("No sink ASEs found");
		return false;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	if (unicast_client_get_dir(client) == BT_AUDIO_DIR_SOURCE &&
	    client->srcs[0].handle == BAP_HANDLE_UNUSED) {
		LOG_DBG("No source ASEs found");
		return false;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	return true;
}

static uint8_t unicast_client_ase_discover_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
					      struct bt_gatt_discover_params *discover)
{
	struct unicast_client *client;
	struct bt_gatt_chrc *chrc;
	uint16_t value_handle;
	int err;

	client = &uni_cli_insts[bt_conn_index(conn)];

	if (attr == NULL) {
		if (!any_ases_found(client)) {
			unicast_client_discover_complete(conn, BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
		} else {
			err = unicast_client_ase_cp_discover(conn);
			if (err != 0) {
				LOG_ERR("Unable to discover ASE Control Point");

				unicast_client_discover_complete(conn, err);
			}
		}

		return BT_GATT_ITER_STOP;
	}

	chrc = attr->user_data;
	value_handle = chrc->value_handle;
	memset(discover, 0, sizeof(*discover));

	LOG_DBG("conn %p attr %p handle 0x%04x dir %s", conn, attr, value_handle,
		bt_audio_dir_to_str(unicast_client_get_dir(client)));

	client->read_params.func = unicast_client_ase_read_func;
	client->read_params.handle_count = 1U;
	client->read_params.single.handle = value_handle;
	client->read_params.single.offset = 0U;

	err = bt_gatt_read(conn, &client->read_params);
	if (err != 0) {
		LOG_DBG("Failed to read ASEs: %d", err);

		unicast_client_discover_complete(conn, err);
	}

	return BT_GATT_ITER_STOP;
}

static int unicast_client_ase_discover(struct bt_conn *conn, uint16_t start_handle)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	const enum bt_audio_dir dir = unicast_client_get_dir(client);
	const struct bt_uuid *uuid = NULL;

	LOG_DBG("conn %p ", conn);

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	if (dir == BT_AUDIO_DIR_SINK) {
		uuid = ase_snk_uuid;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	if (dir == BT_AUDIO_DIR_SOURCE) {
		uuid = ase_src_uuid;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	if (uuid == NULL) {
		LOG_DBG("Unsupported dir %s", bt_audio_dir_to_str(dir));

		return -EINVAL;
	}

	client->disc_params.uuid = uuid;

	client->disc_params.func = unicast_client_ase_discover_cb;
	client->disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
	client->disc_params.start_handle = start_handle;
	client->disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;

	return bt_gatt_discover(conn, &client->disc_params);
}

static uint8_t unicast_client_pacs_avail_ctx_read_func(struct bt_conn *conn, uint8_t err,
						       struct bt_gatt_read_params *read,
						       const void *data, uint16_t length)
{
	struct bt_pacs_context context;
	struct net_buf_simple buf;
	int cb_err;

	memset(read, 0, sizeof(*read));

	LOG_DBG("conn %p err 0x%02x len %u", conn, err, length);

	if (err != 0 || data == NULL || length != sizeof(context)) {
		LOG_DBG("Could not read available context: %d, %p, %u", err, data, length);

		if (err == BT_ATT_ERR_SUCCESS) {
			err = BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;
		}

		unicast_client_discover_complete(conn, err);

		return BT_GATT_ITER_STOP;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);
	context.snk = net_buf_simple_pull_le16(&buf);
	context.src = net_buf_simple_pull_le16(&buf);

	LOG_DBG("sink context %u, source context %u", context.snk, context.src);

	unicast_client_notify_available_contexts(conn, context.snk, context.src);

	/* Read ASE instances */
	cb_err = unicast_client_ase_discover(conn, BT_ATT_FIRST_ATTRIBUTE_HANDLE);
	if (cb_err != 0) {
		LOG_ERR("Unable to read ASE: %d", cb_err);

		unicast_client_discover_complete(conn, cb_err);
	}

	return BT_GATT_ITER_STOP;
}

static uint8_t unicast_client_pacs_avail_ctx_notify_cb(struct bt_conn *conn,
						       struct bt_gatt_subscribe_params *params,
						       const void *data, uint16_t length)
{
	struct bt_pacs_context context;
	struct net_buf_simple buf;

	LOG_DBG("conn %p len %u", conn, length);

	if (!data) {
		LOG_DBG("Unsubscribed");
		params->value_handle = BAP_HANDLE_UNUSED;
		return BT_GATT_ITER_STOP;
	}

	if (length != sizeof(context)) {
		LOG_ERR("Available context notification incorrect size: %u", length);
		return BT_GATT_ITER_STOP;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);
	context.snk = net_buf_simple_pull_le16(&buf);
	context.src = net_buf_simple_pull_le16(&buf);

	LOG_DBG("sink context %u, source context %u", context.snk, context.src);

	unicast_client_notify_available_contexts(conn, context.snk, context.src);

	return BT_GATT_ITER_CONTINUE;
}

static int unicast_client_pacs_avail_ctx_read(struct bt_conn *conn, uint16_t handle)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p", conn);

	client->read_params.func = unicast_client_pacs_avail_ctx_read_func;
	client->read_params.handle_count = 1U;
	client->read_params.single.handle = handle;
	client->read_params.single.offset = 0U;

	return bt_gatt_read(conn, &client->read_params);
}

static uint8_t unicast_client_pacs_avail_ctx_discover_cb(struct bt_conn *conn,
							 const struct bt_gatt_attr *attr,
							 struct bt_gatt_discover_params *discover)
{
	uint8_t index = bt_conn_index(conn);
	const struct bt_gatt_chrc *chrc;
	uint8_t chrc_properties;
	uint16_t value_handle;
	int err;

	if (!attr) {
		/* If available_ctx is not found, we terminate the discovery as
		 * the characteristic is mandatory
		 */
		LOG_ERR("Unable to find available PAC context");

		unicast_client_discover_complete(conn, BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);

		return BT_GATT_ITER_STOP;
	}

	chrc = attr->user_data;
	chrc_properties = chrc->properties;
	value_handle = chrc->value_handle;
	memset(discover, 0, sizeof(*discover));

	LOG_DBG("conn %p attr %p handle 0x%04x", conn, attr, value_handle);

	if (chrc_properties & BT_GATT_CHRC_NOTIFY) {
		struct bt_gatt_subscribe_params *sub_params;

		sub_params = &uni_cli_insts[index].avail_ctx_subscribe;

		if (sub_params->value_handle == 0U) {
			LOG_DBG("Subscribing to handle %u", value_handle);
			sub_params->value_handle = value_handle;
			sub_params->ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
			sub_params->end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			sub_params->disc_params = &uni_cli_insts[index].avail_ctx_cc_disc;
			sub_params->notify = unicast_client_pacs_avail_ctx_notify_cb;
			sub_params->value = BT_GATT_CCC_NOTIFY;
			atomic_set_bit(sub_params->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);

			err = bt_gatt_subscribe(conn, sub_params);
			if (err != 0) {
				(void)memset(sub_params, 0, sizeof(*sub_params));
				LOG_DBG("Failed to subscribe to avail_ctx: %d", err);

				unicast_client_discover_complete(conn, err);

				return BT_GATT_ITER_STOP;
			}
		} /* else already subscribed */
	} else {
		LOG_DBG("Invalid chrc->properties: %u", chrc_properties);
		/* If the characteristic is not subscribable we terminate the
		 * discovery as BT_GATT_CHRC_NOTIFY is mandatory
		 */
		unicast_client_discover_complete(conn, BT_ATT_ERR_NOT_SUPPORTED);

		return BT_GATT_ITER_STOP;
	}

	err = unicast_client_pacs_avail_ctx_read(conn, value_handle);
	if (err != 0) {
		LOG_DBG("Failed to read PACS avail_ctx: %d", err);

		unicast_client_discover_complete(conn, err);
	}

	return BT_GATT_ITER_STOP;
}

static int unicast_client_pacs_avail_ctx_discover(struct bt_conn *conn)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p", conn);

	client->disc_params.uuid = pacs_avail_ctx_uuid;
	client->disc_params.func = unicast_client_pacs_avail_ctx_discover_cb;
	client->disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	client->disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	client->disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	return bt_gatt_discover(conn, &client->disc_params);
}

static uint8_t unicast_client_pacs_location_read_func(struct bt_conn *conn, uint8_t err,
						      struct bt_gatt_read_params *read,
						      const void *data, uint16_t length)
{
	struct unicast_client *client;
	struct net_buf_simple buf;
	uint32_t location;
	int cb_err;

	memset(read, 0, sizeof(*read));

	client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p err 0x%02x len %u", conn, err, length);

	if (err != 0 || data == NULL || length != sizeof(location)) {
		LOG_DBG("Unable to read PACS location for dir %s: %u, %p, %u",
			bt_audio_dir_to_str(unicast_client_get_dir(client)), err, data, length);

		if (err == BT_ATT_ERR_SUCCESS) {
			err = BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;
		}

		unicast_client_discover_complete(conn, err);

		return BT_GATT_ITER_STOP;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);
	location = net_buf_simple_pull_le32(&buf);

	LOG_DBG("dir %s loc %X", bt_audio_dir_to_str(unicast_client_get_dir(client)), location);

	unicast_client_notify_location(conn, unicast_client_get_dir(client),
				       (enum bt_audio_location)location);

	/* Read available contexts */
	cb_err = unicast_client_pacs_avail_ctx_discover(conn);
	if (cb_err != 0) {
		LOG_ERR("Unable to read available contexts: %d", cb_err);

		unicast_client_discover_complete(conn, cb_err);
	}

	return BT_GATT_ITER_STOP;
}

static uint8_t unicast_client_pacs_location_notify_cb(struct bt_conn *conn,
						      struct bt_gatt_subscribe_params *params,
						      const void *data, uint16_t length)
{
	bool valid_notification = false;
	struct net_buf_simple buf;
	enum bt_audio_dir dir;
	uint32_t location;

	LOG_DBG("conn %p len %u", conn, length);

	if (conn == NULL) {
		/* conn was unpaired */
		return BT_GATT_ITER_CONTINUE;
	}

	if (!data) {
		LOG_DBG("Unsubscribed");
		params->value_handle = BAP_HANDLE_UNUSED;
		return BT_GATT_ITER_STOP;
	}

	if (length != sizeof(location)) {
		LOG_ERR("Location notification incorrect size: %u", length);
		return BT_GATT_ITER_STOP;
	}

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	if (params == &uni_cli_insts[bt_conn_index(conn)].snk_loc_subscribe) {
		dir = BT_AUDIO_DIR_SINK;
		valid_notification = true;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	if (params == &uni_cli_insts[bt_conn_index(conn)].src_loc_subscribe) {
		dir = BT_AUDIO_DIR_SOURCE;
		valid_notification = true;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	if (!valid_notification) {
		LOG_DBG("Invalid notification for params %p", params);

		return BT_GATT_ITER_CONTINUE;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);
	location = net_buf_simple_pull_le32(&buf);

	LOG_DBG("dir %s loc %X", bt_audio_dir_to_str(dir), location);

	unicast_client_notify_location(conn, dir, (enum bt_audio_location)location);

	return BT_GATT_ITER_CONTINUE;
}

static int unicast_client_pacs_location_read(struct bt_conn *conn, uint16_t handle)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p", conn);

	client->read_params.func = unicast_client_pacs_location_read_func;
	client->read_params.handle_count = 1U;
	client->read_params.single.handle = handle;
	client->read_params.single.offset = 0U;

	return bt_gatt_read(conn, &client->read_params);
}

static uint8_t unicast_client_pacs_location_discover_cb(struct bt_conn *conn,
							const struct bt_gatt_attr *attr,
							struct bt_gatt_discover_params *discover)
{
	uint8_t index = bt_conn_index(conn);
	const struct bt_gatt_chrc *chrc;
	uint16_t value_handle;
	int err;

	if (!attr) {
		/* If location is not found, we just continue reading the
		 * available contexts, as location is optional.
		 */
		err = unicast_client_pacs_avail_ctx_discover(conn);
		if (err != 0) {
			LOG_ERR("Unable to read available contexts: %d", err);

			unicast_client_discover_complete(conn, err);
		}

		return BT_GATT_ITER_STOP;
	}

	chrc = attr->user_data;
	value_handle = chrc->value_handle;
	memset(discover, 0, sizeof(*discover));

	LOG_DBG("conn %p attr %p handle 0x%04x", conn, attr, value_handle);

	if (chrc->properties & BT_GATT_CHRC_NOTIFY) {
		const struct unicast_client *client = &uni_cli_insts[index];
		const enum bt_audio_dir dir = unicast_client_get_dir(client);
		struct bt_gatt_subscribe_params *sub_params = NULL;

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
		if (dir == BT_AUDIO_DIR_SINK) {
			sub_params = &uni_cli_insts[index].snk_loc_subscribe;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
		if (dir == BT_AUDIO_DIR_SOURCE) {
			sub_params = &uni_cli_insts[index].src_loc_subscribe;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

		if (sub_params == NULL) {
			LOG_ERR("Could not find subscribe params for dir %s",
				bt_audio_dir_to_str(dir));

			unicast_client_discover_complete(conn, -EINVAL);

			return BT_GATT_ITER_STOP;
		}

		if (sub_params->value_handle == 0U) {
			sub_params->value_handle = value_handle;
			sub_params->ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
			sub_params->end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			sub_params->disc_params = &uni_cli_insts[index].loc_cc_disc;
			sub_params->notify = unicast_client_pacs_location_notify_cb;
			sub_params->value = BT_GATT_CCC_NOTIFY;
			atomic_set_bit(sub_params->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);

			err = bt_gatt_subscribe(conn, sub_params);
			if (err != 0) {
				(void)memset(sub_params, 0, sizeof(*sub_params));
				LOG_ERR("Failed to subscribe to location: %d", err);
			}
		}
	}

	err = unicast_client_pacs_location_read(conn, value_handle);
	if (err != 0) {
		LOG_DBG("Failed to read PACS location: %d", err);

		unicast_client_discover_complete(conn, err);
	}

	return BT_GATT_ITER_STOP;
}

static int unicast_client_pacs_location_discover(struct bt_conn *conn)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	const enum bt_audio_dir dir = unicast_client_get_dir(client);
	const struct bt_uuid *uuid = NULL;

	LOG_DBG("conn %p dir %s", conn, bt_audio_dir_to_str(dir));

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	if (dir == BT_AUDIO_DIR_SINK) {
		uuid = pacs_snk_loc_uuid;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	if (dir == BT_AUDIO_DIR_SOURCE) {
		uuid = pacs_src_loc_uuid;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	if (uuid == NULL) {
		LOG_DBG("Unsupported dir %s", bt_audio_dir_to_str(dir));

		return -EINVAL;
	}

	client->disc_params.uuid = uuid;

	client->disc_params.func = unicast_client_pacs_location_discover_cb;
	client->disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	client->disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	client->disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	return bt_gatt_discover(conn, &client->disc_params);
}

static void unicast_client_notify_supp_contexts(struct bt_conn *conn, enum bt_audio_context snk_ctx,
						enum bt_audio_context src_ctx)
{
	struct bt_bap_unicast_client_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&unicast_client_cbs, listener, next, _node) {
		if (listener->supported_contexts != NULL) {
			listener->supported_contexts(conn, snk_ctx, src_ctx);
		}
	}
}

static uint8_t unicast_client_pacs_supp_ctx_notify_cb(struct bt_conn *conn,
						      struct bt_gatt_subscribe_params *params,
						      const void *data, uint16_t length)
{
	struct bt_pacs_context context;
	struct net_buf_simple buf;

	LOG_DBG("conn %p len %u", conn, length);

	if (data == NULL) {
		LOG_DBG("Unsubscribed");
		params->value_handle = BAP_HANDLE_UNUSED;
		return BT_GATT_ITER_STOP;
	}

	if (length != sizeof(context)) {
		LOG_ERR("Supported context notification incorrect size: %u", length);
		return BT_GATT_ITER_STOP;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);
	context.snk = net_buf_simple_pull_le16(&buf);
	context.src = net_buf_simple_pull_le16(&buf);

	LOG_DBG("sink context %u, source context %u", context.snk, context.src);

	unicast_client_notify_supp_contexts(conn, context.snk, context.src);

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t unicast_client_pacs_supp_context_read_func(struct bt_conn *conn, uint8_t err,
							  struct bt_gatt_read_params *read,
							  const void *data, uint16_t length)
{
	struct bt_pacs_context context;
	struct net_buf_simple buf;
	int cb_err;

	memset(read, 0, sizeof(*read));

	LOG_DBG("conn %p err 0x%02x len %u", conn, err, length);

	if (err != 0 || data == NULL || length != sizeof(context)) {
		LOG_DBG("Could not read supported context: %d, %p, %u", err, data, length);

		if (err == BT_ATT_ERR_SUCCESS) {
			err = BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;
		}

		unicast_client_discover_complete(conn, err);

		return BT_GATT_ITER_STOP;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);
	context.snk = net_buf_simple_pull_le16(&buf);
	context.src = net_buf_simple_pull_le16(&buf);

	LOG_DBG("sink context %u, source context %u", context.snk, context.src);

	unicast_client_notify_supp_contexts(conn, context.snk, context.src);

	/* Read ASE instances */
	cb_err = unicast_client_pacs_location_discover(conn);
	if (cb_err != 0) {
		LOG_ERR("Unable to read PACS location: %d", cb_err);

		unicast_client_discover_complete(conn, cb_err);
	}

	return BT_GATT_ITER_STOP;
}

static int unicast_client_pacs_supp_ctx_read(struct bt_conn *conn, uint16_t handle)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p", conn);

	client->read_params.func = unicast_client_pacs_supp_context_read_func;
	client->read_params.handle_count = 1U;
	client->read_params.single.handle = handle;
	client->read_params.single.offset = 0U;

	return bt_gatt_read(conn, &client->read_params);
}

static uint8_t
unicast_client_pacs_supp_context_discover_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
					     struct bt_gatt_discover_params *discover)
{
	const struct bt_gatt_chrc *chrc;
	uint8_t chrc_properties;
	uint16_t value_handle;
	int err;

	if (attr == NULL) {
		LOG_ERR("Unable to find supported PAC context");

		unicast_client_discover_complete(conn, BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);

		return BT_GATT_ITER_STOP;
	}

	chrc = attr->user_data;
	chrc_properties = chrc->properties;
	value_handle = chrc->value_handle;
	memset(discover, 0, sizeof(*discover));

	LOG_DBG("conn %p attr %p handle 0x%04x", conn, attr, value_handle);

	/* Supported contexts are optionally notifiable */
	if ((chrc_properties & BT_GATT_CHRC_NOTIFY) != 0U) {
		const uint8_t conn_index = bt_conn_index(conn);
		struct bt_gatt_subscribe_params *sub_params;

		sub_params = &uni_cli_insts[conn_index].supp_ctx_subscribe;

		if (sub_params->value_handle == 0U) {
			LOG_DBG("Subscribing to handle %u", value_handle);
			sub_params->value_handle = value_handle;
			sub_params->ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
			sub_params->end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			sub_params->disc_params = &uni_cli_insts[conn_index].supp_ctx_cc_disc;
			sub_params->notify = unicast_client_pacs_supp_ctx_notify_cb;
			sub_params->value = BT_GATT_CCC_NOTIFY;
			atomic_set_bit(sub_params->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);

			err = bt_gatt_subscribe(conn, sub_params);
			if (err != 0) {
				(void)memset(sub_params, 0, sizeof(*sub_params));
				LOG_DBG("Failed to subscribe to supp_ctx: %d", err);

				unicast_client_discover_complete(conn, err);

				return BT_GATT_ITER_STOP;
			}
		} /* else already subscribed */
	}

	err = unicast_client_pacs_supp_ctx_read(conn, value_handle);
	if (err != 0) {
		LOG_DBG("Failed to read supported contexts: %d", err);

		unicast_client_discover_complete(conn, err);
	}

	return BT_GATT_ITER_STOP;
}

static int unicast_client_pacs_supp_context_discover(struct bt_conn *conn)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	LOG_DBG("conn %p", conn);

	client->disc_params.uuid = pacs_supp_context_uuid;
	client->disc_params.func = unicast_client_pacs_supp_context_discover_cb;
	client->disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
	client->disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	client->disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;

	return bt_gatt_discover(conn, &client->disc_params);
}

static uint8_t parse_pac_records(struct bt_conn *conn, struct net_buf_simple *buf,
				 enum bt_audio_dir dir)
{
	struct bt_pac_value *rsp;

	LOG_DBG("conn %p buf->len %u dir %s", conn, buf->len, bt_audio_dir_to_str(dir));

	if (buf->len < sizeof(*rsp)) {
		LOG_DBG("Invalid length of PAC record: %u", buf->len);

		return BT_ATT_ERR_INVALID_PDU;
	}

	rsp = net_buf_simple_pull_mem(buf, sizeof(*rsp));

	for (uint8_t i = 0U; i < rsp->num_pac; i++) {
		struct bt_audio_codec_cap codec_cap;
		struct bt_pac_codec *pac_codec;
		struct bt_pac_ltv_data *meta, *cc;
		void *cc_ltv, *meta_ltv;

		LOG_DBG("pac #%u/%u", i + 1, rsp->num_pac);

		if (buf->len < sizeof(*pac_codec)) {
			LOG_WRN("Malformed PAC: remaining len %u expected %zu", buf->len,
				sizeof(*pac_codec));

			return BT_ATT_ERR_INVALID_PDU;
		}

		pac_codec = net_buf_simple_pull_mem(buf, sizeof(*pac_codec));

		if (buf->len < sizeof(*cc)) {
			LOG_WRN("Malformed PAC: remaining len %u expected %zu", buf->len,
				sizeof(*cc));

			return BT_ATT_ERR_INVALID_PDU;
		}

		cc = net_buf_simple_pull_mem(buf, sizeof(*cc));
		if (buf->len < cc->len) {
			LOG_WRN("Malformed PAC: remaining len %u expected %u", buf->len, cc->len);

			return BT_ATT_ERR_INVALID_PDU;
		}

		cc_ltv = net_buf_simple_pull_mem(buf, cc->len);

		if (buf->len < sizeof(*meta)) {
			LOG_WRN("Malformed PAC: remaining len %u expected %zu", buf->len,
				sizeof(*meta));

			return BT_ATT_ERR_INVALID_PDU;
		}

		meta = net_buf_simple_pull_mem(buf, sizeof(*meta));
		if (buf->len < meta->len) {
			LOG_WRN("Malformed PAC: remaining len %u expected %u", buf->len, meta->len);

			return BT_ATT_ERR_INVALID_PDU;
		}

		meta_ltv = net_buf_simple_pull_mem(buf, meta->len);

		if (unicast_client_set_codec_cap(pac_codec->id, sys_le16_to_cpu(pac_codec->cid),
						 sys_le16_to_cpu(pac_codec->vid), cc_ltv, cc->len,
						 meta_ltv, meta->len, &codec_cap)) {
			LOG_DBG("Unable to parse Codec");

			return BT_ATT_ERR_UNLIKELY;
		}

		LOG_DBG("codec 0x%02x capabilities len %u meta len %u ", codec_cap.id,
			codec_cap.data_len, codec_cap.meta_len);

		unicast_client_notify_pac_record(conn, &codec_cap, dir);
	}

	return BT_ATT_ERR_SUCCESS;
}

static uint8_t unicast_client_read_pac_func(struct bt_conn *conn, uint8_t err,
					    struct bt_gatt_read_params *read, const void *data,
					    uint16_t length)
{
	uint16_t handle = read->single.handle;
	struct unicast_client *client;
	struct net_buf_simple *buf;
	enum bt_audio_dir dir;
	int cb_err = err;

	LOG_DBG("conn %p err 0x%02x len %u", conn, err, length);

	client = &uni_cli_insts[bt_conn_index(conn)];
	buf = &client->net_buf;

	if (long_read_discarded(client)) {
		return BT_GATT_ITER_STOP;
	}

	if (cb_err != BT_ATT_ERR_SUCCESS) {
		goto fail;
	}

	LOG_DBG("handle 0x%04x", handle);

	if (data != NULL) {
		if (net_buf_simple_tailroom(buf) < length) {
			LOG_DBG("Buffer full, invalid server response of size %u",
				length + client->net_buf.len);

			cb_err = BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;

			goto fail;
		}

		/* store data*/
		net_buf_simple_add_mem(buf, data, length);

		return BT_GATT_ITER_CONTINUE;
	}

	(void)memset(read, 0, sizeof(*read));

	/* unicast_client_get_dir(client) is only valid during discovery - If the read is triggered
	 * from a notification we can use the handles in the subscription parameters
	 */
	if (atomic_test_bit(client->flags, UNICAST_CLIENT_FLAG_DISCOVERY_IN_PROGRESS)) {
		dir = unicast_client_get_dir(client);
	} else {
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
		if (handle == client->snk_pac_subscribe.value_handle) {
			dir = BT_AUDIO_DIR_SINK;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
		if (handle == client->src_pac_subscribe.value_handle) {
			dir = BT_AUDIO_DIR_SOURCE;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
		__ASSERT(dir == BT_AUDIO_DIR_SINK || dir == BT_AUDIO_DIR_SOURCE, "Invalid dir: %d",
			 dir);
	}

	cb_err = parse_pac_records(conn, buf, dir);

	if (cb_err != BT_ATT_ERR_SUCCESS) {
		LOG_WRN("Failed to process all PAC records: %d", cb_err);
		goto fail;
	}

	/* Mark long read a completed */
	clear_and_reset_if_long_read(conn, buf);

	/* We read the PAC records during discovery but also if there are long-reads to be done
	 * afterwards. If we are in the middle of discovery when we reach this point, we continue
	 * the discovery, else we consider the read complete.
	 */
	if (atomic_test_bit(client->flags, UNICAST_CLIENT_FLAG_DISCOVERY_IN_PROGRESS)) {
		reset_att_buf(client);
		/* Read PACS contexts */
		cb_err = unicast_client_pacs_supp_context_discover(conn);
		if (cb_err != 0) {
			LOG_DBG("Unable to read PACS context: %d", cb_err);
			goto fail;
		}
	}

	return BT_GATT_ITER_STOP;

fail:
	clear_and_reset_if_long_read(conn, buf);
	if (atomic_test_bit(client->flags, UNICAST_CLIENT_FLAG_DISCOVERY_IN_PROGRESS)) {
		unicast_client_discover_complete(conn, cb_err);
	}

	return BT_GATT_ITER_STOP;
}

static int unicast_client_pac_read(struct bt_conn *conn, uint16_t handle)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];

	/* Reset to use for long read */
	reset_att_buf(client);

	client->read_params.func = unicast_client_read_pac_func;
	client->read_params.handle_count = 1U;
	client->read_params.single.handle = handle;
	client->read_params.single.offset = 0U;

	return bt_gatt_read(conn, &client->read_params);
}

static uint8_t unicast_client_pac_notify_cb(struct bt_conn *conn,
					    struct bt_gatt_subscribe_params *params,
					    const void *data, uint16_t length)
{
	struct unicast_client *client;
	struct net_buf_simple buf;
	enum bt_audio_dir dir;
	int err;

	LOG_DBG("conn %p len %u", conn, length);

	if (conn == NULL) {
		/* conn was unpaired */
		(void)memset(params, 0, sizeof(*params));
		return BT_GATT_ITER_CONTINUE;
	}

	client = &uni_cli_insts[bt_conn_index(conn)];

	if (client->long_read_func == unicast_client_read_pac_func &&
	    client->long_read_handle == params->value_handle) {
		/* Cancel any pending long reads for the endpoint */
		unicast_client_cancel_long_read(client);
	}

	if (data == NULL) {
		LOG_DBG("Unsubscribed");
		params->value_handle = BAP_HANDLE_UNUSED;

		return BT_GATT_ITER_CONTINUE;
	}

	if (length < sizeof(struct bt_pac_value)) {
		LOG_DBG("Notification too small (%u)", length);

		return BT_GATT_ITER_CONTINUE;
	}

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	if (params == &client->snk_pac_subscribe) {
		dir = BT_AUDIO_DIR_SINK;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	if (params == &client->src_pac_subscribe) {
		dir = BT_AUDIO_DIR_SOURCE;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
	__ASSERT(dir == BT_AUDIO_DIR_SINK || dir == BT_AUDIO_DIR_SOURCE, "Invalid dir: %d", dir);

	if (unicast_client_check_and_do_long_read(conn, params->value_handle, data, length,
						  unicast_client_read_pac_func)) {
		return BT_GATT_ITER_CONTINUE;
	}

	net_buf_simple_init_with_data(&buf, (void *)data, length);

	err = parse_pac_records(conn, &buf, dir);
	if (err != 0) {
		LOG_DBG("Unable to parse PAC records: %d", err);
	}

	return BT_GATT_ITER_CONTINUE;
}

static int unicast_client_pac_subscribe(struct bt_conn *conn, uint16_t handle)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	struct bt_gatt_subscribe_params *sub_params = NULL;
	const enum bt_audio_dir dir = unicast_client_get_dir(client);

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	if (dir == BT_AUDIO_DIR_SINK) {
		sub_params = &client->snk_pac_subscribe;
		sub_params->disc_params = &client->snk_pac_cc_disc;
	}

#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	if (dir == BT_AUDIO_DIR_SOURCE) {
		sub_params = &client->src_pac_subscribe;
		sub_params->disc_params = &client->src_pac_cc_disc;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
	__ASSERT(sub_params != NULL, "No subparams for dir: %d", dir);

	if (sub_params->value_handle == BAP_HANDLE_UNUSED) {
		int err;

		sub_params->value_handle = handle;
		sub_params->ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
		sub_params->end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
		sub_params->notify = unicast_client_pac_notify_cb;
		sub_params->value = BT_GATT_CCC_NOTIFY;
		atomic_set_bit(sub_params->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);

		err = bt_gatt_subscribe(conn, sub_params);
		if (err != 0) {
			(void)memset(sub_params, 0, sizeof(*sub_params));
			LOG_DBG("Failed to subscribe to %s PAC: %d", bt_audio_dir_to_str(dir), err);

			return err;
		}
	}

	return 0;
}

static uint8_t unicast_client_pac_discover_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
					      struct bt_gatt_discover_params *discover)
{
	struct unicast_client *client = &uni_cli_insts[bt_conn_index(conn)];
	struct bt_gatt_chrc *chrc;
	uint8_t chrc_properties;
	uint16_t value_handle;
	int err;

	if (attr == NULL) {
		LOG_DBG("Unable to find %s PAC",
			bt_audio_dir_to_str(unicast_client_get_dir(client)));

		unicast_client_discover_complete(conn, BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);

		return BT_GATT_ITER_STOP;
	}

	chrc = attr->user_data;
	value_handle = chrc->value_handle;
	chrc_properties = chrc->properties;
	memset(discover, 0, sizeof(*discover));

	LOG_DBG("conn %p attr %p handle 0x%04x dir %s", conn, attr, value_handle,
		bt_audio_dir_to_str(unicast_client_get_dir(client)));

	/* PAC records are optionally notifiable */
	if (chrc_properties & BT_GATT_CHRC_NOTIFY) {
		err = unicast_client_pac_subscribe(conn, value_handle);
		if (err != 0) {
			unicast_client_discover_complete(conn, err);

			return BT_GATT_ITER_STOP;
		}
	}

	err = unicast_client_pac_read(conn, value_handle);
	if (err != 0) {
		LOG_DBG("Failed to read %s PAC records: %d",
			bt_audio_dir_to_str(unicast_client_get_dir(client)), err);

		unicast_client_discover_complete(conn, err);

		return BT_GATT_ITER_STOP;
	}

	return BT_GATT_ITER_STOP;
}

static void unicast_client_disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (!bt_conn_is_type(conn, BT_CONN_TYPE_LE)) {
		return;
	}

	LOG_DBG("conn %p reason 0x%02x", conn, reason);

	unicast_client_ep_reset(conn, reason);
}

BT_CONN_CB_DEFINE(conn_cbs) = {
	.disconnected = unicast_client_disconnected,
};

int bt_bap_unicast_client_discover(struct bt_conn *conn, enum bt_audio_dir dir)
{
	struct unicast_client *client;
	struct bt_conn_info info;
	int err;

	if (conn == NULL) {
		LOG_DBG("conn is NULL");
		return -EINVAL;
	}

	err = bt_conn_get_info(conn, &info);
	__ASSERT(err == 0, "Failed to get conn info: %d", err);

	if (info.role != BT_CONN_ROLE_CENTRAL) {
		LOG_DBG("Invalid conn role: %u, shall be central", info.role);

		return -EINVAL;
	}

	if (bt_audio_security_check(conn) != BT_ATT_ERR_SUCCESS) {
		LOG_DBG("Invalid conn %p for discovery", conn);

		return -EINVAL;
	}

	if (dir != BT_AUDIO_DIR_SINK && dir != BT_AUDIO_DIR_SOURCE) {
		LOG_DBG("Invalid dir %d", dir);
		return -EINVAL;
	}

	/* Discovering a direction that is not supported by this device will always fail, so we
	 * reject it immediately
	 */
	if ((!IS_ENABLED(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK) && dir == BT_AUDIO_DIR_SINK) ||
	    (!IS_ENABLED(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC) && dir == BT_AUDIO_DIR_SOURCE)) {
		LOG_DBG("Unsupported dir %s", bt_audio_dir_to_str(dir));

		return -ENOTSUP;
	}

	client = &uni_cli_insts[bt_conn_index(conn)];
	if (atomic_test_and_set_bit(client->flags, UNICAST_CLIENT_FLAG_BUSY)) {
		LOG_DBG("Client connection is busy");
		return -EBUSY;
	}
	atomic_set_bit(client->flags, UNICAST_CLIENT_FLAG_DISCOVERY_IN_PROGRESS);

	/* We don't have any generic init function or client instances, but init'ing this multiple
	 * times is not a big deal
	 */
	k_work_init_delayable(&client->long_read_work, delayed_long_read_handler);
	atomic_set_bit(client->flags, UNICAST_CLIENT_FLAG_DISCOVERY_IN_PROGRESS);

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
	if (dir == BT_AUDIO_DIR_SINK) {
		client->disc_params.uuid = snk_uuid;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
	if (dir == BT_AUDIO_DIR_SOURCE) {
		client->disc_params.uuid = src_uuid;
	}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */

	client->disc_params.func = unicast_client_pac_discover_cb;
	client->disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
	client->disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	client->disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;

	unicast_client_set_dir(client, dir);

	err = bt_gatt_discover(conn, &client->disc_params);
	if (err != 0) {
		unicast_client_clear_dir(client);
		atomic_clear_bit(client->flags, UNICAST_CLIENT_FLAG_DISCOVERY_IN_PROGRESS);
		atomic_clear_bit(client->flags, UNICAST_CLIENT_FLAG_BUSY);
		/* Report expected possible errors */
		if (err == -ENOTCONN || err == -ENOMEM) {
			return err;
		}

		LOG_DBG("Unexpected err %d from bt_gatt_discover", err);

		return -ENOEXEC;
	}

	return 0;
}

int bt_bap_unicast_client_register_cb(struct bt_bap_unicast_client_cb *cb)
{
	if (cb == NULL) {
		LOG_DBG("cb is NULL");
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
		LOG_DBG("cb was NULL");
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&unicast_client_cbs, &cb->_node)) {
		LOG_DBG("cb was not registered");
		return -EALREADY;
	}

	return 0;
}
