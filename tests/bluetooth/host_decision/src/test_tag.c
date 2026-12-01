/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/decision.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "hci_fake.h"
#include "test_common.h"

/* The Host only rotates an RPA through bt_le_ext_adv_oob_get_local() once it is older than
 * 500 ms.
 */
#define RPA_AGE_FOR_ROTATION K_MSEC(600)

static const uint8_t data[] = {'B', 'T'};

static struct bt_le_ext_adv *adv;

/* Advertising handle of adv, which the Controller sees in its commands */
static uint8_t adv_handle;

static void *tag_setup(void)
{
	hci_fake_bt_enable();

	return NULL;
}

static void tag_before(void *fixture)
{
	ARG_UNUSED(fixture);

	adv = NULL;
	hci_fake_reset();
}

static void tag_after(void *fixture)
{
	ARG_UNUSED(fixture);

	hci_fake_reset();

	if (adv != NULL) {
		zassert_ok(bt_le_ext_adv_stop(adv));
		zassert_ok(bt_le_ext_adv_delete(adv));
	}
}

ZTEST_SUITE(decision_tag, NULL, tag_setup, tag_before, tag_after, NULL);

static struct bt_le_adv_param param_get(uint32_t options)
{
	const struct bt_le_adv_param param = {
		.id = BT_ID_DEFAULT,
		.options = BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_DECISION_PDUS | options,
		.interval_min = BT_GAP_ADV_SLOW_INT_MIN,
		.interval_max = BT_GAP_ADV_SLOW_INT_MAX,
	};

	return param;
}

/* Create a set that uses decision PDUs with a key, and return its first tag */
static void key_set_create(uint32_t options, uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN])
{
	const struct bt_le_decision_data param = {.key = test_key};

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS | options);
	adv_handle = test_adv_handle();

	zassert_ok(bt_le_ext_adv_set_decision_data(adv, &param));
	(void)memcpy(tag, test_decision_data_last()->data, BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN);
}

/* Position of the first LE Set Extended Advertising Enable command at or after a position
 * that enables or disables advertising, or -1 if there is none
 */
static int enable_cmd_find(bool enable, size_t from)
{
	for (int i = hci_fake_cmd_find(BT_HCI_OP_LE_SET_EXT_ADV_ENABLE, from); i >= 0;
	     i = hci_fake_cmd_find(BT_HCI_OP_LE_SET_EXT_ADV_ENABLE, i + 1)) {
		const struct bt_hci_cp_le_set_ext_adv_enable *cp =
			(const void *)hci_fake_cmd_get(i)->param;

		if ((cp->enable != 0U) == enable) {
			return i;
		}
	}

	return -1;
}

/* Random address in an LE Set Advertising Set Random Address command */
static bt_addr_t random_addr_get(int index)
{
	const struct bt_hci_cp_le_set_adv_set_random_addr *cp;

	zassert_true(index >= 0, "No random address was set");
	cp = (const void *)hci_fake_cmd_get(index)->param;
	zassert_equal(cp->handle, adv_handle);

	return cp->bdaddr;
}

/* Check that the set gets a new RPA, then a new tag, and is then enabled. Returns the RPA. */
static bt_addr_t new_rpa_and_tag_check(const uint8_t old_tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN])
{
	const int addr_cmd = hci_fake_cmd_find(BT_HCI_OP_LE_SET_ADV_SET_RANDOM_ADDR, 0U);
	const bt_addr_t rpa = random_addr_get(addr_cmd);
	const int data_cmd = hci_fake_cmd_find(BT_HCI_OP_LE_SET_DECISION_DATA, addr_cmd);
	const struct bt_hci_cp_le_set_decision_data *cp;

	zassert_true(BT_ADDR_IS_RPA(&rpa), "The new address is not an RPA");

	zassert_true(data_cmd > addr_cmd, "No new tag after the new address");
	zassert_true(enable_cmd_find(true, data_cmd) > data_cmd, "Not enabled after the new tag");
	zassert_equal(enable_cmd_find(true, 0U), enable_cmd_find(true, data_cmd),
		      "Enabled before the new tag");

	cp = (const void *)hci_fake_cmd_get(data_cmd)->param;
	test_tag_check(test_key, cp->data);
	zassert_true(memcmp(cp->data, old_tag, BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN) != 0,
		     "The tag did not change");

	return rpa;
}

/* Starting a set whose tag already belongs to its address sends no new tag */
ZTEST(decision_tag, test_start_same_address)
{
	uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN];

	key_set_create(0U, tag);
	hci_fake_reset();

	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));

	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_SET_DECISION_DATA), 0U);
	zassert_true(enable_cmd_find(true, 0U) >= 0);
}

/* An RPA rotation gives the set a new tag before it is enabled again */
ZTEST(decision_tag, test_rpa_rotation)
{
	uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN];
	struct bt_le_ext_adv_info info;
	struct bt_le_oob oob;
	bt_addr_t rpa;

	key_set_create(0U, tag);
	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));

	k_sleep(RPA_AGE_FOR_ROTATION);
	hci_fake_reset();

	zassert_ok(bt_le_ext_adv_oob_get_local(adv, &oob));

	zassert_equal(enable_cmd_find(false, 0U), 0, "The set was not disabled first");
	rpa = new_rpa_and_tag_check(tag);

	info = test_adv_info(adv);
	zassert_equal(info.ext_adv_state, BT_LE_EXT_ADV_STATE_ENABLED);
	zassert_true(bt_addr_eq(&info.addr->a, &rpa));
}

/* A set whose tag cannot be regenerated on RPA rotation stays disabled, and can be started
 * again
 */
ZTEST(decision_tag, test_rpa_rotation_tag_error)
{
	uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN];
	struct bt_le_oob oob;
	int data_cmd;

	/* Connectable, so that starting again also needs the connection object back, as
	 * CONFIG_BT_MAX_CONN is 1
	 */
	key_set_create(BT_LE_ADV_OPT_CONN, tag);
	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));

	k_sleep(RPA_AGE_FOR_ROTATION);
	hci_fake_reset();
	hci_fake_fail_next(BT_HCI_OP_LE_SET_DECISION_DATA, BT_HCI_ERR_UNSPECIFIED);

	(void)bt_le_ext_adv_oob_get_local(adv, &oob);

	data_cmd = hci_fake_cmd_find(BT_HCI_OP_LE_SET_DECISION_DATA, 0U);
	zassert_true(data_cmd >= 0, "No tag was sent");
	zassert_equal(enable_cmd_find(true, data_cmd), -1, "Enabled after the failed tag");
	zassert_equal(test_adv_info(adv).ext_adv_state, BT_LE_EXT_ADV_STATE_DISABLED);

	zassert_ok(bt_le_ext_adv_stop(adv));
	hci_fake_reset();

	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));
	(void)new_rpa_and_tag_check(tag);
}

/* Switching to the public identity writes no random address, and the set still gets a new tag
 * when it starts
 */
ZTEST(decision_tag, test_public_identity)
{
	const struct bt_le_adv_param param = param_get(BT_LE_ADV_OPT_USE_IDENTITY);
	uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN];
	const struct bt_hci_cp_le_set_decision_data *cp;
	struct bt_le_ext_adv_info info;
	int data_cmd;

	key_set_create(0U, tag);
	zassert_ok(bt_le_ext_adv_update_param(adv, &param));
	hci_fake_reset();

	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));

	data_cmd = hci_fake_cmd_find(BT_HCI_OP_LE_SET_DECISION_DATA, 0U);
	zassert_true(data_cmd >= 0, "No new tag for the public address");
	zassert_equal(enable_cmd_find(true, 0U), enable_cmd_find(true, data_cmd),
		      "Enabled before the new tag");

	cp = test_decision_data_last();
	test_tag_check(test_key, cp->data);
	zassert_true(memcmp(cp->data, tag, sizeof(tag)) != 0, "The tag did not change");

	info = test_adv_info(adv);
	zassert_equal(info.addr->type, BT_ADDR_LE_PUBLIC);
	zassert_true(bt_addr_eq(&info.addr->a, &hci_fake_public_addr));
}

/* When the new tag cannot be sent, the set is not started, and a later start sends it */
ZTEST(decision_tag, test_start_tag_error)
{
	const struct bt_le_adv_param param = param_get(BT_LE_ADV_OPT_USE_IDENTITY);
	uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN];
	int data_cmd;

	key_set_create(0U, tag);
	zassert_ok(bt_le_ext_adv_update_param(adv, &param));
	hci_fake_reset();
	hci_fake_fail_next(BT_HCI_OP_LE_SET_DECISION_DATA, BT_HCI_ERR_UNSPECIFIED);

	zassert_equal(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT), -EIO);
	zassert_equal(enable_cmd_find(true, 0U), -1, "Enabled without a new tag");
	zassert_equal(test_adv_info(adv).ext_adv_state, BT_LE_EXT_ADV_STATE_DISABLED);

	hci_fake_reset();
	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));

	data_cmd = hci_fake_cmd_find(BT_HCI_OP_LE_SET_DECISION_DATA, 0U);
	zassert_true(data_cmd >= 0, "No new tag");
	zassert_true(enable_cmd_find(true, data_cmd) > data_cmd);
	test_tag_check(test_key, test_decision_data_last()->data);
}

/* When a parameter update writes a new address but cannot send the new tag, the next start
 * gives the set a new RPA and tag instead of advertising that address
 */
ZTEST(decision_tag, test_update_param_tag_error)
{
	const struct bt_le_adv_param param = param_get(BT_LE_ADV_OPT_USE_NRPA);
	uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN];
	struct bt_le_ext_adv_info info;
	bt_addr_t nrpa;
	bt_addr_t rpa;

	key_set_create(0U, tag);
	hci_fake_reset();
	hci_fake_fail_next(BT_HCI_OP_LE_SET_DECISION_DATA, BT_HCI_ERR_UNSPECIFIED);

	zassert_equal(bt_le_ext_adv_update_param(adv, &param), -EIO);
	nrpa = random_addr_get(hci_fake_cmd_find(BT_HCI_OP_LE_SET_ADV_SET_RANDOM_ADDR, 0U));
	zassert_true(BT_ADDR_IS_NRPA(&nrpa), "The update did not write an NRPA");

	hci_fake_reset();
	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));

	rpa = new_rpa_and_tag_check(tag);

	info = test_adv_info(adv);
	zassert_true(bt_addr_eq(&info.addr->a, &rpa));
}

/* Decision data that the Controller rejected does not replace the previous data */
ZTEST(decision_tag, test_rejected_data_keeps_previous)
{
	const struct bt_le_decision_data with_key = {
		.key = test_key,
		.data = data,
		.data_len = sizeof(data),
	};
	const struct bt_le_decision_data without_key = {.data = data, .data_len = 1U};
	const struct bt_le_adv_param param = param_get(BT_LE_ADV_OPT_USE_IDENTITY);
	const struct bt_hci_cp_le_set_decision_data *cp;

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);
	zassert_ok(bt_le_ext_adv_set_decision_data(adv, &with_key));

	hci_fake_fail_next(BT_HCI_OP_LE_SET_DECISION_DATA, BT_HCI_ERR_UNSPECIFIED);
	zassert_equal(bt_le_ext_adv_set_decision_data(adv, &without_key), -EIO);

	zassert_ok(bt_le_ext_adv_update_param(adv, &param));
	hci_fake_reset();
	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));

	cp = test_decision_data_last();
	zassert_equal(cp->type_flags, BT_HCI_LE_DECISION_TYPE_RESOLVABLE_TAG);
	zassert_equal(cp->len, BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN + sizeof(data));
	test_tag_check(test_key, cp->data);
	zassert_mem_equal(&cp->data[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN], data, sizeof(data));
}

/* Deleting a set removes its key, so a new set in its place gets no tag */
ZTEST(decision_tag, test_delete_clears_key)
{
	const struct bt_le_adv_param param = param_get(BT_LE_ADV_OPT_USE_IDENTITY);
	uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN];

	key_set_create(0U, tag);
	zassert_ok(bt_le_ext_adv_delete(adv));

	adv = test_adv_create(BT_LE_ADV_OPT_DECISION_PDUS);
	zassert_ok(bt_le_ext_adv_update_param(adv, &param));
	hci_fake_reset();

	zassert_ok(bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT));
	zassert_equal(hci_fake_cmd_count_opcode(BT_HCI_OP_LE_SET_DECISION_DATA), 0U);
}
