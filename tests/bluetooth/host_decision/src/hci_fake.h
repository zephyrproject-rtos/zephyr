/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_BLUETOOTH_HOST_DECISION_SRC_HCI_FAKE_H_
#define ZEPHYR_TESTS_BLUETOOTH_HOST_DECISION_SRC_HCI_FAKE_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/addr.h>

/* Largest command parameter length that the HCI command format allows */
#define HCI_FAKE_PARAM_MAX 255U

/* Public address reported by the fake Controller */
extern const bt_addr_t hci_fake_public_addr;

/* A command received by the fake Controller */
struct hci_fake_cmd {
	uint16_t opcode;
	uint8_t len;
	uint8_t param[HCI_FAKE_PARAM_MAX];
};

/* Enable Bluetooth on the first call and do nothing on later calls, so that every suite can
 * call it from its setup function.
 */
void hci_fake_bt_enable(void);

/* Forget the commands received so far and any pending failures. */
void hci_fake_reset(void);

/* Number of commands received since the last reset */
size_t hci_fake_cmd_count(void);

/* Command at a position in the order of reception, starting from 0 */
const struct hci_fake_cmd *hci_fake_cmd_get(size_t index);

/* Position of the first command with an opcode at or after a position, or -1 if there is none */
int hci_fake_cmd_find(uint16_t opcode, size_t from);

/* Latest command with an opcode, or NULL if there is none */
const struct hci_fake_cmd *hci_fake_cmd_last(uint16_t opcode);

/* Number of commands with an opcode */
size_t hci_fake_cmd_count_opcode(uint16_t opcode);

/* Reject the next command with an opcode with an error status. Later commands with the same
 * opcode succeed again.
 */
void hci_fake_fail_next(uint16_t opcode, uint8_t status);

#endif /* ZEPHYR_TESTS_BLUETOOTH_HOST_DECISION_SRC_HCI_FAKE_H_ */
