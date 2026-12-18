/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "hci_fake.h"

static void *conn_setup(void)
{
	hci_fake_bt_enable();

	return NULL;
}

static void conn_before(void *fixture)
{
	ARG_UNUSED(fixture);

	hci_fake_reset();
}

ZTEST_SUITE(decision_conn, NULL, conn_setup, conn_before, NULL, NULL);

static struct bt_conn_le_create_param create_param_get(uint32_t options)
{
	const struct bt_conn_le_create_param param = {
		.options = options,
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_INTERVAL,
	};

	return param;
}

/* Each connection option gives its Initiator_Filter_Policy */
ZTEST(decision_conn, test_initiator_filter_policy)
{
	static const struct {
		uint32_t options;
		uint8_t policy;
	} cases[] = {
		{0U, BT_HCI_LE_CREATE_CONN_FP_FILTER},
		{BT_CONN_LE_OPT_DECISIONS, BT_HCI_LE_CREATE_CONN_FP_DECISION_OR_FILTER},
		{BT_CONN_LE_OPT_DECISIONS_ONLY, BT_HCI_LE_CREATE_CONN_FP_DECISION_ONLY},
		{BT_CONN_LE_OPT_DECISIONS_LIST_ONLY, BT_HCI_LE_CREATE_CONN_FP_FILTER_AND_DECISION},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		const struct bt_conn_le_create_param param = create_param_get(cases[i].options);
		const struct bt_hci_cp_le_ext_create_conn *cp;
		const struct hci_fake_cmd *cmd;

		hci_fake_reset();
		zassert_ok(bt_conn_le_create_auto(&param, BT_LE_CONN_PARAM_DEFAULT), "Case %zu", i);

		cmd = hci_fake_cmd_last(BT_HCI_OP_LE_EXT_CREATE_CONN);
		zassert_not_null(cmd, "Case %zu: no connection was created", i);
		cp = (const void *)cmd->param;
		zassert_equal(cp->filter_policy, cases[i].policy, "Case %zu: policy 0x%02x", i,
			      cp->filter_policy);

		zassert_ok(bt_conn_create_auto_stop());
	}
}

/* Each option selects a different policy, so only one of them can be set */
ZTEST(decision_conn, test_initiator_options_exclusive)
{
	static const uint32_t options[] = {
		BT_CONN_LE_OPT_DECISIONS | BT_CONN_LE_OPT_DECISIONS_ONLY,
		BT_CONN_LE_OPT_DECISIONS | BT_CONN_LE_OPT_DECISIONS_LIST_ONLY,
		BT_CONN_LE_OPT_DECISIONS_ONLY | BT_CONN_LE_OPT_DECISIONS_LIST_ONLY,
		BT_CONN_LE_OPT_DECISIONS | BT_CONN_LE_OPT_DECISIONS_ONLY |
			BT_CONN_LE_OPT_DECISIONS_LIST_ONLY,
	};

	for (size_t i = 0U; i < ARRAY_SIZE(options); i++) {
		const struct bt_conn_le_create_param param = create_param_get(options[i]);

		zassert_equal(bt_conn_le_create_auto(&param, BT_LE_CONN_PARAM_DEFAULT), -EINVAL,
			      "Options 0x%08x were accepted", options[i]);
	}

	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_EXT_CREATE_CONN), 0U);
}

/* Connecting to one peer uses a policy that ignores decision PDUs, so the options are
 * rejected
 */
ZTEST(decision_conn, test_create_rejects_options)
{
	const bt_addr_le_t peer = {
		.type = BT_ADDR_LE_PUBLIC,
		.a.val = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66},
	};
	const struct bt_conn_le_create_param param = create_param_get(BT_CONN_LE_OPT_DECISIONS);
	struct bt_conn *conn = NULL;

	zassert_equal(bt_conn_le_create(&peer, &param, BT_LE_CONN_PARAM_DEFAULT, &conn), -EINVAL);
	zassert_is_null(conn);
	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_EXT_CREATE_CONN), 0U);
}
