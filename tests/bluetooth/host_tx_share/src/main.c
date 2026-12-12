/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "host/att_internal.h"
#include "host/conn_internal.h"
#include "host/l2cap_internal.h"

#include <fake_hci.h>

/* The controller buffers, shared by both connections */
#define LE_ACL_MAX_NUM COND_CODE_1(CONFIG_TEST_SIX_BUFFERS, (6U), (1U))

#define TEST_CONN_NUM 2U
#define TEST_NOTIFY_NUM 6U
/* Notifications the first connection queues in the test with six buffers */
#define TEST_BURST_NUM 8U

BT_GATT_SERVICE_DEFINE(test_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff0)),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_16(0xfff1), BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
);

/* The handles of the notifications in the order the controller got them */
static uint16_t sent[TEST_BURST_NUM + 1U];
static atomic_t sent_num;
static atomic_t acl_unexpected;

static uint16_t conn_handle(size_t i)
{
	return (uint16_t)(i + 1U);
}

/* A data packet from the Host must carry a notification on one of the
 * connections
 */
static void acl_recv(uint16_t handle, uint8_t pb, struct net_buf *buf)
{
	uint16_t len;
	uint16_t cid;
	atomic_val_t n;

	ARG_UNUSED(pb);

	if (handle == 0U || handle > TEST_CONN_NUM || buf->len < BT_L2CAP_HDR_SIZE) {
		(void)atomic_inc(&acl_unexpected);
		return;
	}

	len = net_buf_pull_le16(buf);
	cid = net_buf_pull_le16(buf);

	if (len != buf->len || cid != BT_L2CAP_CID_ATT || buf->data[0] != BT_ATT_OP_NOTIFY) {
		(void)atomic_inc(&acl_unexpected);
		return;
	}

	n = atomic_inc(&sent_num);
	if (n < ARRAY_SIZE(sent)) {
		sent[n] = handle;
	} else {
		(void)atomic_inc(&acl_unexpected);
	}
}

static K_SEM_DEFINE(connected_sem, 0, 1);
static struct bt_conn *test_conn[TEST_CONN_NUM];

static void connected(struct bt_conn *conn, uint8_t err)
{
	struct bt_conn_info info;

	if (err != 0U || bt_conn_get_info(conn, &info) != 0 || info.id != BT_ID_DEFAULT ||
	    bt_conn_index(conn) >= TEST_CONN_NUM) {
		return;
	}

	test_conn[bt_conn_index(conn)] = bt_conn_ref(conn);
	k_sem_give(&connected_sem);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
};

static void connect_as_peripheral(size_t i)
{
	const bt_addr_le_t peer = {
		.type = BT_ADDR_LE_RANDOM,
		.a.val = { 0x01U, 0x02U, 0x03U, 0x04U, (uint8_t)i, 0xc6U },
	};
	struct bt_hci_evt_le_conn_complete *evt;
	struct net_buf *buf;

	zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U),
		   "Advertising failed to start");

	buf = fake_hci_le_meta_evt(BT_HCI_EVT_LE_CONN_COMPLETE, sizeof(*evt));
	evt = net_buf_add(buf, sizeof(*evt));
	(void)memset(evt, 0, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	evt->handle = sys_cpu_to_le16(conn_handle(i));
	evt->role = BT_HCI_ROLE_PERIPHERAL;
	bt_addr_le_copy(&evt->peer_addr, &peer);
	evt->interval = sys_cpu_to_le16(BT_GAP_INIT_CONN_INT_MIN);
	evt->supv_timeout = sys_cpu_to_le16(BT_GAP_MS_TO_CONN_TIMEOUT(4000U));
	fake_hci_recv(buf);

	zassert_ok(k_sem_take(&connected_sem, K_SECONDS(1)), "No connection %zu", i);
}

static int notify(struct bt_conn *conn)
{
	static const uint8_t value = 0x5aU;

	return bt_gatt_notify(conn, &test_svc.attrs[2], &value, sizeof(value));
}

static void wait_sent(size_t num)
{
	for (unsigned int i = 0U; i < 100U && atomic_get(&sent_num) < num; i++) {
		k_sleep(K_MSEC(10));
	}
}

static void *setup(void)
{
	static const struct fake_hci_cb cb = {
		.acl = acl_recv,
	};

	fake_hci.bd_addr = (bt_addr_t){.val = {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6}};
	fake_hci.le_acl_num = LE_ACL_MAX_NUM;
	fake_hci_cb_set(&cb);

	zassert_ok(bt_enable(NULL), "Bluetooth init failed");

	for (size_t i = 0U; i < TEST_CONN_NUM; i++) {
		connect_as_peripheral(i);
	}

	return NULL;
}

ZTEST_SUITE(host_tx_share, NULL, setup, NULL, NULL, NULL);

/* With a single controller buffer, a connection whose packets complete before
 * the next is sent must still let another connection send. The first connection
 * queues a burst, then the second one a single notification: it goes out before
 * the burst is done.
 */
static ZTEST(host_tx_share, test_one_buffer_two_connections)
{
	const size_t total = TEST_NOTIFY_NUM + 1U;
	int pos = -1;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_SIX_BUFFERS);

	/* Queue everything before the TX processor looks at the list */
	k_sched_lock();
	for (size_t i = 0U; i < TEST_NOTIFY_NUM; i++) {
		zassert_ok(notify(test_conn[0]), "Notification %zu failed", i);
	}
	zassert_ok(notify(test_conn[1]), "Notification on the second connection failed");
	k_sched_unlock();

	wait_sent(total);

	zassert_equal(atomic_get(&sent_num), total, "The controller got %ld of %zu",
		      atomic_get(&sent_num), total);
	zassert_equal(atomic_get(&acl_unexpected), 0, "The controller got %ld unexpected packets",
		      atomic_get(&acl_unexpected));

	for (size_t i = 0U; i < total; i++) {
		if (sent[i] == conn_handle(1U)) {
			pos = (int)i;
			break;
		}
	}

	/* The first connection may send once before the second one is served */
	zassert_true(pos >= 0 && pos <= 1, "The second connection sent as packet %d of %zu",
		     pos, total);
}

/* With six controller buffers, a connection that holds all of them while the
 * other one is idle must leave the next freed buffer to the other one once it
 * has data. The first connection is over its share of 3, the second is not.
 */
static ZTEST(host_tx_share, test_freed_buffer_to_connection_below_share)
{
	const size_t total = TEST_BURST_NUM + 1U;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_SIX_BUFFERS);

	fake_hci_acl_hold();

	k_sched_lock();
	for (size_t i = 0U; i < TEST_BURST_NUM; i++) {
		zassert_ok(notify(test_conn[0]), "Notification %zu failed", i);
	}
	k_sched_unlock();

	/* The first connection takes every buffer */
	wait_sent(LE_ACL_MAX_NUM);
	zassert_equal(atomic_get(&sent_num), LE_ACL_MAX_NUM, "The controller got %ld of %u",
		      atomic_get(&sent_num), LE_ACL_MAX_NUM);

	zassert_ok(notify(test_conn[1]), "Notification on the second connection failed");

	/* Nothing goes out until a buffer is freed */
	k_sleep(K_MSEC(50));
	zassert_equal(atomic_get(&sent_num), LE_ACL_MAX_NUM, "The controller got %ld of %u",
		      atomic_get(&sent_num), LE_ACL_MAX_NUM);

	/* Free one buffer of the first connection: it goes to the second one */
	fake_hci_acl_complete(conn_handle(0U), 1U);

	wait_sent(LE_ACL_MAX_NUM + 1U);
	zassert_equal(atomic_get(&sent_num), LE_ACL_MAX_NUM + 1U, "The controller got %ld of %u",
		      atomic_get(&sent_num), LE_ACL_MAX_NUM + 1U);
	zassert_equal(sent[LE_ACL_MAX_NUM], conn_handle(1U),
		      "The freed buffer went to connection %u", sent[LE_ACL_MAX_NUM]);

	/* Let the rest of the burst go out */
	fake_hci_acl_release();
	wait_sent(total);

	zassert_equal(atomic_get(&sent_num), total, "The controller got %ld of %zu",
		      atomic_get(&sent_num), total);
	zassert_equal(atomic_get(&acl_unexpected), 0, "The controller got %ld unexpected packets",
		      atomic_get(&acl_unexpected));
}
