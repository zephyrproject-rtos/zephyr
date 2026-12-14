/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include "bstests.h"
#include "utils.h"

#include "babblekit/flags.h"
#include "babblekit/testcase.h"

static struct bt_conn *link_to_secure;
static atomic_t pairings_completed;

static void security_changed(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	struct bt_conn *link = link_to_secure;

	if ((link == NULL) || (conn == link)) {
		return;
	}

	link_to_secure = NULL;

	/* Allocates a key entry for link, so the aging counter of conn is stored
	 * after this callback, while its key entry is still under the peer's RPA.
	 */
	set_security(link, BT_SECURITY_L2);
}

static void pairing_complete(struct bt_conn *conn, bool bonded)
{
	(void)atomic_inc(&pairings_completed);
}

static int check_keys_record(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
			     void *param)
{
	size_t *count = param;
	bt_addr_le_t addr;

	printk("Stored keys record: %s\n", key);

	/* The name is the address, most significant octet first, then its type */
	TEST_ASSERT(settings_name_next(key, NULL) == 13, "Unexpected keys record name %s", key);
	TEST_ASSERT(hex2bin(key, 12U, addr.a.val, sizeof(addr.a.val)) == sizeof(addr.a.val),
		    "Unexpected keys record name %s", key);
	sys_mem_swap(addr.a.val, sizeof(addr.a.val));
	addr.type = (key[12] == '1') ? BT_ADDR_LE_RANDOM : BT_ADDR_LE_PUBLIC;

	TEST_ASSERT(!bt_addr_le_is_rpa(&addr), "Keys record %s is under an RPA", key);
	(*count)++;

	return 0;
}

static void count_bond(const struct bt_bond_info *info, void *user_data)
{
	size_t *count = user_data;

	(*count)++;
}

static void central_aging_store(void)
{
	static struct bt_conn_cb conn_cb = {
		.security_changed = security_changed,
	};
	static struct bt_conn_auth_info_cb auth_info_cb = {
		.pairing_complete = pairing_complete,
	};
	struct bt_conn *conn_a;
	struct bt_conn *conn_b;
	size_t records = 0;
	size_t bonds = 0;
	int err;

	bs_bt_utils_setup();

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "bt_conn_cb_register failed (err %d)", err);

	err = bt_conn_auth_info_cb_register(&auth_info_cb);
	TEST_ASSERT(err == 0, "bt_conn_auth_info_cb_register failed (err %d)", err);

	scan_connect_to_first_result();
	wait_connected(&conn_a);
	scan_connect_to_first_result();
	wait_connected(&conn_b);

	/* The peer of conn_a uses an RPA and distributes its identity address
	 * during the key distribution.
	 */
	link_to_secure = conn_b;
	set_security(conn_a, BT_SECURITY_L2);
	WAIT_FOR_VAL(pairings_completed, 2);

	err = settings_load_subtree_direct("bt/keys", check_keys_record, &records);
	TEST_ASSERT(err == 0, "settings_load_subtree_direct failed (err %d)", err);

	bt_foreach_bond(BT_ID_DEFAULT, count_bond, &bonds);
	TEST_ASSERT(bonds == 2U, "Expected 2 bonds, found %zu", bonds);
	TEST_ASSERT(records == bonds, "%zu keys records stored for %zu bonds", records, bonds);

	TEST_PASS_AND_EXIT("PASS");
}

static const struct bst_test_instance test_aging_store[] = {
	{
		.test_id = "central_aging_store",
		.test_descr = "Pairing with a peer that uses an RPA leaves no keys record "
			      "under the RPA when the aging counter is stored during pairing",
		.test_main_f = central_aging_store,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_aging_store_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_aging_store);
}
