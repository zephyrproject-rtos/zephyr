/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The connectivity check of ICE as a STUN message, RFC 8445 sections 7.1, 7.2.2,
 * 7.2.4, 7.3 and 11 with the short-term credential mechanism of RFC 8489
 * section 9.1: the Binding request, its responses and the keepalive
 * indication. It knows no checklist and no time.
 *
 * The caller compares the tiebreakers (RFC 8445 section 7.3.1.1) and the
 * addresses of a request and its response (section 7.2.5.2.1).
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CHECK_H_
#define ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CHECK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/ice.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>

/* What a check asks: the fields of a Binding request. */
struct ice_check_request {
	uint8_t txid[STUN_TXID_SIZE];
	/* PRIORITY: of the peer-reflexive candidate the check may give. */
	uint32_t priority;
	/* The role of the sender: ICE-CONTROLLING or ICE-CONTROLLED. */
	bool controlling;
	uint64_t tiebreaker;
	bool use_candidate;
};

enum ice_check_kind {
	/* A request to answer with ice_check_success_build(), or with
	 * ice_check_error_build() and 487 on a role conflict.
	 */
	ICE_CHECK_REQUEST = 0,
	/* A request to answer with ice_check_error_build() and
	 * ice_check_msg::error_code.
	 */
	ICE_CHECK_REQUEST_REJECTED,
	/* The success response to a request of this agent. */
	ICE_CHECK_SUCCESS,
	/* An error response to a request of this agent, signed by the peer. */
	ICE_CHECK_ERROR,
	/* A Binding indication: a keepalive of the peer. */
	ICE_CHECK_INDICATION,
};

/* A parsed message. The pointer is into the buffer that was parsed. */
struct ice_check_msg {
	enum ice_check_kind kind;
	uint8_t txid[STUN_TXID_SIZE];

	/* ICE_CHECK_REQUEST: the fields of the request. has_role is false for a
	 * request with neither role attribute.
	 */
	uint32_t priority;
	bool has_role;
	bool controlling;
	uint64_t tiebreaker;
	bool use_candidate;
	/* The username fragment of the peer: the part of USERNAME after the colon. */
	const uint8_t *remote_ufrag;
	size_t remote_ufrag_len;

	/* Both kinds of request. authenticated: the response is signed.
	 * sha256: with MESSAGE-INTEGRITY-SHA256, as the request was.
	 */
	bool authenticated;
	bool sha256;
	uint16_t unknown[ICE_CHECK_UNKNOWN_MAX];
	uint8_t unknown_count;

	/* ICE_CHECK_REQUEST_REJECTED and ICE_CHECK_ERROR. */
	uint16_t error_code;

	/* ICE_CHECK_SUCCESS: XOR-MAPPED-ADDRESS. */
	struct net_sockaddr_storage mapped;
};

/* Write the Binding request of a check: USERNAME of the peer's username fragment
 * and the agent's own, PRIORITY, the role with the tiebreaker, USE-CANDIDATE if
 * asked, MESSAGE-INTEGRITY with the password of the peer and FINGERPRINT. The
 * same arguments give the same bytes, so a retransmission is built again.
 * Returns the length, -EINVAL while the credentials of the peer are not known,
 * or an error of the codec.
 */
int ice_check_request_build(const struct ice_credentials *cred,
			    const struct ice_check_request *request, uint8_t *buf, size_t size);

/* Parse a datagram that has a STUN header. In the order of RFC 8489 section 6.3:
 *
 * - A message that is malformed, not of the Binding method, or whose FINGERPRINT
 *   is wrong is refused. So is a request or a response without FINGERPRINT.
 * - A request (RFC 8489 section 9.1.3) is rejected with 400 if it lacks USERNAME
 *   or both integrity attributes, and with 401 if the part of USERNAME before the
 *   colon is not the agent's username fragment or the integrity, with the
 *   agent's password, does not match; MESSAGE-INTEGRITY-SHA256 is the one
 *   verified when present. An authenticated request is rejected with 420 if it
 *   has unknown comprehension-required attributes and with 400 if it has no
 *   PRIORITY. A request needs only the agent's own credentials.
 * - A response is refused unless its MESSAGE-INTEGRITY matches the password of
 *   the peer (RFC 8489 section 9.1.4), so an error response to a request the
 *   peer could not authenticate is refused. So is one with unknown
 *   comprehension-required attributes, a success response without an
 *   XOR-MAPPED-ADDRESS of a family the build supports, and an error response
 *   without ERROR-CODE: RFC 8489 sections 6.3.3 and 6.3.4 call the transaction
 *   failed then, and here it fails when it runs out of time.
 * - An indication is taken as it is.
 *
 * Returns 0, or -EBADMSG for a message that is refused: the caller drops it,
 * and a transaction it would have answered goes on.
 */
int ice_check_parse(const struct ice_credentials *cred, const uint8_t *buf, size_t len,
		    struct ice_check_msg *msg);

/* Write the success response to a request: XOR-MAPPED-ADDRESS with the address
 * the request came from, the integrity attribute of the request with the
 * agent's password and FINGERPRINT. Returns the length or an error of the codec.
 */
int ice_check_success_build(const struct ice_credentials *cred,
			    const struct ice_check_msg *request, const struct net_sockaddr *from,
			    uint8_t *buf, size_t size);

/* Write an error response to a request: ERROR-CODE, UNKNOWN-ATTRIBUTES for 420,
 * the integrity attribute if the request was authenticated, and FINGERPRINT.
 * Returns the length or an error of the codec.
 */
int ice_check_error_build(const struct ice_credentials *cred, const struct ice_check_msg *request,
			  uint16_t code, uint8_t *buf, size_t size);

/* Write the keepalive of RFC 8445 section 11: a Binding indication with
 * FINGERPRINT and no credentials. Returns the length or an error of the codec.
 */
int ice_check_indication_build(const uint8_t txid[STUN_TXID_SIZE], uint8_t *buf, size_t size);

#endif /* ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CHECK_H_ */
