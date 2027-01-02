/**
 * Copyright (c) 2023 Nordic Semiconductor ASA
 * Copyright (c) 2026 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/settings/settings.h>
#include <zephyr/bluetooth/bluetooth.h>

#include "babblekit/testcase.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(test_peripheral, LOG_LEVEL_DBG);

#include "bs_bt_utils.h"

#define UUID_1 BT_UUID_DECLARE_128(0xdb, 0x1f, 0xe2, 0x52, 0xf3, 0xc6, 0x43, 0x66,                 \
				   0xb3, 0x92, 0x5d, 0xc6, 0xe7, 0xc9, 0x59, 0x9d)
#define UUID_2 BT_UUID_DECLARE_128(0x3f, 0xa4, 0x7f, 0x44, 0x2e, 0x2a, 0x43, 0x05,                 \
				   0xab, 0x38, 0x07, 0x8d, 0x16, 0xbf, 0x99, 0xf1)

static void new_svc_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);

	bool notif_enabled = (value == BT_GATT_CCC_NOTIFY);

	LOG_DBG("CCC Update: notification %s", notif_enabled ? "enabled" : "disabled");
}

static struct bt_gatt_attr attrs[] = {
	BT_GATT_PRIMARY_SERVICE(UUID_1),
	BT_GATT_CHARACTERISTIC(UUID_2, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(new_svc_ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
};

static struct bt_gatt_service svc = {
	.attrs = attrs,
	.attr_count = ARRAY_SIZE(attrs),
};

void peripheral_reboot_bond(void)
{
	int err;
	struct bt_le_ext_adv *adv = NULL;

	err = bt_enable(NULL);
	TEST_ASSERT(!err, "bt_enable failed (%d)", err);

	err = settings_load();
	TEST_ASSERT(!err, "settings_load failed (%d)", err);

	create_adv(&adv);
	start_adv(adv);
	wait_connected();

	wait_disconnected();
	clear_g_conn();

	TEST_PASS("PASS");
}

void peripheral_reboot_indicate(void)
{
	int err;
	struct bt_le_ext_adv *adv = NULL;

	err = bt_enable(NULL);
	TEST_ASSERT(!err, "bt_enable failed (%d)", err);

	err = settings_load();
	TEST_ASSERT(!err, "settings_load failed (%d)", err);

	/* add a new service to trigger the service changed indication */
	err = bt_gatt_service_register(&svc);
	TEST_ASSERT(!err, "bt_gatt_service_register failed (%d)", err);
	LOG_DBG("New service added");

	create_adv(&adv);
	start_adv(adv);
	wait_connected();

	TEST_PASS("PASS");
}

static int count_record(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
			void *param)
{
	size_t *count = param;

	ARGS_UNUSED(key, len, read_cb, cb_arg);

	(*count)++;

	return 0;
}

static size_t stored_ccc_count(void)
{
	size_t count = 0U;
	int err;

	err = settings_load_subtree_direct("bt/ccc", count_record, &count);
	TEST_ASSERT(err == 0, "Loading bt/ccc failed (%d)", err);

	return count;
}

void peripheral_delayed_store(void)
{
	/*
	 * test goal: check that the CCC value of a client is stored after the
	 * bonds of earlier connections moved to the identity address and were
	 * deleted while their CCC values were waiting to be stored
	 */

	struct bt_conn_auth_info_cb auth_info_cb = {
		.pairing_failed = pairing_failed,
		.pairing_complete = pairing_complete,
	};
	struct bt_le_ext_adv *adv = NULL;
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (%d)", err);

	err = bt_conn_auth_info_cb_register(&auth_info_cb);
	TEST_ASSERT(err == 0, "bt_conn_auth_info_cb_register failed (%d)", err);

	err = settings_load();
	TEST_ASSERT(err == 0, "settings_load failed (%d)", err);

	create_adv(&adv);

	for (size_t i = 0U; i < DELAYED_STORE_ENTRIES; i++) {
		start_adv(adv);
		wait_connected();
		TAKE_FLAG(flag_bonded);

		/* The identity address resolution stores what was written before it */
		TEST_ASSERT(stored_ccc_count() == 1U, "CCC not written during the pairing");

		err = bt_unpair(BT_ID_DEFAULT, BT_ADDR_LE_ANY);
		TEST_ASSERT(err == 0, "bt_unpair failed (%d)", err);

		wait_disconnected();
		clear_g_conn();
	}

	start_adv(adv);
	wait_connected();
	TAKE_FLAG(flag_bonded);
	TEST_ASSERT(stored_ccc_count() == 0U, "CCC written during the pairing");

	/* The client writes its CCC now, and the connection stays up: only the delayed
	 * store can store the value
	 */
	TEST_ASSERT(WAIT_FOR(stored_ccc_count() == 1U,
			     2U * CONFIG_BT_SETTINGS_DELAYED_STORE_MS * USEC_PER_MSEC,
			     (void)k_sleep(K_MSEC(100))),
		    "CCC not stored");

	TEST_PASS_AND_EXIT("PASS");
}

void peripheral(void)
{
	/*
	 * test goal: check that service changed indication is sent on
	 * reconnection when the server's GATT database has been updated since
	 * last connection
	 *
	 * the peripheral will wait for connection/disconnection, when
	 * disconnected it will register a new service, when reconnecting, the
	 * central should receive an indication
	 */

	int err;
	struct bt_le_ext_adv *adv = NULL;

	err = bt_enable(NULL);
	TEST_ASSERT(!err, "bt_enable failed (%d)", err);

	err = settings_load();
	TEST_ASSERT(!err, "settings_load failed (%d)", err);

	create_adv(&adv);
	start_adv(adv);
	wait_connected();

	stop_adv(adv);

	wait_disconnected();
	clear_g_conn();

	/* add a new service to trigger the service changed indication */
	err = bt_gatt_service_register(&svc);
	TEST_ASSERT(!err, "bt_gatt_service_register failed (%d)", err);
	LOG_DBG("New service added");

#if defined(CONFIG_BT_PRIVACY)
	/* Wait so that the central has time to rotate its RPA. */
	k_sleep(K_SECONDS(CONFIG_BT_RPA_TIMEOUT + 1));
#endif

	start_adv(adv);
	wait_connected();

	TEST_PASS("Done");
}
