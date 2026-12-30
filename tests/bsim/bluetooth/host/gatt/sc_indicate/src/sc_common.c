/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include "babblekit/flags.h"
#include "babblekit/testcase.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(test_sc_common, LOG_LEVEL_INF);

#include "bs_bt_utils.h"
#include "sc_common.h"

DEFINE_FLAG_STATIC(flag_done);

#define SC_MAX 4

void (*sc_indicated_hook)(void);

static atomic_t sc_count;
static uint16_t sc_ranges[SC_MAX][2];
static uint16_t found_handle;

static struct bt_gatt_attr new_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff0)),
};

static struct bt_gatt_service new_svc = BT_GATT_SERVICE(new_attrs);

void sc_setup(void)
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
}

void sc_advertise(void)
{
	static struct bt_le_ext_adv *adv;

	if (adv == NULL) {
		create_adv(&adv);
	}

	start_adv(adv);
	wait_connected();
}

void sc_connect(void)
{
	scan_connect_to_first_result();
	wait_connected();
}

void sc_wait_disconnected(void)
{
	wait_disconnected();
	clear_g_conn();
}

void sc_disconnect(void)
{
	disconnect();
	sc_wait_disconnected();
}

void sc_wait_subscribed(void)
{
	const struct bt_gatt_attr *sc_attr;

	sc_attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_GATT_SC);
	TEST_ASSERT(sc_attr != NULL, "No Service Changed characteristic");

	while (!bt_gatt_is_subscribed(get_g_conn(), sc_attr, BT_GATT_CCC_INDICATE)) {
		k_sleep(K_MSEC(10));
	}
}

void sc_register_service(void)
{
	int err;

	new_attrs[0].handle = SC_NEW_SVC_HANDLE;
	err = bt_gatt_service_register(&new_svc);
	TEST_ASSERT(err == 0, "bt_gatt_service_register failed (%d)", err);
}

void sc_unregister_service(void)
{
	int err;

	err = bt_gatt_service_unregister(&new_svc);
	TEST_ASSERT(err == 0, "bt_gatt_service_unregister failed (%d)", err);
}

static uint8_t discover_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			   struct bt_gatt_discover_params *params)
{
	if (attr != NULL) {
		found_handle = bt_gatt_attr_value_handle(attr);
	}

	SET_FLAG(flag_done);

	return BT_GATT_ITER_STOP;
}

uint16_t sc_discover(const struct bt_uuid *uuid)
{
	static struct bt_gatt_discover_params params;
	int err;

	found_handle = 0U;
	params.uuid = uuid;
	params.func = discover_cb;
	params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	UNSET_FLAG(flag_done);
	err = bt_gatt_discover(get_g_conn(), &params);
	TEST_ASSERT(err == 0, "bt_gatt_discover failed (%d)", err);
	WAIT_FOR_FLAG(flag_done);
	TEST_ASSERT(found_handle != 0U, "Characteristic not found");

	return found_handle;
}

static uint8_t sc_indicated(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			    const void *data, uint16_t length)
{
	atomic_val_t n;

	if (data == NULL) {
		return BT_GATT_ITER_CONTINUE;
	}

	TEST_ASSERT(length == 4U, "Service Changed length %u", length);

	n = atomic_inc(&sc_count);
	TEST_ASSERT(n < SC_MAX, "Too many Service Changed indications");
	sc_ranges[n][0] = sys_get_le16(data);
	sc_ranges[n][1] = sys_get_le16((const uint8_t *)data + 2);
	LOG_INF("Service Changed 0x%04x-0x%04x", sc_ranges[n][0], sc_ranges[n][1]);

	if (sc_indicated_hook != NULL) {
		/* The confirmation is sent when this returns */
		sc_indicated_hook();
	}

	return BT_GATT_ITER_CONTINUE;
}

static void subscribed(struct bt_conn *conn, uint8_t err, struct bt_gatt_subscribe_params *params)
{
	TEST_ASSERT(err == 0, "Subscribe failed (err 0x%02x)", err);

	SET_FLAG(flag_done);
}

uint16_t sc_subscribe(void)
{
	static struct bt_gatt_discover_params disc_params;
	static struct bt_gatt_subscribe_params params;
	int err;

	params.value_handle = sc_discover(BT_UUID_GATT_SC);
	params.ccc_handle = 0U;
	params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	params.disc_params = &disc_params;
	params.value = BT_GATT_CCC_INDICATE;
	params.notify = sc_indicated;
	params.subscribe = subscribed;

	UNSET_FLAG(flag_done);
	err = bt_gatt_subscribe(get_g_conn(), &params);
	TEST_ASSERT(err == 0, "bt_gatt_subscribe failed (%d)", err);
	WAIT_FOR_FLAG(flag_done);
	TEST_ASSERT(params.ccc_handle != 0U, "No CCC handle");

	return params.ccc_handle;
}

void sc_bond(void)
{
	set_security(BT_SECURITY_L2);

	TAKE_FLAG(flag_pairing_complete);
	TAKE_FLAG(flag_bonded);
}

void sc_wait_count(atomic_val_t count)
{
	for (int i = 0; i < 100 && atomic_get(&sc_count) < count; i++) {
		k_sleep(K_MSEC(50));
	}

	TEST_ASSERT(atomic_get(&sc_count) == count, "%ld Service Changed indications, expected %ld",
		    atomic_get(&sc_count), count);
}

void sc_expect(atomic_val_t count, uint16_t start, uint16_t end)
{
	TEST_ASSERT(atomic_get(&sc_count) == count, "%ld Service Changed indications, expected %ld",
		    atomic_get(&sc_count), count);

	if (count > 0) {
		TEST_ASSERT(sc_ranges[count - 1][0] == start && sc_ranges[count - 1][1] == end,
			    "Service Changed 0x%04x-0x%04x, expected 0x%04x-0x%04x",
			    sc_ranges[count - 1][0], sc_ranges[count - 1][1], start, end);
	}
}
