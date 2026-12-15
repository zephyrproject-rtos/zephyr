/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "snmp_transport.h"
#include "test_objects.h"

#define SYSTEM(n) 1, 3, 6, 1, 2, 1, 1, (n)

#define SYS_DESCR          SYSTEM(1)
#define SYS_OBJECT_ID      SYSTEM(2)
#define SYS_UPTIME         SYSTEM(3)
#define SYS_CONTACT        SYSTEM(4)
#define SYS_NAME           SYSTEM(5)
#define SYS_LOCATION       SYSTEM(6)
#define SYS_SERVICES       SYSTEM(7)
#define SYS_OR_LAST_CHANGE SYSTEM(8)
#define SYS_OR_ENTRY       SYSTEM(9), 1

static void before(void *fixture)
{
	static const uint32_t zero_dot_zero[] = {0, 0};

	ARG_UNUSED(fixture);

	zassert_ok(snmp_agent_set_community(SNMP_COMMUNITY_READ, "public"));
	zassert_ok(snmp_agent_set_community(SNMP_COMMUNITY_WRITE, "private"));
	zassert_ok(snmp_mib2_system_set_object_id(zero_dot_zero, ARRAY_SIZE(zero_dot_zero)));
	zassert_ok(snmp_mib2_system_set_name(""));
	zassert_ok(snmp_mib2_system_set_contact(""));
	zassert_ok(snmp_mib2_system_set_location(""));
}

ZTEST(snmp_mib2_system, test_read_only_scalars)
{
	const struct req_vb vbs[] = {
		VB_NULL(SYS_DESCR, 0),
		VB_NULL(SYS_OBJECT_ID, 0),
		VB_NULL(SYS_UPTIME, 0),
		VB_NULL(SYS_SERVICES, 0),
	};
	const struct response *rsp;
	uint32_t before_ticks;

	/* sysUpTime counts from the last start of the agent, if there was one. */
	before_ticks = (uint32_t)((k_uptime_get() - snmp_agent_start_uptime()) / 10);

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, 4);

	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_OCTET_STRING);
	zassert_true(rsp->vb[0].str_len >= 6);
	zassert_mem_equal(rsp->vb[0].str, "Zephyr", 6, "sysDescr does not start with Zephyr");

	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_OID);

	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_TIMETICKS);
	zassert_true(rsp->vb[2].u32 >= before_ticks, "sysUpTime went backwards");
	zassert_true(rsp->vb[2].u32 < before_ticks + 100, "sysUpTime is off by over a second");

	zassert_equal(rsp->vb[3].tag, SNMP_BER_TAG_INTEGER);
	zassert_equal(rsp->vb[3].i32, CONFIG_SNMP_SYS_SERVICES);
}

ZTEST(snmp_mib2_system, test_object_id)
{
	static const uint32_t vendor[] = {1, 3, 6, 1, 4, 1, 99999, 1};
	static const uint32_t too_long[CONFIG_SNMP_OID_MAX_LEN + 1] = {1, 3};
	const struct req_vb vbs[] = {VB_NULL(SYS_OBJECT_ID, 0)};
	const struct response *rsp;

	static const uint32_t bad_first[] = {3, 1};
	static const uint32_t bad_second[] = {1, 40};

	zassert_equal(snmp_mib2_system_set_object_id(NULL, 2), -EINVAL);
	zassert_equal(snmp_mib2_system_set_object_id(vendor, 1), -EINVAL);
	zassert_equal(snmp_mib2_system_set_object_id(bad_first, 2), -EINVAL,
		      "Unencodable identifiers must be refused");
	zassert_equal(snmp_mib2_system_set_object_id(bad_second, 2), -EINVAL);
	zassert_equal(snmp_mib2_system_set_object_id(too_long, ARRAY_SIZE(too_long)), -EMSGSIZE);

	/* zeroDotZero until the application sets one */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_OID);
	zassert_equal(rsp->vb[0].val_oid_len, 2);
	zassert_equal(rsp->vb[0].val_oid[0], 0);
	zassert_equal(rsp->vb[0].val_oid[1], 0);

	zassert_ok(snmp_mib2_system_set_object_id(vendor, ARRAY_SIZE(vendor)));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].val_oid_len, ARRAY_SIZE(vendor));
	zassert_mem_equal(rsp->vb[0].val_oid, vendor, sizeof(vendor));

	/* Not writable through SNMP */
	{
		const struct req_vb set[] = {VB_INT(1, SYS_OBJECT_ID, 0)};

		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set,
			       ARRAY_SIZE(set));
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);
	}
}

/* The application can replace sysDescr, a manager cannot. */
ZTEST(snmp_mib2_system, test_descr)
{
	const struct req_vb set[] = {VB_STR("x", SYS_DESCR, 0)};
	char too_long[CONFIG_SNMP_SYS_STRING_MAX_LEN + 2];
	const struct response *rsp;
	char initial[256];
	char buf[256];

	get_display_string(OID(SYS_DESCR, 0), OID_LEN(SYS_DESCR, 0), initial, sizeof(initial));

	zassert_equal(snmp_mib2_system_set_descr(NULL), -EINVAL);
	memset(too_long, 'x', sizeof(too_long) - 1);
	too_long[sizeof(too_long) - 1] = '\0';
	zassert_equal(snmp_mib2_system_set_descr(too_long), -EMSGSIZE);
	get_display_string(OID(SYS_DESCR, 0), OID_LEN(SYS_DESCR, 0), buf, sizeof(buf));
	zassert_str_equal(buf, initial, "Rejected value changed the description");

	/* The longest permitted value fits exactly */
	too_long[sizeof(too_long) - 2] = '\0';
	zassert_ok(snmp_mib2_system_set_descr(too_long));
	get_display_string(OID(SYS_DESCR, 0), OID_LEN(SYS_DESCR, 0), buf, sizeof(buf));
	zassert_str_equal(buf, too_long);

	zassert_ok(snmp_mib2_system_set_descr("Test device"));
	get_display_string(OID(SYS_DESCR, 0), OID_LEN(SYS_DESCR, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "Test device");

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set, ARRAY_SIZE(set));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);

	/* An empty string is a value as well */
	zassert_ok(snmp_mib2_system_set_descr(""));
	get_display_string(OID(SYS_DESCR, 0), OID_LEN(SYS_DESCR, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "");

	/* For the tests that follow */
	zassert_ok(snmp_mib2_system_set_descr(initial));
}

ZTEST(snmp_mib2_system, test_writable_strings)
{
	const struct req_vb get[] = {
		VB_NULL(SYS_CONTACT, 0),
		VB_NULL(SYS_NAME, 0),
		VB_NULL(SYS_LOCATION, 0),
	};
	const struct req_vb set[] = {
		VB_STR("admin@example.com", SYS_CONTACT, 0),
		VB_STR("node1", SYS_NAME, 0),
		VB_STR("rack 3", SYS_LOCATION, 0),
	};
	const struct req_vb wrong_type[] = {VB_INT(1, SYS_NAME, 0)};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	char too_long[CONFIG_SNMP_SYS_STRING_MAX_LEN + 2];
	const struct response *rsp;

	/* Defaults from the application */
	zassert_ok(snmp_mib2_system_set_name("zephyr.example.com"));
	zassert_ok(snmp_mib2_system_set_contact("nobody"));
	zassert_ok(snmp_mib2_system_set_location("lab"));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_ok(rsp, 3);
	zassert_equal(rsp->vb[0].str_len, 6);
	zassert_mem_equal(rsp->vb[0].str, "nobody", 6);
	zassert_equal(rsp->vb[1].str_len, 18);
	zassert_mem_equal(rsp->vb[1].str, "zephyr.example.com", 18);
	zassert_equal(rsp->vb[2].str_len, 3);
	zassert_mem_equal(rsp->vb[2].str, "lab", 3);

	/* A manager changes all three in one request */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set, ARRAY_SIZE(set));
	zassert_not_null(rsp);
	expect_ok(rsp, 3);

	get_display_string(OID(SYS_CONTACT, 0), OID_LEN(SYS_CONTACT, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "admin@example.com");
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "node1");
	get_display_string(OID(SYS_LOCATION, 0), OID_LEN(SYS_LOCATION, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "rack 3");

	/* Wrong type and overlong values are rejected without change */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, wrong_type,
		       ARRAY_SIZE(wrong_type));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_TYPE, 1);

	memset(too_long, 'x', sizeof(too_long) - 1);
	too_long[sizeof(too_long) - 1] = '\0';
	{
		const struct req_vb overlong[] = {VB_STR(too_long, SYS_NAME, 0)};

		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, overlong,
			       ARRAY_SIZE(overlong));
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_WRONG_LENGTH, 1);
	}
	zassert_equal(snmp_mib2_system_set_name(too_long), -EMSGSIZE);
	zassert_equal(snmp_mib2_system_set_name(NULL), -EINVAL);

	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "node1", "Rejected SET changed the value");

	/* The longest permitted value fits exactly */
	too_long[sizeof(too_long) - 2] = '\0';
	zassert_ok(snmp_mib2_system_set_location(too_long));
	get_display_string(OID(SYS_LOCATION, 0), OID_LEN(SYS_LOCATION, 0), buf, sizeof(buf));
	zassert_equal(strlen(buf), CONFIG_SNMP_SYS_STRING_MAX_LEN);
}

/* A string may hold anything but a NUL. */
ZTEST(snmp_mib2_system, test_string_content)
{
	/* A version 2c SET of sysName.0 to the three octets 'a', NUL, 'b' */
	static const uint8_t set_nul[] = {
		0x30, 0x2C, 0x02, 0x01, 0x01, 0x04, 0x07, 'p',  'r',  'i',  'v',  'a',
		't',  'e',  0xA3, 0x1E, 0x02, 0x03, 0x01, 0x23, 0x45, 0x02, 0x01, 0x00,
		0x02, 0x01, 0x00, 0x30, 0x11, 0x30, 0x0F, 0x06, 0x08, 0x2B, 0x06, 0x01,
		0x02, 0x01, 0x01, 0x05, 0x00, 0x04, 0x03, 'a',  0x00, 'b'};
	const struct req_vb non_ascii[] = {VB_STR("caf\xc3\xa9", SYS_NAME, 0)};
	const struct req_vb bare_cr[] = {VB_STR("line\r", SYS_NAME, 0)};
	char buf[CONFIG_SNMP_SYS_STRING_MAX_LEN + 1];
	const struct response *rsp;
	size_t rsp_start, rsp_len;

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, non_ascii,
		       ARRAY_SIZE(non_ascii));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "caf\xc3\xa9");

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, bare_cr,
		       ARRAY_SIZE(bare_cr));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "line\r");

	rsp_len = snmp_process_message(set_nul, sizeof(set_nul), rsp_buf, sizeof(rsp_buf),
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_VALUE, 1);
	get_display_string(OID(SYS_NAME, 0), OID_LEN(SYS_NAME, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "line\r", "Rejected SET changed the value");

	zassert_ok(snmp_mib2_system_set_location("caf\xc3\xa9\r"));
	get_display_string(OID(SYS_LOCATION, 0), OID_LEN(SYS_LOCATION, 0), buf, sizeof(buf));
	zassert_str_equal(buf, "caf\xc3\xa9\r");
}

/* sysUpTime counts from the agent's start, not from boot. */
ZTEST(snmp_mib2_system, test_uptime_epoch)
{
	const struct req_vb vbs[] = {VB_NULL(SYS_UPTIME, 0)};
	const struct response *rsp;
	uint32_t boot_ticks;

	/* Make sure boot time is clearly ahead of the agent's start */
	k_sleep(K_MSEC(500));
	zassert_ok(snmp_agent_start());
	boot_ticks = (uint32_t)(k_uptime_get() / 10);

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_TIMETICKS);
	zassert_true(rsp->vb[0].u32 < 30, "sysUpTime %u ticks just after start", rsp->vb[0].u32);
	zassert_true(boot_ticks >= 50, "Boot time %u ticks", boot_ticks);

	zassert_ok(snmp_agent_stop());
}

ZTEST(snmp_mib2_system, test_walk)
{
	const struct req_vb vbs[] = {VB_NULL(1, 3, 6, 1, 2, 1, 1)};
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 15, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, 15);

	for (uint32_t i = 0; i < 8; i++) {
		uint32_t expected[] = {SYSTEM(i + 1), 0};

		expect_oid(&rsp->vb[i], expected, ARRAY_SIZE(expected));
	}

	/* The two rows of sysORTable follow, column by column, then the walk
	 * leaves the group.
	 */
	for (uint32_t col = 2; col <= 4; col++) {
		for (uint32_t row = 1; row <= 2; row++) {
			expect_oid(&rsp->vb[8 + (col - 2) * 2 + row - 1],
				   OID(SYS_OR_ENTRY, col, row), OID_LEN(SYS_OR_ENTRY, col, row));
		}
	}
	zassert_false(snmp_oid_has_prefix(rsp->vb[14].oid, rsp->vb[14].oid_len,
					  OID(1, 3, 6, 1, 2, 1, 1), OID_LEN(1, 3, 6, 1, 2, 1, 1)),
		      "A fifteenth object inside the system group");

	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_OCTET_STRING);
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_OID);
	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_TIMETICKS);
	zassert_equal(rsp->vb[3].tag, SNMP_BER_TAG_OCTET_STRING);
	zassert_equal(rsp->vb[4].tag, SNMP_BER_TAG_OCTET_STRING);
	zassert_equal(rsp->vb[5].tag, SNMP_BER_TAG_OCTET_STRING);
	zassert_equal(rsp->vb[6].tag, SNMP_BER_TAG_INTEGER);
	zassert_equal(rsp->vb[7].tag, SNMP_BER_TAG_TIMETICKS);
	zassert_equal(rsp->vb[7].u32, 0, "sysORLastChange must be zero");
}

/* RFC 3418: sysORTable lists the entries declared with
 * SNMP_CAPABILITY_DEFINE(): the library's snmpMIB, since the
 * snmp group, the notifications and SET requests are enabled, and the one of
 * these tests.
 */
ZTEST(snmp_mib2_system, test_or_table)
{
	static const uint32_t snmp_mib[] = {1, 3, 6, 1, 6, 3, 1};
	static const uint32_t test_capability[] = {TEST_CAPABILITY_OID};
	const struct req_vb ids[] = {VB_NULL(SYS_OR_ENTRY, 2)};
	const struct req_vb misc[] = {
		VB_NULL(SYS_OR_LAST_CHANGE, 0),
		VB_NULL(SYS_OR_ENTRY, 4, 1),
		VB_NULL(SYS_OR_ENTRY, 1, 1),
		VB_NULL(SYS_OR_ENTRY, 2, 3),
	};
	bool seen_mib = false, seen_test = false;
	const struct response *rsp;

	/* Both rows are listed; the section decides their order */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 3, ids, ARRAY_SIZE(ids));
	zassert_not_null(rsp);
	expect_ok(rsp, 3);
	for (size_t i = 0; i < 2; i++) {
		uint32_t row = rsp->vb[i].oid[rsp->vb[i].oid_len - 1];
		char descr[64];

		expect_oid(&rsp->vb[i], OID(SYS_OR_ENTRY, 2, i + 1),
			   OID_LEN(SYS_OR_ENTRY, 2, i + 1));
		zassert_equal(rsp->vb[i].tag, SNMP_BER_TAG_OID);

		get_display_string(OID(SYS_OR_ENTRY, 3, row), OID_LEN(SYS_OR_ENTRY, 3, row), descr,
				   sizeof(descr));

		if (snmp_oid_cmp(rsp->vb[i].val_oid, rsp->vb[i].val_oid_len, snmp_mib,
				 ARRAY_SIZE(snmp_mib)) == 0) {
			seen_mib = true;
			zassert_str_equal(descr, "The MIB module for SNMP entities");
		} else if (snmp_oid_cmp(rsp->vb[i].val_oid, rsp->vb[i].val_oid_len, test_capability,
					ARRAY_SIZE(test_capability)) == 0) {
			seen_test = true;
			zassert_str_equal(descr, TEST_CAPABILITY_DESCR);
		} else {
			zassert_unreachable("Unexpected sysORID in row %zu", i + 1);
		}
	}
	zassert_true(seen_mib, "snmpMIB is not listed");
	zassert_true(seen_test, "The test capability is not listed");
	zassert_false(snmp_oid_has_prefix(rsp->vb[2].oid, rsp->vb[2].oid_len, OID(SYS_OR_ENTRY, 2),
					  OID_LEN(SYS_OR_ENTRY, 2)),
		      "A third row");

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, misc, ARRAY_SIZE(misc));
	zassert_not_null(rsp);
	expect_ok(rsp, 4);
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_TIMETICKS);
	zassert_equal(rsp->vb[0].u32, 0, "sysORLastChange");
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_TIMETICKS, "sysORUpTime.1");
	zassert_equal(rsp->vb[1].u32, 0);
	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_NO_SUCH_OBJECT, "sysORIndex is not accessible");
	zassert_equal(rsp->vb[3].tag, SNMP_BER_TAG_NO_SUCH_INSTANCE, "There are two rows");
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)snmp_agent_stop();
}

ZTEST_SUITE(snmp_mib2_system, NULL, NULL, before, after, NULL);
