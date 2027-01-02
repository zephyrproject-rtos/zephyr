/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "host/conn_internal.h"
#include "host/hci_core.h"
#include "host/classic/l2cap_br_internal.h"
#include "host/classic/bnep_internal.h"

/* Matches the setup timeout in bnep.c, plus margin. */
#define SETUP_TIMEOUT_WAIT K_SECONDS(11)

#define VLAN_TAG_LEN     4U
#define ETH_PAYLOAD_MAX  1500U
#define FULL_VLAN_FRAME  (BNEP_ETH_HDR_LEN + VLAN_TAG_LEN + ETH_PAYLOAD_MAX)

NET_BUF_POOL_FIXED_DEFINE(test_rx_pool, 2, 1600, 0, NULL);

/*
 * The suite has no Controller. Frames queued on the channel are popped by the
 * tests, and the rest are freed by the L2CAP channel teardown after each test.
 */
static struct bt_conn *conn;
static struct bt_bnep bnep;
static uint32_t connected_count;
static uint32_t disconnected_count;
static uint32_t recv_count;
static uint8_t last_frame[FULL_VLAN_FRAME];
static size_t last_frame_len;

static const bt_addr_t local_addr = { .val = { 0x66, 0x55, 0x44, 0x33, 0x22, 0x11 } };
static const bt_addr_t remote_addr = { .val = { 0xfa, 0xce, 0x04, 0x03, 0x02, 0x01 } };
static const uint8_t local_mac[BNEP_ETH_ADDR_LEN] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
static const uint8_t remote_mac[BNEP_ETH_ADDR_LEN] = { 0x01, 0x02, 0x03, 0x04, 0xce, 0xfa };

static const uint8_t bt_base_uuid_tail[12] = {
	0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
	0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb,
};

#define SETUP_REQ_2(_dst, _src)                                                                    \
	BNEP_TYPE_CONTROL, BNEP_CONTROL_SETUP_CONN_REQ, 2U, (uint8_t)((_dst) >> 8),               \
		(uint8_t)(_dst), (uint8_t)((_src) >> 8), (uint8_t)(_src)

static void test_connected(struct bt_bnep *session)
{
	ARG_UNUSED(session);
	connected_count++;
}

static void test_disconnected(struct bt_bnep *session)
{
	ARG_UNUSED(session);
	disconnected_count++;
}

static void test_recv(struct bt_bnep *session, struct net_buf *buf)
{
	ARG_UNUSED(session);
	recv_count++;
	last_frame_len = MIN(buf->len, sizeof(last_frame));
	memcpy(last_frame, buf->data, last_frame_len);
}

static const struct bt_bnep_cb test_cb = {
	.connected = test_connected,
	.disconnected = test_disconnected,
	.recv = test_recv,
};

static void l2cap_work_noop(struct k_work *work)
{
	ARG_UNUSED(work);
}

static void feed_bnep(const uint8_t *data, size_t len)
{
	struct net_buf *buf;
	int err;

	buf = net_buf_alloc(&test_rx_pool, K_NO_WAIT);
	zassert_not_null(buf);
	net_buf_add_mem(buf, data, len);

	err = bnep.chan.chan.ops->recv(&bnep.chan.chan, buf);
	zassert_equal(err, 0);
	net_buf_unref(buf);
}

/* The next queued BNEP packet, without the L2CAP basic mode header. */
static struct net_buf *pop_tx(void)
{
	sys_snode_t *node = sys_slist_get(&bnep.chan._pdu_tx_queue);
	struct bt_l2cap_hdr *hdr;
	struct net_buf *buf;

	if (node == NULL) {
		return NULL;
	}

	buf = CONTAINER_OF(node, struct net_buf, node);
	zassert_true(buf->len >= sizeof(*hdr));
	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	zassert_equal(sys_le16_to_cpu(hdr->cid), bnep.chan.tx.cid);
	zassert_equal(sys_le16_to_cpu(hdr->len), buf->len);

	return buf;
}

static void expect_no_tx(void)
{
	zassert_true(sys_slist_is_empty(&bnep.chan._pdu_tx_queue), "unexpected BNEP TX");
}

static void expect_control(uint8_t control_type, const uint8_t *data, size_t len)
{
	struct net_buf *buf = pop_tx();

	zassert_not_null(buf, "no control message 0x%02x sent", control_type);
	zassert_equal(buf->len, 2U + len, "control 0x%02x length %u", control_type, buf->len);
	zassert_equal(buf->data[0], BNEP_TYPE_CONTROL);
	zassert_equal(buf->data[1], control_type, "control type 0x%02x != 0x%02x", buf->data[1],
		      control_type);
	if (len > 0U) {
		zassert_mem_equal(&buf->data[2], data, len);
	}

	net_buf_unref(buf);
}

static void expect_u16_rsp(uint8_t control_type, uint16_t value)
{
	uint8_t rsp[2];

	sys_put_be16(value, rsp);
	expect_control(control_type, rsp, sizeof(rsp));
}

static void start_session(uint16_t local_service, bool initiator, uint16_t peer_mtu)
{
	int err;

	connected_count = 0U;
	disconnected_count = 0U;
	recv_count = 0U;
	last_frame_len = 0U;

	err = bt_bnep_accept(conn, &bnep, local_service);
	zassert_equal(err, 0, "accept failed (%d)", err);

	if (initiator) {
		bnep.initiator = true;
		bnep.remote_service = BNEP_SVC_NAP;
	}

	/* What l2cap_br_chan_add() and the configuration would have set up. */
	k_work_init_delayable(&bnep.chan.rtx_work, l2cap_work_noop);
	k_work_init_delayable(&bnep.chan.retry_work, l2cap_work_noop);
	bnep.chan.tx.cid = 0x0040U;
	bnep.chan.tx.mtu = peer_mtu;
	bnep.chan.rx.cid = 0x0040U;
	bnep.chan.state = BT_L2CAP_CONNECTED;
	sys_slist_append(&conn->channels, &bnep.chan.chan.node);

	bnep.chan.chan.ops->connected(&bnep.chan.chan);
}

static void start_nap_session(void)
{
	start_session(BNEP_SVC_NAP, false, BNEP_MIN_MTU);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTING);
}

static void connect_nap_session(void)
{
	const uint8_t req[] = { SETUP_REQ_2(BNEP_SVC_NAP, BNEP_SVC_PANU) };

	start_nap_session();
	feed_bnep(req, sizeof(req));
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTED);
	expect_u16_rsp(BNEP_CONTROL_SETUP_CONN_RSP, BNEP_SETUP_SUCCESS);
}

/* Tear the channel down the way L2CAP does, which frees what is still queued. */
static void end_session(void)
{
	if (bnep.conn == NULL) {
		return;
	}

	bt_l2cap_chan_remove(conn, &bnep.chan.chan);
	bt_l2cap_br_chan_del(&bnep.chan.chan);

	(void)k_work_cancel_delayable_sync(&bnep.chan.rtx_work, &(struct k_work_sync){});
	(void)k_work_cancel_delayable_sync(&bnep.chan.retry_work, &(struct k_work_sync){});
	(void)k_work_cancel_delayable_sync(&bnep.setup_work, &(struct k_work_sync){});

	zassert_is_null(bnep.conn);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_DISCONNECTED);
}

static void *suite_setup(void)
{
	bt_addr_copy(&bt_dev.br.bdaddr, &local_addr);

	/* Kept across suite repeats; only the BNEP channel is torn down. */
	if (conn == NULL) {
		conn = bt_conn_add_br(&remote_addr);
		zassert_not_null(conn);
		bt_conn_set_state(conn, BT_CONN_CONNECTED);
	}

	bt_bnep_register_cb(&test_cb);

	return NULL;
}

static void after_test(void *fixture)
{
	ARG_UNUSED(fixture);
	end_session();
}

static void test_setup_req(const uint8_t *req, size_t len)
{
	start_nap_session();
	feed_bnep(req, len);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTED);
	zassert_equal(connected_count, 1U);
	expect_u16_rsp(BNEP_CONTROL_SETUP_CONN_RSP, BNEP_SETUP_SUCCESS);
	expect_no_tx();
	end_session();
}

ZTEST(bnep_suite, test_setup_uuid_2_4_16)
{
	const uint8_t req2[] = { SETUP_REQ_2(BNEP_SVC_NAP, BNEP_SVC_PANU) };
	const uint8_t req4[] = {
		BNEP_TYPE_CONTROL, BNEP_CONTROL_SETUP_CONN_REQ, 4U,
		0x00U, 0x00U, (uint8_t)(BNEP_SVC_NAP >> 8), (uint8_t)BNEP_SVC_NAP,
		0x00U, 0x00U, (uint8_t)(BNEP_SVC_PANU >> 8), (uint8_t)BNEP_SVC_PANU,
	};
	uint8_t req16[3U + 16U + 16U];

	req16[0] = BNEP_TYPE_CONTROL;
	req16[1] = BNEP_CONTROL_SETUP_CONN_REQ;
	req16[2] = 16U;
	sys_put_be32(BNEP_SVC_NAP, &req16[3]);
	memcpy(&req16[7], bt_base_uuid_tail, sizeof(bt_base_uuid_tail));
	sys_put_be32(BNEP_SVC_PANU, &req16[19]);
	memcpy(&req16[23], bt_base_uuid_tail, sizeof(bt_base_uuid_tail));

	test_setup_req(req2, sizeof(req2));
	test_setup_req(req4, sizeof(req4));
	test_setup_req(req16, sizeof(req16));
}

ZTEST(bnep_suite, test_nap_accepts_only_panu)
{
	const uint8_t from_nap[] = { SETUP_REQ_2(BNEP_SVC_NAP, BNEP_SVC_NAP) };
	const uint8_t from_gn[] = { SETUP_REQ_2(BNEP_SVC_NAP, BNEP_SVC_GN) };

	start_nap_session();

	feed_bnep(from_nap, sizeof(from_nap));
	expect_u16_rsp(BNEP_CONTROL_SETUP_CONN_RSP, BNEP_SETUP_INVALID_SRC_UUID);

	feed_bnep(from_gn, sizeof(from_gn));
	expect_u16_rsp(BNEP_CONTROL_SETUP_CONN_RSP, BNEP_SETUP_INVALID_SRC_UUID);

	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTING);
	zassert_equal(connected_count, 0U);
	expect_no_tx();
}

ZTEST(bnep_suite, test_panu_accepts_nap)
{
	const uint8_t from_nap[] = { SETUP_REQ_2(BNEP_SVC_PANU, BNEP_SVC_NAP) };

	start_session(BNEP_SVC_PANU, false, BNEP_MIN_MTU);

	feed_bnep(from_nap, sizeof(from_nap));
	expect_u16_rsp(BNEP_CONTROL_SETUP_CONN_RSP, BNEP_SETUP_SUCCESS);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTED);
}

ZTEST(bnep_suite, test_setup_with_filter_extension)
{
	/* A setup request with a network type filter in an extension header */
	const uint8_t req[] = {
		BNEP_TYPE_CONTROL | BNEP_EXT_HEADER, BNEP_CONTROL_SETUP_CONN_REQ, 2U,
		(uint8_t)(BNEP_SVC_NAP >> 8), (uint8_t)BNEP_SVC_NAP,
		(uint8_t)(BNEP_SVC_PANU >> 8), (uint8_t)BNEP_SVC_PANU,
		BNEP_EXTENSION_CONTROL, 7U,
		BNEP_CONTROL_FILTER_NET_TYPE_SET, 0x00U, 0x04U, 0x08U, 0x00U, 0x08U, 0x06U,
	};

	start_nap_session();
	feed_bnep(req, sizeof(req));
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTED);

	/* The setup response comes first, then the response to the extension. */
	expect_u16_rsp(BNEP_CONTROL_SETUP_CONN_RSP, BNEP_SETUP_SUCCESS);
	expect_u16_rsp(BNEP_CONTROL_FILTER_NET_TYPE_RSP, BNEP_FILTER_UNSUPPORTED_REQ);
	expect_no_tx();
}

ZTEST(bnep_suite, test_rejected_setup_ignores_extensions)
{
	const uint8_t unknown_type = 0x7fU;
	const uint8_t req_before_setup[] = {
		BNEP_TYPE_CONTROL | BNEP_EXT_HEADER, BNEP_CONTROL_SETUP_CONN_REQ, 2U,
		(uint8_t)(BNEP_SVC_NAP >> 8), (uint8_t)BNEP_SVC_NAP,
		(uint8_t)(BNEP_SVC_GN >> 8), (uint8_t)BNEP_SVC_GN,
		BNEP_EXTENSION_CONTROL | BNEP_EXT_HEADER, 3U,
		BNEP_CONTROL_FILTER_MULTI_ADDR_SET, 0x00U, 0x00U,
		BNEP_EXTENSION_CONTROL, 1U, unknown_type,
	};
	const uint8_t req_after_setup[] = {
		BNEP_TYPE_CONTROL | BNEP_EXT_HEADER, BNEP_CONTROL_SETUP_CONN_REQ, 2U,
		(uint8_t)(BNEP_SVC_NAP >> 8), (uint8_t)BNEP_SVC_NAP,
		(uint8_t)(BNEP_SVC_GN >> 8), (uint8_t)BNEP_SVC_GN,
		BNEP_EXTENSION_CONTROL, 3U,
		BNEP_CONTROL_FILTER_MULTI_ADDR_SET, 0x00U, 0x00U,
	};

	/* Before setup: known filter extension is ignored, reserved control gets NOT_UNDERSTOOD. */
	start_nap_session();
	feed_bnep(req_before_setup, sizeof(req_before_setup));
	expect_u16_rsp(BNEP_CONTROL_SETUP_CONN_RSP, BNEP_SETUP_INVALID_SRC_UUID);
	expect_control(BNEP_CONTROL_NOT_UNDERSTOOD, &unknown_type, 1U);
	expect_no_tx();
	end_session();

	/* On an established connection: extensions are still processed after rejected setup. */
	connect_nap_session();
	feed_bnep(req_after_setup, sizeof(req_after_setup));
	expect_u16_rsp(BNEP_CONTROL_SETUP_CONN_RSP, BNEP_SETUP_INVALID_SRC_UUID);
	expect_u16_rsp(BNEP_CONTROL_FILTER_MULTI_ADDR_RSP, BNEP_FILTER_UNSUPPORTED_REQ);
	expect_no_tx();
}

ZTEST(bnep_suite, test_pre_setup_eth_and_ext_setup_prohibited)
{
	const uint8_t unknown_type = 0x7eU;
	const uint8_t eth_with_ext[] = {
		BNEP_TYPE_COMPRESSED_ETH | BNEP_EXT_HEADER, 0x08U, 0x00U,
		BNEP_EXTENSION_CONTROL | BNEP_EXT_HEADER, 3U,
		BNEP_CONTROL_FILTER_NET_TYPE_SET, 0x00U, 0x00U,
		BNEP_EXTENSION_CONTROL, 1U, unknown_type,
		0xdeU, 0xadU,
	};
	const uint8_t setup_in_ext[] = {
		BNEP_TYPE_COMPRESSED_ETH | BNEP_EXT_HEADER, 0x08U, 0x00U,
		BNEP_EXTENSION_CONTROL, 6U,
		BNEP_CONTROL_SETUP_CONN_REQ, 2U,
		(uint8_t)(BNEP_SVC_NAP >> 8), (uint8_t)BNEP_SVC_NAP,
		(uint8_t)(BNEP_SVC_PANU >> 8), (uint8_t)BNEP_SVC_PANU,
	};

	start_nap_session();

	/* Ethernet payload is dropped, known filter ignored, reserved control answered. */
	feed_bnep(eth_with_ext, sizeof(eth_with_ext));
	zassert_equal(recv_count, 0U);
	expect_control(BNEP_CONTROL_NOT_UNDERSTOOD, &unknown_type, 1U);
	expect_no_tx();

	/* Setup Connection Request in an extension header must not connect. */
	feed_bnep(setup_in_ext, sizeof(setup_in_ext));
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTING);
	zassert_equal(connected_count, 0U);
	expect_no_tx();
}

ZTEST(bnep_suite, test_setup_rsp_alloc_failure)
{
	const uint8_t req[] = { SETUP_REQ_2(BNEP_SVC_NAP, BNEP_SVC_PANU) };
	struct net_buf *held[CONFIG_BT_BUF_ACL_TX_COUNT];
	size_t count = 0U;

	start_nap_session();

	/* Exhaust the BNEP TX pool so queueing the setup response fails. */
	while (count < ARRAY_SIZE(held)) {
		held[count] = bt_bnep_alloc_buf(16U);
		if (held[count] == NULL) {
			break;
		}
		count++;
	}

	feed_bnep(req, sizeof(req));
	zassert_equal(connected_count, 0U);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_DISCONNECTING);
	expect_no_tx();

	for (size_t i = 0U; i < count; i++) {
		net_buf_unref(held[i]);
	}

	end_session();

	/* A subsequent session succeeds once TX buffers are available again. */
	connect_nap_session();
	zassert_equal(connected_count, 1U);
}

ZTEST(bnep_suite, test_filter_requests)
{
	const uint8_t net_type[] = {
		BNEP_TYPE_CONTROL, BNEP_CONTROL_FILTER_NET_TYPE_SET, 0x00U, 0x00U,
	};
	const uint8_t multi_addr[] = {
		BNEP_TYPE_CONTROL, BNEP_CONTROL_FILTER_MULTI_ADDR_SET, 0x00U, 0x00U,
	};

	/* Before setup completes, filter requests are ignored. */
	start_nap_session();
	feed_bnep(net_type, sizeof(net_type));
	feed_bnep(multi_addr, sizeof(multi_addr));
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTING);
	expect_no_tx();
	end_session();

	connect_nap_session();
	feed_bnep(net_type, sizeof(net_type));
	expect_u16_rsp(BNEP_CONTROL_FILTER_NET_TYPE_RSP, BNEP_FILTER_UNSUPPORTED_REQ);
	feed_bnep(multi_addr, sizeof(multi_addr));
	expect_u16_rsp(BNEP_CONTROL_FILTER_MULTI_ADDR_RSP, BNEP_FILTER_UNSUPPORTED_REQ);
	expect_no_tx();
}

ZTEST(bnep_suite, test_unknown_control)
{
	const uint8_t unknown_type = 0x7fU;
	const uint8_t unknown_ctrl[] = { BNEP_TYPE_CONTROL, unknown_type };
	const uint8_t payload[] = { 0xde, 0xad, 0xbe, 0xef };
	uint8_t frame[1U + 2U + 3U + sizeof(payload)];

	start_nap_session();
	feed_bnep(unknown_ctrl, sizeof(unknown_ctrl));
	expect_control(BNEP_CONTROL_NOT_UNDERSTOOD, &unknown_type, 1U);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTING);
	zassert_equal(connected_count, 0U);
	end_session();

	/* An unknown control message in an extension header of a data frame */
	connect_nap_session();

	frame[0] = BNEP_TYPE_COMPRESSED_ETH | BNEP_EXT_HEADER;
	sys_put_be16(0x0800U, &frame[1]);
	frame[3] = BNEP_EXTENSION_CONTROL;
	frame[4] = 1U;
	frame[5] = unknown_type;
	memcpy(&frame[6], payload, sizeof(payload));

	feed_bnep(frame, sizeof(frame));
	expect_control(BNEP_CONTROL_NOT_UNDERSTOOD, &unknown_type, 1U);
	zassert_equal(recv_count, 1U);
	zassert_equal(last_frame_len, BNEP_ETH_HDR_LEN + sizeof(payload));
	zassert_mem_equal(&last_frame[14], payload, sizeof(payload));
	expect_no_tx();
}

ZTEST(bnep_suite, test_ethernet_frame_types)
{
	const uint8_t dst_mac[BNEP_ETH_ADDR_LEN] = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
	const uint8_t src_mac[BNEP_ETH_ADDR_LEN] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x60 };
	const uint8_t payload[] = { 0xde, 0xad, 0xbe, 0xef };

	connect_nap_session();

	/* 1. General Ethernet */
	uint8_t gen[1U + BNEP_ETH_HDR_LEN + sizeof(payload)];

	gen[0] = BNEP_TYPE_GENERAL_ETHERNET;
	memcpy(&gen[1], dst_mac, BNEP_ETH_ADDR_LEN);
	memcpy(&gen[7], src_mac, BNEP_ETH_ADDR_LEN);
	sys_put_be16(0x0800U, &gen[13]);
	memcpy(&gen[15], payload, sizeof(payload));

	feed_bnep(gen, sizeof(gen));
	zassert_equal(recv_count, 1U);
	zassert_equal(last_frame_len, BNEP_ETH_HDR_LEN + sizeof(payload));
	zassert_mem_equal(&last_frame[0], dst_mac, BNEP_ETH_ADDR_LEN);
	zassert_mem_equal(&last_frame[6], src_mac, BNEP_ETH_ADDR_LEN);
	zassert_equal(sys_get_be16(&last_frame[12]), 0x0800U);
	zassert_mem_equal(&last_frame[14], payload, sizeof(payload));

	/* 2. Compressed Ethernet (both MACs omitted) + unknown extension type */
	uint8_t comp[1U + 2U + 4U + sizeof(payload)];

	comp[0] = BNEP_TYPE_COMPRESSED_ETH | BNEP_EXT_HEADER;
	sys_put_be16(0x0806U, &comp[1]);
	comp[3] = 0x05U; /* Extension type 5 (E=0), not defined */
	comp[4] = 2U;
	comp[5] = 0x11U;
	comp[6] = 0x22U;
	memcpy(&comp[7], payload, sizeof(payload));

	feed_bnep(comp, sizeof(comp));
	zassert_equal(recv_count, 2U);
	zassert_equal(last_frame_len, BNEP_ETH_HDR_LEN + sizeof(payload));
	zassert_mem_equal(&last_frame[0], local_mac, BNEP_ETH_ADDR_LEN);
	zassert_mem_equal(&last_frame[6], remote_mac, BNEP_ETH_ADDR_LEN);
	zassert_equal(sys_get_be16(&last_frame[12]), 0x0806U);
	zassert_mem_equal(&last_frame[14], payload, sizeof(payload));

	/* 3. Compressed Ethernet Source Only */
	uint8_t comp_src[1U + BNEP_ETH_ADDR_LEN + 2U + sizeof(payload)];

	comp_src[0] = BNEP_TYPE_COMPRESSED_SRC;
	memcpy(&comp_src[1], src_mac, BNEP_ETH_ADDR_LEN);
	sys_put_be16(0x86ddU, &comp_src[7]);
	memcpy(&comp_src[9], payload, sizeof(payload));

	feed_bnep(comp_src, sizeof(comp_src));
	zassert_equal(recv_count, 3U);
	zassert_mem_equal(&last_frame[0], local_mac, BNEP_ETH_ADDR_LEN);
	zassert_mem_equal(&last_frame[6], src_mac, BNEP_ETH_ADDR_LEN);
	zassert_equal(sys_get_be16(&last_frame[12]), 0x86ddU);
	zassert_mem_equal(&last_frame[14], payload, sizeof(payload));

	/* 4. Compressed Ethernet Dest Only */
	uint8_t comp_dst[1U + BNEP_ETH_ADDR_LEN + 2U + sizeof(payload)];

	comp_dst[0] = BNEP_TYPE_COMPRESSED_DST;
	memcpy(&comp_dst[1], dst_mac, BNEP_ETH_ADDR_LEN);
	sys_put_be16(0x0800U, &comp_dst[7]);
	memcpy(&comp_dst[9], payload, sizeof(payload));

	feed_bnep(comp_dst, sizeof(comp_dst));
	zassert_equal(recv_count, 4U);
	zassert_mem_equal(&last_frame[0], dst_mac, BNEP_ETH_ADDR_LEN);
	zassert_mem_equal(&last_frame[6], remote_mac, BNEP_ETH_ADDR_LEN);
	zassert_equal(sys_get_be16(&last_frame[12]), 0x0800U);
	zassert_mem_equal(&last_frame[14], payload, sizeof(payload));

	expect_no_tx();
}

ZTEST(bnep_suite, test_full_size_vlan_frame)
{
	static uint8_t frame[1U + FULL_VLAN_FRAME];
	static uint8_t comp[1U + 2U + VLAN_TAG_LEN + ETH_PAYLOAD_MAX];

	connect_nap_session();

	/* General Ethernet with an 802.1Q tag and a full 1500-octet payload */
	frame[0] = BNEP_TYPE_GENERAL_ETHERNET;
	memcpy(&frame[1], local_mac, BNEP_ETH_ADDR_LEN);
	memcpy(&frame[7], remote_mac, BNEP_ETH_ADDR_LEN);
	sys_put_be16(0x8100U, &frame[13]);
	sys_put_be16(0x0005U, &frame[15]);
	sys_put_be16(0x0800U, &frame[17]);
	for (size_t i = 19U; i < sizeof(frame); i++) {
		frame[i] = (uint8_t)i;
	}

	zassert_true(sizeof(frame) <= BNEP_MIN_MTU);
	feed_bnep(frame, sizeof(frame));
	zassert_equal(recv_count, 1U);
	zassert_equal(last_frame_len, FULL_VLAN_FRAME);
	zassert_mem_equal(last_frame, &frame[1], FULL_VLAN_FRAME);

	/* The same frame compressed, which BNEP expands to full size */
	comp[0] = BNEP_TYPE_COMPRESSED_ETH;
	memcpy(&comp[1], &frame[13], sizeof(comp) - 1U);

	feed_bnep(comp, sizeof(comp));
	zassert_equal(recv_count, 2U);
	zassert_equal(last_frame_len, FULL_VLAN_FRAME);
	zassert_mem_equal(last_frame, &frame[1], FULL_VLAN_FRAME);
}

ZTEST(bnep_suite, test_mtu)
{
	zassert_true(CONFIG_BT_BNEP_MTU >= BNEP_MIN_MTU);

	start_nap_session();
	zassert_equal(bnep.chan.rx.mtu, CONFIG_BT_BNEP_MTU);
	end_session();

	/* A peer MTU below the BNEP minimum is disconnected before setup. */
	start_session(BNEP_SVC_NAP, false, BNEP_MIN_MTU - 1U);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_DISCONNECTING);
	zassert_true(k_work_delayable_is_pending(&bnep.chan.rtx_work),
		     "L2CAP disconnect was not started");
	zassert_false(k_work_delayable_is_pending(&bnep.setup_work));
	zassert_equal(connected_count, 0U);
}

ZTEST(bnep_suite, test_acceptor_setup_timeout)
{
	const uint8_t req[] = { SETUP_REQ_2(BNEP_SVC_NAP, BNEP_SVC_PANU) };

	start_nap_session();
	zassert_true(k_work_delayable_is_pending(&bnep.setup_work));

	k_sleep(SETUP_TIMEOUT_WAIT);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_DISCONNECTING);
	zassert_true(k_work_delayable_is_pending(&bnep.chan.rtx_work),
		     "L2CAP disconnect was not started");

	/* A request arriving after the timeout does not connect. */
	feed_bnep(req, sizeof(req));
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_DISCONNECTING);
	zassert_equal(connected_count, 0U);
	expect_no_tx();
}

ZTEST(bnep_suite, test_setup_before_timeout)
{
	connect_nap_session();
	zassert_false(k_work_delayable_is_pending(&bnep.setup_work));

	k_sleep(SETUP_TIMEOUT_WAIT);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_CONNECTED);
	zassert_equal(connected_count, 1U);
}

ZTEST(bnep_suite, test_initiator_late_setup_rsp)
{
	const uint8_t setup_req[] = {
		2U, (uint8_t)(BNEP_SVC_NAP >> 8), (uint8_t)BNEP_SVC_NAP,
		(uint8_t)(BNEP_SVC_PANU >> 8), (uint8_t)BNEP_SVC_PANU,
	};
	const uint8_t rsp[] = {
		BNEP_TYPE_CONTROL, BNEP_CONTROL_SETUP_CONN_RSP, 0x00U, 0x00U,
	};

	start_session(BNEP_SVC_PANU, true, BNEP_MIN_MTU);
	expect_control(BNEP_CONTROL_SETUP_CONN_REQ, setup_req, sizeof(setup_req));

	k_sleep(SETUP_TIMEOUT_WAIT);
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_DISCONNECTING);

	feed_bnep(rsp, sizeof(rsp));
	zassert_equal(bnep_get_state(&bnep), BT_BNEP_STATE_DISCONNECTING);
	zassert_equal(connected_count, 0U);
}

ZTEST(bnep_suite, test_send_ownership)
{
	const uint8_t eth[BNEP_ETH_HDR_LEN] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
	struct net_buf *buf;
	struct net_buf *sent;
	int err;

	buf = bt_bnep_alloc_buf(sizeof(eth));
	zassert_not_null(buf);
	net_buf_add_mem(buf, eth, sizeof(eth));

	/* Not connected yet: rejected, buffer untouched */
	start_nap_session();
	err = bt_bnep_send(&bnep, buf);
	zassert_equal(err, -ENOTCONN);
	zassert_equal(buf->len, sizeof(eth));
	zassert_mem_equal(buf->data, eth, sizeof(eth));
	end_session();

	/* Connected: queued with the BNEP header */
	connect_nap_session();
	err = bt_bnep_send(&bnep, buf);
	zassert_equal(err, 0);
	sent = pop_tx();
	zassert_equal_ptr(sent, buf);
	zassert_equal(sent->len, 1U + sizeof(eth));
	zassert_equal(sent->data[0], BNEP_TYPE_GENERAL_ETHERNET);
	zassert_mem_equal(&sent->data[1], eth, sizeof(eth));
	(void)net_buf_pull_u8(sent);

	/* Too large for the peer MTU: rejected, buffer untouched */
	bnep.chan.tx.mtu = sizeof(eth);
	err = bt_bnep_send(&bnep, sent);
	zassert_equal(err, -EMSGSIZE);
	zassert_equal(sent->len, sizeof(eth));
	bnep.chan.tx.mtu = BNEP_MIN_MTU;

	/*
	 * Once L2CAP has removed the channel and before it tears it down, a
	 * send is refused rather than queued where the teardown has drained.
	 */
	bt_l2cap_chan_remove(conn, &bnep.chan.chan);
	err = bt_bnep_send(&bnep, sent);
	zassert_equal(err, -ENOTCONN);
	zassert_equal(sent->len, sizeof(eth));
	zassert_mem_equal(sent->data, eth, sizeof(eth));
	expect_no_tx();
	bt_l2cap_br_chan_del(&bnep.chan.chan);
	zassert_equal(disconnected_count, 1U);

	/* What the old session queued does not appear on the next one. */
	connect_nap_session();
	err = bt_bnep_send(&bnep, sent);
	zassert_equal(err, 0);
	end_session();
	connect_nap_session();
	expect_no_tx();
}

ZTEST_SUITE(bnep_suite, NULL, suite_setup, NULL, after_test, NULL);
