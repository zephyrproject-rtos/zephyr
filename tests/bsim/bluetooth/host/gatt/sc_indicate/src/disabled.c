/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* A database change made while Bluetooth is disabled, or just before, must be
 * indicated to a bonded client once Bluetooth is enabled again.
 */

#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/settings/settings.h>

#include "babblekit/flags.h"
#include "babblekit/testcase.h"

#include "bs_bt_utils.h"
#include "sc_common.h"

enum disabled_mode {
	/* Change the database while Bluetooth is disabled */
	CHANGE_DISABLED,
	/* Same, and enable Bluetooth with the identity it had */
	CHANGE_DISABLED_PRESET_ID,
	/* Change it just before disabling Bluetooth, and enable Bluetooth
	 * with the identity it had right after
	 */
	CHANGE_BEFORE_DISABLE_PRESET_ID,
};

static void server_disabled_run(enum disabled_mode mode)
{
	struct bt_le_ext_adv *adv;
	bt_addr_le_t id_addr;
	size_t count = 1;
	int err;

	sc_setup();
	sc_advertise();
	sc_wait_subscribed();
	WAIT_FOR_FLAG(flag_bonded);
	sc_wait_disconnected();

	bt_id_get(&id_addr, &count);
	TEST_ASSERT(count == 1, "No identity");

	if (mode == CHANGE_BEFORE_DISABLE_PRESET_ID) {
		/* Queue the Service Changed work just before Bluetooth is
		 * disabled
		 */
		sc_register_service();
	}

	err = bt_disable();
	TEST_ASSERT(err == 0, "bt_disable failed (%d)", err);

	if (mode != CHANGE_BEFORE_DISABLE_PRESET_ID) {
		/* Longer than the Service Changed work takes to run after a
		 * change
		 */
		sc_register_service();
		k_sleep(K_MSEC(100));
	}

	if (mode != CHANGE_DISABLED) {
		/* With an identity, Bluetooth is ready before the settings,
		 * and so the bonds, are loaded
		 */
		err = bt_id_create(&id_addr, NULL);
		TEST_ASSERT(err == 0, "bt_id_create failed (%d)", err);
	}

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (%d)", err);

	if (mode != CHANGE_DISABLED) {
		TEST_ASSERT(bt_is_ready(), "Bluetooth is not ready");

		/* Longer than the Service Changed work takes to run */
		k_sleep(K_MSEC(100));
	}

	err = settings_load();
	TEST_ASSERT(err == 0, "settings_load failed (%d)", err);

	/* The advertising set did not survive bt_disable() */
	create_adv(&adv);
	start_adv(adv);
	wait_connected();
	sc_wait_disconnected();

	/* The client has passed: end the simulation */
	TEST_PASS_AND_EXIT("Server done");
}

void server_disabled(void)
{
	server_disabled_run(CHANGE_DISABLED);
}

void server_disabled_preset_id(void)
{
	server_disabled_run(CHANGE_DISABLED_PRESET_ID);
}

void server_disabled_change_before(void)
{
	server_disabled_run(CHANGE_BEFORE_DISABLE_PRESET_ID);
}

void client_disabled(void)
{
	sc_setup();
	sc_connect();
	(void)sc_subscribe();
	sc_bond();
	sc_disconnect();

	/* The server changes its database while Bluetooth is disabled, or
	 * just before. It advertises again once it is enabled.
	 */
	sc_connect();
	sc_wait_count(1);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	TEST_PASS("Client done");
	disconnect();
}
