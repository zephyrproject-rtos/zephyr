/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* Disconnection Complete events that come before the Host has a connection
 * object with the handle: the connection is still being set up, or there is
 * none. The connection is taken down with the usual callbacks, and the next
 * connection with the handle stays up.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>

/* Nothing in these tests takes time, so this only limits how long a failing test
 * waits. It is shorter than the connection parameter update timeout, which would
 * also take a peripheral connection down.
 */
#define EVENT_TIMEOUT K_SECONDS(1)

#define CONN_HANDLE  0x0001U
/* The first of the handles of connections that the Host has no object for */
#define OTHER_HANDLE 0x0002U

#define REASON BT_HCI_ERR_REMOTE_USER_TERM_CONN

static const bt_addr_le_t peer = {
	.type = BT_ADDR_LE_RANDOM,
	.a.val = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0xc6U},
};

/* Advertising handle of the last LE Set Extended Advertising Parameters */
static uint8_t adv_handle;

/* What the controller reports before it answers LE Read PHY, or NULL */
static void (*read_phy_events)(void);
/* What the controller reports during the next connected callback, or NULL */
static void (*connected_events)(void);

/* The errors and reasons that the callbacks were called with, in order */
K_MSGQ_DEFINE(connected_errs, sizeof(uint8_t), CONFIG_BT_MAX_CONN, 1);
K_MSGQ_DEFINE(disconnected_reasons, sizeof(uint8_t), CONFIG_BT_MAX_CONN, 1);
static K_SEM_DEFINE(recycled_sem, 0, CONFIG_BT_MAX_CONN);

static bool cmd(uint16_t opcode, struct net_buf *buf)
{
	const struct bt_hci_cp_le_set_ext_adv_param *adv_param;
	const struct bt_hci_cp_disconnect *disconn;

	switch (opcode) {
	case BT_HCI_OP_LE_SET_EXT_ADV_PARAM:
		adv_param = (const void *)buf->data;
		adv_handle = adv_param->handle;
		return false;
	case BT_HCI_OP_LE_READ_PHY:
		if (read_phy_events != NULL) {
			read_phy_events();
		}

		return false;
	case BT_HCI_OP_DISCONNECT:
		disconn = (const void *)buf->data;
		fake_hci_cmd_status(opcode, BT_HCI_ERR_SUCCESS);
		fake_hci_disconn_complete(sys_le16_to_cpu(disconn->handle),
					  BT_HCI_ERR_LOCALHOST_TERM_CONN);
		return true;
	default:
		return false;
	}
}

static void adv_set_terminated(uint16_t handle)
{
	struct bt_hci_evt_le_adv_set_terminated *evt;
	struct net_buf *buf;

	buf = fake_hci_le_meta_evt(BT_HCI_EVT_LE_ADV_SET_TERMINATED, sizeof(*evt));
	evt = net_buf_add(buf, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	evt->adv_handle = adv_handle;
	evt->conn_handle = sys_cpu_to_le16(handle);
	evt->num_completed_ext_adv_evts = 0U;
	fake_hci_recv(buf);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	void (*events)(void) = connected_events;

	ARG_UNUSED(conn);

	connected_events = NULL;

	if (events != NULL) {
		events();
	}

	(void)k_msgq_put(&connected_errs, &err, K_NO_WAIT);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);

	(void)k_msgq_put(&disconnected_reasons, &reason, K_NO_WAIT);
}

static void recycled(void)
{
	k_sem_give(&recycled_sem);
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
};

static struct bt_conn *connect_central(uint16_t handle)
{
	struct bt_conn *conn = NULL;

	zassert_ok(
		bt_conn_le_create(&peer, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &conn),
		"Creating the connection failed");
	fake_hci_le_conn_complete(handle, BT_HCI_ROLE_CENTRAL, &peer);

	return conn;
}

static struct bt_le_ext_adv *start_adv(void)
{
	struct bt_le_ext_adv *adv;

	zassert_ok(bt_le_ext_adv_create(BT_LE_ADV_CONN_FAST_1, NULL, &adv),
		   "Creating the advertising set failed");
	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT),
		   "Starting the advertising set failed");

	return adv;
}

static void expect_connected(uint8_t err)
{
	uint8_t connected_err;

	zassert_ok(k_msgq_get(&connected_errs, &connected_err, EVENT_TIMEOUT),
		   "No connected callback");
	zassert_equal(connected_err, err, "Connected with 0x%02x", connected_err);
}

/* The connection goes down, and its object is freed once the application has let
 * go of it.
 */
static void expect_disconnected(struct bt_conn *conn, uint8_t reason)
{
	uint8_t disconnected_reason;

	zassert_ok(k_msgq_get(&disconnected_reasons, &disconnected_reason, EVENT_TIMEOUT),
		   "No disconnected callback");
	zassert_equal(disconnected_reason, reason, "Disconnected with 0x%02x", disconnected_reason);

	if (conn != NULL) {
		bt_conn_unref(conn);
	}

	zassert_ok(k_sem_take(&recycled_sem, EVENT_TIMEOUT), "The connection was not freed");
}

/* The next connection with the handle is up until the Host disconnects it */
static void expect_next_connection(uint16_t handle)
{
	struct bt_conn *conn;

	read_phy_events = NULL;
	conn = connect_central(handle);
	expect_connected(BT_HCI_ERR_SUCCESS);
	zassert_ok(bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN),
		   "Disconnecting failed");
	expect_disconnected(conn, BT_HCI_ERR_LOCALHOST_TERM_CONN);
}

/* The next connection of an advertising set is up until the peer disconnects it */
static void expect_next_adv_connection(uint16_t handle)
{
	(void)start_adv();
	/* The end of an earlier advertiser can have freed a connection object */
	k_sem_reset(&recycled_sem);
	fake_hci_le_conn_complete(handle, BT_HCI_ROLE_PERIPHERAL, &peer);
	adv_set_terminated(handle);
	expect_connected(BT_HCI_ERR_SUCCESS);
	fake_hci_disconn_complete(handle, REASON);
	expect_disconnected(NULL, REASON);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	read_phy_events = NULL;
	connected_events = NULL;

	zassert_ok(bt_enable(NULL), "Bluetooth init failed");

	k_msgq_purge(&connected_errs);
	k_msgq_purge(&disconnected_reasons);
	k_sem_reset(&recycled_sem);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Also what a failed test left */
	zassert_ok(bt_disable(), "Bluetooth disable failed");
}

static void *setup(void)
{
	static const struct fake_hci_cb cb = {
		.cmd = cmd,
	};

	/* Extended advertising makes the Host read the PHY of a new connection */
	sys_put_le64(BIT64(BT_LE_FEAT_BIT_EXT_ADV) | BIT64(BT_LE_FEAT_BIT_PHY_2M),
		     fake_hci.le_features);
	fake_hci_cb_set(&cb);

	return NULL;
}

ZTEST_SUITE(disconn_complete, NULL, setup, before, after, NULL);

static void disconnect_conn(void)
{
	fake_hci_disconn_complete(CONN_HANDLE, REASON);
}

/* The controller reports a disconnection while the Host reads the PHY of the new
 * connection, before the connected callbacks.
 */
static ZTEST(disconn_complete, test_during_read_phy)
{
	struct bt_conn *conn;

	read_phy_events = disconnect_conn;
	conn = connect_central(CONN_HANDLE);
	expect_connected(REASON);
	expect_disconnected(conn, REASON);

	expect_next_connection(CONN_HANDLE);
}

static void disconnect_others_and_conn(void)
{
	for (uint16_t i = 0U; i < CONFIG_BT_MAX_CONN; i++) {
		fake_hci_disconn_complete(OTHER_HANDLE + i, REASON);
	}

	fake_hci_disconn_complete(CONN_HANDLE, REASON);
}

/* The same, but the priority handler has no room left to keep the handle: the
 * connection goes down after the connected callback.
 */
static ZTEST(disconn_complete, test_during_read_phy_not_recorded)
{
	struct bt_conn *conn;

	read_phy_events = disconnect_others_and_conn;
	conn = connect_central(CONN_HANDLE);
	expect_connected(BT_HCI_ERR_SUCCESS);
	expect_disconnected(conn, REASON);

	expect_next_connection(CONN_HANDLE);
	expect_next_connection(OTHER_HANDLE);
}

/* The Host disconnects a connection that it did not expect */
static ZTEST(disconn_complete, test_no_conn)
{
	fake_hci_le_conn_complete(CONN_HANDLE, BT_HCI_ROLE_CENTRAL, &peer);

	expect_next_connection(CONN_HANDLE);
}

/* The controller gives the handle to a new connection, which goes down too, before
 * the Host has handled the disconnection of the old one.
 */
static void reuse_handle(void)
{
	fake_hci_disconn_complete(CONN_HANDLE, REASON);
	fake_hci_le_conn_complete(CONN_HANDLE, BT_HCI_ROLE_PERIPHERAL, &peer);
	adv_set_terminated(CONN_HANDLE);
	fake_hci_disconn_complete(CONN_HANDLE, BT_HCI_ERR_CONN_TIMEOUT);
}

static ZTEST(disconn_complete, test_handle_reused)
{
	struct bt_conn *conn;

	(void)start_adv();
	connected_events = reuse_handle;
	conn = connect_central(CONN_HANDLE);

	expect_connected(BT_HCI_ERR_SUCCESS);
	expect_disconnected(conn, REASON);
	expect_connected(BT_HCI_ERR_CONN_TIMEOUT);
	expect_disconnected(NULL, BT_HCI_ERR_CONN_TIMEOUT);
}

/* The connection complete events of peripherals wait for the advertising set
 * terminated events when Bluetooth is disabled.
 */
static ZTEST(disconn_complete, test_disable_before_adv_set_terminated)
{
	(void)start_adv();

	for (uint16_t i = 0U; i < CONFIG_BT_MAX_CONN; i++) {
		fake_hci_le_conn_complete(OTHER_HANDLE + i, BT_HCI_ROLE_PERIPHERAL, &peer);
	}

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");

	expect_next_adv_connection(CONN_HANDLE);
}

/* The advertising set is gone when its terminated event comes */
static ZTEST(disconn_complete, test_adv_set_deleted)
{
	struct bt_le_ext_adv *adv = start_adv();

	fake_hci_le_conn_complete(CONN_HANDLE, BT_HCI_ROLE_PERIPHERAL, &peer);
	zassert_ok(bt_le_ext_adv_stop(adv), "Stopping the advertising set failed");
	zassert_ok(bt_le_ext_adv_delete(adv), "Deleting the advertising set failed");
	adv_set_terminated(CONN_HANDLE);
	fake_hci_disconn_complete(CONN_HANDLE, REASON);

	expect_next_adv_connection(CONN_HANDLE);
}

/* A controller should not report a disconnection between the connection complete
 * and advertising set terminated events. The connection still comes up as
 * disconnected and goes down with the usual callbacks.
 */
static ZTEST(disconn_complete, test_ahead_of_adv_set_terminated)
{
	(void)start_adv();
	fake_hci_le_conn_complete(CONN_HANDLE, BT_HCI_ROLE_PERIPHERAL, &peer);
	fake_hci_disconn_complete(CONN_HANDLE, REASON);
	adv_set_terminated(CONN_HANDLE);

	expect_connected(REASON);
	expect_disconnected(NULL, REASON);
	expect_next_adv_connection(CONN_HANDLE);
}
