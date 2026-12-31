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
#include "host/att_internal.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(test_sc_common, LOG_LEVEL_INF);

#include "bs_bt_utils.h"
#include "sc_common.h"

DEFINE_FLAG_STATIC(flag_done);
DEFINE_FLAG_STATIC(flag_read);

#define SC_MAX 4

void (*sc_indicated_hook)(void);

static atomic_t sc_count;
static uint16_t sc_ranges[SC_MAX][2];
static uint16_t found_handle;
static uint8_t read_err;

/* ATT requests the server holds, so that no other test is limited by them */
static struct bt_att_req *held[CONFIG_BT_ATT_TX_COUNT];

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

void sc_start_advertising(void)
{
	static struct bt_le_ext_adv *adv;

	if (adv == NULL) {
		create_adv(&adv);
	}

	start_adv(adv);
}

void sc_advertise(void)
{
	sc_start_advertising();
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

static void written(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	TEST_ASSERT(err == 0, "Write failed (err 0x%02x)", err);

	SET_FLAG(flag_done);
}

void sc_enable_robust_caching(void)
{
	static const uint8_t value = BIT(0);
	static struct bt_gatt_write_params params;
	int err;

	params.handle = sc_discover(BT_UUID_GATT_CLIENT_FEATURES);
	params.offset = 0;
	params.data = &value;
	params.length = sizeof(value);
	params.func = written;

	UNSET_FLAG(flag_done);
	err = bt_gatt_write(get_g_conn(), &params);
	TEST_ASSERT(err == 0, "bt_gatt_write failed (%d)", err);
	WAIT_FOR_FLAG(flag_done);
}

static uint8_t read_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
		       const void *data, uint16_t length)
{
	read_err = err;
	SET_FLAG(flag_read);

	return BT_GATT_ITER_STOP;
}

void sc_read_name(struct bt_conn *conn)
{
	static struct bt_gatt_read_params params;
	const struct bt_gatt_attr *attr;
	int err;

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_GAP_DEVICE_NAME);
	TEST_ASSERT(attr != NULL, "No Device Name characteristic");

	params.func = read_cb;
	params.handle_count = 1;
	params.single.handle = bt_gatt_attr_get_handle(attr);
	params.single.offset = 0;

	UNSET_FLAG(flag_read);
	err = bt_gatt_read(conn, &params);
	TEST_ASSERT(err == 0, "bt_gatt_read failed (%d)", err);
}

void sc_expect_read(uint8_t expected)
{
	WAIT_FOR_FLAG(flag_read);
	TEST_ASSERT(read_err == expected, "Read returned 0x%02x, expected 0x%02x", read_err,
		    expected);
}

void sc_hold_requests(size_t left)
{
	size_t n = 0U;

	while (n < ARRAY_SIZE(held)) {
		held[n] = bt_att_req_alloc(K_NO_WAIT);
		if (held[n] == NULL) {
			break;
		}

		n++;
	}

	TEST_ASSERT(n == ARRAY_SIZE(held), "Only %zu ATT requests free", n);

	for (size_t i = 0U; i < left; i++) {
		bt_att_req_free(held[--n]);
		held[n] = NULL;
	}
}

void sc_release_requests(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(held); i++) {
		if (held[i] != NULL) {
			bt_att_req_free(held[i]);
			held[i] = NULL;
		}
	}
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

static struct bt_gatt_subscribe_params sub_params;

uint16_t sc_subscribe(void)
{
	return sc_subscribe_value(BT_GATT_CCC_INDICATE);
}

uint16_t sc_subscribe_value(uint16_t value)
{
	static struct bt_gatt_discover_params disc_params;
	struct bt_gatt_subscribe_params *params = &sub_params;
	int err;

	params->value_handle = sc_discover(BT_UUID_GATT_SC);
	params->ccc_handle = 0U;
	params->end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	params->disc_params = &disc_params;
	params->value = value;
	params->notify = sc_indicated;
	params->subscribe = subscribed;

	UNSET_FLAG(flag_done);
	err = bt_gatt_subscribe(get_g_conn(), params);
	TEST_ASSERT(err == 0, "bt_gatt_subscribe failed (%d)", err);
	WAIT_FOR_FLAG(flag_done);
	TEST_ASSERT(params->ccc_handle != 0U, "No CCC handle");

	return params->ccc_handle;
}

static void bond_addr_cb(const struct bt_bond_info *info, void *user_data)
{
	bt_addr_le_copy(user_data, &info->addr);
}

void sc_bonded_peer(bt_addr_le_t *peer)
{
	*peer = *BT_ADDR_LE_ANY;
	bt_foreach_bond(BT_ID_DEFAULT, bond_addr_cb, peer);
	TEST_ASSERT(!bt_addr_le_eq(peer, BT_ADDR_LE_ANY), "No bond restored");
}

void sc_resubscribe(void)
{
	const struct bt_gatt_attr *sc_attr;
	bt_addr_le_t peer;
	int err;

	sc_bonded_peer(&peer);

	/* Both devices run the same image, so the handles are the same */
	sc_attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_GATT_SC);
	TEST_ASSERT(sc_attr != NULL, "No Service Changed characteristic");

	sub_params.value_handle = bt_gatt_attr_get_handle(sc_attr);
	sub_params.ccc_handle = sub_params.value_handle + 1U;
	sub_params.value = BT_GATT_CCC_INDICATE;
	sub_params.notify = sc_indicated;

	err = bt_gatt_resubscribe(BT_ID_DEFAULT, &peer, &sub_params);
	TEST_ASSERT(err == 0, "bt_gatt_resubscribe failed (%d)", err);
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
		sc_expect_range(count - 1, start, end);
	}
}

void sc_expect_range(atomic_val_t index, uint16_t start, uint16_t end)
{
	TEST_ASSERT(index < atomic_get(&sc_count), "No Service Changed indication %ld", index);
	TEST_ASSERT(sc_ranges[index][0] == start && sc_ranges[index][1] == end,
		    "Service Changed 0x%04x-0x%04x, expected 0x%04x-0x%04x", sc_ranges[index][0],
		    sc_ranges[index][1], start, end);
}
