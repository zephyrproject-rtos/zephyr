/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_IPV6_LOG_LEVEL);

#include <string.h>
#include <zephyr/ztest.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/shell/shell_dummy.h>

#include "icmpv6.h"
#include "ipv6.h"
#include "ipv6_addr_sel.h"
#include "route.h"

#define ROUTER_LIFETIME 1800U
#define LIFETIME        3600U

#define PIO_FLAG_ONLINK     NET_ICMPV6_RA_FLAG_ONLINK
#define PIO_FLAG_AUTONOMOUS NET_ICMPV6_RA_FLAG_AUTONOMOUS

static struct net_if *test_iface;
static struct net_if *test_iface2;

static const struct net_in6_addr router1 = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
						 0, 0, 0, 0, 0, 0, 0, 0x01 } } };
static const struct net_in6_addr router2 = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
						 0, 0, 0, 0, 0, 0, 0, 0x02 } } };
static const struct net_in6_addr router3 = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
						 0, 0, 0, 0, 0, 0, 0, 0x03 } } };

static int dummy_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static void dummy_iface_init(struct net_if *iface)
{
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	static uint8_t mac[] = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x01 };

	net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_ETHERNET);
}

static void dummy_iface2_init(struct net_if *iface)
{
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	static uint8_t mac[] = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x02 };

	net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_ETHERNET);
}

static DEVICE_API(dummy, dummy_api) = {
	.iface_api.init = dummy_iface_init,
	.send = dummy_send,
};

static DEVICE_API(dummy, dummy_api2) = {
	.iface_api.init = dummy_iface2_init,
	.send = dummy_send,
};

NET_DEVICE_INIT(addr_sel_test, "addr_sel_test", NULL, NULL, NULL, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &dummy_api, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), NET_IPV6_MTU);

NET_DEVICE_INIT(addr_sel_test2, "addr_sel_test2", NULL, NULL, NULL, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &dummy_api2, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), NET_IPV6_MTU);

static struct net_in6_addr in6(const char *str)
{
	struct net_in6_addr addr;

	zassert_ok(net_addr_pton(NET_AF_INET6, str, &addr), "Invalid address %s", str);

	return addr;
}

static struct net_in_addr in4(const char *str)
{
	struct net_in_addr addr;

	zassert_ok(net_addr_pton(NET_AF_INET, str, &addr), "Invalid address %s", str);

	return addr;
}

static void add_addr(const char *str)
{
	struct net_in6_addr addr = in6(str);

	zassert_not_null(net_if_ipv6_addr_add(test_iface, &addr, NET_ADDR_MANUAL, 0),
			 "Cannot add %s", str);
}

static void check_policy(const char *str, uint8_t precedence, uint8_t label)
{
	struct net_in6_addr addr = in6(str);
	uint8_t prec = UINT8_MAX;
	uint8_t lbl = UINT8_MAX;

	net_ipv6_addr_sel_policy(&addr, &prec, &lbl);
	zexpect_equal(prec, precedence, "%s precedence %u, expected %u", str, prec, precedence);
	zexpect_equal(lbl, label, "%s label %u, expected %u", str, lbl, label);
}

static void check_src(const char *dst_str, const char *src_str)
{
	struct net_in6_addr dst = in6(dst_str);
	struct net_in6_addr expected = in6(src_str);
	const struct net_in6_addr *src;
	char buf[NET_INET6_ADDRSTRLEN];

	src = net_if_ipv6_select_src_addr(test_iface, &dst);
	zassert_not_null(src, "No source for %s", dst_str);
	zexpect_true(net_ipv6_addr_cmp(src, &expected), "Source for %s is %s, expected %s",
		     dst_str, net_addr_ntop(NET_AF_INET6, src, buf, sizeof(buf)), src_str);
}

/* Router Advertisement options */
struct ra_opts {
	uint8_t data[128];
	size_t len;
};

static void ra_opts_add(struct ra_opts *opts, const void *data, size_t len)
{
	zassert_true(opts->len + len <= sizeof(opts->data), "No room for RA options");

	memcpy(&opts->data[opts->len], data, len);
	opts->len += len;
}

static void ra_add_pio(struct ra_opts *opts, const char *prefix, uint8_t prefix_len,
		       uint8_t flags, uint32_t lifetime)
{
	struct net_icmpv6_nd_opt_hdr hdr = {
		.type = NET_ICMPV6_ND_OPT_PREFIX_INFO,
		.len = 4U,
	};
	struct net_icmpv6_nd_opt_prefix_info pio = {
		.prefix_len = prefix_len,
		.flags = flags,
		.valid_lifetime = net_htonl(lifetime),
		.preferred_lifetime = net_htonl(lifetime),
	};
	struct net_in6_addr addr = in6(prefix);

	memcpy(pio.prefix, addr.s6_addr, sizeof(pio.prefix));

	ra_opts_add(opts, &hdr, sizeof(hdr));
	ra_opts_add(opts, &pio, sizeof(pio));
}

static void ra_add_rio_prf(struct ra_opts *opts, const char *prefix, uint8_t prefix_len,
			   uint8_t prf, uint32_t lifetime)
{
	struct net_icmpv6_nd_opt_hdr hdr = {
		.type = NET_ICMPV6_ND_OPT_ROUTE,
		.len = 3U,
	};
	struct net_icmpv6_nd_opt_route_info rio = {
		.prefix_len = prefix_len,
		.flags.prf = prf,
		.route_lifetime = net_htonl(lifetime),
	};
	struct net_in6_addr addr = in6(prefix);

	ra_opts_add(opts, &hdr, sizeof(hdr));
	ra_opts_add(opts, &rio, sizeof(rio));
	ra_opts_add(opts, addr.s6_addr, sizeof(addr.s6_addr));
}

static void ra_add_rio(struct ra_opts *opts, const char *prefix, uint8_t prefix_len,
		       uint32_t lifetime)
{
	ra_add_rio_prf(opts, prefix, prefix_len, NET_ROUTE_PREFERENCE_MEDIUM, lifetime);
}

static void send_ra_iface(struct net_if *iface, const struct net_in6_addr *router,
			  uint8_t flags, uint16_t router_lifetime,
			  const struct ra_opts *opts)
{
	struct net_icmpv6_ra_hdr ra = {
		.flags = flags,
		.router_lifetime = net_htons(router_lifetime),
	};
	struct net_in6_addr all_nodes;
	struct net_pkt *pkt;

	net_ipv6_addr_create_ll_allnodes_mcast(&all_nodes);

	pkt = net_pkt_rx_alloc_with_buffer(iface,
					   sizeof(struct net_ipv6_hdr) +
					   sizeof(struct net_icmp_hdr) + sizeof(ra) + opts->len,
					   NET_AF_INET6, NET_IPPROTO_ICMPV6, K_NO_WAIT);
	zassert_not_null(pkt, "Cannot allocate RA");

	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	zassert_ok(net_ipv6_create(pkt, router, &all_nodes));
	zassert_ok(net_icmpv6_create(pkt, NET_ICMPV6_RA, 0));
	zassert_ok(net_pkt_write(pkt, &ra, sizeof(ra)));
	zassert_ok(net_pkt_write(pkt, opts->data, opts->len));

	net_pkt_cursor_init(pkt);
	zassert_ok(net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6));

	net_pkt_cursor_init(pkt);
	zassert_ok(net_recv_data(iface, pkt), "Cannot receive RA");

	/* Let the RX thread handle it */
	k_msleep(10);
}

static void send_ra(const struct net_in6_addr *router, uint8_t flags,
		    uint16_t router_lifetime, const struct ra_opts *opts)
{
	send_ra_iface(test_iface, router, flags, router_lifetime, opts);
}

static bool iface_has_addr_in(const char *prefix, uint8_t len)
{
	struct net_in6_addr addr = in6(prefix);
	struct net_if_ipv6 *ipv6 = test_iface->config.ip.ipv6;

	ARRAY_FOR_EACH_PTR(ipv6->unicast, ifaddr) {
		if (ifaddr->is_used &&
		    net_ipv6_is_prefix(ifaddr->address.in6_addr.s6_addr, addr.s6_addr, len)) {
			return true;
		}
	}

	return false;
}

static void *addr_sel_setup(void)
{
	test_iface = net_if_lookup_by_dev(DEVICE_GET(addr_sel_test));
	zassert_not_null(test_iface, "No test interface");

	test_iface2 = net_if_lookup_by_dev(DEVICE_GET(addr_sel_test2));
	zassert_not_null(test_iface2, "No second test interface");

	return NULL;
}

static void iface_cleanup(struct net_if *iface)
{
	const struct net_in6_addr *router_addrs[] = { &router1, &router2, &router3 };
	struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;

	ARRAY_FOR_EACH_PTR(ipv6->unicast, ifaddr) {
		struct net_in6_addr addr;

		if (!ifaddr->is_used || net_ipv6_is_ll_addr(&ifaddr->address.in6_addr)) {
			continue;
		}

		net_ipaddr_copy(&addr, &ifaddr->address.in6_addr);
		(void)net_if_ipv6_addr_rm(iface, &addr);
	}

	ARRAY_FOR_EACH_PTR(ipv6->prefix, prefix) {
		if (prefix->is_used) {
			(void)net_if_ipv6_prefix_rm(iface, &prefix->prefix, prefix->len);
		}
	}

	ARRAY_FOR_EACH(router_addrs, i) {
		struct net_if_router *router;

		router = net_if_ipv6_router_lookup(iface, router_addrs[i]);
		if (router != NULL) {
			(void)net_if_ipv6_router_rm(router);
		}
	}

	net_ipv6_addr_sel_known_local_clear(iface);
	net_ipv6_addr_sel_router_prefix_clear(iface);
}

static void addr_sel_after(void *fixture)
{
	ARG_UNUSED(fixture);

	iface_cleanup(test_iface);
	iface_cleanup(test_iface2);

	if (IS_ENABLED(CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL)) {
		zassert_ok(net_ipv6_addr_sel_known_local_enable(true));
	}
}

/* RFC 6724 ch 2.1 policy table with the RFC 10076 ch 3.1 values */
ZTEST(net_ipv6_addr_sel, test_policy_table)
{
	struct net_in_addr addr4 = in4("192.0.2.1");
	uint8_t prec;
	uint8_t label;

	check_policy("::1", 50, 0);
	check_policy("2001:db8::1", 40, 1);
	check_policy("3fff::1", 40, 1);
	check_policy("fc00::1", 30, 13);
	check_policy("fd00:1:2::1", 30, 13);
	check_policy("::ffff:192.0.2.1", 20, 4);
	check_policy("2002:c000:201::1", 5, 2);
	check_policy("2001::1", 5, 5);
	check_policy("::192.0.2.1", 1, 3);
	check_policy("fec0::1", 1, 11);
	check_policy("3ffe::1", 1, 12);

	net_ipv4_addr_sel_policy(&addr4, &prec, &label);
	zexpect_equal(prec, 20, "IPv4 precedence %u", prec);
	zexpect_equal(label, 4, "IPv4 label %u", label);
}

/* RFC 6724 ch 3.1 and 3.2 */
ZTEST(net_ipv6_addr_sel, test_scope)
{
	static const struct {
		const char *addr;
		uint8_t scope;
	} cases[] = {
		{ "fe80::1", NET_ADDR_SEL_SCOPE_LINK_LOCAL },
		{ "::1", NET_ADDR_SEL_SCOPE_LINK_LOCAL },
		{ "fec0::1", NET_ADDR_SEL_SCOPE_SITE_LOCAL },
		{ "2001:db8::1", NET_ADDR_SEL_SCOPE_GLOBAL },
		{ "fd00::1", NET_ADDR_SEL_SCOPE_GLOBAL },
		{ "ff01::1", NET_ADDR_SEL_SCOPE_INTERFACE_LOCAL },
		{ "ff02::1", NET_ADDR_SEL_SCOPE_LINK_LOCAL },
		{ "ff05::1", NET_ADDR_SEL_SCOPE_SITE_LOCAL },
		{ "ff08::1", 0x08 },
		{ "ff0e::1", NET_ADDR_SEL_SCOPE_GLOBAL },
		{ "::ffff:169.254.1.1", NET_ADDR_SEL_SCOPE_LINK_LOCAL },
		{ "::ffff:192.0.2.1", NET_ADDR_SEL_SCOPE_GLOBAL },
	};
	struct net_in_addr addr4;

	ARRAY_FOR_EACH_PTR(cases, c) {
		struct net_in6_addr addr = in6(c->addr);

		zexpect_equal(net_ipv6_addr_sel_scope(&addr), c->scope, "Scope of %s",
			      c->addr);
	}

	addr4 = in4("169.254.1.1");
	zexpect_equal(net_ipv4_addr_sel_scope(&addr4), NET_ADDR_SEL_SCOPE_LINK_LOCAL);
	addr4 = in4("127.0.0.1");
	zexpect_equal(net_ipv4_addr_sel_scope(&addr4), NET_ADDR_SEL_SCOPE_LINK_LOCAL);
	addr4 = in4("10.1.2.3");
	zexpect_equal(net_ipv4_addr_sel_scope(&addr4), NET_ADDR_SEL_SCOPE_GLOBAL);
}

/* Rule 2: Prefer appropriate scope */
ZTEST(net_ipv6_addr_sel, test_src_rule_2_scope)
{
	add_addr("fec0::1");
	add_addr("2001:db8:1::1");

	/* fec0::1 shares more leading bits with ff0e::1, but its scope is
	 * smaller than the scope of the destination.
	 */
	check_src("ff0e::1", "2001:db8:1::1");
	check_src("ff05::1", "fec0::1");
}

/* Rule 3: Avoid deprecated addresses */
ZTEST(net_ipv6_addr_sel, test_src_rule_3_deprecated)
{
	struct net_in6_addr addr = in6("2001:db8:1::1");
	struct net_if_addr *ifaddr;

	add_addr("2001:db8:1::1");
	add_addr("2001:db8:2::1");

	check_src("2001:db8:1::99", "2001:db8:1::1");

	ifaddr = net_if_ipv6_addr_lookup_by_iface(test_iface, &addr);
	zassert_not_null(ifaddr, "No address");
	ifaddr->addr_state = NET_ADDR_DEPRECATED;

	check_src("2001:db8:1::99", "2001:db8:2::1");
}

/* Rule 6: Prefer matching label */
ZTEST(net_ipv6_addr_sel, test_src_rule_6_label)
{
	add_addr("3ffe::1");
	add_addr("2001:db8:1::1");

	/* 3ffe::1 shares 15 leading bits with 3fff:ffff::1, but its label
	 * is 12 and the label of the destination and of 2001:db8:1::1 is 1.
	 */
	check_src("3fff:ffff::1", "2001:db8:1::1");
	check_src("3ffe:1::1", "3ffe::1");
}

/* Rule 8: Use longest matching prefix */
ZTEST(net_ipv6_addr_sel, test_src_rule_8_longest_match)
{
	add_addr("2001:db8:1::1");
	add_addr("2001:db8:2::1");

	check_src("2001:db8:1::99", "2001:db8:1::1");
	check_src("2001:db8:2::99", "2001:db8:2::1");
}

#if defined(CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP)

static void find_addr_in(const char *prefix, char *buf, size_t len)
{
	struct net_in6_addr addr = in6(prefix);
	struct net_if_ipv6 *ipv6 = test_iface->config.ip.ipv6;

	ARRAY_FOR_EACH_PTR(ipv6->unicast, ifaddr) {
		if (ifaddr->is_used &&
		    net_ipv6_is_prefix(ifaddr->address.in6_addr.s6_addr, addr.s6_addr, 64)) {
			zassert_not_null(net_addr_ntop(NET_AF_INET6, &ifaddr->address.in6_addr,
						       buf, len));
			return;
		}
	}

	zassert_unreachable("No address in %s/64", prefix);
}

/* Rule 5.5: Prefer addresses in a prefix advertised by the next-hop */
ZTEST(net_ipv6_addr_sel, test_src_rule_5_5_nexthop)
{
	char addr1[NET_INET6_ADDRSTRLEN];
	char addr2[NET_INET6_ADDRSTRLEN];
	struct ra_opts opts = { 0 };

	ra_add_pio(&opts, "2001:db8:1::", 64, PIO_FLAG_ONLINK | PIO_FLAG_AUTONOMOUS, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:2::", 64, PIO_FLAG_ONLINK | PIO_FLAG_AUTONOMOUS, LIFETIME);
	send_ra(&router2, 0U, ROUTER_LIFETIME, &opts);

	find_addr_in("2001:db8:1::", addr1, sizeof(addr1));
	find_addr_in("2001:db8:2::", addr2, sizeof(addr2));

	/* The address from router2 shares more bits with the destination,
	 * but router1 is the default router used as the next hop.
	 */
	check_src("2001:db8:3::1", addr1);

	/* Without router1, router2 is the next hop */
	send_ra(&router1, 0U, 0U, &(struct ra_opts){ 0 });
	check_src("2001:db8:3::1", addr2);

	/* A new router in the slot of router1 has not advertised the prefix
	 * of the first address, so the longest match decides.
	 */
	send_ra(&router3, 0U, ROUTER_LIFETIME, &(struct ra_opts){ 0 });
	zassert_not_null(net_if_ipv6_router_lookup(test_iface, &router3), "No router3");
	check_src("2001:db8:3::1", addr2);
}

/* Rule 5.5 holds for an address that is added after the prefix of the address
 * was advertised.
 */
ZTEST(net_ipv6_addr_sel, test_src_rule_5_5_late_addr)
{
	struct ra_opts opts = { 0 };

	ra_add_pio(&opts, "2001:db8:1::", 64, PIO_FLAG_ONLINK, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:2::", 64, PIO_FLAG_ONLINK, LIFETIME);
	send_ra(&router2, 0U, ROUTER_LIFETIME, &opts);

	add_addr("2001:db8:1::1");
	add_addr("2001:db8:2::1");

	check_src("2001:db8:3::1", "2001:db8:1::1");
}

/* Rule 5.5 does not use a prefix the router has withdrawn or whose lifetime
 * has ended.
 */
ZTEST(net_ipv6_addr_sel, test_src_rule_5_5_invalid_prefix)
{
	struct ra_opts opts = { 0 };

	add_addr("2001:db8:2::1");
	add_addr("2001:db8:9::1");

	ra_add_pio(&opts, "2001:db8:2::", 64, 0U, LIFETIME);
	ra_add_pio(&opts, "2001:db8:9::", 64, 0U, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:2::", 64, 0U, LIFETIME);
	send_ra(&router2, 0U, ROUTER_LIFETIME, &opts);

	/* The next hop router1 advertises both, the longest match decides */
	check_src("2001:db8:3::1", "2001:db8:2::1");

	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:2::", 64, 0U, 0U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_src("2001:db8:3::1", "2001:db8:9::1");

	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:2::", 64, 0U, 2U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_src("2001:db8:3::1", "2001:db8:2::1");

	k_sleep(K_MSEC(2100));
	check_src("2001:db8:3::1", "2001:db8:9::1");
}

static bool prefix_by_router(const char *addr_str, const struct net_in6_addr *router)
{
	struct net_in6_addr addr = in6(addr_str);
	bool by_nexthop;
	bool by_other;

	net_ipv6_addr_sel_router_prefix_match(test_iface, &addr, test_iface, router,
					      &by_nexthop, &by_other);

	return by_nexthop;
}

/* When the table of advertised prefixes is full, a prefix of a router that
 * has been removed is replaced, and the prefixes of the default routers are
 * kept.
 */
ZTEST(net_ipv6_addr_sel, test_src_rule_5_5_full_table)
{
	struct ra_opts opts = { 0 };
	int router1_left = 0;

	zassert_equal(CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP_COUNT, 4, "Test needs 4 entries");

	ra_add_pio(&opts, "2001:db8:1::", 64, 0U, LIFETIME);
	ra_add_pio(&opts, "2001:db8:4::", 64, 0U, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:2::", 64, 0U, LIFETIME);
	ra_add_pio(&opts, "2001:db8:5::", 64, 0U, LIFETIME);
	send_ra(&router2, 0U, ROUTER_LIFETIME, &opts);

	/* Both routers are default routers, there is no room */
	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:3::", 64, 0U, LIFETIME);
	send_ra(&router3, 0U, 0U, &opts);
	zexpect_false(prefix_by_router("2001:db8:3::1", &router3), "Prefix of router3 stored");

	/* The router lifetime 0 removes router1 from the default routers */
	send_ra(&router1, 0U, 0U, &(struct ra_opts){ 0 });
	zassert_is_null(net_if_ipv6_router_lookup(test_iface, &router1), "router1 exists");

	send_ra(&router3, 0U, 0U, &opts);
	zexpect_true(prefix_by_router("2001:db8:3::1", &router3), "No prefix of router3");
	zexpect_true(prefix_by_router("2001:db8:2::1", &router2), "Prefix of router2 lost");
	zexpect_true(prefix_by_router("2001:db8:5::1", &router2), "Prefix of router2 lost");

	/* One prefix of router1 made room, the other one is still used */
	router1_left += prefix_by_router("2001:db8:1::1", &router1) ? 1 : 0;
	router1_left += prefix_by_router("2001:db8:4::1", &router1) ? 1 : 0;
	zexpect_equal(router1_left, 1, "%d prefixes of router1 left", router1_left);
}

/* Rule 5.5 does not mix up routers of different interfaces */
ZTEST(net_ipv6_addr_sel, test_src_rule_5_5_router_on_other_iface)
{
	struct net_in6_addr dst = in6("2001:db8:3::1");
	struct net_in6_addr addr = in6("2001:db8:2::1");
	const struct net_in6_addr *src;
	struct ra_opts opts = { 0 };

	/* router1 goes away and router3 takes its place in the router list */
	add_addr("2001:db8:9::1");
	ra_add_pio(&opts, "2001:db8:9::", 64, 0U, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	send_ra(&router1, 0U, 0U, &(struct ra_opts){ 0 });
	zassert_is_null(net_if_ipv6_router_lookup(test_iface, &router1), "router1 exists");

	send_ra_iface(test_iface2, &router3, 0U, ROUTER_LIFETIME, &(struct ra_opts){ 0 });
	zassert_not_null(net_if_ipv6_router_lookup(test_iface2, &router3), "No router3");

	zassert_not_null(net_if_ipv6_addr_add(test_iface2, &addr, NET_ADDR_MANUAL, 0));
	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:2::", 64, 0U, LIFETIME);
	send_ra_iface(test_iface2, &router2, 0U, ROUTER_LIFETIME, &opts);

	/* The next hop router3 has advertised no prefix */
	src = net_if_ipv6_select_src_addr(NULL, &dst);
	zassert_not_null(src);
	zexpect_true(net_ipv6_addr_cmp(src, &addr), "Source is not on the second interface");
}

/* Rule 5.5 holds when the next hop of a route is not a default router */
ZTEST(net_ipv6_addr_sel, test_src_rule_5_5_route)
{
	struct ra_opts opts = { 0 };

	if (!IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
		ztest_test_skip();
	}

	add_addr("2001:db8:1::1");
	add_addr("2001:db8:2::1");

	ra_add_pio(&opts, "2001:db8:2::", 64, 0U, LIFETIME);
	send_ra(&router2, 0U, ROUTER_LIFETIME, &opts);

	opts.len = 0U;
	ra_add_pio(&opts, "2001:db8:1::", 64, 0U, LIFETIME);
	ra_add_rio(&opts, "2001:db8:3::", 48, LIFETIME);

	/* Each Router Advertisement is enough */
	for (int i = 0; i < 4; i++) {
		send_ra(&router1, 0U, 0U, &opts);
		check_src("2001:db8:3::1", "2001:db8:1::1");
	}

	/* Remove the route */
	opts.len = 0U;
	ra_add_rio(&opts, "2001:db8:3::", 48, 0U);
	send_ra(&router1, 0U, 0U, &opts);
}

#endif /* CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP */

#if defined(CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL)

/* RFC 10076 ch 3.3 rule 5 */
ZTEST(net_ipv6_addr_sel, test_known_local_from_addr)
{
	struct net_in6_addr addr = in6("fd01:2:3:4::1");

	check_policy("fd01:2:3:ffff::1", 30, 13);

	add_addr("fd01:2:3:4::1");

	/* The /48 of the address is known-local */
	check_policy("fd01:2:3:ffff::1", 45, 14);
	check_policy("fd01:2:4::1", 30, 13);

	/* Rule 7 */
	zassert_true(net_if_ipv6_addr_rm(test_iface, &addr), "Cannot remove address");
	check_policy("fd01:2:3:ffff::1", 30, 13);

	/* Also when the address is removed while a user still holds it */
	add_addr("fd01:2:3:4::1");
	zassert_not_null(net_if_addr_ref(test_iface, NET_AF_INET6, &addr), "Cannot ref");
	zexpect_false(net_if_ipv6_addr_rm(test_iface, &addr), "Address not in use");
	check_policy("fd01:2:3:ffff::1", 30, 13);
	zexpect_equal(net_if_addr_unref(test_iface, NET_AF_INET6, &addr, NULL), 0);
}

/* RFC 10076 ch 3.3 rules 4 and 7 */
ZTEST(net_ipv6_addr_sel, test_known_local_pio)
{
	struct ra_opts opts = { 0 };

	/* A PIO without flags still gives a known-local /48 */
	ra_add_pio(&opts, "fd10:1:2:3::", 64, 0U, LIFETIME);
	/* Only fd00::/8 is used */
	ra_add_pio(&opts, "fc10:1:2:3::", 64, 0U, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	check_policy("fd10:1:2:ffff::1", 45, 14);
	check_policy("fd10:1:3::1", 30, 13);
	check_policy("fc10:1:2:3::1", 30, 13);

	/* A zero valid lifetime makes the PIO invalid */
	opts.len = 0U;
	ra_add_pio(&opts, "fd10:1:2:3::", 64, 0U, 0U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd10:1:2:ffff::1", 30, 13);

	/* And so does the end of its valid lifetime */
	opts.len = 0U;
	ra_add_pio(&opts, "fd11:1:2:3::", 64, 0U, 2U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd11:1:2::1", 45, 14);

	k_sleep(K_MSEC(2100));
	check_policy("fd11:1:2::1", 30, 13);
}

/* RFC 10076 ch 3.3 rules 3 and 7 */
ZTEST(net_ipv6_addr_sel, test_known_local_rio)
{
	struct ra_opts opts = { 0 };

	if (!IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
		ztest_test_skip();
	}

	ra_add_rio(&opts, "fd20::", 40, LIFETIME);
	/* Shorter than /40, not used */
	ra_add_rio(&opts, "fd30::", 39, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	check_policy("fd20:0:ff::1", 45, 14);
	check_policy("fd20:100::1", 30, 13);
	check_policy("fd30::1", 30, 13);

	opts.len = 0U;
	ra_add_rio(&opts, "fd20::", 40, 0U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	check_policy("fd20:0:ff::1", 30, 13);
}

/* RFC 4191 ch 2.3: an RIO with the reserved preference is ignored, so it
 * neither adds nor withdraws a known-local prefix.
 */
ZTEST(net_ipv6_addr_sel, test_known_local_rio_reserved_prf)
{
	struct ra_opts opts = { 0 };

	if (!IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
		ztest_test_skip();
	}

	ra_add_rio_prf(&opts, "fd24::", 40, NET_ROUTE_PREFERENCE_RESERVED, LIFETIME);
	/* The options after the ignored one are still handled */
	ra_add_rio(&opts, "fd25::", 40, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	check_policy("fd24:0:ff::1", 30, 13);
	check_policy("fd25:0:ff::1", 45, 14);

	opts.len = 0U;
	ra_add_rio_prf(&opts, "fd25::", 40, NET_ROUTE_PREFERENCE_RESERVED, 0U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	check_policy("fd25:0:ff::1", 45, 14);

	opts.len = 0U;
	ra_add_rio(&opts, "fd25::", 40, 0U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	check_policy("fd25:0:ff::1", 30, 13);
}

/* RFC 10076 ch 3.3 rule 7: the other PIO of the same /48 is still valid */
ZTEST(net_ipv6_addr_sel, test_known_local_two_pios)
{
	struct ra_opts opts = { 0 };

	ra_add_pio(&opts, "fd12:1:2:1::", 64, 0U, LIFETIME);
	ra_add_pio(&opts, "fd12:1:2:2::", 64, 0U, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd12:1:2:ffff::1", 45, 14);

	opts.len = 0U;
	ra_add_pio(&opts, "fd12:1:2:2::", 64, 0U, 0U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd12:1:2:ffff::1", 45, 14);

	opts.len = 0U;
	ra_add_pio(&opts, "fd12:1:2:1::", 64, 0U, 0U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd12:1:2:ffff::1", 30, 13);
}

/* RFC 10076 ch 3.3 rule 7: the RIO of the other router is still valid */
ZTEST(net_ipv6_addr_sel, test_known_local_two_rios)
{
	struct ra_opts opts = { 0 };

	if (!IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
		ztest_test_skip();
	}

	ra_add_rio(&opts, "fd21:1:2::", 48, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	send_ra(&router2, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd21:1:2::1", 45, 14);

	opts.len = 0U;
	ra_add_rio(&opts, "fd21:1:2::", 48, 0U);
	send_ra(&router2, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd21:1:2::1", 45, 14);

	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd21:1:2::1", 30, 13);
}

static void known_local_count_cb(struct net_if *iface, const struct net_in6_addr *prefix,
				 uint8_t len, uint8_t sources, void *user_data)
{
	uint8_t *seen = user_data;

	ARG_UNUSED(iface);
	ARG_UNUSED(prefix);

	if (len == 48U) {
		*seen = sources;
	}
}

/* RFC 10076 ch 3.3 rules 2, 4 and 5: an RIO is preferred over the /48 assumed
 * for the PIOs and the addresses it covers.
 */
ZTEST(net_ipv6_addr_sel, test_known_local_rio_override)
{
	struct ra_opts opts = { 0 };
	uint8_t sources = 0U;

	if (!IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
		ztest_test_skip();
	}

	add_addr("fd22:1:2:3::1");
	ra_add_pio(&opts, "fd22:1:2:4::", 64, 0U, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd22:1:2:ff00::1", 45, 14);

	/* Both sources give one /48 */
	zexpect_equal(net_ipv6_addr_sel_known_local_foreach(known_local_count_cb, &sources), 1);
	zexpect_equal(sources, NET_ADDR_SEL_KNOWN_LOCAL_PIO | NET_ADDR_SEL_KNOWN_LOCAL_ADDR);

	opts.len = 0U;
	ra_add_rio(&opts, "fd22:1:2::", 56, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd22:1:2:3::1", 45, 14);
	check_policy("fd22:1:2:ff::1", 45, 14);
	check_policy("fd22:1:2:ff00::1", 30, 13);
	zexpect_equal(net_ipv6_addr_sel_known_local_foreach(known_local_count_cb, &sources), 1);

	/* The PIO and the address are used again without the RIO */
	opts.len = 0U;
	ra_add_rio(&opts, "fd22:1:2::", 56, 0U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd22:1:2:ff00::1", 45, 14);

	/* A PIO that comes after the RIO */
	opts.len = 0U;
	ra_add_rio(&opts, "fd23:1:2::", 56, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	ra_add_pio(&opts, "fd23:1:2:3::", 64, 0U, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd23:1:2:3::1", 45, 14);
	check_policy("fd23:1:2:ff00::1", 30, 13);

	/* Rule 4: a PIO that the RIO does not cover */
	opts.len = 0U;
	ra_add_pio(&opts, "fd23:1:2:ff00::", 64, 0U, LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd23:1:2:ff00::1", 45, 14);
}

/* RFC 10076 ch 3.3 rules 1 and 5: the address made from the PIO of a SNAC
 * router outlives the PIO.
 */
ZTEST(net_ipv6_addr_sel, test_known_local_snac_withdrawn)
{
	struct ra_opts opts = { 0 };

	ra_add_pio(&opts, "fd41:1:2:3::", 64, PIO_FLAG_AUTONOMOUS, LIFETIME);
	send_ra(&router1, NET_ICMPV6_RA_HDR_FLAG_SNAC, ROUTER_LIFETIME, &opts);
	zassert_true(iface_has_addr_in("fd41:1:2:3::", 64), "No SLAAC address");
	check_policy("fd41:1:2:ffff::1", 30, 13);

	opts.len = 0U;
	ra_add_pio(&opts, "fd41:1:2:3::", 64, PIO_FLAG_AUTONOMOUS, 0U);
	send_ra(&router1, NET_ICMPV6_RA_HDR_FLAG_SNAC, ROUTER_LIFETIME, &opts);
	zassert_true(iface_has_addr_in("fd41:1:2:3::", 64), "No SLAAC address");
	check_policy("fd41:1:2:ffff::1", 30, 13);

	/* An address that was not made from the PIO is used */
	add_addr("fd41:1:2:3::99");
	check_policy("fd41:1:2:ffff::1", 45, 14);
}

/* RFC 10076 ch 3.3 rule 5: an address that was not made from the PIO of a SNAC
 * router does not make the address that was made from it known-local.
 */
ZTEST(net_ipv6_addr_sel, test_known_local_snac_manual_addr)
{
	struct net_in6_addr addr = in6("fd42:1:2:3::99");
	struct ra_opts opts = { 0 };

	add_addr("fd42:1:2:3::99");
	ra_add_pio(&opts, "fd42:1:2:3::", 64, PIO_FLAG_AUTONOMOUS, LIFETIME);
	send_ra(&router1, NET_ICMPV6_RA_HDR_FLAG_SNAC, ROUTER_LIFETIME, &opts);
	check_policy("fd42:1:2:ffff::1", 45, 14);

	zassert_true(net_if_ipv6_addr_rm(test_iface, &addr), "Cannot remove address");
	zassert_true(iface_has_addr_in("fd42:1:2:3::", 64), "No SLAAC address");
	check_policy("fd42:1:2:ffff::1", 30, 13);
}

/* RFC 10076 ch 3.3 rule 5: the PIO has been seen also from a router that is
 * not a SNAC router, and the address outlives that PIO.
 */
ZTEST(net_ipv6_addr_sel, test_known_local_snac_and_other)
{
	struct ra_opts opts = { 0 };

	ra_add_pio(&opts, "fd43:1:2:3::", 64, PIO_FLAG_AUTONOMOUS, 2U);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);

	opts.len = 0U;
	ra_add_pio(&opts, "fd43:1:2:3::", 64, PIO_FLAG_AUTONOMOUS, LIFETIME);
	send_ra(&router2, NET_ICMPV6_RA_HDR_FLAG_SNAC, ROUTER_LIFETIME, &opts);
	check_policy("fd43:1:2:ffff::1", 45, 14);

	k_sleep(K_MSEC(2100));
	zassert_true(iface_has_addr_in("fd43:1:2:3::", 64), "No SLAAC address");
	check_policy("fd43:1:2:ffff::1", 45, 14);

	/* Nothing is left once the address is gone as well */
	iface_cleanup(test_iface);
	check_policy("fd43:1:2:ffff::1", 30, 13);
}

/* What the Router Advertisements have told is forgotten when the interface
 * goes down, as it may come up on another network.
 */
ZTEST(net_ipv6_addr_sel, test_known_local_iface_down)
{
	struct ra_opts opts = { 0 };

	add_addr("fd13:1:3:3::1");
	ra_add_pio(&opts, "fd13:1:2:3::", 64, 0U, NET_IPV6_ND_INFINITE_LIFETIME);
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd13:1:2:3::1", 45, 14);

	zassert_ok(net_if_down(test_iface));
	check_policy("fd13:1:2:3::1", 30, 13);
	check_policy("fd13:1:3:3::1", 45, 14);
	zassert_ok(net_if_up(test_iface));
}

/* RFC 10076 ch 3.3 rules 1 and 5 */
ZTEST(net_ipv6_addr_sel, test_known_local_snac)
{
	struct ra_opts opts = { 0 };

	ra_add_pio(&opts, "fd40:1:2:3::", 64, PIO_FLAG_ONLINK | PIO_FLAG_AUTONOMOUS, LIFETIME);
	ra_add_rio(&opts, "fd50::", 48, LIFETIME);
	send_ra(&router1, NET_ICMPV6_RA_HDR_FLAG_SNAC, ROUTER_LIFETIME, &opts);

	/* The PIO made an address, but neither the PIO, the RIO nor the
	 * address give a known-local prefix.
	 */
	zassert_true(iface_has_addr_in("fd40:1:2:3::", 64), "No SLAAC address");
	check_policy("fd40:1:2:ffff::1", 30, 13);
	check_policy("fd50::1", 30, 13);

	/* The same PIO from a router that is not a SNAC router */
	send_ra(&router1, 0U, ROUTER_LIFETIME, &opts);
	check_policy("fd40:1:2:ffff::1", 45, 14);
	if (IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
		check_policy("fd50::1", 45, 14);
	}
}

/* RFC 10076 ch 3.3: an administrative toggle */
ZTEST(net_ipv6_addr_sel, test_known_local_toggle)
{
	add_addr("fd60:1:2:3::1");

	zexpect_true(net_ipv6_addr_sel_known_local_is_enabled());
	check_policy("fd60:1:2::1", 45, 14);

	zassert_ok(net_ipv6_addr_sel_known_local_enable(false));
	zexpect_false(net_ipv6_addr_sel_known_local_is_enabled());
	check_policy("fd60:1:2::1", 30, 13);

	zassert_ok(net_ipv6_addr_sel_known_local_enable(true));
	check_policy("fd60:1:2::1", 45, 14);
}

static void check_ipv6_status(const struct shell *sh, const char *status)
{
	const char *out;
	size_t size;

	shell_backend_dummy_clear_output(sh);
	zassert_ok(shell_execute_cmd(sh, "net ipv6"));
	out = shell_backend_dummy_get_output(sh, &size);

	zexpect_not_null(strstr(out, status), "No \"%s\" in\n%s", status, out);
}

/* RFC 10076 ch 3.3: the policy table display shows the known-local
 * prefixes.
 */
ZTEST(net_ipv6_addr_sel, test_known_local_shell)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *out;
	size_t size;

	add_addr("fd70:1:2:3::1");

	shell_backend_dummy_clear_output(sh);
	zassert_ok(shell_execute_cmd(sh, "net ipv6 policy"));
	out = shell_backend_dummy_get_output(sh, &size);

	zexpect_not_null(strstr(out, "fd70:1:2::/48"), "No known-local prefix in\n%s", out);
	zexpect_not_null(strstr(out, "known-local"), "No known-local prefix in\n%s", out);
	zexpect_not_null(strstr(out, "fc00::/7"), "No ULA row in\n%s", out);

	check_ipv6_status(sh, "Address selection (RFC 6724)              : enabled\r\n");
	check_ipv6_status(sh, "Known-local ULA prefixes (RFC 10076)      : enabled\r\n");

	zassert_ok(shell_execute_cmd(sh, "net ipv6 policy known-local off"));
	zexpect_false(net_ipv6_addr_sel_known_local_is_enabled());
	check_ipv6_status(sh, "Known-local ULA prefixes (RFC 10076)      : enabled, not in use");

	zassert_ok(shell_execute_cmd(sh, "net ipv6 policy known-local on"));
	zexpect_true(net_ipv6_addr_sel_known_local_is_enabled());
	check_ipv6_status(sh, "Known-local ULA prefixes (RFC 10076)      : enabled\r\n");

	zexpect_not_ok(shell_execute_cmd(sh, "net ipv6 policy known-local maybe"));
}

#endif /* CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL */

ZTEST_SUITE(net_ipv6_addr_sel, NULL, addr_sel_setup, NULL, addr_sel_after, NULL);
