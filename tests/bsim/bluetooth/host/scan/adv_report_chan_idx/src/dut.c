/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include "babblekit/sync.h"
#include "babblekit/testcase.h"

#include "common.h"

LOG_MODULE_REGISTER(dut, LOG_LEVEL_INF);

/* Number of reports of the advertising under test to verify before moving on */
#define ADV_REPORT_COUNT_MIN      5
#define SCAN_RSP_REPORT_COUNT_MIN 1

struct test_adv_data {
	bool found;
	uint8_t marker;
	bool payload_ok;
};

/* Marker of the advertising under test */
static atomic_t marker_expected;

static atomic_t adv_report_count;
static atomic_t scan_rsp_report_count;

static bool data_cb(struct bt_data *data, void *user_data)
{
	struct test_adv_data *adv_data = user_data;

	if ((data->type != BT_DATA_MANUFACTURER_DATA) || (data->data_len < 4U) ||
	    (sys_get_le16(&data->data[0]) != TEST_COMPANY_ID) || (data->data[2] != TEST_MAGIC)) {
		return true;
	}

	adv_data->found = true;
	adv_data->marker = data->data[3];

	if (adv_data->marker == TEST_MARKER_EXT_ADV) {
		adv_data->payload_ok = (data->data_len == (4U + TEST_EXT_ADV_PAYLOAD_LEN));
		for (uint8_t i = 0U; adv_data->payload_ok && (i < TEST_EXT_ADV_PAYLOAD_LEN); i++) {
			adv_data->payload_ok = (data->data[4U + i] == i);
		}
	} else {
		adv_data->payload_ok = (data->data_len == 4U);
	}

	return false;
}

static void scan_recv_cb(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	struct test_adv_data adv_data = {0};
	bool is_ext_adv = (info->adv_props & BT_GAP_ADV_PROP_EXT_ADV) != 0U;
	bool is_scan_rsp = (info->adv_props & BT_GAP_ADV_PROP_SCAN_RESPONSE) != 0U;

	bt_data_parse(buf, data_cb, &adv_data);
	if (!adv_data.found) {
		return;
	}

	TEST_ASSERT(adv_data.payload_ok, "Report with marker 0x%02x has corrupted data",
		    adv_data.marker);

	if (adv_data.marker == TEST_MARKER_EXT_ADV) {
		TEST_ASSERT(is_ext_adv, "Extended advertising not reported as extended");
		TEST_ASSERT(info->chan_idx == UINT8_MAX,
			    "Extended advertising report has chan_idx %u, expected %u",
			    info->chan_idx, UINT8_MAX);
	} else {
		bool is_marker_chan_idx = (adv_data.marker >= TEST_CHAN_IDX_FIRST) &&
					  (adv_data.marker <= TEST_CHAN_IDX_LAST);

		TEST_ASSERT(!is_ext_adv, "Legacy advertising reported as extended");
		TEST_ASSERT(is_marker_chan_idx, "Unexpected marker 0x%02x", adv_data.marker);
		TEST_ASSERT(info->chan_idx == adv_data.marker,
			    "%s of advertising on channel %u has chan_idx %u",
			    is_scan_rsp ? "Scan response" : "Advertising report", adv_data.marker,
			    info->chan_idx);
	}

	/* Reports of the previous advertising under test can still be received, they are
	 * verified above but not counted.
	 */
	if (adv_data.marker != (uint8_t)atomic_get(&marker_expected)) {
		return;
	}

	if (is_scan_rsp) {
		atomic_inc(&scan_rsp_report_count);
	} else {
		atomic_inc(&adv_report_count);
	}
}

static struct bt_le_scan_cb scan_callbacks = {
	.recv = scan_recv_cb,
};

static void scan_start(void)
{
	/* Continuous active scanning, without duplicate filtering, so that every advertising
	 * PDU and scan response received is reported.
	 */
	struct bt_le_scan_param param = {
		.type = BT_LE_SCAN_TYPE_ACTIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = BT_GAP_SCAN_FAST_INTERVAL_MIN,
		.window = BT_GAP_SCAN_FAST_INTERVAL_MIN,
	};
	int err;

	err = bt_le_scan_start(&param, NULL);
	TEST_ASSERT(err == 0, "Failed to start scanning (err %d)", err);
}

static void scan_stop(void)
{
	int err = bt_le_scan_stop();

	TEST_ASSERT(err == 0, "Failed to stop scanning (err %d)", err);
}

static void wait_for_reports(uint8_t marker, int adv_report_count_min,
			     int scan_rsp_report_count_min)
{
	/* Wait until the peer is advertising. */
	bk_sync_wait();

	atomic_set(&adv_report_count, 0);
	atomic_set(&scan_rsp_report_count, 0);
	atomic_set(&marker_expected, marker);

	while ((atomic_get(&adv_report_count) < adv_report_count_min) ||
	       (atomic_get(&scan_rsp_report_count) < scan_rsp_report_count_min)) {
		k_sleep(K_MSEC(10));
	}

	LOG_INF("Marker 0x%02x: %ld advertising reports, %ld scan responses verified", marker,
		atomic_get(&adv_report_count), atomic_get(&scan_rsp_report_count));

	/* Let the peer know that it can stop advertising. */
	bk_sync_send();
}

void entrypoint_dut(void)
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
	 * - [dut] start continuous active scanning
	 * - for each advertising channel 37, 38 and 39:
	 *   - [dut] wait until the peer is advertising on the channel
	 *   - [dut] verify reports until a number of advertising reports and scan responses of
	 *     the advertising on the channel are received
	 * - when built with extended advertising:
	 *   - [dut] wait until the peer is advertising extended advertising
	 *   - [dut] verify reports until a number of reports of the extended advertising are
	 *     received
	 *
	 * [verdict]
	 * - every report of legacy advertising has the channel index the peer advertised on
	 * - every report of extended advertising has the channel index set to UINT8_MAX
	 * - the advertising data of every report is not corrupted
	 */
	int err;

	TEST_START("dut");

	err = bk_sync_init();
	TEST_ASSERT(err == 0, "Failed to initialize sync (err %d)", err);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Can't enable Bluetooth (err %d)", err);

	err = bt_le_scan_cb_register(&scan_callbacks);
	TEST_ASSERT(err == 0, "Failed to register scan callbacks (err %d)", err);

	scan_start();

	for (uint8_t chan_idx = TEST_CHAN_IDX_FIRST; chan_idx <= TEST_CHAN_IDX_LAST; chan_idx++) {
		wait_for_reports(chan_idx, ADV_REPORT_COUNT_MIN, SCAN_RSP_REPORT_COUNT_MIN);
	}

	if (IS_ENABLED(CONFIG_BT_EXT_ADV)) {
		wait_for_reports(TEST_MARKER_EXT_ADV, ADV_REPORT_COUNT_MIN, 0);
	}

	scan_stop();

	TEST_PASS("dut");
}
