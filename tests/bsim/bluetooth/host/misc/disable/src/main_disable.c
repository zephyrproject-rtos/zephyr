/* main_disable.c - Application main entry point */

/*
 * Copyright (c) 2022 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/bluetooth/bluetooth.h>

#define LOG_MODULE_NAME main_disable
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LOG_MODULE_NAME, LOG_LEVEL_DBG);

#include "babblekit/testcase.h"
#include "babblekit/flags.h"
#include "common.h"

extern enum bst_result_t bst_result;

#define NUM_ITERATIONS 35

static void test_disable_main(void)
{
	for (int i = 0; i < NUM_ITERATIONS; i++) {
		int err;

		err = bt_enable(NULL);
		if (err != 0) {
			TEST_FAIL("Enable failed (err %d)", err);
		}

		err = bt_disable();
		if (err) {
			TEST_FAIL("Enable failed (err %d)", err);
		}
	}

	TEST_PASS("Disable test passed");
}

static void test_disable_set_default_id(void)
{
	/* FIXME: Temporary workaround to get around a bug in the controller.
	 * The controller gets stuck in the POWER_CLOCK ISR without this.
	 * See open PR: https://github.com/zephyrproject-rtos/zephyr/pull/73342
	 * for more details.
	 */
	k_sleep(K_MSEC(1));

	for (int i = 0; i < NUM_ITERATIONS; i++) {
		int err;
		size_t id_count;
		bt_addr_le_t stored_id;
		bt_addr_le_t addr = {.type = BT_ADDR_LE_RANDOM,
				     .a = {.val = {i, 2, 3, 4, 5, 0xc0}}};

		err = bt_id_create(&addr, NULL);
		if (err != 0) {
			TEST_FAIL("Creating ID failed (err %d)", err);
		}

		err = bt_enable(NULL);
		if (err != 0) {
			TEST_FAIL("Enable failed (err %d)", err);
		}

		bt_id_get(NULL, &id_count);
		if (id_count != 1) {
			TEST_FAIL("Expected only one ID, but got: %u", id_count);
		}

		id_count = 1;
		bt_id_get(&stored_id, &id_count);
		if (id_count != 1) {
			TEST_FAIL("Expected only one ID, but got: %u", id_count);
		}

		if (!bt_addr_le_eq(&stored_id, &addr)) {
			TEST_FAIL("Expected stored ID to be equal to set ID: %s, %s",
				  bt_addr_le_str(&addr), bt_addr_le_str(&stored_id));
		}

		err = bt_disable();
		if (err) {
			TEST_FAIL("Enable failed (err %d)", err);
		}
	}

	TEST_PASS("Disable set default ID test passed");
}

K_SEM_DEFINE(ready_sem, 0, 1);

static void ready_cb(int err)
{
	if (err != 0) {
		TEST_FAIL("bt_enable ready callback error %d", err);
	} else {
		k_sem_give(&ready_sem);
	}
}

static void test_disable_async_init(void)
{
	/* Call bt_enable() with a ready callback so bt_init() runs
	 * asynchronously on the system workqueue. Immediately call
	 * bt_disable(); it must return -EAGAIN because init is still
	 * in progress.
	 *
	 * k_sched_lock() prevents the workqueue from running until
	 * k_sched_unlock() is called, so bt_disable() is guaranteed to
	 * observe the init work item as queued regardless of
	 * controller behavior.
	 */
	int err;

	k_sched_lock();

	err = bt_enable(ready_cb);
	if (err != 0) {
		k_sched_unlock();
		TEST_FAIL("bt_enable failed (err %d)", err);
	}

	err = bt_disable();
	k_sched_unlock();
	if (err != -EAGAIN) {
		TEST_FAIL("Expected -EAGAIN from bt_disable before init complete, got %d", err);
	}

	/* Wait for init to finish, then disable properly. */
	k_sem_take(&ready_sem, K_FOREVER);

	err = bt_disable();
	if (err != 0) {
		TEST_FAIL("bt_disable after init failed (err %d)", err);
	}

	TEST_PASS("disable async init test passed");
}

/* Delay between starting the roles and bt_disable(), swept in steps that are
 * not a multiple of the radio event timing, so that some iterations disable
 * the controller while the LLL preempt timeout ticker is still running. The
 * extended advertising auxiliary events overlap with the scan window.
 */
#define DISABLE_DELAY_STEP_US 37U
#define DISABLE_DELAY_MAX_US  3000U

static void scan_recv(const bt_addr_le_t *addr, int8_t rssi, uint8_t adv_type,
		      struct net_buf_simple *buf)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(rssi);
	ARG_UNUSED(adv_type);
	ARG_UNUSED(buf);
}

static void test_disable_with_adv_scan(void)
{
	const struct bt_le_scan_param scan_param = {
		.type = BT_LE_SCAN_TYPE_PASSIVE,
		.interval = BT_GAP_MS_TO_SCAN_INTERVAL(20U),
		.window = BT_GAP_MS_TO_SCAN_WINDOW(10U),
	};
	struct bt_le_ext_adv *adv;

	for (uint32_t delay_us = 0U; delay_us < DISABLE_DELAY_MAX_US;
	     delay_us += DISABLE_DELAY_STEP_US) {
		int err;

		err = bt_enable(NULL);
		if (err != 0) {
			TEST_FAIL("Enable failed (err %d)", err);
		}

		err = bt_le_ext_adv_create(BT_LE_ADV_PARAM(BT_LE_ADV_OPT_EXT_ADV,
							   BT_GAP_MS_TO_ADV_INTERVAL(20U),
							   BT_GAP_MS_TO_ADV_INTERVAL(20U), NULL),
					   NULL, &adv);
		if (err != 0) {
			TEST_FAIL("Advertising set failed to be created (err %d)", err);
		}

		err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
		if (err != 0) {
			TEST_FAIL("Advertising failed to start (err %d)", err);
		}

		err = bt_le_scan_start(&scan_param, scan_recv);
		if (err != 0) {
			TEST_FAIL("Scanning failed to start (err %d)", err);
		}

		k_sleep(K_USEC(delay_us));

		err = bt_disable();
		if (err != 0) {
			TEST_FAIL("Disable failed (err %d)", err);
		}
	}

	TEST_PASS("Disable with extended advertising and scanning test passed");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "disable",
		.test_descr = "disable_test",
		.test_main_f = test_disable_main
	},
	{
		.test_id = "disable_set_default_id",
		.test_descr = "disable_test where each iteration sets the default ID",
		.test_main_f = test_disable_set_default_id
	},
	{
		.test_id = "disable_async_init",
		.test_descr = "bt_disable during async bt_init returns -EAGAIN",
		.test_main_f = test_disable_async_init
	},
	{
		.test_id = "disable_with_adv_scan",
		.test_descr = "bt_disable while extended advertising and scanning",
		.test_main_f = test_disable_with_adv_scan
	},
	BSTEST_END_MARKER
};

struct bst_test_list *test_main_disable_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
