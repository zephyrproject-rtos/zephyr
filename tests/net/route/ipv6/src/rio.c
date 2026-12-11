/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Routes learned from the Route Information Option (RIO), RFC 4191 */

#include <string.h>

#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_vlan.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "icmpv6.h"
#include "ipv6.h"
#include "nbr.h"
#include "route_ipv6.h"

#define VLAN_TEST_TAG        100U
#define RIO_LIFETIME    1800U
#define ROUTER_LIFETIME 1800U
#define MAX_ROUTER      3U

#define RA_LEN    (sizeof(struct net_icmp_hdr) + sizeof(struct net_icmpv6_ra_hdr))
#define RIO_LEN   24U
#define MSG_LEN   (RA_LEN + RIO_LEN)
#define MAX_FRAME (sizeof(struct net_eth_vlan_hdr) + sizeof(struct net_ipv6_hdr) + MSG_LEN)

BUILD_ASSERT(CONFIG_NET_TC_RX_COUNT == 0, "The RA must be handled in net_recv_data()");

static struct net_if *eth_iface;
static struct net_if *vlan_iface;

static void eth_iface_init(struct net_if *iface)
{
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	static uint8_t mac[] = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x01 };

	net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
}

static enum ethernet_hw_caps eth_capabilities(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return ETHERNET_HW_VLAN;
}

static int eth_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static DEVICE_API(ethernet, eth_api) = {
	.iface_api.init = eth_iface_init,
	.get_capabilities = eth_capabilities,
	.send = eth_send,
};

/* Named to sort after route_eth_test, which its tests find by position */
ETH_NET_DEVICE_INIT(route_rio_eth, "route_rio_eth", NULL, NULL, NULL, NULL,
		    CONFIG_ETH_INIT_PRIORITY, &eth_api, NET_ETH_MTU);

static struct net_in6_addr router_addr(uint8_t router)
{
	struct net_in6_addr addr;

	net_ipv6_addr_create(&addr, 0xfe80, 0, 0, 0, 0, 0, 0, router);

	return addr;
}

/* 2001:db8:<subnet>:: */
static struct net_in6_addr prefix_addr(uint16_t subnet)
{
	struct net_in6_addr addr;

	net_ipv6_addr_create(&addr, 0x2001, 0xdb8, subnet, 0, 0, 0, 0, 0);

	return addr;
}

/* Receive an RA of the router with one RIO, without a VLAN tag if the tag is 0 */
static void recv_rio_prf(uint16_t tag, uint8_t router, const struct net_in6_addr *prefix,
			 uint8_t prefix_len, uint8_t prf, uint32_t lifetime)
{
	struct net_in6_addr src = router_addr(router);
	uint8_t frame[MAX_FRAME] = { 0 };
	uint8_t *l3;
	uint8_t *icmp;
	uint8_t *rio;
	size_t len = 0U;
	uint32_t sum;
	struct net_pkt *pkt;

	/* Ethernet, to the all nodes multicast address */
	sys_put_be48(0x333300000001ULL, &frame[0]);
	sys_put_be48(0x00005e005380ULL + router, &frame[6]);
	len += 2U * sizeof(struct net_eth_addr);

	if (tag != 0U) {
		sys_put_be16(NET_ETH_PTYPE_VLAN, &frame[len]);
		sys_put_be16(tag, &frame[len + sizeof(uint16_t)]);
		len += 2U * sizeof(uint16_t);
	}

	sys_put_be16(NET_ETH_PTYPE_IPV6, &frame[len]);
	len += sizeof(uint16_t);

	l3 = &frame[len];
	l3[0] = 0x60;
	sys_put_be16(MSG_LEN, &l3[offsetof(struct net_ipv6_hdr, len)]);
	l3[offsetof(struct net_ipv6_hdr, nexthdr)] = NET_IPPROTO_ICMPV6;
	l3[offsetof(struct net_ipv6_hdr, hop_limit)] = 255U;
	net_ipv6_addr_copy_raw(&l3[offsetof(struct net_ipv6_hdr, src)], src.s6_addr);
	sys_put_be16(0xff02, &l3[offsetof(struct net_ipv6_hdr, dst)]);
	l3[sizeof(struct net_ipv6_hdr) - 1U] = 1U;
	len += sizeof(struct net_ipv6_hdr);

	icmp = &frame[len];
	icmp[0] = NET_ICMPV6_RA;
	sys_put_be16(ROUTER_LIFETIME, &icmp[6]);
	len += RA_LEN;

	rio = &frame[len];
	rio[0] = NET_ICMPV6_ND_OPT_ROUTE;
	rio[1] = RIO_LEN / 8U;
	rio[2] = prefix_len;
	rio[3] = prf << 3;
	sys_put_be32(lifetime, &rio[4]);
	net_ipv6_addr_copy_raw(&rio[8], prefix->s6_addr);
	len += RIO_LEN;

	/* Checksum over the pseudo header and the message */
	sum = MSG_LEN + NET_IPPROTO_ICMPV6;
	for (uint8_t *pos = &l3[offsetof(struct net_ipv6_hdr, src)]; pos < &frame[len];
	     pos += sizeof(uint16_t)) {
		sum += sys_get_be16(pos);
	}

	sum = (sum & 0xffffU) + (sum >> 16);
	sum = (sum & 0xffffU) + (sum >> 16);
	sys_put_be16((uint16_t)~sum, &icmp[2]);

	pkt = net_pkt_rx_alloc_with_buffer(eth_iface, len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Cannot allocate pkt");

	zassert_ok(net_pkt_write(pkt, frame, len), "Cannot write frame");
	net_pkt_cursor_init(pkt);

	/* There is no RX thread, the RA has been handled when this returns */
	zassert_ok(net_recv_data(eth_iface, pkt), "Cannot receive frame");
}

static void recv_rio(uint16_t tag, uint8_t router, const struct net_in6_addr *prefix,
		     uint8_t prefix_len, uint32_t lifetime)
{
	recv_rio_prf(tag, router, prefix, prefix_len, NET_ROUTE_PREFERENCE_MEDIUM, lifetime);
}

struct route_match {
	struct net_if *iface;
	struct net_in6_addr prefix;
	struct net_in6_addr nexthop;
	uint8_t prefix_len;
	bool found;
};

static void match_route(struct net_route_entry *route, void *user_data)
{
	struct route_match *match = user_data;

	if (route->iface == match->iface && route->prefix_len == match->prefix_len &&
	    net_ipv6_addr_cmp(&route->addr.in6_addr, &match->prefix) &&
	    net_ipv6_addr_cmp(&route->nexthop.in6_addr, &match->nexthop)) {
		match->found = true;
	}
}

static bool has_route(struct net_if *iface, const struct net_in6_addr *prefix,
		      uint8_t prefix_len, uint8_t router)
{
	struct route_match match = {
		.iface = iface,
		.prefix = *prefix,
		.nexthop = router_addr(router),
		.prefix_len = prefix_len,
	};

	(void)net_route_ipv6_foreach(match_route, &match);

	return match.found;
}

static void add_static_route(const struct net_in6_addr *prefix, uint8_t prefix_len, uint8_t router)
{
	struct net_in6_addr nexthop = router_addr(router);
	struct net_in6_addr addr = *prefix;

	zassert_not_null(net_route_ipv6_add(eth_iface, &addr, prefix_len, &nexthop,
					    NET_IPV6_ND_INFINITE_LIFETIME,
					    NET_ROUTE_PREFERENCE_MEDIUM),
			 "Cannot add route");
}

ZTEST(route_ipv6_rio, test_withdraw)
{
	struct net_in6_addr prefix = prefix_addr(1U);

	recv_rio(0U, 1U, &prefix, 48U, RIO_LIFETIME);
	zassert_true(has_route(eth_iface, &prefix, 48U, 1U), "Route not added");

	recv_rio(0U, 1U, &prefix, 48U, 0U);
	zexpect_false(has_route(eth_iface, &prefix, 48U, 1U), "Route not removed");
}

/* The bits after the prefix length are ignored, RFC 4191 section 2.3 */
ZTEST(route_ipv6_rio, test_withdraw_ignored_bits)
{
	struct net_in6_addr prefix = prefix_addr(1U);
	struct net_in6_addr other = prefix;

	recv_rio(0U, 1U, &prefix, 48U, RIO_LIFETIME);
	zassert_true(has_route(eth_iface, &prefix, 48U, 1U), "Route not added");

	other.s6_addr[15] = 1U;
	recv_rio(0U, 1U, &other, 48U, 0U);
	zexpect_false(has_route(eth_iface, &prefix, 48U, 1U), "Route not removed");
}

ZTEST(route_ipv6_rio, test_withdraw_other_router)
{
	struct net_in6_addr prefix = prefix_addr(1U);

	recv_rio(0U, 1U, &prefix, 48U, RIO_LIFETIME);
	zassert_true(has_route(eth_iface, &prefix, 48U, 1U), "Route not added");

	recv_rio(0U, 2U, &prefix, 48U, 0U);
	zexpect_true(has_route(eth_iface, &prefix, 48U, 1U), "Route of another router removed");
}

/* There is one route to a prefix, the latest router of equal preference has it */
ZTEST(route_ipv6_rio, test_withdraw_replaced)
{
	struct net_in6_addr prefix = prefix_addr(1U);

	recv_rio(0U, 1U, &prefix, 48U, RIO_LIFETIME);
	recv_rio(0U, 2U, &prefix, 48U, RIO_LIFETIME);
	zassert_true(has_route(eth_iface, &prefix, 48U, 2U), "Route not replaced");

	recv_rio(0U, 1U, &prefix, 48U, 0U);
	zexpect_true(has_route(eth_iface, &prefix, 48U, 2U), "Route of another router removed");
}

ZTEST(route_ipv6_rio, test_withdraw_keeps_shorter)
{
	struct net_in6_addr prefix = prefix_addr(0x100);

	add_static_route(&prefix, 40U, 1U);

	recv_rio(0U, 1U, &prefix, 48U, 0U);
	zexpect_true(has_route(eth_iface, &prefix, 40U, 1U), "Shorter route removed");
}

ZTEST(route_ipv6_rio, test_withdraw_keeps_longer)
{
	struct net_in6_addr prefix = prefix_addr(1U);

	add_static_route(&prefix, 64U, 1U);
	recv_rio(0U, 1U, &prefix, 48U, RIO_LIFETIME);
	zassert_true(has_route(eth_iface, &prefix, 48U, 1U), "Route not added");

	recv_rio(0U, 1U, &prefix, 48U, 0U);
	zexpect_true(has_route(eth_iface, &prefix, 64U, 1U), "Longer route removed");
	zexpect_false(has_route(eth_iface, &prefix, 48U, 1U), "Route not removed");
}

ZTEST(route_ipv6_rio, test_withdraw_invalid_prefix_len)
{
	struct net_in6_addr prefix = prefix_addr(1U);

	recv_rio(0U, 1U, &prefix, 48U, RIO_LIFETIME);
	zassert_true(has_route(eth_iface, &prefix, 48U, 1U), "Route not added");

	recv_rio(0U, 1U, &prefix, 129U, 0U);
	zexpect_true(has_route(eth_iface, &prefix, 48U, 1U), "Route removed");
}

/* An RIO with the reserved preference is ignored, RFC 4191 section 2.3 */
ZTEST(route_ipv6_rio, test_reserved_preference)
{
	struct net_in6_addr prefix = prefix_addr(1U);
	struct net_in6_addr router = router_addr(3U);

	recv_rio_prf(0U, 3U, &prefix, 48U, NET_ROUTE_PREFERENCE_RESERVED, RIO_LIFETIME);
	zexpect_false(has_route(eth_iface, &prefix, 48U, 3U), "Route added");

	/* The rest of the RA is not ignored */
	zexpect_not_null(net_if_ipv6_router_lookup(eth_iface, &router), "Router not added");
}

/* The preference of the route does not change, so a higher one replaces it */
ZTEST(route_ipv6_rio, test_reserved_preference_refresh)
{
	struct net_in6_addr prefix = prefix_addr(1U);

	recv_rio(0U, 1U, &prefix, 48U, RIO_LIFETIME);
	zassert_true(has_route(eth_iface, &prefix, 48U, 1U), "Route not added");

	recv_rio_prf(0U, 1U, &prefix, 48U, NET_ROUTE_PREFERENCE_RESERVED, RIO_LIFETIME);
	recv_rio_prf(0U, 2U, &prefix, 48U, NET_ROUTE_PREFERENCE_HIGH, RIO_LIFETIME);
	zexpect_true(has_route(eth_iface, &prefix, 48U, 2U), "Route not replaced");
}

ZTEST(route_ipv6_rio, test_reserved_preference_withdraw)
{
	struct net_in6_addr prefix = prefix_addr(1U);

	recv_rio(0U, 1U, &prefix, 48U, RIO_LIFETIME);
	zassert_true(has_route(eth_iface, &prefix, 48U, 1U), "Route not added");

	recv_rio_prf(0U, 1U, &prefix, 48U, NET_ROUTE_PREFERENCE_RESERVED, 0U);
	zexpect_true(has_route(eth_iface, &prefix, 48U, 1U), "Route removed");
}

ZTEST(route_ipv6_rio, test_vlan)
{
	struct net_in6_addr prefix = prefix_addr(1U);

	recv_rio(VLAN_TEST_TAG, 1U, &prefix, 48U, RIO_LIFETIME);
	zexpect_true(has_route(vlan_iface, &prefix, 48U, 1U), "Route not added to the VLAN");
	zexpect_false(has_route(eth_iface, &prefix, 48U, 1U), "Route added to the main interface");

	recv_rio(0U, 1U, &prefix, 48U, 0U);
	zexpect_true(has_route(vlan_iface, &prefix, 48U, 1U), "Route of the VLAN removed");

	recv_rio(VLAN_TEST_TAG, 1U, &prefix, 48U, 0U);
	zexpect_false(has_route(vlan_iface, &prefix, 48U, 1U), "Route not removed");
}

static void *rio_setup(void)
{
	eth_iface = net_if_lookup_by_dev(DEVICE_GET(route_rio_eth));
	zassert_not_null(eth_iface, "No interface");

	zassert_ok(net_eth_vlan_enable(eth_iface, VLAN_TEST_TAG), "Cannot enable VLAN");
	vlan_iface = net_eth_get_vlan_iface(eth_iface, VLAN_TEST_TAG);
	zassert_not_null(vlan_iface, "No VLAN interface");
	zassert_ok(net_if_up(vlan_iface), "Cannot take the VLAN interface up");

	return NULL;
}

static void del_route(struct net_route_entry *route, void *user_data)
{
	ARG_UNUSED(user_data);

	(void)net_route_ipv6_del(route);
}

static void del_routers(struct net_if *iface)
{
	for (uint8_t router = 1U; router <= MAX_ROUTER; router++) {
		struct net_in6_addr addr = router_addr(router);
		struct net_if_router *entry = net_if_ipv6_router_lookup(iface, &addr);

		if (entry != NULL) {
			(void)net_if_ipv6_router_rm(entry);
		}

		(void)net_ipv6_nbr_rm(iface, &addr);
	}
}

/* Leave nothing behind for the other tests */
static void rio_after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)net_route_ipv6_foreach(del_route, NULL);
	del_routers(eth_iface);
	del_routers(vlan_iface);
}

ZTEST_SUITE(route_ipv6_rio, NULL, rio_setup, NULL, rio_after, NULL);
