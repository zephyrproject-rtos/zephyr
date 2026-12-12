/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The snmpEngineGroup of the SNMP-FRAMEWORK-MIB. */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "snmp_engine.h"

#if defined(CONFIG_SNMP_FRAMEWORK_MIB)

#define FRAMEWORK_MIB 1, 3, 6, 1, 6, 3, 10
#define ENGINE(n)     FRAMEWORK_MIB, 2, 1, (n)

#define ENGINE_ID               ENGINE(1)
#define ENGINE_BOOTS            ENGINE(2)
#define ENGINE_TIME             ENGINE(3)
#define ENGINE_MAX_MESSAGE_SIZE ENGINE(4)

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(snmp_agent_set_community(SNMP_COMMUNITY_READ, "public"));
	zassert_ok(snmp_agent_set_community(SNMP_COMMUNITY_WRITE, "private"));
	zassert_ok(snmp_agent_start());
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)snmp_agent_stop();
}

/* The objects report the engine as the agent last started it. */
static void expect_values(int32_t version)
{
	const struct req_vb vbs[] = {
		VB_NULL(ENGINE_ID, 0),
		VB_NULL(ENGINE_BOOTS, 0),
		VB_NULL(ENGINE_TIME, 0),
		VB_NULL(ENGINE_MAX_MESSAGE_SIZE, 0),
	};
	uint8_t id[SNMP_ENGINE_ID_MAX_LEN];
	const struct response *rsp;
	int32_t boots;
	int32_t secs;
	int id_len;

	id_len = snmp_engine_get_id(id);
	zassert_true(id_len >= SNMP_ENGINE_ID_MIN_LEN);
	zassert_ok(snmp_engine_clock(k_uptime_get(), &boots, &secs));

	rsp = exchange(version, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(vbs));

	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_OCTET_STRING);
	zassert_equal(rsp->vb[0].str_len, (size_t)id_len);
	zassert_mem_equal(rsp->vb[0].str, id, id_len);

	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_INTEGER);
	zassert_equal(rsp->vb[1].i32, boots);

	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_INTEGER);
	zassert_true(rsp->vb[2].i32 >= secs && rsp->vb[2].i32 <= secs + 1,
		     "snmpEngineTime %d, expected %d", rsp->vb[2].i32, secs);

	zassert_equal(rsp->vb[3].tag, SNMP_BER_TAG_INTEGER);
	zassert_equal(rsp->vb[3].i32, CONFIG_SNMP_MAX_MSG_SIZE);
}

ZTEST(snmp_framework_mib, test_get)
{
	expect_values(V2C);
	expect_values(V1);
}

/* A restart counts a boot and sets the time back. */
ZTEST(snmp_framework_mib, test_restart)
{
	int32_t boots;

	boots = get_int32(OID(ENGINE_BOOTS, 0), OID_LEN(ENGINE_BOOTS, 0));

	zassert_ok(snmp_agent_stop());
	zassert_ok(snmp_agent_start());

	zassert_equal(get_int32(OID(ENGINE_BOOTS, 0), OID_LEN(ENGINE_BOOTS, 0)), boots + 1);
	zassert_true(get_int32(OID(ENGINE_TIME, 0), OID_LEN(ENGINE_TIME, 0)) <= 1);
}

/* A walk of the module visits the four scalars in order, then leaves it. */
ZTEST(snmp_framework_mib, test_walk)
{
	const struct req_vb next[] = {VB_NULL(FRAMEWORK_MIB)};
	const struct req_vb bulk[] = {VB_NULL(FRAMEWORK_MIB)};
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, next, ARRAY_SIZE(next));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_oid(&rsp->vb[0], OID(ENGINE_ID, 0), OID_LEN(ENGINE_ID, 0));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 5, bulk, ARRAY_SIZE(bulk));
	zassert_not_null(rsp);
	expect_ok(rsp, 5);
	expect_oid(&rsp->vb[0], OID(ENGINE_ID, 0), OID_LEN(ENGINE_ID, 0));
	expect_oid(&rsp->vb[1], OID(ENGINE_BOOTS, 0), OID_LEN(ENGINE_BOOTS, 0));
	expect_oid(&rsp->vb[2], OID(ENGINE_TIME, 0), OID_LEN(ENGINE_TIME, 0));
	expect_oid(&rsp->vb[3], OID(ENGINE_MAX_MESSAGE_SIZE, 0),
		   OID_LEN(ENGINE_MAX_MESSAGE_SIZE, 0));
	zassert_false(snmp_oid_has_prefix(rsp->vb[4].oid, rsp->vb[4].oid_len, OID(FRAMEWORK_MIB),
					  OID_LEN(FRAMEWORK_MIB)),
		      "A fifth object inside the module");
}

/* The module of RFC 3411 is listed in sysORTable (RFC 3418). */
ZTEST(snmp_framework_mib, test_listed)
{
	expect_capability_listed(OID(FRAMEWORK_MIB), OID_LEN(FRAMEWORK_MIB),
				 "The SNMP Management Architecture MIB");
}

/* Every object is read-only. */
ZTEST(snmp_framework_mib, test_read_only)
{
	const struct req_vb sets[][1] = {
		{VB_STR("other-engine", ENGINE_ID, 0)},
		{VB_INT(5, ENGINE_BOOTS, 0)},
		{VB_INT(5, ENGINE_TIME, 0)},
		{VB_INT(1472, ENGINE_MAX_MESSAGE_SIZE, 0)},
	};
	const struct response *rsp;

	for (size_t i = 0; i < ARRAY_SIZE(sets); i++) {
		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, sets[i], 1);
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);

		rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, sets[i], 1);
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);
	}
}

ZTEST_SUITE(snmp_framework_mib, NULL, NULL, before, after, NULL);

#endif /* CONFIG_SNMP_FRAMEWORK_MIB */
