/*
 * Copyright (c) 2026 Siemens AG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/net/coap.h>
#include <zephyr/net/coap_link_format.h>
#include <zephyr/net/coap_service.h>
#include <zephyr/net/coap_edhoc.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#include <edhoc.h>
#include <edhoc_internal.h>
#include <edhoc/int_encode_decode.h>
#include <mbedtls/pk.h>
#include <oscore.h>
#include <psa/crypto.h>
#include <zcbor_encode.h>

#include "coap_edhoc.h"
#include "coap_edhoc_transport.h"
#include "coap_oscore_internal.h"
#include "edhoc_test_creds.h"

#define COAP_BUF_SIZE 128
#define SHORT_TIMEOUT 500

static atomic_t edhoc_encode_error_result;

enum err __real_edhoc_error_encode(enum err reason, const struct byte_array *suites_r,
				   struct byte_array *err_msg);

enum err __wrap_edhoc_error_encode(enum err reason, const struct byte_array *suites_r,
				   struct byte_array *err_msg)
{
	enum err result = (enum err)atomic_get(&edhoc_encode_error_result);

	if (result != ok) {
		return result;
	}

	return __real_edhoc_error_encode(reason, suites_r, err_msg);
}

static uint16_t edhoc_oscore_service_port = 56839;

static const char *const edhoc_oscore_path[] = {"test", NULL};
static const uint8_t edhoc_oscore_response[] = "edhoc oscore";
static struct coap_oscore_context *edhoc_test_oscore_ctx;

static int edhoc_oscore_get(struct coap_resource *resource, struct coap_packet *request,
			    struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t buf[COAP_BUF_SIZE];
	struct coap_packet response;
	int ret;

	if (request->oscore_ctx == NULL || edhoc_test_oscore_ctx != NULL ||
	    coap_oscore_context_inc_refcount(request->oscore_ctx) != 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	edhoc_test_oscore_ctx = request->oscore_ctx;
	ret = coap_ack_init(&response, request, buf, sizeof(buf), COAP_RESPONSE_CODE_CONTENT);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}
	ret = coap_packet_append_payload_marker(&response);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}
	ret = coap_packet_append_payload(&response, edhoc_oscore_response,
					 sizeof(edhoc_oscore_response) - 1U);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}
	ret = coap_resource_send(resource, &response, addr, addr_len, NULL);
	return ret < 0 ? COAP_RESPONSE_CODE_INTERNAL_ERROR : 0;
}

/* The built-in EDHOC transport is served only by OSCORE-enabled services. */
COAP_SERVICE_DEFINE_OSCORE(edhoc_oscore_service, NULL, &edhoc_oscore_service_port, 0, true);

/* clang-format off */
COAP_RESOURCE_DEFINE(edhoc_oscore_resource, edhoc_oscore_service,
			{
				.path = edhoc_oscore_path,
				.get = edhoc_oscore_get,
			}
);
/* clang-format on */

static struct net_sockaddr_in6 loopback_dst(uint16_t port)
{
	struct net_sockaddr_in6 dst = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01}}},
		.sin6_port = net_htons(port),
	};

	return dst;
}

static int client_socket(void)
{
	return zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
}

static int send_plain(int sock, const struct net_sockaddr_in6 *dst, const struct coap_packet *req)
{
	int ret = zsock_sendto(sock, req->data, req->offset, 0, (const struct net_sockaddr *)dst,
			       sizeof(*dst));

	return ret < 0 ? -errno : 0;
}

static int recv_reply(int sock, int timeout_ms, uint8_t *buf, size_t buf_len)
{
	struct zsock_pollfd pfd = {.fd = sock, .events = ZSOCK_POLLIN};
	int ret;

	ret = zsock_poll(&pfd, 1, timeout_ms);
	if (ret <= 0) {
		return -ETIMEDOUT;
	}

	ret = zsock_recvfrom(sock, buf, buf_len, 0, NULL, NULL);
	return ret < 0 ? -errno : ret;
}

static uint16_t edhoc_plain_service_port = 56840;
static const char *const edhoc_plain_path[] = {"plain", NULL};

COAP_SERVICE_DEFINE(edhoc_plain_service, NULL, &edhoc_plain_service_port, 0);

/* clang-format off */
COAP_RESOURCE_DEFINE(edhoc_plain_resource, edhoc_plain_service,
			{
				.path = edhoc_plain_path,
			}
);
/* clang-format on */

static uint16_t edhoc_discovery_service_port = 56842;

COAP_SERVICE_DEFINE_OSCORE(edhoc_discovery_service, NULL, &edhoc_discovery_service_port, 0,
			   false);

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
static uint16_t edhoc_dtls_service_port = 56843;
static const sec_tag_t edhoc_dtls_tags[] = {1};

COAPS_SERVICE_DEFINE_OSCORE(edhoc_dtls_service, NULL, &edhoc_dtls_service_port, 0,
			    edhoc_dtls_tags, ARRAY_SIZE(edhoc_dtls_tags), false);
#endif

static int edhoc_discover(const struct coap_service *service, bool network, const char *query,
			  char *out, size_t out_len)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t rspbuf[COAP_BUF_SIZE];
	uint8_t etag[4];
	struct coap_packet req;
	struct coap_packet rsp;
	const uint8_t *payload;
	uint16_t payload_len;
	size_t written = 0U;
	int block = 0;
	int sock = -1;
	bool more;

	if (network) {
		zassert_ok(coap_service_start(service));
		sock = client_socket();
		zassert_true(sock >= 0);
	}

	do {
		int ret;

		zassert_ok(coap_packet_init(&req, reqbuf, sizeof(reqbuf), COAP_VERSION_1,
					    COAP_TYPE_CON, 0U, NULL, COAP_METHOD_GET, 0x1234));
		zassert_ok(coap_packet_set_path(&req, "/.well-known/core"));
		if (query != NULL) {
			zassert_ok(coap_packet_append_option(&req, COAP_OPTION_URI_QUERY, query,
							     strlen(query)));
		}
		if (IS_ENABLED(CONFIG_COAP_WELL_KNOWN_BLOCK_WISE)) {
			zassert_ok(coap_append_option_int(&req, COAP_OPTION_BLOCK2,
							  (block << 4) | COAP_BLOCK_16));
		}

		if (network) {
			struct net_sockaddr_in6 dst = loopback_dst(*service->port);

			zassert_ok(send_plain(sock, &dst, &req));
			ret = recv_reply(sock, SHORT_TIMEOUT, rspbuf, sizeof(rspbuf));
			zassert_true(ret > 0, "No discovery response (%d)", ret);
			zassert_ok(coap_packet_parse(&rsp, rspbuf, ret, NULL, 0));
		} else {
			ret = coap_well_known_core_get_len(service->res_begin,
					COAP_SERVICE_RESOURCE_COUNT(service), &req, &rsp,
					rspbuf, sizeof(rspbuf));
			zassert_ok(ret);
			zassert_ok(coap_packet_parse(&rsp, rspbuf, rsp.offset, NULL, 0));
		}

		zassert_equal(coap_header_get_code(&rsp), COAP_RESPONSE_CODE_CONTENT);
		if (IS_ENABLED(CONFIG_COAP_WELL_KNOWN_BLOCK_WISE) &&
		    IS_ENABLED(CONFIG_SYS_HASH_FUNC32)) {
			struct coap_option option;

			zassert_equal(coap_find_options(&rsp, COAP_OPTION_ETAG, &option, 1U), 1);
			zassert_equal(option.len, sizeof(etag));
			if (block == 0) {
				memcpy(etag, option.value, sizeof(etag));
			} else {
				zassert_mem_equal(etag, option.value, sizeof(etag));
			}
		}
		payload = coap_packet_get_payload(&rsp, &payload_len);
		zassert_true(written + payload_len < out_len);
		if (payload_len > 0U) {
			zassert_not_null(payload);
			memcpy(out + written, payload, payload_len);
		}
		written += payload_len;
		more = false;
		if (IS_ENABLED(CONFIG_COAP_WELL_KNOWN_BLOCK_WISE)) {
			ret = coap_get_option_int(&rsp, COAP_OPTION_BLOCK2);
			zassert_true(ret >= 0);
			zassert_equal(GET_BLOCK_NUM(ret), block);
			more = GET_MORE(ret);
			block++;
			zassert_true(block < 16);
		}
	} while (more);

	if (network) {
		zassert_ok(zsock_close(sock));
		zassert_ok(coap_service_stop(service));
	}
	out[written] = '\0';

	return 0;
}

/* RFC 9668 Section 6: an OSCORE-enabled service lists the built-in EDHOC
 * resource in /.well-known/core and it takes part in query filtering. Services
 * without OSCORE do not have it.
 */
ZTEST(coap_edhoc, test_edhoc_well_known_core_link)
{
	char out[COAP_BUF_SIZE];

	zassert_true(coap_edhoc_transport_is_served(&edhoc_oscore_service));
	zassert_false(coap_edhoc_transport_is_served(&edhoc_plain_service));

	zassert_ok(edhoc_discover(&edhoc_oscore_service, false, NULL, out, sizeof(out)));
	zassert_str_equal(out, "</test>,</.well-known/edhoc>;rt=core.edhoc;ed-r");

	zassert_ok(edhoc_discover(&edhoc_oscore_service, false, "rt=core.edhoc", out, sizeof(out)));
	zassert_str_equal(out, "</.well-known/edhoc>;rt=core.edhoc;ed-r");

	zassert_ok(edhoc_discover(&edhoc_plain_service, false, NULL, out, sizeof(out)));
	zassert_str_equal(out, "</plain>");

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	zassert_true(coap_edhoc_transport_is_served(&edhoc_dtls_service));
	zassert_ok(edhoc_discover(&edhoc_dtls_service, false, NULL, out, sizeof(out)));
	zassert_str_equal(out, "</.well-known/edhoc>;rt=core.edhoc;ed-r");
#endif
}

ZTEST(coap_edhoc, test_edhoc_server_discovery)
{
	char out[COAP_BUF_SIZE];

	zassert_ok(edhoc_discover(&edhoc_discovery_service, true, "rt=core.edhoc", out,
				  sizeof(out)));
	zassert_str_equal(out, "</.well-known/edhoc>;rt=core.edhoc;ed-r");
}

/* A service without OSCORE cannot use an EDHOC-derived context, so it does not
 * serve the built-in transport and answers like for any unknown resource.
 */
ZTEST(coap_edhoc, test_edhoc_not_served_without_oscore)
{
	static const uint8_t payload[] = {0xF5, 0x03};
	struct net_sockaddr_in6 dst = loopback_dst(edhoc_plain_service_port);
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	struct coap_packet req;
	struct coap_packet rsp;
	int sock;
	int ret;

	zassert_ok(coap_packet_init(&req, reqbuf, sizeof(reqbuf), COAP_VERSION_1, COAP_TYPE_CON,
				    0U, NULL, COAP_METHOD_POST, coap_next_id()));
	zassert_ok(coap_packet_set_path(&req, "/.well-known/edhoc"));
	zassert_ok(coap_append_option_int(&req, COAP_OPTION_CONTENT_FORMAT,
					  COAP_CONTENT_FORMAT_APP_CID_EDHOC_CBOR_SEQ));
	zassert_ok(coap_packet_append_payload_marker(&req));
	zassert_ok(coap_packet_append_payload(&req, payload, sizeof(payload)));

	zassert_ok(coap_service_start(&edhoc_plain_service));
	sock = client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	zassert_ok(send_plain(sock, &dst, &req));
	ret = recv_reply(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "No reply to EDHOC request (%d)", ret);
	zassert_ok(coap_packet_parse(&rsp, recvbuf, ret, NULL, 0));
	zassert_equal(coap_header_get_code(&rsp), COAP_RESPONSE_CODE_NOT_FOUND);

	zassert_ok(zsock_close(sock));
	zassert_ok(coap_service_stop(&edhoc_plain_service));
}

/* message_1 with METHOD 3, SUITES_I 2, a 32-byte G_X and C_I -24. */
#define EDHOC_TEST_MSG1_HEAD                                                                       \
	0x03, 0x02, 0x58, 0x20, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,  \
	0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,  \
	0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x37

/* POST an EDHOC request and check the response code and EDHOC error message. */
static void edhoc_expect_error_with_formats(const uint8_t *payload, size_t payload_len,
					    const uint8_t *expected, size_t expected_len,
					    const uint16_t *formats, size_t format_count,
					    uint8_t expected_code)
{
	struct net_sockaddr_in6 dst = loopback_dst(edhoc_oscore_service_port);
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	struct coap_packet req;
	struct coap_packet rsp;
	const uint8_t *rsp_payload;
	uint16_t rsp_payload_len;
	int sock;
	int ret;

	zassert_ok(coap_packet_init(&req, reqbuf, sizeof(reqbuf), COAP_VERSION_1, COAP_TYPE_CON,
				    0U, NULL, COAP_METHOD_POST, coap_next_id()));
	zassert_ok(coap_packet_set_path(&req, "/.well-known/edhoc"));
	for (size_t i = 0; i < format_count; i++) {
		zassert_ok(coap_append_option_int(&req, COAP_OPTION_CONTENT_FORMAT, formats[i]));
	}
	zassert_ok(coap_packet_append_payload_marker(&req));
	zassert_ok(coap_packet_append_payload(&req, payload, payload_len));

	zassert_ok(coap_service_start(&edhoc_oscore_service));
	sock = client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	zassert_ok(send_plain(sock, &dst, &req));
	ret = recv_reply(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "No reply to message_1 (%d)", ret);
	zassert_ok(coap_packet_parse(&rsp, recvbuf, ret, NULL, 0));

	zassert_equal(coap_header_get_code(&rsp), expected_code);
	zassert_equal(coap_get_option_int(&rsp, COAP_OPTION_CONTENT_FORMAT),
		      COAP_CONTENT_FORMAT_APP_EDHOC_CBOR_SEQ);
	rsp_payload = coap_packet_get_payload(&rsp, &rsp_payload_len);
	zassert_equal(rsp_payload_len, expected_len);
	zassert_mem_equal(rsp_payload, expected, expected_len);

	zassert_ok(zsock_close(sock));
	zassert_ok(coap_service_stop(&edhoc_oscore_service));
}

static void edhoc_expect_error(const uint8_t *payload, size_t payload_len,
			       const uint8_t *expected, size_t expected_len)
{
	static const uint16_t format = COAP_CONTENT_FORMAT_APP_CID_EDHOC_CBOR_SEQ;

	edhoc_expect_error_with_formats(payload, payload_len, expected, expected_len, &format, 1U,
					COAP_RESPONSE_CODE_BAD_REQUEST);
}

ZTEST(coap_edhoc, test_edhoc_request_content_format)
{
	static const uint8_t payload[] = {0x37};
	static const uint16_t valid[] = {
		COAP_CONTENT_FORMAT_APP_CID_EDHOC_CBOR_SEQ,
		COAP_CONTENT_FORMAT_APP_CID_EDHOC_CBOR_SEQ,
	};
	static const uint16_t invalid[] = {COAP_CONTENT_FORMAT_APP_EDHOC_CBOR_SEQ};
	static const struct {
		const uint16_t *formats;
		size_t count;
		const char *error;
	} cases[] = {
		{ NULL, 0U, "missing Content-Format" },
		{ invalid, ARRAY_SIZE(invalid), "invalid Content-Format" },
		{ valid, ARRAY_SIZE(valid), "duplicate Content-Format" },
	};
	uint8_t expected[COAP_BUF_SIZE];

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		size_t expected_len = sizeof(expected);

		zassert_ok(coap_edhoc_encode_error(1, cases[i].error, expected, &expected_len));
		edhoc_expect_error_with_formats(payload, sizeof(payload), expected, expected_len,
						cases[i].formats, cases[i].count,
						COAP_RESPONSE_CODE_BAD_REQUEST);
	}
}

ZTEST(coap_edhoc, test_edhoc_message_3_connection_identifier)
{
	static const struct {
		uint8_t payload[18];
		size_t len;
		const char *error;
	} cases[] = {
		{ {0x17}, 1U, "unknown session" },
		{ {0x20}, 1U, "unknown session" },
		{ {0x37}, 1U, "unknown session" },
		{ {0x40}, 1U, "unknown session" },
		{ {0x42, 0xa0, 0xa1}, 3U, "unknown session" },
		{ {0x58, 0x02, 0xa0, 0xa1}, 4U, "malformed C_R" },
		{ {0x50}, 17U, "unknown session" },
		{ {0x18, 0x00}, 2U, "malformed C_R" },
		{ {0x38, 0x00}, 2U, "malformed C_R" },
		{ {0x41}, 1U, "malformed C_R" },
		{ {0x58}, 1U, "malformed C_R" },
		{ {0x59, 0x00, 0x01, 0x80}, 4U, "malformed C_R" },
		{ {0x5f}, 1U, "malformed C_R" },
		{ {0x60}, 1U, "malformed C_R" },
		{ {0x51}, 18U, "malformed C_R" },
	};
	uint8_t expected[COAP_BUF_SIZE];

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		size_t expected_len = sizeof(expected);

		zassert_ok(coap_edhoc_encode_error(1, cases[i].error, expected, &expected_len));
		edhoc_expect_error(cases[i].payload, cases[i].len, expected, expected_len);
	}
}

/* A message_1 with a critical EAD item gets an EDHOC error instead of message_2. */
ZTEST(coap_edhoc, test_edhoc_msg1_critical_ead_rejected)
{
	static const uint8_t payload[] = {0xF5, EDHOC_TEST_MSG1_HEAD, 0x24, 0x41, 0x01};
	uint8_t expected[COAP_BUF_SIZE];
	size_t expected_len = sizeof(expected);

	zassert_ok(coap_edhoc_encode_error(1, "unsupported critical EAD", expected,
					   &expected_len));
	edhoc_expect_error(payload, sizeof(payload), expected, expected_len);
}

/* An unsupported selected suite is answered with ERR_CODE 2 and SUITES_R. */
ZTEST(coap_edhoc, test_edhoc_msg1_wrong_suite_rejected)
{
	/* EDHOC_TEST_MSG1_HEAD with SUITES_I 0 instead of 2. */
	static uint8_t payload[] = {0xF5, EDHOC_TEST_MSG1_HEAD};
	static const uint8_t expected[] = {0x02, 0x82, 0x02, 0x03};

	payload[2] = 0x00;
	edhoc_expect_error(payload, sizeof(payload), expected, sizeof(expected));
}

ZTEST(coap_edhoc, test_edhoc_suite_error_encoding_failure)
{
	uint8_t payload[] = {0xF5, EDHOC_TEST_MSG1_HEAD};
	static const uint16_t format = COAP_CONTENT_FORMAT_APP_CID_EDHOC_CBOR_SEQ;
	static const enum err failures[] = {buffer_to_small, wrong_parameter};
	uint8_t expected[COAP_BUF_SIZE];
	size_t expected_len = sizeof(expected);

	payload[2] = 0x00;
	zassert_ok(coap_edhoc_encode_error(1, "internal error", expected, &expected_len));
	for (size_t i = 0; i < ARRAY_SIZE(failures); i++) {
		atomic_set(&edhoc_encode_error_result, failures[i]);
		edhoc_expect_error_with_formats(payload, sizeof(payload), expected, expected_len,
						&format, 1U, COAP_RESPONSE_CODE_INTERNAL_ERROR);
	}
	atomic_clear(&edhoc_encode_error_result);
}

#define EDHOC_TEST_TAG_R 1
#define EDHOC_TEST_TAG_I 2

static void edhoc_test_creds_add(const uint8_t *key_r, size_t key_r_len)
{
	static const struct coap_edhoc_sec_tag_config cfg = {
		.responder_sec_tag = EDHOC_TEST_TAG_R,
		.initiator_sec_tag = EDHOC_TEST_TAG_I,
	};

	zassert_ok(tls_credential_add(EDHOC_TEST_TAG_R, TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
				      edhoc_test_cert_r, sizeof(edhoc_test_cert_r)));
	zassert_ok(tls_credential_add(EDHOC_TEST_TAG_R, TLS_CREDENTIAL_PRIVATE_KEY, key_r,
				      key_r_len));
	zassert_ok(tls_credential_add(EDHOC_TEST_TAG_I, TLS_CREDENTIAL_CA_CERTIFICATE,
				      edhoc_test_cert_i, sizeof(edhoc_test_cert_i)));
	zassert_ok(coap_edhoc_set_sec_tag_config(&cfg));
}

/* The static Diffie-Hellman keys are taken from the P-256 certificates and the
 * PKCS#8 private key, and each certificate is wrapped in a CBOR bstr as CRED_x.
 */
ZTEST(coap_edhoc, test_edhoc_credentials_from_sec_tag)
{
	struct coap_edhoc_credentials creds;

	edhoc_test_creds_add(edhoc_test_key_r, sizeof(edhoc_test_key_r));
	zassert_ok(coap_edhoc_acquire_credentials(&creds));

	zassert_equal(creds.g_r_len, sizeof(edhoc_test_g_r));
	zassert_mem_equal(creds.g_r, edhoc_test_g_r, sizeof(edhoc_test_g_r));
	zassert_equal(creds.r_len, sizeof(edhoc_test_r));
	zassert_mem_equal(creds.r, edhoc_test_r, sizeof(edhoc_test_r));
	zassert_equal(creds.g_i_len, sizeof(edhoc_test_g_i));
	zassert_mem_equal(creds.g_i, edhoc_test_g_i, sizeof(edhoc_test_g_i));

	/* bstr header 0x59 and a 2-byte length for certificates of 256 bytes or more. */
	zassert_equal(creds.cred_r_len, 3U + sizeof(edhoc_test_cert_r));
	zassert_equal(creds.cred_r[0], 0x59U);
	zassert_mem_equal(creds.cred_r + 3, edhoc_test_cert_r, sizeof(edhoc_test_cert_r));
}

/* A responder private key that does not belong to the responder certificate
 * is rejected.
 */
ZTEST(coap_edhoc, test_edhoc_credentials_key_mismatch)
{
	struct coap_edhoc_credentials creds;

	edhoc_test_creds_add(edhoc_test_key_i, sizeof(edhoc_test_key_i));
	zassert_equal(coap_edhoc_acquire_credentials(&creds), -EINVAL);
}

static void edhoc_exchange(int sock, const struct net_sockaddr_in6 *dst, const uint8_t *payload,
			   size_t payload_len, uint8_t *recvbuf, size_t recvbuf_len,
			   struct coap_packet *rsp)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	struct coap_packet req;
	int ret;

	zassert_ok(coap_packet_init(&req, reqbuf, sizeof(reqbuf), COAP_VERSION_1, COAP_TYPE_CON,
				    0U, NULL, COAP_METHOD_POST, coap_next_id()));
	zassert_ok(coap_packet_set_path(&req, "/.well-known/edhoc"));
	zassert_ok(coap_append_option_int(&req, COAP_OPTION_CONTENT_FORMAT,
					  COAP_CONTENT_FORMAT_APP_CID_EDHOC_CBOR_SEQ));
	zassert_ok(coap_packet_append_payload_marker(&req));
	zassert_ok(coap_packet_append_payload(&req, payload, payload_len));
	zassert_ok(send_plain(sock, dst, &req));

	ret = recv_reply(sock, SHORT_TIMEOUT, recvbuf, recvbuf_len);
	zassert_true(ret > 0, "No EDHOC response (%d)", ret);
	zassert_ok(coap_packet_parse(rsp, recvbuf, ret, NULL, 0));
	zassert_equal(coap_header_get_code(rsp), COAP_RESPONSE_CODE_CHANGED);
	zassert_equal(coap_get_option_int(rsp, COAP_OPTION_CONTENT_FORMAT),
		      COAP_CONTENT_FORMAT_APP_EDHOC_CBOR_SEQ);
}

ZTEST(coap_edhoc, test_edhoc_establishes_oscore_context)
{
	enum {
		OSCORE_MASTER_SECRET_SIZE = 16,
		OSCORE_MASTER_SALT_SIZE = 8,
	};
	static struct runtime_context rc;
	static struct context oscore_client;
	uint8_t suite = SUITE_2;
	uint8_t c_i[] = {0x37}; /* CBOR encoding of -24 */
	uint8_t c_r_buf[C_R_SIZE];
	uint8_t g_x_buf[G_X_SIZE];
	uint8_t x_buf[P_256_PRIV_KEY_SIZE];
	uint8_t i_buf[P_256_PRIV_KEY_SIZE];
	uint8_t prk_out_buf[PRK_SIZE];
	uint8_t prk_exp_buf[PRK_SIZE];
	uint8_t master_secret_buf[OSCORE_MASTER_SECRET_SIZE];
	uint8_t master_salt_buf[OSCORE_MASTER_SALT_SIZE];
	uint8_t payload[COAP_BUF_SIZE];
	uint8_t recvbuf[CONFIG_COAP_SERVER_MESSAGE_SIZE];
	uint8_t plain[COAP_BUF_SIZE];
	uint8_t protected[COAP_BUF_SIZE];
	uint8_t token[] = {0x12, 0x34};
	uint32_t protected_len = sizeof(protected);
	uint32_t plain_len = sizeof(plain);
	uint16_t rsp_payload_len;
	size_t payload_len;
	size_t i_len;
	const uint8_t *rsp_payload;
	struct net_sockaddr_in6 dst = loopback_dst(edhoc_oscore_service_port);
	struct coap_edhoc_credentials creds;
	struct byte_array c_r = {.ptr = c_r_buf, .len = sizeof(c_r_buf)};
	struct byte_array prk_out = {.ptr = prk_out_buf, .len = sizeof(prk_out_buf)};
	struct byte_array prk_exp = {.ptr = prk_exp_buf, .len = sizeof(prk_exp_buf)};
	struct byte_array master_secret = {
		.ptr = master_secret_buf, .len = sizeof(master_secret_buf)};
	struct byte_array master_salt = {.ptr = master_salt_buf, .len = sizeof(master_salt_buf)};
	struct edhoc_initiator_context initiator = {0};
	struct other_party_cred responder = {0};
	struct cred_array responders = {.ptr = &responder, .len = 1};
	struct coap_packet req;
	struct coap_packet rsp;
	struct coap_packet inner;
	mbedtls_pk_context pk;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
	int sock;
	int ret;

	edhoc_test_creds_add(edhoc_test_key_r, sizeof(edhoc_test_key_r));
	zassert_ok(coap_edhoc_acquire_credentials(&creds));
	zassert_equal(psa_crypto_init(), PSA_SUCCESS);
	mbedtls_pk_init(&pk);
	zassert_ok(mbedtls_pk_parse_key(&pk, edhoc_test_key_i, sizeof(edhoc_test_key_i), NULL, 0));
	zassert_ok(mbedtls_pk_get_psa_attributes(&pk, PSA_KEY_USAGE_DERIVE, &attr));
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
	zassert_ok(mbedtls_pk_import_into_psa(&pk, &attr, &key_id));
	mbedtls_pk_free(&pk);
	psa_reset_key_attributes(&attr);
	zassert_equal(psa_export_key(key_id, i_buf, sizeof(i_buf), &i_len), PSA_SUCCESS);
	zassert_equal(i_len, sizeof(i_buf));
	zassert_equal(psa_destroy_key(key_id), PSA_SUCCESS);

	initiator.method = INITIATOR_SDHK_RESPONDER_SDHK;
	initiator.suites_i = (struct byte_array){.ptr = &suite, .len = sizeof(suite)};
	initiator.c_i = (struct byte_array){.ptr = c_i, .len = sizeof(c_i)};
	initiator.g_x = (struct byte_array){.ptr = g_x_buf, .len = sizeof(g_x_buf)};
	initiator.x = (struct byte_array){.ptr = x_buf, .len = sizeof(x_buf)};
	initiator.i = (struct byte_array){.ptr = i_buf, .len = sizeof(i_buf)};
	initiator.id_cred_i = (struct byte_array){
		.ptr = (uint8_t *)creds.id_cred_i, .len = creds.id_cred_i_len};
	initiator.cred_i = (struct byte_array){
		.ptr = (uint8_t *)creds.cred_i, .len = creds.cred_i_len};
	responder.id_cred = (struct byte_array){
		.ptr = (uint8_t *)creds.id_cred_r, .len = creds.id_cred_r_len};
	responder.cred = (struct byte_array){
		.ptr = (uint8_t *)creds.cred_r, .len = creds.cred_r_len};
	responder.g = (struct byte_array){.ptr = (uint8_t *)creds.g_r, .len = creds.g_r_len};

	zassert_equal(ephemeral_dh_key_gen(P256, 0, &initiator.x, &initiator.g_x), ok);
	memset(&rc, 0, sizeof(rc));
	runtime_context_init(&rc);
	zassert_equal(msg1_gen(&initiator, &rc), ok);
	{
		ZCBOR_STATE_E(zs, 0, payload, sizeof(payload), 1);

		zassert_true(zcbor_bool_put(zs, true));
		payload_len = (size_t)(zs->payload - payload);
	}
	zassert_true(rc.msg.len <= sizeof(payload) - payload_len);
	memcpy(payload + payload_len, rc.msg.ptr, rc.msg.len);
	payload_len += rc.msg.len;

	zassert_ok(coap_service_start(&edhoc_oscore_service));
	sock = client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);
	edhoc_exchange(sock, &dst, payload, payload_len, recvbuf, sizeof(recvbuf), &rsp);
	rsp_payload = coap_packet_get_payload(&rsp, &rsp_payload_len);
	zassert_not_null(rsp_payload);
	zassert_true(rsp_payload_len <= sizeof(rc.msg_buf));
	memcpy(rc.msg_buf, rsp_payload, rsp_payload_len);
	rc.msg.len = rsp_payload_len;
	ret = msg3_gen(&initiator, &rc, &responders, &c_r, &prk_out);
	zassert_equal(ret, ok, "message_2 authentication failed (%d)", ret);
	if (c_x_is_encoded_int(&c_r)) {
		memcpy(payload, c_r.ptr, c_r.len);
		payload_len = c_r.len;
	} else {
		ZCBOR_STATE_E(zs, 0, payload, sizeof(payload), 1);
		struct zcbor_string id = {.value = c_r.ptr, .len = c_r.len};

		zassert_true(zcbor_bstr_encode(zs, &id));
		payload_len = (size_t)(zs->payload - payload);
	}
	zassert_true(rc.msg.len <= sizeof(payload) - payload_len);
	memcpy(payload + payload_len, rc.msg.ptr, rc.msg.len);
	payload_len += rc.msg.len;
	edhoc_exchange(sock, &dst, payload, payload_len, recvbuf, sizeof(recvbuf), &rsp);
	(void)coap_packet_get_payload(&rsp, &rsp_payload_len);
	zassert_equal(rsp_payload_len, 0U);

	zassert_equal(prk_out2exporter(SHA_256, &prk_out, &prk_exp), ok);
	zassert_equal(edhoc_exporter(SHA_256, OSCORE_MASTER_SECRET, &prk_exp, &master_secret), ok);
	zassert_equal(edhoc_exporter(SHA_256, OSCORE_MASTER_SALT, &prk_exp, &master_salt), ok);
	{
		struct oscore_init_params params = {
			.master_secret = master_secret,
			.master_salt = master_salt,
			.sender_id = c_r,
			.recipient_id = initiator.c_i,
			.aead_alg = OSCORE_AES_CCM_16_64_128,
			.hkdf = OSCORE_SHA_256,
			.fresh_master_secret_salt = true,
		};

		zassert_equal(oscore_context_init(&params, &oscore_client), ok);
	}

	zassert_ok(coap_packet_init(&req, plain, sizeof(plain), COAP_VERSION_1, COAP_TYPE_CON,
				    sizeof(token), token, COAP_METHOD_GET, coap_next_id()));
	zassert_ok(coap_packet_set_path(&req, "/test"));
	zassert_equal(coap2oscore(req.data, req.offset, protected, &protected_len, &oscore_client),
		      ok);
	ret = zsock_sendto(sock, protected, protected_len, 0, (const struct net_sockaddr *)&dst,
			   sizeof(dst));
	zassert_equal(ret, protected_len);
	ret = recv_reply(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "No OSCORE response (%d)", ret);
	zassert_ok(coap_packet_parse(&rsp, recvbuf, ret, NULL, 0));
	zassert_true(coap_oscore_msg_has_oscore(&rsp));
	zassert_equal(oscore2coap(recvbuf, rsp.offset, plain, &plain_len, &oscore_client), ok);
	zassert_ok(coap_packet_parse(&inner, plain, plain_len, NULL, 0));
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT);
	rsp_payload = coap_packet_get_payload(&inner, &rsp_payload_len);
	zassert_not_null(rsp_payload);
	zassert_equal(rsp_payload_len, sizeof(edhoc_oscore_response) - 1U);
	zassert_mem_equal(rsp_payload, edhoc_oscore_response, rsp_payload_len);

	zassert_ok(zsock_close(sock));
	zassert_ok(coap_service_stop(&edhoc_oscore_service));
	zassert_not_null(edhoc_test_oscore_ctx);
	zassert_ok(coap_oscore_context_dec_refcount(edhoc_test_oscore_ctx));
	zassert_ok(coap_oscore_context_remove(edhoc_test_oscore_ctx));
	edhoc_test_oscore_ctx = NULL;
	zassert_equal(oscore_context_deinit(&oscore_client), ok);
	memset(&rc, 0, sizeof(rc));
}

static void edhoc_test_after(void *fixture)
{
	ARG_UNUSED(fixture);

	atomic_clear(&edhoc_encode_error_result);
	(void)coap_edhoc_set_sec_tag_config(NULL);
	(void)tls_credential_delete(EDHOC_TEST_TAG_R, TLS_CREDENTIAL_PUBLIC_CERTIFICATE);
	(void)tls_credential_delete(EDHOC_TEST_TAG_R, TLS_CREDENTIAL_PRIVATE_KEY);
	(void)tls_credential_delete(EDHOC_TEST_TAG_I, TLS_CREDENTIAL_CA_CERTIFICATE);
}

ZTEST_SUITE(coap_edhoc, NULL, NULL, NULL, edhoc_test_after, NULL);
