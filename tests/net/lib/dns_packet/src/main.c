/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/byteorder.h>
#include <dns_pack.h>
#include <dns_internal.h>

#define MAX_BUF_SIZE	512
/* RFC 1035, 4.1.1. Header section format */
#define DNS_HEADER_SIZE	12

static uint8_t dns_buf[MAX_BUF_SIZE];
static uint16_t dns_buf_len;

static uint8_t qname[MAX_BUF_SIZE];
static uint16_t qname_len;

static struct dns_resolve_context dns_ctx;

/* Domain: www.zephyrproject.org
 * Type: standard query (IPv4)
 * Transaction ID: 0xda0f
 * Recursion desired
 */
static uint8_t query_ipv4[] = { 0xda, 0x0f, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00,
				0x00, 0x00, 0x00, 0x00, 0x03, 0x77, 0x77, 0x77,
				0x0d, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x70,
				0x72, 0x6f, 0x6a, 0x65, 0x63, 0x74, 0x03, 0x6f,
				0x72, 0x67, 0x00, 0x00, 0x01, 0x00, 0x01 };

#define DNAME1 "www.zephyrproject.org"
#define DNAME1_FQDN DNAME1 "."

/* Domain: zephyr.local
 * Type: standard query (IPv6)
 * Recursion not desired
 */
static uint8_t query_mdns[] = {
	0xda, 0x0f, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x06, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61,
	0x6c, 0x00, 0x00, 0x01, 0x00, 0x01,
};

#define ZEPHYR_LOCAL "zephyr.local"

static uint16_t tid1 = 0xda0f;

static int eval_query(const char *dname, uint16_t tid, enum dns_rr_type type,
		      uint8_t *expected, uint16_t expected_len)
{
	uint8_t *question;
	int rc;

	rc = dns_msg_pack_qname(&qname_len, qname, MAX_BUF_SIZE, dname);
	if (rc != 0) {
		goto lb_exit;
	}

	rc = dns_msg_pack_query(dns_buf, &dns_buf_len, MAX_BUF_SIZE, qname, qname_len,
				tid, type);
	if (rc != 0) {
		goto lb_exit;
	}

	if (dns_unpack_header_id(dns_buf) != tid) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* This is a query */
	if (dns_header_qr(dns_buf) != DNS_QUERY) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* This is a query (standard query) */
	if (dns_header_opcode(dns_buf) != DNS_QUERY) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Authoritative Answer must be 0 for a Query */
	if (dns_header_aa(dns_buf) != 0) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* TrunCation is always 0 */
	if (dns_header_tc(dns_buf) != 0) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Recursion Desired is always 1 */
	if (dns_header_rd(dns_buf) != 1) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Recursion Available is always 0 */
	if (dns_header_ra(dns_buf) != 0) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Z is always 0 */
	if (dns_header_z(dns_buf) != 0) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Response code must be 0 (no error) */
	if (dns_header_rcode(dns_buf) != DNS_HEADER_NOERROR) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Question counter must be 1 */
	if (dns_header_qdcount(dns_buf) != 1) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Answer counter must be 0 */
	if (dns_header_ancount(dns_buf) != 0) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Name server resource records counter must be 0 */
	if (dns_header_nscount(dns_buf) != 0) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* Additional records counter must be 0 */
	if (dns_header_arcount(dns_buf) != 0) {
		rc = -EINVAL;
		goto lb_exit;
	}

	question = dns_buf + DNS_HEADER_SIZE;

	/* QClass */
	if (dns_unpack_query_qclass(question + qname_len) != DNS_CLASS_IN) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* QType */
	if (dns_unpack_query_qtype(question + qname_len) != type) {
		rc = -EINVAL;
		goto lb_exit;
	}

	/* compare with the expected result */
	if (dns_buf_len != expected_len) {
		rc = -EINVAL;
		goto lb_exit;
	}

	if (memcmp(expected, dns_buf, dns_buf_len) != 0) {
		rc = -EINVAL;
		goto lb_exit;
	}

lb_exit:
	return rc;
}

/* The DNS response min size is computed as follows:
 * (hdr size) + (question min size) +  (RR min size)
 */
#define RESPONSE_MIN_SIZE	(DNS_HEADER_SIZE + 6 + 14)

/* DNS QNAME size here is 2 because we use DNS pointers */
#define NAME_PTR_SIZE	2
/* DNS integer size */
#define INT_SIZE	2
/* DNS answer TTL size */
#define ANS_TTL_SIZE	4

struct dns_response_test {
	/* domain name: example.com */
	const char *dname;

	/* expected result */
	uint8_t *res;
	/* expected result length */
	uint16_t res_len;

	/* transaction id */
	uint16_t tid;
	/* A, AAAA */
	uint8_t answer_type;
	/* answer counter */
	uint8_t ancount;
	/* answer TTL */
	uint32_t ttl;
	/* recursion available */
	uint8_t ra;
	/* recursion desired */
	uint8_t rd;
	/* data len */
	uint8_t rdlen;
	/* data */
	const uint8_t *rdata;
};

/* This routine evaluates DNS responses with one RR, and assumes that the
 * RR's name points to the DNS question's qname.
 */
static int eval_response1(struct dns_response_test *resp, bool unpack_answer)
{
	uint8_t *ptr = resp->res;
	uint16_t offset;
	int  rc;

	if (resp->res_len < RESPONSE_MIN_SIZE) {
		rc = __LINE__;
		goto lb_exit;
	}

	if (dns_unpack_header_id(resp->res) != resp->tid) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* This is a response */
	if (dns_header_qr(resp->res) != DNS_RESPONSE) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* For the DNS response, this value is standard query */
	if (dns_header_opcode(resp->res) != DNS_QUERY) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Authoritative Answer */
	if (dns_header_aa(resp->res) != 0) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* TrunCation is always 0 */
	if (dns_header_tc(resp->res) != 0) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Recursion Desired */
	if (dns_header_rd(resp->res) != resp->rd) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Recursion Available */
	if (dns_header_ra(resp->res) != resp->ra) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Z is always 0 */
	if (dns_header_z(resp->res) != 0) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Response code must be 0 (no error) */
	if (dns_header_rcode(resp->res) != DNS_HEADER_NOERROR) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Question counter must be 1 */
	if (dns_header_qdcount(resp->res) != 1) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Answer counter */
	if (dns_header_ancount(resp->res) != resp->ancount) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Name server resource records counter must be 0 */
	if (dns_header_nscount(resp->res) != 0) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* Additional records counter must be 0 */
	if (dns_header_arcount(resp->res) != 0) {
		rc = __LINE__;
		goto lb_exit;
	}

	rc = dns_msg_pack_qname(&qname_len, qname, MAX_BUF_SIZE, resp->dname);
	if (rc != 0) {
		goto lb_exit;
	}

	offset = DNS_HEADER_SIZE;

	/* DNS header + qname + qtype (int size) + qclass (int size) */
	if (offset + qname_len + 2 * INT_SIZE >= resp->res_len) {
		rc = __LINE__;
		goto lb_exit;
	}

	if (memcmp(qname, resp->res + offset, qname_len) != 0) {
		rc = __LINE__;
		goto lb_exit;
	}

	offset += qname_len;

	if (dns_unpack_query_qtype(resp->res + offset) != resp->answer_type) {
		rc = __LINE__;
		goto lb_exit;
	}

	if (dns_unpack_query_qclass(resp->res + offset) != DNS_CLASS_IN) {
		rc = __LINE__;
		goto lb_exit;
	}

	/* qtype and qclass */
	offset += INT_SIZE + INT_SIZE;

	if (unpack_answer) {
		uint32_t ttl;
		struct dns_msg_t msg;
		enum dns_rr_type answer_type;

		msg.msg = resp->res;
		msg.msg_size = resp->res_len;
		msg.answer_offset = offset;

		if (dns_unpack_answer(&msg, DNS_ANSWER_MIN_SIZE, &ttl, &answer_type) < 0) {
			rc = __LINE__;
			goto lb_exit;
		}

		offset = msg.response_position;
	} else {
		/* 0xc0 and 0x0c are derived from RFC 1035 4.1.4 Message
		 * compression. 0x0c is the DNS Header Size (fixed size) and
		 * 0xc0 is the DNS pointer marker.
		 */
		if (resp->res[offset + 0] != 0xc0 ||
		    resp->res[offset + 1] != 0x0c) {
			rc = __LINE__;
			goto lb_exit;
		}

		/* simplify the following lines by applying the offset here */
		resp->res += offset;
		offset = NAME_PTR_SIZE;

		if (dns_answer_type(NAME_PTR_SIZE,
				    resp->res) != resp->answer_type) {
			rc = __LINE__;
			goto lb_exit;
		}

		offset += INT_SIZE;

		if (dns_answer_class(NAME_PTR_SIZE,
				     resp->res) != DNS_CLASS_IN) {
			rc = __LINE__;
			goto lb_exit;
		}

		offset += INT_SIZE;

		if (dns_answer_ttl(NAME_PTR_SIZE, resp->res) != resp->ttl) {
			rc = __LINE__;
			goto lb_exit;
		}

		offset += ANS_TTL_SIZE;

		if (dns_answer_rdlength(NAME_PTR_SIZE,
					resp->res) != resp->rdlen) {
			rc = __LINE__;
			goto lb_exit;
		}

		offset += INT_SIZE;
	}

	if (resp->rdlen + offset > resp->res_len) {
		rc = __LINE__;
		goto lb_exit;
	}

	if (memcmp(resp->res + offset, resp->rdata, resp->rdlen) != 0) {
		rc = __LINE__;
	}

lb_exit:
	resp->res = ptr;

	return -rc;
}


ZTEST(dns_packet, test_dns_query)
{
	int rc;

	rc = eval_query(DNAME1, tid1, DNS_RR_TYPE_A,
			query_ipv4, sizeof(query_ipv4));
	zassert_equal(rc, 0, "Query test failed for domain: "DNAME1);

	rc = eval_query(DNAME1_FQDN, tid1, DNS_RR_TYPE_A,
			query_ipv4, sizeof(query_ipv4));
	zassert_equal(rc, 0, "Query test failed for domain: "DNAME1_FQDN);

	rc = eval_query(NULL, tid1, DNS_RR_TYPE_A,
			query_ipv4, sizeof(query_ipv4));
	zassert_not_equal(rc, 0, "Query test with invalid domain name failed");

	rc = eval_query(DNAME1, tid1, DNS_RR_TYPE_AAAA,
			query_ipv4, sizeof(query_ipv4));
	zassert_not_equal(rc, 0, "Query test for IPv4 with RR type AAAA failed");

	rc = eval_query(DNAME1, tid1 + 1, DNS_RR_TYPE_A,
			query_ipv4, sizeof(query_ipv4));
	zassert_not_equal(rc, 0, "Query test with invalid ID failed");
}

/* DNS response for www.zephyrproject.org with the following parameters:
 * Transaction ID: 0xb041
 * Answer type: RR A
 * Answer counter: 1
 * TTL: 3028
 * Recursion Available: 1
 * RD len: 4 (IPv4 Address)
 * RData: 140.211.169.8
 */
static uint8_t resp_ipv4[] = { 0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
			       0x00, 0x00, 0x00, 0x00, 0x03, 0x77, 0x77, 0x77,
			       0x0d, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x70,
			       0x72, 0x6f, 0x6a, 0x65, 0x63, 0x74, 0x03, 0x6f,
			       0x72, 0x67, 0x00, 0x00, 0x01, 0x00, 0x01, 0xc0,
			       0x0c, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x0b,
			       0xd4, 0x00, 0x04, 0x8c, 0xd3, 0xa9, 0x08 };

static const uint8_t resp_ipv4_addr[] = {140, 211, 169, 8};

ZTEST(dns_packet, test_dns_response)
{
	struct dns_response_test test = {
		.dname = DNAME1,
		.res = resp_ipv4,
		.res_len = sizeof(resp_ipv4),
		.tid = 0xb041,
		.answer_type = DNS_RR_TYPE_A,
		.ancount = 1,
		.ttl = 3028,
		.ra = 1,
		.rd = 1,
		.rdlen = 4, /* IPv4 test */
		.rdata = resp_ipv4_addr
	};
	struct dns_response_test test1, test2;
	int rc;

	memcpy(&test1, &test, sizeof(test1));
	rc = eval_response1(&test1, false);
	zassert_equal(rc, 0,
		      "Response test failed for domain: " DNAME1
		      " at line %d", -rc);

	/* Test also using dns_unpack_answer() API */
	memcpy(&test2, &test, sizeof(test2));
	rc = eval_response1(&test2, true);
	zassert_equal(rc, 0,
		      "Response test 2 failed for domain: " DNAME1
		      " at line %d", -rc);
}

/* Domain: www.wireshark.org
 * Type: standard query (IPv4)
 * Transaction ID: 0x2121
 * Answer is for a.www.wireshark.org for testing purposes.
 */
char answer_ipv4[] = {
	0x21, 0x21, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00, 0x03, 0x77, 0x77, 0x77,
	0x09, 0x77, 0x69, 0x72, 0x65, 0x73, 0x68, 0x61,
	0x72, 0x6b, 0x03, 0x6f, 0x72, 0x67, 0x00, 0x00,
	0x01, 0x00, 0x01, 0x01, 0x61, 0xc0, 0x0c, 0x00, 0x01, 0x00,
	0x01, 0x00, 0x00, 0x02, 0x58, 0x00, 0x04, 0xae,
	0x89, 0x2a, 0x41
};

#define DNAME2 "www.wireshark.org"

static const uint8_t answer_ipv4_addr[] = { 174, 137, 42, 65 };

ZTEST(dns_packet, test_dns_response2)
{
	struct dns_response_test test1 = {
		.dname = DNAME2,
		.res = answer_ipv4,
		.res_len = sizeof(answer_ipv4),
		.tid = 0x2121,
		.answer_type = DNS_RR_TYPE_A,
		.ancount = 1,
		.ttl = 600,
		.ra = 1,
		.rd = 1,
		.rdlen = 4, /* IPv4 test */
		.rdata = answer_ipv4_addr
	};
	int rc;

	/* Test also using dns_unpack_answer() API */
	rc = eval_response1(&test1, true);
	zassert_equal(rc, 0,
		      "Response test 2 failed for domain: " DNAME2
		      " at line %d", -rc);
}

ZTEST(dns_packet, test_mdns_query)
{
	int rc;

	rc = eval_query(ZEPHYR_LOCAL, tid1, DNS_RR_TYPE_A,
			query_mdns, sizeof(query_mdns));
	zassert_equal(rc, 0, "Query test failed for domain: " ZEPHYR_LOCAL);
}

/* DNS response for zephyr.local with the following parameters:
 * Transaction ID: 0xf2b6
 * Answer type: RR AAAA
 * Answer counter: 1
 * TTL: 30
 * Recursion Available: 0
 * RD len: 16 (IPv6 Address)
 * RData: fe80:0000:0000:0000:0200:5eff:fe00:5337
 */
static uint8_t resp_ipv6[] = {
	0xf2, 0xb6, 0x80, 0x00, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00, 0x06, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61,
	0x6c, 0x00, 0x00, 0x1c, 0x00, 0x01, 0x06, 0x7a,
	0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f,
	0x63, 0x61, 0x6c, 0x00, 0x00, 0x1c, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x1e, 0x00, 0x10, 0xfe, 0x80,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00,
	0x5e, 0xff, 0xfe, 0x00, 0x53, 0x37,
};

static const uint8_t resp_ipv6_addr[] = {
	0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 0x00, 0x5e, 0xff, 0xfe, 0x00, 0x53, 0x37
};

ZTEST(dns_packet, test_mdns_response)
{
	struct dns_response_test test1 = {
		.dname = ZEPHYR_LOCAL,
		.res = resp_ipv6,
		.res_len = sizeof(resp_ipv6),
		.tid = 0xf2b6,
		.answer_type = DNS_RR_TYPE_AAAA,
		.ancount = 1,
		.ttl = 30,
		.ra = 0,
		.rd = 0,
		.rdlen = 16, /* IPv6 test */
		.rdata = resp_ipv6_addr,
	};
	int rc;

	rc = eval_response1(&test1, true);
	zassert_equal(rc, 0,
		      "Response test failed for domain: " ZEPHYR_LOCAL
		      " at line %d", -rc);
}

static uint8_t resp_truncated_response_ipv4_1[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Query type */
	0x00, 0x01,

	/* Query class */
	0x00, 0x01,

	/* Answer data is missing */
};

static uint8_t resp_truncated_response_ipv4_2[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Rest of the data is missing */
};

static uint8_t resp_truncated_response_ipv4_3[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Query type */
	0x00, 0x01,

	/* Query class */
	0x00, 0x01,

	/* Answer name */
	0xc0, 0x1c,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,
};

static uint8_t resp_truncated_response_ipv4_4[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Query type */
	0x00, 0x01,

	/* Query class */
	0x00, 0x01,

	/* Answer name */
	0xc0, 0x1c,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,
};

static uint8_t resp_truncated_response_ipv4_5[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Query type */
	0x00, 0x01,

	/* Query class */
	0x00, 0x01,

	/* Answer name */
	0xc0, 0x1c,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,

	/* Resource data length */
	0x00, 0x04,
};

static uint8_t resp_truncated_response_ipv4_6[] = {
	/* DNS msg header (12 bytes) */
	/* Id (0) */
	0x00, 0x00,
	/* Flags (response, rcode = 1) */
	0x80, 0x01,
	/* Number of questions */
	0x00, 0x01,
	/* Number of answers */
	0x00, 0x00,
	/* Number of authority RRs */
	0x00, 0x00,
	/* Number of additional RRs */
	0x00, 0x00,

	/* Rest of the data is missing */
};

static uint8_t resp_valid_response_ipv4_6[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Query type */
	0x00, 0x01,

	/* Query class */
	0x00, 0x01,

	/* Answer name */
	0xc0, 0x1c,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,

	/* Resource data length */
	0x00, 0x04,

	/* Resource data (IP address) */
	0x8c, 0xd3, 0xa9, 0x08
};

static uint8_t resp_valid_response_ipv4_7[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Query type */
	0x00, 0x01,

	/* Query class */
	0x00, 0x01,

	/* Answer name (do not use pointer here) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,

	/* Resource data length */
	0x00, 0x04,

	/* Resource data (IP address) */
	0x8c, 0xd3, 0xa9, 0x08
};

static uint8_t resp_valid_response_ipv4_8[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x02,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Query type */
	0x00, 0x01,

	/* Query class */
	0x00, 0x01,

	/* 1st answer name (do not use pointer here) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,

	/* Resource data length */
	0x00, 0x04,

	/* Resource data (IP address) */
	0x8c, 0xd3, 0xa9, 0x08,

	/* 2nd answer name (do not use pointer here) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,

	/* Resource data length */
	0x00, 0x04,

	/* Resource data (IP address) */
	0x8c, 0xd3, 0xa9, 0x09
};

static uint8_t resp_valid_response_ipv4_9[] = {
	/* DNS msg header (12 bytes) */
	0xb0, 0x41, 0x81, 0x80, 0x00, 0x01, 0x00, 0x02,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (www.zephyrproject.org) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Query type */
	0x00, 0x01,

	/* Query class */
	0x00, 0x01,

	/* 1st answer name (use pointer for 1st answer) */
	0xc0, 0x1c,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,

	/* Resource data length */
	0x00, 0x04,

	/* Resource data (IP address) */
	0x8c, 0xd3, 0xa9, 0x08,

	/* 2nd answer name (do not use pointer here) */
	0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
	0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
	0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,

	/* Answer type */
	0x00, 0x01,

	/* Answer class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x0b, 0xd4,

	/* Resource data length */
	0x00, 0x04,

	/* Resource data (IP address) */
	0x8c, 0xd3, 0xa9, 0x09
};

static uint8_t resp_valid_response_ipv4_10[] = {
	/* DNS msg header (12 bytes) */
	0x74, 0xe1, 0x81, 0x80, 0x00, 0x01, 0x00, 0x02,
	0x00, 0x00, 0x00, 0x00,

	/* Query string */
	0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
	0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
	0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
	0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
	0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
	0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
	0x6d, 0x00,

	/* Type */
	0x00, 0x01,

	/* Class */
	0x00, 0x01,

	/* Answer 1 */
	0xc0, 0x0c,

	/* Answer type (cname) */
	0x00, 0x05,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x26,

	/* Data */
	0x11, 0x77, 0x65, 0x73, 0x74, 0x75, 0x73, 0x32,
	0x63, 0x6e, 0x73, 0x2d, 0x70, 0x72, 0x6f, 0x64,
	0x2d, 0x32, 0x0e, 0x74, 0x72, 0x61, 0x66, 0x66,
	0x69, 0x63, 0x6d, 0x61, 0x6e, 0x61, 0x67, 0x65,
	0x72, 0x03, 0x6e, 0x65, 0x74, 0x00,

	/* Answer 2 */
	0xc0, 0x4e,

	/* cname */
	0x00, 0x05,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x2e,

	/* Data */
	0x14, 0x77, 0x65, 0x73, 0x74, 0x75, 0x73, 0x32,
	0x63, 0x6e, 0x73, 0x2d, 0x70, 0x72, 0x6f, 0x64,
	0x2d, 0x32, 0x2d, 0x31, 0x36, 0x07, 0x77, 0x65,
	0x73, 0x74, 0x75, 0x73, 0x32, 0x08, 0x63, 0x6c,
	0x6f, 0x75, 0x64, 0x61, 0x70, 0x70, 0x05, 0x61,
	0x7a, 0x75, 0x72, 0x65, 0xc0, 0x39,
};

static uint8_t resp_valid_response_ipv4_11[] = {
	/* DNS msg header (12 bytes) */
	0x74, 0xe1, 0x81, 0x80, 0x00, 0x01, 0x00, 0x03,
	0x00, 0x00, 0x00, 0x00,

	/* Query string */
	0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
	0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
	0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
	0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
	0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
	0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
	0x6d, 0x00,

	/* Type */
	0x00, 0x01,

	/* Class */
	0x00, 0x01,

	/* Answer 1 */
	0xc0, 0x0c,

	/* Answer type (cname) */
	0x00, 0x05,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x26,

	/* Data */
	0x11, 0x77, 0x65, 0x73, 0x74, 0x75, 0x73, 0x32,
	0x63, 0x6e, 0x73, 0x2d, 0x70, 0x72, 0x6f, 0x64,
	0x2d, 0x32, 0x0e, 0x74, 0x72, 0x61, 0x66, 0x66,
	0x69, 0x63, 0x6d, 0x61, 0x6e, 0x61, 0x67, 0x65,
	0x72, 0x03, 0x6e, 0x65, 0x74, 0x00,

	/* Answer 2 */
	0xc0, 0x4e,

	/* cname */
	0x00, 0x05,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x2e,

	/* Data */
	0x14, 0x77, 0x65, 0x73, 0x74, 0x75, 0x73, 0x32,
	0x63, 0x6e, 0x73, 0x2d, 0x70, 0x72, 0x6f, 0x64,
	0x2d, 0x32, 0x2d, 0x31, 0x36, 0x07, 0x77, 0x65,
	0x73, 0x74, 0x75, 0x73, 0x32, 0x08, 0x63, 0x6c,
	0x6f, 0x75, 0x64, 0x61, 0x70, 0x70, 0x05, 0x61,
	0x7a, 0x75, 0x72, 0x65, 0xc0, 0x39,

	/* Answer 3 */
	0xc0, 0x80,

	/* A record */
	0x00, 0x01,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR length */
	0x00, 0x04,

	/* IP address */
	0x34, 0x72, 0x94, 0x90
};

static void resolve_cb(enum dns_resolve_status status,
		       struct dns_addrinfo *info,
		       void *user_data)
{
	ARG_UNUSED(status);
	ARG_UNUSED(info);
	ARG_UNUSED(user_data);
}

static void setup_dns_context(struct dns_resolve_context *ctx,
			      int idx,
			      uint16_t dns_id,
			      const uint8_t *query,
			      size_t query_len,
			      enum dns_query_type query_type)
{
	ctx->queries[idx].cb = resolve_cb;
	ctx->queries[idx].id = dns_id;
	ctx->queries[idx].query = query;
	ctx->queries[idx].query_type = query_type;
	ctx->queries[idx].query_hash = crc16_ansi(query, query_len);
	ctx->state = DNS_RESOLVE_CONTEXT_ACTIVE;

}

static void run_dns_malformed_response(const char *test_case,
				       uint8_t *buf, size_t len)
{
	/* Query is used to calculate the hash, it contains the
	 * labels + query type
	 */
	static const uint8_t query[] = {
		/* Labels */
		0x03, 0x77, 0x77, 0x77, 0x0d, 0x7a, 0x65, 0x70,
		0x68, 0x79, 0x72, 0x70, 0x72, 0x6f, 0x6a, 0x65,
		0x63, 0x74, 0x03, 0x6f, 0x72, 0x67, 0x00,
		/* Query type */
		0x00, 0x01
	};
	struct dns_msg_t dns_msg = { 0 };
	uint16_t dns_id = 0;
	int query_idx = -1;
	uint16_t query_hash = 0;
	int ret;

	dns_msg.msg = buf;
	dns_msg.msg_size = len;

	dns_id = dns_unpack_header_id(dns_msg.msg);

	/* If the message is longer than 12 bytes, it could be a valid DNS message
	 * in which case setup the context for the reply.
	 */
	if (len > 12) {
		setup_dns_context(&dns_ctx, 0, dns_id, query, sizeof(query),
				  DNS_QUERY_TYPE_A);
	}

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       NULL, &query_hash, -1);
	zassert_not_equal(ret, DNS_EAI_ALLDONE,
			  "[%s] DNS message was valid (%d)",
			  test_case, ret);
}

static void run_dns_valid_response(const char *test_case,
				   uint8_t *buf, size_t len)
{
	struct dns_msg_t dns_msg = { 0 };
	uint16_t dns_id = 0;
	int query_idx = -1;
	uint16_t query_hash = 0;
	int ret;

	dns_msg.msg = buf;
	dns_msg.msg_size = len;

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       NULL, &query_hash, -1);
	zassert_equal(ret, DNS_EAI_ALLDONE, "[%s] DNS message failed (%d)",
		      test_case, ret);
}

#define DNS_RESOLVER_MIN_BUF	1
#define DNS_RESOLVER_BUF_CTR	(DNS_RESOLVER_MIN_BUF + 1)
#define DNS_MAX_NAME_LEN	255

NET_BUF_POOL_DEFINE(dns_qname_pool, DNS_RESOLVER_BUF_CTR, DNS_MAX_NAME_LEN,
		    0, NULL);

static void run_dns_valid_cname_response(const char *test_case,
					 uint8_t *buf, size_t len,
					 int expected_ret)
{
	static const uint8_t query[] = {
		/* Query string */
		0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
		0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
		0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
		0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
		0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
		0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
		0x6d, 0x00,

		/* Type */
		0x00, 0x01,
	};
	struct dns_msg_t dns_msg = { 0 };
	struct net_buf *dns_cname;
	uint16_t dns_id = 0;
	int query_idx = -1;
	uint16_t query_hash = 0;
	int ret;

	dns_msg.msg = buf;
	dns_msg.msg_size = len;

	dns_cname = net_buf_alloc(&dns_qname_pool, K_MSEC(100));
	zassert_not_null(dns_cname, "Out of mem");

	dns_id = dns_unpack_header_id(dns_msg.msg);

	setup_dns_context(&dns_ctx, 0, dns_id, query, sizeof(query),
			  DNS_QUERY_TYPE_A);

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       dns_cname, &query_hash, -1);
	zassert_equal(ret, expected_ret, "[%s] DNS message failed (%d)",
		      test_case, ret);
}

#define RUN_VALID_TEST(test_name)					\
	run_dns_valid_response(#test_name, test_name, sizeof(test_name))

#define RUN_VALID_CNAME_TEST(test_name, expected_ret)			\
	run_dns_valid_cname_response(#test_name, test_name,		\
				     sizeof(test_name), expected_ret)

static void test_dns_valid_responses(void)
{
	RUN_VALID_TEST(resp_valid_response_ipv4_6);
	RUN_VALID_TEST(resp_valid_response_ipv4_7);
	RUN_VALID_TEST(resp_valid_response_ipv4_8);
	RUN_VALID_TEST(resp_valid_response_ipv4_9);

	RUN_VALID_CNAME_TEST(resp_valid_response_ipv4_10, DNS_EAI_AGAIN);
	RUN_VALID_CNAME_TEST(resp_valid_response_ipv4_11, DNS_EAI_ALLDONE);
}

#define RUN_MALFORMED_TEST(test_name) \
	run_dns_malformed_response(#test_name, test_name, sizeof(test_name))

static void test_dns_malformed_responses(void)
{
	RUN_MALFORMED_TEST(resp_truncated_response_ipv4_1);
	RUN_MALFORMED_TEST(resp_truncated_response_ipv4_2);
	RUN_MALFORMED_TEST(resp_truncated_response_ipv4_3);
	RUN_MALFORMED_TEST(resp_truncated_response_ipv4_4);
	RUN_MALFORMED_TEST(resp_truncated_response_ipv4_5);
	RUN_MALFORMED_TEST(resp_truncated_response_ipv4_6);
}

ZTEST(dns_packet, test_dns_malformed_and_valid_responses)
{
	test_dns_malformed_responses();
	test_dns_valid_responses();
}

ZTEST(dns_packet, test_dns_id_len)
{
	struct dns_msg_t dns_msg = { 0 };
	uint8_t buf[1];
	uint16_t dns_id = 0;
	int query_idx = -1;
	uint16_t query_hash = 0;
	int ret;

	dns_msg.msg = buf;
	dns_msg.msg_size = sizeof(buf);

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       NULL, &query_hash, -1);
	zassert_equal(ret, DNS_EAI_FAIL,
		      "DNS message length check failed (%d)", ret);
}

ZTEST(dns_packet, test_dns_flags_len)
{
	struct dns_msg_t dns_msg = { 0 };
	uint8_t buf[3];
	uint16_t dns_id = 0;
	int query_idx = -1;
	uint16_t query_hash = 0;
	int ret;

	dns_msg.msg = buf;
	dns_msg.msg_size = sizeof(buf);

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       NULL, &query_hash, -1);
	zassert_equal(ret, DNS_EAI_FAIL,
		      "DNS message length check failed (%d)", ret);
}

static uint8_t invalid_answer_resp_ipv4[18] = {
	/* DNS msg header (12 bytes) */
	0x01, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x01, 0x00, 0x01,
};

ZTEST(dns_packet, test_dns_invalid_answer)
{
	struct dns_msg_t dns_msg = { 0 };
	enum dns_rr_type type;
	uint32_t ttl;
	int ret;

	dns_msg.msg = invalid_answer_resp_ipv4;
	dns_msg.msg_size = sizeof(invalid_answer_resp_ipv4);
	dns_msg.answer_offset = 12;

	ret = dns_unpack_answer(&dns_msg, 0, &ttl, &type);
	zassert_equal(ret, -EINVAL, "DNS message answer check succeed (%d)", ret);
}

static void expect_invalid_truncated_rdata(uint8_t *buf, size_t len)
{
	struct dns_msg_t dns_msg = {
		.msg = buf,
		.msg_size = len,
		.answer_offset = DNS_HEADER_SIZE,
	};
	enum dns_rr_type type = DNS_RR_TYPE_INVALID;
	uint32_t ttl = 0U;
	int ret;

	ret = dns_unpack_answer(&dns_msg, 0, &ttl, &type);
	zassert_equal(ret, -EINVAL, "DNS message answer check succeed (%d)", ret);
}

static uint8_t invalid_answer_resp_txt_truncated_rdata[] = {
	/* DNS msg header (12 bytes) */
	0x01, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,

	/* Answer name */
	0x00,

	/* Answer type (TXT) */
	0x00, 0x10,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x05,

	/* Only part of the TXT rdata is present */
	0x02, 0x6f, 0x6b,
};

ZTEST(dns_packet, test_dns_invalid_answer_txt_rdlength)
{
	expect_invalid_truncated_rdata(invalid_answer_resp_txt_truncated_rdata,
				       sizeof(invalid_answer_resp_txt_truncated_rdata));
}

static uint8_t invalid_answer_resp_srv_truncated_rdata[] = {
	/* DNS msg header (12 bytes) */
	0x01, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,

	/* Answer name */
	0x00,

	/* Answer type (SRV) */
	0x00, 0x21,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x08,

	/* Priority, weight, port, and only part of target name */
	0x00, 0x01, 0x00, 0x02, 0x01, 0xbb, 0x00,
};

ZTEST(dns_packet, test_dns_invalid_answer_srv_rdlength)
{
	expect_invalid_truncated_rdata(invalid_answer_resp_srv_truncated_rdata,
				       sizeof(invalid_answer_resp_srv_truncated_rdata));
}

static uint8_t recursive_query_resp_ipv4[] = {
	/* DNS msg header (12 bytes) */
	0x74, 0xe1, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string (westus2-prod-2.notifications.teams.microsoft.com)
	 * (length 50)
	 */
	0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
	0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
	0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
	0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
	0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
	0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
	0x6d, 0x00,

	/* Type (2 bytes) */
	0x00, 0x01,

	/* Class (2 bytes) */
	0x00, 0x01,

	/* Answer 1 */
	0xc0, 0x0c,

	/* Answer type (cname) */
	0x00, 0x05,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x02,

	/* Data */
	0xc0, 0x4e, /* <--- recursive pointer */
};

NET_BUF_POOL_DEFINE(dns_qname_pool_for_test, 2, 128, 0, NULL);

ZTEST(dns_packet, test_dns_recursive_query)
{
	static const uint8_t query[] = {
		/* Query string */
		0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
		0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
		0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
		0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
		0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
		0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
		0x6d, 0x00,

		/* Type */
		0x00, 0x01,
	};
	struct dns_msg_t dns_msg = { 0 };
	uint16_t dns_id = 0;
	int query_idx = -1;
	uint16_t query_hash = 0;
	struct net_buf *dns_cname;
	int ret;

	dns_cname = net_buf_alloc(&dns_qname_pool_for_test, dns_ctx.buf_timeout);
	zassert_not_null(dns_cname, "Out of mem");

	dns_msg.msg = recursive_query_resp_ipv4;
	dns_msg.msg_size = sizeof(recursive_query_resp_ipv4);

	dns_id = dns_unpack_header_id(dns_msg.msg);

	setup_dns_context(&dns_ctx, 0, dns_id, query, sizeof(query),
			  DNS_QUERY_TYPE_A);

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       dns_cname, &query_hash, -1);
	zassert_true(ret == DNS_EAI_SYSTEM && errno == ELOOP,
		     "[%s] DNS message was valid (%d / %d)",
		     "recursive rsp", ret, errno);

	net_buf_unref(dns_cname);
}

static uint8_t invalid_compression_response_ipv4[] = {
	/* DNS msg header (12 bytes) */
	0x74, 0xe1, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string */
	0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
	0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
	0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
	0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
	0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
	0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
	0x6d, 0x00,

	/* Type */
	0x00, 0x01,

	/* Class */
	0x00, 0x01,

	/* Answer 1 */
	0xb0, 0x0c, /* <--- invalid compression pointer */

	/* Answer type (cname) */
	0x00, 0x05,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x02,

	/* Data */
	0xc0, 0x0c,
};

ZTEST(dns_packet, test_dns_invalid_compress_bits)
{
	static const uint8_t query[] = {
		/* Query string */
		0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
		0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
		0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
		0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
		0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
		0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
		0x6d, 0x00,

		/* Type */
		0x00, 0x01,
	};
	struct dns_msg_t dns_msg = { 0 };
	uint16_t dns_id = 0;
	int query_idx = -1;
	uint16_t query_hash = 0;
	struct net_buf *dns_cname;
	int ret;

	dns_cname = net_buf_alloc(&dns_qname_pool_for_test, dns_ctx.buf_timeout);
	zassert_not_null(dns_cname, "Out of mem");

	dns_msg.msg = invalid_compression_response_ipv4;
	dns_msg.msg_size = sizeof(invalid_compression_response_ipv4);

	dns_id = dns_unpack_header_id(dns_msg.msg);

	setup_dns_context(&dns_ctx, 0, dns_id, query, sizeof(query),
			  DNS_QUERY_TYPE_A);

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       dns_cname, &query_hash, -1);
	zassert_true(ret == DNS_EAI_SYSTEM && errno == EINVAL,
		     "[%s] DNS message was valid (%d / %d)",
		     "invalid compression rsp", ret, errno);

	net_buf_unref(dns_cname);
}

static uint8_t invalid_compression_response_cname_ipv4[] = {
	/* DNS msg header (12 bytes) */
	0x74, 0xe1, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00,

	/* Query string */
	0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
	0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
	0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
	0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
	0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
	0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
	0x6d, 0x00,

	/* Type */
	0x00, 0x01,

	/* Class */
	0x00, 0x01,

	/* Answer 1 */
	0xc0, 0x0c,

	/* Answer type (cname) */
	0x00, 0x05,

	/* Class */
	0x00, 0x01,

	/* TTL */
	0x00, 0x00, 0x00, 0x04,

	/* RR data length */
	0x00, 0x02,

	/* Data */
	0xb0, 0x0c, /* <--- invalid compression pointer */
};

ZTEST(dns_packet, test_dns_invalid_compress_bits_cname)
{
	static const uint8_t query[] = {
		/* Query string */
		0x0e, 0x77, 0x65, 0x73,	0x74, 0x75, 0x73, 0x32,
		0x2d, 0x70, 0x72, 0x6f, 0x64, 0x2d, 0x32, 0x0d,
		0x6e, 0x6f, 0x74, 0x69, 0x66, 0x69, 0x63, 0x61,
		0x74, 0x69, 0x6f, 0x6e, 0x73, 0x05, 0x74, 0x65,
		0x61, 0x6d, 0x73, 0x09, 0x6d, 0x69, 0x63, 0x72,
		0x6f, 0x73, 0x6f, 0x66, 0x74, 0x03, 0x63, 0x6f,
		0x6d, 0x00,

		/* Type */
		0x00, 0x01,
	};
	struct dns_msg_t dns_msg = { 0 };
	uint16_t dns_id = 0;
	int query_idx = -1;
	uint16_t query_hash = 0;
	struct net_buf *dns_cname;
	int ret;

	dns_cname = net_buf_alloc(&dns_qname_pool_for_test, dns_ctx.buf_timeout);
	zassert_not_null(dns_cname, "Out of mem");

	dns_msg.msg = invalid_compression_response_cname_ipv4;
	dns_msg.msg_size = sizeof(invalid_compression_response_cname_ipv4);

	dns_id = dns_unpack_header_id(dns_msg.msg);

	setup_dns_context(&dns_ctx, 0, dns_id, query, sizeof(query),
			  DNS_QUERY_TYPE_A);

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       dns_cname, &query_hash, -1);
	zassert_true(ret == DNS_EAI_SYSTEM && errno == EINVAL,
		     "[%s] DNS message was valid (%d / %d)",
		     "invalid compression rsp", ret, errno);

	net_buf_unref(dns_cname);
}

/* Fill name with labels of the given lengths, separated by dots */
static void make_name(char *name, size_t size, const uint8_t *labels, size_t count)
{
	size_t pos = 0U;

	for (size_t i = 0U; i < count; i++) {
		zassert_true(pos + labels[i] + 1U < size, "Name buffer too small");

		if (i > 0U) {
			name[pos++] = '.';
		}

		memset(&name[pos], 'a', labels[i]);
		pos += labels[i];
	}

	name[pos] = '\0';
}

ZTEST(dns_packet, test_dns_qname_limits)
{
	/* RFC 1035 ch. 3.1: labels of 63 octets or less, names of 255 octets
	 * or less including the length octets and the terminating zero.
	 */
	static const uint8_t label_63[] = {63};
	static const uint8_t label_64[] = {64};
	static const uint8_t name_255[] = {63, 63, 63, 61};
	static const uint8_t name_256[] = {63, 63, 63, 62};
	static char name[300];
	uint16_t len;

	make_name(name, sizeof(name), label_63, ARRAY_SIZE(label_63));
	zexpect_ok(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, name), "63 octet label");
	zexpect_equal(len, 65U, "63 octet label packed to %u", len);

	make_name(name, sizeof(name), label_64, ARRAY_SIZE(label_64));
	zexpect_equal(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, name), -EINVAL,
		      "64 octet label accepted");

	make_name(name, sizeof(name), name_255, ARRAY_SIZE(name_255));
	zexpect_ok(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, name), "255 octet name");
	zexpect_equal(len, 255U, "255 octet name packed to %u", len);
	strcat(name, ".");
	zexpect_ok(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, name), "255 octet absolute name");
	zexpect_equal(len, 255U, "255 octet absolute name packed to %u", len);

	make_name(name, sizeof(name), name_256, ARRAY_SIZE(name_256));
	zexpect_equal(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, name), -EINVAL,
		      "256 octet name accepted");

	zexpect_ok(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, "."), "Root name");
	zexpect_equal(len, 1U, "Root name packed to %u", len);
	zexpect_equal(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, "a..b"), -EINVAL,
		      "Empty interior label accepted");
	zexpect_equal(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, ".a"), -EINVAL,
		      "Empty first label accepted");
	zexpect_equal(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, "a.."), -EINVAL,
		      "Empty label before the root accepted");
}

#if defined(CONFIG_ARCH_POSIX)
/* The name needs more than 64 KiB, so this is not for boards. The length of
 * the first name is 2 and that of the second one 63 in 16 bits.
 */
ZTEST(dns_packet, test_dns_qname_longer_than_16_bits)
{
	static const size_t lengths[] = {UINT16_MAX + 3U, UINT16_MAX + 64U};
	static char name[UINT16_MAX + 65U];
	uint16_t len;

	ARRAY_FOR_EACH(lengths, i) {
		for (size_t pos = 0; pos < lengths[i]; pos++) {
			name[pos] = (pos % 64U) == 63U ? '.' : 'a';
		}

		name[lengths[i]] = '\0';

		zexpect_equal(dns_msg_pack_qname(&len, qname, MAX_BUF_SIZE, name), -EINVAL,
			      "%zu octet name accepted", lengths[i]);
	}
}
#endif /* CONFIG_ARCH_POSIX */

/* Build a response with one A record whose owner name is a single,
 * uncompressed label of label_len octets.
 */
static size_t make_answer_with_label(uint8_t *buf, size_t size, uint8_t label_len)
{
	static const uint8_t header[DNS_HEADER_SIZE] = {
		0x01, 0x00, 0x81, 0x80, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
	};
	static const uint8_t rr[] = {
		0x00, 0x01,             /* Type A */
		0x00, 0x01,             /* Class IN */
		0x00, 0x00, 0x00, 0x3c, /* TTL */
		0x00, 0x04,             /* RR data length */
		0xc0, 0x00, 0x02, 0x01, /* Address */
	};
	size_t pos = 0;

	zassert_true(sizeof(header) + 1 + label_len + 1 + sizeof(rr) <= size);

	memcpy(&buf[pos], header, sizeof(header));
	pos += sizeof(header);
	buf[pos++] = label_len;
	memset(&buf[pos], 'a', label_len);
	pos += label_len;
	buf[pos++] = 0x00;
	memcpy(&buf[pos], rr, sizeof(rr));
	pos += sizeof(rr);

	return pos;
}

ZTEST(dns_packet, test_dns_answer_label_limits)
{
	/* RFC 1035 ch. 3.1: a label is at most 63 octets */
	static uint8_t buf[128];
	struct dns_msg_t dns_msg = {
		.msg = buf,
		.answer_offset = DNS_HEADER_SIZE,
	};
	enum dns_rr_type type = DNS_RR_TYPE_INVALID;
	uint32_t ttl = 0U;
	int ret;

	dns_msg.msg_size = make_answer_with_label(buf, sizeof(buf), 63);
	ret = dns_unpack_answer(&dns_msg, 0, &ttl, &type);
	zexpect_ok(ret, "63 octet owner label rejected (%d)", ret);
	zexpect_equal(type, DNS_RR_TYPE_A, "Wrong answer type %d", type);
	zexpect_equal(ttl, 60U, "Wrong TTL %u", ttl);

	dns_msg.msg_size = make_answer_with_label(buf, sizeof(buf), 64);
	ret = dns_unpack_answer(&dns_msg, 0, &ttl, &type);
	zexpect_equal(ret, -EINVAL, "64 octet owner label accepted (%d)", ret);
}

/* Response header + question "threadv4.home.arpa", no answer record.
 * QTYPE and QCLASS are patched by the test below.
 */
static uint8_t resp_question_only[] = {
	/* DNS msg header (12 bytes): QR RD RA NXDOMAIN, QDCOUNT 1 */
	0x12, 0x34, 0x81, 0x83, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	/* QNAME */
	0x08, 't', 'h', 'r', 'e', 'a', 'd', 'v', '4',
	0x04, 'h', 'o', 'm', 'e',
	0x04, 'a', 'r', 'p', 'a', 0x00,
	/* QTYPE */
	0x00, 0x01,
	/* QCLASS */
	0x00, 0x01,
};

#define RESP_QTYPE_OFFSET (sizeof(resp_question_only) - 4)

static int unpack_response_query_with(uint16_t qtype, uint16_t qclass, size_t len,
				      struct dns_msg_t *dns_msg)
{
	sys_put_be16(qtype, &resp_question_only[RESP_QTYPE_OFFSET]);
	sys_put_be16(qclass, &resp_question_only[RESP_QTYPE_OFFSET + 2]);

	memset(dns_msg, 0, sizeof(*dns_msg));
	dns_msg->msg = resp_question_only;
	dns_msg->msg_size = len;

	return dns_unpack_response_query(dns_msg);
}

ZTEST(dns_packet, test_dns_unpack_response_query_any_type)
{
	static const uint16_t qtypes[] = {
		DNS_RR_TYPE_A, DNS_RR_TYPE_AAAA, DNS_RR_TYPE_PTR, DNS_RR_TYPE_SRV,
		DNS_RR_TYPE_TXT, DNS_RR_TYPE_ANY, DNS_RR_TYPE_CNAME, DNS_RR_TYPE_HTTPS,
		15 /* MX */,
	};
	struct dns_msg_t dns_msg;
	int ret;

	/* The question of a response is accepted whatever its record type, so
	 * that the answer to any query can be relayed (e.g. by a DNS forwarder).
	 * A response without any answer record (here NXDOMAIN) is accepted too.
	 */
	ARRAY_FOR_EACH(qtypes, i) {
		ret = unpack_response_query_with(qtypes[i], DNS_CLASS_IN,
						 sizeof(resp_question_only), &dns_msg);
		zassert_equal(ret, 0, "QTYPE %u rejected (%d)", qtypes[i], ret);
		zassert_equal(dns_msg.answer_offset, sizeof(resp_question_only),
			      "Wrong answer offset %u for QTYPE %u",
			      dns_msg.answer_offset, qtypes[i]);
	}

	/* Only the Internet class is supported */
	ret = unpack_response_query_with(DNS_RR_TYPE_ANY, 3 /* CHAOS */,
					 sizeof(resp_question_only), &dns_msg);
	zassert_equal(ret, -EINVAL, "Non IN class accepted (%d)", ret);

	/* Truncated QTYPE / QCLASS */
	ret = unpack_response_query_with(DNS_RR_TYPE_ANY, DNS_CLASS_IN,
					 sizeof(resp_question_only) - 1, &dns_msg);
	zassert_equal(ret, -ENOMEM, "Truncated question accepted (%d)", ret);
}

/* Header, question and answer of a response to a _http._tcp.local PTR query,
 * followed by the additional records. NSCOUNT and ARCOUNT are left to the user.
 */
#define PTR_RESP_PREFIX(nscount_hi, nscount_lo, arcount_hi, arcount_lo)	\
	/* Transaction ID, flags, QDCOUNT, ANCOUNT */				\
	0x4a, 0x5b, 0x84, 0x00, 0x00, 0x01, 0x00, 0x01,			\
	nscount_hi, nscount_lo, arcount_hi, arcount_lo,				\
	/* Question (offset 12): _http._tcp.local PTR IN */			\
	0x05, '_', 'h', 't', 't', 'p', 0x04, '_', 't', 'c', 'p',		\
	0x05, 'l', 'o', 'c', 'a', 'l', 0x00, 0x00, 0x0c, 0x00, 0x01,		\
	/* Answer (offset 34): PTR web._http._tcp.local, rdata at 46 */	\
	0xc0, 0x0c, 0x00, 0x0c, 0x00, 0x01, 0x00, 0x00, 0x11, 0x94,		\
	0x00, 0x06, 0x03, 'w', 'e', 'b', 0xc0, 0x0c

/* NSEC, a type the resolver does not handle */
#define PTR_RESP_ADDITIONAL_NSEC						\
	0xc0, 0x2e, 0x00, 0x2f, 0x00, 0x01, 0x00, 0x00, 0x11, 0x94,		\
	0x00, 0x09, 0xc0, 0x2e, 0x00, 0x05, 0x00, 0x00, 0x80, 0x00, 0x40

/* A record for web.local */
#define PTR_RESP_ADDITIONAL_A							\
	0x03, 'w', 'e', 'b', 0xc0, 0x17, 0x00, 0x01, 0x00, 0x01,		\
	0x00, 0x00, 0x00, 0x78, 0x00, 0x04, 192, 0, 2, 1

static uint8_t ptr_resp_unusable_additional[] = {
	PTR_RESP_PREFIX(0x00, 0x00, 0x00, 0x04),

	PTR_RESP_ADDITIONAL_NSEC,

	/* PTR whose rdata points outside the message */
	0xc0, 0x2e, 0x00, 0x0c, 0x00, 0x01, 0x00, 0x00, 0x11, 0x94,
	0x00, 0x02, 0xc0, 0xff,

	/* SRV 0 0 80 web.local */
	0xc0, 0x2e, 0x00, 0x21, 0x00, 0x01, 0x00, 0x00, 0x00, 0x78,
	0x00, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x50,
	0x03, 'w', 'e', 'b', 0xc0, 0x17,

	PTR_RESP_ADDITIONAL_A,
};

/* NSCOUNT and ARCOUNT claim far more records than the message holds */
static uint8_t ptr_resp_inflated_additional_count[] = {
	PTR_RESP_PREFIX(0xff, 0xff, 0xff, 0xff),
	PTR_RESP_ADDITIONAL_NSEC,
	PTR_RESP_ADDITIONAL_A,
};

/* Inflated counts and a last record cut off in its rdata */
static uint8_t ptr_resp_truncated_additional[] = {
	PTR_RESP_PREFIX(0xff, 0xff, 0xff, 0xff),
	PTR_RESP_ADDITIONAL_A,

	/* SRV with 12 bytes of rdata, of which 2 are in the message */
	0xc0, 0x2e, 0x00, 0x21, 0x00, 0x01, 0x00, 0x00, 0x00, 0x78,
	0x00, 0x0c, 0x00, 0x00,
};

static const uint8_t ptr_query[] = {
	0x05, '_', 'h', 't', 't', 'p', 0x04, '_', 't', 'c', 'p',
	0x05, 'l', 'o', 'c', 'a', 'l', 0x00,
	/* Query type */
	0x00, 0x0c,
};

#define PTR_RESP_MAX_RESULTS 8

static struct ptr_resp_results {
	int count;
	struct dns_addrinfo info[PTR_RESP_MAX_RESULTS];
} ptr_results;

static void ptr_resp_cb(enum dns_resolve_status status,
			struct dns_addrinfo *info,
			void *user_data)
{
	struct ptr_resp_results *results = user_data;

	zassert_equal(status, DNS_EAI_INPROGRESS, "Unexpected status %d", status);
	zassert_true(results->count < PTR_RESP_MAX_RESULTS, "Too many results");

	results->info[results->count] = *info;
	results->count++;
}

static void run_ptr_response(uint8_t *buf, size_t len)
{
	struct dns_msg_t dns_msg = {
		.msg = buf,
		.msg_size = len,
	};
	uint16_t dns_id = dns_unpack_header_id(buf);
	int query_idx = -1;
	uint16_t query_hash = 0;
	int ret;

	memset(&ptr_results, 0, sizeof(ptr_results));

	setup_dns_context(&dns_ctx, 0, dns_id, ptr_query, sizeof(ptr_query),
			  DNS_QUERY_TYPE_PTR);
	dns_ctx.queries[0].cb = ptr_resp_cb;
	dns_ctx.queries[0].user_data = &ptr_results;

	ret = dns_validate_msg(&dns_ctx, &dns_msg, &dns_id, &query_idx,
			       NULL, &query_hash, -1);

	dns_ctx.queries[0].cb = resolve_cb;
	dns_ctx.queries[0].user_data = NULL;

	zassert_equal(ret, DNS_EAI_ALLDONE, "DNS message failed (%d)", ret);
	zassert_equal(query_idx, 0, "Wrong query index %d", query_idx);
}

static void check_ptr_answer(const struct dns_addrinfo *info)
{
	zassert_equal(info->ai_family, NET_AF_LOCAL, "Wrong family %d", info->ai_family);
	zassert_str_equal(info->ai_canonname, "web._http._tcp.local");
}

static void check_additional_a(const struct dns_addrinfo *info)
{
	const struct net_sockaddr_in *addr4 =
		(const struct net_sockaddr_in *)&info->ai_addr_storage;
	const uint8_t expected[] = { 192, 0, 2, 1 };

	zassert_equal(info->ai_family, NET_AF_INET, "Wrong family %d", info->ai_family);
	zassert_mem_equal(&addr4->sin_addr, expected, sizeof(expected));
}

ZTEST(dns_packet, test_dns_ptr_unusable_additional_records)
{
	run_ptr_response(ptr_resp_unusable_additional,
			 sizeof(ptr_resp_unusable_additional));

	/* NSEC and the broken PTR are skipped, the SRV and A records after
	 * them are still reported.
	 */
	zassert_equal(ptr_results.count, 3, "Wrong number of results %d",
		      ptr_results.count);

	check_ptr_answer(&ptr_results.info[0]);

	zassert_equal(ptr_results.info[1].ai_family, NET_AF_UNSPEC);
	zassert_equal(ptr_results.info[1].ai_extension, DNS_RESOLVE_SRV);
	zassert_equal(ptr_results.info[1].ai_srv.port, 80);
	zassert_str_equal(ptr_results.info[1].ai_srv.target, "web.local");

	check_additional_a(&ptr_results.info[2]);
}

ZTEST(dns_packet, test_dns_ptr_inflated_additional_count)
{
	run_ptr_response(ptr_resp_inflated_additional_count,
			 sizeof(ptr_resp_inflated_additional_count));

	/* The NSEC is skipped, the A record after it is still reported */
	zassert_equal(ptr_results.count, 2, "Wrong number of results %d",
		      ptr_results.count);

	check_ptr_answer(&ptr_results.info[0]);
	check_additional_a(&ptr_results.info[1]);
}

ZTEST(dns_packet, test_dns_ptr_truncated_additional_record)
{
	run_ptr_response(ptr_resp_truncated_additional,
			 sizeof(ptr_resp_truncated_additional));

	zassert_equal(ptr_results.count, 2, "Wrong number of results %d",
		      ptr_results.count);

	check_ptr_answer(&ptr_results.info[0]);
	check_additional_a(&ptr_results.info[1]);
}

ZTEST_SUITE(dns_packet, NULL, NULL, NULL, NULL, NULL);
/* TODO:
 *	1) add malformed DNS data (mostly done)
 *	2) add validations against buffer overflows
 *	3) add debug info to detect the exit point (or split the tests)
 *	4) add test data with CNAME and more RR
 */
