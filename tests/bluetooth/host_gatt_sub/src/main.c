/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* When the GATT client hands subscribe params back to the application, which may then reuse or free
 * them. The peer answers a Write Request as soon as the driver has it, or when a test says so.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>

#include "host/att_internal.h"

#define TEST_CONN_HANDLE 0x0001U

#define VALUE_HANDLE 0x0010U
#define CCC_HANDLE   0x0011U

static const bt_addr_le_t peer_addr = {
	.type = BT_ADDR_LE_RANDOM,
	.a.val = { 0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0xc6U },
};

static enum {
	PEER_HOLD,
	PEER_ACCEPT,
	PEER_REFUSE,
} peer_mode;

/* The Write Requests that the peer got, and the value of the last one */
static unsigned int write_req_count;
static uint16_t write_req_value;
/* The Security Manager PDUs that the peer got */
static unsigned int smp_pdu_count;

static struct bt_conn *test_conn;
static K_SEM_DEFINE(connected_sem, 0, 1);
static K_SEM_DEFINE(recycled_sem, 0, 1);

static void att_recv(const uint8_t *pdu, uint16_t len)
{
	struct net_buf *buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);

	net_buf_add_le16(buf, bt_acl_handle_pack(TEST_CONN_HANDLE, BT_ACL_START));
	net_buf_add_le16(buf, BT_L2CAP_HDR_SIZE + len);
	net_buf_add_le16(buf, len);
	net_buf_add_le16(buf, BT_L2CAP_CID_ATT);
	(void)net_buf_add_mem(buf, pdu, len);
	fake_hci_recv(buf);
}

static void write_rsp_recv(void)
{
	const uint8_t pdu[] = { BT_ATT_OP_WRITE_RSP };

	att_recv(pdu, sizeof(pdu));
}

static void error_rsp_recv(uint8_t err)
{
	const uint8_t pdu[] = { BT_ATT_OP_ERROR_RSP, BT_ATT_OP_WRITE_REQ, CCC_HANDLE, 0x00U, err };

	att_recv(pdu, sizeof(pdu));
}

static void notification_recv(void)
{
	const uint8_t pdu[] = { BT_ATT_OP_NOTIFY, VALUE_HANDLE, 0x00U, 0x5aU };

	att_recv(pdu, sizeof(pdu));
}

static void acl_from_host(uint16_t handle, uint8_t pb, struct net_buf *buf)
{
	uint16_t cid;

	ARGS_UNUSED(handle, pb);

	(void)net_buf_pull_le16(buf);
	cid = net_buf_pull_le16(buf);
	if (cid == BT_L2CAP_CID_SMP) {
		smp_pdu_count++;
		return;
	}

	zassert_equal(net_buf_pull_u8(buf), BT_ATT_OP_WRITE_REQ, "Not a Write Request");
	(void)net_buf_pull_le16(buf);
	write_req_value = net_buf_pull_le16(buf);
	write_req_count++;

	if (peer_mode == PEER_ACCEPT) {
		write_rsp_recv();
	} else if (peer_mode == PEER_REFUSE) {
		error_rsp_recv(BT_ATT_ERR_WRITE_NOT_PERMITTED);
	} else {
		/* The test answers */
	}
}

static void write_req_expect(uint16_t value)
{
	zassert_equal(write_req_count, 1U, "The peer got %u requests", write_req_count);
	zassert_equal(write_req_value, value, "The peer was asked to write 0x%04x",
		      write_req_value);
	write_req_count = 0U;
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err == 0U) {
		test_conn = bt_conn_ref(conn);
		k_sem_give(&connected_sem);
	}
}

static void recycled(void)
{
	k_sem_give(&recycled_sem);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.recycled = recycled,
};

static void disconnect(void)
{
	fake_hci_disconn_complete(TEST_CONN_HANDLE, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	bt_conn_drop(&test_conn);
	zassert_ok(k_sem_take(&recycled_sem, K_SECONDS(1)), "The connection was not released");
}

/* A subscription, and what its callbacks saw */
struct test_sub {
	struct bt_gatt_subscribe_params params;
	unsigned int subscribe_count;
	unsigned int notify_count;
	unsigned int null_count;
	uint8_t subscribe_err;
	/* The notify callback unsubscribes this one */
	struct test_sub *notify_unsubscribes;
	int unsubscribe_err;
	/* The NULL callback subscribes again */
	bool resubscribe;
	int resubscribe_err;
	/* The NULL callback overwrites the params with this value, as an application that frees
	 * them
	 */
	bool overwrite;
	uint8_t overwrite_value;
};

static uint8_t sub_notify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			  const void *data, uint16_t length)
{
	struct test_sub *sub = CONTAINER_OF(params, struct test_sub, params);

	ARG_UNUSED(length);

	if (data != NULL) {
		sub->notify_count++;
		if (sub->notify_unsubscribes != NULL) {
			sub->unsubscribe_err =
				bt_gatt_unsubscribe(conn, &sub->notify_unsubscribes->params);
			sub->notify_unsubscribes = NULL;
		}

		return BT_GATT_ITER_CONTINUE;
	}

	sub->null_count++;

	if (sub->resubscribe) {
		sub->resubscribe = false;
		params->value = BT_GATT_CCC_NOTIFY;
		/* Unpairing gives no connection */
		sub->resubscribe_err =
			(conn != NULL) ? bt_gatt_subscribe(conn, params)
				       : bt_gatt_resubscribe(BT_ID_DEFAULT, &peer_addr, params);
	}

	if (sub->overwrite) {
		(void)memset(params, sub->overwrite_value, sizeof(*params));
	}

	return BT_GATT_ITER_CONTINUE;
}

static void sub_subscribe(struct bt_conn *conn, uint8_t err,
			  struct bt_gatt_subscribe_params *params)
{
	struct test_sub *sub = CONTAINER_OF(params, struct test_sub, params);

	ARG_UNUSED(conn);

	sub->subscribe_err = err;
	sub->subscribe_count++;
}

/* Subscribe with sub reset */
static void sub_start(struct test_sub *sub)
{
	*sub = (struct test_sub){
		.params = {
			.notify = sub_notify,
			.subscribe = sub_subscribe,
			.value_handle = VALUE_HANDLE,
			.ccc_handle = CCC_HANDLE,
			.value = BT_GATT_CCC_NOTIFY,
		},
	};
	zassert_ok(bt_gatt_subscribe(test_conn, &sub->params), "The subscription failed");
}

/* Subscribe, with the peer accepting it */
static void sub_establish(struct test_sub *sub)
{
	sub_start(sub);
	write_req_expect(BT_GATT_CCC_NOTIFY);
	write_rsp_recv();
	zassert_equal(sub->subscribe_count, 1U, "The subscription did not complete");
	zassert_equal(sub->subscribe_err, BT_ATT_ERR_SUCCESS, "The subscription got 0x%02x",
		      sub->subscribe_err);
	sub->subscribe_count = 0U;
}

/* The Host left the params alone once it had handed them back, which it did once */
static void sub_overwritten_expect(const struct test_sub *sub)
{
	const uint8_t *bytes = (const uint8_t *)&sub->params;

	zexpect_equal(sub->null_count, 1U, "%u NULL callbacks", sub->null_count);
	for (size_t i = 0U; i < sizeof(sub->params); i++) {
		zexpect_equal(bytes[i], sub->overwrite_value, "Byte %zu of the params is 0x%02x",
			      i, bytes[i]);
	}
}

static void *setup(void)
{
	static const struct fake_hci_cb cb = {
		.acl = acl_from_host,
	};

	fake_hci_cb_set(&cb);
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");

	return NULL;
}

static void teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(bt_disable(), "Disabling Bluetooth failed");
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	peer_mode = PEER_HOLD;
	write_req_count = 0U;
	smp_pdu_count = 0U;

	zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U),
		   "Advertising failed to start");
	fake_hci_le_conn_complete(TEST_CONN_HANDLE, BT_HCI_ROLE_PERIPHERAL, &peer_addr);
	zassert_ok(k_sem_take(&connected_sem, K_SECONDS(1)), "No connection");
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* The peer has no bond, so its subscriptions go with the connection */
	if (test_conn != NULL) {
		disconnect();
	}
}

ZTEST_SUITE(host_gatt_sub, NULL, setup, before, after, teardown);

/* The peer refuses the subscription before the thread that subscribed runs again */
static ZTEST(host_gatt_sub, test_subscribe_refused_before_return)
{
	static struct test_sub sub;

	peer_mode = PEER_REFUSE;
	sub_start(&sub);
	zexpect_equal(sub.subscribe_err, BT_ATT_ERR_WRITE_NOT_PERMITTED,
		      "The subscribe callback got 0x%02x", sub.subscribe_err);
	zexpect_equal(sub.null_count, 1U, "%u NULL callbacks", sub.null_count);

	notification_recv();
	zexpect_equal(sub.notify_count, 0U, "The refused subscription is still there");
}

/* The peer answers before the thread that unsubscribed runs again. The params are free for reuse
 * when the NULL callback runs.
 */
static ZTEST(host_gatt_sub, test_unsubscribe_reuse_in_callback)
{
	static struct test_sub sub;

	sub_establish(&sub);

	sub.resubscribe = true;
	peer_mode = PEER_ACCEPT;
	zassert_ok(bt_gatt_unsubscribe(test_conn, &sub.params), "The unsubscription failed");
	zexpect_equal(sub.null_count, 1U, "%u NULL callbacks", sub.null_count);
	zexpect_ok(sub.resubscribe_err, "Subscribing again returned %d", sub.resubscribe_err);

	notification_recv();
	zexpect_equal(sub.notify_count, 1U, "The new subscription is not there");
}

/* The peer refuses the unsubscription, which removes the subscription all the same */
static ZTEST(host_gatt_sub, test_unsubscribe_refused)
{
	static struct test_sub sub;

	sub_establish(&sub);

	zassert_ok(bt_gatt_unsubscribe(test_conn, &sub.params), "The unsubscription failed");
	write_req_expect(0x0000U);
	error_rsp_recv(BT_ATT_ERR_WRITE_NOT_PERMITTED);
	zexpect_equal(sub.null_count, 1U, "%u NULL callbacks", sub.null_count);
	zexpect_equal(sub.subscribe_count, 0U, "The subscribe callback was called");

	notification_recv();
	zexpect_equal(sub.notify_count, 0U, "The removed subscription was called");
}

/* The connection is lost before the peer has answered the unsubscription */
static ZTEST(host_gatt_sub, test_unsubscribe_disconnection)
{
	static struct test_sub sub;

	sub_establish(&sub);

	zassert_ok(bt_gatt_unsubscribe(test_conn, &sub.params), "The unsubscription failed");
	write_req_expect(0x0000U);
	disconnect();
	zexpect_equal(sub.null_count, 1U, "%u NULL callbacks", sub.null_count);
	zexpect_equal(sub.subscribe_count, 0U, "The subscribe callback was called");
}

static void write_done(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	ARGS_UNUSED(conn, err, params);
}

/* No ATT request is left for the unsubscription, and the thread of the notify callback does not
 * wait for one. The subscription stays as it was.
 */
static ZTEST(host_gatt_sub, test_unsubscribe_not_queued)
{
	static struct bt_gatt_write_params writes[CONFIG_BT_ATT_TX_COUNT];
	static const uint16_t data = 0xa5a5U;
	static struct test_sub sub;

	sub_establish(&sub);

	ARRAY_FOR_EACH_PTR(writes, write) {
		write->func = write_done;
		write->handle = VALUE_HANDLE;
		write->data = &data;
		write->length = sizeof(data);
		zassert_ok(bt_gatt_write(test_conn, write), "The write failed");
	}

	sub.notify_unsubscribes = &sub;
	notification_recv();
	zassert_equal(sub.unsubscribe_err, -ENOMEM, "The unsubscription returned %d",
		      sub.unsubscribe_err);
	zexpect_equal(sub.params.value, BT_GATT_CCC_NOTIFY, "The value became 0x%04x",
		      sub.params.value);

	notification_recv();
	zexpect_equal(sub.notify_count, 2U, "The subscription stopped");
	zexpect_equal(sub.null_count, 0U, "The params came back");
}

/* The notify callback unsubscribes the next subscription in the list, which hands its params back
 * at once, as the others still need the value. The Host goes on with the last one.
 */
static ZTEST(host_gatt_sub, test_notify_unsubscribes_next)
{
	static struct test_sub first;
	static struct test_sub next;
	static struct test_sub last;

	/* Each new subscription goes first in the list */
	sub_establish(&last);
	sub_start(&next);
	next.overwrite = true;
	next.overwrite_value = 0xffU;
	sub_start(&first);

	first.notify_unsubscribes = &next;
	notification_recv();
	zexpect_ok(first.unsubscribe_err, "The unsubscription returned %d", first.unsubscribe_err);
	sub_overwritten_expect(&next);
	zexpect_equal(last.notify_count, 1U, "The last subscription was not called");
}

/* The peer answers the subscription after the unpairing has handed the params back */
static ZTEST(host_gatt_sub, test_unpair_during_subscribe)
{
	static struct test_sub sub;

	sub_start(&sub);
	/* The response would clear a flag in the params */
	sub.overwrite = true;
	sub.overwrite_value = 0xffU;
	write_req_expect(BT_GATT_CCC_NOTIFY);

	zassert_ok(bt_unpair(BT_ID_DEFAULT, &peer_addr), "Unpairing failed");
	write_rsp_recv();
	disconnect();
	sub_overwritten_expect(&sub);
}

/* The peer wants the link encrypted for the subscription, and is unpaired while the Host waits for
 * that. The Host does not send the request again, which would encode it from the params.
 */
static ZTEST(host_gatt_sub, test_unpair_during_subscribe_retry)
{
	static struct test_sub sub;
	struct bt_hci_evt_encrypt_change *evt;
	struct net_buf *buf;

	sub_start(&sub);
	/* Encoding the request would set a flag in the params */
	sub.overwrite = true;
	sub.overwrite_value = 0x00U;
	write_req_expect(BT_GATT_CCC_NOTIFY);
	error_rsp_recv(BT_ATT_ERR_INSUFFICIENT_ENCRYPTION);
	zassert_equal(smp_pdu_count, 1U, "The Host did not ask for security");

	zassert_ok(bt_unpair(BT_ID_DEFAULT, &peer_addr), "Unpairing failed");

	buf = fake_hci_evt(BT_HCI_EVT_ENCRYPT_CHANGE, sizeof(*evt));
	evt = net_buf_add(buf, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	evt->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	evt->encrypt = 0x01U;
	fake_hci_recv(buf);
	disconnect();

	zexpect_equal(write_req_count, 0U, "The request was sent again");
	sub_overwritten_expect(&sub);
}

/* The NULL callback of the first subscription subscribes again while the peer is unpaired. Each
 * subscription gets one callback, and the new one stays.
 */
static ZTEST(host_gatt_sub, test_unpair_callback_resubscribes)
{
	static struct test_sub first;
	static struct test_sub last;

	/* Each new subscription goes first in the list */
	sub_establish(&last);
	sub_start(&first);

	first.resubscribe = true;
	zassert_ok(bt_unpair(BT_ID_DEFAULT, &peer_addr), "Unpairing failed");
	zexpect_equal(first.null_count, 1U, "%u NULL callbacks", first.null_count);
	zexpect_equal(last.null_count, 1U, "%u NULL callbacks", last.null_count);
	zexpect_ok(first.resubscribe_err, "Subscribing again returned %d", first.resubscribe_err);
	zexpect_equal(bt_gatt_resubscribe(BT_ID_DEFAULT, &peer_addr, &first.params), -EALREADY,
		      "The new subscription is gone");
}
