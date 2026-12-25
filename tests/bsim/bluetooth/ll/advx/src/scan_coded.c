/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>

#include "bstests.h"
#include "babblekit/testcase.h"

/* The shortest advertising interval of extended advertising */
#define ADV_INTERVAL BT_GAP_MS_TO_ADV_INTERVAL(20)

/* The shortest scan interval and scan window. The scanner starts its receiver
 * anew for every scan window, so with this interval it does so 400 times a
 * second, each time at another offset to the PDUs of the advertiser.
 */
#define SCAN_INTERVAL BT_GAP_US_TO_SCAN_INTERVAL(2500)
#define SCAN_WINDOW   BT_GAP_US_TO_SCAN_WINDOW(2500)

/* How long the scanner has to keep scanning. No event tells that a scan window
 * has started while the preamble of an ADV_EXT_IND was on air, so the test
 * scans for a time in which that happens several times, whatever the random
 * advertising delays are: at least 4 times in each of 40 runs with different
 * random seeds.
 */
#define SCAN_DURATION K_SECONDS(20)

static atomic_t report_count;

static void test_scan_coded_adv(void)
{
	const struct bt_le_adv_param param = BT_LE_ADV_PARAM_INIT(
		BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_CODED, ADV_INTERVAL, ADV_INTERVAL, NULL);
	struct bt_le_ext_adv *adv;
	int err;

	TEST_START("scan_coded_adv");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_le_ext_adv_create(&param, NULL, &adv);
	TEST_ASSERT(err == 0, "Advertising set create failed (err %d)", err);

	err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
	TEST_ASSERT(err == 0, "Advertising start failed (err %d)", err);

	/* The scanner checks that it receives the advertising */
	TEST_PASS("scan_coded_adv");
}

static void scan_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	ARG_UNUSED(buf);

	if (info->primary_phy == BT_GAP_LE_PHY_CODED) {
		(void)atomic_inc(&report_count);
	}
}

static void test_scan_coded_scan(void)
{
	static struct bt_le_scan_cb scan_cb = {
		.recv = scan_recv,
	};
	const struct bt_le_scan_param param = BT_LE_SCAN_PARAM_INIT(
		BT_LE_SCAN_TYPE_PASSIVE, BT_LE_SCAN_OPT_CODED | BT_LE_SCAN_OPT_NO_1M, SCAN_INTERVAL,
		SCAN_WINDOW);
	int err;

	TEST_START("scan_coded_scan");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_le_scan_cb_register(&scan_cb);
	TEST_ASSERT(err == 0, "Scan callback register failed (err %d)", err);

	err = bt_le_scan_start(&param, NULL);
	TEST_ASSERT(err == 0, "Scan start failed (err %d)", err);

	(void)k_sleep(SCAN_DURATION);

	TEST_ASSERT(atomic_get(&report_count) > 0, "No advertising report on LE Coded");

	TEST_PASS_AND_EXIT("scan_coded_scan");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "scan_coded_adv",
		.test_descr = "Extended advertising on LE Coded with the shortest interval",
		.test_main_f = test_scan_coded_adv,
	},
	{
		.test_id = "scan_coded_scan",
		.test_descr = "Scanning on LE Coded with the shortest back to back scan windows",
		.test_main_f = test_scan_coded_scan,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_scan_coded_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
