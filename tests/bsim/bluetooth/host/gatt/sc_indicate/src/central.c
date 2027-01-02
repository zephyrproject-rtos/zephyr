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
#include "babblekit/flags.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(test_central, LOG_LEVEL_DBG);

#include "bs_bt_utils.h"

DEFINE_FLAG_STATIC(flag_discovered);
DEFINE_FLAG_STATIC(flag_subscribed);
DEFINE_FLAG_STATIC(flag_indicated);

enum GATT_HANDLES {
	SC,
	CCC,
	NUM_HANDLES,
};

static uint16_t gatt_handles[NUM_HANDLES] = {0};

static struct bt_gatt_subscribe_params subscribe_params;
static uint16_t subscribe_value = BT_GATT_CCC_INDICATE;

static void sc_subscribed(struct bt_conn *conn,
			  uint8_t err,
			  struct bt_gatt_subscribe_params *params)
{
	LOG_DBG("subscribed");
	SET_FLAG(flag_subscribed);
}

static uint8_t sc_indicated(struct bt_conn *conn,
			    struct bt_gatt_subscribe_params *params,
			    const void *data,
			    uint16_t length)
{
	LOG_DBG("indication received");

	SET_FLAG(flag_indicated);

	return BT_GATT_ITER_CONTINUE;
}

static void subscribe(void)
{
	int err;

	subscribe_params.ccc_handle = gatt_handles[CCC];
	subscribe_params.value_handle = gatt_handles[SC];
	subscribe_params.value = subscribe_value;
	subscribe_params.subscribe = sc_subscribed;
	subscribe_params.notify = sc_indicated;

	err = bt_gatt_subscribe(get_g_conn(), &subscribe_params);
	TEST_ASSERT(!err, "bt_gatt_subscribe failed (%d)", err);

	WAIT_FOR_FLAG(flag_subscribed);
}

static uint8_t discover_func(struct bt_conn *conn,
			     const struct bt_gatt_attr *attr,
			     struct bt_gatt_discover_params *params)
{
	if (attr == NULL) {
		for (size_t i = 0U; i < ARRAY_SIZE(gatt_handles); i++) {
			LOG_DBG("handle[%d] = 0x%x", i, gatt_handles[i]);
			TEST_ASSERT(gatt_handles[i] != 0, "did not find all handles");
		}

		(void)memset(params, 0, sizeof(*params));
		SET_FLAG(flag_discovered);

		return BT_GATT_ITER_STOP;
	}

	if (params->type == BT_GATT_DISCOVER_CHARACTERISTIC) {
		const struct bt_gatt_chrc *chrc = (struct bt_gatt_chrc *)attr->user_data;
		static const struct bt_uuid_16 ccc_uuid = BT_UUID_INIT_16(BT_UUID_GATT_CCC_VAL);

		if (bt_uuid_cmp(chrc->uuid, BT_UUID_GATT_SC) == 0) {
			int err;

			LOG_DBG("found sc");
			gatt_handles[SC] = chrc->value_handle;

			params->uuid = &ccc_uuid.uuid;
			params->start_handle = attr->handle + 2;
			params->type = BT_GATT_DISCOVER_DESCRIPTOR;

			err = bt_gatt_discover(conn, params);
			TEST_ASSERT(!err, "bt_gatt_discover failed (%d)", err);

			return BT_GATT_ITER_STOP;
		}

	} else if (params->type == BT_GATT_DISCOVER_DESCRIPTOR &&
		   bt_uuid_cmp(params->uuid, BT_UUID_GATT_CCC) == 0) {
		LOG_DBG("found ccc");
		gatt_handles[CCC] = attr->handle;
		SET_FLAG(flag_discovered);

		return BT_GATT_ITER_STOP;
	}

	return BT_GATT_ITER_CONTINUE;
}

static void gatt_discover(void)
{
	int err;
	static struct bt_gatt_discover_params discover_params;

	discover_params.uuid = NULL;
	discover_params.func = discover_func;
	discover_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	discover_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	discover_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	err = bt_gatt_discover(get_g_conn(), &discover_params);
	TEST_ASSERT(!err, "bt_gatt_discover failed (%d)", err);

	WAIT_FOR_FLAG(flag_discovered);

	LOG_DBG("sc handle: %d", gatt_handles[SC]);
	LOG_DBG("ccc handle: %d", gatt_handles[CCC]);
}

void central_reboot_subscribe_bond(void)
{
	int err;
	struct bt_conn_auth_info_cb bt_conn_auth_info_cb = {
		.pairing_failed = pairing_failed,
		.pairing_complete = pairing_complete,
	};

	err = bt_enable(NULL);
	TEST_ASSERT(!err, "bt_enable failed (%d)", err);

	err = bt_conn_auth_info_cb_register(&bt_conn_auth_info_cb);
	TEST_ASSERT(!err, "bt_conn_auth_info_cb_register failed.");

	err = settings_load();
	TEST_ASSERT(!err, "settings_load failed (%d)", err);

	scan_connect_to_first_result();
	wait_connected();

	/* Subscribe before there is a bond to persist the configuration
	 * against.
	 */
	gatt_discover();
	subscribe();

	set_security(BT_SECURITY_L2);

	TAKE_FLAG(flag_pairing_complete);
	TAKE_FLAG(flag_bonded);

	disconnect();
	wait_disconnected();
	clear_g_conn();

	TEST_PASS("PASS");
}

/* Attribute handles of the Service Changed characteristic value and its CCC.
 * The GATT service is the first service in the attribute table, so these are
 * fixed and can be used without a new discovery after the reboot.
 */
#define SC_VALUE_HANDLE 0x0003
#define SC_CCC_HANDLE   0x0004

static void bond_addr_cb(const struct bt_bond_info *info, void *user_data)
{
	bt_addr_le_t *addr = user_data;

	bt_addr_le_copy(addr, &info->addr);
}

void central_reboot_resubscribe(void)
{
	int err;
	bt_addr_le_t peer = *BT_ADDR_LE_ANY;

	err = bt_enable(NULL);
	TEST_ASSERT(!err, "bt_enable failed (%d)", err);

	err = settings_load();
	TEST_ASSERT(!err, "settings_load failed (%d)", err);

	bt_foreach_bond(BT_ID_DEFAULT, bond_addr_cb, &peer);
	TEST_ASSERT(!bt_addr_le_eq(&peer, BT_ADDR_LE_ANY), "no bond restored");

	/* Re-arm the subscription without writing the CCC, like a client that
	 * believes it is still subscribed. This must happen before connecting,
	 * since the server sends the Service Changed indication as soon as the
	 * connection is established.
	 */
	subscribe_params.ccc_handle = SC_CCC_HANDLE;
	subscribe_params.value_handle = SC_VALUE_HANDLE;
	subscribe_params.value = BT_GATT_CCC_INDICATE;
	subscribe_params.notify = sc_indicated;

	err = bt_gatt_resubscribe(BT_ID_DEFAULT, &peer, &subscribe_params);
	TEST_ASSERT(!err, "bt_gatt_resubscribe failed (%d)", err);

	scan_connect_to_first_result();
	wait_connected();

	set_security(BT_SECURITY_L2);

	/* wait for service change indication */
	WAIT_FOR_FLAG(flag_indicated);

	TEST_PASS("PASS");
}

void central(void)
{
	/*
	 * test goal: check that service changed indication is sent on
	 * reconnection when the server's GATT database has been updated since
	 * last connection
	 *
	 * the central will connect, bond with the peripheral and then
	 * disconnect after doing that, the central will try to connect again,
	 * this time it will not elevate the security
	 *
	 * to pass the test, the central will wait to receive the service
	 * changed indication
	 */

	int err;
	struct bt_conn_auth_info_cb bt_conn_auth_info_cb = {
		.pairing_failed = pairing_failed,
		.pairing_complete = pairing_complete,
	};

	err = bt_enable(NULL);
	TEST_ASSERT(!err, "bt_enable failed (%d)", err);

	err = bt_conn_auth_info_cb_register(&bt_conn_auth_info_cb);
	TEST_ASSERT(!err, "bt_conn_auth_info_cb_register failed.");

	err = settings_load();
	TEST_ASSERT(!err, "settings_load failed (%d)", err);

	scan_connect_to_first_result();
	wait_connected();

	/* Subscribe to SC CCC before pairing. For the privacy-enabled test case
	 * (CONFIG_BT_PRIVACY=y), the peripheral stores the SC configuration using
	 * the central's current RPA on its side.
	 */
	gatt_discover();
	subscribe();

	set_security(BT_SECURITY_L2);

	TAKE_FLAG(flag_pairing_complete);
	TAKE_FLAG(flag_bonded);

	disconnect();
	wait_disconnected();
	clear_g_conn();

#if defined(CONFIG_BT_PRIVACY)
	/* Wait for the RPA to rotate so the second connection uses
	 * a different random address.
	 */
	k_sleep(K_SECONDS(CONFIG_BT_RPA_TIMEOUT + 1));
#endif

	scan_connect_to_first_result();
	wait_connected();

	/* wait for service change indication */
	WAIT_FOR_FLAG(flag_indicated);

	TEST_PASS("PASS");
}

void central_delayed_store(void)
{
	static struct bt_conn_auth_info_cb auth_info_cb = {
		.pairing_failed = pairing_failed,
		.pairing_complete = pairing_complete,
	};
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (%d)", err);

	err = bt_conn_auth_info_cb_register(&auth_info_cb);
	TEST_ASSERT(err == 0, "bt_conn_auth_info_cb_register failed (%d)", err);

	err = settings_load();
	TEST_ASSERT(err == 0, "settings_load failed (%d)", err);

	gatt_handles[SC] = SC_VALUE_HANDLE;
	gatt_handles[CCC] = SC_CCC_HANDLE;

	for (size_t i = 0U; i < DELAYED_STORE_ENTRIES; i++) {
		scan_connect_to_first_result();
		wait_connected();

		/* Subscribe when the link is encrypted but the server does not have the
		 * identity address yet
		 */
		set_security(BT_SECURITY_L2);
		while (bt_conn_get_security(get_g_conn()) < BT_SECURITY_L2) {
			/* Shorter than the connection interval */
			(void)k_sleep(K_MSEC(1));
		}
		subscribe();
		UNSET_FLAG(flag_subscribed);
		TAKE_FLAG(flag_bonded);

		wait_disconnected();
		clear_g_conn();

		err = bt_unpair(BT_ID_DEFAULT, BT_ADDR_LE_ANY);
		TEST_ASSERT(err == 0, "bt_unpair failed (%d)", err);

#if defined(CONFIG_BT_PRIVACY)
		/* Wait for the RPA to rotate, so that the server sees a new address */
		(void)k_sleep(K_SECONDS(CONFIG_BT_RPA_TIMEOUT + 1));
#endif
	}

	scan_connect_to_first_result();
	wait_connected();
	set_security(BT_SECURITY_L2);
	TAKE_FLAG(flag_bonded);
	subscribe();

	TEST_PASS("PASS");
}

void central_reserved_bit(void)
{
	/* A server ignores a Reserved bit that a client sets anyway (Core 6.3,
	 * Vol 1, Part E, Section 2.4.1), so the subscription is still tracked
	 * while the client is disconnected.
	 */
	subscribe_value = BT_GATT_CCC_INDICATE | BIT(2);

	central();
}
