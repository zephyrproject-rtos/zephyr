/*
 * Copyright (c) 2021 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define NET_LOG_LEVEL CONFIG_NET_PKT_FILTER_LOG_LEVEL

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(npf_test, NET_LOG_LEVEL);

#include <zephyr/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/sys/printk.h>

#include "ipv4.h"
#include "ipv6.h"

#include <zephyr/ztest.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/net_pkt_filter.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/virtual.h>
#include <zephyr/sys/byteorder.h>

#include "net_private.h"

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
#define DBG(fmt, ...) printk(fmt, ##__VA_ARGS__)
#else
#define DBG(fmt, ...)
#endif

#define ETH_SRC_ADDR \
	(struct net_eth_addr){ { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 } }
#define ETH_DST_ADDR \
	(struct net_eth_addr){ { 0x00, 0x66, 0x77, 0x88, 0x99, 0xaa } }

static const char dummy_data[] =
"The Zephyr Project is a scalable real-time operating system (RTOS) supporting\n"
"multiple hardware architectures, optimized for resource constrained devices,\n"
"and built with security in mind.\n"
"\n"
"The Zephyr OS is based on a small-footprint kernel designed for use on\n"
"resource-constrained systems: from simple embedded environmental sensors and\n"
"LED wearables to sophisticated smart watches and IoT wireless gateways.\n"
"\n"
"The Zephyr kernel supports multiple architectures, including ARM Cortex-M,\n"
"Intel x86, ARC, Tensilica Xtensa, and RISC-V, and a large number of\n"
"`supported boards`_.\n";


static struct net_pkt *build_test_pkt(int type, int size, struct net_if *iface)
{
	struct net_pkt *pkt;
	struct net_eth_hdr eth_hdr;
	int ret;

	pkt = net_pkt_rx_alloc_with_buffer(iface, size, NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "");

	eth_hdr.src = ETH_SRC_ADDR;
	eth_hdr.dst = ETH_DST_ADDR;
	eth_hdr.type = net_htons(type);

	ret = net_pkt_write(pkt, &eth_hdr, sizeof(eth_hdr));
	zassert_equal(ret, 0, "");

	zassert_true(size >= sizeof(eth_hdr), "");
	zassert_true((size - sizeof(eth_hdr)) <= sizeof(dummy_data), "");
	ret = net_pkt_write(pkt, dummy_data, size - sizeof(eth_hdr));
	zassert_equal(ret, 0, "");

	DBG("pkt %p: iface %p size %d type 0x%04x\n", pkt, iface, size, type);
	return pkt;
}

static struct net_pkt *build_vlan_test_pkt(int type, int size, struct net_if *iface)
{
	struct net_pkt *pkt;
	struct net_eth_vlan_hdr eth_hdr;
	int ret;

	pkt = net_pkt_rx_alloc_with_buffer(iface, size, NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "");

	eth_hdr.src = ETH_SRC_ADDR;
	eth_hdr.dst = ETH_DST_ADDR;
	eth_hdr.type = net_htons(type);
	eth_hdr.vlan.tpid = net_htons(NET_ETH_PTYPE_VLAN);

	ret = net_pkt_write(pkt, &eth_hdr, sizeof(eth_hdr));
	zassert_equal(ret, 0, "");

	zassert_true(size >= sizeof(eth_hdr), "");
	zassert_true((size - sizeof(eth_hdr)) <= sizeof(dummy_data), "");
	ret = net_pkt_write(pkt, dummy_data, size - sizeof(eth_hdr));
	zassert_equal(ret, 0, "");

	DBG("pkt %p: iface %p size %d type 0x%04x\n", pkt, iface, size, type);
	return pkt;
}

static struct net_pkt *build_test_ip_pkt(void *src, void *dst,
					 net_sa_family_t family, struct net_if *iface)
{
	struct net_pkt *pkt;
	int ret = -1;
	int size;

	size = (family == NET_AF_INET) ? sizeof(struct net_ipv4_hdr) :
		(family == NET_AF_INET6) ? sizeof(struct net_ipv6_hdr) : 0U;

	pkt = net_pkt_rx_alloc_with_buffer(iface, size, family, 0, K_NO_WAIT);
	zassert_not_null(pkt, "");

	if (family == NET_AF_INET) {
		ret = net_ipv4_create(pkt, (struct net_in_addr *)src, (struct net_in_addr *)dst);
	} else if (family == NET_AF_INET6) {
		ret = net_ipv6_create(pkt, (struct net_in6_addr *)src, (struct net_in6_addr *)dst);
	}
	zassert_equal(ret, 0, "Cannot create %s packet (%d)",
		(family == NET_AF_INET) ? "IPv4" : "IPv6", ret);

	DBG("pkt %p: iface %p size %d sa_family %d\n", pkt, iface, size, family);
	return pkt;
}

/*
 * Declare some fake interfaces and test their filter conditions.
 */

static void eth_fake_iface_init(struct net_if *iface)
{
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	uint8_t mac_addr[6] = {0x00, 0x00, 0x5E, 0x00, 0x53, sys_rand8_get()};

	net_if_set_link_addr(iface, mac_addr, sizeof(mac_addr), NET_LINK_ETHERNET);

	ethernet_init(iface);
}

/* The header of the frame that the Ethernet L2 gave to the driver for the
 * packet that a test watches.
 */
static struct net_pkt *sent_pkt_watched;
static struct net_eth_vlan_hdr sent_hdr;
static size_t sent_hdr_len;

static int eth_fake_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);

	if (pkt == sent_pkt_watched) {
		sent_hdr_len = net_buf_linearize(&sent_hdr, sizeof(sent_hdr), pkt->buffer, 0,
						 sizeof(sent_hdr));
	}

	return 0;
}

static enum ethernet_hw_caps eth_fake_get_capabilities(const struct device *dev,
						       struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return ETHERNET_HW_VLAN;
}

static DEVICE_API(ethernet, eth_fake_api_funcs) = {
	.iface_api.init = eth_fake_iface_init,
	.get_capabilities = eth_fake_get_capabilities,
	.send = eth_fake_send,
};

ETH_NET_DEVICE_INIT(dummy_iface_a, "dummy_a", NULL, NULL,
		    NULL, NULL, CONFIG_ETH_INIT_PRIORITY,
		    &eth_fake_api_funcs, NET_ETH_MTU);
ETH_NET_DEVICE_INIT(dummy_iface_b, "dummy_b", NULL, NULL,
		    NULL, NULL, CONFIG_ETH_INIT_PRIORITY,
		    &eth_fake_api_funcs, NET_ETH_MTU);
#define dummy_iface_a NET_IF_GET(dummy_iface_a, 0)
#define dummy_iface_b NET_IF_GET(dummy_iface_b, 0)

static NPF_IFACE_MATCH(match_iface_a, dummy_iface_a);
static NPF_IFACE_UNMATCH(unmatch_iface_b, dummy_iface_b);

static NPF_RULE(accept_iface_a, NET_OK, match_iface_a);
static NPF_RULE(accept_all_but_iface_b, NET_OK, unmatch_iface_b);

static NPF_ORIG_IFACE_MATCH(match_orig_iface_a, dummy_iface_a);
static NPF_ORIG_IFACE_UNMATCH(unmatch_orig_iface_b, dummy_iface_b);

static NPF_RULE(accept_orig_iface_a, NET_OK, match_orig_iface_a);
static NPF_RULE(accept_all_but_orig_iface_b, NET_OK, unmatch_orig_iface_b);

static void *test_npf_iface(void)
{
	struct net_pkt *pkt_iface_a, *pkt_iface_b;

	pkt_iface_a = build_test_pkt(0, 200, dummy_iface_a);
	pkt_iface_b = build_test_pkt(0, 200, dummy_iface_b);

	/* test with no rules */
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_b), "");

	/* install rules */
	npf_append_recv_rule(&accept_iface_a);
	npf_append_recv_rule(&npf_default_drop);

	/* test with rules in place */
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_b), "");

	/* remove first iface rule */
	zassert_true(npf_remove_recv_rule(&accept_iface_a), "");

	/* fails if removed a second time */
	zassert_false(npf_remove_recv_rule(&accept_iface_a), "");

	/* test with only default drop rule in place */
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_b), "");

	/* insert second iface rule */
	npf_insert_recv_rule(&accept_all_but_iface_b);

	/* test with new rule in place */
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_b), "");

	/* remove all rules */
	zassert_true(npf_remove_recv_rule(&accept_all_but_iface_b), "");
	zassert_true(npf_remove_recv_rule(&npf_default_drop), "");

	/* should accept any packets again */
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_b), "");

	net_pkt_unref(pkt_iface_a);
	net_pkt_unref(pkt_iface_b);

	return NULL;
}

ZTEST(net_pkt_filter_test_suite, test_npf_orig_iface)
{
	struct net_pkt *pkt_iface_a, *pkt_iface_b;

	pkt_iface_a = build_test_pkt(0, 200, dummy_iface_a);
	pkt_iface_b = build_test_pkt(0, 200, dummy_iface_b);

	/* Set orig_iface to different values to test orig_iface matching */
	net_pkt_set_orig_iface(pkt_iface_a, dummy_iface_a);
	net_pkt_set_orig_iface(pkt_iface_b, dummy_iface_b);

	/* test with no rules */
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_b), "");

	/* install rules */
	npf_append_recv_rule(&accept_orig_iface_a);
	npf_append_recv_rule(&npf_default_drop);

	/* test with rules in place */
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_b), "");

	/* remove first orig_iface rule */
	zassert_true(npf_remove_recv_rule(&accept_orig_iface_a), "");

	/* fails if removed a second time */
	zassert_false(npf_remove_recv_rule(&accept_orig_iface_a), "");

	/* test with only default drop rule in place */
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_b), "");

	/* insert second orig_iface rule */
	npf_insert_recv_rule(&accept_all_but_orig_iface_b);

	/* test with new rule in place */
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_b), "");

	/* remove all rules */
	zassert_true(npf_remove_recv_rule(&accept_all_but_orig_iface_b), "");
	zassert_true(npf_remove_recv_rule(&npf_default_drop), "");

	/* should accept any packets again */
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a), "");
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_b), "");

	net_pkt_unref(pkt_iface_a);
	net_pkt_unref(pkt_iface_b);
}

/*
 * Example 1 in NPF_RULE() documentation.
 */

static NPF_SIZE_MAX(maxsize_200, 200);
static NPF_ETH_TYPE_MATCH(ip_packet, NET_ETH_PTYPE_IP);

static NPF_RULE(small_ip_pkt, NET_OK, ip_packet, maxsize_200);

static void test_npf_example_common(void)
{
	struct net_pkt *pkt;

	/* test small IP packet */
	pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, dummy_iface_a);
	zassert_true(net_pkt_filter_recv_ok(pkt), "");
	net_pkt_unref(pkt);

	/* test "big" IP packet */
	pkt = build_test_pkt(NET_ETH_PTYPE_IP, 300, dummy_iface_a);
	zassert_false(net_pkt_filter_recv_ok(pkt), "");
	net_pkt_unref(pkt);

	/* test "small" non-IP packet */
	pkt = build_test_pkt(NET_ETH_PTYPE_ARP, 100, dummy_iface_a);
	zassert_false(net_pkt_filter_recv_ok(pkt), "");
	net_pkt_unref(pkt);

	/* test "big" non-IP packet */
	pkt = build_test_pkt(NET_ETH_PTYPE_ARP, 300, dummy_iface_a);
	zassert_false(net_pkt_filter_recv_ok(pkt), "");
	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_example1)
{
	/* install filter rules */
	npf_insert_recv_rule(&npf_default_drop);
	npf_insert_recv_rule(&small_ip_pkt);

	test_npf_example_common();

	/* remove filter rules */
	zassert_true(npf_remove_recv_rule(&npf_default_drop), "");
	zassert_true(npf_remove_recv_rule(&small_ip_pkt), "");
}

/*
 * Example 2 in NPF_RULE() documentation.
 */

static NPF_SIZE_MIN(minsize_201, 201);
static NPF_ETH_TYPE_UNMATCH(not_ip_packet, NET_ETH_PTYPE_IP);

static NPF_RULE(reject_big_pkts, NET_DROP, minsize_201);
static NPF_RULE(reject_non_ip, NET_DROP, not_ip_packet);

ZTEST(net_pkt_filter_test_suite, test_npf_example2)
{
	/* install filter rules */
	npf_append_recv_rule(&reject_big_pkts);
	npf_append_recv_rule(&reject_non_ip);
	npf_append_recv_rule(&npf_default_ok);

	test_npf_example_common();

	/* remove filter rules */
	zassert_true(npf_remove_all_recv_rules(), "");
	zassert_false(npf_remove_all_recv_rules(), "");
}

/*
 * Ethernet MAC address filtering
 */

static const struct net_eth_addr mac_address_list_init[4] = {
	{ { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11 } },
	{ { 0x22, 0x22, 0x22, 0x22, 0x22, 0x22 } },
	{ { 0x33, 0x33, 0x33, 0x33, 0x33, 0x33 } },
	{ { 0x44, 0x44, 0x44, 0x44, 0x44, 0x44 } },
};

/* The test puts other addresses into this list */
static struct net_eth_addr mac_address_list[ARRAY_SIZE(mac_address_list_init)];

static NPF_ETH_SRC_ADDR_MATCH(matched_src_addr, mac_address_list);
static NPF_ETH_DST_ADDR_MATCH(matched_dst_addr, mac_address_list);
static NPF_ETH_SRC_ADDR_UNMATCH(unmatched_src_addr, mac_address_list);
static NPF_ETH_DST_ADDR_UNMATCH(unmatched_dst_addr, mac_address_list);

static NPF_RULE(accept_matched_src_addr, NET_OK, matched_src_addr);
static NPF_RULE(accept_unmatched_src_addr, NET_OK, unmatched_src_addr);
static NPF_RULE(accept_matched_dst_addr, NET_OK, matched_dst_addr);
static NPF_RULE(accept_unmatched_dst_addr, NET_OK, unmatched_dst_addr);

static void test_npf_eth_mac_address(void)
{
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, dummy_iface_a);

	/* The addresses of the packet must not be in the list to begin with,
	 * also when the test has run before.
	 */
	memcpy(mac_address_list, mac_address_list_init, sizeof(mac_address_list));

	/* make sure pkt is initially accepted */
	zassert_true(net_pkt_filter_recv_ok(pkt), "");

	/* let's test "OK" cases by making "drop" the default */
	npf_append_recv_rule(&npf_default_drop);

	/* validate missing src address */
	npf_insert_recv_rule(&accept_unmatched_src_addr);
	npf_insert_recv_rule(&accept_matched_src_addr);
	zassert_true(net_pkt_filter_recv_ok(pkt), "");
	zassert_true(npf_remove_recv_rule(&accept_unmatched_src_addr), "");
	zassert_false(net_pkt_filter_recv_ok(pkt), "");

	/* insert known src address in the lot */
	mac_address_list[1] = ETH_SRC_ADDR;
	zassert_true(net_pkt_filter_recv_ok(pkt), "");
	npf_insert_recv_rule(&accept_unmatched_src_addr);
	zassert_true(net_pkt_filter_recv_ok(pkt), "");
	zassert_true(npf_remove_recv_rule(&accept_matched_src_addr), "");
	zassert_false(net_pkt_filter_recv_ok(pkt), "");
	zassert_true(npf_remove_recv_rule(&accept_unmatched_src_addr), "");

	/* validate missing dst address */
	npf_insert_recv_rule(&accept_unmatched_dst_addr);
	npf_insert_recv_rule(&accept_matched_dst_addr);
	zassert_true(net_pkt_filter_recv_ok(pkt), "");
	zassert_true(npf_remove_recv_rule(&accept_unmatched_dst_addr), "");
	zassert_false(net_pkt_filter_recv_ok(pkt), "");

	/* insert known dst address in the lot */
	mac_address_list[2] = ETH_DST_ADDR;
	zassert_true(net_pkt_filter_recv_ok(pkt), "");
	npf_insert_recv_rule(&accept_unmatched_dst_addr);
	zassert_true(net_pkt_filter_recv_ok(pkt), "");
	zassert_true(npf_remove_recv_rule(&accept_matched_dst_addr), "");
	zassert_false(net_pkt_filter_recv_ok(pkt), "");
	zassert_true(npf_remove_recv_rule(&accept_unmatched_dst_addr), "");

	net_pkt_unref(pkt);
}

static NPF_ETH_SRC_ADDR_MASK_MATCH(matched_src_addr_mask, mac_address_list,
				   0xff, 0xff, 0xff, 0xff, 0xff, 0x00);
static NPF_RULE(accept_matched_src_addr_mask, NET_OK, matched_src_addr_mask);

static void test_npf_eth_mac_addr_mask(void)
{
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, dummy_iface_a);

	/* test standard match rule from previous test */
	npf_insert_recv_rule(&npf_default_drop);
	npf_insert_recv_rule(&accept_matched_src_addr);
	zassert_true(net_pkt_filter_recv_ok(pkt), "");

	/* clobber one nibble of matching address from previous test */
	mac_address_list[1].addr[5] = 0x00;
	zassert_false(net_pkt_filter_recv_ok(pkt), "");

	/* insert masked address match rule */
	npf_insert_recv_rule(&accept_matched_src_addr_mask);
	zassert_true(net_pkt_filter_recv_ok(pkt), "");

	/* cleanup */
	zassert_true(npf_remove_all_recv_rules(), "");

	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_address_mask)
{
	test_npf_eth_mac_address();
	test_npf_eth_mac_addr_mask();
}

/*
 * IP address filtering
 */

static struct net_in_addr ipv4_address_list[4] = {
	{ { { 192, 168, 1, 1 } } },
	{ { { 192, 0, 2, 1 } } },
	{ { { 172, 16, 0, 1 } } },
	{ { { 10, 49, 0, 252 } } }
};

static struct net_in6_addr ipv6_address_list[4] = {
	{ { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1 } } },
	{ { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1 } } },
	{ { { 0x20, 0x01, 0x0d, 0xb8, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1 } } },
	{ { { 0x20, 0x01, 0x0d, 0xb8, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1 } } },
};

static NPF_IP_SRC_ADDR_ALLOWLIST(allowlist_ipv4_src_addr, (void *)ipv4_address_list,
					 ARRAY_SIZE(ipv4_address_list), NET_AF_INET);
static NPF_IP_SRC_ADDR_BLOCKLIST(blocklist_ipv4_src_addr, (void *)ipv4_address_list,
					 ARRAY_SIZE(ipv4_address_list), NET_AF_INET);

static NPF_RULE(ipv4_allowlist, NET_OK, allowlist_ipv4_src_addr);
static NPF_RULE(ipv4_blocklist, NET_OK, blocklist_ipv4_src_addr);

ZTEST(net_pkt_filter_test_suite, test_npf_ipv4_address_filtering)
{
	struct net_in_addr dst = { { { 192, 168, 2, 1 } } };
	struct net_in_addr bad_addr = { { { 192, 168, 2, 3 } } };
	struct net_pkt *pkt_v4 = build_test_ip_pkt(&ipv4_address_list[0], &dst, NET_AF_INET,
						   dummy_iface_a);
	struct net_pkt *pkt_v6 = build_test_ip_pkt(&ipv6_address_list[0], &ipv6_address_list[1],
						   NET_AF_INET6, dummy_iface_a);

	/* make sure pkt is initially accepted */
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v4), "");
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v6), "");

	/* validate allowlist */
	npf_insert_ipv4_recv_rule(&ipv4_allowlist);

	for (int it = 0; it < ARRAY_SIZE(ipv4_address_list); it++) {
		memcpy((struct net_in_addr *)NET_IPV4_HDR(pkt_v4)->src, &ipv4_address_list[it],
		       sizeof(struct net_in_addr));
		zassert_true(net_pkt_filter_ip_recv_ok(pkt_v4), "");
	}

	/* And one not listed */
	memcpy((struct net_in_addr *)NET_IPV4_HDR(pkt_v4)->src,
				 &bad_addr, sizeof(struct net_in_addr));
	zassert_false(net_pkt_filter_ip_recv_ok(pkt_v4), "");
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v6), "");

	/* Prepare new test */
	zassert_true(npf_remove_all_ipv4_recv_rules(), "");

	/* make sure pkt is initially accepted */
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v4), "");
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v6), "");

	/* validate blocklist */
	npf_insert_ipv4_recv_rule(&ipv4_blocklist);

	for (int it = 0; it < ARRAY_SIZE(ipv4_address_list); it++) {
		memcpy((struct net_in_addr *)NET_IPV4_HDR(pkt_v4)->src, &ipv4_address_list[it],
		       sizeof(struct net_in_addr));
		zassert_false(net_pkt_filter_ip_recv_ok(pkt_v4), "");
	}

	/* And one not listed */
	memcpy((struct net_in_addr *)NET_IPV4_HDR(pkt_v4)->src,
				 &bad_addr, sizeof(struct net_in_addr));
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v4), "");

	zassert_true(npf_remove_all_ipv4_recv_rules(), "");
	net_pkt_unref(pkt_v6);
	net_pkt_unref(pkt_v4);
}

static NPF_IP_SRC_ADDR_ALLOWLIST(allowlist_ipv6_src_addr, (void *)ipv6_address_list,
					 ARRAY_SIZE(ipv6_address_list), NET_AF_INET6);
static NPF_IP_SRC_ADDR_BLOCKLIST(blocklist_ipv6_src_addr, (void *)ipv6_address_list,
					 ARRAY_SIZE(ipv6_address_list), NET_AF_INET6);

static NPF_RULE(ipv6_allowlist, NET_OK, allowlist_ipv6_src_addr);
static NPF_RULE(ipv6_blocklist, NET_OK, blocklist_ipv6_src_addr);

ZTEST(net_pkt_filter_test_suite, test_npf_ipv6_address_filtering)
{
	struct net_in6_addr dst = { { { 0xfe, 0x80, 0x43, 0xb8, 0, 0, 0, 0,
					  0, 0, 0, 0xf2, 0xaa, 0x29, 0x02, 0x04 } } };
	struct net_in6_addr bad_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 8, 0, 0, 0,
					  0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	struct net_pkt *pkt_v6 = build_test_ip_pkt(&ipv6_address_list[0], &dst, NET_AF_INET6,
						   dummy_iface_a);
	struct net_pkt *pkt_v4 = build_test_ip_pkt(&ipv4_address_list[0], &ipv4_address_list[1],
						   NET_AF_INET, dummy_iface_a);

	/* make sure pkt is initially accepted */
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v4), "");
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v6), "");

	/* validate allowlist */
	npf_insert_ipv6_recv_rule(&ipv6_allowlist);

	for (int it = 0; it < ARRAY_SIZE(ipv6_address_list); it++) {
		memcpy((struct net_in6_addr *)NET_IPV6_HDR(pkt_v6)->src,
				 &ipv6_address_list[it], sizeof(struct net_in6_addr));
		zassert_true(net_pkt_filter_ip_recv_ok(pkt_v6), "");
	}

	/* And one not listed */
	memcpy((struct net_in6_addr *)NET_IPV6_HDR(pkt_v6)->src,
				 &bad_addr, sizeof(struct net_in6_addr));
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v4), "");
	zassert_false(net_pkt_filter_ip_recv_ok(pkt_v6), "");

	/* Prepare new test */
	zassert_true(npf_remove_all_ipv6_recv_rules(), "");

	/* make sure pkt is initially accepted */
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v4), "");
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v6), "");

	/* validate blocklist */
	npf_insert_ipv6_recv_rule(&ipv6_blocklist);

	for (int it = 0; it < ARRAY_SIZE(ipv6_address_list); it++) {
		memcpy((struct net_in6_addr *)NET_IPV6_HDR(pkt_v6)->src,
				 &ipv6_address_list[it], sizeof(struct net_in6_addr));
		zassert_false(net_pkt_filter_ip_recv_ok(pkt_v6), "");
	}

	/* And one not listed */
	memcpy((struct net_in6_addr *)NET_IPV4_HDR(pkt_v6)->src,
				 &bad_addr, sizeof(struct net_in6_addr));
	zassert_true(net_pkt_filter_ip_recv_ok(pkt_v6), "");

	zassert_true(npf_remove_all_ipv6_recv_rules(), "");
	net_pkt_unref(pkt_v6);
	net_pkt_unref(pkt_v4);
}

ZTEST(net_pkt_filter_test_suite, test_npf_ip_address_family)
{
	/* Lists of one address, so that reading the IPv4 list as an IPv6
	 * address stays inside ipv4_address_list.
	 */
	static NPF_IP_SRC_ADDR_ALLOWLIST(allow_v4, (void *)ipv4_address_list, 1, NET_AF_INET);
	static NPF_IP_SRC_ADDR_BLOCKLIST(block_v4, (void *)ipv4_address_list, 1, NET_AF_INET);
	static NPF_IP_SRC_ADDR_ALLOWLIST(allow_v6, (void *)ipv6_address_list, 1, NET_AF_INET6);
	static NPF_IP_SRC_ADDR_BLOCKLIST(block_v6, (void *)ipv6_address_list, 1, NET_AF_INET6);
	static NPF_RULE(accept_v4, NET_OK, allow_v4);
	static NPF_RULE(accept_v6, NET_OK, allow_v6);
	static NPF_RULE(drop_others, NET_DROP, block_v4, block_v6);
	struct net_pkt *pkt_v4 = build_test_ip_pkt(&ipv4_address_list[1], &ipv4_address_list[2],
						   NET_AF_INET, dummy_iface_a);
	struct net_pkt *pkt_v6 = build_test_ip_pkt(&ipv6_address_list[1], &ipv6_address_list[2],
						   NET_AF_INET6, dummy_iface_a);

	BUILD_ASSERT(sizeof(ipv4_address_list) == sizeof(struct net_in6_addr));

	/* Give the packets the source address that a condition would find if
	 * it read the list of the other family as addresses of the family of
	 * the packet: the four IPv4 addresses as one IPv6 address, and the
	 * start of the first IPv6 address as an IPv4 address. A packet is in
	 * no list of the other family, so the allowlists are false and the
	 * blocklists are true for these packets.
	 */
	memcpy(NET_IPV6_HDR(pkt_v6)->src, ipv4_address_list, sizeof(struct net_in6_addr));
	memcpy(NET_IPV4_HDR(pkt_v4)->src, ipv6_address_list, sizeof(struct net_in_addr));
	zassert_false(allow_v4.test.fn(&allow_v4.test, pkt_v6));
	zassert_false(allow_v6.test.fn(&allow_v6.test, pkt_v4));
	zassert_true(block_v4.test.fn(&block_v4.test, pkt_v6));
	zassert_true(block_v6.test.fn(&block_v6.test, pkt_v4));

	/* A rule per family accepts the addresses of both lists and no others */
	npf_append_send_rule(&accept_v4);
	npf_append_send_rule(&accept_v6);
	zassert_false(net_pkt_filter_send_ok(pkt_v4));
	zassert_false(net_pkt_filter_send_ok(pkt_v6));

	memcpy(NET_IPV4_HDR(pkt_v4)->src, &ipv4_address_list[0], sizeof(struct net_in_addr));
	memcpy(NET_IPV6_HDR(pkt_v6)->src, &ipv6_address_list[0], sizeof(struct net_in6_addr));
	zassert_true(net_pkt_filter_send_ok(pkt_v4));
	zassert_true(net_pkt_filter_send_ok(pkt_v6));

	zassert_true(npf_remove_send_rule(&accept_v4));
	zassert_true(npf_remove_send_rule(&accept_v6));

	/* A rule with the blocklists of both families drops all other addresses */
	npf_append_send_rule(&drop_others);
	npf_append_send_rule(&npf_default_ok);
	zassert_true(net_pkt_filter_send_ok(pkt_v4));
	zassert_true(net_pkt_filter_send_ok(pkt_v6));

	memcpy(NET_IPV4_HDR(pkt_v4)->src, &ipv4_address_list[1], sizeof(struct net_in_addr));
	memcpy(NET_IPV6_HDR(pkt_v6)->src, &ipv6_address_list[1], sizeof(struct net_in6_addr));
	zassert_false(net_pkt_filter_send_ok(pkt_v4));
	zassert_false(net_pkt_filter_send_ok(pkt_v6));

	zassert_true(npf_remove_send_rule(&drop_others));
	zassert_true(npf_remove_send_rule(&npf_default_ok));
	net_pkt_unref(pkt_v6);
	net_pkt_unref(pkt_v4);
}

static NPF_ETH_VLAN_TYPE_MATCH(vlan_ip_packet, NET_ETH_PTYPE_IP);
static NPF_RULE(vlan_small_ip_pkt, NET_OK, vlan_ip_packet, maxsize_200);

static void test_npf_example_vlan_common(void)
{
	struct net_pkt *pkt;

	/* test small IP packet */
	pkt = build_vlan_test_pkt(NET_ETH_PTYPE_IP, 100, dummy_iface_a);
	zassert_true(net_pkt_filter_recv_ok(pkt), "");
	net_pkt_unref(pkt);

	/* test "big" IP packet */
	pkt = build_vlan_test_pkt(NET_ETH_PTYPE_IP, 300, dummy_iface_a);
	zassert_false(net_pkt_filter_recv_ok(pkt), "");
	net_pkt_unref(pkt);

	/* test "small" non-IP packet */
	pkt = build_vlan_test_pkt(NET_ETH_PTYPE_ARP, 100, dummy_iface_a);
	zassert_false(net_pkt_filter_recv_ok(pkt), "");
	net_pkt_unref(pkt);

	/* test "big" non-IP packet */
	pkt = build_vlan_test_pkt(NET_ETH_PTYPE_ARP, 300, dummy_iface_a);
	zassert_false(net_pkt_filter_recv_ok(pkt), "");
	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_vlan_filtering)
{
	/* install filter rules */
	npf_insert_recv_rule(&npf_default_drop);
	npf_insert_recv_rule(&vlan_small_ip_pkt);

	test_npf_example_vlan_common();

	/* remove filter rules */
	zassert_true(npf_remove_recv_rule(&npf_default_drop), "");
	zassert_true(npf_remove_recv_rule(&vlan_small_ip_pkt), "");
}

/*
 * Ethernet conditions on interfaces with and without an Ethernet header
 */

static void non_eth_iface_init(struct net_if *iface)
{
	ARG_UNUSED(iface);
}

static int non_eth_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static DEVICE_API(dummy, non_eth_api_funcs) = {
	.iface_api.init = non_eth_iface_init,
	.send = non_eth_send,
};

NET_DEVICE_INIT(non_eth_iface, "non_eth", NULL, NULL, NULL, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &non_eth_api_funcs, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), NET_ETH_MTU);
#define non_eth_iface NET_IF_GET(non_eth_iface, 0)

static NPF_ETH_VLAN_TYPE_UNMATCH(vlan_not_ip_packet, NET_ETH_PTYPE_IP);

ZTEST(net_pkt_filter_test_suite, test_npf_eth_no_eth_hdr)
{
	struct net_in_addr loopback = { { { 127, 0, 0, 1 } } };
	uint8_t short_frame[sizeof(struct net_eth_hdr) - 1] = { 0 };
	struct net_pkt *pkt;

	/* A packet of an interface without a link layer header starts with
	 * its IP header. Read as an Ethernet header, its type would be 0x7f00
	 * from the source address, and so not IP.
	 */
	pkt = build_test_ip_pkt(&loopback, &loopback, NET_AF_INET, non_eth_iface);

	zexpect_false(ip_packet.test.fn(&ip_packet.test, pkt));
	zexpect_false(not_ip_packet.test.fn(&not_ip_packet.test, pkt));
	zexpect_false(vlan_ip_packet.test.fn(&vlan_ip_packet.test, pkt));
	zexpect_false(vlan_not_ip_packet.test.fn(&vlan_not_ip_packet.test, pkt));
	zexpect_false(matched_src_addr.test.fn(&matched_src_addr.test, pkt));
	zexpect_false(unmatched_src_addr.test.fn(&unmatched_src_addr.test, pkt));
	zexpect_false(matched_dst_addr.test.fn(&matched_dst_addr.test, pkt));
	zexpect_false(unmatched_dst_addr.test.fn(&unmatched_dst_addr.test, pkt));

	/* The rules of example 2 drop the packets that are not IP only */
	npf_append_recv_rule(&reject_big_pkts);
	npf_append_recv_rule(&reject_non_ip);
	npf_append_recv_rule(&npf_default_ok);
	zexpect_true(net_pkt_filter_recv_ok(pkt));
	zassert_true(npf_remove_all_recv_rules());

	net_pkt_unref(pkt);

	/* A frame of an Ethernet interface that is too short for the header
	 * matches no type, so it is unmatched.
	 */
	pkt = net_pkt_rx_alloc_with_buffer(dummy_iface_a, sizeof(short_frame), NET_AF_UNSPEC, 0,
					   K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, short_frame, sizeof(short_frame)));

	zexpect_false(ip_packet.test.fn(&ip_packet.test, pkt));
	zexpect_true(not_ip_packet.test.fn(&not_ip_packet.test, pkt));

	net_pkt_unref(pkt);
}

static struct net_if *find_virtual_iface(enum virtual_interface_caps caps)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL) &&
		    (net_virtual_get_iface_capabilities(iface) & caps) != 0) {
			return iface;
		}
	}

	return NULL;
}

ZTEST(net_pkt_filter_test_suite, test_npf_eth_vlan_and_bridge_iface)
{
	static const enum virtual_interface_caps caps[] = {
		VIRTUAL_INTERFACE_VLAN,
		VIRTUAL_INTERFACE_BRIDGE,
	};

	/* The Ethernet L2 passes a frame to a VLAN or a bridge interface with
	 * its Ethernet header, so the conditions apply to it.
	 */
	ARRAY_FOR_EACH(caps, i) {
		struct net_if *iface = find_virtual_iface(caps[i]);
		struct net_pkt *pkt;

		zassert_not_null(iface, "No virtual interface with capabilities 0x%x", caps[i]);

		pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, iface);
		zexpect_true(ip_packet.test.fn(&ip_packet.test, pkt));
		zexpect_false(not_ip_packet.test.fn(&not_ip_packet.test, pkt));
		net_pkt_unref(pkt);

		pkt = build_test_pkt(NET_ETH_PTYPE_ARP, 100, iface);
		zexpect_false(ip_packet.test.fn(&ip_packet.test, pkt));
		zexpect_true(not_ip_packet.test.fn(&not_ip_packet.test, pkt));
		net_pkt_unref(pkt);
	}
}

/* A virtual interface that carries Ethernet frames, such as an L2 tunnel */
static void eth_tunnel_iface_init(struct net_if *iface)
{
	ARG_UNUSED(iface);
}

static enum virtual_interface_caps eth_tunnel_get_capabilities(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return VIRTUAL_INTERFACE_VPN;
}

static int eth_tunnel_send(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	return -ENOTSUP;
}

static DEVICE_API(virtual_interface, eth_tunnel_api) = {
	.iface_api.init = eth_tunnel_iface_init,
	.get_capabilities = eth_tunnel_get_capabilities,
	.send = eth_tunnel_send,
};

NET_VIRTUAL_INTERFACE_INIT(eth_tunnel, "eth_tunnel", NULL, NULL, NULL, NULL,
			   CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &eth_tunnel_api, NET_ETH_MTU);
#define eth_tunnel_iface NET_IF_GET(eth_tunnel, 0)

/* An L2 of its own with Ethernet framing, such as one out of tree */
#define NPF_TEST_ETH_L2_CTX_TYPE void *

static enum net_verdict npf_test_eth_l2_recv(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	return NET_DROP;
}

static int npf_test_eth_l2_send(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	return -ENOTSUP;
}

static enum net_l2_flags npf_test_eth_l2_flags(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return NET_L2_ETHERNET_FRAMES;
}

NET_L2_INIT(NPF_TEST_ETH_L2, npf_test_eth_l2_recv, npf_test_eth_l2_send, NULL,
	    npf_test_eth_l2_flags);

NET_DEVICE_INIT(own_l2_iface, "own_l2", NULL, NULL, NULL, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &non_eth_api_funcs, NPF_TEST_ETH_L2,
		NET_L2_GET_CTX_TYPE(NPF_TEST_ETH_L2), NET_ETH_MTU);
#define own_l2_iface NET_IF_GET(own_l2_iface, 0)

static void check_eth_conditions(struct net_if *iface, bool has_eth_hdr)
{
	struct net_pkt *pkt;

	pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, iface);
	zexpect_equal(ip_packet.test.fn(&ip_packet.test, pkt), has_eth_hdr);
	zexpect_false(not_ip_packet.test.fn(&not_ip_packet.test, pkt));
	net_pkt_unref(pkt);

	pkt = build_test_pkt(NET_ETH_PTYPE_ARP, 100, iface);
	zexpect_false(ip_packet.test.fn(&ip_packet.test, pkt));
	zexpect_equal(not_ip_packet.test.fn(&not_ip_packet.test, pkt), has_eth_hdr);
	zexpect_false(matched_src_addr.test.fn(&matched_src_addr.test, pkt));
	zexpect_equal(unmatched_src_addr.test.fn(&unmatched_src_addr.test, pkt), has_eth_hdr);
	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_eth_frames_flag)
{
	enum net_l2_flags flags;

	/* A virtual interface has no Ethernet header until it declares one */
	flags = net_virtual_set_flags(eth_tunnel_iface, 0);
	check_eth_conditions(eth_tunnel_iface, false);

	(void)net_virtual_set_flags(eth_tunnel_iface, NET_L2_ETHERNET_FRAMES);
	check_eth_conditions(eth_tunnel_iface, true);

	(void)net_virtual_set_flags(eth_tunnel_iface, flags);

	/* An L2 of its own declares it in its flags */
	check_eth_conditions(own_l2_iface, true);
}

ZTEST(net_pkt_filter_test_suite, test_npf_eth_send_no_eth_hdr)
{
	struct net_in_addr src = { { { 192, 0, 2, 1 } } };
	struct net_in_addr dst = { { { 192, 0, 2, 2 } } };
	struct net_pkt *pkt;

	npf_append_send_rule(&reject_non_ip);
	npf_append_send_rule(&npf_default_ok);

	/* The send rules see an IP packet before the Ethernet L2 builds its
	 * header. Read as an Ethernet header, its IP header would give the
	 * type 0xc000 from the source address, and so not IP.
	 */
	pkt = build_test_ip_pkt(&src, &dst, NET_AF_INET, dummy_iface_a);
	zexpect_true(net_pkt_filter_send_ok(pkt));
	zexpect_false(net_pkt_is_npf_send(pkt));
	net_pkt_unref(pkt);

	/* The frame of a raw packet socket has its Ethernet header */
	pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, dummy_iface_a);
	net_pkt_set_family(pkt, NET_AF_PACKET);
	zexpect_true(net_pkt_filter_send_ok(pkt));
	net_pkt_unref(pkt);

	pkt = build_test_pkt(NET_ETH_PTYPE_ARP, 100, dummy_iface_a);
	net_pkt_set_family(pkt, NET_AF_PACKET);
	zexpect_false(net_pkt_filter_send_ok(pkt));
	net_pkt_unref(pkt);

	/* So has a frame that a bridge forwards */
	pkt = build_test_pkt(NET_ETH_PTYPE_ARP, 100, dummy_iface_a);
	net_pkt_set_l2_bridged(pkt, true);
	zexpect_false(net_pkt_filter_send_ok(pkt));
	net_pkt_unref(pkt);

	zassert_true(npf_remove_all_send_rules());
}

static struct net_eth_addr sent_addr[1];
static NPF_ETH_SRC_ADDR_MATCH(match_sent_src, sent_addr);
static NPF_ETH_SRC_ADDR_UNMATCH(unmatch_sent_src, sent_addr);
static NPF_ETH_DST_ADDR_MATCH(match_sent_dst, sent_addr);
static NPF_ETH_DST_ADDR_UNMATCH(unmatch_sent_dst, sent_addr);
static NPF_ETH_TYPE_MATCH(match_sent_type, 0);
static NPF_ETH_TYPE_UNMATCH(unmatch_sent_type, 0);
static NPF_ETH_VLAN_TYPE_MATCH(match_sent_vlan_type, 0);
static NPF_ETH_VLAN_TYPE_UNMATCH(unmatch_sent_vlan_type, 0);

/* A rule that applies one condition, to evaluate it as a send rule */
static NPF_RULE(eval_send_rule, NET_OK, match_sent_src);

static bool eval_send(struct npf_test *test, struct net_pkt *pkt)
{
	bool result;

	eval_send_rule.tests[0] = test;
	npf_append_send_rule(&eval_send_rule);
	npf_append_send_rule(&npf_default_drop);

	result = net_pkt_filter_send_ok(pkt);

	zassert_true(npf_remove_all_send_rules());

	return result;
}

/* An IP packet as the IP layer passes it on, with the type that its finalize
 * step sets for the L2.
 */
static struct net_pkt *build_send_ip_pkt(void *src, void *dst, net_sa_family_t family)
{
	struct net_pkt *pkt = build_test_ip_pkt(src, dst, family, dummy_iface_a);

	net_pkt_set_ll_proto_type(pkt,
				  family == NET_AF_INET ? NET_ETH_PTYPE_IP : NET_ETH_PTYPE_IPV6);

	return pkt;
}

/* A send rule that copies the watched packet as the send rules see it. A
 * packet sent through a VLAN interface passes the send rules twice: on the
 * VLAN interface, and then on the Ethernet one with its tag set.
 */
#define MAX_FILTER_PASSES 2
static struct net_pkt *filtered_copy[MAX_FILTER_PASSES];
static size_t filtered_copies;

static bool copy_filtered_pkt(struct npf_test *test, struct net_pkt *pkt)
{
	ARG_UNUSED(test);

	if (pkt == sent_pkt_watched && filtered_copies < ARRAY_SIZE(filtered_copy)) {
		filtered_copy[filtered_copies] = net_pkt_clone(pkt, K_NO_WAIT);
		filtered_copies++;
	}

	return false;
}

static struct {
	struct npf_test test;
} copy_filtered = { .test.fn = copy_filtered_pkt };
static NPF_RULE(copy_filtered_rule, NET_OK, copy_filtered);

/* Check that the conditions find in a packet, as the send rules saw it before
 * the L2 built the header, what the L2 then put in the header.
 */
static void expect_conditions_as_sent(struct net_pkt *copy)
{
	/* The Ethernet type is where the VLAN header starts */
	bool is_vlan = sent_hdr.vlan.tpid == net_htons(NET_ETH_PTYPE_VLAN);

	sent_addr[0] = sent_hdr.src;
	zexpect_true(eval_send(&match_sent_src.test, copy));
	zexpect_false(eval_send(&unmatch_sent_src.test, copy));

	sent_addr[0] = sent_hdr.dst;
	zexpect_true(eval_send(&match_sent_dst.test, copy));
	zexpect_false(eval_send(&unmatch_sent_dst.test, copy));

	match_sent_type.type = sent_hdr.vlan.tpid;
	unmatch_sent_type.type = sent_hdr.vlan.tpid;
	zexpect_true(eval_send(&match_sent_type.test, copy));
	zexpect_false(eval_send(&unmatch_sent_type.test, copy));

	match_sent_vlan_type.type = sent_hdr.type;
	unmatch_sent_vlan_type.type = sent_hdr.type;
	zexpect_equal(eval_send(&match_sent_vlan_type.test, copy), is_vlan);
	zexpect_equal(eval_send(&unmatch_sent_vlan_type.test, copy), !is_vlan);
}

/* Send the packet, and check every pass of the send rules over it against the
 * frame that the Ethernet L2 gives to the driver.
 */
static void expect_send_conditions_as_sent(struct net_pkt *pkt, size_t passes)
{
	npf_append_send_rule(&copy_filtered_rule);
	npf_append_send_rule(&npf_default_ok);

	filtered_copies = 0;
	sent_hdr_len = 0;
	sent_pkt_watched = pkt;
	zassert_ok(net_send_data(pkt));
	zassert_true(WAIT_FOR(sent_hdr_len > 0U, USEC_PER_SEC, k_msleep(1)));
	sent_pkt_watched = NULL;
	zassert_true(npf_remove_all_send_rules());
	zassert_equal(sent_hdr_len, sizeof(sent_hdr));
	zassert_equal(filtered_copies, passes);

	for (size_t i = 0; i < filtered_copies; i++) {
		zassert_not_null(filtered_copy[i]);
		expect_conditions_as_sent(filtered_copy[i]);
		net_pkt_unref(filtered_copy[i]);
	}
}

ZTEST(net_pkt_filter_test_suite, test_npf_eth_send_metadata)
{
	struct net_eth_addr peer = { { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x42 } };
	struct net_in_addr src = { { { 192, 0, 2, 1 } } };
	struct net_in_addr unicast = { { { 192, 0, 2, 2 } } };
	struct net_in_addr mcast = { { { 224, 0, 0, 251 } } };
	struct net_in_addr bcast = { { { 255, 255, 255, 255 } } };
	struct net_in6_addr src6 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					 0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	struct net_in6_addr mcast6 = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0,
					   0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	struct net_pkt *pkt;

	/* IPv4 multicast and broadcast go to an address that the L2 derives */
	pkt = build_send_ip_pkt(&src, &mcast, NET_AF_INET);
	expect_send_conditions_as_sent(pkt, 1);

	pkt = build_send_ip_pkt(&src, &bcast, NET_AF_INET);
	expect_send_conditions_as_sent(pkt, 1);

	pkt = build_send_ip_pkt(&src6, &mcast6, NET_AF_INET6);
	expect_send_conditions_as_sent(pkt, 1);

	/* A unicast packet whose neighbor is known goes to that address */
	pkt = build_send_ip_pkt(&src, &unicast, NET_AF_INET);
	(void)net_linkaddr_set(net_pkt_lladdr_dst(pkt), peer.addr, sizeof(peer));
	expect_send_conditions_as_sent(pkt, 1);

	/* A priority tagged packet goes with a VLAN header */
	pkt = build_send_ip_pkt(&src, &mcast, NET_AF_INET);
	net_pkt_set_vlan_tag(pkt, NET_VLAN_TAG_PRIORITY);
	expect_send_conditions_as_sent(pkt, 1);

	/* Without ARP an IPv4 unicast packet goes to the broadcast address */
	if (!IS_ENABLED(CONFIG_NET_ARP)) {
		pkt = build_send_ip_pkt(&src, &unicast, NET_AF_INET);
		expect_send_conditions_as_sent(pkt, 1);
	}

	/* Before ARP has resolved the address of an IPv4 unicast packet, no
	 * destination test applies to it.
	 */
	pkt = build_send_ip_pkt(&src, &unicast, NET_AF_INET);
	sent_addr[0] = peer;
	if (IS_ENABLED(CONFIG_NET_ARP)) {
		zexpect_false(eval_send(&match_sent_dst.test, pkt));
		zexpect_false(eval_send(&unmatch_sent_dst.test, pkt));
	}

	/* The L2 does not send a packet without a type, so no test applies */
	net_pkt_set_ll_proto_type(pkt, 0U);
	zexpect_false(eval_send(&ip_packet.test, pkt));
	zexpect_false(eval_send(&not_ip_packet.test, pkt));
	zexpect_false(eval_send(&vlan_ip_packet.test, pkt));
	zexpect_false(eval_send(&vlan_not_ip_packet.test, pkt));
	zexpect_false(eval_send(&match_sent_src.test, pkt));
	zexpect_false(eval_send(&unmatch_sent_src.test, pkt));
	zexpect_false(eval_send(&match_sent_dst.test, pkt));
	zexpect_false(eval_send(&unmatch_sent_dst.test, pkt));

	/* A VLAN interface tags all of its packets */
	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);
	net_pkt_set_iface(pkt, find_virtual_iface(VIRTUAL_INTERFACE_VLAN));
	zexpect_false(eval_send(&ip_packet.test, pkt));
	zexpect_true(eval_send(&vlan_ip_packet.test, pkt));
	net_pkt_unref(pkt);

	/* The rules of example 1 keep an IP packet that is sent */
	npf_insert_send_rule(&npf_default_drop);
	npf_insert_send_rule(&small_ip_pkt);

	pkt = build_send_ip_pkt(&src, &unicast, NET_AF_INET);
	zexpect_true(net_pkt_filter_send_ok(pkt));
	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_ARP);
	zexpect_false(net_pkt_filter_send_ok(pkt));
	net_pkt_unref(pkt);

	zassert_true(npf_remove_all_send_rules());
}

#define TEST_VLAN_TAG 100

ZTEST(net_pkt_filter_test_suite, test_npf_eth_send_vlan_iface)
{
	struct net_in_addr src = { { { 198, 51, 100, 1 } } };
	struct net_in_addr netmask = { { { 255, 255, 255, 0 } } };
	struct net_in_addr bcast = { { { 198, 51, 100, 255 } } };
	struct net_in_addr mcast = { { { 224, 0, 0, 251 } } };
	struct net_if *vlan_iface;
	struct net_pkt *pkt;

	zassert_ok(net_eth_vlan_enable(dummy_iface_a, TEST_VLAN_TAG));
	vlan_iface = net_eth_get_vlan_iface(dummy_iface_a, TEST_VLAN_TAG);
	zassert_not_null(vlan_iface);
	zassert_ok(net_if_up(vlan_iface));
	zassert_true(WAIT_FOR(net_if_is_up(vlan_iface), USEC_PER_SEC, k_msleep(1)));

	zassert_not_null(net_if_ipv4_addr_add(vlan_iface, &src, NET_ADDR_MANUAL, 0));
	zassert_true(net_if_ipv4_set_netmask_by_addr(vlan_iface, &src, &netmask));

	/* A packet of the VLAN interface passes the send rules on it, and then
	 * on the Ethernet interface with the tag of the VLAN set.
	 */
	pkt = build_test_ip_pkt(&src, &mcast, NET_AF_INET, vlan_iface);
	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);
	expect_send_conditions_as_sent(pkt, 2);
	zexpect_equal(net_eth_vlan_get_vid(net_ntohs(sent_hdr.vlan.tci)), TEST_VLAN_TAG);

	/* The broadcast address of the VLAN interface goes to the Ethernet
	 * broadcast address.
	 */
	pkt = build_test_ip_pkt(&src, &bcast, NET_AF_INET, vlan_iface);
	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);
	expect_send_conditions_as_sent(pkt, 2);
	zexpect_mem_equal(&sent_hdr.dst, net_eth_broadcast_addr(), sizeof(sent_hdr.dst));

	zexpect_true(net_if_ipv4_addr_rm(vlan_iface, &src));
	zexpect_ok(net_if_down(vlan_iface));
	zassert_ok(net_eth_vlan_disable(dummy_iface_a, TEST_VLAN_TAG));
}

#if defined(CONFIG_SPIN_VALIDATE)
#define LOCK_HOLDER_STACK_SIZE 1024
static K_THREAD_STACK_DEFINE(lock_holder_stack, LOCK_HOLDER_STACK_SIZE);
static struct k_thread lock_holder_thread;
static K_SEM_DEFINE(iface_locked, 0, 1);

static void hold_iface_lock(void *p1, void *p2, void *p3)
{
	struct net_if *iface = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	net_if_lock(iface);
	k_sem_give(&iface_locked);
	k_msleep(50);
	net_if_unlock(iface);
}
#endif /* CONFIG_SPIN_VALIDATE */

ZTEST(net_pkt_filter_test_suite, test_npf_eth_send_iface_locked)
{
#if defined(CONFIG_SPIN_VALIDATE)
	struct net_in_addr src = { { { 192, 0, 2, 1 } } };
	struct net_in_addr unicast = { { { 192, 0, 2, 2 } } };
	struct net_pkt *pkt;

	/* The destination of an IPv4 unicast packet depends on whether it is a
	 * broadcast address of the interface, which takes the interface lock.
	 * The send rules wait for another thread that holds it without
	 * switching context in the rule list lock.
	 */
	pkt = build_send_ip_pkt(&src, &unicast, NET_AF_INET);

	k_thread_create(&lock_holder_thread, lock_holder_stack,
			K_THREAD_STACK_SIZEOF(lock_holder_stack), hold_iface_lock, dummy_iface_a,
			NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&iface_locked, K_SECONDS(1)));

	sent_addr[0] = *net_eth_broadcast_addr();
	zexpect_equal(eval_send(&match_sent_dst.test, pkt), !IS_ENABLED(CONFIG_NET_ARP));

	zassert_ok(k_thread_join(&lock_holder_thread, K_SECONDS(1)));
	net_pkt_unref(pkt);
#else
	ztest_test_skip();
#endif /* CONFIG_SPIN_VALIDATE */
}

/*
 * Local-in filtering
 *
 * The conditions for the local-in rules use what the IP input stored in the
 * packet, so they are tested with packets that go through the IP input up to
 * the local-in hook.
 */

/* Enough for an IP header, its options or extension headers and a TCP header */
#define TEST_IP_PKT_MAX_LEN 96

#define TEST_ICMP_MSG_LEN 8
#define TEST_UDP_HDR_LEN  8

/* Length of the IPv4 options and of each IPv6 extension header in the tests */
#define TEST_IP_OPTS_LEN 8

#define TEST_IPV4_ADDR      192, 0, 2, 1
#define TEST_IPV4_PEER_ADDR 192, 0, 2, 2
#define TEST_IPV6_ADDR      0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
#define TEST_IPV6_PEER_ADDR 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2

/* What the local-in rules saw of the packets given to the IP input */
struct local_in_test_result {
	/* Packets for which the condition under test was true */
	uint32_t matched;
	/* Packets that reached the local-in hook and did not match */
	uint32_t unmatched;
};

static struct local_in_test_result local_in_result;

static bool local_in_test_count(struct net_pkt *pkt, void *user_data)
{
	uint32_t *counter = user_data;

	ARG_UNUSED(pkt);

	(*counter)++;

	return true;
}

/* Both rules drop the packet, so that it is not answered */
static NPF_LOCAL_IN_MATCH(local_in_test_count_matched, local_in_test_count,
			  &local_in_result.matched);
static NPF_LOCAL_IN_MATCH(local_in_test_count_unmatched, local_in_test_count,
			  &local_in_result.unmatched);
static NPF_RULE(local_in_test_matched, NET_DROP, local_in_test_count_matched,
		local_in_test_count_matched);
static NPF_RULE(local_in_test_unmatched, NET_DROP, local_in_test_count_unmatched);

/* Install the local-in rules that count the packets for which cond is true */
static void local_in_test_start(struct npf_test *cond)
{
	static const struct net_in_addr ipv4_addr = {{{TEST_IPV4_ADDR}}};
	static const struct net_in6_addr ipv6_addr = {{{TEST_IPV6_ADDR}}};
	struct net_if_addr *ifaddr;

	zassert_not_null(net_if_ipv4_addr_add(dummy_iface_a, (struct net_in_addr *)&ipv4_addr,
					      NET_ADDR_MANUAL, 0));

	ifaddr = net_if_ipv6_addr_add(dummy_iface_a, (struct net_in6_addr *)&ipv6_addr,
				      NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr);
	/* Do not wait for the duplicate address detection */
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	local_in_result = (struct local_in_test_result){0};
	local_in_test_matched.tests[0] = cond;

	npf_append_local_in_recv_rule(&local_in_test_matched);
	npf_append_local_in_recv_rule(&local_in_test_unmatched);
}

static struct local_in_test_result local_in_test_stop(void)
{
	zassert_true(npf_remove_all_local_in_recv_rules());

	return local_in_result;
}

/* Give a packet to the IP input. The data from offset split on is put into a
 * buffer of its own.
 */
static void local_in_test_input(net_sa_family_t family, const uint8_t *data, size_t len,
				size_t split)
{
	const size_t part_len[] = {MIN(split, len), len - MIN(split, len)};
	enum net_verdict verdict;
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_on_iface(dummy_iface_a, K_NO_WAIT);
	zassert_not_null(pkt);

	ARRAY_FOR_EACH(part_len, i) {
		struct net_buf *buf;

		if (part_len[i] > 0U) {
			buf = net_pkt_get_frag(pkt, part_len[i], K_NO_WAIT);
			zassert_not_null(buf);
			zassert_true(net_buf_tailroom(buf) >= part_len[i]);

			net_buf_add_mem(buf, data, part_len[i]);
			net_pkt_frag_add(pkt, buf);
			data += part_len[i];
		}
	}

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	verdict = (family == NET_AF_INET) ? net_ipv4_input(pkt) : net_ipv6_input(pkt);
	if (verdict == NET_DROP) {
		net_pkt_unref(pkt);
	}
}

/* Give one packet to the IP input and tell what the local-in rules saw of it */
static struct local_in_test_result local_in_test_pkt_split(struct npf_test *cond,
							   net_sa_family_t family,
							   const uint8_t *data, size_t len,
							   size_t split)
{
	local_in_test_start(cond);
	local_in_test_input(family, data, len, split);

	return local_in_test_stop();
}

static struct local_in_test_result local_in_test_pkt(struct npf_test *cond, net_sa_family_t family,
						     const uint8_t *data, size_t len)
{
	return local_in_test_pkt_split(cond, family, data, len, len);
}

#define zassert_local_in_matched(_result)                                                          \
	zassert_true((_result).matched == 1U && (_result).unmatched == 0U,                         \
		     "matched %u unmatched %u", (_result).matched, (_result).unmatched)

#define zassert_local_in_unmatched(_result)                                                        \
	zassert_true((_result).matched == 0U && (_result).unmatched == 1U,                         \
		     "matched %u unmatched %u", (_result).matched, (_result).unmatched)

#define zassert_local_in_not_seen(_result)                                                         \
	zassert_true((_result).matched == 0U && (_result).unmatched == 0U,                         \
		     "matched %u unmatched %u", (_result).matched, (_result).unmatched)

static uint32_t test_chksum_add(uint32_t sum, const uint8_t *data, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		sum += ((i % 2U) == 0U) ? ((uint32_t)data[i] << 8) : data[i];
	}

	return sum;
}

static void test_chksum_put(uint32_t sum, uint8_t *chksum)
{
	while ((sum >> 16) != 0U) {
		sum = (sum & 0xffffU) + (sum >> 16);
	}

	sys_put_be16((uint16_t)~sum, chksum);
}

/* Write an ICMP or UDP header without payload, the first byte of both is
 * type. For UDP that is the first byte of the source port, which is where
 * a condition that does not check the protocol would look for the ICMP type.
 * pseudo_sum is the checksum of the IPv6 pseudo header.
 */
static size_t put_l4_hdr(uint8_t *data, uint8_t proto, uint8_t type, uint32_t pseudo_sum)
{
	size_t len = (proto == NET_IPPROTO_UDP) ? TEST_UDP_HDR_LEN : TEST_ICMP_MSG_LEN;
	size_t chksum_offset = (proto == NET_IPPROTO_UDP) ? 6U : 2U;

	memset(data, 0, len);
	data[0] = type;

	if (proto == NET_IPPROTO_UDP) {
		/* destination port and length */
		sys_put_be16(4242, &data[2]);
		sys_put_be16(TEST_UDP_HDR_LEN, &data[4]);
	}

	test_chksum_put(test_chksum_add(pseudo_sum, data, len), &data[chksum_offset]);

	return len;
}

/* Write an IPv4 packet with opts_len bytes of IP options, which are filled
 * with the echo request type so that an ICMP header looked up at the wrong
 * offset is noticed. frag is the flags and fragment offset field.
 */
static size_t put_ipv4_pkt(uint8_t *data, uint8_t proto, uint8_t type, size_t opts_len,
			   uint16_t frag, const uint8_t *payload, size_t payload_len)
{
	size_t hdr_len = sizeof(struct net_ipv4_hdr) + opts_len;
	struct net_ipv4_hdr hdr = {
		.vhl = 0x40 | (hdr_len / 4U),
		.ttl = 64,
		.proto = proto,
		.src = {TEST_IPV4_PEER_ADDR},
		.dst = {TEST_IPV4_ADDR},
	};
	size_t len = hdr_len;

	if (payload != NULL) {
		memcpy(&data[len], payload, payload_len);
		len += payload_len;
	} else if (proto == NET_IPPROTO_UDP) {
		uint8_t pseudo[] = {
			TEST_IPV4_PEER_ADDR, TEST_IPV4_ADDR, 0, proto, 0, TEST_UDP_HDR_LEN,
		};

		len += put_l4_hdr(&data[len], proto, type,
				  test_chksum_add(0, pseudo, sizeof(pseudo)));
	} else {
		len += put_l4_hdr(&data[len], proto, type, 0);
	}

	hdr.len = net_htons(len);
	sys_put_be16(frag, hdr.offset);

	memcpy(data, &hdr, sizeof(hdr));
	memset(&data[sizeof(hdr)], NET_ICMPV4_ECHO_REQUEST, opts_len);
	test_chksum_put(test_chksum_add(0, data, hdr_len),
			&data[offsetof(struct net_ipv4_hdr, chksum)]);

	return len;
}

/* Write an IPv6 packet with a hop-by-hop options and a destination options
 * header if ext_hdrs is true. Each holds one PadN option, the padding is
 * filled with the echo request type as put_ipv4_pkt() does with the options.
 * payload is used instead of an ICMPv6 or UDP header if it is not NULL.
 */
static size_t put_ipv6_pkt(uint8_t *data, uint8_t proto, uint8_t type, bool ext_hdrs,
			   const uint8_t *payload, size_t payload_len)
{
	struct net_ipv6_hdr hdr = {
		.vtc = 0x60,
		.nexthdr = ext_hdrs ? NET_IPV6_NEXTHDR_HBHO : proto,
		.hop_limit = 64,
		.src = {TEST_IPV6_PEER_ADDR},
		.dst = {TEST_IPV6_ADDR},
	};
	size_t l4_len = (proto == NET_IPPROTO_UDP) ? TEST_UDP_HDR_LEN : TEST_ICMP_MSG_LEN;
	uint8_t pseudo[] = {
		TEST_IPV6_PEER_ADDR, TEST_IPV6_ADDR, 0, 0, 0, l4_len, 0, 0, 0, proto,
	};
	size_t len = sizeof(hdr);

	if (ext_hdrs) {
		const uint8_t ext_hdr[TEST_IP_OPTS_LEN] = {
			0,
			0,
			NET_IPV6_EXT_HDR_OPT_PADN,
			4,
			NET_ICMPV6_ECHO_REQUEST,
			NET_ICMPV6_ECHO_REQUEST,
			NET_ICMPV6_ECHO_REQUEST,
			NET_ICMPV6_ECHO_REQUEST,
		};

		memcpy(&data[len], ext_hdr, sizeof(ext_hdr));
		data[len] = NET_IPV6_NEXTHDR_DESTO;
		len += sizeof(ext_hdr);

		memcpy(&data[len], ext_hdr, sizeof(ext_hdr));
		data[len] = proto;
		len += sizeof(ext_hdr);
	}

	if (payload != NULL) {
		memcpy(&data[len], payload, payload_len);
		len += payload_len;
	} else {
		len += put_l4_hdr(&data[len], proto, type,
				  test_chksum_add(0, pseudo, sizeof(pseudo)));
	}

	hdr.len = net_htons(len - sizeof(hdr));
	memcpy(data, &hdr, sizeof(hdr));

	return len;
}

/*
 * UDP and TCP port filtering
 */

#define TEST_SRC_PORT 49152
#define TEST_DST_PORT 4242

/* Write a UDP or TCP header for a packet of the given family, followed by
 * data_len bytes of data. The TCP header and the data hold tcp_flags, so that
 * a UDP datagram can have them where the TCP header has its flags.
 */
static size_t put_port_hdr(uint8_t *data, net_sa_family_t family, uint8_t proto, uint16_t src_port,
			   uint16_t dst_port, uint8_t tcp_flags, size_t data_len)
{
	const uint8_t ipv4_addrs[] = {TEST_IPV4_PEER_ADDR, TEST_IPV4_ADDR};
	const uint8_t ipv6_addrs[] = {TEST_IPV6_PEER_ADDR, TEST_IPV6_ADDR};
	size_t hdr_len = (proto == NET_IPPROTO_UDP) ? sizeof(struct net_udp_hdr)
						    : sizeof(struct net_tcp_hdr);
	size_t chksum_offset = (proto == NET_IPPROTO_UDP) ? offsetof(struct net_udp_hdr, chksum)
							  : offsetof(struct net_tcp_hdr, chksum);
	size_t len = hdr_len + data_len;
	/* The pseudo header adds the protocol, the length and the addresses */
	uint32_t sum = proto + len;

	if (family == NET_AF_INET) {
		sum = test_chksum_add(sum, ipv4_addrs, sizeof(ipv4_addrs));
	} else {
		sum = test_chksum_add(sum, ipv6_addrs, sizeof(ipv6_addrs));
	}

	memset(data, 0, hdr_len);
	memset(&data[hdr_len], tcp_flags, data_len);
	sys_put_be16(src_port, &data[0]);
	sys_put_be16(dst_port, &data[2]);

	if (proto == NET_IPPROTO_UDP) {
		sys_put_be16(len, &data[offsetof(struct net_udp_hdr, len)]);
	} else {
		data[offsetof(struct net_tcp_hdr, offset)] = (hdr_len / 4U) << 4;
		data[offsetof(struct net_tcp_hdr, flags)] = tcp_flags;
	}

	test_chksum_put(test_chksum_add(sum, data, len), &data[chksum_offset]);

	return len;
}

/* Write a UDP or TCP packet from TEST_SRC_PORT to TEST_DST_PORT. With ip_opts,
 * IP options or extension headers precede the UDP or TCP header. The offset
 * of that header is stored in hdr_offset.
 */
static size_t put_port_pkt(uint8_t *data, net_sa_family_t family, uint8_t proto, bool ip_opts,
			   uint8_t tcp_flags, size_t data_len, size_t *hdr_offset)
{
	uint8_t payload[sizeof(struct net_tcp_hdr)];
	size_t payload_len;
	size_t len;

	zassert_true(((proto == NET_IPPROTO_UDP) ? sizeof(struct net_udp_hdr)
						 : sizeof(struct net_tcp_hdr)) +
			     data_len <=
		     sizeof(payload));

	payload_len = put_port_hdr(payload, family, proto, TEST_SRC_PORT, TEST_DST_PORT, tcp_flags,
				   data_len);

	if (family == NET_AF_INET) {
		len = put_ipv4_pkt(data, proto, 0, ip_opts ? TEST_IP_OPTS_LEN : 0, 0, payload,
				   payload_len);
	} else {
		len = put_ipv6_pkt(data, proto, 0, ip_opts, payload, payload_len);
	}

	*hdr_offset = len - payload_len;

	return len;
}

/* Give a UDP or TCP packet from TEST_SRC_PORT to TEST_DST_PORT to the IP input
 * and check which port conditions are true for it. With ip_opts, IP options
 * or extension headers precede the UDP or TCP header. With split_hdr, the
 * header is split between two buffers after its first byte.
 */
static void port_test_pkt(net_sa_family_t family, uint8_t proto, bool ip_opts, bool split_hdr)
{
	static NPF_UDP_SRC_PORT_MATCH(udp_src, TEST_SRC_PORT);
	static NPF_UDP_DST_PORT_MATCH(udp_dst, TEST_DST_PORT);
	static NPF_TCP_SRC_PORT_MATCH(tcp_src, TEST_SRC_PORT);
	static NPF_TCP_DST_PORT_MATCH(tcp_dst, TEST_DST_PORT);
	/* The port of the other direction must not match */
	static NPF_UDP_SRC_PORT_MATCH(udp_src_other, TEST_DST_PORT);
	static NPF_UDP_DST_PORT_MATCH(udp_dst_other, TEST_SRC_PORT);
	static NPF_TCP_SRC_PORT_MATCH(tcp_src_other, TEST_DST_PORT);
	static NPF_TCP_DST_PORT_MATCH(tcp_dst_other, TEST_SRC_PORT);
	const struct {
		struct npf_test *cond;
		uint8_t proto;
		bool port_matches;
	} conds[] = {
		{&udp_src.test, NET_IPPROTO_UDP, true},
		{&udp_dst.test, NET_IPPROTO_UDP, true},
		{&tcp_src.test, NET_IPPROTO_TCP, true},
		{&tcp_dst.test, NET_IPPROTO_TCP, true},
		{&udp_src_other.test, NET_IPPROTO_UDP, false},
		{&udp_dst_other.test, NET_IPPROTO_UDP, false},
		{&tcp_src_other.test, NET_IPPROTO_TCP, false},
		{&tcp_dst_other.test, NET_IPPROTO_TCP, false},
	};
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	size_t hdr_offset;
	size_t split;
	size_t len;

	len = put_port_pkt(data, family, proto, ip_opts, NPF_TCP_FLAG_SYN, 0, &hdr_offset);
	split = split_hdr ? (hdr_offset + 1) : len;

	ARRAY_FOR_EACH(conds, i) {
		struct local_in_test_result result;
		bool match = conds[i].port_matches && conds[i].proto == proto;

		result = local_in_test_pkt_split(conds[i].cond, family, data, len, split);
		zassert_true(result.matched == (match ? 1U : 0U) &&
				     result.unmatched == (match ? 0U : 1U),
			     "condition %zu: matched %u unmatched %u", i, result.matched,
			     result.unmatched);
	}
}

static void port_test_proto(uint8_t proto)
{
	const net_sa_family_t families[] = {NET_AF_INET, NET_AF_INET6};

	ARRAY_FOR_EACH(families, i) {
		port_test_pkt(families[i], proto, false, false);
		port_test_pkt(families[i], proto, true, false);
		port_test_pkt(families[i], proto, false, true);
		port_test_pkt(families[i], proto, true, true);
	}
}

ZTEST(net_pkt_filter_test_suite, test_npf_udp_port)
{
	port_test_proto(NET_IPPROTO_UDP);
}

ZTEST(net_pkt_filter_test_suite, test_npf_tcp_port)
{
	port_test_proto(NET_IPPROTO_TCP);
}

ZTEST(net_pkt_filter_test_suite, test_npf_port_other_proto)
{
	/* The type and the code of an echo request, where a port would be */
	static NPF_UDP_SRC_PORT_MATCH(udp_src, NET_ICMPV4_ECHO_REQUEST << 8);
	static NPF_TCP_SRC_PORT_MATCH(tcp_src, NET_ICMPV4_ECHO_REQUEST << 8);
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	struct local_in_test_result result;
	size_t len;

	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REQUEST, 0, 0, NULL, 0);
	result = local_in_test_pkt(&udp_src.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&tcp_src.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);
}

/*
 * TCP flags filtering
 */

/* Data of the UDP datagram, which has to reach as far as the TCP flags */
#define TEST_UDP_DATA_LEN 8

ZTEST(net_pkt_filter_test_suite, test_npf_tcp_flags)
{
	static NPF_TCP_FLAGS_MATCH(syn, NPF_TCP_FLAG_SYN | NPF_TCP_FLAG_ACK, NPF_TCP_FLAG_SYN);
	static NPF_TCP_FLAGS_MATCH(syn_ack, NPF_TCP_FLAG_SYN | NPF_TCP_FLAG_ACK,
				   NPF_TCP_FLAG_SYN | NPF_TCP_FLAG_ACK);
	static NPF_TCP_FLAGS_MATCH(no_syn, NPF_TCP_FLAG_SYN, 0);
	static NPF_TCP_FLAGS_MATCH(any, 0, 0);
	struct npf_test *const conds[] = {&syn.test, &syn_ack.test, &no_syn.test, &any.test};
	const struct {
		uint8_t proto;
		uint8_t flags;
		/* Whether the conditions are true, in the order of conds */
		bool match[ARRAY_SIZE(conds)];
	} pkts[] = {
		{NET_IPPROTO_TCP, NPF_TCP_FLAG_SYN, {true, false, false, true}},
		{NET_IPPROTO_TCP, NPF_TCP_FLAG_SYN | NPF_TCP_FLAG_ACK, {false, true, false, true}},
		{NET_IPPROTO_TCP, NPF_TCP_FLAG_ACK, {false, false, true, true}},
		{NET_IPPROTO_TCP, NPF_TCP_FLAG_RST, {false, false, true, true}},
		/* A flag that is not in the mask does not matter */
		{NET_IPPROTO_TCP, NPF_TCP_FLAG_SYN | NPF_TCP_FLAG_PSH, {true, false, false, true}},
		/* The flags are in the data of the UDP datagram */
		{NET_IPPROTO_UDP, NPF_TCP_FLAG_SYN, {false, false, false, false}},
	};
	const net_sa_family_t families[] = {NET_AF_INET, NET_AF_INET6};
	const bool ip_opts[] = {false, true};
	const bool split_hdr[] = {false, true};

	ARRAY_FOR_EACH(families, f) {
		ARRAY_FOR_EACH(ip_opts, o) {
			ARRAY_FOR_EACH(split_hdr, s) {
				ARRAY_FOR_EACH(pkts, p) {
					uint8_t data[TEST_IP_PKT_MAX_LEN];
					size_t data_len = (pkts[p].proto == NET_IPPROTO_UDP)
								  ? TEST_UDP_DATA_LEN
								  : 0;
					size_t hdr_offset;
					size_t split;
					size_t len;

					len = put_port_pkt(data, families[f], pkts[p].proto,
							   ip_opts[o], pkts[p].flags, data_len,
							   &hdr_offset);
					/* The flags are in the second buffer */
					split = split_hdr[s] ? (hdr_offset + 1) : len;

					ARRAY_FOR_EACH(conds, c) {
						struct local_in_test_result result;
						bool match = pkts[p].match[c];

						result = local_in_test_pkt_split(
							conds[c], families[f], data, len, split);
						zassert_true(
							result.matched == (match ? 1U : 0U) &&
								result.unmatched ==
									(match ? 0U : 1U),
							"family %zu opts %zu split %zu packet %zu "
							"condition %zu: matched %u unmatched %u",
							f, o, s, p, c, result.matched,
							result.unmatched);
					}
				}
			}
		}
	}
}

/*
 * ICMP filtering
 */

ZTEST(net_pkt_filter_test_suite, test_npf_icmpv4)
{
	static NPF_ICMPV4_MATCH(match_icmp);
	static NPF_ICMPV4_TYPE_MATCH(match_echo_request, NET_ICMPV4_ECHO_REQUEST);
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	struct local_in_test_result result;
	size_t len;

	/* echo request */
	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REQUEST, 0, 0, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET, data, len);
	zassert_local_in_matched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET, data, len);
	zassert_local_in_matched(result);

	/* same packet with the ICMP header in a second buffer */
	result = local_in_test_pkt_split(&match_echo_request.test, NET_AF_INET, data, len,
					 sizeof(struct net_ipv4_hdr));
	zassert_local_in_matched(result);

	/* other ICMP type */
	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REPLY, 0, 0, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET, data, len);
	zassert_local_in_matched(result);

	/* other protocol */
	len = put_ipv4_pkt(data, NET_IPPROTO_UDP, NET_ICMPV4_ECHO_REQUEST, 0, 0, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);

	/* IP options in front of the ICMP header */
	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REQUEST, TEST_IP_OPTS_LEN, 0,
			   NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET, data, len);
	zassert_local_in_matched(result);

	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REPLY, TEST_IP_OPTS_LEN, 0, NULL,
			   0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);

	/* ICMPv6 echo request */
	len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV4_ECHO_REQUEST, false, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);
}

/* Give one of the two fragments of an ICMPv4 echo request to the IP input.
 * The echo request has as much data as it has header and is cut in two.
 */
static void input_icmpv4_echo_fragment(bool last)
{
	uint8_t msg[2 * TEST_ICMP_MSG_LEN];
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	size_t len;

	(void)put_l4_hdr(msg, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REQUEST, 0);
	memset(&msg[TEST_ICMP_MSG_LEN], 0, TEST_ICMP_MSG_LEN);

	if (last) {
		len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, 0, 0, TEST_ICMP_MSG_LEN / 8,
				   &msg[TEST_ICMP_MSG_LEN], TEST_ICMP_MSG_LEN);
	} else {
		len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, 0, 0, NET_IPV4_MORE_FRAG_MASK, msg,
				   TEST_ICMP_MSG_LEN);
	}

	local_in_test_input(NET_AF_INET, data, len, len);
}

ZTEST(net_pkt_filter_test_suite, test_npf_icmpv4_fragments)
{
	static NPF_ICMPV4_TYPE_MATCH(match_echo_request, NET_ICMPV4_ECHO_REQUEST);
	struct local_in_test_result result;

	local_in_test_start(&match_echo_request.test);

	/* The fragments are given to the IP input, so the reassembled packet is
	 * all that the receive rules could get. They are for frames with their
	 * link layer header, which it does not have, and must not see it.
	 */
	npf_append_recv_rule(&npf_default_drop);

	/* The first fragment holds the ICMP header but must not be filtered */
	input_icmpv4_echo_fragment(false);
	zassert_local_in_not_seen(local_in_result);

	input_icmpv4_echo_fragment(true);

	/* The reassembled packet is given to the IP input by the RX thread */
	(void)WAIT_FOR(local_in_result.matched + local_in_result.unmatched > 0U, USEC_PER_SEC,
		       k_msleep(1));

	zassert_true(npf_remove_recv_rule(&npf_default_drop));
	result = local_in_test_stop();
	zassert_local_in_matched(result);
}

ZTEST(net_pkt_filter_test_suite, test_npf_icmpv6)
{
	static NPF_ICMPV6_MATCH(match_icmp);
	static NPF_ICMPV6_TYPE_MATCH(match_echo_request, NET_ICMPV6_ECHO_REQUEST);
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	struct local_in_test_result result;
	size_t len;

	/* echo request */
	len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REQUEST, false, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);

	/* same packet with the ICMPv6 header in a second buffer */
	result = local_in_test_pkt_split(&match_echo_request.test, NET_AF_INET6, data, len,
					 sizeof(struct net_ipv6_hdr));
	zassert_local_in_matched(result);

	/* other ICMPv6 type */
	len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REPLY, false, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);

	/* other protocol */
	len = put_ipv6_pkt(data, NET_IPPROTO_UDP, NET_ICMPV6_ECHO_REQUEST, false, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);

	/* extension headers in front of the ICMPv6 header */
	len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REQUEST, true, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);

	len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REPLY, true, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);

	/* extension headers in front of another protocol */
	len = put_ipv6_pkt(data, NET_IPPROTO_UDP, NET_ICMPV6_ECHO_REQUEST, true, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);

	/* ICMPv4 echo request */
	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV6_ECHO_REQUEST, 0, 0, NULL, 0);
	result = local_in_test_pkt(&match_echo_request.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&match_icmp.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);
}

/* Give one of the two fragments of an ICMPv6 echo request to the IP input.
 * The echo request has as much data as it has header and is cut in two.
 */
static void input_icmpv6_echo_fragment(bool last)
{
	const struct net_ipv6_hdr hdr = {
		.vtc = 0x60,
		.len = net_htons(NET_IPV6_FRAGH_LEN + TEST_ICMP_MSG_LEN),
		.nexthdr = NET_IPV6_NEXTHDR_FRAG,
		.hop_limit = 64,
		.src = {TEST_IPV6_PEER_ADDR},
		.dst = {TEST_IPV6_ADDR},
	};
	const uint8_t pseudo[] = {
		TEST_IPV6_PEER_ADDR, TEST_IPV6_ADDR, 0, 0, 0, 2 * TEST_ICMP_MSG_LEN, 0, 0, 0,
		NET_IPPROTO_ICMPV6,
	};
	/* next header, reserved, offset and more fragments flag, identification */
	uint8_t frag_hdr[NET_IPV6_FRAGH_LEN] = {NET_IPPROTO_ICMPV6, 0, 0, 1, 0, 0, 0, 1};
	uint8_t msg[2 * TEST_ICMP_MSG_LEN];
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	size_t len = sizeof(hdr) + sizeof(frag_hdr) + TEST_ICMP_MSG_LEN;

	(void)put_l4_hdr(msg, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REQUEST,
			 test_chksum_add(0, pseudo, sizeof(pseudo)));
	memset(&msg[TEST_ICMP_MSG_LEN], 0, TEST_ICMP_MSG_LEN);

	if (last) {
		/* The offset is in the upper 13 bits, in units of 8 octets */
		sys_put_be16(TEST_ICMP_MSG_LEN, &frag_hdr[2]);
	}

	memcpy(data, &hdr, sizeof(hdr));
	memcpy(&data[sizeof(hdr)], frag_hdr, sizeof(frag_hdr));
	memcpy(&data[sizeof(hdr) + sizeof(frag_hdr)], last ? &msg[TEST_ICMP_MSG_LEN] : msg,
	       TEST_ICMP_MSG_LEN);
	local_in_test_input(NET_AF_INET6, data, len, len);
}

ZTEST(net_pkt_filter_test_suite, test_npf_icmpv6_fragments)
{
	static NPF_ICMPV6_TYPE_MATCH(match_echo_request, NET_ICMPV6_ECHO_REQUEST);
	struct local_in_test_result result;

	local_in_test_start(&match_echo_request.test);

	/* The fragments are given to the IP input, so the reassembled packet is
	 * all that the receive rules could get. They are for frames with their
	 * link layer header, which it does not have, and must not see it.
	 */
	npf_append_recv_rule(&npf_default_drop);

	/* The first fragment holds the ICMPv6 header but must not be filtered */
	input_icmpv6_echo_fragment(false);
	zassert_local_in_not_seen(local_in_result);

	input_icmpv6_echo_fragment(true);

	/* The reassembled packet is given to the IP input by the RX thread */
	(void)WAIT_FOR(local_in_result.matched + local_in_result.unmatched > 0U, USEC_PER_SEC,
		       k_msleep(1));

	zassert_true(npf_remove_recv_rule(&npf_default_drop));
	result = local_in_test_stop();
	zassert_local_in_matched(result);
}

/*
 * Reassembled packets
 */

/* Give an echo request in two fragments to the IP input and wait for the RX
 * thread, which gives the reassembled packet to the IP input again.
 */
static void input_echo_fragments(net_sa_family_t family)
{
	if (family == NET_AF_INET) {
		input_icmpv4_echo_fragment(false);
		input_icmpv4_echo_fragment(true);
	} else {
		input_icmpv6_echo_fragment(false);
		input_icmpv6_echo_fragment(true);
	}

	zassert_true(WAIT_FOR(local_in_result.matched + local_in_result.unmatched > 0U,
			      USEC_PER_SEC, k_msleep(1)),
		     "reassembled packet not seen by the local-in rules");
}

static void ip_reassembled_test(net_sa_family_t family)
{
	static NPF_IP_REASSEMBLED_MATCH(reassembled);
	static NPF_IP_REASSEMBLED_UNMATCH(not_reassembled);
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	struct local_in_test_result result;
	size_t len;

	/* an echo request that is received in one piece */
	if (family == NET_AF_INET) {
		len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REQUEST, 0, 0, NULL, 0);
	} else {
		len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REQUEST, false, NULL,
				   0);
	}

	result = local_in_test_pkt(&reassembled.test, family, data, len);
	zassert_local_in_unmatched(result);
	result = local_in_test_pkt(&not_reassembled.test, family, data, len);
	zassert_local_in_matched(result);

	/* and one that is received in fragments */
	local_in_test_start(&reassembled.test);
	input_echo_fragments(family);
	result = local_in_test_stop();
	zassert_local_in_matched(result);

	local_in_test_start(&not_reassembled.test);
	input_echo_fragments(family);
	result = local_in_test_stop();
	zassert_local_in_unmatched(result);
}

ZTEST(net_pkt_filter_test_suite, test_npf_ip_reassembled)
{
	ip_reassembled_test(NET_AF_INET);
	ip_reassembled_test(NET_AF_INET6);
}

/*
 * IP fragments
 */

/* What the IPv4 or IPv6 rules saw of the packets given to the IP input */
static struct local_in_test_result ip_rules_result;

static NPF_LOCAL_IN_MATCH(ip_rules_test_count_matched, local_in_test_count,
			  &ip_rules_result.matched);
static NPF_LOCAL_IN_MATCH(ip_rules_test_count_unmatched, local_in_test_count,
			  &ip_rules_result.unmatched);
static NPF_RULE(ip_rules_test_matched, NET_DROP, ip_rules_test_count_matched,
		ip_rules_test_count_matched);
static NPF_RULE(ip_rules_test_unmatched, NET_DROP, ip_rules_test_count_unmatched);

/* Install the IPv4 or IPv6 rules that count the packets for which cond is
 * true. Both rules give the packet the verdict result.
 */
static void ip_rules_test_start(struct npf_test *cond, net_sa_family_t family,
				enum net_verdict result)
{
	ip_rules_result = (struct local_in_test_result){0};
	ip_rules_test_matched.tests[0] = cond;
	ip_rules_test_matched.result = result;
	ip_rules_test_unmatched.result = result;

	if (family == NET_AF_INET) {
		npf_append_ipv4_recv_rule(&ip_rules_test_matched);
		npf_append_ipv4_recv_rule(&ip_rules_test_unmatched);
	} else {
		npf_append_ipv6_recv_rule(&ip_rules_test_matched);
		npf_append_ipv6_recv_rule(&ip_rules_test_unmatched);
	}
}

static struct local_in_test_result ip_rules_test_stop(net_sa_family_t family)
{
	if (family == NET_AF_INET) {
		zassert_true(npf_remove_all_ipv4_recv_rules());
	} else {
		zassert_true(npf_remove_all_ipv6_recv_rules());
	}

	return ip_rules_result;
}

/* Give one packet to the IP input and tell what the IPv4 or IPv6 rules saw
 * of it. They drop it, so that a fragment does not wait for the other ones.
 */
static struct local_in_test_result ip_rules_test_pkt_split(struct npf_test *cond,
							   net_sa_family_t family,
							   const uint8_t *data, size_t len,
							   size_t split)
{
	ip_rules_test_start(cond, family, NET_DROP);
	local_in_test_input(family, data, len, split);

	return ip_rules_test_stop(family);
}

static struct local_in_test_result ip_rules_test_pkt(struct npf_test *cond, net_sa_family_t family,
						     const uint8_t *data, size_t len)
{
	return ip_rules_test_pkt_split(cond, family, data, len, len);
}

static void ip_fragment_test(net_sa_family_t family)
{
	static NPF_IP_FRAGMENT_MATCH(fragment);
	static NPF_IP_FRAGMENT_UNMATCH(not_fragment);
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	struct local_in_test_result result;
	size_t len;

	/* an echo request that is received in one piece */
	if (family == NET_AF_INET) {
		len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REQUEST, 0, 0, NULL, 0);
	} else {
		len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REQUEST, false, NULL,
				   0);
	}

	result = ip_rules_test_pkt(&fragment.test, family, data, len);
	zassert_local_in_unmatched(result);
	result = ip_rules_test_pkt(&not_fragment.test, family, data, len);
	zassert_local_in_matched(result);

	/* One that is received in two fragments: the IPv4 or IPv6 rules get
	 * the fragments and then the reassembled packet, which is no fragment.
	 * The local-in rules get the reassembled packet only.
	 */
	ip_rules_test_start(&fragment.test, family, NET_OK);
	local_in_test_start(&fragment.test);
	input_echo_fragments(family);
	result = local_in_test_stop();
	zassert_local_in_unmatched(result);
	result = ip_rules_test_stop(family);
	zassert_true(result.matched == 2U && result.unmatched == 1U, "matched %u unmatched %u",
		     result.matched, result.unmatched);

	ip_rules_test_start(&not_fragment.test, family, NET_OK);
	local_in_test_start(&not_fragment.test);
	input_echo_fragments(family);
	result = local_in_test_stop();
	zassert_local_in_matched(result);
	result = ip_rules_test_stop(family);
	zassert_true(result.matched == 1U && result.unmatched == 2U, "matched %u unmatched %u",
		     result.matched, result.unmatched);
}

ZTEST(net_pkt_filter_test_suite, test_npf_ip_fragment)
{
	ip_fragment_test(NET_AF_INET);
	ip_fragment_test(NET_AF_INET6);
}

ZTEST(net_pkt_filter_test_suite, test_npf_ip_fragment_ipv4_hdr)
{
	static NPF_IP_FRAGMENT_MATCH(fragment);
	const uint8_t payload[TEST_ICMP_MSG_LEN] = {0};
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	struct local_in_test_result result;
	size_t len;

	/* the first fragment has the more fragments flag and no offset */
	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, 0, 0, NET_IPV4_MORE_FRAG_MASK, payload,
			   sizeof(payload));
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET, data, len);
	zassert_local_in_matched(result);

	/* the last one has an offset and not the flag */
	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, 0, 0, TEST_ICMP_MSG_LEN / 8, payload,
			   sizeof(payload));
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET, data, len);
	zassert_local_in_matched(result);

	/* a packet that must not be fragmented is no fragment */
	len = put_ipv4_pkt(data, NET_IPPROTO_ICMP, NET_ICMPV4_ECHO_REQUEST, 0,
			   NET_IPV4_DO_NOT_FRAG_MASK, NULL, 0);
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);
}

ZTEST(net_pkt_filter_test_suite, test_npf_ip_fragment_ipv6_hdr)
{
	static NPF_IP_FRAGMENT_MATCH(fragment);
	/* next header, reserved, offset and more fragments flag, identification */
	uint8_t frag[NET_IPV6_FRAGH_LEN + TEST_ICMP_MSG_LEN] = {
		NET_IPPROTO_ICMPV6, 0, 0, 1, 0, 0, 0, 1,
	};
	/* A hop-by-hop options header of 16 octets, a destination options
	 * header of 8 octets and what follows them. The tests set the type of
	 * what follows, and the octet of the long header at which the second
	 * header would begin if the first one had 8 octets as well.
	 */
	uint8_t long_ext[3 * TEST_IP_OPTS_LEN + sizeof(frag)] = {
		NET_IPV6_NEXTHDR_DESTO, 1, NET_IPV6_EXT_HDR_OPT_PADN, 12,
	};
	/* The types of the headers that follow four extension headers of 8
	 * octets each, which are the first octets of these headers
	 */
	static const uint8_t ext_chain_next[] = {
		NET_IPV6_NEXTHDR_DESTO,
		NET_IPV6_NEXTHDR_ROUTING,
		NET_IPV6_NEXTHDR_DESTO,
		NET_IPV6_NEXTHDR_FRAG,
	};
	uint8_t ext_chain[ARRAY_SIZE(ext_chain_next) * TEST_IP_OPTS_LEN + sizeof(frag)] = {0};
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	struct local_in_test_result result;
	size_t len;

	/* the fragment header follows the IPv6 header */
	len = put_ipv6_pkt(data, NET_IPV6_NEXTHDR_FRAG, 0, false, frag, sizeof(frag));
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);

	/* the only fragment of a packet has a fragment header as well */
	frag[3] = 0;
	len = put_ipv6_pkt(data, NET_IPV6_NEXTHDR_FRAG, 0, false, frag, sizeof(frag));
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);

	/* two extension headers in front of the fragment header */
	len = put_ipv6_pkt(data, NET_IPV6_NEXTHDR_FRAG, 0, true, frag, sizeof(frag));
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);

	/* the same with each of the two split between two buffers */
	result = ip_rules_test_pkt_split(&fragment.test, NET_AF_INET6, data, len,
					 sizeof(struct net_ipv6_hdr) + 1U);
	zassert_local_in_matched(result);
	result = ip_rules_test_pkt_split(&fragment.test, NET_AF_INET6, data, len,
					 sizeof(struct net_ipv6_hdr) + TEST_IP_OPTS_LEN + 1U);
	zassert_local_in_matched(result);

	/* The most extension headers that a packet can have in front of the
	 * fragment header: hop-by-hop options, destination options, routing
	 * and destination options again.
	 */
	ARRAY_FOR_EACH(ext_chain_next, i) {
		ext_chain[i * TEST_IP_OPTS_LEN] = ext_chain_next[i];
	}

	memcpy(&ext_chain[sizeof(ext_chain) - sizeof(frag)], frag, sizeof(frag));
	len = put_ipv6_pkt(data, NET_IPV6_NEXTHDR_HBHO, 0, false, ext_chain, sizeof(ext_chain));
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);

	/* the same two extension headers without a fragment header */
	len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REQUEST, true, NULL, 0);
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);

	/* A fragment header behind an extension header of 16 octets and one
	 * of 8 octets. The long header has the type of an ICMPv6 message
	 * where the second header would say what follows it.
	 */
	long_ext[TEST_IP_OPTS_LEN] = NET_IPPROTO_ICMPV6;
	long_ext[2 * TEST_IP_OPTS_LEN] = NET_IPV6_NEXTHDR_FRAG;
	memcpy(&long_ext[3 * TEST_IP_OPTS_LEN], frag, sizeof(frag));
	len = put_ipv6_pkt(data, NET_IPV6_NEXTHDR_HBHO, 0, false, long_ext, sizeof(long_ext));
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET6, data, len);
	zassert_local_in_matched(result);

	/* the same two in front of an ICMPv6 message, with the type of a
	 * fragment header in that place
	 */
	long_ext[TEST_IP_OPTS_LEN] = NET_IPV6_NEXTHDR_FRAG;
	long_ext[2 * TEST_IP_OPTS_LEN] = NET_IPPROTO_ICMPV6;
	len = put_ipv6_pkt(data, NET_IPV6_NEXTHDR_HBHO, 0, false, long_ext, sizeof(long_ext));
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);

	/* an extension header that is not in the packet */
	len = put_ipv6_pkt(data, NET_IPV6_NEXTHDR_HBHO, 0, false, frag, 0);
	result = ip_rules_test_pkt(&fragment.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);
}

/*
 * IGMP filtering
 */

#define TEST_IGMP_MSG_LEN 8

ZTEST(net_pkt_filter_test_suite, test_npf_igmp)
{
	static NPF_IGMP_MATCH(match_igmp);
	/* IGMPv2 general query: type, max response time, checksum, group */
	uint8_t query[TEST_IGMP_MSG_LEN] = {0x11, 100};
	uint8_t data[TEST_IP_PKT_MAX_LEN];
	struct local_in_test_result result;
	size_t len;

	test_chksum_put(test_chksum_add(0, query, sizeof(query)), &query[2]);

	len = put_ipv4_pkt(data, NET_IPPROTO_IGMP, 0, 0, 0, query, sizeof(query));
	result = local_in_test_pkt(&match_igmp.test, NET_AF_INET, data, len);
	zassert_local_in_matched(result);

	/* IP options in front of the IGMP message */
	len = put_ipv4_pkt(data, NET_IPPROTO_IGMP, 0, TEST_IP_OPTS_LEN, 0, query, sizeof(query));
	result = local_in_test_pkt(&match_igmp.test, NET_AF_INET, data, len);
	zassert_local_in_matched(result);

	/* other protocol */
	len = put_ipv4_pkt(data, NET_IPPROTO_UDP, 0, 0, 0, NULL, 0);
	result = local_in_test_pkt(&match_igmp.test, NET_AF_INET, data, len);
	zassert_local_in_unmatched(result);

	/* other address family */
	len = put_ipv6_pkt(data, NET_IPPROTO_ICMPV6, NET_ICMPV6_ECHO_REQUEST, false, NULL, 0);
	result = local_in_test_pkt(&match_igmp.test, NET_AF_INET6, data, len);
	zassert_local_in_unmatched(result);

	/* a message with a wrong checksum is dropped before the rules */
	query[2] ^= 0xff;
	len = put_ipv4_pkt(data, NET_IPPROTO_IGMP, 0, 0, 0, query, sizeof(query));
	result = local_in_test_pkt(&match_igmp.test, NET_AF_INET, data, len);
	zassert_local_in_not_seen(result);
}

/*
 * Rate limiting
 */

/* The unit of time of the limits that must not give credit back while a test runs */
#define TEST_RATE_UNIT_HOUR 3600

/* The tests do not wait for the time to pass. They move the time at which a
 * condition last updated its credit into the past, which is the same to the
 * condition, and they use limits with such a low rate that the time the test
 * itself takes does not matter.
 */
static void rate_test_advance(struct npf_test_rate_limit *limit, uint64_t ticks)
{
	limit->last -= ticks;
}

/* Let enough time pass for the whole credit, whatever was left of it. The
 * conditions are static and keep their credit when a test runs again, so the
 * tests begin with this.
 */
static void rate_test_fill(struct npf_test_rate_limit *limit)
{
	rate_test_advance(limit, limit->credit_max);
}

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit)
{
	static NPF_RATE_LIMIT(within_limit, 1, TEST_RATE_UNIT_HOUR, 3);
	static NPF_RULE(accept_within_limit, NET_OK, within_limit);
	static bool used;
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);

	npf_append_recv_rule(&accept_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	/* This test checks the credit that a condition has to begin with,
	 * which only its first run finds.
	 */
	if (used) {
		rate_test_fill(&within_limit);
	}

	used = true;

	/* the burst is available from the start */
	zassert_true(net_pkt_filter_recv_ok(pkt));
	zassert_true(net_pkt_filter_recv_ok(pkt));
	zassert_true(net_pkt_filter_recv_ok(pkt));

	/* and no more than that */
	zassert_false(net_pkt_filter_recv_ok(pkt));
	zassert_false(net_pkt_filter_recv_ok(pkt));

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_over)
{
	static NPF_RATE_LIMIT_OVER(over_limit, 1, TEST_RATE_UNIT_HOUR, 3);
	static NPF_RULE(drop_over_limit, NET_DROP, over_limit);
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);

	npf_append_recv_rule(&drop_over_limit);
	npf_append_recv_rule(&npf_default_ok);

	rate_test_fill(&over_limit);

	zassert_true(net_pkt_filter_recv_ok(pkt));
	zassert_true(net_pkt_filter_recv_ok(pkt));
	zassert_true(net_pkt_filter_recv_ok(pkt));

	zassert_false(net_pkt_filter_recv_ok(pkt));
	zassert_false(net_pkt_filter_recv_ok(pkt));

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_rules)
{
	static NPF_IFACE_MATCH(match_iface_b, dummy_iface_b);
	static NPF_RATE_LIMIT(within_limit, 1, TEST_RATE_UNIT_HOUR, 2);
	static NPF_RATE_LIMIT(within_shared_limit, 1, TEST_RATE_UNIT_HOUR, 2);
	static NPF_RULE(accept_iface_a_within_limit, NET_OK, match_iface_a, within_limit);
	static NPF_RULE(accept_iface_a_within_shared_limit, NET_OK, match_iface_a,
			within_shared_limit);
	static NPF_RULE(accept_iface_b_within_shared_limit, NET_OK, match_iface_b,
			within_shared_limit);
	struct net_pkt *pkt_iface_a = build_test_pkt(NET_ETH_PTYPE_IP, 100, dummy_iface_a);
	struct net_pkt *pkt_iface_b = build_test_pkt(NET_ETH_PTYPE_IP, 100, dummy_iface_b);

	rate_test_fill(&within_limit);
	rate_test_fill(&within_shared_limit);

	/* The packets that a condition in front of the limit does not match
	 * are not counted.
	 */
	npf_append_recv_rule(&accept_iface_a_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	for (int i = 0; i < 5; i++) {
		zassert_false(net_pkt_filter_recv_ok(pkt_iface_b));
	}

	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a));
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a));
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_a));

	zassert_true(npf_remove_all_recv_rules());

	/* The packets of two rules with the same condition share the limit */
	npf_append_recv_rule(&accept_iface_a_within_shared_limit);
	npf_append_recv_rule(&accept_iface_b_within_shared_limit);
	npf_append_recv_rule(&npf_default_drop);

	zassert_true(net_pkt_filter_recv_ok(pkt_iface_a));
	zassert_true(net_pkt_filter_recv_ok(pkt_iface_b));
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_a));
	zassert_false(net_pkt_filter_recv_ok(pkt_iface_b));

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt_iface_a);
	net_pkt_unref(pkt_iface_b);
}

/* Check that exactly the expected number of packets is accepted */
static void rate_test_accepted(struct net_pkt *pkt, uint32_t expected)
{
	for (uint32_t i = 0; i < expected; i++) {
		zassert_true(net_pkt_filter_recv_ok(pkt), "packet %u of %u dropped", i + 1U,
			     expected);
	}

	zassert_false(net_pkt_filter_recv_ok(pkt), "more than %u packets accepted", expected);
}

/* The unit of time of the limits of these tests, and the ticks in which
 * their rate of 4 packets per day gives back the credit for one packet
 */
#define TEST_RATE_UNIT_DAY  86400
#define TEST_RATE_PKT_TICKS ((uint64_t)TEST_RATE_UNIT_DAY * CONFIG_SYS_CLOCK_TICKS_PER_SEC / 4U)

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_refill)
{
	static NPF_RATE_LIMIT(within_limit, 4, TEST_RATE_UNIT_DAY, 3);
	static NPF_RULE(accept_within_limit, NET_OK, within_limit);
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);

	npf_append_recv_rule(&accept_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	rate_test_fill(&within_limit);
	rate_test_accepted(pkt, 3);

	/* the time for two and a half packets */
	rate_test_advance(&within_limit, 2U * TEST_RATE_PKT_TICKS + TEST_RATE_PKT_TICKS / 2U);
	rate_test_accepted(pkt, 2);

	/* the half is kept, three halves more make two packets */
	rate_test_advance(&within_limit, TEST_RATE_PKT_TICKS + TEST_RATE_PKT_TICKS / 2U);
	rate_test_accepted(pkt, 2);

	/* no time, no packet */
	rate_test_accepted(pkt, 0);

	/* no more than the burst after a long time */
	rate_test_advance(&within_limit, 10U * TEST_RATE_PKT_TICKS);
	rate_test_accepted(pkt, 3);

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_over_not_counted)
{
	static NPF_RATE_LIMIT(within_limit, 4, TEST_RATE_UNIT_DAY, 3);
	static NPF_RULE(accept_within_limit, NET_OK, within_limit);
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);

	npf_append_recv_rule(&accept_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	rate_test_fill(&within_limit);
	rate_test_accepted(pkt, 3);

	/* The time for half a packet. The packets are over the limit and
	 * must not take what was given back so far, or the time for another
	 * half a packet is not enough for the next one.
	 */
	rate_test_advance(&within_limit, TEST_RATE_PKT_TICKS / 2U);
	zassert_false(net_pkt_filter_recv_ok(pkt));
	zassert_false(net_pkt_filter_recv_ok(pkt));

	rate_test_advance(&within_limit, TEST_RATE_PKT_TICKS / 2U);
	rate_test_accepted(pkt, 1);

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_time_backwards)
{
	static NPF_RATE_LIMIT(within_limit, 4, TEST_RATE_UNIT_DAY, 3);
	static NPF_RULE(accept_within_limit, NET_OK, within_limit);
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);

	npf_append_recv_rule(&accept_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	rate_test_fill(&within_limit);
	rate_test_accepted(pkt, 3);

	/* A condition can read a time that is before the one of its last
	 * update, see rate_limit_take(). Move the last update into the future
	 * for this. The time in between must not be taken for a long time that
	 * has passed, which would give the whole credit back.
	 */
	within_limit.last += 2U * TEST_RATE_PKT_TICKS;
	rate_test_accepted(pkt, 0);

	/* The time of the last update was kept, so the credit is given back
	 * from then on: nothing up to it, and a packet for the time after it.
	 */
	rate_test_advance(&within_limit, 2U * TEST_RATE_PKT_TICKS);
	rate_test_accepted(pkt, 0);

	rate_test_advance(&within_limit, TEST_RATE_PKT_TICKS);
	rate_test_accepted(pkt, 1);

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

/* A time so long that the credit which the rate of 4 packets per day gives
 * back for it, the product of the two, does not fit into 64 bits. It is still
 * below the time that a condition takes for a time before its last update.
 */
#define TEST_RATE_OVERFLOW_TICKS BIT64(62)

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_refill_overflow)
{
	static NPF_RATE_LIMIT(within_limit, 4, TEST_RATE_UNIT_DAY, 3);
	static NPF_RULE(accept_within_limit, NET_OK, within_limit);
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);

	npf_append_recv_rule(&accept_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	rate_test_fill(&within_limit);
	rate_test_accepted(pkt, 3);

	/* The whole credit is given back and no more. The product has wrapped
	 * around to next to nothing, which must not be taken for the credit.
	 */
	rate_test_advance(&within_limit, TEST_RATE_OVERFLOW_TICKS);
	rate_test_accepted(pkt, 3);

	/* the credit is given back as before from then on */
	rate_test_advance(&within_limit, TEST_RATE_PKT_TICKS);
	rate_test_accepted(pkt, 1);

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

/* The packets per tick of a limit with a rate above the tick frequency */
#define TEST_RATE_FAST_PKTS_PER_TICK 4U

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_refill_fast)
{
	static NPF_RATE_LIMIT(within_limit,
			      TEST_RATE_FAST_PKTS_PER_TICK * CONFIG_SYS_CLOCK_TICKS_PER_SEC, 1, 20);
	static NPF_RULE(accept_within_limit, NET_OK, within_limit);
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);
	uint32_t count_max;
	uint32_t count = 0;
	uint32_t ticks;
	int64_t start;

	npf_append_recv_rule(&accept_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	rate_test_fill(&within_limit);
	start = k_uptime_ticks();

	/* the burst */
	for (int i = 0; i < 20; i++) {
		zassert_true(net_pkt_filter_recv_ok(pkt));
	}

	/* The time for 12 packets. This limit gives credit back while the
	 * test runs, so more packets can be accepted: as many as the ticks
	 * since the credit was complete allow.
	 */
	rate_test_advance(&within_limit, 3);

	for (int i = 0; i < 30; i++) {
		if (net_pkt_filter_recv_ok(pkt)) {
			count++;
		}
	}

	ticks = (uint32_t)MIN(k_uptime_ticks() - start, 30);
	count_max = 12U + ticks * TEST_RATE_FAST_PKTS_PER_TICK;

	zassert_true(count >= 12U && count <= count_max, "%u packets accepted, expected 12 to %u",
		     count, count_max);

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_burst_per_tick)
{
	/* the smallest burst that this rate can have: the packets of one tick */
	static NPF_RATE_LIMIT(within_limit,
			      TEST_RATE_FAST_PKTS_PER_TICK * CONFIG_SYS_CLOCK_TICKS_PER_SEC, 1,
			      TEST_RATE_FAST_PKTS_PER_TICK);
	static NPF_RULE(accept_within_limit, NET_OK, within_limit);
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);

	npf_append_recv_rule(&accept_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	rate_test_fill(&within_limit);

	/* the burst */
	for (uint32_t i = 0; i < TEST_RATE_FAST_PKTS_PER_TICK; i++) {
		zassert_true(net_pkt_filter_recv_ok(pkt));
	}

	/* Each tick gives back the credit for the burst and no more, so the
	 * rate is reached tick by tick. The credit that is given back while
	 * the test runs does not change this.
	 */
	for (int tick = 0; tick < 10; tick++) {
		rate_test_advance(&within_limit, 1);

		for (uint32_t i = 0; i < TEST_RATE_FAST_PKTS_PER_TICK; i++) {
			zassert_true(net_pkt_filter_recv_ok(pkt), "tick %d packet %u", tick, i);
		}
	}

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

/* The IPv4 and the IPv6 rules are evaluated for each fragment of a packet and
 * then for the reassembled packet as well. Give an echo request in two
 * fragments to a rule in which cond is in front of a rate limit with a burst
 * of 3 packets, and check that the rate limit has counted as many packets as
 * expected.
 */
static void rate_test_fragments(net_sa_family_t family, struct npf_test *cond, uint32_t counted)
{
	static NPF_IP_REASSEMBLED_MATCH(reassembled);
	static NPF_RATE_LIMIT_OVER(over_limit, 1, TEST_RATE_UNIT_HOUR, 3);
	static NPF_RULE(drop_over_limit, NET_DROP, reassembled, over_limit);
	struct local_in_test_result result;
	struct net_pkt *pkt;

	drop_over_limit.tests[0] = cond;

	if (family == NET_AF_INET) {
		pkt = build_test_ip_pkt(&ipv4_address_list[0], &ipv4_address_list[1], NET_AF_INET,
					dummy_iface_a);
		npf_append_ipv4_recv_rule(&drop_over_limit);
		npf_append_ipv4_recv_rule(&npf_default_ok);
	} else {
		pkt = build_test_ip_pkt(&ipv6_address_list[0], &ipv6_address_list[1], NET_AF_INET6,
					dummy_iface_a);
		npf_append_ipv6_recv_rule(&drop_over_limit);
		npf_append_ipv6_recv_rule(&npf_default_ok);
	}

	rate_test_fill(&over_limit);

	local_in_test_start(&reassembled.test);
	input_echo_fragments(family);
	result = local_in_test_stop();
	zassert_local_in_matched(result);

	/* what is left of the burst for packets that are received in one piece */
	for (uint32_t i = counted; i < 3U; i++) {
		zassert_true(net_pkt_filter_ip_recv_ok(pkt), "%u of 3 packets left", i - counted);
	}

	zassert_false(net_pkt_filter_ip_recv_ok(pkt), "more than %u of 3 packets left",
		      3U - counted);

	if (family == NET_AF_INET) {
		zassert_true(npf_remove_all_ipv4_recv_rules());
	} else {
		zassert_true(npf_remove_all_ipv6_recv_rules());
	}

	net_pkt_unref(pkt);
}

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_fragments)
{
	static NPF_IP_FRAGMENT_UNMATCH(not_fragment);
	static NPF_IP_REASSEMBLED_UNMATCH(not_reassembled);

	/* the reassembled packet is counted and its two fragments are not */
	rate_test_fragments(NET_AF_INET, &not_fragment.test, 1);
	rate_test_fragments(NET_AF_INET6, &not_fragment.test, 1);

	/* the two fragments are counted and the reassembled packet is not */
	rate_test_fragments(NET_AF_INET, &not_reassembled.test, 2);
	rate_test_fragments(NET_AF_INET6, &not_reassembled.test, 2);
}

ZTEST(net_pkt_filter_test_suite, test_npf_rate_limit_uptime)
{
	static NPF_RATE_LIMIT(within_limit, 10, 1, 1);
	static NPF_RULE(accept_within_limit, NET_OK, within_limit);
	struct net_pkt *pkt = build_test_pkt(NET_ETH_PTYPE_IP, 100, NULL);

	npf_append_recv_rule(&accept_within_limit);
	npf_append_recv_rule(&npf_default_drop);

	rate_test_fill(&within_limit);
	zassert_true(net_pkt_filter_recv_ok(pkt));

	/* The credit is given back as the uptime advances: after twice the
	 * time for a packet, and after any longer time, one is accepted.
	 */
	k_sleep(K_MSEC(200));
	zassert_true(net_pkt_filter_recv_ok(pkt));

	zassert_true(npf_remove_all_recv_rules());
	net_pkt_unref(pkt);
}

/* A test that fails does not get to remove its rules. Remove them after each
 * test, so that they do not make the tests that follow fail as well.
 */
static void test_npf_remove_rules(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)npf_remove_all_send_rules();
	(void)npf_remove_all_recv_rules();
	(void)npf_remove_all_local_in_recv_rules();
	(void)npf_remove_all_ipv4_recv_rules();
	(void)npf_remove_all_ipv6_recv_rules();
}

ZTEST_SUITE(net_pkt_filter_test_suite, NULL, test_npf_iface, NULL, test_npf_remove_rules, NULL);
