/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_BLUETOOTH_RAS_RRSP_MOCKS_H_
#define TESTS_BLUETOOTH_RAS_RRSP_MOCKS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/conn.h>

#define MOCK_MAX_CONN    2
#define MOCK_MAX_TX      64
#define MOCK_MAX_TX_DATA 256

struct bt_conn {
	uint8_t index;
};

/* One notification or indication sent by the server */
struct mock_tx {
	uint8_t ci;
	uint16_t uuid;
	bool notify;
	uint16_t len;
	uint8_t data[MOCK_MAX_TX_DATA];
};

extern struct bt_conn mock_conns[MOCK_MAX_CONN];
extern struct mock_tx mock_tx_log[MOCK_MAX_TX];
extern size_t mock_tx_count;
extern uint16_t mock_mtu;
extern uint16_t mock_uatt_mtu;
extern size_t mock_eatt_count;

/* Initialize the unit under test, which has no SYS_INIT on the unit_testing platform */
int uut_init(void);

/* Reset the log, the subscriptions and the held transmissions */
void mock_reset(void);

/* Subscribe a connection to every RAS characteristic, or clear one subscription */
void mock_subscribe_all(uint8_t ci);
void mock_set_subscription(uint8_t ci, uint16_t uuid, uint16_t value);

/*
 * When held, the completion of a notification or indication of the connection is delayed until
 * mock_release() is called. Otherwise it completes inside the send call.
 */
void mock_hold(uint8_t ci, bool hold);
void mock_release(uint8_t ci);

#endif /* TESTS_BLUETOOTH_RAS_RRSP_MOCKS_H_ */
