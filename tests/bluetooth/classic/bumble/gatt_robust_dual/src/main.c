/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* A dual-mode client with Robust Caching is connected over LE and BR/EDR, and
 * the GATT state of the server is shared by both. The client must not become
 * change-aware by confirming a Service Changed indication on LE while it also
 * has an ATT bearer over BR/EDR, as it then uses more than one ATT bearer
 * (Core v6.2 Vol 3 Part G 2.5.2.1).
 */

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/classic/classic.h>
#include <zephyr/logging/log.h>
#include <zephyr/ztest.h>

#include "host/hci_core.h"
#include "nsi_main.h"
#include "soc.h"
#include "cmdline.h"

LOG_MODULE_REGISTER(test_gatt_robust_dual, LOG_LEVEL_DBG);

#define TIMEOUT K_SECONDS(30)

/* Commands written by the client to the control characteristic */
#define CMD_REGISTER_A 'A'
#define CMD_REGISTER_B 'B'
#define CMD_REGISTER_C 'C'
#define CMD_REGISTER_D 'D'
/* Sent by reading the trigger characteristic, which a change-unaware client
 * can do with a Read By Type over all handles
 */
#define CMD_REGISTER_E 'E'

static bt_addr_t peer_addr;

static K_SEM_DEFINE(le_connected_sem, 0, 1);
static K_SEM_DEFINE(br_connected_sem, 0, 1);
static K_SEM_DEFINE(le_disconnected_sem, 0, 1);
static K_SEM_DEFINE(br_disconnected_sem, 0, 1);
static K_SEM_DEFINE(att_br_sem, 0, 1);
static K_SEM_DEFINE(cmd_sem, 0, 1);
static K_SEM_DEFINE(done_sem, 0, 1);
static K_SEM_DEFINE(indicated_sem, 0, 1);

static struct bt_conn *le_conn;
static struct bt_conn *br_conn;
static int att_br_err;
static uint8_t cmd;
static uint8_t done_err;
static uint16_t done_handle;
static struct bt_conn *indicated_conn;
static uint16_t name_handle;
static uint16_t done_length;

static void connected(struct bt_conn *conn, uint8_t err)
{
	LOG_DBG("conn %p err 0x%02x", (void *)conn, err);

	if (err != 0) {
		return;
	}

	if (bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		br_conn = bt_conn_ref(conn);
		k_sem_give(&br_connected_sem);
	} else {
		le_conn = bt_conn_ref(conn);
		k_sem_give(&le_connected_sem);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_DBG("conn %p reason 0x%02x", (void *)conn, reason);

	if (conn == br_conn) {
		bt_conn_drop(&br_conn);
		k_sem_give(&br_disconnected_sem);
	} else if (conn == le_conn) {
		bt_conn_drop(&le_conn);
		k_sem_give(&le_disconnected_sem);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

static void att_br_connected(struct bt_conn *conn, int err)
{
	LOG_DBG("ATT over BR/EDR: conn %p err %d", (void *)conn, err);
	att_br_err = err;
	k_sem_give(&att_br_sem);
}

static void *bt_setup(void)
{
	static struct bt_att_br_cb att_br_cb = {
		.connected = att_br_connected,
	};
	int err;

	err = bt_enable(NULL);
	zassert_equal(err, 0, "Bluetooth init failed (err %d)", err);

	err = bt_att_br_cb_register(&att_br_cb);
	zassert_equal(err, 0, "bt_att_br_cb_register failed (err %d)", err);

	return NULL;
}

/* Server */

static struct bt_uuid_128 control_uuid =
	BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x2e3f0d3a, 0x5c64, 0x4c1e, 0x9d0b, 0x6a8f2b4c1d01));
static struct bt_uuid_128 trigger_uuid =
	BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x2e3f0d3a, 0x5c64, 0x4c1e, 0x9d0b, 0x6a8f2b4c1d02));
static struct bt_uuid_128 control_svc_uuid =
	BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x2e3f0d3a, 0x5c64, 0x4c1e, 0x9d0b, 0x6a8f2b4c1d00));

static ssize_t write_control(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	if (len != 1U || offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	/* Registered from the test thread */
	cmd = *(const uint8_t *)buf;
	k_sem_give(&cmd_sem);

	return len;
}

static ssize_t read_trigger(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			    uint16_t len, uint16_t offset)
{
	static const uint8_t value = CMD_REGISTER_E;

	cmd = value;
	k_sem_give(&cmd_sem);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &value, sizeof(value));
}

BT_GATT_SERVICE_DEFINE(control_svc,
	BT_GATT_PRIMARY_SERVICE(&control_svc_uuid),
	BT_GATT_CHARACTERISTIC(&control_uuid.uuid, BT_GATT_CHRC_WRITE, BT_GATT_PERM_WRITE, NULL,
			       write_control, NULL),
	BT_GATT_CHARACTERISTIC(&trigger_uuid.uuid, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       read_trigger, NULL, NULL),
);

static struct bt_gatt_attr attrs_a[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff0)),
};

static struct bt_gatt_attr attrs_b[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff1)),
};

static struct bt_gatt_attr attrs_c[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff2)),
};

static struct bt_gatt_attr attrs_d[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff3)),
};

static struct bt_gatt_attr attrs_e[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff4)),
};

static struct bt_gatt_service svc_a = BT_GATT_SERVICE(attrs_a);
static struct bt_gatt_service svc_b = BT_GATT_SERVICE(attrs_b);
static struct bt_gatt_service svc_c = BT_GATT_SERVICE(attrs_c);
static struct bt_gatt_service svc_d = BT_GATT_SERVICE(attrs_d);
static struct bt_gatt_service svc_e = BT_GATT_SERVICE(attrs_e);

static void register_on_command(uint8_t expected, struct bt_gatt_service *svc)
{
	int err;

	err = k_sem_take(&cmd_sem, TIMEOUT);
	zassert_equal(err, 0, "No command (err %d)", err);
	zassert_equal(cmd, expected, "Command %c, expected %c", cmd, expected);

	err = bt_gatt_service_register(svc);
	zassert_equal(err, 0, "bt_gatt_service_register failed (err %d)", err);
}

ZTEST(gatt_server, test_01_dual)
{
	int err;

	err = bt_br_set_connectable(true, NULL);
	zassert_equal(err, 0, "Failed to set connectable (err %d)", err);

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0, NULL, 0);
	zassert_equal(err, 0, "Advertising failed to start (err %d)", err);

	err = k_sem_take(&le_connected_sem, TIMEOUT);
	zassert_equal(err, 0, "No LE connection (err %d)", err);

	register_on_command(CMD_REGISTER_A, &svc_a);
	register_on_command(CMD_REGISTER_B, &svc_b);
	register_on_command(CMD_REGISTER_C, &svc_c);
	register_on_command(CMD_REGISTER_D, &svc_d);
	register_on_command(CMD_REGISTER_E, &svc_e);

	err = k_sem_take(&br_disconnected_sem, K_SECONDS(60));
	zassert_equal(err, 0, "The client did not disconnect BR/EDR (err %d)", err);
	err = k_sem_take(&le_disconnected_sem, K_SECONDS(60));
	zassert_equal(err, 0, "The client did not disconnect LE (err %d)", err);
}

ZTEST_SUITE(gatt_server, NULL, bt_setup, NULL, NULL, NULL);

/* Client */

static uint8_t discovered(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			  struct bt_gatt_discover_params *params)
{
	if (attr != NULL) {
		done_handle = bt_gatt_attr_value_handle(attr);
	}

	k_sem_give(&done_sem);

	return BT_GATT_ITER_STOP;
}

/* The value handle of the characteristic with uuid */
static uint16_t discover(const struct bt_uuid *uuid)
{
	static struct bt_gatt_discover_params disc_params;
	int err;

	done_handle = 0U;
	disc_params.uuid = uuid;
	disc_params.func = discovered;
	disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	err = bt_gatt_discover(le_conn, &disc_params);
	zassert_equal(err, 0, "bt_gatt_discover failed (err %d)", err);
	zassert_equal(k_sem_take(&done_sem, TIMEOUT), 0, "Discovery timeout");
	zassert_not_equal(done_handle, 0U, "Characteristic not found");

	return done_handle;
}

static void written(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	done_err = err;
	k_sem_give(&done_sem);
}

static void write(uint16_t handle, uint8_t value)
{
	static struct bt_gatt_write_params params;
	static uint8_t data;
	int err;

	data = value;
	params.handle = handle;
	params.offset = 0U;
	params.data = &data;
	params.length = sizeof(data);
	params.func = written;

	err = bt_gatt_write(le_conn, &params);
	zassert_equal(err, 0, "bt_gatt_write failed (err %d)", err);
	zassert_equal(k_sem_take(&done_sem, TIMEOUT), 0, "Write timeout");
	zassert_equal(done_err, 0, "Write failed (err 0x%02x)", done_err);
}

static uint8_t read_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
		       const void *data, uint16_t length)
{
	done_err = err;
	done_length = (data != NULL) ? length : 0U;
	k_sem_give(&done_sem);

	return BT_GATT_ITER_STOP;
}

/* An ordinary request: Read of the Device Name. Not a Read By Type over all
 * handles, which a change-unaware client may send.
 */
static void expect_read(struct bt_conn *conn, uint8_t expected)
{
	static struct bt_gatt_read_params params;
	int err;

	params.func = read_cb;
	params.handle_count = 1U;
	params.single.handle = name_handle;
	params.single.offset = 0U;

	err = bt_gatt_read(conn, &params);
	zassert_equal(err, 0, "bt_gatt_read failed (err %d)", err);
	zassert_equal(k_sem_take(&done_sem, TIMEOUT), 0, "Read timeout");
	zassert_equal(done_err, expected, "Read on %s: err 0x%02x, expected 0x%02x",
		      bt_conn_is_type(conn, BT_CONN_TYPE_BR) ? "BR/EDR" : "LE", done_err,
		      expected);
}

/* Submitted to the Bluetooth workqueue, which handles the indication: it runs
 * after the confirmation is queued, so a request sent after it follows the
 * confirmation on the bearer
 */
static void indicated_work_handler(struct k_work *work)
{
	k_sem_give(&indicated_sem);
}

static K_WORK_DEFINE(indicated_work, indicated_work_handler);

/* Read By Type over all handles, which a change-unaware client may send. Returns
 * the length of the first value.
 */
static uint16_t expect_read_type(struct bt_conn *conn, const struct bt_uuid *uuid)
{
	static struct bt_gatt_read_params params;
	int err;

	params.func = read_cb;
	params.handle_count = 0U;
	params.by_uuid.uuid = uuid;
	params.by_uuid.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	params.by_uuid.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;

	err = bt_gatt_read(conn, &params);
	zassert_equal(err, 0, "bt_gatt_read failed (err %d)", err);
	zassert_equal(k_sem_take(&done_sem, TIMEOUT), 0, "Read By Type timeout");
	zassert_equal(done_err, 0, "Read By Type failed (err 0x%02x)", done_err);

	return done_length;
}

/* The client is change-unaware with two ATT bearers. The first ordinary
 * request on each gets Database Out Of Sync, and a request sent after it on
 * the same bearer does not make the client change-aware, as the client uses
 * more than one bearer. Reading the Database Hash and then sending a request
 * does.
 */
static void recover(struct bt_conn *first, struct bt_conn *second)
{
	expect_read(first, BT_ATT_ERR_DB_OUT_OF_SYNC);
	(void)expect_read_type(first, BT_UUID_GAP_DEVICE_NAME);
	expect_read(second, BT_ATT_ERR_DB_OUT_OF_SYNC);

	zassert_equal(expect_read_type(first, BT_UUID_GATT_DB_HASH), 16U, "No Database Hash");
	expect_read(second, BT_ATT_ERR_SUCCESS);
	expect_read(first, BT_ATT_ERR_SUCCESS);
}

static uint8_t sc_indicated(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			    const void *data, uint16_t length)
{
	int err;

	if (data != NULL) {
		LOG_DBG("Service Changed on conn %p", (void *)conn);
		indicated_conn = conn;
		err = bt_work_submit(&indicated_work);
		__ASSERT(err >= 0, "bt_work_submit failed (err %d)", err);
	}

	return BT_GATT_ITER_CONTINUE;
}

static void subscribed(struct bt_conn *conn, uint8_t err, struct bt_gatt_subscribe_params *params)
{
	done_err = err;
	k_sem_give(&done_sem);
}

static void wait_indicated(void)
{
	int err;

	err = k_sem_take(&indicated_sem, TIMEOUT);
	zassert_equal(err, 0, "No Service Changed indication (err %d)", err);
	zassert_equal(indicated_conn, le_conn, "Service Changed not indicated on LE");
}

/* Change the server database, and wait for the Service Changed indication on
 * LE to be confirmed
 */
static void change(uint16_t control, uint8_t command)
{
	k_sem_reset(&indicated_sem);
	write(control, command);
	wait_indicated();
}

ZTEST(gatt_client, test_01_dual)
{
	static struct bt_gatt_subscribe_params sub_params;
	bt_addr_le_t le_addr = {.type = BT_ADDR_LE_PUBLIC};
	struct bt_conn *conn;
	uint16_t control;
	uint16_t sc;
	int err;

	bt_addr_copy(&le_addr.a, &peer_addr);

	/* The same public address on both transports */
	err = bt_conn_le_create(&le_addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT,
				&conn);
	zassert_equal(err, 0, "bt_conn_le_create failed (err %d)", err);
	bt_conn_unref(conn);
	zassert_equal(k_sem_take(&le_connected_sem, TIMEOUT), 0, "No LE connection");

	conn = bt_conn_create_br(&peer_addr, BT_BR_CONN_PARAM_DEFAULT);
	zassert_not_null(conn, "BR/EDR connection creating failed");
	bt_conn_unref(conn);
	zassert_equal(k_sem_take(&br_connected_sem, TIMEOUT), 0, "No BR/EDR connection");
	zassert_not_equal(le_conn, br_conn, "One connection for both transports");

	/* Robust Caching, and Service Changed indications on LE */
	write(discover(BT_UUID_GATT_CLIENT_FEATURES), BIT(0));
	sc = discover(BT_UUID_GATT_SC);
	control = discover(&control_uuid.uuid);
	name_handle = discover(BT_UUID_GAP_DEVICE_NAME);

	sub_params.value_handle = sc;
	sub_params.ccc_handle = sc + 1U;
	sub_params.value = BT_GATT_CCC_INDICATE;
	sub_params.notify = sc_indicated;
	sub_params.subscribe = subscribed;
	err = bt_gatt_subscribe(le_conn, &sub_params);
	zassert_equal(err, 0, "bt_gatt_subscribe failed (err %d)", err);
	zassert_equal(k_sem_take(&done_sem, TIMEOUT), 0, "Subscribe timeout");
	zassert_equal(done_err, 0, "Subscribe failed (err 0x%02x)", done_err);

	/* Without an ATT bearer over BR/EDR, the confirmation on LE makes the
	 * client change-aware
	 */
	change(control, CMD_REGISTER_A);
	expect_read(le_conn, BT_ATT_ERR_SUCCESS);

	err = bt_att_br_connect(br_conn);
	zassert_equal(err, 0, "bt_att_br_connect failed (err %d)", err);
	zassert_equal(k_sem_take(&att_br_sem, TIMEOUT), 0, "ATT over BR/EDR timeout");
	zassert_equal(att_br_err, 0, "ATT over BR/EDR failed (err %d)", att_br_err);
	expect_read(br_conn, BT_ATT_ERR_SUCCESS);

	/* With the idle ATT bearer over BR/EDR, it does not */
	change(control, CMD_REGISTER_B);
	recover(le_conn, br_conn);

	change(control, CMD_REGISTER_C);
	recover(br_conn, le_conn);

	/* After the recovery, a change lets each bearer send Database Out Of
	 * Sync again, also the one whose error came before the recovery
	 */
	change(control, CMD_REGISTER_D);
	expect_read(br_conn, BT_ATT_ERR_DB_OUT_OF_SYNC);
	expect_read(le_conn, BT_ATT_ERR_DB_OUT_OF_SYNC);

	/* Before any recovery, with the error sent on both bearers, a change
	 * lets each send it again
	 */
	k_sem_reset(&indicated_sem);
	(void)expect_read_type(le_conn, &trigger_uuid.uuid);
	wait_indicated();
	expect_read(br_conn, BT_ATT_ERR_DB_OUT_OF_SYNC);
	expect_read(le_conn, BT_ATT_ERR_DB_OUT_OF_SYNC);

	zassert_equal(expect_read_type(le_conn, BT_UUID_GATT_DB_HASH), 16U, "No Database Hash");
	expect_read(br_conn, BT_ATT_ERR_SUCCESS);
	expect_read(le_conn, BT_ATT_ERR_SUCCESS);

	err = bt_conn_disconnect(br_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	zassert_equal(err, 0, "Failed to disconnect BR/EDR (err %d)", err);
	err = bt_conn_disconnect(le_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	zassert_equal(err, 0, "Failed to disconnect LE (err %d)", err);
	zassert_equal(k_sem_take(&br_disconnected_sem, TIMEOUT), 0, "BR/EDR disconnection timeout");
	zassert_equal(k_sem_take(&le_disconnected_sem, TIMEOUT), 0, "LE disconnection timeout");
}

ZTEST_SUITE(gatt_client, NULL, bt_setup, NULL, NULL, NULL);

static void cmd_peer_bd_address_found(char *argv, int offset)
{
	char *addr_str = &argv[offset];
	int err;

	err = bt_addr_from_str(addr_str, &peer_addr);
	if (err != 0) {
		LOG_ERR("Failed to parse peer Bluetooth address: %s (err %d)", addr_str, err);
		nsi_exit(err);
	}
}

static void test_args(void)
{
	static struct args_struct_t args[] = {
		{
			.is_mandatory = true,
			.option = "peer_bd_address",
			.name = "XX:XX:XX:XX:XX:XX",
			.type = 's',
			.call_when_found = cmd_peer_bd_address_found,
			.descript = "Bluetooth address of the peer device",
		},
		ARG_TABLE_ENDMARKER
	};

	native_add_command_line_opts(args);
}

NATIVE_TASK(test_args, PRE_BOOT_1, 20);
