/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/net/ice.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "ice_candidate.h"
#include "ice_check.h"
#include "ice_checklist.h"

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

/*------------------------------------- TEST CHECKLIST ----------------------------------------- */

BUILD_ASSERT(CONFIG_ICE_MAX_LOCAL_CANDIDATES == 4);
BUILD_ASSERT(CONFIG_ICE_MAX_REMOTE_CANDIDATES == 5);
BUILD_ASSERT(CONFIG_ICE_MAX_PAIRS == 6);

/* Port of every candidate of the tests but the reflexive ones. */
#define CANDIDATE_PORT 1000U
/* Port of a reflexive address: the one a NAT gave. */
#define REFLEXIVE_PORT 4000U

static struct net_sockaddr_storage sa4(const char *ip, uint16_t port)
{
	struct net_sockaddr_storage ss;

	addr4(&ss, ip);
	((struct net_sockaddr_in *)&ss)->sin_port = net_htons(port);
	return ss;
}

/* A candidate of the peer; the local preference orders the ones of a type. */
static struct ice_candidate remote_candidate(enum ice_candidate_type type, const char *ip,
					     uint16_t local_pref, const char *foundation)
{
	struct ice_candidate c = {
		.type = type,
		.addr = sa4(ip, CANDIDATE_PORT),
		.priority = ice_candidate_priority(type, local_pref),
	};

	strncpy(c.foundation, foundation, sizeof(c.foundation) - 1U);
	return c;
}

/* Add a local host candidate on the socket number base. */
static int add_host(struct ice_checklist *cl, const char *ip, uint8_t base, uint16_t local_pref)
{
	const struct net_sockaddr_storage addr = sa4(ip, CANDIDATE_PORT);

	return ice_checklist_add_local(cl, ICE_CANDIDATE_HOST, net_sad(&addr), base,
				       ice_candidate_priority(ICE_CANDIDATE_HOST, local_pref));
}

static int add_remote(struct ice_checklist *cl, enum ice_candidate_type type, const char *ip,
		      uint16_t local_pref, const char *foundation)
{
	const struct ice_candidate c = remote_candidate(type, ip, local_pref, foundation);

	return ice_checklist_add_remote(cl, &c);
}

/* The pair of the two candidates, or -ENOENT. */
static int pair_of(const struct ice_checklist *cl, int local, int remote)
{
	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		if (cl->pairs[i].local == local && cl->pairs[i].remote == remote) {
			return i;
		}
	}
	return -ENOENT;
}

/* The next pair to check, whether or not its check is to nominate. */
static int next_pair(struct ice_checklist *cl)
{
	bool nominate;

	return ice_checklist_next(cl, &nominate);
}

/* The check of the pair got a response that names the local candidate itself. */
static int succeed(struct ice_checklist *cl, int pair, bool nominate)
{
	const struct ice_local_candidate *l = &cl->locals[cl->pairs[pair].local];

	return ice_checklist_check_succeeded(cl, (uint8_t)pair, net_sad(&l->addr), l->priority,
					     nominate);
}

/* A host local candidate is paired with every remote candidate of its family,
 * a reflexive one with none, and a candidate given twice is one candidate
 * (RFC 8445 sections 6.1.2.2 and 6.1.2.4). A remote candidate without a
 * priority or a foundation is refused.
 */
ZTEST(ice, test_checklist_forms_pairs)
{
	const struct net_sockaddr_storage reflexive = sa4("198.51.100.1", REFLEXIVE_PORT);
	const uint32_t reflexive_priority =
		ice_candidate_priority(ICE_CANDIDATE_SERVER_REFLEXIVE, LOCAL_PREF_MAX);
	struct ice_candidate bad = remote_candidate(ICE_CANDIDATE_HOST, "203.0.113.9", 1U, "f");
	struct ice_checklist cl;
	int host;
	int remote;

	ice_checklist_init(&cl, true);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_RUNNING);
	zassert_equal(next_pair(&cl), -ENOENT);

	host = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	zassert_equal(host, 0);
	zassert_equal(ice_checklist_add_local(&cl, ICE_CANDIDATE_SERVER_REFLEXIVE,
					      net_sad(&reflexive), 0U, reflexive_priority),
		      1);
	remote = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a");
	zassert_equal(remote, 0);

	zassert_equal(cl.pair_count, 1U);
	zassert_equal(pair_of(&cl, host, remote), 0);
	zassert_equal(cl.pairs[0].state, ICE_PAIR_FROZEN);

	zassert_equal(add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX), host);
	zassert_equal(add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a"),
		      remote);
	zassert_equal(cl.local_count, 2U);
	zassert_equal(cl.remote_count, 1U);
	zassert_equal(cl.pair_count, 1U);

	zassert_equal(ice_checklist_find_local(&cl, net_sad(&reflexive)), 1);
	zassert_equal(ice_checklist_find_remote(&cl, net_sad(&reflexive)), -ENOENT);

	bad.priority = 0U;
	zassert_equal(ice_checklist_add_remote(&cl, &bad), -EINVAL);
	bad.priority = (uint32_t)INT32_MAX + 1U;
	zassert_equal(ice_checklist_add_remote(&cl, &bad), -EINVAL);
	zassert_equal(ice_checklist_add_remote_peer_reflexive(&cl, net_sad(&bad.addr), 0U),
		      -EINVAL);
	bad.priority = 1U;
	bad.foundation[0] = '\0';
	zassert_equal(ice_checklist_add_remote(&cl, &bad), -EINVAL);
	memset(bad.foundation, 'f', sizeof(bad.foundation));
	zassert_equal(ice_checklist_add_remote(&cl, &bad), -EINVAL);
	zassert_equal(cl.remote_count, 1U);
}

/* The first checks go to one pair of every foundation, the highest priority
 * first; a pair of a foundation that has a check under way stays Frozen until
 * that check succeeds (RFC 8445 sections 6.1.2.6, 6.1.4.2 and 7.2.5.3.3).
 */
ZTEST(ice, test_checklist_order_of_checks)
{
	struct ice_checklist cl;
	int host;
	int first;
	int second;
	int other;

	ice_checklist_init(&cl, true);
	host = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	first = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a");
	second = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.2", LOCAL_PREF_MAX - 1U, "a");
	other = add_remote(&cl, ICE_CANDIDATE_SERVER_REFLEXIVE, "203.0.113.3", LOCAL_PREF_MAX,
			   "b");

	zassert_equal(next_pair(&cl), pair_of(&cl, host, first));
	zassert_equal(cl.pairs[pair_of(&cl, host, second)].state, ICE_PAIR_FROZEN);
	zassert_equal(cl.pairs[pair_of(&cl, host, other)].state, ICE_PAIR_WAITING);
	zassert_equal(next_pair(&cl), pair_of(&cl, host, other));
	zassert_equal(next_pair(&cl), -ENOENT);
	zassert_equal(cl.pairs[pair_of(&cl, host, first)].state, ICE_PAIR_IN_PROGRESS);

	zassert_equal(succeed(&cl, pair_of(&cl, host, first), false), pair_of(&cl, host, first));
	zassert_equal(cl.pairs[pair_of(&cl, host, second)].state, ICE_PAIR_WAITING);
	zassert_equal(next_pair(&cl), pair_of(&cl, host, second));
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_RUNNING);
}

/* The priority of a pair follows the role: of two pairs with the same two
 * candidate priorities, the one whose better candidate is the controlling
 * agent's goes first (RFC 8445 section 6.1.2.3).
 */
ZTEST(ice, test_checklist_order_follows_role)
{
	static const bool roles[] = {true, false};

	ARRAY_FOR_EACH(roles, i) {
		struct ice_checklist cl;
		int low_local;
		int high_local;
		int high_remote;
		int low_remote;

		ice_checklist_init(&cl, roles[i]);
		low_local = add_host(&cl, "192.0.2.1", 0U, 1U);
		high_local = add_host(&cl, "192.0.2.2", 1U, 2U);
		high_remote = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", 2U, "a");
		low_remote = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.2", 1U, "b");

		zassert_equal(next_pair(&cl), pair_of(&cl, high_local, high_remote));
		if (roles[i]) {
			zassert_equal(next_pair(&cl),
				      pair_of(&cl, high_local, low_remote));
			zassert_equal(next_pair(&cl),
				      pair_of(&cl, low_local, high_remote));
		} else {
			zassert_equal(next_pair(&cl),
				      pair_of(&cl, low_local, high_remote));
			zassert_equal(next_pair(&cl),
				      pair_of(&cl, high_local, low_remote));
		}
		zassert_equal(next_pair(&cl), pair_of(&cl, low_local, low_remote));
	}
}

/* A request of the peer queues its pair for a triggered check, which goes
 * before the ordinary ones in the order of the requests; a pair that is
 * In-Progress has its transaction cancelled, and one that has succeeded is left
 * alone (RFC 8445 sections 6.1.4.1 and 7.3.1.4).
 */
ZTEST(ice, test_checklist_triggered_checks)
{
	struct ice_checklist cl;
	bool cancel = true;
	int host;
	int high;
	int mid;
	int low;

	ice_checklist_init(&cl, false);
	host = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	high = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", 3U, "a");
	mid = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.2", 2U, "b");
	low = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.3", 1U, "c");

	zassert_equal(ice_checklist_trigger(&cl, host, low, false, &cancel),
		      pair_of(&cl, host, low));
	zassert_false(cancel);
	zassert_equal(ice_checklist_trigger(&cl, host, mid, false, &cancel),
		      pair_of(&cl, host, mid));
	zassert_equal(ice_checklist_trigger(&cl, host, low, false, &cancel),
		      pair_of(&cl, host, low));
	zassert_equal(cl.queue_count, 2U);

	zassert_equal(next_pair(&cl), pair_of(&cl, host, low));
	zassert_equal(next_pair(&cl), pair_of(&cl, host, mid));
	zassert_equal(next_pair(&cl), pair_of(&cl, host, high));

	zassert_equal(ice_checklist_trigger(&cl, host, high, false, &cancel),
		      pair_of(&cl, host, high));
	zassert_true(cancel);
	zassert_equal(cl.pairs[pair_of(&cl, host, high)].state, ICE_PAIR_WAITING);
	zassert_equal(next_pair(&cl), pair_of(&cl, host, high));

	zassert_equal(succeed(&cl, pair_of(&cl, host, high), false), pair_of(&cl, host, high));
	zassert_equal(ice_checklist_trigger(&cl, host, high, false, &cancel),
		      pair_of(&cl, host, high));
	zassert_false(cancel);
	zassert_equal(cl.queue_count, 0U);
	zassert_equal(cl.pairs[pair_of(&cl, host, high)].state, ICE_PAIR_SUCCEEDED);

	ice_checklist_check_failed(&cl, (uint8_t)pair_of(&cl, host, low), false);
	zassert_equal(ice_checklist_trigger(&cl, host, low, false, &cancel),
		      pair_of(&cl, host, low));
	zassert_equal(cl.pairs[pair_of(&cl, host, low)].state, ICE_PAIR_WAITING);
}

/* A request from an address no candidate has gives a peer-reflexive remote
 * candidate with one pair, the one of the request; the candidate the peer
 * signals for that address later takes its place and is paired with the other
 * local candidates too (RFC 8445 sections 7.3.1.3 and 7.3.1.4).
 */
ZTEST(ice, test_checklist_peer_reflexive_remote)
{
	const struct net_sockaddr_storage from = sa4("203.0.113.7", CANDIDATE_PORT);
	struct ice_checklist cl;
	bool cancel;
	int first;
	int second;
	int remote;
	int pair;

	ice_checklist_init(&cl, false);
	first = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	second = add_host(&cl, "192.0.2.2", 1U, LOCAL_PREF_MAX - 1U);

	remote = ice_checklist_add_remote_peer_reflexive(
		&cl, net_sad(&from),
		ice_candidate_priority(ICE_CANDIDATE_PEER_REFLEXIVE, LOCAL_PREF_MAX));
	zassert_equal(remote, 0);
	zassert_equal(cl.pair_count, 0U);
	zassert_equal(ice_checklist_find_remote(&cl, net_sad(&from)), remote);

	pair = ice_checklist_trigger(&cl, first, remote, false, &cancel);
	zassert_equal(pair, pair_of(&cl, first, remote));
	zassert_equal(cl.pair_count, 1U);
	zassert_equal(cl.pairs[pair].state, ICE_PAIR_WAITING);
	zassert_equal(next_pair(&cl), pair);

	zassert_equal(add_remote(&cl, ICE_CANDIDATE_SERVER_REFLEXIVE, "203.0.113.7", 1U, "s"),
		      remote);
	zassert_equal(cl.remote_count, 1U);
	zassert_equal(cl.remotes[remote].type, ICE_CANDIDATE_SERVER_REFLEXIVE);
	zassert_equal(cl.pair_count, 2U);
	zassert_equal(cl.pairs[pair].state, ICE_PAIR_IN_PROGRESS);
	zassert_true(pair_of(&cl, second, remote) >= 0);
}

/* A response that names an address no local candidate has gives a
 * peer-reflexive local candidate and a valid pair of its own; the nomination
 * repeats the check that produced the valid pair, and its success nominates it
 * (RFC 8445 sections 7.2.5.3 and 8.1.1).
 */
ZTEST(ice, test_checklist_valid_pair_and_nomination)
{
	const struct net_sockaddr_storage mapped = sa4("198.51.100.1", REFLEXIVE_PORT);
	const uint32_t priority =
		ice_candidate_priority(ICE_CANDIDATE_PEER_REFLEXIVE, LOCAL_PREF_MAX);
	struct ice_checklist cl;
	bool nominate;
	int host;
	int remote;
	int checked;
	int valid;

	ice_checklist_init(&cl, true);
	host = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	remote = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a");
	zassert_equal(ice_checklist_best_valid(&cl), -ENOENT);

	checked = ice_checklist_next(&cl, &nominate);
	zassert_equal(checked, pair_of(&cl, host, remote));
	zassert_false(nominate);
	valid = ice_checklist_check_succeeded(&cl, (uint8_t)checked, net_sad(&mapped), priority,
					      false);

	zassert_not_equal(valid, checked);
	zassert_equal(cl.local_count, 2U);
	zassert_equal(cl.locals[cl.pairs[valid].local].type, ICE_CANDIDATE_PEER_REFLEXIVE);
	zassert_equal(cl.locals[cl.pairs[valid].local].priority, priority);
	zassert_equal(cl.locals[cl.pairs[valid].local].base, 0U);
	zassert_equal(cl.pairs[valid].remote, remote);
	zassert_equal(cl.pairs[valid].state, ICE_PAIR_SUCCEEDED);
	zassert_equal(cl.pairs[checked].state, ICE_PAIR_SUCCEEDED);
	zassert_true(cl.pairs[valid].valid);
	zassert_false(cl.pairs[checked].valid);
	zassert_equal(ice_checklist_best_valid(&cl), valid);
	zassert_equal(ice_checklist_selected(&cl), -ENOENT);
	zassert_equal(next_pair(&cl), -ENOENT);

	zassert_equal(ice_checklist_nominate(&cl, (uint8_t)checked), -ENOENT);
	zassert_equal(ice_checklist_nominate(&cl, (uint8_t)valid), checked);
	zassert_equal(ice_checklist_next(&cl, &nominate), checked);
	zassert_true(nominate);
	zassert_equal(ice_checklist_check_succeeded(&cl, (uint8_t)checked, net_sad(&mapped),
						    priority, nominate),
		      valid);
	zassert_equal(cl.local_count, 2U);
	zassert_equal(ice_checklist_selected(&cl), valid);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_RUNNING);

	ice_checklist_conclude(&cl);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_COMPLETED);
	zassert_equal(next_pair(&cl), -ENOENT);
	zassert_equal(ice_checklist_selected(&cl), valid);
}

/* A request with USE-CANDIDATE nominates the valid pair of a pair that has
 * succeeded at once, and that of any other pair when its triggered check
 * succeeds; of several nominated pairs the one of the highest priority is
 * selected, also after the checks were stopped (RFC 8445 sections 7.3.1.5 and
 * 8.1.1).
 */
ZTEST(ice, test_checklist_nomination_by_the_peer)
{
	struct ice_checklist cl;
	bool cancel;
	bool nominate;
	int host;
	int high;
	int low;
	int unchecked;

	ice_checklist_init(&cl, false);
	host = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	high = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", 3U, "a");
	low = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.2", 2U, "b");
	unchecked = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.3", 1U, "c");

	zassert_equal(ice_checklist_trigger(&cl, host, low, true, &cancel),
		      pair_of(&cl, host, low));
	zassert_equal(ice_checklist_next(&cl, &nominate), pair_of(&cl, host, low));
	zassert_true(nominate);
	zassert_equal(ice_checklist_selected(&cl), -ENOENT);
	zassert_equal(succeed(&cl, pair_of(&cl, host, low), nominate), pair_of(&cl, host, low));
	zassert_equal(ice_checklist_selected(&cl), pair_of(&cl, host, low));

	zassert_equal(next_pair(&cl), pair_of(&cl, host, high));
	zassert_equal(succeed(&cl, pair_of(&cl, host, high), false), pair_of(&cl, host, high));
	zassert_equal(ice_checklist_selected(&cl), pair_of(&cl, host, low));

	ice_checklist_conclude(&cl);
	zassert_equal(ice_checklist_trigger(&cl, host, high, true, &cancel),
		      pair_of(&cl, host, high));
	zassert_equal(ice_checklist_selected(&cl), pair_of(&cl, host, high));

	zassert_equal(ice_checklist_trigger(&cl, host, unchecked, true, &cancel), -ENOENT);
	zassert_equal(cl.queue_count, 0U);
}

/* The checklist has failed when every pair has failed, until a request of the
 * peer puts a pair back; a failed check that was to nominate fails it for good
 * and takes its pair out of the valid list (RFC 8445 sections 7.2.5.3.4 and
 * 7.2.5.4).
 */
ZTEST(ice, test_checklist_failure)
{
	struct ice_checklist cl;
	bool cancel;
	bool nominate;
	int host;
	int remote;
	int pair;

	ice_checklist_init(&cl, true);
	host = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	remote = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a");

	pair = next_pair(&cl);
	ice_checklist_check_failed(&cl, (uint8_t)pair, false);
	zassert_equal(cl.pairs[pair].state, ICE_PAIR_FAILED);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_FAILED);

	zassert_equal(ice_checklist_trigger(&cl, host, remote, false, &cancel), pair);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_RUNNING);
	zassert_equal(next_pair(&cl), pair);
	zassert_equal(succeed(&cl, pair, false), pair);

	zassert_equal(ice_checklist_nominate(&cl, (uint8_t)pair), pair);
	zassert_equal(ice_checklist_next(&cl, &nominate), pair);
	zassert_true(nominate);
	ice_checklist_check_failed(&cl, (uint8_t)pair, nominate);
	zassert_equal(ice_checklist_best_valid(&cl), -ENOENT);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_FAILED);

	zassert_equal(ice_checklist_trigger(&cl, host, remote, false, &cancel), pair);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_FAILED);
}

/* The result of a cancelled transaction: its failure changes nothing, and its
 * success makes the pair Succeeded, takes it out of the triggered-check queue
 * and, as a request with USE-CANDIDATE had queued it, nominates its valid pair
 * (RFC 8445 sections 7.3.1.4 and 7.3.1.5).
 */
ZTEST(ice, test_checklist_cancelled_transaction)
{
	struct ice_checklist cl;
	bool cancel;
	int host;
	int remote;
	int pair;

	ice_checklist_init(&cl, false);
	host = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	remote = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a");

	pair = next_pair(&cl);
	zassert_equal(ice_checklist_trigger(&cl, host, remote, true, &cancel), pair);
	zassert_true(cancel);

	ice_checklist_check_failed(&cl, (uint8_t)pair, false);
	zassert_equal(cl.pairs[pair].state, ICE_PAIR_WAITING);
	zassert_equal(cl.queue_count, 1U);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_RUNNING);

	zassert_equal(succeed(&cl, pair, false), pair);
	zassert_equal(cl.pairs[pair].state, ICE_PAIR_SUCCEEDED);
	zassert_equal(cl.queue_count, 0U);
	zassert_equal(ice_checklist_selected(&cl), pair);
	zassert_equal(next_pair(&cl), -ENOENT);
	zassert_equal(ice_checklist_state(&cl), ICE_CHECKLIST_RUNNING);
}

/* When the table of local candidates has no room for the peer-reflexive
 * candidate of a response, the checked pair itself is the valid pair.
 */
ZTEST(ice, test_checklist_success_with_full_tables)
{
	const struct net_sockaddr_storage mapped = sa4("198.51.100.1", REFLEXIVE_PORT);
	static const char *const hosts[CONFIG_ICE_MAX_LOCAL_CANDIDATES] = {
		"192.0.2.1", "192.0.2.2", "192.0.2.3", "192.0.2.4",
	};
	struct ice_checklist cl;
	int pair;

	ice_checklist_init(&cl, true);
	ARRAY_FOR_EACH(hosts, i) {
		zassert_equal(add_host(&cl, hosts[i], (uint8_t)i, (uint16_t)(i + 1U)), (int)i);
	}
	zassert_equal(add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a"), 0);

	pair = next_pair(&cl);
	zassert_true(pair >= 0);
	zassert_equal(ice_checklist_check_succeeded(
			      &cl, (uint8_t)pair, net_sad(&mapped),
			      ice_candidate_priority(ICE_CANDIDATE_PEER_REFLEXIVE, 1U), false),
		      pair);
	zassert_equal(cl.local_count, CONFIG_ICE_MAX_LOCAL_CANDIDATES);
	zassert_true(cl.pairs[pair].valid);
	zassert_equal(ice_checklist_best_valid(&cl), pair);
}

/* In a full table a new pair takes the place of the pair of the lowest priority
 * that no check was started for, if its own priority is higher; the pair of a
 * request takes such a place whatever its priority; and when every pair has
 * been checked no pair makes room (RFC 8445 section 6.1.2.5).
 */
ZTEST(ice, test_checklist_full_table)
{
	const struct net_sockaddr_storage from = sa4("203.0.113.9", CANDIDATE_PORT);
	struct ice_checklist cl;
	bool cancel;
	int first;
	int second;
	int lowest;
	int low;
	int reflexive;

	ice_checklist_init(&cl, true);
	first = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	second = add_host(&cl, "192.0.2.2", 1U, LOCAL_PREF_MAX - 1U);
	lowest = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", 2U, "a");
	(void)add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.2", 4U, "b");
	(void)add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.3", 5U, "c");
	zassert_equal(cl.pair_count, CONFIG_ICE_MAX_PAIRS);

	low = add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.4", 3U, "d");
	zassert_true(low >= 0);
	zassert_equal(cl.pair_count, CONFIG_ICE_MAX_PAIRS);
	zassert_true(pair_of(&cl, first, low) >= 0);
	zassert_true(pair_of(&cl, second, low) >= 0);
	zassert_equal(pair_of(&cl, first, lowest), -ENOENT);
	zassert_equal(pair_of(&cl, second, lowest), -ENOENT);

	reflexive = ice_checklist_add_remote_peer_reflexive(&cl, net_sad(&from), 1U);
	zassert_true(reflexive >= 0);
	zassert_true(ice_checklist_trigger(&cl, first, reflexive, false, &cancel) >= 0);
	zassert_equal(cl.pair_count, CONFIG_ICE_MAX_PAIRS);
	zassert_true(pair_of(&cl, first, reflexive) >= 0);

	while (next_pair(&cl) >= 0) {
		for (uint8_t i = 0U; i < cl.pair_count; i++) {
			if (cl.pairs[i].state == ICE_PAIR_IN_PROGRESS) {
				(void)succeed(&cl, i, false);
			}
		}
	}
	zassert_equal(ice_checklist_trigger(&cl, second, reflexive, false, &cancel), -ENOMEM);
	zassert_equal(pair_of(&cl, second, reflexive), -ENOENT);
}

/* A change of role takes the order to nominate from the pairs: the check that
 * was queued to nominate is made, and nominates nothing (RFC 8445 section
 * 7.2.5.1).
 */
ZTEST(ice, test_checklist_role_change)
{
	struct ice_checklist cl;
	bool nominate = true;
	int pair;

	ice_checklist_init(&cl, true);
	(void)add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	(void)add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a");

	pair = next_pair(&cl);
	zassert_equal(succeed(&cl, pair, false), pair);
	zassert_equal(ice_checklist_nominate(&cl, (uint8_t)pair), pair);

	ice_checklist_set_role(&cl, false);
	zassert_false(cl.controlling);
	zassert_equal(ice_checklist_next(&cl, &nominate), pair);
	zassert_false(nominate);
	zassert_equal(succeed(&cl, pair, nominate), pair);
	zassert_equal(ice_checklist_selected(&cl), -ENOENT);
}

/* A pair whose check is to be made again waits in the triggered-check queue,
 * ahead of the ordinary checks. Only a pair that is In-Progress is queued, and
 * none of a checklist that is concluded.
 */
ZTEST(ice, test_checklist_requeue)
{
	struct ice_checklist cl;
	int first;
	int second;

	ice_checklist_init(&cl, true);
	(void)add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	(void)add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a");
	(void)add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.2", LOCAL_PREF_MAX - 1U, "b");
	zassert_equal(ice_checklist_count(&cl, ICE_PAIR_FROZEN), 2U);

	first = next_pair(&cl);
	zassert_equal(ice_checklist_count(&cl, ICE_PAIR_IN_PROGRESS), 1U);
	zassert_equal(ice_checklist_count(&cl, ICE_PAIR_WAITING), 1U);
	second = first == 0 ? 1 : 0;

	ice_checklist_requeue(&cl, (uint8_t)second);
	zassert_equal(cl.queue_count, 0U);

	ice_checklist_requeue(&cl, (uint8_t)first);
	zassert_equal(cl.pairs[first].state, ICE_PAIR_WAITING);
	zassert_equal(cl.queue_count, 1U);
	zassert_equal(ice_checklist_count(&cl, ICE_PAIR_IN_PROGRESS), 0U);
	zassert_equal(ice_checklist_count(&cl, ICE_PAIR_WAITING), 2U);
	zassert_equal(next_pair(&cl), first);

	ice_checklist_conclude(&cl);
	ice_checklist_requeue(&cl, (uint8_t)first);
	zassert_equal(cl.pairs[first].state, ICE_PAIR_IN_PROGRESS);
	zassert_equal(cl.queue_count, 0U);
}

/* A pair of a higher priority is pending while it is Frozen, Waiting or
 * In-Progress, and no longer when it has failed. A pair of a lower priority
 * does not count.
 */
ZTEST(ice, test_checklist_higher_pending)
{
	struct ice_checklist cl;
	int host;
	int best;
	int frozen;
	int worst;

	ice_checklist_init(&cl, true);
	host = add_host(&cl, "192.0.2.1", 0U, LOCAL_PREF_MAX);
	best = pair_of(&cl, host,
		       add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.1", LOCAL_PREF_MAX, "a"));
	frozen = pair_of(&cl, host, add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.2",
					       LOCAL_PREF_MAX - 1U, "a"));
	worst = pair_of(&cl, host, add_remote(&cl, ICE_CANDIDATE_HOST, "203.0.113.3",
					      LOCAL_PREF_MAX - 2U, "b"));

	zassert_equal(next_pair(&cl), best);
	zassert_equal(next_pair(&cl), worst);
	zassert_equal(succeed(&cl, worst, false), worst);
	zassert_equal(cl.pairs[best].state, ICE_PAIR_IN_PROGRESS);
	zassert_true(ice_checklist_higher_pending(&cl, (uint8_t)worst));
	zassert_false(ice_checklist_higher_pending(&cl, (uint8_t)best));

	ice_checklist_check_failed(&cl, (uint8_t)best, false);
	zassert_equal(cl.pairs[frozen].state, ICE_PAIR_FROZEN);
	zassert_true(ice_checklist_higher_pending(&cl, (uint8_t)worst));

	zassert_equal(next_pair(&cl), frozen);
	zassert_true(ice_checklist_higher_pending(&cl, (uint8_t)worst));
	ice_checklist_check_failed(&cl, (uint8_t)frozen, false);
	zassert_false(ice_checklist_higher_pending(&cl, (uint8_t)worst));
}

/*--------------------------------------- TEST CHECKS ------------------------------------------ */

/* The transaction id of the messages of the tests. */
static const uint8_t check_txid[STUN_TXID_SIZE] = {
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c,
};

/* A comprehension-required attribute type no one understands. */
#define UNKNOWN_ATTR 0x7f00U

/* The credentials of the two agents of the tests, each as the agent holds them. */
static const struct ice_credentials left_cred = {
	.local_ufrag = "Lfrg",
	.local_password = "left-password-22-chars",
	.remote_ufrag = "Rfrag",
	.remote_password = "right-password-23-chars",
};
static const struct ice_credentials right_cred = {
	.local_ufrag = "Rfrag",
	.local_password = "right-password-23-chars",
	.remote_ufrag = "Lfrg",
	.remote_password = "left-password-22-chars",
};

/* The request the left agent sends in the tests. */
static const struct ice_check_request left_request = {
	.txid = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c},
	.priority = 0x6e0001ffU,
	.controlling = true,
	.tiebreaker = 0x0123456789abcdefULL,
	.use_candidate = true,
};

/* A Binding message that the codec builds attribute by attribute: what a test
 * leaves out or adds is what it is about. A message without a type is a
 * request, and one without a password is signed with the right agent's.
 */
struct raw_msg {
	uint16_t type;
	const char *username;
	const char *password;
	bool priority;
	bool role;
	bool unknown;
	bool mapped;
	bool error_code;
	bool sha1;
	bool sha256;
	bool no_fingerprint;
};

static size_t raw_build(const struct raw_msg *raw, uint8_t *buf, size_t size)
{
	const char *password = (raw->password != NULL) ? raw->password : right_cred.local_password;
	const uint16_t type = (raw->type != 0U) ? raw->type : STUN_BINDING_REQUEST;
	const struct net_sockaddr_storage mapped = sa4("198.51.100.1", REFLEXIVE_PORT);
	static const uint8_t value[4];
	struct stun_builder b;
	int len;

	zassert_ok(stun_builder_init(&b, buf, size, type, check_txid));
	if (raw->username != NULL) {
		zassert_ok(stun_add_username(&b, raw->username));
	}
	if (raw->priority) {
		zassert_ok(stun_add_priority(&b, left_request.priority));
	}
	if (raw->role) {
		zassert_ok(stun_add_ice_controlled(&b, left_request.tiebreaker));
	}
	if (raw->unknown) {
		zassert_ok(stun_add_attr(&b, UNKNOWN_ATTR, value, sizeof(value)));
	}
	if (raw->mapped) {
		zassert_ok(stun_add_xor_mapped_address(&b, net_sad(&mapped)));
	}
	if (raw->error_code) {
		zassert_ok(stun_add_error_code(&b, STUN_ERROR_ROLE_CONFLICT, NULL));
	}
	if (raw->sha1) {
		zassert_ok(stun_add_integrity(&b, (const uint8_t *)password, strlen(password)));
	}
	if (raw->sha256) {
		zassert_ok(stun_add_integrity_sha256(&b, (const uint8_t *)password,
						     strlen(password)));
	}
	len = raw->no_fingerprint ? stun_builder_len(&b) : stun_finish_plain(&b);
	zassert_true(len > 0);
	return (size_t)len;
}

/* The request of one agent is, for the other, a request with the same fields
 * and the sender's username fragment; the peer's credentials are not needed to
 * take it. Built twice it is the same bytes, and it fits the request size
 * (RFC 8445 sections 7.1, 7.2.2 and 7.3).
 */
ZTEST(ice, test_check_request)
{
	struct ice_credentials right_alone = right_cred;
	uint8_t buf[ICE_CHECK_REQUEST_SIZE];
	uint8_t again[ICE_CHECK_REQUEST_SIZE];
	struct ice_check_msg msg;
	int len;

	len = ice_check_request_build(&left_cred, &left_request, buf, sizeof(buf));
	zassert_true(len > 0);
	zassert_equal(ice_check_request_build(&left_cred, &left_request, again, sizeof(again)),
		      len);
	zassert_mem_equal(buf, again, len);

	memset(right_alone.remote_ufrag, 0, sizeof(right_alone.remote_ufrag));
	memset(right_alone.remote_password, 0, sizeof(right_alone.remote_password));
	zassert_ok(ice_check_parse(&right_alone, buf, len, &msg));

	zassert_equal(msg.kind, ICE_CHECK_REQUEST);
	zassert_mem_equal(msg.txid, left_request.txid, sizeof(msg.txid));
	zassert_equal(msg.priority, left_request.priority);
	zassert_true(msg.has_role);
	zassert_true(msg.controlling);
	zassert_equal(msg.tiebreaker, left_request.tiebreaker);
	zassert_true(msg.use_candidate);
	zassert_true(msg.authenticated);
	zassert_false(msg.sha256);
	zassert_equal(msg.remote_ufrag_len, strlen(left_cred.local_ufrag));
	zassert_mem_equal(msg.remote_ufrag, left_cred.local_ufrag, msg.remote_ufrag_len);

	zassert_equal(ice_check_request_build(&right_alone, &left_request, buf, sizeof(buf)),
		      -EINVAL);
	zassert_equal(ice_check_request_build(&left_cred, &left_request, buf, STUN_HEADER_SIZE),
		      -EMSGSIZE);
}

/* The largest request fits ICE_CHECK_REQUEST_SIZE: username fragments of the
 * longest length and USE-CANDIDATE.
 */
ZTEST(ice, test_check_largest_request)
{
	struct ice_credentials cred = left_cred;
	uint8_t buf[ICE_CHECK_REQUEST_SIZE];

	memset(cred.local_ufrag, 'l', sizeof(cred.local_ufrag) - 1U);
	memset(cred.remote_ufrag, 'r', sizeof(cred.remote_ufrag) - 1U);

	zassert_equal(ice_check_request_build(&cred, &left_request, buf, sizeof(buf)),
		      sizeof(buf));
}

/* The sample request of RFC 5769 section 2.1, from a controlled agent to the
 * one with the username fragment "evtj", is taken with the password of that
 * section.
 */
ZTEST(ice, test_check_rfc5769_request)
{
	static const uint8_t request[] = {
		0x00, 0x01, 0x00, 0x58, 0x21, 0x12, 0xa4, 0x42, 0xb7, 0xe7, 0xa7, 0x01,
		0xbc, 0x34, 0xd6, 0x86, 0xfa, 0x87, 0xdf, 0xae, 0x80, 0x22, 0x00, 0x10,
		0x53, 0x54, 0x55, 0x4e, 0x20, 0x74, 0x65, 0x73, 0x74, 0x20, 0x63, 0x6c,
		0x69, 0x65, 0x6e, 0x74, 0x00, 0x24, 0x00, 0x04, 0x6e, 0x00, 0x01, 0xff,
		0x80, 0x29, 0x00, 0x08, 0x93, 0x2f, 0xf9, 0xb1, 0x51, 0x26, 0x3b, 0x36,
		0x00, 0x06, 0x00, 0x09, 0x65, 0x76, 0x74, 0x6a, 0x3a, 0x68, 0x36, 0x76,
		0x59, 0x20, 0x20, 0x20, 0x00, 0x08, 0x00, 0x14, 0x9a, 0xea, 0xa7, 0x0c,
		0xbf, 0xd8, 0xcb, 0x56, 0x78, 0x1e, 0xf2, 0xb5, 0xb2, 0xd3, 0xf2, 0x49,
		0xc1, 0xb5, 0x71, 0xa2, 0x80, 0x28, 0x00, 0x04, 0xe5, 0x7a, 0x3b, 0xcf,
	};
	static const struct ice_credentials cred = {
		.local_ufrag = "evtj",
		.local_password = "VOkJxbRl1RmTxUk/WvJxBt",
	};
	struct ice_check_msg msg;

	zassert_ok(ice_check_parse(&cred, request, sizeof(request), &msg));
	zassert_equal(msg.kind, ICE_CHECK_REQUEST);
	zassert_equal(msg.priority, 0x6e0001ffU);
	zassert_true(msg.has_role);
	zassert_false(msg.controlling);
	zassert_equal(msg.tiebreaker, 0x932ff9b151263b36ULL);
	zassert_false(msg.use_candidate);
	zassert_equal(msg.remote_ufrag_len, 4U);
	zassert_mem_equal(msg.remote_ufrag, "h6vY", 4U);
}

/* The success response carries the address the request came from and is taken
 * only with the password it was signed with (RFC 8445 section 7.3, RFC 8489
 * section 9.1.4).
 */
ZTEST(ice, test_check_success_response)
{
	const struct net_sockaddr_storage from = sa4("198.51.100.1", REFLEXIVE_PORT);
	struct ice_credentials other = left_cred;
	uint8_t buf[ICE_CHECK_REQUEST_SIZE];
	uint8_t reply[ICE_CHECK_RESPONSE_SIZE];
	struct ice_check_msg request;
	struct ice_check_msg response;
	int len;

	len = ice_check_request_build(&left_cred, &left_request, buf, sizeof(buf));
	zassert_ok(ice_check_parse(&right_cred, buf, len, &request));

	len = ice_check_success_build(&right_cred, &request, net_sad(&from), reply,
				      sizeof(reply));
	zassert_true(len > 0);
	zassert_ok(ice_check_parse(&left_cred, reply, len, &response));
	zassert_equal(response.kind, ICE_CHECK_SUCCESS);
	zassert_mem_equal(response.txid, left_request.txid, sizeof(response.txid));
	zassert_mem_equal(&response.mapped, &from, sizeof(struct net_sockaddr_in));

	other.remote_password[0] = 'x';
	zassert_equal(ice_check_parse(&other, reply, len, &response), -EBADMSG);
	memset(other.remote_password, 0, sizeof(other.remote_password));
	zassert_equal(ice_check_parse(&other, reply, len, &response), -EBADMSG);
}

/* A request is rejected in the order of RFC 8489 sections 6.3 and 9.1.3: 400
 * without USERNAME or integrity, 401 for another username fragment or a wrong
 * signature, then, signed, 420 for an unknown attribute and 400 without
 * PRIORITY. A request with neither role attribute is taken.
 */
ZTEST(ice, test_check_request_rejected)
{
	static const struct {
		struct raw_msg raw;
		enum ice_check_kind kind;
		uint16_t error_code;
		bool authenticated;
	} cases[] = {
		{{.priority = true, .role = true, .sha1 = true},
		 ICE_CHECK_REQUEST_REJECTED, STUN_ERROR_BAD_REQUEST, false},
		{{.username = "Rfrag:Lfrg", .priority = true, .role = true},
		 ICE_CHECK_REQUEST_REJECTED, STUN_ERROR_BAD_REQUEST, false},
		{{.username = "Rfra:Lfrg", .priority = true, .role = true, .sha1 = true},
		 ICE_CHECK_REQUEST_REJECTED, STUN_ERROR_UNAUTHENTICATED, false},
		{{.username = "Rfrag", .priority = true, .role = true, .sha1 = true},
		 ICE_CHECK_REQUEST_REJECTED, STUN_ERROR_UNAUTHENTICATED, false},
		{{.username = "Rfrag:Lfrg", .password = "another-password-22-ch", .priority = true,
		  .role = true, .sha1 = true},
		 ICE_CHECK_REQUEST_REJECTED, STUN_ERROR_UNAUTHENTICATED, false},
		{{.username = "Rfrag:Lfrg", .password = "another-password-22-ch", .priority = true,
		  .role = true, .sha256 = true},
		 ICE_CHECK_REQUEST_REJECTED, STUN_ERROR_UNAUTHENTICATED, false},
		{{.username = "Rfrag:Lfrg", .priority = true, .role = true, .unknown = true,
		  .sha1 = true},
		 ICE_CHECK_REQUEST_REJECTED, STUN_ERROR_UNKNOWN_ATTRIBUTE, true},
		{{.username = "Rfrag:Lfrg", .role = true, .sha1 = true},
		 ICE_CHECK_REQUEST_REJECTED, STUN_ERROR_BAD_REQUEST, true},
		{{.username = "Rfrag:Lfrg", .priority = true, .sha1 = true},
		 ICE_CHECK_REQUEST, 0U, true},
	};
	uint8_t buf[ICE_CHECK_REQUEST_SIZE];
	struct ice_check_msg msg;
	size_t len;

	ARRAY_FOR_EACH(cases, i) {
		len = raw_build(&cases[i].raw, buf, sizeof(buf));
		zassert_ok(ice_check_parse(&right_cred, buf, len, &msg), "case %zu", i);
		zassert_equal(msg.kind, cases[i].kind, "case %zu", i);
		zassert_equal(msg.error_code, cases[i].error_code, "case %zu", i);
		zassert_equal(msg.authenticated, cases[i].authenticated, "case %zu", i);
		zassert_equal(msg.has_role, cases[i].raw.role && msg.kind == ICE_CHECK_REQUEST);
	}

}

/* A message is refused, to be dropped, when its FINGERPRINT is wrong, when a
 * request or a response has none, and when a response is a success without
 * XOR-MAPPED-ADDRESS, an error without ERROR-CODE, has an unknown
 * comprehension-required attribute, or is not signed with the password of the
 * peer (RFC 8445 sections 7.2.4 and 7.3, RFC 8489 sections 6.3 and 9.1.4).
 */
ZTEST(ice, test_check_refused)
{
	static const struct {
		struct raw_msg raw;
		bool taken;
	} cases[] = {
		{{.username = "Rfrag:Lfrg", .priority = true, .role = true, .sha1 = true}, true},
		{{.username = "Rfrag:Lfrg", .priority = true, .role = true, .sha1 = true,
		  .no_fingerprint = true}, false},
		{{.type = STUN_BINDING_SUCCESS_RESPONSE, .mapped = true, .sha1 = true}, true},
		{{.type = STUN_BINDING_SUCCESS_RESPONSE, .mapped = true, .sha1 = true,
		  .no_fingerprint = true}, false},
		{{.type = STUN_BINDING_SUCCESS_RESPONSE, .sha1 = true}, false},
		{{.type = STUN_BINDING_SUCCESS_RESPONSE, .mapped = true, .unknown = true,
		  .sha1 = true}, false},
		{{.type = STUN_BINDING_SUCCESS_RESPONSE, .mapped = true}, false},
		{{.type = STUN_BINDING_SUCCESS_RESPONSE, .mapped = true, .sha256 = true}, false},
		{{.type = STUN_BINDING_SUCCESS_RESPONSE, .password = "another-password-22-ch",
		  .mapped = true, .sha1 = true}, false},
		{{.type = STUN_BINDING_ERROR_RESPONSE, .error_code = true, .sha1 = true}, true},
		{{.type = STUN_BINDING_ERROR_RESPONSE, .sha1 = true}, false},
		{{.type = STUN_BINDING_ERROR_RESPONSE, .error_code = true, .unknown = true,
		  .sha1 = true}, false},
	};
	uint8_t buf[ICE_CHECK_REQUEST_SIZE];
	struct ice_check_msg msg;
	struct stun_msg m;
	size_t len;

	ARRAY_FOR_EACH(cases, i) {
		const struct ice_credentials *cred = &left_cred;
		int expected = 0;

		if (cases[i].raw.type == 0U) {
			cred = &right_cred;
		}
		if (!cases[i].taken) {
			expected = -EBADMSG;
		}

		len = raw_build(&cases[i].raw, buf, sizeof(buf));
		zassert_ok(stun_parse(buf, len, &m), "case %zu", i);
		zassert_equal(ice_check_parse(cred, buf, len, &msg), expected, "case %zu", i);
	}

	len = raw_build(&cases[0].raw, buf, sizeof(buf));
	buf[len - 1U] ^= 0x01U;
	zassert_ok(stun_parse(buf, len, &m));
	zassert_equal(ice_check_parse(&right_cred, buf, len, &msg), -EBADMSG);
}

/* The sample response of RFC 5769 section 2.2 is taken with the password of
 * that document as the password of the peer, and gives its XOR-MAPPED-ADDRESS,
 * 192.0.2.1 port 32853.
 */
ZTEST(ice, test_check_rfc5769_response)
{
	static const uint8_t response[] = {
		0x01, 0x01, 0x00, 0x3c, 0x21, 0x12, 0xa4, 0x42, 0xb7, 0xe7, 0xa7, 0x01,
		0xbc, 0x34, 0xd6, 0x86, 0xfa, 0x87, 0xdf, 0xae, 0x80, 0x22, 0x00, 0x0b,
		0x74, 0x65, 0x73, 0x74, 0x20, 0x76, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x20,
		0x00, 0x20, 0x00, 0x08, 0x00, 0x01, 0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43,
		0x00, 0x08, 0x00, 0x14, 0x2b, 0x91, 0xf5, 0x99, 0xfd, 0x9e, 0x90, 0xc3,
		0x8c, 0x74, 0x89, 0xf9, 0x2a, 0xf9, 0xba, 0x53, 0xf0, 0x6b, 0xe7, 0xd7,
		0x80, 0x28, 0x00, 0x04, 0xc0, 0x7d, 0x4c, 0x96,
	};
	static const struct ice_credentials cred = {
		.local_ufrag = "h6vY",
		.local_password = "a-password-of-22-chars",
		.remote_ufrag = "evtj",
		.remote_password = "VOkJxbRl1RmTxUk/WvJxBt",
	};
	const struct net_sockaddr_storage mapped = sa4("192.0.2.1", 32853U);
	struct ice_check_msg msg;

	zassert_ok(ice_check_parse(&cred, response, sizeof(response), &msg));
	zassert_equal(msg.kind, ICE_CHECK_SUCCESS);
	zassert_mem_equal(&msg.mapped, &mapped, sizeof(struct net_sockaddr_in));
}

/* An error response is signed when its request was authenticated, and the
 * sender of the request takes a signed one only: 487 and 420 reach it, the 401
 * to a request that could not be authenticated does not. The 420 response lists
 * the unknown attribute (RFC 8489 sections 6.3.1 and 9.1.4).
 */
ZTEST(ice, test_check_error_response)
{
	static const struct raw_msg unknown = {
		.username = "Rfrag:Lfrg", .priority = true, .role = true, .unknown = true,
		.sha1 = true,
	};
	static const struct raw_msg stranger = {
		.username = "other:Lfrg", .priority = true, .role = true, .sha1 = true,
	};
	uint8_t buf[ICE_CHECK_REQUEST_SIZE];
	uint8_t reply[ICE_CHECK_RESPONSE_SIZE];
	const uint8_t *value;
	uint16_t value_len;
	struct ice_check_msg request;
	struct ice_check_msg response;
	struct stun_msg m;
	int len;

	len = ice_check_request_build(&left_cred, &left_request, buf, sizeof(buf));
	zassert_ok(ice_check_parse(&right_cred, buf, len, &request));
	len = ice_check_error_build(&right_cred, &request, STUN_ERROR_ROLE_CONFLICT, reply,
				    sizeof(reply));
	zassert_true(len > 0);
	zassert_ok(ice_check_parse(&left_cred, reply, len, &response));
	zassert_equal(response.kind, ICE_CHECK_ERROR);
	zassert_equal(response.error_code, STUN_ERROR_ROLE_CONFLICT);
	zassert_mem_equal(response.txid, left_request.txid, sizeof(response.txid));

	len = (int)raw_build(&unknown, buf, sizeof(buf));
	zassert_ok(ice_check_parse(&right_cred, buf, len, &request));
	len = ice_check_error_build(&right_cred, &request, request.error_code, reply,
				    sizeof(reply));
	zassert_true(len > 0);
	zassert_ok(ice_check_parse(&left_cred, reply, len, &response));
	zassert_equal(response.error_code, STUN_ERROR_UNKNOWN_ATTRIBUTE);
	zassert_ok(stun_parse(reply, len, &m));
	zassert_ok(stun_find_attr(&m, STUN_ATTR_UNKNOWN_ATTRIBUTES, &value, &value_len));
	zassert_equal(value_len, sizeof(uint16_t));
	zassert_equal(sys_get_be16(value), UNKNOWN_ATTR);

	len = (int)raw_build(&stranger, buf, sizeof(buf));
	zassert_ok(ice_check_parse(&right_cred, buf, len, &request));
	len = ice_check_error_build(&right_cred, &request, request.error_code, reply,
				    sizeof(reply));
	zassert_true(len > 0);
	zassert_ok(stun_parse(reply, len, &m));
	zassert_false(m.has_integrity);
	zassert_equal(m.error_code, STUN_ERROR_UNAUTHENTICATED);
	zassert_equal(ice_check_parse(&left_cred, reply, len, &response), -EBADMSG);
}

/* The largest response fits ICE_CHECK_RESPONSE_SIZE: the 420 error to a request
 * signed with MESSAGE-INTEGRITY-SHA256 that lists as many unknown attributes as
 * a response names.
 */
ZTEST(ice, test_check_largest_response)
{
	const uint8_t *key = (const uint8_t *)right_cred.local_password;
	static const uint8_t value[4];
	uint8_t buf[ICE_CHECK_REQUEST_SIZE + ICE_CHECK_UNKNOWN_MAX * STUN_ATTR_SIZE(sizeof(value))];
	uint8_t reply[ICE_CHECK_RESPONSE_SIZE];
	struct ice_check_msg request;
	struct stun_builder b;
	int len;

	zassert_ok(stun_builder_init(&b, buf, sizeof(buf), STUN_BINDING_REQUEST, check_txid));
	zassert_ok(stun_add_username(&b, "Rfrag:Lfrg"));
	for (uint16_t i = 0U; i <= ICE_CHECK_UNKNOWN_MAX; i++) {
		zassert_ok(stun_add_attr(&b, UNKNOWN_ATTR + i, value, sizeof(value)));
	}
	zassert_ok(stun_add_integrity_sha256(&b, key, strlen(right_cred.local_password)));
	len = stun_finish_plain(&b);
	zassert_true(len > 0);

	zassert_ok(ice_check_parse(&right_cred, buf, len, &request));
	zassert_equal(request.error_code, STUN_ERROR_UNKNOWN_ATTRIBUTE);
	zassert_equal(request.unknown_count, ICE_CHECK_UNKNOWN_MAX);
	zassert_equal(ice_check_error_build(&right_cred, &request, request.error_code, reply,
					    sizeof(reply)),
		      sizeof(reply));
}

/* A request signed with MESSAGE-INTEGRITY-SHA256 is verified with it and
 * answered with it alone (RFC 8489 section 9.1.3).
 */
ZTEST(ice, test_check_sha256_request)
{
	static const struct raw_msg raw = {
		.username = "Rfrag:Lfrg", .priority = true, .role = true, .sha256 = true,
	};
	const struct net_sockaddr_storage from = sa4("198.51.100.1", REFLEXIVE_PORT);
	uint8_t buf[ICE_CHECK_REQUEST_SIZE];
	uint8_t reply[ICE_CHECK_RESPONSE_SIZE];
	struct ice_check_msg request;
	struct stun_msg m;
	int len;

	len = (int)raw_build(&raw, buf, sizeof(buf));
	zassert_ok(ice_check_parse(&right_cred, buf, len, &request));
	zassert_equal(request.kind, ICE_CHECK_REQUEST);
	zassert_true(request.sha256);

	len = ice_check_success_build(&right_cred, &request, net_sad(&from), reply,
				      sizeof(reply));
	zassert_true(len > 0);
	zassert_ok(stun_parse(reply, len, &m));
	zassert_false(m.has_integrity);
	zassert_ok(stun_verify_integrity_sha256(&m, (const uint8_t *)right_cred.local_password,
						strlen(right_cred.local_password),
						STUN_INTEGRITY_SHA256_MAX_LEN));
	zassert_ok(stun_verify_fingerprint(&m));
}

/* The keepalive is a Binding indication with FINGERPRINT and no credentials,
 * and it is taken as one; a message of another method is refused (RFC 8445
 * section 11).
 */
ZTEST(ice, test_check_indication)
{
	static const uint16_t other_method = 0x003U;
	uint8_t buf[ICE_CHECK_REQUEST_SIZE];
	struct ice_check_msg msg;
	struct stun_builder b;
	struct stun_msg m;
	int len;

	len = ice_check_indication_build(check_txid, buf, sizeof(buf));
	zassert_true(len > 0);
	zassert_ok(stun_parse(buf, len, &m));
	zassert_true(m.has_fingerprint);
	zassert_false(m.has_integrity);
	zassert_is_null(m.username);

	zassert_ok(ice_check_parse(&left_cred, buf, len, &msg));
	zassert_equal(msg.kind, ICE_CHECK_INDICATION);
	zassert_mem_equal(msg.txid, check_txid, sizeof(msg.txid));

	zassert_ok(stun_builder_init(&b, buf, sizeof(buf),
				     stun_msg_type_compose(other_method, STUN_CLASS_INDICATION),
				     check_txid));
	len = stun_finish_plain(&b);
	zassert_equal(ice_check_parse(&left_cred, buf, len, &msg), -EBADMSG);
}

ZTEST_SUITE(ice, NULL, NULL, NULL, NULL, NULL);
