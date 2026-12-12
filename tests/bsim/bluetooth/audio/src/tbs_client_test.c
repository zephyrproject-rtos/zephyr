/*
 * Copyright (c) 2019 Bose Corporation
 * Copyright (c) 2021-2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/tbs.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/logging/log.h>
#include <zephyr/toolchain.h>

#include "bstests.h"
#include "common.h"

LOG_MODULE_REGISTER(tbs_client_test);

#ifdef CONFIG_BT_TBS_CLIENT
static struct bt_conn_cb conn_callbacks;
extern enum bst_result_t bst_result;

static volatile uint8_t call_state;
static volatile uint8_t call_index;
static volatile uint8_t tbs_count;

CREATE_FLAG(bt_init);
CREATE_FLAG(is_connected);
CREATE_FLAG(discovery_complete);
CREATE_FLAG(is_gtbs_found);
CREATE_FLAG(read_complete);
CREATE_FLAG(call_placed);
CREATE_FLAG(call_terminated);
CREATE_FLAG(provider_name);
CREATE_FLAG(ccid_read_flag);
CREATE_FLAG(signal_strength);
CREATE_FLAG(flag_technology);
CREATE_FLAG(status_flags);
CREATE_FLAG(signal_interval);
CREATE_FLAG(call_accepted);
CREATE_FLAG(bearer_uci);
CREATE_FLAG(uri_list);
CREATE_FLAG(current_calls);
CREATE_FLAG(uri_inc);
CREATE_FLAG(term_reason);
CREATE_FLAG(disconnecting);

static void tbs_client_call_states_cb(struct bt_conn *conn, int err,
				      uint8_t index, uint8_t call_count,
				      const struct bt_tbs_client_call_state *call_states)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(call_count);

	if (index != 0) {
		return;
	}

	LOG_DBG("Index %u", index);
	if (err != 0) {
		FAIL("Call could not read call states (%d)\n", err);
		return;
	}

	call_index = call_states[0].index;
	call_state = call_states[0].state;
	LOG_INF("call index %u - state %u", call_index, call_state);
}

static void tbs_client_read_bearer_provider_name(struct bt_conn *conn, int err,
						 uint8_t index,
						 const char *value)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Call could not read bearer name (%d)\n", err);
		return;
	}

	LOG_DBG("Index %u", index);
	LOG_DBG("Bearer name pointer: %p", value);
	LOG_DBG("Bearer name: %s", value);
	read_complete = true;
	SET_FLAG(provider_name);
}

static void tbs_client_discover_cb(struct bt_conn *conn, int err,
				   uint8_t count, bool gtbs_found)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(gtbs_found);

	LOG_DBG("");

	if (err != 0) {
		if (TEST_FLAG(disconnecting)) {
			/* A discovery that the disconnection ends may fail */
			LOG_DBG("Discovery ended by the disconnection (%d)", err);
			return;
		}

		FAIL("TBS_CLIENT could not be discovered (%d)\n", err);
		return;
	}

	tbs_count = count;
	is_gtbs_found = true;
	discovery_complete = true;
}

static void tbs_client_read_ccid_cb(struct bt_conn *conn, int err,
				    uint8_t inst_index, uint32_t value)
{
	struct bt_tbs_instance *inst;

	if (err != 0) {
		FAIL("Failed to read CCID on index %u: %d", inst_index, err);
		return;
	}

	if (value > UINT8_MAX) {
		FAIL("Invalid CCID on index %u: %u", inst_index, value);
		return;
	}

	LOG_INF("Read CCID %u on index %u", value, inst_index);

	inst = bt_tbs_client_get_by_ccid(conn, (uint8_t)value);
	if (inst == NULL) {
		FAIL("Could not get instance by CCID: %u", value);
		return;
	}

	SET_FLAG(ccid_read_flag);
}

static void tbs_client_originate_call_cb(struct bt_conn *conn, int err,
					 uint8_t inst_index,
					 uint8_t call_index)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(err);
	ARG_UNUSED(inst_index);

	LOG_DBG("%u:", call_index);
	call_placed = true;
}

static void tbs_client_hold_call_cb(struct bt_conn *conn, int err,
				    uint8_t inst_index,
				    uint8_t call_index)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Client hold call error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u Call index: %u", inst_index, call_index);
}

static void tbs_client_retrieve_call_cb(struct bt_conn *conn, int err,
				    uint8_t inst_index,
				    uint8_t call_index)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Client retrieve call error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u Call index: %u", inst_index, call_index);
}

static void tbs_client_technology_cb(struct bt_conn *conn, int err, uint8_t inst_index,
				     enum bt_bearer_tech technology)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Client bearer technology error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u Technology: %d", inst_index, technology);

	SET_FLAG(flag_technology);
}

static void tbs_client_signal_strength_cb(struct bt_conn *conn, int err,
					  uint8_t inst_index,
					  uint32_t value)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Client signal strength error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u, Strength: %u", inst_index, value);

	SET_FLAG(signal_strength);
}

static void tbs_client_signal_interval_cb(struct bt_conn *conn, int err,
					  uint8_t inst_index,
					  uint32_t value)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Client signal interval error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u Interval: %u", inst_index, value);

	SET_FLAG(signal_interval);
}

static void tbs_client_status_flags_cb(struct bt_conn *conn, int err,
				       uint8_t inst_index,
				       uint32_t value)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Status flags error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u Flags: %u", inst_index, value);

	SET_FLAG(status_flags);
}

static void tbs_client_terminate_call_cb(struct bt_conn *conn, int err,
					 uint8_t inst_index, uint8_t call_index)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Terminate call error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u Call index: %u", inst_index, call_index);

	SET_FLAG(call_terminated);
}

static void tbs_client_accept_call_cb(struct bt_conn *conn, int err,
				      uint8_t inst_index, uint8_t call_index)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Accept call error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u Call index: %u", inst_index, call_index);

	SET_FLAG(call_accepted);
}

static void tbs_client_bearer_uci_cb(struct bt_conn *conn, int err,
				     uint8_t inst_index,
				     const char *value)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Bearer UCI error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u UCI: %s", inst_index, value);

	SET_FLAG(bearer_uci);
}

static void tbs_client_uri_list_cb(struct bt_conn *conn, int err,
				    uint8_t inst_index, const char *value)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("URI list error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u URI list: %s", inst_index, value);

	SET_FLAG(uri_list);
}

static void tbs_client_current_calls_cb(struct bt_conn *conn, int err,
					uint8_t inst_index,
					uint8_t call_count,
					const struct bt_tbs_client_call *calls)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(calls);

	if (err != 0) {
		FAIL("Current calls error: (%d)\n", err);
		return;
	}

	LOG_DBG("Instance: %u Call count: %u", inst_index, call_count);

	SET_FLAG(current_calls);
}

static void tbs_client_call_uri_cb(struct bt_conn *conn, int err,
				   uint8_t inst_index,
				   const char *value)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Incoming URI error: (%d)\n", err);
		return;
	}

	LOG_INF("Incoming URI callback");
	LOG_DBG("Instance: %u URI: %s", inst_index, value);

	SET_FLAG(uri_inc);
}

static void tbs_client_term_reason_cb(struct bt_conn *conn,
				      int err, uint8_t inst_index,
				      uint8_t call_index,
				      uint8_t reason)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(err);
	ARG_UNUSED(call_index);

	LOG_DBG("Instance: %u Reason: %u", inst_index, reason);

	SET_FLAG(term_reason);
}

static struct bt_tbs_client_cb tbs_client_cbs = {
	.discover = tbs_client_discover_cb,
	.originate_call = tbs_client_originate_call_cb,
	.terminate_call = tbs_client_terminate_call_cb,
	.hold_call = tbs_client_hold_call_cb,
	.accept_call = tbs_client_accept_call_cb,
	.retrieve_call = tbs_client_retrieve_call_cb,
	.bearer_provider_name = tbs_client_read_bearer_provider_name,
	.bearer_uci = tbs_client_bearer_uci_cb,
	.technology = tbs_client_technology_cb,
	.uri_list = tbs_client_uri_list_cb,
	.signal_strength = tbs_client_signal_strength_cb,
	.signal_interval = tbs_client_signal_interval_cb,
	.current_calls = tbs_client_current_calls_cb,
	.ccid = tbs_client_read_ccid_cb,
	.status_flags = tbs_client_status_flags_cb,
	.call_uri = tbs_client_call_uri_cb,
	.call_state = tbs_client_call_states_cb,
	.termination_reason = tbs_client_term_reason_cb
};

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0) {
		bt_conn_unref(default_conn);
		FAIL("Failed to connect to %s (%u)\n", bt_conn_dst_str(conn), err);
		return;
	}

	LOG_INF("Connected to %s", bt_conn_dst_str(conn));
	is_connected = true;
}

static void bt_ready(int err)
{
	if (err != 0) {
		FAIL("Bluetooth discover failed (err %d)\n", err);
		return;
	}

	bt_init = true;
}

static struct bt_conn_cb conn_callbacks = {
	.connected = connected,
	.disconnected = disconnected,
};

static void test_ccid(void)
{
	if (is_gtbs_found) {
		int err;

		UNSET_FLAG(ccid_read_flag);
		LOG_INF("Reading GTBS CCID");

		err = bt_tbs_client_read_ccid(default_conn, BT_TBS_GTBS_INDEX);
		if (err != 0) {
			FAIL("Read GTBS CCID failed (%d)\n", err);
			return;
		}

		WAIT_FOR_FLAG(ccid_read_flag);
	}

	for (uint8_t i = 0U; i < tbs_count; i++) {
		int err;

		UNSET_FLAG(ccid_read_flag);
		LOG_INF("Reading bearer CCID on index %u", i);

		err = bt_tbs_client_read_ccid(default_conn, i);
		if (err != 0) {
			FAIL("Read bearer CCID failed (%d)\n", err);
			return;
		}

		WAIT_FOR_FLAG(ccid_read_flag);
	}
}

static void test_signal_strength(uint8_t index)
{
	int err;

	UNSET_FLAG(signal_strength);

	LOG_DBG("");

	err = bt_tbs_client_read_signal_strength(default_conn, index);
	if (err != 0) {
		FAIL("Read signal strength failed (%d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(signal_strength);

	LOG_INF("Client read signal strength test success");
}

static void test_technology(uint8_t index)
{
	int err;

	UNSET_FLAG(flag_technology);

	LOG_DBG("");

	err = bt_tbs_client_read_technology(default_conn, index);
	if (err != 0) {
		FAIL("Read technology failed (%d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_technology);

	LOG_INF("Client read technology test success");
}

static void test_status_flags(uint8_t index)
{
	int err;

	UNSET_FLAG(status_flags);

	LOG_DBG("");

	err = bt_tbs_client_read_status_flags(default_conn, index);
	if (err != 0) {
		FAIL("Read status flags failed (%d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(status_flags);

	LOG_INF("Client read status flags test success");
}

static void test_signal_interval(uint8_t index)
{
	int err;

	UNSET_FLAG(signal_interval);

	LOG_DBG("");

	err = bt_tbs_client_read_signal_interval(default_conn, index);
	if (err != 0) {
		FAIL("Read signal interval failed (%d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(signal_interval);

	LOG_INF("Client signal interval test success");
}

static void discover_tbs(void)
{
	int err;

	discovery_complete = false;

	err = bt_tbs_client_discover(default_conn);
	if (err != 0) {
		FAIL("Failed to discover TBS: %d", err);
		return;
	}

	WAIT_FOR_COND(discovery_complete);
}

static void test_main(void)
{
	struct bt_le_ext_adv *ext_adv;
	bt_addr_le_t peer_addr;
	int err;
	int index = 0;

	err = bt_enable(bt_ready);

	if (err != 0) {
		FAIL("Bluetooth discover failed (err %d)\n", err);
		return;
	}

	bt_conn_cb_register(&conn_callbacks);

	err = bt_tbs_client_register_cb(&tbs_client_cbs);
	if (err != 0) {
		FAIL("Failed to register TBS client cbs (err %d)\n", err);
		return;
	}

	WAIT_FOR_COND(bt_init);

	LOG_INF("Audio Server: Bluetooth discovered");

	setup_connectable_adv(&ext_adv);

	LOG_INF("Advertising successfully started");

	WAIT_FOR_COND(is_connected);

	discover_tbs();
	discover_tbs(); /* test that we can discover twice */

	LOG_INF("GTBS %sfound", is_gtbs_found ? "" : "not ");

	LOG_INF("Placing call");
	err = bt_tbs_client_originate_call(default_conn, 0, "tel:123456789012");
	if (err != 0) {
		FAIL("Originate call failed (%d)\n", err);
	}

	/* Call transitions:
	 * 1) Dialing
	 * 2) Alerting
	 * 3) Active
	 * 4) Remotely Held
	 */
	LOG_INF("Waiting for remotely held");
	WAIT_FOR_COND(call_state == BT_TBS_CALL_STATE_REMOTELY_HELD);

	LOG_INF("Holding call");
	err = bt_tbs_client_hold_call(default_conn, index, call_index);
	if (err != 0) {
		FAIL("Hold call failed (%d)\n", err);
	}

	/* Call transitions:
	 * 1) Locally and remotely held
	 * 2) Locally held
	 */
	WAIT_FOR_COND(call_state == BT_TBS_CALL_STATE_LOCALLY_HELD);

	LOG_INF("Retrieving call");
	err = bt_tbs_client_retrieve_call(default_conn, index, call_index);
	if (err != 0) {
		FAIL("Retrieve call failed (%d)\n", err);
	}

	WAIT_FOR_COND(call_state == BT_TBS_CALL_STATE_ACTIVE);

	LOG_INF("Reading bearer provider name");
	UNSET_FLAG(provider_name);
	err = bt_tbs_client_read_bearer_provider_name(default_conn, index);
	if (err != 0) {
		FAIL("Read bearer provider name failed (%d)\n", err);
	}

	test_ccid();
	WAIT_FOR_COND(read_complete);

	test_signal_strength(index);
	test_technology(index);
	test_status_flags(index);
	test_signal_interval(index);

	/* Discover again, and check that the subscriptions still work: terminating the call makes
	 * the server notify the Termination Reason
	 */
	discover_tbs();

	LOG_INF("Terminating call");
	UNSET_FLAG(term_reason);
	err = bt_tbs_client_terminate_call(default_conn, index, call_index);
	if (err != 0) {
		FAIL("Terminate call failed (%d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(term_reason);

	/* Discover again, end the connection before the discovery completes, and unpair the peer.
	 * This is a regression check for the crash caused by clearing the subscribe parameters on
	 * rediscovery: the interrupted rediscovery left a subscription with a NULL notify callback
	 * on the bonded peer's GATT subscription list, and bt_unpair() called it.
	 */
	bt_addr_le_copy(&peer_addr, bt_conn_get_dst(default_conn));

	LOG_INF("Disconnecting during discovery");
	SET_FLAG(disconnecting);
	UNSET_FLAG(flag_disconnected);
	err = bt_tbs_client_discover(default_conn);
	if (err != 0) {
		FAIL("Failed to discover TBS: %d", err);
		return;
	}

	err = bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err != 0) {
		FAIL("Failed to disconnect (%d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_disconnected);

	err = bt_unpair(BT_ID_DEFAULT, &peer_addr);
	if (err != 0) {
		FAIL("Failed to unpair (%d)\n", err);
		return;
	}

	PASS("TBS_CLIENT Passed\n");
}

CREATE_FLAG(flag_redeclared_discovered);
CREATE_FLAG(flag_redeclared_call_state);
CREATE_FLAG(flag_redeclared_uci);

static void redeclared_discover_cb(struct bt_conn *conn, int err, uint8_t count, bool gtbs_found)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(count);

	if (err != 0 || !gtbs_found) {
		FAIL("TBS discovery failed (err %d, GTBS %sfound)\n", err,
		     gtbs_found ? "" : "not ");
		return;
	}

	SET_FLAG(flag_redeclared_discovered);
}

static void redeclared_call_states_cb(struct bt_conn *conn, int err, uint8_t inst_index,
				      uint8_t call_count,
				      const struct bt_tbs_client_call_state *call_states)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(inst_index);

	if (err != 0 || call_count != 1U || call_states[0].index != 1U ||
	    call_states[0].state != BT_TBS_CALL_STATE_INCOMING) {
		FAIL("Unexpected call states (err %d, count %u)\n", err, call_count);
		return;
	}

	SET_FLAG(flag_redeclared_call_state);
}

static void redeclared_bearer_uci_cb(struct bt_conn *conn, int err, uint8_t inst_index,
				     const char *value)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(inst_index);

	/* The value of the first declaration */
	if (err != 0 || value == NULL || strcmp(value, REDECLARED_GTBS_UCI) != 0) {
		FAIL("Unexpected Bearer UCI (err %d, %s)\n", err, value != NULL ? value : "NULL");
		return;
	}

	SET_FLAG(flag_redeclared_uci);
}

static struct bt_tbs_client_cb redeclared_cbs = {
	.discover = redeclared_discover_cb,
	.call_state = redeclared_call_states_cb,
	.bearer_uci = redeclared_bearer_uci_cb,
};

/* The server declares each characteristic twice in its GTBS. Check that the discovery completes,
 * that the client reads the CCID and the Bearer UCI of the first declarations, and that a Call
 * State notification arrives through the subscription made for the first declaration. The server
 * test checks the subscriptions.
 */
static void test_redeclared_chrc(void)
{
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	err = bt_tbs_client_register_cb(&redeclared_cbs);
	if (err != 0) {
		FAIL("Failed to register TBS client callbacks (err %d)\n", err);
		return;
	}

	bt_le_scan_cb_register(&common_scan_cb);
	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Could not start scanning (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);

	err = bt_tbs_client_discover(default_conn);
	if (err != 0) {
		FAIL("Failed to discover TBS (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_redeclared_discovered);

	if (bt_tbs_client_get_by_ccid(default_conn, REDECLARED_GTBS_CCID) == NULL) {
		FAIL("No bearer with the CCID of the first declaration\n");
		return;
	}

	WAIT_FOR_FLAG(flag_redeclared_call_state);

	err = bt_tbs_client_read_bearer_uci(default_conn, BT_TBS_GTBS_INDEX);
	if (err != 0) {
		FAIL("Failed to read Bearer UCI (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_redeclared_uci);

	PASS("TBS client with repeated characteristic declarations passed\n");
}

static const struct bst_test_instance test_tbs_client[] = {
	{
		.test_id = "tbs_client",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main
	},
	{
		.test_id = "tbs_client_redeclared_chrc",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_redeclared_chrc,
	},
	BSTEST_END_MARKER
};

struct bst_test_list *test_tbs_client_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_tbs_client);
}

#else
struct bst_test_list *test_tbs_client_install(struct bst_test_list *tests)
{
	return tests;
}

#endif /* CONFIG_BT_TBS_CLIENT */
