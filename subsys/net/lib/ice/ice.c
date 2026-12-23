/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The session of an ICE agent, RFC 8445: the schedule of the checks (sections
 * 6.1.4 and 14), their transactions, the role and its conflicts (sections
 * 7.2.5.1 and 7.3.1.1), the nomination and the conclusion (section 8), the
 * keepalive (section 11) and the route of the data (section 12). It does no
 * I/O and takes the time from its caller.
 * A check is not kept as bytes: a retransmission is built again from the
 * transaction, the pair and the role. A change of role therefore cancels the
 * checks in flight and queues their pairs again.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/net/ice.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

#include "ice_candidate.h"
#include "ice_check.h"
#include "ice_checklist.h"

/* Ta of RFC 8445 section 14.2: the time between the starts of two checks. */
#define TA_MS 50U
/* Tr of RFC 8445 section 11. */
#define KEEPALIVE_MS 15000U
/* The initial retransmission timeout of a check: not below 500 ms (RFC 8445
 * section 14.3), and not above what stun_txn_timer_start() takes.
 */
#define RTO_MIN_MS 500U
#define RTO_MAX_MS 60000U
/* The shortest strings of RFC 8445 section 5.3. */
#define UFRAG_MIN_LEN    4U
#define PASSWORD_MIN_LEN 22U
/* The local preference of the host candidate of the socket number 0. */
#define LOCAL_PREF_MAX UINT16_MAX

/* Has the time come? The clock may wrap around. */
static bool time_reached(uint32_t now_ms, uint32_t at_ms)
{
	return (int32_t)(now_ms - at_ms) >= 0;
}

/* Keep in the step the earliest time to call again. */
static void step_wait_until(struct ice_step *step, uint32_t now_ms, uint32_t at_ms)
{
	if (step->action != ICE_STEP_WAIT ||
	    (int32_t)(at_ms - now_ms) < (int32_t)(step->wait_until_ms - now_ms)) {
		step->action = ICE_STEP_WAIT;
		step->wait_until_ms = at_ms;
	}
}

/* Copy a string of min to max characters. */
static int string_set(char *to, size_t max, size_t min, const char *from)
{
	const size_t len = strlen(from);

	if (len < min || len > max) {
		return -EINVAL;
	}
	memcpy(to, from, len + 1U);
	return 0;
}

/* PRIORITY of a check from the local candidate: the priority of the
 * peer-reflexive candidate the check may give (RFC 8445 section 7.1.1), which
 * has the local preference of the candidate.
 */
static uint32_t check_priority(const struct ice_local_candidate *local)
{
	return ice_candidate_priority(ICE_CANDIDATE_PEER_REFLEXIVE,
				      (uint16_t)((local->priority >> 8) & UINT16_MAX));
}

/* The host candidate of the socket, or -ENOENT. */
static int host_of_base(const struct ice_checklist *cl, uint8_t base)
{
	for (uint8_t i = 0U; i < cl->local_count; i++) {
		if (cl->locals[i].type == ICE_CANDIDATE_HOST && cl->locals[i].base == base) {
			return i;
		}
	}
	return -ENOENT;
}

/* A transaction for a new check: a free one, or when all are in use one that is
 * cancelled, whose response is then not waited for any longer.
 */
static struct ice_transaction *transaction_free_slot(struct ice_agent *a)
{
	ARRAY_FOR_EACH_PTR(a->transactions, t) {
		if (!t->in_use) {
			return t;
		}
	}
	ARRAY_FOR_EACH_PTR(a->transactions, t) {
		if (t->cancelled) {
			return t;
		}
	}
	return NULL;
}

static struct ice_transaction *transaction_of_txid(struct ice_agent *a,
						   const uint8_t txid[STUN_TXID_SIZE])
{
	ARRAY_FOR_EACH_PTR(a->transactions, t) {
		if (t->in_use && memcmp(t->txid, txid, sizeof(t->txid)) == 0) {
			return t;
		}
	}
	return NULL;
}

static void transaction_end(struct ice_transaction *t)
{
	memset(t, 0, sizeof(*t));
}

/* The check in flight for the pair of the two candidates, or NULL. */
static struct ice_transaction *transaction_of_candidates(struct ice_agent *a, uint8_t local,
							 uint8_t remote)
{
	ARRAY_FOR_EACH_PTR(a->transactions, t) {
		const struct ice_pair *p = &a->checklist.pairs[t->pair];

		if (t->in_use && !t->cancelled && p->local == local && p->remote == remote) {
			return t;
		}
	}
	return NULL;
}

/* Take the other role: the checks in flight carry the old one, so they are
 * cancelled and their pairs queued again, and none is to nominate any more.
 */
static void role_switch(struct ice_agent *a)
{
	struct ice_checklist *cl = &a->checklist;

	ice_checklist_set_role(cl, !cl->controlling);
	a->nominating = false;

	ARRAY_FOR_EACH_PTR(a->transactions, t) {
		if (!t->in_use) {
			continue;
		}
		t->nominate = false;
		if (!t->cancelled) {
			t->cancelled = true;
			ice_checklist_requeue(cl, t->pair);
		}
	}
}

/* Nominate and conclude (RFC 8445 section 8.1). The controlling agent nominates
 * the valid pair of the highest priority when no pair of a higher priority is
 * still to be checked or in check, or CONFIG_ICE_NOMINATION_WAIT_MS after it
 * got its first valid pair, and nominates once. While it waits, the step gets
 * the time the wait ends, if there is a step. An agent of either role concludes
 * when a pair is nominated: the checks stop and the ones in flight are
 * cancelled.
 */
static void conclusion_update(struct ice_agent *a, uint32_t now_ms, struct ice_step *step)
{
	struct ice_checklist *cl = &a->checklist;
	int best;

	if (ice_checklist_state(cl) != ICE_CHECKLIST_RUNNING) {
		return;
	}

	if (ice_checklist_selected(cl) >= 0) {
		ice_checklist_conclude(cl);
		ARRAY_FOR_EACH_PTR(a->transactions, t) {
			t->cancelled = t->in_use;
		}
		a->last_sent_ms = now_ms;
		return;
	}

	if (!cl->controlling || a->nominating) {
		return;
	}
	best = ice_checklist_best_valid(cl);
	if (best < 0) {
		return;
	}
	if (!a->nomination_armed) {
		a->nomination_armed = true;
		a->nominate_at_ms = now_ms + CONFIG_ICE_NOMINATION_WAIT_MS;
	}
	if (ice_checklist_higher_pending(cl, (uint8_t)best) &&
	    !time_reached(now_ms, a->nominate_at_ms)) {
		if (step != NULL) {
			step_wait_until(step, now_ms, a->nominate_at_ms);
		}
		return;
	}
	if (ice_checklist_nominate(cl, (uint8_t)best) >= 0) {
		a->nominating = true;
	}
}

/* Write the request of a transaction and the step that sends it. */
static int check_send(const struct ice_agent *a, const struct ice_transaction *t, uint8_t *buf,
		      size_t size, struct ice_step *step)
{
	const struct ice_checklist *cl = &a->checklist;
	const struct ice_pair *p = &cl->pairs[t->pair];
	const struct ice_local_candidate *local = &cl->locals[p->local];
	struct ice_check_request request = {
		.priority = check_priority(local),
		.controlling = cl->controlling,
		.tiebreaker = a->tiebreaker,
		/* Only the controlling agent sends USE-CANDIDATE (RFC 8445 section 7.2.2). */
		.use_candidate = t->nominate && cl->controlling,
	};
	int len;

	memcpy(request.txid, t->txid, sizeof(request.txid));
	len = ice_check_request_build(&a->cred, &request, buf, size);
	if (len < 0) {
		return len;
	}

	step->action = ICE_STEP_SEND;
	step->base = local->base;
	step->to = cl->remotes[p->remote].addr;
	step->len = (size_t)len;
	return 0;
}

/* Start the next check of the checklist. Returns -ENOENT when there is none to
 * start or no transaction is free.
 */
static int check_start(struct ice_agent *a, uint32_t now_ms, uint8_t *buf, size_t size,
		       struct ice_step *step)
{
	struct ice_checklist *cl = &a->checklist;
	struct ice_transaction *t = transaction_free_slot(a);
	struct stun_txn_timer_params params = {
		.max_transmits = CONFIG_ICE_CHECK_MAX_TRANSMITS,
		.final_wait_rto = CONFIG_ICE_CHECK_FINAL_WAIT_RTO,
	};
	uint8_t txid[STUN_TXID_SIZE];
	bool nominate;
	int pair;
	int rc;

	if (t == NULL) {
		return -ENOENT;
	}
	if (cl->queue_count == 0U && ice_checklist_count(cl, ICE_PAIR_WAITING) == 0U &&
	    ice_checklist_count(cl, ICE_PAIR_FROZEN) == 0U) {
		return -ENOENT;
	}
	rc = sys_csrand_get(txid, sizeof(txid));
	if (rc != 0) {
		return rc;
	}
	pair = ice_checklist_next(cl, &nominate);
	if (pair < 0) {
		return pair;
	}

	/* RFC 8445 section 14.3. */
	params.rto_ms = TA_MS * cl->pair_count *
			((uint32_t)ice_checklist_count(cl, ICE_PAIR_WAITING) +
			 ice_checklist_count(cl, ICE_PAIR_IN_PROGRESS));
	params.rto_ms = CLAMP(params.rto_ms, RTO_MIN_MS, RTO_MAX_MS);

	memcpy(t->txid, txid, sizeof(t->txid));
	t->pair = (uint8_t)pair;
	t->nominate = nominate;
	t->cancelled = false;
	t->in_use = true;

	rc = stun_txn_timer_start(&t->timer, now_ms, &params);
	if (rc == 0) {
		rc = check_send(a, t, buf, size, step);
	}
	if (rc != 0) {
		ice_checklist_check_failed(cl, (uint8_t)pair, nominate);
		transaction_end(t);
	}
	return rc;
}

int ice_agent_init(struct ice_agent *a, bool controlling, uint64_t tiebreaker, const char *ufrag,
		   const char *password)
{
	int rc;

	if (a == NULL || ufrag == NULL || password == NULL) {
		return -EINVAL;
	}

	memset(a, 0, sizeof(*a));
	ice_checklist_init(&a->checklist, controlling);
	a->tiebreaker = tiebreaker;

	rc = string_set(a->cred.local_ufrag, CONFIG_ICE_UFRAG_MAX_LEN, UFRAG_MIN_LEN, ufrag);
	if (rc != 0) {
		return rc;
	}
	return string_set(a->cred.local_password, CONFIG_ICE_PASSWORD_MAX_LEN, PASSWORD_MIN_LEN,
			  password);
}

int ice_agent_add_local_candidate(struct ice_agent *a, uint8_t base,
				  const struct net_sockaddr *addr)
{
	if (a == NULL || addr == NULL) {
		return -EINVAL;
	}

	/* The local preferences of the candidates of one type differ (RFC 8445
	 * section 5.1.2.1).
	 */
	return ice_checklist_add_local(
		&a->checklist, ICE_CANDIDATE_HOST, addr, base,
		ice_candidate_priority(ICE_CANDIDATE_HOST, (uint16_t)(LOCAL_PREF_MAX - base)));
}

int ice_agent_local_candidate(const struct ice_agent *a, uint8_t number,
			      struct ice_candidate *candidate)
{
	const struct ice_local_candidate *local;

	if (a == NULL || candidate == NULL) {
		return -EINVAL;
	}
	if (number >= a->checklist.local_count) {
		return -ENOENT;
	}

	local = &a->checklist.locals[number];
	memset(candidate, 0, sizeof(*candidate));
	candidate->type = local->type;
	candidate->addr = local->addr;
	candidate->priority = local->priority;
	ice_candidate_foundation(local->type, local->base, candidate->foundation);
	return 0;
}

int ice_agent_set_remote_credentials(struct ice_agent *a, const char *ufrag, const char *password)
{
	struct ice_credentials cred;
	int rc;

	if (a == NULL || ufrag == NULL || password == NULL) {
		return -EINVAL;
	}
	if (a->cred.remote_ufrag[0] != '\0') {
		return -EALREADY;
	}

	cred = a->cred;
	rc = string_set(cred.remote_ufrag, CONFIG_ICE_UFRAG_MAX_LEN, 1U, ufrag);
	if (rc != 0) {
		return rc;
	}
	rc = string_set(cred.remote_password, CONFIG_ICE_PASSWORD_MAX_LEN, 1U, password);
	if (rc != 0) {
		return rc;
	}
	a->cred = cred;
	return 0;
}

int ice_agent_add_remote_candidate(struct ice_agent *a, const struct ice_candidate *candidate)
{
	if (a == NULL || candidate == NULL) {
		return -EINVAL;
	}
	return ice_checklist_add_remote(&a->checklist, candidate);
}

int ice_agent_next_step(struct ice_agent *a, uint32_t now_ms, uint8_t *buf, size_t size,
			struct ice_step *step)
{
	struct ice_checklist *cl;
	int selected;
	int rc;

	if (a == NULL || buf == NULL || step == NULL) {
		return -EINVAL;
	}
	memset(step, 0, sizeof(*step));
	if (size < ICE_AGENT_MSG_SIZE) {
		return -EMSGSIZE;
	}
	cl = &a->checklist;
	step->action = ICE_STEP_IDLE;

	ARRAY_FOR_EACH_PTR(a->transactions, t) {
		enum stun_txn_timer_event event;

		if (!t->in_use) {
			continue;
		}
		event = stun_txn_timer_refresh(&t->timer, now_ms);
		if (event == STUN_TXN_TIMER_TIMEOUT) {
			if (!t->cancelled) {
				ice_checklist_check_failed(cl, t->pair, t->nominate);
			}
			transaction_end(t);
			continue;
		}
		if (event == STUN_TXN_TIMER_RETRANSMIT && !t->cancelled) {
			rc = check_send(a, t, buf, size, step);
			if (rc != 0) {
				step->action = ICE_STEP_NONE;
			}
			return rc;
		}
		step_wait_until(step, now_ms, t->timer.deadline_ms);
	}

	conclusion_update(a, now_ms, step);

	if (ice_agent_state(a) == ICE_AGENT_RUNNING && a->cred.remote_ufrag[0] != '\0') {
		if (!a->paced || time_reached(now_ms, a->next_check_ms)) {
			rc = check_start(a, now_ms, buf, size, step);
			if (rc == 0) {
				a->paced = true;
				a->next_check_ms = now_ms + TA_MS;
				return 0;
			}
			if (rc != -ENOENT) {
				step->action = ICE_STEP_NONE;
				return rc;
			}
			a->paced = false;
		} else {
			step_wait_until(step, now_ms, a->next_check_ms);
		}
	}

	selected = ice_checklist_selected(cl);
	if (ice_agent_state(a) == ICE_AGENT_COMPLETED && selected >= 0) {
		const struct ice_pair *p = &cl->pairs[selected];
		uint8_t txid[STUN_TXID_SIZE];

		if (!time_reached(now_ms, a->last_sent_ms + KEEPALIVE_MS)) {
			step_wait_until(step, now_ms, a->last_sent_ms + KEEPALIVE_MS);
			return 0;
		}
		rc = sys_csrand_get(txid, sizeof(txid));
		if (rc == 0) {
			rc = ice_check_indication_build(txid, buf, size);
		}
		if (rc < 0) {
			step->action = ICE_STEP_NONE;
			return rc;
		}
		a->last_sent_ms = now_ms;
		step->action = ICE_STEP_SEND;
		step->base = cl->locals[p->local].base;
		step->to = cl->remotes[p->remote].addr;
		step->len = (size_t)rc;
	}

	return 0;
}

/* Answer a check of the peer (RFC 8445 section 7.3.1). */
static int request_handle(struct ice_agent *a, uint8_t base, const struct net_sockaddr *from,
			  const struct ice_check_msg *msg, uint32_t now_ms, uint8_t *reply,
			  size_t reply_size)
{
	struct ice_checklist *cl = &a->checklist;
	const int local = host_of_base(cl, base);
	struct ice_transaction *t;
	bool cancel = false;
	bool nominate;
	int remote;
	int pair;

	if (local < 0) {
		return -ENOENT;
	}

	/* Section 7.3.1.1: the agents have the same role. */
	if (msg->has_role && msg->controlling == cl->controlling) {
		const bool keep = cl->controlling ? a->tiebreaker >= msg->tiebreaker
						  : a->tiebreaker < msg->tiebreaker;

		if (keep) {
			return ice_check_error_build(&a->cred, msg, STUN_ERROR_ROLE_CONFLICT,
						     reply, reply_size);
		}
		role_switch(a);
	}

	/* Sections 7.3.1.3 to 7.3.1.5. The request is answered also when a table
	 * has no room for what it brings.
	 */
	remote = ice_checklist_find_remote(cl, from);
	if (remote < 0) {
		remote = ice_checklist_add_remote_peer_reflexive(cl, from, msg->priority);
	}
	if (remote >= 0) {
		/* The triggered check takes the place of the check in flight for the
		 * pair, and nominates if that one was to.
		 */
		t = transaction_of_candidates(a, (uint8_t)local, (uint8_t)remote);
		nominate = (msg->use_candidate && !cl->controlling) ||
			   (t != NULL && t->nominate);
		pair = ice_checklist_trigger(cl, (uint8_t)local, (uint8_t)remote, nominate,
					     &cancel);
		if (pair >= 0 && cancel && t != NULL) {
			t->cancelled = true;
		}
		conclusion_update(a, now_ms, NULL);
	}

	return ice_check_success_build(&a->cred, msg, from, reply, reply_size);
}

/* Take the response to a check of the agent (RFC 8445 section 7.2.5). */
static int response_handle(struct ice_agent *a, uint8_t base, const struct net_sockaddr *from,
			   const struct ice_check_msg *msg, uint32_t now_ms)
{
	struct ice_checklist *cl = &a->checklist;
	struct ice_transaction *t = transaction_of_txid(a, msg->txid);
	const struct ice_local_candidate *local;
	const struct ice_pair *p;
	uint64_t tiebreaker;
	int rc;

	if (t == NULL) {
		return -ENOENT;
	}
	p = &cl->pairs[t->pair];
	local = &cl->locals[p->local];

	if (msg->kind == ICE_CHECK_ERROR) {
		if (t->cancelled) {
			transaction_end(t);
			return 0;
		}
		if (msg->error_code == STUN_ERROR_ROLE_CONFLICT) {
			/* Section 7.2.5.1: the request carried the role of the agent. */
			rc = sys_csrand_get(&tiebreaker, sizeof(tiebreaker));
			if (rc != 0) {
				return rc;
			}
			a->tiebreaker = tiebreaker;
			role_switch(a);
		} else {
			ice_checklist_check_failed(cl, t->pair, t->nominate);
		}
		transaction_end(t);
		return 0;
	}

	/* Section 7.2.5.2.1: the response came from where the request went to. */
	if (base != local->base || !net_sockaddr_cmp(net_sad(&cl->remotes[p->remote].addr), from)) {
		if (!t->cancelled) {
			ice_checklist_check_failed(cl, t->pair, t->nominate);
		}
	} else {
		(void)ice_checklist_check_succeeded(cl, t->pair, net_sad(&msg->mapped),
						    check_priority(local), t->nominate);
	}
	transaction_end(t);
	conclusion_update(a, now_ms, NULL);
	return 0;
}

int ice_agent_on_datagram(struct ice_agent *a, uint8_t base, const struct net_sockaddr *from,
			  const uint8_t *buf, size_t len, uint32_t now_ms, uint8_t *reply,
			  size_t reply_size, struct ice_rx *rx)
{
	struct ice_check_msg msg;
	int rc;

	if (a == NULL || from == NULL || buf == NULL || reply == NULL || rx == NULL) {
		return -EINVAL;
	}
	memset(rx, 0, sizeof(*rx));
	if (reply_size < ICE_AGENT_MSG_SIZE) {
		return -EMSGSIZE;
	}

	if (!stun_has_valid_header(buf, len)) {
		/* RFC 8445 section 12.2: data arrives on any candidate. */
		if (ice_checklist_find_remote(&a->checklist, from) < 0) {
			return -ENOENT;
		}
		rx->action = ICE_RX_DATA;
		return 0;
	}

	rc = ice_check_parse(&a->cred, buf, len, &msg);
	if (rc != 0) {
		return rc;
	}

	switch (msg.kind) {
	case ICE_CHECK_REQUEST:
		rc = request_handle(a, base, from, &msg, now_ms, reply, reply_size);
		break;
	case ICE_CHECK_REQUEST_REJECTED:
		rc = ice_check_error_build(&a->cred, &msg, msg.error_code, reply, reply_size);
		break;
	case ICE_CHECK_SUCCESS:
	case ICE_CHECK_ERROR:
		return response_handle(a, base, from, &msg, now_ms);
	default:
		/* A keepalive of the peer. */
		return 0;
	}

	if (rc < 0) {
		return rc;
	}
	rx->action = ICE_RX_REPLY;
	rx->reply_len = (size_t)rc;
	return 0;
}

int ice_agent_data_route(struct ice_agent *a, uint32_t now_ms, uint8_t *base,
			 struct net_sockaddr_storage *to)
{
	const struct ice_checklist *cl;
	const struct ice_pair *p;
	int pair;

	if (a == NULL || base == NULL || to == NULL) {
		return -EINVAL;
	}

	cl = &a->checklist;
	pair = ice_checklist_selected(cl);
	if (pair < 0) {
		pair = ice_checklist_best_valid(cl);
	}
	if (pair < 0) {
		return -ENOTCONN;
	}

	p = &cl->pairs[pair];
	*base = cl->locals[p->local].base;
	*to = cl->remotes[p->remote].addr;
	a->last_sent_ms = now_ms;
	return 0;
}

enum ice_agent_state ice_agent_state(const struct ice_agent *a)
{
	__ASSERT_NO_MSG(a != NULL);

	switch (ice_checklist_state(&a->checklist)) {
	case ICE_CHECKLIST_COMPLETED:
		return ICE_AGENT_COMPLETED;
	case ICE_CHECKLIST_FAILED:
		return ICE_AGENT_FAILED;
	default:
		return ICE_AGENT_RUNNING;
	}
}

bool ice_agent_is_controlling(const struct ice_agent *a)
{
	__ASSERT_NO_MSG(a != NULL);

	return a->checklist.controlling;
}
