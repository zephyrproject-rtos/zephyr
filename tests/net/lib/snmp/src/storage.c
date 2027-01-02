/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/net/snmp.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "snmp_storage.h"

#define SYS_CONTACT 1, 3, 6, 1, 2, 1, 1, 4
#define SYS_NAME    1, 3, 6, 1, 2, 1, 1, 5

struct item {
	uint8_t data[CONFIG_SNMP_SYS_STRING_MAX_LEN + 8];
	size_t len;
	bool present;
};

/* The items these tests go through: any one would do, and a request that
 * stores one and fails on the other needs a second. The fake keeps them and
 * ignores every other item; how a module reads its own items back is for the
 * tests of that module.
 */
static const enum snmp_storage_item tested_items[] = {
	SNMP_STORAGE_SYS_NAME,
	SNMP_STORAGE_SYS_CONTACT,
};

/* A storage with failure injection and a call log. */
static struct item items[ARRAY_SIZE(tested_items)];
static int failing_item = -1;
static bool load_overflows;
static int store_calls;
static int load_calls;

static struct item *tested(enum snmp_storage_item item)
{
	for (size_t i = 0; i < ARRAY_SIZE(tested_items); i++) {
		if (tested_items[i] == item) {
			return &items[i];
		}
	}

	return NULL;
}

static int fake_load(enum snmp_storage_item item, void *buf, size_t size)
{
	struct item *it = tested(item);

	if (it == NULL) {
		return -ENOENT;
	}

	load_calls++;

	if (load_overflows) {
		return (int)size + 1;
	}

	if (!it->present) {
		return -ENOENT;
	}

	if (it->len > size) {
		return -EMSGSIZE;
	}

	memcpy(buf, it->data, it->len);

	return (int)it->len;
}

static int fake_store(enum snmp_storage_item item, const void *data, size_t len)
{
	struct item *it = tested(item);

	if (it == NULL) {
		return 0;
	}

	store_calls++;

	if ((int)item == failing_item) {
		return -EIO;
	}

	/* Refused rather than asserted: an assertion in a callback of the agent
	 * ends the thread where it is, and the agent may then wait for ever for
	 * the end of the request it was in.
	 */
	if (len > sizeof(it->data)) {
		return -EMSGSIZE;
	}

	memcpy(it->data, data, len);
	it->len = len;
	it->present = true;

	return 0;
}

static const struct snmp_storage fake = {.load = fake_load, .store = fake_store};

static void preset(enum snmp_storage_item item, const void *data, size_t len)
{
	struct item *it = tested(item);

	zassert_not_null(it);
	memcpy(it->data, data, len);
	it->len = len;
	it->present = true;
}

static bool stored_equals(enum snmp_storage_item item, const char *s)
{
	const struct item *it = tested(item);

	zassert_not_null(it);

	return it->present && it->len == strlen(s) && memcmp(it->data, s, it->len) == 0;
}

static void reset(void)
{
	zassert_ok(snmp_agent_set_storage(NULL));
	zassert_ok(snmp_mib2_system_set_name(""));
	zassert_ok(snmp_mib2_system_set_contact(""));
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	memset(items, 0, sizeof(items));
	failing_item = -1;
	load_overflows = false;
	store_calls = 0;
	load_calls = 0;

	zassert_ok(snmp_agent_set_communities(NULL, 0));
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
	zassert_ok(snmp_agent_set_storage(NULL));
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
	static const uint8_t with_nul[] = {'c', 'a', 0, 'f', 'e'};
	uint8_t too_long[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];

	memset(too_long, 'x', sizeof(too_long));
	preset(SNMP_STORAGE_SYS_NAME, "stored-name", strlen("stored-name"));
	preset(SNMP_STORAGE_SYS_CONTACT, with_nul, sizeof(with_nul));

	zassert_ok(snmp_agent_set_storage(&fake));

	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "stored-name");
	/* Holds a NUL */
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0));
	zassert_equal(load_calls, 2, "One load per read");

	/* A walk stops at the object as well */
	expect_gen_err(SNMP_BER_TAG_GET_NEXT_REQUEST, OID(SYS_CONTACT), OID_LEN(SYS_CONTACT));

	/* Too long */
	preset(SNMP_STORAGE_SYS_CONTACT, too_long, sizeof(too_long));
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0));

	/* A value that changes in the storage changes for managers */
	preset(SNMP_STORAGE_SYS_NAME, "renamed", strlen("renamed"));
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "renamed");
	preset(SNMP_STORAGE_SYS_NAME, "", 0);
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "", "An empty value is one");

	/* A load that claims more than it had room for */
	load_overflows = true;
	expect_gen_err(SNMP_BER_TAG_GET_REQUEST, OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0));
	load_overflows = false;

	/* Nothing stored */
	memset(items, 0, sizeof(items));
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, CONFIG_SNMP_SYS_NAME);
	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, CONFIG_SNMP_SYS_CONTACT);
}

/* A SET replaces a value that is not usable. */
ZTEST(snmp_storage, test_repair)
{
	static const uint8_t with_nul[] = {'c', 'a', 0, 'f', 'e'};
	const struct req_vb set_contact[] = {VB_STR("ops", SYS_CONTACT, 0)};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	const struct response *rsp;

	preset(SNMP_STORAGE_SYS_CONTACT, with_nul, sizeof(with_nul));
	zassert_ok(snmp_agent_set_storage(&fake));

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_contact,
		       ARRAY_SIZE(set_contact));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "ops");
}

/* A SET is acknowledged only after the storage accepted the value. */
ZTEST(snmp_storage, test_set)
{
	const struct req_vb set_contact[] = {VB_STR("ops@example.com", SYS_CONTACT, 0)};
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

	/* The application's changes are stored as well */
	zassert_ok(snmp_mib2_system_set_name("lab"));
	zassert_equal(store_calls, 2);
	zassert_true(stored_equals(SNMP_STORAGE_SYS_NAME, "lab"));
}

/* A storage failure leaves the value unchanged and is reported. */
ZTEST(snmp_storage, test_store_failure)
{
	const struct req_vb set_contact[] = {VB_STR("new", SYS_CONTACT, 0)};
	const struct req_vb two[] = {VB_STR("n1", SYS_NAME, 0), VB_STR("new", SYS_CONTACT, 0)};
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
}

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

ZTEST_SUITE(snmp_storage, NULL, NULL, before, after, NULL);
