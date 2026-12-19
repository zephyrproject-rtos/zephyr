/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/byteorder.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "babblekit/sync.h"
#include "babblekit/testcase.h"

#include "common.h"

LOG_MODULE_REGISTER(peer, LOG_LEVEL_INF);

static void legacy_adv_start(uint8_t chan_idx)
{
	static uint8_t mfg_data[] = {
		BT_BYTES_LIST_LE16(TEST_COMPANY_ID),
		TEST_MAGIC,
		0U,
	};
	const struct bt_data ad[] = {
		BT_DATA(BT_DATA_MANUFACTURER_DATA, mfg_data, sizeof(mfg_data)),
	};
	struct bt_le_adv_param param =
		BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_SCANNABLE, BT_GAP_ADV_FAST_INT_MIN_1,
				     BT_GAP_ADV_FAST_INT_MAX_1, NULL);
	int err;

	/* Advertise on the one advertising channel under test */
	if (chan_idx != 37U) {
		param.options |= BT_LE_ADV_OPT_DISABLE_CHAN_37;
	}
	if (chan_idx != 38U) {
		param.options |= BT_LE_ADV_OPT_DISABLE_CHAN_38;
	}
	if (chan_idx != 39U) {
		param.options |= BT_LE_ADV_OPT_DISABLE_CHAN_39;
	}

	mfg_data[3] = chan_idx;

	/* The scan response data is the same, to also verify the channel index of scan
	 * responses.
	 */
	err = bt_le_adv_start(&param, ad, ARRAY_SIZE(ad), ad, ARRAY_SIZE(ad));
	TEST_ASSERT(err == 0, "Failed to start legacy advertising (err %d)", err);

	LOG_INF("Legacy advertising started on channel %u", chan_idx);
}

static void legacy_adv_stop(void)
{
	int err = bt_le_adv_stop();

	TEST_ASSERT(err == 0, "Failed to stop legacy advertising (err %d)", err);
}

#if defined(CONFIG_BT_EXT_ADV)
static struct bt_le_ext_adv *ext_adv_start(void)
{
	static uint8_t mfg_data[4U + TEST_EXT_ADV_PAYLOAD_LEN] = {
		BT_BYTES_LIST_LE16(TEST_COMPANY_ID),
		TEST_MAGIC,
		TEST_MARKER_EXT_ADV,
	};
	const struct bt_data ad[] = {
		BT_DATA(BT_DATA_MANUFACTURER_DATA, mfg_data, sizeof(mfg_data)),
	};
	struct bt_le_ext_adv *adv;
	int err;

	for (uint8_t i = 0U; i < TEST_EXT_ADV_PAYLOAD_LEN; i++) {
		mfg_data[4U + i] = i;
	}

	err = bt_le_ext_adv_create(BT_LE_EXT_ADV_NCONN, NULL, &adv);
	TEST_ASSERT(err == 0, "Failed to create extended advertising set (err %d)", err);

	err = bt_le_ext_adv_set_data(adv, ad, ARRAY_SIZE(ad), NULL, 0);
	TEST_ASSERT(err == 0, "Failed to set extended advertising data (err %d)", err);

	err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
	TEST_ASSERT(err == 0, "Failed to start extended advertising (err %d)", err);

	LOG_INF("Extended advertising started");

	return adv;
}

static void ext_adv_stop(struct bt_le_ext_adv *adv)
{
	int err;

	err = bt_le_ext_adv_stop(adv);
	TEST_ASSERT(err == 0, "Failed to stop extended advertising (err %d)", err);

	err = bt_le_ext_adv_delete(adv);
	TEST_ASSERT(err == 0, "Failed to delete extended advertising set (err %d)", err);
}
#endif /* CONFIG_BT_EXT_ADV */

void entrypoint_peer(void)
{
	/* Test purpose:
	 *
	 * Verifies that the channel index provided in the scan receive information is the
	 * advertising channel the legacy advertising PDU and the scan response were received
	 * on, and that it is not available for extended advertising PDUs.
	 *
	 * Two devices:
	 * - `peer`: advertises
	 * - `dut`: scans
	 *
	 * Procedure:
	 * - for each advertising channel 37, 38 and 39:
	 *   - [peer] start scannable legacy advertising on the channel only, with the channel
	 *     index as marker in the advertising data and the scan response data
	 *   - [peer] tell the DUT that the advertiser is on air
	 *   - [peer] stop advertising when the DUT is done scanning
	 * - when built with extended advertising:
	 *   - [peer] start non-connectable extended advertising, with a marker for extended
	 *     advertising and a known payload in the advertising data
	 *   - [peer] tell the DUT that the advertiser is on air
	 *   - [peer] stop advertising when the DUT is done scanning
	 *
	 * [verdict]
	 * - the advertisers start and stop successfully
	 */
	int err;

	TEST_START("peer");

	err = bk_sync_init();
	TEST_ASSERT(err == 0, "Failed to initialize sync (err %d)", err);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Can't enable Bluetooth (err %d)", err);

	for (uint8_t chan_idx = TEST_CHAN_IDX_FIRST; chan_idx <= TEST_CHAN_IDX_LAST; chan_idx++) {
		legacy_adv_start(chan_idx);

		/* Let the DUT know that it can scan, and wait until it is done. */
		bk_sync_send();
		bk_sync_wait();

		legacy_adv_stop();
	}

#if defined(CONFIG_BT_EXT_ADV)
	struct bt_le_ext_adv *adv = ext_adv_start();

	/* Let the DUT know that it can scan, and wait until it is done. */
	bk_sync_send();
	bk_sync_wait();

	ext_adv_stop(adv);
#endif /* CONFIG_BT_EXT_ADV */

	TEST_PASS("peer");
}
