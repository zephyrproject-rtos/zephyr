/* Copyright (c) 2023 Codecoup
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

#include "../common_defs.h"

#include <testlib/conn.h>
#include "testlib/scan.h"
#include "testlib/security.h"

#include "babblekit/testcase.h"
#include "babblekit/flags.h"

LOG_MODULE_REGISTER(client, LOG_LEVEL_DBG);

DEFINE_FLAG_STATIC(flag_attr_read_success);

static uint8_t gatt_attr_read_cb(struct bt_conn *conn, uint8_t att_err,
				 struct bt_gatt_read_params *params, const void *data, uint16_t len)
{
	__ASSERT_NO_MSG(!att_err);

	SET_FLAG(flag_attr_read_success);

	return BT_GATT_ITER_STOP;
}

static struct bt_gatt_read_params read_params;

static void gatt_attr_read(struct bt_conn *conn, bt_gatt_read_func_t func)
{
	static struct bt_uuid_128 uuid;
	int err;

	memset(&read_params, 0, sizeof(read_params));
	read_params.func = func;
	read_params.by_uuid.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	read_params.by_uuid.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	memcpy(&uuid.uuid, TEST_CHRC_UUID, sizeof(uuid));
	read_params.by_uuid.uuid = &uuid.uuid;

	err = bt_gatt_read(conn, &read_params);
	__ASSERT_NO_MSG(!err);
}

DEFINE_FLAG(flag_conn_encrypted);

static void security_changed_cb(struct bt_conn *conn, bt_security_t level,
				enum bt_security_err err)
{
	if (err != BT_SECURITY_ERR_SUCCESS || level < BT_SECURITY_L2) {
		return;
	}

	SET_FLAG(flag_conn_encrypted);
}

static struct bt_conn_cb conn_cb = {
	.security_changed = security_changed_cb,
};

static void test_client(void)
{
	struct bt_conn *conn = NULL;
	bt_addr_le_t scan_result;
	int err;

	err = bt_enable(NULL);
	__ASSERT_NO_MSG(!err);

	bt_conn_cb_register(&conn_cb);

	err = bt_testlib_scan_find_name(&scan_result, "d1");
	__ASSERT_NO_MSG(!err);

	err = bt_testlib_connect(&scan_result, &conn);
	__ASSERT_NO_MSG(!err);

	/* Read characteristic value that requires encryption */
	gatt_attr_read(conn, gatt_attr_read_cb);

	/* Expect link encryption  */
	WAIT_FOR_FLAG(flag_conn_encrypted);

	/* Wait for successful Read Response */
	WAIT_FOR_FLAG(flag_attr_read_success);

	err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	__ASSERT_NO_MSG(!err);

	bt_conn_drop(&conn);

	TEST_PASS("PASS");
}

DEFINE_FLAG(flag_pairing_in_progress);

static void auth_cancel_cb(struct bt_conn *conn)
{

}

static void auth_pairing_confirm_cb(struct bt_conn *conn)
{
	SET_FLAG(flag_pairing_in_progress);
}

static struct bt_conn_auth_cb auth_cb = {
	.cancel = auth_cancel_cb,
	.pairing_confirm = auth_pairing_confirm_cb,
};

static void test_client_security_request(void)
{
	struct bt_conn *conn = NULL;
	bt_addr_le_t scan_result;
	int err;

	err = bt_enable(NULL);
	__ASSERT_NO_MSG(!err);

	bt_conn_cb_register(&conn_cb);

	err = bt_conn_auth_cb_register(&auth_cb);
	__ASSERT_NO_MSG(!err);

	err = bt_testlib_scan_find_name(&scan_result, "d1");
	__ASSERT_NO_MSG(!err);

	err = bt_testlib_connect(&scan_result, &conn);
	__ASSERT_NO_MSG(!err);

	/* Wait for peripheral to initaiate pairing */
	WAIT_FOR_FLAG(flag_pairing_in_progress);

	/* Read characteristic value that requires encryption */
	gatt_attr_read(conn, gatt_attr_read_cb);

	/* Accept pairing */
	err = bt_conn_auth_pairing_confirm(conn);
	__ASSERT_NO_MSG(!err);

	/* Expect link encryption  */
	WAIT_FOR_FLAG(flag_conn_encrypted);

	/* Wait for successful Read Response */
	WAIT_FOR_FLAG(flag_attr_read_success);

	err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	__ASSERT_NO_MSG(!err);

	bt_conn_drop(&conn);

	TEST_PASS("PASS");
}

DEFINE_FLAG_STATIC(flag_attr_read_cancelled);

static uint8_t gatt_attr_read_cancelled_cb(struct bt_conn *conn, uint8_t att_err,
					   struct bt_gatt_read_params *params, const void *data,
					   uint16_t len)
{
	TEST_ASSERT(att_err == BT_ATT_ERR_UNLIKELY, "Unexpected ATT error 0x%02x", att_err);

	SET_FLAG(flag_attr_read_cancelled);

	return BT_GATT_ITER_STOP;
}

static void test_client_cancel_retrying(void)
{
	struct bt_conn *conn = NULL;
	bt_addr_le_t scan_result;
	int err;

	err = bt_enable(NULL);
	__ASSERT_NO_MSG(!err);

	bt_conn_cb_register(&conn_cb);

	err = bt_testlib_scan_find_name(&scan_result, "d1");
	__ASSERT_NO_MSG(!err);

	err = bt_testlib_connect(&scan_result, &conn);
	__ASSERT_NO_MSG(!err);

	/* The read is rejected for insufficient security and the host starts
	 * pairing to retry it. The server holds that pairing for several
	 * seconds, so after a short wait the request is parked on the bearer
	 * waiting for its retry.
	 */
	gatt_attr_read(conn, gatt_attr_read_cancelled_cb);
	k_sleep(K_SECONDS(1));

	bt_gatt_cancel(conn, &read_params);
	WAIT_FOR_FLAG(flag_attr_read_cancelled);

	WAIT_FOR_FLAG(flag_conn_encrypted);

	/* The bearer must be free again: a new request has to complete
	 * instead of queueing behind the cancelled one indefinitely.
	 */
	gatt_attr_read(conn, gatt_attr_read_cb);
	WAIT_FOR_FLAG(flag_attr_read_success);

	err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	__ASSERT_NO_MSG(!err);

	bt_conn_drop(&conn);

	TEST_PASS("PASS");
}

static void cancel_read_cb(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	/* The host has resent the read before calling this callback, so the
	 * cancel finds it resent with its response still due.
	 */
	bt_gatt_cancel(conn, &read_params);
}

DEFINE_FLAG_STATIC(flag_name_read);

static uint8_t gatt_name_read_cb(struct bt_conn *conn, uint8_t att_err,
				 struct bt_gatt_read_params *params, const void *data, uint16_t len)
{
	/* The response to the cancelled read would carry the empty value of
	 * the test characteristic instead of the name set by the server.
	 */
	TEST_ASSERT(att_err == BT_ATT_ERR_SUCCESS, "Unexpected ATT error 0x%02x", att_err);
	TEST_ASSERT(len == strlen("d1") && memcmp(data, "d1", len) == 0, "Unexpected value");

	SET_FLAG(flag_name_read);

	return BT_GATT_ITER_STOP;
}

static void test_client_cancel_resent(void)
{
	static const struct bt_uuid_16 name_uuid = BT_UUID_INIT_16(BT_UUID_GAP_DEVICE_NAME_VAL);
	static struct bt_gatt_read_params name_params = {
		.func = gatt_name_read_cb,
		.by_uuid.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE,
		.by_uuid.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
		.by_uuid.uuid = &name_uuid.uuid,
	};
	static struct bt_conn_cb cancel_cb = {
		.security_changed = cancel_read_cb,
	};
	struct bt_conn *conn = NULL;
	bt_addr_le_t scan_result;
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (err %d)", err);

	err = bt_conn_cb_register(&cancel_cb);
	TEST_ASSERT(err == 0, "bt_conn_cb_register failed (err %d)", err);

	err = bt_testlib_scan_find_name(&scan_result, "d1");
	TEST_ASSERT(err == 0, "Scan failed (err %d)", err);

	err = bt_testlib_connect(&scan_result, &conn);
	TEST_ASSERT(err == 0, "Connect failed (err %d)", err);

	/* The read is rejected for insufficient security, and
	 * cancel_read_cb() cancels it once pairing has completed.
	 */
	gatt_attr_read(conn, gatt_attr_read_cancelled_cb);
	WAIT_FOR_FLAG(flag_attr_read_cancelled);

	/* The response to the cancelled read must not complete this one */
	err = bt_gatt_read(conn, &name_params);
	TEST_ASSERT(err == 0, "bt_gatt_read failed (err %d)", err);
	WAIT_FOR_FLAG(flag_name_read);

	err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	TEST_ASSERT(err == 0, "Disconnect failed (err %d)", err);

	bt_conn_drop(&conn);

	TEST_PASS("PASS");
}

static const struct bst_test_instance client_tests[] = {
	{
		.test_id = "test_client",
		.test_main_f = test_client,
	},
	{
		.test_id = "test_client_security_request",
		.test_main_f = test_client_security_request,
	},
	{
		.test_id = "test_client_cancel_retrying",
		.test_main_f = test_client_cancel_retrying,
	},
	{
		.test_id = "test_client_cancel_resent",
		.test_main_f = test_client_cancel_resent,
	},
	BSTEST_END_MARKER,
};

static struct bst_test_list *client_tests_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, client_tests);
};

bst_test_install_t test_installers[] = {
	client_tests_install,
	NULL
};

int main(void)
{
	bst_main();

	return 0;
}
