/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/crypto.h>
#include <zephyr/bluetooth/decision.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/ztest.h>

#include "hci_fake.h"
#include "test_common.h"

const uint8_t test_key[BT_LE_DECISION_KEY_SIZE] = TEST_KEY_INIT;

/* The random address hash function ah, Vol 3, Part H, Section 2.2.2 */
static void ah(const uint8_t key[BT_LE_DECISION_KEY_SIZE], const uint8_t r[3], uint8_t hash[3])
{
	uint8_t block[16] = {0};
	int err;

	/* r is padded with zeros in the most significant octets */
	(void)memcpy(block, r, 3);

	err = bt_encrypt_le(key, block, block);
	zassert_ok(err, "bt_encrypt_le failed: %d", err);

	(void)memcpy(hash, block, 3);
}

/* The hash function of this file must reproduce the sample data before it can check the Host */
ZTEST(decision_common, test_ah_sample_data)
{
	const uint8_t prand[3] = {0x94, 0x81, 0x70};
	const uint8_t expected[3] = {0xaa, 0xfb, 0x0d};
	uint8_t hash[3];

	ah(test_key, prand, hash);

	zassert_mem_equal(hash, expected, sizeof(expected), "ah does not match Appendix D.7");
}

static void *common_setup(void)
{
	/* The Host initializes the crypto library that bt_encrypt_le() uses */
	hci_fake_bt_enable();

	return NULL;
}

ZTEST_SUITE(decision_common, NULL, common_setup, NULL, NULL, NULL);

struct bt_le_ext_adv *test_adv_create(uint32_t options)
{
	const struct bt_le_adv_param param = {
		.id = BT_ID_DEFAULT,
		.options = BT_LE_ADV_OPT_EXT_ADV | options,
		.interval_min = BT_GAP_ADV_SLOW_INT_MIN,
		.interval_max = BT_GAP_ADV_SLOW_INT_MAX,
	};
	struct bt_le_ext_adv *adv;
	int err;

	err = bt_le_ext_adv_create(&param, NULL, &adv);
	zassert_ok(err, "Failed to create advertising set: %d", err);

	return adv;
}

uint8_t test_adv_handle(void)
{
	const struct hci_fake_cmd *cmd = hci_fake_cmd_last(BT_HCI_OP_LE_SET_EXT_ADV_PARAM);
	const struct bt_hci_cp_le_set_ext_adv_param *cp;

	zassert_not_null(cmd, "No advertising parameters were set");
	cp = (const void *)cmd->param;

	return cp->handle;
}

const struct bt_hci_cp_le_set_decision_data *test_decision_data_last(void)
{
	const struct hci_fake_cmd *cmd = hci_fake_cmd_last(BT_HCI_OP_LE_SET_DECISION_DATA);
	const struct bt_hci_cp_le_set_decision_data *cp;

	zassert_not_null(cmd, "No decision data was set");
	cp = (const void *)cmd->param;
	zassert_equal(cmd->len, sizeof(*cp) + cp->len, "Command length %u for data length %u",
		      cmd->len, cp->len);

	return cp;
}

void test_tag_check(const uint8_t key[BT_LE_DECISION_KEY_SIZE],
		    const uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN])
{
	uint8_t hash[3];

	/* The tag is the hash followed by the random value (Vol 6, Part B, Figure 2.12) */
	ah(key, &tag[3], hash);

	zassert_mem_equal(tag, hash, sizeof(hash), "The tag does not resolve with the key");
}

struct bt_le_ext_adv_info test_adv_info(struct bt_le_ext_adv *adv)
{
	struct bt_le_ext_adv_info info;
	int err;

	err = bt_le_ext_adv_get_info(adv, &info);
	zassert_ok(err, "Failed to get advertising set info: %d", err);

	return info;
}
