/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Steps shared by the tests where a Service Changed indication to a single
 * client does not complete. They use the connection of bs_bt_utils.c.
 */

#ifndef SC_COMMON_H_
#define SC_COMMON_H_

#include <stdint.h>

#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/atomic.h>

/* Enable Bluetooth, load the settings and register the pairing callbacks */
void sc_setup(void);

/* Server: advertise and wait for the client to connect */
void sc_advertise(void);

/* Client: connect to the server */
void sc_connect(void);

/* Disconnect and wait for the link to be gone */
void sc_disconnect(void);

/* Wait for the peer to disconnect */
void sc_wait_disconnected(void);

/* Server: wait for the client to subscribe to Service Changed */
void sc_wait_subscribed(void);

/* Server: register a service */
void sc_register_service(void);

/* Client: the value handle of the first characteristic of this type */
uint16_t sc_discover(const struct bt_uuid *uuid);

/* Client: subscribe to Service Changed, counting the indications */
void sc_subscribe(void);

/* Client: pair at security level 2, and check that a bond is created */
void sc_bond(void);

/* Client: wait up to 5 seconds for this many Service Changed indications */
void sc_wait_count(atomic_val_t count);

#endif /* SC_COMMON_H_ */
