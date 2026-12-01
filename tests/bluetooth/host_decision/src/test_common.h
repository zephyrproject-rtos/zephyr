/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_BLUETOOTH_HOST_DECISION_SRC_TEST_COMMON_H_
#define ZEPHYR_TESTS_BLUETOOTH_HOST_DECISION_SRC_TEST_COMMON_H_

#include <stdint.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/decision.h>
#include <zephyr/bluetooth/hci_types.h>

/* Key of the sample data for the random address hash function ah, from the Bluetooth Core
 * Specification, Vol 3, Part H, Appendix D.7, least significant octet first. The octets are
 * also available as an initializer, for tables of expected command parameters.
 */
#define TEST_KEY_INIT                                                                              \
	{                                                                                          \
		0x9b, 0x7d, 0x39, 0x0a, 0xa6, 0x10, 0x10, 0x34,                                    \
		0x05, 0xad, 0xc8, 0x57, 0xa3, 0x34, 0x02, 0xec,                                    \
	}

extern const uint8_t test_key[BT_LE_DECISION_KEY_SIZE];

/* Create an advertising set with extended advertising and the given extra options. */
struct bt_le_ext_adv *test_adv_create(uint32_t options);

/* Advertising handle that the Host gave the Controller for the most recent set parameters */
uint8_t test_adv_handle(void);

/* Latest LE Set Decision Data command, which must exist */
const struct bt_hci_cp_le_set_decision_data *test_decision_data_last(void);

/* Check that a Resolvable Tag is the hash of its random value under a key. The hash is
 * computed with bt_encrypt_le(), independently of the Host.
 */
void test_tag_check(const uint8_t key[BT_LE_DECISION_KEY_SIZE],
		    const uint8_t tag[BT_HCI_LE_DECISION_RESOLVABLE_TAG_LEN]);

/* Advertising state and address of a set */
struct bt_le_ext_adv_info test_adv_info(struct bt_le_ext_adv *adv);

#endif /* ZEPHYR_TESTS_BLUETOOTH_HOST_DECISION_SRC_TEST_COMMON_H_ */
