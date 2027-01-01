/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* With duplicate filtering, a chained scan response that was once received
 * incomplete is reported when it is later received complete. The advertiser
 * sends the first AUX_CHAIN_IND of its scan response on another frequency than
 * its Aux Ptr field says, so that the scanner misses it once.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "subsys/bluetooth/controller/ll_sw/pdu_df.h"
#include "subsys/bluetooth/controller/ll_sw/nordic/lll/pdu_vendor.h"
#include "subsys/bluetooth/controller/ll_sw/pdu.h"

#include "babblekit/testcase.h"
#include "bstests.h"

#define SR_LEN    300U
#define AD_LEN    250U

static uint8_t sr_data[SR_LEN];
static volatile bool move_armed;
static volatile bool sr_sent;
static volatile uint32_t moved_count;
static uint32_t last_chan;
static volatile uint32_t sr_recv_count;
static volatile uint32_t adv_recv_count;

/* The function of the radio HAL in radio.c, which CMakeLists.txt compiles under
 * this name, so that the Controller calls radio_freq_chan_set() below
 */
void real_radio_freq_chan_set(uint32_t chan);

void radio_freq_chan_set(uint32_t chan)
{
	last_chan = chan;
	real_radio_freq_chan_set(chan);
}

/* Called by radio_pkt_tx_set() in test_aux_connect_preempt.c for each PDU to
 * transmit, after the frequency of that PDU was set
 */
void dup_scan_rsp_tx_hook(const void *tx_packet)
{
	const struct pdu_adv *pdu = tx_packet;
	const struct pdu_adv_ext_hdr *hdr;

	if (!move_armed || (pdu->type != PDU_ADV_TYPE_EXT_IND) ||
	    (pdu->adv_ext_ind.adv_mode != 0U) || (pdu->adv_ext_ind.ext_hdr_len == 0U)) {
		return;
	}

	hdr = &pdu->adv_ext_ind.ext_hdr;
	if (hdr->adv_addr) {
		/* AUX_SCAN_RSP, the next AUX_CHAIN_IND is its first one */
		sr_sent = hdr->aux_ptr;
	} else if (sr_sent) {
		/* First AUX_CHAIN_IND of the scan response: move it by 21 MHz,
		 * which is not an advertising channel
		 */
		sr_sent = false;
		move_armed = false;
		moved_count++;
		real_radio_freq_chan_set((last_chan < 40U) ? (last_chan + 21U) :
					 (last_chan - 21U));
	}
}

static size_t sr_build(struct bt_data *sd)
{
	size_t off = 0U;
	size_t n = 0U;

	while (off < SR_LEN) {
		size_t len = MIN(SR_LEN - off, AD_LEN + 2U) - 2U;

		sr_data[off] = (uint8_t)(len + 1U);
		sr_data[off + 1U] = BT_DATA_MANUFACTURER_DATA;
		for (size_t i = 0U; i < len; i++) {
			sr_data[off + 2U + i] = (uint8_t)(off + 2U + i);
		}
		if (sd != NULL) {
			sd[n] = (struct bt_data)BT_DATA(BT_DATA_MANUFACTURER_DATA,
							&sr_data[off + 2U], len);
		}
		n++;
		off += len + 2U;
	}

	return n;
}

static void test_dup_sr_adv_main(void)
{
	struct bt_le_adv_param param =
		BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_SCANNABLE |
				     BT_LE_ADV_OPT_NO_2M, BT_GAP_ADV_FAST_INT_MIN_2,
				     BT_GAP_ADV_FAST_INT_MAX_2, NULL);
	struct bt_data sd[DIV_ROUND_UP(SR_LEN, AD_LEN + 2U)];
	struct bt_le_ext_adv *adv;
	int err;

	err = bt_enable(NULL);
	if (err) {
		TEST_FAIL("Bluetooth init failed (err %d)", err);
		return;
	}

	err = bt_le_ext_adv_create(&param, NULL, &adv);
	if (err) {
		TEST_FAIL("Failed to create advertising set (err %d)", err);
		return;
	}

	err = bt_le_ext_adv_set_data(adv, NULL, 0, sd, sr_build(sd));
	if (err) {
		TEST_FAIL("Failed to set scan response data (err %d)", err);
		return;
	}

	move_armed = true;

	err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
	if (err) {
		TEST_FAIL("Failed to start advertising (err %d)", err);
		return;
	}

	k_sleep(K_SECONDS(4));

	if (moved_count != 1U) {
		TEST_FAIL("First AUX_CHAIN_IND of the scan response not moved");
		return;
	}

	TEST_PASS("Advertiser moved the first AUX_CHAIN_IND of the scan response");
}

static void scan_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	if ((info->adv_props & BT_GAP_ADV_PROP_SCAN_RESPONSE) == 0U) {
		adv_recv_count++;
		return;
	}

	if ((buf->len == SR_LEN) && (memcmp(buf->data, sr_data, SR_LEN) == 0)) {
		sr_recv_count++;
	} else {
		TEST_FAIL("Scan response of %u bytes, or with wrong data", buf->len);
	}
}

static struct bt_le_scan_cb scan_cb = {
	.recv = scan_recv,
};

static void test_dup_sr_scan_main(void)
{
	int err;

	(void)sr_build(NULL);

	err = bt_enable(NULL);
	if (err) {
		TEST_FAIL("Bluetooth init failed (err %d)", err);
		return;
	}

	bt_le_scan_cb_register(&scan_cb);

	err = bt_le_scan_start(BT_LE_SCAN_PARAM(BT_LE_SCAN_TYPE_ACTIVE,
						BT_LE_SCAN_OPT_FILTER_DUPLICATE,
						BT_GAP_SCAN_FAST_INTERVAL,
						BT_GAP_SCAN_FAST_WINDOW), NULL);
	if (err) {
		TEST_FAIL("Failed to start scanning (err %d)", err);
		return;
	}

	/* Longer than the advertiser, which checks the move first */
	k_sleep(K_SECONDS(5));

	if (sr_recv_count != 1U) {
		TEST_FAIL("Complete scan response reported %u times, expected once", sr_recv_count);
		return;
	}

	if (adv_recv_count != 1U) {
		TEST_FAIL("Advertising reported %u times, expected once", adv_recv_count);
		return;
	}

	TEST_PASS("Advertising and complete scan response reported once each");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "dup_sr_adv",
		.test_descr = "Scannable advertising that moves the first chain PDU of its "
			      "scan response",
		.test_main_f = test_dup_sr_adv_main,
	},
	{
		.test_id = "dup_sr_scan",
		.test_descr = "Active scanning with duplicate filtering, expecting advertising "
			      "and the complete scan response once each",
		.test_main_f = test_dup_sr_scan_main,
	},
	BSTEST_END_MARKER
};

struct bst_test_list *test_dup_scan_rsp_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
