/* main.c - Application main entry point */

/*
 * Copyright (c) 2019 Intel Corporation
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_ICMPV4_LOG_LEVEL);

#include <errno.h>
#include <zephyr/types.h>
#include <stddef.h>
#include <string.h>
#include <zephyr/sys/printk.h>
#include <zephyr/linker/sections.h>

#include <zephyr/tc_util.h>

#include <zephyr/net_buf.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/icmp.h>

#include "net_private.h"
#include "icmpv4.h"
#include "ipv4.h"

#include <zephyr/ztest.h>

static const unsigned char icmpv4_echo_req[] = {
	/* IPv4 Header */
	0x45, 0x00, 0x00, 0x54, 0xea, 0x8c, 0x40, 0x00,
	0x40, 0x01, 0xcc, 0x18, 0xc0, 0x00, 0x02, 0x02,
	0xc0, 0x00, 0x02, 0x01,
	/* ICMP Header (Echo Request) */
	0x08, 0x00, 0xe3, 0x7c,
	0x10, 0x63, 0x00, 0x01,
	/* Payload */
	0xb8, 0xa4, 0x8c, 0x5d, 0x00, 0x00, 0x00, 0x00,
	0xfc, 0x49, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
	0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
	0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
	0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
	0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37 };

static const unsigned char icmpv4_echo_rep[] = {
	/* IPv4 Header */
	0x45, 0x00, 0x00, 0x20, 0x75, 0xac, 0x00, 0x00,
	0x40, 0x01, 0x81, 0x2d, 0xc0, 0x00, 0x02, 0x02,
	0xc0, 0x00, 0x02, 0x01,
	/* ICMP Header (Echo Reply)*/
	0x00, 0x00, 0x91, 0x12,
	0x16, 0x50, 0x00, 0x00, 0x01, 0xfd, 0x56, 0xa0 };

static const unsigned char icmpv4_echo_req_opt[] = {
	/* IPv4 Header */
	0x4e, 0x00, 0x00, 0x78, 0xe1, 0x4b, 0x40, 0x00,
	0x40, 0x01, 0x9a, 0x83, 0xc0, 0x00, 0x02, 0x02,
	0xc0, 0x00, 0x02, 0x01,
	/* IPv4 Header Options (Timestamp) */
	0x44, 0x24, 0x0d, 0x01, 0xc0, 0x00, 0x02, 0x02,
	0x02, 0x4d, 0x1c, 0x3d, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00,
	/* ICMP Header (Echo Request) */
	0x08, 0x00, 0x35, 0xbf,
	0x5d, 0xe7, 0x00, 0x01,
	0xcf, 0xe7, 0x8d, 0x5d, 0x00, 0x00, 0x00, 0x00,
	/* Payload */
	0x3a, 0x40, 0x0e, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
	0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
	0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
	0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
	0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37 };

static const unsigned char icmpv4_echo_req_opt_bad[] = {
	/* IPv4 Header */
	0x46, 0x00, 0x00, 0xa0, 0xf8, 0x6c, 0x00, 0x00,
	0x64, 0x01, 0x56, 0xa8, 0xc0, 0x00, 0x02, 0x02,
	0xc0, 0x00, 0x02, 0x01,

	/* IPv4 Header Options (Wrong length) */
	0x41, 0x03, 0x41, 0x41,

	/* ICMP Header (Echo Request) */
	0x08, 0x00, 0x06, 0xb8, 0x30, 0x31, 0x32, 0x07,
	/* Payload */
	0x80, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
	0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x00 };

/* Destination Unreachable with a non-zero TOS, an ICMP error message */
static const unsigned char icmpv4_dst_unreach[] = {
	/* IPv4 Header, TOS 0x20 */
	0x45, 0x20, 0x00, 0x38, 0x12, 0x34, 0x00, 0x00,
	0x40, 0x01, 0x00, 0x00, 0xc0, 0x00, 0x02, 0x02,
	0xc0, 0x00, 0x02, 0x01,
	/* ICMP Header (Destination Unreachable, Port Unreachable) */
	0x03, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	/* Quoted IPv4 Header and UDP Header */
	0x45, 0x00, 0x00, 0x24, 0x56, 0x78, 0x00, 0x00,
	0x40, 0x11, 0x00, 0x00, 0xc0, 0x00, 0x02, 0x01,
	0xc0, 0x00, 0x02, 0x02,
	0x13, 0x88, 0x13, 0x89, 0x00, 0x10, 0x00, 0x00 };

/* Same as above, with IPv4 header options */
static const unsigned char icmpv4_dst_unreach_opt[] = {
	/* IPv4 Header, TOS 0x20 */
	0x46, 0x20, 0x00, 0x3c, 0x12, 0x35, 0x00, 0x00,
	0x40, 0x01, 0x00, 0x00, 0xc0, 0x00, 0x02, 0x02,
	0xc0, 0x00, 0x02, 0x01,
	/* IPv4 Header Options (NOP) */
	0x01, 0x01, 0x01, 0x01,
	/* ICMP Header (Destination Unreachable, Port Unreachable) */
	0x03, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	/* Quoted IPv4 Header and UDP Header */
	0x45, 0x00, 0x00, 0x24, 0x56, 0x79, 0x00, 0x00,
	0x40, 0x11, 0x00, 0x00, 0xc0, 0x00, 0x02, 0x01,
	0xc0, 0x00, 0x02, 0x02,
	0x13, 0x88, 0x13, 0x89, 0x00, 0x10, 0x00, 0x00 };

/* ICMP datagram that ends after the IPv4 header options */
static const unsigned char icmpv4_no_icmp_hdr[] = {
	/* IPv4 Header, TOS 0x20 */
	0x46, 0x20, 0x00, 0x18, 0x12, 0x36, 0x00, 0x00,
	0x40, 0x01, 0x00, 0x00, 0xc0, 0x00, 0x02, 0x02,
	0xc0, 0x00, 0x02, 0x01,
	/* IPv4 Header Options (NOP) */
	0x01, 0x01, 0x01, 0x01 };

/* UDP datagram, the addresses and the fragment offset are set per test */
static const unsigned char udp_dgram[] = {
	/* IPv4 Header */
	0x45, 0x00, 0x00, 0x1c, 0x12, 0x40, 0x00, 0x00,
	0x40, 0x11, 0x00, 0x00, 0xc0, 0x00, 0x02, 0x02,
	0xc0, 0x00, 0x02, 0x01,
	/* UDP Header */
	0x13, 0x88, 0x13, 0x89, 0x00, 0x08, 0x00, 0x00 };

#define TEST_ICMPV4_UNKNOWN  0
#define TEST_ICMPV4_ECHO_REQ  1
#define TEST_ICMPV4_ECHO_REQ_OPTS 2
#define TEST_ICMPV4_ERROR 3

static uint8_t current = TEST_ICMPV4_UNKNOWN;
static struct net_in_addr my_addr  = { { { 192, 0, 2, 1 } } };
static struct net_if *net_iface;
static K_SEM_DEFINE(error_sent, 0, 1);
static K_SEM_DEFINE(error_looped, 0, 1);
static uint8_t error_type;
static uint8_t error_quote[NET_IPV4H_LEN + NET_IPV4_HDR_OPTNS_MAX_LEN + 32];
static size_t error_quote_len;

static enum net_verdict handle_reply_msg(struct net_icmp_ctx *ctx,
					 struct net_pkt *pkt,
					 struct net_icmp_ip_hdr *hdr,
					 struct net_icmp_hdr *icmp_hdr,
					 void *user_data)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(hdr);
	ARG_UNUSED(icmp_hdr);
	ARG_UNUSED(user_data);

	if (net_pkt_get_len(pkt) != sizeof(icmpv4_echo_rep)) {
		return NET_DROP;
	}

	return NET_OK;
}

static enum net_verdict handle_looped_error(struct net_icmp_ctx *ctx,
					    struct net_pkt *pkt,
					    struct net_icmp_ip_hdr *hdr,
					    struct net_icmp_hdr *icmp_hdr,
					    void *user_data)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(pkt);
	ARG_UNUSED(hdr);
	ARG_UNUSED(icmp_hdr);
	ARG_UNUSED(user_data);

	k_sem_give(&error_looped);

	return NET_OK;
}

struct net_icmpv4_context {
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

static int net_icmpv4_dev_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static uint8_t *net_icmpv4_get_mac(const struct device *dev)
{
	struct net_icmpv4_context *context = dev->data;

	if (context->mac_addr[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		context->mac_addr[0] = 0x00;
		context->mac_addr[1] = 0x00;
		context->mac_addr[2] = 0x5E;
		context->mac_addr[3] = 0x00;
		context->mac_addr[4] = 0x53;
		context->mac_addr[5] = 0x01;
	}

	return context->mac_addr;
}

static void net_icmpv4_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_icmpv4_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, 6, NET_LINK_ETHERNET);
}

static int verify_echo_reply(struct net_pkt *pkt)
{
	struct net_icmp_hdr icmp_hdr;
	uint8_t buf[60];
	int ret;
	uint8_t payload_len;

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	ret = net_pkt_skip(pkt, NET_IPV4H_LEN);
	if (ret != 0) {
		zassert_true(false, "echo_reply skip failed");
	}

	/* EchoReply Code and Type is 0 */
	ret = net_pkt_read(pkt, &icmp_hdr, sizeof(struct net_icmp_hdr));
	if (ret != 0) {
		zassert_true(false, "echo_reply read failed");
	}

	if (icmp_hdr.code != 0 || icmp_hdr.type != 0) {
		zassert_true(false, "echo_reply invalid type or code");
	}

	/* Calculate payload length */
	payload_len = sizeof(icmpv4_echo_req) -
		      NET_IPV4H_LEN - NET_ICMPH_LEN;
	if (payload_len != net_pkt_remaining_data(pkt)) {
		zassert_true(false, "echo_reply invalid payload len");
	}

	ret = net_pkt_read(pkt, buf, payload_len);
	if (ret != 0) {
		zassert_true(false, "echo_reply read payload failed");
	}

	/* Compare the payload */
	if (memcmp(buf, icmpv4_echo_req + NET_IPV4H_LEN + NET_ICMPH_LEN,
		   payload_len)) {
		zassert_true(false, "echo_reply invalid payload");
	}

	/* Options length should be zero */
	if (net_pkt_ipv4_opts_len(pkt)) {
		zassert_true(false, "echo_reply invalid opts len");
	}

	return 0;
}

static int verify_echo_reply_with_opts(struct net_pkt *pkt)
{
	struct net_icmp_hdr icmp_hdr;
	uint8_t buf[60];
	int ret;
	uint8_t vhl;
	uint8_t opts_len;
	uint8_t payload_len;

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	ret = net_pkt_read_u8(pkt, &vhl);
	if (ret != 0) {
		zassert_true(false, "echo_reply_opts read failed");
	}

	vhl = (vhl & NET_IPV4_IHL_MASK) * 4U;
	opts_len = vhl - sizeof(struct net_ipv4_hdr);
	if (opts_len == 0) {
		zassert_true(false, "echo_reply_opts wrong opts len");
	}

	ret = net_pkt_skip(pkt, NET_IPV4H_LEN - 1U + opts_len);
	if (ret != 0) {
		zassert_true(false, "echo_reply_opts skip failed");
	}

	/* EchoReply Code and Type is 0 */
	ret = net_pkt_read(pkt, &icmp_hdr, sizeof(struct net_icmp_hdr));
	if (ret != 0) {
		zassert_true(false, "echo_reply_opts read failed");
	}

	if (icmp_hdr.code != 0 || icmp_hdr.type != 0) {
		zassert_true(false, "echo_reply_opts wrong code and type");
	}

	/* Calculate payload length */
	payload_len = sizeof(icmpv4_echo_req_opt) -
		      NET_IPV4H_LEN - NET_ICMPH_LEN - opts_len;
	if (payload_len != net_pkt_remaining_data(pkt)) {
		zassert_true(false, "echo_reply_opts invalid payload len");
	}

	ret = net_pkt_read(pkt, buf, payload_len);
	if (ret != 0) {
		zassert_true(false, "echo_reply_opts read payload failed");
	}

	/* Compare the payload */
	if (memcmp(buf, icmpv4_echo_req_opt +
		   NET_IPV4H_LEN + NET_ICMPH_LEN + opts_len,
		   payload_len)) {
		zassert_true(false, "echo_reply_opts invalid payload");
	}

	/* Options length should not be zero */
	if (net_pkt_ipv4_opts_len(pkt) != opts_len) {
		zassert_true(false, "echo_reply_opts wrong opts len");
	}

	return 0;
}

static int tester_send(const struct device *dev, struct net_pkt *pkt)
{
	if (current == TEST_ICMPV4_ECHO_REQ) {
		return verify_echo_reply(pkt);
	} else if (current == TEST_ICMPV4_ECHO_REQ_OPTS) {
		return verify_echo_reply_with_opts(pkt);
	} else if (current == TEST_ICMPV4_ERROR) {
		size_t skip;

		net_pkt_set_overwrite(pkt, true);
		net_pkt_cursor_init(pkt);

		if (net_pkt_skip(pkt, NET_IPV4H_LEN) != 0 ||
		    net_pkt_read_u8(pkt, &error_type) != 0) {
			return -EINVAL;
		}

		/* The rest of the ICMP header precedes the quoted datagram */
		skip = sizeof(struct net_icmp_hdr) - 1U + NET_ICMPV4_UNUSED_LEN;
		error_quote_len = net_pkt_remaining_data(pkt) - skip;
		if (error_quote_len > sizeof(error_quote) ||
		    net_pkt_skip(pkt, skip) != 0 ||
		    net_pkt_read(pkt, error_quote, error_quote_len) != 0) {
			return -EINVAL;
		}

		k_sem_give(&error_sent);

		return 0;
	}

	return -EINVAL;
}

struct net_icmpv4_context net_icmpv4_context_data;

static DEVICE_API(dummy, net_icmpv4_if_api) = {
	.iface_api.init = net_icmpv4_iface_init,
	.send = tester_send,
};

NET_DEVICE_INIT(net_icmpv4_test, "net_icmpv4_test",
		net_icmpv4_dev_init, NULL,
		&net_icmpv4_context_data, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		&net_icmpv4_if_api, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);

static struct net_pkt *prepare_echo_request(struct net_if *iface)
{
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(icmpv4_echo_req),
					NET_AF_INET, NET_IPPROTO_ICMP, K_FOREVER);
	if (!pkt) {
		return NULL;
	}

	if (net_pkt_write(pkt, icmpv4_echo_req, sizeof(icmpv4_echo_req))) {
		goto fail;
	}

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	return pkt;

fail:
	net_pkt_unref(pkt);

	return NULL;
}

static struct net_pkt *prepare_echo_reply(struct net_if *iface)
{
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(icmpv4_echo_rep),
					NET_AF_INET, NET_IPPROTO_ICMP, K_FOREVER);
	if (!pkt) {
		return NULL;
	}

	if (net_pkt_write(pkt, icmpv4_echo_rep, sizeof(icmpv4_echo_rep))) {
		goto fail;
	}

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	return pkt;

fail:
	net_pkt_unref(pkt);

	return NULL;
}

static struct net_pkt *prepare_echo_request_with_options(struct net_if *iface)
{
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(icmpv4_echo_req_opt),
					NET_AF_INET, NET_IPPROTO_ICMP, K_FOREVER);
	if (!pkt) {
		return NULL;
	}

	if (net_pkt_write(pkt, icmpv4_echo_req_opt,
			  sizeof(icmpv4_echo_req_opt))) {
		goto fail;
	}

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	return pkt;

fail:
	net_pkt_unref(pkt);

	return NULL;
}

static struct net_pkt *prepare_echo_request_with_bad_options(
							struct net_if *iface)
{
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(icmpv4_echo_req_opt_bad),
					NET_AF_INET, NET_IPPROTO_ICMP, K_FOREVER);
	if (!pkt) {
		return NULL;
	}

	if (net_pkt_write(pkt, icmpv4_echo_req_opt_bad,
			  sizeof(icmpv4_echo_req_opt_bad))) {
		goto fail;
	}

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	return pkt;

fail:
	net_pkt_unref(pkt);

	return NULL;
}

static void *icmpv4_setup(void)
{
	struct net_in_addr netmask = { { { 255, 255, 255, 0 } } };
	struct net_if_addr *ifaddr;

	net_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	if (!net_iface) {
		zassert_true(false, "Interface not available");
	}

	ifaddr = net_if_ipv4_addr_add(net_iface, &my_addr, NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		zassert_true(false, "Failed to add address");
	}

	/* The tests use 192.0.2.255 as the subnet broadcast address */
	zassert_true(net_if_ipv4_set_netmask_by_addr(net_iface, &my_addr, &netmask),
		     "Failed to set netmask");

	return NULL;
}

static void icmpv4_teardown(void *dummy)
{
	ARG_UNUSED(dummy);

	net_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));

	net_if_ipv4_addr_rm(net_iface, &my_addr);
}

static void icmpv4_send_echo_req(void)
{
	struct net_pkt *pkt;

	current = TEST_ICMPV4_ECHO_REQ;

	pkt = prepare_echo_request(net_iface);
	if (!pkt) {
		zassert_true(false, "EchoRequest packet prep failed");
	}

	if (net_ipv4_input(pkt)) {
		net_pkt_unref(pkt);
		zassert_true(false, "Failed to send");
	}
}

static void icmpv4_send_echo_rep(void)
{
	static struct net_icmp_ctx ctx;
	struct net_pkt *pkt;
	int ret;

	ret = net_icmp_init_ctx(&ctx, NET_AF_INET, NET_ICMPV4_ECHO_REPLY,
				0, handle_reply_msg);
	zassert_equal(ret, 0, "Cannot register %s handler (%d)",
		      STRINGIFY(NET_ICMPV4_ECHO_REPLY), ret);

	pkt = prepare_echo_reply(net_iface);
	if (!pkt) {
		zassert_true(false, "EchoReply packet prep failed");
	}

	if (net_ipv4_input(pkt)) {
		net_pkt_unref(pkt);
		zassert_true(false, "Failed to send");
	}

	ret = net_icmp_cleanup_ctx(&ctx);
	zassert_equal(ret, 0, "Cannot unregister handler (%d)", ret);
}

ZTEST(net_icmpv4, test_icmpv4_send_echo_req_opt)
{
	struct net_pkt *pkt;

	current = TEST_ICMPV4_ECHO_REQ_OPTS;

	pkt = prepare_echo_request_with_options(net_iface);
	if (!pkt) {
		zassert_true(false, "EchoRequest with opts packet prep failed");
	}

	if (net_ipv4_input(pkt)) {
		net_pkt_unref(pkt);
		zassert_true(false, "Failed to send");
	}
}

ZTEST(net_icmpv4, test_send_echo_req_bad_opt)
{
	struct net_pkt *pkt;

	pkt = prepare_echo_request_with_bad_options(net_iface);
	if (!pkt) {
		zassert_true(false,
			     "EchoRequest with bad opts packet prep failed");
	}

	if (net_ipv4_input(pkt)) {
		net_pkt_unref(pkt);
	}
}

ZTEST(net_icmpv4, test_icmpv4_send_echo)
{
	icmpv4_send_echo_req();
	icmpv4_send_echo_rep();
}

static int send_error_for_ll(const unsigned char *data, size_t len,
			     const uint8_t *ll_dst)
{
	struct net_pkt *pkt;
	int ret;

	current = TEST_ICMPV4_ERROR;
	k_sem_reset(&error_sent);

	pkt = net_pkt_alloc_with_buffer(net_iface, len, NET_AF_INET,
					NET_IPPROTO_ICMP, K_FOREVER);
	zassert_not_null(pkt, "Packet alloc failed");

	zassert_equal(net_pkt_write(pkt, data, len), 0, "Packet write failed");

	if (ll_dst != NULL) {
		zassert_equal(net_linkaddr_create(net_pkt_lladdr_dst(pkt), ll_dst,
						  sizeof(struct net_eth_addr),
						  NET_LINK_ETHERNET),
			      0, "Link address set failed");
	}

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	ret = net_icmpv4_send_error(pkt, NET_ICMPV4_DST_UNREACH,
				    NET_ICMPV4_DST_UNREACH_NO_PROTO);

	net_pkt_unref(pkt);

	return ret;
}

static int send_error_for(const unsigned char *data, size_t len)
{
	return send_error_for_ll(data, len, NULL);
}

static void check_error_for_udp(const char *what, const uint8_t *src,
				const uint8_t *dst, uint16_t offset,
				const uint8_t *ll_dst, bool sent)
{
	unsigned char data[sizeof(udp_dgram)];
	struct net_ipv4_hdr *hdr = (struct net_ipv4_hdr *)data;
	int ret;

	memcpy(data, udp_dgram, sizeof(data));
	memcpy(hdr->src, src, sizeof(hdr->src));
	memcpy(hdr->dst, dst, sizeof(hdr->dst));
	sys_put_be16(offset, hdr->offset);

	ret = send_error_for_ll(data, sizeof(data), ll_dst);

	if (sent) {
		zexpect_equal(ret, 0, "Error not accepted for %s (%d)", what, ret);
		zexpect_equal(k_sem_take(&error_sent, K_MSEC(100)), 0,
			      "Error not sent for %s", what);
	} else {
		zexpect_equal(ret, -EINVAL, "Error accepted for %s (%d)", what, ret);
		zexpect_not_equal(k_sem_take(&error_sent, K_MSEC(100)), 0,
				  "Error sent for %s", what);
	}
}

ZTEST(net_icmpv4, test_no_error_for_icmp_error)
{
	int ret;

	ret = send_error_for(icmpv4_dst_unreach, sizeof(icmpv4_dst_unreach));
	zexpect_equal(ret, -EINVAL, "Error accepted for ICMP error (%d)", ret);
	zexpect_not_equal(k_sem_take(&error_sent, K_MSEC(100)), 0,
			  "Error sent for ICMP error");

	ret = send_error_for(icmpv4_dst_unreach_opt,
			     sizeof(icmpv4_dst_unreach_opt));
	zexpect_equal(ret, -EINVAL, "Error accepted for ICMP error (%d)", ret);
	zexpect_not_equal(k_sem_take(&error_sent, K_MSEC(100)), 0,
			  "Error sent for ICMP error with options");
}

ZTEST(net_icmpv4, test_error_for_icmp_query)
{
	int ret;

	ret = send_error_for(icmpv4_echo_req, sizeof(icmpv4_echo_req));
	zexpect_equal(ret, 0, "Error not sent for Echo Request (%d)", ret);
	zexpect_equal(k_sem_take(&error_sent, K_MSEC(100)), 0,
		      "Error not sent for Echo Request");
	zexpect_equal(error_type, NET_ICMPV4_DST_UNREACH, "Wrong error type %u",
		      error_type);

	ret = send_error_for(icmpv4_echo_req_opt, sizeof(icmpv4_echo_req_opt));
	zexpect_equal(ret, 0, "Error not sent for Echo Request (%d)", ret);
	zexpect_equal(k_sem_take(&error_sent, K_MSEC(100)), 0,
		      "Error not sent for Echo Request with options");
	zexpect_equal(error_type, NET_ICMPV4_DST_UNREACH, "Wrong error type %u",
		      error_type);
}

ZTEST(net_icmpv4, test_no_error_without_icmp_hdr)
{
	int ret;

	ret = send_error_for(icmpv4_no_icmp_hdr, sizeof(icmpv4_no_icmp_hdr));
	zexpect_equal(ret, -EINVAL, "Error accepted without ICMP header (%d)",
		      ret);
	zexpect_not_equal(k_sem_take(&error_sent, K_MSEC(100)), 0,
			  "Error sent without ICMP header");
}

static const uint8_t peer[] = { 192, 0, 2, 2 };
static const uint8_t me[] = { 192, 0, 2, 1 };
static const uint8_t subnet_bcast[] = { 192, 0, 2, 255 };

ZTEST(net_icmpv4, test_error_for_unicast)
{
	check_error_for_udp("unicast datagram", peer, me, 0U, NULL, true);
	check_error_for_udp("first fragment", peer, me, NET_IPV4_MORE_FRAG_MASK,
			    NULL, true);
}

ZTEST(net_icmpv4, test_no_error_for_bcast_mcast_dst)
{
	static const uint8_t bcast[] = { 255, 255, 255, 255 };
	static const uint8_t mcast[] = { 224, 0, 0, 1 };
	static const uint8_t ll_bcast[] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	static const uint8_t ll_mcast[] = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0x01 };
	static const uint8_t ll_unicast[] = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x01 };

	check_error_for_udp("broadcast destination", peer, bcast, 0U, NULL, false);
	check_error_for_udp("subnet broadcast destination", peer, subnet_bcast, 0U,
			    NULL, false);
	check_error_for_udp("multicast destination", peer, mcast, 0U, NULL, false);
	check_error_for_udp("link-layer broadcast", peer, me, 0U, ll_bcast, false);
	check_error_for_udp("link-layer multicast", peer, me, 0U, ll_mcast, false);
	check_error_for_udp("link-layer unicast", peer, me, 0U, ll_unicast, true);
}

ZTEST(net_icmpv4, test_no_error_for_non_initial_fragment)
{
	check_error_for_udp("non-initial fragment", peer, me,
			    NET_IPV4_MORE_FRAG_MASK | 1U, NULL, false);
	check_error_for_udp("last fragment", peer, me, 1U, NULL, false);
}

ZTEST(net_icmpv4, test_no_error_for_non_host_src)
{
	static const uint8_t unspecified[] = { 0, 0, 0, 0 };
	static const uint8_t loopback[] = { 127, 0, 0, 1 };
	static const uint8_t mcast[] = { 224, 0, 0, 5 };
	static const uint8_t class_e[] = { 240, 0, 0, 1 };
	static const uint8_t bcast[] = { 255, 255, 255, 255 };

	check_error_for_udp("unspecified source", unspecified, me, 0U, NULL, false);
	check_error_for_udp("loopback source", loopback, me, 0U, NULL, false);
	check_error_for_udp("multicast source", mcast, me, 0U, NULL, false);
	check_error_for_udp("class E source", class_e, me, 0U, NULL, false);
	check_error_for_udp("broadcast source", bcast, me, 0U, NULL, false);
	check_error_for_udp("subnet broadcast source", subnet_bcast, me, 0U, NULL,
			    false);
}

ZTEST(net_icmpv4, test_error_for_loopback_src_on_loopback_path)
{
	static const uint8_t loopback[] = { 127, 0, 0, 1 };
	static struct net_icmp_ctx ctx;
	unsigned char data[sizeof(udp_dgram)];
	struct net_ipv4_hdr *hdr = (struct net_ipv4_hdr *)data;
	struct net_pkt *pkt;
	int ret;

	/* The error from 192.0.2.1 to 127.0.0.1 is looped back as a packet
	 * from 127.0.0.1 to 192.0.2.1, so it reaches the ICMP handler
	 * instead of the test interface.
	 */
	ret = net_icmp_init_ctx(&ctx, NET_AF_INET, NET_ICMPV4_DST_UNREACH, 0,
				handle_looped_error);
	zassert_equal(ret, 0, "Cannot register %s handler (%d)",
		      STRINGIFY(NET_ICMPV4_DST_UNREACH), ret);

	memcpy(data, udp_dgram, sizeof(data));
	memcpy(hdr->src, loopback, sizeof(hdr->src));
	memcpy(hdr->dst, me, sizeof(hdr->dst));

	k_sem_reset(&error_looped);

	pkt = net_pkt_alloc_with_buffer(net_iface, sizeof(data), NET_AF_INET,
					NET_IPPROTO_UDP, K_FOREVER);
	zassert_not_null(pkt, "Packet alloc failed");

	zassert_equal(net_pkt_write(pkt, data, sizeof(data)), 0,
		      "Packet write failed");

	net_pkt_set_loopback(pkt, true);
	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	ret = net_icmpv4_send_error(pkt, NET_ICMPV4_DST_UNREACH,
				    NET_ICMPV4_DST_UNREACH_NO_PORT);

	net_pkt_unref(pkt);

	zexpect_equal(ret, 0, "Error not accepted for loopback source (%d)", ret);
	zexpect_equal(k_sem_take(&error_looped, K_MSEC(100)), 0,
		      "Error not sent for loopback source on loopback path");

	ret = net_icmp_cleanup_ctx(&ctx);
	zassert_equal(ret, 0, "Cannot unregister handler (%d)", ret);
}

static void check_error_quote(const char *what, const unsigned char *data,
			      size_t len, size_t quote_len)
{
	int ret;

	ret = send_error_for(data, len);
	zexpect_equal(ret, 0, "Error not accepted for %s (%d)", what, ret);
	zassert_equal(k_sem_take(&error_sent, K_MSEC(100)), 0,
		      "Error not sent for %s", what);
	zexpect_equal(error_quote_len, quote_len, "%s: quoted %zu bytes, expected %zu",
		      what, error_quote_len, quote_len);
	zexpect_mem_equal(error_quote, data, MIN(error_quote_len, quote_len),
			  "%s: quote differs from the datagram", what);
}

ZTEST(net_icmpv4, test_error_quote)
{
	/* Header with 4 bytes of options, 12 bytes of data, protocol 47 */
	static const unsigned char gre_opt[] = {
		0x46, 0x00, 0x00, 0x24, 0x12, 0x50, 0x00, 0x00,
		0x40, 0x2f, 0x00, 0x00, 0xc0, 0x00, 0x02, 0x02,
		0xc0, 0x00, 0x02, 0x01,
		0x01, 0x01, 0x01, 0x00,
		0x00, 0x00, 0x08, 0x00, 0x11, 0x22, 0x33, 0x44,
		0x55, 0x66, 0x77, 0x88 };
	/* UDP datagram that ends in the middle of the UDP header */
	static const unsigned char udp_short[] = {
		0x45, 0x00, 0x00, 0x18, 0x12, 0x51, 0x00, 0x00,
		0x40, 0x11, 0x00, 0x00, 0xc0, 0x00, 0x02, 0x02,
		0xc0, 0x00, 0x02, 0x01,
		0x13, 0x88, 0x13, 0x89 };

	check_error_quote("UDP", udp_dgram, sizeof(udp_dgram), NET_IPV4H_LEN + 8);
	check_error_quote("Echo Request with options", icmpv4_echo_req_opt,
			  sizeof(icmpv4_echo_req_opt), (0x0e * 4) + 8);
	check_error_quote("protocol 47 with options", gre_opt, sizeof(gre_opt),
			  NET_IPV4H_LEN + 4 + 8);
	check_error_quote("short UDP", udp_short, sizeof(udp_short), sizeof(udp_short));
}

ZTEST_SUITE(net_icmpv4, NULL, icmpv4_setup, NULL, NULL, icmpv4_teardown);
