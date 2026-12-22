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
#include <zephyr/ztest.h>

#include "ice_candidate.h"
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

ZTEST_SUITE(ice, NULL, NULL, NULL, NULL, NULL);
