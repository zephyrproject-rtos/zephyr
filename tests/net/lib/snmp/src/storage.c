/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/init.h>
#include <zephyr/net/snmp.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "mib2_snmp.h"
#include "snmp_storage.h"

#define SYS_CONTACT  1, 3, 6, 1, 2, 1, 1, 4
#define SYS_NAME     1, 3, 6, 1, 2, 1, 1, 5
#define SYS_LOCATION 1, 3, 6, 1, 2, 1, 1, 6
#define AUTHEN_TRAPS 1, 3, 6, 1, 2, 1, 11, 30

#define ITEM_COUNT 4

struct item {
	uint8_t data[CONFIG_SNMP_SYS_STRING_MAX_LEN + 8];
	size_t len;
	bool present;
};

/* A storage with failure injection and a call log. */
static struct item items[ITEM_COUNT];
static int failing_item = -1;
static bool load_overflows;
static int store_calls;
static int load_calls;

static int fake_load(enum snmp_storage_item item, void *buf, size_t size)
{
	load_calls++;

	if (load_overflows) {
		return (int)size + 1;
	}

	if (!items[item].present) {
		return -ENOENT;
	}

	if (items[item].len > size) {
		return -EMSGSIZE;
	}

	memcpy(buf, items[item].data, items[item].len);

	return (int)items[item].len;
}

static int fake_store(enum snmp_storage_item item, const void *data, size_t len)
{
	store_calls++;

	if ((int)item == failing_item) {
		return -EIO;
	}

	zassert_true(len <= sizeof(items[item].data));
	memcpy(items[item].data, data, len);
	items[item].len = len;
	items[item].present = true;

	return 0;
}

static const struct snmp_storage fake = {.load = fake_load, .store = fake_store};

/* The storage the tests run on unless they register the one above: the
 * agent's own or, without CONFIG_SNMP_STORAGE_RAM, one the application has
 * to supply.
 */
#if defined(CONFIG_SNMP_STORAGE_RAM)
#define DEFAULT_STORAGE NULL
#else
static struct item app_items[ITEM_COUNT];

static int app_load(enum snmp_storage_item item, void *buf, size_t size)
{
	if (!app_items[item].present) {
		return -ENOENT;
	}

	if (app_items[item].len > size) {
		return -EMSGSIZE;
	}

	memcpy(buf, app_items[item].data, app_items[item].len);

	return (int)app_items[item].len;
}

static int app_store(enum snmp_storage_item item, const void *data, size_t len)
{
	memcpy(app_items[item].data, data, len);
	app_items[item].len = len;
	app_items[item].present = true;

	return 0;
}

static const struct snmp_storage app_storage = {.load = app_load, .store = app_store};

#define DEFAULT_STORAGE (&app_storage)

static int app_storage_init(void)
{
	return snmp_agent_set_storage(&app_storage);
}

SYS_INIT(app_storage_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
#endif /* CONFIG_SNMP_STORAGE_RAM */

static void preset(enum snmp_storage_item item, const void *data, size_t len)
{
	memcpy(items[item].data, data, len);
	items[item].len = len;
	items[item].present = true;
}

static bool stored_equals(enum snmp_storage_item item, const char *s)
{
	return items[item].present && items[item].len == strlen(s) &&
	       memcmp(items[item].data, s, items[item].len) == 0;
}

static void reset(void)
{
	zassert_ok(snmp_agent_set_storage(DEFAULT_STORAGE));
	zassert_ok(snmp_mib2_system_set_name(""));
	zassert_ok(snmp_mib2_system_set_contact(""));
	zassert_ok(snmp_mib2_system_set_location(""));
	zassert_ok(snmp_mib2_snmp_set_authen_traps(true));
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	memset(items, 0, sizeof(items));
	failing_item = -1;
	load_overflows = false;
	store_calls = 0;
	load_calls = 0;

	zassert_ok(snmp_agent_set_community(SNMP_COMMUNITY_READ, "public"));
	zassert_ok(snmp_agent_set_community(SNMP_COMMUNITY_WRITE, "private"));
	reset();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)snmp_agent_stop();
	reset();
}

ZTEST(snmp_storage, test_registration)
{
	const struct snmp_storage no_load = {.store = fake_store};
	const struct snmp_storage no_store = {.load = fake_load};

	zassert_equal(snmp_agent_set_storage(&no_load), -EINVAL);
	zassert_equal(snmp_agent_set_storage(&no_store), -EINVAL);
	zassert_ok(snmp_agent_set_storage(&fake));
	zassert_ok(snmp_agent_set_storage(NULL));
}

/* The storage cannot be changed while the agent runs. */
ZTEST(snmp_storage, test_registration_while_running)
{
	static const struct snmp_storage other = {.load = fake_load, .store = fake_store};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];

	zassert_ok(snmp_agent_set_storage(&fake));
	zassert_ok(snmp_agent_start());

	zassert_equal(snmp_agent_set_storage(NULL), -EBUSY);
	zassert_equal(snmp_agent_set_storage(&other), -EBUSY);
	zassert_ok(snmp_mib2_system_set_name("kept"));
	zassert_true(stored_equals(SNMP_STORAGE_SYS_NAME, "kept"), "The storage is unchanged");

	zassert_ok(snmp_agent_stop());
	zassert_ok(snmp_agent_set_storage(DEFAULT_STORAGE));
	zassert_ok(snmp_mib2_system_set_name("elsewhere"));
	zassert_true(stored_equals(SNMP_STORAGE_SYS_NAME, "kept"), "No longer written to");
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "elsewhere");
}

static void expect_gen_err(uint8_t pdu_type, const uint32_t *oid, size_t len)
{
	const struct req_vb vb = {oid, len, {0}};
	const struct response *rsp;

	rsp = exchange(V2C, "public", pdu_type, 0, 0, &vb, 1);
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 1);
}

/* Every read is answered from the storage. An item nothing is stored for has
 * its initial value; one whose stored value is not usable is an error.
 */
ZTEST(snmp_storage, test_read)
{
	static const uint8_t disabled = 2;
	static const uint8_t neither[] = {3};
	static const uint8_t with_nul[] = {'c', 'a', 0, 'f', 'e'};
	uint8_t too_long[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	bool enabled;

	memset(too_long, 'x', sizeof(too_long));
	preset(SNMP_STORAGE_SYS_NAME, "stored-name", strlen("stored-name"));
	preset(SNMP_STORAGE_SYS_CONTACT, with_nul, sizeof(with_nul));
	preset(SNMP_STORAGE_SYS_LOCATION, too_long, sizeof(too_long));
	preset(SNMP_STORAGE_AUTHEN_TRAPS, &disabled, sizeof(disabled));

	zassert_ok(snmp_agent_set_storage(&fake));

	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "stored-name");
	/* Holds a NUL */
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0));
	/* Too long */
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(SYS_LOCATION, 0), OID_LEN(SYS_LOCATION, 0));
	zassert_equal(get_int32(OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0)), 2);
	zassert_equal(load_calls, ITEM_COUNT, "One load per read");
	zassert_ok(snmp_mib2_snmp_authen_traps_get(&enabled));
	zassert_false(enabled);

	/* A walk stops at the object as well */
	expect_gen_err(SNMP_BER_TAG_GET_NEXT_REQUEST, OID(SYS_CONTACT), OID_LEN(SYS_CONTACT));

	/* A value that changes in the storage changes for managers */
	preset(SNMP_STORAGE_SYS_NAME, "renamed", strlen("renamed"));
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "renamed");
	preset(SNMP_STORAGE_SYS_NAME, "", 0);
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "", "An empty value is one");

	/* Neither enabled nor disabled, and not one byte */
	preset(SNMP_STORAGE_AUTHEN_TRAPS, neither, sizeof(neither));
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0));
	zassert_equal(snmp_mib2_snmp_authen_traps_get(&enabled), -EIO);
	preset(SNMP_STORAGE_AUTHEN_TRAPS, with_nul, 2);
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0));
	preset(SNMP_STORAGE_AUTHEN_TRAPS, with_nul, 0);
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0));

	/* A load that claims more than it had room for */
	load_overflows = true;
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0));
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0));
	load_overflows = false;

	/* Nothing stored */
	memset(items, 0, sizeof(items));
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, CONFIG_SNMP_SYS_NAME);
	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, CONFIG_SNMP_SYS_CONTACT);
	zassert_equal(get_int32(OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0)), 1);
	zassert_ok(snmp_mib2_snmp_authen_traps_get(&enabled));
	zassert_true(enabled);
}

/* A SET replaces a value that is not usable. */
ZTEST(snmp_storage, test_repair)
{
	static const uint8_t with_nul[] = {'c', 'a', 0, 'f', 'e'};
	const struct req_vb set_contact[] = {VB_STR("ops", SYS_CONTACT, 0)};
	const struct req_vb enable[] = {VB_INT(1, AUTHEN_TRAPS, 0)};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	const struct response *rsp;

	preset(SNMP_STORAGE_SYS_CONTACT, with_nul, sizeof(with_nul));
	preset(SNMP_STORAGE_AUTHEN_TRAPS, with_nul, sizeof(with_nul));
	zassert_ok(snmp_agent_set_storage(&fake));

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_contact,
		       ARRAY_SIZE(set_contact));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "ops");

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, enable, ARRAY_SIZE(enable));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(get_int32(OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0)), 1);
}

/* A SET is acknowledged only after the storage accepted the value. */
ZTEST(snmp_storage, test_set)
{
	const struct req_vb set_contact[] = {VB_STR("ops@example.com", SYS_CONTACT, 0)};
	const struct req_vb disable[] = {VB_INT(2, AUTHEN_TRAPS, 0)};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	const struct response *rsp;

	zassert_ok(snmp_agent_set_storage(&fake));

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_contact,
		       ARRAY_SIZE(set_contact));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(store_calls, 1);
	zassert_true(stored_equals(SNMP_STORAGE_SYS_CONTACT, "ops@example.com"));
	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "ops@example.com");

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, disable,
		       ARRAY_SIZE(disable));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(store_calls, 2);
	zassert_true(items[SNMP_STORAGE_AUTHEN_TRAPS].present);
	zassert_equal(items[SNMP_STORAGE_AUTHEN_TRAPS].len, 1);
	zassert_equal(items[SNMP_STORAGE_AUTHEN_TRAPS].data[0], 2);

	zassert_ok(snmp_mib2_system_set_location("lab"));
	zassert_equal(store_calls, 3);
	zassert_true(stored_equals(SNMP_STORAGE_SYS_LOCATION, "lab"));
}

/* A storage failure leaves the value unchanged and is reported. */
ZTEST(snmp_storage, test_store_failure)
{
	const struct req_vb set_contact[] = {VB_STR("new", SYS_CONTACT, 0)};
	const struct req_vb two[] = {VB_STR("n1", SYS_NAME, 0), VB_STR("new", SYS_CONTACT, 0)};
	const struct req_vb disable[] = {VB_INT(2, AUTHEN_TRAPS, 0)};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	const struct response *rsp;

	zassert_ok(snmp_agent_set_storage(&fake));
	zassert_ok(snmp_mib2_system_set_contact("old"));
	failing_item = SNMP_STORAGE_SYS_CONTACT;

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_contact,
		       ARRAY_SIZE(set_contact));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_COMMIT_FAILED, 1);
	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "old");

	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_contact,
		       ARRAY_SIZE(set_contact));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 1);

	/* The first binding is stored, the second fails */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, two, ARRAY_SIZE(two));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_UNDO_FAILED, 0);
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "n1");
	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "old");

	zassert_equal(snmp_mib2_system_set_contact("api"), -EIO);
	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "old");

	failing_item = SNMP_STORAGE_AUTHEN_TRAPS;
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, disable,
		       ARRAY_SIZE(disable));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_COMMIT_FAILED, 1);
	zassert_equal(get_int32(OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0)), 1);
	zassert_equal(snmp_mib2_snmp_set_authen_traps(false), -EIO);
	zassert_equal(get_int32(OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0)), 1);
}

#if defined(CONFIG_SNMP_STORAGE_RAM)
/* The agent's own storage. */
ZTEST(snmp_storage, test_ram)
{
	const struct req_vb set_name[] = {VB_STR("in-ram", SYS_NAME, 0)};
	uint8_t too_long[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1] = {0};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	const struct response *rsp;

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_name,
		       ARRAY_SIZE(set_name));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(store_calls, 0);
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "in-ram");

	zassert_equal(snmp_storage_load(SNMP_STORAGE_SYS_NAME, buf, 5), -EMSGSIZE);
	zassert_equal(snmp_storage_load(SNMP_STORAGE_SYS_NAME, buf, 6), 6);
	zassert_mem_equal(buf, "in-ram", 6);

	/* A value that does not fit leaves the one that is stored */
	zassert_not_equal(snmp_storage_store(SNMP_STORAGE_SYS_NAME, too_long, sizeof(too_long)), 0);
	zassert_ok(snmp_storage_store(SNMP_STORAGE_SYS_NAME, too_long, sizeof(too_long) - 1));
	zassert_ok(snmp_storage_store(SNMP_STORAGE_SYS_NAME, "x", 1));
	zassert_not_equal(snmp_storage_store(SNMP_STORAGE_SYS_NAME, too_long, sizeof(too_long)), 0);
	zassert_equal(snmp_storage_load(SNMP_STORAGE_SYS_NAME, buf, sizeof(buf)), 1);

	/* It keeps its values while another storage is registered */
	zassert_ok(snmp_agent_set_storage(&fake));
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, CONFIG_SNMP_SYS_NAME);
	zassert_ok(snmp_agent_set_storage(NULL));
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "x");
}
#else
/* Without any storage the objects have their initial values and cannot be
 * changed.
 */
ZTEST(snmp_storage, test_none)
{
	const struct req_vb set_name[] = {VB_STR("lost", SYS_NAME, 0)};
	const struct req_vb disable[] = {VB_INT(2, AUTHEN_TRAPS, 0)};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	const struct response *rsp;

	zassert_ok(snmp_agent_set_storage(NULL));

	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, CONFIG_SNMP_SYS_NAME);
	zassert_equal(get_int32(OID(AUTHEN_TRAPS, 0), OID_LEN(AUTHEN_TRAPS, 0)), 1);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_name,
		       ARRAY_SIZE(set_name));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_COMMIT_FAILED, 1);
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, disable,
		       ARRAY_SIZE(disable));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_COMMIT_FAILED, 1);

	zassert_equal(snmp_mib2_system_set_name("lost"), -EIO);
	zassert_equal(snmp_mib2_snmp_set_authen_traps(false), -EIO);
}
#endif /* CONFIG_SNMP_STORAGE_RAM */

ZTEST_SUITE(snmp_storage, NULL, NULL, before, after, NULL);
