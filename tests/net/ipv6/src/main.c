/* main.c - Application main entry point */

/*
 * Copyright (c) 2015 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_IPV6_LOG_LEVEL);

#include <zephyr/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/linker/sections.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/ztest.h>

#include <zephyr/net/mld.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_stats.h>
#include <zephyr/net/net_timeout.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/udp.h>
#include <zephyr/net/dns_resolve.h>

#include "icmpv6.h"
#include "ipv6.h"
#include "route.h"
#include "route_ipv6.h"

#include "udp_internal.h"

#include "ipv6_test.h"

#define NET_LOG_ENABLED 1
#include "net_private.h"

#if defined(CONFIG_NET_IPV6_PE)
#define NET_IPV6_PE_FILTER_PREFIX_COUNT CONFIG_NET_IPV6_PE_FILTER_PREFIX_COUNT
#else
#define NET_IPV6_PE_FILTER_PREFIX_COUNT 0
#endif

#define TEST_NET_IF net_if_lookup_by_dev(DEVICE_GET(eth_ipv6_net))
#define TEST_MSG_SIZE 128

static struct net_in6_addr my_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				       0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in6_addr peer_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					 0, 0, 0, 0, 0, 0, 0, 0x2 } } };
static struct net_in6_addr multicast_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					      0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in6_addr all_nodes_mcast = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0,
					       0, 0, 0, 0, 0, 0, 0, 0x1 } } };

/* Below should match prefix/addr distributed in RA message. */
static struct net_in6_addr test_router_addr = { { {
	0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x2, 0x60,
	0x97, 0xff, 0xfe, 0x07, 0x69, 0xea
} } };
static struct net_in6_addr test_ra_prefix = { { { 0x3f, 0xfe, 0x05, 0x07, 0, 0, 0, 1,
					      0, 0, 0, 0, 0, 0, 0, 0 } } };
static struct net_in6_addr test_ra_autoconf_addr = { { {
	0x3f, 0xfe, 0x05, 0x07, 0x00, 0x00, 0x00, 0x01,
	0x02, 0x00, 0x5e, 0xff, 0xfe, 0x00, 0x53, 0x00
} } };

/* ICMPv6 NS frame (74 bytes) */
static const unsigned char icmpv6_ns_invalid[] = {
/* IPv6 header starts here */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x20, 0x3A, 0xFF,
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* ICMPv6 NS header starts here */
	0x87, 0x00, 0x7B, 0x9C, 0x60, 0x00, 0x00, 0x00,
/* Target Address */
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
/* Source link layer address */
	0x01, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0xD8,
/* Target link layer address */
	0x02, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0xD7,
/* Source link layer address */
	0x01, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0xD6,
/* MTU option */
	0x05, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0xD5,
};

/* ICMPv6 NS frame (64 bytes) */
static const unsigned char icmpv6_ns_no_sllao[] = {
/* IPv6 header starts here */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x18, 0x3A, 0xFF,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xff, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* ICMPv6 NS header starts here */
	0x87, 0x00, 0x7B, 0x9C, 0x60, 0x00, 0x00, 0x00,
/* Target Address */
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
};

/* */
static const unsigned char icmpv6_ra[] = {
/* IPv6 header starts here */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x70, 0x3a, 0xff,
	0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 0x60, 0x97, 0xff, 0xfe, 0x07, 0x69, 0xea,
	0xff, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* ICMPv6 RA header starts here */
	0x86, 0x00, 0xbf, 0x01, 0x40, 0x00, 0x07, 0x08,
	0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
/* SLLAO */
	0x01, 0x01, 0x00, 0x60, 0x97, 0x07, 0x69, 0xea,
/* MTU */
	0x05, 0x01, 0x00, 0x00, 0x00, 0x00, 0x05, 0xdc,
/* Prefix info*/
	0x03, 0x04, 0x40, 0xc0, 0x00, 0x00, 0xFF, 0xFF,
	0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
	0x3f, 0xfe, 0x05, 0x07, 0x00, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
/* Route info */
	0x18, 0x03, 0x30, 0x08, 0xff, 0xff, 0xff, 0xff,
	0x20, 0x01, 0x0d, 0xb0, 0x0f, 0xff, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
/* Recursive DNS Server */
	0x19, 0x03, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff,
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
};

/* IPv6 hop-by-hop option in the message */
static const unsigned char ipv6_hbho[] = {
/* IPv6 header starts here (IPv6 addresses are wrong) */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x3f, /* `....6.? */
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* Hop-by-hop option starts here */
	0x11, 0x00,
/* RPL sub-option starts here */
	0x63, 0x04, 0x80, 0x1e, 0x01, 0x00,             /* ..c..... */
/* UDP header starts here (checksum is "fixed" in this example) */
	0xaa, 0xdc, 0xbf, 0xd7, 0x00, 0x2e, 0xa2, 0x55, /* ......M. */
/* User data starts here (38 bytes) */
	0x10, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, /* ........ */
	0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x02, /* ........ */
	0x00, 0x00, 0x03, 0x00, 0x00, 0x02, 0x00, 0x03, /* ........ */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0xc9, /* ........ */
	0x00, 0x00, 0x01, 0x00, 0x00, 0x00,             /* ...... */
};

/* clang-format off */
/* Scenario 1: exthdr_len > (pkt_len - offset) */
static const unsigned char ipv6_ext_hdr_err_1[] = {
	/* IPv6 header */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x40,
	/* Src IP (peer_addr 2001:db8::2, not one of our own) */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	/* Dst IP (my_addr 2001:db8::1, delivered locally) */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
	/* Hop-by-hop option */
	0x3b, 0x05,
	/* Padding to reach 48 bytes */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* Scenario 2: PADN opt_len too large */
static const unsigned char ipv6_ext_hdr_err_2[] = {
	/* IPv6 header */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x40,
	/* Src IP (peer_addr 2001:db8::2, not one of our own) */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	/* Dst IP (my_addr 2001:db8::1, delivered locally) */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
	/* Hop-by-hop option */
	0x3b, 0x00,
	/* Option PADN */
	0x01, 0x08,
	/* Padding to reach 48 bytes */
	0x00, 0x00, 0x00, 0x00,
};

/* Scenario 3: Unknown option opt_len too large */
static const unsigned char ipv6_ext_hdr_err_3[] = {
	/* IPv6 header */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x40,
	/* Src IP (peer_addr 2001:db8::2, not one of our own) */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	/* Dst IP (my_addr 2001:db8::1, delivered locally) */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
	/* Hop-by-hop option */
	0x3b, 0x00,
	/* Option Unknown */
	0x3f, 0x08,
	/* Padding to reach 48 bytes */
	0x00, 0x00, 0x00, 0x00,
};

/* Scenario 4: Option length bounds-check underflow.
 * An 8-byte extension header with five Pad1 options brings "length" to 7, so
 * the final option's opt_len is read from just past the header boundary. The
 * opt_len byte is kept at 0 so net_pkt_skip() still succeeds, isolating the
 * bounds-check bypass itself.
 */
static const unsigned char ipv6_ext_hdr_err_4[] = {
	/* IPv6 header */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x40,
	/* Src IP (peer_addr 2001:db8::2, not one of our own) */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	/* Dst IP (my_addr 2001:db8::1, delivered locally) */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
	/* Hop-by-hop option, No Next Header, hdr_ext_len = 0 -> 8 bytes */
	0x3b, 0x00,
	/* Five Pad1 options, advancing length to 7 */
	0x00, 0x00, 0x00, 0x00, 0x00,
	/* Non-Pad1 option type at the last byte of the header */
	0x01,
	/* Bytes past the header; first is read as opt_len (0) */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* clang-format on */

static int send_msg(struct net_in6_addr *src, struct net_in6_addr *dst);

typedef void (*ns_callback)(struct net_pkt *pkt, void *user_data);

struct test_ns_handler {
	ns_callback fn;
	void *user_data;
};

static bool expecting_ra;
static uint32_t dad_time[3];
static bool test_failed;
static struct k_sem wait_data;
static bool recv_cb_called;
struct net_if_addr *ifaddr_record;
static struct test_ns_handler *ns_handler;
struct test_tx_handler *tx_handler;
static atomic_t pkt_num;

#define WAIT_TIME 250
#define WAIT_TIME_LONG CONFIG_NET_IPV6_NS_TIMEOUT
/* Upper bound for one NS reply timeout to fire, sizes polling budgets. */
#define WAIT_TIME_NS_TIMEOUT (WAIT_TIME_LONG + WAIT_TIME_LONG / 2)
#define SENDING 93244
#define MY_PORT 1969
#define PEER_PORT 16233

struct net_test_ipv6 {
	struct ethernet_context ctx;
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

int net_test_dev_init(const struct device *dev)
{
	return 0;
}

static uint8_t *net_test_get_mac(const struct device *dev)
{
	struct net_test_ipv6 *context = dev->data;

	if (context->mac_addr[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		context->mac_addr[0] = 0x00;
		context->mac_addr[1] = 0x00;
		context->mac_addr[2] = 0x5E;
		context->mac_addr[3] = 0x00;
		context->mac_addr[4] = 0x53;
		context->mac_addr[5] = sys_rand8_get();
	}

	return context->mac_addr;
}

static void net_test_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_test_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);

	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		ethernet_init(iface);
	}
}

/**
 * @brief IPv6 handle RA message
 */
static void prepare_ra_message(struct net_pkt *pkt)
{
	struct net_eth_hdr hdr;

	net_buf_unref(pkt->buffer);
	pkt->buffer = NULL;

	net_pkt_alloc_buffer(pkt, sizeof(struct net_eth_hdr) +
			     sizeof(icmpv6_ra), NET_AF_UNSPEC, K_NO_WAIT);
	net_pkt_cursor_init(pkt);

	hdr.type = net_htons(NET_ETH_PTYPE_IPV6);
	memset(&hdr.src, 0, sizeof(struct net_eth_addr));
	memcpy(&hdr.dst, net_if_get_link_addr(net_pkt_iface(pkt))->addr,
	       sizeof(struct net_eth_addr));

	net_pkt_set_overwrite(pkt, false);

	net_pkt_write(pkt, &hdr, sizeof(struct net_eth_hdr));
	net_pkt_write(pkt, icmpv6_ra, sizeof(icmpv6_ra));

	net_pkt_cursor_init(pkt);
}

static void inject_na_message(struct net_if *iface, struct net_in6_addr *src,
			      struct net_in6_addr *dst, struct net_in6_addr *target,
			      uint8_t flags)
{
	struct net_eth_hdr hdr;
	struct net_pkt *pkt;
	uint8_t na_flags[] = { flags, 0, 0, 0 };
	uint8_t na_tlla_opt[] = { 0x02, 0x01, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa };

	pkt = net_pkt_alloc_with_buffer(iface, TEST_MSG_SIZE, NET_AF_INET6,
					NET_IPPROTO_ICMPV6, K_NO_WAIT);
	zassert_not_null(pkt, "Failed to allocate packet");

	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	hdr.type = net_htons(NET_ETH_PTYPE_IPV6);
	memset(&hdr.src, 0xaa, sizeof(struct net_eth_addr));
	memcpy(&hdr.dst, net_if_get_link_addr(net_pkt_iface(pkt))->addr,
	       sizeof(struct net_eth_addr));

	/* Reserve space for the L2 header. */
	net_buf_reserve(pkt->frags, sizeof(struct net_eth_hdr));
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, false);

	zassert_ok(net_ipv6_create(pkt, src, dst));
	zassert_ok(net_icmpv6_create(pkt, NET_ICMPV6_NA, 0));
	zassert_ok(net_pkt_write(pkt, na_flags, sizeof(na_flags)));
	zassert_ok(net_pkt_write(pkt, target, sizeof(struct net_in6_addr)));
	zassert_ok(net_pkt_write(pkt, na_tlla_opt, sizeof(na_tlla_opt)));

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);

	/* Fill L2 header. */
	net_buf_push_mem(pkt->frags, &hdr, sizeof(struct net_eth_hdr));

	net_pkt_cursor_init(pkt);
	zassert_ok((net_recv_data(iface, pkt)), "Data receive for NA failed.");
}

static void inject_dad_ns_loopback(struct net_if *iface,
				   const struct net_in6_addr *target,
				   const uint8_t *nonce,
				   bool include_nonce,
				   uint8_t nonce_opt_len)
{
	struct net_eth_hdr hdr;
	struct net_pkt *pkt;
	struct net_in6_addr dst;
	const struct net_in6_addr *src;
	uint32_t reserved = 0U;
	uint8_t nonce_opt[32];
	size_t nonce_opt_size = 0U;

	pkt = net_pkt_alloc_with_buffer(iface, TEST_MSG_SIZE, NET_AF_INET6,
					NET_IPPROTO_ICMPV6, K_NO_WAIT);
	zassert_not_null(pkt, "Failed to allocate loopback NS packet");

	src = net_ipv6_unspecified_address();
	net_ipv6_addr_create_solicited_node(target, &dst);
	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	hdr.type = net_htons(NET_ETH_PTYPE_IPV6);
	memset(&hdr.src, 0xaa, sizeof(struct net_eth_addr));
	hdr.dst.addr[0] = 0x33;
	hdr.dst.addr[1] = 0x33;
	hdr.dst.addr[2] = 0xff;
	hdr.dst.addr[3] = target->s6_addr[13];
	hdr.dst.addr[4] = target->s6_addr[14];
	hdr.dst.addr[5] = target->s6_addr[15];

	net_buf_reserve(pkt->frags, sizeof(struct net_eth_hdr));
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, false);

	zassert_ok(net_ipv6_create(pkt, src, &dst));
	zassert_ok(net_icmpv6_create(pkt, NET_ICMPV6_NS, 0));
	zassert_ok(net_pkt_write_be32(pkt, reserved));
	zassert_ok(net_pkt_write(pkt, target, sizeof(struct net_in6_addr)));

	if (include_nonce) {
		zassert_true(nonce_opt_len >= 1U, "Invalid nonce option length");
		zassert_not_null(nonce, "Missing DAD nonce");
		nonce_opt_size = (size_t)nonce_opt_len * 8U;
		zassert_true(nonce_opt_size <= sizeof(nonce_opt), "Nonce option too long");
		nonce_opt[0] = NET_ICMPV6_ND_OPT_NONCE;
		nonce_opt[1] = nonce_opt_len;
		memset(&nonce_opt[2], 0x5a, nonce_opt_size - 2U);
		memcpy(&nonce_opt[2], nonce, 6U);
		zassert_ok(net_pkt_write(pkt, nonce_opt, nonce_opt_size));
	}

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);

	net_buf_push_mem(pkt->frags, &hdr, sizeof(struct net_eth_hdr));
	net_pkt_cursor_init(pkt);
	zassert_ok(net_recv_data(iface, pkt), "Data receive for reflected NS failed.");
}

static void skip_headers(struct net_pkt *pkt)
{
	net_pkt_cursor_init(pkt);
	net_pkt_skip(pkt, sizeof(struct net_eth_hdr));
	net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt) + net_pkt_ipv6_ext_len(pkt));
	net_pkt_skip(pkt, sizeof(struct net_icmp_hdr));
}

static struct net_icmp_hdr *get_icmp_hdr(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(icmp_access, struct net_icmp_hdr);
	/* First frag is the ll header */
	struct net_buf *bak = pkt->buffer;
	struct net_pkt_cursor backup;
	struct net_icmp_hdr *hdr;

	pkt->buffer = bak->frags;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	if (net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt) +
			 net_pkt_ipv6_ext_len(pkt))) {
		hdr = NULL;
		goto out;
	}

	hdr = (struct net_icmp_hdr *)net_pkt_get_data(pkt, &icmp_access);

out:
	pkt->buffer = bak;

	net_pkt_cursor_restore(pkt, &backup);

	return hdr;
}


static int tester_send(const struct device *dev, struct net_pkt *pkt)
{
	struct net_icmp_hdr *icmp;

	if (!pkt->buffer) {
		TC_ERROR("No data to send!\n");
		return -ENODATA;
	}

	/* A test that inspects the transmitted frames itself gets them before
	 * the ICMPv6 handling below, which would otherwise clone the packet
	 * back into the receive path.
	 */
	if (tx_handler != NULL && tx_handler->fn(pkt, tx_handler->user_data)) {
		return 0;
	}

	icmp = get_icmp_hdr(pkt);

	/* MLD reports are sent by the stack on its own and are not counted */
	if (icmp->type == NET_ICMPV6_MLDv2 || icmp->type == NET_ICMPV6_MLDv1_REPORT ||
	    icmp->type == NET_ICMPV6_MLDv1_DONE) {
		return 0;
	}

	atomic_inc(&pkt_num);

	/* Reply with RA message */
	if (icmp->type == NET_ICMPV6_RS) {
		if (expecting_ra) {
			prepare_ra_message(pkt);
		} else {
			goto out;
		}
	}

	if (icmp->type == NET_ICMPV6_NS) {
		if (ns_handler != NULL) {
			ns_handler->fn(pkt, ns_handler->user_data);
		}

		if (dad_time[0] == 0U) {
			dad_time[0] = k_uptime_get_32();
		} else if (dad_time[1] == 0U) {
			dad_time[1] = k_uptime_get_32();
		} else if (dad_time[2] == 0U) {
			dad_time[2] = k_uptime_get_32();
		}

		goto out;
	}

	/* Feed this data back to us */
	if (net_recv_data(net_pkt_iface(pkt),
			  net_pkt_clone(pkt, K_NO_WAIT)) < 0) {
		TC_ERROR("Data receive failed.");
		goto out;
	}

	return 0;

out:
	test_failed = true;

	return 0;
}

/* Ethernet interface (interface under test) */
struct net_test_ipv6 net_test_data;

static DEVICE_API(ethernet, net_test_if_api) = {
	.iface_api.init = net_test_iface_init,
	.send = tester_send,
};

#define _ETH_L2_LAYER ETHERNET_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(ETHERNET_L2)

NET_DEVICE_INIT(eth_ipv6_net, "eth_ipv6_net",
		net_test_dev_init, NULL, &net_test_data, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		&net_test_if_api, _ETH_L2_LAYER, _ETH_L2_CTX_TYPE,
		NET_ETH_MTU);

static void test_iface_down_up(void)
{
	zassert_ok(net_if_down(TEST_NET_IF), "Failed to bring iface down");
	k_msleep(10);
	zassert_ok(net_if_up(TEST_NET_IF), "Failed to bring iface up");
}

static void test_iface_down_up_delayed_carrier(void)
{
	zassert_ok(net_if_down(TEST_NET_IF), "Failed to bring iface down");
	k_msleep(10);
	net_if_carrier_off(TEST_NET_IF);
	zassert_ok(net_if_up(TEST_NET_IF), "Failed to bring iface up");
	k_msleep(10);
	net_if_carrier_on(TEST_NET_IF);
}

static void test_iface_carrier_off_on(void)
{
	net_if_carrier_off(TEST_NET_IF);
	k_msleep(10);
	net_if_carrier_on(TEST_NET_IF);
}

/* dummy interface for multi-interface tests */
static int dummy_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

struct net_test_ipv6 net_dummy_data;

static DEVICE_API(dummy, net_dummy_if_api) = {
		.iface_api.init = net_test_iface_init,
		.send = dummy_send,
};

#define _DUMMY_L2_LAYER DUMMY_L2
#define _DUMMY_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(DUMMY_L2)

NET_DEVICE_INIT(eth_ipv6_net_dummy, "eth_ipv6_net_dummy",
		net_test_dev_init, NULL, &net_dummy_data,
		NULL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		&net_dummy_if_api, _DUMMY_L2_LAYER, _DUMMY_L2_CTX_TYPE,
		127);

/**
 * @brief IPv6 add neighbor
 */
static void add_neighbor(void)
{
	struct net_nbr *nbr;
	struct net_linkaddr lladdr;

	lladdr.addr[0] = 0x01;
	lladdr.addr[1] = 0x02;
	lladdr.addr[2] = 0x33;
	lladdr.addr[3] = 0x44;
	lladdr.addr[4] = 0x05;
	lladdr.addr[5] = 0x06;

	lladdr.len = 6U;
	lladdr.type = NET_LINK_ETHERNET;

	nbr = net_ipv6_nbr_add(TEST_NET_IF, &peer_addr, &lladdr,
			       false, NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Cannot add peer %s to neighbor cache\n",
			 net_sprint_ipv6_addr(&peer_addr));
}

static void rm_neighbor(void)
{
	struct net_linkaddr lladdr;

	lladdr.addr[0] = 0x01;
	lladdr.addr[1] = 0x02;
	lladdr.addr[2] = 0x33;
	lladdr.addr[3] = 0x44;
	lladdr.addr[4] = 0x05;
	lladdr.addr[5] = 0x06;

	lladdr.len = 6U;
	lladdr.type = NET_LINK_ETHERNET;

	net_ipv6_nbr_rm(TEST_NET_IF, &peer_addr);
}

/**
 * @brief IPv6 add more than max neighbors
 */
static void add_max_neighbors(void)
{
	struct net_in6_addr dst_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					 0, 0, 0, 0, 0, 0, 0, 0x3 } } };
	struct net_nbr *nbr;
	struct net_linkaddr lladdr;
	uint8_t i;

	lladdr.addr[0] = 0x01;
	lladdr.addr[1] = 0x02;
	lladdr.addr[2] = 0x33;
	lladdr.addr[3] = 0x44;
	lladdr.addr[4] = 0x05;
	lladdr.addr[5] = 0x07;

	lladdr.len = 6U;
	lladdr.type = NET_LINK_ETHERNET;

	for (i = 0U; i < CONFIG_NET_IPV6_MAX_NEIGHBORS + 1; i++) {
		lladdr.addr[5] += i;
		dst_addr.s6_addr[15] += i;
		nbr = net_ipv6_nbr_add(TEST_NET_IF, &dst_addr,
				       &lladdr, false,
				       NET_IPV6_NBR_STATE_STALE);
		zassert_not_null(nbr, "Cannot add peer %s to neighbor cache\n",
				 net_sprint_ipv6_addr(&dst_addr));
	}
}

static void rm_max_neighbors(void)
{
	struct net_in6_addr dst_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					 0, 0, 0, 0, 0, 0, 0, 0x3 } } };
	struct net_linkaddr lladdr;
	uint8_t i;

	lladdr.addr[0] = 0x01;
	lladdr.addr[1] = 0x02;
	lladdr.addr[2] = 0x33;
	lladdr.addr[3] = 0x44;
	lladdr.addr[4] = 0x05;
	lladdr.addr[5] = 0x07;

	lladdr.len = 6U;
	lladdr.type = NET_LINK_ETHERNET;

	for (i = 0U; i < CONFIG_NET_IPV6_MAX_NEIGHBORS + 1; i++) {
		lladdr.addr[5] += i;
		dst_addr.s6_addr[15] += i;
		net_ipv6_nbr_rm(TEST_NET_IF, &dst_addr);
	}
}

/**
 * @brief IPv6 neighbor lookup fail
 */
static void nbr_lookup_fail(void)
{
	struct net_nbr *nbr;

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &peer_addr);
	zassert_is_null(nbr, "Neighbor %s found in cache\n",
			net_sprint_ipv6_addr(&peer_addr));

}

/**
 * @brief IPv6 neighbor lookup ok
 */
static void nbr_lookup_ok(void)
{
	struct net_nbr *nbr;

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &peer_addr);
	zassert_not_null(nbr, "Neighbor %s not found in cache\n",
			 net_sprint_ipv6_addr(&peer_addr));
}

/**
 * @brief IPv6 setup
 */
static void *ipv6_setup(void)
{
	struct net_if_addr *ifaddr = NULL, *ifaddr2;
	struct net_in6_addr solicited_node_mcast;
	struct net_if *iface = TEST_NET_IF;
	struct net_if *iface2 = NULL;
	struct net_if_ipv6 *ipv6;
	int i;

	zassert_not_null(iface, "Interface is NULL");

	/* We cannot use net_if_ipv6_addr_add() to add the address to
	 * network interface in this case as that would trigger DAD which
	 * we are not prepared to handle here. So instead add the address
	 * manually in this special case so that subsequent tests can
	 * pass.
	 */
	zassert_false(net_if_config_ipv6_get(iface, &ipv6) < 0,
			"IPv6 config is not valid");

	for (i = 0; i < NET_IF_MAX_IPV6_ADDR; i++) {
		if (iface->config.ip.ipv6->unicast[i].is_used) {
			continue;
		}

		ifaddr = &iface->config.ip.ipv6->unicast[i];

		ifaddr->is_used = true;
		ifaddr->address.family = NET_AF_INET6;
		ifaddr->addr_type = NET_ADDR_MANUAL;
		ifaddr->addr_state = NET_ADDR_PREFERRED;
		ifaddr_record = ifaddr;
		net_ipaddr_copy(&ifaddr->address.in6_addr, &my_addr);
		break;
	}

	ifaddr2 = net_if_ipv6_addr_lookup(&my_addr, &iface2);
	zassert_true(ifaddr2 == ifaddr, "Invalid ifaddr (%p vs %p)\n", ifaddr, ifaddr2);

	/* As the address was added by hand above, the solicited-node multicast
	 * group that net_if_ipv6_addr_add() would have joined (RFC 4291 ch 2.8)
	 * needs to be joined manually too.
	 */
	net_ipv6_addr_create_solicited_node(&my_addr, &solicited_node_mcast);
	zassert_ok(net_ipv6_mld_join(iface, &solicited_node_mcast),
		   "Cannot join solicited node multicast group");

	/* The semaphore is there to wait the data to be received. */
	k_sem_init(&wait_data, 0, UINT_MAX);

	nbr_lookup_fail();
	add_neighbor();
	add_max_neighbors();
	nbr_lookup_ok();
	k_sleep(K_MSEC(50));

	/* Last, randomized MAC byte needs to be copied to the expected autoconf
	 * address.
	 */
	test_ra_autoconf_addr.s6_addr[15] = net_if_get_link_addr(iface)->addr[5];

	return NULL;
}

static void ipv6_before(void *fixture)
{
	ARG_UNUSED(fixture);

	ns_handler = NULL;
	tx_handler = NULL;
}

static void ipv6_teardown(void *dummy)
{
	ARG_UNUSED(dummy);
	struct net_if *iface = TEST_NET_IF;

	rm_max_neighbors();
	rm_neighbor();

	net_ipv6_addr_create(&multicast_addr, 0xff02, 0, 0, 0, 0, 0, 0, 0x0001);
	net_if_ipv6_maddr_rm(iface, &multicast_addr);
	ifaddr_record->is_used = false;
}

/**
 * @brief IPv6 compare prefix
 *
 */
ZTEST(net_ipv6, test_cmp_prefix)
{
	bool st;

	struct net_in6_addr prefix1 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	struct net_in6_addr prefix2 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x2 } } };

	st = net_ipv6_is_prefix((uint8_t *)&prefix1, (uint8_t *)&prefix2, 64);
	zassert_true(st, "Prefix /64  compare failed");

	st = net_ipv6_is_prefix((uint8_t *)&prefix1, (uint8_t *)&prefix2, 65);
	zassert_true(st, "Prefix /65 compare failed");

	/* Set one extra bit in the other prefix for testing /65 */
	prefix1.s6_addr[8] = 0x80;

	st = net_ipv6_is_prefix((uint8_t *)&prefix1, (uint8_t *)&prefix2, 65);
	zassert_false(st, "Prefix /65 compare should have failed");

	/* Set two bits in prefix2, it is now /66 */
	prefix2.s6_addr[8] = 0xc0;

	st = net_ipv6_is_prefix((uint8_t *)&prefix1, (uint8_t *)&prefix2, 65);
	zassert_true(st, "Prefix /65 compare failed");

	/* Set all remaining bits in prefix2, it is now /128 */
	(void)memset(&prefix2.s6_addr[8], 0xff, 8);

	st = net_ipv6_is_prefix((uint8_t *)&prefix1, (uint8_t *)&prefix2, 65);
	zassert_true(st, "Prefix /65 compare failed");

	/* Comparing /64 should be still ok */
	st = net_ipv6_is_prefix((uint8_t *)&prefix1, (uint8_t *)&prefix2, 64);
	zassert_true(st, "Prefix /64 compare failed");

	/* But comparing /66 should should fail */
	st = net_ipv6_is_prefix((uint8_t *)&prefix1, (uint8_t *)&prefix2, 66);
	zassert_false(st, "Prefix /66 compare should have failed");

}

/**
 * @brief IPv6 send NS extra options
 */
ZTEST(net_ipv6, test_send_ns_extra_options)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(icmpv6_ns_invalid),
					NET_AF_UNSPEC, 0, K_MSEC(WAIT_TIME));

	zassert_not_null(pkt, "Out of TX packets");

	net_pkt_write(pkt, icmpv6_ns_invalid, sizeof(icmpv6_ns_invalid));
	net_pkt_lladdr_clear(pkt);

	zassert_false((net_recv_data(iface, pkt) < 0),
		      "Data receive for invalid NS failed.");

}

/**
 * @brief IPv6 send NS no option
 */
ZTEST(net_ipv6, test_send_ns_no_options)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(icmpv6_ns_no_sllao),
					NET_AF_UNSPEC, 0, K_MSEC(WAIT_TIME));

	zassert_not_null(pkt, "Out of TX packets");

	net_pkt_write(pkt, icmpv6_ns_no_sllao, sizeof(icmpv6_ns_no_sllao));
	net_pkt_lladdr_clear(pkt);

	zassert_false((net_recv_data(iface, pkt) < 0),
		      "Data receive for invalid NS failed.");
}

struct ext_hdr_test_case {
	const char *name;
	const unsigned char *data;
	size_t len;
};

static const struct ext_hdr_test_case ext_hdr_test_cases[] = {
	{ "exthdr_len_too_long", ipv6_ext_hdr_err_1, sizeof(ipv6_ext_hdr_err_1) },
	{ "padn_opt_len_too_large", ipv6_ext_hdr_err_2, sizeof(ipv6_ext_hdr_err_2) },
	{ "unknown_opt_len_too_large", ipv6_ext_hdr_err_3, sizeof(ipv6_ext_hdr_err_3) },
	{ "opt_len_check_underflow", ipv6_ext_hdr_err_4, sizeof(ipv6_ext_hdr_err_4) },
};

static const char *ext_hdr_test_name(size_t index, const void *value)
{
	const struct ext_hdr_test_case *tc = value;

	ARG_UNUSED(index);
	return tc->name;
}

static const struct ztest_param_values ext_hdr_cases = {
	.values    = ext_hdr_test_cases,
	.count     = ARRAY_SIZE(ext_hdr_test_cases),
	.elem_size = sizeof(ext_hdr_test_cases[0]),
	.name_cb   = ext_hdr_test_name,
};

/* Feed a malformed extension header packet directly to net_ipv6_input() so the
 * verdict and drop statistic can be checked synchronously, without the timing
 * noise of the asynchronous RX path. The packet must be rejected, so it is
 * dropped and the IPv6 drop count increases by one.
 */
ZTEST_P(net_ipv6, test_ipv6_ext_hdr_len_bounds)
{
	const struct ext_hdr_test_case *tc = ZTEST_GET_PARAM_PTR(struct ext_hdr_test_case);
	struct net_stats_ip ipv6_stats_before = { 0 };
	struct net_stats_ip ipv6_stats_after = { 0 };
	enum net_verdict verdict;
	struct net_pkt *pkt;
	struct net_if *iface = TEST_NET_IF;

	pkt = net_pkt_alloc_with_buffer(iface, tc->len, NET_AF_INET6, 0, K_MSEC(WAIT_TIME));

	zassert_not_null(pkt, "Out of TX packets");

	zassert_ok(net_pkt_write(pkt, tc->data, tc->len), "Failed to write packet");
	net_pkt_cursor_init(pkt);
	net_pkt_lladdr_clear(pkt);

	zassert_ok(net_mgmt(NET_REQUEST_STATS_GET_IPV6, NULL, &ipv6_stats_before,
			    sizeof(ipv6_stats_before)),
		   "Failed to retrieve stats");

	verdict = net_ipv6_input(pkt);

	zassert_ok(net_mgmt(NET_REQUEST_STATS_GET_IPV6, NULL, &ipv6_stats_after,
			    sizeof(ipv6_stats_after)),
		   "Failed to retrieve stats");

	zassert_equal(verdict, NET_DROP, "Packet was not dropped: %s", tc->name);
	zassert_equal(ipv6_stats_before.drop + 1, ipv6_stats_after.drop,
		      "Packet was not counted as an IPv6 drop: %s", tc->name);
}

ZTEST_INSTANTIATE_TEST_SUITE_P(bounds, net_ipv6, test_ipv6_ext_hdr_len_bounds, ext_hdr_cases);

struct test_nd_context {
	struct k_sem wait_ns;
	struct net_in6_addr *exp_ns_addr;
	bool reply;
};

static void expect_nd_ns(struct net_pkt *pkt, void *user_data)
{
	uint32_t res_bytes;
	struct net_in6_addr target;
	struct test_nd_context *ctx = user_data;

	skip_headers(pkt);

	zassert_ok(net_pkt_read_be32(pkt, &res_bytes), "Failed to read reserved bytes");
	zassert_equal(0, res_bytes, "Reserved bytes must be zeroed");
	zassert_ok(net_pkt_read(pkt, &target, sizeof(struct net_in6_addr)),
		   "Failed to read target address");

	if (net_ipv6_addr_cmp(ctx->exp_ns_addr, &target)) {
		if (ctx->reply) {
			inject_na_message(net_pkt_iface(pkt), &target, &my_addr,
					  &target, NET_ICMPV6_NA_FLAG_SOLICITED);
		}

		k_sem_give(&ctx->wait_ns);
	}
}

/* Poll a packet counter until it reaches the expected value. Returns false
 * on timeout or if the counter went past it.
 */
static bool wait_for_count(atomic_t *count, int expected, int32_t timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() <= end) {
		if (atomic_get(count) >= expected) {
			return atomic_get(count) == expected;
		}

		k_sleep(K_MSEC(10));
	}

	return false;
}

static bool wait_for_pending_queue_empty(struct net_nbr *nbr, int32_t timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() <= end) {
		if (k_fifo_is_empty(&net_ipv6_nbr_data(nbr)->pending_queue)) {
			return true;
		}

		k_sleep(K_MSEC(10));
	}

	return false;
}

extern int net_ipv6_nbr_test_cancel(void);

ZTEST(net_ipv6, test_send_neighbor_discovery)
{
	static struct test_nd_context ctx = {
		.exp_ns_addr = &test_router_addr,
		.reply = true
	};
	static struct test_ns_handler handler = {
		.fn = expect_nd_ns,
		.user_data = &ctx
	};
	struct net_stats_ip ipv6_stats_before = { 0 };
	struct net_stats_ip ipv6_stats_after = { 0 };
	enum net_verdict verdict;
	struct net_nbr *nbr;
	struct k_mem_slab *tx;
	struct net_buf_pool *tx_data;
	int avail_buf_count;
	int avail_pkt_count;
	int ret;

	net_pkt_get_info(NULL, &tx, NULL, &tx_data);

	k_sem_init(&ctx.wait_ns, 0, 1);
	ns_handler = &handler;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);

	/* Make sure we can queue two packets */
	atomic_clear(&pkt_num);

	avail_buf_count = atomic_get(&tx_data->avail_count);
	avail_pkt_count = k_mem_slab_num_free_get(tx);

	zassert_ok(net_mgmt(NET_REQUEST_STATS_GET_IPV6, NULL, &ipv6_stats_before,
			    sizeof(ipv6_stats_before)),
		   "Failed to retrieve stats");

	verdict = send_msg(&my_addr, &test_router_addr);
	zassert_equal(verdict, NET_OK, "Packet was dropped (%d)", verdict);

	/* Second attempt should be queued and give no NS. */
	verdict = send_msg(&my_addr, &test_router_addr);
	zassert_equal(verdict, NET_OK, "Packet was dropped (%d)", verdict);

	/* At this point we should have sent one NS and queued one packet. */
	zassert_equal(atomic_get(&pkt_num), 1, "Unexpected number of packets sent (%ld)",
		      atomic_get(&pkt_num));

	zassert_ok(k_sem_take(&ctx.wait_ns, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for expected NS");
	k_sleep(K_MSEC(10));

	/* Neighbor should be here now. */
	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &test_router_addr);
	zassert_not_null(nbr, "Neighbor not found.");
	zassert_equal(net_ipv6_nbr_data(nbr)->state, NET_IPV6_NBR_STATE_REACHABLE,
		      "Neighbor should be reachable at this point.");

	/* Packet count should now be 3, one for the first NS and two
	 * for the queued packets.
	 */
	zassert_equal(atomic_get(&pkt_num), 3, "Unexpected number of packets sent (%ld)",
		      atomic_get(&pkt_num));

	/* Third attempt (neighbor valid) should give no NS. */
	verdict = send_msg(&my_addr, &test_router_addr);
	zassert_equal(verdict, NET_OK, "Packet was dropped (%d)", verdict);
	zassert_equal(k_sem_take(&ctx.wait_ns, K_MSEC(10)), -EAGAIN,
		      "Should not get NS");

	/* Packet count should be 4 as we sent one more packet. */
	zassert_equal(atomic_get(&pkt_num), 4, "Unexpected number of packets sent (%ld)",
		      atomic_get(&pkt_num));

	/* A packet that waited for the neighbor is counted once, when it is
	 * sent, so the counter matches the packets the driver got.
	 */
	zassert_ok(net_mgmt(NET_REQUEST_STATS_GET_IPV6, NULL, &ipv6_stats_after,
			    sizeof(ipv6_stats_after)),
		   "Failed to retrieve stats");
	zexpect_equal(ipv6_stats_after.sent - ipv6_stats_before.sent, atomic_get(&pkt_num),
		      "IPv6 sent count %u differs from packets sent %ld",
		      ipv6_stats_after.sent - ipv6_stats_before.sent, atomic_get(&pkt_num));

	/* If there are anything pending by the NS reply timer, then
	 * 1 is returned. A pending timer does not imply that a TX packet or
	 * buffer is still allocated at this point.
	 */
	ret = net_ipv6_nbr_test_cancel();
	ARG_UNUSED(ret);

	zassert_equal(k_mem_slab_num_free_get(tx), avail_pkt_count,
		      "Unexpected tx packet pool free count (%d vs %d)",
		      k_mem_slab_num_free_get(tx), avail_pkt_count);

	zassert_equal(atomic_get(&tx_data->avail_count), avail_buf_count,
		      "Unexpected tx data pool available count (%ld vs %d)",
		      atomic_get(&tx_data->avail_count), avail_buf_count);
}

ZTEST(net_ipv6, test_send_neighbor_discovery_timeout)
{
	enum net_verdict verdict;
	struct net_nbr *nbr;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);

	/* Make sure we can queue two packets */
	atomic_clear(&pkt_num);

	verdict = send_msg(&my_addr, &test_router_addr);
	zassert_equal(verdict, NET_OK, "Packet was dropped (%d)", verdict);

	/* Second attempt should be queued and give no NS. */
	verdict = send_msg(&my_addr, &test_router_addr);
	zassert_equal(verdict, NET_OK, "Packet was dropped (%d)", verdict);

	/* At this point we should have sent one NS and queued one packet. */
	zassert_equal(atomic_get(&pkt_num), 1, "Unexpected number of packets sent (%ld)",
		      atomic_get(&pkt_num));

	/* The NS reply timeout drops one packet and sends a new NS for the
	 * other one, so the packet count reaches 2.
	 */
	zassert_true(wait_for_count(&pkt_num, 2, 2 * WAIT_TIME_LONG),
		     "Unexpected number of packets sent (%ld)", atomic_get(&pkt_num));

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &test_router_addr);
	zassert_not_null(nbr, "Neighbor not found.");

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
}

struct test_nd_count_context {
	struct net_in6_addr *exp_ns_addr;
	atomic_t ns_count;
};

static void count_nd_ns(struct net_pkt *pkt, void *user_data)
{
	struct test_nd_count_context *ctx = user_data;
	struct net_in6_addr target;
	uint32_t res_bytes;

	skip_headers(pkt);

	zassert_ok(net_pkt_read_be32(pkt, &res_bytes), "Failed to read reserved bytes");
	zassert_ok(net_pkt_read(pkt, &target, sizeof(struct net_in6_addr)),
		   "Failed to read target address");

	if (net_ipv6_addr_cmp(ctx->exp_ns_addr, &target)) {
		atomic_inc(&ctx->ns_count);
	}
}

struct tx_pool_snapshot {
	int pkts;
	int bufs;
};

static void tx_pool_snapshot(struct tx_pool_snapshot *snap)
{
	struct k_mem_slab *tx;
	struct net_buf_pool *tx_data;

	net_pkt_get_info(NULL, &tx, NULL, &tx_data);

	snap->pkts = (int)k_mem_slab_num_free_get(tx);
	snap->bufs = (int)atomic_get(&tx_data->avail_count);

	/* Messages the stack sends on its own, such as MLD reports, may be in
	 * flight: sample again until two readings agree.
	 */
	for (int i = 0; i < 10; i++) {
		int pkts, bufs;

		k_sleep(K_MSEC(10));

		pkts = (int)k_mem_slab_num_free_get(tx);
		bufs = (int)atomic_get(&tx_data->avail_count);
		if (pkts == snap->pkts && bufs == snap->bufs) {
			break;
		}

		snap->pkts = pkts;
		snap->bufs = bufs;
	}
}

static void assert_tx_pool_restored(const struct tx_pool_snapshot *before)
{
	struct tx_pool_snapshot now;

	/* Let the TX thread release what it has already sent. */
	k_sleep(K_MSEC(WAIT_TIME));

	tx_pool_snapshot(&now);

	zassert_equal(now.pkts, before->pkts, "TX packet pool leaked %d packet(s) (%d vs %d)",
		      before->pkts - now.pkts, now.pkts, before->pkts);
	zassert_equal(now.bufs, before->bufs, "TX data pool leaked %d buffer(s) (%d vs %d)",
		      before->bufs - now.bufs, now.bufs, before->bufs);
}

static bool wait_for_nbr_removed(struct net_if *iface, const struct net_in6_addr *addr,
				 int32_t timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() <= end) {
		if (net_ipv6_nbr_lookup(iface, addr) == NULL) {
			return true;
		}

		k_sleep(K_MSEC(10));
	}

	return false;
}

/* Queue packets toward a neighbor that never answers. The first one
 * triggers the NS, the rest are appended to the pending queue.
 */
static void queue_pkts_to_unresolved_nbr(int count)
{
	int ret;

	for (int i = 0; i < count; i++) {
		ret = send_msg(&my_addr, &test_router_addr);
		zassert_equal(ret, 0, "Packet %d was dropped (%d)", i, ret);
	}

	k_sleep(K_MSEC(10));
}

static void inject_ra_message(struct net_if *iface)
{
	struct net_eth_hdr hdr;
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(iface, sizeof(hdr) + sizeof(icmpv6_ra),
					   NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Failed to allocate RA packet");

	hdr.type = net_htons(NET_ETH_PTYPE_IPV6);
	memset(&hdr.src, 0, sizeof(struct net_eth_addr));
	memcpy(&hdr.dst, net_if_get_link_addr(iface)->addr, sizeof(struct net_eth_addr));

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, false);

	zassert_ok(net_pkt_write(pkt, &hdr, sizeof(hdr)));
	zassert_ok(net_pkt_write(pkt, icmpv6_ra, sizeof(icmpv6_ra)));

	net_pkt_cursor_init(pkt);
	zassert_ok(net_recv_data(iface, pkt), "Data receive for RA failed.");
}

/* Inject an RA sent by the test router. The payload is what follows the ICMPv6
 * header: the RA header fields and the options.
 */
static void inject_ra_payload(struct net_if *iface, const uint8_t *payload, size_t len)
{
	struct net_eth_hdr hdr;
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, TEST_MSG_SIZE, NET_AF_INET6,
					NET_IPPROTO_ICMPV6, K_NO_WAIT);
	zassert_not_null(pkt, "Failed to allocate RA packet");

	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	hdr.type = net_htons(NET_ETH_PTYPE_IPV6);
	memset(&hdr.src, 0xaa, sizeof(struct net_eth_addr));
	memcpy(&hdr.dst, net_if_get_link_addr(iface)->addr, sizeof(struct net_eth_addr));

	net_buf_reserve(pkt->frags, sizeof(struct net_eth_hdr));
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, false);

	zassert_ok(net_ipv6_create(pkt, &test_router_addr, &all_nodes_mcast));
	zassert_ok(net_icmpv6_create(pkt, NET_ICMPV6_RA, 0));
	zassert_ok(net_pkt_write(pkt, payload, len));

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);

	net_buf_push_mem(pkt->frags, &hdr, sizeof(struct net_eth_hdr));

	net_pkt_cursor_init(pkt);
	zassert_ok(net_recv_data(iface, pkt), "Data receive for RA failed.");
}

static void inject_ra_no_sllao(struct net_if *iface)
{
	/* RA header followed by an MTU option, as the RA handler requires at
	 * least one option. The MTU value shows the RA was processed.
	 */
	static const uint8_t ra_hdr[] = { 0x40, 0x00, 0x07, 0x08, 0x00, 0x00,
					  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					  0x05, 0x01, 0x00, 0x00, 0x00, 0x00,
					  0x05, 0x78 };

	inject_ra_payload(iface, ra_hdr, sizeof(ra_hdr));
}

/* Inject an RA whose Prefix Information option has the on-link and autonomous
 * flags set. The lifetimes are given in seconds.
 */
static void inject_ra_prefix(struct net_if *iface, const struct net_in6_addr *prefix,
			     uint32_t valid_lifetime, uint32_t preferred_lifetime)
{
	/* RA header and SLLAO of the test router, as in icmpv6_ra[] */
	static const uint8_t ra_hdr[] = {0x40, 0x00, 0x07, 0x08, 0x00, 0x00, 0x00,
					 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
					 0x00, 0x60, 0x97, 0x07, 0x69, 0xea};
	struct net_icmpv6_nd_opt_hdr opt_hdr = {
		.type = NET_ICMPV6_ND_OPT_PREFIX_INFO,
		.len = 4,
	};
	struct net_icmpv6_nd_opt_prefix_info prefix_info = {
		.prefix_len = 64,
		.flags = NET_ICMPV6_RA_FLAG_ONLINK | NET_ICMPV6_RA_FLAG_AUTONOMOUS,
		.valid_lifetime = net_htonl(valid_lifetime),
		.preferred_lifetime = net_htonl(preferred_lifetime),
	};
	uint8_t ra[sizeof(ra_hdr) + sizeof(opt_hdr) + sizeof(prefix_info)];

	net_ipv6_addr_copy_raw(prefix_info.prefix, prefix->s6_addr);

	memcpy(ra, ra_hdr, sizeof(ra_hdr));
	memcpy(&ra[sizeof(ra_hdr)], &opt_hdr, sizeof(opt_hdr));
	memcpy(&ra[sizeof(ra_hdr) + sizeof(opt_hdr)], &prefix_info, sizeof(prefix_info));

	inject_ra_payload(iface, ra, sizeof(ra));
}

/* Two queued packets, no NA: the first NS timeout drops one packet and
 * re-solicits for the other, the second timeout drops it and frees the
 * neighbor. Nothing may stay allocated after that.
 */
ZTEST(net_ipv6, test_send_neighbor_discovery_timeout_one_pending)
{
	static struct test_nd_count_context ctx = {
		.exp_ns_addr = &test_router_addr,
	};
	static struct test_ns_handler handler = {
		.fn = count_nd_ns,
		.user_data = &ctx
	};
	struct tx_pool_snapshot before;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	k_sleep(K_MSEC(10));

	atomic_clear(&ctx.ns_count);
	ns_handler = &handler;

	tx_pool_snapshot(&before);

	queue_pkts_to_unresolved_nbr(2);
	zassert_equal(atomic_get(&ctx.ns_count), 1, "Unexpected number of NS sent (%ld)",
		      atomic_get(&ctx.ns_count));

	zassert_true(wait_for_nbr_removed(TEST_NET_IF, &test_router_addr,
					  3 * WAIT_TIME_NS_TIMEOUT),
		     "Neighbor was not removed after NS timeouts");

	zassert_equal(atomic_get(&ctx.ns_count), 2, "Unexpected number of NS sent (%ld)",
		      atomic_get(&ctx.ns_count));

	assert_tx_pool_restored(&before);
}

/* Three queued packets, no NA: every NS timeout drops one packet and sends
 * a new NS for the rest, until the last one goes and the neighbor is freed.
 */
ZTEST(net_ipv6, test_send_neighbor_discovery_timeout_many_pending)
{
	static struct test_nd_count_context ctx = {
		.exp_ns_addr = &test_router_addr,
	};
	static struct test_ns_handler handler = {
		.fn = count_nd_ns,
		.user_data = &ctx
	};
	struct tx_pool_snapshot before;
	struct net_nbr *nbr;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	k_sleep(K_MSEC(10));

	atomic_clear(&ctx.ns_count);
	ns_handler = &handler;

	tx_pool_snapshot(&before);

	queue_pkts_to_unresolved_nbr(3);
	zassert_equal(atomic_get(&ctx.ns_count), 1, "Unexpected number of NS sent (%ld)",
		      atomic_get(&ctx.ns_count));

	/* First timeout: one packet dropped, two left, a new NS expected. */
	zassert_true(wait_for_count(&ctx.ns_count, 2, 2 * WAIT_TIME_LONG),
		     "No NS sent after timeout with packets queued (%ld)",
		     atomic_get(&ctx.ns_count));

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &test_router_addr);
	zassert_not_null(nbr, "Neighbor not found.");
	zassert_false(k_fifo_is_empty(&net_ipv6_nbr_data(nbr)->pending_queue),
		      "Pending queue should not be empty yet");
	zassert_not_equal(net_ipv6_nbr_data(nbr)->send_ns, 0,
			  "NS timeout not armed although packets are queued");

	zassert_true(wait_for_nbr_removed(TEST_NET_IF, &test_router_addr,
					  3 * WAIT_TIME_NS_TIMEOUT),
		     "Neighbor was not removed after NS timeouts");

	zassert_equal(atomic_get(&ctx.ns_count), 3, "Unexpected number of NS sent (%ld)",
		      atomic_get(&ctx.ns_count));

	assert_tx_pool_restored(&before);
}

/* The neighbor gets a link address while packets are queued, without an
 * NA. The NS reply timeout then sends the queued packets instead of
 * dropping them.
 */
ZTEST(net_ipv6, test_send_neighbor_discovery_timeout_resolved)
{
	static struct test_nd_count_context ctx = {
		.exp_ns_addr = &test_router_addr,
	};
	static struct test_ns_handler handler = {
		.fn = count_nd_ns,
		.user_data = &ctx
	};
	static const uint8_t mac[] = { 0x00, 0x60, 0x97, 0x07, 0x69, 0xea };
	struct tx_pool_snapshot before;
	struct net_linkaddr lladdr;
	struct net_nbr *nbr;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	k_sleep(K_MSEC(10));

	atomic_clear(&ctx.ns_count);
	ns_handler = &handler;
	atomic_clear(&pkt_num);

	tx_pool_snapshot(&before);

	queue_pkts_to_unresolved_nbr(2);
	zassert_equal(atomic_get(&ctx.ns_count), 1, "Unexpected number of NS sent (%ld)",
		      atomic_get(&ctx.ns_count));

	zassert_ok(net_linkaddr_set(&lladdr, mac, sizeof(mac)));

	nbr = net_ipv6_nbr_add(TEST_NET_IF, &test_router_addr, &lladdr, false,
			       NET_IPV6_NBR_STATE_STALE);
	zassert_not_null(nbr, "Neighbor not found.");
	zassert_not_equal(nbr->idx, NET_NBR_LLADDR_UNKNOWN, "Link address not set");

	/* The NS reply timeout sends the queued packets. */
	zassert_true(wait_for_pending_queue_empty(nbr, 2 * WAIT_TIME_LONG),
		     "Pending queue not drained");

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &test_router_addr);
	zassert_not_null(nbr, "Neighbor not found.");

	/* Everything but the NS packets must have gone out. */
	zassert_equal(atomic_get(&pkt_num) - atomic_get(&ctx.ns_count), 2,
		      "Pending packets not sent (%ld)",
		      atomic_get(&pkt_num) - atomic_get(&ctx.ns_count));

	assert_tx_pool_restored(&before);

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
}

/* An RA from the neighbor resolves it. Pending packets are sent from the
 * RA handler and must be released once sent.
 */
ZTEST(net_ipv6, test_send_neighbor_discovery_ra_drain)
{
	static struct test_nd_count_context ctx = {
		.exp_ns_addr = &test_router_addr,
	};
	static struct test_ns_handler handler = {
		.fn = count_nd_ns,
		.user_data = &ctx
	};
	struct tx_pool_snapshot before;
	struct net_nbr *nbr;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	k_sleep(K_MSEC(10));

	atomic_clear(&ctx.ns_count);
	ns_handler = &handler;

	tx_pool_snapshot(&before);

	queue_pkts_to_unresolved_nbr(2);
	zassert_equal(atomic_get(&ctx.ns_count), 1, "Unexpected number of NS sent (%ld)",
		      atomic_get(&ctx.ns_count));

	inject_ra_message(TEST_NET_IF);
	k_sleep(K_MSEC(WAIT_TIME));

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &test_router_addr);
	zassert_not_null(nbr, "Neighbor not found.");
	zassert_not_equal(nbr->idx, NET_NBR_LLADDR_UNKNOWN, "Link address not set");
	zassert_true(k_fifo_is_empty(&net_ipv6_nbr_data(nbr)->pending_queue),
		     "Pending queue not drained");

	assert_tx_pool_restored(&before);

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
}

/* An RA without SLLAO does not resolve the neighbor. The pending packets
 * stay queued for the NS reply timeout instead of being sent.
 */
ZTEST(net_ipv6, test_send_neighbor_discovery_ra_no_sllao)
{
	static struct test_nd_count_context ctx = {
		.exp_ns_addr = &test_router_addr,
	};
	static struct test_ns_handler handler = {
		.fn = count_nd_ns,
		.user_data = &ctx
	};
	struct tx_pool_snapshot before;
	struct net_nbr *nbr;
	uint16_t mtu;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	k_sleep(K_MSEC(10));

	atomic_clear(&ctx.ns_count);
	ns_handler = &handler;
	mtu = net_if_get_mtu(TEST_NET_IF);

	tx_pool_snapshot(&before);

	queue_pkts_to_unresolved_nbr(2);
	zassert_equal(atomic_get(&ctx.ns_count), 1, "Unexpected number of NS sent (%ld)",
		      atomic_get(&ctx.ns_count));

	inject_ra_no_sllao(TEST_NET_IF);
	k_sleep(K_MSEC(WAIT_TIME));

	zassert_equal(net_if_get_mtu(TEST_NET_IF), 1400, "RA was not processed");
	net_if_set_mtu(TEST_NET_IF, mtu);

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &test_router_addr);
	zassert_not_null(nbr, "Neighbor not found.");
	zassert_equal(nbr->idx, NET_NBR_LLADDR_UNKNOWN, "Link address set without SLLAO");
	zassert_false(k_fifo_is_empty(&net_ipv6_nbr_data(nbr)->pending_queue),
		      "Pending packets sent to unresolved neighbor");

	zassert_true(wait_for_nbr_removed(TEST_NET_IF, &test_router_addr,
					  3 * WAIT_TIME_NS_TIMEOUT),
		     "Neighbor was not removed after NS timeouts");

	assert_tx_pool_restored(&before);
}

/* Removing a neighbor with packets still queued must release them. */
ZTEST(net_ipv6, test_send_neighbor_discovery_nbr_rm_pending)
{
	static struct test_nd_count_context ctx = {
		.exp_ns_addr = &test_router_addr,
	};
	static struct test_ns_handler handler = {
		.fn = count_nd_ns,
		.user_data = &ctx
	};
	struct tx_pool_snapshot before;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	k_sleep(K_MSEC(10));

	atomic_clear(&ctx.ns_count);
	ns_handler = &handler;

	tx_pool_snapshot(&before);

	queue_pkts_to_unresolved_nbr(2);
	zassert_equal(atomic_get(&ctx.ns_count), 1, "Unexpected number of NS sent (%ld)",
		      atomic_get(&ctx.ns_count));

	zassert_true(net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr),
		     "Neighbor not found.");

	assert_tx_pool_restored(&before);
}

static K_SEM_DEFINE(nbr_rm_sender_done, 0, 1);
static int nbr_rm_sender_ret;

static void nbr_rm_sender(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	nbr_rm_sender_ret = send_msg(&my_addr, &test_router_addr);
	k_sem_give(&nbr_rm_sender_done);
}

K_THREAD_STACK_DEFINE(nbr_rm_sender_stack, 2048);
static struct k_thread nbr_rm_sender_thread;

/* The mutex the sender is blocked on, or NULL if it is not blocked on one. */
static struct k_mutex *nbr_rm_sender_waits_on(void)
{
	if ((nbr_rm_sender_thread.base.thread_state & _THREAD_PENDING) == 0U ||
	    nbr_rm_sender_thread.base.pended_on == NULL) {
		return NULL;
	}

	return CONTAINER_OF(nbr_rm_sender_thread.base.pended_on, struct k_mutex, wait_q);
}

/* Earlier tests take the interface down and up, which restarts duplicate
 * address detection. When it succeeds, dad_timeout() removes the neighbor
 * entry for the address on the work queue running the stack's timers, and the
 * neighbor lock it takes for that would be handed over ahead of the sender. Once no address
 * is tentative, that work has run.
 */
static bool wait_for_dad_done(struct net_if *iface, int32_t timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() <= end) {
		bool tentative = false;

		ARRAY_FOR_EACH(iface->config.ip.ipv6->unicast, i) {
			if (iface->config.ip.ipv6->unicast[i].is_used &&
			    iface->config.ip.ipv6->unicast[i].addr_state == NET_ADDR_TENTATIVE) {
				tentative = true;
			}
		}

		if (!tentative) {
			return true;
		}

		k_sleep(K_MSEC(10));
	}

	return false;
}

/* For a link-local next hop net_ipv6_prepare_for_send() takes the interface
 * from the neighbor cache. The neighbor is removed by a higher priority
 * thread that was waiting for the neighbor lock, right after the sender's
 * lookup released it. The sender must not use the entry it found: removal
 * clears nbr->iface, and the packet must still go out through neighbor
 * discovery on the interface it was sent on.
 *
 * The lock itself orders the threads. This thread, cooperative, holds it and
 * lets the sender, preemptible and lowest, block on it inside the lookup.
 * Releasing it hands it to the sender without running it, and the removal
 * then blocks until the sender has done its lookup and released the lock.
 * For a link-local destination that lookup is the first time the send path
 * takes the neighbor lock.
 */
ZTEST(net_ipv6, test_send_neighbor_discovery_nbr_rm_after_lookup)
{
	static struct test_nd_count_context ctx = {
		.exp_ns_addr = &test_router_addr,
	};
	static struct test_ns_handler handler = {
		.fn = count_nd_ns,
		.user_data = &ctx
	};
	static const uint8_t mac[] = { 0x00, 0x60, 0x97, 0x07, 0x69, 0xea };
	struct tx_pool_snapshot before;
	struct net_linkaddr lladdr;
	struct k_mutex *lock = NULL;
	struct net_nbr *nbr;

	/* Priorities only order the threads that share a CPU. */
	Z_TEST_SKIP_IFDEF(CONFIG_SMP);

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	zassert_true(wait_for_dad_done(TEST_NET_IF, 2 * WAIT_TIME_LONG),
		     "Duplicate address detection did not finish");

	zassert_false(net_if_ipv6_addr_onlink(NULL, &test_router_addr),
		      "The neighbor is on-link by prefix");

	/* Removing an entry with a known link address is what clears its
	 * interface pointer.
	 */
	zassert_ok(net_linkaddr_set(&lladdr, mac, sizeof(mac)));
	nbr = net_ipv6_nbr_add(TEST_NET_IF, &test_router_addr, &lladdr, false,
			       NET_IPV6_NBR_STATE_STALE);
	zassert_not_null(nbr, "Neighbor not added");
	zassert_not_equal(nbr->idx, NET_NBR_LLADDR_UNKNOWN, "Link address not set");

	atomic_clear(&ctx.ns_count);
	ns_handler = &handler;
	nbr_rm_sender_ret = -1;
	k_sem_reset(&nbr_rm_sender_done);

	tx_pool_snapshot(&before);

	net_ipv6_nbr_lock();

	k_thread_create(&nbr_rm_sender_thread, nbr_rm_sender_stack,
			K_THREAD_STACK_SIZEOF(nbr_rm_sender_stack), nbr_rm_sender,
			NULL, NULL, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);

	for (int i = 0; i < 100 && lock == NULL; i++) {
		k_sleep(K_MSEC(10));
		lock = nbr_rm_sender_waits_on();
	}

	if (lock == NULL || lock->owner != k_current_get()) {
		/* The sender did not block on the neighbor lock, so the order
		 * this test needs cannot be set up.
		 */
		TC_PRINT("sender did not block on the neighbor lock\n");
		net_ipv6_nbr_unlock();
		goto skip;
	}

	net_ipv6_nbr_unlock();

	if (lock->owner != &nbr_rm_sender_thread) {
		/* Another thread was waiting for the lock ahead of the sender
		 * and got it.
		 */
		TC_PRINT("neighbor lock handed to %p, not to the sender\n", lock->owner);
		goto skip;
	}

	zassert_true(net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr),
		     "Neighbor not found.");
	zassert_equal(k_sem_count_get(&nbr_rm_sender_done), 0,
		      "The sender finished before the neighbor was removed");

	zassert_ok(k_sem_take(&nbr_rm_sender_done, K_MSEC(WAIT_TIME)),
		   "The sender did not finish");
	k_thread_join(&nbr_rm_sender_thread, K_FOREVER);

	zassert_equal(nbr_rm_sender_ret, 0, "Packet was dropped (%d)", nbr_rm_sender_ret);
	zassert_true(wait_for_count(&ctx.ns_count, 1, WAIT_TIME),
		     "No NS sent for the removed neighbor (%ld)", atomic_get(&ctx.ns_count));

	zassert_true(net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr),
		     "Neighbor not found.");

	assert_tx_pool_restored(&before);
	return;

skip:
	zassert_ok(k_sem_take(&nbr_rm_sender_done, K_MSEC(WAIT_TIME)),
		   "The sender did not finish");
	k_thread_join(&nbr_rm_sender_thread, K_FOREVER);
	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	ztest_test_skip();
}

/**
 * @brief IPv6 prefix timeout
 */
ZTEST(net_ipv6, test_prefix_timeout)
{
	struct net_if_ipv6_prefix *prefix;
	struct net_in6_addr addr = { { { 0x20, 1, 0x0d, 0xb8, 42, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0 } } };
	uint32_t lifetime = 1U;
	int len = 64;

	prefix = net_if_ipv6_prefix_add(TEST_NET_IF, &addr, len, lifetime);
	zassert_not_null(prefix, "Cannot get prefix");

	net_if_ipv6_prefix_set_lf(prefix, false);
	net_if_ipv6_prefix_set_timer(prefix, lifetime);

	k_sleep(K_SECONDS(lifetime * 2U));

	prefix = net_if_ipv6_prefix_lookup(TEST_NET_IF, &addr, len);
	zassert_is_null(prefix, "Prefix %s/%d should have expired",
			net_sprint_ipv6_addr(&addr), len);
}

/* A prefix that expires after IPv6 was turned off on the interface must not
 * leave the interface locked.
 */
ZTEST(net_ipv6, test_prefix_timeout_ipv6_off)
{
	struct net_if_ipv6_prefix *prefix;
	struct net_in6_addr addr = { { { 0x20, 1, 0x0d, 0xb8, 44, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_if *iface = TEST_NET_IF;
	uint32_t lifetime = 1U;
	int len = 64;
	int ret;

	prefix = net_if_ipv6_prefix_add(iface, &addr, len, lifetime);
	zassert_not_null(prefix, "Cannot get prefix");

	net_if_ipv6_prefix_set_lf(prefix, false);
	net_if_ipv6_prefix_set_timer(prefix, lifetime);

	net_if_flag_clear(iface, NET_IF_IPV6);
	k_sleep(K_SECONDS(lifetime * 2U));
	net_if_flag_set(iface, NET_IF_IPV6);

	ret = k_mutex_lock(&iface->lock, K_MSEC(100));
	zassert_ok(ret, "Interface left locked after the prefix expired");
	k_mutex_unlock(&iface->lock);

	zexpect_is_null(net_if_ipv6_prefix_lookup(iface, &addr, len),
			"Prefix %s/%d should have expired", net_sprint_ipv6_addr(&addr), len);
}

/* The lookup finds the prefix with the given length only */
ZTEST(net_ipv6, test_prefix_lookup_len)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x4b}}};
	struct net_in6_addr addr = prefix;
	struct net_if *iface = TEST_NET_IF;

	zassert_not_null(net_if_ipv6_prefix_add(iface, &prefix, 64, NET_IPV6_ND_INFINITE_LIFETIME),
			 "Prefix cannot be added");

	/* The bits after the prefix do not matter */
	addr.s6_addr[15] = 1U;
	zexpect_not_null(net_if_ipv6_prefix_lookup(iface, &addr, 64), "Prefix not found");
	zexpect_is_null(net_if_ipv6_prefix_lookup(iface, &prefix, 48), "Shorter length matched");
	zexpect_is_null(net_if_ipv6_prefix_lookup(iface, &prefix, 80), "Longer length matched");

	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

ZTEST(net_ipv6, test_prefix_timeout_long)
{
	struct net_if_ipv6_prefix *ifprefix;
	struct net_in6_addr prefix = { { { 0x20, 1, 0x0d, 0xb8, 43, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0 } } };
	uint32_t lifetime = 0xfffffffe;
	int len = 64;
	uint64_t remaining;
	int ret;

	ifprefix = net_if_ipv6_prefix_add(TEST_NET_IF, &prefix, len, lifetime);

	net_if_ipv6_prefix_set_lf(ifprefix, false);
	net_if_ipv6_prefix_set_timer(ifprefix, lifetime);

	zassert_equal(ifprefix->lifetime.wrap_counter, 1999,
		      "Wrap counter wrong (%d)",
		      ifprefix->lifetime.wrap_counter);
	remaining = MSEC_PER_SEC * (uint64_t)lifetime -
		NET_TIMEOUT_MAX_VALUE * (uint64_t)ifprefix->lifetime.wrap_counter;

	zassert_equal(remaining, ifprefix->lifetime.timer_timeout,
		     "Remaining time wrong (%llu vs %d)", remaining,
		      ifprefix->lifetime.timer_timeout);

	ret = net_if_ipv6_prefix_rm(TEST_NET_IF, &prefix, len);
	zassert_equal(ret, true, "Prefix %s/%d should have been removed",
		      net_sprint_ipv6_addr(&prefix), len);
}

static void rs_message(void)
{
	struct net_if *iface;
	int ret;

	iface = TEST_NET_IF;

	expecting_ra = true;

	ret = net_ipv6_send_rs(iface);

	zassert_equal(ret, 0, "RS sending failed (%d)", ret);

	k_yield();
}

static void ra_message(void)
{
	struct net_in6_addr route_prefix = { { { 0x20, 0x01, 0x0d, 0xb0, 0x0f, 0xff } } };
	struct net_sockaddr_in6 dns_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(53),
		.sin6_addr = { { {  0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
				    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } } },
	};
	struct net_route_entry *route;
	struct dns_resolve_context *ctx;
	struct net_sockaddr_in6 *dns_server;
	struct net_if_addr *ifaddr;

	/* We received RA message earlier, make sure that the information
	 * in that message is placed to proper prefix and lookup info.
	 */

	expecting_ra = false;

	zassert_false(!net_if_ipv6_prefix_lookup(TEST_NET_IF, &test_ra_prefix, 64),
		      "Prefix %s should be here\n",
		      net_sprint_ipv6_addr(&test_ra_prefix));

	zassert_false(!net_if_ipv6_router_lookup(TEST_NET_IF, &test_router_addr),
		      "Router %s should be here\n",
		      net_sprint_ipv6_addr(&test_router_addr));

	/* The Retrans Timer field of icmpv6_ra[] is 0x00000101 ms. */
	zexpect_equal(net_if_ipv6_get_retrans_timer(TEST_NET_IF), 0x101U,
		      "Wrong retransmit timer %u",
		      net_if_ipv6_get_retrans_timer(TEST_NET_IF));

	/* Check if autoconf address was added correctly. */
	ifaddr = net_if_ipv6_addr_lookup_by_iface(TEST_NET_IF,
						  &test_ra_autoconf_addr);
	zassert_not_null(ifaddr, "Autoconf address %s missing",
			 net_sprint_ipv6_addr(&test_ra_autoconf_addr));
	zassert_equal(ifaddr->addr_type, NET_ADDR_AUTOCONF,
		      "Address type should be autoconf");

	/* Check if route was added correctly. */
	route = net_route_ipv6_lookup(TEST_NET_IF, &route_prefix);
	zassert_not_null(route, "Route not found");
	zassert_equal(route->prefix_len, 48, "Wrong prefix length set");
	zassert_mem_equal(&route->addr.in6_addr, &route_prefix, sizeof(route_prefix),
			  "Wrong prefix set");
	zassert_true(route->is_infinite, "Wrong lifetime set");
	zassert_equal(route->preference, NET_ROUTE_PREFERENCE_HIGH,
		      "Wrong preference set");

	/* Check if RDNSS was added correctly. */
	ctx = dns_resolve_get_default();
	zassert_equal(ctx->state, DNS_RESOLVE_CONTEXT_ACTIVE);
	dns_server = net_sin6(net_sad(&ctx->servers[0].dns_server_addr));
	zassert_equal(dns_server->sin6_family, dns_addr.sin6_family);
	zassert_equal(dns_server->sin6_port, dns_addr.sin6_port);
	zassert_mem_equal(&dns_server->sin6_addr, &dns_addr.sin6_addr,
			  sizeof(dns_addr.sin6_addr), "Wrong DNS address set");
	zassert_equal(dns_server->sin6_scope_id, dns_addr.sin6_scope_id);
}

/* Receive an RA with the prefix and check the lifetime of the prefix, which is
 * the advertised one, and of its autoconfigured address.
 * NET_IPV6_ND_INFINITE_LIFETIME stands for an infinite lifetime.
 */
static struct net_if_addr *check_ra_prefix_lifetime(struct net_if *iface,
						    const struct net_in6_addr *prefix,
						    uint32_t valid_lifetime, uint32_t addr_lifetime)
{
	/* The remaining lifetime may be this much below the expected one */
	const uint32_t margin = 5U;
	struct net_if_ipv6_prefix *ifprefix;
	struct net_if_addr *ifaddr;
	struct net_in6_addr addr;
	uint32_t remaining;

	net_ipv6_addr_create_iid(&addr, net_if_get_link_addr(iface));
	memcpy(addr.s6_addr, prefix->s6_addr, 8);

	inject_ra_prefix(iface, prefix, valid_lifetime, valid_lifetime);

	/* The RX thread handles the RA and starts DAD for a new address */
	k_sleep(K_MSEC(WAIT_TIME));

	ifprefix = net_if_ipv6_prefix_lookup(iface, prefix, 64);
	zassert_not_null(ifprefix, "Prefix %s missing", net_sprint_ipv6_addr(prefix));
	if (valid_lifetime == NET_IPV6_ND_INFINITE_LIFETIME) {
		zexpect_true(ifprefix->is_infinite, "Prefix lifetime should be infinite");
	} else {
		remaining = net_timeout_remaining(&ifprefix->lifetime, k_uptime_get_32());
		zexpect_false(ifprefix->is_infinite, "Prefix lifetime should be finite");
		zexpect_true(remaining <= valid_lifetime && (valid_lifetime - remaining) <= margin,
			     "Wrong prefix lifetime %u for Valid Lifetime %u", remaining,
			     valid_lifetime);
	}

	ifaddr = net_if_ipv6_addr_lookup_by_iface(iface, &addr);
	zassert_not_null(ifaddr, "Autoconf address %s missing", net_sprint_ipv6_addr(&addr));
	zexpect_equal(ifaddr->addr_type, NET_ADDR_AUTOCONF, "Address type should be autoconf");
	if (addr_lifetime == NET_IPV6_ND_INFINITE_LIFETIME) {
		zexpect_true(ifaddr->is_infinite, "Address lifetime should be infinite");
	} else {
		remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
		zexpect_false(ifaddr->is_infinite, "Address lifetime should be finite");
		zexpect_true(remaining <= addr_lifetime && (addr_lifetime - remaining) <= margin,
			     "Wrong address lifetime %u for Valid Lifetime %u", remaining,
			     valid_lifetime);
	}

	return ifaddr;
}

/* The lifetimes of a Prefix Information option are in network byte order.
 * The values used here read differently when byte-swapped, unlike zero and
 * the infinite lifetime.
 *
 * A new address takes the advertised Valid Lifetime. For an address that
 * exists, RFC 4862 ch 5.5.3 e) has three rules:
 * 1. A Valid Lifetime above two hours or above the remaining lifetime of the
 *    address is taken as it is.
 * 2. Otherwise the Valid Lifetime is ignored if the remaining lifetime of the
 *    address is two hours at most.
 * 3. Otherwise the lifetime of the address is reset to two hours.
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x45}}};
	struct net_if *iface = TEST_NET_IF;

	/* New address */
	(void)check_ra_prefix_lifetime(iface, &prefix, 1800U, 1800U);
	/* Rule 2 */
	(void)check_ra_prefix_lifetime(iface, &prefix, 600U, 1800U);
	/* Rule 1 */
	(void)check_ra_prefix_lifetime(iface, &prefix, 86400U, 86400U);
	/* Rule 3 */
	(void)check_ra_prefix_lifetime(iface, &prefix, 600U, 2U * SEC_PER_HOUR);

	/* Removing the prefix removes its autoconf addresses too. */
	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* The remaining lifetime of an address with an infinite lifetime is infinite,
 * so a short Valid Lifetime resets its lifetime to two hours (rule 3).
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime_infinite)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x46}}};
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;

	ifaddr = check_ra_prefix_lifetime(iface, &prefix, NET_IPV6_ND_INFINITE_LIFETIME,
					  NET_IPV6_ND_INFINITE_LIFETIME);

	/* The lifetime timer is not used for an infinite lifetime. Clear what
	 * a removed address may have left there, as for the first address of
	 * an interface.
	 */
	net_timeout_set(&ifaddr->lifetime, 0, 0);

	(void)check_ra_prefix_lifetime(iface, &prefix, 600U, 2U * SEC_PER_HOUR);

	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* The on-link prefix and the address have lifetimes of their own, RFC 4861
 * ch 6.3.5 and RFC 4862 ch 5.5.3 e). A prefix that times out leaves the
 * address in place.
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime_onlink_timeout)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x49}}};
	const uint32_t prefix_lifetime = 2U;
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;

	(void)check_ra_prefix_lifetime(iface, &prefix, 3U * SEC_PER_HOUR, 3U * SEC_PER_HOUR);

	/* Rule 3, the address keeps two hours while the prefix gets two seconds */
	ifaddr = check_ra_prefix_lifetime(iface, &prefix, prefix_lifetime, 2U * SEC_PER_HOUR);

	k_sleep(K_SECONDS(prefix_lifetime + 1U));

	zassert_is_null(net_if_ipv6_prefix_lookup(iface, &prefix, 64), "Prefix did not time out");
	zassert_equal_ptr(net_if_ipv6_addr_lookup_by_iface(iface, &ifaddr->address.in6_addr),
			  ifaddr, "Address removed with the prefix");

	/* The addresses are removed with a prefix, add it again for that */
	zassert_not_null(net_if_ipv6_prefix_add(iface, &prefix, 64, NET_IPV6_ND_INFINITE_LIFETIME),
			 "Prefix cannot be added");
	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* Find the temporary address of the prefix that is not deprecated */
static struct net_if_addr *temp_addr_lookup(struct net_if *iface, const struct net_in6_addr *prefix)
{
	struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (ipv6->unicast[i].is_used && ipv6->unicast[i].is_temporary &&
		    ipv6->unicast[i].addr_state != NET_ADDR_DEPRECATED &&
		    net_ipv6_is_prefix(ipv6->unicast[i].address.in6_addr.s6_addr, prefix->s6_addr,
				       64)) {
			return &ipv6->unicast[i];
		}
	}

	return NULL;
}

/* Find the temporary address of the prefix in any state */
static struct net_if_addr *temp_addr_lookup_any(struct net_if *iface,
						const struct net_in6_addr *prefix)
{
	struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (ipv6->unicast[i].is_used && ipv6->unicast[i].is_temporary &&
		    net_ipv6_is_prefix(ipv6->unicast[i].address.in6_addr.s6_addr, prefix->s6_addr,
				       64)) {
			return &ipv6->unicast[i];
		}
	}

	return NULL;
}

/* A Valid Lifetime of zero times the prefix out at once, RFC 4861 ch 6.3.4. The
 * rules of RFC 4862 ch 5.5.3 e) hold for its addresses: rule 3 resets their
 * lifetime to two hours, and rule 2 ignores the option after that. The zero
 * Preferred Lifetime deprecates them. It adds no address.
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime_zero)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x4c}}};
	const struct net_in6_addr unknown = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x4d}}};
	const uint32_t margin = 5U;
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr, *temp;
	struct net_in6_addr addr;
	uint32_t remaining;

	ifaddr = check_ra_prefix_lifetime(iface, &prefix, 3U * SEC_PER_HOUR, 3U * SEC_PER_HOUR);
	addr = ifaddr->address.in6_addr;
	zexpect_equal(ifaddr->addr_state, NET_ADDR_PREFERRED, "Address not preferred");

	temp = temp_addr_lookup(iface, &prefix);
	if (IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		zassert_not_null(temp, "Temporary address missing");
	}

	for (int i = 0; i < 2; i++) {
		inject_ra_prefix(iface, &prefix, 0U, 0U);
		k_sleep(K_MSEC(WAIT_TIME));

		zexpect_is_null(net_if_ipv6_prefix_lookup(iface, &prefix, 64),
				"Prefix did not time out");

		zassert_equal_ptr(net_if_ipv6_addr_lookup_by_iface(iface, &addr), ifaddr,
				  "Address removed with the prefix");
		zexpect_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED, "Address not deprecated");
		remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
		zexpect_within(remaining, 2U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
			       remaining);

		if (!IS_ENABLED(CONFIG_NET_IPV6_PE)) {
			continue;
		}

		zassert_true(temp->is_used && temp->is_temporary,
			     "Temporary address removed with the prefix");
		zexpect_equal(temp->addr_state, NET_ADDR_DEPRECATED,
			      "Temporary address not deprecated");
		remaining = net_timeout_remaining(&temp->lifetime, k_uptime_get_32());
		zexpect_within(remaining, 2U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
			       remaining);
	}

	/* The public address is preferred again, and a new temporary address
	 * replaces the deprecated one, RFC 8981 ch 3.4 step 3.
	 */
	inject_ra_prefix(iface, &prefix, 3U * SEC_PER_HOUR, 3U * SEC_PER_HOUR);
	k_sleep(K_MSEC(WAIT_TIME));

	zexpect_equal(ifaddr->addr_state, NET_ADDR_PREFERRED, "Address not preferred again");
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, 3U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
		       remaining);

	if (IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		zexpect_equal(temp->addr_state, NET_ADDR_DEPRECATED,
			      "Old temporary address not deprecated");
		zexpect_not_null(temp_addr_lookup(iface, &prefix), "No new temporary address");
	}

	/* A prefix that is not known is ignored */
	inject_ra_prefix(iface, &unknown, 0U, 0U);
	k_sleep(K_MSEC(WAIT_TIME));

	net_ipv6_addr_create_iid(&addr, net_if_get_link_addr(iface));
	memcpy(addr.s6_addr, unknown.s6_addr, 8);
	zexpect_is_null(net_if_ipv6_prefix_lookup(iface, &unknown, 64), "Prefix added");
	zexpect_is_null(net_if_ipv6_addr_lookup_by_iface(iface, &addr), "Address added");

	/* The addresses are removed with a prefix, add it again for that */
	zassert_not_null(net_if_ipv6_prefix_add(iface, &prefix, 64, NET_IPV6_ND_INFINITE_LIFETIME),
			 "Prefix cannot be added");
	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* A zero Preferred Lifetime deprecates an address whatever its Valid Lifetime
 * is, also a new one, RFC 4862 ch 5.5.3 d) and e). A later option makes it
 * preferred again.
 */
ZTEST(net_ipv6, test_ra_prefix_preferred_lifetime_zero)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x4e}}};
	const uint32_t margin = 5U;
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;
	struct net_in6_addr addr;
	uint32_t remaining;

	net_ipv6_addr_create_iid(&addr, net_if_get_link_addr(iface));
	memcpy(addr.s6_addr, prefix.s6_addr, 8);

	inject_ra_prefix(iface, &prefix, 3U * SEC_PER_HOUR, 0U);
	k_sleep(K_MSEC(WAIT_TIME));

	/* The address stays deprecated when DAD completes */
	ifaddr = net_if_ipv6_addr_lookup_by_iface(iface, &addr);
	zassert_not_null(ifaddr, "Autoconf address %s missing", net_sprint_ipv6_addr(&addr));
	zexpect_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED, "New address not deprecated");
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, 3U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
		       remaining);

	inject_ra_prefix(iface, &prefix, 3U * SEC_PER_HOUR, 3U * SEC_PER_HOUR);
	k_sleep(K_MSEC(WAIT_TIME));
	zexpect_equal(ifaddr->addr_state, NET_ADDR_PREFERRED, "Address not preferred");

	/* The valid lifetime follows its own rules */
	inject_ra_prefix(iface, &prefix, 4U * SEC_PER_HOUR, 0U);
	k_sleep(K_MSEC(WAIT_TIME));
	zexpect_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED, "Address not deprecated");
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, 4U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
		       remaining);

	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* An option that arrives while DAD of the addresses is still running updates
 * them too, the temporary one included.
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime_zero_in_dad)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x4f}}};
	const uint32_t margin = 5U;
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;
	struct net_in6_addr addr;
	uint32_t remaining;

	net_ipv6_addr_create_iid(&addr, net_if_get_link_addr(iface));
	memcpy(addr.s6_addr, prefix.s6_addr, 8);

	/* DAD takes longer than handling the two options */
	inject_ra_prefix(iface, &prefix, 3U * SEC_PER_HOUR, 3U * SEC_PER_HOUR);
	inject_ra_prefix(iface, &prefix, 0U, 0U);
	k_sleep(K_MSEC(WAIT_TIME));

	ifaddr = net_if_ipv6_addr_lookup_by_iface(iface, &addr);
	zassert_not_null(ifaddr, "Autoconf address %s missing", net_sprint_ipv6_addr(&addr));
	zexpect_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED, "Address not deprecated");
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, 2U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
		       remaining);

	if (IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		ifaddr = temp_addr_lookup_any(iface, &prefix);
		zassert_not_null(ifaddr, "Temporary address missing");
		zexpect_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED,
			      "Temporary address not deprecated");
		remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
		zexpect_within(remaining, 2U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
			       remaining);
	}

	/* The addresses are removed with a prefix, add it again for that */
	zassert_not_null(net_if_ipv6_prefix_add(iface, &prefix, 64, NET_IPV6_ND_INFINITE_LIFETIME),
			 "Prefix cannot be added");
	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* A lifetime that becomes infinite stops the lifetime timers of the prefix and
 * of the address, so that neither of them expires.
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime_to_infinite)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x4a}}};
	const uint32_t lifetime = 2U;
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;

	(void)check_ra_prefix_lifetime(iface, &prefix, lifetime, lifetime);
	ifaddr = check_ra_prefix_lifetime(iface, &prefix, NET_IPV6_ND_INFINITE_LIFETIME,
					  NET_IPV6_ND_INFINITE_LIFETIME);

	k_sleep(K_SECONDS(lifetime + 1U));

	zassert_not_null(net_if_ipv6_prefix_lookup(iface, &prefix, 64), "Prefix expired");
	zassert_equal_ptr(net_if_ipv6_addr_lookup_by_iface(iface, &ifaddr->address.in6_addr),
			  ifaddr, "Address expired");

	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* The maximum valid lifetime of a temporary address in seconds */
#define TEST_TEMP_VALID_LIFETIME                                                                   \
	(COND_CODE_1(CONFIG_NET_IPV6_PE,                                                           \
		     (CONFIG_NET_IPV6_PE_TEMP_VALID_LIFETIME), (0U)) * SEC_PER_MIN)

/* RFC 8981 ch 3.4 step 1: the rules of RFC 4862 ch 5.5.3 e) for a short Valid
 * Lifetime hold for a temporary address too.
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime_temporary)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x47}}};
	const uint32_t margin = 5U;
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;
	uint32_t remaining;

	if (!IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		ztest_test_skip();
	}

	inject_ra_prefix(iface, &prefix, 3U * SEC_PER_HOUR, 3U * SEC_PER_HOUR);
	k_sleep(K_MSEC(WAIT_TIME));

	ifaddr = temp_addr_lookup(iface, &prefix);
	zassert_not_null(ifaddr, "Temporary address missing");
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, 3U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
		       remaining);

	/* Rule 3, the lifetime is reset to two hours */
	inject_ra_prefix(iface, &prefix, 600U, 600U);
	k_sleep(K_MSEC(WAIT_TIME));

	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, 2U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
		       remaining);

	/* A later RA cancels the short Valid Lifetime. The address may be valid
	 * for longer than it is preferred, RFC 8981 ch 3.4 step 2.
	 */
	inject_ra_prefix(iface, &prefix, 3U * SEC_PER_HOUR, 3U * SEC_PER_HOUR);
	k_sleep(K_MSEC(WAIT_TIME));

	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, 3U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
		       remaining);

	/* The address is valid for TEMP_VALID_LIFETIME from its creation */
	inject_ra_prefix(iface, &prefix, 2U * TEST_TEMP_VALID_LIFETIME, 3U * SEC_PER_HOUR);
	k_sleep(K_MSEC(WAIT_TIME));

	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, TEST_TEMP_VALID_LIFETIME, margin, "Wrong address lifetime %u",
		       remaining);

	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* An infinite Valid Lifetime applies to the temporary addresses too. They are
 * valid for TEMP_VALID_LIFETIME at most.
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime_temporary_infinite)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x4b}}};
	const uint32_t margin = 5U;
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;
	uint32_t remaining;

	if (!IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		ztest_test_skip();
	}

	/* No temporary address is created for a zero Preferred Lifetime */
	inject_ra_prefix(iface, &prefix, 3U * SEC_PER_HOUR, 0U);
	k_sleep(K_MSEC(WAIT_TIME));
	zexpect_is_null(temp_addr_lookup(iface, &prefix), "Unexpected temporary address");

	/* The public address exists already, the temporary one is created */
	inject_ra_prefix(iface, &prefix, NET_IPV6_ND_INFINITE_LIFETIME,
			 NET_IPV6_ND_INFINITE_LIFETIME);
	k_sleep(K_MSEC(WAIT_TIME));

	ifaddr = temp_addr_lookup(iface, &prefix);
	zassert_not_null(ifaddr, "Temporary address missing");
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, TEST_TEMP_VALID_LIFETIME, margin, "Wrong address lifetime %u",
		       remaining);

	/* Reset to two hours, then updated */
	inject_ra_prefix(iface, &prefix, 600U, 600U);
	k_sleep(K_MSEC(WAIT_TIME));
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, 2U * SEC_PER_HOUR, margin, "Wrong address lifetime %u",
		       remaining);

	inject_ra_prefix(iface, &prefix, NET_IPV6_ND_INFINITE_LIFETIME,
			 NET_IPV6_ND_INFINITE_LIFETIME);
	k_sleep(K_MSEC(WAIT_TIME));
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, TEST_TEMP_VALID_LIFETIME, margin, "Wrong address lifetime %u",
		       remaining);

	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

/* A temporary address is deprecated and replaced before the Preferred Lifetime
 * of its prefix ends, RFC 8981 ch 3.5. The Preferred Lifetime used here is
 * below DESYNC_FACTOR, which is not to be subtracted from it.
 */
ZTEST(net_ipv6, test_ra_prefix_lifetime_temporary_renew)
{
	const struct net_in6_addr prefix = {{{0x20, 0x01, 0x0d, 0xb8, 0x00, 0x48}}};
	const uint32_t preferred_lifetime = 8U;
	const uint32_t margin = 5U;
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;
	struct net_in6_addr addr;
	uint32_t remaining, expected;

	if (!IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		ztest_test_skip();
	}

	inject_ra_prefix(iface, &prefix, 3U * SEC_PER_HOUR, preferred_lifetime);
	k_sleep(K_MSEC(WAIT_TIME));

	ifaddr = temp_addr_lookup(iface, &prefix);
	zassert_not_null(ifaddr, "Temporary address missing");

	for (uint32_t i = 0U; i < preferred_lifetime; i++) {
		if (ifaddr->addr_state == NET_ADDR_DEPRECATED) {
			break;
		}

		k_sleep(K_SECONDS(1));
	}

	zassert_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED, "Temporary address not deprecated");
	ifaddr = temp_addr_lookup(iface, &prefix);
	zassert_not_null(ifaddr, "Temporary address not replaced");

	/* The new address has the remaining valid lifetime of the prefix, which
	 * the public address has too, RFC 8981 ch 3.4 step 4.
	 */
	remaining = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());

	net_ipv6_addr_create_iid(&addr, net_if_get_link_addr(iface));
	memcpy(addr.s6_addr, prefix.s6_addr, 8);
	ifaddr = net_if_ipv6_addr_lookup_by_iface(iface, &addr);
	zassert_not_null(ifaddr, "Public address missing");
	expected = net_timeout_remaining(&ifaddr->lifetime, k_uptime_get_32());
	zexpect_within(remaining, expected, margin, "Wrong address lifetime %u", remaining);

	zassert_true(net_if_ipv6_prefix_rm(iface, &prefix, 64), "Prefix cannot be removed");
}

ZTEST(net_ipv6, test_rs_ra_message)
{
	rs_message();
	/* Small delay to let the net stack process the generated RA message. */
	k_sleep(K_MSEC(10));
	ra_message();
}

struct test_dad_context {
	struct k_sem wait_dad;
	struct net_in6_addr *exp_dad_addr;
	bool reply;
};

struct test_dad_loop_context {
	struct k_sem wait_dad;
	struct net_in6_addr *exp_dad_addr;
	bool include_nonce;
	uint8_t nonce_opt_len;
};

static bool wait_for_addr_preferred(struct net_if *iface,
				    const struct net_in6_addr *addr,
				    int32_t timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() <= end) {
		struct net_if_addr *ifaddr;

		ifaddr = net_if_ipv6_addr_lookup_by_iface(iface, addr);
		if (ifaddr && ifaddr->addr_state == NET_ADDR_PREFERRED) {
			return true;
		}

		k_sleep(K_MSEC(10));
	}

	return false;
}

static bool wait_for_addr_removed(struct net_if *iface,
				  const struct net_in6_addr *addr,
				  int32_t timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() <= end) {
		if (!net_if_ipv6_addr_lookup_by_iface(iface, addr)) {
			return true;
		}

		k_sleep(K_MSEC(10));
	}

	return false;
}

static void expect_dad_ns(struct net_pkt *pkt, void *user_data)
{
	uint32_t res_bytes;
	struct net_in6_addr target;
	struct test_dad_context *ctx = user_data;

	skip_headers(pkt);

	zassert_ok(net_pkt_read_be32(pkt, &res_bytes), "Failed to read reserved bytes");
	zassert_equal(0, res_bytes, "Reserved bytes must be zeroed");
	zassert_ok(net_pkt_read(pkt, &target, sizeof(struct net_in6_addr)),
		   "Failed to read target address");

	if (net_ipv6_addr_cmp(ctx->exp_dad_addr, &target)) {
		if (ctx->reply) {
			inject_na_message(net_pkt_iface(pkt), &target,
					  &all_nodes_mcast, &target, 0);
		}

		k_sem_give(&ctx->wait_dad);
	}
}

static void expect_dad_ns_loopback(struct net_pkt *pkt, void *user_data)
{
	uint32_t res_bytes;
	uint16_t nonce_opt_size = 0U;
	struct net_icmpv6_nd_opt_hdr nonce_opt;
	struct net_in6_addr target;
	struct test_dad_loop_context *ctx = user_data;
	uint8_t nonce_buf[6];

	skip_headers(pkt);

	zassert_ok(net_pkt_read_be32(pkt, &res_bytes), "Failed to read reserved bytes");
	zassert_equal(0, res_bytes, "Reserved bytes must be zeroed");
	zassert_ok(net_pkt_read(pkt, &target, sizeof(struct net_in6_addr)),
		   "Failed to read target address");

	if (net_ipv6_addr_cmp(ctx->exp_dad_addr, &target)) {
		const uint8_t *nonce = NULL;

		if (ctx->include_nonce) {
			zassert_ok(net_pkt_read(pkt, &nonce_opt, sizeof(nonce_opt)),
				   "Failed to read nonce option header");
			zassert_equal(nonce_opt.type, NET_ICMPV6_ND_OPT_NONCE,
				      "Unexpected ND option type");
			zassert_true(nonce_opt.len >= 1U,
				     "Invalid nonce option length");

			nonce_opt_size = (uint16_t)nonce_opt.len * 8U;
			zassert_ok(net_pkt_read(pkt, nonce_buf, sizeof(nonce_buf)),
				   "Failed to read nonce payload");

			if (nonce_opt_size > 8U) {
				zassert_ok(net_pkt_skip(pkt, nonce_opt_size - 8U),
					   "Failed to skip nonce option tail");
			}

			nonce = nonce_buf;
		}

		inject_dad_ns_loopback(net_pkt_iface(pkt), &target, nonce,
				       ctx->include_nonce, ctx->nonce_opt_len);
		k_sem_give(&ctx->wait_dad);
	}
}

/* Verify that RS is sent after interface state change, RA processed,
 * prefix added and autoconf address configured.
 */
static void verify_rs_on_iface_event(void (*action)(void))
{
	struct net_if_router *router;
	static struct test_dad_context ctx = {
		.exp_dad_addr = &test_ra_autoconf_addr
	};
	static struct test_ns_handler handler = {
		.fn = expect_dad_ns,
		.user_data = &ctx
	};

	(void)net_if_ipv6_prefix_rm(TEST_NET_IF, &test_ra_prefix, 64);

	router = net_if_ipv6_router_lookup(TEST_NET_IF, &test_router_addr);
	if (router) {
		(void)net_if_ipv6_router_rm(router);
	}

	k_sem_init(&ctx.wait_dad, 0, 1);

	ns_handler = &handler;
	expecting_ra = true;

	action();

	k_sleep(K_MSEC(10));

	ra_message();

	zassert_ok(k_sem_take(&ctx.wait_dad, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for DAD NS");
}

ZTEST(net_ipv6, test_rs_after_iface_up)
{
	verify_rs_on_iface_event(test_iface_down_up);
}

ZTEST(net_ipv6, test_rs_after_iface_up_carrier_delayed)
{
	verify_rs_on_iface_event(test_iface_down_up_delayed_carrier);
}

ZTEST(net_ipv6, test_rs_after_carrier_toggle)
{
	verify_rs_on_iface_event(test_iface_carrier_off_on);
}

static bool rs_retry_tx(struct net_pkt *pkt, void *user_data)
{
	ARG_UNUSED(pkt);
	ARG_UNUSED(user_data);

	/* No router answers the solicitations. */
	return true;
}

/* Router Solicitations started on two interfaces at the same time expire in
 * the same timer run, and both interfaces must solicit again.
 */
ZTEST(net_ipv6, test_rs_retry_on_every_expired_iface)
{
	static struct test_tx_handler handler = {
		.fn = rs_retry_tx,
	};
	struct net_if *ifaces[] = {
		TEST_NET_IF,
		net_if_lookup_by_dev(DEVICE_GET(eth_ipv6_net_dummy)),
	};

	tx_handler = &handler;

	ARRAY_FOR_EACH(ifaces, i) {
		zassert_not_null(ifaces[i], "Interface %zu not found", i);
		zassert_not_null(ifaces[i]->config.ip.ipv6, "Interface %zu has no IPv6", i);

		net_if_stop_rs(ifaces[i]);
		ifaces[i]->config.ip.ipv6->rs_count = 0U;
	}

	ARRAY_FOR_EACH(ifaces, i) {
		net_if_start_rs(ifaces[i]);
	}

	k_sleep(K_MSEC(CONFIG_NET_IPV6_RS_TIMEOUT * MSEC_PER_SEC + 100));

	ARRAY_FOR_EACH(ifaces, i) {
		zexpect_equal(ifaces[i]->config.ip.ipv6->rs_count, 1U,
			      "Interface %zu did not solicit again", i);
		net_if_stop_rs(ifaces[i]);
	}
}

/**
 * @brief IPv6 parse Hop-By-Hop Option
 */
ZTEST(net_ipv6, test_hbho_message)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(ipv6_hbho),
					NET_AF_UNSPEC, 0, K_MSEC(WAIT_TIME));

	zassert_not_null(pkt, "Out of TX packets");

	net_pkt_write(pkt, ipv6_hbho, sizeof(ipv6_hbho));
	net_pkt_lladdr_clear(pkt);

	zassert_false(net_recv_data(iface, pkt) < 0,
		      "Data receive for HBHO failed.");
}

/* IPv6 hop-by-hop option in the message HBHO (72 Bytes) */
static const unsigned char ipv6_hbho_1[] = {
/* IPv6 header starts here */
0x60, 0x00, 0x00, 0x00, 0x00, 0x78, 0x00, 0x40,
0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x08, 0xc0, 0xde, 0xff, 0xfe, 0x9b, 0xb4, 0x47,
0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* Hop-by-hop option starts here */
0x11, 0x08,
/* Padding */
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
/* UDP header starts here (8 bytes) */
0x4e, 0x20, 0x10, 0x92, 0x00, 0x30, 0xa1, 0xc5,
/* User data starts here (40 bytes) */
0x30, 0x26, 0x02, 0x01, 0x00, 0x04, 0x06, 0x70,
0x75, 0x62, 0x6c, 0x69, 0x63, 0xa0, 0x19, 0x02,
0x01, 0x00, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00,
0x30, 0x0e, 0x30, 0x0c, 0x06, 0x08, 0x2b, 0x06,
0x01, 0x02, 0x01, 0x01, 0x05, 0x00, 0x05, 0x00 };

/**
 * @brief IPv6 parse Hop-By-Hop Option
 */
ZTEST(net_ipv6, test_hbho_message_1)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(ipv6_hbho_1),
					NET_AF_UNSPEC, 0, K_MSEC(WAIT_TIME));

	zassert_not_null(pkt, "Out of TX packets");

	net_pkt_write(pkt, ipv6_hbho_1, sizeof(ipv6_hbho_1));

	net_pkt_lladdr_clear(pkt);

	zassert_false(net_recv_data(iface, pkt) < 0,
		      "Data receive for HBHO failed.");

	/* Verify IPv6 Ext hdr length */
	zassert_false(net_pkt_ipv6_ext_len(pkt) == 72U,
		      "IPv6 mismatch ext hdr length");
}

/* IPv6 hop-by-hop option in the message HBHO (104 Bytes) */
static const unsigned char ipv6_hbho_2[] = {
/* IPv6 header starts here */
0x60, 0x00, 0x00, 0x00, 0x00, 0x98, 0x00, 0x40,
0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x08, 0xc0, 0xde, 0xff, 0xfe, 0x9b, 0xb4, 0x47,
0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* Hop-by-hop option starts here */
0x11, 0x0c,
/* padding */
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x01, 0x04, 0x00, 0x00, 0x00, 0x00,
/* udp header starts here (8 bytes) */
0x4e, 0x20, 0x10, 0x92, 0x00, 0x30, 0xa1, 0xc5,
/* User data starts here (40 bytes) */
0x30, 0x26, 0x02, 0x01, 0x00, 0x04, 0x06, 0x70,
0x75, 0x62, 0x6c, 0x69, 0x63, 0xa0, 0x19, 0x02,
0x01, 0x00, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00,
0x30, 0x0e, 0x30, 0x0c, 0x06, 0x08, 0x2b, 0x06,
0x01, 0x02, 0x01, 0x01, 0x05, 0x00, 0x05, 0x00 };

/**
 * @brief IPv6 parse Hop-By-Hop Option
 */
ZTEST(net_ipv6, test_hbho_message_2)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(ipv6_hbho_2),
					NET_AF_UNSPEC, 0, K_MSEC(WAIT_TIME));

	zassert_not_null(pkt, "Out of TX packets");


	net_pkt_write(pkt, ipv6_hbho_2, sizeof(ipv6_hbho_2));
	net_pkt_lladdr_clear(pkt);

	zassert_false(net_recv_data(iface, pkt) < 0,
		      "Data receive for HBHO failed.");

	/* Verify IPv6 Ext hdr length */
	zassert_false(net_pkt_ipv6_ext_len(pkt) == 104U,
		      "IPv6 mismatch ext hdr length");
}

/* IPv6 hop-by-hop option in the message HBHO (920 bytes) */
static const unsigned char ipv6_hbho_3[] = {
/* IPv6 header starts here */
0x60, 0x00, 0x00, 0x00, 0x03, 0xc8, 0x00, 0x40,
0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x08, 0xc0, 0xde, 0xff, 0xfe, 0x9b, 0xb4, 0x47,
0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* Hop-by-hop option starts here */
0x11, 0x72,
/* padding */
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x01, 0x04, 0x00, 0x00, 0x00, 0x00,
/* udp header starts here (8 bytes) */
0x4e, 0x20, 0x10, 0x92, 0x00, 0x30, 0xa1, 0xc5,
/* User data starts here (40 bytes) */
0x30, 0x26, 0x02, 0x01, 0x00, 0x04, 0x06, 0x70,
0x75, 0x62, 0x6c, 0x69, 0x63, 0xa0, 0x19, 0x02,
0x01, 0x00, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00,
0x30, 0x0e, 0x30, 0x0c, 0x06, 0x08, 0x2b, 0x06,
0x01, 0x02, 0x01, 0x01, 0x05, 0x00, 0x05, 0x00
};

/**
 * @brief IPv6 parse Hop-By-Hop Option
 */
ZTEST(net_ipv6, test_hbho_message_3)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(ipv6_hbho_3),
					NET_AF_UNSPEC, 0, K_MSEC(WAIT_TIME));

	zassert_not_null(pkt, "Out of TX packets");

	net_pkt_write(pkt, ipv6_hbho_3, sizeof(ipv6_hbho_3));
	net_pkt_lladdr_clear(pkt);

	zassert_false(net_recv_data(iface, pkt) < 0,
		      "Data receive for HBHO failed.");

	/* Verify IPv6 Ext hdr length */
	zassert_false(net_pkt_ipv6_ext_len(pkt) == 920U,
		      "IPv6 mismatch ext hdr length");
}

#define FIFTY_DAYS (60 * 60 * 24 * 50)

/* Implemented in subsys/net/ip/net_if.c */
extern void net_address_lifetime_timeout(void);

ZTEST(net_ipv6, test_address_lifetime)
{
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0x20, 0x1 } } };
	struct net_if *iface = TEST_NET_IF;
	uint32_t vlifetime = 0xffff;
	uint64_t timeout = (uint64_t)vlifetime * MSEC_PER_SEC;
	struct net_if_addr *ifaddr;
	uint64_t remaining;
	bool ret;

	ifaddr = net_if_ipv6_addr_add(iface, &addr, NET_ADDR_AUTOCONF,
				      vlifetime);
	zassert_not_null(ifaddr, "Address with lifetime cannot be added");

	/* Make sure DAD gets some time to run */
	k_sleep(K_MSEC(200));

	/* Then check that the timeout values in net_if_addr are set correctly.
	 * Start first with smaller timeout values.
	 */
	zassert_equal(ifaddr->lifetime.timer_timeout, timeout,
		      "Timer timeout set wrong (%d vs %llu)",
		      ifaddr->lifetime.timer_timeout, timeout);
	zassert_equal(ifaddr->lifetime.wrap_counter, 0,
		      "Wrap counter wrong (%d)", ifaddr->lifetime.wrap_counter);

	/* Then update the lifetime and check that timeout values are correct
	 */
	vlifetime = FIFTY_DAYS;
	net_if_ipv6_addr_update_lifetime(ifaddr, vlifetime);

	zassert_equal(ifaddr->lifetime.wrap_counter, 2,
		      "Wrap counter wrong (%d)", ifaddr->lifetime.wrap_counter);
	remaining = MSEC_PER_SEC * (uint64_t)vlifetime -
		NET_TIMEOUT_MAX_VALUE * (uint64_t)ifaddr->lifetime.wrap_counter;

	zassert_equal(remaining, ifaddr->lifetime.timer_timeout,
		     "Remaining time wrong (%llu vs %d)", remaining,
		      ifaddr->lifetime.timer_timeout);

	/* The address should not expire */
	net_address_lifetime_timeout();

	zassert_equal(ifaddr->lifetime.wrap_counter, 2,
		      "Wrap counter wrong (%d)", ifaddr->lifetime.wrap_counter);

	ifaddr->lifetime.timer_timeout = 10;
	ifaddr->lifetime.timer_start = k_uptime_get_32() - 10;
	ifaddr->lifetime.wrap_counter = 0;

	net_address_lifetime_timeout();

	/* The address should be expired now */
	zassert_equal(ifaddr->lifetime.timer_timeout, 0,
		      "Timer timeout set wrong (%u vs %u)",
		      ifaddr->lifetime.timer_timeout, 0);
	zassert_equal(ifaddr->lifetime.wrap_counter, 0,
		      "Wrap counter wrong (%d)", ifaddr->lifetime.wrap_counter);

	ret = net_if_ipv6_addr_rm(iface, &addr);
	zassert_true(ret, "Address with lifetime cannot be removed");
}

/**
 * @brief IPv6 change ll address
 */
ZTEST(net_ipv6, test_change_ll_addr)
{
	static uint8_t new_mac[] = { 00, 01, 02, 03, 04, 05 };
	struct net_linkaddr *ll;
	struct net_linkaddr *ll_iface;
	struct net_if *iface;
	struct net_nbr *nbr;
	uint32_t flags;
	int ret;

	iface = TEST_NET_IF;

	flags = NET_ICMPV6_NA_FLAG_ROUTER |
		NET_ICMPV6_NA_FLAG_OVERRIDE;

	ret = net_ipv6_send_na(iface, &peer_addr, &all_nodes_mcast,
			       &peer_addr, flags);
	zassert_false(ret < 0, "Cannot send NA 1");

	nbr = net_ipv6_nbr_lookup(iface, &peer_addr);
	zassert_not_null(nbr, "Neighbor %s not found in cache\n",
			 net_sprint_ipv6_addr(&peer_addr));
	ll = net_nbr_get_lladdr(nbr->idx);

	ll_iface = net_if_get_link_addr(iface);

	zassert_true(memcmp(ll->addr, ll_iface->addr, ll->len) != 0,
		     "Wrong link address 1");

	/* As the net_ipv6_send_na() uses interface link address to
	 * create tllao, change the interface ll address here.
	 */
	memcpy(ll_iface->addr, new_mac, sizeof(new_mac));

	ret = net_ipv6_send_na(iface, &peer_addr, &all_nodes_mcast,
			       &peer_addr, flags);
	zassert_false(ret < 0, "Cannot send NA 2");

	nbr = net_ipv6_nbr_lookup(iface, &peer_addr);
	zassert_not_null(nbr, "Neighbor %s not found in cache\n",
			 net_sprint_ipv6_addr(&peer_addr));
	ll = net_nbr_get_lladdr(nbr->idx);

	zassert_true(memcmp(ll->addr, ll_iface->addr, ll->len) != 0,
		     "Wrong link address 2");

	memcpy(ll_iface->addr, net_test_data.mac_addr,
	       sizeof(net_test_data.mac_addr));
}

ZTEST(net_ipv6, test_dad_timeout)
{
#if defined(CONFIG_NET_IPV6_DAD)
	struct net_in6_addr addr1 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				      0, 0, 0, 0, 0, 0, 0x99, 0x1 } } };
	struct net_in6_addr addr2 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				      0, 0, 0, 0, 0, 0, 0x99, 0x2 } } };
	struct net_in6_addr addr3 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				      0, 0, 0, 0, 0, 0, 0x99, 0x3 } } };
	struct net_if *iface = TEST_NET_IF;

	struct net_if_addr *ifaddr;

	dad_time[0] = dad_time[1] = dad_time[2] = 0U;

	ifaddr = net_if_ipv6_addr_add(iface, &addr1, NET_ADDR_AUTOCONF, 0xffff);
	zassert_not_null(ifaddr, "Address 1 cannot be added");

	k_sleep(K_MSEC(10));

	ifaddr = net_if_ipv6_addr_add(iface, &addr2, NET_ADDR_AUTOCONF, 0xffff);
	zassert_not_null(ifaddr, "Address 2 cannot be added");

	k_sleep(K_MSEC(10));

	ifaddr = net_if_ipv6_addr_add(iface, &addr3, NET_ADDR_AUTOCONF, 0xffff);
	zassert_not_null(ifaddr, "Address 3 cannot be added");

	k_sleep(K_MSEC(200));

	/* Check we have received three DAD queries */
	zassert_true((dad_time[0] != 0U) && (dad_time[1] != 0U) &&
			(dad_time[2] != 0U), "Did not get DAD reply");

	net_if_ipv6_addr_rm(iface, &addr1);
	net_if_ipv6_addr_rm(iface, &addr2);
	net_if_ipv6_addr_rm(iface, &addr3);
#endif
}


/* Verify that DAD NS is sent after interface state change, for static address
 * (added to the interface in ipv6_setup()).
 */
static void verify_dad_on_static_addr_on_iface_event(void (*action)(void))
{
	static struct test_dad_context ctx = {
		.exp_dad_addr = &my_addr
	};

	static struct test_ns_handler handler = {
		.fn = expect_dad_ns,
		.user_data = &ctx
	};

	k_sem_init(&ctx.wait_dad, 0, 1);

	ns_handler = &handler;

	action();

	zassert_ok(k_sem_take(&ctx.wait_dad, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for DAD NS");
}

ZTEST(net_ipv6, test_dad_on_static_addr_after_iface_up)
{
	verify_dad_on_static_addr_on_iface_event(test_iface_down_up);
}

ZTEST(net_ipv6, test_dad_on_static_addr_after_iface_up_carrier_delayed)
{
	verify_dad_on_static_addr_on_iface_event(test_iface_down_up_delayed_carrier);
}

ZTEST(net_ipv6, test_dad_on_static_addr_after_carrier_toggle)
{
	verify_dad_on_static_addr_on_iface_event(test_iface_carrier_off_on);
}

/* Verify that DAD NS is sent after interface state change, for link-local
 * address.
 */
static void verify_dad_on_ll_addr_on_iface_event(void (*action)(void))
{
	static struct net_in6_addr link_local_addr;
	static struct test_dad_context ctx = {
		.exp_dad_addr = &link_local_addr
	};
	static struct test_ns_handler handler = {
		.fn = expect_dad_ns,
		.user_data = &ctx
	};

	net_ipv6_addr_create_iid(&link_local_addr,
				 net_if_get_link_addr(TEST_NET_IF));
	k_sem_init(&ctx.wait_dad, 0, 1);

	ns_handler = &handler;

	action();

	zassert_ok(k_sem_take(&ctx.wait_dad, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for DAD NS");
}

ZTEST(net_ipv6, test_dad_on_ll_addr_after_iface_up)
{
	verify_dad_on_ll_addr_on_iface_event(test_iface_down_up);
}

ZTEST(net_ipv6, test_dad_on_ll_addr_after_iface_up_carrier_delayed)
{
	verify_dad_on_ll_addr_on_iface_event(test_iface_down_up_delayed_carrier);
}

ZTEST(net_ipv6, test_dad_on_ll_addr_after_carrier_toggle)
{
	verify_dad_on_ll_addr_on_iface_event(test_iface_carrier_off_on);
}

/* Verify that in case of DAD conflict, address is not used on the interface. */
ZTEST(net_ipv6, test_dad_conflict)
{
	static struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0x99, 0x4 } } };
	static struct test_dad_context ctx = {
		.exp_dad_addr = &addr,
		.reply = true
	};
	static struct test_ns_handler handler = {
		.fn = expect_dad_ns,
		.user_data = &ctx
	};
	struct net_if_addr *ifaddr;

	k_sem_init(&ctx.wait_dad, 0, 1);

	ns_handler = &handler;

	ifaddr = net_if_ipv6_addr_add(TEST_NET_IF, &addr, NET_ADDR_AUTOCONF, 0xffff);
	zassert_not_null(ifaddr, "Address cannot be added");

	zassert_ok(k_sem_take(&ctx.wait_dad, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for DAD NS");

	/* Small delay to let the stack process NA response. */
	k_sleep(K_MSEC(100));

	ifaddr = net_if_ipv6_addr_lookup_by_iface(TEST_NET_IF, &addr);
	zassert_is_null(ifaddr, "Address should not be present on the interface");
}

ZTEST(net_ipv6, test_dad_self_loop_nonce_ignored)
{
#if defined(CONFIG_NET_IPV6_DAD)
	static struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0x99, 0x5 } } };
	static struct test_dad_loop_context ctx = {
		.exp_dad_addr = &addr,
		.include_nonce = true,
		.nonce_opt_len = 1U
	};
	static struct test_ns_handler handler = {
		.fn = expect_dad_ns_loopback,
		.user_data = &ctx
	};
	struct net_if_addr *ifaddr;

	k_sem_init(&ctx.wait_dad, 0, 1);
	ns_handler = &handler;

	ifaddr = net_if_ipv6_addr_add(TEST_NET_IF, &addr, NET_ADDR_AUTOCONF, 0xffff);
	zassert_not_null(ifaddr, "Address cannot be added");

	zassert_ok(k_sem_take(&ctx.wait_dad, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for DAD NS");

	zassert_true(wait_for_addr_preferred(TEST_NET_IF, &addr, 1000),
		     "Address should be preferred after DAD");
	net_if_ipv6_addr_rm(TEST_NET_IF, &addr);
#endif
}

ZTEST(net_ipv6, test_dad_self_loop_long_nonce_not_matched)
{
#if defined(CONFIG_NET_IPV6_DAD)
	static struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0x99, 0x7 } } };
	static struct test_dad_loop_context ctx = {
		.exp_dad_addr = &addr,
		.include_nonce = true,
		.nonce_opt_len = 2U
	};
	static struct test_ns_handler handler = {
		.fn = expect_dad_ns_loopback,
		.user_data = &ctx
	};
	struct net_if_addr *ifaddr;

	k_sem_init(&ctx.wait_dad, 0, 1);
	ns_handler = &handler;

	ifaddr = net_if_ipv6_addr_add(TEST_NET_IF, &addr, NET_ADDR_AUTOCONF, 0xffff);
	zassert_not_null(ifaddr, "Address cannot be added");

	zassert_ok(k_sem_take(&ctx.wait_dad, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for DAD NS");

	zassert_true(wait_for_addr_removed(TEST_NET_IF, &addr, 1000),
		     "Long nonce option must not trigger self-match");
#endif
}

#define NET_UDP_HDR(pkt)  ((struct net_udp_hdr *)(net_udp_get_hdr(pkt, NULL)))

static struct net_pkt *setup_ipv6_udp(struct net_if *iface,
				      struct net_in6_addr *local_addr,
				      struct net_in6_addr *remote_addr,
				      uint16_t local_port,
				      uint16_t remote_port)
{
	static const char payload[] = "foobar";
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, strlen(payload),
					NET_AF_INET6, NET_IPPROTO_UDP, K_MSEC(WAIT_TIME));
	zassert_not_null(pkt, "Out of TX packets");

	if (net_ipv6_create(pkt, local_addr, remote_addr)) {
		printk("Cannot create IPv6  pkt %p", pkt);
		zassert_true(0, "exiting");
	}

	if (net_udp_create(pkt, net_htons(local_port), net_htons(remote_port))) {
		printk("Cannot create IPv6  pkt %p", pkt);
		zassert_true(0, "exiting");
	}

	if (net_pkt_write(pkt, (uint8_t *)payload, strlen(payload))) {
		printk("Cannot write IPv6 ext header pkt %p", pkt);
		zassert_true(0, "exiting");
	}

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_UDP);
	net_pkt_cursor_init(pkt);

	return pkt;
}

static enum net_verdict recv_msg(struct net_in6_addr *src, struct net_in6_addr *dst)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = setup_ipv6_udp(iface, src, dst, 4242, 4321);

	/* We by-pass the normal packet receiving flow in this case in order
	 * to simplify the testing.
	 */
	return net_ipv6_input(pkt);
}

static int send_msg(struct net_in6_addr *src, struct net_in6_addr *dst)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = setup_ipv6_udp(iface, src, dst, 4242, 4321);

	return net_send_data(pkt);
}

/* Like send_msg() but with caller-chosen ports so a test can tell the
 * queued packets apart once they are sent.
 */
static int send_msg_port(struct net_in6_addr *src, struct net_in6_addr *dst,
			 uint16_t sport, uint16_t dport)
{
	struct net_pkt *pkt;
	struct net_if *iface;

	iface = TEST_NET_IF;

	pkt = setup_ipv6_udp(iface, src, dst, sport, dport);

	return net_send_data(pkt);
}

ZTEST(net_ipv6, test_src_localaddr_recv)
{
	struct net_in6_addr localaddr = { { { 0, 0, 0, 0, 0, 0, 0, 0,
					  0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x10 } } };
	enum net_verdict verdict;

	verdict = recv_msg(&localaddr, &addr);
	zassert_equal(verdict, NET_DROP,
		      "Local address packet was not dropped");
}

ZTEST(net_ipv6, test_dst_localaddr_recv)
{
	struct net_in6_addr localaddr = { { { 0, 0, 0, 0, 0, 0, 0, 0,
					  0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x10 } } };
	enum net_verdict verdict;

	verdict = recv_msg(&addr, &localaddr);
	zassert_equal(verdict, NET_DROP,
		      "Local address packet was not dropped");
}

ZTEST(net_ipv6, test_dst_iface_scope_mcast_recv)
{
	struct net_in6_addr mcast_iface = { { { 0xff, 0x01, 0, 0, 0, 0, 0, 0,
					    0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x10 } } };
	enum net_verdict verdict;

	verdict = recv_msg(&addr, &mcast_iface);
	zassert_equal(verdict, NET_DROP,
		      "Interface scope multicast packet was not dropped");
}

ZTEST(net_ipv6, test_dst_zero_scope_mcast_recv)
{
	struct net_in6_addr mcast_zero = { { { 0xff, 0x00, 0, 0, 0, 0, 0, 0,
					   0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x10 } } };
	enum net_verdict verdict;

	verdict = recv_msg(&addr, &mcast_zero);
	zassert_equal(verdict, NET_DROP,
		      "Zero scope multicast packet was not dropped");
}

ZTEST(net_ipv6, test_dst_site_scope_mcast_recv_drop)
{
	struct net_in6_addr mcast_site = { { { 0xff, 0x05, 0, 0, 0, 0, 0, 0,
					   0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x10 } } };
	enum net_verdict verdict;

	verdict = recv_msg(&addr, &mcast_site);
	zassert_equal(verdict, NET_DROP,
		      "Site scope multicast packet was not dropped");
}

static void net_ctx_create(struct net_context **ctx)
{
	int ret;

	ret = net_context_get(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP, ctx);
	zassert_equal(ret, 0,
		      "Context create IPv6 UDP test failed");
}

static void net_ctx_bind_mcast(struct net_context *ctx, struct net_in6_addr *maddr)
{
	struct net_sockaddr_in6 addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(4321),
		.sin6_addr = { { { 0 } } },
	};
	int ret;

	net_ipaddr_copy(&addr.sin6_addr, maddr);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&addr,
			       sizeof(struct net_sockaddr_in6));
	zassert_equal(ret, 0, "Context bind test failed (%d)", ret);
}

static void net_ctx_listen(struct net_context *ctx)
{
	zassert_true(net_context_listen(ctx, 0),
		     "Context listen IPv6 UDP test failed");
}

static void recv_cb(struct net_context *context,
		    struct net_pkt *pkt,
		    union net_ip_header *ip_hdr,
		    union net_proto_header *proto_hdr,
		    int status,
		    void *user_data)
{
	ARG_UNUSED(context);
	ARG_UNUSED(pkt);
	ARG_UNUSED(ip_hdr);
	ARG_UNUSED(proto_hdr);
	ARG_UNUSED(status);
	ARG_UNUSED(user_data);

	recv_cb_called = true;

	net_pkt_unref(pkt);

	k_sem_give(&wait_data);
}

static void net_ctx_recv(struct net_context *ctx)
{
	int ret;

	ret = net_context_recv(ctx, recv_cb, K_NO_WAIT, NULL);
	zassert_equal(ret, 0, "Context recv IPv6 UDP failed");
}

static void join_group(struct net_in6_addr *mcast_addr)
{
	int ret;

	ret = net_ipv6_mld_join(TEST_NET_IF, mcast_addr);
	zassert_equal(ret, 0, "Cannot join IPv6 multicast group");
}

static void leave_group(struct net_in6_addr *mcast_addr)
{
	int ret;

	ret = net_ipv6_mld_leave(TEST_NET_IF, mcast_addr);
	zassert_equal(ret, 0, "Cannot leave IPv6 multicast group");
}

ZTEST(net_ipv6, test_dst_site_scope_mcast_recv_ok)
{
	struct net_in6_addr mcast_all_dhcp = { { { 0xff, 0x05, 0, 0, 0, 0, 0, 0,
					    0, 0, 0, 0x01, 0, 0, 0, 0x03 } } };
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x10 } } };
	enum net_verdict verdict;
	struct net_context *ctx;

	/* The packet will be dropped unless we have a listener and joined the
	 * group.
	 */
	join_group(&mcast_all_dhcp);

	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &mcast_all_dhcp);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	verdict = recv_msg(&addr, &mcast_all_dhcp);
	zassert_equal(verdict, NET_OK,
		      "All DHCP site scope multicast packet was dropped (%d)",
		      verdict);

	net_context_put(ctx);

	leave_group(&mcast_all_dhcp);
}

ZTEST(net_ipv6, test_dst_org_scope_mcast_recv)
{
	struct net_in6_addr mcast_org = { { { 0xff, 0x08, 0, 0, 0, 0, 0, 0,
					  0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x10 } } };
	enum net_verdict verdict;

	verdict = recv_msg(&addr, &mcast_org);
	zassert_equal(verdict, NET_DROP,
		      "Organisation scope multicast packet was not dropped");
}

ZTEST(net_ipv6, test_dst_iface_scope_mcast_send)
{
	struct net_in6_addr mcast_iface = { { { 0xff, 0x01, 0, 0, 0, 0, 0, 0,
					    0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x10 } } };
	struct net_if_mcast_addr *maddr;
	struct net_context *ctx;
	int ret;

	/* Note that there is no need to join the multicast group as the
	 * interface local scope multicast address packet will not leave the
	 * device. But we will still need to add proper multicast address to
	 * the network interface.
	 */
	maddr = net_if_ipv6_maddr_add(TEST_NET_IF, &mcast_iface);
	zassert_not_null(maddr, "Cannot add multicast address to interface");

	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &mcast_iface);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	ret = send_msg(&addr, &mcast_iface);
	zassert_equal(ret, 0,
		      "Interface local scope multicast packet was dropped (%d)",
		      ret);

	k_sem_take(&wait_data, K_MSEC(WAIT_TIME));

	zassert_true(recv_cb_called, "No data received on time, "
		     "IPv6 recv test failed");
	recv_cb_called = false;

	net_context_put(ctx);

	net_if_ipv6_maddr_rm(TEST_NET_IF, &mcast_iface);
}

ZTEST(net_ipv6, test_dst_unknown_group_mcast_recv)
{
	struct net_in6_addr mcast_unknown_group = {
		{ { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0x01, 0x02, 0x03, 0x04, 0x05,
		    0x06, 0x07, 0x08 } }
	};
	struct net_in6_addr in6_addr_any = NET_IN6ADDR_ANY_INIT;
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0x10 } } };
	struct net_context *ctx;
	enum net_verdict verdict;

	/* Create listening socket that is bound to all incoming traffic. */
	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &in6_addr_any);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	/* Don't join multicast group before receiving packet.
	 * Expectation: packet should be dropped by receiving interface on IP
	 * Layer and not be received in listening socket.
	 */
	verdict = recv_msg(&addr, &mcast_unknown_group);

	zassert_equal(verdict, NET_DROP,
		      "Packet sent to unknown multicast group was not dropped");

	net_context_put(ctx);
}

ZTEST(net_ipv6, test_y_dst_unjoined_group_mcast_recv)
{
	struct net_in6_addr mcast_unjoined_group = {
		{ { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0x42, 0x42, 0x42, 0x42, 0x42,
		    0x42, 0x42, 0x42 } }
	};
	struct net_in6_addr in6_addr_any = NET_IN6ADDR_ANY_INIT;
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0x10 } } };
	struct net_if_mcast_addr *maddr;
	struct net_context *ctx;
	enum net_verdict verdict;

	/* Create listening socket that is bound to all incoming traffic. */
	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &in6_addr_any);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	/* add multicast address to interface but do not join the group yet */
	maddr = net_if_ipv6_maddr_add(TEST_NET_IF, &mcast_unjoined_group);

	net_if_ipv6_maddr_leave(TEST_NET_IF, maddr);

	/* receive multicast on interface that did not join the group yet.
	 * Expectation: packet should be dropped by first interface on IP
	 * Layer and not be received in listening socket.
	 */
	verdict = recv_msg(&addr, &mcast_unjoined_group);

	zassert_equal(verdict, NET_DROP,
		      "Packet sent to unjoined multicast group was not "
		      "dropped.");

	/* now join the multicast group and attempt to receive again */
	net_if_ipv6_maddr_join(TEST_NET_IF, maddr);
	verdict = recv_msg(&addr, &mcast_unjoined_group);

	zassert_equal(verdict, NET_OK,
		      "Packet sent to joined multicast group was not "
		      "received.");

	net_if_ipv6_maddr_rm(TEST_NET_IF, &mcast_unjoined_group);

	net_context_put(ctx);
}

ZTEST(net_ipv6, test_dst_is_other_iface_mcast_recv)
{
	struct net_in6_addr mcast_iface2 = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0x01,
					     0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
					     0x08 } } };
	struct net_in6_addr in6_addr_any = NET_IN6ADDR_ANY_INIT;
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0x10 } } };
	struct net_if *test_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	struct net_if_mcast_addr *maddr;
	struct net_context *ctx;
	enum net_verdict verdict;

	/* Create listening socket that is bound to all incoming traffic. */
	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &in6_addr_any);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	/* Join multicast group on second interface. */
	maddr = net_if_ipv6_maddr_add(test_iface, &mcast_iface2);
	zassert_not_null(maddr, "Cannot add multicast address to interface");
	net_if_ipv6_maddr_join(test_iface, maddr);

	/* Receive multicast on first interface that did not join the group.
	 * Expectation: packet should be dropped by first interface on IP
	 * Layer and not be received in listening socket.
	 *
	 * Furthermore, multicast scope is link-local thus it should not cross
	 * interface boundaries.
	 */
	verdict = recv_msg(&addr, &mcast_iface2);

	zassert_equal(verdict, NET_DROP,
		      "Packet sent to multicast group joined by second "
		      "interface not dropped");

	net_if_ipv6_maddr_leave(test_iface, maddr);

	net_if_ipv6_maddr_rm(test_iface, &mcast_iface2);

	net_context_put(ctx);
}

/* Verify that after interface state change it's possible to transmit mcast
 * packets to theoretically joined groups.
 */
static void verify_iface_mcast_send_on_iface_event(void (*action)(void))
{
	enum net_verdict verdict;
	struct net_context *ctx;
	struct net_in6_addr solicited_node_mcast;

	action();

	/* All nodes */
	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &all_nodes_mcast);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	verdict = send_msg(&my_addr, &all_nodes_mcast);
	zassert_equal(verdict, NET_OK,
		      "All nodes multicast packet was dropped (%d)",
		      verdict);

	net_context_put(ctx);

	/* Solicited node */
	net_ipv6_addr_create_solicited_node(&my_addr, &solicited_node_mcast);

	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &solicited_node_mcast);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	verdict = send_msg(&my_addr, &solicited_node_mcast);
	zassert_equal(verdict, NET_OK,
		      "Solicited node multicast packet was dropped (%d)",
		      verdict);

	net_context_put(ctx);
}

ZTEST(net_ipv6, test_iface_mcast_send_after_iface_up)
{
	verify_iface_mcast_send_on_iface_event(test_iface_down_up);
}

ZTEST(net_ipv6, test_iface_mcast_send_after_iface_up_carrier_delayed)
{
	verify_iface_mcast_send_on_iface_event(test_iface_down_up_delayed_carrier);
}

ZTEST(net_ipv6, test_iface_mcast_send_after_carrier_toggle)
{
	verify_iface_mcast_send_on_iface_event(test_iface_carrier_off_on);
}

/* Verify that after interface state change it's possible to receive mcast
 * packets on theoretically joined groups.
 */
static void verify_iface_mcast_recv_on_iface_event(void (*action)(void))
{
	enum net_verdict verdict;
	struct net_context *ctx;
	struct net_in6_addr solicited_node_mcast;

	action();

	k_sem_reset(&wait_data);

	/* All nodes */
	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &all_nodes_mcast);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	verdict = recv_msg(&peer_addr, &all_nodes_mcast);
	zassert_equal(verdict, NET_OK,
		      "All nodes multicast packet was dropped (%d)",
		      verdict);
	zassert_ok(k_sem_take(&wait_data, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for mcast packet");

	net_context_put(ctx);

	/* Solicited node */
	net_ipv6_addr_create_solicited_node(&my_addr, &solicited_node_mcast);

	net_ctx_create(&ctx);
	net_ctx_bind_mcast(ctx, &solicited_node_mcast);
	net_ctx_listen(ctx);
	net_ctx_recv(ctx);

	verdict = recv_msg(&peer_addr, &solicited_node_mcast);
	zassert_equal(verdict, NET_OK,
		      "Solicited node multicast packet was dropped (%d)",
		      verdict);
	zassert_ok(k_sem_take(&wait_data, K_MSEC(WAIT_TIME)),
		   "Timeout while waiting for mcast packet");

	net_context_put(ctx);
}

ZTEST(net_ipv6, test_iface_mcast_recv_after_iface_up)
{
	verify_iface_mcast_recv_on_iface_event(test_iface_down_up);
}

ZTEST(net_ipv6, test_iface_mcast_recv_after_iface_up_carrier_delayed)
{
	verify_iface_mcast_recv_on_iface_event(test_iface_down_up_delayed_carrier);
}

ZTEST(net_ipv6, test_iface_mcast_recv_after_carrier_toggle)
{
	verify_iface_mcast_recv_on_iface_event(test_iface_carrier_off_on);
}

ZTEST(net_ipv6, test_no_nd_flag)
{
	bool ret;
	struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0x99, 0x10 } } };
	struct net_if *iface = TEST_NET_IF;
	struct net_if_addr *ifaddr;

	dad_time[0] = 0;

	net_if_flag_set(iface, NET_IF_IPV6_NO_ND);

	ifaddr = net_if_ipv6_addr_add(iface, &addr, NET_ADDR_AUTOCONF, 0xffff);
	zassert_not_null(ifaddr, "Address cannot be added");

	/* Let the network stack to proceed */
	k_sleep(K_MSEC(10));

	zassert_equal(dad_time[0], 0, "Received ND message when not expected");
	zassert_equal(ifaddr->addr_state, NET_ADDR_PREFERRED,
		      "Address should've been set to preferred");

	ret = net_if_ipv6_addr_rm(iface, &addr);
	zassert_true(ret, "Failed to remove address");

	net_if_flag_clear(iface, NET_IF_IPV6_NO_ND);
}

ZTEST(net_ipv6, test_no_mld_flag_preserves_joined_state)
{
	struct net_if *iface = TEST_NET_IF;
	struct net_in6_addr mcast_addr;
	struct net_if_mcast_addr *maddr;

	net_ipv6_addr_create(&mcast_addr, 0xff10, 0, 0, 0, 0, 0, 0, 0x1234);

	net_if_flag_set(iface, NET_IF_IPV6_NO_MLD);

	maddr = net_if_ipv6_maddr_add(iface, &mcast_addr);
	zassert_not_null(maddr, "Cannot add multicast address");
	zassert_equal(atomic_get(&maddr->atomic_ref), 1, "Ref count should be 1");

	net_if_ipv6_maddr_join(iface, maddr);
	zassert_true(net_if_ipv6_maddr_is_joined(maddr),
		     "Multicast address should be marked joined");

	/* Toggle iface down by turning off the carrier */
	net_if_carrier_off(iface);
	k_msleep(10);

	zassert_false(net_if_is_up(iface), "Iface should be down");
	zassert_true(net_if_ipv6_maddr_is_joined(maddr),
		     "Joined multicast address was cleared when MLD is disabled");
	zassert_equal(atomic_get(&maddr->atomic_ref), 1, "Ref count should remain 1");

	/* Turning the carrier back up to bring the iface up again */
	net_if_carrier_on(iface);
	k_msleep(10);

	zassert_true(net_if_is_up(iface), "Iface should be up");
	zassert_true(net_if_ipv6_maddr_is_joined(maddr),
		     "Joined multicast address was not preserved across iface up");
	zassert_equal(atomic_get(&maddr->atomic_ref), 1, "Ref count should remain 1");

	net_if_flag_clear(iface, NET_IF_IPV6_NO_MLD);

	zassert_true(net_if_ipv6_maddr_rm(iface, &mcast_addr),
		     "Failed to remove multicast address");
}

ZTEST(net_ipv6, test_mld_clears_joined_state_on_iface_down)
{
	struct net_if *iface = TEST_NET_IF;
	struct net_in6_addr mcast_addr;
	struct net_if_mcast_addr *maddr;

	net_ipv6_addr_create(&mcast_addr, 0xff10, 0, 0, 0, 0, 0, 0, 0x1235);

	maddr = net_if_ipv6_maddr_add(iface, &mcast_addr);
	zassert_not_null(maddr, "Cannot add multicast address");
	zassert_equal(atomic_get(&maddr->atomic_ref), 1, "Ref count should be 1");

	net_if_ipv6_maddr_join(iface, maddr);
	zassert_true(net_if_ipv6_maddr_is_joined(maddr),
		     "Multicast address should be marked joined");

	net_if_carrier_off(iface);
	k_msleep(10);

	zassert_false(net_if_is_up(iface), "Iface should be down");
	zassert_false(net_if_ipv6_maddr_is_joined(maddr),
		      "Joined multicast address should be cleared when MLD is enabled");
	zassert_equal(atomic_get(&maddr->atomic_ref), 1, "Ref count should remain 1");

	net_if_carrier_on(iface);
	k_msleep(10);

	zassert_true(net_if_is_up(iface), "Iface should be up");
	zassert_true(net_if_ipv6_maddr_is_joined(maddr),
		     "Multicast address should be rejoined when iface comes back up");

	zassert_true(net_if_ipv6_maddr_rm(iface, &mcast_addr),
		     "Failed to remove multicast address");
}

ZTEST(net_ipv6, test_nd_reachability_hint)
{
	struct net_nbr *nbr;

	/* Ensure the neighbor exists rather than relying on it surviving from
	 * an earlier test: interface carrier toggles clear the neighbor cache.
	 */
	add_neighbor();

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &peer_addr);
	zassert_not_null(nbr, "Neighbor %s not found in cache\n",
			 net_sprint_ipv6_addr(&peer_addr));

	/* Configure neighbor's state to STALE. */
	net_ipv6_nbr_data(nbr)->state = NET_IPV6_NBR_STATE_STALE;

	net_ipv6_nbr_reachability_hint(TEST_NET_IF, &peer_addr);
	zassert_equal(net_ipv6_nbr_data(nbr)->state, NET_IPV6_NBR_STATE_REACHABLE);

	/* Configure neighbor's state to PROBE. */
	net_ipv6_nbr_data(nbr)->state = NET_IPV6_NBR_STATE_PROBE;

	/* Additionally ensure that state is not changed for different interface ID. */
	net_ipv6_nbr_reachability_hint(TEST_NET_IF + 1, &peer_addr);
	zassert_equal(net_ipv6_nbr_data(nbr)->state, NET_IPV6_NBR_STATE_PROBE);

	net_ipv6_nbr_reachability_hint(TEST_NET_IF, &peer_addr);
	zassert_equal(net_ipv6_nbr_data(nbr)->state, NET_IPV6_NBR_STATE_REACHABLE);
}

#define DEFAULT_REACHABLE_MS (MSEC_PER_SEC * 30)

static uint32_t expected_reachable_min(uint32_t base)
{
	uint32_t min = base / 2U;

	return (min == 0U) ? 1U : min;
}

static uint32_t expected_reachable_max(uint32_t base)
{
	return (3U * base) / 2U;
}

ZTEST(net_ipv6, test_calc_reachable_time_base_zero)
{
	struct net_if_ipv6 ipv6 = { .base_reachable_time = 0U };

	zassert_equal(net_if_ipv6_calc_reachable_time(&ipv6), DEFAULT_REACHABLE_MS);
}

ZTEST(net_ipv6, test_calc_reachable_time_small_base)
{
	struct net_if_ipv6 ipv6 = { .base_reachable_time = 1U };

	zassert_equal(net_if_ipv6_calc_reachable_time(&ipv6), 1U);
}

ZTEST(net_ipv6, test_calc_reachable_time_in_range)
{
	struct net_if_ipv6 ipv6 = { .base_reachable_time = DEFAULT_REACHABLE_MS };
	uint32_t min = expected_reachable_min(DEFAULT_REACHABLE_MS);
	uint32_t max = expected_reachable_max(DEFAULT_REACHABLE_MS);

	for (int i = 0; i < 100; i++) {
		uint32_t reachable = net_if_ipv6_calc_reachable_time(&ipv6);

		zassert_true(reachable >= min, "below min: %u", reachable);
		zassert_true(reachable < max, "at/above max: %u", reachable);
	}
}

ZTEST(net_ipv6, test_set_reachable_time)
{
	struct net_if_ipv6 ipv6 = { .base_reachable_time = DEFAULT_REACHABLE_MS };
	uint32_t min = expected_reachable_min(DEFAULT_REACHABLE_MS);
	uint32_t max = expected_reachable_max(DEFAULT_REACHABLE_MS);

	net_if_ipv6_set_reachable_time(&ipv6);

	zassert_true(ipv6.reachable_time >= min,
		     "reachable_time %u below min %u",
		     ipv6.reachable_time, min);
	zassert_true(ipv6.reachable_time < max,
		     "reachable_time %u at/above max %u",
		     ipv6.reachable_time, max);
}

static bool is_pe_address_found(struct net_if *iface, struct net_in6_addr *prefix)
{
	struct net_if_ipv6 *ipv6;

	ipv6 = iface->config.ip.ipv6;

	zassert_not_null(ipv6, "IPv6 configuration is wrong for iface %p",
			 iface);

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!ipv6->unicast[i].is_used ||
		    ipv6->unicast[i].address.family != NET_AF_INET6 ||
		    !ipv6->unicast[i].is_temporary) {
			continue;
		}

		if (net_ipv6_is_prefix(
			    (uint8_t *)&ipv6->unicast[i].address.in6_addr,
			    (uint8_t *)prefix, 64)) {
			return true;
		}
	}

	return false;
}

static void get_pe_addresses(struct net_if *iface,
			     struct net_in6_addr **public_addr,
			     struct net_in6_addr **temp_addr)
{
	struct net_in6_addr prefix = { { { 0x3f, 0xfe, 0x05, 0x07, 0, 0, 0, 1,
				       0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_if_ipv6 *ipv6;

	ipv6 = iface->config.ip.ipv6;

	zassert_not_null(ipv6, "IPv6 configuration is wrong for iface %p",
			 iface);

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!ipv6->unicast[i].is_used ||
		    ipv6->unicast[i].address.family != NET_AF_INET6) {
			continue;
		}

		if (net_ipv6_is_prefix(
			    (uint8_t *)&ipv6->unicast[i].address.in6_addr,
			    (uint8_t *)&prefix, 64)) {
			if (ipv6->unicast[i].is_temporary) {
				*temp_addr =
					&ipv6->unicast[i].address.in6_addr;
			} else {
				*public_addr =
					&ipv6->unicast[i].address.in6_addr;
			}
		}
	}
}

/* The privacy extension tests need to be run after the RA tests so name
 * the tests like this.
 */
ZTEST(net_ipv6, test_z_privacy_extension_01)
{
	struct net_in6_addr prefix = { { { 0x3f, 0xfe, 0x05, 0x07, 0, 0, 0, 1,
				       0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_if *iface = net_if_get_default();
	bool found;

	if (!IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		return;
	}

	zassert_true(iface->pe_enabled,
		     "Privacy extension not enabled for iface %d",
		     net_if_get_by_iface(iface));

	if (IS_ENABLED(CONFIG_NET_IPV6_PE_PREFER_PUBLIC_ADDRESSES)) {
		zassert_true(iface->pe_prefer_public,
			     "Prefer public flag not set correctly for iface %d",
			     net_if_get_by_iface(iface));
	}

	/* We received RA message earlier, make sure that temporary address
	 * is created because of that message.
	 */

	found = is_pe_address_found(iface, &prefix);
	zassert_true(found, "Temporary address not found for iface %d",
		     net_if_get_by_iface(iface));
}

ZTEST(net_ipv6, test_z_privacy_extension_02_filters)
{
	struct net_in6_addr prefix1 = { { { 0x3f, 0xfe, 0x05, 0x07, 0, 0, 0, 1,
					0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_in6_addr prefix2 = { { { 0x3f, 0xfe, 0x04, 0x07, 0, 0, 0, 1,
					0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_in6_addr prefix3 = { { { 0x3f, 0xfe, 0x03, 0x07, 0, 0, 0, 1,
					0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_if *iface = net_if_get_default();
	bool found;
	int ret;

	if (!IS_ENABLED(CONFIG_NET_IPV6_PE) || NET_IPV6_PE_FILTER_PREFIX_COUNT == 0) {
		return;
	}

	/* First add denylist filters */
	ret = net_ipv6_pe_add_filter(&prefix1, true);
	zassert_equal(ret, 0, "Filter cannot be added (%d)", ret);

	ret = net_ipv6_pe_add_filter(&prefix2, true);
	zassert_equal(ret, 0, "Filter cannot be added (%d)", ret);

	ret = net_ipv6_pe_add_filter(&prefix3, true);
	zassert_true(ret < 0, "Filter could be added");

	/* Then delete them */
	ret = net_ipv6_pe_del_filter(&prefix1);
	zassert_equal(ret, 0, "Filter cannot be deleted (%d)", ret);

	ret = net_ipv6_pe_del_filter(&prefix2);
	zassert_equal(ret, 0, "Filter cannot be deleted (%d)", ret);

	ret = net_ipv6_pe_del_filter(&prefix2);
	zassert_true(ret < 0, "Filter found (%d)", ret);

	/* Then add allowlist filter */
	ret = net_ipv6_pe_add_filter(&prefix1, false);
	zassert_equal(ret, 0, "Filter cannot be added (%d)", ret);

	/* Send RS again as we have now PE allowlist filter in place */
	rs_message();

	/* IP stack needs to process the packet */
	k_sleep(K_MSEC(150));

	found = is_pe_address_found(iface, &prefix1);
	zassert_true(found, "Temporary address not found for iface %p", iface);

	/* Then try with denylisted filter */
	ret = net_ipv6_pe_del_filter(&prefix1);
	zassert_equal(ret, 0, "Filter cannot be deleted (%d)", ret);

	ret = net_ipv6_pe_add_filter(&prefix1, true);
	zassert_equal(ret, 0, "Filter cannot be added (%d)", ret);

	k_sleep(K_MSEC(10));

	/* Send RS again as we have now PE denylist filter in place */
	rs_message();

	k_sleep(K_MSEC(150));

	found = is_pe_address_found(iface, &prefix1);
	zassert_false(found, "Temporary address found for iface %p", iface);

	ret = net_ipv6_pe_del_filter(&prefix1);
	zassert_equal(ret, 0, "Filter cannot be deleted (%d)", ret);

	/* Add the temp address back for the next tests */
	ret = net_ipv6_pe_add_filter(&prefix1, false);
	zassert_equal(ret, 0, "Filter cannot be added (%d)", ret);

	k_sleep(K_MSEC(50));

	/* Send RS again as we have now PE allowlist filter in place */
	rs_message();

	k_sleep(K_MSEC(150));

	found = is_pe_address_found(iface, &prefix1);
	zassert_true(found, "Temporary address not found for iface %p", iface);
}

ZTEST(net_ipv6, test_z_privacy_extension_03_get_addr)
{
	struct net_in6_addr dst_addr = { { { 0x3f, 0xfe, 0x05, 0x07, 0, 0, 0, 1,
				       0, 0, 2, 3, 4, 5, 6, 7 } } };
	struct net_if *iface = net_if_get_default();
	struct net_in6_addr *public_addr = NULL;
	struct net_in6_addr *temp_addr = NULL;
	const struct net_in6_addr *src_addr;

	if (!IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		return;
	}

	get_pe_addresses(iface, &public_addr, &temp_addr);

	zassert_not_null(public_addr, "No public address found");
	zassert_not_null(temp_addr, "No temporary address found");

	src_addr = net_if_ipv6_select_src_addr(iface, &dst_addr);
	zassert_not_null(src_addr, "No suitable source address found");

	if (iface->pe_prefer_public) {
		zassert_true(net_ipv6_addr_cmp(src_addr, public_addr),
			     "Non public address selected");
	} else {
		zassert_true(net_ipv6_addr_cmp(src_addr, temp_addr),
			     "Non temporary address selected");
	}
}

static void inject_nd_message(struct net_if *iface, const uint8_t *data, size_t len)
{
	struct net_eth_hdr hdr;
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_eth_addr) + len,
					NET_AF_INET6, NET_IPPROTO_ICMPV6, K_NO_WAIT);
	zassert_not_null(pkt, "Failed to allocate packet");

	net_pkt_cursor_init(pkt);

	hdr.type = net_htons(NET_ETH_PTYPE_IPV6);
	memset(&hdr.src, 0, sizeof(struct net_eth_addr));
	memcpy(&hdr.dst, net_if_get_link_addr(net_pkt_iface(pkt))->addr,
	       sizeof(struct net_eth_addr));

	net_pkt_set_overwrite(pkt, false);

	zassert_ok(net_pkt_write(pkt, &hdr, sizeof(struct net_eth_hdr)),
		   "Failed to write L2 header");
	zassert_ok(net_pkt_write(pkt, data, len),
		   "Failed to write ND packet data");

	net_pkt_cursor_init(pkt);
	zassert_ok((net_recv_data(iface, pkt)), "Data receive for ND packet failed.");
}

static void test_nd_packet_drop(const uint8_t *data, size_t len)
{
	struct net_stats_ipv6_nd ipv6_nd_before = { 0 };
	struct net_stats_ipv6_nd ipv6_nd_after = { 0 };
	struct net_if *iface = TEST_NET_IF;

	zassert_ok(net_mgmt(NET_REQUEST_STATS_GET_IPV6_ND, NULL, &ipv6_nd_before,
			    sizeof(ipv6_nd_before)),
		   "Failed to retrieve stats");

	inject_nd_message(iface, data, len);

	for (int i = 0; i < 20; i++) {
		/* Give the packet some time to propagate into the stack. */
		k_msleep(10);

		zassert_ok(net_mgmt(NET_REQUEST_STATS_GET_IPV6_ND, NULL, &ipv6_nd_after,
				    sizeof(ipv6_nd_after)),
			   "Failed to retrieve stats");

		if (ipv6_nd_before.drop < ipv6_nd_after.drop) {
			break;
		}
	}

	zassert_equal(ipv6_nd_before.drop + 1, ipv6_nd_after.drop,
		      "ND packet drop count did not increase");
}

static void test_nd_packet_accept(const uint8_t *data, size_t len)
{
	struct net_stats_ipv6_nd ipv6_nd_before = {0};
	struct net_stats_ipv6_nd ipv6_nd_after = {0};
	struct net_if *iface = TEST_NET_IF;

	zassert_ok(net_mgmt(NET_REQUEST_STATS_GET_IPV6_ND, NULL, &ipv6_nd_before,
			    sizeof(ipv6_nd_before)),
		   "Failed to retrieve stats");

	inject_nd_message(iface, data, len);

	for (int i = 0; i < 20; i++) {
		/* Give the packet some time to propagate into the stack. */
		k_msleep(10);

		zassert_ok(net_mgmt(NET_REQUEST_STATS_GET_IPV6_ND, NULL, &ipv6_nd_after,
				    sizeof(ipv6_nd_after)),
			   "Failed to retrieve stats");

		if (ipv6_nd_before.recv < ipv6_nd_after.recv) {
			break;
		}
	}

	zassert_equal(ipv6_nd_before.recv + 1, ipv6_nd_after.recv, "ND packet was not received");
	zassert_equal(ipv6_nd_before.drop, ipv6_nd_after.drop, "ND packet was dropped");
}

/* Minimal ICMPv6 RA with bad hop limit */
static const unsigned char icmpv6_ra_bad_hop_limit[] = {
/* IPv6 header starts here */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x10, 0x3a, /* Invalid IPv6 hop limit */ 0x10,
	0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 0x60, 0x97, 0xff, 0xfe, 0x07, 0x69, 0xea,
	0xff, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* ICMPv6 RA header starts here */
	0x86, 0x00, 0x21, 0xd5, 0x40, 0x00, 0x07, 0x08,
	0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
};

ZTEST(net_ipv6, test_ra_with_bad_hop_limit)
{
	/* This injects RA packet with bad hop limit in the IP header,
	 * which should be dropped.
	 */
	test_nd_packet_drop(icmpv6_ra_bad_hop_limit, sizeof(icmpv6_ra_bad_hop_limit));
}

/* Minimal ICMPv6 NS with bad hop limit */
static const unsigned char icmpv6_ns_bad_hop_limit[] = {
/* IPv6 header starts here */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x20, 0x3A, /* Invalid IPv6 hop limit */ 0x10,
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* ICMPv6 NS header starts here */
	0x87, 0x00, 0x7c, 0x9d, 0x60, 0x00, 0x00, 0x00,
/* Target Address */
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* Source link layer address */
	0x02, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0xD7,
};

ZTEST(net_ipv6, test_ns_with_bad_hop_limit)
{
	/* This injects NS packet with bad hop limit in the IP header,
	 * which should be dropped.
	 */
	test_nd_packet_drop(icmpv6_ns_bad_hop_limit, sizeof(icmpv6_ns_bad_hop_limit));
}

/* Minimal ICMPv6 NA with bad hop limit */
static const unsigned char icmpv6_na_bad_hop_limit[] = {
/* IPv6 header starts here */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x20, 0x3A, /* Invalid IPv6 hop limit */ 0x10,
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* ICMPv6 NA header starts here */
	0x88, 0x00, 0xbb, 0x9c, 0x20, 0x00, 0x00, 0x00,
/* Target Address */
	0x20, 0x01, 0x0D, 0xB8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
/* Target link layer address */
	0x02, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0xD7,
};

ZTEST(net_ipv6, test_na_with_bad_hop_limit)
{
	/* This injects NA packet with bad hop limit in the IP header,
	 * which should be dropped.
	 */
	test_nd_packet_drop(icmpv6_na_bad_hop_limit, sizeof(icmpv6_na_bad_hop_limit));
}

/* RA carrying only the fixed header, RFC 4861 section 6.1.2 minimum length. */
static const unsigned char icmpv6_ra_no_options[] = {
/* IPv6 header starts here */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x10, 0x3a, 0xff,
	0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 0x60, 0x97, 0xff, 0xfe, 0x07, 0x69, 0xea,
	0xff, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* ICMPv6 RA header starts here */
	0x86, 0x00, 0x72, 0xd6, 0x00, 0x00, 0x07, 0x08,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

ZTEST(net_ipv6, test_ra_no_options)
{
	struct net_if *iface = TEST_NET_IF;
	struct net_if_router *router;
	bool had_router;

	had_router = net_if_ipv6_router_lookup(iface, &test_router_addr) != NULL;

	test_nd_packet_accept(icmpv6_ra_no_options, sizeof(icmpv6_ra_no_options));

	router = net_if_ipv6_router_lookup(iface, &test_router_addr);
	zassert_not_null(router, "Router not added from RA without options");

	if (!had_router) {
		net_if_ipv6_router_rm(router);
		(void)net_ipv6_nbr_rm(iface, &test_router_addr);
	}
}

/* Receive icmpv6_ra_no_options from fe80::5:<id> with another lifetime */
static void recv_ra_from(struct net_in6_addr *router, uint8_t id, uint16_t lifetime)
{
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	const uint8_t mac[] = { 0x00, 0x00, 0x5e, 0x00, 0x53, id };
	struct net_linkaddr lladdr = { .type = NET_LINK_ETHERNET };
	uint8_t ra[sizeof(icmpv6_ra_no_options)];
	uint8_t *icmp = &ra[sizeof(struct net_ipv6_hdr)];
	uint16_t len = sizeof(ra) - sizeof(struct net_ipv6_hdr);
	uint32_t sum = 0U;

	net_ipv6_addr_create(router, 0xfe80, 0, 0, 0, 0, 0, 5, id);

	/* A known link address, so that no NS is sent for the router. That
	 * would need a preferred link-local address.
	 */
	zassert_ok(net_linkaddr_set(&lladdr, mac, sizeof(mac)));
	zassert_not_null(net_ipv6_nbr_add(TEST_NET_IF, router, &lladdr, true,
					  NET_IPV6_NBR_STATE_REACHABLE),
			 "Cannot add neighbor");

	memcpy(ra, icmpv6_ra_no_options, sizeof(ra));
	net_ipv6_addr_copy_raw(&ra[offsetof(struct net_ipv6_hdr, src)], router->s6_addr);
	sys_put_be16(lifetime, &icmp[6]);

	/* Checksum over the pseudo header and the message */
	sys_put_be16(0U, &icmp[2]);
	for (size_t i = offsetof(struct net_ipv6_hdr, src); i < sizeof(ra); i += 2U) {
		sum += sys_get_be16(&ra[i]);
	}

	sum += len + NET_IPPROTO_ICMPV6;
	sum = (sum & 0xffffU) + (sum >> 16);
	sum = (sum & 0xffffU) + (sum >> 16);
	sys_put_be16((uint16_t)~sum, &icmp[2]);

	test_nd_packet_accept(ra, sizeof(ra));
}

/* RFC 4861 section 6.3.4: an entry is created in the Default Router List only
 * when the Router Lifetime is not zero, and a zero lifetime removes the entry.
 */
ZTEST(net_ipv6, test_ra_zero_router_lifetime)
{
	struct net_if *iface = TEST_NET_IF;
	struct net_in6_addr router_addr;
	struct net_if_router *router;

	for (int i = 0; i < 4; i++) {
		recv_ra_from(&router_addr, 1U, 0U);
		zexpect_is_null(net_if_ipv6_router_lookup(iface, &router_addr),
				"Router added by RA %d with zero lifetime", i);
	}

	recv_ra_from(&router_addr, 1U, 1800U);
	router = net_if_ipv6_router_lookup(iface, &router_addr);
	zexpect_not_null(router, "Router not added");
	if (router != NULL) {
		zexpect_true(router->is_default, "Not a default router");
	}

	recv_ra_from(&router_addr, 1U, 0U);
	zexpect_is_null(net_if_ipv6_router_lookup(iface, &router_addr), "Router not removed");

	(void)net_ipv6_nbr_rm(iface, &router_addr);
}

/* Routers that are not default routers leave the room in the router list for
 * the ones that are.
 */
ZTEST(net_ipv6, test_ra_zero_router_lifetime_no_room)
{
	struct net_if *iface = TEST_NET_IF;
	struct net_in6_addr router_addr;
	struct net_if_router *router;

	for (uint8_t id = 1U; id <= CONFIG_NET_MAX_ROUTERS; id++) {
		recv_ra_from(&router_addr, id, 0U);
		(void)net_ipv6_nbr_rm(iface, &router_addr);
	}

	recv_ra_from(&router_addr, CONFIG_NET_MAX_ROUTERS + 1U, 1800U);
	zexpect_not_null(net_if_ipv6_router_lookup(iface, &router_addr),
			 "No room for the default router");
	(void)net_ipv6_nbr_rm(iface, &router_addr);

	for (uint8_t id = 1U; id <= CONFIG_NET_MAX_ROUTERS + 1U; id++) {
		net_ipv6_addr_create(&router_addr, 0xfe80, 0, 0, 0, 0, 0, 5, id);
		router = net_if_ipv6_router_lookup(iface, &router_addr);
		if (router != NULL) {
			(void)net_if_ipv6_router_rm(router);
		}
	}
}

/* Solicited NA carrying only the fixed header, RFC 4861 section 7.1.2 minimum
 * length. The Target Link-Layer Address option may be omitted when replying to
 * a unicast NS (section 4.4).
 */
static const unsigned char icmpv6_na_no_options[] = {
/* IPv6 header starts here */
	0x60, 0x00, 0x00, 0x00, 0x00, 0x18, 0x3a, 0xff,
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
/* ICMPv6 NA header starts here, solicited flag set */
	0x88, 0x00, 0xae, 0x7c, 0x40, 0x00, 0x00, 0x00,
/* Target Address */
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
};

ZTEST(net_ipv6, test_na_no_options)
{
	struct net_nbr *nbr;

	add_neighbor();

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &peer_addr);
	zassert_not_null(nbr, "Neighbor %s not found in cache\n", net_sprint_ipv6_addr(&peer_addr));

	net_ipv6_nbr_data(nbr)->state = NET_IPV6_NBR_STATE_STALE;

	test_nd_packet_accept(icmpv6_na_no_options, sizeof(icmpv6_na_no_options));

	zassert_equal(net_ipv6_nbr_data(nbr)->state, NET_IPV6_NBR_STATE_REACHABLE,
		      "Solicited NA without options did not confirm reachability");

	rm_neighbor();
}

/* A malicious Router Advertisement can carry a tiny Reachable Time. Verify the
 * randomized reachable time never rounds down to 0, which would trip the
 * "Zero reachable timeout!" assert / break the ND reachable timer.
 */
ZTEST(net_ipv6, test_calc_reachable_time_never_zero)
{
	struct net_if *iface = TEST_NET_IF;
	struct net_if_ipv6 *ipv6;
	uint32_t saved;

	zassert_not_null(iface, "No test interface");
	zassert_not_null(iface->config.ip.ipv6, "No IPv6 config on interface");
	ipv6 = iface->config.ip.ipv6;
	saved = ipv6->base_reachable_time;

	/* base 0 falls back to the default, which is non-zero. */
	ipv6->base_reachable_time = 0U;
	zassert_not_equal(net_if_ipv6_calc_reachable_time(ipv6), 0U,
			  "Reachable time is 0 for base 0");

	/* Small base values must never round down to 0. Loop to exercise the
	 * random path.
	 */
	for (uint32_t base = 1U; base <= 4U; base++) {
		ipv6->base_reachable_time = base;

		for (int i = 0; i < 16; i++) {
			uint32_t reachable = net_if_ipv6_calc_reachable_time(ipv6);

			zassert_not_equal(reachable, 0U,
					  "Reachable time is 0 for base %u", base);
			zassert_true(reachable <= 3U * base,
				     "Reachable time %u out of range for base %u",
				     reachable, base);
		}
	}

	/* The largest allowed base must not overflow into a small value. */
	ipv6->base_reachable_time = NET_IPV6_MAX_REACHABLE_TIME;
	for (int i = 0; i < 16; i++) {
		uint32_t reachable = net_if_ipv6_calc_reachable_time(ipv6);

		zassert_true(reachable >= NET_IPV6_MAX_REACHABLE_TIME / 2U,
			     "Reachable time %u too small at max base", reachable);
	}

	ipv6->base_reachable_time = saved;
}

/* The public setter must clamp out-of-range values so that later reachable time
 * randomization cannot overflow.
 */
ZTEST(net_ipv6, test_set_base_reachable_time_clamp)
{
	struct net_if *iface = TEST_NET_IF;
	uint32_t saved;

	zassert_not_null(iface, "No test interface");
	zassert_not_null(iface->config.ip.ipv6, "No IPv6 config on interface");
	saved = net_if_ipv6_get_base_reachable_time(iface);

	/* In-range values are stored unchanged. */
	net_if_ipv6_set_base_reachable_time(iface, 5000U);
	zassert_equal(net_if_ipv6_get_base_reachable_time(iface), 5000U,
		      "In-range base reachable time not stored");

	net_if_ipv6_set_base_reachable_time(iface, NET_IPV6_MAX_REACHABLE_TIME);
	zassert_equal(net_if_ipv6_get_base_reachable_time(iface),
		      NET_IPV6_MAX_REACHABLE_TIME,
		      "Base reachable time at limit not stored");

	/* Values above the limit are clamped. */
	net_if_ipv6_set_base_reachable_time(iface, UINT32_MAX);
	zassert_equal(net_if_ipv6_get_base_reachable_time(iface),
		      NET_IPV6_MAX_REACHABLE_TIME,
		      "Base reachable time not clamped");

	net_if_ipv6_set_base_reachable_time(iface, saved);
}


/* Records the destination ports of the IPv6 UDP packets the stack sends,
 * in transmission order, so a test can assert FIFO delivery.
 */
struct test_tx_ports {
	uint16_t ports[CONFIG_NET_IPV6_ND_PENDING_MAX + 4];
	int count;
};

/* On the TX path the first fragment holds the link-layer header, so the L3/L4
 * headers must be located past it with the packet cursor, the same way
 * get_icmp_hdr() does for ICMPv6.
 */
static struct net_ipv6_hdr *get_ipv6_hdr(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv6_access, struct net_ipv6_hdr);
	struct net_buf *bak = pkt->buffer;
	struct net_pkt_cursor backup;
	struct net_ipv6_hdr *hdr;

	pkt->buffer = bak->frags;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	hdr = (struct net_ipv6_hdr *)net_pkt_get_data(pkt, &ipv6_access);

	pkt->buffer = bak;
	net_pkt_cursor_restore(pkt, &backup);

	return hdr;
}

static struct net_udp_hdr *get_udp_hdr(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(udp_access, struct net_udp_hdr);
	struct net_buf *bak = pkt->buffer;
	struct net_pkt_cursor backup;
	struct net_udp_hdr *hdr;

	pkt->buffer = bak->frags;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	if (net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt) +
			 net_pkt_ipv6_ext_len(pkt))) {
		hdr = NULL;
		goto out;
	}

	hdr = (struct net_udp_hdr *)net_pkt_get_data(pkt, &udp_access);

out:
	pkt->buffer = bak;
	net_pkt_cursor_restore(pkt, &backup);

	return hdr;
}

static bool record_udp_dst_port(struct net_pkt *pkt, void *user_data)
{
	struct test_tx_ports *ctx = user_data;
	struct net_ipv6_hdr *ipv6 = get_ipv6_hdr(pkt);

	/* The neighbor solicitation is ICMPv6, not UDP: record only the
	 * data packets.
	 */
	if (ipv6 != NULL && ipv6->nexthdr == NET_IPPROTO_UDP) {
		struct net_udp_hdr *udp = get_udp_hdr(pkt);

		zassert_not_null(udp, "UDP header missing");
		zassert_true(ctx->count < (int)ARRAY_SIZE(ctx->ports),
			     "Too many packets sent");
		ctx->ports[ctx->count++] = net_ntohs(udp->dst_port);
	}

	/* Consume every frame: the test only reads the recorded ports. */
	return true;
}

/* A neighbour that never answers must not pin the whole TX packet pool:
 * at most CONFIG_NET_IPV6_ND_PENDING_MAX packets stay queued for it, the
 * latest ones are the ones kept, and they are delivered oldest-first.
 */
ZTEST(net_ipv6, test_pending_queue_bounded)
{
	static struct test_tx_ports ctx;
	static struct test_tx_handler handler = {
		.fn = record_udp_dst_port,
		.user_data = &ctx,
	};
	static const uint8_t mac[] = { 0x00, 0x60, 0x97, 0x07, 0x69, 0xea };
	struct tx_pool_snapshot before;
	struct net_linkaddr lladdr;
	struct net_nbr *nbr;
	const int max = CONFIG_NET_IPV6_ND_PENDING_MAX;

	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	k_sleep(K_MSEC(WAIT_TIME));

	tx_pool_snapshot(&before);
	memset(&ctx, 0, sizeof(ctx));
	tx_handler = &handler;

	/* Flood the unresolved neighbour. The first packet triggers the NS,
	 * the rest are queued; once the queue is full the oldest ones are
	 * dropped, keeping the latest max.
	 */
	for (int i = 0; i < max + 4; i++) {
		zassert_equal(send_msg_port(&my_addr, &test_router_addr,
					    MY_PORT, PEER_PORT + i),
			      0, "Packet %d was dropped", i);
	}

	nbr = net_ipv6_nbr_lookup(TEST_NET_IF, &test_router_addr);
	zassert_not_null(nbr, "Neighbor not found.");

	zassert_equal(net_ipv6_nbr_data(nbr)->pending_count, max,
		      "Pending queue holds %d packets, expected %d",
		      net_ipv6_nbr_data(nbr)->pending_count, max);

	/* Resolve the neighbour: the reply timer then sends the queued
	 * packets in FIFO order.
	 */
	zassert_ok(net_linkaddr_set(&lladdr, mac, sizeof(mac)));
	nbr = net_ipv6_nbr_add(TEST_NET_IF, &test_router_addr, &lladdr, false,
			       NET_IPV6_NBR_STATE_STALE);
	zassert_not_null(nbr, "Neighbor not found.");
	zassert_not_equal(nbr->idx, NET_NBR_LLADDR_UNKNOWN,
			  "Link address not set");

	zassert_true(wait_for_pending_queue_empty(nbr, 2 * WAIT_TIME_LONG),
		     "Pending queue not drained");
	zassert_equal(net_ipv6_nbr_data(nbr)->pending_count, 0,
		      "Pending counter not zero after drain");

	/* Only the latest max packets survive, delivered oldest-first. */
	zassert_equal(ctx.count, max, "Sent %d packets, expected %d",
		      ctx.count, max);
	for (int i = 0; i < max; i++) {
		zassert_equal(ctx.ports[i], PEER_PORT + 4 + i,
			      "Packet %d has wrong port %d", i, ctx.ports[i]);
	}

	tx_handler = NULL;
	(void)net_ipv6_nbr_rm(TEST_NET_IF, &test_router_addr);
	assert_tx_pool_restored(&before);
}

struct nbr_add_lock_ctx {
	struct net_if *iface;
	const struct net_in6_addr *addr;
	struct net_nbr *nbr;
	struct k_sem started;
};

static void nbr_add_lock_worker(void *p1, void *p2, void *p3)
{
	struct nbr_add_lock_ctx *ctx = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&ctx->started);
	ctx->nbr =
		net_ipv6_nbr_add(ctx->iface, ctx->addr, NULL, true, NET_IPV6_NBR_STATE_INCOMPLETE);
}

static K_THREAD_STACK_DEFINE(nbr_add_lock_stack, 2048);

/* Removing a tentative IPv6 address takes net_if_lock() before nbr_lock
 * (via remove_ipv6_ifaddr() -> net_ipv6_nbr_rm()). Adding an incomplete
 * neighbor must not hold nbr_lock when sending its NS (which takes
 * net_if_lock()), or the two paths AB-BA deadlock.
 */
ZTEST(net_ipv6, test_nbr_add_ifaddr_rm_lock_order)
{
	struct net_in6_addr tent_addr = {
		{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x99}}};
	struct net_if *iface = TEST_NET_IF;
	struct nbr_add_lock_ctx ctx = {
		.iface = iface,
		.addr = &test_router_addr,
	};
	struct net_if_addr *ifaddr;
	struct k_thread worker;
	k_tid_t tid;

	k_sem_init(&ctx.started, 0, 1);

	(void)net_ipv6_nbr_rm(iface, &test_router_addr);

	/* Wait for a preferred link-local address so NS source selection
	 * succeeds and reaches net_if_lock().
	 */
	for (size_t i = 0U; i < 100U; i++) {
		if (net_if_ipv6_get_ll(iface, NET_ADDR_PREFERRED) != NULL) {
			break;
		}

		k_sleep(K_MSEC(20));
	}

	zassert_not_null(net_if_ipv6_get_ll(iface, NET_ADDR_PREFERRED),
			 "No preferred link-local address");

	ifaddr = net_if_ipv6_addr_add(iface, &tent_addr, NET_ADDR_AUTOCONF, 0);
	zassert_not_null(ifaddr, "Failed to add tentative address");
	zassert_equal(ifaddr->addr_state, NET_ADDR_TENTATIVE, "Address is not tentative");

	/* Hold net_if_lock() like iface_ipv6_stop() does while a concurrent
	 * thread adds an incomplete neighbor and sends an NS.
	 */
	net_if_lock(iface);

	tid = k_thread_create(&worker, nbr_add_lock_stack,
			      K_THREAD_STACK_SIZEOF(nbr_add_lock_stack), nbr_add_lock_worker, &ctx,
			      NULL, NULL, K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&ctx.started, K_SECONDS(1)), "Worker did not start");

	/* Give the worker time to enter net_ipv6_nbr_add() and block on
	 * net_if_lock() inside net_ipv6_send_ns().
	 */
	k_sleep(K_MSEC(50));

	zassert_true(net_if_ipv6_addr_rm(iface, &tent_addr), "Failed to remove tentative address");

	net_if_unlock(iface);

	zassert_ok(k_thread_join(tid, K_SECONDS(2)), "Worker thread deadlocked");
	zassert_not_null(ctx.nbr, "Neighbor was not added");

	(void)net_ipv6_nbr_rm(iface, &test_router_addr);
}

ZTEST_SUITE(net_ipv6, NULL, ipv6_setup, ipv6_before, NULL, ipv6_teardown);
