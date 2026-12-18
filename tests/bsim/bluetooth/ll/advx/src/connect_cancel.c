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
 * conn_cancel_init: the advertising is sent by a playback device
 * (test_data/gen_connect_cancel.py) with the AUX_ADV_IND so close to the
 * ADV_EXT_INDs that the primary scan event receives it and sends the
 * AUX_CONNECT_REQ. The playback device does not answer, so the connection is
 * never established.
 *
 * conn_cancel_init_ext_adv: the advertising is sent by the Controller of
 * conn_cancel_adv, which sends the AUX_ADV_IND 1 ms or more after the
 * ADV_EXT_INDs, so an auxiliary scan event receives it and sends the
 * AUX_CONNECT_REQ. Cancellations that come too late leave an established
 * connection, which the initiator disconnects. Afterwards the initiator also has
 * to still be able to connect.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/net/buf.h>

#include "bstests.h"
#include "babblekit/flags.h"
#include "babblekit/testcase.h"
#include "testlib/conn.h"

/* Number of connection creations that are cancelled */
#define CANCEL_COUNT                  400U
/* Cancellation delays are spread over the advertising interval of the
 * playback device, 10 ms, in steps of a prime number of microseconds.
 */
#define CANCEL_DELAY_RANGE_US         10000U
#define CANCEL_DELAY_STEP_US          7919U
/* For conn_cancel_init_ext_adv, a little more than the 20 ms advertising
 * interval of conn_cancel_adv plus the maximum advDelay of 10 ms
 */
#define EXT_ADV_CANCEL_DELAY_RANGE_US 40000U

/* The AdvA of the advertising, C0:00:00:00:00:05, and its AD data, as in
 * test_data/gen_connect_cancel.py
 */
static const bt_addr_le_t adv_addr = {
	.type = BT_ADDR_LE_RANDOM,
	.a = {{0x05, 0x00, 0x00, 0x00, 0x00, 0xC0}},
};
static const uint8_t adv_data[] = {0x02, BT_DATA_MANUFACTURER_DATA, 0x5A};

/* The static random identity address of conn_cancel_adv, C0:00:00:00:00:06 */
static const bt_addr_le_t ext_adv_addr = {
	.type = BT_ADDR_LE_RANDOM,
	.a = {{0x06, 0x00, 0x00, 0x00, 0x00, 0xC0}},
};

/* Manufacturer Specific Data of conn_cancel_adv, long enough to be sent in the
 * AUX_ADV_IND only
 */
static const uint8_t ext_adv_mfg_data[] = {0xff, 0xff, 0x00, 0x01, 0x02, 0x03, 0x04,
					   0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
					   0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11};

static const bt_addr_le_t *expected_addr;
static const uint8_t *expected_data;
static uint16_t expected_data_len;

static K_SEM_DEFINE(sem_connected, 0, 1);
static K_SEM_DEFINE(sem_disconnected, 0, 1);
static uint8_t connected_err;

static DEFINE_FLAG(flag_aux_data);

static void connected(struct bt_conn *conn, uint8_t err)
{
	connected_err = err;
	k_sem_give(&sem_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	k_sem_give(&sem_disconnected);
}

static struct bt_conn_cb conn_cb = {
	.connected = connected,
	.disconnected = disconnected,
};

static void scan_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	if (bt_addr_le_eq(info->addr, expected_addr) &&
	    (info->adv_props & BT_GAP_ADV_PROP_EXT_ADV) && (buf->len == expected_data_len) &&
	    (memcmp(buf->data, expected_data, expected_data_len) == 0)) {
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

static void init_common(const bt_addr_le_t *addr, const uint8_t *data, uint16_t data_len)
{
	int err;

	expected_addr = addr;
	expected_data = data;
	expected_data_len = data_len;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "Callback register failed (err %d)", err);

	err = bt_le_scan_cb_register(&scan_cb);
	TEST_ASSERT(err == 0, "Scan callback register failed (err %d)", err);
}

/* Creates connections to addr and cancels them after delays spread over
 * delay_range_us. If may_connect, a cancellation that comes too late leaves an
 * established connection, which is disconnected.
 */
static void conn_cancel_loop(const bt_addr_le_t *addr, uint32_t delay_range_us, bool may_connect)
{
	struct bt_conn *conn;
	int err;

	/* The advertising is received before any cancellation */
	aux_data_check();

	for (uint32_t i = 0U; i < CANCEL_COUNT; i++) {
		uint32_t delay_us = (i * CANCEL_DELAY_STEP_US) % delay_range_us;

		conn = NULL;
		k_sem_reset(&sem_connected);
		k_sem_reset(&sem_disconnected);

		err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT,
					&conn);
		TEST_ASSERT(err == 0, "Connection create %u failed (err %d)", i, err);

		/* k_busy_wait() for a delay with microsecond resolution */
		k_busy_wait(delay_us);

		/* Cancels the connection creation, or disconnects if the
		 * connection was established in the meantime
		 */
		err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		TEST_ASSERT((err == 0) || (may_connect && (err == -ENOTCONN)),
			    "Cancel %u failed (err %d)", i, err);

		err = k_sem_take(&sem_connected, K_SECONDS(5));
		TEST_ASSERT(err == 0, "No connection complete for %u", i);

		if (connected_err == BT_HCI_ERR_SUCCESS) {
			TEST_ASSERT(may_connect,
				    "Connection %u established without an AUX_CONNECT_RSP", i);

			(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
			err = k_sem_take(&sem_disconnected, K_SECONDS(5));
			TEST_ASSERT(err == 0, "No disconnection for %u", i);
		}

		bt_conn_unref(conn);
	}

	aux_data_check();
}

static void test_conn_cancel_init(void)
{
	TEST_START("conn_cancel_init");

	init_common(&adv_addr, adv_data, sizeof(adv_data));

	conn_cancel_loop(&adv_addr, CANCEL_DELAY_RANGE_US, false);

	TEST_PASS_AND_EXIT("conn_cancel_init");
}

static void test_conn_cancel_init_ext_adv(void)
{
	struct bt_conn *conn = NULL;
	int err;

	TEST_START("conn_cancel_init_ext_adv");

	/* The AD structure that carries ext_adv_mfg_data */
	static uint8_t ad_data[2U + sizeof(ext_adv_mfg_data)];

	ad_data[0] = 1U + sizeof(ext_adv_mfg_data);
	ad_data[1] = BT_DATA_MANUFACTURER_DATA;
	memcpy(&ad_data[2], ext_adv_mfg_data, sizeof(ext_adv_mfg_data));
	init_common(&ext_adv_addr, ad_data, sizeof(ad_data));

	conn_cancel_loop(&ext_adv_addr, EXT_ADV_CANCEL_DELAY_RANGE_US, true);

	err = bt_testlib_connect(&ext_adv_addr, &conn);
	TEST_ASSERT(err == 0, "Connection after the cancellations failed (err %d)", err);
	bt_testlib_conn_unref(&conn);

	TEST_PASS_AND_EXIT("conn_cancel_init_ext_adv");
}

static void test_conn_cancel_adv(void)
{
	/* 20 ms advertising interval */
	const struct bt_le_adv_param param =
		BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_CONNECTABLE |
				     BT_LE_ADV_OPT_ONE_TIME, 0x20, 0x20, NULL);
	const struct bt_data ad[] = {
		BT_DATA(BT_DATA_MANUFACTURER_DATA, ext_adv_mfg_data, sizeof(ext_adv_mfg_data)),
	};
	bt_addr_le_t addr = ext_adv_addr;
	struct bt_le_ext_adv *adv;
	int err;

	TEST_START("conn_cancel_adv");

	err = bt_id_create(&addr, NULL);
	TEST_ASSERT(err >= 0, "Identity create failed (err %d)", err);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "Callback register failed (err %d)", err);

	err = bt_le_ext_adv_create(&param, NULL, &adv);
	TEST_ASSERT(err == 0, "Advertising set create failed (err %d)", err);

	err = bt_le_ext_adv_set_data(adv, ad, ARRAY_SIZE(ad), NULL, 0);
	TEST_ASSERT(err == 0, "Advertising data set failed (err %d)", err);

	err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
	TEST_ASSERT(err == 0, "Advertising start failed (err %d)", err);

	TEST_PASS("conn_cancel_adv");

	/* Advertise again after each connection, also the ones the initiator
	 * cancelled after sending the AUX_CONNECT_REQ, which end with the
	 * Connection Failed to be Established error
	 */
	while (true) {
		k_sem_take(&sem_connected, K_FOREVER);
		k_sem_take(&sem_disconnected, K_FOREVER);

		err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
		TEST_ASSERT(err == 0, "Advertising restart failed (err %d)", err);
	}
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "conn_cancel_init",
		.test_descr = "Initiator cancelling extended connection creation at varying times",
		.test_main_f = test_conn_cancel_init,
	},
	{
		.test_id = "conn_cancel_init_ext_adv",
		.test_descr = "Initiator cancelling extended connection creation to the "
			      "Controller's advertising at varying times",
		.test_main_f = test_conn_cancel_init_ext_adv,
	},
	{
		.test_id = "conn_cancel_adv",
		.test_descr = "Connectable extended advertising, advertising again after each "
			      "connection",
		.test_main_f = test_conn_cancel_adv,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_connect_cancel_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
