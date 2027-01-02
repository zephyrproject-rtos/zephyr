/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Building requests for and decoding responses from snmp_process_message(). */

#ifndef TESTS_NET_LIB_SNMP_SRC_HELPERS_H_
#define TESTS_NET_LIB_SNMP_SRC_HELPERS_H_

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <zephyr/sys/util.h>

#include "snmp_agent.h"
#include "snmp_ber.h"

#define OID(...) ((const uint32_t[]){__VA_ARGS__})
#define OID_LEN(...) ARRAY_SIZE(OID(__VA_ARGS__))

#define V1  0
#define V2C 1

#define REQUEST_ID 0x12345

/* Value carried by a request binding. */
struct req_value {
	uint8_t tag; /* 0 encodes NULL */
	int32_t i32;
	const char *str;
};

struct req_vb {
	const uint32_t *oid;
	size_t oid_len;
	struct req_value value;
};

#define VB_NULL(...) {OID(__VA_ARGS__), OID_LEN(__VA_ARGS__), {0}}
#define VB_INT(_v, ...) {OID(__VA_ARGS__), OID_LEN(__VA_ARGS__), {SNMP_BER_TAG_INTEGER, _v, NULL}}
#define VB_STR(_s, ...)                                                                            \
	{OID(__VA_ARGS__), OID_LEN(__VA_ARGS__), {SNMP_BER_TAG_OCTET_STRING, 0, _s}}
#define VB_TAG(_t, ...) {OID(__VA_ARGS__), OID_LEN(__VA_ARGS__), {_t, 0, NULL}}

extern uint8_t req_buf[512];
extern uint8_t rsp_buf[512];

/* One decoded binding of a response. Its name, and the value of a string or
 * an OBJECT IDENTIFIER, are kept in the response.
 */
struct rsp_vb {
	const uint32_t *oid;
	size_t oid_len;
	uint8_t tag;
	int32_t i32;
	uint32_t u32;
	uint64_t u64;
	const uint8_t *str;
	size_t str_len;
	const uint32_t *val_oid;
	size_t val_oid_len;
};

struct response {
	int32_t version;
	uint8_t pdu_type;
	uint8_t community[32];
	size_t community_len;
	int32_t request_id;
	int32_t error_status;
	int32_t error_index;
	struct rsp_vb vb[20];
	size_t vb_count;
	/* Raw variable binding list content for echo comparisons */
	const uint8_t *raw_vbs;
	size_t raw_vbs_len;
	/* The message, and the sub-identifiers decoded from it: it has fewer
	 * of them than bytes.
	 */
	uint8_t msg[sizeof(rsp_buf)];
	uint32_t arcs[sizeof(rsp_buf)];
	size_t arc_count;
};

/* Build a PDU at the end of req_buf by prepending, so bindings are added
 * last to first.
 */
size_t build_pdu(uint8_t pdu_type, int32_t err_status, int32_t err_index, const struct req_vb *vbs,
		 size_t count, size_t *start);

/* Build a version 1 or 2c request around such a PDU. */
size_t build_request(int32_t version, const char *community, uint8_t pdu_type,
		     int32_t err_status, int32_t err_index, const struct req_vb *vbs, size_t count,
		     size_t *start);

/* Build a version 2c GetRequest of exactly len bytes in buf: community
 * "public", request-id 1 and as many bindings for test scalar a as it takes,
 * named with or without the instance to arrive at the length.
 */
void build_sized_get(uint8_t *buf, size_t len);

/* Decode a version 1 or 2c response message. The result is the object
 * exchange() returns as well, valid until either is called again.
 */
const struct response *parse_response(const uint8_t *data, size_t len);

/* Send a request through the engine and decode the reply. Returns the decoded
 * reply, valid until the next exchange() or parse_response(), or NULL when the
 * engine dropped the request.
 */
const struct response *exchange(int32_t version, const char *community, uint8_t pdu_type,
				int32_t err_status, int32_t err_index, const struct req_vb *vbs,
				size_t count);

struct net_sockaddr;

/* exchange() for a request that came from src. */
const struct response *exchange_from(const struct net_sockaddr *src, int32_t version,
				     const char *community, uint8_t pdu_type, int32_t err_status,
				     int32_t err_index, const struct req_vb *vbs, size_t count);

void expect_oid(const struct rsp_vb *vb, const uint32_t *oid, size_t len);
void expect_ok(const struct response *rsp, size_t count);
void expect_error(const struct response *rsp, int32_t status, int32_t index);
/* The bindings of an error response are those of the request, byte for byte. */
void expect_echo(const struct response *rsp, const struct req_vb *vbs, size_t count);

/* GET one OCTET STRING instance into a NUL terminated buffer. Like get_int32(),
 * it leaves the response of the last exchange() as it is.
 */
void get_display_string(const uint32_t *oid, size_t len, char *out, size_t size);
/* GET one INTEGER instance. */
int32_t get_int32(const uint32_t *oid, size_t len);

/* Walk the sysORID column of sysORTable with GETNEXT, check that the rows are
 * numbered from 1 without a gap, and return how many there are.
 */
size_t or_table_rows(void);

/* Check that exactly one row of sysORTable lists oid, with descr as its
 * sysORDescr. A MIB module's own tests call it for the module.
 */
void expect_capability_listed(const uint32_t *oid, size_t len, const char *descr);

#if defined(CONFIG_HWINFO)
/* The device ID the fake hwinfo driver reports. The tests start the agent
 * with this one unless they change it.
 */
extern const uint8_t test_default_device_id[8];

/* Make the fake hwinfo driver report the len bytes of id; a len of 0 reports
 * no bytes and a negative one is the error it returns.
 */
void test_set_device_id(const uint8_t *id, ssize_t len);
#endif

#endif /* TESTS_NET_LIB_SNMP_SRC_HELPERS_H_ */
