/*
 * Copyright (c) 2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_stats_sample, LOG_LEVEL_DBG);

#include <zephyr/kernel.h>
#include <errno.h>

#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/net_pkt_filter.h>

#include "net_sample_common.h"

#define MAX_INTERFACES 3

static struct net_if *interfaces[MAX_INTERFACES];

/* Interface match rule. The interface value is set at runtime in init_app() */
static NPF_IFACE_MATCH(match_iface_vlan1, NULL);
static NPF_IFACE_MATCH(match_iface_vlan2, NULL);
static NPF_IFACE_MATCH(match_iface_eth, NULL);

/* Match ethernet packets for the precision time protocol (PTP) */
static NPF_ETH_TYPE_MATCH(match_ptype_ptp, NET_ETH_PTYPE_PTP);
/* Match ethernet packets for the virtual local area network (VLAN) */
static NPF_ETH_TYPE_MATCH(match_ptype_vlan, NET_ETH_PTYPE_VLAN);
/* Match max size rule */
static NPF_SIZE_MAX(match_smaller_200, 200);
/* Match min size rule */
static NPF_SIZE_MIN(match_bigger_100, 100);
/* Match virtual internet protocol traffic */
static NPF_ETH_VLAN_TYPE_MATCH(match_ipv4_vlan, NET_ETH_PTYPE_IP);
/* Match virtual address resolution protocol (ARP) traffic */
static NPF_ETH_VLAN_TYPE_MATCH(match_arp_vlan, NET_ETH_PTYPE_ARP);
/* Match virtual internet protocol version 6 traffic */
static NPF_ETH_VLAN_TYPE_MATCH(match_ipv6_vlan, NET_ETH_PTYPE_IPV6);
/* Match UDP datagrams to the port that the second VLAN interface must not serve */
static NPF_UDP_DST_PORT_MATCH(match_udp_blocked_port, 4242);
/* Match TCP connection requests: the SYN flag is set and the ACK flag is not */
static NPF_TCP_FLAGS_MATCH(match_tcp_conn_request, NPF_TCP_FLAG_SYN | NPF_TCP_FLAG_ACK,
			   NPF_TCP_FLAG_SYN);
/* Match TCP segments to the port that does not accept connections */
static NPF_TCP_DST_PORT_MATCH(match_tcp_blocked_port, 8080);
/* Match UDP datagrams to the port that is for one host only */
static NPF_UDP_DST_PORT_MATCH(match_udp_peer_port, 5000);
/* Match ICMPv4 echo requests */
static NPF_ICMPV4_TYPE_MATCH(match_icmpv4_echo_req, NET_ICMPV4_ECHO_REQUEST);
/* Match ICMPv6 echo requests */
static NPF_ICMPV6_TYPE_MATCH(match_icmpv6_echo_req, NET_ICMPV6_ECHO_REQUEST);
/* Match ICMPv6 router advertisements */
static NPF_ICMPV6_TYPE_MATCH(match_icmpv6_ra, NET_ICMPV6_RA);
/* Match the packets that are over a limit of 2 packets per second, which
 * a burst of up to 5 packets can exceed. There is one condition for the
 * ICMPv4 and one for the ICMPv6 echo requests, so that each has a limit
 * of its own.
 */
static NPF_RATE_LIMIT_OVER(match_icmpv4_echo_req_over_limit, 2, 1, 5);
static NPF_RATE_LIMIT_OVER(match_icmpv6_echo_req_over_limit, 2, 1, 5);
/* Match the fragments of IP packets */
static NPF_IP_FRAGMENT_MATCH(match_ip_fragment);

/* Allow all traffic to Ethernet interface */
static NPF_RULE(eth_iface_rule, NET_OK, match_iface_eth);
/* Maximal priority for ptp traffic */
static NPF_PRIORITY(eth_priority_ptp, NET_PRIORITY_NC, match_iface_eth, match_ptype_ptp);
/* Prioritize VLAN traffic on Ethernet interface */
static NPF_PRIORITY(eth_priority_vlan, NET_PRIORITY_EE, match_iface_eth, match_ptype_vlan);
/* Deprioritize all other traffic */
static NPF_PRIORITY(eth_priority_default, NET_PRIORITY_BK, match_iface_eth);

/* Allow only small ipv4 packets to the first VLAN interface */
static NPF_RULE(small_ipv4_pkt, NET_OK, match_iface_vlan1, match_ipv4_vlan, match_smaller_200);
/* Allow only ipv4 packets of minimum size to the second VLAN interface */
static NPF_RULE(large_ipv4_pkt, NET_OK, match_iface_vlan2, match_ipv4_vlan, match_bigger_100);
/* Allow ARP for both VLAN interfaces */
static NPF_RULE(arp_pkt_vlan1, NET_OK, match_iface_vlan1, match_arp_vlan);
static NPF_RULE(arp_pkt_vlan2, NET_OK, match_iface_vlan2, match_arp_vlan);
/* Allow IPv6 packets to the second VLAN interface */
static NPF_RULE(ipv6_pkt_vlan2, NET_OK, match_iface_vlan2, match_ipv6_vlan);
/* But give ARP the lowest priority */
static NPF_PRIORITY(arp_priority_vlan1, NET_PRIORITY_BK, match_iface_vlan1, match_arp_vlan);
static NPF_PRIORITY(arp_priority_vlan2, NET_PRIORITY_BK, match_iface_vlan2, match_arp_vlan);

/* Do not accept UDP datagrams to one port on the second VLAN interface */
static NPF_RULE(udp_port_vlan2_drop, NET_DROP, match_iface_vlan2, match_udp_blocked_port);
/* Do not accept TCP connections to one port */
static NPF_RULE(tcp_conn_request_drop, NET_DROP, match_tcp_conn_request,
		match_tcp_blocked_port);
/* Do not answer ping requests on the second VLAN interface */
static NPF_RULE(echo_req_vlan2_drop, NET_DROP, match_iface_vlan2, match_icmpv4_echo_req);
/* Do not let a router configure the Ethernet interface */
static NPF_RULE(ra_eth_drop, NET_DROP, match_iface_eth, match_icmpv6_ra);
/* Do not answer more ping requests than the limit allows. The rate limit
 * condition is the last one of each rule, so that it only counts ping
 * requests.
 */
static NPF_RULE(echo_req_over_limit_drop, NET_DROP, match_icmpv4_echo_req,
		match_icmpv4_echo_req_over_limit);
static NPF_RULE(echo_req_ipv6_over_limit_drop, NET_DROP, match_icmpv6_echo_req,
		match_icmpv6_echo_req_over_limit);

/* Block IPv4 or IPv6 packets from only these addresses */
#define PEER1_IPV4_ADDR_INIT {{{ 192, 0, 2, 2 }}}
#define PEER2_IPV4_ADDR_INIT {{{ 198, 51, 100, 3 }}}
#define PEER1_IPV6_ADDR_INIT \
	{{{ 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,	0, 0, 0, 0, 0, 0, 0, 0x02 }}}
#define PEER2_IPV6_ADDR_INIT \
	{{{ 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,	0, 0, 0, 0, 0x1, 0, 0, 0x02 }}}

static struct net_in_addr peer_ipv4_addr[] = {
	[0] = PEER1_IPV4_ADDR_INIT,
	[1] = PEER2_IPV4_ADDR_INIT,
};

static struct net_in6_addr peer_ipv6_addr[] = {
	[0] = PEER1_IPV6_ADDR_INIT,
	[1] = PEER2_IPV6_ADDR_INIT,
};

static NPF_IP_SRC_ADDR_BLOCKLIST(ipv4_src_block,
				 peer_ipv4_addr, ARRAY_SIZE(peer_ipv4_addr),
				 NET_AF_INET);
static NPF_IP_SRC_ADDR_BLOCKLIST(ipv6_src_block,
				 peer_ipv6_addr, ARRAY_SIZE(peer_ipv6_addr),
				 NET_AF_INET6);
static NPF_RULE(ipv4_addr_block, NET_OK, ipv4_src_block);
static NPF_RULE(ipv6_addr_block, NET_OK, ipv6_src_block);
/* Do not accept fragmented IPv4 packets on the second VLAN interface. The
 * rule is for the IPv4 rule list, which is evaluated for each fragment
 * before the packet is reassembled.
 */
static NPF_RULE(ipv4_fragment_vlan2_drop, NET_DROP, match_iface_vlan2, match_ip_fragment);

/* The IPv4 and the IPv6 address of the only host that may send UDP
 * datagrams to port 5000, the peer on the second VLAN
 */
#define UDP_PEER_IPV4_ADDR_INIT {{{203, 0, 113, 2}}}
#define UDP_PEER_IPV6_ADDR_INIT \
	{{{0x20, 0x01, 0x0d, 0xb8, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02}}}

static struct net_in_addr udp_peer_ipv4_addr[] = {
	UDP_PEER_IPV4_ADDR_INIT,
};
static struct net_in6_addr udp_peer_ipv6_addr[] = {
	UDP_PEER_IPV6_ADDR_INIT,
};

/* Match the packets that are not from the UDP peer. Each condition only
 * restricts the packets of its address family and is true for the
 * packets of the other one, so both can be in one rule.
 */
static NPF_IP_SRC_ADDR_BLOCKLIST(match_src_not_udp_peer_ipv4, udp_peer_ipv4_addr,
				 ARRAY_SIZE(udp_peer_ipv4_addr), NET_AF_INET);
static NPF_IP_SRC_ADDR_BLOCKLIST(match_src_not_udp_peer_ipv6, udp_peer_ipv6_addr,
				 ARRAY_SIZE(udp_peer_ipv6_addr), NET_AF_INET6);
/* Do not accept UDP datagrams to one port from any host but the peer on the second VLAN */
static NPF_RULE(udp_port_not_peer_drop, NET_DROP, match_udp_peer_port,
		match_src_not_udp_peer_ipv4, match_src_not_udp_peer_ipv6);

/* Rules for other upper layer protocols like UDP or TCP */
/* The pkt_counter is used to count the packets in the handler. It is optional
 * and it is up to the application how to use it.
 */
static int user_data_pkt_counter;

static bool handler_local_in(struct net_pkt *pkt, void *user_data)
{
	int *pkt_counter = (int *)user_data;

	if (pkt_counter != NULL) {
		(*pkt_counter)++;

		LOG_DBG("Local-in packets: %d", *pkt_counter);
	} else {
		LOG_DBG("Local-in packet");
	}

	/* We can evaluate the packet here and return true/false based on that.
	 * For this sample, we return false for all the received packets: the
	 * rule of this handler then does not match, and the rules that follow
	 * it decide what happens to the packet.
	 */

	return false;
}

/* Note that the user_data argument is optional and can be NULL */
static NPF_LOCAL_IN_MATCH(local_in_match, handler_local_in, &user_data_pkt_counter);
static NPF_RULE(local_in_rule, NET_OK, local_in_match);

static void iface_cb(struct net_if *iface, void *user_data)
{
	int count = 0;

	ARG_UNUSED(user_data);

	ARRAY_FOR_EACH(interfaces, i) {
		if (interfaces[i] == NULL) {
			interfaces[i] = iface;
			return;
		}

		count++;
	}

	LOG_ERR("Too many interfaces %d (max is %d)", count, MAX_INTERFACES);
}

static void init_app(void)
{
	struct net_if *iface, *eth = NULL, *vlan1 = NULL, *vlan2 = NULL;
	int found = 0;

	ARRAY_FOR_EACH(interfaces, i) {
		if (interfaces[i] == NULL) {
			continue;
		}

		iface = interfaces[i];

		if (net_eth_is_vlan_interface(iface)) {
			if (vlan1 == NULL) {
				vlan1 = iface;
			} else if (vlan2 == NULL) {
				vlan2 = iface;
			}
		} else if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
			eth = iface;
		} else {
			continue;
		}

		found++;
	}

	if (found == 0) {
		LOG_ERR("No interfaces found");
		return;
	}

	match_iface_vlan1.iface = vlan1;
	match_iface_vlan2.iface = vlan2;
	match_iface_eth.iface = eth;

	/* The sample will setup the Ethernet interface and two VLAN
	 * optional interfaces (if VLAN is enabled).
	 * We allow all traffic to the Ethernet interface, but have
	 * filters for the VLAN interfaces and check IPv4 and IPv6 source addresses.
	 *
	 * First append the priority rules, so that they get evaluated before
	 * deciding on the final verdict for the packet.
	 */
	if (IS_ENABLED(CONFIG_NET_SAMPLE_USE_PACKET_PRIORITIES)) {
		LOG_INF("Using packet priorities");

		npf_append_recv_rule(&eth_priority_default);
		npf_append_recv_rule(&eth_priority_ptp);
		npf_append_recv_rule(&eth_priority_vlan);
		npf_append_recv_rule(&arp_priority_vlan1);
		npf_append_recv_rule(&arp_priority_vlan2);
	} else {
		LOG_INF("Packet priorities are disabled");
	}

	/* We allow small IPv4 packets to the VLAN interface 1 */
	npf_append_recv_rule(&small_ipv4_pkt);

	/* We allow large IPv4 packets to the VLAN interface 2 */
	npf_append_recv_rule(&large_ipv4_pkt);

	/* We allow all traffic to the Ethernet interface */
	npf_append_recv_rule(&eth_iface_rule);

	/* We allow ARP traffic to both VLAN interfaces */
	npf_append_recv_rule(&arp_pkt_vlan1);
	npf_append_recv_rule(&arp_pkt_vlan2);

	/* We allow IPv6 traffic to the VLAN interface 2 */
	npf_append_recv_rule(&ipv6_pkt_vlan2);

	/* The remaining packets that do not match are dropped */
	npf_append_recv_rule(&npf_default_drop);

	/* We drop the fragments of IPv4 packets received from the VLAN
	 * interface 2, so that no fragmented IPv4 packet is reassembled there.
	 * Fragmented IPv6 packets are still accepted.
	 */
	npf_append_ipv4_recv_rule(&ipv4_fragment_vlan2_drop);

	/* We block packets from specific IPv4 addresses */
	npf_append_ipv4_recv_rule(&ipv4_addr_block);

	/* We block packets from specific IPv6 addresses */
	npf_append_ipv6_recv_rule(&ipv6_addr_block);

	/* Catch other upper layer protocols like UDP / TCP. This rule comes
	 * first, so that its handler is called for every packet before the
	 * rules below decide what happens to it.
	 */
	npf_append_local_in_recv_rule(&local_in_rule);

	/* We drop the UDP datagrams to port 4242 that are received from the
	 * VLAN interface 2 and the TCP connection requests to port 8080. We
	 * drop the UDP datagrams to port 5000 that are not from the one host
	 * that may send them.
	 */
	npf_append_local_in_recv_rule(&udp_port_vlan2_drop);
	npf_append_local_in_recv_rule(&tcp_conn_request_drop);
	npf_append_local_in_recv_rule(&udp_port_not_peer_drop);

	/* We also drop ping requests received from the VLAN interface 2, and
	 * router advertisements received from the Ethernet interface: a router
	 * on that network cannot configure the interface, while a router on
	 * the VLAN interface 2 can.
	 */
	npf_append_local_in_recv_rule(&echo_req_vlan2_drop);
	npf_append_local_in_recv_rule(&ra_eth_drop);

	/* We answer a limited rate of ping requests only, with a limit for
	 * IPv4 and another one for IPv6. The IPv4 ping requests received from
	 * the VLAN interface 2 were dropped by the rule above and are not
	 * counted.
	 */
	npf_append_local_in_recv_rule(&echo_req_over_limit_drop);
	npf_append_local_in_recv_rule(&echo_req_ipv6_over_limit_drop);

	/* The remaining packets are accepted */
	npf_append_local_in_recv_rule(&npf_default_ok);
}

int main(void)
{
	net_if_foreach(iface_cb, interfaces);

	init_vlan();
	init_app();

	return 0;
}
