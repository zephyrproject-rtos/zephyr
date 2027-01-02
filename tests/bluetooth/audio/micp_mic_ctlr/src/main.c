/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/audio/aics.h>
#include <zephyr/bluetooth/audio/micp.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/fff.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "audio/aics_internal.h"
#include "conn.h"

/* Attribute handles on the server. The MICS has its declaration and, in one of the tests, an
 * included AICS right after it. The client does not depend on the values themselves.
 */
#define MICS_HANDLE         0x0010U
#define MICS_INCLUDE_HANDLE (MICS_HANDLE + 1U)
#define AICS_START_HANDLE   0x0020U
#define AICS_END_HANDLE     0x002FU

DEFINE_FFF_GLOBALS;

FAKE_VALUE_FUNC(int, bt_gatt_discover, struct bt_conn *, struct bt_gatt_discover_params *);
FAKE_VALUE_FUNC(int, bt_gatt_subscribe, struct bt_conn *, struct bt_gatt_subscribe_params *);
FAKE_VALUE_FUNC(int, bt_gatt_read, struct bt_conn *, struct bt_gatt_read_params *);
FAKE_VALUE_FUNC(int, bt_gatt_write, struct bt_conn *, struct bt_gatt_write_params *);

FAKE_VALUE_FUNC(struct bt_aics *, bt_aics_client_free_instance_get);
FAKE_VALUE_FUNC(int, bt_aics_client_free_instance, struct bt_aics *);
FAKE_VOID_FUNC(bt_aics_client_cb_register, struct bt_aics *, struct bt_aics_cb *);
FAKE_VALUE_FUNC(int, bt_aics_discover, struct bt_conn *, struct bt_aics *,
		const struct bt_aics_discover_param *);

FAKE_VOID_FUNC(discover_cb, struct bt_micp_mic_ctlr *, int, uint8_t);

#define FFF_FAKES_LIST(FAKE)                                                                       \
	FAKE(bt_gatt_discover)                                                                     \
	FAKE(bt_gatt_subscribe)                                                                    \
	FAKE(bt_gatt_read)                                                                         \
	FAKE(bt_gatt_write)                                                                        \
	FAKE(bt_aics_client_free_instance_get)                                                     \
	FAKE(bt_aics_client_free_instance)                                                         \
	FAKE(bt_aics_client_cb_register)                                                           \
	FAKE(bt_aics_discover)                                                                     \
	FAKE(discover_cb)

static struct bt_conn conn;

/* The AICS callbacks of the client under test */
static struct bt_aics_cb *aics_cb;

static void aics_cb_register(struct bt_aics *inst, struct bt_aics_cb *cb)
{
	ARG_UNUSED(inst);

	aics_cb = cb;
}

static void *micp_mic_ctlr_test_suite_setup(void)
{
	static struct bt_micp_mic_ctlr_cb cb = {
		.discover = discover_cb,
	};
	const int err = bt_micp_mic_ctlr_cb_register(&cb);

	/* The callbacks are still registered when ztest repeats the suite */
	zassert_true(err == 0 || err == -EALREADY, "Unexpected return value %d", err);

	return NULL;
}

static void micp_mic_ctlr_test_suite_before(void *f)
{
	static struct bt_aics aics;

	ARG_UNUSED(f);

	FFF_FAKES_LIST(RESET_FAKE);
	FFF_RESET_HISTORY();

	/* The client takes its only AICS instance, and registers its callbacks for it, in the
	 * first discovery, and keeps both.
	 */
	bt_aics_client_free_instance_get_fake.return_val = &aics;
	bt_aics_client_cb_register_fake.custom_fake = aics_cb_register;

	(void)memset(&conn, 0, sizeof(conn));
	mock_bt_conn_connected(&conn, BT_CONN_TYPE_LE, BT_HCI_ERR_SUCCESS);
}

static void micp_mic_ctlr_test_suite_after(void *f)
{
	ARG_UNUSED(f);

	mock_bt_conn_disconnected(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

ZTEST_SUITE(micp_mic_ctlr_test_suite, NULL, micp_mic_ctlr_test_suite_setup,
	    micp_mic_ctlr_test_suite_before, micp_mic_ctlr_test_suite_after, NULL);

/* bt_micp_mic_ctlr_discover() discovers the server in steps, each with a bt_gatt_discover() of its
 * own: the MICS, its characteristics and its includes. The client starts a step when the previous
 * one ends. bt_gatt_discover() is a fake here, so the functions below give the client the result of
 * the step that it has started last.
 */
static void start_discovery(void)
{
	struct bt_micp_mic_ctlr *mic_ctlr;
	int err;

	err = bt_micp_mic_ctlr_discover(&conn, &mic_ctlr);
	zassert_equal(err, 0, "Unexpected return value %d", err);
}

static struct bt_gatt_discover_params *current_step(uint8_t type)
{
	struct bt_gatt_discover_params *params = bt_gatt_discover_fake.arg1_val;

	zassert_equal(params->type, type, "Unexpected discovery type %u", params->type);

	return params;
}

static void mics_found(uint16_t end_handle)
{
	struct bt_gatt_discover_params *params = current_step(BT_GATT_DISCOVER_PRIMARY);
	struct bt_gatt_service_val service = {
		.uuid = BT_UUID_MICS,
		.end_handle = end_handle,
	};
	const struct bt_gatt_attr attr = {
		.uuid = BT_UUID_GATT_PRIMARY,
		.handle = MICS_HANDLE,
		.user_data = &service,
	};

	zassert_equal(params->func(&conn, &attr, params), BT_GATT_ITER_STOP);
}

static void no_chrcs_found(void)
{
	struct bt_gatt_discover_params *params = current_step(BT_GATT_DISCOVER_CHARACTERISTIC);

	zassert_equal(params->func(&conn, NULL, params), BT_GATT_ITER_STOP);
}

static void aics_include_found(void)
{
	struct bt_gatt_discover_params *params = current_step(BT_GATT_DISCOVER_INCLUDE);
	struct bt_gatt_include include = {
		.uuid = BT_UUID_AICS,
		.start_handle = AICS_START_HANDLE,
		.end_handle = AICS_END_HANDLE,
	};
	const struct bt_gatt_attr attr = {
		.uuid = BT_UUID_GATT_INCLUDE,
		.handle = MICS_INCLUDE_HANDLE,
		.user_data = &include,
	};

	zassert_equal(params->func(&conn, &attr, params), BT_GATT_ITER_STOP);
}

/* A MICS that ends at its own declaration has no characteristics, which makes it invalid */
static ZTEST(micp_mic_ctlr_test_suite, test_discover_no_chrcs)
{
	start_discovery();
	mics_found(MICS_HANDLE);

	zexpect_equal(discover_cb_fake.call_count, 1U);
	zexpect_equal(discover_cb_fake.arg1_val, -EBADMSG);

	/* The client has not started to discover characteristics, as no handles are left for it */
	zexpect_equal(bt_gatt_discover_fake.call_count, 1U);
}

/* A MICS with only an include is invalid too, but the client does not check that. This tests that
 * it does not look for more includes after the end of the service.
 */
static ZTEST(micp_mic_ctlr_test_suite, test_discover_include_is_last_attribute)
{
	start_discovery();
	mics_found(MICS_INCLUDE_HANDLE);
	no_chrcs_found();
	aics_include_found();

	/* The client discovers the included AICS before it goes on in the MICS */
	zassert_equal(bt_aics_discover_fake.call_count, 1U);
	zassert_equal(discover_cb_fake.call_count, 0U);
	aics_cb->discover(bt_aics_discover_fake.arg1_val, 0);

	/* Nothing is left to discover: the steps were the MICS, characteristics and includes */
	zexpect_equal(bt_gatt_discover_fake.call_count, 3U);
	zexpect_equal(discover_cb_fake.call_count, 1U);
}
