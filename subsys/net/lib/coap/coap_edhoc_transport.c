/*
 * Copyright The Zephyr Project Contributors
 * Copyright (c) 2026 Siemens AG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_coap, CONFIG_COAP_LOG_LEVEL);

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
#include <zephyr/net/coap.h>
#include <zephyr/net/coap_service.h>
#include <zephyr/net/coap_oscore.h>
#include <zephyr/net/coap_edhoc.h>
#include <zephyr/net/coap_link_format.h>

#include <zcbor_decode.h>

#include "coap_edhoc.h"
#include "coap_edhoc_transport.h"
#include "coap_oscore_internal.h"

#include "edhoc.h"
#include "edhoc_internal.h"
#include "edhoc/plaintext.h"
#include "edhoc/suites.h"

/* CBOR simple value 'true', prepended to message_1 (RFC 9528 Appendix A.2.1). */
#define EDHOC_TRUE_PREFIX 0xF5U

#define EDHOC_MSG_BUF_LEN 256U

/* Cipher suites 2 and 3 (P-256, ES256, SHA-256, AES-CCM) differ only in the
 * EDHOC MAC and tag length; both derive OSCORE contexts with AES-CCM-16-64-128
 * and SHA-256. Supporting both is mandatory (RFC 9528 Section 8).
 */
static const uint8_t edhoc_suites_r[] = {2U, 3U};

/* EDHOC error message with ERR_CODE 2 and SUITES_R: ERR_CODE, an array header
 * and each suite with a one-byte uint header.
 */
#define EDHOC_SUITES_ERR_LEN (2U + 2U * ARRAY_SIZE(edhoc_suites_r))

/* Maximum length of an EDHOC connection identifier (C_R / C_I). */
#define EDHOC_CONN_ID_MAX_LEN 16U

/* OSCORE key material lengths for AES-CCM-16-64-128 (RFC 8613 Section 3.2). */
#define EDHOC_OSCORE_MASTER_SECRET_LEN 16U
#define EDHOC_OSCORE_MASTER_SALT_LEN   8U

BUILD_ASSERT(EDHOC_OSCORE_MASTER_SECRET_LEN <= CONFIG_COAP_OSCORE_MASTER_SECRET_MAX_LEN);
BUILD_ASSERT(EDHOC_OSCORE_MASTER_SALT_LEN <= CONFIG_COAP_OSCORE_MASTER_SALT_MAX_LEN);

/* Per-handshake EDHOC state, keyed by the locally chosen C_R. Kept in a
 * transport-private pool so the heavy uoscore-uedhoc context structures stay
 * out of the public CoAP headers. The responder role is device-scoped, so a
 * single global pool is used. Accessed only while holding the CoAP server lock.
 */
struct edhoc_handshake_state {
	struct edhoc_responder_context resp;
	struct runtime_context rc;
	uint8_t c_r_buf[EDHOC_CONN_ID_MAX_LEN];
	uint8_t c_r_len;
	uint8_t c_i_buf[EDHOC_CONN_ID_MAX_LEN];
	uint8_t c_i_len;
	uint8_t y_buf[P_256_PRIV_KEY_SIZE];
	uint8_t g_y_buf[G_Y_SIZE];
	uint8_t suites_r_buf[ARRAY_SIZE(edhoc_suites_r)];
	struct coap_edhoc_credentials creds;
	int64_t timestamp;
	bool in_use;
};

static struct edhoc_handshake_state edhoc_states[CONFIG_COAP_EDHOC_MAX_HANDSHAKES];

/* Response buffer, used only while holding the CoAP server lock. */
static uint8_t edhoc_resp_buf[CONFIG_COAP_SERVER_MESSAGE_SIZE];

static int send_edhoc_response(const struct coap_service *service,
			       const struct coap_packet *request, uint8_t code,
			       uint16_t content_format, const uint8_t *payload, size_t payload_len,
			       const struct net_sockaddr *addr, net_socklen_t addr_len)
{
	struct coap_packet response;
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(request, token);
	uint16_t id = coap_header_get_id(request);
	uint8_t type = (coap_header_get_type(request) == COAP_TYPE_CON) ? COAP_TYPE_ACK
								       : COAP_TYPE_NON_CON;
	int ret;

	ret = coap_packet_init(&response, edhoc_resp_buf, sizeof(edhoc_resp_buf), COAP_VERSION_1,
			       type, tkl, token, code, id);
	if (ret < 0) {
		return ret;
	}

	ret = coap_append_option_int(&response, COAP_OPTION_CONTENT_FORMAT, content_format);
	if (ret < 0) {
		return ret;
	}

	if (payload != NULL && payload_len > 0U) {
		ret = coap_packet_append_payload_marker(&response);
		if (ret < 0) {
			return ret;
		}

		ret = coap_packet_append_payload(&response, payload, payload_len);
		if (ret < 0) {
			return ret;
		}
	}

	return coap_edhoc_transport_send(service, &response, addr, addr_len);
}

static int send_edhoc_error(const struct coap_service *service, const struct coap_packet *request,
			    int err_code, const char *diag, uint8_t coap_code,
			    const struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t err_buf[128];
	size_t err_len = sizeof(err_buf);
	int ret;

	ret = coap_edhoc_encode_error(err_code, diag, err_buf, &err_len);
	if (ret < 0) {
		LOG_ERR("Failed to encode EDHOC error (%d)", ret);
		return ret;
	}

	return send_edhoc_response(service, request, coap_code,
				   COAP_CONTENT_FORMAT_APP_EDHOC_CBOR_SEQ, err_buf, err_len, addr,
				   addr_len);
}

static int coap_edhoc_transport_validate_content_format(const struct coap_packet *request)
{
	struct coap_option opt[2];
	int count;

	count = coap_find_options(request, COAP_OPTION_CONTENT_FORMAT, opt, 2);
	if (count < 0) {
		return -EBADMSG;
	}
	if (count == 0) {
		return -ENOENT;
	}
	if (count > 1) {
		return -EMSGSIZE;
	}

	if (coap_option_value_to_int(&opt[0]) != COAP_CONTENT_FORMAT_APP_CID_EDHOC_CBOR_SEQ) {
		return -EBADMSG;
	}

	return 0;
}

/* Parse a connection identifier per RFC 9528 Section 3.3.2. A one-byte CBOR
 * integer is kept verbatim as the identifier; a byte string yields its content.
 */
static int parse_connection_identifier(const uint8_t *p, size_t len, uint8_t *cid,
				       uint8_t *cid_len, size_t *consumed)
{
	zcbor_major_type_t type;

	if (len == 0U) {
		return -EINVAL;
	}

	ZCBOR_STATE_D(zs, 0, p, len, 1, 0);

	type = ZCBOR_MAJOR_TYPE(p[0]);
	if (type == ZCBOR_MAJOR_TYPE_PINT || type == ZCBOR_MAJOR_TYPE_NINT) {
		int32_t value;

		if (!zcbor_int32_decode(zs, &value) || zs->payload != p + 1U) {
			return -EINVAL;
		}
		cid[0] = p[0];
		*cid_len = 1U;
		*consumed = 1U;
		return 0;
	}

	if (type == ZCBOR_MAJOR_TYPE_BSTR && ZCBOR_ADDITIONAL(p[0]) <= ZCBOR_VALUE_IS_1_BYTE) {
		struct zcbor_string id;

		if (!zcbor_bstr_decode(zs, &id) || id.len > EDHOC_CONN_ID_MAX_LEN) {
			return -EINVAL;
		}
		memcpy(cid, id.value, id.len);
		*cid_len = (uint8_t)id.len;
		*consumed = (size_t)(zs->payload - p);
		return 0;
	}

	return -EINVAL;
}

/* Map a uoscore-uedhoc enum err to a negative errno (0 on success). A critical
 * EAD item that is not supported (RFC 9528 Section 3.8) maps to -ENOTSUP.
 */
static int edhoc_err(enum err e)
{
	switch (e) {
	case ok:
		return 0;
	case not_supported_feature:
		return -ENOTSUP;
	default:
		return -EIO;
	}
}

static void edhoc_state_free(struct edhoc_handshake_state *st)
{
	memset(st, 0, sizeof(*st));
}

static bool edhoc_state_expired(const struct edhoc_handshake_state *st, int64_t now)
{
	return (now - st->timestamp) >= CONFIG_COAP_EDHOC_SESSION_LIFETIME_MS;
}

static struct edhoc_handshake_state *edhoc_state_find(const uint8_t *c_r, uint8_t c_r_len)
{
	int64_t now = k_uptime_get();

	for (size_t i = 0; i < ARRAY_SIZE(edhoc_states); i++) {
		struct edhoc_handshake_state *st = &edhoc_states[i];

		if (!st->in_use || st->c_r_len != c_r_len ||
		    memcmp(st->c_r_buf, c_r, c_r_len) != 0) {
			continue;
		}

		if (edhoc_state_expired(st, now)) {
			edhoc_state_free(st);
			return NULL;
		}

		return st;
	}

	return NULL;
}

/* Use a free or expired slot. If none, evict the oldest handshake. */
static struct edhoc_handshake_state *edhoc_state_alloc(void)
{
	struct edhoc_handshake_state *slot = NULL;
	int64_t now = k_uptime_get();

	for (size_t i = 0; i < ARRAY_SIZE(edhoc_states); i++) {
		struct edhoc_handshake_state *st = &edhoc_states[i];

		if (!st->in_use || edhoc_state_expired(st, now)) {
			slot = st;
			break;
		}

		if (slot == NULL || st->timestamp < slot->timestamp) {
			slot = st;
		}
	}

	edhoc_state_free(slot);
	slot->timestamp = now;
	slot->in_use = true;

	return slot;
}

/* Process EDHOC message_1 (RFC 9528 Section 5.2.3). The library checks the
 * selected cipher suite and returns C_I in its OSCORE form, an integer C_I as
 * its one-byte encoding. EAD_1 is then checked: no EAD item is supported, so a
 * critical item is refused. When the suite is refused, -EPROTO is returned.
 */
static int edhoc_backend_msg1(struct edhoc_handshake_state *st, const uint8_t *msg1,
			      size_t msg1_len)
{
	struct edhoc_responder_context *c = &st->resp;
	struct byte_array c_i = {.len = sizeof(st->c_i_buf), .ptr = st->c_i_buf};
	enum err r;

	memcpy(st->suites_r_buf, edhoc_suites_r, sizeof(st->suites_r_buf));
	c->suites_r.ptr = st->suites_r_buf;
	c->suites_r.len = sizeof(st->suites_r_buf);

	runtime_context_init(&st->rc);

	if (msg1_len > sizeof(st->rc.msg_buf)) {
		return -EMSGSIZE;
	}
	memcpy(st->rc.msg_buf, msg1, msg1_len);
	st->rc.msg.ptr = st->rc.msg_buf;
	st->rc.msg.len = (uint32_t)msg1_len;

	r = msg1_process(c, &st->rc, &c_i);
	if (r == error_message_sent) {
		return -EPROTO;
	}
	if (r == ok) {
		r = ead_deliver(NULL, NULL, &st->rc.ead);
	}
	if (r != ok) {
		return edhoc_err(r);
	}

	st->c_i_len = (uint8_t)c_i.len;

	return 0;
}

/* Produce message_2 for method 3 (static DH on both sides). Credential buffers
 * are referenced from the long-lived credential store, which the library only
 * reads.
 */
static int edhoc_backend_msg2(struct edhoc_handshake_state *st)
{
	struct edhoc_responder_context *c = &st->resp;
	int ret;

	ret = coap_edhoc_acquire_credentials(&st->creds);
	if (ret < 0) {
		return ret;
	}

	c->sock = NULL;
	c->c_r.ptr = st->c_r_buf;
	c->c_r.len = st->c_r_len;
	c->g_y.ptr = st->g_y_buf;
	c->g_y.len = sizeof(st->g_y_buf);
	c->y.ptr = st->y_buf;
	c->y.len = sizeof(st->y_buf);
	c->g_r.ptr = (uint8_t *)st->creds.g_r;
	c->g_r.len = (uint32_t)st->creds.g_r_len;
	c->r.ptr = (uint8_t *)st->creds.r;
	c->r.len = (uint32_t)st->creds.r_len;
	c->id_cred_r.ptr = (uint8_t *)st->creds.id_cred_r;
	c->id_cred_r.len = (uint32_t)st->creds.id_cred_r_len;
	c->cred_r.ptr = (uint8_t *)st->creds.cred_r;
	c->cred_r.len = (uint32_t)st->creds.cred_r_len;
	c->ead_2 = NULL_ARRAY;
	c->ead_4 = NULL_ARRAY;
	c->sk_r = NULL_ARRAY;
	c->pk_r = NULL_ARRAY;

	/* Fresh ephemeral P-256 key pair (suites 2 and 3); PSA supplies the randomness. */
	ret = edhoc_err(ephemeral_dh_key_gen(P256, 0, &c->y, &c->g_y));
	if (ret < 0) {
		return ret;
	}

	ret = edhoc_err(msg2_build(c, &st->rc));
	if (ret < 0) {
		return ret;
	}

	if (st->rc.msg.len > EDHOC_MSG_BUF_LEN) {
		return -ENOMEM;
	}

	return 0;
}

/* Process EDHOC message_3 and derive the OSCORE key material (RFC 9528 A.1). */
static int edhoc_backend_msg3(struct edhoc_handshake_state *st, const uint8_t *msg3,
			      size_t msg3_len, uint8_t *master_secret, size_t *ms_len,
			      uint8_t *master_salt, size_t *salt_len)
{
	struct other_party_cred cred_i = {0};
	struct cred_array cred_i_array = {.len = 1, .ptr = &cred_i};
	uint8_t prk_out_buf[PRK_SIZE];
	uint8_t prk_exp_buf[PRK_SIZE];
	struct byte_array prk_out = {.len = sizeof(prk_out_buf), .ptr = prk_out_buf};
	struct byte_array prk_exp = {.len = sizeof(prk_exp_buf), .ptr = prk_exp_buf};
	struct byte_array ms = {.len = EDHOC_OSCORE_MASTER_SECRET_LEN, .ptr = master_secret};
	struct byte_array salt = {.len = EDHOC_OSCORE_MASTER_SALT_LEN, .ptr = master_salt};
	int ret;

	cred_i.id_cred.ptr = (uint8_t *)st->creds.id_cred_i;
	cred_i.id_cred.len = (uint32_t)st->creds.id_cred_i_len;
	cred_i.cred.ptr = (uint8_t *)st->creds.cred_i;
	cred_i.cred.len = (uint32_t)st->creds.cred_i_len;
	cred_i.g.ptr = (uint8_t *)st->creds.g_i;
	cred_i.g.len = (uint32_t)st->creds.g_i_len;

	if (msg3_len > sizeof(st->rc.msg_buf)) {
		return -EMSGSIZE;
	}
	memcpy(st->rc.msg_buf, msg3, msg3_len);
	st->rc.msg.ptr = st->rc.msg_buf;
	st->rc.msg.len = (uint32_t)msg3_len;

	ret = edhoc_err(msg3_process(&st->resp, &st->rc, &cred_i_array, &prk_out, NULL));
	if (ret == 0) {
		/* RFC 9528 Section 3.8: EAD_3 is checked before any key is exported. */
		ret = edhoc_err(ead_deliver(NULL, NULL, &st->rc.ead));
	}
	if (ret == 0) {
		ret = edhoc_err(prk_out2exporter(SHA_256, &prk_out, &prk_exp));
	}
	if (ret == 0) {
		ret = edhoc_err(edhoc_exporter(SHA_256, OSCORE_MASTER_SECRET, &prk_exp, &ms));
	}
	if (ret == 0) {
		ret = edhoc_err(edhoc_exporter(SHA_256, OSCORE_MASTER_SALT, &prk_exp, &salt));
	}

	(void)memset(prk_out_buf, 0, sizeof(prk_out_buf));
	(void)memset(prk_exp_buf, 0, sizeof(prk_exp_buf));

	if (ret < 0) {
		return ret;
	}

	*ms_len = ms.len;
	*salt_len = salt.len;

	return 0;
}

/* Install the derived context in the OSCORE pool; it expires when left idle.
 * RFC 9528 Appendix A.1: responder Sender ID = C_I, Recipient ID = C_R.
 */
static int edhoc_oscore_ctx_add(const struct edhoc_handshake_state *st,
				const uint8_t *master_secret, size_t ms_len,
				const uint8_t *master_salt, size_t salt_len)
{
	struct coap_oscore_init_params params = {
		.master_secret = master_secret,
		.master_secret_len = ms_len,
		.master_salt = master_salt,
		.master_salt_len = salt_len,
		.sender_id = st->c_i_buf,
		.sender_id_len = st->c_i_len,
		.recipient_id = st->c_r_buf,
		.recipient_id_len = st->c_r_len,
		.aead_alg = COAP_OSCORE_AEAD_AES_CCM_16_64_128,
		.hkdf = COAP_OSCORE_HKDF_SHA_256,
		.fresh_master_secret_salt = true,
	};

	return coap_oscore_context_add_expiring(&params, CONFIG_COAP_EDHOC_OSCORE_CTX_LIFETIME_MS);
}

/* Pick a one-byte C_R used neither by a handshake nor as an OSCORE Recipient ID,
 * and different from C_I (RFC 9528 Appendix A.1). A C_R that is the encoding of
 * an integer in -24..23 is sent as that integer (RFC 9528 Section 3.3.2). The
 * scan starts at a random value and covers the whole one-byte space, so it fails
 * only when every candidate is taken.
 */
static int pick_c_r(struct edhoc_handshake_state *st)
{
	uint8_t start = sys_rand8_get();

	for (uint16_t i = 0U; i <= UINT8_MAX; i++) {
		uint8_t candidate = (uint8_t)(start + i);

		if ((st->c_i_len != 1U || st->c_i_buf[0] != candidate) &&
		    edhoc_state_find(&candidate, 1U) == NULL &&
		    !coap_oscore_recipient_id_in_use(&candidate, 1U)) {
			st->c_r_buf[0] = candidate;
			st->c_r_len = 1U;
			return 0;
		}
	}

	return -EAGAIN;
}

static int process_message_1(const struct coap_service *service, struct coap_packet *request,
			     const uint8_t *payload, size_t payload_len,
			     const struct net_sockaddr *addr, net_socklen_t addr_len)
{
	struct edhoc_handshake_state *st;
	int ret;

	/* message_1 is not authenticated, so any initiator can take a slot and
	 * evict the oldest handshake; a malformed message_1 releases it again.
	 */
	st = edhoc_state_alloc();

	/* The 0xF5 true prefix (RFC 9528 Appendix A.2.1) is skipped. */
	ret = edhoc_backend_msg1(st, payload + 1, payload_len - 1);
	if (ret == -EPROTO) {
		uint8_t suites_err[EDHOC_SUITES_ERR_LEN];
		struct byte_array err = {.len = sizeof(suites_err), .ptr = suites_err};
		enum err encode_result;

		LOG_WRN("EDHOC cipher suite rejected");
		encode_result = edhoc_error_encode(error_message_sent, &st->resp.suites_r, &err);
		edhoc_state_free(st);
		if (encode_result != ok) {
			LOG_ERR("Failed to encode EDHOC suite error (%d)", encode_result);
			return send_edhoc_error(service, request, 1, "internal error",
						COAP_RESPONSE_CODE_INTERNAL_ERROR, addr, addr_len);
		}
		return send_edhoc_response(service, request, COAP_RESPONSE_CODE_BAD_REQUEST,
					   COAP_CONTENT_FORMAT_APP_EDHOC_CBOR_SEQ, suites_err,
					   err.len, addr, addr_len);
	}
	if (ret < 0) {
		LOG_WRN("EDHOC message_1 rejected (%d)", ret);
		edhoc_state_free(st);
		return send_edhoc_error(service, request, 1,
					(ret == -ENOTSUP) ? "unsupported critical EAD"
							  : "malformed message_1",
					COAP_RESPONSE_CODE_BAD_REQUEST, addr, addr_len);
	}

	ret = pick_c_r(st);
	if (ret < 0) {
		LOG_WRN("No free EDHOC C_R (%d)", ret);
		edhoc_state_free(st);
		return send_edhoc_error(service, request, 1, "no connection id",
					COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE, addr, addr_len);
	}

	ret = edhoc_backend_msg2(st);
	if (ret < 0) {
		LOG_WRN("EDHOC message_2 generation failed (%d)", ret);
		edhoc_state_free(st);
		return send_edhoc_error(service, request, 1, "message_1 processing failed",
					COAP_RESPONSE_CODE_BAD_REQUEST, addr, addr_len);
	}

	return send_edhoc_response(service, request, COAP_RESPONSE_CODE_CHANGED,
				   COAP_CONTENT_FORMAT_APP_EDHOC_CBOR_SEQ, st->rc.msg.ptr,
				   st->rc.msg.len, addr, addr_len);
}

static int process_message_3(const struct coap_service *service, struct coap_packet *request,
			     const uint8_t *payload, size_t payload_len,
			     const struct net_sockaddr *addr, net_socklen_t addr_len)
{
	struct edhoc_handshake_state *st;
	uint8_t c_r[EDHOC_CONN_ID_MAX_LEN];
	uint8_t c_r_len = 0U;
	uint8_t master_secret[EDHOC_OSCORE_MASTER_SECRET_LEN];
	uint8_t master_salt[EDHOC_OSCORE_MASTER_SALT_LEN];
	size_t ms_len;
	size_t salt_len;
	size_t consumed = 0U;
	const char *diag = NULL;
	uint8_t code = 0U;
	int ret;

	ret = parse_connection_identifier(payload, payload_len, c_r, &c_r_len, &consumed);
	if (ret < 0) {
		LOG_WRN("Failed to parse C_R from message_3 (%d)", ret);
		return send_edhoc_error(service, request, 1, "malformed C_R",
					COAP_RESPONSE_CODE_BAD_REQUEST, addr, addr_len);
	}

	st = edhoc_state_find(c_r, c_r_len);
	if (st == NULL) {
		LOG_WRN("No EDHOC session for C_R in message_3");
		return send_edhoc_error(service, request, 1, "unknown session",
					COAP_RESPONSE_CODE_BAD_REQUEST, addr, addr_len);
	}

	ret = edhoc_backend_msg3(st, payload + consumed, payload_len - consumed, master_secret,
				 &ms_len, master_salt, &salt_len);
	if (ret == -ENOTSUP) {
		diag = "unsupported critical EAD";
		code = COAP_RESPONSE_CODE_BAD_REQUEST;
	} else if (ret < 0) {
		LOG_WRN("EDHOC message_3 processing failed (%d)", ret);
		diag = "message_3 processing failed";
		code = COAP_RESPONSE_CODE_BAD_REQUEST;
	} else {
		ret = edhoc_oscore_ctx_add(st, master_secret, ms_len, master_salt, salt_len);
		if (ret == -ENOMEM) {
			LOG_WRN("No free OSCORE context slot for EDHOC session");
			diag = "no context slot";
			code = COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE;
		} else if (ret < 0) {
			LOG_WRN("Failed to add EDHOC-derived OSCORE context (%d)", ret);
			diag = "context setup failed";
			code = COAP_RESPONSE_CODE_INTERNAL_ERROR;
		}
	}

	/* message_4 is optional and not used, so the handshake ends here. */
	(void)memset(master_secret, 0, sizeof(master_secret));
	(void)memset(master_salt, 0, sizeof(master_salt));
	edhoc_state_free(st);

	if (ret < 0) {
		return send_edhoc_error(service, request, 1, diag, code, addr, addr_len);
	}

	return send_edhoc_response(service, request, COAP_RESPONSE_CODE_CHANGED,
				   COAP_CONTENT_FORMAT_APP_EDHOC_CBOR_SEQ, NULL, 0U, addr,
				   addr_len);
}

const char *const z_coap_edhoc_resource_path[] = {".well-known", "edhoc", NULL};

struct coap_core_metadata z_coap_edhoc_resource_metadata = {
	.attributes = (const char *const[]){"rt=core.edhoc", "ed-r", NULL},
};

bool coap_edhoc_transport_is_served(const struct coap_service *service)
{
	COAP_SERVICE_FOREACH_RESOURCE(service, res) {
		if (res->path == z_coap_edhoc_resource_path) {
			return true;
		}
	}

	return false;
}

int coap_edhoc_transport_handle_request(const struct coap_service *service,
					struct coap_packet *request,
					const struct net_sockaddr *addr, net_socklen_t addr_len)
{
	const uint8_t *payload;
	uint16_t payload_len;
	int ret;

	ret = coap_edhoc_transport_validate_content_format(request);
	if (ret < 0) {
		const char *msg;

		switch (ret) {
		case -ENOENT:
			msg = "missing Content-Format";
			break;
		case -EMSGSIZE:
			msg = "duplicate Content-Format";
			break;
		default:
			msg = "invalid Content-Format";
			break;
		}
		LOG_WRN("EDHOC request Content-Format invalid: %s", msg);
		return send_edhoc_error(service, request, 1, msg, COAP_RESPONSE_CODE_BAD_REQUEST,
					addr, addr_len);
	}

	payload = coap_packet_get_payload(request, &payload_len);
	if (payload == NULL || payload_len == 0U) {
		LOG_WRN("EDHOC request missing payload");
		return send_edhoc_error(service, request, 1, "empty payload",
					COAP_RESPONSE_CODE_BAD_REQUEST, addr, addr_len);
	}

	/* RFC 9528 Appendix A.2: message_1 is prefixed with CBOR true (0xF5);
	 * message_3 begins with the connection identifier C_R.
	 */
	if (payload[0] == EDHOC_TRUE_PREFIX) {
		return process_message_1(service, request, payload, payload_len, addr, addr_len);
	}

	return process_message_3(service, request, payload, payload_len, addr, addr_len);
}
