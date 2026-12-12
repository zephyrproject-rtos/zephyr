/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The snmpEngineGroup of the SNMP-FRAMEWORK-MIB of RFC 3411, the module's
 * only mandatory group: the identity and timeliness of the engine and the
 * largest message it handles.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>
#include <zephyr/sys/util.h>

#include "snmp_engine.h"

/* snmpFrameworkMIB is { snmpModules 10 }, snmpEngine { snmpFrameworkMIB 2 1 }. */
#define FRAMEWORK_MIB 1, 3, 6, 1, 6, 3, 10
#define ENGINE(n)     FRAMEWORK_MIB, 2, 1, (n)

BUILD_ASSERT(CONFIG_SNMP_MAX_MSG_SIZE >= 484, "snmpEngineMaxMessageSize is at least 484");

/* Before the agent first started, the engine has no values: the instances do
 * not exist yet.
 */
static int engine_id_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	/* Static: the agent encodes the value before it invokes the next getter. */
	static uint8_t id[SNMP_ENGINE_ID_MAX_LEN];
	int len;

	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	len = snmp_engine_get_id(id);
	if (len < 0) {
		return -ENOENT;
	}

	val->octets.data = id;
	val->octets.len = (size_t)len;

	return 0;
}

static int engine_boots_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	int32_t boots;
	int32_t secs;

	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	if (snmp_engine_clock(k_uptime_get(), &boots, &secs) != 0) {
		return -ENOENT;
	}

	val->i32 = boots;

	return 0;
}

static int engine_time_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	int32_t boots;
	int32_t secs;

	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	if (snmp_engine_clock(k_uptime_get(), &boots, &secs) != 0) {
		return -ENOENT;
	}

	val->i32 = secs;

	return 0;
}

/* The agent has one transport, UDP, and handles the same size either way. */
static int engine_max_message_size_get(const struct snmp_object *obj, void *row,
				       struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	val->i32 = CONFIG_SNMP_MAX_MSG_SIZE;

	return 0;
}

SNMP_SCALAR_DEFINE(framework_engine_id, SNMP_TYPE_OCTET_STRING, engine_id_get, NULL, NULL,
		   ENGINE(1));
SNMP_SCALAR_DEFINE(framework_engine_boots, SNMP_TYPE_INTEGER, engine_boots_get, NULL, NULL,
		   ENGINE(2));
SNMP_SCALAR_DEFINE(framework_engine_time, SNMP_TYPE_INTEGER, engine_time_get, NULL, NULL,
		   ENGINE(3));
SNMP_SCALAR_DEFINE(framework_engine_max_message_size, SNMP_TYPE_INTEGER,
		   engine_max_message_size_get, NULL, NULL, ENGINE(4));

SNMP_CAPABILITY_DEFINE(snmp_framework_mib, "The SNMP Management Architecture MIB", FRAMEWORK_MIB);
