/*
 * Copyright (c) 2020 Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/ztest.h>

#include <zephyr/net/dns_sd.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>

#include "dns_pack.h"
#include "dns_sd.h"

#define BUFSZ 256

extern bool label_is_valid(const char *label, size_t label_size);
extern int add_a_record(const struct dns_sd_rec *inst, uint32_t ttl,
			uint16_t host_offset, uint32_t addr,
			uint8_t *buf,
			uint16_t buf_offset, uint16_t buf_size);
extern int add_ptr_record(const struct dns_sd_rec *inst, uint32_t ttl,
			  uint8_t *buf, uint16_t buf_offset,
			  uint16_t buf_size,
			  uint16_t *service_offset,
			  uint16_t *instance_offset,
			  uint16_t *domain_offset);
extern int add_txt_record(const struct dns_sd_rec *inst, uint32_t ttl,
			  uint16_t instance_offset, uint8_t *buf,
			  uint16_t buf_offset, uint16_t buf_size);
extern int add_aaaa_record(const struct dns_sd_rec *inst, uint32_t ttl,
			   uint16_t host_offset, const uint8_t addr[16],
			   uint8_t *buf, uint16_t buf_offset,
			   uint16_t buf_size);
extern int add_srv_record(const struct dns_sd_rec *inst, uint32_t ttl,
			  uint16_t instance_offset,
			  uint16_t domain_offset,
			  uint8_t *buf, uint16_t buf_offset,
			  uint16_t buf_size,
			  uint16_t *host_offset);
extern size_t service_proto_size(const struct dns_sd_rec *ref);
extern bool rec_is_valid(const struct dns_sd_rec *ref);
extern int setup_dst_addr(int sock, net_sa_family_t family,
			  struct net_sockaddr *src, net_socklen_t src_len,
			  struct net_sockaddr *dst, net_socklen_t *dst_len);


/** Text for advertised service */
static const uint8_t nasxxxxxx_text[] = "\x06" "path=/";

/** A completely invalid record */
DNS_SD_REGISTER_SERVICE(invalid_dns_sd_record, NULL, NULL,
	NULL, NULL, NULL, NULL);

/* initialized to zero for illustrative purposes */
static uint16_t nonconst_port;
DNS_SD_REGISTER_SERVICE(nasxxxxxx_ephemeral, "NASXXXXXX", "_http",
	"_tcp", "local", nasxxxxxx_text, &nonconst_port);

/** Sample advertised service */
#define CONST_PORT 8080
DNS_SD_REGISTER_TCP_SERVICE(nasxxxxxx, "NASXXXXXX", "_http",
	"local", nasxxxxxx_text, CONST_PORT);

/** Buffer for  DNS queries */
static uint8_t create_query_buf[BUFSZ];

/**
 * @brief Create a DNS query
 *
 * @param inst the service instance to query
 * @param the type of DNS Resource Record to query
 * @param[out] size the size of the resulting query
 *
 * @return on success a pointer to the buffer containing the query
 * @return NULL on failure
 */
static uint8_t *create_query(const struct dns_sd_rec *inst,
			     uint8_t rr_type, size_t *size)
{
	uint16_t offs = 0;
	uint8_t label_size;
	uint16_t sp_size = service_proto_size(inst);

	uint16_t expected_req_buf_size = 0
					 + sizeof(struct dns_header)
					 + sp_size
					 + sizeof(struct dns_query);

	struct dns_header *hdr =
		(struct dns_header *)&create_query_buf[0];

	hdr->id = net_htons(0);
	hdr->qdcount = net_htons(1);
	offs += sizeof(struct dns_header);

	label_size = strlen(inst->service);
	create_query_buf[offs++] = label_size;
	memcpy(&create_query_buf[offs], inst->service, label_size);
	offs += label_size;

	label_size = strlen(inst->proto);
	create_query_buf[offs++] = label_size;
	memcpy(&create_query_buf[offs], inst->proto, label_size);
	offs += label_size;

	label_size = strlen(inst->domain);
	create_query_buf[offs++] = label_size;
	memcpy(&create_query_buf[offs], inst->domain, label_size);
	offs += label_size;

	create_query_buf[offs++] = '\0';

	struct dns_query *query =
		(struct dns_query *)&create_query_buf[offs];
	query->type = net_htons(rr_type);
	query->class_ = net_htons(DNS_CLASS_IN);
	offs += sizeof(struct dns_query);

	zassert_equal(expected_req_buf_size, offs,
		      "sz: %u offs: %u", expected_req_buf_size, offs);

	*size = offs;

	return create_query_buf;
}

/** Test for @ref label_is_valid */
ZTEST(dns_sd, test_label_is_valid)
{
	zassert_equal(false, label_is_valid(NULL,
					    DNS_LABEL_MIN_SIZE), "");
	zassert_equal(false, label_is_valid("",
					    DNS_LABEL_MIN_SIZE - 1),
		      "");
	zassert_equal(false, label_is_valid(
			      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
			      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
			      DNS_LABEL_MAX_SIZE + 1), "");
	zassert_equal(true,  label_is_valid("a",
					    DNS_LABEL_MIN_SIZE), "");
	zassert_equal(true,  label_is_valid(
			      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
			      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
			      DNS_LABEL_MAX_SIZE), "");
	zassert_equal(false, label_is_valid("9abc", 4), "");
	zassert_equal(true,  label_is_valid("a9bc", 4), "");
	zassert_equal(false, label_is_valid("-abc", 4), "");
	zassert_equal(true,  label_is_valid("a-bc", 4), "");
	zassert_equal(true,  label_is_valid("A-Bc", 4), "");
}

/** Test for @ref dns_sd_rec_is_valid */
ZTEST(dns_sd, test_dns_sd_rec_is_valid)
{
	DNS_SD_REGISTER_TCP_SERVICE(name_min,
				"x",
				"_x",
				"xx",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(true, rec_is_valid(&name_min), "");

	DNS_SD_REGISTER_TCP_SERVICE(name_max,
				"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
				"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx",
				"_xxxxxxxxxxxxxxx",
				"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
				"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(true, rec_is_valid(&name_max), "");

	DNS_SD_REGISTER_TCP_SERVICE(label_too_small,
				"x",
				"_",
				"xx",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(false, rec_is_valid(&label_too_small), "");

	DNS_SD_REGISTER_TCP_SERVICE(label_too_big,
				"x",
				"_x",
				"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
				"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(false, rec_is_valid(&label_too_big), "");

	DNS_SD_REGISTER_TCP_SERVICE(invalid_instance,
				"abc" "\x01" "def",
				"_x",
				"xx",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(false, rec_is_valid(&invalid_instance), "");

	DNS_SD_REGISTER_TCP_SERVICE(invalid_service_prefix,
				"x",
				"xx",
				"xx",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(false, rec_is_valid(
			      &invalid_service_prefix), "");

	DNS_SD_REGISTER_TCP_SERVICE(invalid_service,
				"x",
				"_x.y",
				"xx",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(false, rec_is_valid(&invalid_service), "");

	DNS_SD_REGISTER_SERVICE(invalid_proto,
				"x",
				"_y",
				"_wtf",
				"xx",
				DNS_SD_EMPTY_TXT,
				&nonconst_port);
	zassert_equal(false, rec_is_valid(&invalid_proto), "");

	/* We do not currently support subdomains */
	DNS_SD_REGISTER_TCP_SERVICE(invalid_domain,
				"x",
				"_x",
				"x.y",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(false, rec_is_valid(&invalid_domain), "");

	zassert_equal(true, rec_is_valid(&nasxxxxxx), "");
}

/** Test for @ref creqte_query */
ZTEST(dns_sd, test_create_query)
{
	size_t actual_query_size = -1;
	uint8_t *actual_query = create_query(&nasxxxxxx,
					     DNS_RR_TYPE_PTR,
					     &actual_query_size);
	uint8_t expected_query[] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x05, 0x5f, 0x68, 0x74,
		0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70, 0x05,
		0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x0c,
		0x00, 0x01
	};
	size_t expected_query_size = sizeof(expected_query);

	zassert_equal(actual_query_size, expected_query_size, "");
	zassert_mem_equal(expected_query, actual_query,
			  MIN(actual_query_size, expected_query_size),
			  "");
}

/** Test for @ref add_ptr_record */
ZTEST(dns_sd, test_add_ptr_record)
{
	const uint32_t ttl = DNS_SD_PTR_TTL;
	const uint32_t offset = sizeof(struct dns_header);

	uint16_t service_offset = -1;
	uint16_t instance_offset = -1;
	uint16_t domain_offset = -1;

	static uint8_t actual_buf[BUFSZ];
	static const uint8_t expected_buf[] = {
		0x05, 0x5f, 0x68, 0x74, 0x74, 0x70, 0x04, 0x5f,
		0x74, 0x63, 0x70, 0x05, 0x6c, 0x6f, 0x63, 0x61,
		0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01, 0x00, 0x00,
		0x11, 0x94, 0x00, 0x0c, 0x09, 0x4e, 0x41, 0x53,
		0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0xc0, 0x0c,
	};
	int expected_int = sizeof(expected_buf);

	int actual_int = add_ptr_record(&nasxxxxxx, ttl,
					actual_buf, offset,
					sizeof(actual_buf),
					&service_offset,
					&instance_offset,
					&domain_offset);

	zassert_equal(actual_int, expected_int, "");

	zassert_equal(instance_offset, 40, "");
	zassert_equal(domain_offset, 23, "");

	memmove(actual_buf, actual_buf + offset, actual_int);
	zassert_mem_equal(actual_buf, expected_buf,
			  MIN(actual_int, expected_int), "");

	/* dns_sd_rec_is_valid failure */
	DNS_SD_REGISTER_TCP_SERVICE(null_label,
				NULL,
				"_x",
				"xx",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);
	zassert_equal(-EINVAL, add_ptr_record(&null_label, ttl,
					      actual_buf, offset,
					      actual_int,
					      &service_offset,
					      &instance_offset,
					      &domain_offset), "");

	/* buffer too small failure */
	zassert_equal(-ENOSPC, add_ptr_record(&nasxxxxxx, ttl,
					      actual_buf, offset, 0,
					      &service_offset,
					      &instance_offset,
					      &domain_offset), "");

	/* offset too big for message compression (service) */
	zassert_equal(-E2BIG, add_ptr_record(&nasxxxxxx, ttl,
					     actual_buf, DNS_SD_PTR_MASK,
					     0xffff, &service_offset,
					     &instance_offset,
					     &domain_offset), "");

	/* offset too big for message compression (instance) */
	zassert_equal(-E2BIG, add_ptr_record(&nasxxxxxx, ttl,
					     actual_buf, 0x3fff,
					     0xffff, &service_offset,
					     &instance_offset,
					     &domain_offset), "");
}

/** Test for @ref add_txt_record */
ZTEST(dns_sd, test_add_txt_record)
{
	const uint32_t ttl = DNS_SD_TXT_TTL;
	const uint32_t offset = 0;
	const uint16_t instance_offset = 0x28;

	static uint8_t actual_buf[BUFSZ];
	static const uint8_t expected_buf[] = {
		0xc0, 0x28, 0x00, 0x10, 0x80, 0x01, 0x00, 0x00,
		0x11, 0x94, 0x00, 0x07, 0x06, 0x70, 0x61, 0x74,
		0x68, 0x3d, 0x2f
	};
	int expected_int = sizeof(expected_buf);

	int actual_int = add_txt_record(&nasxxxxxx, ttl,
					instance_offset, actual_buf,
					offset,
					sizeof(actual_buf));

	zassert_equal(actual_int, expected_int, "");

	zassert_mem_equal(actual_buf, expected_buf, MIN(actual_int,
							expected_int),
			  "");

	/* too big for message compression */
	zassert_equal(-E2BIG,
		      add_txt_record(&nasxxxxxx, ttl, DNS_SD_PTR_MASK,
				     actual_buf, offset,
				     sizeof(actual_buf)), "");

	/* buffer too small */
	zassert_equal(-ENOSPC, add_txt_record(&nasxxxxxx, ttl, offset,
					      actual_buf, offset,
					      0), "");
}

/** Test for @ref add_srv_record */
ZTEST(dns_sd, test_add_srv_record)
{
	const uint32_t ttl = DNS_SD_SRV_TTL;
	const uint32_t offset = 0;
	const uint16_t instance_offset = 0x28;
	const uint16_t domain_offset = 0x17;

	uint16_t host_offset = -1;
	static uint8_t actual_buf[BUFSZ];
	static const uint8_t expected_buf[] = {
		0xc0, 0x28, 0x00, 0x21, 0x80, 0x01, 0x00, 0x00,
		0x00, 0x78, 0x00, 0x12, 0x00, 0x00, 0x00, 0x00,
		0x1f, 0x90, 0x09, 0x4e, 0x41, 0x53, 0x58, 0x58,
		0x58, 0x58, 0x58, 0x58, 0xc0, 0x17
	};

	int expected_int = sizeof(expected_buf);
	int actual_int = add_srv_record(&nasxxxxxx, ttl,
					instance_offset, domain_offset,
					actual_buf,
					offset, sizeof(actual_buf),
					&host_offset);

	zassert_equal(actual_int, expected_int, "");

	zassert_equal(host_offset, 18, "");

	zassert_mem_equal(actual_buf, expected_buf,
			  MIN(actual_int, expected_int), "");

	/* offset too big for message compression (instance) */
	zassert_equal(-E2BIG,
		      add_srv_record(&nasxxxxxx, ttl, DNS_SD_PTR_MASK,
				     domain_offset,
				     actual_buf, offset,
				     sizeof(actual_buf),
				     &host_offset), "");

	/* offset too big for message compression (domain) */
	zassert_equal(-E2BIG, add_srv_record(&nasxxxxxx, ttl,
					     instance_offset,
					     DNS_SD_PTR_MASK,
					     actual_buf, offset,
					     sizeof(actual_buf),
					     &host_offset), "");

	/* buffer too small */
	zassert_equal(-ENOSPC, add_srv_record(&nasxxxxxx, ttl,
					      instance_offset,
					      domain_offset,
					      actual_buf,
					      offset, 0,
					      &host_offset), "");
}

/** Test for @ref add_a_record */
ZTEST(dns_sd, test_add_a_record)
{
	const uint32_t ttl = DNS_SD_A_TTL;
	const uint32_t offset = 0;
	const uint16_t host_offset = 0x59;
	/* this one is made up */
	const struct net_in_addr addr = { { { 177, 5, 240, 13 } } };

	static uint8_t actual_buf[BUFSZ];
	static const uint8_t expected_buf[] = {
		0xc0, 0x59, 0x00, 0x01, 0x80, 0x01, 0x00, 0x00,
		0x00, 0x78, 0x00, 0x04, 0xb1, 0x05, 0xf0, 0x0d,
	};

	int expected_int = sizeof(expected_buf);
	int actual_int = add_a_record(&nasxxxxxx, ttl, host_offset,
				      net_ntohl(addr.s_addr), actual_buf, offset,
				      sizeof(actual_buf));

	zassert_equal(actual_int, expected_int, "");

	zassert_mem_equal(actual_buf, expected_buf,
			  MIN(actual_int, expected_int), "");

	/* test offset too large */
	zassert_equal(-E2BIG,
		      add_a_record(&nasxxxxxx, ttl, DNS_SD_PTR_MASK,
				   net_ntohl(addr.s_addr), actual_buf, offset,
				   sizeof(actual_buf)), "");

	/* test buffer too small */
	zassert_equal(-ENOSPC, add_a_record(&nasxxxxxx, ttl,
					    host_offset, net_ntohl(addr.s_addr),
					    actual_buf, offset,
					    0), "");
}

/** Test for @ref add_aaaa_record */
ZTEST(dns_sd, test_add_aaaa_record)
{
	const uint32_t ttl = DNS_SD_AAAA_TTL;
	const uint32_t offset = 0;
	const uint16_t host_offset = 0x59;
	/* this one is made up */
	const uint8_t addr[16] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
	};

	static uint8_t actual_buf[BUFSZ];
	static const uint8_t expected_buf[] = {
		0xc0, 0x59, 0x00, 0x1c, 0x80, 0x01, 0x00, 0x00,
		0x00, 0x78, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x01,
	};

	int expected_int = sizeof(expected_buf);
	int actual_int = add_aaaa_record(&nasxxxxxx, ttl, host_offset,
					 addr, actual_buf, offset,
					 sizeof(actual_buf));

	zassert_equal(actual_int, expected_int, "");

	zassert_mem_equal(actual_buf, expected_buf,
			  MIN(actual_int, expected_int), "");

	/* offset too large for message compression */
	zassert_equal(-E2BIG,
		      add_aaaa_record(&nasxxxxxx, ttl, DNS_SD_PTR_MASK,
				      addr, actual_buf,
				      offset,
				      sizeof(actual_buf)), "");

	/* buffer too small */
	zassert_equal(-ENOSPC,
		      add_aaaa_record(&nasxxxxxx, ttl, host_offset,
				      addr, actual_buf,
				      offset, 0), "");
}

/** Test for @ref dns_sd_handle_ptr_query */
ZTEST(dns_sd, test_dns_sd_handle_ptr_query)
{
	struct net_in_addr addr = { { { 177, 5, 240, 13 } } };
	static uint8_t actual_rsp[512];
	static uint8_t expected_rsp[] = {
		0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x03, 0x05, 0x5f, 0x68, 0x74,
		0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70, 0x05,
		0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x0c,
		0x00, 0x01, 0x00, 0x00, 0x11, 0x94, 0x00, 0x0c,
		0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58,
		0x58, 0x58, 0xc0, 0x0c, 0xc0, 0x28, 0x00, 0x10,
		0x80, 0x01, 0x00, 0x00, 0x11, 0x94, 0x00, 0x07,
		0x06, 0x70, 0x61, 0x74, 0x68, 0x3d, 0x2f, 0xc0,
		0x28, 0x00, 0x21, 0x80, 0x01, 0x00, 0x00, 0x00,
		0x78, 0x00, 0x12, 0x00, 0x00, 0x00, 0x00, 0x1f,
		0x90, 0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58,
		0x58, 0x58, 0x58, 0xc0, 0x17, 0xc0, 0x59, 0x00,
		0x01, 0x80, 0x01, 0x00, 0x00, 0x00, 0x78, 0x00,
		0x04, 0xb1, 0x05, 0xf0, 0x0d,
	};
	int expected_int = sizeof(expected_rsp);
	int actual_int = dns_sd_handle_ptr_query(NULL, &nasxxxxxx,
						 &addr,
						 NULL,
						 &actual_rsp[0],
						 sizeof(actual_rsp) -
						 sizeof(struct dns_header), false, NULL);

	zassert_true(actual_int > 0,
		     "dns_sd_handle_ptr_query() failed (%d)",
		     actual_int);

	zassert_equal(actual_int, expected_int, "act: %d exp: %d", actual_int, expected_int);

	zassert_mem_equal(actual_rsp, expected_rsp,
			  MIN(actual_int, expected_int), "");

	/* show non-advertisement for uninitialized port */
	nonconst_port = 0;
	zassert_equal(-EHOSTDOWN, dns_sd_handle_ptr_query(NULL, &nasxxxxxx_ephemeral,
		&addr, NULL, &actual_rsp[0], sizeof(actual_rsp) -
		sizeof(struct dns_header), false, NULL), "port zero should not "
		"produce any DNS-SD query response");

	/* show advertisement for initialized port */
	nonconst_port = CONST_PORT;
	expected_int = sizeof(expected_rsp);
	zassert_equal(expected_int, dns_sd_handle_ptr_query(NULL, &nasxxxxxx_ephemeral,
		&addr, NULL, &actual_rsp[0], sizeof(actual_rsp) -
		sizeof(struct dns_header), false, NULL), "");

	zassert_equal(-EINVAL, dns_sd_handle_ptr_query(
		NULL, &invalid_dns_sd_record,
		&addr, NULL, &actual_rsp[0], sizeof(actual_rsp) -
		sizeof(struct dns_header), false, NULL), "");
}

ZTEST(dns_sd, test_dns_sd_handle_srv_query)
{
	struct net_in_addr addr = {{{177, 5, 240, 13}}};
	static uint8_t actual_rsp[512];
	static const uint8_t expected_rsp[] = {
		0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x01, 0x09, 0x4e, 0x41, 0x53,
		0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0x05, 0x5f,
		0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63,
		0x70, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		0x00, 0x21, 0x80, 0x01, 0x00, 0x00, 0x00, 0x78,
		0x00, 0x12, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x90,
		0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58,
		0x58, 0x58, 0xc0, 0x21, 0xc0, 0x38, 0x00, 0x01,
		0x80, 0x01, 0x00, 0x00, 0x00, 0x78, 0x00, 0x04,
		0xb1, 0x05, 0xf0, 0x0d,
	};
	int actual_len;

	actual_len = dns_sd_handle_srv_query(NULL, &nasxxxxxx, &addr, NULL,
					     actual_rsp, sizeof(actual_rsp), NULL);
	zassert_equal(actual_len, sizeof(expected_rsp), "Unexpected response size");
	zassert_mem_equal(actual_rsp, expected_rsp, sizeof(expected_rsp),
			  "Unexpected SRV response");

	nonconst_port = 0U;
	zassert_equal(-EHOSTDOWN,
		dns_sd_handle_srv_query(NULL, &nasxxxxxx_ephemeral, &addr, NULL,
					actual_rsp, sizeof(actual_rsp), NULL),
		"Uninitialized service was advertised");
	zassert_equal(-EINVAL,
		dns_sd_handle_srv_query(NULL, &invalid_dns_sd_record, &addr, NULL,
					actual_rsp, sizeof(actual_rsp), NULL),
		"Invalid service was advertised");
	zassert_equal(-ENOSPC,
		dns_sd_handle_srv_query(NULL, &nasxxxxxx, &addr, NULL, actual_rsp,
					sizeof(struct dns_header), NULL),
		"Undersized buffer was accepted");
}

ZTEST(dns_sd, test_dns_sd_handle_txt_query)
{
	struct net_in_addr addr = {{{177, 5, 240, 13}}};
	static uint8_t actual_rsp[512];
	static const uint8_t expected_rsp[] = {
		0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x00, 0x09, 0x4e, 0x41, 0x53,
		0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0x05, 0x5f,
		0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63,
		0x70, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		0x00, 0x10, 0x80, 0x01, 0x00, 0x00, 0x11, 0x94,
		0x00, 0x07, 0x06, 0x70, 0x61, 0x74, 0x68, 0x3d,
		0x2f,
	};
	int actual_len;

	actual_len = dns_sd_handle_txt_query(&nasxxxxxx, &addr, NULL,
					     actual_rsp, sizeof(actual_rsp), NULL);
	zassert_equal(actual_len, sizeof(expected_rsp), "Unexpected response size");
	zassert_mem_equal(actual_rsp, expected_rsp, sizeof(expected_rsp),
			  "Unexpected TXT response");

	nonconst_port = 0U;
	zassert_equal(-EHOSTDOWN,
		dns_sd_handle_txt_query(&nasxxxxxx_ephemeral, &addr, NULL,
					actual_rsp, sizeof(actual_rsp), NULL),
		"Uninitialized service was advertised");
	zassert_equal(-EINVAL,
		dns_sd_handle_txt_query(&invalid_dns_sd_record, &addr, NULL,
					actual_rsp, sizeof(actual_rsp), NULL),
		"Invalid service was advertised");
	zassert_equal(-ENOSPC,
		dns_sd_handle_txt_query(&nasxxxxxx, &addr, NULL, actual_rsp,
					sizeof(struct dns_header), NULL),
		"Undersized buffer was accepted");
}

/* RFC 6762 Section 8.3: unsolicited announcements must place every record in the
 * Answer Section, not the Additional Record Section. Same wire bytes as
 * test_dns_sd_handle_ptr_query's expected_rsp, except ancount/arcount in the header
 * (offsets 6-7 and 10-11): all 4 non-PTR records move from arcount into ancount.
 */
ZTEST(dns_sd, test_dns_sd_handle_ptr_query_announce)
{
	struct net_in_addr addr = {{{177, 5, 240, 13}}};
	static uint8_t actual_rsp[512];
	static uint8_t expected_rsp[] = {
		0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x05,
		0x5f, 0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70, 0x05, 0x6c, 0x6f,
		0x63, 0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01, 0x00, 0x00, 0x11, 0x94, 0x00,
		0x0c, 0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0xc0, 0x0c,
		0xc0, 0x28, 0x00, 0x10, 0x80, 0x01, 0x00, 0x00, 0x11, 0x94, 0x00, 0x07, 0x06,
		0x70, 0x61, 0x74, 0x68, 0x3d, 0x2f, 0xc0, 0x28, 0x00, 0x21, 0x80, 0x01, 0x00,
		0x00, 0x00, 0x78, 0x00, 0x12, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x90, 0x09, 0x4e,
		0x41, 0x53, 0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0xc0, 0x17, 0xc0, 0x59, 0x00,
		0x01, 0x80, 0x01, 0x00, 0x00, 0x00, 0x78, 0x00, 0x04, 0xb1, 0x05, 0xf0, 0x0d,
	};
	int expected_int = sizeof(expected_rsp);
	int actual_int =
		dns_sd_handle_ptr_query(NULL, &nasxxxxxx, &addr, NULL, &actual_rsp[0],
					sizeof(actual_rsp) - sizeof(struct dns_header), true, NULL);

	zassert_true(actual_int > 0, "dns_sd_handle_ptr_query() failed (%d)", actual_int);

	zassert_equal(actual_int, expected_int, "act: %d exp: %d", actual_int, expected_int);

	zassert_mem_equal(actual_rsp, expected_rsp, MIN(actual_int, expected_int), "");
}

/** Test for @ref dns_sd_handle_ptr_query */
ZTEST(dns_sd, test_dns_sd_handle_service_type_enum)
{
	DNS_SD_REGISTER_TCP_SERVICE(chromecast,
				"Chromecast-abcd",
				"_googlecast",
				"local",
				DNS_SD_EMPTY_TXT,
				CONST_PORT);

	struct net_in_addr addr = { { { 177, 5, 240, 13 } } };
	static uint8_t actual_rsp[512];
	static uint8_t expected_rsp[] = {
		0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
		0x00, 0x00, 0x00, 0x09, 0x5f, 0x73, 0x65, 0x72, 0x76,
		0x69, 0x63, 0x65, 0x73, 0x07, 0x5f, 0x64, 0x6e, 0x73,
		0x2d, 0x73, 0x64, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05,
		0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00,
		0x01, 0x00, 0x00, 0x11, 0x94, 0x00, 0x13, 0x0b, 0x5f,
		0x67, 0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x63, 0x61, 0x73,
		0x74, 0x04, 0x5f, 0x74, 0x63, 0x70, 0xc0, 0x23,
	};
	int expected_int = sizeof(expected_rsp);
	int actual_int = dns_sd_handle_service_type_enum(
		&chromecast, &addr, NULL, &actual_rsp[0],
		sizeof(actual_rsp) - sizeof(struct dns_header), NULL);

	zassert_true(actual_int > 0, "dns_sd_handle_service_type_enum() failed (%d)", actual_int);

	zassert_equal(actual_int, expected_int, "act: %d exp: %d", actual_int, expected_int);

	zassert_mem_equal(actual_rsp, expected_rsp, MIN(actual_int, expected_int), "");

	/* show non-advertisement for uninitialized port */
	nonconst_port = 0;
	zassert_equal(-EHOSTDOWN,
		      dns_sd_handle_service_type_enum(
			      &nasxxxxxx_ephemeral, &addr, NULL, &actual_rsp[0],
			      sizeof(actual_rsp) - sizeof(struct dns_header), NULL),
		      "port zero should not "
		      "produce any DNS-SD query response");

	zassert_equal(-EINVAL,
		      dns_sd_handle_service_type_enum(
			      &invalid_dns_sd_record, &addr, NULL, &actual_rsp[0],
			      sizeof(actual_rsp) - sizeof(struct dns_header), NULL),
		      "");
}

/* An answer to a legacy unicast query (RFC 6762 6.7): the responder writes the
 * question after the header, and the answer repeats it with the query's
 * identifier, after the same records as a multicast answer, which have no cache
 * flush bit and live at most DNS_SD_LEGACY_TTL seconds. Each expected answer is
 * its multicast one above with the question inserted and its name pointers
 * moved past it.
 */
static uint8_t legacy_rsp[512];

static struct dns_sd_legacy_query write_legacy_question(const uint8_t *question, size_t len)
{
	memset(legacy_rsp, 0, sizeof(legacy_rsp));
	memcpy(&legacy_rsp[sizeof(struct dns_header)], question, len);

	return (struct dns_sd_legacy_query){
		.id = 0x1234,
		.question_len = len,
	};
}

static void check_legacy_rsp(int actual_len, const uint8_t *expected, size_t expected_len)
{
	zassert_equal(actual_len, expected_len, "act: %d exp: %zu", actual_len, expected_len);
	zassert_mem_equal(legacy_rsp, expected, expected_len, "");
}

ZTEST(dns_sd, test_dns_sd_handle_ptr_query_legacy)
{
	struct net_in_addr addr = {{{177, 5, 240, 13}}};
	static const uint8_t question[] = {
		/* _http._tcp.local, PTR */
		0x05, 0x5f, 0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01,
	};
	static const uint8_t expected_rsp[] = {
		0x12, 0x34, 0x84, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x05, 0x5f,
		0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70, 0x05, 0x6c, 0x6f, 0x63, 0x61,
		0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01, 0x05, 0x5f, 0x68, 0x74, 0x74, 0x70, 0x04, 0x5f,
		0x74, 0x63, 0x70, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x0a, 0x00, 0x0c, 0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58,
		0x58, 0x58, 0xc0, 0x22, 0xc0, 0x3e, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0a,
		0x00, 0x07, 0x06, 0x70, 0x61, 0x74, 0x68, 0x3d, 0x2f, 0xc0, 0x3e, 0x00, 0x21, 0x00,
		0x01, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x12, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x90, 0x09,
		0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0xc0, 0x2d, 0xc0, 0x6f, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x04, 0xb1, 0x05, 0xf0, 0x0d,
	};
	const struct dns_sd_legacy_query legacy = write_legacy_question(question, sizeof(question));
	int actual_len = dns_sd_handle_ptr_query(NULL, &nasxxxxxx, &addr, NULL, legacy_rsp,
						 sizeof(legacy_rsp), false, &legacy);

	check_legacy_rsp(actual_len, expected_rsp, sizeof(expected_rsp));
}

ZTEST(dns_sd, test_dns_sd_handle_srv_query_legacy)
{
	struct net_in_addr addr = {{{177, 5, 240, 13}}};
	static const uint8_t question[] = {
		/* NASXXXXXX._http._tcp.local, SRV */
		0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0x05,
		0x5f, 0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70, 0x05,
		0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x21, 0x00, 0x01,
	};
	static const uint8_t expected_rsp[] = {
		0x12, 0x34, 0x84, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09,
		0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0x05, 0x5f, 0x68, 0x74,
		0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c,
		0x00, 0x00, 0x21, 0x00, 0x01, 0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58,
		0x58, 0x58, 0x05, 0x5f, 0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x21, 0x00, 0x01, 0x00, 0x00,
		0x00, 0x0a, 0x00, 0x12, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x90, 0x09, 0x4e, 0x41,
		0x53, 0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0xc0, 0x41, 0xc0, 0x58, 0x00, 0x01,
		0x00, 0x01, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x04, 0xb1, 0x05, 0xf0, 0x0d,
	};
	const struct dns_sd_legacy_query legacy = write_legacy_question(question, sizeof(question));
	int actual_len = dns_sd_handle_srv_query(NULL, &nasxxxxxx, &addr, NULL, legacy_rsp,
						 sizeof(legacy_rsp), &legacy);

	check_legacy_rsp(actual_len, expected_rsp, sizeof(expected_rsp));
}

ZTEST(dns_sd, test_dns_sd_handle_txt_query_legacy)
{
	struct net_in_addr addr = {{{177, 5, 240, 13}}};
	static const uint8_t question[] = {
		/* NASXXXXXX._http._tcp.local, TXT */
		0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0x05,
		0x5f, 0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70, 0x05,
		0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x10, 0x00, 0x01,
	};
	static const uint8_t expected_rsp[] = {
		0x12, 0x34, 0x84, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x09,
		0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58, 0x58, 0x58, 0x05, 0x5f, 0x68, 0x74,
		0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c,
		0x00, 0x00, 0x10, 0x00, 0x01, 0x09, 0x4e, 0x41, 0x53, 0x58, 0x58, 0x58, 0x58,
		0x58, 0x58, 0x05, 0x5f, 0x68, 0x74, 0x74, 0x70, 0x04, 0x5f, 0x74, 0x63, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00,
		0x00, 0x0a, 0x00, 0x07, 0x06, 0x70, 0x61, 0x74, 0x68, 0x3d, 0x2f,
	};
	const struct dns_sd_legacy_query legacy = write_legacy_question(question, sizeof(question));
	int actual_len = dns_sd_handle_txt_query(&nasxxxxxx, &addr, NULL, legacy_rsp,
						 sizeof(legacy_rsp), &legacy);

	check_legacy_rsp(actual_len, expected_rsp, sizeof(expected_rsp));
}

ZTEST(dns_sd, test_dns_sd_handle_service_type_enum_legacy)
{
	DNS_SD_REGISTER_TCP_SERVICE(chromecast_legacy, "Chromecast-abcd", "_googlecast", "local",
				    DNS_SD_EMPTY_TXT, CONST_PORT);

	struct net_in_addr addr = {{{177, 5, 240, 13}}};
	static const uint8_t question[] = {
		/* _services._dns-sd._udp.local, PTR */
		0x09, 0x5f, 0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x73, 0x07, 0x5f,
		0x64, 0x6e, 0x73, 0x2d, 0x73, 0x64, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05,
		0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01,
	};
	static const uint8_t expected_rsp[] = {
		0x12, 0x34, 0x84, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x09, 0x5f,
		0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x73, 0x07, 0x5f, 0x64, 0x6e, 0x73, 0x2d,
		0x73, 0x64, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		0x00, 0x0c, 0x00, 0x01, 0x09, 0x5f, 0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x73,
		0x07, 0x5f, 0x64, 0x6e, 0x73, 0x2d, 0x73, 0x64, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05,
		0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0a,
		0x00, 0x13, 0x0b, 0x5f, 0x67, 0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x63, 0x61, 0x73, 0x74,
		0x04, 0x5f, 0x74, 0x63, 0x70, 0xc0, 0x45,
	};
	const struct dns_sd_legacy_query legacy = write_legacy_question(question, sizeof(question));
	int actual_len = dns_sd_handle_service_type_enum(&chromecast_legacy, &addr, NULL,
							 legacy_rsp, sizeof(legacy_rsp), &legacy);

	check_legacy_rsp(actual_len, expected_rsp, sizeof(expected_rsp));
}

static size_t skip_wire_name(const uint8_t *buf, size_t offset, size_t end)
{
	while (offset < end) {
		uint8_t len = buf[offset];

		if ((len & NS_CMPRSFLGS) == NS_CMPRSFLGS) {
			zassert_true(offset + 2U <= end, "Truncated compression pointer");
			return offset + 2U;
		}
		offset++;
		if (len == 0U) {
			return offset;
		}
		zassert_true(offset + len <= end, "Truncated label");
		offset += len;
	}

	zassert_unreachable("Unterminated DNS name");
	return end;
}

static void check_legacy_wire_sections(const uint8_t *buf, size_t len, size_t question_len,
				       uint16_t exp_ancount, uint16_t exp_arcount,
				       bool exp_tc, const uint16_t *exp_types)
{
	const struct dns_header *hdr = (const struct dns_header *)buf;
	size_t offset = sizeof(*hdr) + question_len;
	uint16_t flags = net_ntohs(hdr->flags);
	uint16_t total = exp_ancount + exp_arcount;

	zassert_true(len >= offset, "Response shorter than header + question");
	zassert_equal(net_ntohs(hdr->id), 0x1234, "Wrong DNS ID");
	zassert_equal(net_ntohs(hdr->qdcount), 1U, "Wrong qdcount");
	zassert_equal(net_ntohs(hdr->ancount), exp_ancount, "Wrong ancount");
	zassert_equal(net_ntohs(hdr->nscount), 0U, "Wrong nscount");
	zassert_equal(net_ntohs(hdr->arcount), exp_arcount, "Wrong arcount");
	zassert_equal((flags & BIT(9)) != 0U, exp_tc, "Unexpected TC flag (flags=0x%04x)", flags);

	for (uint16_t i = 0U; i < total; i++) {
		struct dns_rr rr;

		offset = skip_wire_name(buf, offset, len);
		zassert_true(offset + sizeof(rr) <= len, "Truncated RR %u header", i);
		memcpy(&rr, &buf[offset], sizeof(rr));
		offset += sizeof(rr);

		zassert_equal(net_ntohs(rr.class_), DNS_CLASS_IN,
			      "RR %u has class 0x%04x", i, net_ntohs(rr.class_));
		zassert_true(net_ntohl(rr.ttl) <= DNS_SD_LEGACY_TTL,
			     "RR %u TTL %u exceeds legacy max", i, net_ntohl(rr.ttl));
		if (exp_types != NULL) {
			zassert_equal(net_ntohs(rr.type), exp_types[i],
				      "RR %u type %u != expected %u", i,
				      net_ntohs(rr.type), exp_types[i]);
		}

		zassert_true(offset + net_ntohs(rr.rdlength) <= len,
			     "Truncated RR %u rdata", i);
		offset += net_ntohs(rr.rdlength);
	}

	zassert_equal(offset, len, "Trailing bytes after parsed records (%zu != %zu)", offset, len);
}

ZTEST(dns_sd, test_dns_sd_handle_ptr_query_legacy_multiple_instances)
{
	DNS_SD_REGISTER_UDP_SERVICE(inst1, "inst1", "_foo", "local", DNS_SD_EMPTY_TXT, 5353);
	DNS_SD_REGISTER_UDP_SERVICE(inst2, "inst2", "_foo", "local", DNS_SD_EMPTY_TXT, 5354);
	const struct dns_sd_rec *recs[] = { &inst1, &inst2 };
	struct net_in_addr addr = {{{192, 0, 2, 10}}};
	static const uint8_t question[] = {
		0x04, '_', 'f', 'o', 'o', 0x04, '_', 'u', 'd', 'p',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00, 0x00, 0x0c, 0x00, 0x01,
	};
	static const uint16_t exp_types[] = {
		DNS_RR_TYPE_PTR, DNS_RR_TYPE_PTR,
		DNS_RR_TYPE_TXT, DNS_RR_TYPE_SRV, DNS_RR_TYPE_A,
		DNS_RR_TYPE_TXT, DNS_RR_TYPE_SRV, DNS_RR_TYPE_A,
	};
	const struct dns_sd_legacy_query legacy = write_legacy_question(question, sizeof(question));
	int len = dns_sd_handle_ptr_query_batch(NULL, recs, ARRAY_SIZE(recs), &addr, NULL,
						legacy_rsp, sizeof(legacy_rsp), false, &legacy,
						false);

	zassert_true(len > 0, "Batch PTR encode failed (%d)", len);
	check_legacy_wire_sections(legacy_rsp, len, sizeof(question), 2U, 6U, false, exp_types);
}

ZTEST(dns_sd, test_dns_sd_handle_ptr_query_legacy_duplicate_four_tuple)
{
	DNS_SD_REGISTER_UDP_SERVICE(dup1, "Zephyr", "_foo", "local", DNS_SD_EMPTY_TXT, 5353);
	DNS_SD_REGISTER_UDP_SERVICE(dup2, "zephyr", "_foo", "local", DNS_SD_EMPTY_TXT, 5353);
	const struct dns_sd_rec *recs[] = { &dup1, &dup2 };
	struct net_in_addr addr = {{{192, 0, 2, 10}}};
	static const uint8_t question[] = {
		0x04, '_', 'f', 'o', 'o', 0x04, '_', 'u', 'd', 'p',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00, 0x00, 0x0c, 0x00, 0x01,
	};
	static const uint16_t exp_types[] = {
		DNS_RR_TYPE_PTR, DNS_RR_TYPE_TXT, DNS_RR_TYPE_SRV, DNS_RR_TYPE_A,
	};
	const struct dns_sd_legacy_query legacy = write_legacy_question(question, sizeof(question));
	int len = dns_sd_handle_ptr_query_batch(NULL, recs, ARRAY_SIZE(recs), &addr, NULL,
						legacy_rsp, sizeof(legacy_rsp), false, &legacy,
						false);

	zassert_true(len > 0, "Batch PTR dedup failed (%d)", len);
	check_legacy_wire_sections(legacy_rsp, len, sizeof(question), 1U, 3U, false, exp_types);
}

ZTEST(dns_sd, test_dns_sd_handle_service_type_enum_legacy_multiple)
{
	DNS_SD_REGISTER_UDP_SERVICE(svc_coap, "node", "_coap", "local", DNS_SD_EMPTY_TXT, 5683);
	DNS_SD_REGISTER_UDP_SERVICE(svc_coap2, "node2", "_CoAP", "local", DNS_SD_EMPTY_TXT, 5684);
	DNS_SD_REGISTER_UDP_SERVICE(svc_mcu, "node", "_mcumgr", "local", DNS_SD_EMPTY_TXT, 1337);
	const struct dns_sd_rec *recs[] = { &svc_coap, &svc_coap2, &svc_mcu };
	struct net_in_addr addr = {{{192, 0, 2, 10}}};
	static const uint8_t question[] = {
		0x09, '_', 's', 'e', 'r', 'v', 'i', 'c', 'e', 's',
		0x07, '_', 'd', 'n', 's', '-', 's', 'd',
		0x04, '_', 'u', 'd', 'p',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00, 0x00, 0x0c, 0x00, 0x01,
	};
	static const uint16_t exp_types[] = { DNS_RR_TYPE_PTR, DNS_RR_TYPE_PTR };
	const struct dns_sd_legacy_query legacy = write_legacy_question(question, sizeof(question));
	int len = dns_sd_handle_service_type_enum_batch(recs, ARRAY_SIZE(recs), &addr, NULL,
							legacy_rsp, sizeof(legacy_rsp), &legacy,
							false);

	zassert_true(len > 0, "Batch enum encode failed (%d)", len);
	check_legacy_wire_sections(legacy_rsp, len, sizeof(question), 2U, 0U, false, exp_types);
}

ZTEST(dns_sd, test_dns_sd_handle_legacy_truncation_and_additional_overflow)
{
	static const char big_txt[] = "\x30x12345678901234567890123456789012345678901234567";

	DNS_SD_REGISTER_UDP_SERVICE(inst_a, "instA", "_foo", "local", DNS_SD_EMPTY_TXT, 5353);
	DNS_SD_REGISTER_UDP_SERVICE(inst_b, "instB", "_foo", "local", big_txt, 5354);
	const struct dns_sd_rec *recs[] = { &inst_a, &inst_b };
	struct net_in_addr addr = {{{192, 0, 2, 10}}};
	static const uint8_t question[] = {
		0x04, '_', 'f', 'o', 'o', 0x04, '_', 'u', 'd', 'p',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00, 0x00, 0x0c, 0x00, 0x01,
	};
	static const uint16_t exp_partial_add[] = {
		DNS_RR_TYPE_PTR, DNS_RR_TYPE_PTR,
		DNS_RR_TYPE_TXT, DNS_RR_TYPE_SRV, DNS_RR_TYPE_A,
	};
	static const uint16_t exp_trunc_ans[] = { DNS_RR_TYPE_PTR };
	struct dns_sd_legacy_query legacy;
	int full_len;
	int len;

	/* First get full length so we can size tight buffers precisely */
	legacy = write_legacy_question(question, sizeof(question));
	full_len = dns_sd_handle_ptr_query_batch(NULL, recs, ARRAY_SIZE(recs), &addr, NULL,
						 legacy_rsp, sizeof(legacy_rsp), false, &legacy,
						 false);
	zassert_true(full_len > 0, "Full batch failed (%d)", full_len);

	/* 1. Fits both PTRs + inst_a [TXT, SRV, A], too small for inst_b's big TXT -> TC=0 */
	legacy = write_legacy_question(question, sizeof(question));
	len = dns_sd_handle_ptr_query_batch(NULL, recs, ARRAY_SIZE(recs), &addr, NULL,
					    legacy_rsp, full_len - 80, false, &legacy, false);
	zassert_true(len > 0, "Partial additional overflow failed (%d)", len);
	check_legacy_wire_sections(legacy_rsp, len, sizeof(question), 2U, 3U, false,
				   exp_partial_add);

	/* 2. Fits 1st PTR (33 hdr+q + 35 PTR1 = 68), too small for 2nd PTR (+20) -> TC=1 */
	legacy = write_legacy_question(question, sizeof(question));
	len = dns_sd_handle_ptr_query_batch(NULL, recs, ARRAY_SIZE(recs), &addr, NULL,
					    legacy_rsp, 80, false, &legacy, false);
	zassert_true(len > 0, "Answer truncation failed (%d)", len);
	check_legacy_wire_sections(legacy_rsp, len, sizeof(question), 1U, 0U, true,
				   exp_trunc_ans);

	/* 3. Caller-signaled truncation sets TC=1 even when records fit */
	legacy = write_legacy_question(question, sizeof(question));
	len = dns_sd_handle_ptr_query_batch(NULL, recs, ARRAY_SIZE(recs), &addr, NULL,
					    legacy_rsp, sizeof(legacy_rsp), false, &legacy, true);
	zassert_true(len > 0, "Caller truncated flag failed (%d)", len);
	check_legacy_wire_sections(legacy_rsp, len, sizeof(question), 2U, 6U, true, NULL);
}

ZTEST(dns_sd, test_dns_sd_handle_legacy_unavailable_and_guards)
{
	DNS_SD_REGISTER_UDP_SERVICE(unavail, "down", "_foo", "local", DNS_SD_EMPTY_TXT, 0);
	DNS_SD_REGISTER_UDP_SERVICE(avail, "up", "_foo", "local", DNS_SD_EMPTY_TXT, 5353);
	const struct dns_sd_rec *mixed[] = { &unavail, &avail };
	const struct dns_sd_rec *all_down[] = { &unavail, &unavail };
	struct net_in_addr addr = {{{192, 0, 2, 10}}};
	static const uint8_t question[] = {
		0x04, '_', 'f', 'o', 'o', 0x04, '_', 'u', 'd', 'p',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00, 0x00, 0x0c, 0x00, 0x01,
	};
	struct dns_sd_legacy_query legacy = write_legacy_question(question, sizeof(question));
	int len;

	/* Skips unavailable record and encodes the available one */
	len = dns_sd_handle_ptr_query_batch(NULL, mixed, ARRAY_SIZE(mixed), &addr, NULL,
					    legacy_rsp, sizeof(legacy_rsp), false, &legacy, false);
	zassert_true(len > 0, "Mixed batch failed (%d)", len);
	check_legacy_wire_sections(legacy_rsp, len, sizeof(question), 1U, 3U, false, NULL);

	/* All unavailable returns -EHOSTDOWN */
	legacy = write_legacy_question(question, sizeof(question));
	zassert_equal(dns_sd_handle_ptr_query_batch(NULL, all_down, ARRAY_SIZE(all_down),
						    &addr, NULL, legacy_rsp, sizeof(legacy_rsp),
						    false, &legacy, false),
		      -EHOSTDOWN, "");

	/* Invalid argument guards */
	zassert_equal(dns_sd_handle_ptr_query_batch(NULL, NULL, 1U, &addr, NULL, legacy_rsp,
						    sizeof(legacy_rsp), false, &legacy, false),
		      -EINVAL, "");
	zassert_equal(dns_sd_handle_ptr_query_batch(NULL, mixed, 0U, &addr, NULL, legacy_rsp,
						    sizeof(legacy_rsp), false, &legacy, false),
		      -EINVAL, "");
	zassert_equal(dns_sd_handle_ptr_query_batch(NULL, mixed, ARRAY_SIZE(mixed), &addr, NULL,
						    legacy_rsp, sizeof(legacy_rsp), false, NULL,
						    false),
		      -EINVAL, "");
	zassert_equal(dns_sd_handle_ptr_query_batch(NULL, mixed, ARRAY_SIZE(mixed), &addr, NULL,
						    legacy_rsp, sizeof(legacy_rsp), true, &legacy,
						    false),
		      -EINVAL, "");
	zassert_equal(dns_sd_handle_service_type_enum_batch(mixed, ARRAY_SIZE(mixed), &addr, NULL,
							    legacy_rsp, sizeof(legacy_rsp), NULL,
							    false),
		      -EINVAL, "");
}

ZTEST(dns_sd, test_ptr_query_legacy_single_oversized_txt)
{
	static uint8_t big_txt[440];
	static const uint16_t port = net_htons(5353);
	const struct dns_sd_rec rec = {
		.instance = "solo",
		.service = "_foo",
		.proto = "_udp",
		.domain = "local",
		.text = (const char *)big_txt,
		.text_size = sizeof(big_txt),
		.port = &port,
	};
	const struct dns_sd_rec *recs[] = { &rec };
	struct net_in_addr addr = {{{192, 0, 2, 10}}};
	static const uint8_t question[] = {
		0x04, '_', 'f', 'o', 'o', 0x04, '_', 'u', 'd', 'p',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00, 0x00, 0x0c, 0x00, 0x01,
	};
	struct dns_sd_legacy_query legacy;
	int len;

	/* Fill with valid length-prefixed TXT chunks (2 x 220 bytes) */
	big_txt[0] = 219U;
	memset(&big_txt[1], 'a', 219U);
	big_txt[220] = 219U;
	memset(&big_txt[221], 'b', 219U);

	/* Legacy single-record query: PTR answer is sent even when TXT overflows */
	legacy = write_legacy_question(question, sizeof(question));
	len = dns_sd_handle_ptr_query_batch(NULL, recs, ARRAY_SIZE(recs), &addr, NULL,
					    legacy_rsp, 512U, false, &legacy, false);
	zassert_true(len > 0, "Expected PTR answer on oversized TXT (%d)", len);
	check_legacy_wire_sections(legacy_rsp, len, sizeof(question), 1U, 0U, false, NULL);

	/* Non-legacy query still returns -ENOSPC when TXT does not fit */
	len = dns_sd_handle_ptr_query_batch(NULL, recs, ARRAY_SIZE(recs), &addr, NULL,
					    legacy_rsp, 512U, false, NULL, false);
	zassert_equal(len, -ENOSPC, "Expected -ENOSPC for non-legacy oversized TXT (%d)", len);
}

/** Test @ref dns_sd_rec_match */
ZTEST(dns_sd, test_dns_sd_rec_match)
{
	DNS_SD_REGISTER_TCP_SERVICE(record,
				    "NGINX",
				    "_http",
				    "local",
				    DNS_SD_EMPTY_TXT,
				    CONST_PORT);

	static const struct dns_sd_rec filter_ok = {
		.instance = NULL,
		.service = "_http",
		.proto = "_tcp",
		.domain = NULL,
		.text = NULL,
		.text_size = 0,
		.port = NULL,
	};

	static const struct dns_sd_rec filter_nok = {
		.instance = NULL,
		.service = "_wtftp",
		.proto = "_udp",
		.domain = NULL,
		.text = NULL,
		.text_size = 0,
		.port = NULL,
	};

	zassert_equal(false, dns_sd_rec_match(NULL, NULL), "");
	zassert_equal(false, dns_sd_rec_match(NULL, &filter_ok), "");
	zassert_equal(false, dns_sd_rec_match(&record, NULL), "");
	zassert_equal(false, dns_sd_rec_match(&record, &filter_nok), "");
	zassert_equal(true, dns_sd_rec_match(&record, &filter_ok), "");
}

/** Test @ref setup_dst_addr */
ZTEST(dns_sd, test_setup_dst_addr)
{
	struct net_if *iface;
	struct net_sockaddr dst;
	net_socklen_t dst_len;
	net_socklen_t optlen;
	int ttl;

	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	zassert_not_null(iface, "Interface not available");

	/* IPv4 case */
	int v4;
	struct net_in_addr addr_v4_expect = { { { 224, 0, 0, 251 } } };

	memset(&dst, 0, sizeof(struct net_sockaddr));

	v4 = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(v4 >= 0, "Create IPv4 UDP context failed (%d)", -errno);

	zassert_equal(0, setup_dst_addr(v4, NET_AF_INET, NULL, 0, &dst, &dst_len), "");

	optlen = sizeof(int);
	(void)zsock_getsockopt(v4, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_TTL, &ttl, &optlen);

	zassert_equal(255, ttl, "TTL invalid (%d vs %d)", 255, ttl);
	zassert_true(net_ipv4_addr_cmp(&addr_v4_expect,
				       &net_sin(&dst)->sin_addr), "");
	zassert_equal(8, dst_len, "");

	(void)zsock_close(v4);

#if defined(CONFIG_NET_IPV6)
	/* IPv6 case */
	int v6;
	struct net_in6_addr addr_v6_expect = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0,
						   0, 0, 0, 0, 0, 0, 0, 0xfb } } };

	memset(&dst, 0, sizeof(struct net_sockaddr));

	v6 = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(v6 >= 0, "Create IPv6 UDP context failed (%d)", -errno);

	zassert_equal(0, setup_dst_addr(v6, NET_AF_INET6, NULL, 0, &dst, &dst_len), "");

	optlen = sizeof(int);
	(void)zsock_getsockopt(v6, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_HOPS, &ttl, &optlen);

	zassert_equal(255, ttl, "Hoplimit invalid (%d vs %d)", 255, ttl);
	zassert_true(net_ipv6_addr_cmp(&addr_v6_expect,
				       &net_sin6(&dst)->sin6_addr), "");
	zassert_equal(24, dst_len, "");

	(void)zsock_close(v6);
#endif

	/* Unknown family case */

	int xx;

	xx = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(xx >= 0, "Create IPV4 udp socket failed");

	zassert_equal(-EPFNOSUPPORT,
		      setup_dst_addr(xx, NET_AF_PACKET, NULL, 0, &dst, &dst_len), "");
}

/** test for @ref dns_sd_is_service_type_enumeration */
ZTEST(dns_sd, test_is_service_type_enumeration)
{
	static const struct dns_sd_rec filter_ok = {
		.instance = "_services",
		.service = "_dns-sd",
		.proto = "_udp",
		/* TODO: support additional service domains */
		.domain = "local",
		.text = dns_sd_empty_txt,
		.text_size = sizeof(dns_sd_empty_txt),
		.port = &dns_sd_port_zero,
	};

	zassert_true(dns_sd_is_service_type_enumeration(&filter_ok), "");

	static const struct dns_sd_rec filter_nok = {
		/* not a service_type_enumeration */
		.instance = "_serv1c3s",   .service = "_dns-sd",
		.proto = "_udp",	   .domain = "local",
		.text = dns_sd_empty_txt,  .text_size = sizeof(dns_sd_empty_txt),
		.port = &dns_sd_port_zero,
	};

	zassert_false(dns_sd_is_service_type_enumeration(&filter_nok), "");
}

ZTEST(dns_sd, test_extract_service_type_enumeration)
{
	static const char name[] = "_services._dns-sd._udp.local";

	struct dns_sd_rec record;
	char instance[DNS_SD_INSTANCE_MAX_SIZE + 1];
	char service[DNS_SD_SERVICE_MAX_SIZE + 1];
	char proto[DNS_SD_PROTO_SIZE + 1];
	char domain[DNS_SD_DOMAIN_MAX_SIZE + 1];
	char *label[4];
	size_t size[] = {
		ARRAY_SIZE(instance),
		ARRAY_SIZE(service),
		ARRAY_SIZE(proto),
		ARRAY_SIZE(domain),
	};
	size_t n = ARRAY_SIZE(label);

	BUILD_ASSERT(ARRAY_SIZE(label) == ARRAY_SIZE(size), "");

	/*
	 * work around for bug in compliance scripts which say that the array
	 * should be static const (incorrect)
	 */
	label[0] = instance;
	label[1] = service;
	label[2] = proto;
	label[3] = domain;

	zassert_equal(strlen(name),
		      dns_sd_query_extract(name, strlen(name), &record, label, size, &n),
		      "failed to extract service type enumeration");

	zassert_true(dns_sd_is_service_type_enumeration(&record), "");
}

/* Buffers are all sized DNS_SD_DOMAIN_MAX_SIZE + 1 (rather than named per field,
 * e.g. a tight DNS_SD_PROTO_SIZE-sized buffer) because which field lands in which
 * label[] slot depends on the label *count*, not any fixed field-to-slot mapping --
 * see mdns_responder.c's send_sd_response(), which sizes its own third buffer the
 * same oversized way for exactly this reason. Shared by every test_extract_name_*
 * case below that doesn't need a deliberately mis-sized buffer of its own.
 */
static int extract_name(const char *name, struct dns_sd_rec *record, size_t *n)
{
	static char buf[4][DNS_SD_DOMAIN_MAX_SIZE + 1];
	char *label[4] = {buf[0], buf[1], buf[2], buf[3]};
	size_t size[] = {sizeof(buf[0]), sizeof(buf[1]), sizeof(buf[2]), sizeof(buf[3])};

	*n = ARRAY_SIZE(label);
	return dns_sd_query_extract(name, strlen(name), record, label, size, n);
}

ZTEST(dns_sd, test_extract_name_basic)
{
	static const char name[] = "_zephyr._tcp.local";

	struct dns_sd_rec record;
	size_t n;

	zassert_equal(strlen(name), extract_name(name, &record, &n),
		      "failed to extract 3-label name");
	zassert_equal(3, n, "wrong label count");
	zassert_str_equal("_zephyr", record.service, "");
	zassert_str_equal("_tcp", record.proto, "");
	zassert_str_equal("local", record.domain, "");
}

ZTEST(dns_sd, test_extract_name_with_instance)
{
	static const char name[] = "Zephyr 42._zephyr._tcp.local";

	struct dns_sd_rec record;
	size_t n;

	zassert_equal(strlen(name), extract_name(name, &record, &n),
		      "failed to extract 4-label name");
	zassert_equal(4, n, "wrong label count");
	zassert_str_equal("Zephyr 42", record.instance, "");
	zassert_str_equal("_zephyr", record.service, "");
	zassert_str_equal("_tcp", record.proto, "");
	zassert_str_equal("local", record.domain, "");
}

ZTEST(dns_sd, test_extract_name_too_few_labels)
{
	static const char name[] = "local";

	struct dns_sd_rec record;
	size_t n;

	zassert_equal(-EINVAL, extract_name(name, &record, &n),
		      "single-label name should be rejected");
}

/* A 5-label name must be rejected as unsupported even when the caller supplies
 * enough buffer capacity to hold all 5 labels, and even when the first 4
 * labels alone would form a valid instance/service/proto/domain record.
 * dns_sd_validate_and_assign()'s DNS_SD_MAX_LABELS branch previously matched
 * on qlabels >= DNS_SD_MAX_LABELS, which silently accepted and truncated any
 * qlabels beyond 4 -- discarding the trailing "extra" label below and
 * returning success -- as long as label_capacity covered them. The chosen
 * name deliberately makes the first 4 labels individually valid so that this
 * test only passes on the count check itself, not on an incidental
 * validation failure elsewhere. Distinct from the ENOBUFS case below, which
 * only triggers when capacity is too small to reach validation at all.
 */
ZTEST(dns_sd, test_extract_name_too_many_labels_with_capacity)
{
	static const char name[] = "Zephyr 42._zephyr._tcp.local.extra";

	struct dns_sd_rec record;
	char buf[5][DNS_SD_DOMAIN_MAX_SIZE + 1];
	char *label[5] = {buf[0], buf[1], buf[2], buf[3], buf[4]};
	size_t size[] = {sizeof(buf[0]), sizeof(buf[1]), sizeof(buf[2]), sizeof(buf[3]),
			 sizeof(buf[4])};
	size_t n = ARRAY_SIZE(label);

	zassert_equal(-EINVAL,
		      dns_sd_query_extract(name, strlen(name), &record, label, size, &n),
		      "5-label name should be rejected even with enough buffer capacity");
}

/* Consecutive dots (empty label) must be rejected, not silently skipped -- an
 * empty label is not a valid DNS name segment.
 */
ZTEST(dns_sd, test_extract_name_empty_label)
{
	static const char name[] = "_zephyr..local";

	struct dns_sd_rec record;
	size_t n;

	zassert_equal(-EINVAL, extract_name(name, &record, &n),
		      "empty label (consecutive dots) should be rejected");
}

ZTEST(dns_sd, test_extract_name_enobufs_too_many_labels)
{
	static const char name[] = "sub._sub._zephyr._tcp.local";

	struct dns_sd_rec record;
	/* Only room for DNS_SD_MAX_LABELS (4); this name has 5 labels. */
	char buf[DNS_SD_MAX_LABELS][DNS_SD_DOMAIN_MAX_SIZE + 1];
	char *label[DNS_SD_MAX_LABELS] = {buf[0], buf[1], buf[2], buf[3]};
	size_t size[] = {sizeof(buf[0]), sizeof(buf[1]), sizeof(buf[2]), sizeof(buf[3])};
	size_t n = ARRAY_SIZE(label);

	zassert_equal(-ENOBUFS,
		      dns_sd_query_extract(name, strlen(name), &record, label, size, &n),
		      "too many labels for the buffer count should be rejected");
}

/* A 3-label name goes through dns_sd_validate_and_assign()'s DNS_SD_MIN_LABELS
 * branch, which writes the first segment ("_zephyr") into label[0]. Shrink just
 * that slot so the label doesn't fit, while leaving the other two slots (which
 * hold "_tcp" and "local") comfortably sized, so a failure here can only be
 * attributed to the first slot's bounds check.
 */
ZTEST(dns_sd, test_extract_name_enobufs_label_too_long)
{
	static const char name[] = "_zephyr._tcp.local";

	struct dns_sd_rec record;
	/* "_zephyr" is 7 chars; a 7-byte buffer has no room for the NUL. */
	char buf0[7];
	char buf1[DNS_SD_DOMAIN_MAX_SIZE + 1];
	char buf2[DNS_SD_DOMAIN_MAX_SIZE + 1];
	char buf3[DNS_SD_DOMAIN_MAX_SIZE + 1];
	char *label[4] = {buf0, buf1, buf2, buf3};
	size_t size[] = {sizeof(buf0), sizeof(buf1), sizeof(buf2), sizeof(buf3)};
	size_t n = ARRAY_SIZE(label);

	zassert_equal(-ENOBUFS,
		      dns_sd_query_extract(name, strlen(name), &record, label, size, &n),
		      "label that doesn't fit its buffer should be rejected");
}

ZTEST(dns_sd, test_wildcard_comparison)
{
	size_t n_matches = 0;
	size_t n_records = 0;
	struct dns_sd_rec filter;

	dns_sd_create_wildcard_filter(&filter);

	DNS_SD_FOREACH(record) {
		if (!rec_is_valid(record)) {
			continue;
		}

		++n_records;
	}

	DNS_SD_FOREACH(record) {
		if (!rec_is_valid(record)) {
			continue;
		}

		if (dns_sd_rec_match(record, &filter)) {
			++n_matches;
		}
	}

	zassert_true(n_records > 0, "there must be > 0 records");
	zassert_equal(n_matches, n_records, "wildcard filter does not match "
		"all records: n_records: %zu n_matches: %zu", n_records, n_matches);
}

ZTEST_SUITE(dns_sd, NULL, NULL, NULL, NULL, NULL);
