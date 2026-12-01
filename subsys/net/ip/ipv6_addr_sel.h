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

#endif /* CONFIG_NET_IPV6_ADDR_SELECTION */

#endif /* __NET_IPV6_ADDR_SEL_H */
