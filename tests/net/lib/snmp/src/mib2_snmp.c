/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/net/snmp.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "mib2_snmp.h"
#include "test_objects.h"

#define SNMP_GROUP(n) 1, 3, 6, 1, 2, 1, 11, (n)

#define IN_PKTS                SNMP_GROUP(1)
#define IN_BAD_VERSIONS        SNMP_GROUP(3)
#define IN_BAD_COMMUNITY_NAMES SNMP_GROUP(4)
#define IN_BAD_COMMUNITY_USES  SNMP_GROUP(5)
#define IN_ASN_PARSE_ERRS      SNMP_GROUP(6)
#define ENABLE_AUTHEN_TRAPS    SNMP_GROUP(30)
#define SILENT_DROPS           SNMP_GROUP(31)
#define PROXY_DROPS            SNMP_GROUP(32)
#define SET_SERIAL_NO          1, 3, 6, 1, 6, 3, 1, 1, 6, 1

#define MPD_MIB                 1, 3, 6, 1, 6, 3, 11
#define MPD_STATS(n)            MPD_MIB, 2, 1, (n)
#define UNKNOWN_SECURITY_MODELS MPD_STATS(1)
#define INVALID_MSGS            MPD_STATS(2)
#define UNKNOWN_PDU_HANDLERS    MPD_STATS(3)

struct counters {
	uint32_t in_pkts;
	uint32_t in_bad_versions;
	uint32_t in_bad_community_names;
	uint32_t in_bad_community_uses;
	uint32_t in_asn_parse_errs;
	uint32_t silent_drops;
	uint32_t proxy_drops;
	uint32_t unknown_security_models;
	uint32_t invalid_msgs;
	uint32_t unknown_pdu_handlers;
};

/* One GET, which itself counts as a received message. */
static void read_counters(struct counters *c)
{
	const struct req_vb vbs[] = {
		VB_NULL(IN_PKTS, 0),
		VB_NULL(IN_BAD_VERSIONS, 0),
		VB_NULL(IN_BAD_COMMUNITY_NAMES, 0),
		VB_NULL(IN_BAD_COMMUNITY_USES, 0),
		VB_NULL(IN_ASN_PARSE_ERRS, 0),
		VB_NULL(SILENT_DROPS, 0),
		VB_NULL(PROXY_DROPS, 0),
		VB_NULL(UNKNOWN_SECURITY_MODELS, 0),
		VB_NULL(INVALID_MSGS, 0),
		VB_NULL(UNKNOWN_PDU_HANDLERS, 0),
	};
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(vbs));

	for (size_t i = 0; i < ARRAY_SIZE(vbs); i++) {
		zassert_equal(rsp->vb[i].tag, SNMP_BER_TAG_COUNTER32, "Counter %zu", i);
	}

	c->in_pkts = rsp->vb[0].u32;
	c->in_bad_versions = rsp->vb[1].u32;
	c->in_bad_community_names = rsp->vb[2].u32;
	c->in_bad_community_uses = rsp->vb[3].u32;
	c->in_asn_parse_errs = rsp->vb[4].u32;
	c->silent_drops = rsp->vb[5].u32;
	c->proxy_drops = rsp->vb[6].u32;
	c->unknown_security_models = rsp->vb[7].u32;
	c->invalid_msgs = rsp->vb[8].u32;
	c->unknown_pdu_handlers = rsp->vb[9].u32;
}

/* A storage of snmpEnableAuthenTraps with failure injection; it ignores
 * other items.
 */
static uint8_t traps_data[8];
static size_t traps_len;
static bool traps_present;
static bool load_overflows;
static bool store_fails;
static int stores;

static int fake_load(enum snmp_storage_item item, void *buf, size_t size)
{
	if (item != SNMP_STORAGE_AUTHEN_TRAPS) {
		return -ENOENT;
	}

	if (load_overflows) {
		return (int)size + 1;
	}

	if (!traps_present) {
		return -ENOENT;
	}

	if (traps_len > size) {
		return -EMSGSIZE;
	}

	memcpy(buf, traps_data, traps_len);

	return (int)traps_len;
}

static int fake_store(enum snmp_storage_item item, const void *data, size_t len)
{
	if (item != SNMP_STORAGE_AUTHEN_TRAPS) {
		return 0;
	}

	stores++;

	if (store_fails) {
		return -EIO;
	}

	/* Refused rather than asserted: an assertion in a callback of the agent
	 * ends the thread where it is, and the agent may then wait for ever for
	 * the end of the request it was in.
	 */
	if (len > sizeof(traps_data)) {
		return -EMSGSIZE;
	}

	memcpy(traps_data, data, len);
	traps_len = len;
	traps_present = true;

	return 0;
}

static const struct snmp_storage fake = {.load = fake_load, .store = fake_store};

static void preset(const void *data, size_t len)
{
	zassert_true(len <= sizeof(traps_data));
	memcpy(traps_data, data, len);
	traps_len = len;
	traps_present = true;
}

static void expect_gen_err(void)
{
	const struct req_vb get[] = {VB_NULL(ENABLE_AUTHEN_TRAPS, 0)};
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 1);
}

static int32_t authen_traps(void)
{
	return get_int32(OID(ENABLE_AUTHEN_TRAPS, 0), OID_LEN(ENABLE_AUTHEN_TRAPS, 0));
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	memset(traps_data, 0, sizeof(traps_data));
	traps_len = 0U;
	traps_present = false;
	load_overflows = false;
	store_fails = false;
	stores = 0;

	test_c_reset();
	zassert_ok(snmp_agent_set_communities(NULL, 0));
	snmp_mib2_snmp_set_authen_traps(true);
}

ZTEST(snmp_mib2_snmp, test_counters)
{
	const struct req_vb get_a[] = {VB_NULL(TEST_OID_A, 0)};
	const struct req_vb set_c[] = {VB_INT(1, TEST_OID_C, 0)};
	const struct req_vb carries[] = {VB_TAG(SNMP_BER_TAG_COUNTER64, TEST_OID_A, 0)};
	static const uint32_t long_name[CONFIG_SNMP_OID_MAX_LEN + 1] = {TEST_OID_A, 0};
	const struct req_vb get_long[] = {{long_name, ARRAY_SIZE(long_name), {0}}};
	static const uint32_t illegal_name[SNMP_BER_OID_ARCS_MAX + 1] = {TEST_OID_A, 0};
	const struct req_vb get_illegal[] = {{illegal_name, ARRAY_SIZE(illegal_name), {0}}};
	static const uint8_t garbage[] = {0x30, 0x03, 0x02, 0x01};
	/* Version 1 Trap-PDU: enterprise 1.3.6.1.4.1.9, agent address 127.0.0.1,
	 * coldStart, time stamp 0, no bindings
	 */
	static const uint8_t trap_v1[] = {
		0x30, 0x26, 0x02, 0x01, 0x00, 0x04, 0x06, 'p',  'u',  'b',  'l',  'i',  'c',  0xA4,
		0x19, 0x06, 0x06, 0x2B, 0x06, 0x01, 0x04, 0x01, 0x09, 0x40, 0x04, 0x7F, 0x00, 0x00,
		0x01, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00, 0x43, 0x01, 0x00, 0x30, 0x00};
	/* Version 2c, community "public" and a NULL where the PDU belongs */
	static const uint8_t not_a_pdu[] = {0x30, 0x0D, 0x02, 0x01, 0x01, 0x04, 0x06, 0x70,
					    0x75, 0x62, 0x6C, 0x69, 0x63, 0x05, 0x00};
	uint8_t trailed[64];
	struct counters c0, c1;
	size_t req_start, req_len, rsp_start;
	const struct response *rsp;
	/* The messages below, without the one that is not always sent */
	uint32_t sent = 19;

	read_counters(&c0);

	/* Three messages with an unknown community, two of them version 1 */
	zassert_is_null(
		exchange(V2C, "wrong", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));
	zassert_is_null(
		exchange(V1, "wrong", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));
	/* The community is checked first: an undecodable PDU does not matter */
	zassert_is_null(exchange(V1, "wrong", SNMP_BER_TAG_GET_REQUEST, 0, 0, carries,
				 ARRAY_SIZE(carries)));
	/* An unsupported version */
	zassert_is_null(
		exchange(2, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));
	/* Undecodable, and a version 1 request carrying a Counter64 */
	zassert_equal(snmp_process_message(NULL, garbage, sizeof(garbage), rsp_buf, sizeof(rsp_buf),
					   &rsp_start),
		      0);
	zassert_is_null(exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, carries,
				 ARRAY_SIZE(carries)));
	/* A name with more sub-identifiers than SNMP allows */
	zassert_is_null(exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_illegal,
				 ARRAY_SIZE(get_illegal)));
	/* SET with the read community, in both versions */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_AUTHORIZATION_ERROR, 0);
	rsp = exchange(V1, "public", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);
	/* A version 1 error response that cannot carry its bindings */
	req_len = build_request(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a,
				ARRAY_SIZE(get_a), &req_start);
	zassert_equal(snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len - 1,
					   &rsp_start),
		      0);

	/* PDU types the agent does not answer are no parse errors, but PDUs no
	 * application handles
	 */
	zassert_equal(snmp_process_message(NULL, trap_v1, sizeof(trap_v1), rsp_buf, sizeof(rsp_buf),
					   &rsp_start),
		      0);
	zassert_is_null(
		exchange(V2C, "public", SNMP_BER_TAG_RESPONSE, 0, 0, get_a, ARRAY_SIZE(get_a)));
	zassert_is_null(exchange(V2C, "public", SNMP_BER_TAG_INFORM_REQUEST, 0, 0, get_a,
				 ARRAY_SIZE(get_a)));
	zassert_is_null(exchange(V1, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 1, get_a,
				 ARRAY_SIZE(get_a)));
	zassert_is_null(
		exchange(V2C, "public", SNMP_BER_TAG_TRAP_V2, 0, 0, get_a, ARRAY_SIZE(get_a)));
	zassert_is_null(
		exchange(V2C, "public", SNMP_BER_TAG_REPORT, 0, 0, get_a, ARRAY_SIZE(get_a)));

	/* What is no PDU at all is a parse error: a NULL, a tag after the PDU
	 * types and a response followed by more octets
	 */
	zassert_equal(snmp_process_message(NULL, not_a_pdu, sizeof(not_a_pdu), rsp_buf,
					   sizeof(rsp_buf), &rsp_start),
		      0);
	zassert_is_null(exchange(V2C, "public", SNMP_BER_TAG_REPORT + 1U, 0, 0, get_a,
				 ARRAY_SIZE(get_a)));
	req_len = build_request(V2C, "public", SNMP_BER_TAG_RESPONSE, 0, 0, get_a,
				ARRAY_SIZE(get_a), &req_start);
	zassert_true(req_len + 2U <= sizeof(trailed) && req_buf[req_start + 1U] < 0x7EU);
	memcpy(trailed, &req_buf[req_start], req_len);
	trailed[1] += 2U;
	trailed[req_len] = 0xDE;
	trailed[req_len + 1U] = 0xAD;
	zassert_equal(snmp_process_message(NULL, trailed, req_len + 2U, rsp_buf, sizeof(rsp_buf),
					   &rsp_start),
		      0);

	/* Neither is a name longer than the agent holds, where SNMP allows one */
	if (CONFIG_SNMP_OID_MAX_LEN < SNMP_BER_OID_ARCS_MAX) {
		rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_long,
			       ARRAY_SIZE(get_long));
		zassert_not_null(rsp);
		sent++;
	}

	read_counters(&c1);

	/* The messages above plus the reading GET itself */
	zassert_equal(c1.in_pkts, c0.in_pkts + sent + 1, "snmpInPkts");
	zassert_equal(c1.in_bad_community_names, c0.in_bad_community_names + 3,
		      "snmpInBadCommunityNames");
	zassert_equal(c1.in_bad_versions, c0.in_bad_versions + 1, "snmpInBadVersions");
	zassert_equal(c1.in_asn_parse_errs, c0.in_asn_parse_errs + 6, "snmpInASNParseErrs");
	zassert_equal(c1.in_bad_community_uses, c0.in_bad_community_uses + 2,
		      "snmpInBadCommunityUses");
	zassert_equal(c1.silent_drops, c0.silent_drops + 1, "snmpSilentDrops");
	zassert_equal(c1.proxy_drops, 0, "snmpProxyDrops");
	zassert_equal(c1.unknown_pdu_handlers, c0.unknown_pdu_handlers + 6,
		      "snmpUnknownPDUHandlers");
	/* Counted in the processing of SNMPv3 messages alone */
	zassert_equal(c1.unknown_security_models, 0, "snmpUnknownSecurityModels");
	zassert_equal(c1.invalid_msgs, 0, "snmpInvalidMsgs");
}

/* The SNMP-MPD-MIB of RFC 3412 is listed in sysORTable (RFC 3418); a walk
 * of it visits its three counters.
 */
ZTEST(snmp_mib2_snmp, test_mpd_mib)
{
	const struct req_vb bulk[] = {VB_NULL(MPD_MIB)};
	const struct response *rsp;

	expect_capability_listed(OID(MPD_MIB), OID_LEN(MPD_MIB),
				 "The MIB for Message Processing and Dispatching");

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 4, bulk, ARRAY_SIZE(bulk));
	zassert_not_null(rsp);
	expect_ok(rsp, 4);
	expect_oid(&rsp->vb[0], OID(UNKNOWN_SECURITY_MODELS, 0),
		   OID_LEN(UNKNOWN_SECURITY_MODELS, 0));
	expect_oid(&rsp->vb[1], OID(INVALID_MSGS, 0), OID_LEN(INVALID_MSGS, 0));
	expect_oid(&rsp->vb[2], OID(UNKNOWN_PDU_HANDLERS, 0), OID_LEN(UNKNOWN_PDU_HANDLERS, 0));
	for (size_t i = 0; i < 3; i++) {
		zassert_equal(rsp->vb[i].tag, SNMP_BER_TAG_COUNTER32, "Counter %zu", i + 1);
	}
	zassert_false(snmp_oid_has_prefix(rsp->vb[3].oid, rsp->vb[3].oid_len, OID(MPD_MIB),
					  OID_LEN(MPD_MIB)),
		      "A fourth object inside the module");
}

ZTEST(snmp_mib2_snmp, test_enable_authen_traps)
{
	const struct req_vb get[] = {VB_NULL(ENABLE_AUTHEN_TRAPS, 0)};
	const struct req_vb disable[] = {VB_INT(2, ENABLE_AUTHEN_TRAPS, 0)};
	const struct req_vb bad[] = {VB_INT(3, ENABLE_AUTHEN_TRAPS, 0)};
	const struct req_vb wrong_type[] = {VB_STR("1", ENABLE_AUTHEN_TRAPS, 0)};
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_INTEGER);
	zassert_equal(rsp->vb[0].i32, 1, "enabled(1) by default");

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, disable,
		       ARRAY_SIZE(disable));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(get_int32(OID(ENABLE_AUTHEN_TRAPS, 0), OID_LEN(ENABLE_AUTHEN_TRAPS, 0)), 2);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, bad, ARRAY_SIZE(bad));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_VALUE, 1);
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, wrong_type,
		       ARRAY_SIZE(wrong_type));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_TYPE, 1);
	zassert_equal(get_int32(OID(ENABLE_AUTHEN_TRAPS, 0), OID_LEN(ENABLE_AUTHEN_TRAPS, 0)), 2,
		      "Rejected SET changed the value");

	snmp_mib2_snmp_set_authen_traps(true);
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	zassert_equal(rsp->vb[0].i32, 1);
}

/* The switch is read from the storage at every read. Nothing stored means
 * enabled; anything but one byte holding 1 or 2 is an error.
 */
ZTEST(snmp_mib2_snmp, test_authen_traps_stored)
{
	static const uint8_t disabled = 2;
	static const uint8_t neither = 3;
	static const uint8_t two_bytes[] = {1, 0};
	bool enabled;

	preset(&disabled, sizeof(disabled));
	zassert_ok(snmp_agent_set_storage(&fake));
	zassert_equal(authen_traps(), 2);
	zassert_ok(snmp_mib2_snmp_authen_traps_get(&enabled));
	zassert_false(enabled);

	preset(&neither, sizeof(neither));
	expect_gen_err();
	zassert_equal(snmp_mib2_snmp_authen_traps_get(&enabled), -EIO);
	preset(two_bytes, sizeof(two_bytes));
	expect_gen_err();
	preset(two_bytes, 0);
	expect_gen_err();

	/* A load that claims more than it had room for */
	load_overflows = true;
	expect_gen_err();
	load_overflows = false;

	traps_present = false;
	zassert_equal(authen_traps(), 1);
	zassert_ok(snmp_mib2_snmp_authen_traps_get(&enabled));
	zassert_true(enabled);
}

/* A SET or the application stores the switch as one byte, and replaces a
 * stored value that is not usable.
 */
ZTEST(snmp_mib2_snmp, test_authen_traps_store)
{
	static const uint8_t neither = 3;
	const struct req_vb disable[] = {VB_INT(2, ENABLE_AUTHEN_TRAPS, 0)};
	const struct req_vb enable[] = {VB_INT(1, ENABLE_AUTHEN_TRAPS, 0)};
	const struct response *rsp;

	preset(&neither, sizeof(neither));
	zassert_ok(snmp_agent_set_storage(&fake));

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, disable,
		       ARRAY_SIZE(disable));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(stores, 1);
	zassert_equal(traps_len, 1);
	zassert_equal(traps_data[0], 2);
	zassert_equal(authen_traps(), 2);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, enable, ARRAY_SIZE(enable));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(traps_data[0], 1);

	zassert_ok(snmp_mib2_snmp_set_authen_traps(false));
	zassert_equal(stores, 3);
	zassert_equal(traps_data[0], 2);
}

/* A switch that cannot be stored stays as it was. */
ZTEST(snmp_mib2_snmp, test_authen_traps_store_failure)
{
	const struct req_vb disable[] = {VB_INT(2, ENABLE_AUTHEN_TRAPS, 0)};
	const struct response *rsp;

	zassert_ok(snmp_agent_set_storage(&fake));
	store_fails = true;

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, disable,
		       ARRAY_SIZE(disable));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_COMMIT_FAILED, 1);
	zassert_equal(authen_traps(), 1);
	zassert_equal(snmp_mib2_snmp_set_authen_traps(false), -EIO);
	zassert_equal(authen_traps(), 1);
}

/* RFC 2579 TestAndIncr: only the current value may be written, and doing
 * so advances it.
 */
ZTEST(snmp_mib2_snmp, test_set_serial_no)
{
	const struct req_vb get[] = {VB_NULL(SET_SERIAL_NO, 0)};
	const struct response *rsp;
	int32_t serial;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_INTEGER);
	serial = rsp->vb[0].i32;
	/* RFC 2579: pseudo-random after a start, so within the TestAndIncr
	 * range; a fixed zero would let a request from before a restart pass.
	 */
	zassert_true(serial >= 0, "Initial value %d out of range", serial);
	zassert_true(serial != 0, "Initial value is not random");

	{
		const struct req_vb stale[] = {VB_INT(serial + 1, SET_SERIAL_NO, 0)};
		const struct req_vb negative[] = {VB_INT(-1, SET_SERIAL_NO, 0)};
		const struct req_vb current[] = {VB_INT(serial, SET_SERIAL_NO, 0)};
		/* The lock and a payload in one request, as managers use it */
		const struct req_vb locked[] = {VB_INT(serial + 1, SET_SERIAL_NO, 0),
						VB_INT(7, TEST_OID_C, 0)};
		/* The lock named twice in one request */
		const struct req_vb twice[] = {VB_INT(serial + 2, SET_SERIAL_NO, 0),
					       VB_INT(serial + 2, SET_SERIAL_NO, 0)};
		const struct req_vb twice_stale[] = {VB_INT(serial + 4, SET_SERIAL_NO, 0),
						     VB_INT(serial + 5, SET_SERIAL_NO, 0)};

		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, stale,
			       ARRAY_SIZE(stale));
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_INCONSISTENT_VALUE, 1);
		rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, stale,
			       ARRAY_SIZE(stale));
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_BAD_VALUE, 1);

		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, negative,
			       ARRAY_SIZE(negative));
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_WRONG_VALUE, 1);

		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, current,
			       ARRAY_SIZE(current));
		zassert_not_null(rsp);
		expect_ok(rsp, 1);

		rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
		zassert_not_null(rsp);
		zassert_equal(rsp->vb[0].i32, serial + 1, "The value advances on a successful SET");

		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, locked,
			       ARRAY_SIZE(locked));
		zassert_not_null(rsp);
		expect_ok(rsp, 2);
		zassert_equal(test_c_value(), 7);
		test_c_reset();

		/* Replaying the same request fails without touching the payload */
		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, locked,
			       ARRAY_SIZE(locked));
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_INCONSISTENT_VALUE, 1);
		zassert_equal(test_c_value(), 42);

		/* Both bindings are compared with the value the request found,
		 * and each of them advances it.
		 */
		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, twice,
			       ARRAY_SIZE(twice));
		zassert_not_null(rsp);
		expect_ok(rsp, 2);
		zassert_equal(get_int32(OID(SET_SERIAL_NO, 0), OID_LEN(SET_SERIAL_NO, 0)),
			      serial + 4);

		rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, twice_stale,
			       ARRAY_SIZE(twice_stale));
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_INCONSISTENT_VALUE, 2);
		zassert_equal(get_int32(OID(SET_SERIAL_NO, 0), OID_LEN(SET_SERIAL_NO, 0)),
			      serial + 4);
	}
}

/* RFC 2579 TestAndIncr: a re-initialization advances the value, so that a
 * request prepared before it does not pass the check.
 */
ZTEST(snmp_mib2_snmp, test_set_serial_no_restart)
{
	int32_t serial;

	zassert_ok(snmp_agent_start());
	serial = get_int32(OID(SET_SERIAL_NO, 0), OID_LEN(SET_SERIAL_NO, 0));
	zassert_ok(snmp_agent_stop());

	zassert_ok(snmp_agent_start());
	zassert_equal(get_int32(OID(SET_SERIAL_NO, 0), OID_LEN(SET_SERIAL_NO, 0)),
		      (serial == INT32_MAX) ? 0 : serial + 1);
	zassert_ok(snmp_agent_stop());
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)snmp_agent_stop();
	zassert_ok(snmp_agent_set_storage(NULL));
	zassert_ok(snmp_mib2_snmp_set_authen_traps(true));
}

ZTEST_SUITE(snmp_mib2_snmp, NULL, NULL, before, after, NULL);
