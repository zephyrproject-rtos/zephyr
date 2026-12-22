/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/net/ice.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/ztest.h>

#include "ice_candidate.h"

/* The largest local preference (RFC 8445 section 5.1.2.1). */
#define LOCAL_PREF_MAX 65535U

/* 2^24 * type preference + 2^8 * local preference + (256 - 1), with the type
 * preferences of RFC 8445 section 5.1.2.2.
 */
#define PRIORITY(type_pref, local_pref) (((type_pref) << 24) + ((local_pref) << 8) + 255U)

static void addr4(struct net_sockaddr_storage *ss, const char *ip)
{
	struct net_sockaddr_in *sin = (struct net_sockaddr_in *)ss;

	memset(ss, 0, sizeof(*ss));
	sin->sin_family = NET_AF_INET;
	zassert_ok(net_addr_pton(NET_AF_INET, ip, &sin->sin_addr));
}

static void addr6(struct net_sockaddr_in6 *sin6, const char *ip)
{
	memset(sin6, 0, sizeof(*sin6));
	sin6->sin6_family = NET_AF_INET6;
	zassert_ok(net_addr_pton(NET_AF_INET6, ip, &sin6->sin6_addr));
}

/*------------------------------------- TEST CANDIDATES ---------------------------------------- */

/* The priority of a candidate is the formula of RFC 8445 section 5.1.2.1 for
 * component 1 with the recommended type preferences; the local preference
 * orders the candidates of one type.
 */
ZTEST(ice, test_candidate_priority)
{
	zassert_equal(ice_candidate_priority(ICE_CANDIDATE_HOST, LOCAL_PREF_MAX),
		      PRIORITY(126U, LOCAL_PREF_MAX));
	zassert_equal(ice_candidate_priority(ICE_CANDIDATE_PEER_REFLEXIVE, LOCAL_PREF_MAX),
		      PRIORITY(110U, LOCAL_PREF_MAX));
	zassert_equal(ice_candidate_priority(ICE_CANDIDATE_SERVER_REFLEXIVE, LOCAL_PREF_MAX),
		      PRIORITY(100U, LOCAL_PREF_MAX));
	zassert_equal(ice_candidate_priority(ICE_CANDIDATE_RELAYED, LOCAL_PREF_MAX),
		      PRIORITY(0U, LOCAL_PREF_MAX));

	zassert_equal(ice_candidate_priority(ICE_CANDIDATE_HOST, 0U), PRIORITY(126U, 0U));
	zassert_true(ice_candidate_priority(ICE_CANDIDATE_HOST, 1U) >
		     ice_candidate_priority(ICE_CANDIDATE_HOST, 0U));
	zassert_true(ice_candidate_priority(ICE_CANDIDATE_RELAYED, 0U) >= 1U);
	zassert_true(ice_candidate_priority(ICE_CANDIDATE_HOST, LOCAL_PREF_MAX) <= INT32_MAX);
}

/* The priority of a pair is 2^32 * MIN(G, D) + 2 * MAX(G, D) + (G > D ? 1 : 0)
 * (RFC 8445 section 6.1.2.3): the two agents get the same number, whichever
 * holds the better candidate.
 */
ZTEST(ice, test_pair_priority)
{
	const uint32_t host = ice_candidate_priority(ICE_CANDIDATE_HOST, LOCAL_PREF_MAX);
	const uint32_t relayed = ice_candidate_priority(ICE_CANDIDATE_RELAYED, LOCAL_PREF_MAX);

	zassert_equal(ice_pair_priority(host, relayed),
		      ((uint64_t)relayed << 32) + 2U * (uint64_t)host + 1U);
	zassert_equal(ice_pair_priority(relayed, host),
		      ((uint64_t)relayed << 32) + 2U * (uint64_t)host);
	zassert_equal(ice_pair_priority(host, host), ((uint64_t)host << 32) + 2U * (uint64_t)host);
	zassert_true(ice_pair_priority(host, host) > ice_pair_priority(host, relayed));
	zassert_equal(ice_pair_priority(INT32_MAX, INT32_MAX),
		      ((uint64_t)INT32_MAX << 32) + 2U * (uint64_t)INT32_MAX);
}

/* Addresses of one family form a pair, and an IPv6 link-local address does so
 * with a link-local one only (RFC 8445 section 6.1.2.2).
 */
ZTEST(ice, test_addrs_pairable)
{
	struct net_sockaddr_storage v4_a;
	struct net_sockaddr_storage v4_b;
	struct net_sockaddr_in6 global_a;
	struct net_sockaddr_in6 global_b;
	struct net_sockaddr_in6 ll_a;
	struct net_sockaddr_in6 ll_b;
	struct net_sockaddr_storage other = {0};

	addr4(&v4_a, "192.0.2.1");
	addr4(&v4_b, "198.51.100.7");
	addr6(&global_a, "2001:db8::1");
	addr6(&global_b, "2001:db8:1::2");
	addr6(&ll_a, "fe80::1");
	addr6(&ll_b, "fe80::2");

	zassert_true(ice_addrs_pairable(net_sad(&v4_a), net_sad(&v4_b)));
	zassert_true(ice_addrs_pairable((struct net_sockaddr *)&global_a,
				       (struct net_sockaddr *)&global_b));
	zassert_true(ice_addrs_pairable((struct net_sockaddr *)&ll_a,
				       (struct net_sockaddr *)&ll_b));

	zassert_false(ice_addrs_pairable(net_sad(&v4_a), (struct net_sockaddr *)&global_a));
	zassert_false(ice_addrs_pairable((struct net_sockaddr *)&global_a, net_sad(&v4_a)));
	zassert_false(ice_addrs_pairable((struct net_sockaddr *)&ll_a,
					(struct net_sockaddr *)&global_a));
	zassert_false(ice_addrs_pairable((struct net_sockaddr *)&global_a,
					(struct net_sockaddr *)&ll_a));
	zassert_false(ice_addrs_pairable(net_sad(&other), net_sad(&other)));
}

/* Two candidates of one type on one socket get the same foundation, any other
 * two get different ones, and the longest one fits (RFC 8445 section 5.1.1.3).
 */
ZTEST(ice, test_candidate_foundation)
{
	static const enum ice_candidate_type types[] = {
		ICE_CANDIDATE_HOST,
		ICE_CANDIDATE_SERVER_REFLEXIVE,
		ICE_CANDIDATE_PEER_REFLEXIVE,
		ICE_CANDIDATE_RELAYED,
	};
	static const uint8_t bases[] = {0U, 1U, UINT8_MAX};
	char one[ICE_FOUNDATION_MAX_LEN + 1U];
	char other[ICE_FOUNDATION_MAX_LEN + 1U];

	ARRAY_FOR_EACH(types, t) {
		ARRAY_FOR_EACH(bases, b) {
			ice_candidate_foundation(types[t], bases[b], one);
			zassert_true(strlen(one) >= 1U && strlen(one) <= ICE_FOUNDATION_MAX_LEN);

			ARRAY_FOR_EACH(types, t2) {
				ARRAY_FOR_EACH(bases, b2) {
					ice_candidate_foundation(types[t2], bases[b2], other);
					zassert_equal(strcmp(one, other) == 0, t == t2 && b == b2,
						      "types %zu and %zu, sockets %zu and %zu", t,
						      t2, b, b2);
				}
			}
		}
	}
}

ZTEST_SUITE(ice, NULL, NULL, NULL, NULL, NULL);
