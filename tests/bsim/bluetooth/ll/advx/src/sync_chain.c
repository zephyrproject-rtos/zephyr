/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* Periodic advertising whose AUX_CHAIN_IND follows the AUX_SYNC_IND at an
 * offset that is too large for the periodic sync event to receive it, so that
 * the Controller schedules an auxiliary scan event for it.
 *
 * The periodic advertising is sent by a playback device
 * (test_data/gen_sync_chain.py). The Controller's own advertiser sends all
 * PDUs of a chain at the same distance.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>

#include "bstests.h"
#include "babblekit/testcase.h"

/* Number of times the scanner synchronizes and terminates the sync */
#define SYNC_COUNT   2U
/* Number of reports the scanner receives before it terminates the sync: of an
 * event whose AUX_CHAIN_IND an auxiliary scan event receives, of an event whose
 * AUX_CHAIN_IND the periodic sync event receives, and of another of the first
 * kind
 */
#define REPORT_COUNT 3U

/* The periodic advertising interval and the start of the AUX_CHAIN_IND after
 * the start of the AUX_SYNC_IND where an auxiliary scan event receives it, as
 * in test_data/gen_sync_chain.py
 */
#define INTERVAL_US     50000U
#define CHAIN_OFFSET_US 3000U
/* Time between the points of a periodic advertising event at which the scanner
 * terminates the sync
 */
#define TERM_STEP_US    250U

/* The AdvA, C0:00:00:00:00:07, and the advertising set of the periodic
 * advertising, as in test_data/gen_sync_chain.py
 */
static const struct bt_le_per_adv_sync_param sync_param = {
	.addr = {
		.type = BT_ADDR_LE_RANDOM,
		.a = {{0x07, 0x00, 0x00, 0x00, 0x00, 0xC0}},
	},
	.sid = 13U,
	/* 1 s */
	.timeout = 100U,
};

static K_SEM_DEFINE(sem_report, 0, 1);

static void recv_cb(struct bt_le_per_adv_sync *sync,
		    const struct bt_le_per_adv_sync_recv_info *info, struct net_buf_simple *buf)
{
	/* The AD data of the AUX_SYNC_IND and of the AUX_CHAIN_IND, as in
	 * test_data/gen_sync_chain.py
	 */
	static const uint8_t data[] = {
		0x02, BT_DATA_MANUFACTURER_DATA, 0x51, 0x02, BT_DATA_MANUFACTURER_DATA, 0x52,
	};

	TEST_ASSERT((buf->len == sizeof(data)) && (memcmp(buf->data, data, sizeof(data)) == 0),
		    "Report without the data of both PDUs (%u octets)", buf->len);

	k_sem_give(&sem_report);
}

/* An AUX_CHAIN_IND received by an auxiliary scan event, followed by the next
 * periodic advertising event and by the termination of the sync.
 *
 * Only every second periodic advertising event has the large offset. In the
 * events in between, the periodic sync event receives the AUX_CHAIN_IND.
 *
 * The scanner synchronizes to an event of the first kind and receives the
 * reports of three events, each with the data of both PDUs. It terminates the
 * sync as soon as the third report is complete, which is right after an
 * auxiliary scan event. Afterwards it has to be able to do the same again.
 */
static void test_sync_chain_term(void)
{
	static struct bt_le_per_adv_sync_cb sync_cb = {
		.recv = recv_cb,
	};
	struct bt_le_per_adv_sync *sync;
	int err;

	TEST_START("sync_chain_term");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_le_per_adv_sync_cb_register(&sync_cb);
	TEST_ASSERT(err == 0, "Callback register failed (err %d)", err);

	for (uint32_t i = 0U; i < SYNC_COUNT; i++) {
		k_sem_reset(&sem_report);

		err = bt_le_per_adv_sync_create(&sync_param, &sync);
		TEST_ASSERT(err == 0, "Sync %u create failed (err %d)", i, err);

		for (uint32_t j = 0U; j < REPORT_COUNT; j++) {
			/* The periodic advertising interval is 50 ms, and the
			 * scanner synchronizes within a few intervals
			 */
			err = k_sem_take(&sem_report, K_SECONDS(5));
			TEST_ASSERT(err == 0, "No report %u of sync %u", j, i);
		}

		err = bt_le_per_adv_sync_delete(sync);
		TEST_ASSERT(err == 0, "Sync %u terminate failed (err %d)", i, err);
	}

	TEST_PASS_AND_EXIT("sync_chain_term");
}

/* Periodic advertising sync terminated at points in time from the
 * AUX_SYNC_IND to the end of the AUX_CHAIN_IND, for which the Controller
 * schedules an auxiliary scan event: before the ticker of that event expires,
 * while the event waits in the prepare pipeline, while it runs, and right
 * after it.
 *
 * Every periodic advertising event has the large offset. The scanner scans
 * continuously, so that the auxiliary scan event has to wait in the prepare
 * pipeline until the scan window yields. The scanner synchronizes, and in the
 * periodic advertising event after a report it terminates the sync, at a later
 * point of that event each time. Synchronizing again shows that the Controller
 * still works after each of them.
 */
static void test_sync_chain_term_sched(void)
{
	static struct bt_le_per_adv_sync_cb sync_cb = {
		.recv = recv_cb,
	};
	struct bt_le_per_adv_sync *sync;
	int err;

	TEST_START("sync_chain_term_sched");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_le_per_adv_sync_cb_register(&sync_cb);
	TEST_ASSERT(err == 0, "Callback register failed (err %d)", err);

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE_CONTINUOUS, NULL);
	TEST_ASSERT(err == 0, "Scan start failed (err %d)", err);

	for (uint32_t offset_us = TERM_STEP_US; offset_us <= CHAIN_OFFSET_US;
	     offset_us += TERM_STEP_US) {
		k_sem_reset(&sem_report);

		err = bt_le_per_adv_sync_create(&sync_param, &sync);
		TEST_ASSERT(err == 0, "Sync create failed (offset %u us, err %d)", offset_us, err);

		/* The periodic advertising interval is 50 ms, and the
		 * scanner synchronizes within a few intervals
		 */
		err = k_sem_take(&sem_report, K_SECONDS(5));
		TEST_ASSERT(err == 0, "No report (offset %u us)", offset_us);

		/* No event marks the point in time at which the sync is to be
		 * terminated: the Host gets nothing between the two PDUs. The
		 * report comes at the end of the AUX_CHAIN_IND, which takes
		 * 0.1 ms, so this sleep ends offset_us plus 0.1 ms after the
		 * start of the next AUX_SYNC_IND, plus what the sleep is
		 * rounded up by to system ticks.
		 */
		(void)k_sleep(K_USEC(INTERVAL_US - CHAIN_OFFSET_US + offset_us));

		err = bt_le_per_adv_sync_delete(sync);
		TEST_ASSERT(err == 0, "Sync terminate failed (offset %u us, err %d)", offset_us,
			    err);
	}

	TEST_PASS_AND_EXIT("sync_chain_term_sched");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "sync_chain_term",
		.test_descr = "Periodic advertising sync terminated after an auxiliary scan event "
			      "has received the AUX_CHAIN_IND",
		.test_main_f = test_sync_chain_term,
	},
	{
		.test_id = "sync_chain_term_sched",
		.test_descr = "Periodic advertising sync terminated while an auxiliary scan event "
			      "is scheduled for the AUX_CHAIN_IND",
		.test_main_f = test_sync_chain_term_sched,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_sync_chain_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
