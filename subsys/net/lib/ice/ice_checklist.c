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
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

#include "ice_candidate.h"
#include "ice_checklist.h"

/* The number of no pair. */
#define PAIR_NONE UINT8_MAX

BUILD_ASSERT(CONFIG_ICE_MAX_PAIRS < PAIR_NONE);
BUILD_ASSERT(CONFIG_ICE_MAX_LOCAL_CANDIDATES <= UINT8_MAX);
BUILD_ASSERT(CONFIG_ICE_MAX_REMOTE_CANDIDATES <= UINT8_MAX);

/* RFC 8445 section 5.1.2: a priority is between 1 and 2^31 - 1. */
static bool priority_in_range(uint32_t priority)
{
	return priority >= 1U && priority <= INT32_MAX;
}

/* Priority of a pair (RFC 8445 section 6.1.2.3) in the role of the agent now. */
static uint64_t pair_priority(const struct ice_checklist *cl, const struct ice_pair *p)
{
	const uint32_t local = cl->locals[p->local].priority;
	const uint32_t remote = cl->remotes[p->remote].priority;

	return cl->controlling ? ice_pair_priority(local, remote)
			       : ice_pair_priority(remote, local);
}

/* Do two pairs have the same foundation (RFC 8445 sections 5.1.1.3 and 6.1.2.6)?
 * A remote candidate learned from a request has no foundation string: its
 * foundation equals no other (section 7.3.1.3).
 */
static bool same_foundation(const struct ice_checklist *cl, const struct ice_pair *a,
			    const struct ice_pair *b)
{
	const struct ice_local_candidate *la = &cl->locals[a->local];
	const struct ice_local_candidate *lb = &cl->locals[b->local];
	const struct ice_candidate *ra = &cl->remotes[a->remote];
	const struct ice_candidate *rb = &cl->remotes[b->remote];

	if (la->type != lb->type || la->base != lb->base) {
		return false;
	}
	if (a->remote == b->remote) {
		return true;
	}
	if (ra->foundation[0] == '\0' || rb->foundation[0] == '\0') {
		return false;
	}
	return strcmp(ra->foundation, rb->foundation) == 0;
}

static int find_pair(const struct ice_checklist *cl, uint8_t local, uint8_t remote)
{
	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		if (cl->pairs[i].local == local && cl->pairs[i].remote == remote) {
			return i;
		}
	}
	return -ENOENT;
}

/* The pair of the lowest priority that a new pair may take the place of: no
 * check was started for it, and it is neither queued nor valid.
 */
static int lowest_replaceable(const struct ice_checklist *cl)
{
	int lowest = -ENOENT;

	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		const struct ice_pair *p = &cl->pairs[i];

		if (p->checked || p->queued || p->valid) {
			continue;
		}
		if (lowest < 0 || pair_priority(cl, p) < pair_priority(cl, &cl->pairs[lowest])) {
			lowest = i;
		}
	}
	return lowest;
}

/* Put a pair into the table in the given state. In a full table it takes the
 * place of the replaceable pair of the lowest priority: always if it must be
 * added, and only if its own priority is higher otherwise (RFC 8445 section
 * 6.1.2.5). Returns the pair, or -ENOMEM.
 */
static int pair_insert(struct ice_checklist *cl, uint8_t local, uint8_t remote,
		       enum ice_pair_state state, bool must)
{
	const struct ice_pair pair = {
		.local = local,
		.remote = remote,
		.state = (uint8_t)state,
		.valid_pair = PAIR_NONE,
	};
	int at;

	if (cl->pair_count < ARRAY_SIZE(cl->pairs)) {
		at = cl->pair_count++;
	} else {
		at = lowest_replaceable(cl);
		if (at < 0) {
			return -ENOMEM;
		}
		if (!must && pair_priority(cl, &pair) <= pair_priority(cl, &cl->pairs[at])) {
			return -ENOMEM;
		}
	}
	cl->pairs[at] = pair;
	return at;
}

/* Form the pair of two candidates if they may form one (RFC 8445 section
 * 6.1.2.2) and the checklist does not have it.
 */
static void pair_form(struct ice_checklist *cl, uint8_t local, uint8_t remote)
{
	const struct ice_local_candidate *l = &cl->locals[local];

	if (l->type != ICE_CANDIDATE_HOST && l->type != ICE_CANDIDATE_RELAYED) {
		return;
	}
	if (!ice_addrs_pairable(net_sad(&l->addr), net_sad(&cl->remotes[remote].addr))) {
		return;
	}
	if (find_pair(cl, local, remote) >= 0) {
		return;
	}
	(void)pair_insert(cl, local, remote, ICE_PAIR_FROZEN, false);
}

static void queue_push(struct ice_checklist *cl, uint8_t pair)
{
	struct ice_pair *p = &cl->pairs[pair];

	if (p->queued) {
		return;
	}
	/* The queue has room for every pair once. */
	cl->queue[cl->queue_count++] = pair;
	p->queued = true;
}

static int queue_pop(struct ice_checklist *cl)
{
	uint8_t pair;

	if (cl->queue_count == 0U) {
		return -ENOENT;
	}
	pair = cl->queue[0];
	cl->queue_count--;
	memmove(&cl->queue[0], &cl->queue[1], cl->queue_count * sizeof(cl->queue[0]));
	cl->pairs[pair].queued = false;
	return pair;
}

static void queue_remove(struct ice_checklist *cl, uint8_t pair)
{
	for (uint8_t i = 0U; i < cl->queue_count; i++) {
		if (cl->queue[i] == pair) {
			cl->queue_count--;
			memmove(&cl->queue[i], &cl->queue[i + 1U],
				(cl->queue_count - i) * sizeof(cl->queue[0]));
			cl->pairs[pair].queued = false;
			return;
		}
	}
}

/* Does a pair in one of the two states have the foundation of this pair? */
static bool foundation_has(const struct ice_checklist *cl, const struct ice_pair *pair,
			   enum ice_pair_state one, enum ice_pair_state other)
{
	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		const struct ice_pair *p = &cl->pairs[i];

		if ((p->state == one || p->state == other) && same_foundation(cl, p, pair)) {
			return true;
		}
	}
	return false;
}

/* The pair of the highest priority that is in the state, the lowest number
 * among equals, or -ENOENT.
 */
static int highest_in_state(const struct ice_checklist *cl, enum ice_pair_state state)
{
	int highest = -ENOENT;

	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		const struct ice_pair *p = &cl->pairs[i];

		if (p->state != state) {
			continue;
		}
		if (highest < 0 || pair_priority(cl, p) > pair_priority(cl, &cl->pairs[highest])) {
			highest = i;
		}
	}
	return highest;
}

/* RFC 8445 section 6.1.4.2 step 2: from the highest priority down, a Frozen
 * pair becomes Waiting if no pair of its foundation is Waiting or In-Progress.
 * On a checklist that has only Frozen pairs this gives the initial states of
 * section 6.1.2.6: one Waiting pair for each foundation.
 */
static void unfreeze(struct ice_checklist *cl)
{
	for (;;) {
		int best = -ENOENT;

		for (uint8_t i = 0U; i < cl->pair_count; i++) {
			const struct ice_pair *p = &cl->pairs[i];

			if (p->state != ICE_PAIR_FROZEN ||
			    foundation_has(cl, p, ICE_PAIR_WAITING, ICE_PAIR_IN_PROGRESS)) {
				continue;
			}
			if (best < 0 ||
			    pair_priority(cl, p) > pair_priority(cl, &cl->pairs[best])) {
				best = i;
			}
		}
		if (best < 0) {
			return;
		}
		cl->pairs[best].state = ICE_PAIR_WAITING;
	}
}

static int find_addr_local(const struct ice_checklist *cl, const struct net_sockaddr *addr)
{
	for (uint8_t i = 0U; i < cl->local_count; i++) {
		if (net_sockaddr_cmp(net_sad(&cl->locals[i].addr), addr)) {
			return i;
		}
	}
	return -ENOENT;
}

static int find_addr_remote(const struct ice_checklist *cl, const struct net_sockaddr *addr)
{
	for (uint8_t i = 0U; i < cl->remote_count; i++) {
		if (net_sockaddr_cmp(net_sad(&cl->remotes[i].addr), addr)) {
			return i;
		}
	}
	return -ENOENT;
}

void ice_checklist_init(struct ice_checklist *cl, bool controlling)
{
	__ASSERT_NO_MSG(cl != NULL);

	memset(cl, 0, sizeof(*cl));
	cl->controlling = controlling;
}

int ice_checklist_add_local(struct ice_checklist *cl, enum ice_candidate_type type,
			    const struct net_sockaddr *addr, uint8_t base, uint32_t priority)
{
	struct ice_local_candidate *l;
	int at;
	int rc;

	__ASSERT_NO_MSG(cl != NULL && addr != NULL);

	at = find_addr_local(cl, addr);
	if (at >= 0) {
		return at;
	}
	if (cl->local_count >= ARRAY_SIZE(cl->locals)) {
		return -ENOMEM;
	}
	l = &cl->locals[cl->local_count];
	memset(l, 0, sizeof(*l));
	rc = net_sockaddr_copy(&l->addr, addr);
	if (rc != 0) {
		return rc;
	}
	l->type = type;
	l->base = base;
	l->priority = priority;
	at = cl->local_count++;

	for (uint8_t r = 0U; r < cl->remote_count; r++) {
		pair_form(cl, (uint8_t)at, r);
	}
	return at;
}

int ice_checklist_add_remote(struct ice_checklist *cl, const struct ice_candidate *candidate)
{
	struct net_sockaddr_storage addr;
	int at;
	int rc;

	__ASSERT_NO_MSG(cl != NULL && candidate != NULL);

	if (!priority_in_range(candidate->priority) || candidate->foundation[0] == '\0' ||
	    memchr(candidate->foundation, '\0', sizeof(candidate->foundation)) == NULL) {
		return -EINVAL;
	}
	rc = net_sockaddr_copy(&addr, net_sad(&candidate->addr));
	if (rc != 0) {
		return rc;
	}

	at = find_addr_remote(cl, net_sad(&addr));
	if (at >= 0) {
		if (cl->remotes[at].foundation[0] != '\0') {
			return at;
		}
	} else {
		if (cl->remote_count >= ARRAY_SIZE(cl->remotes)) {
			return -ENOMEM;
		}
		at = cl->remote_count++;
	}
	cl->remotes[at] = *candidate;
	cl->remotes[at].addr = addr;

	for (uint8_t l = 0U; l < cl->local_count; l++) {
		pair_form(cl, l, (uint8_t)at);
	}
	return at;
}

int ice_checklist_add_remote_peer_reflexive(struct ice_checklist *cl,
					    const struct net_sockaddr *addr, uint32_t priority)
{
	struct ice_candidate *r;
	int rc;

	__ASSERT_NO_MSG(cl != NULL && addr != NULL);

	if (!priority_in_range(priority)) {
		return -EINVAL;
	}
	if (cl->remote_count >= ARRAY_SIZE(cl->remotes)) {
		return -ENOMEM;
	}
	r = &cl->remotes[cl->remote_count];
	memset(r, 0, sizeof(*r));
	rc = net_sockaddr_copy(&r->addr, addr);
	if (rc != 0) {
		return rc;
	}
	r->type = ICE_CANDIDATE_PEER_REFLEXIVE;
	r->priority = priority;
	return cl->remote_count++;
}

int ice_checklist_find_local(const struct ice_checklist *cl, const struct net_sockaddr *addr)
{
	__ASSERT_NO_MSG(cl != NULL && addr != NULL);

	return find_addr_local(cl, addr);
}

int ice_checklist_find_remote(const struct ice_checklist *cl, const struct net_sockaddr *addr)
{
	__ASSERT_NO_MSG(cl != NULL && addr != NULL);

	return find_addr_remote(cl, addr);
}

int ice_checklist_next(struct ice_checklist *cl, bool *nominate)
{
	int pair;

	__ASSERT_NO_MSG(cl != NULL && nominate != NULL);

	*nominate = false;
	if (cl->concluded) {
		return -ENOENT;
	}
	pair = queue_pop(cl);
	if (pair < 0) {
		if (highest_in_state(cl, ICE_PAIR_WAITING) < 0) {
			unfreeze(cl);
		}
		pair = highest_in_state(cl, ICE_PAIR_WAITING);
		if (pair < 0) {
			return -ENOENT;
		}
	}
	cl->pairs[pair].state = ICE_PAIR_IN_PROGRESS;
	cl->pairs[pair].checked = true;
	*nominate = cl->pairs[pair].nominate;
	cl->pairs[pair].nominate = false;
	return pair;
}

int ice_checklist_trigger(struct ice_checklist *cl, uint8_t local, uint8_t remote, bool nominate,
			  bool *cancel)
{
	struct ice_pair *p;
	int pair;

	__ASSERT_NO_MSG(cl != NULL && cancel != NULL);
	__ASSERT_NO_MSG(local < cl->local_count && remote < cl->remote_count);

	*cancel = false;
	pair = find_pair(cl, local, remote);

	if (pair >= 0 && cl->pairs[pair].state == ICE_PAIR_SUCCEEDED) {
		p = &cl->pairs[pair];
		if (nominate && p->valid_pair != PAIR_NONE && cl->pairs[p->valid_pair].valid) {
			cl->pairs[p->valid_pair].nominated = true;
		}
		return pair;
	}
	if (cl->concluded) {
		return -ENOENT;
	}
	if (pair < 0) {
		pair = pair_insert(cl, local, remote, ICE_PAIR_WAITING, true);
		if (pair < 0) {
			return pair;
		}
	}
	p = &cl->pairs[pair];
	*cancel = p->state == ICE_PAIR_IN_PROGRESS;
	p->state = ICE_PAIR_WAITING;
	p->nominate = p->nominate || nominate;
	queue_push(cl, (uint8_t)pair);
	return pair;
}

int ice_checklist_check_succeeded(struct ice_checklist *cl, uint8_t pair,
				  const struct net_sockaddr *mapped, uint32_t priority,
				  bool nominate)
{
	struct ice_pair *p;
	int local;
	int valid;

	__ASSERT_NO_MSG(cl != NULL && mapped != NULL && pair < cl->pair_count);

	p = &cl->pairs[pair];

	/* RFC 8445 sections 7.2.5.3.1 and 7.2.5.3.2. */
	valid = pair;
	local = find_addr_local(cl, mapped);
	if (local < 0) {
		local = ice_checklist_add_local(cl, ICE_CANDIDATE_PEER_REFLEXIVE, mapped,
						cl->locals[p->local].base, priority);
	}
	if (local >= 0 && local != p->local) {
		valid = find_pair(cl, (uint8_t)local, p->remote);
		if (valid < 0) {
			valid = pair_insert(cl, (uint8_t)local, p->remote, ICE_PAIR_SUCCEEDED,
					    true);
		}
		if (valid < 0) {
			valid = pair;
		}
	}

	/* Section 7.2.5.3.3. A pair that was queued needs its triggered check no more. */
	queue_remove(cl, pair);
	p->state = ICE_PAIR_SUCCEEDED;
	p->valid_pair = (uint8_t)valid;
	cl->pairs[valid].state = ICE_PAIR_SUCCEEDED;
	cl->pairs[valid].valid = true;
	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		struct ice_pair *other = &cl->pairs[i];

		if (other->state == ICE_PAIR_FROZEN && same_foundation(cl, other, p)) {
			other->state = ICE_PAIR_WAITING;
		}
	}

	/* Sections 7.2.5.3.4 and 7.3.1.5. */
	if (nominate || p->nominate) {
		p->nominate = false;
		cl->pairs[valid].nominated = true;
	}
	return valid;
}

void ice_checklist_check_failed(struct ice_checklist *cl, uint8_t pair, bool nominate)
{
	struct ice_pair *p;

	__ASSERT_NO_MSG(cl != NULL && pair < cl->pair_count);

	p = &cl->pairs[pair];
	if (p->state != ICE_PAIR_IN_PROGRESS) {
		return;
	}
	p->state = ICE_PAIR_FAILED;
	if (nominate) {
		if (p->valid_pair != PAIR_NONE) {
			cl->pairs[p->valid_pair].valid = false;
		}
		cl->nomination_failed = true;
	}
}

int ice_checklist_best_valid(const struct ice_checklist *cl)
{
	int best = -ENOENT;

	__ASSERT_NO_MSG(cl != NULL);

	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		const struct ice_pair *p = &cl->pairs[i];

		if (!p->valid) {
			continue;
		}
		if (best < 0 || pair_priority(cl, p) > pair_priority(cl, &cl->pairs[best])) {
			best = i;
		}
	}
	return best;
}

int ice_checklist_nominate(struct ice_checklist *cl, uint8_t valid)
{
	__ASSERT_NO_MSG(cl != NULL && valid < cl->pair_count);

	if (cl->concluded || !cl->pairs[valid].valid) {
		return -ENOENT;
	}
	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		struct ice_pair *p = &cl->pairs[i];

		if (p->state == ICE_PAIR_SUCCEEDED && p->checked && p->valid_pair == valid) {
			p->state = ICE_PAIR_WAITING;
			p->nominate = true;
			queue_push(cl, i);
			return i;
		}
	}
	return -ENOENT;
}

int ice_checklist_selected(const struct ice_checklist *cl)
{
	int best = -ENOENT;

	__ASSERT_NO_MSG(cl != NULL);

	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		const struct ice_pair *p = &cl->pairs[i];

		if (!p->valid || !p->nominated) {
			continue;
		}
		if (best < 0 || pair_priority(cl, p) > pair_priority(cl, &cl->pairs[best])) {
			best = i;
		}
	}
	return best;
}

void ice_checklist_conclude(struct ice_checklist *cl)
{
	__ASSERT_NO_MSG(cl != NULL);

	while (queue_pop(cl) >= 0) {
	}
	cl->concluded = true;
}

enum ice_checklist_state ice_checklist_state(const struct ice_checklist *cl)
{
	__ASSERT_NO_MSG(cl != NULL);

	if (cl->nomination_failed) {
		return ICE_CHECKLIST_FAILED;
	}
	if (cl->concluded) {
		return ICE_CHECKLIST_COMPLETED;
	}
	if (cl->pair_count == 0U || ice_checklist_best_valid(cl) >= 0) {
		return ICE_CHECKLIST_RUNNING;
	}
	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		if (cl->pairs[i].state != ICE_PAIR_FAILED &&
		    cl->pairs[i].state != ICE_PAIR_SUCCEEDED) {
			return ICE_CHECKLIST_RUNNING;
		}
	}
	return ICE_CHECKLIST_FAILED;
}

void ice_checklist_set_role(struct ice_checklist *cl, bool controlling)
{
	__ASSERT_NO_MSG(cl != NULL);

	cl->controlling = controlling;
	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		cl->pairs[i].nominate = false;
	}
}

void ice_checklist_requeue(struct ice_checklist *cl, uint8_t pair)
{
	__ASSERT_NO_MSG(cl != NULL && pair < cl->pair_count);

	if (cl->concluded || cl->pairs[pair].state != ICE_PAIR_IN_PROGRESS) {
		return;
	}
	cl->pairs[pair].state = ICE_PAIR_WAITING;
	queue_push(cl, pair);
}

uint8_t ice_checklist_count(const struct ice_checklist *cl, enum ice_pair_state state)
{
	uint8_t count = 0U;

	__ASSERT_NO_MSG(cl != NULL);

	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		if (cl->pairs[i].state == state) {
			count++;
		}
	}
	return count;
}

bool ice_checklist_higher_pending(const struct ice_checklist *cl, uint8_t pair)
{
	uint64_t priority;

	__ASSERT_NO_MSG(cl != NULL);
	__ASSERT_NO_MSG(pair < cl->pair_count);

	priority = pair_priority(cl, &cl->pairs[pair]);
	for (uint8_t i = 0U; i < cl->pair_count; i++) {
		const struct ice_pair *p = &cl->pairs[i];

		if (p->state != ICE_PAIR_FAILED && p->state != ICE_PAIR_SUCCEEDED &&
		    pair_priority(cl, p) > priority) {
			return true;
		}
	}
	return false;
}
