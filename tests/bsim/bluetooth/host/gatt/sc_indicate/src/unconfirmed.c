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

/* The server drops the link this long after a database change or a
 * reconnection. The Service Changed indication is queued 10 ms after a change,
 * or at once on reconnection, so it goes out no later than the request to
 * disconnect, and the confirmation cannot come back. The client checks that
 * the indication did arrive.
 */
#define DROP_DELAY K_MSEC(11)

static bool read_on_connect;

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err == 0 && read_on_connect) {
		/* Queued before any indication on this link can be confirmed */
		sc_read_name(conn);
	}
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

	/* The client has passed: end the simulation */
	TEST_PASS_AND_EXIT("Server done");
}

static void client_setup(void)
{
	static struct bt_conn_cb conn_cb = {
		.connected = connected,
	};
	int err;

	sc_setup();

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "bt_conn_cb_register failed (%d)", err);

	sc_connect();
	sc_enable_robust_caching();
	(void)sc_subscribe();
	sc_bond();
}

void client_unconfirmed_indicate(void)
{
	client_setup();
	sc_wait_disconnected();
	sc_wait_count(1);

	/* The range was kept, and is indicated when the client connects */
	read_on_connect = true;
	sc_connect();
	sc_expect_read(BT_ATT_ERR_DB_OUT_OF_SYNC);
	read_on_connect = false;
	sc_wait_count(2);

	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);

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
	sc_expect_read(BT_ATT_ERR_DB_OUT_OF_SYNC);
	read_on_connect = false;
	sc_wait_count(2);

	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);

	TEST_PASS("Client done");
	disconnect();
}
