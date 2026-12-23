/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/net/ice.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

#include "ice_check.h"

/* The USERNAME of a request to the peer: its username fragment, a colon, the
 * agent's own.
 */
BUILD_ASSERT(2U * CONFIG_ICE_UFRAG_MAX_LEN + 1U <= STUN_USERNAME_MAX_LEN);

/* The success response fits the room of the largest response. */
BUILD_ASSERT(STUN_HEADER_SIZE + STUN_ATTR_SIZE(ICE_CHECK_XOR_ADDRESS_LEN) +
		     STUN_ATTR_SIZE(STUN_INTEGRITY_SHA256_MAX_LEN) +
		     STUN_ATTR_SIZE(STUN_FINGERPRINT_LEN) <=
	     ICE_CHECK_RESPONSE_SIZE);

static const char *reason_phrase(uint16_t code)
{
	switch (code) {
	case STUN_ERROR_BAD_REQUEST:
		return "Bad Request";
	case STUN_ERROR_UNAUTHENTICATED:
		return "Unauthenticated";
	case STUN_ERROR_UNKNOWN_ATTRIBUTE:
		return "Unknown Attribute";
	case STUN_ERROR_ROLE_CONFLICT:
		return "Role Conflict";
	default:
		return NULL;
	}
}

/* Sign a response as its request was signed and close it. */
static int response_finish(struct stun_builder *b, const struct ice_credentials *cred,
			   const struct ice_check_msg *request)
{
	const uint8_t *key = (const uint8_t *)cred->local_password;
	const size_t key_len = strlen(cred->local_password);
	int rc;

	if (!request->authenticated) {
		return stun_finish_plain(b);
	}
	if (!request->sha256) {
		return stun_finish(b, key, key_len);
	}
	rc = stun_add_integrity_sha256(b, key, key_len);
	if (rc != 0) {
		return rc;
	}
	return stun_finish_plain(b);
}

int ice_check_request_build(const struct ice_credentials *cred,
			    const struct ice_check_request *request, uint8_t *buf, size_t size)
{
	char username[2U * CONFIG_ICE_UFRAG_MAX_LEN + 2U];
	const size_t remote_len = strlen(cred->remote_ufrag);
	const size_t local_len = strlen(cred->local_ufrag);
	struct stun_builder b;
	int rc;

	__ASSERT_NO_MSG(cred != NULL && request != NULL && buf != NULL);

	if (remote_len == 0U || cred->remote_password[0] == '\0') {
		return -EINVAL;
	}
	memcpy(username, cred->remote_ufrag, remote_len);
	username[remote_len] = ':';
	memcpy(&username[remote_len + 1U], cred->local_ufrag, local_len + 1U);

	rc = stun_builder_init(&b, buf, size, STUN_BINDING_REQUEST, request->txid);
	if (rc == 0) {
		rc = stun_add_username(&b, username);
	}
	if (rc == 0) {
		rc = stun_add_priority(&b, request->priority);
	}
	if (rc == 0) {
		rc = request->controlling ? stun_add_ice_controlling(&b, request->tiebreaker)
					  : stun_add_ice_controlled(&b, request->tiebreaker);
	}
	if (rc == 0 && request->use_candidate) {
		rc = stun_add_use_candidate(&b);
	}
	if (rc != 0) {
		return rc;
	}
	return stun_finish(&b, (const uint8_t *)cred->remote_password,
			   strlen(cred->remote_password));
}

/* A request that passed the checks of RFC 8489 section 6.3 for every message.
 * Fills the fields of the request, or the error code to reject it with.
 */
static int request_parse(const struct ice_credentials *cred, const struct stun_msg *m,
			 struct ice_check_msg *msg)
{
	const size_t ufrag_len = strlen(cred->local_ufrag);
	const uint8_t *key = (const uint8_t *)cred->local_password;
	const uint8_t *colon;
	int rc;

	msg->kind = ICE_CHECK_REQUEST_REJECTED;

	if (m->username == NULL || (!m->has_integrity && !m->has_integrity_sha256)) {
		msg->error_code = STUN_ERROR_BAD_REQUEST;
		return 0;
	}

	msg->error_code = STUN_ERROR_UNAUTHENTICATED;
	colon = memchr(m->username, ':', m->username_len);
	if (colon == NULL || (size_t)(colon - m->username) != ufrag_len ||
	    memcmp(m->username, cred->local_ufrag, ufrag_len) != 0) {
		return 0;
	}
	msg->sha256 = m->has_integrity_sha256;
	rc = msg->sha256 ? stun_verify_integrity_sha256(m, key, strlen(cred->local_password),
							STUN_INTEGRITY_SHA256_MAX_LEN)
			 : stun_verify_integrity(m, key, strlen(cred->local_password));
	if (rc == -EBADMSG) {
		return 0;
	}
	if (rc != 0) {
		return -EBADMSG;
	}
	msg->authenticated = true;

	rc = stun_unknown_attrs(m, NULL, 0U, msg->unknown, ARRAY_SIZE(msg->unknown));
	if (rc < 0) {
		return -EBADMSG;
	}
	if (rc > 0) {
		msg->unknown_count = (uint8_t)MIN((size_t)rc, ARRAY_SIZE(msg->unknown));
		msg->error_code = STUN_ERROR_UNKNOWN_ATTRIBUTE;
		return 0;
	}
	if (!m->has_priority) {
		msg->error_code = STUN_ERROR_BAD_REQUEST;
		return 0;
	}

	msg->kind = ICE_CHECK_REQUEST;
	msg->error_code = 0U;
	msg->priority = m->priority;
	msg->has_role = m->has_ice_controlling || m->has_ice_controlled;
	msg->controlling = m->has_ice_controlling;
	msg->tiebreaker = m->ice_tiebreaker;
	msg->use_candidate = m->has_use_candidate;
	msg->remote_ufrag = colon + 1;
	msg->remote_ufrag_len = m->username_len - ufrag_len - 1U;
	return 0;
}

/* A response that passed the checks of RFC 8489 section 6.3 for every message. */
static int response_parse(const struct ice_credentials *cred, const struct stun_msg *m,
			  bool success, struct ice_check_msg *msg)
{
	uint16_t unknown;

	if (cred->remote_password[0] == '\0' ||
	    stun_verify_integrity(m, (const uint8_t *)cred->remote_password,
				  strlen(cred->remote_password)) != 0 ||
	    stun_unknown_attrs(m, NULL, 0U, &unknown, 1U) != 0) {
		return -EBADMSG;
	}
	if (success) {
		msg->kind = ICE_CHECK_SUCCESS;
		if (stun_get_xor_mapped_address(m, net_sad(&msg->mapped)) != 0) {
			return -EBADMSG;
		}
		return 0;
	}
	if (!m->has_error_code) {
		return -EBADMSG;
	}
	msg->kind = ICE_CHECK_ERROR;
	msg->error_code = m->error_code;
	return 0;
}

int ice_check_parse(const struct ice_credentials *cred, const uint8_t *buf, size_t len,
		    struct ice_check_msg *msg)
{
	enum stun_class msg_class;
	struct stun_msg m;

	__ASSERT_NO_MSG(cred != NULL && buf != NULL && msg != NULL);

	memset(msg, 0, sizeof(*msg));

	if (stun_parse(buf, len, &m) != 0 ||
	    stun_msg_type_get_method(m.type) != STUN_METHOD_BINDING) {
		return -EBADMSG;
	}
	msg_class = stun_msg_type_get_class(m.type);
	if (m.has_fingerprint) {
		if (stun_verify_fingerprint(&m) != 0) {
			return -EBADMSG;
		}
	} else if (msg_class != STUN_CLASS_INDICATION) {
		return -EBADMSG;
	}
	memcpy(msg->txid, m.txid, sizeof(msg->txid));

	switch (msg_class) {
	case STUN_CLASS_REQUEST:
		return request_parse(cred, &m, msg);
	case STUN_CLASS_SUCCESS:
		return response_parse(cred, &m, true, msg);
	case STUN_CLASS_ERROR:
		return response_parse(cred, &m, false, msg);
	default:
		msg->kind = ICE_CHECK_INDICATION;
		return 0;
	}
}

int ice_check_success_build(const struct ice_credentials *cred,
			    const struct ice_check_msg *request, const struct net_sockaddr *from,
			    uint8_t *buf, size_t size)
{
	struct stun_builder b;
	int rc;

	__ASSERT_NO_MSG(cred != NULL && request != NULL && from != NULL && buf != NULL);

	rc = stun_builder_init(&b, buf, size, STUN_BINDING_SUCCESS_RESPONSE, request->txid);
	if (rc == 0) {
		rc = stun_add_xor_mapped_address(&b, from);
	}
	if (rc != 0) {
		return rc;
	}
	return response_finish(&b, cred, request);
}

int ice_check_error_build(const struct ice_credentials *cred, const struct ice_check_msg *request,
			  uint16_t code, uint8_t *buf, size_t size)
{
	struct stun_builder b;
	int rc;

	__ASSERT_NO_MSG(cred != NULL && request != NULL && buf != NULL);

	rc = stun_builder_init(&b, buf, size, STUN_BINDING_ERROR_RESPONSE, request->txid);
	if (rc == 0) {
		rc = stun_add_error_code(&b, code, reason_phrase(code));
	}
	if (rc == 0 && code == STUN_ERROR_UNKNOWN_ATTRIBUTE) {
		rc = stun_add_unknown_attributes(&b, request->unknown, request->unknown_count);
	}
	if (rc != 0) {
		return rc;
	}
	return response_finish(&b, cred, request);
}

int ice_check_indication_build(const uint8_t txid[STUN_TXID_SIZE], uint8_t *buf, size_t size)
{
	struct stun_builder b;
	int rc;

	__ASSERT_NO_MSG(txid != NULL && buf != NULL);

	rc = stun_builder_init(&b, buf, size,
			       stun_msg_type_compose(STUN_METHOD_BINDING, STUN_CLASS_INDICATION),
			       txid);
	if (rc != 0) {
		return rc;
	}
	return stun_finish_plain(&b);
}
