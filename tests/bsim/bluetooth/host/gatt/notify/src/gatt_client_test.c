/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 * Copyright (c) 2026 Xiaomi Corporation
 * Copyright (c) 2026 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/types.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>

#include "bsim_args_runner.h"
#include "babblekit/testcase.h"
#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "common.h"

DEFINE_FLAG_STATIC(flag_is_connected);
DEFINE_FLAG_STATIC(flag_is_encrypted);
DEFINE_FLAG_STATIC(flag_discover_complete);
DEFINE_FLAG_STATIC(flag_short_subscribed);
DEFINE_FLAG_STATIC(flag_long_subscribed);
DEFINE_FLAG_STATIC(flag_short_unsubscribed);
DEFINE_FLAG_STATIC(flag_read_complete);
DEFINE_FLAG_STATIC(flag_write_complete);
DEFINE_FLAG_STATIC(flag_both_subscribed);
DEFINE_FLAG_STATIC(flag_mtu_exchanged);

static struct bt_conn *g_conn;
static uint16_t chrc_handle;
static uint16_t long_chrc_handle;
static uint16_t write_chrc_handle;
static uint16_t both_chrc_handle;
static const struct bt_uuid *test_svc_uuid = TEST_SERVICE_UUID;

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
		TEST_FAIL("Encryption failure (%d)", err);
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
		} else if (bt_uuid_cmp(chrc->uuid, TEST_WRITE_CHRC_UUID) == 0) {
			printk("Found write_chrc\n");
			write_chrc_handle = chrc->value_handle;
		} else if (bt_uuid_cmp(chrc->uuid, TEST_BOTH_CHRC_UUID) == 0) {
			printk("Found both_chrc\n");
			both_chrc_handle = chrc->value_handle;
		}
	}

	return BT_GATT_ITER_CONTINUE;
}

static void gatt_discover(enum bt_att_chan_opt opt)
{
	static struct bt_gatt_discover_params discover_params;
	int err;

	printk("Discovering services and characteristics\n");

	discover_params.uuid = test_svc_uuid;
	discover_params.func = discover_func;
	discover_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	discover_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	discover_params.type = BT_GATT_DISCOVER_PRIMARY;
	discover_params.chan_opt = opt;

	err = bt_gatt_discover(g_conn, &discover_params);
	if (err != 0) {
		TEST_FAIL("Discover failed(err %d)", err);
	}

	WAIT_FOR_FLAG(flag_discover_complete);
	printk("Discover complete\n");
}

static void test_short_subscribed(struct bt_conn *conn, uint8_t err,
				  struct bt_gatt_subscribe_params *params)
{
	if (err) {
		TEST_FAIL("Subscribe failed (err %d)", err);
	}

	SET_FLAG(flag_short_subscribed);

	if (!params) {
		printk("params NULL\n");
		return;
	}

	if (params->value_handle == chrc_handle) {
		printk("Subscribed to short characteristic\n");
	} else {
		TEST_FAIL("Unknown handle %d", params->value_handle);
	}
}

static void test_long_subscribed(struct bt_conn *conn, uint8_t err,
				 struct bt_gatt_subscribe_params *params)
{
	if (err) {
		TEST_FAIL("Subscribe failed (err %d)", err);
	}

	SET_FLAG(flag_long_subscribed);

	if (!params) {
		printk("params NULL\n");
		return;
	}

	if (params->value_handle == long_chrc_handle) {
		printk("Subscribed to long characteristic\n");
	} else {
		TEST_FAIL("Unknown handle %d", params->value_handle);
	}
}

static atomic_t num_notifications;
static volatile size_t num_short_unsub_notifications;
uint8_t test_notify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params, const void *data,
		    uint16_t length)
{
	if (data == NULL) {
		if (params->value_handle == chrc_handle) {
			num_short_unsub_notifications++;
			SET_FLAG(flag_short_unsubscribed);
		}

		return BT_GATT_ITER_CONTINUE;
	}

	printk("Received notification #%ld with length %d\n", (long)atomic_inc(&num_notifications),
	       length);

	return BT_GATT_ITER_CONTINUE;
}

static void arm_short_unsubscribe(void)
{
	num_short_unsub_notifications = 0;
	UNSET_FLAG(flag_short_unsubscribed);
}

static void wait_for_short_unsubscribe(void)
{
	WAIT_FOR_FLAG(flag_short_unsubscribed);
	TEST_ASSERT(num_short_unsub_notifications == 1,
		    "Expected exactly one unsubscribe notification, got %zu",
		    num_short_unsub_notifications);
}

static struct bt_gatt_discover_params disc_params_short;
static struct bt_gatt_subscribe_params sub_params_short = {
	.notify = test_notify,
	.subscribe = test_short_subscribed,
	.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
	.disc_params = &disc_params_short,
	.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
	.value = BT_GATT_CCC_NOTIFY,
};
static struct bt_gatt_discover_params disc_params_long;
static struct bt_gatt_subscribe_params sub_params_long = {
	.notify = test_notify,
	.subscribe = test_long_subscribed,
	.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
	.disc_params = &disc_params_long,
	.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
	.value = BT_GATT_CCC_NOTIFY,
};

static void gatt_subscribe_short(enum bt_att_chan_opt opt)
{
	int err;

	sub_params_short.value = BT_GATT_CCC_NOTIFY;
	sub_params_short.value_handle = chrc_handle;
	sub_params_short.chan_opt = opt;
	err = bt_gatt_subscribe(g_conn, &sub_params_short);
	if (err < 0) {
		TEST_FAIL("Failed to subscribe");
	} else {
		printk("Subscribe request sent\n");
	}
}

static void gatt_unsubscribe_short(enum bt_att_chan_opt opt)
{
	int err;

	sub_params_short.value_handle = chrc_handle;
	sub_params_short.chan_opt = opt;
	err = bt_gatt_unsubscribe(g_conn, &sub_params_short);
	if (err < 0) {
		TEST_FAIL("Failed to unsubscribe");
	} else {
		printk("Unsubscribe request sent\n");
	}
}

static void gatt_subscribe_long(enum bt_att_chan_opt opt)
{
	int err;

	UNSET_FLAG(flag_long_subscribed);
	sub_params_long.value_handle = long_chrc_handle;
	sub_params_long.chan_opt = opt;
	err = bt_gatt_subscribe(g_conn, &sub_params_long);
	if (err < 0) {
		TEST_FAIL("Failed to subscribe");
	} else {
		printk("Subscribe request sent\n");
	}
}

static void gatt_unsubscribe_long(enum bt_att_chan_opt opt)
{
	int err;

	UNSET_FLAG(flag_long_subscribed);
	sub_params_long.value_handle = long_chrc_handle;
	sub_params_long.chan_opt = opt;
	err = bt_gatt_unsubscribe(g_conn, &sub_params_long);
	if (err < 0) {
		TEST_FAIL("Failed to unsubscribe");
	} else {
		printk("Unsubscribe request sent\n");
	}
}

static int try_unsubscribe_short(enum bt_att_chan_opt opt)
{
	sub_params_short.value_handle = chrc_handle;
	sub_params_short.chan_opt = opt;

	return bt_gatt_unsubscribe(g_conn, &sub_params_short);
}

static const uint8_t write_data[] = { 0x01, 0x02, 0x03, 0x04 };

static uint8_t read_func(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
			 const void *data, uint16_t length)
{
	if (err != 0) {
		TEST_FAIL("Read failed (err %u)", err);
	}

	if (data == NULL) {
		SET_FLAG(flag_read_complete);
		return BT_GATT_ITER_STOP;
	}

	return BT_GATT_ITER_CONTINUE;
}

static struct bt_gatt_read_params read_params;

static void gatt_read(enum bt_att_chan_opt opt)
{
	int err;

	read_params.func = read_func;
	read_params.handle_count = 1;
	read_params.single.handle = chrc_handle;
	read_params.single.offset = 0;
	read_params.chan_opt = opt;

	UNSET_FLAG(flag_read_complete);
	err = bt_gatt_read(g_conn, &read_params);
	if (err != 0) {
		TEST_FAIL("bt_gatt_read failed (err %d)", err);
	}
}

static void write_func(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	if (err != 0) {
		TEST_FAIL("Write failed (err %u)", err);
	}

	SET_FLAG(flag_write_complete);
}

static struct bt_gatt_write_params write_params;

static void gatt_write(enum bt_att_chan_opt opt)
{
	int err;

	write_params.func = write_func;
	write_params.handle = write_chrc_handle;
	write_params.offset = 0;
	write_params.data = write_data;
	write_params.length = sizeof(write_data);
	write_params.chan_opt = opt;

	UNSET_FLAG(flag_write_complete);
	err = bt_gatt_write(g_conn, &write_params);
	if (err != 0) {
		TEST_FAIL("bt_gatt_write failed (err %d)", err);
	}
}

static void setup(void)
{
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

	err = bt_conn_set_security(g_conn, BT_SECURITY_L2);
	if (err) {
		TEST_FAIL("Starting encryption procedure failed (%d)", err);
	}

	WAIT_FOR_FLAG(flag_is_encrypted);

	while (bt_eatt_count(g_conn) < CONFIG_BT_EATT_MAX) {
		k_sleep(K_MSEC(10));
	}

	printk("EATT connected\n");
}

static void test_main_none(void)
{
	setup();

	gatt_discover(BT_ATT_CHAN_OPT_NONE);
	gatt_subscribe_short(BT_ATT_CHAN_OPT_NONE);
	gatt_subscribe_long(BT_ATT_CHAN_OPT_NONE);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);
	printk("Subscribed\n");

	while (atomic_get(&num_notifications) < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	gatt_unsubscribe_long(BT_ATT_CHAN_OPT_NONE);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Unsubscribed\n");

	TEST_PASS("GATT client Passed");
}

static void test_main_unenhanced(void)
{
	setup();

	gatt_discover(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_subscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_subscribe_long(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Subscribed\n");

	while (atomic_get(&num_notifications) < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_unsubscribe_long(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Unsubscribed\n");

	TEST_PASS("GATT client Passed");
}

static void test_main_enhanced(void)
{
	setup();

	gatt_discover(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	gatt_subscribe_short(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	gatt_subscribe_long(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Subscribed\n");

	while (atomic_get(&num_notifications) < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	gatt_unsubscribe_long(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Unsubscribed\n");

	TEST_PASS("GATT client Passed");
}

static void test_main_mixed(void)
{
	setup();

	gatt_discover(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	gatt_subscribe_short(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	gatt_subscribe_long(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Subscribed\n");

	while (atomic_get(&num_notifications) < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_unsubscribe_long(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Unsubscribed\n");

	TEST_PASS("GATT client Passed");
}

static void test_main_racy(void)
{
	setup();

	gatt_discover(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);

	gatt_subscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);

	UNSET_FLAG(flag_short_subscribed);
	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	wait_for_short_unsubscribe();

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	gatt_subscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);

	wait_for_short_unsubscribe();

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	gatt_subscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_subscribe_long(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);
	printk("Subscribed\n");

	while (atomic_get(&num_notifications) < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_unsubscribe_long(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Unsubscribed\n");

	TEST_PASS("GATT client Passed");
}

static void test_main_reentrant(void)
{
	int err;

	setup();

	gatt_discover(BT_ATT_CHAN_OPT_NONE);

	gatt_subscribe_short(BT_ATT_CHAN_OPT_NONE);
	WAIT_FOR_FLAG(flag_short_subscribed);
	UNSET_FLAG(flag_short_subscribed);
	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	wait_for_short_unsubscribe();

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	gatt_subscribe_short(BT_ATT_CHAN_OPT_NONE);
	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	wait_for_short_unsubscribe();

	err = try_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	if (err != -EINVAL) {
		TEST_FAIL("Unsubscribe with no subscription: expected -EINVAL, got %d", err);
	}

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	gatt_subscribe_short(BT_ATT_CHAN_OPT_NONE);
	err = try_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	if (err != 0) {
		TEST_FAIL("Unsubscribe while subscribe pending: expected 0, got %d", err);
	}
	err = try_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	if (err != -EINVAL) {
		TEST_FAIL("Repeated unsubscribe while pending: expected -EINVAL, got %d", err);
	}
	wait_for_short_unsubscribe();

	UNSET_FLAG(flag_short_subscribed);
	gatt_subscribe_short(BT_ATT_CHAN_OPT_NONE);
	WAIT_FOR_FLAG(flag_short_subscribed);

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	err = try_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	if (err != 0) {
		TEST_FAIL("Settled unsubscribe: expected 0, got %d", err);
	}
	wait_for_short_unsubscribe();
	err = try_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	if (err != -EINVAL) {
		TEST_FAIL("Repeated settled unsubscribe: expected -EINVAL, got %d", err);
	}

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	gatt_subscribe_short(BT_ATT_CHAN_OPT_NONE);
	gatt_subscribe_long(BT_ATT_CHAN_OPT_NONE);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);
	printk("Subscribed\n");

	while (atomic_get(&num_notifications) < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_NONE);
	gatt_unsubscribe_long(BT_ATT_CHAN_OPT_NONE);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Unsubscribed\n");

	TEST_PASS("GATT client Passed");
}

static void test_main_crosstraffic(void)
{
	setup();

	gatt_discover(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);

	gatt_subscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	UNSET_FLAG(flag_short_subscribed);
	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	wait_for_short_unsubscribe();

	UNSET_FLAG(flag_short_subscribed);
	gatt_subscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_read(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_write(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_read_complete);
	WAIT_FOR_FLAG(flag_write_complete);

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_read(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_write(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	wait_for_short_unsubscribe();
	WAIT_FOR_FLAG(flag_read_complete);
	WAIT_FOR_FLAG(flag_write_complete);

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	gatt_subscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_read(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_write(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	wait_for_short_unsubscribe();
	WAIT_FOR_FLAG(flag_read_complete);
	WAIT_FOR_FLAG(flag_write_complete);

	UNSET_FLAG(flag_short_subscribed);
	arm_short_unsubscribe();
	gatt_subscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_subscribe_long(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);
	printk("Subscribed\n");

	while (atomic_get(&num_notifications) < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	gatt_unsubscribe_short(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	gatt_unsubscribe_long(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_short_subscribed);
	WAIT_FOR_FLAG(flag_long_subscribed);

	printk("Unsubscribed\n");

	TEST_PASS("GATT client Passed");
}

static void test_both_subscribed(struct bt_conn *conn, uint8_t err,
				 struct bt_gatt_subscribe_params *params)
{
	TEST_ASSERT(err == 0U, "Subscribe failed (err %u)", err);

	SET_FLAG(flag_both_subscribed);
}

static atomic_t num_both_values;

static uint8_t test_both_notify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
				const void *data, uint16_t length)
{
	if (data != NULL) {
		printk("Received value #%ld with length %u\n", (long)atomic_inc(&num_both_values),
		       length);
	}

	return BT_GATT_ITER_CONTINUE;
}

static struct bt_gatt_discover_params disc_params_both;
static struct bt_gatt_subscribe_params sub_params_both = {
	.notify = test_both_notify,
	.subscribe = test_both_subscribed,
	.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
	.disc_params = &disc_params_both,
	.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
	.value = BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE,
};

static void test_main_broadcast(void)
{
	int err;

	setup();

	gatt_discover(BT_ATT_CHAN_OPT_NONE);
	TEST_ASSERT(both_chrc_handle != 0U, "Did not discover both_chrc");

	sub_params_both.value_handle = both_chrc_handle;
	err = bt_gatt_subscribe(g_conn, &sub_params_both);
	TEST_ASSERT(err == 0, "Failed to subscribe (err %d)", err);
	WAIT_FOR_FLAG(flag_both_subscribed);

	/* The server broadcasts one indication and one notification */
	while (atomic_get(&num_both_values) < 2) {
		k_sleep(K_MSEC(10));
	}

	TEST_PASS_AND_EXIT("GATT client passed");
}

static atomic_t num_broadcast_long;
static atomic_t num_broadcast_short;

static void mtu_exchange_cb(struct bt_conn *conn, uint8_t err,
			    struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);

	TEST_ASSERT(err == 0U, "MTU exchange failed (err 0x%02x)", err);

	SET_FLAG(flag_mtu_exchanged);
}

static uint8_t broadcast_mtu_notify_cb(struct bt_conn *conn,
				       struct bt_gatt_subscribe_params *params, const void *data,
				       uint16_t length)
{
	static const uint8_t expected_short[] = {
		LISTIFY(CHRC_SIZE, IDENTITY_ITEM, (,))
	};
	static const uint8_t expected_long[] = {
		LISTIFY(LONG_CHRC_SIZE, IDENTITY_ITEM, (,))
	};

	ARG_UNUSED(conn);
	ARG_UNUSED(params);

	if (data == NULL) {
		return BT_GATT_ITER_CONTINUE;
	}

	if (length == LONG_CHRC_SIZE) {
		TEST_ASSERT(memcmp(data, expected_long, LONG_CHRC_SIZE) == 0,
			    "Long payload mismatch");
		(void)atomic_inc(&num_broadcast_long);
	} else if (length == CHRC_SIZE) {
		TEST_ASSERT(memcmp(data, expected_short, CHRC_SIZE) == 0,
			    "Short marker payload mismatch");
		(void)atomic_inc(&num_broadcast_short);
	} else {
		TEST_FAIL("Unexpected payload length %u", length);
	}

	return BT_GATT_ITER_CONTINUE;
}

static void run_broadcast_mtu_client(bool large_mtu)
{
	static struct bt_gatt_exchange_params exchange_params = {
		.func = mtu_exchange_cb,
	};
	static struct bt_gatt_discover_params disc_params;
	static struct bt_gatt_subscribe_params sub_params = {
		.notify = broadcast_mtu_notify_cb,
		.subscribe = test_both_subscribed,
		.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
		.disc_params = &disc_params,
		.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
		.value = BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE,
	};
	const bool first = (get_device_nbr() == 0U);
	int err;

	TEST_ASSERT(bk_sync_init() == 0, "Failed to init sync");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	if (!first) {
		bk_sync_wait();
	}

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, device_found);
	TEST_ASSERT(err == 0, "Scanning failed to start (err %d)", err);
	WAIT_FOR_FLAG(flag_is_connected);

	if (large_mtu) {
		UNSET_FLAG(flag_mtu_exchanged);
		err = bt_gatt_exchange_mtu(g_conn, &exchange_params);
		TEST_ASSERT(err == 0, "MTU exchange start failed (err %d)", err);
		WAIT_FOR_FLAG(flag_mtu_exchanged);
		TEST_ASSERT(bt_gatt_get_mtu(g_conn) >= LONG_CHRC_SIZE + 3U,
			    "Unexpected large MTU %u", bt_gatt_get_mtu(g_conn));
	} else {
		TEST_ASSERT(bt_gatt_get_mtu(g_conn) == 23U, "Unexpected small MTU %u",
			    bt_gatt_get_mtu(g_conn));
	}

	gatt_discover(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	TEST_ASSERT(both_chrc_handle != 0U, "Did not discover both_chrc");
	TEST_ASSERT(write_chrc_handle != 0U, "Did not discover write_chrc");

	UNSET_FLAG(flag_both_subscribed);
	sub_params.value_handle = both_chrc_handle;
	err = bt_gatt_subscribe(g_conn, &sub_params);
	TEST_ASSERT(err == 0, "Failed to subscribe (err %d)", err);
	WAIT_FOR_FLAG(flag_both_subscribed);

	gatt_write(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_write_complete);

	if (first) {
		bk_sync_send();
	}

	WAIT_FOR_VAL(num_broadcast_short, 1);

	if (large_mtu) {
		TEST_ASSERT(atomic_get(&num_broadcast_long) == 2,
			    "Expected 2 long values on large-MTU peer, got %ld",
			    (long)atomic_get(&num_broadcast_long));
	} else {
		TEST_ASSERT(atomic_get(&num_broadcast_long) == 0,
			    "Expected 0 long values on small-MTU peer, got %ld",
			    (long)atomic_get(&num_broadcast_long));
	}

	gatt_write(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	WAIT_FOR_FLAG(flag_write_complete);

	TEST_PASS("GATT client passed");
}

static void test_main_broadcast_small(void)
{
	run_broadcast_mtu_client(false);
}

static void test_main_broadcast_large(void)
{
	run_broadcast_mtu_client(true);
}

DEFINE_FLAG_STATIC(flag_no_ccc_failed);
DEFINE_FLAG_STATIC(flag_no_ccc_handed_back);

static void test_no_ccc_subscribed(struct bt_conn *conn, uint8_t err,
				   struct bt_gatt_subscribe_params *params)
{
	TEST_ASSERT(err == BT_ATT_ERR_ATTRIBUTE_NOT_FOUND, "Unexpected err 0x%02x", err);

	SET_FLAG(flag_no_ccc_failed);
}

static uint8_t test_no_ccc_notify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
				  const void *data, uint16_t length)
{
	TEST_ASSERT(data == NULL, "Unexpected value with length %u", length);
	TEST_ASSERT(IS_FLAG_SET(flag_no_ccc_failed), "Handed back without a subscribe callback");

	SET_FLAG(flag_no_ccc_handed_back);

	return BT_GATT_ITER_STOP;
}

static void test_main_no_ccc(void)
{
	static struct bt_gatt_discover_params disc_params;
	static struct bt_gatt_subscribe_params sub_params = {
		.notify = test_no_ccc_notify,
		.subscribe = test_no_ccc_subscribed,
		.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
		.disc_params = &disc_params,
		.value = BT_GATT_CCC_NOTIFY,
	};
	int err;

	setup();

	gatt_discover(BT_ATT_CHAN_OPT_NONE);

	/* The User Description descriptor is between the value and the CCC, so a discovery that
	 * ends there finds no CCC
	 */
	sub_params.value_handle = chrc_handle;
	sub_params.end_handle = chrc_handle + 1U;
	err = bt_gatt_subscribe(g_conn, &sub_params);
	TEST_ASSERT(err == 0, "Failed to subscribe (err %d)", err);
	WAIT_FOR_FLAG(flag_no_ccc_handed_back);

	TEST_PASS_AND_EXIT("GATT client passed");
}

static void test_main_reserved_bit(void)
{
	int err;

	setup();

	gatt_discover(BT_ATT_CHAN_OPT_NONE);

	/* A server ignores a Reserved bit that a client sets anyway (Core 6.3,
	 * Vol 1, Part E, Section 2.4.1).
	 */
	sub_params_short.value = BT_GATT_CCC_NOTIFY | BIT(2);
	sub_params_short.value_handle = chrc_handle;
	err = bt_gatt_subscribe(g_conn, &sub_params_short);
	TEST_ASSERT(err == 0, "Failed to subscribe (err %d)", err);
	WAIT_FOR_FLAG(flag_short_subscribed);

	while (atomic_get(&num_notifications) < 1) {
		k_sleep(K_MSEC(10));
	}

	TEST_PASS_AND_EXIT("GATT client passed");
}

static atomic_t reads_outstanding;

static uint8_t fill_read_done(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
			      const void *data, uint16_t length)
{
	TEST_ASSERT(err == 0U, "Read failed (err %u)", err);

	(void)atomic_dec(&reads_outstanding);

	return BT_GATT_ITER_STOP;
}

/* Nothing waits for an ATT request on the thread that runs this, so a subscribe here fails at once
 * when they are used up
 */
static uint8_t fill_read_func(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
			      const void *data, uint16_t length)
{
	static struct bt_gatt_read_params fill_params[CONFIG_BT_ATT_TX_COUNT];
	int sub_err;

	TEST_ASSERT(err == 0U, "Read failed (err %u)", err);

	ARRAY_FOR_EACH_PTR(fill_params, fill) {
		fill->func = fill_read_done;
		fill->handle_count = 1U;
		fill->single.handle = chrc_handle;

		if (bt_gatt_read(conn, fill) != 0) {
			break;
		}

		(void)atomic_inc(&reads_outstanding);
	}

	sub_params_short.value_handle = chrc_handle;
	sub_err = bt_gatt_subscribe(conn, &sub_params_short);
	TEST_ASSERT(sub_err == -ENOMEM, "Subscribe did not run out of requests (err %d)", sub_err);

	SET_FLAG(flag_read_complete);

	return BT_GATT_ITER_STOP;
}

/* A CCC discovery that could not start must not get in the way of the next subscribe */
static void test_main_subscribe_no_mem(void)
{
	int err;

	setup();

	gatt_discover(BT_ATT_CHAN_OPT_NONE);

	read_params.func = fill_read_func;
	read_params.handle_count = 1U;
	read_params.single.handle = chrc_handle;
	err = bt_gatt_read(g_conn, &read_params);
	TEST_ASSERT(err == 0, "Failed to read (err %d)", err);
	WAIT_FOR_FLAG(flag_read_complete);
	WAIT_FOR_VAL(reads_outstanding, 0);

	err = bt_gatt_subscribe(g_conn, &sub_params_short);
	TEST_ASSERT(err == 0, "Failed to subscribe (err %d)", err);
	WAIT_FOR_FLAG(flag_short_subscribed);

	/* gatt_server_reserved_bit sends one notification */
	WAIT_FOR_VAL(num_notifications, 1);

	TEST_PASS_AND_EXIT("GATT client passed");
}

DEFINE_FLAG_STATIC(flag_no_ccc);

static uint8_t no_ccc_notify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			     const void *data, uint16_t length)
{
	TEST_ASSERT(data == NULL, "Value received without a subscription");

	SET_FLAG(flag_no_ccc);

	return BT_GATT_ITER_STOP;
}

static void connect_next_peer(void)
{
	int err;

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, device_found);
	TEST_ASSERT(err == 0, "Scanning failed to start (err %d)", err);

	WAIT_FOR_FLAG(flag_is_connected);
}

static void disconnect_peer(void)
{
	int err;

	err = bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	TEST_ASSERT(err == 0, "Failed to disconnect (err %d)", err);

	WAIT_FOR_FLAG_UNSET(flag_is_connected);
}

/* A subscribe that ends without a subscription must not keep a subscription entry for the peer:
 * each half of the test meets one peer more than the client has entries for
 */
static void test_main_many_peers(void)
{
	static struct bt_gatt_discover_params disc_params_no_ccc;
	static struct bt_gatt_subscribe_params sub_params_no_ccc = {
		.notify = no_ccc_notify,
		.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
		.disc_params = &disc_params_no_ccc,
		.value = BT_GATT_CCC_NOTIFY,
	};
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	/* CCC discovery finds no CCC */
	for (uint32_t peer_idx = 0U; peer_idx < SUB_PEER_COUNT; peer_idx++) {
		connect_next_peer();

		if (peer_idx == 0U) {
			gatt_discover(BT_ATT_CHAN_OPT_NONE);
		}

		/* The write characteristic has no descriptors, and the handle after its value is
		 * the declaration of the next characteristic
		 */
		sub_params_no_ccc.value_handle = write_chrc_handle;
		sub_params_no_ccc.end_handle = write_chrc_handle + 1U;
		UNSET_FLAG(flag_no_ccc);
		err = bt_gatt_subscribe(g_conn, &sub_params_no_ccc);
		TEST_ASSERT(err == 0, "Peer %u: failed to subscribe (err %d)", peer_idx, err);
		WAIT_FOR_FLAG(flag_no_ccc);

		disconnect_peer();
	}

	/* CCC discovery cannot start: EATT needs encryption */
	for (uint32_t peer_idx = 0U; peer_idx < SUB_PEER_COUNT; peer_idx++) {
		/* Nothing keeps the parameters of a CCC discovery that cannot start */
		struct bt_gatt_discover_params disc_params = { 0 };
		struct bt_gatt_subscribe_params sub_params = {
			.notify = no_ccc_notify,
			.value_handle = chrc_handle,
			.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE,
			.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
			.disc_params = &disc_params,
			.value = BT_GATT_CCC_NOTIFY,
			.chan_opt = BT_ATT_CHAN_OPT_ENHANCED_ONLY,
		};

		connect_next_peer();

		err = bt_gatt_subscribe(g_conn, &sub_params);
		TEST_ASSERT(err == -EINVAL, "Peer %u: expected -EINVAL, got %d", peer_idx, err);

		disconnect_peer();
	}

	TEST_PASS_AND_EXIT("GATT client passed");
}

static const struct bst_test_instance test_vcs[] = {
	{
		.test_id = "gatt_client_none",
		.test_main_f = test_main_none,
	},
	{
		.test_id = "gatt_client_unenhanced",
		.test_main_f = test_main_unenhanced,
	},
	{
		.test_id = "gatt_client_enhanced",
		.test_main_f = test_main_enhanced,
	},
	{
		.test_id = "gatt_client_mixed",
		.test_main_f = test_main_mixed,
	},
	{
		.test_id = "gatt_client_racy",
		.test_main_f = test_main_racy,
	},
	{
		.test_id = "gatt_client_reentrant",
		.test_main_f = test_main_reentrant,
	},
	{
		.test_id = "gatt_client_crosstraffic",
		.test_main_f = test_main_crosstraffic,
	},
	{
		.test_id = "gatt_client_broadcast",
		.test_main_f = test_main_broadcast,
	},
	{
		.test_id = "gatt_client_broadcast_small",
		.test_main_f = test_main_broadcast_small,
	},
	{
		.test_id = "gatt_client_broadcast_large",
		.test_main_f = test_main_broadcast_large,
	},
	{
		.test_id = "gatt_client_no_ccc",
		.test_main_f = test_main_no_ccc,
	},
	{
		.test_id = "gatt_client_reserved_bit",
		.test_main_f = test_main_reserved_bit,
	},
	{
		.test_id = "gatt_client_subscribe_no_mem",
		.test_main_f = test_main_subscribe_no_mem,
	},
	{
		.test_id = "gatt_client_many_peers",
		.test_main_f = test_main_many_peers,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_gatt_client_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_vcs);
}
