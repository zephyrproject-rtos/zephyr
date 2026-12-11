/*
 * Copyright (c) 2019 Bose Corporation
 * Copyright (c) 2021-2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/tbs.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>
#include <zephyr/toolchain.h>

#include "bstests.h"
#include "common.h"

LOG_MODULE_REGISTER(tbs_test);

#ifdef CONFIG_BT_TBS
extern enum bst_result_t bst_result;
static uint8_t g_call_index;

CREATE_FLAG(is_connected);
CREATE_FLAG(call_placed);
CREATE_FLAG(call_held);
CREATE_FLAG(call_terminated);
CREATE_FLAG(call_accepted);
CREATE_FLAG(call_retrieved);
CREATE_FLAG(call_joined);

static void tbs_hold_call_cb(struct bt_conn *conn, uint8_t call_index)
{
	ARG_UNUSED(conn);

	if (call_index == g_call_index) {
		SET_FLAG(call_held);
	}
}

static bool tbs_originate_call_cb(struct bt_conn *conn, uint8_t call_index,
				  const char *caller_id)
{
	ARG_UNUSED(conn);

	LOG_INF("Placing call to remote with id %u to %s", call_index, caller_id);
	g_call_index = call_index;
	SET_FLAG(call_placed);
	return true;
}

static bool tbs_authorize_cb(struct bt_conn *conn)
{
	return conn == default_conn;
}

static void tbs_terminate_call_cb(struct bt_conn *conn, uint8_t call_index,
				  uint8_t reason)
{
	ARG_UNUSED(conn);

	LOG_INF("Terminating call with id %u reason: %u", call_index, reason);
	SET_FLAG(call_terminated);
	UNSET_FLAG(call_placed);
}

static void tbs_accept_call_cb(struct bt_conn *conn, uint8_t call_index)
{
	ARG_UNUSED(conn);

	LOG_INF("Accepting call with index %u", call_index);
	SET_FLAG(call_accepted);
}

static void tbs_retrieve_call_cb(struct bt_conn *conn, uint8_t call_index)
{
	ARG_UNUSED(conn);

	LOG_INF("Retrieve call with index %u", call_index);
	SET_FLAG(call_retrieved);
}

static void tbs_join_calls_cb(struct bt_conn *conn,
			      uint8_t call_index_count,
			      const uint8_t *call_indexes)
{
	ARG_UNUSED(conn);

	for (size_t i = 0U; i < call_index_count; i++) {
		LOG_INF("Call index: %u joined", call_indexes[i]);
	}
	SET_FLAG(call_joined);
}

static struct bt_tbs_cb tbs_cbs = {
	.originate_call = tbs_originate_call_cb,
	.terminate_call = tbs_terminate_call_cb,
	.hold_call = tbs_hold_call_cb,
	.accept_call = tbs_accept_call_cb,
	.retrieve_call = tbs_retrieve_call_cb,
	.join_calls = tbs_join_calls_cb,
	.authorize = tbs_authorize_cb,
};

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0) {
		FAIL("Failed to connect to %s (%u)\n", bt_conn_dst_str(conn), err);
		return;
	}

	LOG_INF("Connected to %s", bt_conn_dst_str(conn));

	default_conn = bt_conn_ref(conn);
	SET_FLAG(is_connected);
}

static struct bt_conn_cb conn_callbacks = {
	.connected = connected,
	.disconnected = disconnected,
};

static int test_provider_name(uint8_t bearer_index)
{
	int err;

	LOG_DBG("%s", __func__);
	err = bt_tbs_set_bearer_provider_name(bearer_index, "BabblesimTBS");
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not set bearer provider name: %d\n", err);
		return err;
	}

	LOG_INF("Set bearer provider name test success");

	return err;
}

static int test_set_signal_strength(uint8_t bearer_index)
{
	int err;

	LOG_DBG("%s", __func__);
	err = bt_tbs_set_signal_strength(bearer_index, 6);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not set bearer provider name: %d\n", err);
		return err;
	}

	LOG_INF("Set signal strength test success");

	return err;
}

static int test_set_bearer_technology(uint8_t bearer_index)
{
	int err;

	LOG_DBG("%s", __func__);
	err = bt_tbs_set_bearer_technology(bearer_index, BT_BEARER_TECH_GSM);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not set bearer technology: %d\n", err);
		return err;
	}

	LOG_INF("Set bearer technology test success");

	return err;
}

static int test_set_status_flags(uint8_t bearer_index)
{
	int err;

	LOG_DBG("%s", __func__);
	err = bt_tbs_set_status_flags(bearer_index, 3);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not set status flags: %d\n", err);
		return err;
	}

	LOG_INF("Set status flags test success");

	return err;
}

static int test_answer_terminate(uint8_t bearer_index)
{
	int err;

	LOG_DBG("%s", __func__);
	LOG_INF("Placing call");
	err = bt_tbs_originate(bearer_index, "tel:000000000001", &g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not originate call: %d\n", err);
		return err;
	}

	LOG_INF("Answering call");
	err = bt_tbs_remote_answer(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not remote answer: %d\n", err);
		return err;
	}

	LOG_INF("Terminating call");
	err = bt_tbs_terminate(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not terminate call: %d\n", err);
		return err;
	}

	LOG_INF("Test answer & terminate successful");

	return err;
}

static int test_hold_retrieve(uint8_t bearer_index)
{
	int err;

	LOG_DBG("%s", __func__);
	err = bt_tbs_originate(bearer_index, "tel:000000000001", &g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not originate call: %d\n", err);
		return err;
	}

	err = bt_tbs_remote_answer(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not remote answer: %d\n", err);
		return err;
	}

	LOG_INF("Holding call");
	err = bt_tbs_hold(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not terminate call: %d\n", err);
		return err;
	}

	LOG_INF("Retrieving call");
	err = bt_tbs_retrieve(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not retrieve call: %d\n", err);
		return err;
	}

	LOG_INF("Terminating call");
	err = bt_tbs_terminate(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not terminate call: %d\n", err);
		return err;
	}

	LOG_INF("Hold & retrieve test successful");

	return err;
}

static int test_join(uint8_t bearer_index)
{
	int err;
	uint8_t call_indexes[2];

	LOG_DBG("%s", __func__);
	LOG_INF("Placing first call");
	err = bt_tbs_originate(bearer_index, "tel:000000000001", &g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not originate first call: %d\n", err);
		return err;
	}

	LOG_INF("Answering first call");
	err = bt_tbs_remote_answer(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not answer first call: %d\n", err);
		return err;
	}
	LOG_INF("First call answered");

	call_indexes[0] = (uint8_t)g_call_index;

	LOG_INF("Placing second call");
	err = bt_tbs_originate(bearer_index, "tel:000000000002", &g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not originate second call: %d\n", err);
		return err;
	}

	LOG_INF("Answering second call");
	err = bt_tbs_remote_answer(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not answer second call: %d\n", err);
		return err;
	}
	LOG_INF("Second call answered");

	call_indexes[1] = (uint8_t)g_call_index;

	LOG_INF("Joining calls");
	err = bt_tbs_join(2, call_indexes);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not join calls: %d\n", err);
		return err;
	}

	err = bt_tbs_terminate(call_indexes[0]);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not terminate first call: %d\n", err);
		return err;
	}

	err = bt_tbs_terminate(call_indexes[1]);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Could not terminate second call: %d\n", err);
		return err;
	}

	LOG_INF("Join calls test successful");

	return err;
}

static void test_tbs_server_only(uint8_t bearer_index)
{
	test_answer_terminate(bearer_index);
	test_hold_retrieve(bearer_index);
	test_join(bearer_index);
	test_provider_name(bearer_index);
	test_set_signal_strength(bearer_index);
	test_set_bearer_technology(bearer_index);
	test_set_status_flags(bearer_index);
}

static void init(void)
{
	const struct bt_tbs_register_param gtbs_param = {
		.provider_name = "Generic TBS",
		.uci = "un000",
		.uri_schemes_supported = "skype",
		.gtbs = true,
		.authorization_required = false,
		.technology = BT_BEARER_TECH_3G,
		.optional_opcodes = BT_TBS_OPTIONAL_OPCODE_HOLD | BT_TBS_OPTIONAL_OPCODE_JOIN,
	};
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);

		return;
	}

	LOG_INF("Bluetooth initialized");

	err = bt_conn_cb_register(&conn_callbacks);
	if (err != 0) {
		FAIL("Failed to register conn CBs (err %d)\n", err);

		return;
	}

	err = bt_le_scan_cb_register(&common_scan_cb);
	if (err != 0) {
		FAIL("Failed to register scan CBs (err %d)\n", err);

		return;
	}

	bt_tbs_register_cb(&tbs_cbs);

	err = bt_tbs_register_bearer(&gtbs_param);
	if (err < 0) {
		FAIL("Failed to register GTBS (err %d)\n", err);

		return;
	}

	LOG_INF("Registered GTBS");

	for (int i = 0; i < CONFIG_BT_TBS_BEARER_COUNT; i++) {
		char prov_name[22]; /* Enough to store "Telephone Bearer #255" */
		const struct bt_tbs_register_param tbs_param = {
			.provider_name = prov_name,
			.uci = "un000",
			.uri_schemes_supported = "tel,skype",
			.gtbs = false,
			.authorization_required = false,
			/* Set different technologies per bearer */
			.technology = (i % BT_BEARER_TECH_WCDMA) + 1,
			.optional_opcodes =
				BT_TBS_OPTIONAL_OPCODE_HOLD | BT_TBS_OPTIONAL_OPCODE_JOIN,
		};

		snprintf(prov_name, sizeof(prov_name), "Telephone Bearer #%d", i);

		err = bt_tbs_register_bearer(&tbs_param);
		if (err < 0) {
			FAIL("Failed to register TBS[%d]: %d", i, err);

			return;
		}

		LOG_INF("Registered TBS[%d] with index %u", i, (uint8_t)err);
	}
}

static void test_main(void)
{
	int err;

	init();

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	LOG_INF("Scanning successfully started");

	WAIT_FOR_COND(is_connected);

	WAIT_FOR_COND(call_placed);

	err = bt_tbs_remote_answer(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Remote could not answer call: %d\n", err);
		return;
	}
	LOG_INF("Remote answered %u", g_call_index);

	err = bt_tbs_remote_hold(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Remote could not hold call: %d\n", err);
	}
	LOG_INF("Remote held %u", g_call_index);

	WAIT_FOR_COND(call_held);

	err = bt_tbs_remote_retrieve(g_call_index);
	if (err != BT_TBS_RESULT_CODE_SUCCESS) {
		FAIL("Remote could not answer call: %d\n", err);
		return;
	}
	LOG_INF("Remote retrieved %u", g_call_index);

	PASS("TBS Passed\n");
}

static void tbs_test_server_only(void)
{
	init();

	test_tbs_server_only(0);
	test_tbs_server_only(BT_TBS_GTBS_INDEX);

	PASS("TBS server tests passed\n");
}

/* A GTBS that declares each characteristic twice, with different values for the ones that the
 * client test reads. The ones that can be notified are declared first with Notify and then
 * without. The client shall use the first declaration of each.
 */
#define REDECLARED_NOTIFY_CNT 11 /* Characteristics that the client subscribes to */

static const uint8_t redeclared_call_state[] = {0x01, BT_TBS_CALL_STATE_INCOMING, 0x00};
static const char redeclared_uci_first[] = REDECLARED_GTBS_UCI;
static const char redeclared_uci_second[] = "un002";
static const uint8_t redeclared_ccid_first = REDECLARED_GTBS_CCID;
static const uint8_t redeclared_ccid_second = REDECLARED_GTBS_CCID + 1U;
static atomic_t redeclared_subscribed_cnt;

static ssize_t redeclared_read_call_state(struct bt_conn *conn, const struct bt_gatt_attr *attr,
					  void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, redeclared_call_state,
				 sizeof(redeclared_call_state));
}

static ssize_t redeclared_read_uci(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				   void *buf, uint16_t len, uint16_t offset)
{
	const char *uci = attr->user_data;

	return bt_gatt_attr_read(conn, attr, buf, len, offset, uci, strlen(uci));
}

static ssize_t redeclared_read_ccid(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				    void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data, sizeof(uint8_t));
}

static void redeclared_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);

	if (value == BT_GATT_CCC_NOTIFY) {
		(void)atomic_inc(&redeclared_subscribed_cnt);
	}
}

/* A characteristic that is only declared, as the client test neither reads nor writes it */
#define REDECLARED_CHRC(_uuid, _props)                                                             \
	BT_GATT_CHARACTERISTIC(_uuid, _props, BT_GATT_PERM_NONE, NULL, NULL, NULL)

#define REDECLARED_CCC                                                                             \
	BT_GATT_CCC(redeclared_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE)

/* Declare a characteristic first with Notify and then without */
#define REDECLARED_NOTIFY_CHRC(_uuid, _props)                                                      \
	REDECLARED_CHRC(_uuid, (_props) | BT_GATT_CHRC_NOTIFY), REDECLARED_CCC,                    \
		REDECLARED_CHRC(_uuid, _props)

static struct bt_gatt_attr redeclared_gtbs_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_GTBS),
	BT_GATT_CHARACTERISTIC(BT_UUID_TBS_CALL_STATE, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ, redeclared_read_call_state, NULL, NULL),
	REDECLARED_CCC,
	BT_GATT_CHARACTERISTIC(BT_UUID_TBS_CALL_STATE, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       redeclared_read_call_state, NULL, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_TBS_UCI, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       redeclared_read_uci, NULL, (void *)redeclared_uci_first),
	BT_GATT_CHARACTERISTIC(BT_UUID_TBS_UCI, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       redeclared_read_uci, NULL, (void *)redeclared_uci_second),
	BT_GATT_CHARACTERISTIC(BT_UUID_CCID, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       redeclared_read_ccid, NULL, (void *)&redeclared_ccid_first),
	BT_GATT_CHARACTERISTIC(BT_UUID_CCID, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       redeclared_read_ccid, NULL, (void *)&redeclared_ccid_second),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_PROVIDER_NAME, BT_GATT_CHRC_READ),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_TECHNOLOGY, BT_GATT_CHRC_READ),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_SIGNAL_STRENGTH, BT_GATT_CHRC_READ),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_LIST_CURRENT_CALLS, BT_GATT_CHRC_READ),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_STATUS_FLAGS, BT_GATT_CHRC_READ),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_INCOMING_URI, BT_GATT_CHRC_READ),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_CALL_CONTROL_POINT,
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_TERMINATE_REASON, 0U),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_INCOMING_CALL, BT_GATT_CHRC_READ),
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_FRIENDLY_NAME, BT_GATT_CHRC_READ),
	/* The client does not subscribe to the URI list */
	REDECLARED_NOTIFY_CHRC(BT_UUID_TBS_URI_LIST, BT_GATT_CHRC_READ),
	REDECLARED_CHRC(BT_UUID_TBS_SIGNAL_INTERVAL, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE |
							     BT_GATT_CHRC_WRITE_WITHOUT_RESP),
	REDECLARED_CHRC(BT_UUID_TBS_SIGNAL_INTERVAL, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE |
							     BT_GATT_CHRC_WRITE_WITHOUT_RESP),
	REDECLARED_CHRC(BT_UUID_TBS_OPTIONAL_OPCODES, BT_GATT_CHRC_READ),
	REDECLARED_CHRC(BT_UUID_TBS_OPTIONAL_OPCODES, BT_GATT_CHRC_READ),
};

static struct bt_gatt_service redeclared_gtbs_svc = BT_GATT_SERVICE(redeclared_gtbs_attrs);

static void test_redeclared_chrc(void)
{
	struct bt_le_ext_adv *ext_adv;
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	err = bt_gatt_service_register(&redeclared_gtbs_svc);
	if (err != 0) {
		FAIL("Failed to register GTBS (err %d)\n", err);
		return;
	}

	setup_connectable_adv(&ext_adv);

	WAIT_FOR_FLAG(flag_connected);

	/* The client subscribes through the first declaration of each */
	WAIT_FOR_COND(atomic_get(&redeclared_subscribed_cnt) == REDECLARED_NOTIFY_CNT);

	err = bt_gatt_notify(default_conn, &redeclared_gtbs_attrs[1], redeclared_call_state,
			     sizeof(redeclared_call_state));
	if (err != 0) {
		FAIL("Failed to notify Call State (err %d)\n", err);
		return;
	}

	PASS("TBS server with repeated characteristic declarations passed\n");
}

static const struct bst_test_instance test_tbs[] = {
	{
		.test_id = "tbs_test_server_only",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = tbs_test_server_only
	},
	{
		.test_id = "tbs",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main
	},
	{
		.test_id = "tbs_redeclared_chrc",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_redeclared_chrc,
	},
	BSTEST_END_MARKER
};

struct bst_test_list *test_tbs_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_tbs);
}
#else
struct bst_test_list *test_tbs_install(struct bst_test_list *tests)
{
	return tests;
}

#endif /* CONFIG_BT_TBS */
