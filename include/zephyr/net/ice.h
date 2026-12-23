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
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>
#include <zephyr/sys/util.h>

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

/** @endcond */

/**
 * Room for the largest datagram an agent writes: a connectivity check or the
 * response to one.
 */
#define ICE_AGENT_MSG_SIZE MAX(ICE_CHECK_REQUEST_SIZE, ICE_CHECK_RESPONSE_SIZE)

/** @cond INTERNAL_HIDDEN */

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

/* A connectivity check that waits for its response. */
struct ice_transaction {
	uint8_t txid[STUN_TXID_SIZE];
	struct stun_txn_timer timer;
	/* The pair that is checked. */
	uint8_t pair;
	bool in_use: 1;
	/* Not sent again, and no answer is no failure (RFC 8445 section 8.1.2). */
	bool cancelled: 1;
	/* The check is to nominate the valid pair it produces. */
	bool nominate: 1;
};

/** @endcond */

/** State of an agent (@rfc{8445,section-6.1.3}). */
enum ice_agent_state {
	/** The checks go on, or wait for candidates or for a nomination. */
	ICE_AGENT_RUNNING = 0,
	/** A pair is selected: see ice_agent_data_route(). */
	ICE_AGENT_COMPLETED,
	/** No pair works, or the check that was to nominate a pair has failed. */
	ICE_AGENT_FAILED,
};

/**
 * @brief An ICE agent
 *
 * Set it up with ice_agent_init(). It does no I/O: the caller owns the sockets,
 * sends what ice_agent_next_step() asks for and hands every datagram it
 * receives to ice_agent_on_datagram(). The calls on one agent must not run at
 * the same time.
 */
struct ice_agent {
	/** @cond INTERNAL_HIDDEN */
	struct ice_credentials cred;
	struct ice_checklist checklist;
	struct ice_transaction transactions[CONFIG_ICE_MAX_TRANSACTIONS];
	uint64_t tiebreaker;
	/* When the next check may start; valid while paced is set. */
	uint32_t next_check_ms;
	/* The last time the selected pair carried data or a keepalive. */
	uint32_t last_sent_ms;
	/* When the wait for a pair of a higher priority ends; valid while
	 * nomination_armed is set.
	 */
	uint32_t nominate_at_ms;
	bool paced: 1;
	/* The agent has had a valid pair as the controlling one. */
	bool nomination_armed: 1;
	/* The controlling agent has queued the check that nominates. */
	bool nominating: 1;
	/** @endcond */
};

/** What ice_agent_next_step() tells the caller to do. */
enum ice_step_action {
	/** Nothing: the call was refused. */
	ICE_STEP_NONE = 0,
	/** Send the datagram in the buffer, then call ice_agent_next_step() again. */
	ICE_STEP_SEND,
	/** Nothing to do before ice_step::wait_until_ms. */
	ICE_STEP_WAIT,
	/** Nothing to do until a datagram arrives or the agent is given something. */
	ICE_STEP_IDLE,
};

/** One step of an agent, filled in for the caller. */
struct ice_step {
	/** What to do. */
	enum ice_step_action action;
	/** The socket to send on; set with @ref ICE_STEP_SEND. */
	uint8_t base;
	/** Where to send to; set with @ref ICE_STEP_SEND. */
	struct net_sockaddr_storage to;
	/** Length of the datagram in the buffer; set with @ref ICE_STEP_SEND. */
	size_t len;
	/** When to call again, on the caller's millisecond clock; set with @ref ICE_STEP_WAIT. */
	uint32_t wait_until_ms;
};

/** What ice_agent_on_datagram() made of a datagram. */
enum ice_rx_action {
	/** Nothing to do: the agent has taken the datagram. */
	ICE_RX_NONE = 0,
	/** Send the reply, of ice_rx::reply_len bytes, to where the datagram came from. */
	ICE_RX_REPLY,
	/** The datagram is data of the application. */
	ICE_RX_DATA,
};

/** The result of ice_agent_on_datagram(). */
struct ice_rx {
	/** What to do. */
	enum ice_rx_action action;
	/** Length of the reply; set with @ref ICE_RX_REPLY. */
	size_t reply_len;
};

/**
 * @brief Set up an agent
 *
 * The agent starts with no candidates and without the credentials of the peer.
 * A session is not restarted: for new credentials set the agent up again.
 *
 * @param[out] a Agent.
 * @param controlling The role: true for the agent that started the session
 *        (@rfc{8445,section-6.1.1}), and for the full agent whose peer is a lite one.
 * @param tiebreaker A 64-bit number from a cryptographically secure random
 *        generator (@rfc{8445,section-16.1}).
 * @param ufrag Username fragment of the agent, 4 to
 *        @kconfig{CONFIG_ICE_UFRAG_MAX_LEN} characters.
 * @param password Password of the agent, 22 to
 *        @kconfig{CONFIG_ICE_PASSWORD_MAX_LEN} characters.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, or a string outside its length.
 */
int ice_agent_init(struct ice_agent *a, bool controlling, uint64_t tiebreaker, const char *ufrag,
		   const char *password);

/**
 * @brief Add a host candidate
 *
 * The address a socket of the caller is bound to. One socket has one host
 * candidate, and the candidate of the socket with the lower number is the
 * preferred one.
 *
 * @param[in,out] a Agent.
 * @param base Number of the socket, of the caller's choice.
 * @param addr Address and port the socket is bound to.
 *
 * @return The number of the candidate for ice_agent_local_candidate().
 * @retval -EINVAL NULL argument.
 * @retval -ENOMEM The agent holds @kconfig{CONFIG_ICE_MAX_LOCAL_CANDIDATES} candidates.
 * @retval -EAFNOSUPPORT The address is neither IPv4 nor IPv6, or the stack of
 *         its family is not enabled.
 */
int ice_agent_add_local_candidate(struct ice_agent *a, uint8_t base,
				  const struct net_sockaddr *addr);

/**
 * @brief Read a local candidate, to send it to the peer
 *
 * A peer-reflexive candidate, which the agent learns from its checks, is not
 * sent to the peer.
 *
 * @param a Agent.
 * @param number Number of the candidate, from 0.
 * @param[out] candidate Receives the candidate.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument.
 * @retval -ENOENT The agent has no candidate of this number.
 */
int ice_agent_local_candidate(const struct ice_agent *a, uint8_t number,
			      struct ice_candidate *candidate);

/**
 * @brief Give the agent the credentials of the peer
 *
 * The agent starts no check before it has them; it answers the checks of the
 * peer from the beginning.
 *
 * @param[in,out] a Agent.
 * @param ufrag Username fragment of the peer, 1 to
 *        @kconfig{CONFIG_ICE_UFRAG_MAX_LEN} characters.
 * @param password Password of the peer, 1 to
 *        @kconfig{CONFIG_ICE_PASSWORD_MAX_LEN} characters.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, or a string outside its length.
 * @retval -EALREADY The agent has the credentials of the peer.
 */
int ice_agent_set_remote_credentials(struct ice_agent *a, const char *ufrag, const char *password);

/**
 * @brief Give the agent a candidate of the peer
 *
 * The candidate is paired with the local candidates of its address family.
 * Candidates may be added while the checks go on.
 *
 * @param[in,out] a Agent.
 * @param candidate Candidate, as the peer sent it.
 *
 * @return The number of the candidate among those of the peer.
 * @retval -EINVAL NULL argument, a priority outside 1 to 2^31 - 1, or a
 *         foundation that is empty or has no end.
 * @retval -ENOMEM The agent holds @kconfig{CONFIG_ICE_MAX_REMOTE_CANDIDATES} candidates.
 * @retval -EAFNOSUPPORT The address is neither IPv4 nor IPv6, or the stack of
 *         its family is not enabled.
 */
int ice_agent_add_remote_candidate(struct ice_agent *a, const struct ice_candidate *candidate);

/**
 * @brief Ask the agent what to do now
 *
 * Call it again after every @ref ICE_STEP_SEND, when the time of an
 * @ref ICE_STEP_WAIT has come, and after every other call that changes the
 * agent. The agent starts a check every 50 ms (@rfc{8445,section-14.2}), sends
 * the checks that got no answer again, and once a pair is selected sends a
 * keepalive when the pair has carried nothing for 15 seconds
 * (@rfc{8445,section-11}).
 *
 * @param[in,out] a Agent.
 * @param now_ms Current time on a millisecond clock of the caller's choice,
 *        which may wrap around.
 * @param[out] buf Receives the datagram of an @ref ICE_STEP_SEND.
 * @param size Size of @p buf, at least @ref ICE_AGENT_MSG_SIZE.
 * @param[out] step Receives the step.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument.
 * @retval -EMSGSIZE @p buf is too small.
 * @retval -EIO The random generator failed.
 */
int ice_agent_next_step(struct ice_agent *a, uint32_t now_ms, uint8_t *buf, size_t size,
			struct ice_step *step);

/**
 * @brief Hand a received datagram to the agent
 *
 * A check of the peer is answered in @p reply. A response is taken for the
 * answer to a check of the agent only if it carries the transaction id and the
 * signature of the peer. A datagram that is no STUN message is data of the
 * application if it comes from a candidate of the peer.
 *
 * @param[in,out] a Agent.
 * @param base Number of the socket the datagram arrived on.
 * @param from Where the datagram came from.
 * @param buf Datagram.
 * @param len Its length.
 * @param now_ms Current time, on the clock given to ice_agent_next_step().
 * @param[out] reply Receives the datagram of an @ref ICE_RX_REPLY.
 * @param reply_size Size of @p reply, at least @ref ICE_AGENT_MSG_SIZE.
 * @param[out] rx Receives what to do.
 *
 * @retval 0 Success; see ice_rx::action.
 * @retval -EINVAL NULL argument.
 * @retval -EMSGSIZE @p reply is too small.
 * @retval -EBADMSG A STUN message that is malformed, of another method than
 *         Binding, or not signed as it has to be.
 * @retval -ENOENT A response to no check of the agent, a check that arrived
 *         on a socket without a host candidate, or data from an address that
 *         is no candidate of the peer.
 * @retval -EIO The random generator failed.
 */
int ice_agent_on_datagram(struct ice_agent *a, uint8_t base, const struct net_sockaddr *from,
			  const uint8_t *buf, size_t len, uint32_t now_ms, uint8_t *reply,
			  size_t reply_size, struct ice_rx *rx);

/**
 * @brief Ask where the data of the application goes
 *
 * The selected pair, or before one is selected the valid pair of the highest
 * priority (@rfc{8445,section-12.1}). The agent takes the call for a datagram
 * sent at @p now_ms and puts off its keepalive.
 *
 * @param[in,out] a Agent.
 * @param now_ms Current time, on the clock given to ice_agent_next_step().
 * @param[out] base Receives the number of the socket to send on.
 * @param[out] to Receives the address to send to.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument.
 * @retval -ENOTCONN No pair is valid yet.
 */
int ice_agent_data_route(struct ice_agent *a, uint32_t now_ms, uint8_t *base,
			 struct net_sockaddr_storage *to);

/**
 * @brief Tell the state of an agent
 *
 * @param a Agent, not NULL.
 *
 * @return The state.
 */
enum ice_agent_state ice_agent_state(const struct ice_agent *a);

/**
 * @brief Tell the role of an agent
 *
 * The role changes when both agents started in the same one
 * (@rfc{8445,section-7.3.1.1}).
 *
 * @param a Agent, not NULL.
 *
 * @return true if the agent is the controlling one.
 */
bool ice_agent_is_controlling(const struct ice_agent *a);

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_NET_ICE_H_ */
