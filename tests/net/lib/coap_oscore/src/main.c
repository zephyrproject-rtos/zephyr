/*
 * Copyright (c) 2026 Martin Schröder <info@swedishembedded.com>
 * Copyright (c) 2026 Siemens AG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, LOG_LEVEL_DBG);

#include <errno.h>
#include <zephyr/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/printk.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/net/coap.h>
#include <zephyr/net/coap_service.h>
#include <zephyr/net/socket.h>

#include <zephyr/ztest.h>

#include "net_private.h"

#include "coap_oscore_internal.h"

#define COAP_BUF_SIZE      128
#define SHORT_TIMEOUT      500
#define LONG_TIMEOUT       2000
#define COAP_OSCORE_OPTION 9

#if defined(CONFIG_COAP_OSCORE)

#include <oscore.h>
#include "oscore/nvm.h"
#if defined(CONFIG_SETTINGS)
#include <zephyr/settings/settings.h>
#endif

/*
 * Shared OSCORE test infrastructure.
 *
 * The key material below is shared by every end-to-end test; each test derives a
 * fresh client and server context from it so sender sequence numbers start from
 * zero. A second, non-OSCORE-required ("mixed") service exercises the code paths
 * that differ between required and mixed services.
 *
 * Server contexts are added to the CoAP OSCORE pool; the simulated client is an
 * external peer and drives uoscore (coap2oscore/oscore2coap) directly.
 */

static const uint8_t oscore_master_secret[] = {
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
	0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10,
};
static const uint8_t oscore_alt_master_secret[] = {
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
	0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x11,
};
static const uint8_t oscore_master_salt[] = {
	0x9E, 0x7C, 0xA9, 0x22, 0x23, 0x78, 0x63, 0x40,
};
static const uint8_t oscore_client_id[] = {0x01};
static const uint8_t oscore_server_id[] = {0x02};
static const uint8_t oscore_shared_id_context[] = {0xA0, 0xA1, 0xA2};
/* A second client/server identity pair for the multi-client tests. Distinct
 * Sender/Recipient IDs derive independent keys, so each client's traffic is only
 * decryptable with its own context (RFC 8613 Section 3.2).
 */
static const uint8_t oscore_client_b_id[] = {0x03};
static const uint8_t oscore_server_b_id[] = {0x04};

static const uint8_t oscore_notify_payload[] = "notify-payload";
static const uint8_t oscore_deferred_payload[] = "deferred-response";
static const uint8_t oscore_mixed_payload[] = "mixed-response";
static const uint8_t oscore_secure_payload[] = "encrypted-response";

/* Simulated client's uoscore context, reused across tests to avoid large stacks. */
static struct context oscore_client_uctx;
/* Second simulated client, used by the multi-client tests. */
static struct context oscore_client_b_uctx;

static int oscore_make_server_ctx_detailed(const uint8_t *sender_id, size_t sender_id_len,
					   const uint8_t *recipient_id, size_t recipient_id_len,
					   bool fresh, struct coap_oscore_context **ctx)
{
	struct coap_oscore_init_params params = {
		.master_secret = oscore_master_secret,
		.master_secret_len = sizeof(oscore_master_secret),
		.sender_id = sender_id,
		.sender_id_len = sender_id_len,
		.recipient_id = recipient_id,
		.recipient_id_len = recipient_id_len,
		.master_salt = oscore_master_salt,
		.master_salt_len = sizeof(oscore_master_salt),
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = fresh,
	};

	return coap_oscore_context_add(&params, ctx);
}

static int oscore_make_server_ctx(const uint8_t *sender_id, size_t sender_id_len,
				  const uint8_t *recipient_id, size_t recipient_id_len,
				  struct coap_oscore_context **ctx)
{
	return oscore_make_server_ctx_detailed(sender_id, sender_id_len, recipient_id,
					       recipient_id_len, true, ctx);
}

/* Initialize the simulated client directly through uoscore (external peer). */
static int oscore_make_client_ctx(const uint8_t *sender_id, size_t sender_id_len,
				  const uint8_t *recipient_id, size_t recipient_id_len, bool fresh,
				  struct context *ctx)
{
	struct oscore_init_params params = {
		.master_secret = {.len = sizeof(oscore_master_secret),
				  .ptr = (uint8_t *)oscore_master_secret},
		.sender_id = {.len = sender_id_len, .ptr = (uint8_t *)sender_id},
		.recipient_id = {.len = recipient_id_len, .ptr = (uint8_t *)recipient_id},
		.id_context = {.len = 0, .ptr = NULL},
		.master_salt = {.len = sizeof(oscore_master_salt),
				.ptr = (uint8_t *)oscore_master_salt},
		.aead_alg = OSCORE_AES_CCM_16_64_128,
		.hkdf = OSCORE_SHA_256,
		.fresh_master_secret_salt = fresh,
	};

	return oscore_context_init(&params, ctx) == ok ? 0 : -EINVAL;
}

static net_socklen_t oscore_addr_len(const struct net_sockaddr *addr)
{
	return addr->sa_family == NET_AF_INET ? sizeof(struct net_sockaddr_in)
					      : sizeof(struct net_sockaddr_in6);
}

static struct net_sockaddr_in6 oscore_loopback_dst(uint16_t port)
{
	struct net_sockaddr_in6 dst = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01}}},
		.sin6_port = net_htons(port),
	};

	return dst;
}

static int oscore_client_socket(void)
{
	return zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
}

/* Build a plaintext CoAP request with an optional URI-Path and Observe option. */
static int oscore_build_request(struct coap_packet *req, uint8_t *buf, size_t buf_len, uint8_t type,
				uint8_t code, const uint8_t *token, uint8_t tkl, uint16_t id,
				const char *uri, int observe)
{
	int ret;

	ret = coap_packet_init(req, buf, buf_len, COAP_VERSION_1, type, tkl, token, code, id);
	if (ret < 0) {
		return ret;
	}

	if (observe >= 0) {
		ret = coap_append_option_int(req, COAP_OPTION_OBSERVE, observe);
		if (ret < 0) {
			return ret;
		}
	}

	if (uri != NULL) {
		ret = coap_packet_append_option(req, COAP_OPTION_URI_PATH, (const uint8_t *)uri,
						strlen(uri));
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static int oscore_send_protected(int sock, struct context *ctx, const struct net_sockaddr_in6 *dst,
				 const struct coap_packet *req)
{
	uint8_t protected[COAP_BUF_SIZE];
	uint32_t protected_len = sizeof(protected);
	int ret;

	if (coap2oscore(req->data, req->offset, protected, &protected_len, ctx) != ok) {
		return -EBADMSG;
	}

	ret = zsock_sendto(sock, protected, protected_len, 0, (const struct net_sockaddr *)dst,
			   sizeof(*dst));
	return ret < 0 ? -errno : 0;
}

static int oscore_send_plain(int sock, const struct net_sockaddr_in6 *dst,
			     const struct coap_packet *req)
{
	int ret = zsock_sendto(sock, req->data, req->offset, 0, (const struct net_sockaddr *)dst,
			       sizeof(*dst));

	return ret < 0 ? -errno : 0;
}

static int oscore_recv(int sock, int timeout_ms, uint8_t *buf, size_t buf_len)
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

/* Receive, parse and OSCORE-verify a response, returning the decrypted inner packet. */
static int oscore_recv_verify(int sock, int timeout_ms, struct context *ctx, uint8_t *inner_buf,
			      uint32_t *inner_len, struct coap_packet *inner)
{
	uint8_t recv_buf[COAP_BUF_SIZE];
	struct coap_packet outer;
	int len;
	int ret;

	len = oscore_recv(sock, timeout_ms, recv_buf, sizeof(recv_buf));
	if (len < 0) {
		return len;
	}

	ret = coap_packet_parse(&outer, recv_buf, len, NULL, 0);
	if (ret < 0) {
		return ret;
	}

	if (!coap_oscore_msg_has_oscore(&outer)) {
		return -ENOMSG;
	}

	if (oscore2coap(recv_buf, outer.offset, inner_buf, inner_len, ctx) != ok) {
		return -EBADMSG;
	}

	return coap_packet_parse(inner, inner_buf, *inner_len, NULL, 0);
}

/* Verify captured OSCORE bytes with a specific client context, without consuming
 * the socket. Used to prove per-client isolation: a response protected for one
 * client must not decrypt with another client's context.
 */
static int oscore_verify_raw(const uint8_t *raw, int raw_len, struct context *ctx,
			     uint8_t *inner_buf, uint32_t *inner_len, struct coap_packet *inner)
{
	uint8_t recv_buf[COAP_BUF_SIZE];
	struct coap_packet outer;
	int ret;

	if (raw_len <= 0 || raw_len > (int)sizeof(recv_buf)) {
		return -EINVAL;
	}

	memcpy(recv_buf, raw, raw_len);

	ret = coap_packet_parse(&outer, recv_buf, raw_len, NULL, 0);
	if (ret < 0) {
		return ret;
	}

	if (!coap_oscore_msg_has_oscore(&outer)) {
		return -ENOMSG;
	}

	if (oscore2coap(recv_buf, outer.offset, inner_buf, inner_len, ctx) != ok) {
		return -EBADMSG;
	}

	return coap_packet_parse(inner, inner_buf, *inner_len, NULL, 0);
}

/* Secure (OSCORE-required) service*/
static uint16_t oscore_secure_service_port = 56839;
static struct coap_oscore_context *oscore_secure_service_ctx;

static int oscore_secure_get(struct coap_resource *resource, struct coap_packet *request,
			     struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t data[COAP_BUF_SIZE];
	struct coap_packet response;
	uint8_t tkl;
	int ret;

	ARG_UNUSED(resource);

	tkl = coap_header_get_token(request, token);

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, COAP_TYPE_ACK, tkl,
			       token, COAP_RESPONSE_CODE_CONTENT, coap_header_get_id(request));
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_packet_append_payload_marker(&response);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_packet_append_payload(&response, oscore_secure_payload,
					 sizeof(oscore_secure_payload) - 1);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_resource_send(resource, &response, addr, addr_len, NULL);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	return 0;
}

/* An elective option number without an assignment. */
#define OSCORE_TEST_UNASSIGNED_OPTION 65000U

/* Options of the last request to the "opts" resource. */
static struct {
	bool valid;
	int if_match;
	int uri_host;
	int uri_path;
	int uri_query;
	int proxy_scheme;
	int unassigned;
} oscore_seen_options;

static int oscore_options_get(struct coap_resource *resource, struct coap_packet *request,
			      struct net_sockaddr *addr, net_socklen_t addr_len)
{
	struct coap_option options[2];

	oscore_seen_options.if_match =
		coap_find_options(request, COAP_OPTION_IF_MATCH, options, ARRAY_SIZE(options));
	oscore_seen_options.uri_host =
		coap_find_options(request, COAP_OPTION_URI_HOST, options, ARRAY_SIZE(options));
	oscore_seen_options.uri_path =
		coap_find_options(request, COAP_OPTION_URI_PATH, options, ARRAY_SIZE(options));
	oscore_seen_options.uri_query =
		coap_find_options(request, COAP_OPTION_URI_QUERY, options, ARRAY_SIZE(options));
	oscore_seen_options.proxy_scheme =
		coap_find_options(request, COAP_OPTION_PROXY_SCHEME, options, ARRAY_SIZE(options));
	oscore_seen_options.unassigned =
		coap_find_options(request, OSCORE_TEST_UNASSIGNED_OPTION, options,
				  ARRAY_SIZE(options));
	oscore_seen_options.valid = true;

	return oscore_secure_get(resource, request, addr, addr_len);
}

/* Mixed (non-OSCORE-required) service. */
static uint16_t oscore_mixed_service_port = 56840;
static struct coap_oscore_context *oscore_mixed_service_ctx;

/* State captured by the separate-response handler for a later (deferred) reply. */
struct oscore_saved_request {
	struct net_sockaddr_storage addr;
	net_socklen_t addr_len;
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl;
	uint16_t id;
	bool valid;
};

static struct oscore_saved_request oscore_deferred;

/* Observe: register/deregister and answer with an initial notification. */
static int oscore_observe_get(struct coap_resource *resource, struct coap_packet *request,
			      struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t data[COAP_BUF_SIZE];
	struct coap_packet response;
	bool registered = false;
	uint8_t tkl;
	int observe;
	int ret;

	observe = coap_get_option_int(request, COAP_OPTION_OBSERVE);
	if (observe == 0 || observe == 1) {
		ret = coap_resource_parse_observe(resource, request, addr);
		registered = (observe == 0) && (ret == 0);
	}

	tkl = coap_header_get_token(request, token);

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, COAP_TYPE_ACK, tkl,
			       token, COAP_RESPONSE_CODE_CONTENT, coap_header_get_id(request));
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	if (registered) {
		ret = coap_append_option_int(&response, COAP_OPTION_OBSERVE, resource->age);
		if (ret < 0) {
			return COAP_RESPONSE_CODE_INTERNAL_ERROR;
		}
	}

	ret = coap_packet_append_payload_marker(&response);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_packet_append_payload(&response, oscore_notify_payload,
					 sizeof(oscore_notify_payload) - 1);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_resource_send(resource, &response, addr, addr_len, NULL);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	return 0;
}

static void oscore_observe_notify(struct coap_resource *resource, struct coap_observer *observer)
{
	uint8_t data[COAP_BUF_SIZE];
	struct coap_packet response;
	int ret;

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, COAP_TYPE_NON_CON,
			       observer->tkl, observer->token, COAP_RESPONSE_CODE_CONTENT,
			       coap_next_id());
	if (ret < 0) {
		return;
	}

	ret = coap_append_option_int(&response, COAP_OPTION_OBSERVE, resource->age);
	if (ret < 0) {
		return;
	}

	ret = coap_packet_append_payload_marker(&response);
	if (ret < 0) {
		return;
	}

	ret = coap_packet_append_payload(&response, oscore_notify_payload,
					 sizeof(oscore_notify_payload) - 1);
	if (ret < 0) {
		return;
	}

	(void)coap_resource_send(resource, &response, net_sad(&observer->addr),
				 oscore_addr_len(net_sad(&observer->addr)), NULL);
}

/* Separate response: acknowledge now (empty ACK), answer later. */
static int oscore_separate_get(struct coap_resource *resource, struct coap_packet *request,
			       struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t data[COAP_BUF_SIZE];
	struct coap_packet ack;
	int ret;

	oscore_deferred.tkl = coap_header_get_token(request, oscore_deferred.token);
	oscore_deferred.id = coap_header_get_id(request);
	memcpy(&oscore_deferred.addr, addr, addr_len);
	oscore_deferred.addr_len = addr_len;
	oscore_deferred.valid = true;

	/* RFC 7252 Section 5.2.2: empty ACK now, separate response later. */
	ret = coap_ack_init(&ack, request, data, sizeof(data), 0);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_resource_send(resource, &ack, addr, addr_len, NULL);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	return 0;
}

/* Send the deferred (separate) response from outside the request handler. */
static int oscore_send_deferred(struct coap_resource *resource, uint8_t type,
				const struct coap_transmission_parameters *params)
{
	uint8_t data[COAP_BUF_SIZE];
	struct coap_packet response;
	int ret;

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, type,
			       oscore_deferred.tkl, oscore_deferred.token,
			       COAP_RESPONSE_CODE_CONTENT, coap_next_id());
	if (ret < 0) {
		return ret;
	}

	ret = coap_packet_append_payload_marker(&response);
	if (ret < 0) {
		return ret;
	}

	ret = coap_packet_append_payload(&response, oscore_deferred_payload,
					 sizeof(oscore_deferred_payload) - 1);
	if (ret < 0) {
		return ret;
	}

	return coap_resource_send(resource, &response, net_sad(&oscore_deferred.addr),
				  oscore_deferred.addr_len, params);
}

static int oscore_send_deferred_response(struct coap_resource *resource)
{
	return oscore_send_deferred(resource, COAP_TYPE_NON_CON, NULL);
}

/* Synchronous (piggybacked) response used by the mixed-service tests. */
static int oscore_mixed_get(struct coap_resource *resource, struct coap_packet *request,
			    struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t data[COAP_BUF_SIZE];
	struct coap_packet response;
	uint8_t tkl;
	int ret;

	tkl = coap_header_get_token(request, token);

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, COAP_TYPE_ACK, tkl,
			       token, COAP_RESPONSE_CODE_CONTENT, coap_header_get_id(request));
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_packet_append_payload_marker(&response);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_packet_append_payload(&response, oscore_mixed_payload,
					 sizeof(oscore_mixed_payload) - 1);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_resource_send(resource, &response, addr, addr_len, NULL);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	return 0;
}

/* What the "ctx" handler saw. */
static struct coap_oscore_context *oscore_seen_ctx;
static int oscore_seen_requests;

static int oscore_ctx_get(struct coap_resource *resource, struct coap_packet *request,
			  struct net_sockaddr *addr, net_socklen_t addr_len)
{
	oscore_seen_ctx = request->oscore_ctx;
	oscore_seen_requests++;

	return oscore_mixed_get(resource, request, addr, addr_len);
}

static int oscore_denied_get(struct coap_resource *resource, struct coap_packet *request,
			     struct net_sockaddr *addr, net_socklen_t addr_len)
{
	return -EACCES;
}

COAP_SERVICE_DEFINE_OSCORE(oscore_secure_service, NULL, &oscore_secure_service_port, 0, true);

COAP_SERVICE_DEFINE_OSCORE(oscore_mixed_service, NULL, &oscore_mixed_service_port, 0, false);

static const char *const oscore_observe_path[] = {"observe", NULL};
static const char *const oscore_separate_path[] = {"separate", NULL};
static const char *const oscore_e2e_path[] = {"e2e", NULL};
static const char *const oscore_options_path[] = { "opts", NULL };
static const char *const oscore_mixed_get_path[] = {"mixed", NULL};
static const char *const oscore_mixed_observe_path[] = {"mobserve", NULL};
static const char *const oscore_separate_mixed_path[] = {"separatem", NULL};
static const char *const oscore_ctx_path[] = {"ctx", NULL};
static const char *const oscore_protected_path[] = {"protected", NULL};
static const char *const oscore_denied_path[] = {"denied", NULL};
static const char *const oscore_separate_protected_path[] = {"separatep", NULL};

/* clang-format off */
COAP_RESOURCE_DEFINE(oscore_e2e_resource, oscore_secure_service,
			{
				.path = oscore_e2e_path,
				.get = oscore_secure_get,
			}
);

COAP_RESOURCE_DEFINE(oscore_options_resource, oscore_secure_service,
			{
				.path = oscore_options_path,
				.get = oscore_options_get,
			}
);

COAP_RESOURCE_DEFINE(oscore_observe_resource, oscore_secure_service,
			{
				.path = oscore_observe_path,
				.get = oscore_observe_get,
				.notify = oscore_observe_notify,
			}
);

COAP_RESOURCE_DEFINE(oscore_separate_resource, oscore_secure_service,
			{
				.path = oscore_separate_path,
				.get = oscore_separate_get,
			}
);

COAP_RESOURCE_DEFINE(oscore_mixed_resource, oscore_mixed_service,
			{
				.path = oscore_mixed_get_path,
				.get = oscore_mixed_get,
			}
);

COAP_RESOURCE_DEFINE(oscore_mixed_observe_resource, oscore_mixed_service,
			{
				.path = oscore_mixed_observe_path,
				.get = oscore_observe_get,
				.notify = oscore_observe_notify,
			}
);

COAP_RESOURCE_DEFINE(oscore_separate_mixed_resource, oscore_mixed_service,
			{
				.path = oscore_separate_mixed_path,
				.get = oscore_separate_get,
			}
);

COAP_RESOURCE_DEFINE(oscore_ctx_resource, oscore_mixed_service,
			{
				.path = oscore_ctx_path,
				.get = oscore_ctx_get,
			}
);

/* On the mixed service, but only for OSCORE requests. */
COAP_RESOURCE_DEFINE(oscore_protected_resource, oscore_mixed_service,
			{
				.path = oscore_protected_path,
				.get = oscore_ctx_get,
				.oscore_required = true,
			}
);

COAP_RESOURCE_DEFINE(oscore_denied_resource, oscore_mixed_service,
			{
				.path = oscore_denied_path,
				.get = oscore_denied_get,
			}
);

COAP_RESOURCE_DEFINE(oscore_separate_protected_resource, oscore_mixed_service,
			{
				.path = oscore_separate_protected_path,
				.get = oscore_separate_get,
				.oscore_required = true,
			}
);
/* clang-format on */

/*
 * nvm_read_ssn()/nvm_write_ssn() are declared in oscore/nvm.h behind
 * OSCORE_NVM_SUPPORT, which is only defined when building the uoscore library.
 * Re-declare them here so the test can seed and inspect the persisted SSN.
 */
enum err nvm_write_ssn(const struct nvm_key_t *nvm_key, uint64_t ssn);
enum err nvm_read_ssn(const struct nvm_key_t *nvm_key, uint64_t *ssn);

/* Test OSCORE option number is correctly defined */
ZTEST(coap_oscore, test_oscore_option_number)
{
	/* RFC 8613 Section 2: OSCORE option number is 9 */
	zassert_equal(COAP_OPTION_OSCORE, 9, "OSCORE option number must be 9");
}

/* Test OSCORE malformed message validation (RFC 8613 Section 2) */
ZTEST(coap_oscore, test_oscore_malformed_validation)
{
	struct coap_packet cpkt;
	uint8_t buf[COAP_BUF_SIZE];
	int ret;

	/* RFC 8613 Section 2: OSCORE option without payload is malformed */
	ret = coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0, NULL,
			       COAP_METHOD_GET, coap_next_id());
	zassert_ok(ret, "Should init packet");

	/* Add OSCORE option (empty value is valid for the option itself) */
	ret = coap_packet_append_option(&cpkt, COAP_OPTION_OSCORE, NULL, 0);
	zassert_ok(ret, "Should append OSCORE option");

	/* Validate - should fail because no payload */
	ret = coap_oscore_validate_msg(&cpkt);
	zassert_equal(ret, -EBADMSG, "Should reject OSCORE without payload, got %d", ret);

	/* Now add a payload marker and payload */
	ret = coap_packet_append_payload_marker(&cpkt);
	zassert_ok(ret, "Should append payload marker");

	const uint8_t payload[] = "test";

	ret = coap_packet_append_payload(&cpkt, payload, sizeof(payload) - 1);
	zassert_ok(ret, "Should append payload");

	/* Now validation should pass */
	ret = coap_oscore_validate_msg(&cpkt);
	zassert_ok(ret, "Should accept OSCORE with payload, got %d", ret);
}

/* Test OSCORE message detection */
ZTEST(coap_oscore, test_oscore_message_detection)
{
	struct coap_packet cpkt;
	uint8_t buf[COAP_BUF_SIZE];
	int ret;
	bool has_oscore;

	/* Create message without OSCORE option */
	ret = coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0, NULL,
			       COAP_METHOD_GET, coap_next_id());
	zassert_ok(ret, "Should init packet");

	has_oscore = coap_oscore_msg_has_oscore(&cpkt);
	zassert_false(has_oscore, "Should not detect OSCORE option");

	/* Create message with OSCORE option */
	ret = coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0, NULL,
			       COAP_METHOD_GET, coap_next_id());
	zassert_ok(ret, "Should init packet");

	ret = coap_packet_append_option(&cpkt, COAP_OPTION_OSCORE, NULL, 0);
	zassert_ok(ret, "Should append OSCORE option");

	has_oscore = coap_oscore_msg_has_oscore(&cpkt);
	zassert_true(has_oscore, "Should detect OSCORE option");
}

ZTEST(coap_oscore, test_oscore_exchange_cache)
{
	struct coap_oscore_exchange cache[CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE];
	struct net_sockaddr_in6 addr1 = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1}}},
		.sin6_port = net_htons(5683),
	};
	struct net_sockaddr_in6 addr2 = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x2}}},
		.sin6_port = net_htons(5683),
	};
	uint8_t token1[] = {0x01, 0x02, 0x03, 0x04};
	uint8_t token2[] = {0x05, 0x06, 0x07, 0x08};
	struct coap_oscore_context *ctx;

	zassert_ok(oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					  oscore_client_id, sizeof(oscore_client_id), &ctx),
		   "Should create context");

	/* Initialize cache */
	memset(cache, 0, sizeof(cache));

	/* Test: Add entry to cache */
	int ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&addr1, sizeof(addr1),
					   token1, sizeof(token1), ctx);
	zassert_ok(ret, "Should add exchange entry");

	/* Test: Find the entry */
	struct coap_oscore_exchange *entry;

	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr1, sizeof(addr1),
					  token1, sizeof(token1));
	zassert_not_null(entry, "Should find exchange entry");
	zassert_equal(entry->tkl, sizeof(token1), "Token length should match");
	zassert_mem_equal(entry->token, token1, sizeof(token1), "Token should match");

	/* Active exchanges retain the context until their references are released. */
	zassert_equal(coap_oscore_context_remove(ctx), -EAGAIN,
		      "Context with active exchanges must not be removable");

	/* Test: Add another entry with different address */
	ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&addr2, sizeof(addr2), token2,
				       sizeof(token2), ctx);
	zassert_ok(ret, "Should add second exchange entry");

	/* Test: Find second entry */
	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr2, sizeof(addr2),
					  token2, sizeof(token2));
	zassert_not_null(entry, "Should find second exchange entry");

	/* Test: Update existing entry */
	ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&addr1, sizeof(addr1), token1,
				       sizeof(token1), ctx);
	zassert_ok(ret, "Should update exchange entry");

	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr1, sizeof(addr1),
					  token1, sizeof(token1));
	zassert_not_null(entry, "Should still find exchange entry");

	/* Test: Remove entry */
	coap_oscore_exchange_remove(cache, (struct net_sockaddr *)&addr1, sizeof(addr1), token1,
				    sizeof(token1));

	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr1, sizeof(addr1),
					  token1, sizeof(token1));
	zassert_is_null(entry, "Should not find removed entry");

	/* Test: Second entry should still exist */
	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr2, sizeof(addr2),
					  token2, sizeof(token2));
	zassert_not_null(entry, "Second entry should still exist");

	/* Release remaining reference and return the context to the pool. */
	coap_oscore_exchange_remove(cache, (struct net_sockaddr *)&addr2, sizeof(addr2), token2,
				    sizeof(token2));
	zassert_ok(coap_oscore_context_remove(ctx), "Should remove context");
}

ZTEST(coap_oscore, test_oscore_exchange_expiry)
{
	struct coap_oscore_exchange cache[CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE];
	struct net_sockaddr_in6 addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1}}},
		.sin6_port = net_htons(5683),
	};
	uint8_t token[] = {0x01, 0x02, 0x03, 0x04};
	int ret;
	struct coap_oscore_context *ctx;

	zassert_ok(oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					  oscore_client_id, sizeof(oscore_client_id), &ctx),
		   "Should create context");

	/* Initialize cache */
	memset(cache, 0, sizeof(cache));

	/* Add non-Observe exchange */
	ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&addr, sizeof(addr), token,
				       sizeof(token), ctx);
	zassert_ok(ret, "Should add exchange");

	/* Active exchanges retain the context until expiry/removal drops references. */
	zassert_equal(coap_oscore_context_remove(ctx), -EAGAIN,
		      "Context with an active exchange must not be removable");

	/* Entry should be found initially */
	struct coap_oscore_exchange *entry;

	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr, sizeof(addr), token,
					  sizeof(token));
	zassert_not_null(entry, "Should find fresh entry");

	/* Set timestamp to expired value */
	entry->timestamp = k_uptime_get() - CONFIG_COAP_OSCORE_EXCHANGE_LIFETIME_MS - 1000;

	/* Next find should detect expiry and clear the entry */
	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr, sizeof(addr), token,
					  sizeof(token));
	zassert_is_null(entry, "Expired entry should be cleared");

	/* Expiry released the reference; the context returns to the pool. */
	zassert_ok(coap_oscore_context_remove(ctx), "Should remove context");
}

ZTEST(coap_oscore, test_oscore_exchange_cache_eviction)
{
	struct coap_oscore_exchange cache[CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE];
	struct net_sockaddr_in6 addr_base = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}}},
		.sin6_port = net_htons(5683),
	};
	uint8_t token[] = {0x01, 0x02, 0x03, 0x04};
	int ret;
	struct coap_oscore_context *ctx;

	zassert(CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE >= 2,
		"Cache size must be at least 2 for eviction test");
	zassert(CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE < 0xFF,
		"Cache size must be less than 0xFF for eviction test");

	zassert_ok(oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					  oscore_client_id, sizeof(oscore_client_id), &ctx),
		   "Should create context");

	/* Initialize cache */
	memset(cache, 0, sizeof(cache));

	/* Fill the cache */
	for (int i = 0; i < CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE; i++) {
		struct net_sockaddr_in6 addr = addr_base;

		addr.sin6_addr.s6_addr[15] = i + 1;
		token[0] = i + 1;

		ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&addr, sizeof(addr),
					       token, sizeof(token), ctx);
		zassert_ok(ret, "Should add entry %d", i);

		/* Small delay to ensure different timestamps */
		k_msleep(1);
	}

	/* Verify cache is full */
	for (int i = 0; i < CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE; i++) {
		struct net_sockaddr_in6 addr = addr_base;

		addr.sin6_addr.s6_addr[15] = i + 1;
		token[0] = i + 1;

		struct coap_oscore_exchange *entry;

		entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr, sizeof(addr),
						  token, sizeof(token));
		zassert_not_null(entry, "Should find entry %d", i);
	}

	/* Add one more entry - should fail because the cache is full (no eviction). */
	struct net_sockaddr_in6 new_addr = addr_base;

	new_addr.sin6_addr.s6_addr[15] = 0xFF;
	token[0] = 0xFF;

	ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&new_addr, sizeof(new_addr),
				       token, sizeof(token), ctx);
	zassert_equal(ret, -ENOMEM, "Should prevent adding new entry when cache is full");

	/* Verify new entry does not exist */
	struct coap_oscore_exchange *entry;

	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&new_addr, sizeof(new_addr),
					  token, sizeof(token));
	zassert_is_null(entry, "New entry should not exist");

	/* Verify no entry was evicted */
	struct net_sockaddr_in6 first_addr = addr_base;

	first_addr.sin6_addr.s6_addr[15] = 1;
	token[0] = 1;

	/* Verify the cache */
	for (int i = 0; i < CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE; i++) {
		struct net_sockaddr_in6 addr = addr_base;

		addr.sin6_addr.s6_addr[15] = i + 1;
		token[0] = i + 1;

		entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr, sizeof(addr),
						  token, sizeof(token));
		zassert_not_null(entry, "No entry should have been evicted");
	}

	/* Drain all references so the context returns to the pool. */
	for (int i = 0; i < CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE; i++) {
		struct net_sockaddr_in6 addr = addr_base;

		addr.sin6_addr.s6_addr[15] = i + 1;
		token[0] = i + 1;

		coap_oscore_exchange_remove(cache, (struct net_sockaddr *)&addr, sizeof(addr),
					    token, sizeof(token));
	}
	zassert_ok(coap_oscore_context_remove(ctx), "Should remove context");
}

/* A secure service returns an OSCORE protected response. */
ZTEST(coap_oscore, test_oscore_e2e_response_encrypted)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	uint8_t token[] = {0x11, 0x22, 0x33, 0x44};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	const uint8_t *payload;
	uint16_t payload_len;
	int sock;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x2001, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);

	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_equal(ret, 0, "OSCORE response verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected inner response code");

	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_not_null(payload, "Missing decrypted payload");
	zassert_equal(payload_len, sizeof(oscore_secure_payload) - 1, "Unexpected payload length");
	zassert_mem_equal(payload, oscore_secure_payload, payload_len, "Unexpected payload");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* An end-to-end exchange using RFC 8613-legal key material outside the common
 * 16-byte Master Secret / 8-byte Master Salt case: a 32-byte Master Secret and an
 * absent (empty) Master Salt. Confirms the wrapper accepts variable/optional
 * lengths and that uoscore derives matching keys on both sides.
 */
ZTEST(coap_oscore, test_oscore_e2e_variable_key_lengths)
{
	static const uint8_t secret32[] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,
		0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
		0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F,
	};
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	uint8_t token[] = {0x55, 0x66, 0x77, 0x88};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	const uint8_t *payload;
	uint16_t payload_len;
	int sock;
	int ret;

	/* Server context: 32-byte secret, no Master Salt. */
	struct coap_oscore_init_params server_params = {
		.master_secret = secret32,
		.master_secret_len = sizeof(secret32),
		.sender_id = oscore_server_id,
		.sender_id_len = sizeof(oscore_server_id),
		.recipient_id = oscore_client_id,
		.recipient_id_len = sizeof(oscore_client_id),
		.master_salt = NULL,
		.master_salt_len = 0,
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = true,
	};

	ret = coap_oscore_context_add(&server_params, &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	/* Simulated client context derived from the same material. */
	struct oscore_init_params client_params = {
		.master_secret = {.len = sizeof(secret32), .ptr = (uint8_t *)secret32},
		.sender_id = {.len = sizeof(oscore_client_id), .ptr = (uint8_t *)oscore_client_id},
		.recipient_id = {.len = sizeof(oscore_server_id),
				 .ptr = (uint8_t *)oscore_server_id},
		.id_context = {.len = 0, .ptr = NULL},
		.master_salt = {.len = 0, .ptr = NULL},
		.aead_alg = OSCORE_AES_CCM_16_64_128,
		.hkdf = OSCORE_SHA_256,
		.fresh_master_secret_salt = true,
	};

	zassert_equal(oscore_context_init(&client_params, client_ctx), ok,
		      "Client context init failed");

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x2002, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);

	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_equal(ret, 0, "OSCORE response verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected inner response code");

	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_not_null(payload, "Missing decrypted payload");
	zassert_equal(payload_len, sizeof(oscore_secure_payload) - 1, "Unexpected payload length");
	zassert_mem_equal(payload, oscore_secure_payload, payload_len, "Unexpected payload");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* A required service must reject an unprotected request with a plaintext 4.01. */
ZTEST(coap_oscore, test_oscore_required_rejects_plaintext)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t token[] = {0x11, 0x22, 0x33, 0x44};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct coap_packet req;
	struct coap_packet rsp;
	int sock;
	int ret;

	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x2001, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);

	ret = oscore_send_plain(sock, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for response (%d)", ret);

	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse response (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp), "Error response must be plaintext");
	zassert_equal(coap_header_get_code(&rsp), COAP_RESPONSE_CODE_UNAUTHORIZED,
		      "Expected 4.01 Unauthorized, got %u", coap_header_get_code(&rsp));

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* Start the mixed service with one fresh context pair. */
static int oscore_mixed_start(struct context *client_ctx)
{
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_mixed_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_mixed_service);
	zassert_ok(ret, "Failed to start mixed service (%d)", ret);

	ret = oscore_client_socket();
	zassert_true(ret >= 0, "Failed to create socket (%d)", -errno);

	return ret;
}

static void oscore_mixed_stop(int sock)
{
	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_mixed_service), "Failed to stop mixed service");
	zassert_ok(coap_oscore_context_remove(oscore_mixed_service_ctx),
		   "Should remove server context");
	oscore_mixed_service_ctx = NULL;
}

/*
 * On a mixed service an OSCORE request gets an OSCORE-protected synchronous
 * response (decided from the request, not the exchange cache), while a plaintext
 * request to the same resource gets a plaintext response.
 */
ZTEST(coap_oscore, test_oscore_mixed_sync_and_plaintext)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	uint8_t token[] = {0xA1, 0xA2, 0xA3, 0xA4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	struct coap_packet rsp;
	const uint8_t *payload;
	uint16_t payload_len;
	int sock;
	int ret;

	sock = oscore_mixed_start(client_ctx);

	/* Phase 1: OSCORE request -> OSCORE-protected response. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x3001, "mixed", -1);
	zassert_ok(ret, "Failed to build OSCORE request (%d)", ret);

	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send OSCORE request (%d)", ret);

	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "OSCORE response verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected inner response code");
	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_not_null(payload, "Missing decrypted payload");
	zassert_equal(payload_len, sizeof(oscore_mixed_payload) - 1, "Unexpected payload length");
	zassert_mem_equal(payload, oscore_mixed_payload, payload_len, "Unexpected payload");

	/* Phase 2: plaintext request -> plaintext response. */
	token[0] = 0xB1;
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x3002, "mixed", -1);
	zassert_ok(ret, "Failed to build plaintext request (%d)", ret);

	ret = oscore_send_plain(sock, &dst, &req);
	zassert_ok(ret, "Failed to send plaintext request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for plaintext response (%d)", ret);

	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse plaintext response (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp),
		      "Plaintext request must get a plaintext response");
	zassert_equal(coap_header_get_code(&rsp), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected plaintext response code");

	oscore_mixed_stop(sock);
}

/*
 * An OSCORE observation must get OSCORE-protected notifications, both the initial
 * response and asynchronous ones triggered by coap_resource_notify(). After
 * deregistration no further notifications are produced.
 */
ZTEST(coap_oscore, test_oscore_observe_notifications_encrypted)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len;
	uint8_t token[] = {0xC1, 0xC2, 0xC3, 0xC4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	int sock;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	/* Register the observation. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x4001, "observe", 0);
	zassert_ok(ret, "Failed to build observe request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send observe request (%d)", ret);

	/* Initial notification must be OSCORE-protected. */
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Initial notification verify/parse failed (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Initial notification must carry the Observe option");

	/* Asynchronous notification must be OSCORE-protected. */
	ret = coap_resource_notify(&oscore_observe_resource);
	zassert_ok(ret, "coap_resource_notify failed (%d)", ret);

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Async notification verify/parse failed (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Async notification must carry the Observe option");

	/* Deregister and drain the final response. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x4002, "observe", 1);
	zassert_ok(ret, "Failed to build deregister request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send deregister request (%d)", ret);

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Deregister response verify/parse failed (%d)", ret);

	/* No further notifications once the observation is gone. */
	ret = coap_resource_notify(&oscore_observe_resource);
	zassert_ok(ret, "coap_resource_notify after deregister failed (%d)", ret);
	ret = oscore_recv(sock, SHORT_TIMEOUT, innerbuf, sizeof(innerbuf));
	zassert_equal(ret, -ETIMEDOUT, "No notification expected after deregister (%d)", ret);

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/*
 * A plaintext observer registered on a mixed service must get plaintext
 * notifications: observer->oscore_ctx gates the protection.
 */
ZTEST(coap_oscore, test_oscore_observe_plaintext_not_encrypted)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t token[] = {0xD1, 0xD2, 0xD3, 0xD4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	struct coap_packet req;
	struct coap_packet rsp;
	int sock;
	int ret;

	sock = oscore_mixed_start(&oscore_client_uctx);

	/* Register a plaintext observation. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x5001, "mobserve", 0);
	zassert_ok(ret, "Failed to build observe request (%d)", ret);
	ret = oscore_send_plain(sock, &dst, &req);
	zassert_ok(ret, "Failed to send observe request (%d)", ret);

	/* Initial notification must be plaintext. */
	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for initial notification (%d)", ret);
	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse initial notification (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp),
		      "Plaintext observer must get a plaintext initial notification");

	/* Asynchronous notification must also be plaintext. */
	ret = coap_resource_notify(&oscore_mixed_observe_resource);
	zassert_ok(ret, "coap_resource_notify failed (%d)", ret);
	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for async notification (%d)", ret);
	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse async notification (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp),
		      "Plaintext observer must get plaintext notifications");

	/* Deregister and drain the final response. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x5002, "mobserve", 1);
	zassert_ok(ret, "Failed to build deregister request (%d)", ret);
	ret = oscore_send_plain(sock, &dst, &req);
	zassert_ok(ret, "Failed to send deregister request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for deregister response (%d)", ret);
	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse deregister response (%d)", ret);

	oscore_mixed_stop(sock);
}

/* Send a protected GET to the mixed service and return the decrypted response. */
static void oscore_mixed_get_protected(int sock, struct context *client_ctx, uint8_t token0,
				       uint16_t id, const char *uri, int observe, uint8_t *innerbuf,
				       size_t innerbuf_len, struct coap_packet *inner)
{
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	uint8_t token[] = {token0, 0xE2, 0xE3, 0xE4};
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint32_t inner_len = innerbuf_len;
	struct coap_packet req;
	int ret;

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), id, uri, observe);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, inner);
	zassert_ok(ret, "Response to %s is not OSCORE protected (%d)", uri, ret);
}

/*
 * A protected registration that adds no observer gets a protected response, and
 * the response ends the exchange.
 */
ZTEST(coap_oscore, test_oscore_observe_without_observer_protected)
{
	struct context *client_ctx = &oscore_client_uctx;
	uint8_t innerbuf[COAP_BUF_SIZE];
	struct coap_packet inner;
	const uint8_t *payload;
	uint16_t payload_len;
	int sock = oscore_mixed_start(client_ctx);

	/* A resource that is not observable, more often than the cache has entries. */
	for (int i = 0; i <= CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE; i++) {
		oscore_mixed_get_protected(sock, client_ctx, i, 0x5100 + i, "mixed", 0, innerbuf,
					   sizeof(innerbuf), &inner);
		zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
			      "Unexpected response code to request %d", i);
		zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) < 0,
			     "No Observe option expected");
		payload = coap_packet_get_payload(&inner, &payload_len);
		zassert_equal(payload_len, sizeof(oscore_mixed_payload) - 1,
			      "Unexpected payload length");
		zassert_mem_equal(payload, oscore_mixed_payload, payload_len, "Unexpected payload");
	}

	/* A response the server generates itself. */
	oscore_mixed_get_protected(sock, client_ctx, 0x80, 0x5180, "nope", 0, innerbuf,
				   sizeof(innerbuf), &inner);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_NOT_FOUND,
		      "Unexpected response code");

	oscore_mixed_stop(sock);
}

/* The same on a service that requires OSCORE. */
ZTEST(coap_oscore, test_oscore_observe_without_observer_required)
{
	static const struct {
		const char *uri;
		uint8_t code;
	} requests[] = {
		/* A resource that is not observable. */
		{"e2e", COAP_RESPONSE_CODE_CONTENT},
		/* A response the server generates itself. */
		{"nope", COAP_RESPONSE_CODE_NOT_FOUND},
	};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	struct coap_packet req;
	struct coap_packet inner;
	int sock;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ARRAY_FOR_EACH(requests, i) {
		uint8_t token[] = {i, 0xD2, 0xD3, 0xD4};
		uint32_t inner_len = sizeof(innerbuf);

		ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON,
					   COAP_METHOD_GET, token, sizeof(token), 0x5400 + i,
					   requests[i].uri, 0);
		zassert_ok(ret, "Failed to build request (%d)", ret);
		ret = oscore_send_protected(sock, client_ctx, &dst, &req);
		zassert_ok(ret, "Failed to send request (%d)", ret);

		ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len,
					 &inner);
		zassert_ok(ret, "No OSCORE protected response to %s (%d)", requests[i].uri, ret);
		zassert_equal(coap_header_get_code(&inner), requests[i].code,
			      "Unexpected response code to %s", requests[i].uri);
	}

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* Register or deregister an observer of the mixed service without OSCORE. */
static void oscore_mixed_observe_plain(int sock, uint8_t token0, uint16_t id, int observe)
{
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	uint8_t token[] = {token0, 0xF2, 0xF3, 0xF4};
	uint8_t buf[COAP_BUF_SIZE];
	struct coap_packet req;
	int ret;

	ret = oscore_build_request(&req, buf, sizeof(buf), COAP_TYPE_CON, COAP_METHOD_GET, token,
				   sizeof(token), id, "mobserve", observe);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_plain(sock, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);
	ret = oscore_recv(sock, LONG_TIMEOUT, buf, sizeof(buf));
	zassert_true(ret > 0, "No response to plaintext request (%d)", ret);
}

/* The response to a protected registration is protected with all observers in use. */
ZTEST(coap_oscore, test_oscore_observe_no_free_observer_protected)
{
	struct context *client_ctx = &oscore_client_uctx;
	uint8_t innerbuf[COAP_BUF_SIZE];
	struct coap_packet inner;
	const uint8_t *payload;
	uint16_t payload_len;
	int sock = oscore_mixed_start(client_ctx);

	for (int i = 0; i < CONFIG_COAP_SERVICE_OBSERVERS; i++) {
		oscore_mixed_observe_plain(sock, i, 0x5200 + i, 0);
	}

	oscore_mixed_get_protected(sock, client_ctx, 0x80, 0x5280, "mobserve", 0, innerbuf,
				   sizeof(innerbuf), &inner);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected response code");
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) < 0,
		     "No Observe option expected");
	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_equal(payload_len, sizeof(oscore_notify_payload) - 1, "Unexpected payload length");
	zassert_mem_equal(payload, oscore_notify_payload, payload_len, "Unexpected payload");

	for (int i = 0; i < CONFIG_COAP_SERVICE_OBSERVERS; i++) {
		oscore_mixed_observe_plain(sock, i, 0x5210 + i, 1);
	}

	oscore_mixed_stop(sock);
}

/* The first notification ends the exchange of a protected registration. */
ZTEST(coap_oscore, test_oscore_observe_registration_ends_exchange)
{
	struct net_sockaddr_in6 other = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1}}},
		.sin6_port = net_htons(5683),
	};
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_oscore_exchange *cache;
	uint8_t innerbuf[COAP_BUF_SIZE];
	struct coap_packet inner;
	uint8_t added;
	int sock = oscore_mixed_start(client_ctx);

	oscore_mixed_get_protected(sock, client_ctx, 0x90, 0x5300, "mobserve", 0, innerbuf,
				   sizeof(innerbuf), &inner);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected response code to the registration");
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "The registration must be answered with the Observe option");

	/* The server is done with the response. */
	k_sleep(K_MSEC(SHORT_TIMEOUT));

	/* Every entry is free again for another peer. */
	cache = oscore_mixed_service.data->oscore_exchange_cache;
	for (added = 0U; added < CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE; added++) {
		if (coap_oscore_exchange_add(cache, (struct net_sockaddr *)&other, sizeof(other),
					     &added, sizeof(added), oscore_mixed_service_ctx) < 0) {
			break;
		}
	}

	for (uint8_t i = 0U; i < added; i++) {
		coap_oscore_exchange_remove(cache, (struct net_sockaddr *)&other, sizeof(other),
					    &i, sizeof(i));
	}

	zexpect_equal(added, CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE,
		      "The registration still holds an exchange");

	oscore_mixed_get_protected(sock, client_ctx, 0x90, 0x5301, "mobserve", 1, innerbuf,
				   sizeof(innerbuf), &inner);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected response code to the deregistration");

	oscore_mixed_stop(sock);
}

/*
 * Separate-response flow: the empty ACK is sent as plaintext (messaging layer)
 * and does not clear the exchange, and the later deferred response is
 * OSCORE-protected via the surviving exchange entry.
 */
ZTEST(coap_oscore, test_oscore_empty_ack_and_deferred)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	uint8_t token[] = {0xE1, 0xE2, 0xE3, 0xE4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_oscore_exchange *entry;
	struct coap_packet req;
	struct coap_packet ack;
	struct coap_packet inner;
	const uint8_t *payload;
	uint16_t payload_len;
	int sock;
	int ret;

	oscore_deferred.valid = false;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x6001, "separate", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	/* The empty ACK is a plaintext, code 0.00 messaging-layer message. */
	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for empty ACK (%d)", ret);
	ret = coap_packet_parse(&ack, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse empty ACK (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&ack), "Empty ACK must be plaintext");
	zassert_equal(coap_header_get_type(&ack), COAP_TYPE_ACK, "Empty ACK must be type ACK");
	zassert_equal(coap_header_get_code(&ack), COAP_CODE_EMPTY, "Empty ACK must be code 0.00");

	/* The exchange added for the request must survive the empty ACK. */
	zassert_true(oscore_deferred.valid, "Separate handler must have run");
	entry = coap_oscore_exchange_find(oscore_secure_service.data->oscore_exchange_cache,
					  net_sad(&oscore_deferred.addr), oscore_deferred.addr_len,
					  oscore_deferred.token, oscore_deferred.tkl);
	zassert_not_null(entry, "Exchange must survive the empty ACK");

	/* The deferred response must be OSCORE-protected via the exchange cache. */
	ret = oscore_send_deferred_response(&oscore_separate_resource);
	zassert_ok(ret, "Failed to send deferred response (%d)", ret);

	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Deferred response verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected deferred response code");
	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_not_null(payload, "Missing decrypted deferred payload");
	zassert_equal(payload_len, sizeof(oscore_deferred_payload) - 1,
		      "Unexpected payload length");
	zassert_mem_equal(payload, oscore_deferred_payload, payload_len, "Unexpected payload");

	/* The exchange entry must be removed after the deferred response is sent. */
	entry = coap_oscore_exchange_find(oscore_secure_service.data->oscore_exchange_cache,
					  net_sad(&oscore_deferred.addr), oscore_deferred.addr_len,
					  oscore_deferred.token, oscore_deferred.tkl);
	zassert_is_null(entry, "Exchange must be removed after the deferred response");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* Sends a message with no token, options or payload, without OSCORE. */
static int oscore_send_plain_header(int sock, const struct net_sockaddr_in6 *dst, uint8_t type,
				    uint8_t code, uint16_t id)
{
	uint8_t buf[4];
	struct coap_packet cpkt;
	int ret;

	ret = coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, type, 0, NULL, code, id);
	if (ret < 0) {
		return ret;
	}

	return oscore_send_plain(sock, dst, &cpkt);
}

/* Has the client ask for the separate resource of the required service, and the
 * service answer with a protected Confirmable response that is retransmitted
 * quickly. Returns the message ID of the response, or a negative error.
 */
static int oscore_separate_con_response(int sock, struct context *client_ctx,
					const struct net_sockaddr_in6 *dst, uint8_t token_id)
{
	struct coap_transmission_parameters params = coap_get_transmission_parameters();
	uint8_t token[] = {0xC1, 0xC2, 0xC3, token_id};
	uint8_t buf[COAP_BUF_SIZE];
	struct coap_packet cpkt;
	int ret;

	params.ack_timeout = 100;
	params.coap_backoff_percent = 200;
	params.max_retransmission = 2;

	ret = oscore_build_request(&cpkt, buf, sizeof(buf), COAP_TYPE_CON, COAP_METHOD_GET, token,
				   sizeof(token), coap_next_id(), "separate", -1);
	if (ret < 0) {
		return ret;
	}

	ret = oscore_send_protected(sock, client_ctx, dst, &cpkt);
	if (ret < 0) {
		return ret;
	}

	/* The empty ACK of the request */
	ret = oscore_recv(sock, LONG_TIMEOUT, buf, sizeof(buf));
	if (ret < 0) {
		return ret;
	}

	ret = oscore_send_deferred(&oscore_separate_resource, COAP_TYPE_CON, &params);
	if (ret < 0) {
		return ret;
	}

	ret = oscore_recv(sock, LONG_TIMEOUT, buf, sizeof(buf));
	if (ret < 0) {
		return ret;
	}

	ret = coap_packet_parse(&cpkt, buf, ret, NULL, 0);
	if (ret < 0) {
		return ret;
	}

	if (coap_header_get_type(&cpkt) != COAP_TYPE_CON) {
		return -EBADMSG;
	}

	return coap_header_get_id(&cpkt);
}

/*
 * On a required service, the client's Empty Acknowledgment or Reset of a
 * Confirmable response is plaintext, as OSCORE does not protect the messaging
 * layer. It stops the retransmissions and gets no reply.
 */
ZTEST(coap_oscore, test_oscore_required_accepts_plain_empty_ack_and_reset)
{
	static const uint8_t types[] = {COAP_TYPE_ACK, COAP_TYPE_RESET};
	uint8_t recvbuf[COAP_BUF_SIZE];
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	int sock;
	int ret;

	zassert_ok(oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id),
					  oscore_server_id, sizeof(oscore_server_id), true,
					  client_ctx));
	zassert_ok(oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					  oscore_client_id, sizeof(oscore_client_id),
					  &oscore_secure_service_ctx));
	zassert_ok(coap_service_start(&oscore_secure_service));

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ARRAY_FOR_EACH(types, i) {
		ret = oscore_separate_con_response(sock, client_ctx, &dst, i);
		zassert_true(ret >= 0, "No Confirmable response (%d)", ret);

		zassert_ok(oscore_send_plain_header(sock, &dst, types[i], COAP_CODE_EMPTY, ret));

		ret = oscore_recv(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
		zexpect_equal(ret, -ETIMEDOUT, "Type %u got a reply or a retransmission", types[i]);
	}

	zassert_ok(zsock_close(sock));
	zassert_ok(coap_service_stop(&oscore_secure_service));
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx));
	oscore_secure_service_ctx = NULL;
}

/*
 * On a required service, a CoAP ping without OSCORE is not let through as an
 * Empty Acknowledgment or Reset is. It still gets a reply that echoes its
 * message ID.
 */
ZTEST(coap_oscore, test_oscore_required_answers_plain_ping)
{
	uint8_t recvbuf[COAP_BUF_SIZE];
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct coap_packet msg;
	uint16_t id = coap_next_id();
	uint8_t type;
	int sock;
	int ret;

	zassert_ok(oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					  oscore_client_id, sizeof(oscore_client_id),
					  &oscore_secure_service_ctx));
	zassert_ok(coap_service_start(&oscore_secure_service));

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	zassert_ok(oscore_send_plain_header(sock, &dst, COAP_TYPE_CON, COAP_CODE_EMPTY, id));

	ret = oscore_recv(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Ping got no reply (%d)", ret);
	zassert_ok(coap_packet_parse(&msg, recvbuf, ret, NULL, 0));

	type = coap_header_get_type(&msg);
	zexpect_true(type == COAP_TYPE_ACK || type == COAP_TYPE_RESET, "Reply of type %u", type);
	zexpect_equal(coap_header_get_id(&msg), id, "Unexpected message ID");

	zassert_ok(zsock_close(sock));
	zassert_ok(coap_service_stop(&oscore_secure_service));
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx));
	oscore_secure_service_ctx = NULL;
}

/*
 * On a required service, an Acknowledgment or Reset without OSCORE that is not
 * Empty gets no reply, as an Acknowledgment or Reset is never answered, and does
 * not stop the retransmissions of the response. That holds for an unassigned
 * code too, which coap_header_get_code() reports as 0.00.
 */
ZTEST(coap_oscore, test_oscore_required_no_reply_to_plain_ack_or_reset)
{
	static const uint8_t types[] = {COAP_TYPE_ACK, COAP_TYPE_RESET};
	static const uint8_t codes[] = {COAP_RESPONSE_CODE_CONTENT, COAP_MAKE_RESPONSE_CODE(2, 6)};
	uint8_t recvbuf[COAP_BUF_SIZE];
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet msg;
	int retransmissions;
	uint16_t id;
	int sock;
	int ret;

	zassert_ok(oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id),
					  oscore_server_id, sizeof(oscore_server_id), true,
					  client_ctx));
	zassert_ok(oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					  oscore_client_id, sizeof(oscore_client_id),
					  &oscore_secure_service_ctx));
	zassert_ok(coap_service_start(&oscore_secure_service));

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ARRAY_FOR_EACH(types, i) {
		ARRAY_FOR_EACH(codes, j) {
			ret = oscore_separate_con_response(sock, client_ctx, &dst,
							   i * ARRAY_SIZE(codes) + j);
			zassert_true(ret >= 0, "No Confirmable response (%d)", ret);
			id = ret;

			zassert_ok(oscore_send_plain_header(sock, &dst, types[i], codes[j], id));

			retransmissions = 0;

			while ((ret = oscore_recv(sock, SHORT_TIMEOUT, recvbuf,
						  sizeof(recvbuf))) > 0) {
				zassert_ok(coap_packet_parse(&msg, recvbuf, ret, NULL, 0));
				zexpect_equal(coap_header_get_type(&msg), COAP_TYPE_CON,
					      "Type %u code 0x%02x got a reply of type %u",
					      types[i], codes[j], coap_header_get_type(&msg));
				zexpect_equal(coap_header_get_id(&msg), id,
					      "Unexpected message ID");
				retransmissions++;
			}

			zexpect_true(retransmissions > 0,
				     "Type %u code 0x%02x stopped the retransmissions", types[i],
				     codes[j]);
		}
	}

	zassert_ok(zsock_close(sock));
	zassert_ok(coap_service_stop(&oscore_secure_service));
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx));
	oscore_secure_service_ctx = NULL;
}

/*
 * On a required service, a deferred response whose exchange entry has expired is
 * dropped (fail-closed), never downgraded to plaintext.
 */
ZTEST(coap_oscore, test_oscore_deferred_after_expiry_required_dropped)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t token[] = {0xF1, 0xF2, 0xF3, 0xF4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_oscore_exchange *entry;
	struct coap_packet req;
	int sock;
	int ret;

	oscore_deferred.valid = false;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x7001, "separate", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for empty ACK (%d)", ret);
	zassert_true(oscore_deferred.valid, "Separate handler must have run");

	/* Force the exchange entry to expire. */
	entry = coap_oscore_exchange_find(oscore_secure_service.data->oscore_exchange_cache,
					  net_sad(&oscore_deferred.addr), oscore_deferred.addr_len,
					  oscore_deferred.token, oscore_deferred.tkl);
	zassert_not_null(entry, "Exchange must exist before expiry");
	entry->timestamp = k_uptime_get() - CONFIG_COAP_OSCORE_EXCHANGE_LIFETIME_MS - 1000;

	/* Deferred response must be dropped, not downgraded. */
	ret = oscore_send_deferred_response(&oscore_separate_resource);
	zassert_equal(ret, -EACCES, "Expired deferred response must fail closed (%d)", ret);

	ret = oscore_recv(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_equal(ret, -ETIMEDOUT, "No plaintext downgrade expected (%d)", ret);

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/*
 * On a mixed service, a deferred response whose exchange entry has expired can no
 * longer be matched and is sent unprotected. This documents the known mixed-service
 * gap and guards against it changing silently.
 */
ZTEST(coap_oscore, test_oscore_deferred_after_expiry_mixed_plaintext)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t token[] = {0x1A, 0x2B, 0x3C, 0x4D};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_oscore_exchange *entry;
	struct coap_packet req;
	struct coap_packet rsp;
	int sock;
	int ret;

	oscore_deferred.valid = false;

	sock = oscore_mixed_start(client_ctx);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x8001, "separatem", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for empty ACK (%d)", ret);
	zassert_true(oscore_deferred.valid, "Separate handler must have run");

	entry = coap_oscore_exchange_find(oscore_mixed_service.data->oscore_exchange_cache,
					  net_sad(&oscore_deferred.addr), oscore_deferred.addr_len,
					  oscore_deferred.token, oscore_deferred.tkl);
	zassert_not_null(entry, "Exchange must exist before expiry");
	entry->timestamp = k_uptime_get() - CONFIG_COAP_OSCORE_EXCHANGE_LIFETIME_MS - 1000;

	/* Mixed service: the deferred response goes out unprotected (documented gap). */
	ret = oscore_send_deferred_response(&oscore_separate_mixed_resource);
	zassert_ok(ret, "Mixed deferred response should still be sent (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for deferred response (%d)", ret);
	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse deferred response (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp),
		      "Mixed deferred response after expiry is plaintext (documented gap)");

	oscore_mixed_stop(sock);
}

/*
 * An empty ACK carries a zero-length token, so a tkl=0 removal must not clear the
 * real (tkl>0) exchange entry.
 */
ZTEST(coap_oscore, test_oscore_empty_ack_does_not_clear_exchange)
{
	struct coap_oscore_exchange cache[CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE];
	struct net_sockaddr_in6 addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1}}},
		.sin6_port = net_htons(5683),
	};
	uint8_t token[] = {0xAA, 0xBB, 0xCC, 0xDD};
	struct coap_oscore_exchange *entry;
	int ret;
	struct coap_oscore_context *ctx;

	zassert_ok(oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					  oscore_client_id, sizeof(oscore_client_id), &ctx),
		   "Should create context");

	memset(cache, 0, sizeof(cache));

	ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&addr, sizeof(addr), token,
				       sizeof(token), ctx);
	zassert_ok(ret, "Should add exchange entry");

	/* Empty ACK removal uses a zero-length token; it must not match. */
	coap_oscore_exchange_remove(cache, (struct net_sockaddr *)&addr, sizeof(addr), token, 0);

	entry = coap_oscore_exchange_find(cache, (struct net_sockaddr *)&addr, sizeof(addr), token,
					  sizeof(token));
	zassert_not_null(entry, "tkl=0 removal must not clear the real (tkl>0) entry");

	/* Release the surviving entry and return the context to the pool. */
	coap_oscore_exchange_remove(cache, (struct net_sockaddr *)&addr, sizeof(addr), token,
				    sizeof(token));
	zassert_ok(coap_oscore_context_remove(ctx), "Should remove context");
}

/*
 * SSN is persisted to NVM so nvm state is updated.
 */
ZTEST(coap_oscore, test_oscore_ssn_persisted_to_nvm)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len;
	uint8_t token[] = {0xC1, 0xC2, 0xC3, 0xC4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	int sock;
	int ret;
	struct nvm_key_t nvm_key = {
		.sender_id = {.len = sizeof(oscore_client_id), .ptr = (uint8_t *)oscore_client_id},
		.recipient_id = {.len = sizeof(oscore_server_id),
				 .ptr = (uint8_t *)oscore_server_id},
		.id_context = {.len = 0, .ptr = NULL},
	};
	uint64_t stored_ssn = 0;

#if defined(CONFIG_SETTINGS)
	/* SSN persistence needs a working settings/NVS backend. On boards whose
	 * storage_partition overlaps the bootloader-less image or uses flash
	 * geometry NVS cannot mount, settings init fails; skip instead of failing.
	 */
	if (settings_subsys_init() != 0) {
		ztest_test_skip();
	}
#endif

	/* Seed a prior SSN so the reused (non-fresh) context can initialize from NVM
	 * and to make the stored value deterministic across runs.
	 */
	zassert_equal(nvm_write_ssn(&nvm_key, 0), ok, "Failed to seed SSN in NVM");

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), false, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	/* Register the observation. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x4001, "observe", 0);
	zassert_ok(ret, "Failed to build observe request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send observe request (%d)", ret);

	/* Initial notification must be OSCORE-protected. */
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Initial notification verify/parse failed (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Initial notification must carry the Observe option");

	/* Asynchronous notification must be OSCORE-protected. */
	ret = coap_resource_notify(&oscore_observe_resource);
	zassert_ok(ret, "coap_resource_notify failed (%d)", ret);

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Async notification verify/parse failed (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Async notification must carry the Observe option");

	/* Deregister and drain the final response. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x4002, "observe", 1);
	zassert_ok(ret, "Failed to build deregister request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send deregister request (%d)", ret);

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Deregister response verify/parse failed (%d)", ret);

	/* No further notifications once the observation is gone. */
	ret = coap_resource_notify(&oscore_observe_resource);
	zassert_ok(ret, "coap_resource_notify after deregister failed (%d)", ret);
	ret = oscore_recv(sock, SHORT_TIMEOUT, innerbuf, sizeof(innerbuf));
	zassert_equal(ret, -ETIMEDOUT, "No notification expected after deregister (%d)", ret);

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;

	zassert_equal(nvm_read_ssn(&nvm_key, &stored_ssn), ok, "Failed to read SSN from NVM");
	LOG_INF("SSN after request: %" PRIu64, stored_ssn);
	zassert_true(stored_ssn > 0, "Client SSN should be persisted and incremented");
}

/* RFC 8613 Appendix B.1.2: after a reboot with a reused context the server has lost its
 * recipient replay window and must re-synchronize it with an Echo challenge before
 * accepting requests again.
 */
ZTEST(coap_oscore, test_oscore_replay_window_echo_resync)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len;
	uint8_t token1[] = {0xD1, 0xD2, 0xD3, 0xD4};
	uint8_t token2[] = {0xE1, 0xE2, 0xE3, 0xE4};
	uint8_t echo_val[16];
	uint16_t echo_len;
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	struct coap_option echo_opt;
	const uint8_t *payload;
	uint16_t payload_len;
	int sock;
	int ret;
	/* The non-fresh context here is the server, so seed under its key
	 * (sender = server ID, recipient = client ID).
	 */
	struct nvm_key_t nvm_key = {
		.sender_id = {.len = sizeof(oscore_server_id), .ptr = (uint8_t *)oscore_server_id},
		.recipient_id = {.len = sizeof(oscore_client_id),
				 .ptr = (uint8_t *)oscore_client_id},
		.id_context = {.len = 0, .ptr = NULL},
	};
	uint64_t stored_ssn = 0;

#if defined(CONFIG_SETTINGS)
	/* SSN persistence needs a working settings/NVS backend. On boards whose
	 * storage_partition overlaps the bootloader-less image or uses flash
	 * geometry NVS cannot mount, settings init fails; skip instead of failing.
	 */
	if (settings_subsys_init() != 0) {
		ztest_test_skip();
	}
#endif

	/* Seed a prior SSN so the reused (non-fresh) context can initialize from NVM
	 * and to make the stored value deterministic across runs.
	 */
	zassert_equal(nvm_write_ssn(&nvm_key, stored_ssn), ok, "Failed to seed SSN in NVM");

	/* Fresh client, but a server whose reused context lost its replay window
	 * (fresh_master_secret_salt = false => starts in the ECHO_REBOOT state).
	 */
	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx_detailed(oscore_server_id, sizeof(oscore_server_id),
					      oscore_client_id, sizeof(oscore_client_id), false,
					      &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	/* First request after reboot: the server answers with a protected 4.01 carrying an
	 * Echo option instead of the resource response.
	 */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token1, sizeof(token1), 0x5001, "e2e", -1);
	zassert_ok(ret, "Failed to build first request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send first request (%d)", ret);

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Echo challenge verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_UNAUTHORIZED,
		      "Echo challenge must be 4.01 Unauthorized, got %u",
		      coap_header_get_code(&inner));

	ret = coap_find_options(&inner, COAP_OPTION_ECHO, &echo_opt, 1);
	zassert_equal(ret, 1, "Echo challenge must carry an Echo option (%d)", ret);
	zassert_true(echo_opt.len > 0 && echo_opt.len <= sizeof(echo_val),
		     "Unexpected Echo option length %u", echo_opt.len);
	echo_len = echo_opt.len;
	memcpy(echo_val, echo_opt.value, echo_len);

	/* Resend the request echoing the challenge value back to prove freshness. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token2, sizeof(token2), 0x5002, "e2e", -1);
	zassert_ok(ret, "Failed to build echo request (%d)", ret);
	ret = coap_packet_append_option(&req, COAP_OPTION_ECHO, echo_val, echo_len);
	zassert_ok(ret, "Failed to append Echo option (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send echo request (%d)", ret);

	/* Replay window re-synchronized: the resource response is now delivered. */
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Resynchronized response verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Expected 2.05 Content after resync, got %u", coap_header_get_code(&inner));

	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_not_null(payload, "Missing decrypted payload");
	zassert_equal(payload_len, sizeof(oscore_secure_payload) - 1, "Unexpected payload length");
	zassert_mem_equal(payload, oscore_secure_payload, payload_len, "Unexpected payload");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/*
 * Two clients with distinct Recipient IDs are served concurrently from the
 * context pool. The server selects the context by the request KID (RFC 8613
 * Section 8.2), so each client's response only decrypts with its own context.
 */
ZTEST(coap_oscore, test_oscore_multi_client_dispatch)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t rawbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len;
	uint8_t token_a[] = {0x11, 0x22, 0x33, 0x44};
	uint8_t token_b[] = {0x55, 0x66, 0x77, 0x88};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_a = &oscore_client_uctx;
	struct context *client_b = &oscore_client_b_uctx;
	struct coap_oscore_context *ctx_a = NULL;
	struct coap_oscore_context *ctx_b = NULL;
	struct coap_packet req;
	struct coap_packet inner;
	const uint8_t *payload;
	uint16_t payload_len;
	int sock_a;
	int sock_b;
	int len;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_a);
	zassert_ok(ret, "Client A context init failed (%d)", ret);
	ret = oscore_make_client_ctx(oscore_client_b_id, sizeof(oscore_client_b_id),
				     oscore_server_b_id, sizeof(oscore_server_b_id), true,
				     client_b);
	zassert_ok(ret, "Client B context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &ctx_a);
	zassert_ok(ret, "Server context A init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_b_id, sizeof(oscore_server_b_id),
				     oscore_client_b_id, sizeof(oscore_client_b_id), &ctx_b);
	zassert_ok(ret, "Server context B init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock_a = oscore_client_socket();
	zassert_true(sock_a >= 0, "Failed to create socket A (%d)", -errno);
	sock_b = oscore_client_socket();
	zassert_true(sock_b >= 0, "Failed to create socket B (%d)", -errno);

	/* Client A: the server must answer using context A. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_a, sizeof(token_a), 0x9001, "e2e", -1);
	zassert_ok(ret, "Failed to build request A (%d)", ret);
	ret = oscore_send_protected(sock_a, client_a, &dst, &req);
	zassert_ok(ret, "Failed to send request A (%d)", ret);

	len = oscore_recv(sock_a, LONG_TIMEOUT, rawbuf, sizeof(rawbuf));
	zassert_true(len > 0, "Timed out waiting for response A (%d)", len);

	/* Isolation: client B's context must not decrypt client A's response. */
	inner_len = sizeof(innerbuf);
	ret = oscore_verify_raw(rawbuf, len, client_b, innerbuf, &inner_len, &inner);
	zassert_not_equal(ret, 0, "Client B must not decrypt client A's response");

	inner_len = sizeof(innerbuf);
	ret = oscore_verify_raw(rawbuf, len, client_a, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client A response verify/parse failed (%d)", ret);
	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_not_null(payload, "Missing decrypted payload A");
	zassert_mem_equal(payload, oscore_secure_payload, sizeof(oscore_secure_payload) - 1,
			  "Unexpected payload A");

	/* Client B: the server must answer using context B. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_b, sizeof(token_b), 0x9002, "e2e", -1);
	zassert_ok(ret, "Failed to build request B (%d)", ret);
	ret = oscore_send_protected(sock_b, client_b, &dst, &req);
	zassert_ok(ret, "Failed to send request B (%d)", ret);

	len = oscore_recv(sock_b, LONG_TIMEOUT, rawbuf, sizeof(rawbuf));
	zassert_true(len > 0, "Timed out waiting for response B (%d)", len);

	/* Isolation: client A's context must not decrypt client B's response. */
	inner_len = sizeof(innerbuf);
	ret = oscore_verify_raw(rawbuf, len, client_a, innerbuf, &inner_len, &inner);
	zassert_not_equal(ret, 0, "Client A must not decrypt client B's response");

	inner_len = sizeof(innerbuf);
	ret = oscore_verify_raw(rawbuf, len, client_b, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client B response verify/parse failed (%d)", ret);
	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_not_null(payload, "Missing decrypted payload B");
	zassert_mem_equal(payload, oscore_secure_payload, sizeof(oscore_secure_payload) - 1,
			  "Unexpected payload B");

	zassert_ok(zsock_close(sock_a), "Failed to close socket A");
	zassert_ok(zsock_close(sock_b), "Failed to close socket B");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(ctx_a), "Should remove server context A");
	zassert_ok(coap_oscore_context_remove(ctx_b), "Should remove server context B");
}

/*
 * Two contexts share Recipient ID and ID Context, forcing trial decryption.
 * The first candidate has different key material and must fail; the later
 * candidate must still decrypt the same wire request successfully.
 */
ZTEST(coap_oscore, test_oscore_multi_client_trial_decrypt_same_identity)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	uint8_t token[] = {0x31, 0x32, 0x33, 0x34};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client = &oscore_client_uctx;
	struct coap_oscore_context *ctx_bad = NULL;
	struct coap_oscore_context *ctx_good = NULL;
	struct coap_packet req;
	struct coap_packet inner;
	const uint8_t *payload;
	uint16_t payload_len;
	struct oscore_init_params client_params = {
		.master_secret = {.len = sizeof(oscore_master_secret),
				  .ptr = (uint8_t *)oscore_master_secret},
		.sender_id = {.len = sizeof(oscore_client_id), .ptr = (uint8_t *)oscore_client_id},
		.recipient_id = {.len = sizeof(oscore_server_id),
				 .ptr = (uint8_t *)oscore_server_id},
		.id_context = {.len = sizeof(oscore_shared_id_context),
			       .ptr = (uint8_t *)oscore_shared_id_context},
		.master_salt = {.len = sizeof(oscore_master_salt),
				.ptr = (uint8_t *)oscore_master_salt},
		.aead_alg = OSCORE_AES_CCM_16_64_128,
		.hkdf = OSCORE_SHA_256,
		.fresh_master_secret_salt = true,
	};
	struct coap_oscore_init_params bad_params = {
		.master_secret = oscore_alt_master_secret,
		.master_secret_len = sizeof(oscore_alt_master_secret),
		.sender_id = oscore_server_id,
		.sender_id_len = sizeof(oscore_server_id),
		.recipient_id = oscore_client_id,
		.recipient_id_len = sizeof(oscore_client_id),
		.master_salt = oscore_master_salt,
		.master_salt_len = sizeof(oscore_master_salt),
		.id_context = oscore_shared_id_context,
		.id_context_len = sizeof(oscore_shared_id_context),
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = true,
	};
	struct coap_oscore_init_params good_params = {
		.master_secret = oscore_master_secret,
		.master_secret_len = sizeof(oscore_master_secret),
		.sender_id = oscore_server_id,
		.sender_id_len = sizeof(oscore_server_id),
		.recipient_id = oscore_client_id,
		.recipient_id_len = sizeof(oscore_client_id),
		.master_salt = oscore_master_salt,
		.master_salt_len = sizeof(oscore_master_salt),
		.id_context = oscore_shared_id_context,
		.id_context_len = sizeof(oscore_shared_id_context),
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = true,
	};
	int sock;
	int ret;

	zassert_equal(oscore_context_init(&client_params, client), ok,
		      "Client context init failed");

	/* Insert failing candidate first so successful context is later in the pool. */
	ret = coap_oscore_context_add(&bad_params, &ctx_bad);
	zassert_ok(ret, "Bad server context init failed (%d)", ret);
	ret = coap_oscore_context_add(&good_params, &ctx_good);
	zassert_ok(ret, "Good server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0xA101, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Response verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Expected 2.05 Content, got %u", coap_header_get_code(&inner));

	payload = coap_packet_get_payload(&inner, &payload_len);
	zassert_not_null(payload, "Missing decrypted payload");
	zassert_equal(payload_len, sizeof(oscore_secure_payload) - 1, "Unexpected payload length");
	zassert_mem_equal(payload, oscore_secure_payload, payload_len, "Unexpected payload");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(ctx_bad), "Should remove server context bad");
	zassert_ok(coap_oscore_context_remove(ctx_good), "Should remove server context good");
}

/*
 * A protected request whose KID matches no context in the pool is rejected with
 * a plaintext 4.01 Unauthorized (RFC 8613 Section 8.2), never silently accepted.
 */
ZTEST(coap_oscore, test_oscore_multi_client_unknown_kid_rejected)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t token[] = {0x21, 0x22, 0x23, 0x24};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *unknown = &oscore_client_b_uctx;
	struct coap_oscore_context *ctx_a = NULL;
	struct coap_packet req;
	struct coap_packet rsp;
	int sock;
	int ret;

	/* The server only knows client A; the wire request carries an unknown KID. */
	ret = oscore_make_client_ctx(oscore_client_b_id, sizeof(oscore_client_b_id),
				     oscore_server_b_id, sizeof(oscore_server_b_id), true, unknown);
	zassert_ok(ret, "Unknown client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &ctx_a);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0xA001, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, unknown, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for response (%d)", ret);
	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse response (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp), "Error response must be plaintext");
	zassert_equal(coap_header_get_code(&rsp), COAP_RESPONSE_CODE_UNAUTHORIZED,
		      "Expected 4.01 Unauthorized, got %u", coap_header_get_code(&rsp));

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(ctx_a), "Should remove server context");
}

/*
 * Two clients observe the same resource concurrently. A single
 * coap_resource_notify() fans out one notification per observer, each protected
 * with that observer's own context (observer->oscore_ctx).
 */
ZTEST(coap_oscore, test_oscore_multi_client_observe_notifications)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len;
	uint8_t token_a[] = {0xC1, 0xC2, 0xC3, 0xC4};
	uint8_t token_b[] = {0xB1, 0xB2, 0xB3, 0xB4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_a = &oscore_client_uctx;
	struct context *client_b = &oscore_client_b_uctx;
	struct coap_oscore_context *ctx_a = NULL;
	struct coap_oscore_context *ctx_b = NULL;
	struct coap_packet req;
	struct coap_packet inner;
	int sock_a;
	int sock_b;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_a);
	zassert_ok(ret, "Client A context init failed (%d)", ret);
	ret = oscore_make_client_ctx(oscore_client_b_id, sizeof(oscore_client_b_id),
				     oscore_server_b_id, sizeof(oscore_server_b_id), true,
				     client_b);
	zassert_ok(ret, "Client B context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &ctx_a);
	zassert_ok(ret, "Server context A init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_b_id, sizeof(oscore_server_b_id),
				     oscore_client_b_id, sizeof(oscore_client_b_id), &ctx_b);
	zassert_ok(ret, "Server context B init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock_a = oscore_client_socket();
	zassert_true(sock_a >= 0, "Failed to create socket A (%d)", -errno);
	sock_b = oscore_client_socket();
	zassert_true(sock_b >= 0, "Failed to create socket B (%d)", -errno);

	/* Both clients register an observation. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_a, sizeof(token_a), 0xB001, "observe", 0);
	zassert_ok(ret, "Failed to build observe request A (%d)", ret);
	ret = oscore_send_protected(sock_a, client_a, &dst, &req);
	zassert_ok(ret, "Failed to send observe request A (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_a, LONG_TIMEOUT, client_a, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client A initial notification failed (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Client A initial notification must carry the Observe option");

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_b, sizeof(token_b), 0xB002, "observe", 0);
	zassert_ok(ret, "Failed to build observe request B (%d)", ret);
	ret = oscore_send_protected(sock_b, client_b, &dst, &req);
	zassert_ok(ret, "Failed to send observe request B (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_b, LONG_TIMEOUT, client_b, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client B initial notification failed (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Client B initial notification must carry the Observe option");

	/* One notify fans out one protected notification per observer. */
	ret = coap_resource_notify(&oscore_observe_resource);
	zassert_ok(ret, "coap_resource_notify failed (%d)", ret);

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_a, LONG_TIMEOUT, client_a, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client A notification verify/parse failed (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Client A notification must carry the Observe option");

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_b, LONG_TIMEOUT, client_b, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client B notification verify/parse failed (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Client B notification must carry the Observe option");

	/* Deregister both and drain the final responses. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_a, sizeof(token_a), 0xB003, "observe", 1);
	zassert_ok(ret, "Failed to build deregister request A (%d)", ret);
	ret = oscore_send_protected(sock_a, client_a, &dst, &req);
	zassert_ok(ret, "Failed to send deregister request A (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_a, LONG_TIMEOUT, client_a, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client A deregister response failed (%d)", ret);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_b, sizeof(token_b), 0xB004, "observe", 1);
	zassert_ok(ret, "Failed to build deregister request B (%d)", ret);
	ret = oscore_send_protected(sock_b, client_b, &dst, &req);
	zassert_ok(ret, "Failed to send deregister request B (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_b, LONG_TIMEOUT, client_b, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client B deregister response failed (%d)", ret);

	zassert_ok(zsock_close(sock_a), "Failed to close socket A");
	zassert_ok(zsock_close(sock_b), "Failed to close socket B");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(ctx_a), "Should remove server context A");
	zassert_ok(coap_oscore_context_remove(ctx_b), "Should remove server context B");
}

/*
 * Deregistering one client's observation must not disturb the other's: after
 * client A cancels, a notify reaches only client B.
 */
ZTEST(coap_oscore, test_oscore_multi_client_observe_independent_deregister)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len;
	uint8_t token_a[] = {0xC1, 0xC2, 0xC3, 0xC4};
	uint8_t token_b[] = {0xB1, 0xB2, 0xB3, 0xB4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_a = &oscore_client_uctx;
	struct context *client_b = &oscore_client_b_uctx;
	struct coap_oscore_context *ctx_a = NULL;
	struct coap_oscore_context *ctx_b = NULL;
	struct coap_packet req;
	struct coap_packet inner;
	int sock_a;
	int sock_b;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_a);
	zassert_ok(ret, "Client A context init failed (%d)", ret);
	ret = oscore_make_client_ctx(oscore_client_b_id, sizeof(oscore_client_b_id),
				     oscore_server_b_id, sizeof(oscore_server_b_id), true,
				     client_b);
	zassert_ok(ret, "Client B context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &ctx_a);
	zassert_ok(ret, "Server context A init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_b_id, sizeof(oscore_server_b_id),
				     oscore_client_b_id, sizeof(oscore_client_b_id), &ctx_b);
	zassert_ok(ret, "Server context B init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock_a = oscore_client_socket();
	zassert_true(sock_a >= 0, "Failed to create socket A (%d)", -errno);
	sock_b = oscore_client_socket();
	zassert_true(sock_b >= 0, "Failed to create socket B (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_a, sizeof(token_a), 0xB101, "observe", 0);
	zassert_ok(ret, "Failed to build observe request A (%d)", ret);
	ret = oscore_send_protected(sock_a, client_a, &dst, &req);
	zassert_ok(ret, "Failed to send observe request A (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_a, LONG_TIMEOUT, client_a, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client A initial notification failed (%d)", ret);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_b, sizeof(token_b), 0xB102, "observe", 0);
	zassert_ok(ret, "Failed to build observe request B (%d)", ret);
	ret = oscore_send_protected(sock_b, client_b, &dst, &req);
	zassert_ok(ret, "Failed to send observe request B (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_b, LONG_TIMEOUT, client_b, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client B initial notification failed (%d)", ret);

	/* Client A cancels its observation. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_a, sizeof(token_a), 0xB103, "observe", 1);
	zassert_ok(ret, "Failed to build deregister request A (%d)", ret);
	ret = oscore_send_protected(sock_a, client_a, &dst, &req);
	zassert_ok(ret, "Failed to send deregister request A (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_a, LONG_TIMEOUT, client_a, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client A deregister response failed (%d)", ret);

	/* Only client B still observes. */
	ret = coap_resource_notify(&oscore_observe_resource);
	zassert_ok(ret, "coap_resource_notify failed (%d)", ret);

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_b, LONG_TIMEOUT, client_b, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client B must still receive notifications (%d)", ret);
	zassert_true(coap_get_option_int(&inner, COAP_OPTION_OBSERVE) >= 0,
		     "Client B notification must carry the Observe option");

	ret = oscore_recv(sock_a, SHORT_TIMEOUT, innerbuf, sizeof(innerbuf));
	zassert_equal(ret, -ETIMEDOUT, "Deregistered client A must not receive notifications (%d)",
		      ret);

	/* Client B cancels; drain the final response. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token_b, sizeof(token_b), 0xB104, "observe", 1);
	zassert_ok(ret, "Failed to build deregister request B (%d)", ret);
	ret = oscore_send_protected(sock_b, client_b, &dst, &req);
	zassert_ok(ret, "Failed to send deregister request B (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock_b, LONG_TIMEOUT, client_b, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Client B deregister response failed (%d)", ret);

	zassert_ok(zsock_close(sock_a), "Failed to close socket A");
	zassert_ok(zsock_close(sock_b), "Failed to close socket B");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(ctx_a), "Should remove server context A");
	zassert_ok(coap_oscore_context_remove(ctx_b), "Should remove server context B");
}

/*
 * A context referenced by an active observer is retained: coap_oscore_context_remove()
 * returns -EAGAIN until the observer is deregistered and its reference released.
 */
ZTEST(coap_oscore, test_oscore_context_refcount_blocks_removal_with_observer)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len;
	uint8_t token[] = {0xC1, 0xC2, 0xC3, 0xC4};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client = &oscore_client_uctx;
	struct coap_oscore_context *ctx = NULL;
	struct coap_packet req;
	struct coap_packet inner;
	int sock;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	/* Register a protected observation: the observer takes a reference. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0xB201, "observe", 0);
	zassert_ok(ret, "Failed to build observe request (%d)", ret);
	ret = oscore_send_protected(sock, client, &dst, &req);
	zassert_ok(ret, "Failed to send observe request (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Initial notification failed (%d)", ret);

	/* The referenced context cannot be removed yet. */
	zassert_equal(coap_oscore_context_remove(ctx), -EAGAIN,
		      "Context with an active observer must not be removable");

	/* Deregister: the observer releases its reference. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0xB202, "observe", 1);
	zassert_ok(ret, "Failed to build deregister request (%d)", ret);
	ret = oscore_send_protected(sock, client, &dst, &req);
	zassert_ok(ret, "Failed to send deregister request (%d)", ret);
	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Deregister response failed (%d)", ret);

	/* Now the context is free to be removed. */
	zassert_ok(coap_oscore_context_remove(ctx), "Context should be removable after deregister");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
}

/*
 * The context pool is bounded by CONFIG_COAP_OSCORE_MAX_CONTEXTS: once full,
 * adding another client's context fails with -ENOMEM, and freeing a slot lets
 * the next client in.
 */
ZTEST(coap_oscore, test_oscore_context_pool_exhaustion)
{
	static const uint8_t client_c_id[] = {0x05};
	static const uint8_t server_c_id[] = {0x06};
	struct coap_oscore_context *ctx_a = NULL;
	struct coap_oscore_context *ctx_b = NULL;
	struct coap_oscore_context *ctx_c = NULL;
	int ret;

	zassert_equal(CONFIG_COAP_OSCORE_MAX_CONTEXTS, 2,
		      "This test assumes a pool of exactly two contexts");

	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &ctx_a);
	zassert_ok(ret, "First context add should succeed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_b_id, sizeof(oscore_server_b_id),
				     oscore_client_b_id, sizeof(oscore_client_b_id), &ctx_b);
	zassert_ok(ret, "Second context add should succeed (%d)", ret);

	/* Pool full: a third distinct client cannot be served. */
	ret = oscore_make_server_ctx(server_c_id, sizeof(server_c_id), client_c_id,
				     sizeof(client_c_id), &ctx_c);
	zassert_equal(ret, -ENOMEM, "Third context add must fail when the pool is full (%d)", ret);
	zassert_is_null(ctx_c, "Failed add must not return a context");

	/* Freeing a slot lets the next client in. */
	zassert_ok(coap_oscore_context_remove(ctx_a), "Should remove first context");
	ret = oscore_make_server_ctx(server_c_id, sizeof(server_c_id), client_c_id,
				     sizeof(client_c_id), &ctx_c);
	zassert_ok(ret, "Context add should succeed after freeing a slot (%d)", ret);

	zassert_ok(coap_oscore_context_remove(ctx_b), "Should remove second context");
	zassert_ok(coap_oscore_context_remove(ctx_c), "Should remove third context");
}

/* RFC 8613 Section 7.2.1: a context whose Sender Sequence Number is exhausted
 * must not process any more messages. Requests get a plaintext 4.01.
 */
ZTEST(coap_oscore, test_oscore_ssn_exhausted)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t token[] = {0x41, 0x42, 0x43, 0x44};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client = &oscore_client_uctx;
	struct coap_oscore_context *ctx = NULL;
	struct coap_packet req;
	struct coap_packet rsp;
	struct nvm_key_t nvm_key = {
		.sender_id = {.len = sizeof(oscore_server_id), .ptr = (uint8_t *)oscore_server_id},
		.recipient_id = {.len = sizeof(oscore_client_id),
				 .ptr = (uint8_t *)oscore_client_id},
		.id_context = {.len = 0, .ptr = NULL},
	};
	/* A reused context restores its Sender Sequence Number from NVM, which
	 * places the server at the limit.
	 */
	struct coap_oscore_init_params params = {
		.master_secret = oscore_master_secret,
		.master_secret_len = sizeof(oscore_master_secret),
		.sender_id = oscore_server_id,
		.sender_id_len = sizeof(oscore_server_id),
		.recipient_id = oscore_client_id,
		.recipient_id_len = sizeof(oscore_client_id),
		.master_salt = oscore_master_salt,
		.master_salt_len = sizeof(oscore_master_salt),
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = false,
	};
	int sock;
	int ret;

#if defined(CONFIG_SETTINGS)
	if (settings_subsys_init() != 0) {
		ztest_test_skip();
	}
#endif

	zassert_equal(nvm_write_ssn(&nvm_key, OSCORE_SSN_OVERFLOW_VALUE), ok,
		      "Failed to seed SSN in NVM");

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = coap_oscore_context_add(&params, &ctx);
	zassert_ok(ret, "Context add should succeed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);
	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x9301, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for response (%d)", ret);
	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse response (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp), "Error response must be plaintext");
	zassert_equal(coap_header_get_code(&rsp), COAP_RESPONSE_CODE_UNAUTHORIZED,
		      "Expected 4.01 Unauthorized, got %u", coap_header_get_code(&rsp));

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(ctx), "Should remove context");
}

static int oscore_make_expiring_server_ctx(const uint8_t *sender_id, size_t sender_id_len,
					   const uint8_t *recipient_id, size_t recipient_id_len,
					   uint32_t lifetime_ms)
{
	struct coap_oscore_init_params params = {
		.master_secret = oscore_master_secret,
		.master_secret_len = sizeof(oscore_master_secret),
		.sender_id = sender_id,
		.sender_id_len = sender_id_len,
		.recipient_id = recipient_id,
		.recipient_id_len = recipient_id_len,
		.master_salt = oscore_master_salt,
		.master_salt_len = sizeof(oscore_master_salt),
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = true,
	};

	return coap_oscore_context_add_expiring(&params, lifetime_ms);
}

/* An expiring context stops matching its Recipient ID once its lifetime has
 * passed, and its slot is reused by the next add when the pool is full.
 */
ZTEST(coap_oscore, test_oscore_context_expiring_reclaimed)
{
	static const uint8_t client_c_id[] = {0x05};
	static const uint8_t server_c_id[] = {0x06};
	struct coap_oscore_context *ctx_b = NULL;
	struct coap_oscore_context *ctx_c = NULL;
	int ret;

	zassert_equal(CONFIG_COAP_OSCORE_MAX_CONTEXTS, 2,
		      "This test assumes a pool of exactly two contexts");

	ret = oscore_make_expiring_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					      oscore_client_id, sizeof(oscore_client_id), 0U);
	zassert_equal(ret, -EINVAL, "A zero lifetime must be rejected (%d)", ret);

	ret = oscore_make_expiring_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					      oscore_client_id, sizeof(oscore_client_id), 100U);
	zassert_ok(ret, "Expiring context add should succeed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_b_id, sizeof(oscore_server_b_id),
				     oscore_client_b_id, sizeof(oscore_client_b_id), &ctx_b);
	zassert_ok(ret, "Second context add should succeed (%d)", ret);
	zassert_true(coap_oscore_recipient_id_in_use(oscore_client_id, sizeof(oscore_client_id)));

	ret = oscore_make_server_ctx(server_c_id, sizeof(server_c_id), client_c_id,
				     sizeof(client_c_id), &ctx_c);
	zassert_equal(ret, -ENOMEM, "Unexpired context must not be reclaimed (%d)", ret);

	k_msleep(150);

	zassert_false(coap_oscore_recipient_id_in_use(oscore_client_id, sizeof(oscore_client_id)),
		      "Expired context must not match its Recipient ID");
	zassert_true(coap_oscore_recipient_id_in_use(oscore_client_b_id,
						     sizeof(oscore_client_b_id)),
		     "Non-expiring context must keep matching");

	ret = oscore_make_server_ctx(server_c_id, sizeof(server_c_id), client_c_id,
				     sizeof(client_c_id), &ctx_c);
	zassert_ok(ret, "Expired context slot should be reclaimed (%d)", ret);

	zassert_ok(coap_oscore_context_remove(ctx_b), "Should remove second context");
	zassert_ok(coap_oscore_context_remove(ctx_c), "Should remove third context");
}

/* An expired context still referenced by an exchange or observer keeps its slot
 * until the reference is released.
 */
ZTEST(coap_oscore, test_oscore_context_expiring_held_reference)
{
	static const uint8_t client_c_id[] = {0x05};
	static const uint8_t server_c_id[] = {0x06};
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t protected[COAP_BUF_SIZE];
	uint8_t plain[COAP_BUF_SIZE];
	uint8_t token[] = {0x11, 0x12, 0x13, 0x14};
	uint32_t protected_len = sizeof(protected);
	uint32_t plain_len = sizeof(plain);
	struct context *client = &oscore_client_uctx;
	struct coap_oscore_context *held = NULL;
	struct coap_oscore_context *ctx_b = NULL;
	struct coap_oscore_context *ctx_c = NULL;
	struct coap_packet req;
	struct coap_packet preq;
	uint8_t error_code;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_expiring_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					      oscore_client_id, sizeof(oscore_client_id), 100U);
	zassert_ok(ret, "Expiring context add should succeed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_b_id, sizeof(oscore_server_b_id),
				     oscore_client_b_id, sizeof(oscore_client_b_id), &ctx_b);
	zassert_ok(ret, "Second context add should succeed (%d)", ret);

	/* A verified request leaves the context referenced, as an exchange does. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x9001, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	zassert_equal(coap2oscore(req.data, req.offset, protected, &protected_len, client), ok,
		      "Failed to protect request");
	ret = coap_packet_parse(&preq, protected, protected_len, NULL, 0);
	zassert_ok(ret, "Failed to parse protected request (%d)", ret);
	ret = coap_oscore_verify(&preq, protected, protected_len, plain, &plain_len, &held,
				 &error_code, NULL);
	zassert_ok(ret, "Request verify failed (%d)", ret);
	zassert_not_null(held, "Verified request must return its context");

	k_msleep(150);

	ret = oscore_make_server_ctx(server_c_id, sizeof(server_c_id), client_c_id,
				     sizeof(client_c_id), &ctx_c);
	zassert_equal(ret, -ENOMEM, "Referenced expired context must not be reclaimed (%d)", ret);

	zassert_ok(coap_oscore_context_dec_refcount(held));
	ret = oscore_make_server_ctx(server_c_id, sizeof(server_c_id), client_c_id,
				     sizeof(client_c_id), &ctx_c);
	zassert_ok(ret, "Released expired context should be reclaimed (%d)", ret);

	zassert_ok(coap_oscore_context_remove(ctx_b), "Should remove second context");
	zassert_ok(coap_oscore_context_remove(ctx_c), "Should remove third context");
}

/* A verified request restarts the idle lifetime of an expiring context. */
ZTEST(coap_oscore, test_oscore_context_expiring_refreshed_by_request)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t rawbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	uint8_t token[] = {0x21, 0x22, 0x23, 0x24};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	int sock;
	int len;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_expiring_server_ctx(oscore_server_id, sizeof(oscore_server_id),
					      oscore_client_id, sizeof(oscore_client_id), 500U);
	zassert_ok(ret, "Expiring context add should succeed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);
	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	k_msleep(300);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x9101, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);
	len = oscore_recv(sock, LONG_TIMEOUT, rawbuf, sizeof(rawbuf));
	zassert_true(len > 0, "Timed out waiting for response (%d)", len);
	ret = oscore_verify_raw(rawbuf, len, client, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Response verify/parse failed (%d)", ret);

	/* Past the lifetime counted from the add, within the one from the request. */
	k_msleep(300);
	zassert_true(coap_oscore_recipient_id_in_use(oscore_client_id, sizeof(oscore_client_id)),
		     "Verified request must restart the lifetime");

	k_msleep(300);
	zassert_false(coap_oscore_recipient_id_in_use(oscore_client_id, sizeof(oscore_client_id)),
		      "Context must expire after its idle lifetime");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
}

/* An expiring context whose Sender Sequence Number is exhausted answers 4.01 and
 * expires at once, so its slot is reused without waiting for the idle lifetime.
 */
ZTEST(coap_oscore, test_oscore_context_expiring_ssn_exhausted)
{
	static const uint8_t client_c_id[] = {0x05};
	static const uint8_t server_c_id[] = {0x06};
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t token[] = {0x31, 0x32, 0x33, 0x34};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client = &oscore_client_uctx;
	struct coap_oscore_context *ctx_b = NULL;
	struct coap_oscore_context *ctx_c = NULL;
	struct coap_packet req;
	struct coap_packet rsp;
	struct nvm_key_t nvm_key = {
		.sender_id = {.len = sizeof(oscore_server_id), .ptr = (uint8_t *)oscore_server_id},
		.recipient_id = {.len = sizeof(oscore_client_id),
				 .ptr = (uint8_t *)oscore_client_id},
		.id_context = {.len = 0, .ptr = NULL},
	};
	/* A reused context restores its Sender Sequence Number from NVM, which
	 * places the server at the limit.
	 */
	struct coap_oscore_init_params params = {
		.master_secret = oscore_master_secret,
		.master_secret_len = sizeof(oscore_master_secret),
		.sender_id = oscore_server_id,
		.sender_id_len = sizeof(oscore_server_id),
		.recipient_id = oscore_client_id,
		.recipient_id_len = sizeof(oscore_client_id),
		.master_salt = oscore_master_salt,
		.master_salt_len = sizeof(oscore_master_salt),
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = false,
	};
	int sock;
	int ret;

#if defined(CONFIG_SETTINGS)
	if (settings_subsys_init() != 0) {
		ztest_test_skip();
	}
#endif

	zassert_equal(nvm_write_ssn(&nvm_key, OSCORE_SSN_OVERFLOW_VALUE), ok,
		      "Failed to seed SSN in NVM");

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = coap_oscore_context_add_expiring(&params, 60000U);
	zassert_ok(ret, "Expiring context add should succeed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_b_id, sizeof(oscore_server_b_id),
				     oscore_client_b_id, sizeof(oscore_client_b_id), &ctx_b);
	zassert_ok(ret, "Second context add should succeed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);
	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x9201, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for response (%d)", ret);
	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse response (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp), "Error response must be plaintext");
	zassert_equal(coap_header_get_code(&rsp), COAP_RESPONSE_CODE_UNAUTHORIZED,
		      "Expected 4.01 Unauthorized, got %u", coap_header_get_code(&rsp));

	zassert_false(coap_oscore_recipient_id_in_use(oscore_client_id, sizeof(oscore_client_id)),
		      "Exhausted context must expire at once");
	ret = oscore_make_server_ctx(server_c_id, sizeof(server_c_id), client_c_id,
				     sizeof(client_c_id), &ctx_c);
	zassert_ok(ret, "Exhausted context slot should be reclaimed (%d)", ret);

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(ctx_b), "Should remove second context");
	zassert_ok(coap_oscore_context_remove(ctx_c), "Should remove third context");
}

/* The critical options of the inner message are checked once the request is
 * decrypted. A Confirmable request with an Accept option of an invalid length
 * gets a protected 4.02 (Bad Option), a Non-confirmable one is rejected.
 */
ZTEST(coap_oscore, test_oscore_inner_critical_option_invalid_length)
{
	static const uint8_t accept[] = {0x00, 0x00, 0x00};
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	uint8_t token[] = {0x51, 0x52, 0x53, 0x54};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	int sock;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x2101, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = coap_packet_append_option(&req, COAP_OPTION_ACCEPT, accept, sizeof(accept));
	zassert_ok(ret, "Failed to append Accept option (%d)", ret);

	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_equal(ret, 0, "OSCORE response verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_BAD_OPTION,
		      "Unexpected inner response code");

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_NON_CON,
				   COAP_METHOD_GET, token, sizeof(token), 0x2102, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = coap_packet_append_option(&req, COAP_OPTION_ACCEPT, accept, sizeof(accept));
	zassert_ok(ret, "Failed to append Accept option (%d)", ret);

	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_equal(ret, -ETIMEDOUT, "Non-confirmable request was answered (%d)", ret);

	/* The rejected requests leave the service usable. */
	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x2103, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);

	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	inner_len = sizeof(innerbuf);
	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zassert_equal(ret, 0, "OSCORE response verify/parse failed (%d)", ret);
	zassert_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
		      "Unexpected inner response code");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* Add unprotected options in front of and after the OSCORE option of a
 * protected message, like an on-path attacker could. before_code is the number
 * of the last option in front.
 */
static int oscore_add_outer_options(const uint8_t *protected, size_t protected_len,
				    const uint8_t *before, size_t before_len, uint8_t before_code,
				    const uint8_t *after, size_t after_len, uint8_t *msg,
				    size_t *msg_len)
{
	size_t oscore_pos = 4U + (protected[0] & 0x0FU);
	size_t oscore_len;
	size_t len = 0;

	/* The OSCORE option has to be the only one, with a short delta and length. */
	if ((protected[oscore_pos] >> 4) != COAP_OPTION_OSCORE ||
	    (protected[oscore_pos] & 0x0FU) >= 13U ||
	    (protected_len + before_len + after_len) > *msg_len) {
		return -EINVAL;
	}

	oscore_len = 1U + (protected[oscore_pos] & 0x0FU);

	memcpy(&msg[len], protected, oscore_pos);
	len += oscore_pos;
	memcpy(&msg[len], before, before_len);
	len += before_len;
	memcpy(&msg[len], &protected[oscore_pos], oscore_len);
	msg[len] -= before_code << 4;
	len += oscore_len;
	memcpy(&msg[len], after, after_len);
	len += after_len;
	memcpy(&msg[len], &protected[oscore_pos + oscore_len],
	       protected_len - oscore_pos - oscore_len);
	len += protected_len - oscore_pos - oscore_len;

	*msg_len = len;

	return 0;
}

/* RFC 8613 Section 8.2: Class E options of the unprotected message are
 * discarded and Class U options are kept. The resource records the options of
 * the request it gets.
 */
ZTEST(coap_oscore, test_oscore_outer_class_e_options_discarded)
{
	/* If-Match (empty), Uri-Host "h" */
	static const uint8_t before[] = { 0x10, 0x21, 'h' };
	/* Uri-Path "zz", Uri-Query "q", Proxy-Scheme "c" */
	static const uint8_t after[] = { 0x22, 'z', 'z', 0x41, 'q', 0xD1, 0x0B, 'c' };
	/* Option 65000 (empty), with a delta of two extended bytes */
	static const uint8_t after_long[] = { 0xE0, 0xFC, 0xD2 };
	/* If-Match of 9 bytes, If-None-Match "x", If-None-Match again */
	static const uint8_t before_bad[] = { 0x19, 'm', 'm', 'm', 'm', 'm', 'm', 'm', 'm', 'm',
					      0x41, 'x', 0x00 };
	/* Accept of 3 bytes, Accept again */
	static const uint8_t after_bad[] = { 0x83, 0x00, 0x00, 0x00, 0x00 };
	static const struct {
		const uint8_t *before;
		size_t before_len;
		uint8_t before_code;
		const uint8_t *after;
		size_t after_len;
		int class_u;
	} cases[] = {
		{ NULL, 0U, 0U, after, 3U, 0 },
		{ before, 1U, COAP_OPTION_IF_MATCH, NULL, 0U, 0 },
		{ before, sizeof(before), COAP_OPTION_URI_HOST, after, sizeof(after), 1 },
		{ NULL, 0U, 0U, after_long, sizeof(after_long), 0 },
		{ before_bad, sizeof(before_bad), COAP_OPTION_IF_NONE_MATCH, NULL, 0U, 0 },
		{ NULL, 0U, 0U, after_bad, sizeof(after_bad), 0 },
	};
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint8_t protected[COAP_BUF_SIZE];
	uint8_t msg[COAP_BUF_SIZE];
	uint8_t token[] = { 0x61, 0x62, 0x63, 0x64 };
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet inner;
	int sock;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ARRAY_FOR_EACH(cases, i) {
		uint32_t protected_len = sizeof(protected);
		uint32_t inner_len = sizeof(innerbuf);
		size_t msg_len = sizeof(msg);

		ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON,
					   COAP_METHOD_GET, token, sizeof(token), 0x2301 + i,
					   "opts", -1);
		zassert_ok(ret, "Failed to build request %zu (%d)", i, ret);
		zassert_equal(coap2oscore(req.data, req.offset, protected, &protected_len,
					  client_ctx),
			      ok, "Failed to protect request %zu", i);

		ret = oscore_add_outer_options(protected, protected_len, cases[i].before,
					       cases[i].before_len, cases[i].before_code,
					       cases[i].after, cases[i].after_len, msg, &msg_len);
		zassert_ok(ret, "Failed to add options to request %zu (%d)", i, ret);

		memset(&oscore_seen_options, 0, sizeof(oscore_seen_options));

		ret = zsock_sendto(sock, msg, msg_len, 0, (const struct net_sockaddr *)&dst,
				   sizeof(dst));
		zassert_equal(ret, msg_len, "Failed to send request %zu (%d)", i, -errno);

		ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len,
					 &inner);
		zexpect_equal(ret, 0, "OSCORE response %zu verify/parse failed (%d)", i, ret);
		if (ret != 0) {
			continue;
		}

		zexpect_equal(coap_header_get_code(&inner), COAP_RESPONSE_CODE_CONTENT,
			      "Unexpected inner response code %u for request %zu",
			      coap_header_get_code(&inner), i);
		zexpect_true(oscore_seen_options.valid, "Request %zu did not reach the resource",
			     i);
		zexpect_equal(oscore_seen_options.if_match, 0, "If-Match in request %zu", i);
		zexpect_equal(oscore_seen_options.uri_path, 1, "%d Uri-Path in request %zu",
			      oscore_seen_options.uri_path, i);
		zexpect_equal(oscore_seen_options.uri_query, 0, "Uri-Query in request %zu", i);
		zexpect_equal(oscore_seen_options.unassigned, 0, "Option %u in request %zu",
			      OSCORE_TEST_UNASSIGNED_OPTION, i);
		zexpect_equal(oscore_seen_options.uri_host, cases[i].class_u,
			      "%d Uri-Host in request %zu", oscore_seen_options.uri_host, i);
		zexpect_equal(oscore_seen_options.proxy_scheme, cases[i].class_u,
			      "%d Proxy-Scheme in request %zu", oscore_seen_options.proxy_scheme,
			      i);
	}

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* An outer option with a length of two extended bytes is discarded as well. */
ZTEST(coap_oscore, test_oscore_outer_option_long_value_discarded)
{
	/* Option 65000 with a value of 300 bytes */
	static const uint8_t hdr[] = { 0xEE, 0xFC, 0xD2, 0x00, 0x1F };
	static uint8_t after[sizeof(hdr) + 300U];
	static uint8_t msg[COAP_BUF_SIZE + sizeof(after)];
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint8_t protected[COAP_BUF_SIZE];
	uint8_t token[] = { 0x71, 0x72, 0x73, 0x74 };
	uint32_t protected_len = sizeof(protected);
	uint32_t inner_len = sizeof(innerbuf);
	size_t msg_len = sizeof(msg);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_oscore_context *server_ctx = NULL;
	struct coap_oscore_context *ctx = NULL;
	struct coap_option options[2];
	struct coap_packet req;
	struct coap_packet outer;
	struct coap_packet inner;
	uint8_t error_code = 0U;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &server_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x2401, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	zassert_equal(coap2oscore(req.data, req.offset, protected, &protected_len, client_ctx), ok,
		      "Failed to protect request");

	memcpy(after, hdr, sizeof(hdr));
	memset(&after[sizeof(hdr)], 0xFF, sizeof(after) - sizeof(hdr));

	ret = oscore_add_outer_options(protected, protected_len, NULL, 0U, 0U, after,
				       sizeof(after), msg, &msg_len);
	zassert_ok(ret, "Failed to add the option (%d)", ret);

	ret = coap_packet_parse(&outer, msg, msg_len, NULL, 0);
	zassert_ok(ret, "Failed to parse the protected message (%d)", ret);

	ret = coap_oscore_verify(&outer, msg, msg_len, innerbuf, &inner_len, &ctx, &error_code,
				 NULL);
	zexpect_ok(ret, "Verification failed (%d), code %u", ret, error_code);
	if (ret == 0) {
		zexpect_equal_ptr(ctx, server_ctx, "Wrong context");
		zexpect_ok(coap_packet_parse(&inner, innerbuf, inner_len, NULL, 0),
			   "Failed to parse the decrypted message");
		zexpect_equal(coap_find_options(&inner, COAP_OPTION_URI_PATH, options,
						ARRAY_SIZE(options)),
			      1, "Wrong number of Uri-Path options");
		zexpect_equal(coap_find_options(&inner, OSCORE_TEST_UNASSIGNED_OPTION, options,
						ARRAY_SIZE(options)),
			      0, "Outer option in the decrypted message");
		(void)coap_oscore_context_dec_refcount(ctx);
	}

	zassert_ok(coap_oscore_context_remove(server_ctx), "Should remove server context");
}

/* RFC 7252 Sections 5.4.1 and 5.4.5: a CON request with a repeated OSCORE
 * option is answered with an unprotected 4.02 (Bad Option), a NON request
 * gets no reply.
 */
ZTEST(coap_oscore, test_oscore_outer_oscore_option_repeated)
{
	/* OSCORE (empty) */
	static const uint8_t after[] = { 0x00 };
	static const uint8_t types[] = { COAP_TYPE_CON, COAP_TYPE_NON_CON };
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t protected[COAP_BUF_SIZE];
	uint8_t msg[COAP_BUF_SIZE];
	uint8_t token[] = { 0x81, 0x82, 0x83, 0x84 };
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_packet req;
	struct coap_packet rsp;
	int sock;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	memset(&oscore_seen_options, 0, sizeof(oscore_seen_options));

	ARRAY_FOR_EACH(types, i) {
		uint32_t protected_len = sizeof(protected);
		size_t msg_len = sizeof(msg);

		ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), types[i], COAP_METHOD_GET,
					   token, sizeof(token), 0x2501 + i, "opts", -1);
		zassert_ok(ret, "Failed to build request %zu (%d)", i, ret);
		zassert_equal(coap2oscore(req.data, req.offset, protected, &protected_len,
					  client_ctx),
			      ok, "Failed to protect request %zu", i);

		ret = oscore_add_outer_options(protected, protected_len, NULL, 0U, 0U, after,
					       sizeof(after), msg, &msg_len);
		zassert_ok(ret, "Failed to add the option to request %zu (%d)", i, ret);

		ret = zsock_sendto(sock, msg, msg_len, 0, (const struct net_sockaddr *)&dst,
				   sizeof(dst));
		zassert_equal(ret, msg_len, "Failed to send request %zu (%d)", i, -errno);

		if (types[i] != COAP_TYPE_CON) {
			ret = oscore_recv(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
			zexpect_equal(ret, -ETIMEDOUT, "Reply to the NON request (%d)", ret);
			continue;
		}

		ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
		zexpect_true(ret > 0, "Timed out waiting for response (%d)", ret);
		if (ret > 0) {
			zexpect_ok(coap_packet_parse(&rsp, recvbuf, ret, NULL, 0),
				   "Failed to parse response");
			zexpect_false(coap_oscore_msg_has_oscore(&rsp),
				      "Response must be plaintext");
			zexpect_equal(coap_header_get_code(&rsp), COAP_RESPONSE_CODE_BAD_OPTION,
				      "Expected 4.02 Bad Option, got %u",
				      coap_header_get_code(&rsp));
		}
	}

	zexpect_false(oscore_seen_options.valid, "Request reached the resource");

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* A malformed option list in the unprotected message fails the verification
 * with 4.00 (Bad Request).
 */
ZTEST(coap_oscore, test_oscore_outer_options_malformed)
{
	static const struct {
		uint8_t data[8];
		uint8_t len;
	} cases[] = {
		/* Header cut short */
		{ { 0x40, 0x01, 0x12 }, 3U },
		/* Token past the end */
		{ { 0x48, 0x01, 0x12, 0x34, 0x00 }, 5U },
		/* Reserved delta and length */
		{ { 0x40, 0x01, 0x12, 0x34, 0xF0 }, 5U },
		{ { 0x40, 0x01, 0x12, 0x34, 0x0F }, 5U },
		/* Extended delta and length cut short */
		{ { 0x40, 0x01, 0x12, 0x34, 0xD0 }, 5U },
		{ { 0x40, 0x01, 0x12, 0x34, 0xE0, 0x00 }, 6U },
		{ { 0x40, 0x01, 0x12, 0x34, 0x0D }, 5U },
		{ { 0x40, 0x01, 0x12, 0x34, 0x0E, 0x00 }, 6U },
		/* Value past the end */
		{ { 0x40, 0x01, 0x12, 0x34, 0x92, 0x01 }, 6U },
		/* Delta past 65535 */
		{ { 0x40, 0x01, 0x12, 0x34, 0x90, 0xE0, 0xFF, 0xFF }, 8U },
		/* Option number past 65535 */
		{ { 0x40, 0x01, 0x12, 0x34, 0x90, 0xE0, 0xFE, 0xF2 }, 8U },
	};
	/* Empty CON GET with an empty OSCORE option, to pass the checks in front. */
	uint8_t valid[] = { 0x40, 0x01, 0x12, 0x34, 0x90 };
	uint8_t innerbuf[COAP_BUF_SIZE];
	struct coap_packet outer;
	int ret;

	ret = coap_packet_parse(&outer, valid, sizeof(valid), NULL, 0);
	zassert_ok(ret, "Failed to parse the message (%d)", ret);

	ARRAY_FOR_EACH(cases, i) {
		struct coap_oscore_context *ctx = NULL;
		uint32_t inner_len = sizeof(innerbuf);
		uint8_t error_code = 0U;
		uint8_t msg[sizeof(cases[i].data)];

		memcpy(msg, cases[i].data, cases[i].len);

		ret = coap_oscore_verify(&outer, msg, cases[i].len, innerbuf, &inner_len, &ctx,
					 &error_code, NULL);
		zexpect_equal(ret, -EINVAL, "Wrong result %d for message %zu", ret, i);
		zexpect_equal(error_code, COAP_RESPONSE_CODE_BAD_REQUEST,
			      "Wrong code %u for message %zu", error_code, i);
		zexpect_is_null(ctx, "Context set for message %zu", i);
	}
}

/* RFC 8613 Section 2: an OSCORE option longer than 255 bytes fails the
 * verification with 4.02 (Bad Option).
 */
ZTEST(coap_oscore, test_oscore_outer_oscore_option_too_long)
{
	/* Empty CON GET with an OSCORE option of 256 bytes */
	static const uint8_t hdr[] = { 0x40, 0x01, 0x12, 0x34, 0x9D, 0xF3 };
	static uint8_t msg[sizeof(hdr) + 256U];
	/* Empty CON GET with an empty OSCORE option, to pass the checks in front. */
	uint8_t valid[] = { 0x40, 0x01, 0x12, 0x34, 0x90 };
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	struct coap_oscore_context *ctx = NULL;
	struct coap_packet outer;
	uint8_t error_code = 0U;
	int ret;

	ret = coap_packet_parse(&outer, valid, sizeof(valid), NULL, 0);
	zassert_ok(ret, "Failed to parse the message (%d)", ret);

	memset(msg, 0, sizeof(msg));
	memcpy(msg, hdr, sizeof(hdr));

	ret = coap_oscore_verify(&outer, msg, sizeof(msg), innerbuf, &inner_len, &ctx,
				 &error_code, NULL);
	zassert_equal(ret, -ENOTSUP, "Wrong result %d", ret);
	zassert_equal(error_code, COAP_RESPONSE_CODE_BAD_OPTION, "Wrong code %u", error_code);
	zassert_is_null(ctx, "Context set");
}

/* A verified request that finds the exchange cache full is answered with a
 * protected 5.03 (Service Unavailable).
 */
ZTEST(coap_oscore, test_oscore_exchange_cache_full_response_protected)
{
	struct net_sockaddr_in6 other = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1}}},
		.sin6_port = net_htons(5683),
	};
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	uint8_t token[] = {0x61, 0x62, 0x63, 0x64};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_oscore_exchange *cache;
	struct coap_packet req;
	struct coap_packet inner;
	uint8_t added;
	int sock;
	int ret;

	ret = oscore_make_client_ctx(oscore_client_id, sizeof(oscore_client_id), oscore_server_id,
				     sizeof(oscore_server_id), true, client_ctx);
	zassert_ok(ret, "Client context init failed (%d)", ret);
	ret = oscore_make_server_ctx(oscore_server_id, sizeof(oscore_server_id), oscore_client_id,
				     sizeof(oscore_client_id), &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);

	ret = coap_service_start(&oscore_secure_service);
	zassert_ok(ret, "Failed to start service (%d)", ret);

	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x2201, "e2e", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);

	/* Take the free entries with exchanges of another peer. Nothing below
	 * may end the test before they are released.
	 */
	cache = oscore_secure_service.data->oscore_exchange_cache;
	for (added = 0U; added < CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE; added++) {
		ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&other,
					       sizeof(other), &added, sizeof(added),
					       oscore_secure_service_ctx);
		if (ret < 0) {
			break;
		}
	}

	ret = coap_oscore_exchange_add(cache, (struct net_sockaddr *)&other, sizeof(other),
				       &added, sizeof(added), oscore_secure_service_ctx);
	zexpect_equal(ret, -ENOMEM, "Exchange cache is not full (%d)", ret);

	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zexpect_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv_verify(sock, LONG_TIMEOUT, client_ctx, innerbuf, &inner_len, &inner);
	zexpect_equal(ret, 0, "OSCORE response verify/parse failed (%d)", ret);
	if (ret == 0) {
		zexpect_equal(coap_header_get_code(&inner),
			      COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE,
			      "Unexpected inner response code");
	}

	/* The entry with the token "added" is released too, in case the cache
	 * was not full.
	 */
	for (uint16_t i = 0U; i <= added; i++) {
		uint8_t exchange_token = (uint8_t)i;

		coap_oscore_exchange_remove(cache, (struct net_sockaddr *)&other, sizeof(other),
					    &exchange_token, sizeof(exchange_token));
	}

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx),
		   "Should remove server context");
	oscore_secure_service_ctx = NULL;
}

/* RFC 8613, section 2: the OSCORE option value is at most 255 bytes long. */
ZTEST(coap_oscore, test_oscore_option_length_range)
{
	static uint8_t value[256];
	static uint8_t buf[300];
	struct coap_packet cpkt;
	uint16_t bad = 0U;

	zassert_ok(coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0,
				    NULL, COAP_METHOD_POST, 0x1234));
	zassert_ok(coap_packet_append_option(&cpkt, COAP_OPTION_OSCORE, value, 255U));
	zassert_ok(coap_check_unsupported_critical_options(&cpkt, &bad));

	zassert_ok(coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0,
				    NULL, COAP_METHOD_POST, 0x1234));
	zassert_ok(coap_packet_append_option(&cpkt, COAP_OPTION_OSCORE, value, sizeof(value)));
	zassert_equal(coap_check_unsupported_critical_options(&cpkt, &bad), -ENOTSUP);
	zassert_equal(bad, COAP_OPTION_OSCORE);
}

/* RFC 7252, section 5.4.5: the OSCORE option is not repeatable. */
ZTEST(coap_oscore, test_oscore_option_repeated)
{
	static const uint8_t value[] = {0x09};
	struct coap_packet cpkt;
	uint8_t buf[COAP_BUF_SIZE];
	uint16_t bad = 0U;

	zassert_ok(coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0,
				    NULL, COAP_METHOD_POST, 0x1234));
	zassert_ok(coap_packet_append_option(&cpkt, COAP_OPTION_OSCORE, value, sizeof(value)));
	zassert_ok(coap_check_unsupported_critical_options(&cpkt, &bad));

	zassert_ok(coap_packet_append_option(&cpkt, COAP_OPTION_OSCORE, value, sizeof(value)));
	zassert_equal(coap_check_unsupported_critical_options(&cpkt, &bad), -ENOTSUP);
	zassert_equal(bad, COAP_OPTION_OSCORE);
}

/* Send a request without OSCORE and return the code of the reply, which must be
 * without OSCORE too: an Acknowledgment for a Confirmable request, else
 * Non-confirmable.
 */
static int oscore_plain_exchange(int sock, const struct net_sockaddr_in6 *dst, uint8_t type,
				 uint8_t code, uint16_t id, const char *uri)
{
	uint8_t token[] = {0xD0, 0xD1, (uint8_t)(id >> 8), (uint8_t)id};
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	struct coap_packet req;
	struct coap_packet rsp;
	int ret;

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), type, code, token, sizeof(token),
				   id, uri, -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_plain(sock, dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "No reply (%d)", ret);

	ret = coap_packet_parse(&rsp, recvbuf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse response (%d)", ret);
	zassert_false(coap_oscore_msg_has_oscore(&rsp), "Response to a plain request has OSCORE");
	zassert_equal(coap_header_get_type(&rsp),
		      type == COAP_TYPE_CON ? COAP_TYPE_ACK : COAP_TYPE_NON_CON);

	return coap_header_get_code(&rsp);
}

/* Send raw bytes of a protected request and return the inner code of the
 * protected reply, or -ENOMSG when the reply has no OSCORE.
 */
static int oscore_raw_exchange(int sock, const struct net_sockaddr_in6 *dst,
			       struct context *client_ctx, const uint8_t *msg, uint32_t msg_len)
{
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t innerbuf[COAP_BUF_SIZE];
	uint32_t inner_len = sizeof(innerbuf);
	struct coap_packet outer;
	struct coap_packet inner;
	int len;
	int ret;

	ret = zsock_sendto(sock, msg, msg_len, 0, (const struct net_sockaddr *)dst, sizeof(*dst));
	zassert_equal(ret, (int)msg_len, "Failed to send (%d)", -errno);

	len = oscore_recv(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	if (len < 0) {
		return len;
	}

	ret = coap_packet_parse(&outer, recvbuf, len, NULL, 0);
	zassert_ok(ret, "Failed to parse response (%d)", ret);

	if (!coap_oscore_msg_has_oscore(&outer)) {
		return -ENOMSG;
	}

	ret = oscore_verify_raw(recvbuf, len, client_ctx, innerbuf, &inner_len, &inner);
	zassert_ok(ret, "Response does not verify (%d)", ret);

	return coap_header_get_code(&inner);
}

/* Protect a GET request, as the bytes that go on the wire. */
static void oscore_protect_get(struct context *client_ctx, const char *uri, uint16_t id,
			       uint8_t *out, uint32_t *out_len)
{
	uint8_t token[] = {0xE0, 0xE1, (uint8_t)(id >> 8), (uint8_t)id};
	uint8_t reqbuf[COAP_BUF_SIZE];
	struct coap_packet req;
	int ret;

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), id, uri, -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	zassert_equal(coap2oscore(req.data, req.offset, out, out_len, client_ctx), ok,
		      "Failed to protect the request");
}

/* A resource handler sees which context protected a request. */
ZTEST(coap_oscore, test_oscore_handler_gets_request_context)
{
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	uint8_t msg[COAP_BUF_SIZE];
	uint32_t msg_len = sizeof(msg);
	int sock = oscore_mixed_start(client_ctx);

	oscore_seen_ctx = NULL;

	oscore_protect_get(client_ctx, "ctx", 0x7101, msg, &msg_len);
	zassert_equal(oscore_raw_exchange(sock, &dst, client_ctx, msg, msg_len),
		      COAP_RESPONSE_CODE_CONTENT);
	zassert_equal_ptr(oscore_seen_ctx, oscore_mixed_service_ctx,
			  "Handler must see the context of the request");

	oscore_mixed_stop(sock);
}

/*
 * A resource that requires OSCORE on a service that does not: a request without
 * OSCORE gets 4.01 without reaching the handler, whatever its method and type.
 */
ZTEST(coap_oscore, test_oscore_resource_required_rejects_plaintext)
{
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	uint8_t msg[COAP_BUF_SIZE];
	uint32_t msg_len = sizeof(msg);
	int sock = oscore_mixed_start(client_ctx);

	oscore_seen_requests = 0;

	zassert_equal(oscore_plain_exchange(sock, &dst, COAP_TYPE_CON, COAP_METHOD_GET, 0x7201,
					    "protected"),
		      COAP_RESPONSE_CODE_UNAUTHORIZED);
	/* The resource has no handler for PUT: 4.01, not 4.05. */
	zassert_equal(oscore_plain_exchange(sock, &dst, COAP_TYPE_CON, COAP_METHOD_PUT, 0x7202,
					    "protected"),
		      COAP_RESPONSE_CODE_UNAUTHORIZED);
	zassert_equal(oscore_plain_exchange(sock, &dst, COAP_TYPE_NON_CON, COAP_METHOD_GET, 0x7203,
					    "protected"),
		      COAP_RESPONSE_CODE_UNAUTHORIZED);
	zassert_equal(oscore_seen_requests, 0, "Handler ran for a request without OSCORE");

	oscore_protect_get(client_ctx, "protected", 0x7204, msg, &msg_len);
	zassert_equal(oscore_raw_exchange(sock, &dst, client_ctx, msg, msg_len),
		      COAP_RESPONSE_CODE_CONTENT);

	oscore_mixed_stop(sock);
}

/*
 * A handler that returns -EACCES for a protected request: the 4.01 is protected
 * and ends the exchange, so more of them than the exchange cache holds are
 * answered.
 */
ZTEST(coap_oscore, test_oscore_handler_denies_protected_request)
{
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	uint8_t msg[COAP_BUF_SIZE];
	uint32_t msg_len;
	int sock = oscore_mixed_start(client_ctx);

	for (int i = 0; i <= CONFIG_COAP_OSCORE_EXCHANGE_CACHE_SIZE; i++) {
		msg_len = sizeof(msg);
		oscore_protect_get(client_ctx, "denied", 0x7210 + i, msg, &msg_len);
		zassert_equal(oscore_raw_exchange(sock, &dst, client_ctx, msg, msg_len),
			      COAP_RESPONSE_CODE_UNAUTHORIZED, "Request %d", i);
	}

	oscore_mixed_stop(sock);
}

/*
 * A separate response for a resource that requires OSCORE is not sent when the
 * exchange that says how to protect it is gone.
 */
ZTEST(coap_oscore, test_oscore_resource_required_deferred_after_expiry_dropped)
{
	uint8_t reqbuf[COAP_BUF_SIZE];
	uint8_t recvbuf[COAP_BUF_SIZE];
	uint8_t token[] = {0x1A, 0x2B, 0x3C, 0x4E};
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_mixed_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct coap_oscore_exchange *entry;
	struct coap_packet req;
	int sock = oscore_mixed_start(client_ctx);
	int ret;

	oscore_deferred.valid = false;

	ret = oscore_build_request(&req, reqbuf, sizeof(reqbuf), COAP_TYPE_CON, COAP_METHOD_GET,
				   token, sizeof(token), 0x7301, "separatep", -1);
	zassert_ok(ret, "Failed to build request (%d)", ret);
	ret = oscore_send_protected(sock, client_ctx, &dst, &req);
	zassert_ok(ret, "Failed to send request (%d)", ret);

	ret = oscore_recv(sock, LONG_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_true(ret > 0, "Timed out waiting for empty ACK (%d)", ret);
	zassert_true(oscore_deferred.valid, "Separate handler must have run");

	entry = coap_oscore_exchange_find(oscore_mixed_service.data->oscore_exchange_cache,
					  net_sad(&oscore_deferred.addr), oscore_deferred.addr_len,
					  oscore_deferred.token, oscore_deferred.tkl);
	zassert_not_null(entry, "Exchange must exist before expiry");
	entry->timestamp = k_uptime_get() - CONFIG_COAP_OSCORE_EXCHANGE_LIFETIME_MS - 1000;

	ret = oscore_send_deferred_response(&oscore_separate_protected_resource);
	zassert_equal(ret, -EACCES, "Response must not be sent without OSCORE (%d)", ret);
	ret = oscore_recv(sock, SHORT_TIMEOUT, recvbuf, sizeof(recvbuf));
	zassert_equal(ret, -ETIMEDOUT, "Nothing may be sent (%d)", ret);

	oscore_mixed_stop(sock);
}

/* Rewrite the OSCORE option of a protected request that has no other option:
 * without its kid context, or with the first byte of it changed.
 */
static void oscore_edit_kid_context(uint8_t *msg, uint32_t *msg_len, bool strip)
{
	struct coap_packet outer;
	uint8_t *opt;
	uint8_t opt_len;
	uint8_t piv_len;
	uint8_t ctx_len;

	zassert_ok(coap_packet_parse(&outer, msg, *msg_len, NULL, 0));
	opt = msg + outer.hdr_len;
	zassert_equal(opt[0] >> 4, COAP_OSCORE_OPTION, "OSCORE must be the first option");
	opt_len = opt[0] & 0x0F;
	zassert_true(opt_len < 13 && opt_len + 1 == outer.opt_len, "Unexpected options");
	zassert_true((opt[1] & 0x10) != 0, "Request must carry a kid context");

	piv_len = opt[1] & 0x07;
	ctx_len = opt[2 + piv_len];

	if (!strip) {
		opt[3 + piv_len] ^= 0xFF;
		return;
	}

	opt[1] &= ~0x10;
	opt[0] = (COAP_OSCORE_OPTION << 4) | (opt_len - 1 - ctx_len);
	memmove(&opt[2 + piv_len], &opt[3 + piv_len + ctx_len],
		(msg + *msg_len) - &opt[3 + piv_len + ctx_len]);
	*msg_len -= 1 + ctx_len;
}

/*
 * A request without kid context reaches a context that has an ID Context, one
 * with another kid context does not (RFC 8613 Section 8.2, step 2).
 */
ZTEST(coap_oscore, test_oscore_kid_context_optional)
{
	struct net_sockaddr_in6 dst = oscore_loopback_dst(oscore_secure_service_port);
	struct context *client_ctx = &oscore_client_uctx;
	struct oscore_init_params client_params = {
		.master_secret = {.len = sizeof(oscore_master_secret),
				  .ptr = (uint8_t *)oscore_master_secret},
		.sender_id = {.len = sizeof(oscore_client_id), .ptr = (uint8_t *)oscore_client_id},
		.recipient_id = {.len = sizeof(oscore_server_id),
				 .ptr = (uint8_t *)oscore_server_id},
		.id_context = {.len = sizeof(oscore_shared_id_context),
			       .ptr = (uint8_t *)oscore_shared_id_context},
		.master_salt = {.len = sizeof(oscore_master_salt),
				.ptr = (uint8_t *)oscore_master_salt},
		.aead_alg = OSCORE_AES_CCM_16_64_128,
		.hkdf = OSCORE_SHA_256,
		.fresh_master_secret_salt = true,
	};
	struct coap_oscore_init_params server_params = {
		.master_secret = oscore_master_secret,
		.master_secret_len = sizeof(oscore_master_secret),
		.sender_id = oscore_server_id,
		.sender_id_len = sizeof(oscore_server_id),
		.recipient_id = oscore_client_id,
		.recipient_id_len = sizeof(oscore_client_id),
		.master_salt = oscore_master_salt,
		.master_salt_len = sizeof(oscore_master_salt),
		.id_context = oscore_shared_id_context,
		.id_context_len = sizeof(oscore_shared_id_context),
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = true,
	};
	uint8_t msg[COAP_BUF_SIZE];
	uint32_t msg_len;
	int sock;
	int ret;

	zassert_equal(oscore_context_init(&client_params, client_ctx), ok);
	ret = coap_oscore_context_add(&server_params, &oscore_secure_service_ctx);
	zassert_ok(ret, "Server context init failed (%d)", ret);
	zassert_ok(coap_service_start(&oscore_secure_service));
	sock = oscore_client_socket();
	zassert_true(sock >= 0, "Failed to create socket (%d)", -errno);

	msg_len = sizeof(msg);
	oscore_protect_get(client_ctx, "e2e", 0x7401, msg, &msg_len);
	oscore_edit_kid_context(msg, &msg_len, true);
	zassert_equal(oscore_raw_exchange(sock, &dst, client_ctx, msg, msg_len),
		      COAP_RESPONSE_CODE_CONTENT, "Request without kid context must be served");

	/* Another kid context: no context found, an error without OSCORE. */
	msg_len = sizeof(msg);
	oscore_protect_get(client_ctx, "e2e", 0x7402, msg, &msg_len);
	oscore_edit_kid_context(msg, &msg_len, false);
	zassert_equal(oscore_raw_exchange(sock, &dst, client_ctx, msg, msg_len), -ENOMSG);

	zassert_ok(zsock_close(sock), "Failed to close socket");
	zassert_ok(coap_service_stop(&oscore_secure_service), "Failed to stop secure service");
	zassert_ok(coap_oscore_context_remove(oscore_secure_service_ctx));
	oscore_secure_service_ctx = NULL;
}

#else
static uint16_t coap_service_port = 56839;
static const uint8_t plain_payload[] = "encrypted-response";
static const char *const coap_service_path[] = {"plain", NULL};

static int coap_service_get(struct coap_resource *resource, struct coap_packet *request,
			    struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t data[COAP_BUF_SIZE];
	struct coap_packet response;
	uint8_t tkl;
	int ret;

	ARG_UNUSED(resource);

	tkl = coap_header_get_token(request, token);

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, COAP_TYPE_ACK, tkl,
			       token, COAP_RESPONSE_CODE_CONTENT, coap_header_get_id(request));
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_packet_append_payload_marker(&response);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_packet_append_payload(&response, plain_payload, sizeof(plain_payload) - 1);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	ret = coap_resource_send(resource, &response, addr, addr_len, NULL);
	if (ret < 0) {
		return COAP_RESPONSE_CODE_INTERNAL_ERROR;
	}

	return 0;
}

static int coap_client_socket(void)
{
	return zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
}

static int coap_server_send(int sock, enum coap_msgtype type, bool add_unsupported, uint16_t msg_id,
			    const uint8_t *token, uint8_t tkl)
{
	uint8_t req_buf[COAP_BUF_SIZE];
	struct coap_packet req;
	int ret;

	ret = coap_packet_init(&req, req_buf, sizeof(req_buf), COAP_VERSION_1, type, tkl, token,
			       COAP_METHOD_GET, msg_id);
	if (ret < 0) {
		return ret;
	}

	ret = coap_packet_append_option(&req, COAP_OPTION_URI_PATH,
					(const uint8_t *)coap_service_path[0],
					strlen(coap_service_path[0]));
	if (ret < 0) {
		return ret;
	}

	if (add_unsupported) {
		uint8_t critical_opt_value[] = {0x42};

		ret = coap_packet_append_option(&req, COAP_OSCORE_OPTION, critical_opt_value,
						sizeof(critical_opt_value));
		if (ret < 0) {
			return ret;
		}
	}

	struct net_sockaddr_in6 dst = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = {{{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}}},
		.sin6_port = net_htons(coap_service_port),
	};

	ret = zsock_sendto(sock, req.data, req.offset, 0, (struct net_sockaddr *)&dst, sizeof(dst));
	if (ret < 0) {
		return -errno;
	}

	return ret;
}

static int coap_server_wait_response_timeout(int sock, uint8_t *buf, size_t len, int timeout_ms)
{
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
		.revents = 0,
	};
	int ret;

	ret = zsock_poll(&pfd, 1, timeout_ms);
	if (ret <= 0) {
		return ret;
	}

	ret = zsock_recvfrom(sock, buf, len, 0, NULL, NULL);
	if (ret < 0) {
		return -errno;
	}

	return ret;
}

COAP_SERVICE_DEFINE(coap_service, NULL, &coap_service_port, 0);

/* clang-format off */
COAP_RESOURCE_DEFINE(coap_service_resource, coap_service,
			{
				.path = coap_service_path,
				.get = coap_service_get,
			}
);

ZTEST(coap_oscore, test_unsupported_critical_option_helper)
{
	struct coap_packet cpkt;
	uint8_t buffer[128];
	uint16_t unsupported_opt;
	int ret;

	/* Build a packet with OSCORE option (which is unsupported in this build) */
	ret = coap_packet_init(&cpkt, buffer, sizeof(buffer), COAP_VERSION_1, COAP_TYPE_CON, 0,
				      NULL, COAP_METHOD_GET, 0x1234);
	zassert_ok(ret, "Failed to init packet");

	/* Add OSCORE option with some dummy value */
	uint8_t oscore_value[] = {0x01, 0x02, 0x03};

	ret = coap_packet_append_option(&cpkt, COAP_OPTION_OSCORE, oscore_value,
				      sizeof(oscore_value));
	zassert_ok(ret, "Failed to append OSCORE option");

	/* Add a payload to make it a valid OSCORE message format */
	ret = coap_packet_append_payload_marker(&cpkt);
	zassert_ok(ret, "Failed to append payload marker");

	uint8_t payload[] = "test";

	ret = coap_packet_append_payload(&cpkt, payload, sizeof(payload));
	zassert_ok(ret, "Failed to append payload");

	/* Test: Check for unsupported critical options */
	ret = coap_check_unsupported_critical_options(&cpkt, &unsupported_opt);
	zassert_equal(ret, -ENOTSUP, "Should detect unsupported OSCORE option");
	zassert_equal(unsupported_opt, COAP_OPTION_OSCORE,
		      "Should report OSCORE as unsupported option");

	/* Test: Packet without OSCORE should pass */
	uint8_t buffer2[128];

	ret = coap_packet_init(&cpkt, buffer2, sizeof(buffer2), COAP_VERSION_1, COAP_TYPE_CON, 0,
			     NULL, COAP_METHOD_GET, 0x1235);
	zassert_ok(ret, "Failed to init packet");

	ret = coap_check_unsupported_critical_options(&cpkt, &unsupported_opt);
	zassert_ok(ret, "Should not detect unsupported options in normal packet");
}

ZTEST(coap_oscore, test_server_rejects_unsupported_critical_con_request)
{
	uint8_t recv_buf[COAP_BUF_SIZE];
	struct coap_packet response;
	uint8_t token[] = {0xAA, 0x55};
	uint8_t rsp_token[COAP_TOKEN_MAX_LEN] = {0};
	uint16_t msg_id = 0x3301;
	int sock;
	int ret;

	ret = coap_service_start(&coap_service);
	zassert_ok(ret, "Failed to start emulation CoAP service (%d)", ret);

	sock = coap_client_socket();
	zassert_true(sock >= 0, "Failed to open client socket (%d)", sock);

	ret = coap_server_send(sock, COAP_TYPE_CON, true, msg_id, token, sizeof(token));
	zassert_true(ret > 0, "Failed to send CON request with unsupported option (%d)", ret);

	ret = coap_server_wait_response_timeout(sock, recv_buf, sizeof(recv_buf),
						    SHORT_TIMEOUT);
	zassert_true(ret > 0, "Expected 4.02 response, got %d", ret);

	ret = coap_packet_parse(&response, recv_buf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse response (%d)", ret);
	zassert_equal(coap_header_get_type(&response), COAP_TYPE_ACK,
		      "Expected ACK for unsupported CON request");
	zassert_equal(coap_header_get_code(&response), COAP_RESPONSE_CODE_BAD_OPTION,
		      "Expected 4.02 Bad Option response");
	zassert_equal(coap_header_get_id(&response), msg_id, "Response id mismatch");
	zassert_equal(coap_header_get_token(&response, rsp_token), sizeof(token),
		      "Response token length mismatch");
	zassert_mem_equal(rsp_token, token, sizeof(token), "Response token mismatch");

	zassert_ok(zsock_close(sock), "Failed to close client socket");
	zassert_ok(coap_service_stop(&coap_service),
		      "Failed to stop emulation CoAP service");
}

ZTEST(coap_oscore, test_server_drops_unsupported_critical_non_request)
{
	uint8_t recv_buf[COAP_BUF_SIZE];
	uint8_t token[] = {0xAA, 0x56};
	int sock;
	int ret;

	ret = coap_service_start(&coap_service);
	zassert_ok(ret, "Failed to start emulation CoAP service (%d)", ret);

	sock = coap_client_socket();
	zassert_true(sock >= 0, "Failed to open client socket (%d)", sock);

	ret = coap_server_send(sock, COAP_TYPE_NON_CON, true, 0x3302, token,
					   sizeof(token));
	zassert_true(ret > 0, "Failed to send NON request with unsupported option (%d)", ret);

	ret = coap_server_wait_response_timeout(sock, recv_buf, sizeof(recv_buf),
						    SHORT_TIMEOUT);
	zassert_ok(ret,
		      "Expected silent drop for NON request with unsupported option, got %d", ret);

	zassert_ok(zsock_close(sock), "Failed to close client socket");
	zassert_ok(coap_service_stop(&coap_service),
		      "Failed to stop emulation CoAP service");
}

ZTEST(coap_oscore, test_normal_messages_not_affected_by_unsupported_option)
{
	static const uint8_t expected_payload[] = "encrypted-response";
	uint8_t recv_buf[COAP_BUF_SIZE];
	struct coap_packet response;
	uint8_t token[] = {0xAA, 0x57};
	uint16_t payload_len;
	const uint8_t *payload;
	int sock;
	int ret;

	ret = coap_service_start(&coap_service);
	zassert_ok(ret, "Failed to start emulation CoAP service (%d)", ret);

	sock = coap_client_socket();
	zassert_true(sock >= 0, "Failed to open client socket (%d)", sock);
	ret = coap_server_send(sock, COAP_TYPE_CON, false, 0x3303, token,
					   sizeof(token));
	zassert_true(ret > 0, "Failed to send normal request (%d)", ret);
	ret = coap_server_wait_response_timeout(sock, recv_buf, sizeof(recv_buf),
						    SHORT_TIMEOUT);
	zassert_true(ret > 0, "Expected normal response, got %d", ret);

	ret = coap_packet_parse(&response, recv_buf, ret, NULL, 0);
	zassert_ok(ret, "Failed to parse response (%d)", ret);
	zassert_equal(coap_header_get_type(&response), COAP_TYPE_ACK,
		      "Expected ACK for normal CON request");
	zassert_equal(coap_header_get_code(&response), COAP_RESPONSE_CODE_CONTENT,
		      "Expected 2.05 Content response");

			  payload = coap_packet_get_payload(&response, &payload_len);
	zassert_not_null(payload, "Expected payload in normal response");
	zassert_equal(payload_len, sizeof(expected_payload) - 1U, "Unexpected payload length");
	zassert_mem_equal(payload, expected_payload, sizeof(expected_payload) - 1U,
			  "Unexpected response payload");

	zassert_ok(zsock_close(sock), "Failed to close client socket");
	zassert_ok(coap_service_stop(&coap_service),
		      "Failed to stop emulation CoAP service");
}
#endif /* CONFIG_COAP_OSCORE */

ZTEST_SUITE(coap_oscore, NULL, NULL, NULL, NULL, NULL);
