/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>

#include "bstests.h"
#include "utils.h"

#include "babblekit/testcase.h"

static void peripheral_aging_store(void)
{
	struct bt_conn *conn;

	bs_bt_utils_setup();

	advertise_connectable(BT_ID_DEFAULT);
	wait_connected(&conn);

	TEST_PASS("PASS");
}

static const struct bst_test_instance test_aging_store[] = {
	{
		.test_id = "peripheral_aging_store",
		.test_descr = "One of the two peers of central_aging_store",
		.test_main_f = peripheral_aging_store,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_aging_store_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_aging_store);
}
