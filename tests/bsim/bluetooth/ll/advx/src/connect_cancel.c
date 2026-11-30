/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Develco A/S
 * SPDX-License-Identifier: Apache-2.0
 */

/* Extended connection creation cancelled at varying times.
 *
 * The initiator repeatedly creates a connection to connectable extended
 * advertising and cancels it after a varying delay, so that some of the
 * cancellations land between the AUX_CONNECT_REQ and the handling of the
 * AUX_CONNECT_RSP. The Controller reserves two rx nodes when it sets up the
 * AUX_CONNECT_REQ, which it has to release when the connection creation is
 * cancelled. Afterwards the initiator has to still receive the auxiliary PDU
 * data of the advertising.
 *
 * The advertising is sent by a playback device (test_data/gen_connect_cancel.py)
 * with the AUX_ADV_IND so close to the ADV_EXT_INDs that the primary scan event
 * receives it and sends the AUX_CONNECT_REQ. The playback device does not
 * answer, so the connection is never established.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>

#include "bstests.h"
#include "babblekit/flags.h"
#include "babblekit/testcase.h"

/* Number of connection creations that are cancelled */
#define CANCEL_COUNT          400U
/* Cancellation delays are spread over the advertising interval of the
 * playback device, 10 ms, in steps of a prime number of microseconds.
 */
#define CANCEL_DELAY_RANGE_US 10000U
#define CANCEL_DELAY_STEP_US  7919U

/* The AdvA of the advertising, C0:00:00:00:00:05, and its AD data, as in
 * test_data/gen_connect_cancel.py
 */
static const bt_addr_le_t adv_addr = {
	.type = BT_ADDR_LE_RANDOM,
	.a = {{0x05, 0x00, 0x00, 0x00, 0x00, 0xC0}},
};
static const uint8_t adv_data[] = {0x02, BT_DATA_MANUFACTURER_DATA, 0x5A};

static K_SEM_DEFINE(sem_connected, 0, 1);
static uint8_t connected_err;

DEFINE_FLAG_STATIC(flag_aux_data);

static void connected(struct bt_conn *conn, uint8_t err)
{
	connected_err = err;
	k_sem_give(&sem_connected);
}

static struct bt_conn_cb conn_cb = {
	.connected = connected,
};

static void scan_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	if (bt_addr_le_eq(info->addr, &adv_addr) && (info->adv_props & BT_GAP_ADV_PROP_EXT_ADV) &&
	    (buf->len == sizeof(adv_data)) &&
	    (memcmp(buf->data, adv_data, sizeof(adv_data)) == 0)) {
		SET_FLAG(flag_aux_data);
	}
}

static struct bt_le_scan_cb scan_cb = {
	.recv = scan_recv,
};

static void aux_data_check(void)
{
	int err;

	UNSET_FLAG(flag_aux_data);

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE_CONTINUOUS, NULL);
	TEST_ASSERT(err == 0, "Scan start failed (err %d)", err);

	for (uint32_t i = 0U; (i < 50U) && !IS_FLAG_SET(flag_aux_data); i++) {
		k_sleep(K_MSEC(100));
	}

	err = bt_le_scan_stop();
	TEST_ASSERT(err == 0, "Scan stop failed (err %d)", err);

	TEST_ASSERT(IS_FLAG_SET(flag_aux_data), "No AUX_ADV_IND data received");
}

static void test_conn_cancel_init(void)
{
	struct bt_conn *conn;
	int err;

	TEST_START("conn_cancel_init");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "Callback register failed (err %d)", err);

	err = bt_le_scan_cb_register(&scan_cb);
	TEST_ASSERT(err == 0, "Scan callback register failed (err %d)", err);

	/* The advertising is received before any cancellation */
	aux_data_check();

	for (uint32_t i = 0U; i < CANCEL_COUNT; i++) {
		uint32_t delay_us = (i * CANCEL_DELAY_STEP_US) % CANCEL_DELAY_RANGE_US;

		conn = NULL;
		k_sem_reset(&sem_connected);

		err = bt_conn_le_create(&adv_addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT,
					&conn);
		TEST_ASSERT(err == 0, "Connection create %u failed (err %d)", i, err);

		/* k_busy_wait() for a delay with microsecond resolution */
		k_busy_wait(delay_us);

		/* Cancels the connection creation */
		err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		TEST_ASSERT(err == 0, "Cancel %u failed (err %d)", i, err);

		err = k_sem_take(&sem_connected, K_SECONDS(5));
		TEST_ASSERT(err == 0, "No connection complete for %u", i);
		TEST_ASSERT(connected_err != BT_HCI_ERR_SUCCESS,
			    "Connection %u established without an AUX_CONNECT_RSP", i);

		bt_conn_unref(conn);
	}

	aux_data_check();

	TEST_PASS_AND_EXIT("conn_cancel_init");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "conn_cancel_init",
		.test_descr = "Initiator cancelling extended connection creation at varying times",
		.test_main_f = test_conn_cancel_init,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_connect_cancel_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
