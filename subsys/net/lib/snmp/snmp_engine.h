/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_ENGINE_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_ENGINE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The identity and timeliness of the SNMP engine, RFC 3411 and RFC 3414:
 * snmpEngineID, snmpEngineBoots and snmpEngineTime.
 */

/* Shortest and longest engine identifier, RFC 3411. */
#define SNMP_ENGINE_ID_MIN_LEN 5
#define SNMP_ENGINE_ID_MAX_LEN 32

/* Whether id can be an engine's identifier, RFC 3411 and RFC 5343. */
bool snmp_engine_id_valid(const uint8_t *id, size_t len);

/*
 * Set the identifier the application chose, or clear it with NULL so that
 * the next start derives one. Only called with the agent stopped and an
 * identifier snmp_engine_id_valid() accepts.
 */
void snmp_engine_set_id(const uint8_t *id, size_t len);

/*
 * Re-initialize the engine, as snmp_agent_start() does once its sockets are
 * open: choose the identifier, count the boot in the storage and restart
 * snmpEngineTime. Boots that cannot be loaded or stored latch at their
 * maximum. Returns 0, or -ENODATA when there is no identifier, which
 * changes nothing.
 */
int snmp_engine_start(void);

/*
 * Copy the identifier into buf, which holds at least
 * SNMP_ENGINE_ID_MAX_LEN bytes. Returns its length, or -ENOENT before the
 * engine was first started.
 */
int snmp_engine_get_id(uint8_t *buf);

/*
 * snmpEngineBoots and snmpEngineTime at the kernel uptime now_ms, which never
 * decreases from one call to the next. When the time would exceed its
 * maximum, the boots advance as on a re-initialization and the time restarts
 * from zero. Returns 0, or -ENOENT before the engine was first started.
 */
int snmp_engine_clock(int64_t now_ms, int32_t *boots, int32_t *secs);

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_ENGINE_H_ */
