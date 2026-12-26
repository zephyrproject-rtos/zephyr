/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Candidates and candidate pairs of ICE, RFC 8445 sections 5.1.1.3, 5.1.2 and
 * 6.1.2: values computed from the arguments alone, with no state.
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CANDIDATE_H_
#define ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CANDIDATE_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/net/ice.h>
#include <zephyr/net/net_ip.h>

/* Priority of a candidate of the only component, by the formula of RFC 8445
 * section 5.1.2.1 with the type preferences of section 5.1.2.2. local_pref
 * tells apart the candidates of one type; the larger one is preferred.
 */
uint32_t ice_candidate_priority(enum ice_candidate_type type, uint16_t local_pref);

/* Priority of a pair (RFC 8445 section 6.1.2.3) from the priorities of the
 * candidates of the controlling and of the controlled agent.
 */
uint64_t ice_pair_priority(uint32_t controlling, uint32_t controlled);

/* May the two transport addresses form a pair (RFC 8445 section 6.1.2.2)?
 * They are of one family, and an IPv6 link-local address pairs with a
 * link-local one only.
 */
bool ice_addrs_pairable(const struct net_sockaddr *local, const struct net_sockaddr *remote);

/* Write the foundation of a local candidate (RFC 8445 section 5.1.1.3): a
 * decimal number, the same for two candidates of one type on the socket
 * number base, different otherwise.
 */
void ice_candidate_foundation(enum ice_candidate_type type, uint8_t base,
			      char foundation[ICE_FOUNDATION_MAX_LEN + 1U]);

#endif /* ZEPHYR_SUBSYS_NET_LIB_ICE_ICE_CANDIDATE_H_ */
