/* pan.c - Bluetooth Personal Area Networking Profile */

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/classic/sdp.h>
#include <zephyr/bluetooth/classic/pan.h>

#if defined(CONFIG_BT_PAN_NET)
#include <zephyr/net/net_if.h>
#endif

#include "host/conn_internal.h"
#include "bnep_internal.h"
#include "pan_internal.h"

#define LOG_LEVEL CONFIG_BT_PAN_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_pan);

#define PAN_VERSION BT_PAN_VERSION

/* EtherTypes advertised in the BNEP protocol descriptor. */
#define PAN_NET_TYPE_IPV4 0x0800
#define PAN_NET_TYPE_ARP  0x0806
#define PAN_NET_TYPE_IPV6 0x86dd

/* PAN 1.0 section 8.1.1: BNEP channels require authentication and encryption. */
#define PAN_SECURITY_SERVICE_LEVEL 0x0001

/* Role and callbacks, published together once registration has succeeded. */
struct pan_config {
	enum bt_pan_role role;
	const struct bt_pan_cb *cb;
};

static struct pan_config pan_cfg;
static atomic_ptr_t pan_active;
static K_MUTEX_DEFINE(pan_register_lock);

static struct bt_pan connections[CONFIG_BT_MAX_CONN];

static uint16_t nap_net_access_type;
static uint32_t nap_max_net_access_rate;

static struct bt_pan *pan_from_bnep(struct bt_bnep *bnep)
{
	return CONTAINER_OF(bnep, struct bt_pan, bnep);
}

static const struct pan_config *pan_get_config(void)
{
	return atomic_ptr_get(&pan_active);
}

/*
 * The SDP server sends attributes in array order, which must be ascending
 * attribute ID order (Core Vol 3, Part B, sections 4.6.2 and 4.7.2). The
 * BT_SDP_NEW_SERVICE helper is not used as it is not in that order.
 */
#define PAN_SDP_RECORD_HANDLE                                                                      \
	{                                                                                          \
		BT_SDP_ATTR_RECORD_HANDLE,                                                         \
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT32), BT_SDP_ARRAY_32(0) }                            \
	}

#define PAN_SDP_SVCLASS(_svclass)                                                                  \
	BT_SDP_LIST(BT_SDP_ATTR_SVCLASS_ID_LIST, BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 3),             \
		    BT_SDP_DATA_ELEM_LIST({                                                        \
			    BT_SDP_TYPE_SIZE(BT_SDP_UUID16),                                       \
			    BT_SDP_ARRAY_16(_svclass)                                              \
		    },))

#define PAN_SDP_RECORD_STATE                                                                       \
	{                                                                                          \
		BT_SDP_ATTR_RECORD_STATE,                                                          \
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT32), BT_SDP_ARRAY_32(0) }                            \
	}

#define PAN_SDP_PROTO_DESC                                                                         \
	BT_SDP_LIST(                                                                               \
		BT_SDP_ATTR_PROTO_DESC_LIST, BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 27),                \
		BT_SDP_DATA_ELEM_LIST(                                                             \
		{                                                                                  \
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 6),                                      \
			BT_SDP_DATA_ELEM_LIST(                                                     \
			{                                                                          \
				BT_SDP_TYPE_SIZE(BT_SDP_UUID16),                                   \
				BT_SDP_ARRAY_16(BT_SDP_PROTO_L2CAP)                                \
			},                                                                         \
			{                                                                          \
				BT_SDP_TYPE_SIZE(BT_SDP_UINT16),                                   \
				BT_SDP_ARRAY_16(BT_UUID_BNEP_VAL)                                  \
			},)                                                                       \
		},                                                                                 \
		{                                                                                  \
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 17),                                     \
			BT_SDP_DATA_ELEM_LIST(                                                     \
			{                                                                          \
				BT_SDP_TYPE_SIZE(BT_SDP_UUID16),                                   \
				BT_SDP_ARRAY_16(BT_SDP_PROTO_BNEP)                                 \
			},                                                                         \
			{                                                                          \
				BT_SDP_TYPE_SIZE(BT_SDP_UINT16),                                   \
				BT_SDP_ARRAY_16(PAN_VERSION)                                       \
			},                                                                         \
			{                                                                          \
				BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 9),                              \
				BT_SDP_DATA_ELEM_LIST(                                             \
				{                                                                  \
					BT_SDP_TYPE_SIZE(BT_SDP_UINT16),                           \
					BT_SDP_ARRAY_16(PAN_NET_TYPE_IPV4)                         \
				},                                                                 \
				{                                                                  \
					BT_SDP_TYPE_SIZE(BT_SDP_UINT16),                           \
					BT_SDP_ARRAY_16(PAN_NET_TYPE_ARP)                          \
				},                                                                 \
				{                                                                  \
					BT_SDP_TYPE_SIZE(BT_SDP_UINT16),                           \
					BT_SDP_ARRAY_16(PAN_NET_TYPE_IPV6)                         \
				},)                                                               \
			},)                                                                       \
		},))

#define PAN_SDP_BROWSE_GROUP                                                                       \
	BT_SDP_LIST(BT_SDP_ATTR_BROWSE_GRP_LIST, BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 3),             \
		    BT_SDP_DATA_ELEM_LIST({                                                        \
			    BT_SDP_TYPE_SIZE(BT_SDP_UUID16),                                       \
			    BT_SDP_ARRAY_16(BT_SDP_PUBLIC_BROWSE_GROUP)                            \
		    },))

#define PAN_SDP_LANG_BASE                                                                          \
	BT_SDP_LIST(BT_SDP_ATTR_LANG_BASE_ATTR_ID_LIST, BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 9),      \
		    BT_SDP_DATA_ELEM_LIST(                                                         \
			    { BT_SDP_TYPE_SIZE(BT_SDP_UINT16), BT_SDP_ARRAY_8('n', 'e') },         \
			    { BT_SDP_TYPE_SIZE(BT_SDP_UINT16), BT_SDP_ARRAY_16(106) },             \
			    { BT_SDP_TYPE_SIZE(BT_SDP_UINT16),                                     \
			      BT_SDP_ARRAY_16(BT_SDP_PRIMARY_LANG_BASE) },))

#define PAN_SDP_PROFILE_DESC(_svclass)                                                             \
	BT_SDP_LIST(BT_SDP_ATTR_PROFILE_DESC_LIST, BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 8),           \
		    BT_SDP_DATA_ELEM_LIST(                                                         \
		    {                                                                              \
			    BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 6),                                  \
			    BT_SDP_DATA_ELEM_LIST(                                                 \
			    {                                                                      \
				    BT_SDP_TYPE_SIZE(BT_SDP_UUID16),                               \
				    BT_SDP_ARRAY_16(_svclass)                                      \
			    },                                                                     \
			    {                                                                      \
				    BT_SDP_TYPE_SIZE(BT_SDP_UINT16),                               \
				    BT_SDP_ARRAY_16(PAN_VERSION)                                   \
			    },)                                                                   \
		    },))

#define PAN_SDP_SERVICE_DESC(_desc)                                                                \
	{                                                                                          \
		BT_SDP_ATTR_SVCDESC_PRIMARY,                                                       \
		{ BT_SDP_TYPE_SIZE_VAR(BT_SDP_TEXT_STR8, (sizeof(_desc) - 1)), _desc }             \
	}

#define PAN_SDP_SECURITY_DESC                                                                      \
	{                                                                                          \
		BT_SDP_ATTR_SECURITY_DESC,                                                         \
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT16), BT_SDP_ARRAY_16(PAN_SECURITY_SERVICE_LEVEL) }   \
	}

static struct bt_sdp_attribute panu_attrs[] = {
	PAN_SDP_RECORD_HANDLE,
	PAN_SDP_SVCLASS(BT_SDP_PANU_SVCLASS),
	PAN_SDP_RECORD_STATE,
	PAN_SDP_PROTO_DESC,
	PAN_SDP_BROWSE_GROUP,
	PAN_SDP_LANG_BASE,
	PAN_SDP_PROFILE_DESC(BT_SDP_PANU_SVCLASS),
	BT_SDP_SERVICE_NAME("PAN User"),
	PAN_SDP_SERVICE_DESC("Personal Ad-hoc User Service"),
	PAN_SDP_SECURITY_DESC,
};

static struct bt_sdp_attribute nap_attrs[] = {
	PAN_SDP_RECORD_HANDLE,
	PAN_SDP_SVCLASS(BT_SDP_NAP_SVCLASS),
	PAN_SDP_RECORD_STATE,
	PAN_SDP_PROTO_DESC,
	PAN_SDP_BROWSE_GROUP,
	PAN_SDP_LANG_BASE,
	PAN_SDP_PROFILE_DESC(BT_SDP_NAP_SVCLASS),
	BT_SDP_SERVICE_NAME("Network Access Point"),
	PAN_SDP_SERVICE_DESC("Network Access Point Service"),
	PAN_SDP_SECURITY_DESC,
	{
		BT_SDP_ATTR_NET_ACCESS_TYPE,
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT16), &nap_net_access_type }
	},
	{
		BT_SDP_ATTR_MAX_NET_ACCESSRATE,
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT32), &nap_max_net_access_rate }
	},
};

static struct bt_sdp_record panu_rec = BT_SDP_RECORD(panu_attrs);
static struct bt_sdp_record nap_rec = BT_SDP_RECORD(nap_attrs);

static __maybe_unused bool pan_sdp_attrs_ascending(const struct bt_sdp_record *rec)
{
	for (size_t i = 1; i < rec->attr_count; i++) {
		if (rec->attrs[i].id <= rec->attrs[i - 1].id) {
			return false;
		}
	}

	return true;
}

static struct bt_pan *pan_get_session(struct bt_conn *conn)
{
	size_t index;

	if (conn == NULL) {
		return NULL;
	}

	index = bt_conn_index(conn);

	if (index >= ARRAY_SIZE(connections)) {
		return NULL;
	}

	return &connections[index];
}

static uint16_t pan_local_service(enum bt_pan_role role)
{
	return role == BT_PAN_ROLE_NAP ? BNEP_SVC_NAP : BNEP_SVC_PANU;
}

static void pan_bnep_connected(struct bt_bnep *bnep)
{
	struct bt_pan *pan = pan_from_bnep(bnep);

	LOG_DBG("PAN connected");

	if (pan->cb && pan->cb->connected) {
		pan->cb->connected(pan);
	}
}

static void pan_bnep_disconnected(struct bt_bnep *bnep)
{
	struct bt_pan *pan = pan_from_bnep(bnep);

	LOG_DBG("PAN disconnected");

	if (pan->cb && pan->cb->disconnected) {
		pan->cb->disconnected(pan);
	}

	/*
	 * Leave the embedded L2CAP channel intact. bt_l2cap_br_chan_del() still
	 * has to run its destroy hook, which cancels the channel RTX work.
	 * bnep_l2cap_released() clears the BNEP object after that.
	 */
#if defined(CONFIG_BT_PAN_NET)
	/* Also releases the interface binding, so the next peer can attach. */
	bt_pan_net_detach(pan);
#endif
	pan->cb = NULL;
	atomic_clear(&pan->in_use);
}

static void pan_bnep_recv(struct bt_bnep *bnep, struct net_buf *buf)
{
	struct bt_pan *pan = pan_from_bnep(bnep);

#if defined(CONFIG_BT_PAN_NET)
	if (bt_pan_net_rx(pan, buf)) {
		return;
	}
#endif

	if (pan->cb && pan->cb->recv) {
		pan->cb->recv(pan, buf);
	}
}

static const struct bt_bnep_cb bnep_pan_cb = {
	.connected = pan_bnep_connected,
	.disconnected = pan_bnep_disconnected,
	.recv = pan_bnep_recv,
};

static int pan_bnep_accept(struct bt_conn *conn, struct bt_bnep **bnep)
{
	const struct pan_config *cfg = pan_get_config();
	struct bt_pan *pan;
	int err;

	if (cfg == NULL) {
		return -ECONNREFUSED;
	}

	pan = pan_get_session(conn);
	if (pan == NULL) {
		return -ENOMEM;
	}

	if (cfg->cb->accept != NULL) {
		err = cfg->cb->accept(conn);
		if (err != 0) {
			return err;
		}
	} else if (cfg->role != BT_PAN_ROLE_NAP) {
		return -ECONNREFUSED;
	}

	if (!atomic_cas(&pan->in_use, 0, 1)) {
		return -EALREADY;
	}

	pan->role = cfg->role;
	pan->cb = cfg->cb;

	err = bt_bnep_accept(conn, &pan->bnep, pan_local_service(cfg->role));
	if (err != 0) {
		pan->cb = NULL;
		atomic_clear(&pan->in_use);
		return err;
	}

	*bnep = &pan->bnep;

	return 0;
}

int bt_pan_register(enum bt_pan_role role, const struct bt_pan_cb *cb,
		    const struct bt_pan_nap_info *nap)
{
	struct bt_sdp_record *rec;
	int err;

	if (cb == NULL) {
		return -EINVAL;
	}

	if (role != BT_PAN_ROLE_PANU && role != BT_PAN_ROLE_NAP) {
		return -EINVAL;
	}

	if ((role == BT_PAN_ROLE_NAP) != (nap != NULL)) {
		return -EINVAL;
	}

	k_mutex_lock(&pan_register_lock, K_FOREVER);

	if (pan_get_config() != NULL) {
		err = -EALREADY;
		goto unlock;
	}

	err = bt_bnep_init();
	if (err != 0) {
		goto unlock;
	}

	if (role == BT_PAN_ROLE_NAP) {
		nap_net_access_type = nap->net_access_type;
		nap_max_net_access_rate = nap->max_net_access_rate;
		rec = &nap_rec;
	} else {
		rec = &panu_rec;
	}

	__ASSERT(pan_sdp_attrs_ascending(rec), "PAN SDP attributes out of order");

	err = bt_sdp_register_service(rec);
	if (err != 0) {
		LOG_ERR("PAN SDP registration failed (%d)", err);
		goto unlock;
	}

	pan_cfg.role = role;
	pan_cfg.cb = cb;

	bt_bnep_register_cb(&bnep_pan_cb);
	bt_bnep_register_accept(pan_bnep_accept);

	/* Incoming connections are refused until this point. */
	atomic_ptr_set(&pan_active, &pan_cfg);

unlock:
	k_mutex_unlock(&pan_register_lock);

	return err;
}

struct bt_pan *bt_pan_lookup(struct bt_conn *conn)
{
	return pan_get_session(conn);
}

struct bt_pan *bt_pan_get(struct bt_conn *conn)
{
	struct bt_pan *pan = pan_get_session(conn);

	if (pan == NULL || pan->bnep.conn == NULL) {
		return NULL;
	}

	return pan;
}

int bt_pan_connect(struct bt_conn *conn, struct bt_pan *pan)
{
	const struct pan_config *cfg = pan_get_config();
	int err;

	if (conn == NULL || pan == NULL || cfg == NULL || cfg->role != BT_PAN_ROLE_PANU) {
		return -EINVAL;
	}

	if (pan != pan_get_session(conn)) {
		return -EINVAL;
	}

	if (!atomic_cas(&pan->in_use, 0, 1)) {
		return -EALREADY;
	}

	pan->role = BT_PAN_ROLE_PANU;
	pan->cb = cfg->cb;

	err = bt_bnep_connect(conn, &pan->bnep, BNEP_SVC_PANU, BNEP_SVC_NAP);
	if (err != 0) {
		pan->cb = NULL;
		atomic_clear(&pan->in_use);
		return err;
	}

	return 0;
}

int bt_pan_disconnect(struct bt_pan *pan)
{
	if (pan == NULL) {
		return -EINVAL;
	}

	return bt_bnep_disconnect(&pan->bnep);
}

int bt_pan_send(struct bt_pan *pan, struct net_buf *buf)
{
	if (pan == NULL) {
		return -EINVAL;
	}

	return bt_bnep_send(&pan->bnep, buf);
}

struct net_buf *bt_pan_alloc_buf(size_t len)
{
	return bt_bnep_alloc_buf(len);
}

enum bt_pan_state bt_pan_get_state(const struct bt_pan *pan)
{
	if (pan == NULL) {
		return BT_PAN_STATE_DISCONNECTED;
	}

	switch (bnep_get_state(&pan->bnep)) {
	case BT_BNEP_STATE_CONNECTING:
		return BT_PAN_STATE_CONNECTING;
	case BT_BNEP_STATE_CONNECTED:
		return BT_PAN_STATE_CONNECTED;
	default:
		return BT_PAN_STATE_DISCONNECTED;
	}
}

enum bt_pan_role bt_pan_get_role(const struct bt_pan *pan)
{
	if (pan == NULL) {
		return BT_PAN_ROLE_PANU;
	}

	return pan->role;
}

struct bt_conn *bt_pan_get_conn(const struct bt_pan *pan)
{
	if (pan == NULL) {
		return NULL;
	}

	return pan->bnep.conn;
}
