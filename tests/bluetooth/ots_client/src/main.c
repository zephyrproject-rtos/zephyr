/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/services/ots.h>
#include <zephyr/fff.h>
#include <zephyr/ztest.h>

#include "ots_l2cap_internal.h"

DEFINE_FFF_GLOBALS;

FAKE_VALUE_FUNC(int, bt_gatt_read, struct bt_conn *, struct bt_gatt_read_params *);
FAKE_VALUE_FUNC(int, bt_gatt_write, struct bt_conn *, struct bt_gatt_write_params *);
FAKE_VALUE_FUNC(int, bt_gatt_subscribe, struct bt_conn *, struct bt_gatt_subscribe_params *);
FAKE_VALUE_FUNC(int, bt_gatt_ots_l2cap_register, struct bt_gatt_ots_l2cap *);
FAKE_VALUE_FUNC(int, bt_gatt_ots_l2cap_connect, struct bt_conn *, struct bt_gatt_ots_l2cap **);
FAKE_VALUE_FUNC(int, bt_gatt_ots_l2cap_disconnect, struct bt_gatt_ots_l2cap *);
FAKE_VALUE_FUNC(int, bt_gatt_ots_l2cap_send, struct bt_gatt_ots_l2cap *, uint8_t *, uint32_t);

FAKE_VOID_FUNC(obj_metadata_read_cb, struct bt_ots_client *, struct bt_conn *, int, uint8_t);

#define FFF_FAKES_LIST(FAKE)                                                                       \
	FAKE(bt_gatt_read)                                                                         \
	FAKE(bt_gatt_write)                                                                        \
	FAKE(bt_gatt_subscribe)                                                                    \
	FAKE(bt_gatt_ots_l2cap_register)                                                           \
	FAKE(bt_gatt_ots_l2cap_connect)                                                            \
	FAKE(bt_gatt_ots_l2cap_disconnect)                                                         \
	FAKE(bt_gatt_ots_l2cap_send)                                                               \
	FAKE(obj_metadata_read_cb)

/* The client only passes the connection on, so an opaque object is enough */
struct bt_conn {
	uint8_t unused;
};

struct ots_client_test_suite_fixture {
	struct bt_conn conn;
	struct bt_ots_client otc;
};

static struct bt_ots_client_cb otc_cb = {
	.obj_metadata_read = obj_metadata_read_cb,
};

static void *ots_client_test_suite_setup(void)
{
	static struct ots_client_test_suite_fixture fixture;

	return &fixture;
}

static void ots_client_test_suite_before(void *f)
{
	struct ots_client_test_suite_fixture *fixture = f;
	int err;

	FFF_FAKES_LIST(RESET_FAKE);
	FFF_RESET_HISTORY();

	(void)memset(&fixture->otc, 0, sizeof(fixture->otc));
	fixture->otc.start_handle = 0x0001U;
	fixture->otc.end_handle = 0x0010U;
	fixture->otc.obj_properties_handle = 0x0003U;
	fixture->otc.obj_created_handle = 0x0005U;
	fixture->otc.obj_modified_handle = 0x0007U;
	fixture->otc.cb = &otc_cb;

	err = bt_ots_client_register(&fixture->otc);
	zassert_equal(err, 0, "Unexpected return value %d", err);
}

static void ots_client_test_suite_after(void *f)
{
	int err;

	ARG_UNUSED(f);

	err = bt_ots_client_unregister(0U);
	zassert_equal(err, 0, "Unexpected return value %d", err);
}

ZTEST_SUITE(ots_client_test_suite, NULL, ots_client_test_suite_setup, ots_client_test_suite_before,
	    ots_client_test_suite_after, NULL);

static void read_metadata(struct ots_client_test_suite_fixture *fixture, uint8_t metadata,
			  const void *data, uint16_t length)
{
	struct bt_gatt_read_params *params;
	int err;

	err = bt_ots_client_read_object_metadata(&fixture->otc, &fixture->conn, metadata);
	zassert_equal(err, 0, "Unexpected return value %d", err);
	zassert_equal(bt_gatt_read_fake.call_count, 1U);

	params = bt_gatt_read_fake.arg1_val;
	zassert_not_null(params);
	zassert_equal(params->func(&fixture->conn, 0U, params, data, length), BT_GATT_ITER_STOP);

	zassert_equal(obj_metadata_read_cb_fake.call_count, 1U);
}

/* 2024-05-06 07:08:09; the short reads use a prefix of this value */
static const uint8_t date_time[] = {0xE8U, 0x07U, 0x05U, 0x06U, 0x07U, 0x08U, 0x09U};

static void expect_date_time(const struct bt_ots_date_time *date_time_val)
{
	zassert_equal(date_time_val->year, 2024U);
	zassert_equal(date_time_val->month, 5U);
	zassert_equal(date_time_val->day, 6U);
	zassert_equal(date_time_val->hours, 7U);
	zassert_equal(date_time_val->minutes, 8U);
	zassert_equal(date_time_val->seconds, 9U);
}

static void expect_date_time_unset(const struct bt_ots_date_time *date_time_val)
{
	const struct bt_ots_date_time zero = {0};

	zassert_mem_equal(date_time_val, &zero, sizeof(zero));
}

static ZTEST_F(ots_client_test_suite, test_read_created)
{
	read_metadata(fixture, BT_OTS_METADATA_REQ_CREATED, date_time, sizeof(date_time));

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, 0);
	expect_date_time(&fixture->otc.cur_object.first_created);
}

static ZTEST_F(ots_client_test_suite, test_read_created_short)
{
	/* Only the first octet of the date time is received */
	read_metadata(fixture, BT_OTS_METADATA_REQ_CREATED, date_time, 1U);

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	expect_date_time_unset(&fixture->otc.cur_object.first_created);
}

static ZTEST_F(ots_client_test_suite, test_read_modified)
{
	read_metadata(fixture, BT_OTS_METADATA_REQ_MODIFIED, date_time, sizeof(date_time));

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, 0);
	expect_date_time(&fixture->otc.cur_object.modified);
}

static ZTEST_F(ots_client_test_suite, test_read_modified_short)
{
	/* The date time is one octet short */
	read_metadata(fixture, BT_OTS_METADATA_REQ_MODIFIED, date_time, sizeof(date_time) - 1U);

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	expect_date_time_unset(&fixture->otc.cur_object.modified);
}

/* Read and write properties */
static const uint8_t props[] = {0x0CU, 0x00U, 0x00U, 0x00U};

static ZTEST_F(ots_client_test_suite, test_read_properties)
{
	read_metadata(fixture, BT_OTS_METADATA_REQ_PROPS, props, sizeof(props));

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, 0);
	zassert_equal(obj_metadata_read_cb_fake.arg3_val, BT_OTS_METADATA_REQ_PROPS);
	zassert_equal(fixture->otc.cur_object.props, 0x0000000CU);
}

static ZTEST_F(ots_client_test_suite, test_read_properties_short)
{
	/* The properties are one octet short */
	read_metadata(fixture, BT_OTS_METADATA_REQ_PROPS, props, sizeof(props) - 1U);

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	zassert_equal(obj_metadata_read_cb_fake.arg3_val, 0U);
	zassert_equal(fixture->otc.cur_object.props, 0U);
}
