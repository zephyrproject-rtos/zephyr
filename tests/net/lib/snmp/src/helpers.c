/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/net/snmp.h>
#include <zephyr/ztest.h>

#include "helpers.h"

/* The suites that register a storage of their own unregister it again,
 * which leaves the agent with its storage in RAM.
 */
BUILD_ASSERT(IS_ENABLED(CONFIG_SNMP_STORAGE_RAM), "The tests need CONFIG_SNMP_STORAGE_RAM");

uint8_t req_buf[512];
uint8_t rsp_buf[512];

/* Build a PDU by prepending, so bindings are added last to first. */
size_t build_pdu(uint8_t pdu_type, int32_t err_status, int32_t err_index, const struct req_vb *vbs,
		 size_t count, size_t *start)
{
	size_t s = sizeof(req_buf);
	size_t end = s;

	for (size_t n = count; n > 0; n--) {
		const struct req_vb *vb = &vbs[n - 1];
		size_t vb_end = s;

		switch (vb->value.tag) {
		case 0:
			zassert_ok(
				snmp_ber_prepend_octets(req_buf, &s, SNMP_BER_TAG_NULL, NULL, 0));
			break;
		case SNMP_BER_TAG_INTEGER:
			zassert_ok(snmp_ber_prepend_int32(req_buf, &s, vb->value.i32));
			break;
		case SNMP_BER_TAG_OCTET_STRING:
			zassert_ok(snmp_ber_prepend_octets(req_buf, &s, SNMP_BER_TAG_OCTET_STRING,
							   (const uint8_t *)vb->value.str,
							   strlen(vb->value.str)));
			break;
		default:
			zassert_ok(snmp_ber_prepend_octets(req_buf, &s, vb->value.tag, NULL, 0));
			break;
		}

		{
			/* Encode the name forward into scratch, then prepend it.
			 * A test may name one sub-identifier more than SNMP
			 * allows; each takes up to five bytes, after a header of
			 * up to four.
			 */
			uint8_t scratch[4U + 5U * (SNMP_BER_OID_ARCS_MAX + 1U)];
			struct snmp_ber_writer w;

			snmp_ber_writer_init(&w, scratch, sizeof(scratch));
			zassert_ok(snmp_ber_write_oid(&w, vb->oid, vb->oid_len));
			zassert_true(s >= w.pos);
			s -= w.pos;
			memcpy(&req_buf[s], scratch, w.pos);
		}

		zassert_ok(snmp_ber_prepend_header(req_buf, &s, SNMP_BER_TAG_SEQUENCE, vb_end - s));
	}

	zassert_ok(snmp_ber_prepend_header(req_buf, &s, SNMP_BER_TAG_SEQUENCE, end - s));
	zassert_ok(snmp_ber_prepend_int32(req_buf, &s, err_index));
	zassert_ok(snmp_ber_prepend_int32(req_buf, &s, err_status));
	zassert_ok(snmp_ber_prepend_int32(req_buf, &s, REQUEST_ID));
	zassert_ok(snmp_ber_prepend_header(req_buf, &s, pdu_type, end - s));

	*start = s;

	return end - s;
}

size_t build_request(int32_t version, const char *community, uint8_t pdu_type, int32_t err_status,
		     int32_t err_index, const struct req_vb *vbs, size_t count, size_t *start)
{
	size_t end = sizeof(req_buf);
	size_t s;

	(void)build_pdu(pdu_type, err_status, err_index, vbs, count, &s);

	zassert_ok(snmp_ber_prepend_octets(req_buf, &s, SNMP_BER_TAG_OCTET_STRING,
					   (const uint8_t *)community, strlen(community)));
	zassert_ok(snmp_ber_prepend_int32(req_buf, &s, version));
	zassert_ok(snmp_ber_prepend_header(req_buf, &s, SNMP_BER_TAG_SEQUENCE, end - s));

	*start = s;

	return end - s;
}

static void put_header(uint8_t **p, uint8_t tag, size_t len)
{
	*(*p)++ = tag;
	*(*p)++ = 0x82;
	*(*p)++ = (uint8_t)(len >> 8);
	*(*p)++ = (uint8_t)len;
}

void build_sized_get(uint8_t *buf, size_t len)
{
	/* Version 2c and the community */
	static const uint8_t head[] = {0x02, 0x01, 0x01, 0x04, 0x06, 0x70,
				       0x75, 0x62, 0x6C, 0x69, 0x63};
	/* Request-id 1, error status and index 0 */
	static const uint8_t ids[] = {0x02, 0x01, 0x01, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00};
	/* 1.3.6.1.7.1.1.0 and 1.3.6.1.7.1.1, with a NULL value */
	static const uint8_t with_instance[] = {0x30, 0x0B, 0x06, 0x07, 0x2B, 0x06, 0x01,
						0x07, 0x01, 0x01, 0x00, 0x05, 0x00};
	static const uint8_t without[] = {0x30, 0x0A, 0x06, 0x06, 0x2B, 0x06,
					  0x01, 0x07, 0x01, 0x01, 0x05, 0x00};
	const size_t overhead = 3U * 4U + sizeof(head) + sizeof(ids);
	size_t list_len, longer;
	uint8_t *p = buf;

	/* Every header takes the two length bytes that put_header() writes */
	zassert_true(len >= overhead + 256U && len <= UINT16_MAX, "Unsupported length %zu", len);

	list_len = len - overhead;
	/* This many of the bindings take the name that is one byte longer */
	longer = list_len % sizeof(without);

	put_header(&p, SNMP_BER_TAG_SEQUENCE, len - 4U);
	memcpy(p, head, sizeof(head));
	p += sizeof(head);
	put_header(&p, SNMP_BER_TAG_GET_REQUEST, sizeof(ids) + 4U + list_len);
	memcpy(p, ids, sizeof(ids));
	p += sizeof(ids);
	put_header(&p, SNMP_BER_TAG_SEQUENCE, list_len);

	while (p < &buf[len]) {
		if (longer > 0U) {
			memcpy(p, with_instance, sizeof(with_instance));
			p += sizeof(with_instance);
			longer--;
		} else {
			memcpy(p, without, sizeof(without));
			p += sizeof(without);
		}
	}

	zassert_equal_ptr(p, &buf[len]);
}

/* Decode an OBJECT IDENTIFIER into what is left of the response's arcs */
static void read_oid(struct snmp_ber_reader *r, struct response *rsp, const uint32_t **oid,
		     size_t *len)
{
	uint32_t *arcs = &rsp->arcs[rsp->arc_count];

	zassert_ok(snmp_ber_read_oid(r, arcs, ARRAY_SIZE(rsp->arcs) - rsp->arc_count, len));
	rsp->arc_count += *len;
	*oid = arcs;
}

/* Decode the PDU that ends a message, which is the copy in rsp, into rsp. */
static void parse_pdu(struct snmp_ber_reader *msg, struct response *rsp)
{
	struct snmp_ber_reader pdu, list;
	size_t pdu_len;

	zassert_ok(snmp_ber_read_header(msg, &rsp->pdu_type, &pdu_len));
	snmp_ber_reader_init(&pdu, &msg->data[msg->pos], pdu_len);
	msg->pos += pdu_len;
	zassert_true(snmp_ber_reader_at_end(msg), "Trailing bytes after PDU");

	zassert_ok(snmp_ber_read_int32(&pdu, &rsp->request_id));
	zassert_ok(snmp_ber_read_int32(&pdu, &rsp->error_status));
	zassert_ok(snmp_ber_read_int32(&pdu, &rsp->error_index));
	zassert_ok(snmp_ber_read_sequence(&pdu, SNMP_BER_TAG_SEQUENCE, &list));
	zassert_true(snmp_ber_reader_at_end(&pdu), "Trailing bytes after bindings");

	rsp->raw_vbs = list.data;
	rsp->raw_vbs_len = list.len;

	while (!snmp_ber_reader_at_end(&list)) {
		struct snmp_ber_reader vb;
		struct rsp_vb *out;

		zassert_true(rsp->vb_count < ARRAY_SIZE(rsp->vb), "Too many bindings");
		out = &rsp->vb[rsp->vb_count++];

		zassert_ok(snmp_ber_read_sequence(&list, SNMP_BER_TAG_SEQUENCE, &vb));
		read_oid(&vb, rsp, &out->oid, &out->oid_len);
		zassert_ok(snmp_ber_peek_tag(&vb, &out->tag));

		/* An error response echoes the request's values as they were,
		 * including ones the codec rejects; expect_echo() checks them.
		 */
		if (rsp->error_status != SNMP_ERR_NO_ERROR) {
			zassert_ok(snmp_ber_skip(&vb));
			zassert_true(snmp_ber_reader_at_end(&vb), "Trailing bytes in binding");
			continue;
		}

		switch (out->tag) {
		case SNMP_BER_TAG_INTEGER:
			zassert_ok(snmp_ber_read_int32(&vb, &out->i32));
			break;
		case SNMP_BER_TAG_OCTET_STRING:
		case SNMP_BER_TAG_IPADDRESS:
			zassert_ok(snmp_ber_read_octets(&vb, out->tag, &out->str, &out->str_len));
			break;
		case SNMP_BER_TAG_GAUGE32:
		case SNMP_BER_TAG_COUNTER32:
		case SNMP_BER_TAG_TIMETICKS:
			zassert_ok(snmp_ber_read_uint32(&vb, out->tag, &out->u32));
			break;
		case SNMP_BER_TAG_COUNTER64:
			zassert_ok(snmp_ber_read_uint64(&vb, out->tag, &out->u64));
			break;
		case SNMP_BER_TAG_OID:
			read_oid(&vb, rsp, &out->val_oid, &out->val_oid_len);
			break;
		default:
			zassert_ok(snmp_ber_read_empty(&vb, out->tag));
			break;
		}

		zassert_true(snmp_ber_reader_at_end(&vb), "Trailing bytes in binding");
	}
}

/* Decode a version 1 or 2c response message into rsp. */
static void parse_message(const uint8_t *data, size_t len, struct response *rsp)
{
	struct snmp_ber_reader outer, msg;
	const uint8_t *octets;
	size_t octets_len;

	memset(rsp, 0, sizeof(*rsp));
	zassert_true(len <= sizeof(rsp->msg));
	memcpy(rsp->msg, data, len);

	snmp_ber_reader_init(&outer, rsp->msg, len);
	zassert_ok(snmp_ber_read_sequence(&outer, SNMP_BER_TAG_SEQUENCE, &msg));
	zassert_true(snmp_ber_reader_at_end(&outer), "Trailing bytes after message");

	zassert_ok(snmp_ber_read_int32(&msg, &rsp->version));
	zassert_ok(snmp_ber_read_octets(&msg, SNMP_BER_TAG_OCTET_STRING, &octets, &octets_len));
	zassert_true(octets_len < sizeof(rsp->community));
	memcpy(rsp->community, octets, octets_len);
	rsp->community_len = octets_len;

	parse_pdu(&msg, rsp);
	zassert_equal(rsp->pdu_type, SNMP_BER_TAG_RESPONSE, "PDU type 0x%02x is not a response",
		      rsp->pdu_type);
}

const struct response *parse_response(const uint8_t *data, size_t len)
{
	static struct response rsp;

	parse_message(data, len, &rsp);

	return &rsp;
}

/* Send a request from src through the engine. Returns the length of the
 * reply, which starts at rsp_buf[*rsp_start], or 0 when the engine dropped
 * the request.
 */
static size_t process_request(const struct net_sockaddr *src, int32_t version,
			      const char *community, uint8_t pdu_type, int32_t err_status,
			      int32_t err_index, const struct req_vb *vbs, size_t count,
			      size_t *rsp_start)
{
	size_t req_start, req_len, rsp_len;

	req_len = build_request(version, community, pdu_type, err_status, err_index, vbs, count,
				&req_start);

	memset(rsp_buf, 0xEE, sizeof(rsp_buf));
	rsp_len = snmp_process_message(src, &req_buf[req_start], req_len, rsp_buf, sizeof(rsp_buf),
				       rsp_start);
	zassert_true(rsp_len == 0 || *rsp_start + rsp_len <= sizeof(rsp_buf));

	return rsp_len;
}

/* A reply repeats the version, the community and the request-id. */
static void expect_reply_to(const struct response *rsp, int32_t version, const char *community)
{
	zassert_equal(rsp->version, version, "Response version %d", rsp->version);
	zassert_equal(rsp->community_len, strlen(community));
	zassert_mem_equal(rsp->community, community, rsp->community_len);
	zassert_equal(rsp->request_id, REQUEST_ID, "Request id 0x%x", rsp->request_id);
}

const struct response *exchange_from(const struct net_sockaddr *src, int32_t version,
				     const char *community, uint8_t pdu_type, int32_t err_status,
				     int32_t err_index, const struct req_vb *vbs, size_t count)
{
	const struct response *rsp;
	size_t rsp_start, rsp_len;

	rsp_len = process_request(src, version, community, pdu_type, err_status, err_index, vbs,
				  count, &rsp_start);
	if (rsp_len == 0) {
		return NULL;
	}

	rsp = parse_response(&rsp_buf[rsp_start], rsp_len);
	expect_reply_to(rsp, version, community);

	return rsp;
}

const struct response *exchange(int32_t version, const char *community, uint8_t pdu_type,
				int32_t err_status, int32_t err_index, const struct req_vb *vbs,
				size_t count)
{
	return exchange_from(NULL, version, community, pdu_type, err_status, err_index, vbs, count);
}

void expect_oid(const struct rsp_vb *vb, const uint32_t *oid, size_t len)
{
	zassert_equal(vb->oid_len, len, "Binding has %zu arcs, expected %zu", vb->oid_len, len);
	zassert_mem_equal(vb->oid, oid, len * sizeof(uint32_t), "Wrong binding name");
}

void expect_ok(const struct response *rsp, size_t count)
{
	zassert_equal(rsp->error_status, SNMP_ERR_NO_ERROR, "Error status %d index %d",
		      rsp->error_status, rsp->error_index);
	zassert_equal(rsp->error_index, 0);
	zassert_equal(rsp->vb_count, count, "%zu bindings, expected %zu", rsp->vb_count, count);
}

void expect_error(const struct response *rsp, int32_t status, int32_t index)
{
	zassert_equal(rsp->error_status, status, "Error status %d, expected %d", rsp->error_status,
		      status);
	zassert_equal(rsp->error_index, index, "Error index %d, expected %d", rsp->error_index,
		      index);
}

/* The bindings of an error response are those of the request, byte for byte. */
void expect_echo(const struct response *rsp, const struct req_vb *vbs, size_t count)
{
	zassert_equal(rsp->vb_count, count);

	for (size_t i = 0; i < count; i++) {
		expect_oid(&rsp->vb[i], vbs[i].oid, vbs[i].oid_len);
		zassert_equal(rsp->vb[i].tag,
			      (vbs[i].value.tag == 0) ? SNMP_BER_TAG_NULL : vbs[i].value.tag);
	}
}

/* GET one instance. The reply is kept apart from the response exchange()
 * hands out, so that a test can call the getters below while it still looks
 * at its last response.
 */
static const struct response *get_one(const uint32_t *oid, size_t len)
{
	struct req_vb vb = {oid, len, {0}};
	static struct response rsp;
	size_t rsp_start, rsp_len;

	rsp_len = process_request(NULL, V2C, "public", SNMP_BER_TAG_GET_REQUEST, 0, 0, &vb, 1,
				  &rsp_start);
	zassert_true(rsp_len > 0);
	parse_message(&rsp_buf[rsp_start], rsp_len, &rsp);
	expect_reply_to(&rsp, V2C, "public");
	expect_ok(&rsp, 1);

	return &rsp;
}

void get_display_string(const uint32_t *oid, size_t len, char *out, size_t size)
{
	const struct response *rsp = get_one(oid, len);

	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_OCTET_STRING);
	zassert_true(rsp->vb[0].str_len < size);
	memcpy(out, rsp->vb[0].str, rsp->vb[0].str_len);
	out[rsp->vb[0].str_len] = '\0';
}

int32_t get_int32(const uint32_t *oid, size_t len)
{
	const struct response *rsp = get_one(oid, len);

	zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_INTEGER);

	return rsp->vb[0].i32;
}

#define SYS_OR_ID    1, 3, 6, 1, 2, 1, 1, 9, 1, 2
#define SYS_OR_DESCR 1, 3, 6, 1, 2, 1, 1, 9, 1, 3

/* Walk the sysORID column. Returns the number of rows; the row that lists
 * oid, if any, goes to *row and the number of such rows to *matches.
 */
static size_t or_table_walk(const uint32_t *oid, size_t len, uint32_t *row, size_t *matches)
{
	static const uint32_t column[] = {SYS_OR_ID};
	uint32_t name[ARRAY_SIZE(column) + 1];
	struct req_vb vb = {column, ARRAY_SIZE(column), {0}};
	const struct response *rsp;
	size_t rows = 0U;

	*row = 0U;
	*matches = 0U;

	for (;;) {
		rsp = exchange(V2C, "public", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, &vb, 1);
		zassert_not_null(rsp);
		expect_ok(rsp, 1);

		if (!snmp_oid_has_prefix(rsp->vb[0].oid, rsp->vb[0].oid_len, column,
					 ARRAY_SIZE(column))) {
			break;
		}

		rows++;
		expect_oid(&rsp->vb[0], OID(SYS_OR_ID, rows), OID_LEN(SYS_OR_ID, rows));
		zassert_equal(rsp->vb[0].tag, SNMP_BER_TAG_OID, "sysORID.%zu", rows);

		if (oid != NULL &&
		    snmp_oid_cmp(rsp->vb[0].val_oid, rsp->vb[0].val_oid_len, oid, len) == 0) {
			*row = (uint32_t)rows;
			(*matches)++;
		}

		memcpy(name, rsp->vb[0].oid, sizeof(name));
		vb.oid = name;
		vb.oid_len = ARRAY_SIZE(name);
	}

	return rows;
}

size_t or_table_rows(void)
{
	uint32_t row;
	size_t matches;

	return or_table_walk(NULL, 0U, &row, &matches);
}

void expect_capability_listed(const uint32_t *oid, size_t len, const char *descr)
{
	char buf[128];
	uint32_t row;
	size_t matches;

	(void)or_table_walk(oid, len, &row, &matches);
	zassert_equal(matches, 1U, "Listed in %zu rows of sysORTable", matches);

	get_display_string(OID(SYS_OR_DESCR, row), OID_LEN(SYS_OR_DESCR, row), buf, sizeof(buf));
	zassert_str_equal(buf, descr, "sysORDescr.%u", row);
}

#if defined(CONFIG_HWINFO)
/* The prj.conf of a build with hwinfo leaves out the driver of the platform,
 * so that this one takes its place.
 */
const uint8_t test_default_device_id[8] = {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0};

static uint8_t device_id[16] = {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0};
static ssize_t device_id_len = sizeof(test_default_device_id);

ssize_t z_impl_hwinfo_get_device_id(uint8_t *buffer, size_t length)
{
	if (device_id_len < 0) {
		return device_id_len;
	}

	length = MIN(length, (size_t)device_id_len);
	memcpy(buffer, device_id, length);

	return (ssize_t)length;
}

void test_set_device_id(const uint8_t *id, ssize_t len)
{
	if (len > 0) {
		zassert_true((size_t)len <= sizeof(device_id));
		memcpy(device_id, id, len);
	}

	device_id_len = len;
}
#endif /* CONFIG_HWINFO */
