/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/sys/printk.h>

#include "babblekit/flags.h"
#include "babblekit/testcase.h"
#include "bs_bt_utils.h"
#include "bstests.h"

/* The peer disconnects the link as well once it receives Pairing Failed, but
 * the DUT, as central, sends its LL_TERMINATE_IND first.
 */
static void dut_disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);

	TEST_ASSERT(reason == BT_HCI_ERR_LOCALHOST_TERM_CONN, "Disconnected with reason 0x%02x",
		    reason);
}

/* The DUT bonds with the peer as peripheral on a second identity, then pairs
 * with it again as central on the default identity. The DUT refuses the
 * peer's identity, which is already bonded on the second identity, before
 * distributing its own keys: the link is then encrypted with the key of the
 * failed pairing, and the DUT must disconnect it.
 */
static void central_denies(void)
{
	static struct bt_conn_cb conn_cb = {
		.disconnected = dut_disconnected,
	};
	int id_a;
	int err;

	bs_bt_utils_setup();

	id_a = bt_id_create(NULL, NULL);
	TEST_ASSERT(id_a >= 0, "bt_id_create failed (err %d)", id_a);

	printk("== Bonding id a as peripheral ==\n");
	advertise_connectable(id_a, NULL);
	wait_connected();
	wait_disconnected();
	clear_g_conn();

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "bt_conn_cb_register failed (err %d)", err);

	printk("== Pairing as central on the default id ==\n");
	scan_connect_to_first_result();
	wait_connected();
	set_security(BT_SECURITY_L2);
	WAIT_FOR_FLAG(flag_pairing_failed);
	wait_disconnected();

	TEST_PASS_AND_EXIT("PASS");
}

/* The reason comes from the Pairing Failed PDU of the DUT, which has to reach
 * the peer before the link is disconnected.
 */
static void peer_pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
	ARG_UNUSED(conn);

	TEST_ASSERT(reason == BT_SECURITY_ERR_AUTH_REQUIREMENT, "Pairing failed with reason %d",
		    reason);
	TEST_PASS("PASS");
}

static void central_denies_peer(void)
{
	static struct bt_conn_auth_info_cb auth_info_cb = {
		.pairing_failed = peer_pairing_failed,
	};
	int err;

	bs_bt_utils_setup();

	printk("== Bonding as central ==\n");
	scan_connect_to_first_result();
	wait_connected();
	set_security(BT_SECURITY_L2);
	TAKE_FLAG(flag_pairing_complete);
	disconnect();
	wait_disconnected();
	clear_g_conn();

	/* Without its bond, the peer accepts the second pairing */
	err = bt_unpair(BT_ID_DEFAULT, NULL);
	TEST_ASSERT(err == 0, "bt_unpair failed (err %d)", err);

	err = bt_conn_auth_info_cb_register(&auth_info_cb);
	TEST_ASSERT(err == 0, "bt_conn_auth_info_cb_register failed (err %d)", err);

	printk("== Pairing as peripheral ==\n");
	advertise_connectable(BT_ID_DEFAULT, NULL);
}

static const struct bst_test_instance central_denies_tests[] = {
	{
		.test_id = "central_denies",
		.test_main_f = central_denies,
	},
	{
		.test_id = "central_denies_peer",
		.test_main_f = central_denies_peer,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *install_central_denies(struct bst_test_list *tests)
{
	return bst_add_tests(tests, central_denies_tests);
}
