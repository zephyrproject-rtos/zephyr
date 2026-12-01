/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* IPv6 default address selection policy, RFC 6724 as updated by RFC 10076 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_ipv6_addr_sel, CONFIG_NET_IPV6_LOG_LEVEL);

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_ip.h>

#include "ipv6_addr_sel.h"

struct addr_sel_policy {
	uint8_t prefix[NET_IPV6_ADDR_SIZE];
	uint8_t len;
	uint8_t precedence;
	uint8_t label;
};

/* Default policy table, RFC 6724 ch 2.1 with the values of RFC 10076
 * ch 3.1 Table 1. The known-local ULA row of Table 1 is not a fixed prefix,
 * it is added in a later lookup step.
 */
static const struct addr_sel_policy policy_table[] = {
	/* ::1/128 */
	{ .prefix = { [15] = 0x01 }, .len = 128, .precedence = 50, .label = 0 },
	/* ::/0 */
	{ .prefix = { 0 }, .len = 0, .precedence = 40, .label = 1 },
	/* fc00::/7 */
	{ .prefix = { 0xfc }, .len = 7, .precedence = 30, .label = 13 },
	/* ::ffff:0:0/96 */
	{ .prefix = { [10] = 0xff, [11] = 0xff }, .len = 96, .precedence = 20, .label = 4 },
	/* 2002::/16 */
	{ .prefix = { 0x20, 0x02 }, .len = 16, .precedence = 5, .label = 2 },
	/* 2001::/32 */
	{ .prefix = { 0x20, 0x01 }, .len = 32, .precedence = 5, .label = 5 },
	/* ::/96 */
	{ .prefix = { 0 }, .len = 96, .precedence = 1, .label = 3 },
	/* fec0::/10 */
	{ .prefix = { 0xfe, 0xc0 }, .len = 10, .precedence = 1, .label = 11 },
	/* 3ffe::/16 */
	{ .prefix = { 0x3f, 0xfe }, .len = 16, .precedence = 1, .label = 12 },
};

void net_ipv6_addr_sel_policy(const struct net_in6_addr *addr,
			      uint8_t *precedence, uint8_t *label)
{
	const struct addr_sel_policy *best = NULL;

	ARRAY_FOR_EACH_PTR(policy_table, entry) {
		if (best != NULL && entry->len <= best->len) {
			continue;
		}

		if (net_ipv6_is_prefix(addr->s6_addr, entry->prefix, entry->len)) {
			best = entry;
		}
	}

	/* ::/0 matches every address */
	__ASSERT_NO_MSG(best != NULL);

	if (precedence != NULL) {
		*precedence = best->precedence;
	}

	if (label != NULL) {
		*label = best->label;
	}
}

void net_ipv4_addr_sel_policy(const struct net_in_addr *addr,
			      uint8_t *precedence, uint8_t *label)
{
	struct net_in6_addr mapped;

	net_ipv6_addr_create_v4_mapped(addr, &mapped);
	net_ipv6_addr_sel_policy(&mapped, precedence, label);
}

uint8_t net_ipv4_addr_sel_scope(const struct net_in_addr *addr)
{
	/* RFC 6724 ch 3.2: auto-configuration and loopback addresses are
	 * link-local, all other IPv4 addresses are global.
	 */
	if (net_ipv4_is_ll_addr(addr) || net_ipv4_is_addr_loopback(addr)) {
		return NET_ADDR_SEL_SCOPE_LINK_LOCAL;
	}

	return NET_ADDR_SEL_SCOPE_GLOBAL;
}

uint8_t net_ipv6_addr_sel_scope(const struct net_in6_addr *addr)
{
	if (net_ipv6_is_addr_mcast(addr)) {
		return addr->s6_addr[1] & 0x0fU;
	}

	/* The loopback address is treated as link-local, RFC 4007 ch 4 */
	if (net_ipv6_is_ll_addr(addr) || net_ipv6_is_addr_loopback(addr)) {
		return NET_ADDR_SEL_SCOPE_LINK_LOCAL;
	}

	if (net_ipv6_is_sl_addr(addr)) {
		return NET_ADDR_SEL_SCOPE_SITE_LOCAL;
	}

	if (net_ipv6_addr_is_v4_mapped(addr)) {
		struct net_in_addr addr4;

		net_ipv6_addr_get_v4_mapped(addr, &addr4);

		return net_ipv4_addr_sel_scope(&addr4);
	}

	/* ULAs are global scope too, RFC 6724 ch 3.1 */
	return NET_ADDR_SEL_SCOPE_GLOBAL;
}

uint8_t net_addr_sel_common_prefix_len(const uint8_t *a, const uint8_t *b,
				       uint8_t max_bits)
{
	uint8_t len = 0U;

	while (len < max_bits) {
		uint8_t diff = a[len / 8U] ^ b[len / 8U];

		if (diff == 0U) {
			len += 8U;
			continue;
		}

		/* Count the equal leading bits of this byte */
		while ((diff & 0x80U) == 0U) {
			diff <<= 1;
			len++;
		}

		break;
	}

	return MIN(len, max_bits);
}
