/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>
#include <host/adv.h>
#include <host/hci_core.h>

#define TIMEOUT_MS (CONFIG_BT_LIM_ADV_TIMEOUT * MSEC_PER_SEC)

/* Long enough for the limited advertising timeout to expire and for the Host to act on it */
#define TIMEOUT_WAIT_MS (TIMEOUT_MS + 100)
#define TIMEOUT_WAIT    K_MSEC(TIMEOUT_WAIT_MS)

/* Whether the test Controller advertises. */
static atomic_t adv_enabled;

/* Given when the Host disables the advertising of the test Controller. */
static K_SEM_DEFINE(adv_ended_sem, 0, 1);

/* Record whether the test Controller advertises. Both commands start with the Enable parameter,
 * and the tests use one advertising set at a time. The Controller answers every command.
 */
static bool cmd_cb(uint16_t opcode, struct net_buf *buf)
{
	if ((opcode == BT_HCI_OP_LE_SET_ADV_ENABLE) ||
	    (opcode == BT_HCI_OP_LE_SET_EXT_ADV_ENABLE)) {
		zassert_true(buf->len >= sizeof(uint8_t), "Unexpected command length %u", buf->len);
		(void)atomic_set(&adv_enabled, buf->data[0]);
		if (buf->data[0] == 0U) {
			k_sem_give(&adv_ended_sem);
		}
	}

	return false;
}

static void *lim_adv_setup(void)
{
	static const struct fake_hci_cb cb = {
		.cmd = cmd_cb,
	};
	int err;

	(void)memset(fake_hci.bd_addr.val, 0x11, sizeof(fake_hci.bd_addr.val));
	/* Extended advertising builds get a Controller with LE Extended Advertising */
	if (IS_ENABLED(CONFIG_BT_EXT_ADV)) {
		fake_hci.le_features[BT_LE_FEAT_BIT_EXT_ADV / 8] = BIT(BT_LE_FEAT_BIT_EXT_ADV % 8);
	}
	fake_hci_cb_set(&cb);

	err = bt_enable(NULL);
	zassert_ok(err, "Bluetooth init failed: %d", err);

	return NULL;
}

static void lim_adv_before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_reset(&adv_ended_sem);
}

/* Runs after failed tests too: the next test starts with no advertising and no timeout */
static void lim_adv_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (atomic_get(&adv_enabled) != 0) {
		int err;

		err = bt_le_adv_stop();
		zassert_ok(err, "Failed to stop advertising: %d", err);
	}

	/* A failed test can leave a timeout armed for advertising that has ended, and its expiry
	 * sends no command. Wait for it to expire, so that it cannot end the advertising of the
	 * next test.
	 */
	(void)k_sleep(TIMEOUT_WAIT);
}

static void lim_adv_teardown(void *fixture)
{
	int err;

	ARG_UNUSED(fixture);

	err = bt_disable();
	zassert_ok(err, "Bluetooth disable failed: %d", err);
}

ZTEST_SUITE(bt_lim_adv, NULL, lim_adv_setup, lim_adv_before, lim_adv_after, lim_adv_teardown);

static const struct bt_data limited_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_LIMITED | BT_LE_AD_NO_BREDR),
};

static const struct bt_data general_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR),
};

/* The timeout of limited discoverable advertising runs from the start that succeeded */
static ZTEST(bt_lim_adv, test_second_start)
{
	int err;

	err = bt_le_adv_start(BT_LE_ADV_NCONN, limited_ad, ARRAY_SIZE(limited_ad), NULL, 0);
	zassert_ok(err, "Failed to start advertising: %d", err);

	/* A timeout that the second start armed again would still run when the first one
	 * expires.
	 */
	(void)k_sleep(K_MSEC(TIMEOUT_MS / 2));

	err = bt_le_adv_start(BT_LE_ADV_NCONN, limited_ad, ARRAY_SIZE(limited_ad), NULL, 0);
	zexpect_equal(err, -EALREADY, "Unexpected second start result: %d", err);

	err = k_sem_take(&adv_ended_sem, K_MSEC(TIMEOUT_WAIT_MS - (TIMEOUT_MS / 2)));
	zexpect_ok(err, "Advertising not ended by the timeout");
}

/* A start that fails leaves no timeout behind to end the advertising started next */
static ZTEST(bt_lim_adv, test_failed_start)
{
	/* The minimum interval is above the maximum */
	const struct bt_le_adv_param invalid_param = BT_LE_ADV_PARAM_INIT(
		BT_LE_ADV_OPT_NONE, BT_GAP_ADV_FAST_INT_MAX_2, BT_GAP_ADV_FAST_INT_MIN_2, NULL);
	struct bt_le_ext_adv *adv;
	int err;

	/* The only advertising set, which every start takes */
	err = bt_le_adv_start(BT_LE_ADV_NCONN, general_ad, ARRAY_SIZE(general_ad), NULL, 0);
	zassert_ok(err, "Failed to start advertising: %d", err);
	adv = bt_le_adv_lookup_legacy();
	zassert_not_null(adv, "No advertising set");
	err = bt_le_adv_stop();
	zassert_ok(err, "Failed to stop advertising: %d", err);
	k_sem_reset(&adv_ended_sem);

	err = bt_le_adv_start(&invalid_param, limited_ad, ARRAY_SIZE(limited_ad), NULL, 0);
	zexpect_equal(err, -EINVAL, "Unexpected start result: %d", err);

	/* Checked before the next start, which cancels a timeout left behind */
	zexpect_false(k_work_delayable_is_pending(&adv->lim_adv_timeout_work),
		      "Timeout armed by the failed start");

	err = bt_le_adv_start(BT_LE_ADV_NCONN, general_ad, ARRAY_SIZE(general_ad), NULL, 0);
	zassert_ok(err, "Failed to start advertising: %d", err);

	err = k_sem_take(&adv_ended_sem, TIMEOUT_WAIT);
	zexpect_equal(err, -EAGAIN, "Advertising ended by the timeout");
}

/* Data that gets the limited flag starts the timeout */
static ZTEST(bt_lim_adv, test_update_to_limited)
{
	int err;

	err = bt_le_adv_start(BT_LE_ADV_NCONN, general_ad, ARRAY_SIZE(general_ad), NULL, 0);
	zassert_ok(err, "Failed to start advertising: %d", err);

	err = bt_le_adv_update_data(limited_ad, ARRAY_SIZE(limited_ad), NULL, 0);
	zassert_ok(err, "Failed to update advertising data: %d", err);

	err = k_sem_take(&adv_ended_sem, TIMEOUT_WAIT);
	zexpect_ok(err, "Advertising not ended by the timeout");
}

/* Data that loses the limited flag leaves no timeout to end the advertising */
static ZTEST(bt_lim_adv, test_update_to_general)
{
	int err;

	err = bt_le_adv_start(BT_LE_ADV_NCONN, limited_ad, ARRAY_SIZE(limited_ad), NULL, 0);
	zassert_ok(err, "Failed to start advertising: %d", err);

	err = bt_le_adv_update_data(general_ad, ARRAY_SIZE(general_ad), NULL, 0);
	zassert_ok(err, "Failed to update advertising data: %d", err);

	err = k_sem_take(&adv_ended_sem, TIMEOUT_WAIT);
	zexpect_equal(err, -EAGAIN, "Advertising ended by the timeout");
}
