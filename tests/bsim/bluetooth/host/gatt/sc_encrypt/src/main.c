/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include "bstests.h"
#include "babblekit/flags.h"
#include "babblekit/testcase.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(test_sc_encrypt, LOG_LEVEL_INF);

DEFINE_FLAG_STATIC(flag_connected);
DEFINE_FLAG_STATIC(flag_encrypted);
DEFINE_FLAG_STATIC(flag_bonded);
DEFINE_FLAG_STATIC(flag_discovered);
DEFINE_FLAG_STATIC(flag_written);
DEFINE_FLAG_STATIC(flag_subscribed);
DEFINE_FLAG_STATIC(flag_indicated);

static struct bt_conn *g_conn;
static bool encrypt_on_connect;
static atomic_t num_indications;
static uint16_t discovered_handle;

static void connected(struct bt_conn *conn, uint8_t err)
{
	TEST_ASSERT(err == 0, "Connection failed (err 0x%02x)", err);

	LOG_INF("Connected %p", (void *)conn);

	if (g_conn == NULL) {
		g_conn = bt_conn_ref(conn);
	}

	/* A bonded central often encrypts first thing on a reconnection, so
	 * that the Service Changed indication is confirmed after encryption.
	 */
	if (encrypt_on_connect) {
		int ret = bt_conn_set_security(conn, BT_SECURITY_L2);

		TEST_ASSERT(ret == 0, "bt_conn_set_security failed (%d)", ret);
	}

	SET_FLAG(flag_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("Disconnected %p (reason 0x%02x)", (void *)conn, reason);

	if (conn == g_conn) {
		bt_conn_unref(g_conn);
		g_conn = NULL;
		UNSET_FLAG(flag_connected);
	}
}

static void security_changed(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	TEST_ASSERT(err == BT_SECURITY_ERR_SUCCESS, "Security failed (err %d)", err);

	LOG_INF("Security level %d", level);

	SET_FLAG(flag_encrypted);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
};

static void pairing_complete(struct bt_conn *conn, bool bonded)
{
	TEST_ASSERT(bonded, "Not bonded");

	SET_FLAG(flag_bonded);
}

static void pairing_failed(struct bt_conn *conn, enum bt_security_err err)
{
	TEST_FAIL("Pairing failed (err %d)", err);
}

static struct bt_conn_auth_info_cb auth_info_cb = {
	.pairing_complete = pairing_complete,
	.pairing_failed = pairing_failed,
};

/* Server */

#define TEST_SVC_UUID                                                                              \
	BT_UUID_DECLARE_128(0xdb, 0x1f, 0xe2, 0x52, 0xf3, 0xc6, 0x43, 0x66, 0xb3, 0x92, 0x5d,      \
			    0xc6, 0xe7, 0xc9, 0x59, 0x9d)

static struct bt_gatt_attr test_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(TEST_SVC_UUID),
};

static struct bt_gatt_service test_svc = BT_GATT_SERVICE(test_attrs);

/* Handle of the added service */
#define TEST_SVC_HANDLE 0x0100

static void start_adv(void)
{
	int err;

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0, NULL, 0);
	TEST_ASSERT(err == 0, "bt_le_adv_start failed (%d)", err);
}

static void server_wait_peer(void)
{
	start_adv();
	WAIT_FOR_FLAG(flag_connected);
	UNSET_FLAG(flag_connected);
	WAIT_FOR_FLAG(flag_encrypted);
	UNSET_FLAG(flag_encrypted);

	/* The connected callback keeps the first connection only */
	if (g_conn != NULL) {
		bt_conn_unref(g_conn);
		g_conn = NULL;
	}
}

static void server(void)
{
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (%d)", err);

	/* Client that will disconnect and reconnect */
	server_wait_peer();
	LOG_INF("First client bonded");

	/* Client that stays connected, after the first one has disconnected */
	server_wait_peer();
	LOG_INF("Second client bonded");

	/* Let the second client subscribe, then change the database. The
	 * connected client gets an indication, the offline one becomes
	 * change-unaware with a range saved for it.
	 */
	k_sleep(K_SECONDS(2));

	test_attrs[0].handle = TEST_SVC_HANDLE;
	err = bt_gatt_service_register(&test_svc);
	TEST_ASSERT(err == 0, "bt_gatt_service_register failed (%d)", err);
	LOG_INF("Service added");

	k_sleep(K_SECONDS(2));

	/* The first client reconnects and encrypts */
	server_wait_peer();
	LOG_INF("First client encrypted again");

	TEST_PASS("Server done");
}

/* Clients */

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

static void connect(void)
{
	int err;

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, device_found);
	TEST_ASSERT(err == 0, "bt_le_scan_start failed (%d)", err);

	WAIT_FOR_FLAG(flag_connected);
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
		atomic_val_t num = atomic_inc(&num_indications) + 1;

		TEST_ASSERT(length == 4U, "Service Changed value of %u bytes", length);

		/* Both clients get only the range of the added service: the
		 * staying one when it is added, the reconnecting one as the range
		 * saved for it, also with privacy, as it is saved under its
		 * identity address.
		 */
		TEST_ASSERT(sys_get_le16(data) == TEST_SVC_HANDLE &&
			    sys_get_le16((const uint8_t *)data + 2) == TEST_SVC_HANDLE,
			    "Service Changed range 0x%04x-0x%04x, expected 0x%04x",
			    sys_get_le16(data), sys_get_le16((const uint8_t *)data + 2),
			    TEST_SVC_HANDLE);
		LOG_INF("Service Changed indication %ld", (long)num);
		SET_FLAG(flag_indicated);
	}

	return BT_GATT_ITER_CONTINUE;
}

static void sc_subscribed(struct bt_conn *conn, uint8_t err,
			  struct bt_gatt_subscribe_params *params)
{
	TEST_ASSERT(err == 0, "Subscribe failed (err 0x%02x)", err);

	SET_FLAG(flag_subscribed);
}

static void subscribe_sc(void)
{
	static struct bt_gatt_discover_params disc_params;
	static struct bt_gatt_subscribe_params params;
	int err;

	params.value_handle = discover_chrc(BT_UUID_GATT_SC);
	params.ccc_handle = 0U;
	params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	params.disc_params = &disc_params;
	params.value = BT_GATT_CCC_INDICATE;
	params.notify = sc_indicated;
	params.subscribe = sc_subscribed;

	err = bt_gatt_subscribe(g_conn, &params);
	TEST_ASSERT(err == 0, "bt_gatt_subscribe failed (%d)", err);

	WAIT_FOR_FLAG(flag_subscribed);
}

static void client_bond(void)
{
	int err;

	connect();
	enable_robust_caching();
	subscribe_sc();

	err = bt_conn_set_security(g_conn, BT_SECURITY_L2);
	TEST_ASSERT(err == 0, "bt_conn_set_security failed (%d)", err);

	WAIT_FOR_FLAG(flag_bonded);
	WAIT_FOR_FLAG(flag_encrypted);
	UNSET_FLAG(flag_encrypted);
}

static void wait_indicated(k_timeout_t timeout)
{
	WAIT_FOR_FLAG_TIMEOUT(flag_indicated, timeout);
	TEST_ASSERT(IS_FLAG_SET(flag_indicated), "No Service Changed indication");
}

static void client_init(void)
{
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (%d)", err);

	err = bt_conn_auth_info_cb_register(&auth_info_cb);
	TEST_ASSERT(err == 0, "bt_conn_auth_info_cb_register failed (%d)", err);
}

static void client_reconnect(void)
{
	int err;

	client_init();
	client_bond();
	LOG_INF("Bonded");

	err = bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	TEST_ASSERT(err == 0, "bt_conn_disconnect failed (%d)", err);
	WAIT_FOR_FLAG_UNSET(flag_connected);

	/* Stay away while the other client bonds and the database changes */
	k_sleep(K_SECONDS(10));

	encrypt_on_connect = true;
	connect();
	WAIT_FOR_FLAG(flag_encrypted);

	/* This client is change-unaware, so it must be told */
	wait_indicated(K_SECONDS(2));
	k_sleep(K_SECONDS(5));

	LOG_INF("Received %ld indications", (long)atomic_get(&num_indications));
	TEST_ASSERT(atomic_get(&num_indications) == 1,
		    "Change-unaware client got %ld Service Changed indications, expected 1",
		    (long)atomic_get(&num_indications));

	TEST_PASS("Change-unaware client got Service Changed");
}

static void client_stay(void)
{
	client_init();

	/* Let the other client connect and bond first */
	k_sleep(K_SECONDS(3));

	client_bond();
	LOG_INF("Bonded");

	/* Indication for the database change */
	wait_indicated(K_SECONDS(5));

	/* The other client reconnects and encrypts in this time */
	k_sleep(K_SECONDS(15));

	TEST_ASSERT(IS_FLAG_SET(flag_connected), "Change-aware client was disconnected");
	TEST_ASSERT(atomic_get(&num_indications) == 1,
		    "Change-aware client got %ld Service Changed indications, expected 1",
		    (long)atomic_get(&num_indications));

	TEST_PASS("Change-aware client got one Service Changed");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "server",
		.test_descr = "Bond two clients, then change the database while one of "
			      "them is disconnected.",
		.test_main_f = server,
	},
	{
		.test_id = "client_reconnect",
		.test_descr = "Bond, disconnect, then reconnect and encrypt while "
			      "change-unaware.",
		.test_main_f = client_reconnect,
	},
	{
		.test_id = "client_stay",
		.test_descr = "Bond and stay connected, expecting a single Service "
			      "Changed indication.",
		.test_main_f = client_stay,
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
