/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stddef.h>
#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/types.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>

#include "babblekit/testcase.h"
#include "babblekit/flags.h"
#include "common.h"

extern enum bst_result_t bst_result;

DEFINE_FLAG_STATIC(flag_is_connected);
DEFINE_FLAG_STATIC(flag_short_subscribe);
DEFINE_FLAG_STATIC(flag_long_subscribe);
DEFINE_FLAG_STATIC(flag_both_subscribe);
DEFINE_FLAG_STATIC(flag_both_indicated);
DEFINE_FLAG_STATIC(flag_both_ind_destroyed);
DEFINE_FLAG_STATIC(flag_both_notified);

static struct bt_conn *g_conn;
static atomic_t write_count;
static atomic_t ind_confirm_count;

#define ARRAY_ITEM(i, _) i
const uint8_t chrc_data[] = { LISTIFY(CHRC_SIZE, ARRAY_ITEM, (,)) }; /* 1, 2, 3 ... */
const uint8_t long_chrc_data[] = { LISTIFY(LONG_CHRC_SIZE, ARRAY_ITEM, (,)) }; /* 1, 2, 3 ... */

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0) {
		TEST_FAIL("Failed to connect to %s (%u)", bt_conn_dst_str(conn), err);
		return;
	}

	printk("Connected to %s\n", bt_conn_dst_str(conn));

	if (g_conn == NULL) {
		g_conn = bt_conn_ref(conn);
	}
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

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

static ssize_t read_test_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	printk("Read short\n");
	return bt_gatt_attr_read(conn, attr, buf, len, offset, (void *)chrc_data,
				 sizeof(chrc_data));
}

static ssize_t read_long_test_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
				   uint16_t len, uint16_t offset)
{
	printk("Read long\n");
	return bt_gatt_attr_read(conn, attr, buf, len, offset, (void *)long_chrc_data,
				 sizeof(long_chrc_data));
}

static void short_subscribe(const struct bt_gatt_attr *attr, uint16_t value)
{
	const bool notif_enabled = (value == BT_GATT_CCC_NOTIFY);

	if (notif_enabled) {
		SET_FLAG(flag_short_subscribe);
	}

	printk("Short notifications %s\n", notif_enabled ? "enabled" : "disabled");
}

static void long_subscribe(const struct bt_gatt_attr *attr, uint16_t value)
{
	const bool notif_enabled = (value == BT_GATT_CCC_NOTIFY);

	if (notif_enabled) {
		SET_FLAG(flag_long_subscribe);
	}

	printk("Long notifications %s\n", notif_enabled ? "enabled" : "disabled");
}

static void both_subscribe(const struct bt_gatt_attr *attr, uint16_t value)
{
	if (value == (BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		SET_FLAG(flag_both_subscribe);
	}
}

static uint8_t write_chrc_data[CHRC_SIZE];

static ssize_t write_test_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			       const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	printk("Write chrc\n");

	if (offset + len > sizeof(write_chrc_data)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	(void)memcpy(write_chrc_data + offset, buf, len);
	(void)atomic_inc(&write_count);

	return len;
}

BT_GATT_SERVICE_DEFINE(test_svc, BT_GATT_PRIMARY_SERVICE(TEST_SERVICE_UUID),
		       BT_GATT_CHARACTERISTIC(TEST_CHRC_UUID,
					      BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_READ,
					      BT_GATT_PERM_READ, read_test_chrc, NULL, NULL),
		       BT_GATT_CUD("Short test_svc format description", BT_GATT_PERM_READ),
		       BT_GATT_CCC(short_subscribe, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
		       BT_GATT_CHARACTERISTIC(TEST_LONG_CHRC_UUID,
					      BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_READ,
					      BT_GATT_PERM_READ, read_long_test_chrc, NULL, NULL),
		       BT_GATT_CCC(long_subscribe, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
		       BT_GATT_CHARACTERISTIC(TEST_WRITE_CHRC_UUID,
					      BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
					      BT_GATT_PERM_WRITE, NULL, write_test_chrc, NULL),
		       BT_GATT_CHARACTERISTIC(TEST_BOTH_CHRC_UUID,
					      BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE |
						      BT_GATT_CHRC_READ,
					      BT_GATT_PERM_READ, read_test_chrc, NULL, NULL),
		       BT_GATT_CCC(both_subscribe, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE));

static volatile size_t num_notifications_sent;

static void notification_sent(struct bt_conn *conn, void *user_data)
{
	size_t *length = user_data;

	printk("Sent notification #%u with length %d\n", num_notifications_sent++, *length);
}

static void short_notify(enum bt_att_chan_opt opt)
{
	static size_t length = CHRC_SIZE;
	static struct bt_gatt_notify_params params = {
		.attr = &attr_test_svc[1],
		.data = chrc_data,
		.len = CHRC_SIZE,
		.func = notification_sent,
		.user_data = &length,
		.uuid = NULL,
	};
	int err;

	params.chan_opt = opt;

	do {
		err = bt_gatt_notify_cb(g_conn, &params);

		if (err == -ENOMEM) {
			k_sleep(K_MSEC(10));
		} else if (err) {
			TEST_FAIL("Short notify failed (err %d)", err);
		}
	} while (err);
}

static void long_notify(enum bt_att_chan_opt opt)
{
	static size_t length = LONG_CHRC_SIZE;
	static struct bt_gatt_notify_params params = {
		.attr = &attr_test_svc[5],
		.data = long_chrc_data,
		.len = LONG_CHRC_SIZE,
		.func = notification_sent,
		.user_data = &length,
		.uuid = NULL,
	};
	int err;

	params.chan_opt = opt;

	do {
		err = bt_gatt_notify_cb(g_conn, &params);

		if (err == -ENOMEM) {
			k_sleep(K_MSEC(10));
		} else if (err) {
			TEST_FAIL("Long notify failed (err %d)", err);
		}
	} while (err);
}

static void advertise_and_wait_connected(void)
{
	int err;
	const struct bt_data ad[] = {
		BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	};

	err = bt_enable(NULL);
	if (err != 0) {
		TEST_FAIL("Bluetooth init failed (err %d)", err);
		return;
	}

	printk("Bluetooth initialized\n");

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), NULL, 0);
	if (err != 0) {
		TEST_FAIL("Advertising failed to start (err %d)", err);
		return;
	}

	printk("Advertising successfully started\n");

	WAIT_FOR_FLAG(flag_is_connected);
}

static void setup(void)
{
	advertise_and_wait_connected();

	while (bt_eatt_count(g_conn) < CONFIG_BT_EATT_MAX) {
		k_sleep(K_MSEC(100));
	}
	printk("EATT connected\n");

	WAIT_FOR_FLAG(flag_short_subscribe);
	WAIT_FOR_FLAG(flag_long_subscribe);
}

static void test_main_none(void)
{
	setup();

	for (int i = 0; i < NOTIFICATION_COUNT / 2; i++) {
		short_notify(BT_ATT_CHAN_OPT_NONE);
		long_notify(BT_ATT_CHAN_OPT_NONE);
	}

	while (num_notifications_sent < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	TEST_PASS("GATT server passed");
}

static void test_main_enhanced(void)
{
	setup();

	for (int i = 0; i < NOTIFICATION_COUNT / 2; i++) {
		short_notify(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
		long_notify(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	}

	while (num_notifications_sent < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	TEST_PASS("GATT server passed");
}

static void test_main_unenhanced(void)
{
	setup();

	for (int i = 0; i < NOTIFICATION_COUNT / 2; i++) {
		short_notify(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
		long_notify(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	}

	while (num_notifications_sent < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	TEST_PASS("GATT server passed");
}

static void test_main_mixed(void)
{
	setup();

	for (int i = 0; i < NOTIFICATION_COUNT / 2; i++) {
		short_notify(BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
		long_notify(BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	}

	while (num_notifications_sent < NOTIFICATION_COUNT) {
		k_sleep(K_MSEC(100));
	}

	TEST_PASS("GATT server passed");
}

static void both_indicated(struct bt_conn *conn, struct bt_gatt_indicate_params *params,
			   uint8_t err)
{
	TEST_ASSERT(err == 0U, "Indication failed (err 0x%02x)", err);

	SET_FLAG(flag_both_indicated);
}

static void both_notified(struct bt_conn *conn, void *user_data)
{
	SET_FLAG(flag_both_notified);
}

/* A client may enable notifications and indications at the same time, and is
 * then subscribed to both, so a broadcast of either kind has to reach it.
 */
static void test_main_broadcast(void)
{
	static struct bt_gatt_indicate_params ind_params = {
		.data = chrc_data,
		.len = CHRC_SIZE,
		.func = both_indicated,
	};
	static struct bt_gatt_notify_params ntf_params = {
		.data = chrc_data,
		.len = CHRC_SIZE,
		.func = both_notified,
	};
	const struct bt_gatt_attr *attr;
	int err;

	advertise_and_wait_connected();
	WAIT_FOR_FLAG(flag_both_subscribe);

	attr = bt_gatt_find_by_uuid(attr_test_svc, ARRAY_SIZE(attr_test_svc), TEST_BOTH_CHRC_UUID);
	TEST_ASSERT(attr != NULL, "Characteristic value not found");

	ind_params.attr = attr;
	err = bt_gatt_indicate(NULL, &ind_params);
	TEST_ASSERT(err == 0, "Indication broadcast failed (err %d)", err);
	WAIT_FOR_FLAG(flag_both_indicated);

	ntf_params.attr = attr;
	err = bt_gatt_notify_cb(NULL, &ntf_params);
	TEST_ASSERT(err == 0, "Notification broadcast failed (err %d)", err);
	WAIT_FOR_FLAG(flag_both_notified);

	/* The client ends the simulation once it has received both values */
	TEST_PASS("GATT server passed");
}

static void both_ind_destroyed(struct bt_gatt_indicate_params *params)
{
	ARG_UNUSED(params);

	SET_FLAG(flag_both_ind_destroyed);
}

static void both_indicated_count(struct bt_conn *conn, struct bt_gatt_indicate_params *params,
				 uint8_t err)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);

	TEST_ASSERT(err == 0U, "Indication failed (err 0x%02x)", err);

	(void)atomic_inc(&ind_confirm_count);
}

/* Two subscribers connect sequentially, one with ATT MTU 23 and one with a
 * larger MTU. A broadcast value that exceeds MTU 23 must still reach the
 * large-MTU subscriber regardless of subscription order.
 */
static void test_main_broadcast_mtu(void)
{
	const struct bt_data ad[] = {
		BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	};
	static struct bt_gatt_indicate_params ind_params = {
		.data = long_chrc_data,
		.len = LONG_CHRC_SIZE,
		.func = both_indicated_count,
		.destroy = both_ind_destroyed,
	};
	const struct bt_gatt_attr *attr;
	int err;

	atomic_set(&write_count, 0);
	atomic_set(&ind_confirm_count, 0);

	advertise_and_wait_connected();
	WAIT_FOR_VAL(write_count, 1);

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), NULL, 0);
	TEST_ASSERT(err == 0, "Failed to restart advertising (err %d)", err);
	WAIT_FOR_VAL(write_count, 2);

	attr = bt_gatt_find_by_uuid(attr_test_svc, ARRAY_SIZE(attr_test_svc), TEST_BOTH_CHRC_UUID);
	TEST_ASSERT(attr != NULL, "Characteristic value not found");

	err = bt_gatt_notify(NULL, attr, long_chrc_data, LONG_CHRC_SIZE);
	TEST_ASSERT(err == 0, "Long notification broadcast failed (err %d)", err);

	UNSET_FLAG(flag_both_ind_destroyed);
	ind_params.attr = attr;
	err = bt_gatt_indicate(NULL, &ind_params);
	TEST_ASSERT(err == 0, "Long indication broadcast failed (err %d)", err);
	WAIT_FOR_FLAG(flag_both_ind_destroyed);
	TEST_ASSERT(atomic_get(&ind_confirm_count) == 1,
		    "Expected 1 indication confirmation, got %ld",
		    (long)atomic_get(&ind_confirm_count));

	err = bt_gatt_notify(NULL, attr, chrc_data, CHRC_SIZE);
	TEST_ASSERT(err == 0, "Short marker broadcast failed (err %d)", err);

	WAIT_FOR_VAL(write_count, 4);

	TEST_PASS("GATT server passed");
}

static void test_main_no_ccc(void)
{
	advertise_and_wait_connected();

	/* The client ends the simulation once its subscription has failed */
	TEST_PASS("GATT server passed");
}

/* A client that sets a Reserved bit next to the notify bit is subscribed:
 * short_subscribe(), which compares the value with BT_GATT_CCC_NOTIFY, has to
 * see it that way, and a notification sent to all peers has to reach it.
 */
static void test_main_reserved_bit(void)
{
	int err;

	advertise_and_wait_connected();
	WAIT_FOR_FLAG(flag_short_subscribe);

	err = bt_gatt_notify(NULL, &attr_test_svc[1], chrc_data, CHRC_SIZE);
	TEST_ASSERT(err == 0, "Notification broadcast failed (err %d)", err);

	/* The client ends the simulation once it has received the value */
	TEST_PASS("GATT server passed");
}

/* The client meets a new peer on every connection: the server takes a new identity address each
 * time
 */
static void test_main_many_peers(void)
{
	const struct bt_data ad[] = {
		BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	};
	/* gatt_client_many_peers goes through SUB_PEER_COUNT peers twice */
	const uint32_t conn_count = 2U * SUB_PEER_COUNT;
	struct bt_le_adv_param param = *BT_LE_ADV_CONN_FAST_1;
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_id_create(NULL, NULL);
	TEST_ASSERT(err > 0, "Failed to create an identity (err %d)", err);
	param.id = (uint8_t)err;

	for (uint32_t conn_idx = 0U; conn_idx < conn_count; conn_idx++) {
		if (conn_idx > 0U) {
			err = bt_id_reset(param.id, NULL, NULL);
			TEST_ASSERT(err == param.id, "Failed to reset the identity (err %d)", err);
		}

		err = bt_le_adv_start(&param, ad, ARRAY_SIZE(ad), NULL, 0);
		TEST_ASSERT(err == 0, "Advertising failed to start (err %d)", err);

		WAIT_FOR_FLAG(flag_is_connected);

		if (conn_idx < conn_count - 1U) {
			WAIT_FOR_FLAG_UNSET(flag_is_connected);
		}
	}

	/* The client ends the simulation once it is done with the last peer */
	TEST_PASS("GATT server passed");
}

static const struct bst_test_instance test_gatt_server[] = {
	{
		.test_id = "gatt_server_none",
		.test_main_f = test_main_none,
	},
	{
		.test_id = "gatt_server_unenhanced",
		.test_main_f = test_main_unenhanced,
	},
	{
		.test_id = "gatt_server_enhanced",
		.test_main_f = test_main_enhanced,
	},
	{
		.test_id = "gatt_server_mixed",
		.test_main_f = test_main_mixed,
	},
	{
		.test_id = "gatt_server_broadcast",
		.test_main_f = test_main_broadcast,
	},
	{
		.test_id = "gatt_server_broadcast_mtu",
		.test_main_f = test_main_broadcast_mtu,
	},
	{
		.test_id = "gatt_server_no_ccc",
		.test_main_f = test_main_no_ccc,
	},
	{
		.test_id = "gatt_server_reserved_bit",
		.test_main_f = test_main_reserved_bit,
	},
	{
		.test_id = "gatt_server_many_peers",
		.test_main_f = test_main_many_peers,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_gatt_server_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_gatt_server);
}
