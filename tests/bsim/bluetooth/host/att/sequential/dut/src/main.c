/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/conn.h>

#include "babblekit/testcase.h"
#include "babblekit/flags.h"

#include "common_defs.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dut, LOG_LEVEL_INF);

DEFINE_FLAG_STATIC(is_connected);
DEFINE_FLAG_STATIC(is_subscribed);
DEFINE_FLAG_STATIC(flag_data_length_updated);
DEFINE_FLAG_STATIC(flag_long_write_done);
DEFINE_FLAG_STATIC(flag_read_done);

static atomic_t nwrites;
static atomic_t indications;
static atomic_t notifications;

/* Defined in conn.c */
extern void bt_conn_suspend_tx(bool suspend);

static struct bt_conn *dconn;

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
	if (conn_err) {
		TEST_FAIL("Failed to connect to %s (%u)", bt_conn_dst_str(conn), conn_err);
		return;
	}

	LOG_DBG("%s", bt_conn_dst_str(conn));

	dconn = bt_conn_ref(conn);
	SET_FLAG(is_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_DBG("%p %s (reason 0x%02x)", conn, bt_conn_dst_str(conn), reason);

	bt_conn_drop(&dconn);
	UNSET_FLAG(is_connected);
}

static void data_len_updated(struct bt_conn *conn,
			     struct bt_conn_le_data_len_info *info)
{
	LOG_DBG("Data length updated: TX %d RX %d",
		info->tx_max_len,
		info->rx_max_len);
	SET_FLAG(flag_data_length_updated);
}

static void do_dlu(void)
{
	int err;
	struct bt_conn_le_data_len_param param;

	param.tx_max_len = CONFIG_BT_CTLR_DATA_LENGTH_MAX;
	param.tx_max_time = 2500;

	err = bt_conn_le_data_len_update(dconn, &param);
	TEST_ASSERT(err == 0, "Can't update data length (err %d)", err);

	WAIT_FOR_FLAG(flag_data_length_updated);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.le_data_len_updated = data_len_updated,
};

static void device_found(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
			 struct net_buf_simple *ad)
{
	struct bt_le_conn_param *param;
	struct bt_conn *conn = NULL;
	int err;

	err = bt_le_scan_stop();
	if (err) {
		TEST_FAIL("Stop LE scan failed (err %d)", err);
		return;
	}

	LOG_DBG("Connecting to %s", bt_addr_le_str(addr));

	param = BT_LE_CONN_PARAM_DEFAULT;
	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, param, &conn);
	if (err) {
		TEST_FAIL("Create conn failed (err %d)", err);
		return;
	}
}

static void connect(void)
{
	int err;
	struct bt_le_scan_param scan_param = {
		.type = BT_LE_SCAN_TYPE_ACTIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_WINDOW,
	};

	UNSET_FLAG(is_connected);

	err = bt_le_scan_start(&scan_param, device_found);
	TEST_ASSERT(!err, "Scanning failed to start (err %d)", err);

	LOG_DBG("Central initiating connection...");
	WAIT_FOR_FLAG(is_connected);
	LOG_INF("Connected as central");

	/* No security support on the tinyhost unfortunately */
}

static ssize_t written_to(struct bt_conn *conn,
			  const struct bt_gatt_attr *attr,
			  const void *buf,
			  uint16_t len,
			  uint16_t offset,
			  uint8_t flags)
{
	LOG_INF("written to: handle 0x%x len %d flags 0x%x",
		attr->handle,
		len,
		flags);

	LOG_HEXDUMP_DBG(buf, len, "Write data");

	if (atomic_get(&nwrites) == 0) {
		/* Suspend on the first write, which is an ATT Request */
		LOG_INF("suspending HCI TX thread");
		bt_conn_suspend_tx(true);
	}

	atomic_inc(&nwrites);

	return len;
}

#define test_service_uuid                                                                          \
	BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xf0debc9a, 0x7856, 0x3412, 0x7856, 0x341278563412))
#define test_characteristic_uuid                                                                   \
	BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xf2debc9a, 0x7856, 0x3412, 0x7856, 0x341278563412))

BT_GATT_SERVICE_DEFINE(test_gatt_service, BT_GATT_PRIMARY_SERVICE(test_service_uuid),
		       BT_GATT_CHARACTERISTIC(test_characteristic_uuid,
					      (BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE |
					       BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE),
					      BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
					      NULL, written_to, NULL),
		       BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),);

static uint8_t notified(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			const void *data, uint16_t length)
{
	static uint8_t notification[] = NOTIFICATION_PAYLOAD;
	static uint8_t indication[] = INDICATION_PAYLOAD;
	bool is_nfy;

	TEST_ASSERT(length >= sizeof(indication), "Unexpected data");
	TEST_ASSERT(length <= sizeof(notification), "Unexpected data");

	LOG_HEXDUMP_DBG(data, length, "HVx data");

	is_nfy = memcmp(data, notification, length) == 0;

	LOG_INF("%s from 0x%x", is_nfy ? "notified" : "indicated",
		params->value_handle);

	if (is_nfy) {
		atomic_inc(&notifications);
	} else {
		atomic_inc(&indications);
	}

	return BT_GATT_ITER_CONTINUE;
}

static void subscribed(struct bt_conn *conn,
		       uint8_t err,
		       struct bt_gatt_subscribe_params *params)
{
	TEST_ASSERT(!err, "Subscribe failed (err %d)", err);

	TEST_ASSERT(params, "params is NULL");

	SET_FLAG(is_subscribed);
	/* spoiler: tester doesn't really have attributes */
	LOG_INF("Subscribed to Tester attribute");
}

void subscribe(void)
{
	int err;

	/* Handle values don't matter, as long as they match on the tester */
	static struct bt_gatt_subscribe_params params = {
		.notify = notified,
		.subscribe = subscribed,
		.value = BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE,
		.value_handle = HVX_HANDLE,
		.ccc_handle = (HVX_HANDLE + 1),
	};

	err = bt_gatt_subscribe(dconn, &params);
	TEST_ASSERT(!err, "Subscribe failed (err %d)", err);

	WAIT_FOR_FLAG(is_subscribed);
}

static void send_write_handle(void)
{
	int err;
	uint16_t handle;
	uint8_t data[sizeof(handle)];
	const struct bt_gatt_attr *attr = &test_gatt_service.attrs[2];

	/* Inform tester which handle it should write to */
	handle = bt_gatt_attr_get_handle(attr);
	sys_put_le16(handle, data);

	err = bt_gatt_notify(dconn, attr, data, sizeof(data));
	TEST_ASSERT(!err, "Failed to transmit handle for write (err %d)", err);
}

void test_procedure_0(void)
{
	LOG_DBG("Test start: ATT sequential protocol");
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Can't enable Bluetooth (err %d)", err);
	LOG_DBG("Central: Bluetooth initialized.");

	/* Test purpose:
	 * Test Spec V.3 P.F 3.3.2 Sequential protocol
	 *
	 * Verify that a Zephyr host server/client combo can process
	 * concurrently: one Request, one Indication, multiple
	 * Notifications and multiple Commands.
	 *
	 * To do this, the application on the DUT will purposefully stall the
	 * HCI TX thread, ensuring that the responses are not sent until the
	 * tester has finished sending everything.
	 *
	 * Test procedure:
	 *
	 * [setup]
	 * - connect ACL
	 * - update data length (tinyhost doesn't have recombination)
	 * - dut: subscribe to INDICATE and NOTIFY on tester CHRC
	 * - dut: send a handle the tester can write to
	 *
	 * [proc]
	 * - tester: send one ATT write request
	 * - tester: send one ATT indication
	 * - tester: send two ATT notifications
	 * - tester: send two ATT commands
	 *
	 * - dut: handle the REQuest, build & put the RSP PDU on the HCI TX queue
	 * - dut: suspend the HCI TX thread
	 * - dut: handle the INDication
	 * - dut: handle the notifications
	 * - dut: handle the (write) commands
	 * - dut: resume the TX thread after a short while
	 *
	 * [verdict]
	 * - all procedures complete successfully, no buffer allocation failures
	 *   or timeouts.
	 */
	connect();
	subscribe();

	do_dlu();

	send_write_handle();

	WAIT_FOR_VAL(indications, 1);
	WAIT_FOR_VAL(notifications, 2);
	/* One REQ, two CMDs */
	WAIT_FOR_VAL(nwrites, 3);

	/* Send RSP to LL */
	bt_conn_suspend_tx(false);

	TEST_PASS("DUT done");
}

static uint8_t long_write_err;

static void long_write_done(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	long_write_err = err;
	SET_FLAG(flag_long_write_done);
}

static void long_write(uint16_t offset, const uint8_t *data, uint16_t length)
{
	static struct bt_gatt_write_params params;
	int err;

	params.func = long_write_done;
	params.handle = LONG_WRITE_HANDLE;
	params.offset = offset;
	params.data = data;
	params.length = length;

	UNSET_FLAG(flag_long_write_done);

	err = bt_gatt_write(dconn, &params);
	TEST_ASSERT(err == 0, "Failed to start the long write (err %d)", err);

	WAIT_FOR_FLAG(flag_long_write_done);
	TEST_ASSERT(long_write_err == BT_ATT_ERR_INVALID_PDU,
		    "Long write reported 0x%02x, want a cancelled write (0x%02x)", long_write_err,
		    BT_ATT_ERR_INVALID_PDU);
}

void test_procedure_1(void)
{
	/* More than one Prepare Write Request with the default ATT_MTU of 23 */
	static uint8_t value[40];
	int err;

	for (size_t i = 0U; i < sizeof(value); i++) {
		value[i] = (uint8_t)i;
	}

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Can't enable Bluetooth (err %d)", err);

	/* Test purpose:
	 * Core v7.0 Vol 3 Part G 4.9.4 Write Long Characteristic Value
	 *
	 * 4.9.4 does not require the client to verify the Prepare Write
	 * Response, but the Host does, as 4.9.5 Reliable Writes requires. On a
	 * value it did not send, it cancels the write; verify the application
	 * is then told the write failed.
	 *
	 * Test procedure:
	 * - dut: long write; tester: echo with a wrong value, expect a cancel
	 * - dut: write at an offset; tester: echo one octet more than sent,
	 *   expect a cancel
	 *
	 * [verdict]
	 * - both writes report an error to the application
	 */
	connect();

	long_write(0U, value, sizeof(value));
	long_write(1U, value, 4U);

	TEST_PASS("DUT done");
}

static uint8_t read_by_uuid_err;

static uint8_t read_by_uuid_done(struct bt_conn *conn, uint8_t err,
				 struct bt_gatt_read_params *params,
				 const void *data, uint16_t length)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);
	ARG_UNUSED(data);
	ARG_UNUSED(length);

	read_by_uuid_err = err;
	SET_FLAG(flag_read_done);

	return BT_GATT_ITER_STOP;
}

void test_procedure_2(void)
{
	static const struct bt_uuid_16 uuid = BT_UUID_INIT_16(0x2a00);
	static struct bt_gatt_read_params params;
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Can't enable Bluetooth (err %d)", err);

	/* Test purpose:
	 * Core v7.0 Vol 3 Part G 4.8.3 Read Using Characteristic UUID
	 *
	 * A response entry whose handle is 0x0000 is invalid. The read must
	 * still be completed with an error, as the API promises a callback for
	 * every accepted request, rather than being dropped silently.
	 *
	 * Test procedure:
	 * - dut: read by UUID; tester: reply with an entry carrying handle 0
	 *
	 * [verdict]
	 * - the read callback receives BT_ATT_ERR_INVALID_PDU
	 */
	connect();

	params.func = read_by_uuid_done;
	params.handle_count = 0U;
	params.by_uuid.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	params.by_uuid.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	params.by_uuid.uuid = &uuid.uuid;

	UNSET_FLAG(flag_read_done);
	err = bt_gatt_read(dconn, &params);
	TEST_ASSERT(err == 0, "Failed to start the read (err %d)", err);

	WAIT_FOR_FLAG(flag_read_done);
	TEST_ASSERT(read_by_uuid_err == BT_ATT_ERR_INVALID_PDU,
		    "Read reported 0x%02x, want 0x%02x", read_by_uuid_err,
		    BT_ATT_ERR_INVALID_PDU);

	TEST_PASS("DUT done");
}

static struct bt_gatt_subscribe_params covered_a;
static struct bt_gatt_subscribe_params covered_b;
static atomic_t covered_a_calls;
static atomic_t covered_b_calls;
static atomic_t covered_a_notify_null;
static atomic_t covered_b_notify_null;
static atomic_t covered_order;
static atomic_t covered_a_order;
static atomic_t covered_b_order;
static uint8_t covered_a_err;
static uint8_t covered_b_err;

static uint8_t covered_notify_a(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
				const void *data, uint16_t length)
{
	if (data == NULL) {
		atomic_inc(&covered_a_notify_null);
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t covered_notify_b(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
				const void *data, uint16_t length)
{
	if (data == NULL) {
		atomic_inc(&covered_b_notify_null);
	}

	return BT_GATT_ITER_CONTINUE;
}

static void covered_sub_a(struct bt_conn *conn, uint8_t err,
			  struct bt_gatt_subscribe_params *params)
{
	covered_a_err = err;
	atomic_inc(&covered_order);
	atomic_set(&covered_a_order, atomic_get(&covered_order));
	atomic_inc(&covered_a_calls);
}

static void covered_sub_b(struct bt_conn *conn, uint8_t err,
			  struct bt_gatt_subscribe_params *params)
{
	covered_b_err = err;
	atomic_inc(&covered_order);
	atomic_set(&covered_b_order, atomic_get(&covered_order));
	atomic_inc(&covered_b_calls);
}

static void covered_params_init(struct bt_gatt_subscribe_params *params,
				bt_gatt_notify_func_t notify,
				bt_gatt_subscribe_func_t subscribe,
				uint16_t value)
{
	memset(params, 0, sizeof(*params));
	params->notify = notify;
	params->subscribe = subscribe;
	params->value = value;
	params->value_handle = HVX_HANDLE;
	params->ccc_handle = HVX_HANDLE + 1U;
}

static void covered_subscribe(void)
{
	int err;

	covered_params_init(&covered_a, covered_notify_a, covered_sub_a,
			    BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE);
	covered_params_init(&covered_b, covered_notify_b, covered_sub_b,
			    BT_GATT_CCC_NOTIFY);

	err = bt_gatt_subscribe(dconn, &covered_a);
	TEST_ASSERT(err == 0, "Failed to subscribe A (err %d)", err);

	err = bt_gatt_subscribe(dconn, &covered_b);
	TEST_ASSERT(err == 0, "Failed to subscribe B (err %d)", err);
}

void test_procedure_3(void)
{
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Can't enable Bluetooth (err %d)", err);

	/* Test purpose:
	 * A subscription covered by another whose CCC write is still pending
	 * must wait for that write's outcome.
	 *
	 * [verdict]
	 * - the covering subscription completes first, both with success
	 */
	connect();

	covered_subscribe();

	/* B is covered by A's pending CCC write: no completion yet */
	TEST_ASSERT(atomic_get(&covered_b_calls) == 0,
		    "Covered subscription completed before the covering write resolved");

	WAIT_FOR_VAL(covered_a_calls, 1);
	WAIT_FOR_VAL(covered_b_calls, 1);

	TEST_ASSERT(covered_a_err == 0, "Subscribe A failed (err 0x%02x)", covered_a_err);
	TEST_ASSERT(covered_b_err == 0, "Subscribe B failed (err 0x%02x)", covered_b_err);
	TEST_ASSERT(atomic_get(&covered_a_order) < atomic_get(&covered_b_order),
		    "Covered subscription completed before the covering one");

	TEST_PASS("DUT done");
}

void test_procedure_4(void)
{
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Can't enable Bluetooth (err %d)", err);

	/* Test purpose:
	 * When the covering CCC write is rejected, the covered subscription
	 * issues its own CCC write, whose outcome completes it.
	 *
	 * [verdict]
	 * - A is completed with the server's error and handed back
	 * - B sends its own CCC write and is completed with success
	 */
	connect();

	covered_subscribe();

	WAIT_FOR_VAL(covered_a_calls, 1);
	WAIT_FOR_VAL(covered_b_calls, 1);

	TEST_ASSERT(covered_a_err == BT_ATT_ERR_WRITE_NOT_PERMITTED,
		    "Subscribe A reported 0x%02x", covered_a_err);
	TEST_ASSERT(covered_b_err == 0, "Subscribe B failed (err 0x%02x)", covered_b_err);
	TEST_ASSERT(atomic_get(&covered_a_order) < atomic_get(&covered_b_order),
		    "Covered subscription completed before the covering one");

	WAIT_FOR_VAL(covered_a_notify_null, 1);
	TEST_ASSERT(atomic_get(&covered_b_notify_null) == 0,
		    "B was handed back after a successful subscribe");

	TEST_PASS("DUT done");
}

void test_procedure_5(void)
{
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Can't enable Bluetooth (err %d)", err);

	/* Test purpose:
	 * Unsubscribing the covering subscription while its CCC write is in
	 * flight cancels that write; the covered subscription writes its own
	 * CCC value.
	 *
	 * [verdict]
	 * - A is handed back by the unsubscription, its subscribe never completes
	 * - B sends its own CCC write and is completed with success
	 */
	connect();

	covered_subscribe();

	err = bt_gatt_unsubscribe(dconn, &covered_a);
	TEST_ASSERT(err == 0, "Failed to unsubscribe A (err %d)", err);

	WAIT_FOR_VAL(covered_a_notify_null, 1);
	WAIT_FOR_VAL(covered_b_calls, 1);

	TEST_ASSERT(atomic_get(&covered_a_calls) == 0,
		    "A's subscribe completed after it was unsubscribed");
	TEST_ASSERT(covered_b_err == 0, "Subscribe B failed (err 0x%02x)", covered_b_err);

	TEST_PASS("DUT done");
}

static const struct bst_test_instance test_to_add[] = {
	{
		.test_id = "dut",
		.test_main_f = test_procedure_0,
	},
	{
		.test_id = "dut_long_write_echo",
		.test_main_f = test_procedure_1,
	},
	{
		.test_id = "dut_read_by_uuid_invalid_handle",
		.test_main_f = test_procedure_2,
	},
	{
		.test_id = "dut_covered_subscribe_pending",
		.test_main_f = test_procedure_3,
	},
	{
		.test_id = "dut_covered_subscribe_rejected",
		.test_main_f = test_procedure_4,
	},
	{
		.test_id = "dut_covered_subscribe_unsub",
		.test_main_f = test_procedure_5,
	},
	BSTEST_END_MARKER,
};

static struct bst_test_list *install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_to_add);
};

bst_test_install_t test_installers[] = {install, NULL};

int main(void)
{
	bst_main();

	return 0;
}
