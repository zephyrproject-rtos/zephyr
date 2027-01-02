/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Steps shared by the tests where a Service Changed indication to a single
 * client does not complete. They use the connection of bs_bt_utils.c.
 */

#ifndef SC_COMMON_H_
#define SC_COMMON_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/atomic.h>

/* Handle of the service the server registers, so that the client can check the
 * ranges it gets
 */
#define SC_NEW_SVC_HANDLE 0x0100

/* Enable Bluetooth, load the settings and register the pairing callbacks */
void sc_setup(void);

/* Server: advertise and wait for the client to connect */
void sc_advertise(void);

/* Server: advertise, without waiting for a connection */
void sc_start_advertising(void);

/* Client: connect to the server */
void sc_connect(void);

/* Disconnect and wait for the link to be gone */
void sc_disconnect(void);

/* Wait for the peer to disconnect */
void sc_wait_disconnected(void);

/* Server: wait for the client to subscribe to Service Changed */
void sc_wait_subscribed(void);

/* Server: register a service at SC_NEW_SVC_HANDLE, or unregister it */
void sc_register_service(void);
void sc_unregister_service(void);

/* Client: the value handle of the first characteristic of this type */
uint16_t sc_discover(const struct bt_uuid *uuid);

/* Client: subscribe to Service Changed, counting the indications. Returns the
 * handle of the CCC.
 */
uint16_t sc_subscribe(void);

/* As sc_subscribe(), writing value to the CCC */
uint16_t sc_subscribe_value(uint16_t value);

/* Client: tell the server that this client uses robust caching */
void sc_enable_robust_caching(void);

/* Read the Device Name of the peer. Both devices run the same image, so the
 * handle is the same. sc_expect_read() waits for the result.
 */
void sc_read_name(struct bt_conn *conn);
void sc_expect_read(uint8_t expected);

/* Server: take the ATT requests, leaving this many free, so that an indication
 * cannot be sent. sc_release_requests() gives them back.
 */
void sc_hold_requests(size_t left);
void sc_release_requests(void);

/* The address of the only bonded peer */
void sc_bonded_peer(bt_addr_le_t *peer);

/* Client, after a reboot: count the Service Changed indications of the bonded
 * server again, without writing its CCC
 */
void sc_resubscribe(void);

/* Client: if set, called for each Service Changed indication before it is
 * confirmed
 */
extern void (*sc_indicated_hook)(void);

/* Client: pair at security level 2, and check that a bond is created */
void sc_bond(void);

/* Client: wait up to 5 seconds for this many Service Changed indications */
void sc_wait_count(atomic_val_t count);

/* Client: check the number of Service Changed indications, and the range of the
 * last one
 */
void sc_expect(atomic_val_t count, uint16_t start, uint16_t end);

/* Client: check the range of the Service Changed indication with this index,
 * counted from 0
 */
void sc_expect_range(atomic_val_t index, uint16_t start, uint16_t end);

#endif /* SC_COMMON_H_ */
