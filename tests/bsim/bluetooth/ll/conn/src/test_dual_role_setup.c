/*
 * Copyright (c) 2026 Alex Pruteanu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "babblekit/testcase.h"
#include "bstests.h"

/* A dual-role DUT maintains an active 7.5 ms central connection to device 0
 * while accepting 15 ms peripheral connections from device 2. Device 2 holds a
 * 15 ms anchor link to device 3 so CONFIG_BT_CTLR_SCHED_ADVANCED emits a
 * non-zero transmitWindowOffset and 2.5 ms transmitWindowSize (with up to
 * 1.25 ms slack before the central's first packet). Sweeping device 2's anchor
 * phase across the 7.5 ms period and 3 sub-offsets across the 1.25 ms quantum
 * (with CONFIG_BT_CTLR_PERIPHERAL_RESERVE_MAX=n so the DUT's initial slot
 * reservation does not hide LLL preemption behind ticker slot avoidance)
 * places the DUT's 7.5 ms central event inside the peripheral's establishment
 * transmit window. Every connection must establish without
 * BT_HCI_ERR_CONN_FAIL_TO_ESTAB (0x3e) and without dropping the central link.
 */

#define PHASE_STEPS    25U
#define SUB_OFFSETS    3U
#define ROUNDS         (PHASE_STEPS * SUB_OFFSETS)
#define PHASE_STEP_US  300U /* 25 * 300 us = 7500 us full central period */
#define SUB_STEP_US    417U /* one-third of 1250 us win_offset quantum */
#define FIRST_ROUND_MS 150U
#define ROUND_MS       270U /* 36 * 7.5 ms (exact multiple of central period) */
#define DUT_ADV_MS     45U
#define WAIT_MS        1500U
#define CONN_HOLD_MS   135U /* 9 events at 15 ms > 6-event connect_expire */

#define CENTRAL_INT    0x0006 /* 7.5 ms */
#define PERIPH_INT     0x000c /* 15 ms (2:1 multiple of 7.5 ms) */
#define ADV_INT        0x0020 /* 20 ms */
#define SCAN_INT       0x0060
#define SCAN_WIN       0x0060

static void round_wait(uint32_t round, uint32_t offset_ms)
{
	k_sleep(K_TIMEOUT_ABS_MS(FIRST_ROUND_MS + (round * ROUND_MS) + offset_ms));
}

static const bt_addr_le_t peer_periph_addr = {
	.type = BT_ADDR_LE_RANDOM,
	.a.val = {0x01, 0x00, 0x00, 0x00, 0x00, 0xc0},
};

static const bt_addr_le_t dut_addr = {
	.type = BT_ADDR_LE_RANDOM,
	.a.val = {0x02, 0x00, 0x00, 0x00, 0x00, 0xc0},
};

static const bt_addr_le_t anchor_addr = {
	.type = BT_ADDR_LE_RANDOM,
	.a.val = {0x04, 0x00, 0x00, 0x00, 0x00, 0xc0},
};

static const struct bt_data adv_data[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
};

static void create_identity(const bt_addr_le_t *id_addr, uint8_t irk_seed)
{
	bt_addr_le_t addr = *id_addr;
	uint8_t irk[16] = {irk_seed};
	int err;

	err = bt_id_create(&addr, IS_ENABLED(CONFIG_BT_PRIVACY) ? irk : NULL);
	TEST_ASSERT(err == BT_ID_DEFAULT, "Identity creation failed (err %d)", err);
}

/* ---------- Device 0: peripheral on continuous 7.5 ms link to DUT ---------- */

static K_SEM_DEFINE(peer_periph_up_sem, 0, 1);

static void peer_periph_connected(struct bt_conn *conn, uint8_t err)
{
	TEST_ASSERT(err == 0U, "Peer peripheral connect failed (0x%02x)", err);
	k_sem_give(&peer_periph_up_sem);
}

static void peer_periph_disconnected(struct bt_conn *conn, uint8_t reason)
{
	TEST_FAIL("7.5 ms peer peripheral link dropped unexpectedly (0x%02x)", reason);
}

static void test_dual_role_peer_periph_main(void)
{
	static struct bt_conn_cb conn_cb = {
		.connected = peer_periph_connected,
		.disconnected = peer_periph_disconnected,
	};
	const struct bt_le_adv_param adv_param = {
		.id = BT_ID_DEFAULT,
		.options = BT_LE_ADV_OPT_CONN | BT_LE_ADV_OPT_USE_IDENTITY,
		.interval_min = ADV_INT,
		.interval_max = ADV_INT,
	};
	int err;

	TEST_START("dual_role_peer_periph");

	create_identity(&peer_periph_addr, 0x01U);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	bt_conn_cb_register(&conn_cb);

	err = bt_le_adv_start(&adv_param, adv_data, ARRAY_SIZE(adv_data), NULL, 0);
	TEST_ASSERT(err == 0, "Advertising start failed (err %d)", err);

	err = k_sem_take(&peer_periph_up_sem, K_MSEC(WAIT_MS));
	TEST_ASSERT(err == 0, "DUT did not connect to peer peripheral");

	TEST_PASS("dual_role_peer_periph");
}

/* ---------- Device 1: dual-role DUT (7.5 ms central + connectable adv) ---------- */

static struct bt_conn *dut_central_conn;
static struct bt_conn *dut_periph_conn;
static K_SEM_DEFINE(dut_central_up_sem, 0, 1);
static K_SEM_DEFINE(dut_periph_disc_sem, 0, 1);
static uint8_t dut_periph_disc_reason;

static void dut_connected(struct bt_conn *conn, uint8_t err)
{
	if (conn == dut_central_conn) {
		TEST_ASSERT(err == 0U, "DUT central link failed (0x%02x)", err);
		k_sem_give(&dut_central_up_sem);
		return;
	}

	TEST_ASSERT(err == 0U, "DUT peripheral link failed (0x%02x)", err);
	dut_periph_conn = bt_conn_ref(conn);
}

static void dut_disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn == dut_central_conn) {
		TEST_FAIL("DUT 7.5 ms central link dropped (0x%02x)", reason);
		return;
	}

	dut_periph_disc_reason = reason;
	bt_conn_drop(&dut_periph_conn);
	k_sem_give(&dut_periph_disc_sem);
}

static void test_dual_role_dut_main(void)
{
	static struct bt_conn_cb conn_cb = {
		.connected = dut_connected,
		.disconnected = dut_disconnected,
	};
	const struct bt_conn_le_create_param create_param =
		BT_CONN_LE_CREATE_PARAM_INIT(BT_CONN_LE_OPT_NONE, SCAN_INT, SCAN_WIN);
	const struct bt_le_adv_param adv_param = {
		.id = BT_ID_DEFAULT,
		.options = BT_LE_ADV_OPT_CONN | BT_LE_ADV_OPT_USE_IDENTITY,
		.interval_min = ADV_INT,
		.interval_max = ADV_INT,
	};
	int err;

	TEST_START("dual_role_dut");

	create_identity(&dut_addr, 0x02U);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	bt_conn_cb_register(&conn_cb);

	err = bt_conn_le_create(&peer_periph_addr, &create_param,
				BT_LE_CONN_PARAM(CENTRAL_INT, CENTRAL_INT, 0, 400),
				&dut_central_conn);
	TEST_ASSERT(err == 0, "DUT central create failed (err %d)", err);

	err = k_sem_take(&dut_central_up_sem, K_MSEC(WAIT_MS));
	TEST_ASSERT(err == 0, "DUT central link timed out");

	for (uint32_t round = 0U; round < ROUNDS; round++) {
		uint32_t phase_us = (round / SUB_OFFSETS) * PHASE_STEP_US;
		uint32_t sub_us = (round % SUB_OFFSETS) * SUB_STEP_US;

		round_wait(round, DUT_ADV_MS);
		k_busy_wait(phase_us + sub_us);

		err = bt_le_adv_start(&adv_param, adv_data, ARRAY_SIZE(adv_data), NULL, 0);
		TEST_ASSERT(err == 0, "Round %u: DUT adv start failed (err %d)", round, err);

		err = k_sem_take(&dut_periph_disc_sem, K_SECONDS(5));
		TEST_ASSERT(err == 0, "Round %u: DUT did not complete peripheral cycle", round);
		TEST_ASSERT(dut_periph_disc_reason != BT_HCI_ERR_CONN_FAIL_TO_ESTAB,
			    "Round %u: DUT peripheral failed to establish (0x3e)", round);
	}

	TEST_PASS("dual_role_dut: %u/%u established", ROUNDS, ROUNDS);
}

/* ---------- Device 2: central connecting at 15 ms with swept anchor phase ---------- */

static struct bt_conn *host_anchor_conn;
static struct bt_conn *host_dut_conn;
static K_SEM_DEFINE(host_anchor_conn_sem, 0, 1);
static K_SEM_DEFINE(host_anchor_disc_sem, 0, 1);
static K_SEM_DEFINE(host_dut_conn_sem, 0, 1);
static K_SEM_DEFINE(host_dut_disc_sem, 0, 1);
static uint8_t host_dut_conn_err;
static uint8_t host_dut_disc_reason;

static void host_connected(struct bt_conn *conn, uint8_t err)
{
	if (conn == host_anchor_conn) {
		TEST_ASSERT(err == 0U, "Host anchor connect failed (0x%02x)", err);
		k_sem_give(&host_anchor_conn_sem);
		return;
	}

	host_dut_conn_err = err;
	k_sem_give(&host_dut_conn_sem);
}

static void host_disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn == host_anchor_conn) {
		bt_conn_drop(&host_anchor_conn);
		k_sem_give(&host_anchor_disc_sem);
		return;
	}

	host_dut_disc_reason = reason;
	bt_conn_drop(&host_dut_conn);
	k_sem_give(&host_dut_disc_sem);
}

static void test_dual_role_host_main(void)
{
	static struct bt_conn_cb conn_cb = {
		.connected = host_connected,
		.disconnected = host_disconnected,
	};
	const struct bt_conn_le_create_param create_param =
		BT_CONN_LE_CREATE_PARAM_INIT(BT_CONN_LE_OPT_NONE, SCAN_INT, SCAN_WIN);
	int err;

	TEST_START("dual_role_host");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	bt_conn_cb_register(&conn_cb);

	for (uint32_t round = 0U; round < ROUNDS; round++) {
		round_wait(round, 0U);

		k_sem_reset(&host_anchor_conn_sem);
		k_sem_reset(&host_anchor_disc_sem);

		err = bt_conn_le_create(&anchor_addr, &create_param,
					BT_LE_CONN_PARAM(PERIPH_INT, PERIPH_INT, 0, 100),
					&host_anchor_conn);
		TEST_ASSERT(err == 0, "Round %u: anchor create failed (err %d)", round, err);

		err = k_sem_take(&host_anchor_conn_sem, K_MSEC(WAIT_MS));
		TEST_ASSERT(err == 0, "Round %u: anchor connect timed out", round);

		round_wait(round, DUT_ADV_MS - 5U);

		k_sem_reset(&host_dut_conn_sem);
		k_sem_reset(&host_dut_disc_sem);
		host_dut_conn_err = 0xFFU;
		host_dut_disc_reason = 0xFFU;

		err = bt_conn_le_create(&dut_addr, &create_param,
					BT_LE_CONN_PARAM(PERIPH_INT, PERIPH_INT, 0, 100),
					&host_dut_conn);
		TEST_ASSERT(err == 0, "Round %u: DUT create failed (err %d)", round, err);

		err = k_sem_take(&host_dut_conn_sem, K_MSEC(WAIT_MS));
		TEST_ASSERT(err == 0, "Round %u: DUT connect timed out", round);
		TEST_ASSERT(host_dut_conn_err == 0U, "Round %u: DUT connect err 0x%02x",
			    round, host_dut_conn_err);

		err = k_sem_take(&host_dut_disc_sem, K_MSEC(CONN_HOLD_MS));
		TEST_ASSERT(err != 0, "Round %u: DUT connection dropped early (reason 0x%02x)",
			    round, host_dut_disc_reason);

		err = bt_conn_disconnect(host_dut_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		TEST_ASSERT(err == 0, "Round %u: DUT disconnect failed (err %d)", round, err);

		err = k_sem_take(&host_dut_disc_sem, K_MSEC(WAIT_MS));
		TEST_ASSERT(err == 0, "Round %u: DUT disconnect timed out", round);

		err = bt_conn_disconnect(host_anchor_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		TEST_ASSERT(err == 0, "Round %u: anchor disconnect failed (err %d)", round, err);

		err = k_sem_take(&host_anchor_disc_sem, K_MSEC(WAIT_MS));
		TEST_ASSERT(err == 0, "Round %u: anchor disconnect timed out", round);
	}

	TEST_PASS("dual_role_host: %u/%u established", ROUNDS, ROUNDS);
}

/* ---------- Device 3: anchor peripheral for host_central ---------- */

static struct bt_conn *anchor_conn;
static K_SEM_DEFINE(anchor_disc_sem, 0, 1);

static void anchor_connected(struct bt_conn *conn, uint8_t err)
{
	TEST_ASSERT(err == 0U, "Anchor connect failed (0x%02x)", err);
	anchor_conn = bt_conn_ref(conn);
}

static void anchor_disconnected(struct bt_conn *conn, uint8_t reason)
{
	bt_conn_drop(&anchor_conn);
	k_sem_give(&anchor_disc_sem);
}

static void test_dual_role_anchor_main(void)
{
	static struct bt_conn_cb conn_cb = {
		.connected = anchor_connected,
		.disconnected = anchor_disconnected,
	};
	const struct bt_le_adv_param adv_param = {
		.id = BT_ID_DEFAULT,
		.options = BT_LE_ADV_OPT_CONN | BT_LE_ADV_OPT_USE_IDENTITY,
		.interval_min = ADV_INT,
		.interval_max = ADV_INT,
	};
	int err;

	TEST_START("dual_role_anchor");

	create_identity(&anchor_addr, 0x04U);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	bt_conn_cb_register(&conn_cb);

	for (uint32_t round = 0U; round < ROUNDS; round++) {
		uint32_t phase_us = (round / SUB_OFFSETS) * PHASE_STEP_US;

		/* Advertise once the host starts scanning at round_wait(round, 0)
		 * so the anchor phase marches monotonically across 7.5 ms.
		 */
		round_wait(round, 0U);
		k_busy_wait(2000U + phase_us);

		err = bt_le_adv_start(&adv_param, adv_data, ARRAY_SIZE(adv_data), NULL, 0);
		TEST_ASSERT(err == 0, "Round %u: anchor adv start failed (err %d)", round, err);

		err = k_sem_take(&anchor_disc_sem, K_SECONDS(5));
		TEST_ASSERT(err == 0, "Round %u: anchor cycle timed out", round);
	}

	TEST_PASS("dual_role_anchor");
}

static const struct bst_test_instance test_dual_role_setup[] = {
	{
		.test_id = "dual_role_peer_periph",
		.test_descr = "Peripheral on continuous 7.5 ms link to dual-role DUT",
		.test_main_f = test_dual_role_peer_periph_main,
	},
	{
		.test_id = "dual_role_dut",
		.test_descr = "Dual-role DUT (7.5 ms central + 15 ms peripheral setup)",
		.test_main_f = test_dual_role_dut_main,
	},
	{
		.test_id = "dual_role_host",
		.test_descr = "Central sweeping 15 ms connection phase against dual-role DUT",
		.test_main_f = test_dual_role_host_main,
	},
	{
		.test_id = "dual_role_anchor",
		.test_descr = "Anchor peripheral giving host a swept 15 ms scheduler slot",
		.test_main_f = test_dual_role_anchor_main,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_dual_role_setup_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_dual_role_setup);
}
