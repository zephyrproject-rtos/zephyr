/* conn_br.c - Bluetooth Classic connection handling */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright (c) 2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/bluetooth/iso.h>
#include <zephyr/kernel.h>
#include <string.h>
#include <errno.h>
#include <stdbool.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/slist.h>
#include <zephyr/debug/stack.h>
#include <zephyr/sys/__assert.h>

#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/direction.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci_vs.h>
#include <zephyr/bluetooth/att.h>

#include <common/assert.h>
#include <common/bt_str.h>

#include <host/hci_core.h>
#include <host/conn_internal.h>
#include <host/l2cap_internal.h>
#include <host/keys.h>
#include <host/smp.h>
#include "ssp.h"
#include "sco_internal.h"

#define LOG_LEVEL CONFIG_BT_CONN_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_conn_br);

void bt_sco_cleanup(struct bt_conn *sco_conn)
{
	bt_sco_cleanup_acl(sco_conn);
	bt_conn_unref(sco_conn);
}

/* Held from the address lookup to the state change of a new object, by
 * bt_conn_create_br() and bt_conn_br_lookup_or_add_incoming(), so that only
 * one object is added for a peer. A mutex, as the lookup and the state change
 * can block: both log.
 */
static K_MUTEX_DEFINE(create_lock);

struct bt_conn *bt_conn_br_lookup_or_add_incoming(const bt_addr_t *peer, bool add, bool *added)
{
	struct bt_conn *conn;

	(void)k_mutex_lock(&create_lock, K_FOREVER);

	if (added != NULL) {
		*added = false;
	}

	conn = bt_conn_lookup_addr_br(peer);
	if (conn == NULL && add) {
		conn = bt_conn_add_br(peer);
		if (conn != NULL) {
			/* The role is peripheral by default. If CONFIG_BT_ACCEPT_CONN_AS_CENTRAL is
			 * enabled, the role will be updated by the role change event if the role
			 * switch is accepted by the peer device.
			 */
			conn->role = BT_CONN_ROLE_PERIPHERAL;
			atomic_set_bit(conn->flags, BT_CONN_BR_ACCEPT_PENDING);
			/* From here on the address lookup finds the connection */
			bt_conn_set_state(conn, BT_CONN_INITIATING);

			if (added != NULL) {
				*added = true;
			}
		}
	}

	(void)k_mutex_unlock(&create_lock);

	return conn;
}

bool bt_conn_br_setup_abandoned(const struct bt_conn *conn)
{
	return conn->state == BT_CONN_INITIATING &&
	       !atomic_test_bit(conn->flags, BT_CONN_BR_CREATE_PENDING) &&
	       !atomic_test_bit(conn->flags, BT_CONN_BR_ACCEPT_PENDING);
}

void bt_conn_br_setup_cmd_failed(struct bt_conn *conn, int flag, uint8_t err)
{
	atomic_clear_bit(conn->flags, flag);

	/* Only while it is being set up: a Connection Complete event can bring
	 * it up meanwhile
	 */
	if (!atomic_test_bit(conn->flags, BT_CONN_BR_CREATE_PENDING) &&
	    !atomic_test_bit(conn->flags, BT_CONN_BR_ACCEPT_PENDING)) {
		(void)bt_conn_set_disconnected_if(conn, BT_CONN_INITIATING, err);
	}
}

struct bt_conn *bt_conn_create_br(const bt_addr_t *peer,
				  const struct bt_br_conn_param *param)
{
	struct bt_hci_cp_connect *cp;
	struct bt_conn *conn;
	struct net_buf *buf;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return NULL;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return NULL;
	}

	/* Another call for the peer, or a connection request from it, either
	 * finds the object or is found by the lookup
	 */
	(void)k_mutex_lock(&create_lock, K_FOREVER);

	conn = bt_conn_lookup_addr_br(peer);
	if (conn) {
		(void)k_mutex_unlock(&create_lock);

		switch (conn->state) {
		case BT_CONN_INITIATING:
		case BT_CONN_CONNECTED:
			return conn;
		default:
			bt_conn_unref(conn);
			return NULL;
		}
	}

	conn = bt_conn_add_br(peer);
	if (!conn) {
		(void)k_mutex_unlock(&create_lock);
		return NULL;
	}

	conn->role = BT_CONN_ROLE_CENTRAL;
	atomic_set_bit(conn->flags, BT_CONN_BR_CREATE_PENDING);
	/* From here on the address lookup finds the connection */
	bt_conn_set_state(conn, BT_CONN_INITIATING);

	(void)k_mutex_unlock(&create_lock);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		/* Another call can have been handed the object meanwhile */
		bt_conn_br_setup_cmd_failed(conn, BT_CONN_BR_CREATE_PENDING,
					    BT_HCI_ERR_UNSPECIFIED);
		bt_conn_unref(conn);
		return NULL;
	}

	cp = net_buf_add(buf, sizeof(*cp));

	(void)memset(cp, 0, sizeof(*cp));

	memcpy(&cp->bdaddr, peer, sizeof(cp->bdaddr));
	cp->packet_type = sys_cpu_to_le16(0xcc18); /* DM1 DH1 DM3 DH5 DM5 DH5 */
	cp->pscan_rep_mode = 0x02; /* R2 */
	cp->allow_role_switch = param->allow_role_switch ? 0x01 : 0x00;
	cp->clock_offset = 0x0000; /* TODO used cached clock offset */

	if (bt_hci_cmd_send_sync(BT_HCI_OP_CONNECT, buf, NULL) < 0) {
		/* Another call can have been handed the object meanwhile */
		bt_conn_br_setup_cmd_failed(conn, BT_CONN_BR_CREATE_PENDING,
					    BT_HCI_ERR_UNSPECIFIED);
		bt_conn_unref(conn);
		return NULL;
	}

	return conn;
}

int bt_hci_connect_br_cancel(struct bt_conn *conn)
{
	struct bt_hci_cp_connect_cancel *cp;
	struct bt_hci_rp_connect_cancel *rp;
	struct net_buf *buf, *rsp;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	memcpy(&cp->bdaddr, &conn->br.dst, sizeof(cp->bdaddr));

	err = bt_hci_cmd_send_sync(BT_HCI_OP_CONNECT_CANCEL, net_buf_take_plain(&buf), &rsp);
	if (err) {
		return err;
	}

	rp = (void *)rsp->data;

	err = rp->status ? -EIO : 0;

	net_buf_unref(rsp);

	return err;
}

const bt_addr_t *bt_conn_get_dst_br(const struct bt_conn *conn)
{
	if (conn == NULL) {
		LOG_DBG("Invalid connect");
		return NULL;
	}

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return NULL;
	}

	return &conn->br.dst;
}

/* ACL buffer referenced by each view in acl_views, indexed by net_buf_id() */
static struct net_buf *acl_view_parent[CONFIG_BT_BR_ACL_RX_VIEW_COUNT];

static void acl_view_destroy(struct net_buf *view)
{
	struct net_buf *parent = acl_view_parent[net_buf_id(view)];

	net_buf_destroy(view);
	net_buf_unref(parent);
}

/* Views for all but the last L2CAP PDU of an HCI ACL packet that carries
 * several. A receiver may keep a PDU's buffer after bt_l2cap_recv() returns
 * (e.g. an RFCOMM recv() returning -EINPROGRESS), so it must not share the
 * cursor that moves on to the next PDU.
 */
NET_BUF_POOL_FIXED_DEFINE(acl_views, CONFIG_BT_BR_ACL_RX_VIEW_COUNT, 0, 0, acl_view_destroy);

void bt_br_acl_recv(struct bt_conn *conn, struct net_buf *buf, bool complete)
{
	uint16_t acl_total_len;
	struct bt_l2cap_hdr *hdr;
	struct net_buf_simple_state state;
	struct net_buf *view;

	while (true) {
		if (buf->len < sizeof(*hdr)) {
			LOG_WRN("Too short L2CAP PDU (%u < %zu)", buf->len, sizeof(*hdr));
			break;
		}

		hdr = (void *)buf->data;
		if (u16_add_overflow(sys_le16_to_cpu(hdr->len),
				     sizeof(*hdr), &acl_total_len)) {
			LOG_WRN("L2CAP PDU length overflow");
			break;
		}
		if (buf->len < acl_total_len) {
			LOG_WRN("Short packet (%u < %u)", buf->len, acl_total_len);
			break;
		}
		if (buf->len == acl_total_len) {
			/* The last PDU takes over the reference to buf */
			bt_l2cap_recv(conn, buf, complete);
			return;
		}

		LOG_DBG("Multiple L2CAP packet (%u > %u)", buf->len, acl_total_len);

		view = net_buf_alloc_with_data(&acl_views, buf->data, acl_total_len, K_NO_WAIT);
		if (view == NULL) {
			/* Dropping the PDU would lose data the peer has spent
			 * flow control credits on, so share the cursor instead:
			 * only a receiver keeping this PDU sees it move.
			 */
			LOG_ERR("No view for L2CAP PDU, increase CONFIG_BT_BR_ACL_RX_VIEW_COUNT");
			net_buf_simple_save(&buf->b, &state);
			buf->len = acl_total_len;
			bt_l2cap_recv(conn, net_buf_ref(buf), complete);
			net_buf_simple_restore(&buf->b, &state);
			net_buf_pull(buf, acl_total_len);
			continue;
		}

		acl_view_parent[net_buf_id(view)] = net_buf_ref(buf);

		net_buf_pull(buf, acl_total_len);
		bt_l2cap_recv(conn, view, complete);
	}

	net_buf_unref(buf);
}

int bt_conn_br_switch_role(const struct bt_conn *conn, uint8_t role)
{
	struct net_buf *buf;
	struct bt_hci_cp_switch_role *cp;

	if (conn == NULL) {
		LOG_DBG("conn is NULL");
		return -EINVAL;
	}

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	bt_addr_copy(&cp->bdaddr, &conn->br.dst);
	cp->role = role;

	return bt_hci_cmd_send_sync(BT_HCI_OP_SWITCH_ROLE, net_buf_take_plain(&buf), NULL);
}

static int bt_conn_br_read_link_policy_settings(const struct bt_conn *conn,
						uint16_t *link_policy_settings)
{
	int err;
	struct net_buf *buf;
	struct bt_hci_cp_read_link_policy_settings *cp;
	struct bt_hci_rp_read_link_policy_settings *rp;
	struct net_buf *rsp;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LINK_POLICY_SETTINGS, net_buf_take_plain(&buf),
				   &rsp);
	if (!err) {
		rp = (void *)rsp->data;
		*link_policy_settings = rp->link_policy_settings;
	}

	return err;
}

static int bt_conn_br_write_link_policy_settings(const struct bt_conn *conn,
						 uint16_t link_policy_settings)
{
	struct net_buf *buf;
	struct bt_hci_cp_write_link_policy_settings *cp;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->link_policy_settings = link_policy_settings;

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_LINK_POLICY_SETTINGS, net_buf_take_plain(&buf),
				    NULL);
}

int bt_conn_br_set_role_switch_enable(const struct bt_conn *conn, bool enable)
{
	int err;
	uint16_t link_policy_settings;
	bool is_enabled;

	if (conn == NULL) {
		LOG_DBG("conn is NULL");
		return -EINVAL;
	}

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	err = bt_conn_br_read_link_policy_settings(conn, &link_policy_settings);
	if (err) {
		return err;
	}

	is_enabled = (link_policy_settings & BT_HCI_LINK_POLICY_SETTINGS_ENABLE_ROLE_SWITCH);
	if (enable == is_enabled) {
		return 0;
	}

	link_policy_settings ^= BT_HCI_LINK_POLICY_SETTINGS_ENABLE_ROLE_SWITCH;
	return bt_conn_br_write_link_policy_settings(conn, link_policy_settings);
}

int bt_conn_br_get_supervision_timeout(struct bt_conn *conn, uint16_t *timeout)
{
	struct bt_hci_cp_read_link_supervision_timeout *cp;
	struct bt_hci_rp_read_link_supervision_timeout *rp;
	struct net_buf *buf, *rsp;
	int err;

	if (conn == NULL) {
		LOG_DBG("conn is NULL");
		return -EINVAL;
	}

	if (timeout == NULL) {
		LOG_DBG("timeout pointer is NULL");
		return -EINVAL;
	}

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	if (net_buf_tailroom(buf) < sizeof(*cp)) {
		net_buf_unref(buf);
		return -ENOMEM;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LINK_SUPERVISION_TIMEOUT,
				   net_buf_take_plain(&buf), &rsp);
	if (err != 0) {
		return err;
	}

	rp = (void *)rsp->data;
	*timeout = sys_le16_to_cpu(rp->timeout);
	net_buf_unref(rsp);

	return 0;
}

int bt_conn_br_set_supervision_timeout(struct bt_conn *conn, uint16_t timeout)
{
	struct bt_hci_cp_write_link_supervision_timeout *cp;
	struct net_buf *buf;

	if (conn == NULL) {
		LOG_DBG("conn is NULL");
		return -EINVAL;
	}

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	if (net_buf_tailroom(buf) < sizeof(*cp)) {
		net_buf_unref(buf);
		return -ENOMEM;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->timeout = sys_cpu_to_le16(timeout);

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_LINK_SUPERVISION_TIMEOUT,
				    net_buf_take_plain(&buf), NULL);
}

int bt_conn_br_set_auto_flush_timeout(struct bt_conn *conn, uint16_t timeout)
{
	struct bt_hci_cp_write_auto_flush_timeout *cp;
	struct net_buf *buf;

	if (conn == NULL || !bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		return -EINVAL;
	}

	if (timeout > BT_HCI_AUTO_FLUSH_TIMEOUT_MAX) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->timeout = sys_cpu_to_le16(timeout);

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_AUTO_FLUSH_TIMEOUT, buf, NULL);
}

int bt_conn_br_change_packet_type(const struct bt_conn *conn, uint16_t packet_type)
{
	struct bt_hci_cp_change_conn_packet_type *cp;
	struct net_buf *buf;

	if (conn == NULL) {
		LOG_DBG("conn is NULL");
		return -EINVAL;
	}

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if ((packet_type & BT_HCI_ACL_PKT_TYPE_BR_MASK) == 0) {
		LOG_DBG("No BR packet type set in 0x%04x", packet_type);
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->packet_type = sys_cpu_to_le16(packet_type);

	return bt_hci_cmd_send_sync(BT_HCI_OP_CHANGE_CONN_PACKET_TYPE, net_buf_take_plain(&buf),
				    NULL);
}
