/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"

#include "common.h"

/* A write is longer than the 27 octets of a data PDU without the data length
 * extension, so that the Link Layer has to fragment it before the data length
 * update and can send it in one PDU after it.
 */
#define DATA_LEN   200U
#define DATA_COUNT 8U

/* Connection parameters that the central changes to */
#define CONN_INTERVAL 24U
#define CONN_LATENCY  2U
#define CONN_TIMEOUT  400U

DEFINE_FLAG_STATIC(flag_connected);
DEFINE_FLAG_STATIC(flag_disconnected);
DEFINE_FLAG_STATIC(flag_mtu_updated);
DEFINE_FLAG_STATIC(flag_discovered);
DEFINE_FLAG_STATIC(flag_encrypted);
DEFINE_FLAG_STATIC(flag_param_updated);
DEFINE_FLAG_STATIC(flag_phy_2m);
DEFINE_FLAG_STATIC(flag_phy_coded);
DEFINE_FLAG_STATIC(flag_data_len_tx);
DEFINE_FLAG_STATIC(flag_data_len_rx);

static const struct bt_uuid_128 svc_uuid =
	BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x6c0f9a10, 0x8f1d, 0x4b6e, 0x9a37, 0x5d2b7c4e0001));
static const struct bt_uuid_128 chrc_uuid =
	BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x6c0f9a10, 0x8f1d, 0x4b6e, 0x9a37, 0x5d2b7c4e0002));

static struct bt_conn *test_conn;
static uint8_t disconnect_reason;
static uint16_t peer_handle;
static atomic_t rx_count;
static atomic_t tx_count;

/* Octet i of write n of a connection, in either direction */
static uint8_t data_octet(uint8_t n, uint16_t i)
{
	return (uint8_t)(n + i);
}

static ssize_t data_write(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			  uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t n = (uint8_t)atomic_get(&rx_count);
	const uint8_t *data = buf;

	ARGS_UNUSED(conn, attr, flags);

	TEST_ASSERT((len == DATA_LEN) && (offset == 0U), "Write %u of %u octets at offset %u", n,
		    len, offset);

	for (uint16_t i = 0U; i < len; i++) {
		TEST_ASSERT(data[i] == data_octet(n, i), "Write %u differs at octet %u", n, i);
	}

	(void)atomic_inc(&rx_count);

	return len;
}

BT_GATT_SERVICE_DEFINE(test_svc, BT_GATT_PRIMARY_SERVICE(&svc_uuid),
		       BT_GATT_CHARACTERISTIC(&chrc_uuid.uuid, BT_GATT_CHRC_WRITE_WITHOUT_RESP,
					      BT_GATT_PERM_WRITE, NULL, data_write, NULL));

static void connected(struct bt_conn *conn, uint8_t err)
{
	TEST_ASSERT(err == 0U, "Connection failed (err 0x%02x)", err);

	test_conn = bt_conn_ref(conn);
	SET_FLAG(flag_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);

	disconnect_reason = reason;
	SET_FLAG(flag_disconnected);
}

static void security_changed(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	ARG_UNUSED(conn);

	TEST_ASSERT(err == BT_SECURITY_ERR_SUCCESS, "Encryption failed (err %d)", err);

	if (level >= BT_SECURITY_L2) {
		SET_FLAG(flag_encrypted);
	}
}

static void le_param_updated(struct bt_conn *conn, uint16_t interval, uint16_t latency,
			     uint16_t timeout)
{
	ARG_UNUSED(conn);

	if ((interval == CONN_INTERVAL) && (latency == CONN_LATENCY) && (timeout == CONN_TIMEOUT)) {
		SET_FLAG(flag_param_updated);
	}
}

static void le_phy_updated(struct bt_conn *conn, struct bt_conn_le_phy_info *param)
{
	ARG_UNUSED(conn);

	if ((param->tx_phy == BT_GAP_LE_PHY_2M) && (param->rx_phy == BT_GAP_LE_PHY_2M)) {
		SET_FLAG(flag_phy_2m);
	}

	if ((param->tx_phy == BT_GAP_LE_PHY_CODED) && (param->rx_phy == BT_GAP_LE_PHY_CODED)) {
		SET_FLAG(flag_phy_coded);
	}
}

static void le_data_len_updated(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
	ARG_UNUSED(conn);

	if (info->tx_max_len == BT_GAP_DATA_LEN_MAX) {
		SET_FLAG(flag_data_len_tx);
	}

	if (info->rx_max_len == BT_GAP_DATA_LEN_MAX) {
		SET_FLAG(flag_data_len_rx);
	}
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
	.le_param_updated = le_param_updated,
	.le_phy_updated = le_phy_updated,
	.le_data_len_updated = le_data_len_updated,
};

static void att_mtu_updated(struct bt_conn *conn, uint16_t tx, uint16_t rx)
{
	ARG_UNUSED(conn);

	/* A write without response has an ATT header of three octets */
	if (MIN(tx, rx) >= (DATA_LEN + 3U)) {
		SET_FLAG(flag_mtu_updated);
	}
}

static uint8_t discover_func(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     struct bt_gatt_discover_params *params)
{
	ARGS_UNUSED(conn, params);

	TEST_ASSERT(attr != NULL, "The characteristic of the peer was not found");

	peer_handle = bt_gatt_attr_value_handle(attr);
	SET_FLAG(flag_discovered);

	return BT_GATT_ITER_STOP;
}

static void peer_handle_discover(void)
{
	static struct bt_gatt_discover_params params;
	int err;

	params.uuid = &chrc_uuid.uuid;
	params.func = discover_func;
	params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	err = bt_gatt_discover(test_conn, &params);
	TEST_ASSERT(err == 0, "Discovery failed to start (err %d)", err);

	WAIT_FOR_FLAG(flag_discovered);
}

static void data_sent(struct bt_conn *conn, void *user_data)
{
	ARGS_UNUSED(conn, user_data);

	(void)atomic_inc(&tx_count);
}

/* Sends DATA_COUNT writes, and waits until the Controller has taken them and
 * as many have arrived from the peer.
 */
static void data_exchange(void)
{
	const atomic_val_t count = atomic_get(&tx_count) + DATA_COUNT;
	uint8_t data[DATA_LEN];

	for (uint8_t n = (uint8_t)atomic_get(&tx_count); n < count; n++) {
		int err;

		for (uint16_t i = 0U; i < sizeof(data); i++) {
			data[i] = data_octet(n, i);
		}

		err = bt_gatt_write_without_response_cb(test_conn, peer_handle, data, sizeof(data),
							false, data_sent, NULL);
		TEST_ASSERT(err == 0, "Write %u failed (err %d)", n, err);
	}

	WAIT_FOR_VAL(tx_count, count);
	WAIT_FOR_VAL(rx_count, count);
}

void test_conn_init(void)
{
	static struct bt_gatt_cb gatt_cb = {
		.att_mtu_updated = att_mtu_updated,
	};

	bt_gatt_cb_register(&gatt_cb);
}

void test_conn_run(bool is_central, bool is_disconnect)
{
	int err;

	WAIT_FOR_FLAG(flag_connected);
	WAIT_FOR_FLAG(flag_mtu_updated);

	peer_handle_discover();
	data_exchange();

	/* Everything from here on is encrypted: the first connection pairs,
	 * the next one uses the key of the bond.
	 */
	if (is_central) {
		err = bt_conn_set_security(test_conn, BT_SECURITY_L2);
		TEST_ASSERT(err == 0, "Encryption failed to start (err %d)", err);
	}
	WAIT_FOR_FLAG(flag_encrypted);

	data_exchange();

	if (is_central) {
		err = bt_conn_le_param_update(test_conn,
					      BT_LE_CONN_PARAM(CONN_INTERVAL, CONN_INTERVAL,
							       CONN_LATENCY, CONN_TIMEOUT));
		TEST_ASSERT(err == 0, "Connection parameter update failed (err %d)", err);
	}
	WAIT_FOR_FLAG(flag_param_updated);

	if (is_central) {
		err = bt_conn_le_phy_update(test_conn, BT_CONN_LE_PHY_PARAM_2M);
		TEST_ASSERT(err == 0, "PHY update failed (err %d)", err);
	}
	WAIT_FOR_FLAG(flag_phy_2m);

	/* Each end sets the length of what it sends: the peripheral first, so
	 * that it starts a procedure too, and then the central.
	 */
	if (is_central) {
		WAIT_FOR_FLAG(flag_data_len_rx);
	}

	err = bt_conn_le_data_len_update(test_conn, BT_LE_DATA_LEN_PARAM_MAX);
	TEST_ASSERT(err == 0, "Data length update failed (err %d)", err);

	WAIT_FOR_FLAG(flag_data_len_tx);
	WAIT_FOR_FLAG(flag_data_len_rx);

	data_exchange();

	/* The central sends with S=2, the peripheral with the default of S=8 */
	if (is_central) {
		const struct bt_conn_le_phy_param coded_s2 = {
			.options = BT_CONN_LE_PHY_OPT_CODED_S2,
			.pref_tx_phy = BT_GAP_LE_PHY_CODED,
			.pref_rx_phy = BT_GAP_LE_PHY_CODED,
		};

		err = bt_conn_le_phy_update(test_conn, &coded_s2);
		TEST_ASSERT(err == 0, "PHY update failed (err %d)", err);
	}
	WAIT_FOR_FLAG(flag_phy_coded);

	data_exchange();

	/* The writes of the end that disconnects may still be on their way
	 * when its Controller has taken them, so the other end tells when it
	 * has got them all.
	 */
	if (is_disconnect) {
		bk_sync_wait();

		err = bt_conn_disconnect(test_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		TEST_ASSERT(err == 0, "Disconnect failed (err %d)", err);
	} else {
		bk_sync_send();
	}
	WAIT_FOR_FLAG(flag_disconnected);

	TEST_ASSERT(disconnect_reason == (is_disconnect ? BT_HCI_ERR_LOCALHOST_TERM_CONN
							: BT_HCI_ERR_REMOTE_USER_TERM_CONN),
		    "Disconnected with reason 0x%02x", disconnect_reason);

	bt_conn_drop(&test_conn);

	(void)atomic_clear(&rx_count);
	(void)atomic_clear(&tx_count);

	UNSET_FLAG(flag_connected);
	UNSET_FLAG(flag_disconnected);
	UNSET_FLAG(flag_mtu_updated);
	UNSET_FLAG(flag_discovered);
	UNSET_FLAG(flag_encrypted);
	UNSET_FLAG(flag_param_updated);
	UNSET_FLAG(flag_phy_2m);
	UNSET_FLAG(flag_phy_coded);
	UNSET_FLAG(flag_data_len_tx);
	UNSET_FLAG(flag_data_len_rx);
}
