/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Scan response data set in fragments is received complete by an active
 * scanner: data of the maximum supported length set by the Host in fragments of
 * up to 251 bytes, and data set directly with HCI commands in fragments that
 * leave no room for the Aux Ptr field in the last PDU.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/net_buf.h>

#include "babblekit/testcase.h"

#define SR_DATA_LEN  CONFIG_BT_CTLR_ADV_DATA_LEN_MAX
#define AD_LEN_MAX   250U
#define AD_COUNT     DIV_ROUND_UP(SR_DATA_LEN, AD_LEN_MAX + 2U)

/* Fragments after which the last PDU has no room for the Aux Ptr field, so
 * the end of its data moves to a new chain PDU, followed by the next fragment.
 * The last fragment then needs two new chain PDUs.
 */
#if defined(CONFIG_BT_CTLR_ADV_ADI_IN_SCAN_RSP)
static const uint8_t frag_lens[] = {191U, 54U, 251U};
#define FRAG_DATA_LEN (191U + 54U + 251U)
#else /* !CONFIG_BT_CTLR_ADV_ADI_IN_SCAN_RSP */
static const uint8_t frag_lens[] = {191U, 56U, 1U, 250U, 251U};
#define FRAG_DATA_LEN (191U + 56U + 1U + 250U + 251U)
#endif /* !CONFIG_BT_CTLR_ADV_ADI_IN_SCAN_RSP */

static uint8_t sr_data[SR_DATA_LEN];
static struct bt_data sd[AD_COUNT];
static size_t sd_count;
static size_t sr_data_len;

static K_SEM_DEFINE(sem_sr_recv, 0, 1);

/* Split the scan response data into manufacturer data AD structures, with a
 * content that differs at every position.
 */
static uint8_t sr_data_at(size_t pos)
{
	return (uint8_t)(pos ^ (pos >> 8));
}

static void sr_data_init(void)
{
	size_t offset = 0U;

	sr_data_len = SR_DATA_LEN;

	sd_count = 0U;
	while (offset < SR_DATA_LEN) {
		size_t len = MIN(SR_DATA_LEN - offset, AD_LEN_MAX + 2U) - 2U;
		uint8_t *value = &sr_data[offset + 2U];

		sr_data[offset] = len + 1U;
		sr_data[offset + 1U] = BT_DATA_MANUFACTURER_DATA;
		for (size_t i = 0U; i < len; i++) {
			value[i] = sr_data_at(offset + 2U + i);
		}

		sd[sd_count++] = (struct bt_data)BT_DATA(BT_DATA_MANUFACTURER_DATA, value, len);
		offset += len + 2U;
	}
}

static void sr_frag_data_init(void)
{
	sr_data_len = FRAG_DATA_LEN;
	for (size_t pos = 0U; pos < sr_data_len; pos++) {
		sr_data[pos] = sr_data_at(pos);
	}
}

static int sr_frag_data_set(uint8_t handle)
{
	size_t offset = 0U;

	for (size_t i = 0U; i < ARRAY_SIZE(frag_lens); i++) {
		struct bt_hci_cp_le_set_ext_scan_rsp_data *cp;
		struct net_buf *buf;
		int err;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (buf == NULL) {
			return -ENOBUFS;
		}

		cp = net_buf_add(buf, sizeof(*cp));
		cp->handle = handle;
		if (i == 0U) {
			cp->op = BT_HCI_LE_EXT_ADV_OP_FIRST_FRAG;
		} else if (i == ARRAY_SIZE(frag_lens) - 1U) {
			cp->op = BT_HCI_LE_EXT_ADV_OP_LAST_FRAG;
		} else {
			cp->op = BT_HCI_LE_EXT_ADV_OP_INTERM_FRAG;
		}
		cp->frag_pref = BT_HCI_LE_EXT_ADV_FRAG_DISABLED;
		cp->len = frag_lens[i];
		net_buf_add_mem(buf, &sr_data[offset], frag_lens[i]);
		offset += frag_lens[i];

		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_EXT_SCAN_RSP_DATA, buf, NULL);
		if (err) {
			printk("Fragment %u of %u bytes failed (err %d)\n", i, frag_lens[i], err);
			return err;
		}
	}

	return 0;
}

static void adv_scan_rsp(bool raw_frags)
{
	struct bt_le_adv_param param =
		BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_SCANNABLE,
				     BT_GAP_ADV_FAST_INT_MIN_2, BT_GAP_ADV_FAST_INT_MAX_2, NULL);
	struct bt_le_ext_adv *adv;
	int err;

	if (raw_frags) {
		sr_frag_data_init();
	} else {
		sr_data_init();
	}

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

	if (raw_frags) {
		err = sr_frag_data_set(bt_le_ext_adv_get_index(adv));
	} else {
		err = bt_le_ext_adv_set_data(adv, NULL, 0, sd, sd_count);
	}
	if (err) {
		TEST_FAIL("Failed to set %u bytes of scan response data (err %d)", sr_data_len,
			  err);
		return;
	}

	err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
	if (err) {
		TEST_FAIL("Failed to start advertising (err %d)", err);
		return;
	}

	TEST_PASS("Advertising with %u bytes of scan response data", sr_data_len);

	/* Let the scanner receive the scan response */
	k_sleep(K_SECONDS(10));
}

static void test_adv_scan_rsp_main(void)
{
	adv_scan_rsp(false);
}

static void test_adv_scan_rsp_frag_main(void)
{
	adv_scan_rsp(true);
}

static void scan_rsp_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	if ((info->adv_props & BT_GAP_ADV_PROP_SCAN_RESPONSE) == 0U) {
		return;
	}

	/* Only complete data is reported */
	if (buf->len != sr_data_len) {
		TEST_FAIL("Scan response of %u bytes, expected %u", buf->len, sr_data_len);
		return;
	}

	if (memcmp(buf->data, sr_data, sr_data_len) != 0) {
		TEST_FAIL("Scan response data differs");
		return;
	}

	k_sem_give(&sem_sr_recv);
}

static struct bt_le_scan_cb scan_rsp_callbacks = {
	.recv = scan_rsp_recv,
};

static void scan_scan_rsp(bool raw_frags)
{
	int err;

	if (raw_frags) {
		sr_frag_data_init();
	} else {
		sr_data_init();
	}

	err = bt_enable(NULL);
	if (err) {
		TEST_FAIL("Bluetooth init failed (err %d)", err);
		return;
	}

	bt_le_scan_cb_register(&scan_rsp_callbacks);

	/* Without duplicate filtering, so that each scan response is reported */
	err = bt_le_scan_start(BT_LE_SCAN_PARAM(BT_LE_SCAN_TYPE_ACTIVE, BT_LE_SCAN_OPT_NONE,
						BT_GAP_SCAN_FAST_INTERVAL,
						BT_GAP_SCAN_FAST_WINDOW),
			       NULL);
	if (err) {
		TEST_FAIL("Failed to start scanning (err %d)", err);
		return;
	}

	err = k_sem_take(&sem_sr_recv, K_SECONDS(10));
	if (err) {
		TEST_FAIL("Complete scan response not received");
		return;
	}

	TEST_PASS("Received %u bytes of scan response data", sr_data_len);

	bs_trace_silent_exit(0);
}

static void test_scan_scan_rsp_main(void)
{
	scan_scan_rsp(false);
}

static void test_scan_scan_rsp_frag_main(void)
{
	scan_scan_rsp(true);
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "adv_scan_rsp",
		.test_descr = "Advertise with scan response data of the maximum length",
		.test_main_f = test_adv_scan_rsp_main,
	},
	{
		.test_id = "scan_scan_rsp",
		.test_descr = "Receive scan response data of the maximum length",
		.test_main_f = test_scan_scan_rsp_main,
	},
	{
		.test_id = "adv_scan_rsp_frag",
		.test_descr = "Advertise with scan response data set in small fragments",
		.test_main_f = test_adv_scan_rsp_frag_main,
	},
	{
		.test_id = "scan_scan_rsp_frag",
		.test_descr = "Receive scan response data set in small fragments",
		.test_main_f = test_scan_scan_rsp_frag_main,
	},
	BSTEST_END_MARKER
};

struct bst_test_list *test_adv_chain_scan_rsp_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
