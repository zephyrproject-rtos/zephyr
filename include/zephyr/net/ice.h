/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ICE (Interactive Connectivity Establishment) agent, @rfc{8445}
 *
 * An agent for one data stream with one component over UDP.
 */

#ifndef ZEPHYR_INCLUDE_NET_ICE_H_
#define ZEPHYR_INCLUDE_NET_ICE_H_

/**
 * @brief ICE agent
 * @defgroup ice ICE agent
 * @since 4.6
 * @version 0.1.0
 * @ingroup networking
 * @{
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Longest foundation of a candidate, in characters (@rfc{8445,section-5.3}). */
#define ICE_FOUNDATION_MAX_LEN 32U

/** Type of a candidate (@rfc{8445,section-4}). */
enum ice_candidate_type {
	/** Host: an address of the agent itself. */
	ICE_CANDIDATE_HOST = 0,
	/** Server reflexive: the address a STUN server sees the agent at. */
	ICE_CANDIDATE_SERVER_REFLEXIVE,
	/** Peer reflexive: the address the peer sees the agent at, learned from a check. */
	ICE_CANDIDATE_PEER_REFLEXIVE,
	/** Relayed: an address on a TURN server. */
	ICE_CANDIDATE_RELAYED,
};

/** A candidate, as the agents exchange it (@rfc{8445,section-5.3}). */
struct ice_candidate {
	/** Type. */
	enum ice_candidate_type type;
	/** Transport address. */
	struct net_sockaddr_storage addr;
	/** Priority, 1 to 2^31 - 1 (@rfc{8445,section-5.1.2}). */
	uint32_t priority;
	/** Foundation, 1 to 32 characters and a null character. */
	char foundation[ICE_FOUNDATION_MAX_LEN + 1U];
};

/** @cond INTERNAL_HIDDEN */

/* Lengths of the values of PRIORITY and of ICE-CONTROLLED and ICE-CONTROLLING
 * (RFC 8445 section 16.1).
 */
#define ICE_CHECK_PRIORITY_LEN   4U
#define ICE_CHECK_TIEBREAKER_LEN 8U

/* Room for the largest request: USERNAME of two username fragments and a colon,
 * PRIORITY, the role, USE-CANDIDATE, MESSAGE-INTEGRITY and FINGERPRINT.
 */
#define ICE_CHECK_REQUEST_SIZE                                                                     \
	(STUN_HEADER_SIZE + STUN_ATTR_SIZE(2U * CONFIG_ICE_UFRAG_MAX_LEN + 1U) +                   \
	 STUN_ATTR_SIZE(ICE_CHECK_PRIORITY_LEN) + STUN_ATTR_SIZE(ICE_CHECK_TIEBREAKER_LEN) +       \
	 STUN_ATTR_SIZE(0U) + STUN_ATTR_SIZE(STUN_INTEGRITY_LEN) +                                 \
	 STUN_ATTR_SIZE(STUN_FINGERPRINT_LEN))

/* Unknown attributes of a request that its 420 error response lists. */
#define ICE_CHECK_UNKNOWN_MAX 4U

/* Lengths in a response: the class and number of ERROR-CODE before the reason
 * phrase, the longest reason phrase, "Unknown Attribute", and the value of
 * XOR-MAPPED-ADDRESS with an IPv6 address.
 */
#define ICE_CHECK_ERROR_CODE_LEN  4U
#define ICE_CHECK_REASON_MAX_LEN  17U
#define ICE_CHECK_XOR_ADDRESS_LEN 20U

/* Room for the largest response: the 420 error with its list of attributes,
 * MESSAGE-INTEGRITY-SHA256 and FINGERPRINT. A success response is smaller.
 */
#define ICE_CHECK_RESPONSE_SIZE                                                                    \
	(STUN_HEADER_SIZE + STUN_ATTR_SIZE(ICE_CHECK_ERROR_CODE_LEN + ICE_CHECK_REASON_MAX_LEN) +  \
	 STUN_ATTR_SIZE(sizeof(uint16_t) * ICE_CHECK_UNKNOWN_MAX) +                                \
	 STUN_ATTR_SIZE(STUN_INTEGRITY_SHA256_MAX_LEN) + STUN_ATTR_SIZE(STUN_FINGERPRINT_LEN))

/* The short-term credentials of the checks (RFC 8445 section 7.2.2): strings
 * that end with a null character; the peer's are empty until they are known.
 */
struct ice_credentials {
	char local_ufrag[CONFIG_ICE_UFRAG_MAX_LEN + 1];
	char local_password[CONFIG_ICE_PASSWORD_MAX_LEN + 1];
	char remote_ufrag[CONFIG_ICE_UFRAG_MAX_LEN + 1];
	char remote_password[CONFIG_ICE_PASSWORD_MAX_LEN + 1];
};

/* A local candidate: it is on the socket number base. */
struct ice_local_candidate {
	enum ice_candidate_type type;
	struct net_sockaddr_storage addr;
	uint32_t priority;
	uint8_t base;
};

/* A candidate pair of the checklist (RFC 8445 section 6.1.2.6). */
struct ice_pair {
	uint8_t local;
	uint8_t remote;
	uint8_t state;
	/* In a pair whose check succeeded, the valid pair the check produced. */
	uint8_t valid_pair;
	/* The pair is in the valid list. */
	bool valid: 1;
	/* The nominated flag of a valid pair. */
	bool nominated: 1;
	/* The pair is in the triggered-check queue. */
	bool queued: 1;
	/* The next check of the pair nominates the valid pair it produces. */
	bool nominate: 1;
	/* A check of the pair has been started. */
	bool checked: 1;
};

/* The checklist of the data stream, its candidates and its valid list. */
struct ice_checklist {
	struct ice_local_candidate locals[CONFIG_ICE_MAX_LOCAL_CANDIDATES];
	struct ice_candidate remotes[CONFIG_ICE_MAX_REMOTE_CANDIDATES];
	struct ice_pair pairs[CONFIG_ICE_MAX_PAIRS];
	/* The triggered-check queue: pair numbers, the oldest first. */
	uint8_t queue[CONFIG_ICE_MAX_PAIRS];
	uint8_t local_count;
	uint8_t remote_count;
	uint8_t pair_count;
	uint8_t queue_count;
	bool controlling;
	bool concluded;
	bool nomination_failed;
};

/** @endcond */

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_NET_ICE_H_ */
