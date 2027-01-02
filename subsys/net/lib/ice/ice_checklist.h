/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The checklist of ICE, RFC 8445 sections 6.1.2, 6.1.4.1, 7.2.5.3, 7.3.1.3 to
 * 7.3.1.5 and 8.1.2: the candidates, the pairs and their states, the
 * triggered-check queue and the valid list. It knows no STUN message, no time
 * and no socket.
 *
 * A pair is named by its number in ice_checklist::pairs. A number stays the
 * number of its pair: a pair leaves the table only when a new one takes the
 * place of a pair no check was ever started for, that is not queued and not
 * valid, so nothing refers to the number that changes hands.
 *
 * Only host and relayed local candidates form pairs. A reflexive one would be
 * replaced by its base and give a pair that is there already (section 6.1.2.4).
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CHECKLIST_H_
#define ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CHECKLIST_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/net/ice.h>
#include <zephyr/net/net_ip.h>

/* States of a pair (RFC 8445 section 6.1.2.6). */
enum ice_pair_state {
	ICE_PAIR_FROZEN = 0,
	ICE_PAIR_WAITING,
	ICE_PAIR_IN_PROGRESS,
	ICE_PAIR_SUCCEEDED,
	ICE_PAIR_FAILED,
};

/* States of the checklist (RFC 8445 sections 6.1.2.1 and 7.2.5.4). */
enum ice_checklist_state {
	/* Checks go on, or wait for candidates or for a nomination. */
	ICE_CHECKLIST_RUNNING = 0,
	/* Concluded with a nominated pair. */
	ICE_CHECKLIST_COMPLETED,
	/* Every pair has failed or succeeded and none is valid, or the check
	 * that was to nominate a pair has failed.
	 */
	ICE_CHECKLIST_FAILED,
};

/* Empty the checklist and set the role its pair priorities are computed for. */
void ice_checklist_init(struct ice_checklist *cl, bool controlling);

/* Add a local candidate and pair it, if it is a host or a relayed one, with the
 * remote candidates. Returns its number, the number of the candidate that has
 * the address already, -ENOMEM when the table is full, or -EAFNOSUPPORT for an
 * address the build has no support for.
 */
int ice_checklist_add_local(struct ice_checklist *cl, enum ice_candidate_type type,
			    const struct net_sockaddr *addr, uint8_t base, uint32_t priority);

/* Add a candidate of the peer and pair it with the local candidates. One that
 * has the address of a peer-reflexive candidate replaces it. Returns its
 * number, the number of the candidate that has the address already, -EINVAL for
 * a priority outside 1 to 2^31 - 1 or a foundation that is empty or has no end,
 * -ENOMEM when the table is full, or -EAFNOSUPPORT for an address the build has
 * no support for.
 */
int ice_checklist_add_remote(struct ice_checklist *cl, const struct ice_candidate *candidate);

/* Add the peer-reflexive remote candidate a request came from (RFC 8445 section
 * 7.3.1.3). It is paired with no local candidate, and its foundation equals no
 * other. Returns its number, -EINVAL for a priority outside 1 to 2^31 - 1,
 * -ENOMEM or -EAFNOSUPPORT.
 */
int ice_checklist_add_remote_peer_reflexive(struct ice_checklist *cl,
					    const struct net_sockaddr *addr, uint32_t priority);

/* The number of the candidate with this transport address, or -ENOENT. */
int ice_checklist_find_local(const struct ice_checklist *cl, const struct net_sockaddr *addr);
int ice_checklist_find_remote(const struct ice_checklist *cl, const struct net_sockaddr *addr);

/* The pair to check now (RFC 8445 section 6.1.4.2): the oldest of the
 * triggered-check queue, or the Waiting pair of the highest priority after the
 * Frozen pairs whose foundation has none in Waiting or In-Progress were
 * unfrozen. The pair becomes In-Progress. *nominate tells that this check is to
 * nominate: the caller gives it back with the result of the check. -ENOENT when
 * there is none.
 */
int ice_checklist_next(struct ice_checklist *cl, bool *nominate);

/* A request arrived on the local candidate from the remote one (RFC 8445
 * sections 7.3.1.4 and 7.3.1.5); nominate tells that it carried USE-CANDIDATE.
 * A pair that has succeeded gets its valid pair nominated. Any other pair is
 * queued for a triggered check, which nominates on success, and is made first
 * if the checklist does not have it. *cancel tells that the pair was
 * In-Progress: the caller cancels its transaction. Returns the pair, -ENOENT
 * when the checklist is concluded and the pair has not succeeded, or -ENOMEM
 * when no pair can make room.
 */
int ice_checklist_trigger(struct ice_checklist *cl, uint8_t local, uint8_t remote, bool nominate,
			  bool *cancel);

/* The check of the pair succeeded and the response carried this mapped address
 * (RFC 8445 section 7.2.5.3). The valid pair has the local candidate of that
 * address, which is added as a peer-reflexive one of the given priority if no
 * candidate has it; when a table has no room for it, the checked pair itself is
 * the valid pair. The Frozen pairs of the same foundation become Waiting.
 * The valid pair is nominated if the check was to nominate, or if a request
 * with USE-CANDIDATE queued the pair meanwhile. The result may be that of a
 * cancelled transaction: a pair that was queued again leaves the queue.
 * Returns the valid pair.
 */
int ice_checklist_check_succeeded(struct ice_checklist *cl, uint8_t pair,
				  const struct net_sockaddr *mapped, uint32_t priority,
				  bool nominate);

/* The check the pair is In-Progress with failed (RFC 8445 section 7.2.5.2). If
 * it was to nominate, the valid pair it had produced leaves the valid list and
 * the checklist has failed for good (section 7.2.5.3.4). A pair that is not
 * In-Progress stays as it is: the failure of a cancelled transaction is none
 * (section 7.3.1.4).
 */
void ice_checklist_check_failed(struct ice_checklist *cl, uint8_t pair, bool nominate);

/* The valid pair of the highest priority, or -ENOENT. */
int ice_checklist_best_valid(const struct ice_checklist *cl);

/* Queue the check that produced the valid pair again, to nominate it (RFC 8445
 * section 8.1.1). Returns the pair that is queued, or -ENOENT when no check
 * produced the valid pair.
 */
int ice_checklist_nominate(struct ice_checklist *cl, uint8_t valid);

/* The nominated valid pair of the highest priority, or -ENOENT. */
int ice_checklist_selected(const struct ice_checklist *cl);

/* Stop the checks (RFC 8445 section 8.1.2): the queue is emptied and
 * ice_checklist_next() gives no pair any more. The pairs stay, so that a request
 * of the peer still finds its pair.
 */
void ice_checklist_conclude(struct ice_checklist *cl);

enum ice_checklist_state ice_checklist_state(const struct ice_checklist *cl);

/* The agent has changed its role (RFC 8445 sections 7.2.5.1 and 7.3.1.1): the
 * pair priorities are those of the new role, and no pair is to nominate any
 * more, since a check that was to nominate did so for the old role.
 */
void ice_checklist_set_role(struct ice_checklist *cl, bool controlling);

/* The check the pair is In-Progress with is to be made again (RFC 8445 section
 * 7.2.5.1): the pair becomes Waiting and is queued for a triggered check. A
 * pair that is not In-Progress stays as it is, and so does every pair of a
 * checklist that is concluded.
 */
void ice_checklist_requeue(struct ice_checklist *cl, uint8_t pair);

/* How many pairs are in the state. */
uint8_t ice_checklist_count(const struct ice_checklist *cl, enum ice_pair_state state);

/* Is a pair of a higher priority than this one Frozen, Waiting or In-Progress? */
bool ice_checklist_higher_pending(const struct ice_checklist *cl, uint8_t pair);

#endif /* ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CHECKLIST_H_ */
