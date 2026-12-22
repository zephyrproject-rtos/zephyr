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

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_NET_ICE_H_ */
