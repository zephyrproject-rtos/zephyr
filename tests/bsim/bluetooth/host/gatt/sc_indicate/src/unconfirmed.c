/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* A client that uses robust caching must stay change-unaware until it confirms
 * the Service Changed indication, also when the link drops before that.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#include "babblekit/flags.h"
#include "babblekit/testcase.h"

#include "bs_bt_utils.h"
#include "sc_common.h"

DEFINE_FLAG_STATIC(flag_encrypted);
DEFINE_FLAG_STATIC(flag_read);
DEFINE_FLAG_STATIC(flag_written);

/* The server drops the link this long after a database change or a
 * reconnection. The Service Changed indication is queued 10 ms after a change,
 * or at once on reconnection, so it goes out no later than the request to
 * disconnect, and the confirmation cannot come back. The client checks that
 * the indication did arrive.
 */
#define DROP_DELAY K_MSEC(11)

static bool read_on_connect;
static uint16_t name_handle;
static uint8_t read_err;

static uint8_t read_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
		       const void *data, uint16_t length)
{
	read_err = err;
	SET_FLAG(flag_read);

	return BT_GATT_ITER_STOP;
}

static void read_name(struct bt_conn *conn)
{
	static struct bt_gatt_read_params params;
	int err;

	params.func = read_cb;
	params.handle_count = 1;
	params.single.handle = name_handle;
	params.single.offset = 0;

	UNSET_FLAG(flag_read);
	err = bt_gatt_read(conn, &params);
	TEST_ASSERT(err == 0, "bt_gatt_read failed (%d)", err);
}

static void expect_read(uint8_t expected)
{
	WAIT_FOR_FLAG(flag_read);
	TEST_ASSERT(read_err == expected, "Read returned 0x%02x, expected 0x%02x", read_err,
		    expected);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err == 0 && read_on_connect) {
		/* Queued before any indication on this link can be confirmed */
		read_name(conn);
	}
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err err)
{
	TEST_ASSERT(err == BT_SECURITY_ERR_SUCCESS, "Security failed (err %d)", err);

	SET_FLAG(flag_encrypted);
}

/* Register a service, and drop the link right after the Service Changed
 * indication for it is sent.
 */
void server_unconfirmed_indicate(void)
{
	sc_setup();
	sc_advertise();
	sc_wait_subscribed();
	WAIT_FOR_FLAG(flag_bonded);
	k_sleep(K_SECONDS(1));

	sc_register_service();
	k_sleep(DROP_DELAY);
	sc_disconnect();

	sc_advertise();
	sc_wait_disconnected();

	/* The client reconnects to check that it stays change-aware */
	sc_advertise();
	sc_wait_disconnected();

	/* The client has passed: end the simulation */
	TEST_PASS_AND_EXIT("Server done");
}

/* Register a service while the client is away, and drop the link right after
 * the restored Service Changed indication is sent.
 */
void server_unconfirmed_restore(void)
{
	sc_setup();
	sc_advertise();
	sc_wait_subscribed();
	WAIT_FOR_FLAG(flag_bonded);
	sc_wait_disconnected();

	sc_register_service();
	k_sleep(K_SECONDS(1));

	/* The saved range is indicated when the client connects */
	sc_advertise();
	k_sleep(DROP_DELAY);
	sc_disconnect();

	sc_advertise();
	sc_wait_disconnected();

	/* The client reconnects to check that it stays change-aware */
	sc_advertise();
	sc_wait_disconnected();

	/* The client has passed: end the simulation */
	TEST_PASS_AND_EXIT("Server done");
}

static void written(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	TEST_ASSERT(err == 0, "Write failed (err 0x%02x)", err);

	SET_FLAG(flag_written);
}

static void enable_robust_caching(void)
{
	static const uint8_t value = BIT(0);
	static struct bt_gatt_write_params params;
	int err;

	params.handle = sc_discover(BT_UUID_GATT_CLIENT_FEATURES);
	params.offset = 0;
	params.data = &value;
	params.length = sizeof(value);
	params.func = written;

	UNSET_FLAG(flag_written);
	err = bt_gatt_write(get_g_conn(), &params);
	TEST_ASSERT(err == 0, "bt_gatt_write failed (%d)", err);
	WAIT_FOR_FLAG(flag_written);
}

static void client_setup(void)
{
	static struct bt_conn_cb conn_cb = {
		.connected = connected,
		.security_changed = security_changed,
	};
	int err;

	sc_setup();

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "bt_conn_cb_register failed (%d)", err);

	sc_connect();
	enable_robust_caching();
	sc_subscribe();
	name_handle = sc_discover(BT_UUID_GAP_DEVICE_NAME);
	sc_bond();
}

void client_unconfirmed_indicate(void)
{
	client_setup();
	sc_wait_disconnected();
	sc_wait_count(1);

	/* Nothing is indicated before encryption, as no range was saved */
	sc_connect();
	read_name(get_g_conn());
	expect_read(BT_ATT_ERR_DB_OUT_OF_SYNC);

	UNSET_FLAG(flag_encrypted);
	set_security(BT_SECURITY_L2);
	WAIT_FOR_FLAG(flag_encrypted);
	sc_wait_count(2);

	/* On a new link, only the confirmation can have made the client
	 * change-aware, not the Database Out Of Sync error sent on this one
	 */
	sc_disconnect();
	sc_connect();
	read_name(get_g_conn());
	expect_read(BT_ATT_ERR_SUCCESS);

	TEST_PASS("Client done");
	disconnect();
}

void client_unconfirmed_restore(void)
{
	client_setup();
	sc_disconnect();

	/* The server drops this link before the restored indication is confirmed */
	sc_connect();
	sc_wait_disconnected();
	sc_wait_count(1);

	read_on_connect = true;
	sc_connect();
	expect_read(BT_ATT_ERR_DB_OUT_OF_SYNC);
	read_on_connect = false;
	sc_wait_count(2);

	/* On a new link, only the confirmation can have made the client
	 * change-aware, not the Database Out Of Sync error sent on this one
	 */
	sc_disconnect();
	sc_connect();
	read_name(get_g_conn());
	expect_read(BT_ATT_ERR_SUCCESS);

	TEST_PASS("Client done");
	disconnect();
}
