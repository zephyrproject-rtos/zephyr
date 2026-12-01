/* main.c - Application main entry point */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_IPV6_ROUTE_LOG_LEVEL);

#include <zephyr/types.h>
#include <zephyr/ztest.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/sys/printk.h>
#include <zephyr/linker/sections.h>
#include <zephyr/random/random.h>

#include <zephyr/tc_util.h>

#include <zephyr/net/ethernet.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net_buf.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/virtual.h>
#include <zephyr/net/socket.h>

#define NET_LOG_ENABLED 1
#include "net_private.h"
#include "icmpv6.h"
#include "ipv6.h"
#include "nbr.h"
#include "route_ipv6.h"
#include "tcp_internal.h"

#if defined(CONFIG_NET_IPV6_ROUTE_LOG_LEVEL_DBG)
#define DBG(fmt, ...) printk(fmt, ##__VA_ARGS__)
#else
#define DBG(fmt, ...)
#endif

static struct net_context *udp_ctx;

/* Interface 1 is the default host and it has my_addr assigned to it */
static struct net_in6_addr my_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					  0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in6_addr my_addr_alt = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					      0, 0, 0, 0, 0, 0, 0, 0x2 } } };

/* Interface 2 is the secondary host for peer device with address peer_addr */
static struct net_in6_addr peer_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				    0, 0, 0, 0, 0x0b, 0x0e, 0x0e, 0x3 } } };

/* Alternate next hop address for dest_addr */
static struct net_in6_addr peer_addr_alt = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				    0, 0, 0, 0, 0x0b, 0x0e, 0x0e, 0x4 } } };

/* The dest_addr is only reachable via peer_addr */
static struct net_in6_addr dest_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					 0, 0, 0, 0, 0xd, 0xe, 0x5, 0x7 } } };
static struct net_in6_addr dest_addr_alt = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						 0, 0, 0, 0, 0xd, 0xe, 0x5, 0x8 } } };
static struct net_in6_addr forward_src_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						    0, 0, 0, 0, 0xaa, 0xbb, 0, 0x1 } } };
static struct net_in6_addr forward_nexthop = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						    0, 0, 0, 0, 0x0b, 0x0e, 0x0e, 0x5 } } };
static struct net_in6_addr forward_dest_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						     0, 0, 0, 0, 0xd, 0xe, 0x5, 0x9 } } };
static struct net_in6_addr onlink_dest_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						    0, 0, 0, 0, 0, 0, 0, 0x77 } } };
static struct net_in6_addr input_dest_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						   0, 0, 0, 0, 0xd, 0xe, 0x5, 0xa } } };
static struct net_in6_addr input_offlink_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						      0, 0, 0, 0, 0xde, 0xad, 0, 0x1 } } };

/* Extra address is assigned to ll_addr */
static struct net_in6_addr ll_addr = { { { 0xfe, 0x80, 0x43, 0xb8, 0, 0, 0, 0,
				       0, 0, 0, 0xf2, 0xaa, 0x29, 0x02,
				       0x04 } } };

static struct net_in6_addr in6addr_mcast = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					     0, 0, 0, 0, 0, 0, 0, 0x1 } } };

/* Generic address that we are using to generate some more addresses */
static struct net_in6_addr generic_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					    0, 0, 0, 0, 0xbe, 0xef, 0, 0 } } };

static struct net_if *recipient;
static struct net_if *my_iface;
static struct net_if *peer_iface;
static struct net_if *vpn_iface;

/* Tunnel address of the VPN interface (no prefix configured, so its subnet is
 * the /64), an address in that subnet, and an off-link address (for example
 * the VPN peer endpoint) that shares a longer prefix with the tunnel address
 * than with the addresses of the other interfaces.
 */
static struct net_in6_addr vpn_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0x77, 0, 0,
					   0, 0, 0, 0, 0, 0, 0, 0x20 } } };
static struct net_in6_addr vpn_peer_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0x77, 0, 0,
						0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in6_addr vpn_endpoint_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0x77, 0, 0x1,
						    0, 0, 0, 0, 0, 0, 0, 0x1 } } };

static struct net_route_entry *route_entry;

#define MAX_ROUTES CONFIG_NET_IPV6_MAX_ROUTES
static const int max_routes = MAX_ROUTES;
static struct net_route_entry *test_routes[MAX_ROUTES];
static struct net_in6_addr dest_addresses[MAX_ROUTES];

static bool test_failed;
static bool data_failure;
static bool feed_data; /* feed data back to IP stack */
static bool sent_pkt_seen;
static bool sent_forwarding;
static bool sent_chksum_done;
static struct net_if *sent_iface;
static struct net_if *sent_orig_iface;
static uint8_t sent_ipv6_hop_limit;
static const struct net_in6_addr *expected_ipv6_dst;

struct route_tx_capture {
	struct net_if *iface[2];
	bool fragmented[2];
	size_t count;
};

static struct route_tx_capture tx_capture;
static bool record_tx;

static int msg_sending;

K_SEM_DEFINE(wait_data, 0, UINT_MAX);

#define WAIT_TIME K_MSEC(250)

struct net_route_test {
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

int net_route_dev_init(const struct device *dev)
{
	return 0;
}

static uint8_t *net_route_get_mac(const struct device *dev)
{
	struct net_route_test *route = dev->data;

	if (route->mac_addr[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		route->mac_addr[0] = 0x00;
		route->mac_addr[1] = 0x00;
		route->mac_addr[2] = 0x5E;
		route->mac_addr[3] = 0x00;
		route->mac_addr[4] = 0x53;
		route->mac_addr[5] = sys_rand8_get();
	}

	memcpy(route->ll_addr.addr, route->mac_addr, sizeof(route->mac_addr));
	route->ll_addr.len = sizeof(route->mac_addr);

	return route->mac_addr;
}

static void net_route_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_route_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
}

static struct {
	uint16_t server_port;
	int syn_ack_ifindex;
	int data_ifindex;
} tcp_reply;

/* Deliver each segment to its socket even if it left on the competing interface. */
static int loopback_tcp_segment(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_if *rx_iface;
	struct net_pkt *rx;
	struct net_tcp_hdr hdr;
	int ret;

	if (net_buf_linearize(&hdr, sizeof(hdr), pkt->buffer, NET_IPV6H_LEN,
			      sizeof(hdr)) != sizeof(hdr)) {
		return -ENOBUFS;
	}

	if (hdr.src_port == tcp_reply.server_port) {
		rx_iface = peer_iface;
		if ((hdr.flags & (SYN | ACK)) == (SYN | ACK) && tcp_reply.syn_ack_ifindex == 0) {
			tcp_reply.syn_ack_ifindex = net_if_get_by_iface(iface);
		}
		if (net_pkt_get_len(pkt) > NET_IPV6H_LEN + (hdr.offset >> 4) * 4U &&
		    tcp_reply.data_ifindex == 0) {
			tcp_reply.data_ifindex = net_if_get_by_iface(iface);
		}
	} else if (hdr.dst_port == tcp_reply.server_port) {
		rx_iface = my_iface;
	} else {
		return 0;
	}

	rx = net_pkt_rx_clone(pkt, K_NO_WAIT);
	if (rx == NULL) {
		return -ENOMEM;
	}
	net_pkt_set_loopback(rx, true);
	ret = net_recv_data(rx_iface, rx);
	if (ret < 0) {
		net_pkt_unref(rx);
	}

	return ret;
}

static void capture_tx(struct net_pkt *pkt)
{
	size_t i;

	if (!record_tx || tx_capture.count >= ARRAY_SIZE(tx_capture.iface)) {
		return;
	}

	i = tx_capture.count++;
	tx_capture.iface[i] = sent_iface;
	tx_capture.fragmented[i] = NET_IPV6_HDR(pkt)->nexthdr == NET_IPV6_NEXTHDR_FRAG;
}

static int tester_send(const struct device *dev, struct net_pkt *pkt)
{
	struct net_if *iface = net_if_lookup_by_dev(dev);
	bool notify_sender = true;

	if (!pkt->frags) {
		TC_ERROR("No data to send!\n");
		return -ENODATA;
	}

	/* By default we assume that the test is ok */
	data_failure = false;
	sent_pkt_seen = true;
	sent_iface = iface;
	sent_orig_iface = net_pkt_orig_iface(pkt);
	sent_forwarding = net_pkt_forwarding(pkt);
	sent_chksum_done = net_pkt_is_chksum_done(pkt);
	sent_ipv6_hop_limit = 0U;

	if (net_pkt_family(pkt) == NET_AF_INET6 &&
	    net_pkt_get_len(pkt) >= sizeof(struct net_ipv6_hdr)) {
		sent_ipv6_hop_limit = NET_IPV6_HDR(pkt)->hop_limit;

		if (IS_ENABLED(CONFIG_NET_TCP) && tcp_reply.server_port != 0U &&
		    NET_IPV6_HDR(pkt)->nexthdr == NET_IPPROTO_TCP) {
			return loopback_tcp_segment(iface, pkt);
		}

		if (expected_ipv6_dst != NULL &&
		    !net_ipv6_addr_cmp_raw(NET_IPV6_HDR(pkt)->dst,
					   expected_ipv6_dst->s6_addr)) {
			notify_sender = false;
		}
	} else if (expected_ipv6_dst != NULL) {
		notify_sender = false;
	}

	if (feed_data) {
		DBG("Received at iface %p and feeding it into iface %p\n",
		    net_pkt_iface(pkt), recipient);

		net_pkt_ref(pkt);

		if (net_recv_data(recipient, pkt) < 0) {
			TC_ERROR("Data receive failed.");
			net_pkt_unref(pkt);
			test_failed = true;
		}

		goto out;
	}

	DBG("pkt %p to be sent len %lu\n", pkt, net_pkt_get_len(pkt));

	if (data_failure) {
		test_failed = true;
	}

	msg_sending = 0;
out:
	if (notify_sender) {
		capture_tx(pkt);
		k_sem_give(&wait_data);
	}

	return 0;
}

static void drain_wait_data(void)
{
	while (k_sem_take(&wait_data, K_NO_WAIT) == 0) {
	}
}

static void reset_send_state(void)
{
	sent_pkt_seen = false;
	sent_forwarding = false;
	sent_iface = NULL;
	sent_orig_iface = NULL;
	sent_ipv6_hop_limit = 0U;
	expected_ipv6_dst = NULL;
}

struct net_route_test net_route_data;
struct net_route_test net_route_data_peer;

static DEVICE_API(dummy, net_route_if_api) = {
	.iface_api.init = net_route_iface_init,
	.send = tester_send,
};

#define _ETH_L2_LAYER DUMMY_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(DUMMY_L2)

NET_DEVICE_INIT_INSTANCE(net_route_test, "net_route_test", host,
			 net_route_dev_init, NULL,
			 &net_route_data, NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_route_if_api, _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE, 127);

NET_DEVICE_INIT_INSTANCE(net_route_test_peer, "net_route_test_peer", peer,
			 net_route_dev_init, NULL,
			 &net_route_data_peer, NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_route_if_api, _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE, 127);

static void vpn_iface_init(struct net_if *iface)
{
	ARG_UNUSED(iface);
}

static enum virtual_interface_caps vpn_get_capabilities(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return VIRTUAL_INTERFACE_VPN;
}

static int vpn_send(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	return -ENOTSUP;
}

static DEVICE_API(virtual_interface, vpn_iface_api) = {
	.iface_api.init = vpn_iface_init,
	.get_capabilities = vpn_get_capabilities,
	.send = vpn_send,
};

/* Named to sort after the dummy interfaces, which route_setup() finds by position */
NET_VIRTUAL_INTERFACE_INIT(route_vpn_test, "route_vpn_test", NULL, NULL, NULL, NULL,
			   CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &vpn_iface_api, NET_IPV6_MTU);

static void *route_setup(void)
{
	struct net_in6_addr solicited_node;
	struct net_if_mcast_addr *maddr;
	struct net_if_addr *ifaddr;
	int i;

	my_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	peer_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY)) + 1;

	DBG("Interfaces: [%d] my %p, [%d] peer %p\n",
	    net_if_get_by_iface(my_iface), my_iface,
	    net_if_get_by_iface(peer_iface), peer_iface);

	zassert_not_null(my_iface,
			 "Interface is NULL");

	zassert_not_null(peer_iface,
			 "Interface is NULL");

	ifaddr = net_if_ipv6_addr_add(my_iface, &my_addr,
				      NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr,
			 "Cannot add IPv6 address");

	/* For testing purposes we need to set the addresses preferred */
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(my_iface, &ll_addr,
				      NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr,
			 "Cannot add IPv6 address");

	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(peer_iface, &my_addr_alt,
				      NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr,
			 "Cannot add alternate IPv6 address");

	ifaddr->addr_state = NET_ADDR_PREFERRED;

	net_ipv6_addr_create(&in6addr_mcast, 0xff02, 0, 0, 0, 0, 0, 0, 0x0001);

	maddr = net_if_ipv6_maddr_add(my_iface, &in6addr_mcast);
	zassert_not_null(maddr,
			 "Cannot add multicast IPv6 address");

	/* MLD is disabled, so join the solicited-node group directly. */
	net_ipv6_addr_create_solicited_node(&my_addr, &solicited_node);
	maddr = net_if_ipv6_maddr_add(my_iface, &solicited_node);
	zassert_not_null(maddr, "Cannot add solicited-node multicast address");
	net_if_ipv6_maddr_join(my_iface, maddr);

	/* The peer and dest interfaces are just simulated, they are not
	 * really used so we should not add IP addresses for them.
	 */

	/* Some test addresses are generated */
	for (i = 0; i < max_routes; i++) {
		memcpy(&dest_addresses[i], &generic_addr,
		       sizeof(struct net_in6_addr));

		dest_addresses[i].s6_addr[14] = i + 1;
		dest_addresses[i].s6_addr[15] = sys_rand8_get();
	}

	return NULL;
}

static void test_net_ctx_ipv6_create(void)
{
	int ret;

	ret = net_context_get(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP,
			      &udp_ctx);
	zassert_equal(ret, 0,
		      "Context create IPv6 UDP test failed");
}

static bool net_test_send_ns(struct net_if *iface,
			     struct net_in6_addr *addr)
{
	int ret;

	ret = net_ipv6_send_ns(iface,
			       NULL,
			       addr,
			       NULL,
			       &my_addr,
			       false);
	if (ret < 0) {
		TC_ERROR("Cannot send NS (%d)\n", ret);
		return false;
	}

	return true;
}

static bool net_test_nbr_lookup_ok(struct net_if *iface,
				   struct net_in6_addr *addr)
{
	struct net_nbr *nbr;

	nbr = net_ipv6_nbr_lookup(iface, addr);
	if (!nbr) {
		TC_ERROR("Neighbor %s not found in cache\n",
			 net_sprint_ipv6_addr(addr));
		return false;
	}

	return true;
}

static void test_populate_ipv6_nbr_cache(void)
{
	struct net_nbr *nbr;

	msg_sending = NET_ICMPV6_NS;
	feed_data = true;
	data_failure = false;

	recipient = my_iface;

	zassert_true(net_test_send_ns(peer_iface, &peer_addr));

	nbr = net_ipv6_nbr_add(net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY)),
			       &peer_addr,
			       &net_route_data_peer.ll_addr,
			       false,
			       NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Cannot add peer to neighbor cache");

	zassert_true(net_test_send_ns(peer_iface, &peer_addr_alt));

	nbr = net_ipv6_nbr_add(net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY)),
			       &peer_addr_alt,
			       &net_route_data_peer.ll_addr,
			       false,
			       NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Cannot add peer to neighbor cache");

	k_sem_take(&wait_data, WAIT_TIME);

	feed_data = false;

	zassert_false(data_failure, "data failure");

	data_failure = false;

	zassert_true(net_test_nbr_lookup_ok(my_iface, &peer_addr));
}

static void test_route_ipv6_add(void)
{
	route_entry = net_route_ipv6_add(my_iface,
					 &dest_addr, 128,
					 &peer_addr,
					 NET_IPV6_ND_INFINITE_LIFETIME,
					 NET_ROUTE_PREFERENCE_LOW);

	zassert_not_null(route_entry, "Route add failed");
}

static void test_route_ipv6_update(void)
{
	struct net_route_entry *update_entry;

	update_entry = net_route_ipv6_add(my_iface,
					  &dest_addr, 128,
					  &peer_addr,
					  NET_IPV6_ND_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_LOW);
	zassert_equal_ptr(update_entry, route_entry,
			  "Route add again failed");
}

static void test_route_ipv6_del(void)
{
	int ret;

	ret = net_route_ipv6_del(route_entry);
	if (ret < 0) {
		zassert_true(0, "Route del failed");
	}
}

static void test_route_ipv6_del_again(void)
{
	int ret;

	ret = net_route_ipv6_del(route_entry);
	if (ret >= 0) {
		zassert_true(0, "Route del again failed");
	}
}

static void test_route_ipv6_get_nexthop(void)
{
	struct net_in6_addr *nexthop;

	nexthop = net_route_ipv6_get_nexthop(route_entry);

	zassert_not_null(nexthop, "Route get nexthop failed");

	zassert_true(net_ipv6_addr_cmp(nexthop, &peer_addr),
		     "Route nexthop does not match");
}

static void test_route_ipv6_lookup_ok(void)
{
	struct net_route_entry *entry;

	entry = net_route_ipv6_lookup(my_iface, &dest_addr);
	zassert_not_null(entry,
			 "Route lookup failed");
}

static void test_route_ipv6_lookup_fail(void)
{
	struct net_route_entry *entry;

	entry = net_route_ipv6_lookup(my_iface, &peer_addr);
	zassert_is_null(entry,
			"Route lookup failed for peer address");
}

static void test_route_ipv6_del_nexthop(void)
{
	struct net_in6_addr *nexthop = &peer_addr;
	int ret;

	ret = net_route_ipv6_del_by_nexthop(my_iface, nexthop);
	zassert_false((ret <= 0), "Route del nexthop failed");
}

static void test_route_ipv6_del_nexthop_again(void)
{
	struct net_in6_addr *nexthop = &peer_addr;
	int ret;

	ret = net_route_ipv6_del_by_nexthop(my_iface, nexthop);
	zassert_false((ret >= 0), "Route del again nexthop failed");
}

static void test_route_ipv6_add_many(void)
{
	int i;

	for (i = 0; i < max_routes; i++) {
		DBG("Adding route %d addr %s\n", i + 1,
		    net_sprint_ipv6_addr(&dest_addresses[i]));
		test_routes[i] = net_route_ipv6_add(my_iface,
						    &dest_addresses[i], 128,
						    &peer_addr,
						    NET_IPV6_ND_INFINITE_LIFETIME,
						    NET_ROUTE_PREFERENCE_LOW);
		zassert_not_null(test_routes[i], "Route add failed");
		}
}

static void test_route_ipv6_del_many(void)
{
	int i;

	for (i = 0; i < max_routes; i++) {
		DBG("Deleting route %d addr %s\n", i + 1,
		    net_sprint_ipv6_addr(&dest_addresses[i]));
		zassert_false(net_route_ipv6_del(test_routes[i]),
			      " Route del failed");
	}
}

static void test_route_ipv6_lifetime(void)
{
	route_entry = net_route_ipv6_add(my_iface,
					 &dest_addr, 128,
					 &peer_addr,
					 NET_IPV6_ND_INFINITE_LIFETIME,
					 NET_ROUTE_PREFERENCE_LOW);

	zassert_not_null(route_entry, "Route add failed");

	route_entry = net_route_ipv6_lookup(my_iface, &dest_addr);
	zassert_not_null(route_entry, "Route not found");

	net_route_ipv6_update_lifetime(route_entry, 1);

	k_sleep(K_MSEC(1200));

	route_entry = net_route_ipv6_lookup(my_iface, &dest_addr);
	zassert_is_null(route_entry, "Route did not expire");

}

static void test_route_ipv6_preference(void)
{
	struct net_route_entry *update_entry;

	route_entry = net_route_ipv6_add(my_iface,
					 &dest_addr, 128,
					 &peer_addr,
					 NET_IPV6_ND_INFINITE_LIFETIME,
					 NET_ROUTE_PREFERENCE_LOW);
	zassert_not_null(route_entry, "Route add failed");

	update_entry = net_route_ipv6_add(my_iface,
					  &dest_addr, 128,
					  &peer_addr_alt,
					  NET_IPV6_ND_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_MEDIUM);
	zassert_equal_ptr(update_entry, route_entry,
			  "Route add again failed");

	update_entry = net_route_ipv6_add(my_iface,
					  &dest_addr, 128,
					  &peer_addr,
					  NET_IPV6_ND_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_LOW);
	zassert_is_null(update_entry,
			"Low preference route overwritten medium one");

	net_route_ipv6_del(route_entry);
}

static void test_route_ipv6_select_src_iface_uses_explicit_route(void)
{
	const struct net_in6_addr *src_addr;
	struct net_if_router *router;
	struct net_if *iface;
	struct net_route_entry *route;

	router = net_if_ipv6_router_add(my_iface, &peer_addr, true,
					 0U);
	zassert_not_null(router, "Default router add failed");

	route = net_route_ipv6_add(peer_iface, &dest_addr_alt, 128,
				   &peer_addr_alt,
				   NET_IPV6_ND_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Selection route add failed");

	src_addr = net_if_ipv6_select_src_addr(NULL, &dest_addr_alt);
	zassert_false(src_addr == net_ipv6_unspecified_address(),
		      "Source address selection failed");
	zassert_true(net_ipv6_addr_cmp(src_addr, &my_addr_alt),
		     "Source address should come from the routed interface");

	iface = net_if_ipv6_select_src_iface(&dest_addr_alt);
	zassert_equal_ptr(iface, peer_iface,
			  "Explicit IPv6 route should select peer interface");

	zassert_ok(net_route_ipv6_del(route), "Selection route del failed");
	zassert_true(net_if_ipv6_router_rm(router), "Default router del failed");
}

static void expect_bound_packet_egress(const struct net_in6_addr *destination,
				       struct net_context *context, bool clone,
				       size_t payload, struct net_if *expected)
{
	struct net_pkt *pkt;
	const size_t count = payload > NET_IPV6_MTU ? 2U : 1U;
	int ret;

	pkt = net_pkt_alloc_with_buffer(my_iface, payload, NET_AF_INET6, 0, K_NO_WAIT);
	zassert_not_null(pkt);
	net_pkt_set_context(pkt, context);
	zassert_ok(net_ipv6_create(pkt, &my_addr, destination));
	if (payload != 0U) {
		zassert_ok(net_pkt_memset(pkt, 0xaa, payload));
	}
	net_pkt_cursor_init(pkt);
	zassert_ok(net_ipv6_finalize(pkt, NET_IPV6_NEXTHDR_NONE));
	net_pkt_cursor_init(pkt);

	if (clone) {
		struct net_pkt *copy = net_pkt_clone(pkt, K_NO_WAIT);

		net_pkt_unref(pkt);
		zassert_not_null(copy);
		pkt = copy;
	}

	reset_send_state();
	drain_wait_data();
	expected_ipv6_dst = destination;
	tx_capture = (struct route_tx_capture){0};
	record_tx = true;

	ret = net_send_data(pkt);
	zexpect_ok(ret, "IPv6 send failed");
	if (ret < 0) {
		net_pkt_unref(pkt);
	} else {
		for (size_t i = 0; i < count; i++) {
			ret = k_sem_take(&wait_data, WAIT_TIME);
			zexpect_ok(ret, "IPv6 packet %zu was not sent", i);
			if (ret != 0) {
				break;
			}
			zexpect_equal_ptr(tx_capture.iface[i], expected,
					  "IPv6 packet %zu used the wrong interface", i);
			zexpect_equal(tx_capture.fragmented[i], count > 1U,
				      "Unexpected IPv6 header for packet %zu", i);
		}
	}

	record_tx = false;
	expected_ipv6_dst = NULL;
}

#if defined(CONFIG_NET_TCP) && defined(CONFIG_NET_SOCKETS)
static struct net_pkt *tcp_copy;

/* Clone before IPv6 resolves the next hop, as the 6Lo TCP TX path does. */
static int clone_tcp_syn(struct net_pkt *pkt)
{
	int ret;

	tcp_send_cb = NULL;
	tcp_copy = net_pkt_clone(pkt, K_NO_WAIT);
	ret = net_send_data(pkt);
	if (ret < 0) {
		net_pkt_unref(pkt);
	}

	return ret;
}

static void expect_bound_tcp_syn(const struct net_in6_addr *destination)
{
	struct net_sockaddr_in6 peer = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(4242),
		.sin6_addr = *destination,
	};
	struct net_ifreq device = {0};
	int sock;

	zassert_true(net_if_get_name(my_iface, device.ifr_name, sizeof(device.ifr_name)) > 0);
	sock = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock >= 0);
	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
				    &device, sizeof(device)));
	zassert_ok(zsock_fcntl(sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK));
	reset_send_state();
	drain_wait_data();
	expected_ipv6_dst = destination;
	tcp_send_cb = clone_tcp_syn;
	zexpect_equal(zsock_connect(sock, (struct net_sockaddr *)&peer, sizeof(peer)), -1);
	zexpect_equal(errno, EINPROGRESS);
	zexpect_ok(k_sem_take(&wait_data, WAIT_TIME));
	zexpect_equal_ptr(sent_iface, my_iface, "TCP SYN left on the competing interface");
	tcp_send_cb = NULL;
	zexpect_not_null(tcp_copy);
	if (tcp_copy != NULL) {
		int ret;

		net_pkt_cursor_init(tcp_copy);
		sent_iface = NULL;
		ret = net_send_data(tcp_copy);
		zexpect_ok(ret);
		if (ret < 0) {
			net_pkt_unref(tcp_copy);
		} else {
			zexpect_ok(k_sem_take(&wait_data, WAIT_TIME));
			zexpect_equal_ptr(sent_iface, my_iface, "TCP clone lost its binding");
		}
		tcp_copy = NULL;
	}
	expected_ipv6_dst = NULL;
	zexpect_ok(zsock_close(sock));
}

static bool wait_for_tcp_input(int sock)
{
	struct zsock_pollfd pfd = {.fd = sock, .events = ZSOCK_POLLIN};

	return zsock_poll(&pfd, 1, 1000) == 1 && (pfd.revents & ZSOCK_POLLIN) != 0;
}

ZTEST(route_test_suite, test_bound_tcp_server_egress)
{
	struct net_sockaddr_in6 server = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = my_addr,
	};
	struct net_sockaddr_in6 client = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = my_addr_alt,
	};
	struct net_ifreq device = {0};
	net_socklen_t len = sizeof(server);
	int bound_ifindex = net_if_get_by_iface(my_iface);
	int listener, client_sock, accepted;
	int ret;
	char received = 0;

	/* The client is on-link through both interfaces. Its /128 on peer_iface
	 * takes precedence over the /64 on the listener's interface.
	 */
	zassert_not_null(net_if_ipv6_prefix_add(my_iface, &my_addr, 64U,
					       NET_IPV6_ND_INFINITE_LIFETIME));
	zassert_not_null(net_if_ipv6_prefix_add(peer_iface, &client.sin6_addr, 128U,
					       NET_IPV6_ND_INFINITE_LIFETIME));
	zassert_not_null(net_ipv6_nbr_add(my_iface, &my_addr, &net_route_data.ll_addr,
					 false, NET_IPV6_NBR_STATE_REACHABLE));
	zassert_not_null(net_ipv6_nbr_add(my_iface, &client.sin6_addr, &net_route_data.ll_addr,
					 false, NET_IPV6_NBR_STATE_REACHABLE));
	zassert_not_null(net_ipv6_nbr_add(peer_iface, &client.sin6_addr,
					 &net_route_data_peer.ll_addr, false,
					 NET_IPV6_NBR_STATE_REACHABLE));

	listener = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	client_sock = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(listener >= 0 && client_sock >= 0);
	zassert_true(net_if_get_name(my_iface, device.ifr_name, sizeof(device.ifr_name)) > 0);
	zassert_ok(zsock_setsockopt(listener, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
				    &device, sizeof(device)));
	zassert_ok(zsock_bind(listener, (struct net_sockaddr *)&server, sizeof(server)));
	zassert_ok(zsock_getsockname(listener, (struct net_sockaddr *)&server, &len));
	zassert_ok(zsock_listen(listener, 1));
	zassert_ok(zsock_bind(client_sock, (struct net_sockaddr *)&client, sizeof(client)));

	zassert_ok(zsock_fcntl(listener, ZVFS_F_SETFL, ZVFS_O_NONBLOCK));
	zassert_ok(zsock_fcntl(client_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK));
	tcp_reply.syn_ack_ifindex = 0;
	tcp_reply.data_ifindex = 0;
	tcp_reply.server_port = server.sin6_port;

	ret = zsock_connect(client_sock, (struct net_sockaddr *)&server, sizeof(server));
	zexpect_true(ret == 0 || errno == EINPROGRESS, "connect failed: %d", errno);
	zexpect_true(wait_for_tcp_input(listener), "TCP handshake did not complete");
	accepted = zsock_accept(listener, NULL, NULL);
	zexpect_true(accepted >= 0, "accept failed: %d", errno);
	zexpect_equal(tcp_reply.syn_ack_ifindex, bound_ifindex,
		      "SYN-ACK used interface %d, expected %d", tcp_reply.syn_ack_ifindex,
		      bound_ifindex);

	if (accepted >= 0) {
		zexpect_equal(zsock_send(accepted, "r", 1, 0), 1);
		zexpect_true(wait_for_tcp_input(client_sock), "Client did not receive server data");
		zexpect_equal(zsock_recv(client_sock, &received, sizeof(received),
					 ZSOCK_MSG_DONTWAIT), 1);
		zexpect_equal(received, 'r');
		zexpect_equal(tcp_reply.data_ifindex, bound_ifindex,
			      "Server data used interface %d, expected %d", tcp_reply.data_ifindex,
			      bound_ifindex);

		zexpect_ok(zsock_close(accepted));
		/* Keep the simulated link up until the client receives the FIN. */
		zexpect_true(wait_for_tcp_input(client_sock));
		zexpect_equal(zsock_recv(client_sock, &received, sizeof(received),
					 ZSOCK_MSG_DONTWAIT), 0);
	}

	zexpect_ok(zsock_close(client_sock));
	zexpect_ok(zsock_close(listener));
	tcp_reply.server_port = 0U;
	zexpect_true(net_ipv6_nbr_rm(peer_iface, &client.sin6_addr));
	zexpect_true(net_ipv6_nbr_rm(my_iface, &client.sin6_addr));
	zexpect_true(net_ipv6_nbr_rm(my_iface, &my_addr));
	zexpect_true(net_if_ipv6_prefix_rm(peer_iface, &client.sin6_addr, 128U));
	zexpect_true(net_if_ipv6_prefix_rm(my_iface, &my_addr, 64U));
}
#endif

ZTEST(route_test_suite, test_ipv6_device_binding_on_send)
{
	struct net_in6_addr destination;
	struct net_in6_addr gateway;
	struct net_route_entry *route;
	struct net_context *bound;
	struct net_nbr *nbr;

	net_ipv6_addr_create(&destination, 0x2001, 0x0db8, 1, 0, 0, 0, 0, 1);
	net_ipv6_addr_create(&gateway, 0xfe80, 0, 0, 0, 0, 0, 0, 3);
	zassert_not_null(net_if_ipv6_prefix_add(peer_iface, &destination, 64U,
					       NET_IPV6_ND_INFINITE_LIFETIME));
	nbr = net_ipv6_nbr_add(peer_iface, &destination, &net_route_data_peer.ll_addr, false,
			      NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr);
	nbr = net_ipv6_nbr_add(my_iface, &gateway, &net_route_data.ll_addr, false,
			      NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr);
	route = net_route_ipv6_add(my_iface, &destination, 128U, &gateway,
				   NET_IPV6_ND_INFINITE_LIFETIME, NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route);
	zassert_ok(net_context_get(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP, &bound));
	net_context_bind_iface(bound, my_iface);

	expect_bound_packet_egress(&destination, NULL, false, 0, peer_iface);
	expect_bound_packet_egress(&destination, bound, false, 0, my_iface);
	expect_bound_packet_egress(&destination, bound, true, 0, my_iface);
	if (IS_ENABLED(CONFIG_NET_IPV6_FRAGMENT)) {
		expect_bound_packet_egress(&destination, bound, false, 1600, my_iface);
	}

#if defined(CONFIG_NET_TCP) && defined(CONFIG_NET_SOCKETS)
	expect_bound_tcp_syn(&destination);
#endif

	zexpect_ok(net_context_put(bound));
	zexpect_ok(net_route_ipv6_del(route));
	zexpect_true(net_ipv6_nbr_rm(my_iface, &gateway));
	zexpect_true(net_ipv6_nbr_rm(peer_iface, &destination));
	zexpect_true(net_if_ipv6_prefix_rm(peer_iface, &destination, 64U));
}

static void test_route_ipv6_select_src_vpn_iface(void)
{
	const struct net_in6_addr *src_addr;
	struct net_route_entry *route;
	struct net_if_addr *ifaddr;
	struct net_if *iface;

	vpn_iface = net_if_lookup_by_dev(DEVICE_GET(route_vpn_test));
	zassert_not_null(vpn_iface, "VPN interface is NULL");

	if (!net_if_is_up(vpn_iface)) {
		zassert_ok(net_if_up(vpn_iface), "Cannot take VPN interface up");
	}

	ifaddr = net_if_ipv6_addr_add(vpn_iface, &vpn_addr, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add VPN IPv6 address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	/* Neither a route nor a default router covers the destination, so
	 * the tunnel address must not be selected for it.
	 */
	src_addr = net_if_ipv6_select_src_addr(NULL, &vpn_endpoint_addr);
	zassert_false(src_addr == net_ipv6_unspecified_address(),
		      "Source address selection failed");
	zassert_false(net_ipv6_addr_cmp(src_addr, &vpn_addr),
		      "Tunnel address selected for an off-link destination");

	iface = net_if_ipv6_select_src_iface(&vpn_endpoint_addr);
	zassert_not_equal(iface, vpn_iface, "VPN interface selected for an off-link destination");

	/* The tunnel subnet is still reached through the VPN interface */
	src_addr = net_if_ipv6_select_src_addr(NULL, &vpn_peer_addr);
	zassert_true(net_ipv6_addr_cmp(src_addr, &vpn_addr),
		     "Tunnel address not selected for the tunnel subnet");

	iface = net_if_ipv6_select_src_iface(&vpn_peer_addr);
	zassert_equal_ptr(iface, vpn_iface, "VPN interface not selected for the tunnel subnet");

	/* An explicit route through the VPN interface still selects it */
	route = net_route_ipv6_add(vpn_iface, &vpn_endpoint_addr, 128, &vpn_peer_addr,
				   NET_IPV6_ND_INFINITE_LIFETIME, NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "VPN route add failed");

	src_addr = net_if_ipv6_select_src_addr(NULL, &vpn_endpoint_addr);
	zassert_true(net_ipv6_addr_cmp(src_addr, &vpn_addr),
		     "Tunnel address not selected for a route through the VPN");

	iface = net_if_ipv6_select_src_iface(&vpn_endpoint_addr);
	zassert_equal_ptr(iface, vpn_iface,
			  "VPN interface not selected for a route through the VPN");

	zassert_ok(net_route_ipv6_del(route), "VPN route del failed");
	zassert_true(net_if_ipv6_addr_rm(vpn_iface, &vpn_addr), "Cannot remove VPN IPv6 address");
}

static void test_route_ipv6_packet_without_neighbor_ll(void)
{
	struct net_ipv6_hdr *hdr;
	struct net_pkt *pkt;
	int ret;

	sent_pkt_seen = false;

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv6_hdr),
					NET_AF_INET6, NET_IPPROTO_ICMPV6,
					K_NO_WAIT);
	zassert_not_null(pkt, "Packet alloc failed");

	hdr = (struct net_ipv6_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv6_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv6 header");

	hdr->vtc = 0x60;
	net_ipv6_addr_copy_raw(hdr->src, my_addr.s6_addr);
	net_ipv6_addr_copy_raw(hdr->dst, dest_addr_alt.s6_addr);

	net_pkt_set_orig_iface(pkt, my_iface);
	net_pkt_set_iface(pkt, my_iface);

	ret = net_route_ipv6_packet(pkt, &peer_addr_alt);
	zassert_ok(ret, "IPv6 route packet failed without LL neighbor");
	zassert_true(sent_pkt_seen, "Packet was not sent");
}

static void test_route_ipv6_packet_without_iface(void)
{
	struct net_ipv6_hdr *hdr;
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv6_hdr),
					NET_AF_INET6, NET_IPPROTO_ICMPV6,
					K_NO_WAIT);
	zassert_not_null(pkt, "Packet alloc failed");

	hdr = (struct net_ipv6_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv6_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv6 header");

	hdr->vtc = 0x60;
	net_ipv6_addr_copy_raw(hdr->src, my_addr.s6_addr);
	net_ipv6_addr_copy_raw(hdr->dst, dest_addr_alt.s6_addr);

	net_pkt_set_iface(pkt, NULL);

	zassert_equal(net_route_ipv6_packet(pkt, &peer_addr_alt), -EINVAL,
		      "IPv6 route packet should reject missing iface");

	net_pkt_unref(pkt);
}

/* Inject a packet as if received on my_iface. */
static void recv_ipv6_packet(const struct net_in6_addr *src,
			     const struct net_in6_addr *dst, uint8_t hop_limit)
{
	struct net_ipv6_hdr *hdr;
	struct net_pkt *pkt;

	reset_send_state();
	drain_wait_data();
	expected_ipv6_dst = dst;

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv6_hdr),
					NET_AF_INET6, NET_IPV6_NEXTHDR_NONE,
					K_NO_WAIT);
	zassert_not_null(pkt, "Input packet alloc failed");

	hdr = (struct net_ipv6_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv6_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv6 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vtc = 0x60;
	hdr->len = 0U;
	hdr->nexthdr = NET_IPV6_NEXTHDR_NONE;
	hdr->hop_limit = hop_limit;
	net_ipv6_addr_copy_raw(hdr->src, src->s6_addr);
	net_ipv6_addr_copy_raw(hdr->dst, dst->s6_addr);

	zassert_ok(net_recv_data(my_iface, pkt), "Input receive failed");
}

static void test_route_ipv6_input_route_same_iface(void)
{
	struct net_route_entry *route;
	struct net_nbr *nbr;
	bool sent;

	/* The next hop is on the ingress interface. A forwarder sends the
	 * packet back out my_iface with the hop limit decremented, a host
	 * drops it.
	 */
	nbr = net_ipv6_nbr_add(my_iface, &peer_addr, &net_route_data_peer.ll_addr,
			       false, NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Input nexthop add failed");

	route = net_route_ipv6_add(my_iface, &input_dest_addr, 128, &peer_addr,
				   NET_IPV6_ND_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Input route add failed");

	recv_ipv6_packet(&forward_src_addr, &input_dest_addr, 2U);
	sent = k_sem_take(&wait_data, WAIT_TIME) == 0;

	if (!IS_ENABLED(CONFIG_NET_IPV6_FORWARDING)) {
		zassert_false(sent, "Host must not relay a packet for another host");
	} else {
		zassert_true(sent, "Routed packet was not sent");
		zassert_equal_ptr(sent_iface, my_iface,
				  "Routed packet used wrong egress interface");
		zassert_true(sent_forwarding, "Routed packet should be marked forwarded");
		zexpect_true(sent_chksum_done, "Forwarded packet should keep its checksum");
		zassert_equal(sent_ipv6_hop_limit, 1U,
			      "Routed packet should decrement hop limit");
	}

	expected_ipv6_dst = NULL;
	zassert_ok(net_route_ipv6_del(route), "Input route del failed");
}

static void test_route_ipv6_input_default_router(void)
{
	struct net_if_router *router;
	struct net_nbr *nbr;
	bool sent;

	/* Off-link destination with a default router on the ingress link. */
	nbr = net_ipv6_nbr_add(my_iface, &peer_addr, &net_route_data_peer.ll_addr,
			       false, NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Default router neighbor add failed");

	router = net_if_ipv6_router_add(my_iface, &peer_addr, true, 0);
	zassert_not_null(router, "Default router add failed");

	recv_ipv6_packet(&forward_src_addr, &input_offlink_addr, 2U);
	sent = k_sem_take(&wait_data, WAIT_TIME) == 0;

	if (!IS_ENABLED(CONFIG_NET_IPV6_FORWARDING)) {
		zassert_false(sent, "Host must not relay a packet to its default router");
	} else {
		zassert_true(sent, "Routed packet was not sent");
		zassert_equal_ptr(sent_iface, my_iface,
				  "Routed packet used wrong egress interface");
		zassert_true(sent_forwarding, "Routed packet should be marked forwarded");
		zexpect_true(sent_chksum_done, "Forwarded packet should keep its checksum");
		zassert_equal(sent_ipv6_hop_limit, 1U,
			      "Routed packet should decrement hop limit");
	}

	expected_ipv6_dst = NULL;
	zassert_true(net_if_ipv6_router_rm(router), "Default router remove failed");
}

static void test_route_ipv6_forward_hop_limit_expired_is_dropped(void)
{
	struct net_nbr *nbr;
	struct net_pkt *pkt;
	struct net_ipv6_hdr *hdr;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_FORWARDING);

	nbr = net_ipv6_nbr_add(peer_iface, &forward_nexthop,
			       &net_route_data_peer.ll_addr, false,
			       NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Neighbor add failed");
	reset_send_state();
	drain_wait_data();
	drain_wait_data();

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv6_hdr),
					NET_AF_INET6, NET_IPV6_NEXTHDR_NONE,
					K_NO_WAIT);
	zassert_not_null(pkt, "Packet alloc failed");

	hdr = (struct net_ipv6_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv6_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv6 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vtc = 0x60;
	hdr->len = 0U;
	hdr->nexthdr = NET_IPV6_NEXTHDR_NONE;
	hdr->hop_limit = 1U;
	net_ipv6_addr_copy_raw(hdr->src, forward_src_addr.s6_addr);
	net_ipv6_addr_copy_raw(hdr->dst, forward_dest_addr.s6_addr);

	net_pkt_set_orig_iface(pkt, my_iface);
	net_pkt_set_iface(pkt, my_iface);
	net_pkt_set_forwarding(pkt, false);

	ret = net_route_ipv6_packet(pkt, &forward_nexthop);
	zassert_equal(ret, -ETIMEDOUT, "Expected hop-limit expiry");
	zassert_false(sent_pkt_seen,
		      "Hop-limit-expired forwarded IPv6 packet must not be sent");
	zassert_equal(k_sem_take(&wait_data, WAIT_TIME), -EAGAIN,
		      "Hop-limit-expired forwarded IPv6 packet unexpectedly sent");
}

static void test_route_ipv6_forward_packet_between_ifaces(void)
{
	struct net_route_entry *route;
	struct net_nbr *nbr;
	struct net_pkt *pkt;
	struct net_ipv6_hdr *hdr;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_FORWARDING);

	route = net_route_ipv6_add(peer_iface, &forward_dest_addr, 128,
				   &forward_nexthop,
				   NET_IPV6_ND_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Forwarding route add failed");

	nbr = net_ipv6_nbr_add(peer_iface, &forward_nexthop,
			       &net_route_data_peer.ll_addr, false,
			       NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Forwarding nexthop add failed");

	reset_send_state();
	drain_wait_data();
	expected_ipv6_dst = &forward_dest_addr;

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv6_hdr),
					NET_AF_INET6, NET_IPV6_NEXTHDR_NONE,
					K_NO_WAIT);
	zassert_not_null(pkt, "Forwarding packet alloc failed");

	hdr = (struct net_ipv6_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv6_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv6 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vtc = 0x60;
	hdr->len = 0U;
	hdr->nexthdr = NET_IPV6_NEXTHDR_NONE;
	hdr->hop_limit = 2U;
	net_ipv6_addr_copy_raw(hdr->src, forward_src_addr.s6_addr);
	net_ipv6_addr_copy_raw(hdr->dst, forward_dest_addr.s6_addr);

	zassert_ok(net_recv_data(my_iface, pkt), "Forwarding receive failed");
	zassert_ok(k_sem_take(&wait_data, WAIT_TIME), "Forwarded packet was not sent");

	zassert_true(sent_pkt_seen, "Forwarded packet not observed");
	zassert_equal_ptr(sent_iface, peer_iface,
			  "Forwarded packet used wrong egress interface");
	zassert_equal(sent_ipv6_hop_limit, 1U,
		      "Forwarded IPv6 packet should decrement hop limit");

	expected_ipv6_dst = NULL;
	zassert_ok(net_route_ipv6_del(route), "Forwarding route del failed");
}

static void test_route_ipv6_forward_reply_to_offlink_src(void)
{
	struct net_route_entry *route, *src_route;
	struct net_in6_addr *nexthop;
	struct net_if_router *router;
	struct net_nbr *nbr;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_FORWARDING);

	/* forward_src_addr is off-link, behind the default router of
	 * my_iface. Forwarding one of its packets to peer_iface must not
	 * change how packets to forward_src_addr are routed.
	 */
	nbr = net_ipv6_nbr_add(my_iface, &peer_addr, &net_route_data_peer.ll_addr,
			       false, NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Default router neighbor add failed");

	router = net_if_ipv6_router_add(my_iface, &peer_addr, true, 0);
	zassert_not_null(router, "Default router add failed");

	route = net_route_ipv6_add(peer_iface, &forward_dest_addr, 128,
				   &forward_nexthop,
				   NET_IPV6_ND_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Forwarding route add failed");

	nbr = net_ipv6_nbr_add(peer_iface, &forward_nexthop,
			       &net_route_data_peer.ll_addr, false,
			       NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Forwarding nexthop add failed");

	zassert_true(net_route_ipv6_get_info(NULL, &forward_src_addr, &src_route,
					     &nexthop),
		     "No route to the off-link source before forwarding");
	zassert_true(net_ipv6_addr_cmp(nexthop, &peer_addr),
		     "Off-link source should be reached via the default router");

	recv_ipv6_packet(&forward_src_addr, &forward_dest_addr, 2U);
	zassert_ok(k_sem_take(&wait_data, WAIT_TIME), "Forwarded packet was not sent");
	zassert_equal_ptr(sent_iface, peer_iface,
			  "Forwarded packet used wrong egress interface");

	/* Packets to the source must still go through the default router */
	zassert_true(net_route_ipv6_get_info(NULL, &forward_src_addr, &src_route,
					     &nexthop),
		     "No route to the off-link source after forwarding");
	zassert_true(net_ipv6_addr_cmp(nexthop, &peer_addr),
		     "Forwarding must not bypass the default router of the source");
	zassert_is_null(net_route_ipv6_lookup(my_iface, &forward_src_addr),
			"Forwarding must not add a route towards the source");

	expected_ipv6_dst = NULL;
	zassert_ok(net_route_ipv6_del(route), "Forwarding route del failed");
	zassert_true(net_if_ipv6_router_rm(router), "Default router remove failed");
}

static void test_route_ipv6_forward_onlink_packet_between_ifaces(void)
{
	struct net_nbr *nbr;
	struct net_pkt *pkt;
	struct net_ipv6_hdr *hdr;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_FORWARDING);

	nbr = net_ipv6_nbr_add(peer_iface, &onlink_dest_addr,
			       &net_route_data_peer.ll_addr, false,
			       NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "On-link destination neighbor add failed");

	reset_send_state();
	drain_wait_data();
	expected_ipv6_dst = &onlink_dest_addr;

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv6_hdr),
					NET_AF_INET6, NET_IPV6_NEXTHDR_NONE,
					K_NO_WAIT);
	zassert_not_null(pkt, "On-link forwarding packet alloc failed");

	hdr = (struct net_ipv6_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv6_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv6 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vtc = 0x60;
	hdr->len = 0U;
	hdr->nexthdr = NET_IPV6_NEXTHDR_NONE;
	hdr->hop_limit = 2U;
	net_ipv6_addr_copy_raw(hdr->src, forward_src_addr.s6_addr);
	net_ipv6_addr_copy_raw(hdr->dst, onlink_dest_addr.s6_addr);

	net_pkt_set_iface(pkt, my_iface);
	net_pkt_set_family(pkt, NET_AF_INET6);

	ret = net_route_packet_if(pkt, peer_iface);
	zassert_ok(ret, "On-link IPv6 route packet failed");
	zassert_ok(k_sem_take(&wait_data, WAIT_TIME), "On-link forwarded packet was not sent");

	zassert_true(sent_pkt_seen, "On-link forwarded packet not observed");
	zassert_equal_ptr(sent_iface, peer_iface,
			  "On-link forwarded packet used wrong egress interface");
	zassert_equal_ptr(sent_orig_iface, my_iface,
			  "On-link forwarded packet missing ingress interface");
	zassert_equal(sent_ipv6_hop_limit, 1U,
		      "On-link forwarded IPv6 packet should decrement hop limit");
	zassert_true(sent_forwarding, "On-link packet should be marked forwarded");
	zexpect_true(sent_chksum_done, "Forwarded packet should keep its checksum");

	expected_ipv6_dst = NULL;
	zassert_ok(net_nbr_unlink(nbr, &net_route_data_peer.ll_addr),
		   "On-link destination neighbor remove failed");
}

static void test_route_ipv6_forward_onlink_hop_limit_expired_is_dropped(void)
{
	struct net_pkt *pkt;
	struct net_ipv6_hdr *hdr;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_FORWARDING);

	reset_send_state();
	drain_wait_data();

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv6_hdr),
					NET_AF_INET6, NET_IPV6_NEXTHDR_NONE,
					K_NO_WAIT);
	zassert_not_null(pkt, "On-link forwarding packet alloc failed");

	hdr = (struct net_ipv6_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv6_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv6 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vtc = 0x60;
	hdr->len = 0U;
	hdr->nexthdr = NET_IPV6_NEXTHDR_NONE;
	hdr->hop_limit = 1U;
	net_ipv6_addr_copy_raw(hdr->src, forward_src_addr.s6_addr);
	net_ipv6_addr_copy_raw(hdr->dst, onlink_dest_addr.s6_addr);

	net_pkt_set_iface(pkt, my_iface);
	net_pkt_set_family(pkt, NET_AF_INET6);

	ret = net_route_packet_if(pkt, peer_iface);
	zassert_equal(ret, -ETIMEDOUT,
		      "Hop-limit-expired on-link packet must not be forwarded");
	zassert_not_equal(k_sem_take(&wait_data, WAIT_TIME), 0,
			  "Hop-limit-expired on-link packet unexpectedly sent");
	zassert_false(sent_pkt_seen,
		      "Hop-limit-expired on-link packet unexpectedly sent");

	net_pkt_unref(pkt);
}

/*test case main entry*/
ZTEST(route_test_suite, test_route)
{
	test_net_ctx_ipv6_create();
	test_populate_ipv6_nbr_cache();
	test_route_ipv6_add();
	test_route_ipv6_update();
	test_route_ipv6_get_nexthop();
	test_route_ipv6_lookup_ok();
	test_route_ipv6_lookup_fail();
	test_route_ipv6_del();
	test_route_ipv6_add();
	test_route_ipv6_del_nexthop();
	test_route_ipv6_del_again();
	test_route_ipv6_del_nexthop_again();
	test_populate_ipv6_nbr_cache();
	test_route_ipv6_add_many();
	test_route_ipv6_del_many();
	test_route_ipv6_lifetime();
	test_route_ipv6_preference();
	test_route_ipv6_select_src_iface_uses_explicit_route();
	test_route_ipv6_select_src_vpn_iface();
	test_route_ipv6_packet_without_neighbor_ll();
	test_route_ipv6_packet_without_iface();
	test_route_ipv6_input_route_same_iface();
	test_route_ipv6_input_default_router();
	test_route_ipv6_forward_hop_limit_expired_is_dropped();
	test_route_ipv6_forward_packet_between_ifaces();
	test_route_ipv6_forward_reply_to_offlink_src();
	test_route_ipv6_forward_onlink_packet_between_ifaces();
	test_route_ipv6_forward_onlink_hop_limit_expired_is_dropped();
}

ZTEST_SUITE(route_test_suite, NULL, route_setup, NULL, NULL, NULL);

#if defined(CONFIG_NET_L2_ETHERNET) && !defined(CONFIG_ETH_DRIVER)

/*
 * Packet-forwarding tests for net_route_ipv6_packet(). These require a real
 * link-layer (Ethernet) because the DUMMY L2 used above skips LL handling.
 */

static struct net_in6_addr ul_nexthop = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					     0, 0, 0, 0, 0, 0, 0, 0x02 } } };
static struct net_in6_addr rp_nexthop = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					     0, 0, 0, 0, 0, 0, 0, 0x03 } } };
static struct net_in6_addr rp_src = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				       0, 0, 0, 0, 0, 0, 0, 0x10 } } };
static struct net_in6_addr rp_dst = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				       0, 0, 0, 0, 0, 0, 0, 0x99 } } };

struct route_eth_capture {
	bool armed;
	bool done;
	uint8_t ll_src[sizeof(struct net_eth_addr)];
	struct net_if *iface;
};

static struct route_eth_capture route_eth_tx_capture;

K_SEM_DEFINE(route_eth_send_sem, 0, 1);

struct route_eth_test {
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

static struct route_eth_test route_eth_data;

static uint8_t *route_eth_get_mac(const struct device *dev)
{
	struct route_eth_test *data = dev->data;

	if (data->mac_addr[2] == 0x00) {
		data->mac_addr[0] = 0x00;
		data->mac_addr[1] = 0x00;
		data->mac_addr[2] = 0x5E;
		data->mac_addr[3] = 0x00;
		data->mac_addr[4] = 0x53;
		data->mac_addr[5] = 0x02;
	}

	memcpy(data->ll_addr.addr, data->mac_addr, sizeof(data->mac_addr));
	data->ll_addr.len = sizeof(data->mac_addr);

	return data->mac_addr;
}

static void route_eth_iface_init(struct net_if *iface)
{
	uint8_t *mac = route_eth_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
	net_if_flag_set(iface, NET_IF_IPV6_NO_ND);
}

static int route_eth_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);

	if (route_eth_tx_capture.armed && pkt != NULL) {
		struct net_linkaddr *ll_src = net_pkt_lladdr_src(pkt);

		if (ll_src != NULL && ll_src->len > 0U) {
			memcpy(route_eth_tx_capture.ll_src, ll_src->addr, ll_src->len);
			route_eth_tx_capture.iface = net_pkt_iface(pkt);
			route_eth_tx_capture.done = true;
			k_sem_give(&route_eth_send_sem);
		}
	}

	return 0;
}

static DEVICE_API(ethernet, route_eth_if_api) = {
	.iface_api.init = route_eth_iface_init,
	.send = route_eth_send,
};

#define _ROUTE_ETH_L2_LAYER ETHERNET_L2
#define _ROUTE_ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(ETHERNET_L2)

NET_DEVICE_INIT_INSTANCE(route_eth_test, "route_eth", eth0,
			 net_route_dev_init, NULL,
			 &route_eth_data, NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &route_eth_if_api, _ROUTE_ETH_L2_LAYER,
			 _ROUTE_ETH_L2_CTX_TYPE, 128);

/*
 * An Ethernet nexthop neighbor with NET_NBR_LLADDR_UNKNOWN must make
 * net_route_ipv6_packet() return -ESRCH instead of calling net_nbr_get_lladdr()
 * (which asserts on idx 0xff).
 */
ZTEST(route_packet_suite, test_route_unknown_ll_nbr)
{
	struct net_if *eth_if;
	struct net_nbr *nbr;
	struct net_pkt *pkt;
	int ret;

	eth_if = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	zassert_not_null(eth_if, "Ethernet test iface missing");

	nbr = net_ipv6_nbr_add(eth_if, &ul_nexthop, NULL, false,
			       NET_IPV6_NBR_STATE_INCOMPLETE);
	zassert_not_null(nbr, "Cannot seed INCOMPLETE neighbor");
	zassert_equal(nbr->idx, NET_NBR_LLADDR_UNKNOWN,
		      "INCOMPLETE neighbor should have unknown LL idx");

	pkt = net_pkt_alloc_with_buffer(eth_if, 64, NET_AF_INET6,
					NET_IPPROTO_ICMPV6, K_FOREVER);
	zassert_not_null(pkt, "Cannot allocate test packet");

	net_pkt_set_orig_iface(pkt, eth_if);
	net_linkaddr_copy(net_pkt_lladdr_src(pkt), net_if_get_link_addr(eth_if));

	ret = net_route_ipv6_packet(pkt, &ul_nexthop);
	zassert_equal(ret, -ESRCH,
		      "net_route_ipv6_packet must fail when neighbor LL is unknown");

	net_pkt_unref(pkt);
	net_ipv6_nbr_rm(eth_if, &ul_nexthop);
}

/*
 * net_route_ipv6_packet() must set the link-layer source address from the
 * outbound nexthop iface, not the inbound iface, on cross-L2 forward.
 */
ZTEST(route_packet_suite, test_route_outbound_ll_src)
{
	struct net_if *inbound_if = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	struct net_if *outbound_if = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	const struct net_linkaddr *outbound_ll;
	struct net_linkaddr inbound_ll;
	struct net_linkaddr nbr_ll;
	struct net_nbr *nbr;
	struct net_pkt *pkt;
	int ret;

	zassert_not_null(inbound_if, "Inbound iface missing");
	zassert_not_null(outbound_if, "Outbound iface missing");

	outbound_ll = net_if_get_link_addr(outbound_if);
	zassert_not_null(outbound_ll, "Outbound link address missing");

	inbound_ll.type = NET_LINK_ETHERNET;
	inbound_ll.len = sizeof(struct net_eth_addr);
	inbound_ll.addr[0] = 0x00;
	inbound_ll.addr[1] = 0x00;
	inbound_ll.addr[2] = 0x5E;
	inbound_ll.addr[3] = 0x00;
	inbound_ll.addr[4] = 0x53;
	inbound_ll.addr[5] = 0x01;

	zassert_false(memcmp(inbound_ll.addr, outbound_ll->addr, outbound_ll->len) == 0,
		      "Inbound and outbound MACs must differ");

	nbr_ll.len = outbound_ll->len;
	nbr_ll.type = NET_LINK_ETHERNET;
	nbr_ll.addr[0] = 0x02;
	nbr_ll.addr[1] = 0x00;
	nbr_ll.addr[2] = 0x5E;
	nbr_ll.addr[3] = 0x00;
	nbr_ll.addr[4] = 0x53;
	nbr_ll.addr[5] = 0x42;

	nbr = net_ipv6_nbr_add(outbound_if, &rp_nexthop, &nbr_ll, false,
			       NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Cannot seed outbound neighbor");

	route_eth_tx_capture.armed = true;
	route_eth_tx_capture.done = false;

	pkt = net_pkt_alloc_with_buffer(inbound_if, 64, NET_AF_INET6,
					NET_IPPROTO_ICMPV6, K_FOREVER);
	zassert_not_null(pkt, "Cannot allocate test packet");

	net_pkt_set_orig_iface(pkt, inbound_if);
	zassert_ok(net_ipv6_create(pkt, &rp_src, &rp_dst),
		   "Cannot create IPv6 header");
	zassert_ok(net_icmpv6_create(pkt, NET_ICMPV6_ECHO_REQUEST, 0),
		   "Cannot create ICMPv6 header");

	{
		uint8_t echo_data[4] = { 0x00, 0x01, 0x00, 0x01 };

		zassert_ok(net_pkt_write(pkt, echo_data, sizeof(echo_data)),
			   "Cannot write ICMPv6 payload");
	}
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);
	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IPV6);

	net_linkaddr_copy(net_pkt_lladdr_src(pkt), &inbound_ll);

	ret = net_route_ipv6_packet(pkt, &rp_nexthop);
	zassert_ok(ret, "net_route_ipv6_packet failed (%d)", ret);
	zassert_ok(k_sem_take(&route_eth_send_sem, K_SECONDS(1)),
		  "Timed out waiting for outbound send");
	zassert_true(route_eth_tx_capture.done,
		     "Packet should be sent on outbound nexthop iface");
	zassert_equal_ptr(route_eth_tx_capture.iface, outbound_if,
			  "Packet should be sent on outbound iface");
	zassert_mem_equal(route_eth_tx_capture.ll_src, outbound_ll->addr, outbound_ll->len,
			  "LL src should be outbound MAC, not inbound");
	zassert_false(memcmp(route_eth_tx_capture.ll_src, inbound_ll.addr,
			     inbound_ll.len) == 0,
		      "LL src must not stay as inbound MAC");

	route_eth_tx_capture.armed = false;
	net_ipv6_nbr_rm(outbound_if, &rp_nexthop);
}

/*
 * Forwarding to a next hop that is not yet in the neighbor cache must not drop
 * the packet: net_route_ipv6_packet() clears the received LL dest so that the
 * send path solicits the next hop (one NS) and queues the packet, then it is
 * transmitted on the outbound (Ethernet) iface once the neighbor is resolved.
 */
ZTEST(route_packet_suite, test_route_forward_unresolved_nexthop_queues)
{
	struct net_if *inbound_if = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	struct net_if *outbound_if = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	struct net_route_entry *route;
	struct net_linkaddr nbr_ll;
	struct net_if_addr *ifaddr;
	struct net_ipv6_hdr *hdr;
	struct net_nbr *nbr;
	struct net_pkt *pkt;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_FORWARDING);

	zassert_not_null(inbound_if, "Inbound iface missing");
	zassert_not_null(outbound_if, "Outbound iface missing");

	/* The Ethernet test iface is created down and with NET_IF_IPV6_NO_ND
	 * set; bring it fully up and enable ND so the forwarding path solicits
	 * the unresolved next hop.
	 */
	net_if_carrier_on(outbound_if);
	(void)net_if_up(outbound_if);
	net_if_flag_clear(outbound_if, NET_IF_IPV6_NO_ND);

	/* The outbound iface needs a source address for the solicitation. */
	ifaddr = net_if_ipv6_addr_add(outbound_if, &rp_src, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add IPv6 address to outbound iface");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	/* Route forward_dest_addr via the unresolved next hop on the Eth iface. */
	route = net_route_ipv6_add(outbound_if, &forward_dest_addr, 128,
				   &rp_nexthop,
				   NET_IPV6_ND_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Forwarding route add failed");

	net_ipv6_nbr_rm(outbound_if, &rp_nexthop);

	nbr_ll.len = sizeof(struct net_eth_addr);
	nbr_ll.type = NET_LINK_ETHERNET;
	nbr_ll.addr[0] = 0x02;
	nbr_ll.addr[1] = 0x00;
	nbr_ll.addr[2] = 0x5E;
	nbr_ll.addr[3] = 0x00;
	nbr_ll.addr[4] = 0x53;
	nbr_ll.addr[5] = 0x77;

	/* Minimal, fully contiguous IPv6 packet, built like the dummy
	 * forwarding tests so the ND send path can re-read the header.
	 */
	pkt = net_pkt_alloc_with_buffer(inbound_if, sizeof(struct net_ipv6_hdr),
					NET_AF_INET6, NET_IPV6_NEXTHDR_NONE,
					K_NO_WAIT);
	zassert_not_null(pkt, "Forwarding packet alloc failed");

	hdr = (struct net_ipv6_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv6_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv6 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vtc = 0x60;
	hdr->len = 0U;
	hdr->nexthdr = NET_IPV6_NEXTHDR_NONE;
	hdr->hop_limit = 2U;
	net_ipv6_addr_copy_raw(hdr->src, forward_src_addr.s6_addr);
	net_ipv6_addr_copy_raw(hdr->dst, forward_dest_addr.s6_addr);

	/* Received on the dummy iface, forwarded towards the Ethernet iface
	 * whose next hop is unresolved.
	 */
	zassert_ok(net_recv_data(inbound_if, pkt), "Forwarding receive failed");

	/* net_recv_data() is asynchronous: let the RX thread forward the
	 * packet, run the ND send path and solicit the next hop (one NS).
	 */
	k_sleep(K_MSEC(10));

	/* The unresolved next hop must now exist (INCOMPLETE) with the
	 * forwarded packet queued behind the outstanding NS.
	 */
	nbr = net_ipv6_nbr_lookup(outbound_if, &rp_nexthop);
	zassert_not_null(nbr, "Next hop not created by forwarding NS");

	/* Arm the capture now so we only observe the queued DATA packet being
	 * flushed, not the NS that was already sent to solicit the neighbor.
	 */
	route_eth_tx_capture.armed = true;
	route_eth_tx_capture.done = false;

	/* Resolve the neighbor (as an arriving NA would); flush pending queue. */
	nbr = net_ipv6_nbr_add(outbound_if, &rp_nexthop, &nbr_ll, false,
				NET_IPV6_NBR_STATE_REACHABLE);
	zassert_not_null(nbr, "Cannot resolve outbound neighbor");

	zassert_ok(k_sem_take(&route_eth_send_sem, K_SECONDS(1)),
		   "Queued forwarded packet was not sent after resolution");
	zassert_true(route_eth_tx_capture.done,
		     "Forwarded packet should be sent once next hop resolved");
	zassert_equal_ptr(route_eth_tx_capture.iface, outbound_if,
			  "Forwarded packet should egress on outbound iface");

	route_eth_tx_capture.armed = false;
	net_ipv6_nbr_rm(outbound_if, &rp_nexthop);
	(void)net_route_ipv6_del(route);
	net_if_flag_set(outbound_if, NET_IF_IPV6_NO_ND);
	net_if_ipv6_addr_rm(outbound_if, &rp_src);
}

ZTEST_SUITE(route_packet_suite, NULL, NULL, NULL, NULL, NULL);

#endif /* CONFIG_NET_L2_ETHERNET && !CONFIG_ETH_DRIVER */
