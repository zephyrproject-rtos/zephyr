/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/decision.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "hci_fake.h"
#include "test_common.h"

#define PROP_DECISION_ALL                                                                          \
	(BT_HCI_LE_ADV_PROP_DECISION | BT_HCI_LE_ADV_PROP_DECISION_ADVA |                          \
	 BT_HCI_LE_ADV_PROP_DECISION_ADI)

static const uint8_t data[] = {'B', 'T'};

static struct bt_le_ext_adv *adv;

static void *adv_setup(void)
{
	hci_fake_bt_enable();

	return NULL;
}

static void adv_before(void *fixture)
{
	ARG_UNUSED(fixture);

	adv = NULL;
	hci_fake_reset();
}

static void adv_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (adv != NULL) {
		zassert_ok(bt_le_ext_adv_delete(adv));
	}
}

ZTEST_SUITE(decision_adv, NULL, adv_setup, adv_before, adv_after, NULL);

static uint16_t adv_props_last(void)
{
	const struct hci_fake_cmd *cmd = hci_fake_cmd_last(BT_HCI_OP_LE_SET_EXT_ADV_PARAM);
	const struct bt_hci_cp_le_set_ext_adv_param *cp;

	zassert_not_null(cmd, "No advertising parameters were set");
	cp = (const void *)cmd->param;

	return sys_le16_to_cpu(cp->props) & PROP_DECISION_ALL;
}

/* Each advertising option sets its Advertising_Event_Properties bit */
ZTEST(decision_adv, test_props)
{
	static const struct {
		uint32_t options;
		uint16_t props;
	} cases[] = {
		{0U, 0U},
		{BT_LE_ADV_OPT_DECISION_PDUS, BT_HCI_LE_ADV_PROP_DECISION},
		{BT_LE_ADV_OPT_DECISION_PDUS | BT_LE_ADV_OPT_DECISION_ADVA,
		 BT_HCI_LE_ADV_PROP_DECISION | BT_HCI_LE_ADV_PROP_DECISION_ADVA},
		{BT_LE_ADV_OPT_DECISION_PDUS | BT_LE_ADV_OPT_DECISION_ADI,
		 BT_HCI_LE_ADV_PROP_DECISION | BT_HCI_LE_ADV_PROP_DECISION_ADI},
		{BT_LE_ADV_OPT_DECISION_PDUS | BT_LE_ADV_OPT_DECISION_ADVA |
			 BT_LE_ADV_OPT_DECISION_ADI,
		 PROP_DECISION_ALL},
		{BT_LE_ADV_OPT_DECISION_PDUS | BT_LE_ADV_OPT_CONN, BT_HCI_LE_ADV_PROP_DECISION},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		adv = test_adv_create(cases[i].options);

		zassert_equal(adv_props_last(), cases[i].props, "Case %zu: properties 0x%03x", i,
			      adv_props_last());

		zassert_ok(bt_le_ext_adv_delete(adv));
		adv = NULL;
	}
}

/* Updating the parameters changes the properties */
ZTEST(decision_adv, test_props_update)
{
	struct bt_le_adv_param param = {
		.id = BT_ID_DEFAULT,
		.options = BT_LE_ADV_OPT_EXT_ADV,
		.interval_min = BT_GAP_ADV_SLOW_INT_MIN,
		.interval_max = BT_GAP_ADV_SLOW_INT_MAX,
	};

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);

	zassert_ok(bt_le_ext_adv_update_param(adv, &param));
	zassert_equal(adv_props_last(), 0U);

	param.options |= BT_LE_ADV_OPT_DECISION_PDUS | BT_LE_ADV_OPT_DECISION_ADI;
	zassert_ok(bt_le_ext_adv_update_param(adv, &param));
	zassert_equal(adv_props_last(),
		      BT_HCI_LE_ADV_PROP_DECISION | BT_HCI_LE_ADV_PROP_DECISION_ADI);
}

/* Option combinations that decision PDUs do not allow are rejected */
ZTEST(decision_adv, test_invalid_options)
{
	const bt_addr_le_t peer = {
		.type = BT_ADDR_LE_PUBLIC,
		.a.val = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66},
	};
	static const uint32_t options[] = {
		/* Modifiers without decision PDUs */
		BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_DECISION_ADVA,
		BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_DECISION_ADI,
		/* Legacy advertising */
		BT_LE_ADV_OPT_DECISION_PDUS,
		/* Anonymous advertising has no address to include */
		BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_ANONYMOUS | BT_LE_ADV_OPT_DECISION_PDUS |
			BT_LE_ADV_OPT_DECISION_ADVA,
	};
	struct bt_le_adv_param param = {
		.id = BT_ID_DEFAULT,
		.interval_min = BT_GAP_ADV_SLOW_INT_MIN,
		.interval_max = BT_GAP_ADV_SLOW_INT_MAX,
	};
	struct bt_le_ext_adv *set;

	for (size_t i = 0U; i < ARRAY_SIZE(options); i++) {
		param.options = options[i];
		zassert_equal(bt_le_ext_adv_create(&param, NULL, &set), -EINVAL,
			      "Options 0x%08x were accepted", options[i]);
	}

	/* Decision PDUs are only used in undirected advertising events */
	param.options = BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_CONN | BT_LE_ADV_OPT_DECISION_PDUS;
	param.peer = &peer;
	zassert_equal(bt_le_ext_adv_create(&param, NULL, &set), -EINVAL);

	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_SET_EXT_ADV_PARAM), 0U);
}

/* Decision data without a key is sent as given */
ZTEST(decision_adv, test_data)
{
	const struct bt_le_decision_data param = {.data = data, .data_len = sizeof(data)};
	const struct bt_hci_cp_le_set_decision_data *cp;

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);

	zassert_ok(bt_le_ext_adv_set_decision_data(adv, &param));

	cp = test_decision_data_last();
	zassert_equal(cp->handle, test_adv_handle());
	zassert_equal(cp->type_flags, 0U);
	zassert_equal(cp->len, sizeof(data));
	zassert_mem_equal(cp->data, data, sizeof(data));
}

/* With a key, the data starts with a Resolvable Tag that resolves with the key */
ZTEST(decision_adv, test_data_key)
{
	const struct bt_le_decision_data param = {
		.key = test_key,
		.data = data,
		.data_len = sizeof(data),
	};
	const struct bt_hci_cp_le_set_decision_data *cp;

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);

	zassert_ok(bt_le_ext_adv_set_decision_data(adv, &param));

	cp = test_decision_data_last();
	zassert_equal(cp->handle, test_adv_handle());
	zassert_equal(cp->type_flags, BT_HCI_LE_DECISION_TYPE_RESOLVABLE_TAG);
	zassert_equal(cp->len, BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN + sizeof(data));
	test_tag_check(test_key, cp->data);
	zassert_mem_equal(&cp->data[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN], data, sizeof(data));
}

/* Each call generates a new tag */
ZTEST(decision_adv, test_data_key_new_tag)
{
	const struct bt_le_decision_data param = {.key = test_key};
	uint8_t first[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN];

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);

	zassert_ok(bt_le_ext_adv_set_decision_data(adv, &param));
	(void)memcpy(first, test_decision_data_last()->data, sizeof(first));

	zassert_ok(bt_le_ext_adv_set_decision_data(adv, &param));
	test_tag_check(test_key, test_decision_data_last()->data);
	zassert_true(memcmp(first, test_decision_data_last()->data, sizeof(first)) != 0,
		     "The tag did not change");
}

/* Decision data longer than the decision PDU allows is rejected without a command */
ZTEST(decision_adv, test_data_too_long)
{
	const uint8_t long_data[BT_LE_DECISION_DATA_MAX_LEN + 1U] = {0};
	const struct bt_le_decision_data too_long = {
		.data = long_data,
		.data_len = sizeof(long_data),
	};
	const struct bt_le_decision_data too_long_with_key = {
		.key = test_key,
		.data = long_data,
		.data_len =
			BT_LE_DECISION_DATA_MAX_LEN - BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN + 1U,
	};
	const struct bt_le_decision_data longest_with_key = {
		.key = test_key,
		.data = long_data,
		.data_len = BT_LE_DECISION_DATA_MAX_LEN - BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN,
	};

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);

	zassert_equal(bt_le_ext_adv_set_decision_data(adv, &too_long), -EINVAL);
	zassert_equal(bt_le_ext_adv_set_decision_data(adv, &too_long_with_key), -EINVAL);
	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_SET_DECISION_DATA), 0U);

	zassert_ok(bt_le_ext_adv_set_decision_data(adv, &longest_with_key));
	zassert_equal(test_decision_data_last()->len, BT_LE_DECISION_DATA_MAX_LEN);
}

ZTEST(decision_adv, test_data_invalid_arguments)
{
	const struct bt_le_decision_data no_data = {.data_len = 1U};
	const struct bt_le_decision_data param = {.data = data, .data_len = sizeof(data)};

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);

	zassert_equal(bt_le_ext_adv_set_decision_data(NULL, &param), -EINVAL);
	zassert_equal(bt_le_ext_adv_set_decision_data(adv, NULL), -EINVAL);
	zassert_equal(bt_le_ext_adv_set_decision_data(adv, &no_data), -EINVAL);
	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_SET_DECISION_DATA), 0U);
}

/* An error from the Controller is returned */
ZTEST(decision_adv, test_data_error)
{
	const struct bt_le_decision_data param = {.data = data, .data_len = sizeof(data)};

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);

	hci_fake_fail_next(BT_HCI_OP_LE_SET_DECISION_DATA, BT_HCI_ERR_INVALID_PARAM);
	zassert_equal(bt_le_ext_adv_set_decision_data(adv, &param), -EINVAL);

	hci_fake_fail_next(BT_HCI_OP_LE_SET_DECISION_DATA, BT_HCI_ERR_UNSPECIFIED);
	zassert_equal(bt_le_ext_adv_set_decision_data(adv, &param), -EIO);
}
