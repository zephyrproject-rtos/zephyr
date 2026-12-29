/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#include "bstests.h"
#include "babblekit/flags.h"
#include "babblekit/testcase.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(test_enforce_change_unaware, LOG_LEVEL_INF);

DEFINE_FLAG_STATIC(flag_connected);
DEFINE_FLAG_STATIC(flag_discovered);
DEFINE_FLAG_STATIC(flag_written);
DEFINE_FLAG_STATIC(flag_subscribed);
DEFINE_FLAG_STATIC(flag_sc_indicated);
DEFINE_FLAG_STATIC(flag_notified);
DEFINE_FLAG_STATIC(flag_indicated);
DEFINE_FLAG_STATIC(flag_confirmed);

static struct bt_conn *g_conn;
static uint16_t discovered_handle;

#define TEST_SVC_UUID                                                                              \
	BT_UUID_DECLARE_128(0x7a, 0x0c, 0x2b, 0x52, 0x11, 0x4e, 0x4d, 0x0b, 0x9a, 0x51, 0x60,      \
			    0x3e, 0x24, 0x8c, 0x5f, 0x10)
#define TEST_CHRC_UUID                                                                             \
	BT_UUID_DECLARE_128(0x7a, 0x0c, 0x2b, 0x52, 0x11, 0x4e, 0x4d, 0x0b, 0x9a, 0x51, 0x60,      \
			    0x3e, 0x24, 0x8c, 0x5f, 0x11)
#define NEW_SVC_UUID                                                                               \
	BT_UUID_DECLARE_128(0x7a, 0x0c, 0x2b, 0x52, 0x11, 0x4e, 0x4d, 0x0b, 0x9a, 0x51, 0x60,      \
			    0x3e, 0x24, 0x8c, 0x5f, 0x12)

BT_GATT_SERVICE_DEFINE(test_svc,
	BT_GATT_PRIMARY_SERVICE(TEST_SVC_UUID),
	BT_GATT_CHARACTERISTIC(TEST_CHRC_UUID, BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

static struct bt_gatt_attr new_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(NEW_SVC_UUID),
};

static struct bt_gatt_service new_svc = BT_GATT_SERVICE(new_attrs);

static void connected(struct bt_conn *conn, uint8_t err)
{
	TEST_ASSERT(err == 0, "Connection failed (err 0x%02x)", err);

	if (g_conn == NULL) {
		g_conn = bt_conn_ref(conn);
	}

	SET_FLAG(flag_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	TEST_FAIL("Disconnected (reason 0x%02x)", reason);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

/* Server */

#define NOTIFY_VALUE   0x01
#define INDICATE_VALUE 0x02

static int notify(void)
{
	static const uint8_t value = NOTIFY_VALUE;

	return bt_gatt_notify(g_conn, &test_svc.attrs[1], &value, sizeof(value));
}

static void indicate_cb(struct bt_conn *conn, struct bt_gatt_indicate_params *params, uint8_t err)
{
	TEST_ASSERT(err == 0, "Indication failed (err 0x%02x)", err);

	SET_FLAG(flag_confirmed);
}

static int indicate(void)
{
	static const uint8_t value = INDICATE_VALUE;
	static struct bt_gatt_indicate_params params;

	params.attr = &test_svc.attrs[1];
	params.func = indicate_cb;
	params.data = &value;
	params.len = sizeof(value);

	return bt_gatt_indicate(g_conn, &params);
}

/* Notify and indicate, and expect the same result for both */
static int send_both(void)
{
	int err_notify = notify();
	int err_indicate = indicate();

	TEST_ASSERT(err_notify == err_indicate, "Notification returned %d, indication %d",
		    err_notify, err_indicate);

	if (err_indicate == 0) {
		WAIT_FOR_FLAG(flag_confirmed);
		UNSET_FLAG(flag_confirmed);
	}

	return err_notify;
}

static void server(void)
{
	const struct bt_gatt_attr *chrc = &test_svc.attrs[1];
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (%d)", err);

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0, NULL, 0);
	TEST_ASSERT(err == 0, "bt_le_adv_start failed (%d)", err);

	WAIT_FOR_FLAG(flag_connected);

	/* The client enables robust caching, then subscribes */
	while (!bt_gatt_is_subscribed(g_conn, chrc, BT_GATT_CCC_INDICATE)) {
		k_sleep(K_MSEC(10));
	}

	err = send_both();
	TEST_ASSERT(err == 0, "Sending to change-aware client failed (%d)", err);

	/* The client becomes change-unaware */
	err = bt_gatt_service_register(&new_svc);
	TEST_ASSERT(err == 0, "bt_gatt_service_register failed (%d)", err);

	err = send_both();
	TEST_ASSERT(err == -EAGAIN, "Sending to change-unaware client returned %d", err);

	/* It confirms the Service Changed indication and is change-aware again */
	for (int i = 0; (i < 500) && (err == -EAGAIN); i++) {
		k_sleep(K_MSEC(10));
		err = notify();
	}

	TEST_ASSERT(err != -EAGAIN, "Client did not become change-aware");

	TEST_ASSERT(err == 0, "Notification after Service Changed failed (%d)", err);

	err = indicate();
	TEST_ASSERT(err == 0, "Indication after Service Changed failed (%d)", err);
	WAIT_FOR_FLAG(flag_confirmed);

	TEST_PASS("Server done");
}

/* Client */

static void device_found(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
			 struct net_buf_simple *ad)
{
	int err;

	if (g_conn != NULL || type != BT_GAP_ADV_TYPE_ADV_IND) {
		return;
	}

	err = bt_le_scan_stop();
	TEST_ASSERT(err == 0, "bt_le_scan_stop failed (%d)", err);

	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &g_conn);
	TEST_ASSERT(err == 0, "bt_conn_le_create failed (%d)", err);
}

static uint8_t discover_func(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     struct bt_gatt_discover_params *params)
{
	if (attr == NULL) {
		SET_FLAG(flag_discovered);
		return BT_GATT_ITER_STOP;
	}

	discovered_handle = bt_gatt_attr_value_handle(attr);

	return BT_GATT_ITER_CONTINUE;
}

static uint16_t discover_chrc(const struct bt_uuid *uuid)
{
	static struct bt_gatt_discover_params params;
	int err;

	discovered_handle = 0U;
	UNSET_FLAG(flag_discovered);

	params.uuid = uuid;
	params.func = discover_func;
	params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	err = bt_gatt_discover(g_conn, &params);
	TEST_ASSERT(err == 0, "bt_gatt_discover failed (%d)", err);

	WAIT_FOR_FLAG(flag_discovered);
	TEST_ASSERT(discovered_handle != 0U, "Characteristic not found");

	return discovered_handle;
}

static void write_func(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	TEST_ASSERT(err == 0, "Write failed (err 0x%02x)", err);

	SET_FLAG(flag_written);
}

static void enable_robust_caching(void)
{
	static const uint8_t csf = BIT(0);
	static struct bt_gatt_write_params params;
	int err;

	params.handle = discover_chrc(BT_UUID_GATT_CLIENT_FEATURES);
	params.offset = 0U;
	params.data = &csf;
	params.length = sizeof(csf);
	params.func = write_func;

	err = bt_gatt_write(g_conn, &params);
	TEST_ASSERT(err == 0, "bt_gatt_write failed (%d)", err);

	WAIT_FOR_FLAG(flag_written);
}

static uint8_t sc_indicated(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			    const void *data, uint16_t length)
{
	if (data != NULL) {
		LOG_INF("Service Changed indication");
		SET_FLAG(flag_sc_indicated);
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t chrc_notified(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			     const void *data, uint16_t length)
{
	const uint8_t *value = data;

	if (data == NULL) {
		return BT_GATT_ITER_CONTINUE;
	}

	TEST_ASSERT(length == 1U, "Value of %u bytes", length);

	if (value[0] == NOTIFY_VALUE) {
		LOG_INF("Notification");
		SET_FLAG(flag_notified);
	} else {
		TEST_ASSERT(value[0] == INDICATE_VALUE, "Unexpected value 0x%02x", value[0]);
		LOG_INF("Indication");
		SET_FLAG(flag_indicated);
	}

	return BT_GATT_ITER_CONTINUE;
}

static void subscribed(struct bt_conn *conn, uint8_t err, struct bt_gatt_subscribe_params *params)
{
	TEST_ASSERT(err == 0, "Subscribe failed (err 0x%02x)", err);

	SET_FLAG(flag_subscribed);
}

static void subscribe(struct bt_gatt_subscribe_params *params,
		      struct bt_gatt_discover_params *disc_params, const struct bt_uuid *uuid,
		      uint16_t value, bt_gatt_notify_func_t func)
{
	int err;

	UNSET_FLAG(flag_subscribed);

	params->value_handle = discover_chrc(uuid);
	params->ccc_handle = 0U;
	params->end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	params->disc_params = disc_params;
	params->value = value;
	params->notify = func;
	params->subscribe = subscribed;

	err = bt_gatt_subscribe(g_conn, params);
	TEST_ASSERT(err == 0, "bt_gatt_subscribe failed (%d)", err);

	WAIT_FOR_FLAG(flag_subscribed);
}

static void client(void)
{
	static struct bt_gatt_discover_params sc_disc_params;
	static struct bt_gatt_subscribe_params sc_params;
	static struct bt_gatt_discover_params chrc_disc_params;
	static struct bt_gatt_subscribe_params chrc_params;
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (%d)", err);

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, device_found);
	TEST_ASSERT(err == 0, "bt_le_scan_start failed (%d)", err);

	WAIT_FOR_FLAG(flag_connected);

	enable_robust_caching();
	subscribe(&sc_params, &sc_disc_params, BT_UUID_GATT_SC, BT_GATT_CCC_INDICATE,
		  sc_indicated);
	subscribe(&chrc_params, &chrc_disc_params, TEST_CHRC_UUID,
		  BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE, chrc_notified);

	/* Notification and indication while change-aware */
	WAIT_FOR_FLAG_TIMEOUT(flag_indicated, K_SECONDS(2));
	TEST_ASSERT(IS_FLAG_SET(flag_indicated), "No indication while change-aware");
	WAIT_FOR_FLAG_TIMEOUT(flag_notified, K_SECONDS(2));
	TEST_ASSERT(IS_FLAG_SET(flag_notified), "No notification while change-aware");
	UNSET_FLAG(flag_notified);
	UNSET_FLAG(flag_indicated);

	/* The database changes: Service Changed gets through */
	WAIT_FOR_FLAG_TIMEOUT(flag_sc_indicated, K_SECONDS(5));
	TEST_ASSERT(IS_FLAG_SET(flag_sc_indicated), "No Service Changed indication");

	/* Notification and indication once change-aware again */
	WAIT_FOR_FLAG_TIMEOUT(flag_indicated, K_SECONDS(5));
	TEST_ASSERT(IS_FLAG_SET(flag_indicated), "No indication after Service Changed");
	WAIT_FOR_FLAG_TIMEOUT(flag_notified, K_SECONDS(5));
	TEST_ASSERT(IS_FLAG_SET(flag_notified), "No notification after Service Changed");

	TEST_PASS("Client done");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "server",
		.test_descr = "Change the database and notify a change-unaware client, which "
			      "must fail until the client confirms Service Changed.",
		.test_main_f = server,
	},
	{
		.test_id = "client",
		.test_descr = "Enable robust caching, subscribe to Service Changed and to a "
			      "characteristic, and expect the Service Changed indication.",
		.test_main_f = client,
	},
	BSTEST_END_MARKER,
};

static struct bst_test_list *test_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}

bst_test_install_t test_installers[] = {test_install, NULL};

int main(void)
{
	bst_main();
	return 0;
}
