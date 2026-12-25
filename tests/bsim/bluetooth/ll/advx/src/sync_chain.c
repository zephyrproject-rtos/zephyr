/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* Periodic advertising whose AUX_CHAIN_IND is received by an auxiliary scan
 * event, followed by the next periodic advertising event and by the
 * termination of the sync.
 *
 * The periodic advertising is sent by a playback device
 * (test_data/gen_sync_chain.py). In every second periodic advertising event
 * the AUX_CHAIN_IND follows the AUX_SYNC_IND at an offset that is too large
 * for the periodic sync event to receive it, so the Controller schedules an
 * auxiliary scan event for it. In the events in between, the periodic sync
 * event receives the AUX_CHAIN_IND. The Controller's own advertiser sends all
 * PDUs of a chain at the same distance.
 *
 * The scanner synchronizes to an event of the first kind and receives the
 * reports of three events, each with the data of both PDUs. It terminates the
 * sync as soon as the third report is complete, which is right after an
 * auxiliary scan event. Afterwards it has to be able to do the same again.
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

static void test_sync_chain_term(void)
{
	static struct bt_le_per_adv_sync_cb sync_cb = {
		.recv = recv_cb,
	};
	/* The AdvA, C0:00:00:00:00:07, and the advertising set of the periodic
	 * advertising, as in test_data/gen_sync_chain.py
	 */
	const struct bt_le_per_adv_sync_param param = {
		.addr = {
			.type = BT_ADDR_LE_RANDOM,
			.a = {{0x07, 0x00, 0x00, 0x00, 0x00, 0xC0}},
		},
		.sid = 13U,
		/* 1 s */
		.timeout = 100U,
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

		err = bt_le_per_adv_sync_create(&param, &sync);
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

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "sync_chain_term",
		.test_descr = "Periodic advertising sync terminated after an auxiliary scan event "
			      "has received the AUX_CHAIN_IND",
		.test_main_f = test_sync_chain_term,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_sync_chain_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
