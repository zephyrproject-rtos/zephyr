/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The system group, 1.3.6.1.2.1.1: the seven scalars of RFC 1213 plus
 * sysORLastChange and sysORTable of RFC 3418. The table lists the MIB
 * modules and capabilities statements this build declares, all present
 * from the start, so sysORLastChange stays at zero.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>
#include <zephyr/sys/util.h>
#include <zephyr/version.h>

#include "snmp_storage.h"
#include "snmp_transport.h"

#define MIB2_SYSTEM(n)       1, 3, 6, 1, 2, 1, 1, (n)
#define MIB2_SYS_OR_ENTRY(n) MIB2_SYSTEM(9), 1, (n)

#define SYS_DESCR_DEFAULT "Zephyr " KERNEL_VERSION_STRING " " CONFIG_BOARD
#define SYS_DESCR ((sizeof(CONFIG_SNMP_SYS_DESCR) > 1U) ? CONFIG_SNMP_SYS_DESCR : SYS_DESCR_DEFAULT)

BUILD_ASSERT(sizeof(CONFIG_SNMP_SYS_DESCR) - 1U <= 255U,
	     "CONFIG_SNMP_SYS_DESCR is longer than 255 characters");
BUILD_ASSERT(sizeof(CONFIG_SNMP_SYS_NAME) - 1U <= CONFIG_SNMP_SYS_STRING_MAX_LEN,
	     "CONFIG_SNMP_SYS_NAME is longer than CONFIG_SNMP_SYS_STRING_MAX_LEN");
BUILD_ASSERT(sizeof(CONFIG_SNMP_SYS_CONTACT) - 1U <= CONFIG_SNMP_SYS_STRING_MAX_LEN,
	     "CONFIG_SNMP_SYS_CONTACT is longer than CONFIG_SNMP_SYS_STRING_MAX_LEN");
BUILD_ASSERT(sizeof(CONFIG_SNMP_SYS_LOCATION) - 1U <= CONFIG_SNMP_SYS_STRING_MAX_LEN,
	     "CONFIG_SNMP_SYS_LOCATION is longer than CONFIG_SNMP_SYS_STRING_MAX_LEN");

/* A writable string: the storage item that holds it and the value it has
 * while nothing is stored.
 */
struct sys_string {
	enum snmp_storage_item item;
	const char *initial;
};

static const struct sys_string sys_name_string = {SNMP_STORAGE_SYS_NAME, CONFIG_SNMP_SYS_NAME};
static const struct sys_string sys_contact_string = {SNMP_STORAGE_SYS_CONTACT,
						     CONFIG_SNMP_SYS_CONTACT};
static const struct sys_string sys_location_string = {SNMP_STORAGE_SYS_LOCATION,
						      CONFIG_SNMP_SYS_LOCATION};

/* sysObjectID until the application sets one: the vendor's subtree of the
 * enterprises arc when the build names its enterprise number, zeroDotZero
 * otherwise.
 */
#if CONFIG_SNMP_ENTERPRISE_NUMBER > 0
#define SYS_OBJECT_ID_DEFAULT 1U, 3U, 6U, 1U, 4U, 1U, (uint32_t)CONFIG_SNMP_ENTERPRISE_NUMBER
#else
#define SYS_OBJECT_ID_DEFAULT 0U, 0U
#endif

BUILD_ASSERT(NUM_VA_ARGS(SYS_OBJECT_ID_DEFAULT) <= CONFIG_SNMP_OID_MAX_LEN,
	     "CONFIG_SNMP_OID_MAX_LEN is too small for the default sysObjectID");

/* Guarded by lock against concurrent requests and application calls. The
 * description is the one of the build until one is set.
 */
static uint8_t sys_descr[CONFIG_SNMP_SYS_STRING_MAX_LEN];
static size_t sys_descr_len;
static bool sys_descr_set;
static uint32_t sys_object_id[CONFIG_SNMP_OID_MAX_LEN] = {SYS_OBJECT_ID_DEFAULT};
static size_t sys_object_id_len = NUM_VA_ARGS(SYS_OBJECT_ID_DEFAULT);
static K_MUTEX_DEFINE(lock);

/* The string a getter returns, as loaded from the storage or copied under
 * lock. One for all: only the agent's context gets here, and it encodes the
 * value before it invokes the next getter.
 */
static uint8_t string_scratch[CONFIG_SNMP_SYS_STRING_MAX_LEN];

/* The strings hold no NUL: the application sets them as C strings. */
static bool string_valid(const uint8_t *data, size_t len)
{
	return len == 0U || memchr(data, '\0', len) == NULL;
}

static int store_string(const struct sys_string *s, const uint8_t *data, size_t len)
{
	return (snmp_storage_store(s->item, data, len) == 0) ? 0 : -EIO;
}

static int set_string(const struct sys_string *s, const char *src)
{
	size_t len;

	if (src == NULL) {
		return -EINVAL;
	}

	len = strlen(src);
	if (len > CONFIG_SNMP_SYS_STRING_MAX_LEN) {
		return -EMSGSIZE;
	}

	return store_string(s, (const uint8_t *)src, len);
}

int snmp_mib2_system_set_descr(const char *descr)
{
	size_t len;

	if (descr == NULL) {
		return -EINVAL;
	}

	len = strlen(descr);
	if (len > CONFIG_SNMP_SYS_STRING_MAX_LEN) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&lock, K_FOREVER);
	memcpy(sys_descr, descr, len);
	sys_descr_len = len;
	sys_descr_set = true;
	k_mutex_unlock(&lock);

	return 0;
}

int snmp_mib2_system_set_object_id(const uint32_t *arcs, size_t len)
{
	if (arcs == NULL || len < 2U) {
		return -EINVAL;
	}

	/* The first two arcs share one encoded sub-identifier, X.690 8.19.4. */
	if (arcs[0] > 2U || (arcs[0] < 2U && arcs[1] >= 40U)) {
		return -EINVAL;
	}

	if (len > CONFIG_SNMP_OID_MAX_LEN) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&lock, K_FOREVER);
	memcpy(sys_object_id, arcs, len * sizeof(uint32_t));
	sys_object_id_len = len;
	k_mutex_unlock(&lock);

	return 0;
}

int snmp_mib2_system_set_name(const char *name)
{
	return set_string(&sys_name_string, name);
}

int snmp_mib2_system_set_contact(const char *contact)
{
	return set_string(&sys_contact_string, contact);
}

int snmp_mib2_system_set_location(const char *location)
{
	return set_string(&sys_location_string, location);
}

static void value_from_cstr(struct snmp_value *val, const char *s)
{
	val->octets.data = (const uint8_t *)s;
	val->octets.len = strlen(s);
}

/* Getter for the writable strings; user_data points at the string. A stored
 * value that cannot be loaded or holds a NUL is an error.
 */
static int string_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	const struct sys_string *s = obj->user_data;
	int len;

	ARG_UNUSED(row);

	len = snmp_storage_load(s->item, string_scratch, sizeof(string_scratch));
	if (len == -ENOENT) {
		value_from_cstr(val, s->initial);

		return 0;
	}

	if (len < 0 || !string_valid(string_scratch, (size_t)len)) {
		return -EIO;
	}

	val->octets.data = string_scratch;
	val->octets.len = (size_t)len;

	return 0;
}

/* Setter for the writable strings. */
static int string_set(const struct snmp_object *obj, void *row, const struct snmp_value *val,
		      enum snmp_set_phase phase)
{
	const struct sys_string *s = obj->user_data;

	ARG_UNUSED(row);

	if (val->octets.len > CONFIG_SNMP_SYS_STRING_MAX_LEN) {
		return -EMSGSIZE;
	}

	if (!string_valid(val->octets.data, val->octets.len)) {
		return -ERANGE;
	}

	if (phase == SNMP_SET_CHECK) {
		return 0;
	}

	return store_string(s, val->octets.data, val->octets.len);
}

static int sys_descr_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	k_mutex_lock(&lock, K_FOREVER);
	if (sys_descr_set) {
		memcpy(string_scratch, sys_descr, sys_descr_len);
		val->octets.data = string_scratch;
		val->octets.len = sys_descr_len;
	} else {
		value_from_cstr(val, SYS_DESCR);
	}
	k_mutex_unlock(&lock);

	return 0;
}

static int sys_object_id_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	/* A snapshot taken under lock, so that a value being changed is never
	 * encoded half-way. Static as string_scratch is.
	 */
	static uint32_t scratch_oid[CONFIG_SNMP_OID_MAX_LEN];

	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	k_mutex_lock(&lock, K_FOREVER);
	memcpy(scratch_oid, sys_object_id, sys_object_id_len * sizeof(uint32_t));
	val->oid.len = sys_object_id_len;
	k_mutex_unlock(&lock);

	val->oid.arcs = scratch_oid;

	return 0;
}

static int sys_uptime_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	/* Hundredths of a second since the agent was last started, wrapping
	 * after about 497 days as the TimeTicks type prescribes.
	 */
	val->u32 = (uint32_t)((k_uptime_get() - snmp_agent_start_uptime()) / 10);

	return 0;
}

static int sys_services_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	val->i32 = CONFIG_SNMP_SYS_SERVICES;

	return 0;
}

static int sys_or_last_change_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	/* Every entry of sysORTable exists since the agent started. */
	val->u32 = 0U;

	return 0;
}

/* sysORTable rows are the snmp_capability entries of the build. The
 * library contributes snmpMIB, the module of RFC 3418, when the coldStart
 * and authenticationFailure notifications are built besides this group and
 * SET requests are accepted: only then are the mandatory groups of the
 * module implemented, read-write objects included.
 */
#if defined(CONFIG_SNMP_NOTIFICATIONS) && defined(CONFIG_SNMP_SET_ENABLE)
SNMP_CAPABILITY_DEFINE(snmp_mib, "The MIB module for SNMP entities", 1, 3, 6, 1, 6, 3, 1);
#endif

STRUCT_SECTION_START_EXTERN(snmp_capability);

static void sys_or_foreach_row(const struct snmp_table *tbl, snmp_row_cb_t cb, void *user_data)
{
	ARG_UNUSED(tbl);

	STRUCT_SECTION_FOREACH(snmp_capability, cap) {
		cb((void *)cap, user_data);
	}
}

static int sys_or_row_index(const struct snmp_table *tbl, void *row, uint32_t *arcs,
			    size_t max_arcs)
{
	const struct snmp_capability *cap = row;

	ARG_UNUSED(tbl);

	if (max_arcs < 1U) {
		return -EMSGSIZE;
	}

	/* sysORIndex is the position in the section, counting from one. */
	arcs[0] = (uint32_t)(cap - STRUCT_SECTION_START(snmp_capability)) + 1U;

	return 1;
}

static void *sys_or_row_lookup(const struct snmp_table *tbl, const uint32_t *arcs, size_t len)
{
	const struct snmp_capability *cap;
	size_t count;

	ARG_UNUSED(tbl);

	STRUCT_SECTION_COUNT(snmp_capability, &count);

	if (len != 1U || arcs[0] < 1U || arcs[0] > count) {
		return NULL;
	}

	STRUCT_SECTION_GET(snmp_capability, arcs[0] - 1U, &cap);

	return (void *)cap;
}

static const struct snmp_table sys_or_table = {
	.foreach_row = sys_or_foreach_row,
	.row_index = sys_or_row_index,
	.row_lookup = sys_or_row_lookup,
};

static int sys_or_id_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	const struct snmp_capability *cap = row;

	ARG_UNUSED(obj);

	val->oid.arcs = cap->oid;
	val->oid.len = cap->oid_len;

	return 0;
}

static int sys_or_descr_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	const struct snmp_capability *cap = row;

	ARG_UNUSED(obj);

	value_from_cstr(val, cap->descr);

	return 0;
}

static int sys_or_uptime_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	val->u32 = 0U;

	return 0;
}

SNMP_SCALAR_DEFINE(mib2_sys_descr, SNMP_TYPE_OCTET_STRING, sys_descr_get, NULL, NULL,
		   MIB2_SYSTEM(1));
SNMP_SCALAR_DEFINE(mib2_sys_object_id, SNMP_TYPE_OID, sys_object_id_get, NULL, NULL,
		   MIB2_SYSTEM(2));
SNMP_SCALAR_DEFINE(mib2_sys_uptime, SNMP_TYPE_TIMETICKS, sys_uptime_get, NULL, NULL,
		   MIB2_SYSTEM(3));
SNMP_SCALAR_DEFINE(mib2_sys_contact, SNMP_TYPE_OCTET_STRING, string_get, string_set,
		   (void *)&sys_contact_string, MIB2_SYSTEM(4));
SNMP_SCALAR_DEFINE(mib2_sys_name, SNMP_TYPE_OCTET_STRING, string_get, string_set,
		   (void *)&sys_name_string, MIB2_SYSTEM(5));
SNMP_SCALAR_DEFINE(mib2_sys_location, SNMP_TYPE_OCTET_STRING, string_get, string_set,
		   (void *)&sys_location_string, MIB2_SYSTEM(6));
SNMP_SCALAR_DEFINE(mib2_sys_services, SNMP_TYPE_INTEGER, sys_services_get, NULL, NULL,
		   MIB2_SYSTEM(7));
SNMP_SCALAR_DEFINE(mib2_sys_or_last_change, SNMP_TYPE_TIMETICKS, sys_or_last_change_get, NULL, NULL,
		   MIB2_SYSTEM(8));
/* sysORIndex is not-accessible and therefore not registered. */
SNMP_COLUMN_DEFINE(mib2_sys_or_id, sys_or_table, SNMP_TYPE_OID, sys_or_id_get, NULL, NULL,
		   MIB2_SYS_OR_ENTRY(2));
SNMP_COLUMN_DEFINE(mib2_sys_or_descr, sys_or_table, SNMP_TYPE_OCTET_STRING, sys_or_descr_get, NULL,
		   NULL, MIB2_SYS_OR_ENTRY(3));
SNMP_COLUMN_DEFINE(mib2_sys_or_uptime, sys_or_table, SNMP_TYPE_TIMETICKS, sys_or_uptime_get, NULL,
		   NULL, MIB2_SYS_OR_ENTRY(4));
