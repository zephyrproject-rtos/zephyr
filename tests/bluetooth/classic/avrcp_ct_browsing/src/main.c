/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include <zephyr/bluetooth/classic/avrcp.h>
#include <zephyr/bluetooth/classic/sdp.h>

#include "host/conn_internal.h"
#include "host/classic/avctp_internal.h"
#include "host/classic/avrcp_internal.h"

#define TID       0x3U
#define NUM_ITEMS 0x01020304U

static struct bt_avctp_server *control_server;
static struct bt_avctp_server *browsing_server;
static struct bt_l2cap_chan *browsing_chan;

static size_t change_path_count;
static uint8_t change_path_status;
static uint32_t change_path_num_items;

NET_BUF_POOL_FIXED_DEFINE(rsp_pool, 1, 16, 0, NULL);

int __real_bt_avctp_server_register(struct bt_avctp_server *server);

int __wrap_bt_avctp_server_register(struct bt_avctp_server *server)
{
	if (server->l2cap.psm == BT_L2CAP_PSM_AVRCP) {
		control_server = server;
	} else if (server->l2cap.psm == BT_L2CAP_PSM_AVRCP_BROWSING) {
		browsing_server = server;
	} else {
		/* Only the AVRCP servers are registered */
	}

	return __real_bt_avctp_server_register(server);
}

static void change_path(struct bt_avrcp_ct *ct, uint8_t tid, uint8_t status, uint32_t num_items)
{
	zassert_equal(tid, TID);

	change_path_count++;
	change_path_status = status;
	change_path_num_items = num_items;
}

static const struct bt_avrcp_ct_cb ct_cb = {
	.change_path = change_path,
};

/* Deliver a Change Path response with the given parameters on the browsing channel */
static void recv_change_path_rsp(const uint8_t *param, uint16_t param_len)
{
	struct bt_avctp_header_single *hdr;
	struct net_buf *buf;
	int err;

	buf = net_buf_alloc(&rsp_pool, K_NO_WAIT);
	zassert_not_null(buf);

	hdr = net_buf_add(buf, sizeof(*hdr));
	BT_AVCTP_HDR_SET(&hdr->common, BT_AVCTP_IPID_NONE, BT_AVCTP_RESPONSE,
			 BT_AVCTP_PKT_TYPE_SINGLE, TID);
	hdr->pid = sys_cpu_to_be16(BT_SDP_AV_REMOTE_SVCLASS);

	net_buf_add_u8(buf, BT_AVRCP_PDU_ID_CHANGE_PATH);
	net_buf_add_be16(buf, param_len);
	net_buf_add_mem(buf, param, param_len);

	err = browsing_chan->ops->recv(browsing_chan, buf);
	zassert_equal(err, 0);

	net_buf_unref(buf);
}

struct avrcp_ct_browsing_fixture {
	struct bt_conn *conn;
	struct bt_l2cap_chan *control_chan;
};

static void *setup(void)
{
	static const bt_addr_t addr = {.val = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06}};
	static struct avrcp_ct_browsing_fixture fixture;
	int err;

	bt_avctp_init();
	bt_avrcp_init();

	err = bt_avrcp_ct_register_cb(&ct_cb);
	zassert_equal(err, 0);
	zassert_not_null(control_server);
	zassert_not_null(browsing_server);

	fixture.conn = bt_conn_add_br(&addr);
	zassert_not_null(fixture.conn);

	err = control_server->l2cap.accept(fixture.conn, &control_server->l2cap,
					   &fixture.control_chan);
	zassert_equal(err, 0);

	err = browsing_server->l2cap.accept(fixture.conn, &browsing_server->l2cap, &browsing_chan);
	zassert_equal(err, 0);

	return &fixture;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	change_path_count = 0;
	change_path_status = 0;
	change_path_num_items = 0;
}

static void teardown(void *data)
{
	struct avrcp_ct_browsing_fixture *fixture = data;

	fixture->control_chan->ops->disconnected(fixture->control_chan);
	bt_conn_unref(fixture->conn);
}

ZTEST_SUITE(avrcp_ct_browsing, NULL, setup, before, NULL, teardown);

ZTEST(avrcp_ct_browsing, test_change_path_completed)
{
	uint8_t param[sizeof(uint8_t) + sizeof(uint32_t)];

	param[0] = BT_AVRCP_STATUS_OPERATION_COMPLETED;
	sys_put_be32(NUM_ITEMS, &param[1]);

	recv_change_path_rsp(param, sizeof(param));

	zassert_equal(change_path_count, 1);
	zassert_equal(change_path_status, BT_AVRCP_STATUS_OPERATION_COMPLETED);
	zassert_equal(change_path_num_items, NUM_ITEMS);
}

ZTEST(avrcp_ct_browsing, test_change_path_failed)
{
	const uint8_t param[] = {BT_AVRCP_STATUS_NOT_A_DIRECTORY};

	recv_change_path_rsp(param, sizeof(param));

	zassert_equal(change_path_count, 1);
	zassert_equal(change_path_status, BT_AVRCP_STATUS_NOT_A_DIRECTORY);
	zassert_equal(change_path_num_items, 0);
}

ZTEST(avrcp_ct_browsing, test_change_path_completed_without_num_items)
{
	const uint8_t param[] = {BT_AVRCP_STATUS_OPERATION_COMPLETED};

	recv_change_path_rsp(param, sizeof(param));

	zassert_equal(change_path_count, 0, "Response without Number of Items accepted");
}
