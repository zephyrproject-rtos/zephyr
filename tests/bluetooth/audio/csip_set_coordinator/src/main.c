/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/audio/csip.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/fff.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "csip_internal.h"
#include "host/conn_internal.h"

DEFINE_FFF_GLOBALS;

FAKE_VALUE_FUNC(int, bt_gatt_discover, struct bt_conn *, struct bt_gatt_discover_params *);
FAKE_VALUE_FUNC(int, bt_gatt_subscribe, struct bt_conn *, struct bt_gatt_subscribe_params *);
FAKE_VALUE_FUNC(int, bt_gatt_read, struct bt_conn *, struct bt_gatt_read_params *);
FAKE_VALUE_FUNC(int, bt_gatt_write, struct bt_conn *, struct bt_gatt_write_params *);

/* The set coordinator uses the internal struct bt_conn, so the shared connection mock does not
 * fit. These are just enough for one connection.
 */
FAKE_VALUE_FUNC(uint8_t, bt_conn_index, const struct bt_conn *);
FAKE_VALUE_FUNC(struct bt_conn *, bt_conn_ref, struct bt_conn *);
FAKE_VOID_FUNC(bt_conn_unref, struct bt_conn *);
FAKE_VOID_FUNC(bt_conn_drop, struct bt_conn **);
FAKE_VALUE_FUNC(bool, bt_conn_is_type, const struct bt_conn *, enum bt_conn_type);
FAKE_VALUE_FUNC(int, bt_conn_get_info, const struct bt_conn *, struct bt_conn_info *);
FAKE_VALUE_FUNC(bool, bt_le_bond_exists, uint8_t, const bt_addr_le_t *);

/* Not used with a plain SIRK */
FAKE_VALUE_FUNC(int, bt_csip_sdf, const uint8_t *, const uint8_t *, uint8_t *);
FAKE_VALUE_FUNC(int, bt_csip_sih, const uint8_t *, uint8_t *, uint8_t *);

FAKE_VOID_FUNC(discover_cb, struct bt_conn *, const struct bt_csip_set_coordinator_set_member *,
	       int, size_t);

#define FFF_FAKES_LIST(FAKE)                                                                       \
	FAKE(bt_gatt_discover)                                                                     \
	FAKE(bt_gatt_subscribe)                                                                    \
	FAKE(bt_gatt_read)                                                                         \
	FAKE(bt_gatt_write)                                                                        \
	FAKE(bt_conn_index)                                                                        \
	FAKE(bt_conn_ref)                                                                          \
	FAKE(bt_conn_unref)                                                                        \
	FAKE(bt_conn_drop)                                                                         \
	FAKE(bt_conn_is_type)                                                                      \
	FAKE(bt_conn_get_info)                                                                     \
	FAKE(bt_le_bond_exists)                                                                    \
	FAKE(bt_csip_sdf)                                                                          \
	FAKE(bt_csip_sih)                                                                          \
	FAKE(discover_cb)

#define CSIS_START_HANDLE 0x0001U
#define CSIS_END_HANDLE   0x00FFU

/* Characteristic properties that a server may use for a repeated declaration */
#define PROPS_NO_CCC (BT_GATT_CHRC_READ)

enum {
	CHRC_SIRK,
	CHRC_SET_SIZE,
	CHRC_SET_LOCK,
	CHRC_RANK,
	CHRC_COUNT,
};

struct csis_chrc {
	const struct bt_uuid *uuid;
	uint8_t props;
	/* Whether the client subscribes to it */
	bool subscribe;
};

static const struct csis_chrc csis_chrcs[CHRC_COUNT] = {
	[CHRC_SIRK] = {BT_UUID_CSIS_SIRK, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	[CHRC_SET_SIZE] = {BT_UUID_CSIS_SET_SIZE, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, true},
	[CHRC_SET_LOCK] = {BT_UUID_CSIS_SET_LOCK,
			   BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE | BT_GATT_CHRC_NOTIFY, true},
	[CHRC_RANK] = {BT_UUID_CSIS_RANK, BT_GATT_CHRC_READ, false},
};

struct csis_values {
	uint8_t sirk;
	uint8_t set_size;
	uint8_t rank;
};

/* Each declaration takes three handles: declaration, value and CCC */
static uint16_t value_handle(uint16_t base, size_t index)
{
	return base + 3U * index + 1U;
}

/* The values that the server returns for the declarations at a base handle */
static struct csis_values values_at(uint16_t base)
{
	const struct csis_values values = {
		.sirk = (uint8_t)base,
		.set_size = (uint8_t)(base >> 4) + 2U,
		.rank = (uint8_t)(base >> 4) + 1U,
	};

	return values;
}

struct csip_set_coordinator_test_suite_fixture {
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

/* Complete the read that the client has started, with the value of the declaration that it
 * reads. The handle tells which declaration that is.
 */
static void complete_read(struct bt_conn *conn, uint16_t first_base, size_t chrc_index)
{
	struct bt_gatt_read_params *read_params = bt_gatt_read_fake.arg1_val;
	const uint16_t handle = read_params->single.handle;
	const struct csis_values values = values_at(handle - 3U * chrc_index - 1U);
	struct bt_csip_sirk sirk = {
		.type = BT_CSIP_SIRK_TYPE_PLAIN,
	};

	zassert_equal(read_params->handle_count, 1U);
	zassert_equal(handle, value_handle(first_base, chrc_index),
		      "Characteristic %zu: read handle 0x%04x", chrc_index, handle);

	switch (chrc_index) {
	case CHRC_SIRK:
		(void)memset(sirk.value, values.sirk, sizeof(sirk.value));
		(void)read_params->func(conn, 0U, read_params, &sirk, sizeof(sirk));
		break;
	case CHRC_SET_SIZE:
		(void)read_params->func(conn, 0U, read_params, &values.set_size,
					sizeof(values.set_size));
		break;
	case CHRC_RANK:
		(void)read_params->func(conn, 0U, read_params, &values.rank, sizeof(values.rank));
		break;
	default:
		ztest_test_fail();
	}
}

/* Check that the client subscribed once to each characteristic, through its first declaration,
 * and that the subscriptions still use it after discovery
 */
static void check_subscriptions(uint16_t first_base)
{
	size_t sub_index = 0U;

	zassert_equal(bt_gatt_subscribe_fake.call_count, 3U);

	for (size_t i = 0U; i < CHRC_COUNT; i++) {
		const struct bt_gatt_subscribe_params *sub_params;

		if (!csis_chrcs[i].subscribe) {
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

/* Discover a CSIS that declares each characteristic at first_base. If repeat_base is not 0, the
 * service then declares each characteristic again at repeat_base, the ones that the client
 * subscribes to without Notify or Indicate, and once more at repeat_base + 0x20 with the same
 * properties as the first declaration.
 */
static void csip_discover(struct bt_conn *conn, uint16_t first_base, uint16_t repeat_base)
{
	struct bt_gatt_service_val csis = {
		.uuid = BT_UUID_CSIS,
		.end_handle = CSIS_END_HANDLE,
	};
	const struct bt_gatt_attr csis_attr = {
		.uuid = BT_UUID_GATT_PRIMARY,
		.handle = CSIS_START_HANDLE,
		.user_data = &csis,
	};
	const struct bt_csip_set_coordinator_set_member *member;
	const struct csis_values expected = values_at(first_base);
	struct bt_gatt_discover_params *params;
	uint8_t expected_sirk[BT_CSIP_SIRK_SIZE];
	int err;

	err = bt_csip_set_coordinator_discover(conn);
	zassert_equal(err, 0, "Unexpected return value %d", err);
	zassert_equal(bt_gatt_discover_fake.call_count, 1U);

	params = bt_gatt_discover_fake.arg1_val;
	zassert_equal(params->type, BT_GATT_DISCOVER_PRIMARY);
	zassert_equal(params->func(conn, &csis_attr, params), BT_GATT_ITER_CONTINUE);
	zassert_equal(params->func(conn, NULL, params), BT_GATT_ITER_STOP);

	zassert_equal(bt_gatt_discover_fake.call_count, 2U);
	params = bt_gatt_discover_fake.arg1_val;
	zassert_equal(params->type, BT_GATT_DISCOVER_CHARACTERISTIC);

	for (size_t i = 0U; i < CHRC_COUNT; i++) {
		feed_chrc(conn, params, csis_chrcs[i].uuid, value_handle(first_base, i),
			  csis_chrcs[i].props);
	}

	if (repeat_base != 0U) {
		for (size_t i = 0U; i < CHRC_COUNT; i++) {
			const uint8_t props = csis_chrcs[i].subscribe ? PROPS_NO_CCC
								      : csis_chrcs[i].props;

			feed_chrc(conn, params, csis_chrcs[i].uuid, value_handle(repeat_base, i),
				  props);
		}

		/* The later declarations must not change the subscriptions in progress */
		check_subscriptions(first_base);

		for (size_t i = 0U; i < CHRC_COUNT; i++) {
			feed_chrc(conn, params, csis_chrcs[i].uuid,
				  value_handle(repeat_base + 0x20U, i), csis_chrcs[i].props);
		}
	}

	zassert_equal(params->func(conn, NULL, params), BT_GATT_ITER_STOP);

	/* The client reads the SIRK, the set size and the rank, in this order */
	zassert_equal(bt_gatt_read_fake.call_count, 1U);
	complete_read(conn, first_base, CHRC_SIRK);
	zassert_equal(bt_gatt_read_fake.call_count, 2U);
	complete_read(conn, first_base, CHRC_SET_SIZE);
	zassert_equal(bt_gatt_read_fake.call_count, 3U);
	complete_read(conn, first_base, CHRC_RANK);

	zassert_equal(discover_cb_fake.call_count, 1U);
	zassert_equal(discover_cb_fake.arg2_val, 0);
	zassert_equal(discover_cb_fake.arg3_val, 1U);

	member = discover_cb_fake.arg1_val;
	zassert_not_null(member);
	(void)memset(expected_sirk, expected.sirk, sizeof(expected_sirk));
	zassert_mem_equal(member->insts[0].info.sirk, expected_sirk, sizeof(expected_sirk));
	zassert_equal(member->insts[0].info.set_size, expected.set_size);
	zassert_equal(member->insts[0].info.rank, expected.rank);
	zassert_true(member->insts[0].info.lockable);
}

static struct bt_conn *conn_ref_custom(struct bt_conn *conn)
{
	return conn;
}

static void *csip_set_coordinator_test_suite_setup(void)
{
	static struct bt_csip_set_coordinator_cb csip_cb = {
		.discover = discover_cb,
	};
	static struct csip_set_coordinator_test_suite_fixture fixture;
	int err;

	err = bt_csip_set_coordinator_register_cb(&csip_cb);
	zassert_equal(err, 0, "Unexpected return value %d", err);

	return &fixture;
}

static void csip_set_coordinator_test_suite_before(void *f)
{
	struct csip_set_coordinator_test_suite_fixture *fixture = f;

	FFF_FAKES_LIST(RESET_FAKE);
	FFF_RESET_HISTORY();

	bt_conn_ref_fake.custom_fake = conn_ref_custom;
	bt_conn_is_type_fake.return_val = true;

	(void)memset(&fixture->conn, 0, sizeof(fixture->conn));
	fixture->conn.type = BT_CONN_TYPE_LE;
	fixture->conn.state = BT_CONN_CONNECTED;
}

ZTEST_SUITE(csip_set_coordinator_test_suite, NULL, csip_set_coordinator_test_suite_setup,
	    csip_set_coordinator_test_suite_before, NULL, NULL);

static ZTEST_F(csip_set_coordinator_test_suite, test_discover)
{
	csip_discover(&fixture->conn, 0x0010U, 0U);

	check_subscriptions(0x0010U);
}

/* A service may declare a characteristic more than once. The client uses the first declaration,
 * also when a later one has no Notify or Indicate while the client is still subscribing through
 * the first one.
 */
static ZTEST_F(csip_set_coordinator_test_suite, test_discover_repeated_declarations)
{
	csip_discover(&fixture->conn, 0x0010U, 0x0030U);

	check_subscriptions(0x0010U);
}

/* A new discovery uses the first declarations that it finds, not those of the previous one */
static ZTEST_F(csip_set_coordinator_test_suite, test_rediscover_repeated_declarations)
{
	csip_discover(&fixture->conn, 0x0010U, 0x0030U);

	FFF_FAKES_LIST(RESET_FAKE);
	FFF_RESET_HISTORY();
	bt_conn_ref_fake.custom_fake = conn_ref_custom;
	bt_conn_is_type_fake.return_val = true;

	csip_discover(&fixture->conn, 0x0030U, 0x0050U);

	check_subscriptions(0x0030U);
}
