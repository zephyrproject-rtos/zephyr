/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>

#include <zephyr/types.h>
#include <stddef.h>
#include <errno.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>

#include "babblekit/testcase.h"
#include "babblekit/flags.h"

#include "common.h"

DEFINE_FLAG_STATIC(flag_is_connected);
DEFINE_FLAG_STATIC(flag_is_encrypted);
DEFINE_FLAG_STATIC(flag_discover_complete);
DEFINE_FLAG_STATIC(flag_write_complete);
DEFINE_FLAG_STATIC(flag_subscribed_short);
DEFINE_FLAG_STATIC(flag_subscribed_long);
DEFINE_FLAG_STATIC(flag_mtu_exchanged);

static struct bt_conn *g_conn;
static uint16_t chrc_handle;
static uint16_t long_chrc_handle;
static uint16_t csf_handle;
static const struct bt_uuid *test_svc_uuid = TEST_SERVICE_UUID;

static void exchange_func(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
	if (!err) {
		printk("MTU exchange done\n");
		SET_FLAG(flag_mtu_exchanged);
	} else {
		printk("MTU exchange failed (err %" PRIu8 ")\n", err);
	}
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0) {
		TEST_FAIL("Failed to connect to %s (%u)", bt_conn_dst_str(conn), err);
		return;
	}

	printk("Connected to %s\n", bt_conn_dst_str(conn));

	SET_FLAG(flag_is_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != g_conn) {
		return;
	}

	printk("Disconnected: %s (reason 0x%02x)\n", bt_conn_dst_str(conn), reason);

	bt_conn_drop(&g_conn);

	UNSET_FLAG(flag_is_connected);
}

void security_changed(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	if (err) {
		TEST_FAIL("Encryption failed (%d)", err);
	} else if (level < BT_SECURITY_L2) {
		TEST_FAIL("Insufficient sec level (%d)", level);
	} else {
		SET_FLAG(flag_is_encrypted);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
};

void device_found(const bt_addr_le_t *addr, int8_t rssi, uint8_t type, struct net_buf_simple *ad)
{
	int err;

	if (g_conn != NULL) {
		return;
	}

	/* We're only interested in connectable events */
	if (type != BT_HCI_ADV_IND && type != BT_HCI_ADV_DIRECT_IND) {
		return;
	}

	printk("Device found: %s (RSSI %d)\n", bt_addr_le_str(addr), rssi);

	printk("Stopping scan\n");
	err = bt_le_scan_stop();
	if (err != 0) {
		TEST_FAIL("Could not stop scan: %d");
		return;
	}

	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &g_conn);
	if (err != 0) {
		TEST_FAIL("Could not connect to peer: %d", err);
	}
}

static uint8_t discover_func(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     struct bt_gatt_discover_params *params)
{
	int err;

	if (attr == NULL) {
		if (chrc_handle == 0 || long_chrc_handle == 0) {
			TEST_FAIL("Did not discover chrc (%x) or long_chrc (%x)", chrc_handle,
			     long_chrc_handle);
		}

		(void)memset(params, 0, sizeof(*params));

		SET_FLAG(flag_discover_complete);

		return BT_GATT_ITER_STOP;
	}

	printk("[ATTRIBUTE] handle %u\n", attr->handle);

	if (params->type == BT_GATT_DISCOVER_PRIMARY &&
	    bt_uuid_cmp(params->uuid, TEST_SERVICE_UUID) == 0) {
		printk("Found test service\n");
		params->uuid = NULL;
		params->start_handle = attr->handle + 1;
		params->type = BT_GATT_DISCOVER_CHARACTERISTIC;

		err = bt_gatt_discover(conn, params);
		if (err != 0) {
			TEST_FAIL("Discover failed (err %d)", err);
		}

		return BT_GATT_ITER_STOP;
	} else if (params->type == BT_GATT_DISCOVER_CHARACTERISTIC) {
		const struct bt_gatt_chrc *chrc = (struct bt_gatt_chrc *)attr->user_data;

		if (bt_uuid_cmp(chrc->uuid, TEST_CHRC_UUID) == 0) {
			printk("Found chrc\n");
			chrc_handle = chrc->value_handle;
		} else if (bt_uuid_cmp(chrc->uuid, TEST_LONG_CHRC_UUID) == 0) {
			printk("Found long_chrc\n");
			long_chrc_handle = chrc->value_handle;
		} else if (bt_uuid_cmp(chrc->uuid, BT_UUID_GATT_CLIENT_FEATURES) == 0) {
			printk("Found csf\n");
			csf_handle = chrc->value_handle;
		}
	}

	return BT_GATT_ITER_CONTINUE;
}

static void gatt_discover(const struct bt_uuid *uuid, uint8_t type)
{
	static struct bt_gatt_discover_params discover_params;
	int err;

	printk("Discovering services and characteristics\n");

	discover_params.uuid = uuid;
	discover_params.func = discover_func;
	discover_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	discover_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	discover_params.type = type;

	UNSET_FLAG(flag_discover_complete);

	err = bt_gatt_discover(g_conn, &discover_params);
	if (err != 0) {
		TEST_FAIL("Discover failed(err %d)", err);
	}

	WAIT_FOR_FLAG(flag_discover_complete);
	printk("Discover complete\n");
}

static void test_subscribed(struct bt_conn *conn,
			    uint8_t err,
			    struct bt_gatt_subscribe_params *params)
{
	if (err) {
		TEST_FAIL("Subscribe failed (err %d)", err);
	}

	if (!params) {
		TEST_FAIL("params NULL");
	}

	if (params->value_handle == chrc_handle) {
		FORCE_FLAG(flag_subscribed_short, (bool)params->value);
		printk("Subscribed to short characteristic\n");
	} else if (params->value_handle == long_chrc_handle) {
		FORCE_FLAG(flag_subscribed_long, (bool)params->value);
		printk("Subscribed to long characteristic\n");
	} else {
		TEST_FAIL("Unknown handle %d", params->value_handle);
	}
}

static atomic_t next_notification;
static atomic_t num_notifications;
static atomic_t received_len;
static uint16_t fallback_notification_lengths[FALLBACK_NOTIFICATION_COUNT];

uint8_t test_notify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params, const void *data,
		    uint16_t length)
{
	atomic_val_t notification_idx;
	size_t notification;

	if (data == NULL) {
		return BT_GATT_ITER_STOP;
	}

	notification_idx = atomic_inc(&next_notification);
	notification = (size_t)notification_idx;

	printk("Received notification #%zu with length %u\n", notification, length);

	/* Every value the server sends starts 0, 1, 2, ... and wraps at UINT8_MAX */
	for (uint16_t i = 0; i < length; i++) {
		if (((const uint8_t *)data)[i] != (uint8_t)i) {
			TEST_FAIL("Unexpected value at offset %u", i);
		}
	}

	if (notification >= NOTIFICATION_COUNT) {
		size_t fallback_idx = notification - NOTIFICATION_COUNT;

		TEST_ASSERT(fallback_idx < ARRAY_SIZE(fallback_notification_lengths),
			    "Too many fallback notifications");
		fallback_notification_lengths[fallback_idx] = length;
	}

	(void)atomic_add(&received_len, length);

	/* Publish completion only after the corresponding length is recorded. */
	(void)atomic_inc(&num_notifications);

	return BT_GATT_ITER_CONTINUE;
}

static void verify_fallback_notifications(void)
{
	const int max_ntf_size = bt_att_get_max_notify_size(g_conn, BT_ATT_CHAN_OPT_NONE);
	uint16_t remaining[2];
	uint16_t just_above_mult_max;
	uint16_t mult_max;

	TEST_ASSERT(max_ntf_size > (int)NOTIFY_MULT_VALUE_OVERHEAD,
		    "Unexpected maximum notification size %d", max_ntf_size);

	just_above_mult_max =
		(uint16_t)(max_ntf_size - (NOTIFY_MULT_VALUE_OVERHEAD - 1U));
	mult_max = (uint16_t)(max_ntf_size - NOTIFY_MULT_VALUE_OVERHEAD);

	TEST_ASSERT(fallback_notification_lengths[0] == FALLBACK_SHORT_LEN,
		    "Pending notification has length %u, expected %u",
		    fallback_notification_lengths[0], FALLBACK_SHORT_LEN);
	TEST_ASSERT(fallback_notification_lengths[1] == (uint16_t)max_ntf_size,
		    "Fallback notification has length %u, expected %u",
		    fallback_notification_lengths[1], (uint16_t)max_ntf_size);

	remaining[0] = fallback_notification_lengths[2];
	remaining[1] = fallback_notification_lengths[3];

	/* EATT bearers may complete these notifications out of order. */
	TEST_ASSERT((remaining[0] == just_above_mult_max && remaining[1] == mult_max) ||
			    (remaining[0] == mult_max && remaining[1] == just_above_mult_max),
		    "Boundary notifications have lengths %u and %u, expected %u and %u",
		    remaining[0], remaining[1], just_above_mult_max, mult_max);
}

static struct bt_gatt_discover_params disc_params_short;
static struct bt_gatt_subscribe_params sub_params_short = {
	.notify = test_notify,
	.subscribe = test_subscribed,
	.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
	.disc_params = &disc_params_short,
	.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
	.value = BT_GATT_CCC_NOTIFY,
};
static struct bt_gatt_discover_params disc_params_long;
static struct bt_gatt_subscribe_params sub_params_long = {
	.notify = test_notify,
	.subscribe = test_subscribed,
	.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
	.disc_params = &disc_params_long,
	.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
	.value = BT_GATT_CCC_NOTIFY,
};

static void write_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	if (err != BT_ATT_ERR_SUCCESS) {
		TEST_FAIL("Write failed: 0x%02X", err);
	}

	SET_FLAG(flag_write_complete);
}

static void write_csf(void)
{
	/* Client Supported Features Characteristic Value
	 * Bit 0: Robust Caching
	 * Bit 1: EATT
	 * Bit 2: Multiple Handle Value Notifications
	 */
	static const uint8_t csf[] = { BIT(2) };
	static struct bt_gatt_write_params write_params = {
		.func = write_cb,
		.offset = 0,
		.data = csf,
		.length = sizeof(csf),
	};
	int err;

	printk("Writing to Client Supported Features Characteristic\n");

	write_params.handle = csf_handle;
	UNSET_FLAG(flag_write_complete);

	err = bt_gatt_write(g_conn, &write_params);
	if (err) {
		TEST_FAIL("bt_gatt_write failed (err %d)", err);
	}

	WAIT_FOR_FLAG(flag_write_complete);
	printk("Success\n");
}

static void subscribe(struct bt_gatt_subscribe_params *params, bool subscribe)
{
	int err;

	if (subscribe) {
		err = bt_gatt_subscribe(g_conn, params);
	} else {
		err = bt_gatt_unsubscribe(g_conn, params);
	}

	if (err < 0) {
		TEST_FAIL("Failed to %ssubscribe (err %d)", subscribe ? "un":"", err);
	} else {
		printk("%ssubscribe request sent\n", subscribe ? "un":"");
	}

}

static void setup(bool exchange_mtu)
{
	static struct bt_gatt_exchange_params exchange_params;
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		TEST_FAIL("Bluetooth discover failed (err %d)", err);
	}

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, device_found);
	if (err != 0) {
		TEST_FAIL("Scanning failed to start (err %d)", err);
	}

	printk("Scanning successfully started\n");

	WAIT_FOR_FLAG(flag_is_connected);

	if (exchange_mtu) {
		exchange_params.func = exchange_func;
		err = bt_gatt_exchange_mtu(g_conn, &exchange_params);
		if (err != 0) {
			TEST_FAIL("MTU exchange failed (err %d)", err);
		}

		WAIT_FOR_FLAG(flag_mtu_exchanged);
	}

	err = bt_conn_set_security(g_conn, BT_SECURITY_L2);
	if (err) {
		TEST_FAIL("Starting encryption procedure failed (%d)", err);
	}

	WAIT_FOR_FLAG(flag_is_encrypted);

	while (bt_eatt_count(g_conn) < CONFIG_BT_EATT_MAX) {
		k_sleep(K_MSEC(10));
	}

	printk("EATT connected\n");

	gatt_discover(test_svc_uuid, BT_GATT_DISCOVER_PRIMARY);
	gatt_discover(BT_UUID_GATT_CLIENT_FEATURES, BT_GATT_DISCOVER_CHARACTERISTIC);
	write_csf();

	sub_params_short.value_handle = chrc_handle;
	sub_params_long.value_handle = long_chrc_handle;

	subscribe(&sub_params_short, true);
	subscribe(&sub_params_long, true);
	WAIT_FOR_FLAG(flag_subscribed_short);
	WAIT_FOR_FLAG(flag_subscribed_long);

	printk("Subscribed\n");
}

static void test_main(void)
{
	setup(true);

	while (atomic_get(&num_notifications) <
	       (atomic_val_t)(NOTIFICATION_COUNT + FALLBACK_NOTIFICATION_COUNT)) {
		k_sleep(K_MSEC(100));
	}

	verify_fallback_notifications();

	subscribe(&sub_params_short, false);
	subscribe(&sub_params_long, false);
	WAIT_FOR_FLAG_UNSET(flag_subscribed_short);
	WAIT_FOR_FLAG_UNSET(flag_subscribed_long);


	printk("Unsubscribed\n");

	TEST_PASS("GATT client Passed");
}

static void test_mtu(void)
{
	size_t expected_len;

	setup(true);

	/* One ATT_MULTIPLE_HANDLE_VALUE_NTF with two values filling the ATT_MTU */
	expected_len = bt_gatt_get_mtu(g_conn) - 1U - 2U * NOTIFY_MULT_TUPLE_HDR_LEN;

	while (atomic_get(&num_notifications) < 2) {
		k_sleep(K_MSEC(10));
	}

	const size_t actual_len = (size_t)atomic_get(&received_len);

	if (actual_len != expected_len) {
		TEST_FAIL("Received %zu octets, expected %zu", actual_len, expected_len);
	}

	TEST_PASS("GATT client Passed");
}

static void test_batch_mtu(void)
{
	size_t expected_len;

	/* Leave the UATT bearer at the default ATT_MTU, below the EATT one */
	setup(false);

	/* Two notifications that do not fit in one PDU together */
	expected_len = bt_gatt_get_mtu(g_conn) - 2U * NOTIFY_MULT_TUPLE_HDR_LEN;

	while (atomic_get(&num_notifications) < 2) {
		k_sleep(K_MSEC(10));
	}

	const size_t actual_len = (size_t)atomic_get(&received_len);

	if (actual_len != expected_len) {
		TEST_FAIL("Received %zu octets, expected %zu", actual_len, expected_len);
	}

	TEST_PASS("GATT client Passed");
}

static void test_disconnect(void)
{
	setup(true);

	WAIT_FOR_FLAG_UNSET(flag_is_connected);

	TEST_PASS("GATT client Passed");
}

static const struct bst_test_instance test_vcs[] = {
	{
		.test_id = "gatt_client",
		.test_main_f = test_main,
	},
	{
		.test_id = "gatt_client_disconnect",
		.test_main_f = test_disconnect,
	},
	{
		.test_id = "gatt_client_mtu",
		.test_main_f = test_mtu,
	},
	{
		.test_id = "gatt_client_batch_mtu",
		.test_main_f = test_batch_mtu,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_gatt_client_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_vcs);
}
