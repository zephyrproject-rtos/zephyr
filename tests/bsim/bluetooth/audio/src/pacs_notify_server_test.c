/*
 * Copyright (c) 2023 Demant A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/lc3.h>
#include <zephyr/bluetooth/audio/pacs.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_core.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

#include "bstests.h"
#include "common.h"

LOG_MODULE_REGISTER(pacs_notify_server_test, LOG_LEVEL_DBG);

extern enum bst_result_t bst_result;

extern void bt_conn_suspend_tx(bool suspend);

CREATE_FLAG(flag_att_tx_exhausted);

static int att_tx_fill_err;

static struct bt_audio_codec_cap lc3_codec_1 =
	BT_AUDIO_CODEC_CAP_LC3(BT_AUDIO_CODEC_CAP_FREQ_16KHZ | BT_AUDIO_CODEC_CAP_FREQ_24KHZ,
			   BT_AUDIO_CODEC_CAP_DURATION_10,
			   BT_AUDIO_CODEC_CAP_CHAN_COUNT_SUPPORT(1), 40u, 60u, 1u,
			   BT_AUDIO_CONTEXT_TYPE_ANY);
static struct bt_audio_codec_cap lc3_codec_2 =
	BT_AUDIO_CODEC_CAP_LC3(BT_AUDIO_CODEC_CAP_FREQ_16KHZ,
			   BT_AUDIO_CODEC_CAP_DURATION_10,
			   BT_AUDIO_CODEC_CAP_CHAN_COUNT_SUPPORT(1), 40u, 60u, 1u,
			   BT_AUDIO_CONTEXT_TYPE_ANY);
static struct bt_pacs_cap                    caps_1 = {
	.codec_cap = &lc3_codec_1,
};
static struct bt_pacs_cap                    caps_2 = {
	.codec_cap = &lc3_codec_2,
};
static struct bt_pacs_cap retry_caps[] = {
	{.codec_cap = &lc3_codec_1},
	{.codec_cap = &lc3_codec_1},
	{.codec_cap = &lc3_codec_1},
};

static bool is_peer_subscribed(struct bt_conn *conn)
{
	struct bt_gatt_attr *attr;
	uint8_t nbr_subscribed = 0U;

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_PACS_SNK);
	if (!attr) {
		LOG_DBG("No BT_UUID_PACS_SNK attribute found");
	}
	if (bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		nbr_subscribed++;
	}

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_PACS_SNK_LOC);
	if (!attr) {
		LOG_DBG("No BT_UUID_PACS_SNK_LOC attribute found");
	}
	if (bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		nbr_subscribed++;
	}

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_PACS_SRC);
	if (!attr) {
		LOG_DBG("No BT_UUID_PACS_SRC attribute found");
	}
	if (bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		nbr_subscribed++;
	}

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_PACS_SRC_LOC);
	if (!attr) {
		LOG_DBG("No BT_UUID_PACS_SRC_LOC attribute found");
	}
	if (bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		nbr_subscribed++;
	}

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_PACS_AVAILABLE_CONTEXT);
	if (!attr) {
		LOG_DBG("No BT_UUID_PACS_AVAILABLE_CONTEXT attribute found");
	}
	if (bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		nbr_subscribed++;
	}

	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_PACS_SUPPORTED_CONTEXT);
	if (!attr) {
		LOG_DBG("No BT_UUID_PACS_SUPPORTED_CONTEXT attribute found");
	}
	if (bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		nbr_subscribed++;
	}

	if (nbr_subscribed != 6U) {
		return false;
	}

	return true;
}

static void trigger_notifications(void)
{
	static enum bt_audio_context available = BT_AUDIO_CONTEXT_TYPE_ANY;
	static enum bt_audio_context supported = BT_AUDIO_CONTEXT_TYPE_ANY;
	static int i;
	int err;
	struct bt_pacs_cap *caps;
	enum bt_audio_location snk_loc;
	enum bt_audio_location src_loc;

	LOG_DBG("Triggering Notifications");

	if (i) {
		caps = &caps_1;
		snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT;
		src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT;
		i = 0;
	} else {
		caps = &caps_2;
		snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT;
		src_loc = BT_AUDIO_LOCATION_FRONT_LEFT;
		i++;
	}

	LOG_DBG("Changing Sink PACs");
	err = bt_pacs_cap_register(BT_AUDIO_DIR_SINK, caps);
	if (err != 0) {
		FAIL("Failed to register sink PAC (err %d)\n", err);
		return;
	}

	err = bt_pacs_cap_register(BT_AUDIO_DIR_SOURCE, caps);
	if (err != 0) {
		FAIL("Failed to register source PAC (err %d)\n", err);
		return;
	}

	LOG_DBG("Changing Sink Location");
	err = bt_pacs_set_location(BT_AUDIO_DIR_SINK, snk_loc);
	if (err != 0) {
		LOG_DBG("Failed to set device sink location");
	}

	LOG_DBG("Changing Source Location");
	err = bt_pacs_set_location(BT_AUDIO_DIR_SOURCE, src_loc);
	if (err != 0) {
		LOG_DBG("Failed to set device source location");
	}

	LOG_DBG("Changing Supported Contexts Location");
	supported = supported ^ BT_AUDIO_CONTEXT_TYPE_MEDIA;
	err = bt_pacs_set_supported_contexts(BT_AUDIO_DIR_SINK, supported);
	if (err != 0) {
		FAIL("Failed to set supported contexts (err %d)\n", err);
		return;
	}

	LOG_DBG("Changing Available Contexts");
	available = available ^ BT_AUDIO_CONTEXT_TYPE_MEDIA;
	err = bt_pacs_set_available_contexts(BT_AUDIO_DIR_SINK, available);
	if (err != 0) {
		FAIL("Failed to set available contexts (err %d)\n", err);
		return;
	}
}

static void test_main(void)
{
	int err;
	enum bt_audio_context available, available_for_conn;
	struct bt_le_ext_adv *ext_adv;
	const struct bt_pacs_register_param pacs_param = {
		.snk_pac = true,
		.snk_loc = true,
		.src_pac = true,
		.src_loc = true,
	};

	LOG_DBG("Enabling Bluetooth");
	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)", err);
		return;
	}

	err = bt_pacs_register(&pacs_param);
	if (err != 0) {
		FAIL("Could not register PACS (err %d)\n", err);
		return;
	}

	err = bt_pacs_set_supported_contexts(BT_AUDIO_DIR_SINK, BT_AUDIO_CONTEXT_TYPE_ANY);
	if (err != 0) {
		FAIL("Failed to set sink supported contexts (err %d)\n", err);
		return;
	}

	err = bt_pacs_set_supported_contexts(BT_AUDIO_DIR_SOURCE, BT_AUDIO_CONTEXT_TYPE_ANY);
	if (err != 0) {
		FAIL("Failed to set source supported contexts (err %d)\n", err);
		return;
	}

	err = bt_pacs_set_available_contexts(BT_AUDIO_DIR_SINK, BT_AUDIO_CONTEXT_TYPE_ANY);
	if (err != 0) {
		FAIL("Failed to set sink available contexts (err %d)\n", err);
		return;
	}

	err = bt_pacs_set_available_contexts(BT_AUDIO_DIR_SOURCE, BT_AUDIO_CONTEXT_TYPE_ANY);
	if (err != 0) {
		FAIL("Failed to set source available contexts (err %d)\n", err);
		return;
	}

	LOG_DBG("Registering PACS");
	err = bt_pacs_cap_register(BT_AUDIO_DIR_SINK, &caps_1);
	if (err != 0) {
		FAIL("Failed to register sink PAC (err %d)\n", err);
		return;
	}

	err = bt_pacs_cap_register(BT_AUDIO_DIR_SOURCE, &caps_1);
	if (err != 0) {
		FAIL("Failed to register source PAC (err %d)\n", err);
		return;
	}

	err = bt_pacs_set_location(BT_AUDIO_DIR_SINK, BT_AUDIO_LOCATION_FRONT_LEFT);
	if (err != 0) {
		LOG_DBG("Failed to set device sink location");
		return;
	}

	err = bt_pacs_set_location(BT_AUDIO_DIR_SOURCE, BT_AUDIO_LOCATION_FRONT_RIGHT);
	if (err != 0) {
		LOG_DBG("Failed to set device source location");
		return;
	}

	LOG_DBG("Start Advertising");
	setup_connectable_adv(&ext_adv);

	LOG_DBG("Waiting to be connected");
	WAIT_FOR_FLAG(flag_connected);
	LOG_DBG("Connected");
	LOG_DBG("Waiting to be subscribed");

	while (!is_peer_subscribed(default_conn)) {
		(void)k_sleep(K_MSEC(10U));
	}
	LOG_DBG("Subscribed");

	LOG_INF("Trigger changes while device is connected");
	trigger_notifications();

	/* Now wait for client to disconnect */
	LOG_DBG("Wait for client disconnect");
	WAIT_FOR_UNSET_FLAG(flag_connected);
	LOG_DBG("Client disconnected");

	LOG_INF("Trigger changes while device is disconnected");
	trigger_notifications();

	LOG_DBG("Start Advertising");
	err = bt_le_ext_adv_start(ext_adv, BT_LE_EXT_ADV_START_DEFAULT);
	if (err != 0) {
		FAIL("Failed to start advertising set (err %d)\n", err);

		err = bt_le_ext_adv_delete(ext_adv);
		if (err != 0) {
			FAIL("Failed to delete extended advertising set (err %d)\n", err);
		}

		return;
	}

	WAIT_FOR_FLAG(flag_connected);
	WAIT_FOR_UNSET_FLAG(flag_connected);
	LOG_DBG("Client disconnected");

	LOG_DBG("Start Advertising");
	err = bt_le_ext_adv_start(ext_adv, BT_LE_EXT_ADV_START_DEFAULT);
	if (err != 0) {
		FAIL("Failed to start advertising set (err %d)\n", err);

		err = bt_le_ext_adv_delete(ext_adv);
		if (err != 0) {
			FAIL("Failed to delete extended advertising set (err %d)\n", err);
		}

		return;
	}

	WAIT_FOR_FLAG(flag_connected);
	LOG_DBG("Connected");

	available = bt_pacs_get_available_contexts(BT_AUDIO_DIR_SINK);
	__ASSERT_NO_MSG(bt_pacs_get_available_contexts_for_conn(default_conn, BT_AUDIO_DIR_SINK) ==
			available);

	available_for_conn = BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED;

	LOG_INF("Override available contexts");
	err = bt_pacs_conn_set_available_contexts_for_conn(default_conn, BT_AUDIO_DIR_SINK,
							   &available_for_conn);
	__ASSERT_NO_MSG(err == 0);

	__ASSERT_NO_MSG(bt_pacs_get_available_contexts(BT_AUDIO_DIR_SINK) == available);
	__ASSERT_NO_MSG(bt_pacs_get_available_contexts_for_conn(default_conn, BT_AUDIO_DIR_SINK) ==
			available_for_conn);

	WAIT_FOR_UNSET_FLAG(flag_connected);
	LOG_DBG("Client disconnected");

	LOG_DBG("Start Advertising");
	err = bt_le_ext_adv_start(ext_adv, BT_LE_EXT_ADV_START_DEFAULT);
	if (err != 0) {
		FAIL("Failed to start advertising set (err %d)\n", err);

		err = bt_le_ext_adv_delete(ext_adv);
		if (err != 0) {
			FAIL("Failed to delete extended advertising set (err %d)\n", err);
		}

		return;
	}

	WAIT_FOR_FLAG(flag_connected);
	LOG_DBG("Connected");

	__ASSERT_NO_MSG(bt_pacs_get_available_contexts(BT_AUDIO_DIR_SINK) == available);
	__ASSERT_NO_MSG(bt_pacs_get_available_contexts_for_conn(default_conn, BT_AUDIO_DIR_SINK) ==
			available);

	WAIT_FOR_UNSET_FLAG(flag_connected);

	PASS("PACS Notify Server passed\n");
}

static void att_tx_fill_handler(struct k_work *work)
{
	static const uint8_t data;

	ARG_UNUSED(work);

	for (int i = 0; i <= CONFIG_BT_ATT_TX_COUNT; i++) {
		att_tx_fill_err = bt_gatt_write_without_response(
			default_conn, BT_ATT_FIRST_ATTRIBUTE_HANDLE, &data, sizeof(data), false);
		if (att_tx_fill_err != 0) {
			break;
		}
	}

	SET_FLAG(flag_att_tx_exhausted);
}

static K_WORK_DEFINE(att_tx_fill_work, att_tx_fill_handler);

static void count_snk_pac_subscriber(struct bt_conn *conn, void *data)
{
	const struct bt_gatt_attr *attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_PACS_SNK);
	size_t *count = data;

	if (bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		(*count)++;
	}
}

static size_t snk_pac_subscriber_count(void)
{
	size_t count = 0U;

	bt_conn_foreach(BT_CONN_TYPE_LE, count_snk_pac_subscriber, &count);

	return count;
}

/* With TX suspended, the Sink PAC notifications for caps_1 to two clients wait in the Host. The
 * server disconnects the first client, which drops its notification. The second client must
 * receive its own, and then disconnects.
 *
 * After the first client has connected again, with TX suspended, the ATT TX buffers are filled so
 * that the Sink PAC notification for caps_2 fails with -ENOMEM. retry_caps make that PAC longer
 * than the ATT MTU allows, so it is truncated. TX is then resumed and the client must receive the
 * Sink PAC from a retry.
 */
static void test_main_retry(void)
{
	struct bt_le_ext_adv *ext_adv;
	const struct bt_pacs_register_param pacs_param = {
		.snk_pac = true,
		.snk_loc = true,
		.src_pac = true,
		.src_loc = true,
	};
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)", err);
		return;
	}

	err = bt_pacs_register(&pacs_param);
	if (err != 0) {
		FAIL("Could not register PACS (err %d)\n", err);
		return;
	}

	ARRAY_FOR_EACH_PTR(retry_caps, cap) {
		err = bt_pacs_cap_register(BT_AUDIO_DIR_SINK, cap);
		if (err != 0) {
			FAIL("Failed to register sink PAC (err %d)\n", err);
			return;
		}
	}

	setup_connectable_adv(&ext_adv);

	WAIT_FOR_FLAG(flag_connected);

	err = bt_le_ext_adv_start(ext_adv, BT_LE_EXT_ADV_START_DEFAULT);
	if (err != 0) {
		FAIL("Failed to start advertising set (err %d)\n", err);
		return;
	}

	WAIT_FOR_COND(snk_pac_subscriber_count() == 2U);

	bt_conn_suspend_tx(true);
	err = bt_pacs_cap_register(BT_AUDIO_DIR_SINK, &caps_1);
	if (err != 0) {
		FAIL("Failed to register sink PAC (err %d)\n", err);
		return;
	}

	/* PACS notifies from the system workqueue: let it run before disconnecting */
	k_yield();

	err = bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err != 0) {
		FAIL("Failed to disconnect (err %d)\n", err);
		return;
	}

	WAIT_FOR_UNSET_FLAG(flag_connected);
	bt_conn_suspend_tx(false);

	/* PACS notifies again when the first client reconnects: wait for the second one first */
	WAIT_FOR_COND(snk_pac_subscriber_count() == 0U);

	err = bt_le_ext_adv_start(ext_adv, BT_LE_EXT_ADV_START_DEFAULT);
	if (err != 0) {
		FAIL("Failed to start advertising set (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);
	WAIT_FOR_COND(security_level >= BT_SECURITY_L2);

	bt_conn_suspend_tx(true);
	err = k_work_submit(&att_tx_fill_work);
	if (err < 0) {
		FAIL("Failed to submit ATT TX fill work (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_att_tx_exhausted);
	if (att_tx_fill_err != -ENOMEM) {
		FAIL("ATT TX buffers not exhausted (err %d)\n", att_tx_fill_err);
		return;
	}

	err = bt_pacs_cap_register(BT_AUDIO_DIR_SINK, &caps_2);
	if (err != 0) {
		FAIL("Failed to register sink PAC (err %d)\n", err);
		return;
	}

	bt_conn_suspend_tx(false);

	WAIT_FOR_UNSET_FLAG(flag_connected);

	PASS("PACS Notify Retry Server passed\n");
}

static const struct bst_test_instance test_pacs_notify_server[] = {
	{
		.test_id = "pacs_notify_server",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main,
	},
	{
		.test_id = "pacs_notify_retry_server",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_retry,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_pacs_notify_server_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_pacs_notify_server);
}
