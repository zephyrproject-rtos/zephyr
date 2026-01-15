/*
 * Copyright (c) 2024-2025 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_core.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"
#include "bstests.h"
#include "common.h"
#include "iso_tx.h"

LOG_MODULE_REGISTER(bis_broadcaster, LOG_LEVEL_INF);

#define LATENCY_MS 10U /* 10ms */

extern enum bst_result_t bst_result;
static struct bt_iso_chan iso_chans[CONFIG_BT_ISO_MAX_CHAN];
static struct bt_iso_chan *default_chan = &iso_chans[0];

static struct bt_iso_chan_io_qos iso_tx = {
	.sdu = 0U,
	.phy = BT_GAP_LE_PHY_2M,
	.rtn = 1,
};

static struct bt_iso_chan_qos iso_qos = {
	.tx = &iso_tx,
	.rx = NULL,
};

DEFINE_FLAG_STATIC(flag_iso_connected);
DEFINE_FLAG_STATIC(flag_big_active);

static void iso_connected_cb(struct bt_iso_chan *chan)
{
	const struct bt_iso_chan_path hci_path = {
		.pid = BT_ISO_DATA_PATH_HCI,
		.format = BT_HCI_CODING_FORMAT_TRANSPARENT,
	};
	struct bt_iso_info info;
	int err;

	LOG_INF("ISO Channel %p connected", chan);

	err = bt_iso_chan_get_info(chan, &info);
	TEST_ASSERT(err == 0, "Failed to get BIS info: %d", err);

	TEST_ASSERT(!info.can_recv);
	TEST_ASSERT(info.can_send);
	TEST_ASSERT(info.type == BT_ISO_CHAN_TYPE_BROADCASTER);
	TEST_ASSERT((BT_GAP_ISO_INTERVAL_TO_US(info.iso_interval) % SDU_INTERVAL_US) == 0U,
		    "ISO interval %u (%u) shall be a multiple of the SDU interval %u",
		    BT_GAP_ISO_INTERVAL_TO_US(info.iso_interval), info.iso_interval,
		    SDU_INTERVAL_US);
	TEST_ASSERT(IN_RANGE(info.iso_interval, BT_ISO_ISO_INTERVAL_MIN, BT_ISO_ISO_INTERVAL_MAX),
		    "Invalid ISO interval 0x%04x", info.iso_interval);
	TEST_ASSERT(IN_RANGE(info.max_subevent, BT_ISO_NSE_MIN, BT_ISO_NSE_MAX),
		    "Invalid subevent number 0x%02x", info.max_subevent);
	TEST_ASSERT(IN_RANGE(info.broadcaster.sync_delay, BT_HCI_LE_BIG_SYNC_DELAY_MIN,
			     BT_HCI_LE_BIG_SYNC_DELAY_MAX),
		    "Invalid sync delay 0x%06x", info.broadcaster.sync_delay);
	TEST_ASSERT(IN_RANGE(info.broadcaster.latency, BT_HCI_LE_TRANSPORT_LATENCY_BIG_MIN,
			     BT_HCI_LE_TRANSPORT_LATENCY_BIG_MAX),
		    "Invalid transport latency 0x%06x", info.broadcaster.latency);
	TEST_ASSERT((info.broadcaster.pto % info.iso_interval) == 0U,
		    "PTO in ms %u shall be a multiple of the ISO interval %u", info.broadcaster.pto,
		    info.iso_interval);
	TEST_ASSERT(IN_RANGE((info.broadcaster.pto / info.iso_interval), BT_ISO_PTO_MIN,
			     BT_ISO_PTO_MAX),
		    "Invalid PTO 0x%x", (info.broadcaster.pto / info.iso_interval));
	TEST_ASSERT(info.broadcaster.phy == BT_GAP_LE_PHY_1M ||
			    info.broadcaster.phy == BT_GAP_LE_PHY_2M ||
			    info.broadcaster.phy == BT_GAP_LE_PHY_CODED,
		    "Invalid PHY 0x%02x", info.broadcaster.phy);
	TEST_ASSERT(IN_RANGE(info.broadcaster.bn, BT_ISO_BN_MIN, BT_ISO_BN_MAX),
		    "Invalid BN 0x%02x", info.broadcaster.bn);
	TEST_ASSERT(IN_RANGE(info.broadcaster.irc, BT_ISO_IRC_MIN, BT_ISO_IRC_MAX),
		    "Invalid IRC 0x%02x", info.broadcaster.irc);
	TEST_ASSERT(info.broadcaster.big_handle != 0xFF /* invalid BIG handle */,
		    "Invalid BIG handle 0x%02x", info.broadcaster.big_handle);
	TEST_ASSERT(
		IN_RANGE(info.broadcaster.bis_number, BT_ISO_BIS_INDEX_MIN, BT_ISO_BIS_INDEX_MAX),
		"Invalid BIS number 0x%02x", info.broadcaster.bis_number);

	err = bt_iso_setup_data_path(chan, BT_HCI_DATAPATH_DIR_HOST_TO_CTLR, &hci_path);
	TEST_ASSERT(err == 0, "Failed to set ISO data path: %d", err);

	if (chan == default_chan) {
		/* Register for TX to start sending */
		err = iso_tx_register(chan);
		TEST_ASSERT(err == 0, "Failed to register chan for TX: %d", err);

		SET_FLAG(flag_iso_connected);
	}
}

static void iso_disconnected_cb(struct bt_iso_chan *chan, uint8_t reason)
{
	LOG_INF("ISO Channel %p disconnected (reason 0x%02x)", chan, reason);

	if (chan == default_chan) {
		int err;

		err = iso_tx_unregister(chan);
		TEST_ASSERT(err == 0, "Failed to unregister chan for TX: %d", err);

		UNSET_FLAG(flag_iso_connected);
	}
}

static void big_started_cb(struct bt_iso_big *big)
{
	ARG_UNUSED(big);

	SET_FLAG(flag_big_active);
}

static void big_stopped_cb(struct bt_iso_big *big, uint8_t reason)
{
	ARG_UNUSED(big);
	ARG_UNUSED(reason);

	UNSET_FLAG(flag_big_active);
}

static void init(void)
{
	static struct bt_iso_chan_ops iso_ops = {
		.disconnected = iso_disconnected_cb,
		.connected = iso_connected_cb,
		.sent = iso_tx_sent_cb,
		.send_failed = iso_tx_send_failed_cb,
	};
	static struct bt_iso_big_cb big_cb = {
		.started = big_started_cb,
		.stopped = big_stopped_cb,
	};
	struct bt_le_local_features local_features;
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth enable failed: %d", err);

	err = bt_le_get_local_features(&local_features);
	TEST_ASSERT(err == 0, "Getting local features failed: %d", err);

	err = bt_iso_big_register_cb(&big_cb);
	TEST_ASSERT(err == 0, "Failed to register BIG callbacks: %d", err);

	TEST_ASSERT(local_features.iso_mtu >= BT_HCI_ISO_SDU_HDR_SIZE + 1,
		    "Invalid ISO MTU: %u < %d", local_features.iso_mtu,
		    BT_HCI_ISO_SDU_HDR_SIZE + 1);

	/* Default the SDU size to the maximum HCI ISO buffer size - SDU header */
	iso_qos.tx->sdu =
		MIN(local_features.iso_mtu - BT_HCI_ISO_SDU_HDR_SIZE, ARRAY_SIZE(mock_iso_data));

	for (size_t i = 0U; i < ARRAY_SIZE(iso_chans); i++) {
		iso_chans[i].ops = &iso_ops;
		iso_chans[i].qos = &iso_qos;
	}

	bk_sync_init();

	iso_tx_init();
}

static void create_ext_adv(struct bt_le_ext_adv **adv)
{
	int err;

	LOG_INF("Creating extended advertising set with periodic advertising");

	/* Create a non-connectable advertising set */
	err = bt_le_ext_adv_create(BT_LE_EXT_ADV_NCONN, NULL, adv);
	TEST_ASSERT(err == 0, "Unable to create extended advertising set: %d", err);

	/* Set periodic advertising parameters */
	err = bt_le_per_adv_set_param(*adv, BT_LE_PER_ADV_PARAM(BT_GAP_PER_ADV_FAST_INT_MIN_2,
								BT_GAP_PER_ADV_FAST_INT_MAX_2,
								BT_LE_PER_ADV_OPT_NONE));
	TEST_ASSERT(err == 0, "Failed to set periodic advertising parameters: %d", err);
}

static void start_ext_adv(struct bt_le_ext_adv *adv)
{
	int err;

	LOG_INF("Starting extended and periodic advertising");

	/* Start extended advertising */
	err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
	TEST_ASSERT(err == 0, "Failed to start extended advertising: %d", err);

	/* Enable Periodic Advertising */
	err = bt_le_per_adv_start(adv);
	TEST_ASSERT(err == 0, "Failed to enable periodic advertising: %d", err);
}

static void terminate_ext_adv(struct bt_le_ext_adv **adv)
{
	int err;

	LOG_INF("Terminating extended and periodic advertising");

	err = bt_le_per_adv_stop(*adv);
	TEST_ASSERT(err == 0, "Failed to stop per_adv: %d", err);

	err = bt_le_ext_adv_stop(*adv);
	TEST_ASSERT(err == 0, "Failed to stop ext_adv: %d", err);

	err = bt_le_ext_adv_delete(*adv);
	TEST_ASSERT(err == 0, "Failed to delete ext_adv: %d", err);
	*adv = NULL;
}

static void create_big(struct bt_le_ext_adv *adv, size_t cnt, struct bt_iso_big **out_big)
{
	struct bt_iso_chan *channels[ARRAY_SIZE(iso_chans)];
	struct bt_iso_big_create_param param = {
		.packing = BT_ISO_PACKING_SEQUENTIAL,
		.framing = BT_ISO_FRAMING_UNFRAMED,
		.interval = SDU_INTERVAL_US,
		.bis_channels = channels,
		.latency = LATENCY_MS,
		.encryption = false,
		.num_bis = cnt,
	};
	int err;

	for (size_t i = 0U; i < cnt; i++) {
		channels[i] = &iso_chans[i];
	}

	LOG_INF("Creating BIG");

	err = bt_iso_big_create(adv, &param, out_big);
	TEST_ASSERT(err == 0, "Failed to create BIG: %d", err);

	WAIT_FOR_FLAG(flag_iso_connected);
	WAIT_FOR_FLAG(flag_big_active);
}

static void terminate_big(struct bt_iso_big *big)
{
	int err;

	LOG_INF("Terminating BIG");

	err = bt_iso_big_terminate(big);
	TEST_ASSERT(err == 0, "Failed to terminate BIG: %d", err);

	WAIT_FOR_FLAG_UNSET(flag_big_active);

	big = NULL;
}

static void reset_bluetooth(void)
{
	int err;

	LOG_INF("Resetting Bluetooth");

	err = bt_disable();
	TEST_ASSERT(err == 0, "Failed to disable: %d", err);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Failed to re-enable: %d", err);
}

static void test_main(void)
{
	struct bt_le_ext_adv *adv;
	struct bt_iso_big *big;

	init();

	/* Create advertising set and BIG and start it and starting TXing */
	create_ext_adv(&adv);
	create_big(adv, 1U, &big);
	start_ext_adv(adv);

	/* Wait for receiver to tell us to terminate */
	bk_sync_wait();

	terminate_big(big);
	big = NULL;

	terminate_ext_adv(&adv);

	TEST_PASS("Test passed");
}

static void test_main_disable(void)
{
	struct bt_le_ext_adv *adv = NULL;
	struct bt_iso_big *big = NULL;

	init();

	/* Perform this loop for each state in DISABLE_STATE_COUNT */
	for (enum disable_states i = 0; i < DISABLE_STATE_COUNT; i++) {
		LOG_INF("Running iteration %d", i);

		/* Sync with sync receiver before doing the next step */
		bk_sync_send();
		bk_sync_wait();

		/* Create advertising set and BIG */
		create_ext_adv(&adv);

		create_big(adv, ARRAY_SIZE(iso_chans), &big);

		start_ext_adv(adv);

		/* Wait for sync receiver to have received data */
		bk_sync_wait();

		if (i == DISABLE_STATE_BROADCASTER) {
			reset_bluetooth();
			/* After a disable, all advertising sets and BIGs are removed */
			big = NULL;
			adv = NULL;
		} else if (i == DISABLE_STATE_SYNC_RECEIVER) {
			/* no-op we just keep the broadcast alive */
		} else if (i == DISABLE_STATE_BOTH) {
			reset_bluetooth();
			/* After a disable, all advertising sets and BIGs are removed */
			big = NULL;
			adv = NULL;
		} else {
			TEST_FAIL("Invalid iteration: %d", i);
		}

		/* Wait for receiver to tell us to continue to the next test step */
		bk_sync_wait();

		if (big != NULL) {
			terminate_big(big);
			big = NULL;
		}

		if (adv != NULL) {
			terminate_ext_adv(&adv);
		}
	}

	TEST_PASS("Disable test passed");
}

static void test_main_fragment(void)
{
	struct bt_le_ext_adv *adv;
	struct bt_iso_big *big;
	uint32_t new_sdu_size;

	init();

	/* Multiple the SDU by 3 so that we always fragment over HCI with a BT_ISO_START,
	 * BT_ISO_CONT and BT_ISO_END
	 */
	new_sdu_size = iso_qos.tx->sdu * 3U;

	if (new_sdu_size > ISO_TX_SDU_SIZE) {
		TEST_FAIL("Not possible to use SDU size of 0x%08X (default SDU is 0x%04X)",
			  new_sdu_size, iso_qos.tx->sdu);
		return;
	}

	if (new_sdu_size > ARRAY_SIZE(mock_iso_data)) {
		TEST_FAIL("New SDU size (%u) needs to be smaller than the mock_iso_data size %zu",
			  new_sdu_size, ARRAY_SIZE(mock_iso_data));
		return;
	}

	iso_qos.tx->sdu = (uint16_t)new_sdu_size;

	/* Create advertising set and BIG and start it and starting TXing */
	create_ext_adv(&adv);
	create_big(adv, 1U, &big);
	start_ext_adv(adv);

	/* Wait for receiver to tell us to terminate */
	bk_sync_wait();

	terminate_big(big);
	big = NULL;

	terminate_ext_adv(&adv);

	TEST_PASS("Test passed");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "broadcaster",
		.test_descr = "Minimal BIS broadcaster that broadcast ISO data",
		.test_main_f = test_main,
	},
	{
		.test_id = "broadcaster_disable",
		.test_descr = "BIS broadcaster that tests bt_disable for ISO",
		.test_main_f = test_main_disable,
	},
	{
		.test_id = "broadcaster_fragment",
		.test_descr = "BIS broadcaster that tests fragmentation over HCI for ISO",
		.test_main_f = test_main_fragment,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_main_bis_broadcaster_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
