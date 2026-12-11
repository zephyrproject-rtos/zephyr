/*
 * Copyright (c) 2019 Bose Corporation
 * Copyright (c) 2020-2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/audio/csip.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include "bstests.h"
#include "common.h"

LOG_MODULE_REGISTER(csip_set_coordinator_test);

#ifdef CONFIG_BT_CSIP_SET_COORDINATOR

static bool expect_rank = true;
static bool expect_set_size = true;
static bool expect_lockable = true;

extern enum bst_result_t bst_result;
static volatile bool discovered;
static volatile bool discover_timed_out;
static volatile bool set_locked;
static volatile bool set_unlocked;
static volatile bool ordered_access_locked;
static volatile bool ordered_access_unlocked;
static const struct bt_csip_set_coordinator_csis_inst *primary_inst;
CREATE_FLAG(flag_sirk_changed);
CREATE_FLAG(flag_size_changed);

static uint8_t connected_member_count;
static uint8_t members_found;
static struct k_work_delayable discover_members_timer;
static bt_addr_le_t addr_found[CONFIG_BT_MAX_CONN];
static struct bt_conn *conns[CONFIG_BT_MAX_CONN];
static const struct bt_csip_set_coordinator_set_member *set_members[CONFIG_BT_MAX_CONN];

static void csip_set_coordinator_lock_set_cb(int err);

static void csip_set_coordinator_lock_release_cb(int err)
{
	LOG_DBG("");

	if (err != 0) {
		FAIL("Release sets failed (%d)\n", err);
		return;
	}

	set_unlocked = true;
}

static void csip_set_coordinator_lock_set_cb(int err)
{
	LOG_DBG("");

	if (err != 0) {
		FAIL("Lock sets failed (%d)\n", err);
		return;
	}

	set_locked = true;
}

static void csip_discover_cb(struct bt_conn *conn,
			     const struct bt_csip_set_coordinator_set_member *member,
			     int err, size_t set_count)
{
	uint8_t conn_index;

	LOG_DBG("");

	if (err != 0 || set_count == 0U) {
		FAIL("Discover failed (%d)\n", err);
		return;
	}

	conn_index = bt_conn_index(conn);

	for (size_t i = 0U; i < set_count; i++) {
		const uint8_t rank = member->insts[i].info.rank;
		const uint8_t set_size = member->insts[i].info.set_size;
		const uint8_t lockable = member->insts[i].info.lockable;

		LOG_DBG("CSIS[%zu]: %p", i, &member->insts[i]);
		LOG_DBG("\tRank: %u", rank);
		LOG_INF("\tSet Size: %u", set_size);
		LOG_DBG("\tLockable: %u", lockable);

		if ((expect_rank && rank == 0U) || (!expect_rank && rank != 0U)) {
			FAIL("Unexpected rank: %u %u", expect_rank, rank);

			return;
		}

		if ((expect_set_size && set_size == 0U) || (!expect_set_size && set_size != 0U)) {
			FAIL("Unexpected set_size: %u %u", expect_set_size, set_size);

			return;
		}

		if (expect_lockable != lockable) {
			FAIL("Unexpected lockable: %u %u", expect_lockable, lockable);

			return;
		}
	}

	if (primary_inst == NULL) {
		primary_inst = &member->insts[0];
	}

	set_members[conn_index] = member;
	discovered = true;
}

static void csip_lock_changed_cb(struct bt_csip_set_coordinator_csis_inst *inst,
				 bool locked)
{
	LOG_INF("inst %p %s", inst, locked ? "locked" : "released");
}

static void csip_sirk_changed_cb(struct bt_csip_set_coordinator_csis_inst *inst)
{
	LOG_INF("Inst %p SIRK changed", inst);

	SET_FLAG(flag_sirk_changed);
}

static void csip_size_changed_cb(struct bt_conn *conn,
				 const struct bt_csip_set_coordinator_csis_inst *inst)
{
	ARG_UNUSED(conn);

	LOG_INF("Inst %p size changed: %u", inst, inst->info.set_size);

	SET_FLAG(flag_size_changed);
}

static void csip_set_coordinator_ordered_access_cb(
	const struct bt_csip_set_coordinator_set_info *set_info, int err,
	bool locked,  struct bt_csip_set_coordinator_set_member *member)
{
	ARG_UNUSED(set_info);

	if (err != 0) {
		FAIL("Ordered access failed with err %d\n", err);
	} else if (locked) {
		LOG_INF("Ordered access procedure locked member %p", member);
		ordered_access_locked = true;
	} else {
		LOG_INF("Ordered access procedure finished");
		ordered_access_unlocked = true;
	}
}

static struct bt_csip_set_coordinator_cb cbs = {
	.lock_set = csip_set_coordinator_lock_set_cb,
	.release_set = csip_set_coordinator_lock_release_cb,
	.discover = csip_discover_cb,
	.lock_changed = csip_lock_changed_cb,
	.sirk_changed = csip_sirk_changed_cb,
	.size_changed = csip_size_changed_cb,
	.ordered_access = csip_set_coordinator_ordered_access_cb,
};

static bool csip_set_coordinator_oap_cb(const struct bt_csip_set_coordinator_set_info *set_info,
					struct bt_csip_set_coordinator_set_member *members[],
					size_t count)
{
	ARG_UNUSED(set_info);

	for (size_t i = 0U; i < count; i++) {
		LOG_DBG("Ordered access for members[%zu]: %p", i, members[i]);
	}

	return true;
}

static bool is_discovered(const bt_addr_le_t *addr)
{
	for (int i = 0; i < members_found; i++) {
		if (bt_addr_le_eq(addr, &addr_found[i])) {
			return true;
		}
	}
	return false;
}

static bool csip_found(struct bt_data *data, void *user_data)
{
	if (primary_inst == NULL ||
	    bt_csip_set_coordinator_is_set_member(primary_inst->info.sirk, data)) {
		const bt_addr_le_t *addr = user_data;

		LOG_INF("Found CSIP advertiser with address %s", bt_addr_le_str(addr));

		if (is_discovered(addr)) {
			LOG_INF("Set member already found");
			/* Stop parsing */
			return false;
		}

		bt_addr_le_copy(&addr_found[members_found], addr);
		members_found++;

		if (primary_inst == NULL || primary_inst->info.set_size == 0U) {
			LOG_INF("Found member %u", members_found);
		} else {
			LOG_INF("Found member (%u / %u)", members_found,
				primary_inst->info.set_size);
		}

		/* Stop parsing */
		return false;
	}
	/* Continue parsing */
	return true;
}

static void csip_set_coordinator_scan_recv(const struct bt_le_scan_recv_info *info,
					   struct net_buf_simple *ad)
{
	/* We're only interested in connectable events */
	if ((info->adv_props & BT_GAP_ADV_PROP_EXT_ADV) != 0U &&
	    (info->adv_props & BT_GAP_ADV_PROP_CONNECTABLE) != 0U) {
		bt_data_parse(ad, csip_found, (void *)info->addr);
	}
}

static struct bt_le_scan_cb csip_set_coordinator_scan_callbacks = {
	.recv = csip_set_coordinator_scan_recv
};

static void discover_members_timer_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (primary_inst->info.set_size > 0U) {
		FAIL("Could not find all members (%u / %u)\n", members_found,
		     primary_inst->info.set_size);
	} else {
		discover_timed_out = true;
	}
}

static void ordered_access(const struct bt_csip_set_coordinator_set_member **members,
			   size_t count, bool expect_locked)
{
	int err;

	LOG_INF("Performing ordered access, expecting %s",
		expect_locked ? "locked" : "unlocked");

	if (expect_locked) {
		ordered_access_locked = false;
	} else {
		ordered_access_unlocked = false;
	}

	err = bt_csip_set_coordinator_ordered_access(members, count, &primary_inst->info,
						     csip_set_coordinator_oap_cb);
	if (err != 0) {
		FAIL("Failed to do CSIP set coordinator ordered access (%d)",
		      err);
		return;
	}

	if (expect_locked) {
		WAIT_FOR_COND(ordered_access_locked);
	} else {
		WAIT_FOR_COND(ordered_access_unlocked);
	}
}

static void discover_csis(struct bt_conn *conn)
{
	int err;

	discovered = false;

	err = bt_csip_set_coordinator_discover(conns[bt_conn_index(conn)]);
	if (err != 0) {
		FAIL("Failed to initialize set coordinator for connection %d\n", err);
		return;
	}

	WAIT_FOR_COND(discovered);
}

static void init(void)
{
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth init failed (err %d)\n", err);
		return;
	}

	LOG_INF("Audio Client: Bluetooth initialized");

	err = bt_csip_set_coordinator_register_cb(&cbs);
	if (err != 0) {
		FAIL("Failed to register CSIP callbacks (err %d)\n", err);
		return;
	}
	k_work_init_delayable(&discover_members_timer,
			      discover_members_timer_handler);
	bt_le_scan_cb_register(&csip_set_coordinator_scan_callbacks);
}

static void connect_set(void)
{
	int err;

	connected_member_count = 0U;

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);

		return;
	}

	LOG_INF("Scanning successfully started");

	WAIT_FOR_COND(members_found == 1U);

	LOG_INF("Stopping scan");
	err = bt_le_scan_stop();
	if (err != 0) {
		FAIL("Could not stop scan");

		return;
	}

	err = bt_conn_le_create(&addr_found[0], BT_CONN_LE_CREATE_CONN, BT_BAP_CONN_PARAM_RELAXED,
				&conns[0]);
	if (err != 0) {
		FAIL("Failed to connect to %s: %d\n", bt_addr_le_str(&addr_found[0]), err);

		return;
	}
	LOG_INF("Connecting to %s", bt_conn_dst_str(conns[0]));

	WAIT_FOR_FLAG(flag_connected);
	connected_member_count++;

	discover_csis(conns[0]);
	discover_csis(conns[0]); /* test that we can discover twice */

	err = bt_le_scan_start(BT_LE_SCAN_ACTIVE, NULL);
	if (err != 0) {
		FAIL("Could not start scan: %d", err);

		return;
	}

	err = k_work_reschedule(&discover_members_timer,
				BT_CSIP_SET_COORDINATOR_DISCOVER_TIMER_VALUE);
	if (err < 0) { /* Can return 0, 1 and 2 for success */
		FAIL("Could not schedule discover_members_timer %d", err);

		return;
	}

	if (primary_inst->info.set_size > 0U) {
		WAIT_FOR_COND(members_found == primary_inst->info.set_size);

		(void)k_work_cancel_delayable(&discover_members_timer);
	} else {
		WAIT_FOR_COND(discover_timed_out);
	}

	err = bt_le_scan_stop();
	if (err != 0) {
		FAIL("Scanning failed to stop (err %d)\n", err);

		return;
	}

	for (uint8_t i = 1U; i < members_found; i++) {
		UNSET_FLAG(flag_connected);
		LOG_INF("Connecting to member[%d] (%s)", i, bt_addr_le_str(&addr_found[i]));
		err = bt_conn_le_create(&addr_found[i], BT_CONN_LE_CREATE_CONN,
					BT_LE_CONN_PARAM_DEFAULT, &conns[i]);
		if (err != 0) {
			FAIL("Failed to connect to %s: %d\n", bt_addr_le_str(&addr_found[i]), err);

			return;
		}

		LOG_INF("Connected to %s", bt_conn_dst_str(conns[i]));
		WAIT_FOR_FLAG(flag_connected);
		connected_member_count++;

		LOG_INF("Doing discovery on member[%u]", i);
		discover_csis(conns[i]);
	}
}

static void disconnect_set(void)
{
	for (uint8_t i = 0U; i < connected_member_count; i++) {
		int err;

		LOG_INF("Disconnecting member[%u] (%s)", i, bt_addr_le_str(&addr_found[i]));
		err = bt_conn_disconnect(conns[i], BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		(void)memset(&set_members[i], 0, sizeof(set_members[i]));
		if (err != 0) {
			FAIL("Failed to do disconnect\n", err);
			return;
		}
	}
}

static void test_main(void)
{
	const struct bt_csip_set_coordinator_set_member *locked_members[CONFIG_BT_MAX_CONN];
	int err;

	init();
	connect_set();

	for (size_t i = 0U; i < ARRAY_SIZE(locked_members); i++) {
		locked_members[i] = set_members[i];
	}

	if (primary_inst->info.rank != 0U) {
		ordered_access(locked_members, connected_member_count, false);
	}

	if (primary_inst->info.lockable) {
		LOG_INF("Locking set");
		err = bt_csip_set_coordinator_lock(locked_members, connected_member_count,
						   &primary_inst->info);
		if (err != 0) {
			FAIL("Failed to do set coordinator lock (%d)", err);
			return;
		}

		WAIT_FOR_COND(set_locked);
	}

	if (primary_inst->info.rank != 0U) {
		ordered_access(locked_members, connected_member_count, primary_inst->info.lockable);
	}

	k_sleep(K_MSEC(1000U)); /* Simulate doing stuff */

	if (primary_inst->info.lockable) {
		LOG_INF("Releasing set");
		err = bt_csip_set_coordinator_release(locked_members, connected_member_count,
						      &primary_inst->info);
		if (err != 0) {
			FAIL("Failed to do set coordinator release (%d)", err);
			return;
		}

		WAIT_FOR_COND(set_unlocked);
	}

	if (primary_inst->info.rank != 0U) {
		ordered_access(locked_members, connected_member_count, false);
	}

	if (primary_inst->info.lockable) {
		/* Lock and unlock again */
		set_locked = false;
		set_unlocked = false;

		LOG_INF("Locking set");
		err = bt_csip_set_coordinator_lock(locked_members, connected_member_count,
						   &primary_inst->info);
		if (err != 0) {
			FAIL("Failed to do set coordinator lock (%d)", err);
			return;
		}

		WAIT_FOR_COND(set_locked);
	}

	k_sleep(K_MSEC(1000U)); /* Simulate doing stuff */

	if (primary_inst->info.lockable) {
		LOG_INF("Releasing set");
		err = bt_csip_set_coordinator_release(locked_members, connected_member_count,
						      &primary_inst->info);
		if (err != 0) {
			FAIL("Failed to do set coordinator release (%d)", err);
			return;
		}

		WAIT_FOR_COND(set_unlocked);
	}

	disconnect_set();

	PASS("All members disconnected\n");
}

static void test_new_sirk(void)
{
	init();
	connect_set();

	backchannel_sync_send_all();
	backchannel_sync_wait_all();

	WAIT_FOR_FLAG(flag_sirk_changed);

	disconnect_set();

	PASS("All members disconnected\n");
}

static void test_new_size_and_rank(void)
{
	init();
	connect_set();

	backchannel_sync_send_all();
	backchannel_sync_wait_all();

	/* We won't get a new rank in a notification. For this test we only verify that we get a new
	 * size
	 */
	WAIT_FOR_FLAG(flag_size_changed);

	disconnect_set();

	PASS("All members disconnected\n");
}

static void test_args(int argc, char *argv[])
{
	for (int argn = 0; argn < argc; argn++) {
		const char *arg = argv[argn];

		if (strcmp(arg, "no-size") == 0) {
			expect_set_size = false;
		} else if (strcmp(arg, "no-rank") == 0) {
			expect_rank = false;
		} else if (strcmp(arg, "no-lock") == 0) {
			expect_lockable = false;
		} else {
			FAIL("Invalid arg: %s", arg);
		}
	}
}

CREATE_FLAG(flag_redeclared_discovered);

static void redeclared_discover_cb(struct bt_conn *conn,
				   const struct bt_csip_set_coordinator_set_member *member, int err,
				   size_t set_count)
{
	const uint8_t sirk[] = TEST_SAMPLE_SIRK;
	const struct bt_csip_set_coordinator_set_info *info;

	ARG_UNUSED(conn);

	if (err != 0 || set_count != 1U) {
		FAIL("CSIP discovery failed (err %d, %zu sets)\n", err, set_count);
		return;
	}

	info = &member->insts[0].info;

	/* The values of the first declarations */
	if (memcmp(info->sirk, sirk, sizeof(info->sirk)) != 0) {
		FAIL("Unexpected SIRK\n");
		return;
	}

	if (info->rank != REDECLARED_CSIS_RANK || info->set_size != REDECLARED_CSIS_SET_SIZE) {
		FAIL("Unexpected rank %u or set size %u\n", info->rank, info->set_size);
		return;
	}

	SET_FLAG(flag_redeclared_discovered);
}

static struct bt_csip_set_coordinator_cb redeclared_cbs = {
	.discover = redeclared_discover_cb,
};

/* The server declares each characteristic twice in its CSIS. Check that the discovery completes,
 * and that the client reads the SIRK, Set Size and Rank of the first declarations. The set member
 * test checks the subscriptions.
 */
static void test_redeclared_chrc(void)
{
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	err = bt_csip_set_coordinator_register_cb(&redeclared_cbs);
	if (err != 0) {
		FAIL("Failed to register CSIP callbacks (err %d)\n", err);
		return;
	}

	bt_le_scan_cb_register(&common_scan_cb);
	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Could not start scanning (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);

	err = bt_csip_set_coordinator_discover(default_conn);
	if (err != 0) {
		FAIL("Failed to discover CSIS (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_redeclared_discovered);

	PASS("CSIP set coordinator with repeated characteristic declarations passed\n");
}

static const struct bst_test_instance test_connect[] = {
	{
		.test_id = "csip_set_coordinator",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_coordinator_new_sirk",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_new_sirk,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_coordinator_new_size_and_rank",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_new_size_and_rank,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_coordinator_redeclared_chrc",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_redeclared_chrc,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_csip_set_coordinator_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_connect);
}
#else
struct bst_test_list *test_csip_set_coordinator_install(struct bst_test_list *tests)
{
	return tests;
}

#endif /* CONFIG_BT_CSIP_SET_COORDINATOR */
