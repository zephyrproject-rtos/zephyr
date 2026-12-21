/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The snmp group of RFC 3418, 1.3.6.1.2.1.11, and snmpSetSerialNo. The
 * objects of RFC 1213 that RFC 3418 made obsolete are not implemented.
 *
 * Also the SNMP-MPD-MIB of RFC 3412, whose counters of message processing
 * and dispatching go with those of the snmp group.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/net/snmp.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include "mib2_snmp.h"
#include "snmp_agent.h"
#include "snmp_storage.h"

#define MIB2_SNMP(n)       1, 3, 6, 1, 2, 1, 11, (n)
/* snmpSetSerialNo is { snmpMIBObjects 6 1 } under snmpModules. */
#define SNMP_SET_SERIAL_NO 1, 3, 6, 1, 6, 3, 1, 1, 6, 1
#define SNMP_MPD_MIB       1, 3, 6, 1, 6, 3, 11
/* snmpMPDStats is { snmpMPDMIBObjects 1 }, snmpMPDMIBObjects { snmpMPDMIB 2 }. */
#define SNMP_MPD_STATS(n)  SNMP_MPD_MIB, 2, 1, (n)

/* snmpEnableAuthenTraps is stored as one byte with the object's own
 * encoding; it is enabled while nothing is stored.
 */
#define AUTHEN_TRAPS_ENABLED  1
#define AUTHEN_TRAPS_DISABLED 2

/* The agent forwards nothing, so snmpProxyDrops never moves. */
static const uint32_t proxy_drops;

/* RFC 3412 increments snmpUnknownSecurityModels and snmpInvalidMsgs in the
 * processing of SNMPv3 messages alone. The agent counts a version 3 message
 * in snmpInBadVersions instead, so neither moves.
 */
static const uint32_t unknown_security_models;
static const uint32_t invalid_msgs;

static int32_t set_serial_no;
/* Atomic: set where the agent is started, which is not the agent's context. */
static atomic_t set_serial_no_restarted;

void snmp_mib2_snmp_restart(void)
{
	(void)atomic_set(&set_serial_no_restarted, 1);
}

/* The successor of a TestAndIncr value, which wraps from 2^31-1 to zero. */
static int32_t serial_no_next(int32_t serial)
{
	return (serial == INT32_MAX) ? 0 : serial + 1;
}

/* RFC 2579: a re-initialization advances a TestAndIncr value, and one whose
 * previous value is unknown starts from a pseudo-random value, so that a
 * request prepared before the restart does not pass the check by accident.
 */
static int32_t serial_no(void)
{
	static bool seeded;
	bool restarted = atomic_clear(&set_serial_no_restarted) != 0;

	if (!seeded) {
		set_serial_no = (int32_t)(sys_rand32_get() & INT32_MAX);
		seeded = true;
	} else if (restarted) {
		set_serial_no = serial_no_next(set_serial_no);
	} else {
		/* The value stands */
	}

	return set_serial_no;
}

/* Getter for the counters; user_data points at the counter. */
static int counter_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	const uint32_t *counter = obj->user_data;

	ARG_UNUSED(row);

	val->u32 = *counter;

	return 0;
}

int snmp_mib2_snmp_set_authen_traps(bool enabled)
{
	uint8_t stored = enabled ? AUTHEN_TRAPS_ENABLED : AUTHEN_TRAPS_DISABLED;

	if (snmp_storage_store(SNMP_STORAGE_AUTHEN_TRAPS, &stored, sizeof(stored)) != 0) {
		return -EIO;
	}

	return 0;
}

int snmp_mib2_snmp_authen_traps_get(bool *enabled)
{
	uint8_t stored;
	int ret;

	ret = snmp_storage_load(SNMP_STORAGE_AUTHEN_TRAPS, &stored, sizeof(stored));
	if (ret == -ENOENT) {
		*enabled = true;

		return 0;
	}

	if (ret != (int)sizeof(stored) ||
	    (stored != AUTHEN_TRAPS_ENABLED && stored != AUTHEN_TRAPS_DISABLED)) {
		return -EIO;
	}

	*enabled = (stored == AUTHEN_TRAPS_ENABLED);

	return 0;
}

static int authen_traps_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	bool enabled;

	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	if (snmp_mib2_snmp_authen_traps_get(&enabled) != 0) {
		return -EIO;
	}

	val->i32 = enabled ? AUTHEN_TRAPS_ENABLED : AUTHEN_TRAPS_DISABLED;

	return 0;
}

static int authen_traps_set(const struct snmp_object *obj, void *row, const struct snmp_value *val,
			    enum snmp_set_phase phase)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	if (val->i32 != AUTHEN_TRAPS_ENABLED && val->i32 != AUTHEN_TRAPS_DISABLED) {
		return -ERANGE;
	}

	if (phase == SNMP_SET_COMMIT &&
	    snmp_mib2_snmp_set_authen_traps(val->i32 == AUTHEN_TRAPS_ENABLED) != 0) {
		return -EIO;
	}

	return 0;
}

static int set_serial_no_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	val->i32 = serial_no();

	return 0;
}

/* TestAndIncr of RFC 2579: the value written must equal the current one,
 * which then advances by one and wraps from 2^31-1 to zero. The comparison
 * belongs to the check phase alone, so a request that names the object twice
 * with the current value passes and advances it twice.
 */
static int set_serial_no_set(const struct snmp_object *obj, void *row, const struct snmp_value *val,
			     enum snmp_set_phase phase)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	if (val->i32 < 0) {
		return -ERANGE;
	}

	if (phase == SNMP_SET_CHECK) {
		return (val->i32 == serial_no()) ? 0 : -EBUSY;
	}

	set_serial_no = serial_no_next(set_serial_no);

	return 0;
}

SNMP_SCALAR_DEFINE(mib2_snmp_in_pkts, SNMP_TYPE_COUNTER32, counter_get, NULL, &snmp_stats.in_pkts,
		   MIB2_SNMP(1));
SNMP_SCALAR_DEFINE(mib2_snmp_in_bad_versions, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   &snmp_stats.in_bad_versions, MIB2_SNMP(3));
SNMP_SCALAR_DEFINE(mib2_snmp_in_bad_community_names, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   &snmp_stats.in_bad_community_names, MIB2_SNMP(4));
SNMP_SCALAR_DEFINE(mib2_snmp_in_bad_community_uses, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   &snmp_stats.in_bad_community_uses, MIB2_SNMP(5));
SNMP_SCALAR_DEFINE(mib2_snmp_in_asn_parse_errs, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   &snmp_stats.in_asn_parse_errs, MIB2_SNMP(6));
SNMP_SCALAR_DEFINE(mib2_snmp_enable_authen_traps, SNMP_TYPE_INTEGER, authen_traps_get,
		   authen_traps_set, NULL, MIB2_SNMP(30));
SNMP_SCALAR_DEFINE(mib2_snmp_silent_drops, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   &snmp_stats.silent_drops, MIB2_SNMP(31));
SNMP_SCALAR_DEFINE(mib2_snmp_proxy_drops, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   (void *)&proxy_drops, MIB2_SNMP(32));
SNMP_SCALAR_DEFINE(mib2_snmp_set_serial_no, SNMP_TYPE_INTEGER, set_serial_no_get, set_serial_no_set,
		   NULL, SNMP_SET_SERIAL_NO);
SNMP_SCALAR_DEFINE(snmp_mpd_unknown_security_models, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   (void *)&unknown_security_models, SNMP_MPD_STATS(1));
SNMP_SCALAR_DEFINE(snmp_mpd_invalid_msgs, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   (void *)&invalid_msgs, SNMP_MPD_STATS(2));
SNMP_SCALAR_DEFINE(snmp_mpd_unknown_pdu_handlers, SNMP_TYPE_COUNTER32, counter_get, NULL,
		   &snmp_stats.unknown_pdu_handlers, SNMP_MPD_STATS(3));

SNMP_CAPABILITY_DEFINE(snmp_mpd_mib, "The MIB for Message Processing and Dispatching",
		       SNMP_MPD_MIB);
