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

DEFINE_FFF_GLOBALS;

/* ots_client.c calls this instead of bt_gatt_read(), see CMakeLists.txt */
FAKE_VALUE_FUNC(int, fake_bt_gatt_read, struct bt_conn *, struct bt_gatt_read_params *);
FAKE_VOID_FUNC(obj_metadata_read_cb, struct bt_ots_client *, struct bt_conn *, int, uint8_t);

/* The client only passes the connection on */
static uint8_t conn_storage;
#define TEST_CONN ((struct bt_conn *)&conn_storage)

static struct bt_ots_client otc;

static struct bt_ots_client_cb otc_cb = {
	.obj_metadata_read = obj_metadata_read_cb,
};

static void ots_client_metadata_before(void *f)
{
	int err;

	ARG_UNUSED(f);

	RESET_FAKE(fake_bt_gatt_read);
	RESET_FAKE(obj_metadata_read_cb);
	FFF_RESET_HISTORY();

	(void)memset(&otc, 0, sizeof(otc));
	otc.start_handle = 0x0001U;
	otc.end_handle = 0x0010U;
	otc.obj_properties_handle = 0x0003U;
	otc.obj_created_handle = 0x0005U;
	otc.obj_modified_handle = 0x0007U;
	otc.cb = &otc_cb;

	err = bt_ots_client_register(&otc);
	zassert_equal(err, 0, "Unexpected return value %d", err);
}

static void ots_client_metadata_after(void *f)
{
	int err;

	ARG_UNUSED(f);

	err = bt_ots_client_unregister(0U);
	zassert_equal(err, 0, "Unexpected return value %d", err);
}

ZTEST_SUITE(ots_client_metadata, NULL, NULL, ots_client_metadata_before, ots_client_metadata_after,
	    NULL);

static void read_metadata(uint8_t metadata, const void *data, uint16_t length)
{
	struct bt_gatt_read_params *params;
	int err;

	err = bt_ots_client_read_object_metadata(&otc, TEST_CONN, metadata);
	zassert_equal(err, 0, "Unexpected return value %d", err);
	zassert_equal(fake_bt_gatt_read_fake.call_count, 1U);
	zassert_equal_ptr(fake_bt_gatt_read_fake.arg0_val, TEST_CONN);

	params = fake_bt_gatt_read_fake.arg1_val;
	zassert_not_null(params);
	zassert_equal(params->func(TEST_CONN, 0U, params, data, length), BT_GATT_ITER_STOP);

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

static ZTEST(ots_client_metadata, test_read_created)
{
	read_metadata(BT_OTS_METADATA_REQ_CREATED, date_time, sizeof(date_time));

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, 0);
	expect_date_time(&otc.cur_object.first_created);
}

static ZTEST(ots_client_metadata, test_read_created_short)
{
	/* Only the first octet of the date time is received */
	read_metadata(BT_OTS_METADATA_REQ_CREATED, date_time, 1U);

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	expect_date_time_unset(&otc.cur_object.first_created);
}

static ZTEST(ots_client_metadata, test_read_modified)
{
	read_metadata(BT_OTS_METADATA_REQ_MODIFIED, date_time, sizeof(date_time));

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, 0);
	expect_date_time(&otc.cur_object.modified);
}

static ZTEST(ots_client_metadata, test_read_modified_short)
{
	/* The date time is one octet short */
	read_metadata(BT_OTS_METADATA_REQ_MODIFIED, date_time, sizeof(date_time) - 1U);

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	expect_date_time_unset(&otc.cur_object.modified);
}

/* Read and write properties */
static const uint8_t props[] = {0x0CU, 0x00U, 0x00U, 0x00U};

static ZTEST(ots_client_metadata, test_read_properties)
{
	read_metadata(BT_OTS_METADATA_REQ_PROPS, props, sizeof(props));

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, 0);
	zassert_equal(obj_metadata_read_cb_fake.arg3_val, BT_OTS_METADATA_REQ_PROPS);
	zassert_equal(otc.cur_object.props, 0x0000000CU);
}

static ZTEST(ots_client_metadata, test_read_properties_short)
{
	/* The properties are one octet short */
	read_metadata(BT_OTS_METADATA_REQ_PROPS, props, sizeof(props) - 1U);

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	zassert_equal(obj_metadata_read_cb_fake.arg3_val, 0U);
	zassert_equal(otc.cur_object.props, 0U);
}

static ZTEST(ots_client_metadata, test_read_properties_after_short)
{
	read_metadata(BT_OTS_METADATA_REQ_PROPS, props, sizeof(props) - 1U);
	zassert_equal(obj_metadata_read_cb_fake.arg2_val, BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);

	RESET_FAKE(fake_bt_gatt_read);
	RESET_FAKE(obj_metadata_read_cb);

	/* The error of the previous read is not reported again */
	read_metadata(BT_OTS_METADATA_REQ_PROPS, props, sizeof(props));

	zassert_equal(obj_metadata_read_cb_fake.arg2_val, 0);
	zassert_equal(obj_metadata_read_cb_fake.arg3_val, BT_OTS_METADATA_REQ_PROPS);
	zassert_equal(otc.cur_object.props, 0x0000000CU);
}
