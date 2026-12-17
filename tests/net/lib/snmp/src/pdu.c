/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "helpers.h"
#include "test_objects.h"

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_c_reset();
	zassert_ok(snmp_agent_set_communities(NULL, 0));
}

ZTEST(snmp_pdu, test_get_v2c)
{
	const struct req_vb vbs[] = {
		VB_NULL(TEST_OID_A, 0),       VB_NULL(TEST_OID_B, 0),
		VB_NULL(TEST_OID_T_COL2, 10), VB_NULL(TEST_OID_U_COL1, 2, 0),
		VB_NULL(TEST_BASE, 9, 0),     VB_NULL(TEST_OID_A),
		VB_NULL(TEST_OID_T_COL1, 6),
	};
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, ARRAY_SIZE(vbs));

	expect_oid(&rsp->vb[0], OID(TEST_OID_A, 0), OID_LEN(TEST_OID_A, 0));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_INTEGER);
	zassert_equal(rsp->vb[0].i32, 1);

	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_OCTET_STRING);
	zassert_equal(rsp->vb[1].str_len, 1);
	zassert_equal(rsp->vb[1].str[0], 'b');

	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_GAUGE32);
	zassert_equal(rsp->vb[2].u32, 10);

	zassert_equal(rsp->vb[3].tag, SNMP_BER_TAG_COUNTER64);
	zassert_equal(rsp->vb[3].u64, 200);

	expect_oid(&rsp->vb[4], OID(TEST_BASE, 9, 0), OID_LEN(TEST_BASE, 9, 0));
	zassert_equal(rsp->vb[4].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	zassert_equal(rsp->vb[5].tag, SNMP_BER_TAG_NO_SUCH_INSTANCE);
	zassert_equal(rsp->vb[6].tag, SNMP_BER_TAG_NO_SUCH_INSTANCE);
}

ZTEST(snmp_pdu, test_get_v1)
{
	const struct req_vb ok[] = {
		VB_NULL(TEST_OID_A, 0),
		VB_NULL(TEST_OID_T_COL1, 5),
	};
	const struct req_vb bad[] = {
		VB_NULL(TEST_OID_A, 0),
		VB_NULL(TEST_OID_T_COL1, 6),
		VB_NULL(TEST_OID_B, 0),
	};
	const struct response *rsp;

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, ok, ARRAY_SIZE(ok));
	zassert_not_null(rsp);
	expect_ok(rsp, 2);
	zassert_equal(rsp->vb[1].i32, 50);

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, bad, ARRAY_SIZE(bad));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 2);
	expect_echo(rsp, bad, ARRAY_SIZE(bad));
}

ZTEST(snmp_pdu, test_getnext)
{
	const struct req_vb vbs[] = {
		VB_NULL(TEST_BASE),
		VB_NULL(TEST_OID_T_COL1, 5),
		VB_NULL(TEST_OID_C, 0),
	};
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, 3);
	expect_oid(&rsp->vb[0], OID(TEST_OID_A, 0), OID_LEN(TEST_OID_A, 0));
	zassert_equal(rsp->vb[0].i32, 1);
	expect_oid(&rsp->vb[1], OID(TEST_OID_T_COL1, 10), OID_LEN(TEST_OID_T_COL1, 10));
	zassert_equal(rsp->vb[1].i32, 100);
	expect_oid(&rsp->vb[2], OID(TEST_OID_C, 0), OID_LEN(TEST_OID_C, 0));
	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 3);
	expect_echo(rsp, vbs, ARRAY_SIZE(vbs));
}

ZTEST(snmp_pdu, test_getbulk)
{
	const struct req_vb one_each[] = {
		VB_NULL(TEST_OID_A),
		VB_NULL(TEST_OID_T_COL1),
	};
	const struct req_vb two_repeaters[] = {
		VB_NULL(TEST_OID_T_COL1),
		VB_NULL(TEST_OID_U_COL1),
	};
	const struct req_vb at_end[] = {
		VB_NULL(TEST_OID_C),
	};
	const struct response *rsp;

	/* One non-repeater, one repeater, three repetitions */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 1, 3, one_each,
		       ARRAY_SIZE(one_each));
	zassert_not_null(rsp);
	expect_ok(rsp, 4);
	expect_oid(&rsp->vb[0], OID(TEST_OID_A, 0), OID_LEN(TEST_OID_A, 0));
	expect_oid(&rsp->vb[1], OID(TEST_OID_T_COL1, 2), OID_LEN(TEST_OID_T_COL1, 2));
	expect_oid(&rsp->vb[2], OID(TEST_OID_T_COL1, 5), OID_LEN(TEST_OID_T_COL1, 5));
	expect_oid(&rsp->vb[3], OID(TEST_OID_T_COL1, 10), OID_LEN(TEST_OID_T_COL1, 10));
	zassert_equal(rsp->vb[3].i32, 100);

	/* Two repeaters interleave row by row */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 4, two_repeaters,
		       ARRAY_SIZE(two_repeaters));
	zassert_not_null(rsp);
	expect_ok(rsp, 8);
	expect_oid(&rsp->vb[0], OID(TEST_OID_T_COL1, 2), OID_LEN(TEST_OID_T_COL1, 2));
	expect_oid(&rsp->vb[1], OID(TEST_OID_U_COL1, 1, 9), OID_LEN(TEST_OID_U_COL1, 1, 9));
	expect_oid(&rsp->vb[2], OID(TEST_OID_T_COL1, 5), OID_LEN(TEST_OID_T_COL1, 5));
	expect_oid(&rsp->vb[3], OID(TEST_OID_U_COL1, 1, 10), OID_LEN(TEST_OID_U_COL1, 1, 10));
	expect_oid(&rsp->vb[4], OID(TEST_OID_T_COL1, 10), OID_LEN(TEST_OID_T_COL1, 10));
	expect_oid(&rsp->vb[5], OID(TEST_OID_U_COL1, 2, 0), OID_LEN(TEST_OID_U_COL1, 2, 0));
	expect_oid(&rsp->vb[6], OID(TEST_OID_T_COL2, 2), OID_LEN(TEST_OID_T_COL2, 2));
	/* Past the last row of u comes the next object in the registry */
	expect_oid(&rsp->vb[7], OID(TEST_OID_D, 0), OID_LEN(TEST_OID_D, 0));
	zassert_equal(rsp->vb[7].tag, SNMP_BER_TAG_INTEGER);
	zassert_equal(rsp->vb[7].i32, 42);

	/* Repetitions stop once every repeater reached the end of the view */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 10, at_end,
		       ARRAY_SIZE(at_end));
	zassert_not_null(rsp);
	expect_ok(rsp, 2);
	expect_oid(&rsp->vb[0], OID(TEST_OID_C, 0), OID_LEN(TEST_OID_C, 0));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_INTEGER);
	expect_oid(&rsp->vb[1], OID(TEST_OID_C, 0), OID_LEN(TEST_OID_C, 0));
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);

	/* Negative counts are treated as zero */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, -1, -5, at_end,
		       ARRAY_SIZE(at_end));
	zassert_not_null(rsp);
	expect_ok(rsp, 0);

	/* GETBULK does not exist in SNMPv1 */
	zassert_is_null(exchange(V1, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 1, at_end,
				 ARRAY_SIZE(at_end)));
}

ZTEST(snmp_pdu, test_getbulk_truncated)
{
	const struct req_vb vbs[] = {
		VB_NULL(TEST_BASE),
	};
	size_t req_start, req_len, rsp_start, rsp_len;
	const struct response *rsp;

	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 100, vbs,
				ARRAY_SIZE(vbs), &req_start);

	/* A buffer for about four bindings yields a shorter, valid answer */
	rsp_len =
		snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, 120, &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	zassert_equal(rsp->error_status, SNMP_ERR_NO_ERROR);
	zassert_true(rsp->vb_count > 0 && rsp->vb_count < 12, "%zu bindings", rsp->vb_count);
	expect_oid(&rsp->vb[0], OID(TEST_OID_A, 0), OID_LEN(TEST_OID_A, 0));
}

/* A non-repeater behind one that did not fit is still resolved, so that its
 * error is reported, but not written: the answer ends where the first one is
 * missing.
 */
ZTEST(snmp_pdu, test_getbulk_non_repeaters_truncated)
{
	static const uint32_t col[] = {TEST_OID_T_COL1};
	static const uint32_t a[] = {TEST_OID_A};
	static const uint32_t d0[] = {TEST_OID_D, 0};
	size_t req_start, req_len, rsp_start, rsp_len, full_len;
	const struct response *rsp;
	struct req_vb vbs[11];

	/* Answers of two sizes, the larger one first, and e.0 after them. Ten
	 * of them do not fit a buffer of the request's size, which still
	 * holds the echoed bindings of an error response.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(vbs) - 1; i++) {
		vbs[i] = (i % 2 == 0) ? (struct req_vb){col, ARRAY_SIZE(col), {0}}
				      : (struct req_vb){a, ARRAY_SIZE(a), {0}};
	}

	vbs[10] = (struct req_vb){d0, ARRAY_SIZE(d0), {0}};
	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, ARRAY_SIZE(vbs), 0,
				vbs, ARRAY_SIZE(vbs), &req_start);
	full_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf,
					sizeof(rsp_buf), &rsp_start);
	rsp = parse_response(&rsp_buf[rsp_start], full_len);
	expect_ok(rsp, ARRAY_SIZE(vbs));

	/* Every size at which some of them are missing */
	for (size_t size = full_len / 2; size < full_len; size++) {
		rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, size,
					       &rsp_start);
		zassert_true(rsp_len > 0);
		rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
		zassert_equal(rsp->error_status, SNMP_ERR_NO_ERROR);
		zassert_true(rsp->vb_count < ARRAY_SIZE(vbs), "%zu bindings", rsp->vb_count);

		for (size_t i = 0; i < rsp->vb_count; i++) {
			if (i % 2 == 0) {
				expect_oid(&rsp->vb[i], OID(TEST_OID_T_COL1, 2),
					   OID_LEN(TEST_OID_T_COL1, 2));
			} else {
				expect_oid(&rsp->vb[i], OID(TEST_OID_A, 0), OID_LEN(TEST_OID_A, 0));
			}
		}
	}

	/* The getter of e.0 fails, whether or not the bindings before it fit */
	test_set_get_mode(TEST_GET_EIO);

	for (size_t size = req_len; size <= full_len; size++) {
		rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, size,
					       &rsp_start);
		zassert_true(rsp_len > 0);
		rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
		expect_error(rsp, SNMP_ERR_GEN_ERR, ARRAY_SIZE(vbs));
		expect_echo(rsp, vbs, ARRAY_SIZE(vbs));
	}
}

/* The values answered for these bindings take one byte more each than the
 * NULL placeholders in the request, so a buffer of the request's size holds
 * the echoed bindings of an error response but not the answered ones.
 */
ZTEST(snmp_pdu, test_too_big)
{
	const struct req_vb vbs[] = {
		VB_NULL(TEST_OID_A, 0),
		VB_NULL(TEST_OID_B, 0),
		VB_NULL(TEST_OID_C, 0),
	};
	size_t req_start, req_len, rsp_start, rsp_len;
	const struct response *rsp;

	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs),
				&req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_TOO_BIG, 0);
	zassert_equal(rsp->vb_count, 0, "SNMPv2c tooBig carries no bindings");

	req_len = build_request(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs),
				&req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_TOO_BIG, 0);
	expect_echo(rsp, vbs, ARRAY_SIZE(vbs));

	/* Not even the echo fits: nothing is sent */
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len - 1,
				       &rsp_start);
	zassert_equal(rsp_len, 0);
}

/* The error of a binding comes before tooBig, RFC 3416 4.2.1, also when the
 * bindings in front of it have already filled the response. Sixteen answers
 * of one byte more each than their placeholders do that in a buffer of the
 * request's size, which still holds the echoed bindings.
 */
ZTEST(snmp_pdu, test_too_big_after_error)
{
	static const uint32_t a0[] = {TEST_OID_A, 0};
	static const uint32_t e0[] = {TEST_OID_E, 0};
	static const uint32_t e[] = {TEST_OID_E};
	static const uint32_t missing[] = {TEST_BASE, 9, 0};
	size_t req_start, req_len, rsp_start, rsp_len;
	const struct response *rsp;
	struct req_vb vbs[17];

	for (size_t i = 0; i < ARRAY_SIZE(vbs) - 1; i++) {
		vbs[i] = (struct req_vb){a0, ARRAY_SIZE(a0), {0}};
	}

	/* Every binding has a value: only then is the response too big */
	vbs[16] = (struct req_vb){e0, ARRAY_SIZE(e0), {0}};
	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs),
				&req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_TOO_BIG, 0);

	/* The getter of the last one fails */
	test_set_get_mode(TEST_GET_EIO);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 17);
	expect_echo(rsp, vbs, ARRAY_SIZE(vbs));

	/* The same for the instance that follows the last name */
	vbs[16] = (struct req_vb){e, ARRAY_SIZE(e), {0}};
	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, vbs,
				ARRAY_SIZE(vbs), &req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 17);
	expect_echo(rsp, vbs, ARRAY_SIZE(vbs));
	test_set_get_mode(TEST_GET_OK);

	/* A name that version 1 answers with noSuchName */
	vbs[16] = (struct req_vb){missing, ARRAY_SIZE(missing), {0}};
	req_len = build_request(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs),
				&req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 17);
	expect_echo(rsp, vbs, ARRAY_SIZE(vbs));
}

/* An error response is framed exactly like its request, so it fits a buffer
 * of the request's size; the reserved head must not waste that margin.
 */
ZTEST(snmp_pdu, test_error_response_exact_fit)
{
	const struct req_vb vbs[] = {
		VB_NULL(TEST_BASE, 9, 0),
		VB_NULL(TEST_OID_A, 0),
		VB_NULL(TEST_OID_B, 0),
	};
	size_t req_start, req_len, rsp_start, rsp_len;
	const struct response *rsp;

	req_len = build_request(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs),
				&req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
				       &rsp_start);
	zassert_equal(rsp_len, req_len, "Response of %zu bytes for a %zu byte request", rsp_len,
		      req_len);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);
	expect_echo(rsp, vbs, ARRAY_SIZE(vbs));

	/* The same holds for a successful SET, which also echoes its bindings */
	{
		const struct req_vb set_c[] = {VB_INT(9, TEST_OID_C, 0)};

		req_len = build_request(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c,
					ARRAY_SIZE(set_c), &req_start);
		rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
					       &rsp_start);
		zassert_equal(rsp_len, req_len);
		zassert_equal(test_c_value(), 9);
	}
}

/* RFC 3416 4.2.1: an error response that does not fit gives way to tooBig
 * without bindings. Version 1 has no such response and 4.2.3 none for
 * GETBULK, so nothing is sent.
 */
ZTEST(snmp_pdu, test_error_response_too_big)
{
	const struct req_vb vbs[] = {VB_NULL(TEST_OID_A, 0), VB_NULL(TEST_OID_E, 0)};
	const struct req_vb next_d[] = {VB_NULL(TEST_OID_D, 0)};
	size_t req_start, req_len, rsp_start, rsp_len;
	const struct response *rsp;

	test_set_get_mode(TEST_GET_EIO);

	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs),
				&req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len - 1,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_TOO_BIG, 0);
	zassert_equal(rsp->vb_count, 0);

	req_len = build_request(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, ARRAY_SIZE(vbs),
				&req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len - 1,
				       &rsp_start);
	zassert_equal(rsp_len, 0);

	/* The genErr of this GETBULK is sent where it fits */
	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 2, next_d,
				ARRAY_SIZE(next_d), &req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 1);

	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len - 1,
				       &rsp_start);
	zassert_equal(rsp_len, 0);
}

/* A request with this many bindings has an error index of up to two bytes */
#define MANY_BINDINGS 130
/* Room for such a request with the shortest names and for its response */
#define MANY_BUF_SIZE 1024

/* Build a request of MANY_BINDINGS bindings at the end of buf: all name 1.3,
 * which no object has, except the one at position special, counted from 1,
 * which names oid. Returns the length; the request starts at buf[*start].
 */
static size_t build_many(uint8_t *buf, int32_t version, uint8_t pdu_type, int32_t max_repetitions,
			 size_t special, const uint32_t *oid, size_t oid_len, size_t *start)
{
	static const uint8_t filler[] = {0x30, 0x05, 0x06, 0x01, 0x2B, 0x05, 0x00};
	size_t s = MANY_BUF_SIZE;

	for (size_t n = MANY_BINDINGS; n > 0U; n--) {
		if (n == special) {
			uint8_t name[2U + 5U * CONFIG_SNMP_OID_MAX_LEN];
			struct snmp_ber_writer w;
			size_t vb_end = s;

			zassert_ok(snmp_ber_prepend_octets(buf, &s, SNMP_BER_TAG_NULL, NULL, 0));
			snmp_ber_writer_init(&w, name, sizeof(name));
			zassert_ok(snmp_ber_write_oid(&w, oid, oid_len));
			s -= w.pos;
			memcpy(&buf[s], name, w.pos);
			zassert_ok(snmp_ber_prepend_header(buf, &s, SNMP_BER_TAG_SEQUENCE,
							   vb_end - s));
		} else {
			s -= sizeof(filler);
			memcpy(&buf[s], filler, sizeof(filler));
		}
	}

	zassert_ok(snmp_ber_prepend_header(buf, &s, SNMP_BER_TAG_SEQUENCE, MANY_BUF_SIZE - s));
	zassert_ok(snmp_ber_prepend_int32(buf, &s, max_repetitions));
	zassert_ok(snmp_ber_prepend_int32(buf, &s, 0));
	zassert_ok(snmp_ber_prepend_int32(buf, &s, REQUEST_ID));
	zassert_ok(snmp_ber_prepend_header(buf, &s, pdu_type, MANY_BUF_SIZE - s));
	zassert_ok(snmp_ber_prepend_octets(buf, &s, SNMP_BER_TAG_OCTET_STRING,
					   (const uint8_t *)"public", 6));
	zassert_ok(snmp_ber_prepend_int32(buf, &s, version));
	zassert_ok(snmp_ber_prepend_header(buf, &s, SNMP_BER_TAG_SEQUENCE, MANY_BUF_SIZE - s));

	*start = s;

	return MANY_BUF_SIZE - s;
}

/* Check the error status and index of a response, which parse_response() has
 * no room for, and the number of its bindings.
 */
static void expect_many(const uint8_t *data, size_t len, int32_t status, int32_t index,
			size_t bindings)
{
	struct snmp_ber_reader outer, msg, pdu, list;
	const uint8_t *octets;
	size_t octets_len, count = 0;
	int32_t i32;

	snmp_ber_reader_init(&outer, data, len);
	zassert_ok(snmp_ber_read_sequence(&outer, SNMP_BER_TAG_SEQUENCE, &msg));
	zassert_true(snmp_ber_reader_at_end(&outer));
	zassert_ok(snmp_ber_read_int32(&msg, &i32));
	zassert_ok(snmp_ber_read_octets(&msg, SNMP_BER_TAG_OCTET_STRING, &octets, &octets_len));
	zassert_ok(snmp_ber_read_sequence(&msg, SNMP_BER_TAG_RESPONSE, &pdu));
	zassert_ok(snmp_ber_read_int32(&pdu, &i32));
	zassert_equal(i32, REQUEST_ID);
	zassert_ok(snmp_ber_read_int32(&pdu, &i32));
	zassert_equal(i32, status, "Error status %d", i32);
	zassert_ok(snmp_ber_read_int32(&pdu, &i32));
	zassert_equal(i32, index, "Error index %d", i32);
	zassert_ok(snmp_ber_read_sequence(&pdu, SNMP_BER_TAG_SEQUENCE, &list));

	while (!snmp_ber_reader_at_end(&list)) {
		zassert_ok(snmp_ber_skip(&list));
		count++;
	}

	zassert_equal(count, bindings, "%zu bindings", count);
}

/* A response as large as the buffer is sent. The space in front of the
 * bindings is reserved before the error index is known, for the largest one
 * the request can have: with 128 bindings or more that is a byte more than
 * most responses use.
 */
ZTEST(snmp_pdu, test_exact_fit_many_bindings)
{
	static uint8_t req[MANY_BUF_SIZE];
	static uint8_t out[MANY_BUF_SIZE + 1];
	size_t start, len, rsp_start, rsp_len;

	/* Without an error: noSuchObject for every binding */
	len = build_many(req, V2C, SNMP_BER_TAG_GET_REQUEST, 0, 0, NULL, 0, &start);
	rsp_len = snmp_process_message(NULL, &req[start], len, out, len, &rsp_start);
	zassert_equal(rsp_len, len);
	expect_many(&out[rsp_start], rsp_len, SNMP_ERR_NO_ERROR, 0, MANY_BINDINGS);
	rsp_len = snmp_process_message(NULL, &req[start], len, out, len - 1, &rsp_start);
	expect_many(&out[rsp_start], rsp_len, SNMP_ERR_TOO_BIG, 0, 0);

	/* The bindings repeated with the index of the first one */
	len = build_many(req, V1, SNMP_BER_TAG_GET_REQUEST, 0, 0, NULL, 0, &start);
	rsp_len = snmp_process_message(NULL, &req[start], len, out, len, &rsp_start);
	zassert_equal(rsp_len, len);
	expect_many(&out[rsp_start], rsp_len, SNMP_ERR_NO_SUCH_NAME, 1, MANY_BINDINGS);
	zassert_equal(snmp_process_message(NULL, &req[start], len, out, len - 1, &rsp_start), 0);

	test_set_get_mode(TEST_GET_EIO);

	len = build_many(req, V2C, SNMP_BER_TAG_GET_BULK_REQUEST, 1, 1, OID(TEST_OID_D, 0),
			 OID_LEN(TEST_OID_D, 0), &start);
	rsp_len = snmp_process_message(NULL, &req[start], len, out, len, &rsp_start);
	zassert_equal(rsp_len, len);
	expect_many(&out[rsp_start], rsp_len, SNMP_ERR_GEN_ERR, 1, MANY_BINDINGS);
	zassert_equal(snmp_process_message(NULL, &req[start], len, out, len - 1, &rsp_start), 0);

	/* The index of the last binding takes a byte more than the request has */
	len = build_many(req, V2C, SNMP_BER_TAG_GET_REQUEST, 0, MANY_BINDINGS, OID(TEST_OID_E, 0),
			 OID_LEN(TEST_OID_E, 0), &start);
	rsp_len = snmp_process_message(NULL, &req[start], len, out, len + 1, &rsp_start);
	zassert_equal(rsp_len, len + 1);
	expect_many(&out[rsp_start], rsp_len, SNMP_ERR_GEN_ERR, MANY_BINDINGS, MANY_BINDINGS);
	rsp_len = snmp_process_message(NULL, &req[start], len, out, len, &rsp_start);
	expect_many(&out[rsp_start], rsp_len, SNMP_ERR_TOO_BIG, 0, 0);
}

ZTEST(snmp_pdu, test_set)
{
	const struct req_vb set_c[] = {VB_INT(7, TEST_OID_C, 0)};
	const struct req_vb wrong_type[] = {VB_STR("x", TEST_OID_C, 0)};
	const struct req_vb wrong_value[] = {VB_INT(200, TEST_OID_C, 0)};
	const struct req_vb read_only[] = {VB_INT(1, TEST_OID_A, 0)};
	const struct req_vb missing[] = {VB_INT(1, TEST_BASE, 9, 0)};
	const struct req_vb two_phase[] = {VB_INT(5, TEST_OID_C, 0), VB_INT(1, TEST_OID_A, 0)};
	const struct req_vb unsupported[] = {VB_TAG(SNMP_BER_TAG_OPAQUE, TEST_OID_C, 0)};
	const struct response *rsp;

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_echo(rsp, set_c, ARRAY_SIZE(set_c));
	zassert_equal(rsp->vb[0].i32, 7);
	zassert_equal(test_c_value(), 7);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, wrong_type,
		       ARRAY_SIZE(wrong_type));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_TYPE, 1);
	expect_echo(rsp, wrong_type, ARRAY_SIZE(wrong_type));
	zassert_equal(test_c_value(), 7);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, wrong_value,
		       ARRAY_SIZE(wrong_value));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_VALUE, 1);
	zassert_equal(test_c_value(), 7);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, read_only,
		       ARRAY_SIZE(read_only));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);

	/* RFC 3416 4.2.5 (2): nothing under that prefix can be written */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, missing,
		       ARRAY_SIZE(missing));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, unsupported,
		       ARRAY_SIZE(unsupported));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_TYPE, 1);

	/* The second binding fails validation, so the first is not applied */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, two_phase,
		       ARRAY_SIZE(two_phase));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 2);
	expect_echo(rsp, two_phase, ARRAY_SIZE(two_phase));
	zassert_equal(test_c_value(), 7, "Value applied although the request failed");

	/* SNMPv1 reports the same failures with its own codes */
	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, wrong_type,
		       ARRAY_SIZE(wrong_type));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_BAD_VALUE, 1);
	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, read_only,
		       ARRAY_SIZE(read_only));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);

	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
}

/* RFC 3416 4.2.5 (5): a value that does not decode as its tag demands. */
ZTEST(snmp_pdu, test_set_wrong_encoding)
{
	/* SET of 1.3.6.1.7.1.5.0 to an INTEGER without content */
	static const uint8_t request[] = {
		0x30, 0x26, 0x02, 0x01, 0x01, 0x04, 0x07, 'p',  'r',  'i',  'v',  'a',  't',  'e',
		0xA3, 0x18, 0x02, 0x01, 0x01, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00, 0x30, 0x0D, 0x30,
		0x0B, 0x06, 0x07, 0x2B, 0x06, 0x01, 0x07, 0x01, 0x05, 0x00, 0x02, 0x00};
	/* Offset and length of the binding list content in request[] */
	const size_t vbs_off = 27, vbs_len = 13;
	int32_t before = test_c_value();
	size_t rsp_start, rsp_len;
	const struct response *rsp;

	zassert_equal(request[vbs_off], SNMP_BER_TAG_SEQUENCE);
	zassert_equal(vbs_off + vbs_len, sizeof(request));

	rsp_len = snmp_process_message(NULL, request, sizeof(request), rsp_buf, sizeof(rsp_buf),
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_WRONG_ENCODING, 1);
	zassert_equal(rsp->raw_vbs_len, vbs_len);
	zassert_mem_equal(rsp->raw_vbs, &request[vbs_off], vbs_len);
	zassert_equal(test_c_value(), before);

	/* SNMPv1 reports it as badValue */
	memcpy(req_buf, request, sizeof(request));
	req_buf[4] = V1;
	rsp_len = snmp_process_message(NULL, req_buf, sizeof(request), rsp_buf, sizeof(rsp_buf),
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_BAD_VALUE, 1);
	zassert_equal(test_c_value(), before);
}

/* RFC 3584 4.2.2.1: Counter64 instances are not in view for SNMPv1. */
ZTEST(snmp_pdu, test_v1_counter64)
{
	const struct req_vb get[] = {
		VB_NULL(TEST_OID_A, 0),
		VB_NULL(TEST_OID_U_COL1, 1, 9),
	};
	const struct req_vb next_into[] = {VB_NULL(TEST_OID_T_COL2, 10)};
	const struct req_vb next_within[] = {VB_NULL(TEST_OID_U_COL1, 1, 9)};
	const struct req_vb set[] = {VB_INT(1, TEST_OID_U_COL1, 1, 9)};
	const struct req_vb carries[] = {VB_TAG(SNMP_BER_TAG_COUNTER64, TEST_OID_A, 0)};
	size_t u_calls = test_u_get_calls();
	const struct response *rsp;

	/* GET answers noSuchName for the Counter64 binding */
	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 2);
	expect_echo(rsp, get, ARRAY_SIZE(get));

	/* GETNEXT skips the whole Counter64 column and lands on the next scalar */
	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, next_into,
		       ARRAY_SIZE(next_into));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_oid(&rsp->vb[0], OID(TEST_OID_D, 0), OID_LEN(TEST_OID_D, 0));

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, next_within,
		       ARRAY_SIZE(next_within));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_oid(&rsp->vb[0], OID(TEST_OID_D, 0), OID_LEN(TEST_OID_D, 0));

	/* Without a call of the getter */
	zassert_equal(test_u_get_calls(), u_calls);

	/* SNMPv2c still sees the column */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, next_into,
		       ARRAY_SIZE(next_into));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_oid(&rsp->vb[0], OID(TEST_OID_U_COL1, 1, 9), OID_LEN(TEST_OID_U_COL1, 1, 9));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_COUNTER64);

	/* SET on a Counter64 instance is noSuchName, not badValue */
	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set, ARRAY_SIZE(set));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);

	/* A version 1 request carrying a Counter64 value is ill-formed and dropped */
	zassert_is_null(exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, carries,
				 ARRAY_SIZE(carries)));
	zassert_is_null(exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, carries,
				 ARRAY_SIZE(carries)));
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, carries, ARRAY_SIZE(carries));
	zassert_not_null(rsp, "The same request is fine in version 2c");
	expect_ok(rsp, 1);
}

/* RFC 3416 4.2.5: every binding is validated before any is applied. */
ZTEST(snmp_pdu, test_set_two_phase)
{
	const struct req_vb bad_second[] = {VB_INT(5, TEST_OID_C, 0), VB_INT(200, TEST_OID_D, 0)};
	const struct req_vb commit_fails_second[] = {VB_INT(5, TEST_OID_C, 0),
						     VB_INT(TEST_E_COMMIT_FAILS, TEST_OID_E, 0)};
	const struct req_vb commit_fails_first[] = {VB_INT(TEST_E_COMMIT_FAILS, TEST_OID_E, 0),
						    VB_INT(5, TEST_OID_C, 0)};
	const struct req_vb all_good[] = {VB_INT(5, TEST_OID_C, 0), VB_INT(6, TEST_OID_D, 0),
					  VB_INT(7, TEST_OID_E, 0)};
	const struct req_vb set_c[] = {VB_INT(7, TEST_OID_C, 0)};
	size_t req_start, req_len, rsp_start, rsp_len;
	const struct response *rsp;

	/* The range error of the second binding prevents the first from being applied */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, bad_second,
		       ARRAY_SIZE(bad_second));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_VALUE, 2);
	expect_echo(rsp, bad_second, ARRAY_SIZE(bad_second));
	zassert_equal(test_c_value(), 42, "Value applied although a later check failed");
	zassert_equal(test_d_value(), 42);

	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, bad_second,
		       ARRAY_SIZE(bad_second));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_BAD_VALUE, 2);
	zassert_equal(test_c_value(), 42);

	/* A commit failure after another commit: undoFailed with index 0, and no rollback */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, commit_fails_second,
		       ARRAY_SIZE(commit_fails_second));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_UNDO_FAILED, 0);
	expect_echo(rsp, commit_fails_second, ARRAY_SIZE(commit_fails_second));
	zassert_equal(test_c_value(), 5, "The committed binding stays applied");
	zassert_equal(test_e_value(), 42);
	test_c_reset();

	/* RFC 3584 4.2.2.5: version 1 gets the index of the binding */
	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, commit_fails_second,
		       ARRAY_SIZE(commit_fails_second));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 2);
	test_c_reset();

	/* A commit failure of the first binding: commitFailed with its index */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, commit_fails_first,
		       ARRAY_SIZE(commit_fails_first));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_COMMIT_FAILED, 1);
	zassert_equal(test_c_value(), 42, "Later bindings are not committed after a failure");
	zassert_equal(test_e_value(), 42);

	/* All checks pass: everything is applied in order */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, all_good,
		       ARRAY_SIZE(all_good));
	zassert_not_null(rsp);
	expect_ok(rsp, 3);
	zassert_equal(test_c_value(), 5);
	zassert_equal(test_d_value(), 6);
	zassert_equal(test_e_value(), 7);
	test_c_reset();

	/* The response must be able to repeat the bindings; that is checked
	 * before anything is changed.
	 */
	req_len = build_request(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c,
				ARRAY_SIZE(set_c), &req_start);
	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, req_len - 1,
				       &rsp_start);
	zassert_true(rsp_len > 0);
	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_error(rsp, SNMP_ERR_TOO_BIG, 0);
	zassert_equal(rsp->vb_count, 0);
	zassert_equal(test_c_value(), 42, "Value applied although the response cannot be sent");
}

/* GET for 1.3.6.1.7.1.1.0 in a message and a PDU of the given content lengths */
#define GET_A0(msg_len, pdu_len)                                                                   \
	0x30, (msg_len), 0x02, 0x01, 0x01, 0x04, 0x06, 'p', 'u', 'b', 'l', 'i', 'c', 0xA0,         \
		(pdu_len), 0x02, 0x01, 0x01, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00, 0x30, 0x0D, 0x30, \
		0x0B, 0x06, 0x07, 0x2B, 0x06, 0x01, 0x07, 0x01, 0x01, 0x00, 0x05, 0x00

/* Nothing may follow the bindings in the PDU, the PDU in the message or the
 * message in what was received.
 */
ZTEST(snmp_pdu, test_trailing_octets)
{
	static const uint8_t plain[] = {GET_A0(0x25, 0x18)};
	static const uint8_t trailing[][sizeof(plain) + 2] = {
		{GET_A0(0x27, 0x1A), 0xDE, 0xAD},
		{GET_A0(0x27, 0x18), 0xDE, 0xAD},
		{GET_A0(0x25, 0x18), 0xDE, 0xAD},
	};
	uint32_t parse_errs = snmp_stats.in_asn_parse_errs;
	size_t rsp_start, rsp_len;

	rsp_len = snmp_process_message(NULL, plain, sizeof(plain), rsp_buf, sizeof(rsp_buf),
				       &rsp_start);
	zassert_true(rsp_len > 0);

	for (size_t i = 0; i < ARRAY_SIZE(trailing); i++) {
		rsp_len = snmp_process_message(NULL, trailing[i], sizeof(trailing[i]), rsp_buf,
					       sizeof(rsp_buf), &rsp_start);
		zassert_equal(rsp_len, 0, "Message %zu is answered", i);
	}

	zassert_equal(snmp_stats.in_asn_parse_errs, parse_errs + 3, "snmpInASNParseErrs");
}

/* RFC 1157 4.1: a request that does not parse is discarded, not answered. */
ZTEST(snmp_pdu, test_malformed_bindings)
{
	const struct req_vb get_a[] = {VB_NULL(TEST_OID_A, 0)};
	const struct req_vb two[] = {VB_NULL(TEST_OID_A, 0), VB_NULL(TEST_OID_B, 0)};
	/* One sub-identifier more than SNMP allows, RFC 3416 4.1 */
	static const uint32_t illegal_name[SNMP_BER_OID_ARCS_MAX + 1] = {TEST_OID_A, 0};
	const struct req_vb illegal[] = {{illegal_name, ARRAY_SIZE(illegal_name), {0}}};
	/* GET for 1.3.6.1.7.1.1.0 whose binding carries one byte after the NULL value */
	static const uint8_t trailing[] = {
		0x30, 0x26, 0x02, 0x01, 0x01, 0x04, 0x06, 'p',  'u',  'b',  'l',  'i',  'c',  0xA0,
		0x19, 0x02, 0x01, 0x01, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00, 0x30, 0x0E, 0x30, 0x0C,
		0x06, 0x07, 0x2B, 0x06, 0x01, 0x07, 0x01, 0x01, 0x00, 0x05, 0x00, 0x00};
	size_t req_start, req_len, rsp_start;
	const struct response *rsp;

	/* The second binding's name is not an OID: nothing is answered, not
	 * even the first binding.
	 */
	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, two, ARRAY_SIZE(two),
				&req_start);
	zassert_equal(req_buf[req_start + req_len - 11], SNMP_BER_TAG_OID,
		      "Test assumes the last binding's name starts 11 bytes from the end");
	req_buf[req_start + req_len - 11] = SNMP_BER_TAG_OCTET_STRING;
	zassert_equal(snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf,
					   sizeof(rsp_buf), &rsp_start),
		      0);

	/* A name that is no identifier of SNMP */
	zassert_is_null(exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, illegal,
				 ARRAY_SIZE(illegal)));

	/* Trailing bytes inside a binding */
	zassert_equal(snmp_process_message(NULL, trailing, sizeof(trailing), rsp_buf,
					   sizeof(rsp_buf), &rsp_start),
		      0);

	/* The same request without the extra byte is answered */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
}

/* A name with more sub-identifiers than the agent holds is the name of no
 * instance, and a request that carries one is answered like any other. There
 * is no such name when the agent holds as many as SNMP allows.
 */
ZTEST(snmp_pdu, test_long_names)
{
	/* Below scalars, past their instances, and outside the whole view */
	static const uint32_t below_a[CONFIG_SNMP_OID_MAX_LEN + 1] = {TEST_OID_A, 0};
	static const uint32_t below_c[CONFIG_SNMP_OID_MAX_LEN + 1] = {TEST_OID_C, 0};
	static const uint32_t before[CONFIG_SNMP_OID_MAX_LEN + 1] = {1, 1};
	static const uint32_t beyond[CONFIG_SNMP_OID_MAX_LEN + 1] = {2, 5};
	const struct req_vb get[] = {
		{below_a, ARRAY_SIZE(below_a), {0}},
		{before, ARRAY_SIZE(before), {0}},
		{beyond, ARRAY_SIZE(beyond), {0}},
	};
	const struct req_vb next_a[] = {VB_NULL(TEST_OID_A, 0)};
	const struct req_vb bulk[] = {
		{below_a, ARRAY_SIZE(below_a), {0}},
		{beyond, ARRAY_SIZE(beyond), {0}},
	};
	const struct req_vb set[] = {{below_c, ARRAY_SIZE(below_c), {SNMP_BER_TAG_INTEGER, 7}}};
	const struct req_vb set_outside[] = {
		{beyond, ARRAY_SIZE(beyond), {SNMP_BER_TAG_INTEGER, 7}}};
	uint32_t after_a[CONFIG_SNMP_OID_MAX_LEN];
	size_t after_a_len;
	const struct response *rsp;

	if (CONFIG_SNMP_OID_MAX_LEN >= SNMP_BER_OID_ARCS_MAX) {
		ztest_test_skip();
	}

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_ok(rsp, 3);
	expect_oid(&rsp->vb[0], below_a, ARRAY_SIZE(below_a));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_NO_SUCH_INSTANCE);
	expect_oid(&rsp->vb[1], before, ARRAY_SIZE(before));
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);
	expect_oid(&rsp->vb[2], beyond, ARRAY_SIZE(beyond));
	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_NO_SUCH_OBJECT);

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);
	expect_echo(rsp, get, ARRAY_SIZE(get));

	/* The successor of a long name is that of the part the agent holds */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, next_a,
		       ARRAY_SIZE(next_a));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	after_a_len = rsp->vb[0].oid_len;
	memcpy(after_a, rsp->vb[0].oid, after_a_len * sizeof(uint32_t));

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_ok(rsp, 3);
	expect_oid(&rsp->vb[0], after_a, after_a_len);
	zassert_true(rsp->vb[1].oid_len <= CONFIG_SNMP_OID_MAX_LEN, "A successor expected");
	expect_oid(&rsp->vb[2], beyond, ARRAY_SIZE(beyond));
	zassert_equal(rsp->vb[2].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, get, ARRAY_SIZE(get));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 3);
	expect_echo(rsp, get, ARRAY_SIZE(get));

	/* A repeater without any successor repeats its name in every repetition */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 2, bulk, ARRAY_SIZE(bulk));
	zassert_not_null(rsp);
	expect_ok(rsp, 4);
	expect_oid(&rsp->vb[0], after_a, after_a_len);
	expect_oid(&rsp->vb[1], beyond, ARRAY_SIZE(beyond));
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);
	zassert_true(rsp->vb[2].oid_len <= CONFIG_SNMP_OID_MAX_LEN, "A successor expected");
	expect_oid(&rsp->vb[3], beyond, ARRAY_SIZE(beyond));
	zassert_equal(rsp->vb[3].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);

	/* The same as a non-repeater */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 2, 0, bulk, ARRAY_SIZE(bulk));
	zassert_not_null(rsp);
	expect_ok(rsp, 2);
	expect_oid(&rsp->vb[0], after_a, after_a_len);
	expect_oid(&rsp->vb[1], beyond, ARRAY_SIZE(beyond));
	zassert_equal(rsp->vb[1].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set, ARRAY_SIZE(set));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_CREATION, 1);
	expect_echo(rsp, set, ARRAY_SIZE(set));
	zassert_equal(test_c_value(), 42);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_outside,
		       ARRAY_SIZE(set_outside));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);
}

/* RFC 3416 4.2.5 (2) and (7): notWritable versus noCreation for rows. */
ZTEST(snmp_pdu, test_set_rows)
{
	const struct req_vb no_row_writable[] = {VB_INT(1, TEST_OID_T_COL1, 6)};
	const struct req_vb no_row_read_only[] = {VB_INT(1, TEST_OID_T_COL2, 6)};
	const struct req_vb set_row[] = {VB_INT(55, TEST_OID_T_COL1, 5)};
	const struct req_vb restore_row[] = {VB_INT(50, TEST_OID_T_COL1, 5)};
	const struct req_vb get_row[] = {VB_NULL(TEST_OID_T_COL1, 5)};
	const struct response *rsp;

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, no_row_writable,
		       ARRAY_SIZE(no_row_writable));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_CREATION, 1);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, no_row_read_only,
		       ARRAY_SIZE(no_row_read_only));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);

	/* Both map to noSuchName in version 1 */
	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, no_row_writable,
		       ARRAY_SIZE(no_row_writable));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_row,
		       ARRAY_SIZE(set_row));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_row, ARRAY_SIZE(get_row));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].i32, 55);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, restore_row,
		       ARRAY_SIZE(restore_row));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
}

/* A row that is there when the request is checked and gone when it is
 * committed is a commit that failed, not a row that cannot be created.
 */
ZTEST(snmp_pdu, test_set_row_vanishes)
{
	const struct req_vb row_second[] = {VB_INT(7, TEST_OID_C, 0),
					    VB_INT(5, TEST_OID_T_COL1, 5)};
	const struct req_vb row_first[] = {VB_INT(5, TEST_OID_T_COL1, 5), VB_INT(7, TEST_OID_C, 0)};
	const struct response *rsp;

	test_set_row_lookup_limit(1);
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, row_second,
		       ARRAY_SIZE(row_second));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_UNDO_FAILED, 0);
	expect_echo(rsp, row_second, ARRAY_SIZE(row_second));
	zassert_equal(test_c_value(), 7, "The committed binding stays applied");
	test_c_reset();

	test_set_row_lookup_limit(1);
	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, row_second,
		       ARRAY_SIZE(row_second));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 2);
	test_c_reset();

	/* Nothing was committed before it */
	test_set_row_lookup_limit(1);
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, row_first,
		       ARRAY_SIZE(row_first));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_COMMIT_FAILED, 1);
	zassert_equal(test_c_value(), 42, "Later bindings are not committed after a failure");
	test_c_reset();

	/* A row that is not there for the check either cannot be created */
	test_set_row_lookup_limit(0);
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, row_second,
		       ARRAY_SIZE(row_second));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_CREATION, 2);
	zassert_equal(test_c_value(), 42);
	test_c_reset();
}

/* SET an instance to a value of the given tag whose content is the string */
static const struct response *set_tagged(uint8_t tag, const char *content, const uint32_t *oid,
					 size_t oid_len)
{
	const struct req_vb vb = {oid, oid_len, {SNMP_BER_TAG_OCTET_STRING, 0, content}};
	size_t value_len = snmp_ber_sizeof_octets(strlen(content));
	size_t req_start, req_len, rsp_start, rsp_len;

	req_len = build_request(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, &vb, 1, &req_start);
	zassert_equal(req_buf[req_start + req_len - value_len], SNMP_BER_TAG_OCTET_STRING,
		      "Test assumes the value is the last thing in the request");
	req_buf[req_start + req_len - value_len] = tag;

	rsp_len = snmp_process_message(NULL, &req_buf[req_start], req_len, rsp_buf, sizeof(rsp_buf),
				       &rsp_start);
	zassert_true(rsp_len > 0);

	return parse_response(&rsp_buf[rsp_start], rsp_len);
}

/* SET an instance to a value of five bytes under the given tag: more than an
 * INTEGER or an IpAddress can have.
 */
static const struct response *set_five_bytes(uint8_t tag, const uint32_t *oid, size_t oid_len)
{
	return set_tagged(tag, "12345", oid, oid_len);
}

/* RFC 3416 4.2.5: a name that cannot be written is notWritable (2) whatever
 * the value, and the type of the value (3) comes before its length (4).
 */
ZTEST(snmp_pdu, test_set_check_order)
{
	const struct req_vb missing[] = {VB_TAG(SNMP_BER_TAG_OPAQUE, TEST_BASE, 9, 0)};
	const struct req_vb read_only[] = {VB_TAG(SNMP_BER_TAG_OPAQUE, TEST_OID_A, 0)};
	const struct req_vb read_only_row[] = {VB_TAG(SNMP_BER_TAG_OPAQUE, TEST_OID_T_COL2, 6)};
	const struct req_vb no_row[] = {VB_TAG(SNMP_BER_TAG_OPAQUE, TEST_OID_T_COL1, 6)};
	const struct req_vb no_row_string[] = {VB_STR("x", TEST_OID_T_COL1, 6)};
	const struct response *rsp;

	/* A type the agent does not know */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, missing,
		       ARRAY_SIZE(missing));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, read_only,
		       ARRAY_SIZE(read_only));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, read_only_row,
		       ARRAY_SIZE(read_only_row));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);
	rsp = exchange(V1, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, missing, ARRAY_SIZE(missing));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);

	/* A value too long for its type */
	rsp = set_five_bytes(SNMP_BER_TAG_INTEGER, OID(TEST_BASE, 9, 0), OID_LEN(TEST_BASE, 9, 0));
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);
	rsp = set_five_bytes(SNMP_BER_TAG_INTEGER, OID(TEST_OID_A, 0), OID_LEN(TEST_OID_A, 0));
	expect_error(rsp, SNMP_ERR_NOT_WRITABLE, 1);

	/* Of another type than the instance, it is of the wrong type first */
	rsp = set_five_bytes(SNMP_BER_TAG_IPADDRESS, OID(TEST_OID_C, 0), OID_LEN(TEST_OID_C, 0));
	expect_error(rsp, SNMP_ERR_WRONG_TYPE, 1);
	rsp = set_five_bytes(SNMP_BER_TAG_INTEGER, OID(TEST_OID_C, 0), OID_LEN(TEST_OID_C, 0));
	expect_error(rsp, SNMP_ERR_WRONG_LENGTH, 1);

	/* A writable column without the row: both come before noCreation (7) */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, no_row, ARRAY_SIZE(no_row));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_TYPE, 1);
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, no_row_string,
		       ARRAY_SIZE(no_row_string));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_WRONG_TYPE, 1);
	rsp = set_five_bytes(SNMP_BER_TAG_INTEGER, OID(TEST_OID_T_COL1, 6),
			     OID_LEN(TEST_OID_T_COL1, 6));
	expect_error(rsp, SNMP_ERR_WRONG_LENGTH, 1);
}

/* RFC 3416 4.2.5 (4): a value that is encoded as its type demands but has a
 * length no instance of the type can have is of the wrong length.
 */
ZTEST(snmp_pdu, test_set_wrong_length)
{
	/* 1.3 and a one in every further sub-identifier */
	char identifier[CONFIG_SNMP_OID_MAX_LEN + 1];
	const struct response *rsp;

	rsp = set_tagged(SNMP_BER_TAG_IPADDRESS, "1234", OID(TEST_OID_G, 0),
			 OID_LEN(TEST_OID_G, 0));
	expect_ok(rsp, 1);
	rsp = set_tagged(SNMP_BER_TAG_IPADDRESS, "123", OID(TEST_OID_G, 0), OID_LEN(TEST_OID_G, 0));
	expect_error(rsp, SNMP_ERR_WRONG_LENGTH, 1);
	rsp = set_five_bytes(SNMP_BER_TAG_IPADDRESS, OID(TEST_OID_G, 0), OID_LEN(TEST_OID_G, 0));
	expect_error(rsp, SNMP_ERR_WRONG_LENGTH, 1);

	/* As many sub-identifiers as the agent holds, and one more: that is
	 * not an OBJECT IDENTIFIER when the agent holds as many as SNMP allows.
	 */
	memset(identifier, 1, sizeof(identifier));
	identifier[0] = 0x2B;
	identifier[CONFIG_SNMP_OID_MAX_LEN - 1] = '\0';
	rsp = set_tagged(SNMP_BER_TAG_OID, identifier, OID(TEST_OID_F, 0), OID_LEN(TEST_OID_F, 0));
	expect_ok(rsp, 1);

	identifier[CONFIG_SNMP_OID_MAX_LEN - 1] = 1;
	identifier[CONFIG_SNMP_OID_MAX_LEN] = '\0';
	rsp = set_tagged(SNMP_BER_TAG_OID, identifier, OID(TEST_OID_F, 0), OID_LEN(TEST_OID_F, 0));
	expect_error(rsp,
		     (CONFIG_SNMP_OID_MAX_LEN < SNMP_BER_OID_ARCS_MAX) ? SNMP_ERR_WRONG_LENGTH
								       : SNMP_ERR_WRONG_ENCODING,
		     1);
}

/* Getter failures: -ENOENT hides the instance, anything else is genErr. A
 * SET does not read the instance and is not affected by them.
 */
ZTEST(snmp_pdu, test_getter_errors)
{
	const struct req_vb get_e[] = {VB_NULL(TEST_OID_E, 0)};
	const struct req_vb next_d[] = {VB_NULL(TEST_OID_D, 0)};
	const struct req_vb set_e[] = {VB_INT(1, TEST_OID_E, 0)};
	const struct response *rsp;

	test_set_get_mode(TEST_GET_EIO);

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_e, ARRAY_SIZE(get_e));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 1);
	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_e, ARRAY_SIZE(get_e));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 1);

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, next_d,
		       ARRAY_SIZE(next_d));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 1);

	/* GETBULK reports the index of the binding in the request */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 2, next_d,
		       ARRAY_SIZE(next_d));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_GEN_ERR, 1);

	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_e, ARRAY_SIZE(set_e));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(test_e_value(), 1);

	test_set_get_mode(TEST_GET_ENOENT);

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_e, ARRAY_SIZE(get_e));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_NO_SUCH_INSTANCE);
	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_e, ARRAY_SIZE(get_e));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);

	/* Both e and c vanish; the end of view names the request, not the
	 * last instance that was tried.
	 */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, next_d,
		       ARRAY_SIZE(next_d));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_oid(&rsp->vb[0], OID(TEST_OID_D, 0), OID_LEN(TEST_OID_D, 0));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);

	rsp = exchange(V1, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, next_d,
		       ARRAY_SIZE(next_d));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 3, next_d,
		       ARRAY_SIZE(next_d));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	expect_oid(&rsp->vb[0], OID(TEST_OID_D, 0), OID_LEN(TEST_OID_D, 0));
	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_END_OF_MIB_VIEW);

	/* The setter of e reports the instance as missing as well */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_e, ARRAY_SIZE(set_e));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_CREATION, 1);
}

/* RFC 3416 4.2.3: a repeater that reached the end of the view keeps the name
 * of its last successor while the others go on.
 */
ZTEST(snmp_pdu, test_getbulk_end_of_view)
{
	/* The value in a request is ignored, an endOfMibView included */
	const struct req_vb vbs[] = {
		VB_TAG(SNMP_BER_TAG_END_OF_MIB_VIEW, TEST_OID_E, 0),
		VB_NULL(TEST_OID_A),
	};
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_BULK_REQUEST, 0, 4, vbs, ARRAY_SIZE(vbs));
	zassert_not_null(rsp);
	expect_ok(rsp, 8);

	for (size_t i = 0; i < 8; i += 2) {
		expect_oid(&rsp->vb[i], OID(TEST_OID_C, 0), OID_LEN(TEST_OID_C, 0));
		zassert_equal(rsp->vb[i].tag,
			      (i == 0) ? SNMP_BER_TAG_INTEGER : SNMP_BER_TAG_END_OF_MIB_VIEW);
	}

	expect_oid(&rsp->vb[1], OID(TEST_OID_A, 0), OID_LEN(TEST_OID_A, 0));
	expect_oid(&rsp->vb[3], OID(TEST_OID_B, 0), OID_LEN(TEST_OID_B, 0));
	expect_oid(&rsp->vb[5], OID(TEST_OID_T_COL1, 2), OID_LEN(TEST_OID_T_COL1, 2));
	expect_oid(&rsp->vb[7], OID(TEST_OID_T_COL1, 5), OID_LEN(TEST_OID_T_COL1, 5));
	zassert_equal(rsp->vb[7].tag, SNMP_BER_TAG_INTEGER);
}

ZTEST(snmp_pdu, test_set_access)
{
	static const struct snmp_community no_write[] = {
		{.name = "", .security_name = SNMP_SECURITY_NAME_WRITE},
		{.name = "public", .security_name = SNMP_SECURITY_NAME_READ},
	};
	const struct req_vb set_c[] = {VB_INT(9, TEST_OID_C, 0)};
	const struct req_vb set_two[] = {VB_INT(9, TEST_OID_C, 0), VB_INT(9, TEST_OID_C, 0)};
	const struct req_vb get_c[] = {VB_NULL(TEST_OID_C, 0)};
	const struct response *rsp;

	/* The read community cannot write */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_AUTHORIZATION_ERROR, 0);
	expect_echo(rsp, set_c, ARRAY_SIZE(set_c));
	zassert_equal(test_c_value(), 42);

	/* A request without bindings changes nothing that needs a view */
	rsp = exchange(V2C, "public", SNMP_BER_TAG_SET_REQUEST, 0, 0, NULL, 0);
	zassert_not_null(rsp);
	expect_ok(rsp, 0);

	/* Version 1 names the first binding, when there is one */
	rsp = exchange(V1, "public", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);
	expect_echo(rsp, set_c, ARRAY_SIZE(set_c));

	rsp = exchange(V1, "public", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_two, ARRAY_SIZE(set_two));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);
	expect_echo(rsp, set_two, ARRAY_SIZE(set_two));

	rsp = exchange(V1, "public", SNMP_BER_TAG_SET_REQUEST, 0, 0, NULL, 0);
	zassert_not_null(rsp);
	expect_ok(rsp, 0);
	zassert_equal(test_c_value(), 42);

	/* The write community can read */
	rsp = exchange(V2C, "private", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_c, ARRAY_SIZE(get_c));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(rsp->vb[0].i32, 42);

	/* An empty write community disables SET */
	zassert_ok(snmp_agent_set_communities(no_write, ARRAY_SIZE(no_write)));
	zassert_is_null(exchange(V2C, "", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c)),
			"Empty community must not match");
	zassert_is_null(
		exchange(V2C, "private", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c)));
}

ZTEST(snmp_pdu, test_community)
{
	static const struct snmp_community zephyr[] = {
		{.name = "zephyr", .security_name = SNMP_SECURITY_NAME_READ},
	};
	const struct req_vb get_a[] = {VB_NULL(TEST_OID_A, 0)};
	const struct response *rsp;

	zassert_is_null(
		exchange(V2C, "wrong", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));
	zassert_is_null(
		exchange(V2C, "publi", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)),
		"Prefix of the community must not match");
	zassert_is_null(
		exchange(V2C, "publicx", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));

	zassert_ok(snmp_agent_set_communities(zephyr, ARRAY_SIZE(zephyr)));
	zassert_is_null(
		exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));
	rsp = exchange(V2C, "zephyr", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);

	/* Back to the communities of Kconfig */
	zassert_ok(snmp_agent_set_communities(NULL, 0));
	zassert_not_null(
		exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));
	zassert_is_null(
		exchange(V2C, "zephyr", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));
}

ZTEST(snmp_pdu, test_dropped_messages)
{
	const struct req_vb get_a[] = {VB_NULL(TEST_OID_A, 0)};
	static const uint8_t garbage[] = {0x30, 0x03, 0x02, 0x01};
	static const uint8_t not_a_sequence[] = {0x04, 0x01, 0x00};
	size_t req_start, req_len, rsp_start;

	zassert_equal(snmp_process_message(NULL, garbage, sizeof(garbage), rsp_buf, sizeof(rsp_buf),
					   &rsp_start),
		      0);
	zassert_equal(snmp_process_message(NULL, not_a_sequence, sizeof(not_a_sequence), rsp_buf,
					   sizeof(rsp_buf), &rsp_start),
		      0);
	zassert_equal(snmp_process_message(NULL, garbage, 0, rsp_buf, sizeof(rsp_buf), &rsp_start),
		      0);

	/* Unsupported version */
	zassert_is_null(
		exchange(2, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a)));

	/* PDU types an agent does not answer */
	zassert_is_null(
		exchange(V2C, "public", SNMP_BER_TAG_RESPONSE, 0, 0, get_a, ARRAY_SIZE(get_a)));
	zassert_is_null(
		exchange(V2C, "public", SNMP_BER_TAG_TRAP_V2, 0, 0, get_a, ARRAY_SIZE(get_a)));
	zassert_is_null(exchange(V2C, "public", SNMP_BER_TAG_INFORM_REQUEST, 0, 0, get_a,
				 ARRAY_SIZE(get_a)));
	zassert_is_null(
		exchange(V2C, "public", SNMP_BER_TAG_REPORT, 0, 0, get_a, ARRAY_SIZE(get_a)));
	zassert_is_null(
		exchange(V1, "public", SNMP_BER_TAG_TRAP_V1, 0, 0, get_a, ARRAY_SIZE(get_a)));

	/* A truncated request is dropped rather than answered partially */
	req_len = build_request(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a,
				ARRAY_SIZE(get_a), &req_start);
	zassert_equal(snmp_process_message(NULL, &req_buf[req_start], req_len - 1, rsp_buf,
					   sizeof(rsp_buf), &rsp_start),
		      0);
}

ZTEST(snmp_pdu, test_empty_request)
{
	const struct response *rsp;

	rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, NULL, 0);
	zassert_not_null(rsp);
	expect_ok(rsp, 0);
}

ZTEST_SUITE(snmp_pdu, NULL, NULL, before, NULL, NULL);
