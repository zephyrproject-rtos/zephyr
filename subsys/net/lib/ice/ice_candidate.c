/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/net/ice.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

#include "ice_candidate.h"

/* RFC 8445 section 5.1.2.2: the recommended type preferences. */
#define TYPE_PREF_HOST             126U
#define TYPE_PREF_PEER_REFLEXIVE   110U
#define TYPE_PREF_SERVER_REFLEXIVE 100U
#define TYPE_PREF_RELAYED          0U

/* RFC 8445 section 5.1.2.1: 256 minus the component ID, which is 1. */
#define COMPONENT_TERM 255U

/* Candidate types a foundation tells apart. */
#define CANDIDATE_TYPES 4U

static uint32_t type_preference(enum ice_candidate_type type)
{
	switch (type) {
	case ICE_CANDIDATE_HOST:
		return TYPE_PREF_HOST;
	case ICE_CANDIDATE_PEER_REFLEXIVE:
		return TYPE_PREF_PEER_REFLEXIVE;
	case ICE_CANDIDATE_SERVER_REFLEXIVE:
		return TYPE_PREF_SERVER_REFLEXIVE;
	default:
		return TYPE_PREF_RELAYED;
	}
}

uint32_t ice_candidate_priority(enum ice_candidate_type type, uint16_t local_pref)
{
	return (type_preference(type) << 24) | ((uint32_t)local_pref << 8) | COMPONENT_TERM;
}

uint64_t ice_pair_priority(uint32_t controlling, uint32_t controlled)
{
	const uint64_t lower = MIN(controlling, controlled);
	const uint64_t higher = MAX(controlling, controlled);

	return (lower << 32) + 2U * higher + ((controlling > controlled) ? 1U : 0U);
}

bool ice_addrs_pairable(const struct net_sockaddr *local, const struct net_sockaddr *remote)
{
	__ASSERT_NO_MSG(local != NULL && remote != NULL);

	if (local->sa_family != remote->sa_family) {
		return false;
	}
	if (local->sa_family == NET_AF_INET) {
		return true;
	}
	if (local->sa_family != NET_AF_INET6) {
		return false;
	}
	return net_ipv6_is_ll_addr(&net_sin6(local)->sin6_addr) ==
	       net_ipv6_is_ll_addr(&net_sin6(remote)->sin6_addr);
}

void ice_candidate_foundation(enum ice_candidate_type type, uint8_t base,
			      char foundation[ICE_FOUNDATION_MAX_LEN + 1U])
{
	uint32_t number = (uint32_t)base * CANDIDATE_TYPES + (uint32_t)type + 1U;
	char digits[4];
	size_t n = 0U;

	__ASSERT_NO_MSG(foundation != NULL);

	/* base is 255 at most, so the number has four digits at most. */
	do {
		digits[n++] = (char)('0' + (number % 10U));
		number /= 10U;
	} while (number != 0U);

	for (size_t i = 0U; i < n; i++) {
		foundation[i] = digits[n - 1U - i];
	}
	foundation[n] = '\0';
}
