/* sco.c - Bluetooth sco handling */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright 2024-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <errno.h>

#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>

#include <common/bt_str.h>

#include <host/addr_internal.h>
#include <host/hci_core.h>
#include "br.h"
#include <host/conn_internal.h>
#include "host/buf_view.h"
#include "sco_internal.h"

#define LOG_LEVEL CONFIG_BT_CONN_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_sco);

struct bt_sco_server *sco_server;

#define SCO_CHAN(_sco) ((_sco)->sco.chan);

static sys_slist_t sco_conn_cbs = SYS_SLIST_STATIC_INIT(&sco_conn_cbs);
static sys_slist_t sco_hci_cbs = SYS_SLIST_STATIC_INIT(&sco_hci_cbs);

#define sco(buf) ((struct bt_conn_rx *)net_buf_user_data(buf))

#if defined(CONFIG_BT_VOICE_OVER_HCI)
static atomic_ptr_t buf_rx_freed_cb;

static void sco_in_pool_destroy(struct net_buf *buf)
{
	bt_sco_buf_rx_freed_cb_t cb;

	cb = (bt_sco_buf_rx_freed_cb_t)atomic_ptr_get(&buf_rx_freed_cb);

#if defined(CONFIG_BT_HCI_SCO_FLOW_CONTROL)
	if (bt_dev.br.sco_c2h_fc_enabled) {
		bt_hci_host_num_completed_packets(buf, BT_BUF_SCO_IN);
	} else {
		net_buf_destroy(buf);
	}
#else
	net_buf_destroy(buf);
#endif /* CONFIG_BT_HCI_SCO_FLOW_CONTROL */

	if (cb != NULL) {
		cb();
	}
}

void bt_sco_buf_rx_freed_cb_set(bt_sco_buf_rx_freed_cb_t cb)
{
	atomic_ptr_set(&buf_rx_freed_cb, (void *)cb);
}

NET_BUF_POOL_FIXED_DEFINE(sco_rx_pool, BT_BUF_SCO_RX_COUNT, BT_BUF_SCO_RX_SIZE,
			  sizeof(struct bt_conn_rx), sco_in_pool_destroy);

struct net_buf *bt_sco_get_rx(k_timeout_t timeout)
{
	struct net_buf *buf = net_buf_alloc(&sco_rx_pool, timeout);

	if (buf != NULL) {
		net_buf_add_u8(buf, BT_HCI_H4_SCO);
		sco(buf)->handle = BT_CONN_HANDLE_INVALID;
		sco(buf)->index = BT_CONN_INDEX_INVALID;
	}

	return buf;
}
#endif /* CONFIG_BT_VOICE_OVER_HCI */

int bt_sco_server_register(struct bt_sco_server *server)
{
	if (!server) {
		LOG_DBG("Invalid parameter: server %p", server);
		return -EINVAL;
	}

	if (sco_server) {
		return -EADDRINUSE;
	}

	if (!server->accept) {
		return -EINVAL;
	}

	if (server->sec_level > BT_SECURITY_L3) {
		return -EINVAL;
	}

	LOG_DBG("%p", server);

	sco_server = server;

	return 0;
}

int bt_sco_server_unregister(struct bt_sco_server *server)
{
	if (!server) {
		LOG_DBG("Invalid parameter: server %p", server);
		return -EINVAL;
	}

	if (sco_server != server) {
		return -EINVAL;
	}

	sco_server = NULL;

	return 0;
}

static void notify_connected(struct bt_conn *conn)
{
	struct bt_sco_conn_cb *callback;

	SYS_SLIST_FOR_EACH_CONTAINER(&sco_conn_cbs, callback, _node) {
		if (callback->connected) {
			callback->connected(conn, conn->err);
		}
	}

	STRUCT_SECTION_FOREACH(bt_sco_conn_cb, cb) {
		if (cb->connected) {
			cb->connected(conn, conn->err);
		}
	}
}

static void notify_disconnected(struct bt_conn *conn)
{
	struct bt_sco_conn_cb *callback;

	SYS_SLIST_FOR_EACH_CONTAINER(&sco_conn_cbs, callback, _node) {
		if (callback->disconnected) {
			callback->disconnected(conn, conn->err);
		}
	}

	STRUCT_SECTION_FOREACH(bt_sco_conn_cb, cb) {
		if (cb->disconnected) {
			cb->disconnected(conn, conn->err);
		}
	}
}

static void notify_setup_sco_cmd(struct bt_conn *conn, struct bt_hci_cp_setup_sync_conn *cp)
{
	struct bt_sco_hci_cb *callback;

	SYS_SLIST_FOR_EACH_CONTAINER(&sco_hci_cbs, callback, _node) {
		if (callback->setup != NULL) {
			callback->setup(conn, cp);
		}
	}

	STRUCT_SECTION_FOREACH(bt_sco_hci_cb, cb) {
		if (cb->setup != NULL) {
			cb->setup(conn, cp);
		}
	}
}

static void notify_accept_sco_req_cmd(struct bt_hci_cp_accept_sync_conn_req *cp)
{
	struct bt_sco_hci_cb *callback;

	SYS_SLIST_FOR_EACH_CONTAINER(&sco_hci_cbs, callback, _node) {
		if (callback->accept != NULL) {
			callback->accept(cp);
		}
	}

	STRUCT_SECTION_FOREACH(bt_sco_hci_cb, cb) {
		if (cb->accept != NULL) {
			cb->accept(cp);
		}
	}
}

void bt_sco_connected(struct bt_conn *sco)
{
	struct bt_sco_chan *chan;

	if (sco == NULL || sco->type != BT_CONN_TYPE_SCO) {
		LOG_ERR("Invalid parameters: sco %p sco->type %u", sco, sco ? sco->type : 0);
		return;
	}

	LOG_DBG("%p", sco);

	notify_connected(sco);

	chan = SCO_CHAN(sco);
	if (chan == NULL) {
		LOG_ERR("Could not lookup chan from connected SCO");
		return;
	}

	bt_sco_chan_set_state(chan, BT_SCO_STATE_CONNECTED);

	if (chan->ops && chan->ops->connected) {
		chan->ops->connected(chan);
	}
}

void bt_sco_disconnected(struct bt_conn *sco)
{
	struct bt_sco_chan *chan;
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	struct net_buf *buf;
#endif /* CONFIG_BT_VOICE_OVER_HCI */

	if (sco == NULL || sco->type != BT_CONN_TYPE_SCO) {
		LOG_ERR("Invalid parameters: sco %p sco->type %u", sco, sco ? sco->type : 0);
		return;
	}
	LOG_DBG("%p", sco);

#if defined(CONFIG_BT_VOICE_OVER_HCI)
	bt_dev_lock();
	while ((buf = k_fifo_get(&sco->sco.tx_queue, K_NO_WAIT)) != NULL) {
		__ASSERT_NO_MSG(!bt_buf_has_view(buf));
		bt_dev_unlock();
		net_buf_unref(buf);
		bt_dev_lock();
	}
	bt_dev_unlock();

	bt_conn_tx_notify(sco, true);
#endif /* CONFIG_BT_VOICE_OVER_HCI */

	notify_disconnected(sco);

	bt_sco_cleanup_acl(sco);

	chan = SCO_CHAN(sco);
	if (chan == NULL) {
		LOG_ERR("Could not lookup chan from connected SCO");
		return;
	}

	bt_sco_chan_set_state(chan, BT_SCO_STATE_DISCONNECTED);

	if (chan->ops && chan->ops->disconnected) {
		chan->ops->disconnected(chan, sco->err);
	}

	chan->sco = NULL;
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	chan->stream = NULL;
#endif /* CONFIG_BT_VOICE_OVER_HCI */
}

static uint8_t sco_server_check_security(struct bt_conn *conn)
{
	if (IS_ENABLED(CONFIG_BT_CONN_DISABLE_SECURITY)) {
		return BT_HCI_ERR_SUCCESS;
	}

	if (conn->sec_level >= sco_server->sec_level) {
		return BT_HCI_ERR_SUCCESS;
	}

	return BT_HCI_ERR_INSUFFICIENT_SECURITY;
}

#if defined(CONFIG_BT_CONN_LOG_LEVEL_DBG)
static const char *bt_sco_chan_state_str(uint8_t state)
{
	switch (state) {
	case BT_SCO_STATE_DISCONNECTED:
		return "disconnected";
	case BT_SCO_STATE_CONNECTING:
		return "connecting";
	case BT_SCO_STATE_ENCRYPT_PENDING:
		return "encryption pending";
	case BT_SCO_STATE_CONNECTED:
		return "connected";
	case BT_SCO_STATE_DISCONNECTING:
		return "disconnecting";
	default:
		return "unknown";
	}
}

void bt_sco_chan_set_state_debug(struct bt_sco_chan *chan,
				 enum bt_sco_state state,
				 const char *func, int line)
{
	LOG_DBG("chan %p sco %p %s -> %s", chan, chan->sco, bt_sco_chan_state_str(chan->state),
		bt_sco_chan_state_str(state));

	/* check transitions validness */
	switch (state) {
	case BT_SCO_STATE_DISCONNECTED:
		/* regardless of old state always allows this states */
		break;
	case BT_SCO_STATE_ENCRYPT_PENDING:
		__fallthrough;
	case BT_SCO_STATE_CONNECTING:
		if (chan->state != BT_SCO_STATE_DISCONNECTED) {
			LOG_WRN("%s()%d: invalid transition", func, line);
		}
		break;
	case BT_SCO_STATE_CONNECTED:
		if (chan->state != BT_SCO_STATE_CONNECTING) {
			LOG_WRN("%s()%d: invalid transition", func, line);
		}
		break;
	case BT_SCO_STATE_DISCONNECTING:
		if (chan->state != BT_SCO_STATE_CONNECTING &&
			chan->state != BT_SCO_STATE_CONNECTED) {
			LOG_WRN("%s()%d: invalid transition", func, line);
		}
		break;
	default:
		LOG_ERR("%s()%d: unknown (%u) state was set", func, line, state);
		return;
	}

	chan->state = state;
}
#else
void bt_sco_chan_set_state(struct bt_sco_chan *chan, enum bt_sco_state state)
{
	chan->state = state;
}
#endif /* CONFIG_BT_CONN_LOG_LEVEL_DBG */


static void bt_sco_chan_add(struct bt_conn *sco, struct bt_sco_chan *chan)
{
	/* Attach SCO channel to the connection */
	chan->sco = sco;
	sco->sco.chan = chan;

	LOG_DBG("sco %p chan %p", sco, chan);
}

static int sco_accept(struct bt_conn *acl, struct bt_conn *sco)
{
	struct bt_sco_accept_info accept_info;
	struct bt_sco_chan *chan = NULL;
	int err;

	if (!sco || sco->type != BT_CONN_TYPE_SCO) {
		LOG_ERR("Invalid parameters: sco %p sco->type %u", sco, sco ? sco->type : 0);
		return -EINVAL;
	}

	LOG_DBG("%p", sco);

	accept_info.acl = acl;
	memcpy(accept_info.dev_class, sco->sco.dev_class, sizeof(accept_info.dev_class));
	accept_info.link_type = sco->sco.link_type;

	err = sco_server->accept(&accept_info, &chan);
	if (err < 0) {
		LOG_ERR("Server failed to accept: %d", err);
		return err;
	}

	if (chan == NULL || chan->ops == NULL) {
		LOG_ERR("invalid parameter: chan %p", chan);
		return -EINVAL;
	}

	if (chan->sco != NULL) {
		LOG_ERR("chan %p already has a link", chan);
		return -EBUSY;
	}

	bt_sco_chan_add(sco, chan);
	bt_sco_chan_set_state(chan, BT_SCO_STATE_CONNECTING);

	return 0;
}

static int accept_sco_conn(const bt_addr_t *bdaddr, struct bt_conn *sco_conn)
{
	struct bt_hci_cp_accept_sync_conn_req cp;
	struct net_buf *buf;
	int err;

	err = sco_accept(sco_conn->sco.acl, sco_conn);
	if (err) {
		return err;
	}

	bt_addr_copy(&cp.bdaddr, bdaddr);
	cp.pkt_type = sys_cpu_to_le16(sco_conn->sco.pkt_type);
	cp.tx_bandwidth = sys_cpu_to_le32(0x00001f40);
	cp.rx_bandwidth = sys_cpu_to_le32(0x00001f40);
	cp.max_latency = sys_cpu_to_le16(BT_HCI_SCO_MAX_LATENCY_DEFAULT);
	cp.retrans_effort = BT_HCI_SCO_RETRANS_EFFORT_DEFAULT;
	cp.content_format = sys_cpu_to_le16(sco_conn->sco.chan->voice_setting);

	/* Callbacks may need command buffers for controller configuration. */
	notify_accept_sco_req_cmd(&cp);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	net_buf_add_mem(buf, &cp, sizeof(cp));

	err = bt_hci_cmd_send_sync(BT_HCI_OP_ACCEPT_SYNC_CONN_REQ, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	return 0;
}

uint8_t bt_esco_conn_req(struct bt_hci_evt_conn_request *evt)
{
	struct bt_conn *sco_conn;
	uint8_t sec_err;

	if (sco_server == NULL) {
		LOG_ERR("No SCO server registered");
		return BT_HCI_ERR_UNSPECIFIED;
	}

	sco_conn = bt_conn_add_sco(&evt->bdaddr, evt->link_type);
	if (!sco_conn) {
		return BT_HCI_ERR_INSUFFICIENT_RESOURCES;
	}

	sec_err = sco_server_check_security(sco_conn->sco.acl);
	if (BT_HCI_ERR_SUCCESS != sec_err) {
		LOG_DBG("Insufficient security %u", sec_err);
		bt_sco_cleanup(bt_conn_take(&sco_conn));
		return sec_err;
	}

	memcpy(sco_conn->sco.dev_class, evt->dev_class, sizeof(sco_conn->sco.dev_class));
	sco_conn->sco.link_type = evt->link_type;

	if (accept_sco_conn(&evt->bdaddr, sco_conn)) {
		struct bt_sco_chan *chan = sco_conn->sco.chan;

		LOG_ERR("Error accepting connection from %s", bt_addr_str(&evt->bdaddr));

		/* If the server accepted the connection request, a channel was
		 * attached in sco_accept(). Detach it before releasing the
		 * connection object so that the channel does not keep a
		 * dangling reference to it. The disconnected callback is not
		 * called since the connection was never established.
		 */
		if (chan != NULL) {
			bt_sco_chan_set_state(chan, BT_SCO_STATE_DISCONNECTED);
			chan->sco = NULL;
		}

		bt_sco_cleanup(bt_conn_take(&sco_conn));
		return BT_HCI_ERR_UNSPECIFIED;
	}

	sco_conn->role = BT_HCI_ROLE_PERIPHERAL;
	bt_conn_set_state(sco_conn, BT_CONN_INITIATING);
	bt_conn_unref(sco_conn);

	return BT_HCI_ERR_SUCCESS;
}

void bt_sco_cleanup_acl(struct bt_conn *sco)
{
	LOG_DBG("%p", sco);

	bt_conn_drop(&sco->sco.acl);
}

/* The ACL connection of an SCO connection being set up, or NULL when it has gone down. As long as
 * the object points at the connection found by the address, that is the connection it was set up
 * on.
 */
static struct bt_conn *sco_acl_lookup(struct bt_conn *sco_conn, const bt_addr_t *peer)
{
	struct bt_conn *acl = bt_conn_lookup_addr_br(peer);

	if (sco_conn->sco.acl != acl) {
		bt_conn_drop(&acl);
	}

	return acl;
}

static int sco_setup_sync_conn(struct bt_conn *sco_conn, const bt_addr_t *peer)
{
	struct bt_hci_cp_setup_sync_conn cp;
	struct net_buf *buf;
	struct bt_conn *acl;
	int err;

	acl = sco_acl_lookup(sco_conn, peer);
	if (acl == NULL) {
		return -ENOTCONN;
	}

	LOG_DBG("handle : %x", acl->handle);

	cp.handle = sys_cpu_to_le16(acl->handle);
	cp.pkt_type = sys_cpu_to_le16(sco_conn->sco.pkt_type);
	cp.tx_bandwidth = sys_cpu_to_le32(0x00001f40);
	cp.rx_bandwidth = sys_cpu_to_le32(0x00001f40);
	cp.max_latency = sys_cpu_to_le16(BT_HCI_SCO_MAX_LATENCY_DEFAULT);
	cp.retrans_effort = BT_HCI_SCO_RETRANS_EFFORT_DEFAULT;
	cp.content_format = sys_cpu_to_le16(sco_conn->sco.chan->voice_setting);

	/* Callbacks may need command buffers for controller configuration. */
	notify_setup_sco_cmd(acl, &cp);
	bt_conn_drop(&acl);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	/* The ACL connection can have gone down while the callbacks ran or while waiting for the
	 * buffer.
	 */
	acl = sco_acl_lookup(sco_conn, peer);
	if (acl == NULL) {
		net_buf_unref(buf);
		return -ENOTCONN;
	}

	bt_conn_drop(&acl);

	net_buf_add_mem(buf, &cp, sizeof(cp));

	err = bt_hci_cmd_send_sync(BT_HCI_OP_SETUP_SYNC_CONN, net_buf_take_plain(&buf), NULL);
	if (err < 0) {
		return err;
	}
	return 0;
}

struct bt_conn *bt_conn_create_sco(const bt_addr_t *peer, struct bt_sco_chan *chan)
{
	struct bt_conn *sco_conn;
	int link_type;

	sco_conn = bt_conn_lookup_addr_sco(peer);
	if (sco_conn) {
		switch (sco_conn->state) {
		case BT_CONN_INITIATING:
		case BT_CONN_CONNECTED:
			return sco_conn;
		default:
			bt_conn_unref(sco_conn);
			return NULL;
		}
	}

	if (BT_FEAT_LMP_ESCO_CAPABLE(bt_dev.features)) {
		link_type = BT_HCI_ESCO;
	} else {
		link_type = BT_HCI_SCO;
	}

	sco_conn = bt_conn_add_sco(peer, link_type);
	if (!sco_conn) {
		return NULL;
	}

	sco_conn->sco.link_type = link_type;

	bt_sco_chan_add(sco_conn, chan);
	/* In this order: the connection can go down with its ACL connection
	 * from the moment its state is set.
	 */
	bt_sco_chan_set_state(chan, BT_SCO_STATE_CONNECTING);
	bt_conn_set_state(sco_conn, BT_CONN_INITIATING);

	if (sco_setup_sync_conn(sco_conn, peer) < 0 && sco_conn->state != BT_CONN_DISCONNECTED) {
		sco_conn->err = BT_HCI_ERR_UNSPECIFIED;
		bt_conn_set_state(sco_conn, BT_CONN_DISCONNECTED);
		bt_sco_chan_set_state(chan, BT_SCO_STATE_DISCONNECTED);
	}

	/* Also when it went down with its ACL connection meanwhile, which
	 * clears chan->sco.
	 */
	if (sco_conn->state == BT_CONN_DISCONNECTED) {
		bt_sco_cleanup(bt_conn_take(&sco_conn));
	}

	return sco_conn;
}

int bt_sco_conn_cb_register(struct bt_sco_conn_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (sys_slist_find(&sco_conn_cbs, &cb->_node, NULL)) {
		return -EEXIST;
	}

	sys_slist_append(&sco_conn_cbs, &cb->_node);

	return 0;
}

int bt_sco_conn_cb_unregister(struct bt_sco_conn_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&sco_conn_cbs, &cb->_node)) {
		return -ENOENT;
	}

	return 0;
}

int bt_sco_hci_cb_register(struct bt_sco_hci_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (sys_slist_find(&sco_hci_cbs, &cb->_node, NULL)) {
		return -EEXIST;
	}

	sys_slist_append(&sco_hci_cbs, &cb->_node);

	return 0;
}

int bt_sco_hci_cb_unregister(struct bt_sco_hci_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&sco_hci_cbs, &cb->_node)) {
		return -ENOENT;
	}

	return 0;
}

#if defined(CONFIG_BT_VOICE_OVER_HCI)
void hci_sco(struct net_buf *buf)
{
	struct bt_hci_sco_hdr *hdr;
	uint16_t handle;
	uint8_t len;
	struct bt_conn *sco;
	uint8_t flags;

	LOG_DBG("buf %p", buf);

	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("Invalid HCI SCO packet size (%u)", buf->len);
		net_buf_unref(buf);
		return;
	}

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	len = hdr->len;
	handle = sys_le16_to_cpu(hdr->handle);
	flags = bt_sco_flag(handle);

	handle = bt_sco_handle(handle);

	sco(buf)->handle = handle;
	sco(buf)->index = BT_CONN_INDEX_INVALID;

	LOG_DBG("handle %u len %u flags %u", handle, len, flags);

	if (buf->len != len) {
		LOG_ERR("SCO data length mismatch (%u != %u)", buf->len, len);
		net_buf_unref(buf);
		return;
	}

	sco = bt_conn_lookup_handle(handle, BT_CONN_TYPE_SCO);
	if (sco == NULL) {
		LOG_ERR("Unable to find conn for handle %u", handle);
		net_buf_unref(buf);
		return;
	}

	sco(buf)->index = bt_conn_index(sco);

	bt_conn_recv(sco, buf, flags);
	bt_conn_unref(sco);
}

void bt_sco_recv(struct bt_conn *sco, struct net_buf *buf, uint8_t flags)
{
	struct bt_sco_stream *stream;

	LOG_DBG("handle %u len %u flags 0x%02x", sco->handle, buf->len, flags);

	if (sco->sco.chan == NULL) {
		LOG_DBG("Could not lookup chan from receiving SCO");
		goto done;
	}

	stream = sco->sco.chan->stream;
	if (stream == NULL) {
		LOG_DBG("Could not lookup stream from the receiving SCO");
		goto done;
	}

	if ((stream->ops == NULL) || (stream->ops->recv == NULL)) {
		LOG_DBG("Stream ops not registered");
		goto done;
	}

	stream->ops->recv(stream, flags, buf);
done:
	net_buf_unref(buf);
}

int bt_sco_stream_cb_register(struct bt_sco_stream *stream, const struct bt_sco_stream_ops *ops)
{
	if (stream == NULL || ops == NULL) {
		return -EINVAL;
	}

	bt_dev_lock();
	if (stream->sco != NULL) {
		bt_dev_unlock();
		return -EBUSY;
	}

	stream->ops = ops;
	bt_dev_unlock();

	return 0;
}

int bt_sco_stream_cb_unregister(struct bt_sco_stream *stream)
{
	if (stream == NULL) {
		return -EINVAL;
	}

	bt_dev_lock();
	if (stream->sco != NULL) {
		bt_dev_unlock();
		return -EBUSY;
	}

	stream->ops = NULL;
	bt_dev_unlock();

	return 0;
}

int bt_sco_stream_connect(struct bt_conn *sco, struct bt_sco_stream *stream)
{
	if (sco == NULL || stream == NULL) {
		return -EINVAL;
	}

	bt_dev_lock();
	if (sco->state != BT_CONN_CONNECTED) {
		bt_dev_unlock();
		LOG_ERR("SCO conn is not connected");
		return -ENOTCONN;
	}

	if ((sco->type != BT_CONN_TYPE_SCO) || (sco->sco.chan == NULL)) {
		bt_dev_unlock();
		LOG_ERR("Invalid SCO connection or channel");
		return -EINVAL;
	}

	if (sco->sco.chan->stream == stream) {
		bt_dev_unlock();
		LOG_ERR("Stream has been connected");
		return -EALREADY;
	}

	if (sco->sco.chan->stream != NULL) {
		bt_dev_unlock();
		LOG_ERR("Any other stream has been connected");
		return -EBUSY;
	}

	if (stream->sco == sco) {
		bt_dev_unlock();
		LOG_ERR("Stream is already connected");
		return -EALREADY;
	}

	if (stream->sco != NULL) {
		bt_dev_unlock();
		LOG_ERR("Stream is already connected to another SCO %p", stream->sco);
		return -EBUSY;
	}

	stream->sco = bt_conn_ref(sco);
	if (stream->sco == NULL) {
		bt_dev_unlock();
		LOG_ERR("SCO conn has been disconnected");
		return -ENOTCONN;
	}

	sco->sco.chan->stream = stream;
	bt_dev_unlock();

	return 0;
}

int bt_sco_stream_disconnect(struct bt_sco_stream *stream)
{
	if (stream == NULL) {
		return -EINVAL;
	}

	bt_dev_lock();
	if (stream->sco == NULL) {
		bt_dev_unlock();
		LOG_ERR("Stream is not connected");
		return -ENOTCONN;
	}

	if (stream->sco->state != BT_CONN_DISCONNECTED) {
		bt_dev_unlock();
		LOG_ERR("SCO conn is not disconnected");
		return -EISCONN;
	}

	if ((stream->sco->sco.chan != NULL) && (stream->sco->sco.chan->stream == stream)) {
		stream->sco->sco.chan->stream = NULL;
	}

	bt_conn_drop(&stream->sco);
	bt_dev_unlock();
	return 0;
}

static void bt_sco_stream_sent(struct bt_conn *sco, void *user_data, int err)
{
	struct bt_sco_stream *stream = user_data;

	LOG_DBG("SCO %p sent cb (%d)", sco, err);

	if (err != 0 || stream->sco == NULL || stream->ops == NULL) {
		return;
	}

	__ASSERT(stream->sco == sco, "SCO is mismatched %p != %p", stream->sco, sco);

	if (stream->ops->sent != NULL) {
		stream->ops->sent(stream);
	}
}

int bt_sco_stream_send(struct bt_sco_stream *stream, struct net_buf *buf)
{
	struct bt_conn *sco;

	if (stream == NULL || buf == NULL) {
		return -EINVAL;
	}

	LOG_DBG("SCO Stream %p send data len %u", stream, buf->len);

	if (buf->user_data_size < CONFIG_BT_CONN_TX_USER_DATA_SIZE) {
		LOG_ERR("not enough room in user_data %d < %d pool %u", buf->user_data_size,
			CONFIG_BT_CONN_TX_USER_DATA_SIZE, buf->pool_id);
		return -EINVAL;
	}

	if (net_buf_headroom(buf) < BT_SCO_CHAN_SEND_RESERVE) {
		LOG_ERR("Not enough headroom for SCO header");
		return -EINVAL;
	}

	if (bt_dev.br.sco_mtu == 0) {
		LOG_ERR("Voice over HCI is unsupported");
		return -ENOTSUP;
	}

	if (buf->len == 0) {
		LOG_ERR("Invalid data length");
		return -EINVAL;
	}

	if (buf->len > bt_dev.br.sco_mtu) {
		LOG_ERR("SCO data length exceeds MTU (%u > %u)", buf->len, bt_dev.br.sco_mtu);
		return -EMSGSIZE;
	}

	bt_dev_lock();
	sco = stream->sco;
	if (sco == NULL) {
		bt_dev_unlock();
		LOG_ERR("Stream is not connected");
		return -ENOTCONN;
	}

	sco = bt_conn_ref(sco);
	if (sco == NULL) {
		bt_dev_unlock();
		LOG_ERR("SCO conn has been disconnected");
		return -ENOTCONN;
	}

	if (sco->state != BT_CONN_CONNECTED) {
		bt_dev_unlock();
		bt_conn_unref(sco);
		LOG_ERR("SCO conn is not connected");
		return -ENOTCONN;
	}

	make_closure(buf->user_data, bt_sco_stream_sent, stream);
	k_fifo_put(&sco->sco.tx_queue, buf);
	bt_dev_unlock();

	bt_conn_data_ready(sco);
	bt_conn_unref(sco);
	return 0;
}

struct net_buf *sco_data_pull(struct bt_conn *conn, size_t amount, size_t *length)
{
	struct net_buf *pdu = k_fifo_peek_head(&conn->sco.tx_queue);
	__maybe_unused struct net_buf *buf;

	if (pdu == NULL) {
		LOG_DBG("No data needs to be sent");
		/* Service other connections */
		bt_tx_irq_raise();

		return NULL;
	}

	__ASSERT_NO_MSG(bt_conn_is_sco(conn));
	__ASSERT_NO_MSG(conn->state == BT_CONN_CONNECTED);

	if ((conn->sco.chan == NULL) || (conn->sco.chan->state != BT_SCO_STATE_CONNECTED)) {
		LOG_DBG("channel has been disconnected");

		/* Service other connections */
		bt_tx_irq_raise();

		return NULL;
	}

	if (bt_buf_has_view(pdu)) {
		/* This should not happen. conn.c should wait until the view is
		 * destroyed before requesting more data.
		 */
		LOG_DBG("already have view");
		return NULL;
	}

	/* SCO is not fragmented: bt_sco_stream_send() enforces the MTU used by conn_mtu(). */
	buf = k_fifo_get(&conn->sco.tx_queue, K_NO_WAIT);
	__ASSERT(buf == pdu, "buf mismatch %p != %p", buf, pdu);

	if (sco_has_data(conn)) {
		/* Add sco to the data ready queue */
		bt_conn_data_ready(conn);
	}

	*length = pdu->len;
	return pdu;
}

void sco_get_and_clear_cb(struct bt_conn *conn, struct net_buf *buf, bt_conn_tx_cb_t *cb, void **ud)
{
	__ASSERT_NO_MSG(bt_conn_is_sco(conn));

	*cb = closure_cb(buf->user_data);
	*ud = closure_data(buf->user_data);
	memset(buf->user_data, 0, buf->user_data_size);
}

bool sco_has_data(struct bt_conn *conn)
{
	__ASSERT_NO_MSG(bt_conn_is_sco(conn));

	return k_fifo_peek_head(&conn->sco.tx_queue) != NULL;
}
#endif /* CONFIG_BT_VOICE_OVER_HCI */
