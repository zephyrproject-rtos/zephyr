/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <bstests.h>
#include <babblekit/testcase.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>

#include "host/att_internal.h"
#include "testlib/adv.h"
#include "testlib/conn.h"
#include "testlib/scan.h"

/* This test uses system asserts to fail tests. */
BUILD_ASSERT(IS_ENABLED(CONFIG_ASSERT));

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

#define UUID_1                                                                                     \
	BT_UUID_DECLARE_128(0xdb, 0x1f, 0xe2, 0x52, 0xf3, 0xc6, 0x43, 0x66, 0xb3, 0x92, 0x5d,      \
			    0xc6, 0xe7, 0xc9, 0x59, 0x9d)

#define UUID_2                                                                                     \
	BT_UUID_DECLARE_128(0x3f, 0xa4, 0x7f, 0x44, 0x2e, 0x2a, 0x43, 0x05, 0xab, 0x38, 0x07,      \
			    0x8d, 0x16, 0xbf, 0x99, 0xf1)

BT_GATT_SERVICE_DEFINE(svc, BT_GATT_PRIMARY_SERVICE(UUID_1),
		       BT_GATT_CHARACTERISTIC(UUID_2, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL,
					      NULL, NULL));

static atomic_t mtu_rsp_received;
static K_SEM_DEFINE(notify_sent_sem, 0, CONFIG_BT_ATT_TX_COUNT);

/* Set when the peripheral sends a request ahead of its MTU response */
static bool peer_req;
static atomic_t peer_req_done;

static uint8_t name_read(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
			 const void *data, uint16_t length)
{
	__ASSERT((err == 0U) && (data != NULL), "Read failed (err %u)", err);

	LOG_INF("Read completed");
	atomic_set(&peer_req_done, 1);

	return BT_GATT_ITER_STOP;
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	static const struct bt_uuid_16 name_uuid = BT_UUID_INIT_16(BT_UUID_GAP_DEVICE_NAME_VAL);
	static struct bt_gatt_read_params read_params = {
		.func = name_read,
		.by_uuid.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE,
		.by_uuid.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
		.by_uuid.uuid = &name_uuid.uuid,
	};

	if (peer_req) {
		/* The central has to respond to this while its notifications are held. */
		int read_err = bt_gatt_read(conn, &read_params);

		__ASSERT(read_err == 0, "Read failed (err %d)", read_err);
	}

	/* Delay the response until the central has queued its notifications. */
	k_sleep(K_SECONDS(1));
}

static struct bt_conn_cb conn_callbacks = {
	.connected = connected,
};

static void mtu_exchanged(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
	__ASSERT(err == 0U, "MTU exchange failed (err %u)", err);

	LOG_INF("MTU exchanged: %u", bt_gatt_get_mtu(conn));
	atomic_set(&mtu_rsp_received, 1);
}

static void notify_sent(struct bt_conn *conn, void *user_data)
{
	__ASSERT(atomic_get(&mtu_rsp_received) != 0,
		 "Notification sent before the Exchange MTU Response was received");

	LOG_INF("Notification sent");
	k_sem_give(&notify_sent_sem);
}

static void write_sent(struct bt_conn *conn, void *user_data)
{
	__ASSERT(atomic_get(&mtu_rsp_received) == 0, "Write waited for the MTU response");
	k_sem_give(user_data);
}

static void central(size_t count, bool send_write)
{
	static struct bt_gatt_exchange_params mtu_params = {
		.func = mtu_exchanged,
	};
	static const uint8_t value = 0x42;
	static K_SEM_DEFINE(write_done, 0, 1);
	struct bt_gatt_notify_params params = {
		.attr = &svc.attrs[1],
		.data = &value,
		.len = sizeof(value),
		.func = notify_sent,
	};
	struct bt_conn *conn = NULL;
	bt_addr_le_t adva;

	TEST_ASSERT_NO_MSG(bt_enable(NULL) == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_scan_find_name(&adva, "peripheral") == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_connect(&adva, &conn) == 0);

	TEST_ASSERT_NO_MSG(bt_gatt_exchange_mtu(conn, &mtu_params) == 0);

	for (size_t i = 0; i < count; i++) {
		TEST_ASSERT_NO_MSG(bt_gatt_notify_cb(conn, &params) == 0);
	}

	if (send_write) {
		uint16_t handle = bt_gatt_attr_get_handle(&svc.attrs[2]);

		TEST_ASSERT_NO_MSG(bt_gatt_write_without_response_cb(conn, handle, &value,
				   sizeof(value), false, write_sent, &write_done) == 0);
		TEST_ASSERT_NO_MSG(k_sem_take(&write_done, K_SECONDS(5)) == 0);
	}

	for (size_t i = 0; i < count; i++) {
		TEST_ASSERT_NO_MSG(k_sem_take(&notify_sent_sem, K_SECONDS(5)) == 0);
	}

	TEST_ASSERT_NO_MSG(bt_testlib_disconnect(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN) == 0);
	TEST_PASS("Notifications followed the MTU response");
}

static void mtu_notify_central(void)
{
	central(1U, false);
}

/* As many notifications as there are ATT buffers: the response to the request
 * of the peripheral needs one of them before the MTU response arrives.
 */
static void mtu_notify_peer_req_central(void)
{
	central(CONFIG_BT_ATT_TX_COUNT, false);
}

static void mtu_notify_write_central(void)
{
	central(1U, true);
}

static void mtu_notify_full_queue_central(void)
{
	central(CONFIG_BT_ATT_TX_COUNT - 1U, true);
}

static void single_notify_sent(struct bt_conn *conn, void *user_data)
{
	k_sem_give(user_data);
}

static void mtu_notify_no_exchange_central(void)
{
	struct bt_att_req *slots[CONFIG_BT_ATT_TX_COUNT];
	static K_SEM_DEFINE(sent, 0, 1);
	const uint8_t value = 0x42;
	struct bt_gatt_notify_params params = {
		.attr = &svc.attrs[1],
		.data = &value,
		.len = sizeof(value),
		.func = single_notify_sent,
		.user_data = &sent,
	};
	struct bt_conn *conn = NULL;
	bt_addr_le_t adva;

	TEST_ASSERT_NO_MSG(bt_enable(NULL) == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_scan_find_name(&adva, "peripheral") == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_connect(&adva, &conn) == 0);
	for (size_t i = 0; i < ARRAY_SIZE(slots); i++) {
		slots[i] = bt_att_req_alloc(K_NO_WAIT);
		TEST_ASSERT_NO_MSG(slots[i] != NULL);
	}

	TEST_ASSERT_NO_MSG(bt_gatt_notify_cb(conn, &params) == 0);
	TEST_ASSERT_NO_MSG(k_sem_take(&sent, K_SECONDS(5)) == 0);

	for (size_t i = 0; i < ARRAY_SIZE(slots); i++) {
		bt_att_req_free(slots[i]);
	}
	TEST_ASSERT_NO_MSG(bt_testlib_disconnect(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN) == 0);
	TEST_PASS("Single notification completed without a request slot");
}

static struct net_buf *create_batch(struct bt_conn *conn)
{
	const size_t entry_len = sizeof(struct bt_att_notify_mult) + sizeof(uint8_t);
	struct net_buf *buf = bt_att_create_pdu(conn, BT_ATT_OP_NOTIFY_MULT, 2U * entry_len);

	TEST_ASSERT_NO_MSG(buf != NULL);
	for (uint8_t value = 0U; value < 2U; value++) {
		net_buf_add_le16(buf, bt_gatt_attr_get_handle(&svc.attrs[2]));
		net_buf_add_le16(buf, sizeof(value));
		net_buf_add_u8(buf, value);
	}
	bt_att_set_tx_meta_data(buf, notify_sent, NULL, BT_ATT_CHAN_OPT_NONE);
	return buf;
}

static void check_free_slots(size_t count)
{
	struct bt_att_req *slots[CONFIG_BT_ATT_TX_COUNT];

	for (size_t i = 0; i < count; i++) {
		slots[i] = bt_att_req_alloc(K_NO_WAIT);
		TEST_ASSERT_NO_MSG(slots[i] != NULL);
	}
	TEST_ASSERT_NO_MSG(bt_att_req_alloc(K_NO_WAIT) == NULL);
	for (size_t i = 0; i < count; i++) {
		bt_att_req_free(slots[i]);
	}
}

static void mtu_notify_batch_central(void)
{
	static struct bt_gatt_exchange_params params = {.func = mtu_exchanged};
	struct bt_conn *conn = NULL;
	struct net_buf *before;
	struct net_buf *during;
	bt_addr_le_t adva;

	TEST_ASSERT_NO_MSG(bt_enable(NULL) == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_scan_find_name(&adva, "peripheral") == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_connect(&adva, &conn) == 0);

	before = create_batch(conn);
	check_free_slots(CONFIG_BT_ATT_TX_COUNT - 1U);
	TEST_ASSERT_NO_MSG(bt_gatt_exchange_mtu(conn, &params) == 0);
	TEST_ASSERT_NO_MSG(bt_att_send(conn, before) == 0);
	during = create_batch(conn);
	check_free_slots(CONFIG_BT_ATT_TX_COUNT - 3U);
	TEST_ASSERT_NO_MSG(bt_att_send(conn, during) == 0);
	for (size_t i = 0; i < 2U; i++) {
		TEST_ASSERT_NO_MSG(k_sem_take(&notify_sent_sem, K_SECONDS(5)) == 0);
	}

	TEST_ASSERT_NO_MSG(bt_testlib_disconnect(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN) == 0);
	TEST_PASS("Both batches completed after the MTU response");
}

static void notify_on_mtu_update(struct bt_conn *conn, uint16_t tx, uint16_t rx)
{
	const uint8_t value = 0x42;
	struct bt_gatt_notify_params params = {
		.attr = &svc.attrs[1],
		.data = &value,
		.len = sizeof(value),
		.func = single_notify_sent,
		.user_data = &notify_sent_sem,
	};

	TEST_ASSERT_NO_MSG(bt_gatt_notify_cb(conn, &params) == 0);
}

static void mtu_notify_updated_central(void)
{
	static struct bt_gatt_cb callbacks = {.att_mtu_updated = notify_on_mtu_update};
	static struct bt_gatt_exchange_params params = {.func = mtu_exchanged};
	struct bt_att_req *slots[CONFIG_BT_ATT_TX_COUNT];
	struct bt_conn *conn = NULL;
	bt_addr_le_t adva;

	TEST_ASSERT_NO_MSG(bt_enable(NULL) == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_scan_find_name(&adva, "peripheral") == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_connect(&adva, &conn) == 0);
	bt_gatt_cb_register(&callbacks);
	for (size_t i = 0; i + 1U < ARRAY_SIZE(slots); i++) {
		slots[i] = bt_att_req_alloc(K_NO_WAIT);
		TEST_ASSERT_NO_MSG(slots[i] != NULL);
	}
	TEST_ASSERT_NO_MSG(bt_gatt_exchange_mtu(conn, &params) == 0);
	TEST_ASSERT_NO_MSG(k_sem_take(&notify_sent_sem, K_SECONDS(5)) == 0);
	for (size_t i = 0; i + 1U < ARRAY_SIZE(slots); i++) {
		bt_att_req_free(slots[i]);
	}
	TEST_ASSERT_NO_MSG(bt_testlib_disconnect(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN) == 0);
	TEST_PASS("MTU update callback sent a notification without a request slot");
}

static atomic_t cancel_callbacks;

static void mtu_cancelled(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
	TEST_ASSERT_NO_MSG(err == BT_ATT_ERR_UNLIKELY);
	TEST_ASSERT_NO_MSG(atomic_inc(&cancel_callbacks) == 0);
}

static void mtu_cancel_central(void)
{
	static struct bt_gatt_exchange_params params = {.func = mtu_cancelled};
	struct bt_att_req *slots[CONFIG_BT_ATT_TX_COUNT];
	struct bt_conn *conn = NULL;
	bt_addr_le_t adva;

	TEST_ASSERT_NO_MSG(bt_enable(NULL) == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_scan_find_name(&adva, "peripheral") == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_connect(&adva, &conn) == 0);
	TEST_ASSERT_NO_MSG(bt_gatt_exchange_mtu(conn, &params) == 0);
	bt_gatt_cancel(conn, &params);
	TEST_ASSERT_NO_MSG(atomic_get(&cancel_callbacks) == 1);

	for (size_t i = 0; i < ARRAY_SIZE(slots) - 1U; i++) {
		slots[i] = bt_att_req_alloc(K_NO_WAIT);
		TEST_ASSERT_NO_MSG(slots[i] != NULL);
	}

	/* Only the response can release the last slot. */
	TEST_ASSERT_NO_MSG(bt_att_req_alloc(K_NO_WAIT) == NULL);
	slots[ARRAY_SIZE(slots) - 1U] = bt_att_req_alloc(K_SECONDS(5));
	TEST_ASSERT_NO_MSG(slots[ARRAY_SIZE(slots) - 1U] != NULL);

	for (size_t i = 0; i < ARRAY_SIZE(slots); i++) {
		bt_att_req_free(slots[i]);
	}
	TEST_ASSERT_NO_MSG(bt_testlib_disconnect(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN) == 0);
	TEST_PASS("Cancelled MTU request kept its slot until the response");
}

static void peripheral(void)
{
	struct bt_conn *conn = NULL;

	TEST_ASSERT_NO_MSG(bt_conn_cb_register(&conn_callbacks) == 0);
	TEST_ASSERT_NO_MSG(bt_enable(NULL) == 0);
	TEST_ASSERT_NO_MSG(bt_set_name("peripheral") == 0);
	TEST_ASSERT_NO_MSG(bt_testlib_adv_conn(&conn, BT_ID_DEFAULT, bt_get_name()) == 0);

	TEST_ASSERT_NO_MSG(bt_testlib_wait_disconnected(conn) == 0);
	bt_testlib_conn_unref(&conn);
	TEST_ASSERT_NO_MSG(!peer_req || (atomic_get(&peer_req_done) != 0));
	TEST_PASS("Peer disconnected");
}

static void mtu_notify_peripheral(void)
{
	peripheral();
}

static void mtu_notify_peer_req_peripheral(void)
{
	peer_req = true;
	peripheral();
}

static const struct bst_test_instance entrypoints[] = {
	{.test_id = "mtu_notify_central", .test_main_f = mtu_notify_central},
	{.test_id = "mtu_notify_peripheral", .test_main_f = mtu_notify_peripheral},
	{.test_id = "mtu_notify_no_exchange_central",
	 .test_main_f = mtu_notify_no_exchange_central},
	{.test_id = "mtu_notify_batch_central", .test_main_f = mtu_notify_batch_central},
	{.test_id = "mtu_notify_updated_central", .test_main_f = mtu_notify_updated_central},
	{.test_id = "mtu_cancel_central", .test_main_f = mtu_cancel_central},
	{.test_id = "mtu_notify_full_queue_central", .test_main_f = mtu_notify_full_queue_central},
	{.test_id = "mtu_notify_write_central", .test_main_f = mtu_notify_write_central},
	{.test_id = "mtu_notify_peer_req_central", .test_main_f = mtu_notify_peer_req_central},
	{.test_id = "mtu_notify_peer_req_peripheral",
	 .test_main_f = mtu_notify_peer_req_peripheral},
	BSTEST_END_MARKER,
};

static struct bst_test_list *install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, entrypoints);
}

bst_test_install_t test_installers[] = {install, NULL};

int main(void)
{
	bst_main();
	return 0;
}
