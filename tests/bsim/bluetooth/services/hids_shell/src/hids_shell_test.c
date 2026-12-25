/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* HID Service shell test: the server registers the HID Service and checks
 * `hids info` through the dummy shell backend. The Host stays unencrypted, so
 * the per-connection HID state is not available yet, and a Feature Report
 * longer than the fixed Report lengths checks the value buffer of `hids info`.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/services/hids.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/sys/util.h>
#include <zephyr/types.h>

#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"
#include "bstests.h"

#include "testlib/conn.h"
#include "testlib/scan.h"

#define LONG_FEATURE_REPORT_ID  0x03U
#define LONG_FEATURE_REPORT_LEN 70U

DEFINE_FLAG_STATIC(flag_connected);
DEFINE_FLAG_STATIC(flag_disconnected);

static const struct shell *sh;

/* Run a shell command in this thread and return its output. */
static int run(const char *cmd, const char **output)
{
	size_t len = 0U;
	int err;

	shell_backend_dummy_clear_output(sh);
	err = shell_execute_cmd(sh, cmd);
	*output = shell_backend_dummy_get_output(sh, &len);

	return err;
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	ARG_UNUSED(conn);

	TEST_ASSERT(err == 0U, "Failed to connect (err 0x%02x)", err);

	SET_FLAG(flag_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(reason);

	SET_FLAG(flag_disconnected);
}

static struct bt_conn_cb conn_cb = {
	.connected = connected,
	.disconnected = disconnected,
};

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_HIDS_VAL)),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static void test_hids_shell_server(void)
{
	uint8_t report[LONG_FEATURE_REPORT_LEN];
	char expected[2 * LONG_FEATURE_REPORT_LEN + 1];
	const char *output;
	int err;

	TEST_START("HID Service shell server test");

	TEST_ASSERT(bk_sync_init() == 0, "Failed to open the sync channel");

	sh = shell_backend_dummy_get_ptr();
	WAIT_FOR(shell_ready(sh), 20 * USEC_PER_SEC, k_msleep(1));
	TEST_ASSERT(shell_ready(sh), "The dummy shell backend did not start");

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "Failed to register the connection callbacks: %d", err);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Failed to enable Bluetooth: %d", err);

	err = run("hids register", &output);
	TEST_ASSERT(err == 0, "Failed to register the HID Service: %d (%s)", err, output);
	TEST_ASSERT(strstr(output, "HID Service registered") != NULL,
		    "No registration message in the output: %s", output);

	/* The built-in Report Map describes a mouse, so the shell has to make
	 * the Boot Mouse Input Report available.
	 */
	err = run("hids boot-value mouse-in 000000", &output);
	TEST_ASSERT(err == 0, "Failed to set the Boot Mouse Input Report: %d (%s)", err, output);

	for (size_t i = 0U; i < sizeof(report); i++) {
		report[i] = (uint8_t)i;
	}

	err = bt_hids_report_set(BT_HIDS_REPORT_TYPE_FEATURE, LONG_FEATURE_REPORT_ID, report,
				 sizeof(report));
	TEST_ASSERT(err == 0, "Failed to set the long Feature Report: %d", err);

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), NULL, 0);
	TEST_ASSERT(err == 0, "Failed to start advertising: %d", err);

	WAIT_FOR_FLAG(flag_connected);
	/* Let the shell connection callback select the new connection. */
	k_sleep(K_MSEC(10));

	err = run("hids info", &output);
	TEST_ASSERT(err == 0, "hids info failed before security: %d (%s)", err, output);
	TEST_ASSERT(strstr(output, "Not connected, no per-connection HID state") != NULL,
		    "No not-connected state in the output: %s", output);
	TEST_ASSERT(strstr(output, "Failed to get Protocol Mode") == NULL,
		    "Protocol Mode error in the output: %s", output);

	bin2hex(report, sizeof(report), expected, sizeof(expected));
	TEST_ASSERT(strstr(output, expected) != NULL,
		    "The long Feature Report was not printed in full: %s", output);

	bk_sync_send();
	WAIT_FOR_FLAG(flag_disconnected);

	TEST_PASS("HID Service shell server test passed");
}

static void test_hids_shell_client(void)
{
	struct bt_conn *conn = NULL;
	bt_addr_le_t addr;
	int err;

	TEST_START("HID Service shell client test");

	TEST_ASSERT(bk_sync_init() == 0, "Failed to open the sync channel");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Failed to enable Bluetooth: %d", err);

	err = bt_testlib_scan_find_name(&addr, CONFIG_BT_DEVICE_NAME);
	TEST_ASSERT(err == 0, "Failed to find the HID Service server: %d", err);

	err = bt_testlib_connect(&addr, &conn);
	TEST_ASSERT(err == 0, "Failed to connect: %d", err);

	bk_sync_wait();

	err = bt_testlib_disconnect(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	TEST_ASSERT(err == 0, "Failed to disconnect: %d", err);

	TEST_PASS("HID Service shell client test passed");
}

static struct bst_test_instance test_hids_shell_server_defs[] = {
	{
		.test_id = "hids_shell_server",
		.test_descr = "HID Service shell server side",
		.test_main_f = test_hids_shell_server,
	},
	BSTEST_END_MARKER,
};

static struct bst_test_instance test_hids_shell_client_defs[] = {
	{
		.test_id = "hids_shell_client",
		.test_descr = "Minimal Host that connects to the HID Service shell server",
		.test_main_f = test_hids_shell_client,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_hids_shell_server_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_hids_shell_server_defs);
}

struct bst_test_list *test_hids_shell_client_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_hids_shell_client_defs);
}
