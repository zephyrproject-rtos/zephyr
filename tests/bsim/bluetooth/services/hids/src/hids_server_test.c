/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* HID Service server, in the HID Device role of the HID over GATT Profile.
 * The composition of the role belongs to the application, so this test does
 * the part the service needs: it registers the HID Service and requests
 * security on every connection.
 *
 * Every step is acknowledged over the sync channel before the client moves on,
 * so that a Host operation cannot land while its flag is being cleared. A second
 * Host connects once, while the first one has Boot Protocol Mode and Suspend
 * set, to show that the state is kept per connection. The sync channel only
 * links devices 0 and 1, so the second Host is driven through its connection.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/services/hids.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/types.h>

#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"
#include "bstests.h"

#include "common.h"

DEFINE_FLAG_STATIC(flag_connected);
DEFINE_FLAG_STATIC(flag_disconnected);
DEFINE_FLAG_STATIC(flag_set_report);
DEFINE_FLAG_STATIC(flag_set_boot_report);
DEFINE_FLAG_STATIC(flag_protocol_mode_changed);
DEFINE_FLAG_STATIC(flag_ctrl_point);
DEFINE_FLAG_STATIC(flag_second_disconnected);

static struct bt_conn *server_conn;
static struct bt_conn *second_conn;

/* Last SET_REPORT, and the Feature Report value returned on GET_REPORT */
static enum bt_hids_report_type set_report_type;
static uint8_t set_report_id;
static uint8_t set_report_data[CONFIG_BT_HIDS_MAX_REPORT_LEN];
static uint16_t set_report_len;
static uint8_t feature_value[TEST_FEATURE_REPORT_LEN];

/* Last SET_REPORT of the Boot Keyboard Output Report, the only writable Boot
 * Report
 */
static uint8_t set_boot_report_data[TEST_BOOT_KB_OUT_LEN];
static uint16_t set_boot_report_len;

/* The long Feature Report is filled with a sequence number the server changes
 * between the client's reads, so the client can tell one value from the next.
 */
static uint8_t long_report_seq;

static void set_long_report(void)
{
	uint8_t value[TEST_LONG_REPORT_LEN];
	int err;

	long_report_seq++;
	(void)memset(value, long_report_seq, sizeof(value));

	err = bt_hids_report_set(BT_HIDS_REPORT_TYPE_FEATURE, TEST_REPORT_ID_FEATURE_LONG, value,
				 sizeof(value));
	TEST_ASSERT(err == 0, "Failed to set the long Feature Report: %d", err);
}

static enum bt_hids_protocol_mode last_protocol_mode;
static atomic_t protocol_mode_changed_cnt;
static struct bt_conn *last_ctrl_point_conn;
static enum bt_hids_ctrl_point last_ctrl_point;

static void verify_conn_state(struct bt_conn *conn, enum bt_hids_protocol_mode expected_mode,
			      bool expected_suspended)
{
	enum bt_hids_protocol_mode mode;
	bool suspended;
	int err;

	err = bt_hids_protocol_mode_get(conn, &mode);
	TEST_ASSERT(err == 0, "Failed to get the Protocol Mode: %d", err);
	TEST_ASSERT(mode == expected_mode, "Protocol Mode is %u, expected %u", mode,
		    expected_mode);

	err = bt_hids_suspend_state_get(conn, &suspended);
	TEST_ASSERT(err == 0, "Failed to get the Suspend state: %d", err);
	TEST_ASSERT(suspended == expected_suspended, "Suspend state is %d, expected %d",
		    suspended, expected_suspended);
}

/* The HID Device informs the Host of its security requirements with the
 * Peripheral Security Request procedure, instead of
 * leaving the Host with a failing read of a HID Service characteristic. The
 * client side of this test relies on it and never initiates pairing itself, so
 * building with CONFIG_TEST_HIDS_SECURITY_REQUEST=n has to make the test fail.
 */
static void request_security(struct bt_conn *conn)
{
	int err;

	if (bt_conn_get_security(conn) >= BT_SECURITY_L2) {
		return;
	}

	err = bt_conn_set_security(conn, BT_SECURITY_L2);
	TEST_ASSERT(err == 0, "Failed to request security: %d", err);
}

static void server_connected(struct bt_conn *conn, uint8_t err)
{
	enum bt_hids_protocol_mode mode;
	int get_err;

	TEST_ASSERT(err == 0U, "Failed to connect (err 0x%02x)", err);

	/* The link does not have the security level of the characteristics yet */
	get_err = bt_hids_protocol_mode_get(conn, &mode);
	TEST_ASSERT(get_err == -ENOTCONN, "Got the Protocol Mode before security: %d", get_err);

	if (server_conn == NULL) {
		server_conn = bt_conn_ref(conn);
		SET_FLAG(flag_connected);
	} else {
		TEST_ASSERT(second_conn == NULL, "A third Host connected");
		second_conn = bt_conn_ref(conn);
	}

	if (IS_ENABLED(CONFIG_TEST_HIDS_SECURITY_REQUEST)) {
		request_security(conn);
	}
}

static void server_disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(reason);

	if (conn == second_conn) {
		bt_conn_unref(second_conn);
		second_conn = NULL;
		SET_FLAG(flag_second_disconnected);
		return;
	}

	if (conn != server_conn) {
		return;
	}

	bt_conn_drop(&server_conn);

	SET_FLAG(flag_disconnected);
}

/* The application connection callbacks registered at run time are called before
 * the ones of the service, so the service is not tracking the Host yet the
 * first time its link reaches the security level. The getters return the
 * default state anyway.
 */
static void server_security_changed(struct bt_conn *conn, bt_security_t level,
				    enum bt_security_err err)
{
	TEST_ASSERT(err == BT_SECURITY_ERR_SUCCESS, "Security failed (err %d)", err);
	TEST_ASSERT(level >= BT_SECURITY_L2, "Security level is %u", level);

	verify_conn_state(conn, BT_HIDS_PROTOCOL_REPORT, false);
}

static struct bt_conn_cb server_conn_cb = {
	.connected = server_connected,
	.disconnected = server_disconnected,
	.security_changed = server_security_changed,
};

static int set_report(struct bt_conn *conn, enum bt_hids_report_type report_type, uint8_t report_id,
		      const uint8_t *data, uint16_t len)
{
	ARG_UNUSED(conn);

	TEST_ASSERT(len <= sizeof(set_report_data), "SET_REPORT of %u bytes", len);

	if (report_type == BT_HIDS_REPORT_TYPE_FEATURE && len == sizeof(test_feature_rejected) &&
	    memcmp(data, test_feature_rejected, len) == 0) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	set_report_type = report_type;
	set_report_id = report_id;
	(void)memcpy(set_report_data, data, len);
	set_report_len = len;

	if (report_type == BT_HIDS_REPORT_TYPE_FEATURE && len == sizeof(feature_value)) {
		(void)memcpy(feature_value, data, len);
	}

	SET_FLAG(flag_set_report);

	return 0;
}

static void protocol_mode_changed(struct bt_conn *conn, enum bt_hids_protocol_mode protocol)
{
	ARG_UNUSED(conn);

	last_protocol_mode = protocol;
	(void)atomic_inc(&protocol_mode_changed_cnt);
	SET_FLAG(flag_protocol_mode_changed);
}

static void ctrl_point(struct bt_conn *conn, enum bt_hids_ctrl_point cmd)
{
	last_ctrl_point_conn = conn;
	last_ctrl_point = cmd;
	SET_FLAG(flag_ctrl_point);
}

static void verify_suspend_state(bool expected)
{
	bool suspended;
	int err;

	err = bt_hids_suspend_state_get(server_conn, &suspended);
	TEST_ASSERT(err == 0, "Failed to get the Suspend state: %d", err);
	TEST_ASSERT(suspended == expected, "Suspend state is %d", suspended);
}

/* The Boot Keyboard Output Report is the only writable Boot Report, and the
 * service refuses a write of any length but its own, so the application only
 * ever sees the fixed length. It rejects one value, which the service then
 * does not store.
 */
static int set_boot_report(struct bt_conn *conn, enum bt_hids_boot_report report,
			   const void *data, uint16_t len)
{
	ARG_UNUSED(conn);

	TEST_ASSERT(report == BT_HIDS_BOOT_REPORT_KEYBOARD_OUTPUT, "SET_REPORT of Boot Report %u",
		    (unsigned int)report);
	TEST_ASSERT(len == sizeof(set_boot_report_data), "SET_REPORT of %u octets, expected %zu",
		    len, sizeof(set_boot_report_data));

	if (memcmp(data, test_boot_kb_out_rejected, len) == 0) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	(void)memcpy(set_boot_report_data, data, len);
	set_boot_report_len = len;

	SET_FLAG(flag_set_boot_report);

	return 0;
}

static const struct bt_hids_cb hids_cb = {
	.set_report = set_report,
	.set_boot_report = set_boot_report,
	.protocol_mode_changed = protocol_mode_changed,
	.ctrl_point = ctrl_point,
};

static const struct bt_hids_register_param hids_param = {
	.bcd_hid = TEST_BCD_HID,
	.country_code = TEST_COUNTRY_CODE,
	.flags = TEST_HID_FLAGS,
	.report_map = test_report_map,
	.report_map_len = sizeof(test_report_map),
	.input_report_ids = {TEST_REPORT_ID_INPUT},
	.output_report_ids = {TEST_REPORT_ID_OUTPUT},
	.feature_report_ids = {TEST_REPORT_ID_FEATURE, TEST_REPORT_ID_FEATURE_LONG},
	.cb = &hids_cb,
};

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_HIDS_VAL)),
	/* The client looks for the server by name */
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static const struct bt_data second_host_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_HIDS_VAL)),
	BT_DATA(BT_DATA_NAME_COMPLETE, TEST_SECOND_HOST_ADV_NAME,
		sizeof(TEST_SECOND_HOST_ADV_NAME) - 1),
};

static void start_adv_data(const struct bt_data *data, size_t len)
{
	int err;

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, data, len, NULL, 0);
	TEST_ASSERT(err == 0, "Failed to start advertising: %d", err);
}

static void start_adv(void)
{
	start_adv_data(ad, ARRAY_SIZE(ad));
}

static void send_input_report(void)
{
	int err;

	err = bt_hids_report_send(server_conn, TEST_REPORT_ID_INPUT, test_input_data,
				  TEST_INPUT_REPORT_LEN, NULL, NULL);
	TEST_ASSERT(err == 0, "Failed to notify the Input Report: %d", err);
}

static void send_boot_kb_in_report(void)
{
	int err;

	/* The Host is subscribed, so only the service refuses this one */
	err = bt_hids_boot_report_send(server_conn, BT_HIDS_BOOT_REPORT_KEYBOARD_INPUT,
				       test_boot_kb_in_data, TEST_BOOT_KB_IN_LEN - 1U, NULL, NULL);
	TEST_ASSERT(err == -EINVAL, "Notified a Boot Keyboard Input Report of %u octets: %d",
		    TEST_BOOT_KB_IN_LEN - 1U, err);

	err = bt_hids_boot_report_send(server_conn, BT_HIDS_BOOT_REPORT_KEYBOARD_INPUT,
				       test_boot_kb_in_data, TEST_BOOT_KB_IN_LEN, NULL, NULL);
	TEST_ASSERT(err == 0, "Failed to notify the Boot Keyboard Input Report: %d", err);
}

static void test_send_report_validation(void)
{
	static uint8_t too_long[CONFIG_BT_HIDS_MAX_REPORT_LEN + 1];
	int err;

	err = bt_hids_report_send(server_conn, TEST_REPORT_ID_INPUT, NULL, TEST_INPUT_REPORT_LEN,
				  NULL, NULL);
	TEST_ASSERT(err == -EINVAL, "Notified without a payload: %d", err);

	err = bt_hids_report_send(server_conn, TEST_REPORT_ID_INPUT, test_input_data, 0U, NULL,
				  NULL);
	TEST_ASSERT(err == -EINVAL, "Notified an empty Report: %d", err);

	/* CONFIG_BT_HIDS_MAX_REPORT_LEN bounds the payload in both directions */
	err = bt_hids_report_send(server_conn, TEST_REPORT_ID_INPUT, too_long, sizeof(too_long),
				  NULL, NULL);
	TEST_ASSERT(err == -EINVAL, "Notified a Report of %zu octets: %d", sizeof(too_long), err);

	/* Only Input Reports are notified */
	err = bt_hids_report_send(server_conn, TEST_REPORT_ID_OUTPUT, test_output_data,
				  TEST_OUTPUT_REPORT_LEN, NULL, NULL);
	TEST_ASSERT(err == -ENOENT, "Notified an Output Report: %d", err);
}

/* What bt_hids_report_get() returns is what a Host reads. The GATT reads of the
 * client do not go through it, so it is checked here.
 */
static void verify_report_get(enum bt_hids_report_type report_type, uint8_t report_id,
			      const uint8_t *data, uint16_t len)
{
	uint8_t value[CONFIG_BT_HIDS_MAX_REPORT_LEN];
	uint16_t value_len = sizeof(value);
	int err;

	err = bt_hids_report_get(report_type, report_id, value, &value_len);
	TEST_ASSERT(err == 0, "Failed to get Report ID %u: %d", report_id, err);
	TEST_ASSERT(value_len == len, "Report ID %u of %u bytes", report_id, value_len);
	TEST_ASSERT(memcmp(value, data, len) == 0, "Report ID %u value mismatch", report_id);
}

/* A destination smaller than the value is left as it is */
static void test_report_get_too_small(void)
{
	uint8_t value[TEST_LONG_REPORT_LEN - 1U];
	uint16_t value_len = sizeof(value);
	int err;

	(void)memset(value, 0xAA, sizeof(value));

	err = bt_hids_report_get(BT_HIDS_REPORT_TYPE_FEATURE, TEST_REPORT_ID_FEATURE_LONG, value,
				 &value_len);
	TEST_ASSERT(err == -ENOMEM, "Got the long Feature Report into %zu bytes: %d",
		    sizeof(value), err);
	TEST_ASSERT(value_len == sizeof(value), "Length changed to %u", value_len);

	for (size_t i = 0; i < sizeof(value); i++) {
		TEST_ASSERT(value[i] == 0xAA, "Destination changed at %zu", i);
	}
}

/* Every Boot Report has a fixed length of its own, so a payload of another Boot
 * Report's length is refused. That is what tells the three Boot Report contexts
 * apart on this side: a read tells them apart on the Host side.
 */
static void test_boot_report_validation(void)
{
	uint8_t value[TEST_BOOT_KB_IN_LEN];
	uint16_t len;
	int err;

	len = sizeof(value);
	err = bt_hids_boot_report_get(BT_HIDS_BOOT_REPORT_KEYBOARD_INPUT, value, &len);
	TEST_ASSERT(err == 0, "Failed to read the Boot Keyboard Input Report: %d", err);
	TEST_ASSERT(len == TEST_BOOT_KB_IN_LEN,
		    "Boot Keyboard Input Report of %u octets, expected %u", len,
		    TEST_BOOT_KB_IN_LEN);
	TEST_ASSERT(memcmp(value, test_boot_kb_in_stored, TEST_BOOT_KB_IN_LEN) == 0,
		    "Boot Keyboard Input Report value mismatch");

	err = bt_hids_boot_report_set(BT_HIDS_BOOT_REPORT_MOUSE_INPUT, test_boot_kb_in_data,
				      TEST_BOOT_KB_IN_LEN);
	TEST_ASSERT(err == -EINVAL, "Set a Boot Mouse Input Report of %u octets: %d",
		    TEST_BOOT_KB_IN_LEN, err);

	len = TEST_BOOT_MOUSE_IN_LEN - 1;
	err = bt_hids_boot_report_get(BT_HIDS_BOOT_REPORT_MOUSE_INPUT, value, &len);
	TEST_ASSERT(err == -ENOMEM, "Read a Boot Mouse Input Report into %u octets: %d", len, err);

	len = sizeof(value);
	err = bt_hids_boot_report_get(BT_HIDS_BOOT_REPORT_MOUSE_INPUT, value, &len);
	TEST_ASSERT(err == 0, "Failed to read the Boot Mouse Input Report: %d", err);
	TEST_ASSERT(len == TEST_BOOT_MOUSE_IN_LEN,
		    "Boot Mouse Input Report of %u octets, expected %u", len,
		    TEST_BOOT_MOUSE_IN_LEN);
}

static void verify_set_report(enum bt_hids_report_type report_type, uint8_t report_id,
			      const uint8_t *data, uint16_t len)
{
	TEST_ASSERT(set_report_type == report_type, "SET_REPORT of Report Type %u",
		    (unsigned int)set_report_type);
	TEST_ASSERT(set_report_id == report_id, "SET_REPORT of Report ID %u", set_report_id);
	TEST_ASSERT(set_report_len == len, "SET_REPORT of %u bytes", set_report_len);
	TEST_ASSERT(memcmp(set_report_data, data, len) == 0, "SET_REPORT payload mismatch");
}

/* A Report Map longer than 512 octets would need several HID Service
 * instances, which is not supported. The number of Report
 * characteristics of each type is a build time configuration, so a mismatching
 * Report set cannot be passed at all.
 */
static void test_register_validation(void)
{
	struct bt_hids_register_param invalid;
	int err;

	err = bt_hids_register(NULL);
	TEST_ASSERT(err == -EINVAL, "Registered without parameters: %d", err);

	invalid = hids_param;
	invalid.report_map_len = BT_HIDS_REPORT_MAP_MAX_LEN + 1;
	err = bt_hids_register(&invalid);
	TEST_ASSERT(err == -EINVAL, "Oversized Report Map accepted: %d", err);

	invalid = hids_param;
	invalid.cb = NULL;
	err = bt_hids_register(&invalid);
	TEST_ASSERT(err == -EINVAL, "Registered without callbacks: %d", err);

	/* The SCI Supported flag makes the HID SCI Information and HID SCI Mode
	 * characteristics mandatory, which the service does not have.
	 */
	invalid = hids_param;
	invalid.flags = BIT(2);
	err = bt_hids_register(&invalid);
	TEST_ASSERT(err == -EINVAL, "SCI Supported flag accepted: %d", err);

	/* Every nibble of bcdHID is a decimal digit */
	invalid = hids_param;
	invalid.bcd_hid = 0x010AU;
	err = bt_hids_register(&invalid);
	TEST_ASSERT(err == -EINVAL, "bcdHID 0x%04x accepted: %d", invalid.bcd_hid, err);

	/* A Report ID of 0 means the Report carries no Report ID, so it cannot
	 * be one of several Reports of the same type
	 */
	invalid = hids_param;
	invalid.feature_report_ids[1] = 0U;
	err = bt_hids_register(&invalid);
	TEST_ASSERT(err == -EINVAL, "Report ID 0 among two Feature Reports accepted: %d", err);

	invalid = hids_param;
	invalid.feature_report_ids[1] = invalid.feature_report_ids[0];
	err = bt_hids_register(&invalid);
	TEST_ASSERT(err == -EINVAL, "Duplicate Feature Report ID accepted: %d", err);
}

/* The Protocol Mode and the Suspend state are per connection and reset to
 * their default values every time a Host connects.
 */
static void verify_per_connection_defaults(void)
{
	verify_conn_state(server_conn, BT_HIDS_PROTOCOL_REPORT, false);
}

/* The second Host reads Report Protocol Mode, writes Boot and then Report
 * Protocol Mode, and writes Exit Suspend while the first Host has Boot Protocol
 * Mode and Suspend set, and neither Host sees the state of the other.
 */
static void test_second_host(void)
{
	int err;

	UNSET_FLAG(flag_second_disconnected);
	start_adv_data(second_host_ad, ARRAY_SIZE(second_host_ad));
	WAIT_FOR_FLAG(flag_ctrl_point);

	TEST_ASSERT(last_ctrl_point_conn == second_conn, "HID Control Point written by %p",
		    (void *)last_ctrl_point_conn);
	TEST_ASSERT(last_ctrl_point == BT_HIDS_CTRL_EXIT_SUSPEND, "HID Control Point command %u",
		    last_ctrl_point);
	UNSET_FLAG(flag_ctrl_point);

	verify_conn_state(second_conn, BT_HIDS_PROTOCOL_REPORT, false);
	verify_conn_state(server_conn, BT_HIDS_PROTOCOL_BOOT, true);

	err = bt_conn_disconnect(second_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	TEST_ASSERT(err == 0, "Failed to disconnect the second Host: %d", err);
	WAIT_FOR_FLAG(flag_second_disconnected);
}

/* Both getters fail the same way when the service has no state for the Host */
static void verify_conn_state_error(int expected)
{
	enum bt_hids_protocol_mode mode;
	bool suspended;
	int err;

	err = bt_hids_protocol_mode_get(server_conn, &mode);
	TEST_ASSERT(err == expected, "Got the Protocol Mode: %d, expected %d", err, expected);

	err = bt_hids_suspend_state_get(server_conn, &suspended);
	TEST_ASSERT(err == expected, "Got the Suspend state: %d, expected %d", err, expected);
}

static void test_conn_state_validation(void)
{
	enum bt_hids_protocol_mode mode;
	bool suspended;
	int err;

	err = bt_hids_protocol_mode_get(NULL, &mode);
	TEST_ASSERT(err == -EINVAL, "Got the Protocol Mode of no connection: %d", err);

	err = bt_hids_protocol_mode_get(server_conn, NULL);
	TEST_ASSERT(err == -EINVAL, "Got the Protocol Mode into NULL: %d", err);

	err = bt_hids_suspend_state_get(NULL, &suspended);
	TEST_ASSERT(err == -EINVAL, "Got the Suspend state of no connection: %d", err);

	err = bt_hids_suspend_state_get(server_conn, NULL);
	TEST_ASSERT(err == -EINVAL, "Got the Suspend state into NULL: %d", err);
}

static void test_hids_server(void)
{
	enum bt_hids_protocol_mode mode;
	atomic_val_t cnt;
	int err;

	TEST_START("HID Service server test");

	TEST_ASSERT(bk_sync_init() == 0, "Failed to open the sync channel");

	err = bt_conn_cb_register(&server_conn_cb);
	TEST_ASSERT(err == 0, "Failed to register the connection callbacks: %d", err);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Failed to enable Bluetooth: %d", err);

	if (IS_ENABLED(CONFIG_SETTINGS)) {
		err = settings_load();
		TEST_ASSERT(err == 0, "Failed to load the settings: %d", err);
	}

	test_register_validation();

	err = bt_hids_register(&hids_param);
	TEST_ASSERT(err == 0, "Failed to register the HID Service: %d", err);

	/* The service holds the values a Host reads, so seed them */
	err = bt_hids_report_set(BT_HIDS_REPORT_TYPE_INPUT, TEST_REPORT_ID_INPUT, test_input_data,
				 TEST_INPUT_REPORT_LEN);
	TEST_ASSERT(err == 0, "Failed to set the Input Report: %d", err);
	err = bt_hids_report_set(BT_HIDS_REPORT_TYPE_FEATURE, TEST_REPORT_ID_FEATURE, feature_value,
				 sizeof(feature_value));
	TEST_ASSERT(err == 0, "Failed to set the Feature Report: %d", err);
	set_long_report();

	verify_report_get(BT_HIDS_REPORT_TYPE_INPUT, TEST_REPORT_ID_INPUT, test_input_data,
			  TEST_INPUT_REPORT_LEN);
	verify_report_get(BT_HIDS_REPORT_TYPE_FEATURE, TEST_REPORT_ID_FEATURE, feature_value,
			  sizeof(feature_value));
	test_report_get_too_small();

	err = bt_hids_boot_report_set(BT_HIDS_BOOT_REPORT_KEYBOARD_INPUT, test_boot_kb_in_stored,
				      TEST_BOOT_KB_IN_LEN);
	TEST_ASSERT(err == 0, "Failed to set the Boot Keyboard Input Report: %d", err);

	err = bt_hids_register(&hids_param);
	TEST_ASSERT(err == -EALREADY, "Registered the HID Service twice: %d", err);

	start_adv();

	/* Wait for the client to subscribe to the Input Report */
	WAIT_FOR_FLAG(flag_connected);
	bk_sync_wait();
	verify_per_connection_defaults();
	test_conn_state_validation();
	test_send_report_validation();
	test_boot_report_validation();

	/* Tell the client the Input Report notification follows */
	bk_sync_send();
	send_input_report();

	/* SET_REPORT of the Output Report: wait for the client to write it */
	bk_sync_wait();
	WAIT_FOR_FLAG(flag_set_report);
	verify_set_report(BT_HIDS_REPORT_TYPE_OUTPUT, TEST_REPORT_ID_OUTPUT, test_output_data,
			  TEST_OUTPUT_REPORT_LEN);
	verify_report_get(BT_HIDS_REPORT_TYPE_OUTPUT, TEST_REPORT_ID_OUTPUT, test_output_data,
			  TEST_OUTPUT_REPORT_LEN);
	UNSET_FLAG(flag_set_report);
	/* Tell the client the Output Report was checked */
	bk_sync_send();

	/* SET_REPORT of the Feature Report: wait for the client to write it */
	bk_sync_wait();
	WAIT_FOR_FLAG(flag_set_report);
	verify_set_report(BT_HIDS_REPORT_TYPE_FEATURE, TEST_REPORT_ID_FEATURE, test_feature_data,
			  TEST_FEATURE_REPORT_LEN);
	verify_report_get(BT_HIDS_REPORT_TYPE_FEATURE, TEST_REPORT_ID_FEATURE, test_feature_data,
			  TEST_FEATURE_REPORT_LEN);
	UNSET_FLAG(flag_set_report);
	/* Tell the client the Feature Report was checked */
	bk_sync_send();

	/* Wait for the client to write Suspend to the HID Control Point */
	bk_sync_wait();
	WAIT_FOR_FLAG(flag_ctrl_point);
	TEST_ASSERT(last_ctrl_point == BT_HIDS_CTRL_SUSPEND, "HID Control Point command %u",
		    last_ctrl_point);
	verify_suspend_state(true);
	UNSET_FLAG(flag_ctrl_point);
	/* Tell the client the Suspend state was checked */
	bk_sync_send();

	/* Wait for the client to write Exit Suspend to the HID Control Point */
	bk_sync_wait();
	WAIT_FOR_FLAG(flag_ctrl_point);
	TEST_ASSERT(last_ctrl_point == BT_HIDS_CTRL_EXIT_SUSPEND, "HID Control Point command %u",
		    last_ctrl_point);
	verify_suspend_state(false);
	UNSET_FLAG(flag_ctrl_point);
	/* Tell the client the Suspend state was checked */
	bk_sync_send();

	/* Wait for the client to write Report Protocol Mode, which is already
	 * selected and does not call the application, then Boot Protocol Mode
	 */
	bk_sync_wait();
	WAIT_FOR_FLAG(flag_protocol_mode_changed);
	TEST_ASSERT(last_protocol_mode == BT_HIDS_PROTOCOL_BOOT, "Protocol Mode is %u",
		    last_protocol_mode);
	cnt = atomic_clear(&protocol_mode_changed_cnt);
	TEST_ASSERT(cnt == 1, "Protocol Mode callback called %ld times", cnt);
	err = bt_hids_protocol_mode_get(server_conn, &mode);
	TEST_ASSERT(err == 0, "Failed to get the Protocol Mode: %d", err);
	TEST_ASSERT(mode == BT_HIDS_PROTOCOL_BOOT, "Protocol Mode is %u", mode);
	UNSET_FLAG(flag_protocol_mode_changed);
	/* Tell the client the Protocol Mode was checked */
	bk_sync_send();

	/* Wait for the client to switch back to Report Protocol Mode */
	bk_sync_wait();
	WAIT_FOR_FLAG(flag_protocol_mode_changed);
	TEST_ASSERT(last_protocol_mode == BT_HIDS_PROTOCOL_REPORT, "Protocol Mode is %u",
		    last_protocol_mode);
	UNSET_FLAG(flag_protocol_mode_changed);
	/* Tell the client the Protocol Mode was checked */
	bk_sync_send();

	/* The client has subscribed to the Boot Keyboard Input Report */
	bk_sync_wait();
	send_boot_kb_in_report();
	bk_sync_send();

	/* A write of the wrong length to the Boot Keyboard Output Report is
	 * refused by the service, so only the one of the fixed length arrives
	 */
	bk_sync_wait();
	WAIT_FOR_FLAG(flag_set_boot_report);
	TEST_ASSERT(set_boot_report_len == TEST_BOOT_KB_OUT_LEN, "SET_REPORT of %u octets",
		    set_boot_report_len);
	TEST_ASSERT(memcmp(set_boot_report_data, test_boot_kb_out_data,
			   TEST_BOOT_KB_OUT_LEN) == 0,
		    "Boot Keyboard Output Report payload mismatch");
	UNSET_FLAG(flag_set_boot_report);
	bk_sync_send();

	/* GET_REPORT of the Input Report. The service answers a read from the
	 * value it holds, so the application is not called and cannot wait for
	 * anything here: wait for the client to read it, then let it go on.
	 */
	bk_sync_wait();
	bk_sync_send();

	/* GET_REPORT of the Feature Report: wait for the client to read it, then
	 * let it go on
	 */
	bk_sync_wait();
	bk_sync_send();

	/* The client reads the long Feature Report, then the server replaces it
	 * and the client reads it again, so that the second read has to return
	 * the new value. Wait for the first read.
	 */
	bk_sync_wait();
	set_long_report();
	/* Tell the client the long Feature Report was replaced */
	bk_sync_send();

	/* Wait for the client to read the new value, then let it go on */
	bk_sync_wait();
	bk_sync_send();

	/* Wait for the client to select Boot Protocol Mode and suspend the Device
	 * before it disconnects, so that the reconnection shows the state was
	 * reset.
	 */
	bk_sync_wait();
	verify_conn_state(server_conn, BT_HIDS_PROTOCOL_BOOT, true);
	UNSET_FLAG(flag_protocol_mode_changed);
	UNSET_FLAG(flag_ctrl_point);
	test_second_host();
	/* Tell the client the state was checked and the second Host is gone */
	bk_sync_send();

	/* The client disconnects and reconnects */
	WAIT_FOR_FLAG(flag_disconnected);
	UNSET_FLAG(flag_connected);
	UNSET_FLAG(flag_disconnected);

	start_adv();

	/* Wait for the client to subscribe to the Input Report again */
	WAIT_FOR_FLAG(flag_connected);
	bk_sync_wait();
	verify_per_connection_defaults();

	/* Tell the client the Input Report notification follows */
	bk_sync_send();
	send_input_report();

	/* Unregistering only removes the GATT service: like every other LE
	 * service in the tree, it does not disconnect the Host. The client
	 * has selected Boot Protocol Mode and suspended the Device first, so
	 * that registering again shows the state was reset. Wait for it.
	 */
	bk_sync_wait();

	err = bt_hids_protocol_mode_get(server_conn, &mode);
	TEST_ASSERT(err == 0, "Failed to get the Protocol Mode: %d", err);
	TEST_ASSERT(mode == BT_HIDS_PROTOCOL_BOOT, "Protocol Mode is %u", mode);
	verify_suspend_state(true);

	err = bt_hids_unregister();
	TEST_ASSERT(err == 0, "Failed to unregister the HID Service: %d", err);

	/* A disconnection would complete asynchronously, so give it the time
	 * to show up before checking that it did not happen.
	 */
	k_sleep(K_MSEC(500));
	TEST_ASSERT(!IS_FLAG_SET(flag_disconnected), "Unregistering disconnected the Host");

	err = bt_hids_report_send(server_conn, TEST_REPORT_ID_INPUT, test_input_data,
				  TEST_INPUT_REPORT_LEN, NULL, NULL);
	TEST_ASSERT(err == -ESRCH, "Notified after unregistering: %d", err);
	verify_conn_state_error(-ESRCH);

	err = bt_hids_boot_report_send(server_conn, BT_HIDS_BOOT_REPORT_KEYBOARD_INPUT,
				       test_boot_kb_in_data, TEST_BOOT_KB_IN_LEN, NULL, NULL);
	TEST_ASSERT(err == -ESRCH, "Notified a Boot Report after unregistering: %d", err);

	err = bt_hids_unregister();
	TEST_ASSERT(err == -EALREADY, "Unregistered the HID Service twice: %d", err);

	/* Signal the client that unregistering is done and we are still connected. */
	bk_sync_send();

	/* The Host stayed tracked while the service was unregistered, with its
	 * state back at the default values.
	 */
	err = bt_hids_register(&hids_param);
	TEST_ASSERT(err == 0, "Failed to register the HID Service again: %d", err);
	verify_per_connection_defaults();

	/* Tell the client the HID Service is registered again, wait for it to read
	 * the Protocol Mode
	 */
	bk_sync_send();
	bk_sync_wait();

	/* The client closes the connection */
	bk_sync_send();
	WAIT_FOR_FLAG(flag_disconnected);

	TEST_PASS("HID Service server test passed");
}

static struct bst_test_instance test_hids_server_defs[] = {
	{
		.test_id = "hids_server",
		.test_descr = "HID Service server side of the three device test",
		.test_main_f = test_hids_server,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_hids_server_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_hids_server_defs);
}
