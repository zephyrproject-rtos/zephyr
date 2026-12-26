/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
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

/* Attribute handles on the server. A GTBS or TBS in these tests has its declaration and room for
 * the two attributes of one characteristic. The client does not depend on the values themselves.
 */
#define SERVICE_HANDLE     0x0010U
#define CHRC_HANDLE        (SERVICE_HANDLE + 1U)
#define CHRC_VALUE_HANDLE  (SERVICE_HANDLE + 2U)
#define SERVICE_END_HANDLE CHRC_VALUE_HANDLE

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

static struct bt_conn conn;

static void *tbs_client_test_suite_setup(void)
{
	static struct bt_tbs_client_cb cb = {
		.discover = discover_cb,
	};
	const int err = bt_tbs_client_register_cb(&cb);

	/* The callbacks are still registered when ztest repeats the suite */
	zassert_true(err == 0 || err == -EEXIST, "Unexpected return value %d", err);

	return NULL;
}

static void tbs_client_test_suite_before(void *f)
{
	ARG_UNUSED(f);

	FFF_FAKES_LIST(RESET_FAKE);
	FFF_RESET_HISTORY();

	(void)memset(&conn, 0, sizeof(conn));
	mock_bt_conn_connected(&conn, BT_CONN_TYPE_LE, BT_HCI_ERR_SUCCESS);
}

static void tbs_client_test_suite_after(void *f)
{
	ARG_UNUSED(f);

	mock_bt_conn_disconnected(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

ZTEST_SUITE(tbs_client_test_suite, NULL, tbs_client_test_suite_setup, tbs_client_test_suite_before,
	    tbs_client_test_suite_after, NULL);

/* bt_tbs_client_discover() discovers the server in steps: the GTBS, the TBS, and then for each of
 * them the characteristics and a read of the CCID. The client starts a step when the previous one
 * ends. bt_gatt_discover() and bt_gatt_read() are fakes here, so the functions below give the
 * client the result of the step that it has started last.
 */
static void start_discovery(void)
{
	int err;

	err = bt_tbs_client_discover(&conn);
	zassert_equal(err, 0, "Unexpected return value %d", err);
}

static void service_found(const struct bt_uuid *uuid, uint16_t end_handle)
{
	struct bt_gatt_discover_params *params = bt_gatt_discover_fake.arg1_val;
	struct bt_gatt_service_val service = {
		.uuid = uuid,
		.end_handle = end_handle,
	};
	const struct bt_gatt_attr attr = {
		.uuid = BT_UUID_GATT_PRIMARY,
		.handle = SERVICE_HANDLE,
		.user_data = &service,
	};

	zassert_equal(params->type, BT_GATT_DISCOVER_PRIMARY);
	zassert_true(bt_uuid_cmp(params->uuid, uuid) == 0, "Not looking for this service");
	zassert_equal(params->func(&conn, &attr, params), BT_GATT_ITER_STOP);
}

static void service_not_found(const struct bt_uuid *uuid)
{
	struct bt_gatt_discover_params *params = bt_gatt_discover_fake.arg1_val;

	zassert_equal(params->type, BT_GATT_DISCOVER_PRIMARY);
	zassert_true(bt_uuid_cmp(params->uuid, uuid) == 0, "Not looking for this service");
	zassert_equal(params->func(&conn, NULL, params), BT_GATT_ITER_STOP);
}

static void ccid_found(void)
{
	struct bt_gatt_discover_params *params = bt_gatt_discover_fake.arg1_val;
	struct bt_gatt_chrc chrc =
		BT_GATT_CHRC_INIT(BT_UUID_CCID, CHRC_VALUE_HANDLE, BT_GATT_CHRC_READ);
	const struct bt_gatt_attr attr = {
		.uuid = BT_UUID_GATT_CHRC,
		.handle = CHRC_HANDLE,
		.user_data = &chrc,
	};

	zassert_equal(params->type, BT_GATT_DISCOVER_CHARACTERISTIC);
	zassert_equal(params->func(&conn, &attr, params), BT_GATT_ITER_CONTINUE);
}

static void no_more_chrcs_found(void)
{
	struct bt_gatt_discover_params *params = bt_gatt_discover_fake.arg1_val;

	zassert_equal(params->type, BT_GATT_DISCOVER_CHARACTERISTIC);
	zassert_equal(params->func(&conn, NULL, params), BT_GATT_ITER_STOP);
}

static void ccid_read(void)
{
	struct bt_gatt_read_params *params = bt_gatt_read_fake.arg1_val;
	const uint8_t ccid = 1U;

	zassert_equal(bt_gatt_read_fake.call_count, 1U);
	zassert_equal(params->single.handle, CHRC_VALUE_HANDLE);
	zassert_equal(params->func(&conn, BT_ATT_ERR_SUCCESS, params, &ccid, sizeof(ccid)),
		      BT_GATT_ITER_STOP);
}

/* A GTBS that ends at its own declaration has no characteristics, which makes it invalid */
static ZTEST(tbs_client_test_suite, test_discover_gtbs_no_chrcs)
{
	start_discovery();
	service_found(BT_UUID_GTBS, SERVICE_HANDLE);

	zexpect_equal(discover_cb_fake.call_count, 1U);
	zexpect_equal(discover_cb_fake.arg1_val, -EBADMSG);

	/* The client has not gone on after the step that found the GTBS */
	zexpect_equal(bt_gatt_discover_fake.call_count, 1U);
}

/* The same for a TBS, on a server without a GTBS */
static ZTEST(tbs_client_test_suite, test_discover_tbs_no_chrcs)
{
	start_discovery();
	service_not_found(BT_UUID_GTBS);
	service_found(BT_UUID_TBS, SERVICE_HANDLE);

	zexpect_equal(discover_cb_fake.call_count, 1U);
	zexpect_equal(discover_cb_fake.arg1_val, -EBADMSG);

	/* The client has not gone on after the two steps that looked for the GTBS and the TBS */
	zexpect_equal(bt_gatt_discover_fake.call_count, 2U);
}

/* The CCID is mandatory, so a GTBS without one is invalid */
static ZTEST(tbs_client_test_suite, test_discover_no_ccid)
{
	start_discovery();
	service_found(BT_UUID_GTBS, SERVICE_END_HANDLE);
	service_not_found(BT_UUID_TBS);
	no_more_chrcs_found();

	zexpect_equal(discover_cb_fake.call_count, 1U);
	zexpect_equal(discover_cb_fake.arg1_val, -EBADMSG);

	/* The client has no handle to read the CCID from */
	zexpect_equal(bt_gatt_read_fake.call_count, 0U);
}

/* The discovery does not check that the GTBS has a Call Control Point, so it succeeds without one.
 * Originating a call writes to the Call Control Point, so that is what must fail.
 */
static ZTEST(tbs_client_test_suite, test_originate_call_no_call_cp)
{
	int err;

	start_discovery();
	service_found(BT_UUID_GTBS, SERVICE_END_HANDLE);
	service_not_found(BT_UUID_TBS);
	ccid_found();
	no_more_chrcs_found();
	ccid_read();

	zassert_equal(discover_cb_fake.call_count, 1U);
	zassert_equal(discover_cb_fake.arg1_val, 0);

	err = bt_tbs_client_originate_call(&conn, BT_TBS_GTBS_INDEX, "tel:123");
	zexpect_equal(err, -EINVAL, "Unexpected return value %d", err);
	zexpect_equal(bt_gatt_write_without_response_cb_fake.call_count, 0U);
}
