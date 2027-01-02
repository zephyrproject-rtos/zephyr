/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/audio/tbs.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/fff.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "conn.h"

DEFINE_FFF_GLOBALS;

FAKE_VALUE_FUNC(int, bt_gatt_discover, struct bt_conn *, struct bt_gatt_discover_params *);
FAKE_VALUE_FUNC(int, bt_gatt_subscribe, struct bt_conn *, struct bt_gatt_subscribe_params *);
FAKE_VALUE_FUNC(int, bt_gatt_read, struct bt_conn *, struct bt_gatt_read_params *);
FAKE_VALUE_FUNC(int, bt_gatt_write_without_response_cb, struct bt_conn *, uint16_t, const void *,
		uint16_t, bool, bt_gatt_complete_func_t, void *);

FAKE_VOID_FUNC(discover_cb, struct bt_conn *, int, uint8_t, bool);

#define FFF_FAKES_LIST(FAKE)                                                                       \
	FAKE(bt_gatt_discover)                                                                     \
	FAKE(bt_gatt_subscribe)                                                                    \
	FAKE(bt_gatt_read)                                                                         \
	FAKE(bt_gatt_write_without_response_cb)                                                    \
	FAKE(discover_cb)

#define GTBS_START_HANDLE 0x0001U
#define GTBS_END_HANDLE   0x00FFU

/* Characteristic properties that a server may use for a repeated declaration */
#define PROPS_NO_CCC (BT_GATT_CHRC_READ)

struct tbs_chrc {
	const struct bt_uuid *uuid;
	uint8_t props;
	/* Whether the client subscribes to it */
	bool subscribe;
};

/* All characteristics that the client uses with the default configuration */
static const struct tbs_chrc tbs_chrcs[] = {
	{BT_UUID_TBS_CALL_STATE, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_PROVIDER_NAME, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_UCI, BT_GATT_CHRC_READ, false},
	{BT_UUID_TBS_TECHNOLOGY, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_URI_LIST, BT_GATT_CHRC_READ, false},
	{BT_UUID_TBS_SIGNAL_STRENGTH, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_SIGNAL_INTERVAL, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE, false},
	{BT_UUID_TBS_LIST_CURRENT_CALLS, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_CCID, BT_GATT_CHRC_READ, false},
	{BT_UUID_TBS_INCOMING_URI, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_STATUS_FLAGS, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_CALL_CONTROL_POINT, BT_GATT_CHRC_WRITE | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_OPTIONAL_OPCODES, BT_GATT_CHRC_READ, false},
	{BT_UUID_TBS_TERMINATE_REASON, BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_FRIENDLY_NAME, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	{BT_UUID_TBS_INCOMING_CALL, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
};

/* Each declaration takes three handles: declaration, value and CCC */
static uint16_t value_handle(uint16_t base, size_t index)
{
	return base + 3U * index + 1U;
}

static size_t subscribe_count(void)
{
	size_t count = 0U;

	ARRAY_FOR_EACH_PTR(tbs_chrcs, chrc) {
		if (chrc->subscribe) {
			count++;
		}
	}

	return count;
}

struct tbs_client_test_suite_fixture {
	struct bt_conn conn;
};

static void feed_chrc(struct bt_conn *conn, struct bt_gatt_discover_params *params,
		      const struct bt_uuid *uuid, uint16_t handle, uint8_t props)
{
	struct bt_gatt_chrc chrc = {
		.uuid = uuid,
		.value_handle = handle,
		.properties = props,
	};
	const struct bt_gatt_attr attr = {
		.uuid = BT_UUID_GATT_CHRC,
		.handle = handle - 1U,
		.user_data = &chrc,
	};

	zassert_equal(params->func(conn, &attr, params), BT_GATT_ITER_CONTINUE);
}

/* Check that the client subscribed once to each characteristic, through its first declaration,
 * and that the subscriptions still use it after discovery
 */
static void check_subscriptions(uint16_t first_base)
{
	size_t sub_index = 0U;

	zassert_equal(bt_gatt_subscribe_fake.call_count, subscribe_count());

	for (size_t i = 0U; i < ARRAY_SIZE(tbs_chrcs); i++) {
		const struct bt_gatt_subscribe_params *sub_params;

		if (!tbs_chrcs[i].subscribe) {
			continue;
		}

		sub_params = bt_gatt_subscribe_fake.arg1_history[sub_index++];
		zassert_equal(sub_params->value_handle, value_handle(first_base, i),
			      "Characteristic %zu: value handle 0x%04x", i,
			      sub_params->value_handle);
		zassert_equal(sub_params->value, BT_GATT_CCC_NOTIFY,
			      "Characteristic %zu: CCC value 0x%04x", i, sub_params->value);
	}
}

/* Discover a GTBS that declares each characteristic at first_base. If repeat_base is not 0, the
 * service then declares each characteristic again at repeat_base, the ones that the client
 * subscribes to without Notify or Indicate, and once more at repeat_base + 0x30 with the same
 * properties as the first declaration.
 */
static void tbs_client_discover(struct bt_conn *conn, uint16_t first_base, uint16_t repeat_base)
{
	struct bt_gatt_service_val gtbs = {
		.uuid = BT_UUID_GTBS,
		.end_handle = GTBS_END_HANDLE,
	};
	const struct bt_gatt_attr gtbs_attr = {
		.uuid = BT_UUID_GATT_PRIMARY,
		.handle = GTBS_START_HANDLE,
		.user_data = &gtbs,
	};
	struct bt_gatt_discover_params *params;
	struct bt_gatt_read_params *read_params;
	const uint8_t ccid = 0x05U;
	int err;

	err = bt_tbs_client_discover(conn);
	zassert_equal(err, 0, "Unexpected return value %d", err);
	zassert_equal(bt_gatt_discover_fake.call_count, 1U);

	params = bt_gatt_discover_fake.arg1_val;
	zassert_equal(params->type, BT_GATT_DISCOVER_PRIMARY);
	zassert_equal(params->func(conn, &gtbs_attr, params), BT_GATT_ITER_STOP);

	zassert_equal(bt_gatt_discover_fake.call_count, 2U);
	params = bt_gatt_discover_fake.arg1_val;
	zassert_equal(params->type, BT_GATT_DISCOVER_CHARACTERISTIC);
	zassert_equal(params->start_handle, GTBS_START_HANDLE + 1U);
	zassert_equal(params->end_handle, GTBS_END_HANDLE);

	for (size_t i = 0U; i < ARRAY_SIZE(tbs_chrcs); i++) {
		feed_chrc(conn, params, tbs_chrcs[i].uuid, value_handle(first_base, i),
			  tbs_chrcs[i].props);
	}

	if (repeat_base != 0U) {
		for (size_t i = 0U; i < ARRAY_SIZE(tbs_chrcs); i++) {
			const uint8_t props = tbs_chrcs[i].subscribe ? PROPS_NO_CCC
								     : tbs_chrcs[i].props;

			feed_chrc(conn, params, tbs_chrcs[i].uuid, value_handle(repeat_base, i),
				  props);
		}

		/* The later declarations must not change the subscriptions in progress */
		check_subscriptions(first_base);

		for (size_t i = 0U; i < ARRAY_SIZE(tbs_chrcs); i++) {
			feed_chrc(conn, params, tbs_chrcs[i].uuid,
				  value_handle(repeat_base + 0x30U, i), tbs_chrcs[i].props);
		}
	}

	zassert_equal(params->func(conn, NULL, params), BT_GATT_ITER_STOP);

	/* The client reads the CCID last */
	zassert_equal(bt_gatt_read_fake.call_count, 1U);
	read_params = bt_gatt_read_fake.arg1_val;
	zassert_equal(read_params->handle_count, 1U);
	zassert_equal(read_params->single.handle, value_handle(first_base, 8U));
	zassert_equal(read_params->func(conn, 0U, read_params, &ccid, sizeof(ccid)),
		      BT_GATT_ITER_STOP);

	zassert_equal(discover_cb_fake.call_count, 1U);
	zassert_equal(discover_cb_fake.arg1_val, 0);
	zassert_true(discover_cb_fake.arg3_val);
}

/* Start a read and check the handle that the client reads, then complete the read */
static void check_read(struct bt_conn *conn, int err, uint16_t handle)
{
	struct bt_gatt_read_params *read_params;

	zassert_equal(err, 0, "Unexpected return value %d", err);
	zassert_equal(bt_gatt_read_fake.call_count, 1U);

	read_params = bt_gatt_read_fake.arg1_val;
	zassert_equal(read_params->single.handle, handle, "Read handle 0x%04x, expected 0x%04x",
		      read_params->single.handle, handle);

	(void)read_params->func(conn, BT_ATT_ERR_UNLIKELY, read_params, NULL, 0U);

	RESET_FAKE(bt_gatt_read);
}

/* Check that the client reads each characteristic that it does not subscribe to through its
 * first declaration
 */
static void check_reads(struct bt_conn *conn, uint16_t first_base)
{
	const uint8_t inst = BT_TBS_GTBS_INDEX;

	RESET_FAKE(bt_gatt_read);

	check_read(conn, bt_tbs_client_read_bearer_uci(conn, inst), value_handle(first_base, 2U));
	check_read(conn, bt_tbs_client_read_uri_list(conn, inst), value_handle(first_base, 4U));
	check_read(conn, bt_tbs_client_read_signal_interval(conn, inst),
		   value_handle(first_base, 6U));
	check_read(conn, bt_tbs_client_read_ccid(conn, inst), value_handle(first_base, 8U));
	check_read(conn, bt_tbs_client_read_optional_opcodes(conn, inst),
		   value_handle(first_base, 12U));
}

static void *tbs_client_test_suite_setup(void)
{
	static struct bt_tbs_client_cb tbs_cb = {
		.discover = discover_cb,
	};
	static struct tbs_client_test_suite_fixture fixture;
	int err;

	err = bt_tbs_client_register_cb(&tbs_cb);
	zassert_equal(err, 0, "Unexpected return value %d", err);

	return &fixture;
}

static void tbs_client_test_suite_before(void *f)
{
	struct tbs_client_test_suite_fixture *fixture = f;

	FFF_FAKES_LIST(RESET_FAKE);
	FFF_RESET_HISTORY();

	(void)memset(&fixture->conn, 0, sizeof(fixture->conn));
}

static void tbs_client_test_suite_after(void *f)
{
	struct tbs_client_test_suite_fixture *fixture = f;

	mock_bt_conn_disconnected(&fixture->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

ZTEST_SUITE(tbs_client_test_suite, NULL, tbs_client_test_suite_setup,
	    tbs_client_test_suite_before, tbs_client_test_suite_after, NULL);

static ZTEST_F(tbs_client_test_suite, test_discover)
{
	tbs_client_discover(&fixture->conn, 0x0010U, 0U);

	check_subscriptions(0x0010U);
	check_reads(&fixture->conn, 0x0010U);
}

/* A service may declare a characteristic more than once. The client uses the first declaration,
 * also when a later one has no Notify or Indicate while the client is still subscribing through
 * the first one.
 */
static ZTEST_F(tbs_client_test_suite, test_discover_repeated_declarations)
{
	tbs_client_discover(&fixture->conn, 0x0010U, 0x0040U);

	check_subscriptions(0x0010U);
	check_reads(&fixture->conn, 0x0010U);
}

/* A new discovery uses the first declarations that it finds, not those of the previous one */
static ZTEST_F(tbs_client_test_suite, test_rediscover_repeated_declarations)
{
	tbs_client_discover(&fixture->conn, 0x0010U, 0x0040U);

	FFF_FAKES_LIST(RESET_FAKE);
	FFF_RESET_HISTORY();

	tbs_client_discover(&fixture->conn, 0x0040U, 0x0070U);

	check_subscriptions(0x0040U);
	check_reads(&fixture->conn, 0x0040U);
}
