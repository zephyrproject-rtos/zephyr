/** @file
 * @brief Network packet filtering public header file
 *
 * The network packet filtering provides a mechanism for deciding the fate
 * of an incoming or outgoing packet based on a set of basic rules.
 */

/*
 * Copyright (c) 2021 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_NET_NET_PKT_FILTER_H_
#define ZEPHYR_INCLUDE_NET_NET_PKT_FILTER_H_

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/ethernet.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Network Packet Filter API
 * @defgroup net_pkt_filter Network Packet Filter API
 * @since 3.0
 * @version 0.8.0
 * @ingroup networking
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct npf_test;

typedef bool (npf_test_fn_t)(struct npf_test *test, struct net_pkt *pkt);

enum npf_test_type {
	NPF_TEST_TYPE_UNKNOWN = 0,
	NPF_TEST_TYPE_IFACE_MATCH,
	NPF_TEST_TYPE_IFACE_UNMATCH,
	NPF_TEST_TYPE_ORIG_IFACE_MATCH,
	NPF_TEST_TYPE_ORIG_IFACE_UNMATCH,
	NPF_TEST_TYPE_SIZE_MIN,
	NPF_TEST_TYPE_SIZE_MAX,
	NPF_TEST_TYPE_SIZE_BOUNDS,
	NPF_TEST_TYPE_IP_SRC_ADDR_ALLOWLIST,
	NPF_TEST_TYPE_IP_SRC_ADDR_BLOCKLIST,
	NPF_TEST_TYPE_ETH_SRC_ADDR_MATCH,
	NPF_TEST_TYPE_ETH_SRC_ADDR_UNMATCH,
	NPF_TEST_TYPE_ETH_DST_ADDR_MATCH,
	NPF_TEST_TYPE_ETH_DST_ADDR_UNMATCH,
	NPF_TEST_TYPE_ETH_SRC_ADDR_MASK_MATCH,
	NPF_TEST_TYPE_ETH_DST_ADDR_MASK_MATCH,
	NPF_TEST_TYPE_ETH_TYPE_MATCH,
	NPF_TEST_TYPE_ETH_TYPE_UNMATCH,
	NPF_TEST_TYPE_ETH_VLAN_TYPE_MATCH,
	NPF_TEST_TYPE_ETH_VLAN_TYPE_UNMATCH,
	NPF_TEST_TYPE_LOCAL_IN_MATCH,
	NPF_TEST_TYPE_UDP_SRC_PORT_MATCH,
	NPF_TEST_TYPE_UDP_DST_PORT_MATCH,
	NPF_TEST_TYPE_TCP_SRC_PORT_MATCH,
	NPF_TEST_TYPE_TCP_DST_PORT_MATCH,
	NPF_TEST_TYPE_TCP_FLAGS_MATCH,
	NPF_TEST_TYPE_ICMPV4_MATCH,
	NPF_TEST_TYPE_ICMPV6_MATCH,
	NPF_TEST_TYPE_ICMPV4_TYPE_MATCH,
	NPF_TEST_TYPE_ICMPV6_TYPE_MATCH,
	NPF_TEST_TYPE_IGMP_MATCH,
	NPF_TEST_TYPE_IP_REASSEMBLED_MATCH,
	NPF_TEST_TYPE_IP_REASSEMBLED_UNMATCH,
	NPF_TEST_TYPE_IP_FRAGMENT_MATCH,
	NPF_TEST_TYPE_IP_FRAGMENT_UNMATCH,
	NPF_TEST_TYPE_RATE_LIMIT,
	NPF_TEST_TYPE_RATE_LIMIT_OVER,
};

#if defined(CONFIG_NET_PKT_FILTER_LOG_LEVEL_DBG) || \
	defined(CONFIG_NET_SHELL_PKT_FILTER_SUPPORTED)
#define NPF_TEST_ENABLE_NAME 1
#elif defined(NPF_TEST_ENABLE_NAME)
#undef NPF_TEST_ENABLE_NAME
#endif

/** @endcond */

/** @brief common filter test structure to be embedded into larger structures */
struct npf_test {
	npf_test_fn_t *fn;	/**< packet condition test function */

/** @cond INTERNAL_HIDDEN */
	IF_ENABLED(NPF_TEST_ENABLE_NAME,
		   (const char *name;))        /**< Name of the test */
	IF_ENABLED(NPF_TEST_ENABLE_NAME,
		   (enum npf_test_type type;)) /**< Type of the test */
/** @endcond */
};

/** @brief filter rule structure */
struct npf_rule {
	sys_snode_t node;           /**< Slist rule list node */
	enum net_verdict result;    /**< result if all tests pass */
	enum net_priority priority; /**< priority in case of NET_CONTINUE */
	uint32_t nb_tests;          /**< number of tests for this rule */
	struct npf_test *tests[];   /**< pointers to @ref npf_test instances */
};

/** @brief Default rule list termination for accepting a packet */
extern struct npf_rule npf_default_ok;
/** @brief Default rule list termination for rejecting a packet */
extern struct npf_rule npf_default_drop;

/** @brief rule set for a given test location */
struct npf_rule_list {
	sys_slist_t rule_head;   /**< List head */
	struct k_spinlock lock;  /**< Lock protecting the list access */
};

/** @brief rule list applied to outgoing packets in L2 layer */
extern struct npf_rule_list npf_send_rules;
/** @brief rule list applied to incoming packets in L2 layer */
extern struct npf_rule_list npf_recv_rules;
/** @brief rule list applied for local incoming packets */
extern struct npf_rule_list npf_local_in_recv_rules;
/** @brief rule list applied for IPv4 incoming packets */
extern struct npf_rule_list npf_ipv4_recv_rules;
/** @brief rule list applied for IPv6 incoming packets */
extern struct npf_rule_list npf_ipv6_recv_rules;

/**
 * @brief Insert a rule at the front of given rule list
 *
 * @param rules the affected rule list
 * @param rule the rule to be inserted
 */
void npf_insert_rule(struct npf_rule_list *rules, struct npf_rule *rule);

/**
 * @brief Append a rule at the end of given rule list
 *
 * @param rules the affected rule list
 * @param rule the rule to be appended
 */
void npf_append_rule(struct npf_rule_list *rules, struct npf_rule *rule);

/**
 * @brief Remove a rule from the given rule list
 *
 * @param rules the affected rule list
 * @param rule the rule to be removed
 * @retval true if given rule was found in the rule list and removed
 */
bool npf_remove_rule(struct npf_rule_list *rules, struct npf_rule *rule);

/**
 * @brief Remove all rules from the given rule list
 *
 * @param rules the affected rule list
 * @retval true if at least one rule was removed from the rule list
 */
bool npf_remove_all_rules(struct npf_rule_list *rules);

/** Type of the packet filter rule. */
enum npf_rule_type {
	NPF_RULE_TYPE_UNKNOWN = 0,   /**< Unknown rule type */
	NPF_RULE_TYPE_SEND,          /**< Rule for outgoing packets */
	NPF_RULE_TYPE_RECV,          /**< Rule for incoming packets */
	NPF_RULE_TYPE_LOCAL_IN_RECV, /**< Rule for local incoming packets */
	NPF_RULE_TYPE_IPV4_RECV,     /**< Rule for IPv4 incoming packets */
	NPF_RULE_TYPE_IPV6_RECV,     /**< Rule for IPv6 incoming packets */
};

/**
 * @typedef npf_rule_cb_t
 * @brief Callback used while iterating over network packet filter rules.
 *
 * @param rule Pointer to current network packet filter rule
 * @param type Type of the rule (rx, tx, local_in, IPv4 or IPv6)
 * @param user_data A valid pointer to user data or NULL
 */
typedef void (*npf_rule_cb_t)(struct npf_rule *rule,
			      enum npf_rule_type type,
			      void *user_data);

/**
 * @brief Go through all the network packet filter rules and call callback
 * for each of them.
 *
 * @param cb User-supplied callback function to call
 * @param user_data User specified data
 */
void npf_rules_foreach(npf_rule_cb_t cb, void *user_data);

/** @cond INTERNAL_HIDDEN */
const char *npf_test_get_str(struct npf_test *test, char *buf,
			     size_t len);
/** @endcond */

/** @cond INTERNAL_HIDDEN */

/* convenience shortcuts */
#define npf_insert_send_rule(rule) npf_insert_rule(&npf_send_rules, rule)
#define npf_insert_recv_rule(rule) npf_insert_rule(&npf_recv_rules, rule)
#define npf_append_send_rule(rule) npf_append_rule(&npf_send_rules, rule)
#define npf_append_recv_rule(rule) npf_append_rule(&npf_recv_rules, rule)
#define npf_remove_send_rule(rule) npf_remove_rule(&npf_send_rules, rule)
#define npf_remove_recv_rule(rule) npf_remove_rule(&npf_recv_rules, rule)
#define npf_remove_all_send_rules() npf_remove_all_rules(&npf_send_rules)
#define npf_remove_all_recv_rules() npf_remove_all_rules(&npf_recv_rules)

#ifdef CONFIG_NET_PKT_FILTER_LOCAL_IN_HOOK
#define npf_insert_local_in_recv_rule(rule) npf_insert_rule(&npf_local_in_recv_rules, rule)
#define npf_append_local_in_recv_rule(rule) npf_append_rule(&npf_local_in_recv_rules, rule)
#define npf_remove_local_in_recv_rule(rule) npf_remove_rule(&npf_local_in_recv_rules, rule)
#define npf_remove_all_local_in_recv_rules() npf_remove_all_rules(&npf_local_in_recv_rules)
#endif /* CONFIG_NET_PKT_FILTER_LOCAL_IN_HOOK */

#ifdef CONFIG_NET_PKT_FILTER_IPV4_HOOK
#define npf_insert_ipv4_recv_rule(rule) npf_insert_rule(&npf_ipv4_recv_rules, rule)
#define npf_append_ipv4_recv_rule(rule) npf_append_rule(&npf_ipv4_recv_rules, rule)
#define npf_remove_ipv4_recv_rule(rule) npf_remove_rule(&npf_ipv4_recv_rules, rule)
#define npf_remove_all_ipv4_recv_rules() npf_remove_all_rules(&npf_ipv4_recv_rules)
#endif /* CONFIG_NET_PKT_FILTER_IPV4_HOOK */

#ifdef CONFIG_NET_PKT_FILTER_IPV6_HOOK
#define npf_insert_ipv6_recv_rule(rule) npf_insert_rule(&npf_ipv6_recv_rules, rule)
#define npf_append_ipv6_recv_rule(rule) npf_append_rule(&npf_ipv6_recv_rules, rule)
#define npf_remove_ipv6_recv_rule(rule) npf_remove_rule(&npf_ipv6_recv_rules, rule)
#define npf_remove_all_ipv6_recv_rules() npf_remove_all_rules(&npf_ipv6_recv_rules)
#endif /* CONFIG_NET_PKT_FILTER_IPV6_HOOK */

/** @endcond */

/**
 * @brief Statically define one packet filter rule
 *
 * This creates a rule from a variable amount of filter conditions.
 * This rule can then be inserted or appended to the rule list for a given
 * network packet path.
 *
 * Example:
 *
 * @code{.c}
 *
 *     static NPF_SIZE_MAX(maxsize_200, 200);
 *     static NPF_ETH_TYPE_MATCH(ip_packet, NET_ETH_PTYPE_IP);
 *
 *     static NPF_RULE(small_ip_pkt, NET_OK, ip_packet, maxsize_200);
 *
 *     void install_my_filter(void)
 *     {
 *         npf_insert_recv_rule(&npf_default_drop);
 *         npf_insert_recv_rule(&small_ip_pkt);
 *     }
 *
 * @endcode
 *
 * The above would accept IP packets that are 200 bytes or smaller, and drop
 * all other packets.
 *
 * Another (less efficient) way to create the same result could be:
 *
 * @code{.c}
 *
 *     static NPF_SIZE_MIN(minsize_201, 201);
 *     static NPF_ETH_TYPE_UNMATCH(not_ip_packet, NET_ETH_PTYPE_IP);
 *
 *     static NPF_RULE(reject_big_pkts, NET_DROP, minsize_201);
 *     static NPF_RULE(reject_non_ip, NET_DROP, not_ip_packet);
 *
 *     void install_my_filter(void) {
 *         npf_append_recv_rule(&reject_big_pkts);
 *         npf_append_recv_rule(&reject_non_ip);
 *         npf_append_recv_rule(&npf_default_ok);
 *     }
 *
 * @endcode
 *
 * The first rule in the list for which all conditions are true determines
 * the fate of the packet. If one condition is false then the next rule in
 * the list is evaluated.
 *
 * @param _name Name for this rule.
 * @param _result Fate of the packet if all conditions are true, either
 *                <tt>NET_OK</tt> or <tt>NET_DROP</tt>.
 * @param ... List of conditions for this rule.
 */
#define NPF_RULE(_name, _result, ...)					  \
	struct npf_rule _name = {					  \
		.result = (_result),					  \
		.nb_tests = NUM_VA_ARGS_LESS_1(__VA_ARGS__) + 1,	  \
		.tests = { FOR_EACH(Z_NPF_TEST_ADDR, (,), __VA_ARGS__) }, \
	}

/**
 * @brief Statically define one packet filter rule that sets the packet priority
 *
 * This creates a rule from a variable amount of filter conditions. Unlike a
 * rule created with NPF_RULE(), it does not determine the fate of the packet:
 * if all conditions are true, the priority of the packet is set to
 * @p _priority and the next rule in the list is evaluated.
 *
 * A priority rule does not end the evaluation. If no later rule in the list
 * matches, the packet is dropped, so the list needs a terminating rule such as
 * @ref npf_default_ok, as in the example below.
 *
 * Example:
 *
 * @code{.c}
 *
 *     static NPF_ETH_TYPE_MATCH(is_ptp, NET_ETH_PTYPE_PTP);
 *
 *     static NPF_PRIORITY(priority_nc, NET_PRIORITY_NC, is_ptp);
 *
 *     void install_my_filter(void)
 *     {
 *         npf_append_recv_rule(&priority_nc);
 *         npf_append_recv_rule(&npf_default_ok);
 *     }
 *
 * @endcode
 *
 * The above would accept all packets and give the PTP packets the network
 * control priority.
 *
 * @param _name Name for this rule.
 * @param _priority Priority of the packet if all conditions are true, one of
 *                  @ref net_priority.
 * @param ... List of conditions for this rule.
 */
#define NPF_PRIORITY(_name, _priority, ...)				\
	struct npf_rule _name = {					\
		.result = NET_CONTINUE,					\
		.priority = (_priority),				\
		.nb_tests = NUM_VA_ARGS_LESS_1(__VA_ARGS__) + 1,	\
		.tests = {FOR_EACH(Z_NPF_TEST_ADDR, (,), __VA_ARGS__)},	\
	}

#define Z_NPF_TEST_ADDR(arg) &arg.test

/** @} */

/**
 * @defgroup npf_basic_cond Basic Filter Conditions
 * @since 3.0
 * @version 0.8.0
 * @ingroup net_pkt_filter
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct npf_test_iface {
	struct npf_test test;
	struct net_if *iface;
};

extern npf_test_fn_t npf_iface_match;
extern npf_test_fn_t npf_iface_unmatch;
extern npf_test_fn_t npf_orig_iface_match;
extern npf_test_fn_t npf_orig_iface_unmatch;

/** @endcond */

/**
 * @brief Statically define an "interface match" packet filter condition
 *
 * @param _name Name of the condition
 * @param _iface Interface to match
 */
#define NPF_IFACE_MATCH(_name, _iface)					\
	struct npf_test_iface _name = {					\
		.iface = (_iface),					\
		.test.fn = npf_iface_match,				\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "iface",			\
			    .test.type = NPF_TEST_TYPE_IFACE_MATCH,))	\
	}

/**
 * @brief Statically define an "interface unmatch" packet filter condition
 *
 * @param _name Name of the condition
 * @param _iface Interface to exclude
 */
#define NPF_IFACE_UNMATCH(_name, _iface)				\
	struct npf_test_iface _name = {					\
		.iface = (_iface),					\
		.test.fn = npf_iface_unmatch,				\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "!iface",			\
			    .test.type = NPF_TEST_TYPE_IFACE_UNMATCH,))	\
	}

/**
 * @brief Statically define an "orig interface match" packet filter condition
 *
 * @param _name Name of the condition
 * @param _iface Interface to match
 */
#define NPF_ORIG_IFACE_MATCH(_name, _iface)				\
	struct npf_test_iface _name = {					\
		.iface = (_iface),					\
		.test.fn = npf_orig_iface_match,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "orig iface",			\
			    .test.type = NPF_TEST_TYPE_ORIG_IFACE_MATCH,)) \
	}

/**
 * @brief Statically define an "orig interface unmatch" packet filter condition
 *
 * @param _name Name of the condition
 * @param _iface Interface to exclude
 */
#define NPF_ORIG_IFACE_UNMATCH(_name, _iface)				\
	struct npf_test_iface _name = {					\
		.iface = (_iface),					\
		.test.fn = npf_orig_iface_unmatch,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "!orig iface",			\
			    .test.type = NPF_TEST_TYPE_ORIG_IFACE_UNMATCH,)) \
	}

/** @cond INTERNAL_HIDDEN */

struct npf_test_size_bounds {
	struct npf_test test;
	size_t min;
	size_t max;
};

extern npf_test_fn_t npf_size_inbounds;

/** @endcond */

/**
 * @brief Statically define a "data minimum size" packet filter condition
 *
 * @param _name Name of the condition
 * @param _size Lower bound of the packet's data size
 */
#define NPF_SIZE_MIN(_name, _size)				   \
	struct npf_test_size_bounds _name = {			   \
		.min = (_size),					   \
		.max = SIZE_MAX,				   \
		.test.fn = npf_size_inbounds,			   \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,		   \
			   (.test.name = "size min",		   \
			    .test.type = NPF_TEST_TYPE_SIZE_MIN,)) \
	}

/**
 * @brief Statically define a "data maximum size" packet filter condition
 *
 * @param _name Name of the condition
 * @param _size Higher bound of the packet's data size
 */
#define NPF_SIZE_MAX(_name, _size)				   \
	struct npf_test_size_bounds _name = {			   \
		.min = 0,					   \
		.max = (_size),					   \
		.test.fn = npf_size_inbounds,			   \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,		   \
			   (.test.name = "size max",		   \
			    .test.type = NPF_TEST_TYPE_SIZE_MAX,)) \
	}

/**
 * @brief Statically define a "data bounded size" packet filter condition
 *
 * @param _name Name of the condition
 * @param _min_size Lower bound of the packet's data size
 * @param _max_size Higher bound of the packet's data size
 */
#define NPF_SIZE_BOUNDS(_name, _min_size, _max_size)		      \
	struct npf_test_size_bounds _name = {			      \
		.min = (_min_size),				      \
		.max = (_max_size),				      \
		.test.fn = npf_size_inbounds,			      \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,		      \
			   (.test.name = "size bounds",		      \
			    .test.type = NPF_TEST_TYPE_SIZE_BOUNDS,)) \
	}

/**
 * @typedef npf_local_in_fn_t
 *
 * @brief Function that is called to get the verdict what should happen to
 * the network packet.
 *
 * @param pkt Pointer to the network packet to be evaluated
 * @param user_data A valid pointer to user data or NULL
 *
 * @return True if the packet matches, false otherwise
 */
typedef bool (npf_local_in_fn_t)(struct net_pkt *pkt, void *user_data);

/** @cond INTERNAL_HIDDEN */

extern npf_test_fn_t npf_local_in_match;

struct npf_test_local_in {
	struct npf_test test;
	npf_local_in_fn_t *fn; /* local_in hook function */
	void *user_data;       /* optional user data */
};

/** @endcond */

/**
 * @brief Statically define a "local_in match" packet filter condition
 *
 * This condition is only available if
 * @kconfig{CONFIG_NET_PKT_FILTER_LOCAL_IN_HOOK} is enabled.
 *
 * @param _name Name of the condition
 * @param _handler Function to call for the local_in hook
 * @param _user_data Optional user data pointer passed to the handler
 */
#define NPF_LOCAL_IN_MATCH(_name, _handler, _user_data)			\
	struct npf_test_local_in _name = {				\
		.test.fn = npf_local_in_match,				\
		.fn = (_handler),					\
		.user_data = (_user_data),				\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "local_in",			\
			    .test.type = NPF_TEST_TYPE_LOCAL_IN_MATCH,)) \
	}

/** @cond INTERNAL_HIDDEN */

struct npf_test_rate_limit {
	struct npf_test test;
	struct k_spinlock lock;
	/* The credit is counted in units of which a packet costs as many as the
	 * unit of time has ticks. Each tick then adds as many as the rate is,
	 * whatever the rate and the tick frequency are.
	 */
	uint64_t credit;
	uint64_t credit_max;
	uint64_t cost;
	/* Uptime in ticks at which the credit was last updated */
	uint64_t last;
	uint32_t rate;
};

extern npf_test_fn_t npf_rate_limit_match;
extern npf_test_fn_t npf_rate_limit_over;

#define Z_NPF_RATE_LIMIT_COST(_unit) ((uint64_t)(_unit) * CONFIG_SYS_CLOCK_TICKS_PER_SEC)

/* All values have to be positive and fit into 32 bits, and the credit for a
 * burst has to fit into 64 bits. The credit for a burst must not be less than
 * what a tick gives back either: the rest would be lost, so that the limit
 * would be the burst per tick instead of the rate.
 */
#define Z_NPF_RATE_LIMIT_IS_VALID(_rate, _unit, _burst)                                            \
	((_rate) > 0 && (_rate) <= UINT32_MAX && (_unit) > 0 && (_unit) <= UINT32_MAX &&           \
	 (_burst) > 0 && (_burst) <= UINT32_MAX && Z_NPF_RATE_LIMIT_COST(_unit) > 0 &&             \
	 (uint64_t)(_burst) <= UINT64_MAX / MAX(Z_NPF_RATE_LIMIT_COST(_unit), 1) &&                \
	 (uint64_t)(_burst) * Z_NPF_RATE_LIMIT_COST(_unit) >= (uint64_t)(_rate))

#define Z_NPF_RATE_LIMIT(_name, _rate, _unit, _burst, _fn, _test_name, _test_type)                 \
	struct npf_test_rate_limit _name = {                                                       \
		.credit = (uint64_t)(_burst) * Z_NPF_RATE_LIMIT_COST(_unit),                       \
		.credit_max = (uint64_t)(_burst) * Z_NPF_RATE_LIMIT_COST(_unit),                   \
		.cost = Z_NPF_RATE_LIMIT_COST(_unit),                                              \
		.rate = (_rate) +                                                                  \
			ZERO_OR_COMPILE_ERROR(Z_NPF_RATE_LIMIT_IS_VALID(_rate, _unit, _burst)),    \
		.test.fn = _fn,                                                                    \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = _test_name,                                               \
			    .test.type = _test_type,))                                             \
	}

/** @endcond */

/**
 * @brief Statically define a "rate within limit" packet filter condition
 *
 * This tests if the packet is within the limit of @p _rate packets per
 * @p _unit seconds, with a burst of up to @p _burst packets. It does not
 * look at the packet, so it can be used in every rule list.
 *
 * The condition holds a credit for @p _burst packets. Each packet it is
 * evaluated for takes one from it, and the credit is given back at the rate
 * of the limit. A packet is over the limit if no credit is left for it. It
 * then takes none, so the packets over the limit do not delay the next packet
 * that is within the limit. The credit is complete to begin with.
 *
 * The credit is given back with the ticks of the system clock, and what a
 * tick gives back beyond the credit for @p _burst packets is lost. How exact
 * the limit is therefore depends on the number of packets per tick, which is
 * @p _rate / (@p _unit * @kconfig{CONFIG_SYS_CLOCK_TICKS_PER_SEC}):
 *
 * - A @p _burst below this number fails the build, as the limit would be
 *   @p _burst packets per tick instead of @p _rate.
 * - A @p _burst of at least one packet more than this number gives exactly
 *   @p _rate. For a rate of up to one packet per tick, this is a @p _burst
 *   of 2 or more.
 * - In between, the time between two packets within the limit can be up to
 *   one tick longer than @p _rate gives. The limit is never exceeded.
 *
 * The conditions of a rule are evaluated in the given order up to the first
 * one that is false. A rate limit condition therefore has to be the last
 * condition of its rule, or it also counts the packets that the conditions
 * after it do not match.
 *
 * A condition can be used in more than one rule, the packets of all these
 * rules then share one limit. The other conditions of these rules must not
 * match the same packet: it would be counted by each of these rules that it
 * gets to, and a rule could find it over the limit after another one has
 * found it within the limit.
 *
 * The receive rules and the send rules are evaluated more than once for a
 * packet of a VLAN interface or of an IP tunnel interface
 * (@kconfig{CONFIG_NET_L2_IPIP}): for the interface below it, which is the
 * Ethernet interface of a VLAN, and for the VLAN or tunnel interfaces on top
 * of that interface. The IPv4 and IPv6 rules are evaluated for a packet that
 * is received from a tunnel and then for the packet inside it. A rate limit
 * condition in these rule lists counts the packet each time. To count it
 * once, put an NPF_IFACE_MATCH() condition in front of the rate limit
 * condition.
 *
 * A packet that the IP stack reassembles from fragments is evaluated more
 * than once by the IPv4 or IPv6 rules: for each fragment and then for the
 * reassembled packet as well. A rate limit condition in these rule lists
 * counts all of them. With an NPF_IP_FRAGMENT_UNMATCH() condition in front
 * of it, it counts each packet once, whether it was fragmented or not. With
 * an NPF_IP_REASSEMBLED_UNMATCH() condition in front of it, it counts each
 * fragment like a packet and not the reassembled packet as well. The receive
 * rules are evaluated for the fragments only and the local-in rules for the
 * reassembled packet only.
 *
 * The arguments have to be integer constant expressions that are greater than
 * zero.
 *
 * @param _name Name of the condition
 * @param _rate Number of packets per unit of time
 * @param _unit Unit of time in seconds, for example 1 for a rate per second
 *              and 60 for a rate per minute
 * @param _burst Number of packets that can exceed the rate, which also is the
 *               number of packets that are within the limit after a time
 *               without packets. It has to be at least the number of packets
 *               per tick.
 */
#define NPF_RATE_LIMIT(_name, _rate, _unit, _burst)                                                \
	Z_NPF_RATE_LIMIT(_name, _rate, _unit, _burst, npf_rate_limit_match, "rate limit",          \
			 NPF_TEST_TYPE_RATE_LIMIT)

/**
 * @brief Statically define a "rate over limit" packet filter condition
 *
 * This tests if the packet is over the limit of @p _rate packets per
 * @p _unit seconds, with a burst of up to @p _burst packets. It is the
 * opposite of NPF_RATE_LIMIT(), whose description applies to this condition
 * as well.
 *
 * Example:
 *
 * @code{.c}
 *
 *     static NPF_ICMPV4_TYPE_MATCH(is_echo_request, NET_ICMPV4_ECHO_REQUEST);
 *     static NPF_RATE_LIMIT_OVER(over_ping_limit, 10, 1, 5);
 *
 *     static NPF_RULE(drop_ping_flood, NET_DROP, is_echo_request, over_ping_limit);
 *
 *     void install_my_filter(void)
 *     {
 *         npf_append_local_in_recv_rule(&drop_ping_flood);
 *         npf_append_local_in_recv_rule(&npf_default_ok);
 *     }
 *
 * @endcode
 *
 * The above would answer 10 IPv4 ping requests per second, with a burst of up
 * to 5 requests, and accept all other packets.
 *
 * @param _name Name of the condition
 * @param _rate Number of packets per unit of time
 * @param _unit Unit of time in seconds
 * @param _burst Number of packets that can exceed the rate, at least the
 *               number of packets per tick
 */
#define NPF_RATE_LIMIT_OVER(_name, _rate, _unit, _burst)                                           \
	Z_NPF_RATE_LIMIT(_name, _rate, _unit, _burst, npf_rate_limit_over, "rate over",            \
			 NPF_TEST_TYPE_RATE_LIMIT_OVER)

/** @} */

/**
 * @defgroup npf_eth_cond Ethernet Filter Conditions
 * @ingroup net_pkt_filter
 *
 * These conditions read the Ethernet header of a received frame. Only the
 * packets of an interface whose L2 sets @ref NET_L2_ETHERNET_FRAMES have that
 * header: an Ethernet interface, a VLAN or bridge interface on top of one, or
 * another interface that declares the same framing. For the packets of any
 * other interface, such as the loopback, PPP or OpenThread one, neither the
 * match nor the unmatch variant of a condition is true.
 *
 * The send rules are applied to most packets before the Ethernet L2 builds
 * their header. Only the frame of a raw packet socket and a frame that a
 * bridge forwards have it already. For any other packet the conditions use
 * what the L2 will write into the header: the type of the packet, a VLAN
 * header if the packet is tagged, its link layer source address, and the
 * destination that the L2 maps a multicast or a broadcast packet to or that
 * the packet already has. An IPv4 unicast packet gets its destination from
 * ARP only after the send rules, so with ARP enabled neither variant of a
 * destination condition is true for it, and neither variant of any condition is true for
 * a packet without a type, which the L2 does not send.
 *
 * @since 3.0
 * @version 0.8.0
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct npf_test_eth_addr {
	struct npf_test test;
	unsigned int nb_addresses;
	struct net_eth_addr *addresses;
	struct net_eth_addr mask;
};

extern npf_test_fn_t npf_eth_src_addr_match;
extern npf_test_fn_t npf_eth_src_addr_unmatch;
extern npf_test_fn_t npf_eth_dst_addr_match;
extern npf_test_fn_t npf_eth_dst_addr_unmatch;

/* Store in the packet what the Ethernet conditions of the send rules need
 * from the interface and VLAN state. Those lookups take a mutex, so they
 * cannot be done while the rules are applied with the rule list lock held.
 */
void npf_eth_send_prepare(struct net_pkt *pkt);

/** @endcond */

/**
 * @brief Statically define a "source address match" packet filter condition
 *
 * This tests if the packet source address matches any of the Ethernet
 * addresses contained in the provided set.
 *
 * @param _name Name of the condition
 * @param _addr_array Array of <tt>struct net_eth_addr</tt> items to test against
 */
#define NPF_ETH_SRC_ADDR_MATCH(_name, _addr_array)			\
	struct npf_test_eth_addr _name = {				\
		.addresses = (_addr_array),				\
		.nb_addresses = ARRAY_SIZE(_addr_array),		\
		.test.fn = npf_eth_src_addr_match,			\
		.mask.addr = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },	\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "eth src",			\
			    .test.type = NPF_TEST_TYPE_ETH_SRC_ADDR_MATCH,)) \
	}

/**
 * @brief Statically define a "source address unmatch" packet filter condition
 *
 * This tests if the packet source address matches none of the Ethernet
 * addresses contained in the provided set.
 *
 * @param _name Name of the condition
 * @param _addr_array Array of <tt>struct net_eth_addr</tt> items to test against
 */
#define NPF_ETH_SRC_ADDR_UNMATCH(_name, _addr_array)			\
	struct npf_test_eth_addr _name = {				\
		.addresses = (_addr_array),				\
		.nb_addresses = ARRAY_SIZE(_addr_array),		\
		.test.fn = npf_eth_src_addr_unmatch,			\
		.mask.addr = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },	\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "!eth src",			\
			    .test.type = NPF_TEST_TYPE_ETH_SRC_ADDR_UNMATCH,)) \
	}

/**
 * @brief Statically define a "destination address match" packet filter condition
 *
 * This tests if the packet destination address matches any of the Ethernet
 * addresses contained in the provided set.
 *
 * @param _name Name of the condition
 * @param _addr_array Array of <tt>struct net_eth_addr</tt> items to test against
 */
#define NPF_ETH_DST_ADDR_MATCH(_name, _addr_array)			\
	struct npf_test_eth_addr _name = {				\
		.addresses = (_addr_array),				\
		.nb_addresses = ARRAY_SIZE(_addr_array),		\
		.test.fn = npf_eth_dst_addr_match,			\
		.mask.addr = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },	\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "eth dst",			\
			    .test.type = NPF_TEST_TYPE_ETH_DST_ADDR_MATCH,)) \
	}

/**
 * @brief Statically define a "destination address unmatch" packet filter condition
 *
 * This tests if the packet destination address matches none of the Ethernet
 * addresses contained in the provided set.
 *
 * @param _name Name of the condition
 * @param _addr_array Array of <tt>struct net_eth_addr</tt> items to test against
 */
#define NPF_ETH_DST_ADDR_UNMATCH(_name, _addr_array)			\
	struct npf_test_eth_addr _name = {				\
		.addresses = (_addr_array),				\
		.nb_addresses = ARRAY_SIZE(_addr_array),		\
		.test.fn = npf_eth_dst_addr_unmatch,			\
		.mask.addr = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },	\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "!eth dst",			\
			    .test.type = NPF_TEST_TYPE_ETH_DST_ADDR_UNMATCH,)) \
	}

/**
 * @brief Statically define a "source address match with mask" packet filter condition
 *
 * This tests if the packet source address matches any of the Ethernet
 * addresses contained in the provided set after applying specified mask.
 *
 * @param _name Name of the condition
 * @param _addr_array Array of <tt>struct net_eth_addr</tt> items to test against
 * @param ... up to 6 mask bytes
 */
#define NPF_ETH_SRC_ADDR_MASK_MATCH(_name, _addr_array, ...)		\
	struct npf_test_eth_addr _name = {				\
		.addresses = (_addr_array),				\
		.nb_addresses = ARRAY_SIZE(_addr_array),		\
		.mask.addr = { __VA_ARGS__ },				\
		.test.fn = npf_eth_src_addr_match,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "eth src mask",		\
			    .test.type = NPF_TEST_TYPE_ETH_SRC_ADDR_MASK_MATCH,)) \
	}

/**
 * @brief Statically define a "destination address match with mask" packet filter condition
 *
 * This tests if the packet destination address matches any of the Ethernet
 * addresses contained in the provided set after applying specified mask.
 *
 * @param _name Name of the condition
 * @param _addr_array Array of <tt>struct net_eth_addr</tt> items to test against
 * @param ... up to 6 mask bytes
 */
#define NPF_ETH_DST_ADDR_MASK_MATCH(_name, _addr_array, ...)		\
	struct npf_test_eth_addr _name = {				\
		.addresses = (_addr_array),				\
		.nb_addresses = ARRAY_SIZE(_addr_array),		\
		.mask.addr = { __VA_ARGS__ },				\
		.test.fn = npf_eth_dst_addr_match,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "eth dst mask",		\
			    .test.type = NPF_TEST_TYPE_ETH_DST_ADDR_MASK_MATCH,)) \
	}

/** @cond INTERNAL_HIDDEN */

struct npf_test_eth_type {
	struct npf_test test;
	uint16_t type;			/* type in network order */
};

extern npf_test_fn_t npf_eth_type_match;
extern npf_test_fn_t npf_eth_type_unmatch;
extern npf_test_fn_t npf_eth_vlan_type_match;
extern npf_test_fn_t npf_eth_vlan_type_unmatch;

/** @endcond */

/**
 * @brief Statically define an "Ethernet type match" packet filter condition
 *
 * @param _name Name of the condition
 * @param _type Ethernet type to match
 */
#define NPF_ETH_TYPE_MATCH(_name, _type)				\
	struct npf_test_eth_type _name = {				\
		.type = net_htons(_type),				\
		.test.fn = npf_eth_type_match,				\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "eth type",			\
			    .test.type = NPF_TEST_TYPE_ETH_TYPE_MATCH,)) \
	}

/**
 * @brief Statically define an "Ethernet type unmatch" packet filter condition
 *
 * @param _name Name of the condition
 * @param _type Ethernet type to exclude
 */
#define NPF_ETH_TYPE_UNMATCH(_name, _type)				\
	struct npf_test_eth_type _name = {				\
		.type = net_htons(_type),				\
		.test.fn = npf_eth_type_unmatch,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "!eth type",			\
			    .test.type = NPF_TEST_TYPE_ETH_TYPE_UNMATCH,)) \
	}

/**
 * @brief Statically define an "Ethernet VLAN header type match" packet
 *        filter condition.
 *
 * @param _name Name of the condition
 * @param _type Ethernet VLAN header type to match
 */
#define NPF_ETH_VLAN_TYPE_MATCH(_name, _type)				\
	struct npf_test_eth_type _name = {				\
		.type = net_htons(_type),				\
		.test.fn = npf_eth_vlan_type_match,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "eth vlan type",		\
			    .test.type = NPF_TEST_TYPE_ETH_VLAN_TYPE_MATCH,)) \
	}

/**
 * @brief Statically define an "Ethernet VLAN header type unmatch" packet
 *        filter condition.
 *
 * @param _name Name of the condition
 * @param _type Ethernet VLAN header type to exclude
 */
#define NPF_ETH_VLAN_TYPE_UNMATCH(_name, _type)				\
	struct npf_test_eth_type _name = {				\
		.type = net_htons(_type),				\
		.test.fn = npf_eth_vlan_type_unmatch,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "!eth vlan type",		\
			    .test.type = NPF_TEST_TYPE_ETH_VLAN_TYPE_UNMATCH,)) \
	}

/** @} */

/**
 * @defgroup npf_ip_cond IP Filter Conditions
 * @ingroup net_pkt_filter
 * @since 3.5
 * @version 0.8.0
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct npf_test_ip {
	struct npf_test test;
	uint8_t addr_family;
	void *ipaddr;
	uint32_t ipaddr_num;
};

extern npf_test_fn_t npf_ip_src_addr_match;
extern npf_test_fn_t npf_ip_src_addr_unmatch;

/** @endcond */

/**
 * @brief Statically define a "ip address allowlist" packet filter condition
 *
 * This tests if the packet source ip address matches any of the ip
 * addresses contained in the provided set.
 *
 * The set holds addresses of one address family. A packet of another address
 * family matches none of them, so the condition is false for it.
 *
 * @param _name Name of the condition
 * @param _ip_addr_array Array of <tt>struct net_in_addr</tt> or
 * <tt>struct net_in6_addr</tt> items to test against
 * @param _ip_addr_num number of IP addresses in the array
 * @param _af Addresses family type (NET_AF_INET / NET_AF_INET6) in the array
 */
#define NPF_IP_SRC_ADDR_ALLOWLIST(_name, _ip_addr_array, _ip_addr_num, _af) \
	struct npf_test_ip _name = {					\
		.addr_family = _af,					\
		.ipaddr = (_ip_addr_array),				\
		.ipaddr_num = _ip_addr_num,				\
		.test.fn = npf_ip_src_addr_match,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "ip src allow",		\
			    .test.type = NPF_TEST_TYPE_IP_SRC_ADDR_ALLOWLIST,)) \
	}

/**
 * @brief Statically define a "ip address blocklist" packet filter condition
 *
 * This tests if the packet source ip address matches none of the ip
 * addresses contained in the provided set.
 *
 * The set holds addresses of one address family. A packet of another address
 * family matches none of them, so the condition is true for it.
 *
 * @param _name Name of the condition
 * @param _ip_addr_array Array of <tt>struct net_in_addr</tt> or
 * <tt>struct net_in6_addr</tt> items to test against
 * @param _ip_addr_num number of IP addresses in the array
 * @param _af Addresses family type (NET_AF_INET / NET_AF_INET6) in the array
 */
#define NPF_IP_SRC_ADDR_BLOCKLIST(_name, _ip_addr_array, _ip_addr_num, _af) \
	struct npf_test_ip _name = {					\
		.addr_family = _af,					\
		.ipaddr = (_ip_addr_array),				\
		.ipaddr_num = _ip_addr_num,				\
		.test.fn = npf_ip_src_addr_unmatch,			\
		IF_ENABLED(NPF_TEST_ENABLE_NAME,			\
			   (.test.name = "ip src block",		\
			    .test.type = NPF_TEST_TYPE_IP_SRC_ADDR_BLOCKLIST,)) \
	}

/** @cond INTERNAL_HIDDEN */

struct npf_test_ip_reassembled {
	struct npf_test test;
};

extern npf_test_fn_t npf_ip_reassembled_match;
extern npf_test_fn_t npf_ip_reassembled_unmatch;

/** @endcond */

/**
 * @brief Statically define an "IP reassembled match" packet filter condition
 *
 * This tests if the packet is one that the IP stack has reassembled from the
 * fragments it received. It is meant for the IPv4 and IPv6 rules, which are
 * evaluated for each fragment of such a packet, for which this condition is
 * false, and then for the reassembled packet as well.
 *
 * The receive rules are evaluated for the fragments only and the local-in
 * rules for the reassembled packet only. The condition is always false if
 * neither @kconfig{CONFIG_NET_IPV4_FRAGMENT} nor
 * @kconfig{CONFIG_NET_IPV6_FRAGMENT} is enabled.
 *
 * @param _name Name of the condition
 */
#define NPF_IP_REASSEMBLED_MATCH(_name)                                                            \
	struct npf_test_ip_reassembled _name = {                                                   \
		.test.fn = npf_ip_reassembled_match,                                               \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "ip reassembled",                                         \
			    .test.type = NPF_TEST_TYPE_IP_REASSEMBLED_MATCH,))                     \
	}

/**
 * @brief Statically define an "IP reassembled unmatch" packet filter condition
 *
 * This tests if the packet is not one that the IP stack has reassembled from
 * the fragments it received. It is the opposite of NPF_IP_REASSEMBLED_MATCH(),
 * whose description applies to this condition as well.
 *
 * @param _name Name of the condition
 */
#define NPF_IP_REASSEMBLED_UNMATCH(_name)                                                          \
	struct npf_test_ip_reassembled _name = {                                                   \
		.test.fn = npf_ip_reassembled_unmatch,                                             \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "!ip reassembled",                                        \
			    .test.type = NPF_TEST_TYPE_IP_REASSEMBLED_UNMATCH,))                   \
	}

/** @cond INTERNAL_HIDDEN */

struct npf_test_ip_fragment {
	struct npf_test test;
};

extern npf_test_fn_t npf_ip_fragment_match;
extern npf_test_fn_t npf_ip_fragment_unmatch;

/** @endcond */

/**
 * @brief Statically define an "IP fragment match" packet filter condition
 *
 * This tests if the packet is a fragment of an IP packet: an IPv4 packet with
 * the more fragments flag or with a fragment offset, or an IPv6 packet with a
 * fragment header, also behind other extension headers. It is meant for the
 * IPv4 and IPv6 rules, which are evaluated for each fragment of a packet and
 * then for the packet that the IP stack has reassembled from them. The
 * condition is false for the reassembled packet, as it is for a packet that
 * was received in one piece.
 *
 * The local-in rules are evaluated for the reassembled packet only, so the
 * condition is always false there. It looks at the headers of the packet and
 * does not depend on @kconfig{CONFIG_NET_IPV4_FRAGMENT} or
 * @kconfig{CONFIG_NET_IPV6_FRAGMENT}.
 *
 * @param _name Name of the condition
 */
#define NPF_IP_FRAGMENT_MATCH(_name)                                                               \
	struct npf_test_ip_fragment _name = {                                                      \
		.test.fn = npf_ip_fragment_match,                                                  \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "ip fragment",                                            \
			    .test.type = NPF_TEST_TYPE_IP_FRAGMENT_MATCH,))                        \
	}

/**
 * @brief Statically define an "IP fragment unmatch" packet filter condition
 *
 * This tests if the packet is not a fragment of an IP packet. It is the
 * opposite of NPF_IP_FRAGMENT_MATCH(), whose description applies to this
 * condition as well. In the IPv4 and IPv6 rules it is true for the packets
 * that were received in one piece and for the reassembled ones, so that a
 * rule with it gets each packet once, whether it was fragmented or not.
 *
 * @param _name Name of the condition
 */
#define NPF_IP_FRAGMENT_UNMATCH(_name)                                                             \
	struct npf_test_ip_fragment _name = {                                                      \
		.test.fn = npf_ip_fragment_unmatch,                                                \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "!ip fragment",                                           \
			    .test.type = NPF_TEST_TYPE_IP_FRAGMENT_UNMATCH,))                      \
	}

/** @} */

/**
 * @defgroup npf_udp_cond UDP Filter Conditions
 * @ingroup net_pkt_filter
 * @since 4.6
 * @version 0.1.0
 *
 * These conditions are for the rules of @ref npf_local_in_recv_rules. They
 * rely on what the IP input stores in a packet while it processes the IP
 * headers, so their result is not defined in the other rule lists.
 *
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct npf_test_port {
	struct npf_test test;
	uint16_t port; /* port in network order */
	uint8_t proto;
};

extern npf_test_fn_t npf_src_port_match;
extern npf_test_fn_t npf_dst_port_match;

/** @endcond */

/**
 * @brief Statically define a "UDP source port match" packet filter condition
 *
 * This tests if the packet is a UDP datagram with the given source port.
 *
 * @param _name Name of the condition
 * @param _port Source port to match
 */
#define NPF_UDP_SRC_PORT_MATCH(_name, _port)                                                       \
	struct npf_test_port _name = {                                                             \
		.proto = NET_IPPROTO_UDP,                                                          \
		.port = net_htons(_port),                                                          \
		.test.fn = npf_src_port_match,                                                     \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "udp src port",                                           \
			    .test.type = NPF_TEST_TYPE_UDP_SRC_PORT_MATCH,))                       \
	}

/**
 * @brief Statically define a "UDP destination port match" packet filter condition
 *
 * This tests if the packet is a UDP datagram with the given destination port.
 *
 * @param _name Name of the condition
 * @param _port Destination port to match
 */
#define NPF_UDP_DST_PORT_MATCH(_name, _port)                                                       \
	struct npf_test_port _name = {                                                             \
		.proto = NET_IPPROTO_UDP,                                                          \
		.port = net_htons(_port),                                                          \
		.test.fn = npf_dst_port_match,                                                     \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "udp dst port",                                           \
			    .test.type = NPF_TEST_TYPE_UDP_DST_PORT_MATCH,))                       \
	}

/** @} */

/**
 * @defgroup npf_tcp_cond TCP Filter Conditions
 * @ingroup net_pkt_filter
 * @since 4.6
 * @version 0.1.0
 *
 * These conditions are for the rules of @ref npf_local_in_recv_rules. They
 * rely on what the IP input stores in a packet while it processes the IP
 * headers, so their result is not defined in the other rule lists.
 *
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct npf_test_tcp_flags {
	struct npf_test test;
	uint8_t mask;
	uint8_t flags;
};

extern npf_test_fn_t npf_tcp_flags_match;

/** @endcond */

/**
 * @brief Statically define a "TCP source port match" packet filter condition
 *
 * This tests if the packet is a TCP segment with the given source port.
 *
 * @param _name Name of the condition
 * @param _port Source port to match
 */
#define NPF_TCP_SRC_PORT_MATCH(_name, _port)                                                       \
	struct npf_test_port _name = {                                                             \
		.proto = NET_IPPROTO_TCP,                                                          \
		.port = net_htons(_port),                                                          \
		.test.fn = npf_src_port_match,                                                     \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "tcp src port",                                           \
			    .test.type = NPF_TEST_TYPE_TCP_SRC_PORT_MATCH,))                       \
	}

/**
 * @brief Statically define a "TCP destination port match" packet filter condition
 *
 * This tests if the packet is a TCP segment with the given destination port.
 *
 * @param _name Name of the condition
 * @param _port Destination port to match
 */
#define NPF_TCP_DST_PORT_MATCH(_name, _port)                                                       \
	struct npf_test_port _name = {                                                             \
		.proto = NET_IPPROTO_TCP,                                                          \
		.port = net_htons(_port),                                                          \
		.test.fn = npf_dst_port_match,                                                     \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "tcp dst port",                                           \
			    .test.type = NPF_TEST_TYPE_TCP_DST_PORT_MATCH,))                       \
	}

/**
 * @name TCP header flags
 *
 * Flags for the mask and the flags of NPF_TCP_FLAGS_MATCH().
 *
 * @{
 */
#define NPF_TCP_FLAG_FIN BIT(0) /**< No more data from the sender */
#define NPF_TCP_FLAG_SYN BIT(1) /**< Synchronize the sequence numbers */
#define NPF_TCP_FLAG_RST BIT(2) /**< Reset the connection */
#define NPF_TCP_FLAG_PSH BIT(3) /**< Push the data to the application */
#define NPF_TCP_FLAG_ACK BIT(4) /**< The acknowledgment number is valid */
#define NPF_TCP_FLAG_URG BIT(5) /**< The urgent pointer is valid */
#define NPF_TCP_FLAG_ECE BIT(6) /**< Explicit congestion notification echo */
#define NPF_TCP_FLAG_CWR BIT(7) /**< Congestion window reduced */
/** @} */

/**
 * @brief Statically define a "TCP flags match" packet filter condition
 *
 * This tests if the packet is a TCP segment in which, of the flags in
 * @p _mask, exactly the ones in @p _flags are set. The flags that are not in
 * @p _mask are not tested.
 *
 * For example, the mask <tt>NPF_TCP_FLAG_SYN | NPF_TCP_FLAG_ACK</tt> with the
 * flags <tt>NPF_TCP_FLAG_SYN</tt> matches the segment that requests a
 * connection, but neither the answer to it nor any later segment.
 *
 * @param _name Name of the condition
 * @param _mask Flags to test, a combination of the NPF_TCP_FLAG values
 * @param _flags Flags that have to be set, the other flags of @p _mask have
 *               to be clear. A flag that is not in @p _mask is a build error.
 */
#define NPF_TCP_FLAGS_MATCH(_name, _mask, _flags)                                                  \
	struct npf_test_tcp_flags _name = {                                                        \
		.mask = (_mask),                                                                   \
		.flags = (_flags) + ZERO_OR_COMPILE_ERROR(((_flags) & ~(_mask)) == 0),             \
		.test.fn = npf_tcp_flags_match,                                                    \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "tcp flags",                                              \
			    .test.type = NPF_TEST_TYPE_TCP_FLAGS_MATCH,))                          \
	}

/** @} */

/**
 * @defgroup npf_icmp_cond ICMP Filter Conditions
 * @ingroup net_pkt_filter
 * @since 4.6
 * @version 0.1.0
 *
 * These conditions are for the rules of @ref npf_local_in_recv_rules. They
 * rely on what the IP input stores in a packet while it processes the IP
 * headers, so their result is not defined in the other rule lists.
 *
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct npf_test_icmp {
	struct npf_test test;
};

struct npf_test_icmp_type {
	struct npf_test test;
	uint8_t type;
};

extern npf_test_fn_t npf_icmpv4_match;
extern npf_test_fn_t npf_icmpv6_match;
extern npf_test_fn_t npf_icmpv4_type_match;
extern npf_test_fn_t npf_icmpv6_type_match;

/** @endcond */

/**
 * @brief Statically define an "ICMPv4 match" packet filter condition
 *
 * This tests if the packet is an ICMPv4 message of any type.
 *
 * @param _name Name of the condition
 */
#define NPF_ICMPV4_MATCH(_name)                                                                    \
	struct npf_test_icmp _name = {                                                             \
		.test.fn = npf_icmpv4_match,                                                       \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "icmpv4",                                                 \
			    .test.type = NPF_TEST_TYPE_ICMPV4_MATCH,))                             \
	}

/**
 * @brief Statically define an "ICMPv6 match" packet filter condition
 *
 * This tests if the packet is an ICMPv6 message of any type.
 *
 * @param _name Name of the condition
 */
#define NPF_ICMPV6_MATCH(_name)                                                                    \
	struct npf_test_icmp _name = {                                                             \
		.test.fn = npf_icmpv6_match,                                                       \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "icmpv6",                                                 \
			    .test.type = NPF_TEST_TYPE_ICMPV6_MATCH,))                             \
	}

/**
 * @brief Statically define an "ICMPv4 type match" packet filter condition
 *
 * This tests if the packet is an ICMPv4 message of the given type.
 *
 * @param _name Name of the condition
 * @param _type ICMPv4 message type to match, for example
 *              @ref NET_ICMPV4_ECHO_REQUEST
 */
#define NPF_ICMPV4_TYPE_MATCH(_name, _type)                                                        \
	struct npf_test_icmp_type _name = {                                                        \
		.type = (_type),                                                                   \
		.test.fn = npf_icmpv4_type_match,                                                  \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "icmpv4 type",                                            \
			    .test.type = NPF_TEST_TYPE_ICMPV4_TYPE_MATCH,))                        \
	}

/**
 * @brief Statically define an "ICMPv6 type match" packet filter condition
 *
 * This tests if the packet is an ICMPv6 message of the given type.
 *
 * @param _name Name of the condition
 * @param _type ICMPv6 message type to match, for example
 *              @ref NET_ICMPV6_ECHO_REQUEST
 */
#define NPF_ICMPV6_TYPE_MATCH(_name, _type)                                                        \
	struct npf_test_icmp_type _name = {                                                        \
		.type = (_type),                                                                   \
		.test.fn = npf_icmpv6_type_match,                                                  \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "icmpv6 type",                                            \
			    .test.type = NPF_TEST_TYPE_ICMPV6_TYPE_MATCH,))                        \
	}

/** @} */

/**
 * @defgroup npf_igmp_cond IGMP Filter Conditions
 * @ingroup net_pkt_filter
 * @since 4.6
 * @version 0.1.0
 *
 * This condition is for the rules of @ref npf_local_in_recv_rules. It
 * relies on what the IP input stores in a packet while it processes the IP
 * headers, so its result is not defined in the other rule lists.
 *
 * @{
 */

/** @cond INTERNAL_HIDDEN */

struct npf_test_igmp {
	struct npf_test test;
};

extern npf_test_fn_t npf_igmp_match;

/** @endcond */

/**
 * @brief Statically define an "IGMP match" packet filter condition
 *
 * This tests if the packet is an IGMP message of any type.
 *
 * @param _name Name of the condition
 */
#define NPF_IGMP_MATCH(_name)                                                                      \
	struct npf_test_igmp _name = {                                                             \
		.test.fn = npf_igmp_match,                                                         \
		IF_ENABLED(NPF_TEST_ENABLE_NAME,                                                   \
			   (.test.name = "igmp",                                                   \
			    .test.type = NPF_TEST_TYPE_IGMP_MATCH,))                               \
	}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_NET_PKT_FILTER_H_ */
