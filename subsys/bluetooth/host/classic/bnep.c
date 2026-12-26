/* bnep.c - Bluetooth Network Encapsulation Protocol */

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/l2cap.h>

#include "host/conn_internal.h"
#include "host/hci_core.h"
#include "l2cap_br_internal.h"
#include "bnep_internal.h"

#define LOG_LEVEL CONFIG_BT_BNEP_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_bnep);

#define BNEP_HDR_SIZE 1
/* For what the peer sends; local failures are logged with LOG_ERR. */
#define BNEP_DROP(_fmt, ...) LOG_WRN("Dropping BNEP packet: " _fmt, ##__VA_ARGS__)

#define BNEP_SETUP_TIMEOUT K_SECONDS(10)

BUILD_ASSERT(CONFIG_BT_BNEP_MTU >= BNEP_MIN_MTU, "BNEP requires an L2CAP MTU of at least 1691");

/* L2CAP clamps the channel receive MTU to BT_L2CAP_RX_MTU. */
BUILD_ASSERT(BT_L2CAP_RX_MTU >= CONFIG_BT_BNEP_MTU,
	     "BT_BUF_ACL_RX_SIZE must be at least CONFIG_BT_BNEP_MTU + 4");

NET_BUF_POOL_DEFINE(bnep_tx_pool, CONFIG_BT_BUF_ACL_TX_COUNT,
		    BT_L2CAP_BUF_SIZE(CONFIG_BT_BNEP_MTU),
		    CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

NET_BUF_POOL_DEFINE(bnep_rx_pool, BT_BUF_ACL_RX_COUNT,
		    BT_L2CAP_BUF_SIZE(CONFIG_BT_BNEP_MTU),
		    CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static const struct bt_bnep_cb *bnep_cb;
static bt_bnep_accept_fn bnep_accept_fn;

static struct bt_bnep *bnep_from_chan(struct bt_l2cap_chan *chan)
{
	return CONTAINER_OF(chan, struct bt_bnep, chan.chan);
}

static struct net_buf *bnep_alloc_buf(struct bt_l2cap_chan *chan)
{
	ARG_UNUSED(chan);

	return net_buf_alloc(&bnep_rx_pool, K_NO_WAIT);
}

/*
 * L2CAP removes a channel from its connection under the host lock before it
 * drains the channel TX queue and tears it down. Whoever holds the host lock
 * and sees the channel attached can therefore queue on it, and the buffer is
 * either sent or freed by that teardown, never left on a later session.
 */
static bool bnep_chan_attached(struct bt_bnep *bnep)
{
	struct bt_conn *conn = bnep->chan.chan.conn;

	BT_DEV_LOCK_ASSERT();

	return (conn != NULL) &&
	       (bt_l2cap_br_lookup_rx_cid(conn, bnep->chan.rx.cid) == &bnep->chan.chan);
}

static int bnep_queue(struct bt_bnep *bnep, struct net_buf *buf)
{
	int err;

	bt_dev_lock();

	if (!bnep_chan_attached(bnep)) {
		err = -ENOTCONN;
	} else {
		err = bt_l2cap_br_chan_send(&bnep->chan.chan, buf);
	}

	bt_dev_unlock();

	return err;
}

static int bnep_send_control(struct bt_bnep *bnep, uint8_t control_type,
			     const void *data, size_t len)
{
	struct net_buf *buf;
	int err;

	buf = net_buf_alloc(&bnep_tx_pool, K_NO_WAIT);
	if (buf == NULL) {
		return -ENOMEM;
	}

	net_buf_reserve(buf, BT_L2CAP_CHAN_SEND_RESERVE);
	if (net_buf_tailroom(buf) < (BNEP_HDR_SIZE + 1 + len)) {
		net_buf_unref(buf);
		return -EMSGSIZE;
	}

	net_buf_add_u8(buf, BNEP_TYPE_CONTROL);
	net_buf_add_u8(buf, control_type);
	if (len > 0) {
		net_buf_add_mem(buf, data, len);
	}

	err = bnep_queue(bnep, buf);
	if (err != 0) {
		net_buf_unref(buf);
	}

	return err;
}

static int bnep_send_u16_rsp(struct bt_bnep *bnep, uint8_t control_type, uint16_t result)
{
	uint8_t rsp[sizeof(uint16_t)];

	sys_put_be16(result, rsp);

	return bnep_send_control(bnep, control_type, rsp, sizeof(rsp));
}

static int bnep_send_setup_rsp(struct bt_bnep *bnep, uint16_t result)
{
	int err;

	err = bnep_send_u16_rsp(bnep, BNEP_CONTROL_SETUP_CONN_RSP, result);
	if (err != 0) {
		LOG_ERR("Failed to send BNEP setup response (%d)", err);
	}

	return err;
}

static int bnep_send_setup_req(struct bt_bnep *bnep)
{
	uint8_t data[1 + (2U * sizeof(uint16_t))];

	data[0] = sizeof(uint16_t);
	sys_put_be16(bnep->remote_service, &data[1]);
	sys_put_be16(bnep->local_service, &data[1 + sizeof(uint16_t)]);

	return bnep_send_control(bnep, BNEP_CONTROL_SETUP_CONN_REQ, data, sizeof(data));
}

/* Disconnect, unless the channel already left CONNECTING. */
static void bnep_abort_setup(struct bt_bnep *bnep)
{
	if (atomic_cas(&bnep->state, BT_BNEP_STATE_CONNECTING, BT_BNEP_STATE_DISCONNECTING)) {
		(void)bt_bnep_disconnect(bnep);
	}
}

/*
 * Setup ends either here or in bnep_setup_timeout(). The state change decides
 * which one, so a response arriving with the timeout cannot do both.
 */
static bool bnep_setup_complete(struct bt_bnep *bnep)
{
	if (!atomic_cas(&bnep->state, BT_BNEP_STATE_CONNECTING, BT_BNEP_STATE_CONNECTED)) {
		return false;
	}

	(void)k_work_cancel_delayable(&bnep->setup_work);

	return true;
}

static void bnep_connected_notify(struct bt_bnep *bnep)
{
	if (bnep->cb && bnep->cb->connected) {
		bnep->cb->connected(bnep);
	}
}

int bnep_local_addr(bt_addr_t *addr)
{
	if (addr == NULL) {
		return -EINVAL;
	}

	if (bt_addr_eq(&bt_dev.br.bdaddr, BT_ADDR_ANY) ||
	    bt_addr_eq(&bt_dev.br.bdaddr, BT_ADDR_NONE)) {
		return -ENODEV;
	}

	bt_addr_copy(addr, &bt_dev.br.bdaddr);

	return 0;
}

/*
 * PAN service UUIDs are sent big-endian and may use the 16-bit, 32-bit or
 * 128-bit form of the Bluetooth base UUID. Reduce them to the 16-bit value.
 */
static int bnep_pull_service_uuid(struct net_buf_simple *buf, uint8_t uuid_size,
				  uint16_t *service)
{
	static const uint8_t base_uuid_tail[] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
						 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb};
	const uint8_t *uuid;

	if (buf->len < uuid_size) {
		return -EMSGSIZE;
	}

	uuid = net_buf_simple_pull_mem(buf, uuid_size);

	switch (uuid_size) {
	case 2U:
		*service = sys_get_be16(uuid);
		return 0;
	case 4U:
		if (sys_get_be16(uuid) != 0U) {
			return -EINVAL;
		}
		*service = sys_get_be16(&uuid[2]);
		return 0;
	case 16U:
		if ((sys_get_be16(uuid) != 0U) ||
		    (memcmp(&uuid[4], base_uuid_tail, sizeof(base_uuid_tail)) != 0)) {
			return -EINVAL;
		}
		*service = sys_get_be16(&uuid[2]);
		return 0;
	default:
		return -EINVAL;
	}
}

static bool bnep_service_is_pan(uint16_t service)
{
	return (service == BNEP_SVC_PANU) || (service == BNEP_SVC_NAP) ||
	       (service == BNEP_SVC_GN);
}

/* PAN 1.0 section 2.4 Table 1: every valid connection has a PANU on one side. */
static bool bnep_roles_valid(uint16_t local_service, uint16_t remote_service)
{
	return (local_service == BNEP_SVC_PANU) || (remote_service == BNEP_SVC_PANU);
}

/*
 * Returns 0 if the request was accepted, -ECONNREFUSED if it was answered with
 * a failure, and -EMSGSIZE if its length could not be determined.
 */
static int bnep_handle_setup_req(struct bt_bnep *bnep, struct net_buf_simple *buf)
{
	enum bt_bnep_state state;
	uint16_t dst_service;
	uint16_t src_service;
	uint8_t uuid_size;
	int err;

	if (buf->len < 1) {
		BNEP_DROP("setup request has no UUID size");
		bnep_send_setup_rsp(bnep, BNEP_SETUP_INVALID_UUID_SIZE);
		return -EMSGSIZE;
	}

	uuid_size = net_buf_simple_pull_u8(buf);
	if ((uuid_size != 2U) && (uuid_size != 4U) && (uuid_size != 16U)) {
		BNEP_DROP("invalid setup UUID size %u", uuid_size);
		bnep_send_setup_rsp(bnep, BNEP_SETUP_INVALID_UUID_SIZE);
		return -EMSGSIZE;
	}

	if (buf->len < (2U * uuid_size)) {
		BNEP_DROP("setup request too short for UUID size %u", uuid_size);
		bnep_send_setup_rsp(bnep, BNEP_SETUP_INVALID_UUID_SIZE);
		return -EMSGSIZE;
	}

	err = bnep_pull_service_uuid(buf, uuid_size, &dst_service);
	if (err != 0) {
		/* Still pull the source UUID so that what follows can be parsed. */
		(void)net_buf_simple_pull_mem(buf, uuid_size);
		BNEP_DROP("bad destination service UUID (%d)", err);
		bnep_send_setup_rsp(bnep, BNEP_SETUP_INVALID_DST_UUID);
		return -ECONNREFUSED;
	}

	err = bnep_pull_service_uuid(buf, uuid_size, &src_service);
	if (err != 0) {
		BNEP_DROP("bad source service UUID (%d)", err);
		bnep_send_setup_rsp(bnep, BNEP_SETUP_INVALID_SRC_UUID);
		return -ECONNREFUSED;
	}

	LOG_DBG("setup req dst 0x%04x src 0x%04x", dst_service, src_service);

	if (bnep->initiator) {
		BNEP_DROP("setup request received by the initiator");
		bnep_send_setup_rsp(bnep, BNEP_SETUP_NOT_ALLOWED);
		return -ECONNREFUSED;
	}

	if (dst_service != bnep->local_service) {
		BNEP_DROP("destination service 0x%04x does not match local 0x%04x", dst_service,
			  bnep->local_service);
		bnep_send_setup_rsp(bnep, BNEP_SETUP_INVALID_DST_UUID);
		return -ECONNREFUSED;
	}

	if (!bnep_service_is_pan(src_service) ||
	    !bnep_roles_valid(bnep->local_service, src_service)) {
		BNEP_DROP("source service 0x%04x cannot connect to 0x%04x", src_service,
			  bnep->local_service);
		bnep_send_setup_rsp(bnep, BNEP_SETUP_INVALID_SRC_UUID);
		return -ECONNREFUSED;
	}

	state = bnep_get_state(bnep);
	if (state == BT_BNEP_STATE_CONNECTED) {
		/* A repeated request may not change the established session. */
		if (src_service != bnep->remote_service) {
			BNEP_DROP("setup request changes remote service 0x%04x -> 0x%04x",
				  bnep->remote_service, src_service);
			bnep_send_setup_rsp(bnep, BNEP_SETUP_NOT_ALLOWED);
			return -ECONNREFUSED;
		}

		bnep_send_setup_rsp(bnep, BNEP_SETUP_SUCCESS);
		return 0;
	}

	if (state != BT_BNEP_STATE_CONNECTING) {
		LOG_DBG("ignoring setup request in state %d", state);
		return -ECONNREFUSED;
	}

	bnep->remote_service = src_service;

	err = bnep_send_setup_rsp(bnep, BNEP_SETUP_SUCCESS);
	if (err != 0) {
		bnep_abort_setup(bnep);
		return -ECONNREFUSED;
	}

	if (!bnep_setup_complete(bnep)) {
		/* The setup timeout won and is disconnecting. */
		return -ECONNREFUSED;
	}

	bnep_connected_notify(bnep);

	return 0;
}

static int bnep_handle_setup_rsp(struct bt_bnep *bnep, struct net_buf_simple *buf)
{
	uint16_t result;

	if (buf->len < sizeof(uint16_t)) {
		BNEP_DROP("short setup response (%u < 2)", buf->len);
		return -EMSGSIZE;
	}

	result = net_buf_simple_pull_be16(buf);

	if (!bnep->initiator || (bnep_get_state(bnep) != BT_BNEP_STATE_CONNECTING)) {
		LOG_DBG("ignoring unexpected setup response");
		return 0;
	}

	if (result != BNEP_SETUP_SUCCESS) {
		LOG_WRN("Peer rejected BNEP setup: 0x%04x", result);
		bnep_abort_setup(bnep);
		return 0;
	}

	if (bnep_setup_complete(bnep)) {
		bnep_connected_notify(bnep);
	}

	return 0;
}

static int bnep_handle_filter_set(struct bt_bnep *bnep, struct net_buf_simple *buf,
				  uint8_t rsp_type)
{
	uint16_t list_len;

	if (buf->len < sizeof(uint16_t)) {
		BNEP_DROP("short filter request");
		return -EMSGSIZE;
	}

	list_len = net_buf_simple_pull_be16(buf);
	if (buf->len < list_len) {
		BNEP_DROP("filter list truncated (%u < %u)", buf->len, list_len);
		return -EMSGSIZE;
	}

	(void)net_buf_simple_pull(buf, list_len);

	if (bnep_get_state(bnep) != BT_BNEP_STATE_CONNECTED) {
		BNEP_DROP("filter request before setup");
		return 0;
	}

	/* Filtering is optional; answering the request is not. */
	(void)bnep_send_u16_rsp(bnep, rsp_type, BNEP_FILTER_UNSUPPORTED_REQ);

	return 0;
}

/*
 * Handle one control message and pull exactly its bytes, so that what follows
 * it can be parsed. Returns -EMSGSIZE or -ENOTSUP if its end is unknown, and
 * -ECONNREFUSED if it was a setup request that was not accepted.
 */
static int bnep_handle_control(struct bt_bnep *bnep, struct net_buf_simple *buf, bool in_ext)
{
	uint8_t control_type;

	if (buf->len < 1) {
		BNEP_DROP("empty control message");
		return -EMSGSIZE;
	}

	control_type = net_buf_simple_pull_u8(buf);

	switch (control_type) {
	case BNEP_CONTROL_NOT_UNDERSTOOD:
		if (buf->len < 1U) {
			BNEP_DROP("short not understood message");
			return -EMSGSIZE;
		}
		LOG_WRN("Peer did not understand control type 0x%02x",
			net_buf_simple_pull_u8(buf));
		return 0;
	case BNEP_CONTROL_SETUP_CONN_REQ:
		if (in_ext) {
			/* BNEP 1.0 section 2.6.3.1: prohibited in extension headers. */
			BNEP_DROP("setup request prohibited in extension header");
			return -ECONNREFUSED;
		}
		return bnep_handle_setup_req(bnep, buf);
	case BNEP_CONTROL_SETUP_CONN_RSP:
		if (in_ext) {
			BNEP_DROP("setup response prohibited in extension header");
			return -ECONNREFUSED;
		}
		return bnep_handle_setup_rsp(bnep, buf);
	case BNEP_CONTROL_FILTER_NET_TYPE_SET:
		return bnep_handle_filter_set(bnep, buf, BNEP_CONTROL_FILTER_NET_TYPE_RSP);
	case BNEP_CONTROL_FILTER_MULTI_ADDR_SET:
		return bnep_handle_filter_set(bnep, buf, BNEP_CONTROL_FILTER_MULTI_ADDR_RSP);
	case BNEP_CONTROL_FILTER_NET_TYPE_RSP:
	case BNEP_CONTROL_FILTER_MULTI_ADDR_RSP:
		/* No filters are ever set, so there is nothing to match these to. */
		if (buf->len < sizeof(uint16_t)) {
			BNEP_DROP("short filter response");
			return -EMSGSIZE;
		}
		LOG_DBG("unsolicited filter response 0x%04x", net_buf_simple_pull_be16(buf));
		return 0;
	default:
		LOG_WRN("Unknown BNEP control type 0x%02x", control_type);
		(void)bnep_send_control(bnep, BNEP_CONTROL_NOT_UNDERSTOOD, &control_type,
					sizeof(control_type));
		return -ENOTSUP;
	}
}

/*
 * BNEP 1.0 section 3.3: walk the extension header chain, answering each
 * extension control message in order. Unknown extension types are skipped.
 */
static int bnep_handle_extensions(struct bt_bnep *bnep, struct net_buf_simple *buf)
{
	uint8_t ext_type;

	do {
		struct net_buf_simple ext;
		uint8_t ext_len;
		void *ext_data;

		if (buf->len < 2U) {
			return -EMSGSIZE;
		}

		ext_type = net_buf_simple_pull_u8(buf);
		ext_len = net_buf_simple_pull_u8(buf);
		if (buf->len < ext_len) {
			return -EMSGSIZE;
		}

		ext_data = net_buf_simple_pull_mem(buf, ext_len);

		if ((ext_type & ~BNEP_EXT_HEADER) != BNEP_EXTENSION_CONTROL) {
			LOG_DBG("skipping extension type 0x%02x", ext_type & ~BNEP_EXT_HEADER);
			continue;
		}

		/* The extension length bounds the control message. */
		net_buf_simple_init_with_data(&ext, ext_data, ext_len);
		(void)bnep_handle_control(bnep, &ext, true);
	} while ((ext_type & BNEP_EXT_HEADER) != 0U);

	return 0;
}

static int bnep_endpoint_macs(struct bt_bnep *bnep, uint8_t local[BNEP_ETH_ADDR_LEN],
			      uint8_t remote[BNEP_ETH_ADDR_LEN])
{
	const bt_addr_t *dst;
	bt_addr_t local_addr;
	int err;

	if ((bnep == NULL) || (bnep->conn == NULL)) {
		return -ENOTCONN;
	}

	dst = bt_conn_get_dst_br(bnep->conn);
	if (dst == NULL) {
		return -ENOTCONN;
	}

	err = bnep_local_addr(&local_addr);
	if (err != 0) {
		return err;
	}

	bnep_addr_to_mac(dst, remote);
	bnep_addr_to_mac(&local_addr, local);

	return 0;
}

static void bnep_deliver_ethernet(struct bt_bnep *bnep, struct net_buf *frame)
{
	if (bnep->cb && bnep->cb->recv) {
		bnep->cb->recv(bnep, frame);
	}
}

static void bnep_handle_ethernet(struct bt_bnep *bnep, uint8_t type_byte, struct net_buf *buf)
{
	uint8_t type = type_byte & ~BNEP_EXT_HEADER;
	bool has_ext = (type_byte & BNEP_EXT_HEADER) != 0U;
	uint8_t local[BNEP_ETH_ADDR_LEN];
	uint8_t remote[BNEP_ETH_ADDR_LEN];
	uint8_t dst[BNEP_ETH_ADDR_LEN];
	uint8_t src[BNEP_ETH_ADDR_LEN];
	uint16_t proto;
	struct net_buf *frame;
	int err;

	if (bnep_get_state(bnep) != BT_BNEP_STATE_CONNECTED) {
		/*
		 * BNEP 1.0 section 2.6.3.1: drop Ethernet payloads before setup,
		 * but still process extension headers in restricted mode.
		 */
		if (has_ext) {
			size_t hdr_len;

			switch (type) {
			case BNEP_TYPE_GENERAL_ETHERNET:
				hdr_len = BNEP_ETH_HDR_LEN;
				break;
			case BNEP_TYPE_COMPRESSED_ETH:
				hdr_len = sizeof(uint16_t);
				break;
			case BNEP_TYPE_COMPRESSED_SRC:
			case BNEP_TYPE_COMPRESSED_DST:
				hdr_len = BNEP_ETH_ADDR_LEN + sizeof(uint16_t);
				break;
			default:
				hdr_len = SIZE_MAX;
				break;
			}

			if (buf->len >= hdr_len) {
				(void)net_buf_pull(buf, hdr_len);
				(void)bnep_handle_extensions(bnep, &buf->b);
			}
		}
		BNEP_DROP("Ethernet frame before setup");
		return;
	}

	if (type == BNEP_TYPE_GENERAL_ETHERNET && !has_ext) {
		if (buf->len < BNEP_ETH_HDR_LEN) {
			BNEP_DROP("short general Ethernet frame (%u < %u)", buf->len,
				  BNEP_ETH_HDR_LEN);
			return;
		}

		bnep_deliver_ethernet(bnep, buf);
		return;
	}

	err = bnep_endpoint_macs(bnep, local, remote);
	if (err != 0) {
		LOG_ERR("Cannot resolve BNEP endpoint MACs (%d)", err);
		return;
	}

	switch (type) {
	case BNEP_TYPE_GENERAL_ETHERNET:
		if (buf->len < BNEP_ETH_HDR_LEN) {
			BNEP_DROP("short general Ethernet frame (%u < %u)", buf->len,
				  BNEP_ETH_HDR_LEN);
			return;
		}
		memcpy(dst, net_buf_pull_mem(buf, BNEP_ETH_ADDR_LEN), BNEP_ETH_ADDR_LEN);
		memcpy(src, net_buf_pull_mem(buf, BNEP_ETH_ADDR_LEN), BNEP_ETH_ADDR_LEN);
		proto = net_buf_pull_be16(buf);
		break;
	case BNEP_TYPE_COMPRESSED_ETH:
		if (buf->len < sizeof(uint16_t)) {
			BNEP_DROP("short compressed Ethernet frame (%u < %zu)", buf->len,
				  sizeof(uint16_t));
			return;
		}
		memcpy(dst, local, BNEP_ETH_ADDR_LEN);
		memcpy(src, remote, BNEP_ETH_ADDR_LEN);
		proto = net_buf_pull_be16(buf);
		break;
	case BNEP_TYPE_COMPRESSED_SRC:
		if (buf->len < (BNEP_ETH_ADDR_LEN + sizeof(uint16_t))) {
			BNEP_DROP("short source-compressed frame (%u < %zu)", buf->len,
				  BNEP_ETH_ADDR_LEN + sizeof(uint16_t));
			return;
		}
		memcpy(dst, local, BNEP_ETH_ADDR_LEN);
		memcpy(src, net_buf_pull_mem(buf, BNEP_ETH_ADDR_LEN), BNEP_ETH_ADDR_LEN);
		proto = net_buf_pull_be16(buf);
		break;
	case BNEP_TYPE_COMPRESSED_DST:
		if (buf->len < (BNEP_ETH_ADDR_LEN + sizeof(uint16_t))) {
			BNEP_DROP("short destination-compressed frame (%u < %zu)", buf->len,
				  BNEP_ETH_ADDR_LEN + sizeof(uint16_t));
			return;
		}
		memcpy(dst, net_buf_pull_mem(buf, BNEP_ETH_ADDR_LEN), BNEP_ETH_ADDR_LEN);
		memcpy(src, remote, BNEP_ETH_ADDR_LEN);
		proto = net_buf_pull_be16(buf);
		break;
	default:
		BNEP_DROP("unsupported Ethernet type 0x%02x", type);
		return;
	}

	if (has_ext) {
		err = bnep_handle_extensions(bnep, &buf->b);
		if (err != 0) {
			BNEP_DROP("invalid extension headers (%d)", err);
			return;
		}
	}

	frame = net_buf_alloc(&bnep_rx_pool, K_NO_WAIT);
	if (frame == NULL) {
		LOG_ERR("No buffer for decompressed BNEP frame");
		return;
	}

	if (net_buf_tailroom(frame) < (BNEP_ETH_HDR_LEN + buf->len)) {
		BNEP_DROP("decompressed frame too large (%zu > %zu)",
			  (size_t)(BNEP_ETH_HDR_LEN + buf->len), net_buf_tailroom(frame));
		net_buf_unref(frame);
		return;
	}

	(void)net_buf_add_mem(frame, dst, BNEP_ETH_ADDR_LEN);
	(void)net_buf_add_mem(frame, src, BNEP_ETH_ADDR_LEN);
	(void)net_buf_add_be16(frame, proto);
	(void)net_buf_add_mem(frame, buf->data, buf->len);

	bnep_deliver_ethernet(bnep, frame);
	net_buf_unref(frame);
}

static int bnep_l2cap_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	struct bt_bnep *bnep = bnep_from_chan(chan);
	uint8_t type_byte;
	uint8_t type;
	int err;

	if (buf->len < 1) {
		BNEP_DROP("empty L2CAP payload");
		return 0;
	}

	type_byte = net_buf_pull_u8(buf);
	type = type_byte & ~BNEP_EXT_HEADER;

	switch (type) {
	case BNEP_TYPE_GENERAL_ETHERNET:
	case BNEP_TYPE_COMPRESSED_ETH:
	case BNEP_TYPE_COMPRESSED_SRC:
	case BNEP_TYPE_COMPRESSED_DST:
		bnep_handle_ethernet(bnep, type_byte, buf);
		break;
	case BNEP_TYPE_CONTROL:
		err = bnep_handle_control(bnep, &buf->b, false);
		/*
		 * BNEP 1.0 section 2.6.3.1: still walk extension headers after
		 * a rejected setup request (restricted mode before setup,
		 * normal mode on an established connection).
		 */
		if (((err == 0) || (err == -ECONNREFUSED)) &&
		    ((type_byte & BNEP_EXT_HEADER) != 0U)) {
			err = bnep_handle_extensions(bnep, &buf->b);
			if (err != 0) {
				BNEP_DROP("invalid extension headers (%d)", err);
			}
		}
		break;
	default:
		BNEP_DROP("unsupported packet type 0x%02x", type);
		break;
	}

	/* L2CAP owns and unrefs buf after recv returns (unless -EINPROGRESS). */
	return 0;
}

static void bnep_setup_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct bt_bnep *bnep = CONTAINER_OF(dwork, struct bt_bnep, setup_work);

	if (bnep_get_state(bnep) == BT_BNEP_STATE_CONNECTING) {
		LOG_WRN("BNEP setup timed out");
		bnep_abort_setup(bnep);
	}
}

static void bnep_l2cap_connected(struct bt_l2cap_chan *chan)
{
	struct bt_bnep *bnep = bnep_from_chan(chan);
	int err;

	LOG_DBG("bnep connected initiator %d tx mtu %u", bnep->initiator, bnep->chan.tx.mtu);

	atomic_set(&bnep->state, BT_BNEP_STATE_CONNECTING);

	if (bnep->chan.tx.mtu < BNEP_MIN_MTU) {
		LOG_WRN("Peer L2CAP MTU %u is below the BNEP minimum %u", bnep->chan.tx.mtu,
			BNEP_MIN_MTU);
		bnep_abort_setup(bnep);
		return;
	}

	/* Both roles: the acceptor waits for the setup request just as long. */
	(void)k_work_schedule(&bnep->setup_work, BNEP_SETUP_TIMEOUT);

	if (bnep->initiator) {
		err = bnep_send_setup_req(bnep);
		if (err != 0) {
			LOG_ERR("Failed to send BNEP setup request (%d)", err);
			bnep_abort_setup(bnep);
		}
	}
}

static void bnep_l2cap_disconnected(struct bt_l2cap_chan *chan)
{
	struct bt_bnep *bnep = bnep_from_chan(chan);

	LOG_DBG("bnep disconnected");

	(void)k_work_cancel_delayable(&bnep->setup_work);
	atomic_set(&bnep->state, BT_BNEP_STATE_DISCONNECTED);

	if (bnep->cb && bnep->cb->disconnected) {
		bnep->cb->disconnected(bnep);
	}
}

static void bnep_l2cap_released(struct bt_l2cap_chan *chan)
{
	struct bt_bnep *bnep = bnep_from_chan(chan);

	(void)k_work_cancel_delayable(&bnep->setup_work);
	atomic_set(&bnep->state, BT_BNEP_STATE_DISCONNECTED);
	bnep->conn = NULL;
	bnep->initiator = false;
	bnep->remote_service = BNEP_SVC_NONE;
}

static const struct bt_l2cap_chan_ops bnep_l2cap_ops = {
	.alloc_buf = bnep_alloc_buf,
	.recv = bnep_l2cap_recv,
	.connected = bnep_l2cap_connected,
	.disconnected = bnep_l2cap_disconnected,
	.released = bnep_l2cap_released,
};

int bt_bnep_init(void)
{
	static bool initialized;
	static struct bt_l2cap_server bnep_l2cap = {
		.psm = BT_L2CAP_PSM_BNEP,
		.sec_level = BT_SECURITY_L2,
		.accept = bt_bnep_l2cap_accept,
	};
	int err;

	if (initialized) {
		return 0;
	}

	err = bt_l2cap_br_server_register(&bnep_l2cap);
	if ((err < 0) && (err != -EEXIST)) {
		LOG_ERR("BNEP L2CAP registration failed %d", err);
		return err;
	}

	initialized = true;

	return 0;
}

void bt_bnep_register_cb(const struct bt_bnep_cb *cb)
{
	bnep_cb = cb;
}

void bt_bnep_register_accept(bt_bnep_accept_fn accept)
{
	bnep_accept_fn = accept;
}

int bt_bnep_l2cap_accept(struct bt_conn *conn, struct bt_l2cap_server *server,
			 struct bt_l2cap_chan **chan)
{
	bt_bnep_accept_fn accept = bnep_accept_fn;
	struct bt_bnep *bnep;
	int err;

	ARG_UNUSED(server);

	if (accept == NULL) {
		return -EINVAL;
	}

	err = accept(conn, &bnep);
	if (err != 0) {
		return err;
	}

	*chan = &bnep->chan.chan;
	return 0;
}

static int bnep_chan_init(struct bt_bnep *bnep, struct bt_conn *conn, uint16_t local_service)
{
	if (!bnep->setup_work_ready) {
		k_work_init_delayable(&bnep->setup_work, bnep_setup_timeout);
		bnep->setup_work_ready = true;
	} else if ((k_work_delayable_busy_get(&bnep->setup_work) != 0) ||
		   (k_work_delayable_busy_get(&bnep->chan.rtx_work) != 0) ||
		   (k_work_delayable_busy_get(&bnep->chan.retry_work) != 0)) {
		/* The previous session's work handlers have not finished yet. */
		return -EBUSY;
	}

	memset(&bnep->chan, 0, sizeof(bnep->chan));
	bnep->conn = conn;
	bnep->chan.chan.conn = conn;
	bnep->chan.chan.ops = &bnep_l2cap_ops;
	/* The receive MTU is independent of the 1500-octet Ethernet payload. */
	bnep->chan.rx.mtu = CONFIG_BT_BNEP_MTU;
	bnep->chan.required_sec_level = BT_SECURITY_L2;
	bnep->cb = bnep_cb;
	bnep->local_service = local_service;
	bnep->remote_service = BNEP_SVC_NONE;
	bnep->initiator = false;
	atomic_set(&bnep->state, BT_BNEP_STATE_DISCONNECTED);

	return 0;
}

int bt_bnep_connect(struct bt_conn *conn, struct bt_bnep *bnep, uint16_t local_service,
		    uint16_t remote_service)
{
	int err;

	if (conn == NULL || bnep == NULL || bnep_cb == NULL) {
		return -EINVAL;
	}

	if (bnep->conn != NULL) {
		return -EALREADY;
	}

	if (!bnep_roles_valid(local_service, remote_service)) {
		return -EINVAL;
	}

	err = bnep_chan_init(bnep, conn, local_service);
	if (err != 0) {
		return err;
	}

	bnep->remote_service = remote_service;
	bnep->initiator = true;

	err = bt_l2cap_br_chan_connect(conn, &bnep->chan.chan, BT_L2CAP_PSM_BNEP);
	if (err != 0) {
		bnep->chan.chan.conn = NULL;
		bnep->conn = NULL;
		bnep->initiator = false;
		return err;
	}

	return 0;
}

int bt_bnep_accept(struct bt_conn *conn, struct bt_bnep *bnep, uint16_t local_service)
{
	if (conn == NULL || bnep == NULL || bnep_cb == NULL) {
		return -EINVAL;
	}

	if (bnep->conn != NULL) {
		return -EALREADY;
	}

	return bnep_chan_init(bnep, conn, local_service);
}

int bt_bnep_disconnect(struct bt_bnep *bnep)
{
	int err;

	if (bnep == NULL) {
		return -EINVAL;
	}

	/* Stop TX admission now rather than when L2CAP reports the disconnect. */
	if (!atomic_cas(&bnep->state, BT_BNEP_STATE_CONNECTED, BT_BNEP_STATE_DISCONNECTING)) {
		(void)atomic_cas(&bnep->state, BT_BNEP_STATE_CONNECTING,
				 BT_BNEP_STATE_DISCONNECTING);
	}

	bt_dev_lock();

	if (!bnep_chan_attached(bnep)) {
		err = -ENOTCONN;
	} else {
		err = bt_l2cap_br_chan_disconnect(&bnep->chan.chan);
	}

	bt_dev_unlock();

	return err;
}

int bt_bnep_send(struct bt_bnep *bnep, struct net_buf *buf)
{
	int err;

	if (bnep == NULL || buf == NULL) {
		return -EINVAL;
	}

	if (net_buf_headroom(buf) < (BT_L2CAP_CHAN_SEND_RESERVE + BNEP_HDR_SIZE)) {
		return -EINVAL;
	}

	bt_dev_lock();

	if ((bnep_get_state(bnep) != BT_BNEP_STATE_CONNECTED) || !bnep_chan_attached(bnep)) {
		err = -ENOTCONN;
	} else if ((buf->len + BNEP_HDR_SIZE) > bnep->chan.tx.mtu) {
		err = -EMSGSIZE;
	} else {
		net_buf_push_u8(buf, BNEP_TYPE_GENERAL_ETHERNET);

		err = bt_l2cap_br_chan_send(&bnep->chan.chan, buf);
		if (err != 0) {
			/* Hand buf back to the caller as it was given. */
			(void)net_buf_pull_u8(buf);
		}
	}

	bt_dev_unlock();

	return err;
}

struct net_buf *bt_bnep_alloc_buf(size_t len)
{
	struct net_buf *buf;

	buf = net_buf_alloc(&bnep_tx_pool, K_NO_WAIT);
	if (buf == NULL) {
		return NULL;
	}

	net_buf_reserve(buf, BT_L2CAP_CHAN_SEND_RESERVE + BNEP_HDR_SIZE);

	if (net_buf_tailroom(buf) < len) {
		net_buf_unref(buf);
		return NULL;
	}

	return buf;
}
