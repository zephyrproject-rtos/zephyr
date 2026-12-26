/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 * @brief IPv6 default address selection, RFC 6724 as updated by RFC 10076.
 *
 * This is not to be included by the application.
 */

#ifndef __NET_IPV6_ADDR_SEL_H
#define __NET_IPV6_ADDR_SEL_H

#include <zephyr/types.h>
#include <zephyr/net/net_ip.h>

/* Address scopes, RFC 6724 ch 3.1 and RFC 4291 ch 2.7 */
#define NET_ADDR_SEL_SCOPE_INTERFACE_LOCAL 0x01
#define NET_ADDR_SEL_SCOPE_LINK_LOCAL      0x02
#define NET_ADDR_SEL_SCOPE_SITE_LOCAL      0x05
#define NET_ADDR_SEL_SCOPE_GLOBAL          0x0e

/* Policy of a known-local ULA prefix, RFC 10076 ch 3.3 rule 6 */
#define NET_ADDR_SEL_KNOWN_LOCAL_PRECEDENCE 45
#define NET_ADDR_SEL_KNOWN_LOCAL_LABEL      14

/* Sources of a known-local ULA prefix */
#define NET_ADDR_SEL_KNOWN_LOCAL_PIO  BIT(0)
#define NET_ADDR_SEL_KNOWN_LOCAL_RIO  BIT(1)
#define NET_ADDR_SEL_KNOWN_LOCAL_ADDR BIT(2)

struct net_if;

/**
 * @brief Callback used while iterating over the default policy table.
 *
 * @param prefix Prefix of the table row.
 * @param len Length of the prefix.
 * @param precedence Precedence of the row.
 * @param label Label of the row.
 * @param user_data A valid pointer to user data or NULL
 */
typedef void (*net_ipv6_addr_sel_policy_cb_t)(const struct net_in6_addr *prefix,
					      uint8_t len, uint8_t precedence,
					      uint8_t label, void *user_data);

/**
 * @brief Callback used while iterating over the known-local ULA prefixes.
 *
 * @param iface Interface the prefix was learned on.
 * @param prefix Known-local prefix.
 * @param len Length of the prefix.
 * @param sources NET_ADDR_SEL_KNOWN_LOCAL_* bits of the sources of the prefix.
 * @param user_data A valid pointer to user data or NULL
 */
typedef void (*net_ipv6_addr_sel_known_local_cb_t)(struct net_if *iface,
						   const struct net_in6_addr *prefix,
						   uint8_t len, uint8_t sources,
						   void *user_data);

#if defined(CONFIG_NET_IPV6_ADDR_SELECTION)

/**
 * @brief Look up an IPv6 address in the address selection policy table.
 *
 * @param addr Address to look up.
 * @param precedence Precedence(addr) is stored here, can be NULL.
 * @param label Label(addr) is stored here, can be NULL.
 */
void net_ipv6_addr_sel_policy(const struct net_in6_addr *addr,
			      uint8_t *precedence, uint8_t *label);

/**
 * @brief Look up an IPv4 address in the address selection policy table,
 * as its IPv4-mapped IPv6 address (RFC 6724 ch 3.2).
 *
 * @param addr Address to look up.
 * @param precedence Precedence(addr) is stored here, can be NULL.
 * @param label Label(addr) is stored here, can be NULL.
 */
void net_ipv4_addr_sel_policy(const struct net_in_addr *addr,
			      uint8_t *precedence, uint8_t *label);

/**
 * @brief Scope of an IPv6 address, RFC 6724 ch 3.1.
 *
 * @param addr Unicast or multicast IPv6 address.
 *
 * @return Scope value, unicast scopes mapped to the multicast ones.
 */
uint8_t net_ipv6_addr_sel_scope(const struct net_in6_addr *addr);

/**
 * @brief Scope of an IPv4 address, RFC 6724 ch 3.2.
 *
 * @param addr IPv4 address.
 *
 * @return Scope value in the same space as net_ipv6_addr_sel_scope().
 */
uint8_t net_ipv4_addr_sel_scope(const struct net_in_addr *addr);

/**
 * @brief Length of the longest common prefix of two addresses.
 *
 * @param a First address.
 * @param b Second address.
 * @param max_bits Upper limit of the result, at most 8 times the
 *        address size in bytes.
 *
 * @return Number of leading bits that are the same, at most max_bits.
 */
uint8_t net_addr_sel_common_prefix_len(const uint8_t *a, const uint8_t *b,
				       uint8_t max_bits);

/**
 * @brief Go through the rows of the default policy table. The known-local
 * ULA prefixes are not part of it, see net_ipv6_addr_sel_known_local_foreach().
 *
 * @param cb Callback called for each row.
 * @param user_data User supplied data passed to the callback.
 */
void net_ipv6_addr_sel_policy_foreach(net_ipv6_addr_sel_policy_cb_t cb, void *user_data);

#else /* CONFIG_NET_IPV6_ADDR_SELECTION */

static inline void net_ipv6_addr_sel_policy(const struct net_in6_addr *addr,
					    uint8_t *precedence, uint8_t *label)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(precedence);
	ARG_UNUSED(label);
}

static inline void net_ipv4_addr_sel_policy(const struct net_in_addr *addr,
					    uint8_t *precedence, uint8_t *label)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(precedence);
	ARG_UNUSED(label);
}

static inline uint8_t net_ipv6_addr_sel_scope(const struct net_in6_addr *addr)
{
	ARG_UNUSED(addr);

	return NET_ADDR_SEL_SCOPE_GLOBAL;
}

static inline uint8_t net_ipv4_addr_sel_scope(const struct net_in_addr *addr)
{
	ARG_UNUSED(addr);

	return NET_ADDR_SEL_SCOPE_GLOBAL;
}

static inline uint8_t net_addr_sel_common_prefix_len(const uint8_t *a,
						     const uint8_t *b,
						     uint8_t max_bits)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(max_bits);

	return 0U;
}

static inline void net_ipv6_addr_sel_policy_foreach(net_ipv6_addr_sel_policy_cb_t cb,
						    void *user_data)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(user_data);
}

#endif /* CONFIG_NET_IPV6_ADDR_SELECTION */

#if defined(CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL)

/**
 * @brief Update the known-local ULA prefixes from a PIO.
 *
 * @param iface Interface the Router Advertisement was received on.
 * @param prefix Prefix of the PIO.
 * @param prefix_len Prefix length of the PIO.
 * @param lifetime Valid lifetime of the PIO in seconds.
 * @param is_snac True if the SNAC Router flag of the Router Advertisement
 *        is set.
 */
void net_ipv6_addr_sel_known_local_pio(struct net_if *iface,
				       const struct net_in6_addr *prefix,
				       uint8_t prefix_len, uint32_t lifetime,
				       bool is_snac);

/**
 * @brief Update the known-local ULA prefixes from an RIO.
 *
 * @param iface Interface the Router Advertisement was received on.
 * @param router Router that sent the Router Advertisement.
 * @param prefix Prefix of the RIO.
 * @param prefix_len Prefix length of the RIO.
 * @param lifetime Route lifetime of the RIO in seconds.
 * @param is_snac True if the SNAC Router flag of the Router Advertisement
 *        is set.
 */
void net_ipv6_addr_sel_known_local_rio(struct net_if *iface,
				       const struct net_in6_addr *router,
				       const struct net_in6_addr *prefix,
				       uint8_t prefix_len, uint32_t lifetime,
				       bool is_snac);

/**
 * @brief Forget what the Router Advertisements received on the interface have
 * told about the known-local ULA prefixes.
 *
 * @param iface Network interface.
 */
void net_ipv6_addr_sel_known_local_clear(struct net_if *iface);

/**
 * @brief Update the known-local ULA prefixes of the interface addresses
 * after the addresses of the interface have changed.
 *
 * @param iface Network interface.
 */
void net_ipv6_addr_sel_known_local_sync(struct net_if *iface);

/**
 * @brief Go through all the known-local ULA prefixes.
 *
 * @param cb Callback called for each prefix.
 * @param user_data User supplied data passed to the callback.
 *
 * @return Number of prefixes passed to the callback.
 */
int net_ipv6_addr_sel_known_local_foreach(net_ipv6_addr_sel_known_local_cb_t cb,
					  void *user_data);

#else /* CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL */

static inline void net_ipv6_addr_sel_known_local_pio(struct net_if *iface,
						     const struct net_in6_addr *prefix,
						     uint8_t prefix_len, uint32_t lifetime,
						     bool is_snac)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(prefix);
	ARG_UNUSED(prefix_len);
	ARG_UNUSED(lifetime);
	ARG_UNUSED(is_snac);
}

static inline void net_ipv6_addr_sel_known_local_rio(struct net_if *iface,
						     const struct net_in6_addr *router,
						     const struct net_in6_addr *prefix,
						     uint8_t prefix_len, uint32_t lifetime,
						     bool is_snac)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(router);
	ARG_UNUSED(prefix);
	ARG_UNUSED(prefix_len);
	ARG_UNUSED(lifetime);
	ARG_UNUSED(is_snac);
}

static inline void net_ipv6_addr_sel_known_local_clear(struct net_if *iface)
{
	ARG_UNUSED(iface);
}

static inline void net_ipv6_addr_sel_known_local_sync(struct net_if *iface)
{
	ARG_UNUSED(iface);
}

static inline int net_ipv6_addr_sel_known_local_foreach(
	net_ipv6_addr_sel_known_local_cb_t cb, void *user_data)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(user_data);

	return 0;
}

#endif /* CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL */

#if defined(CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP)

/**
 * @brief Remember or forget a prefix advertised by a router.
 *
 * @param iface Interface the Router Advertisement was received on.
 * @param router Router that sent the Router Advertisement.
 * @param prefix Prefix of the PIO.
 * @param prefix_len Prefix length of the PIO.
 * @param lifetime Valid lifetime of the PIO in seconds.
 */
void net_ipv6_addr_sel_router_prefix_update(struct net_if *iface,
					    const struct net_in6_addr *router,
					    const struct net_in6_addr *prefix,
					    uint8_t prefix_len, uint32_t lifetime);

/**
 * @brief Find out which routers advertised the prefix of an address.
 *
 * @param iface Interface of the address.
 * @param addr Address.
 * @param nexthop_iface Interface of the next hop.
 * @param nexthop Address of the next hop.
 * @param by_nexthop Set to true if the next hop advertised a prefix of the
 *        address, to false otherwise.
 * @param by_other Set to true if another router advertised a prefix of the
 *        address, to false otherwise.
 */
void net_ipv6_addr_sel_router_prefix_match(struct net_if *iface,
					   const struct net_in6_addr *addr,
					   struct net_if *nexthop_iface,
					   const struct net_in6_addr *nexthop,
					   bool *by_nexthop, bool *by_other);

/**
 * @brief Tell that a router is no longer a default router.
 *
 * Its prefixes are still used, but they are the first ones to be replaced
 * when the table of advertised prefixes is full.
 *
 * @param iface Interface of the router.
 * @param router Address of the router.
 */
void net_ipv6_addr_sel_router_removed(struct net_if *iface,
				      const struct net_in6_addr *router);

/**
 * @brief Forget the prefixes advertised by the routers of an interface.
 *
 * @param iface Network interface.
 */
void net_ipv6_addr_sel_router_prefix_clear(struct net_if *iface);

#else /* CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP */

static inline void net_ipv6_addr_sel_router_prefix_update(struct net_if *iface,
							  const struct net_in6_addr *router,
							  const struct net_in6_addr *prefix,
							  uint8_t prefix_len,
							  uint32_t lifetime)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(router);
	ARG_UNUSED(prefix);
	ARG_UNUSED(prefix_len);
	ARG_UNUSED(lifetime);
}

static inline void net_ipv6_addr_sel_router_prefix_match(struct net_if *iface,
							 const struct net_in6_addr *addr,
							 struct net_if *nexthop_iface,
							 const struct net_in6_addr *nexthop,
							 bool *by_nexthop, bool *by_other)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(addr);
	ARG_UNUSED(nexthop_iface);
	ARG_UNUSED(nexthop);

	*by_nexthop = false;
	*by_other = false;
}

static inline void net_ipv6_addr_sel_router_removed(struct net_if *iface,
						    const struct net_in6_addr *router)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(router);
}

static inline void net_ipv6_addr_sel_router_prefix_clear(struct net_if *iface)
{
	ARG_UNUSED(iface);
}

#endif /* CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP */

#endif /* __NET_IPV6_ADDR_SEL_H */
