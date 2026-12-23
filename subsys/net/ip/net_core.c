/** @file
 * @brief Network initialization
 *
 * Initialize the network IP stack. Create one thread for reading data
 * from IP stack and passing that data to applications (Rx thread).
 */

/*
 * Copyright (c) 2016 Intel Corporation
 * Copyright (c) 2025 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_core, CONFIG_NET_CORE_LOG_LEVEL);

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/tracing/tracing.h>
#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <string.h>
#include <errno.h>

#include <zephyr/net/conn_mgr_connectivity.h>
#include <zephyr/net/ipv4_autoconf.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/net/gptp.h>
#include <zephyr/net/websocket.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_8021x.h>
#if defined(CONFIG_NET_DSA)
#include <zephyr/net/dsa_core.h>
#endif
#include <zephyr/net/capture.h>

#if defined(CONFIG_NET_LLDP)
#include <zephyr/net/lldp.h>
#endif

#include "net_private.h"
#include "shell/net_shell.h"

#include "dplpmtud_internal.h"
#include "pmtu.h"

#include "icmpv6.h"
#include "ipv6.h"

#include "icmpv4.h"
#include "ipv4.h"

#include "dhcpv4/dhcpv4_internal.h"
#include "dhcpv6/dhcpv6_internal.h"

#include "route_ipv4.h"
#include "route_ipv6.h"

#include "packet_socket.h"
#include "canbus_socket.h"

#include "connection.h"
#include "udp_internal.h"
#include "tcp_internal.h"

#include "net_stats.h"
#include "gro.h"

#include "../l2/ethernet/arp.h"

K_DEDICATED_WORK_QUEUE_DEFINE(net, NET);

#if defined(CONFIG_NET_NATIVE)
/* The Ethernet L2 sets the family of the frames of the IPv4 and IPv6 EtherTypes. Any other
 * frame it passes on, such as one an L3 handler leaves to the packet sockets or one of an
 * unrecognized EtherType, does not carry IP, whatever its payload looks like.
 */
static bool l2_passed_non_ip(const struct net_l2 *l2, uint8_t family)
{
#if defined(CONFIG_NET_L2_ETHERNET)
	return l2 == &NET_L2_GET_NAME(ETHERNET) && family != NET_AF_INET &&
	       family != NET_AF_INET6;
#else
	ARG_UNUSED(l2);
	ARG_UNUSED(family);

	return false;
#endif
}

/* Pass a packet that the L2 has processed to the IP layer of its version */
static enum net_verdict ip_input(struct net_pkt *pkt)
{
	/* IP version and header length. */
	uint8_t vtc_vhl = NET_IPV6_HDR(pkt)->vtc & 0xf0;

	if (IS_ENABLED(CONFIG_NET_IPV6) && vtc_vhl == 0x60) {
		return net_ipv6_input(pkt);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && vtc_vhl == 0x40) {
		return net_ipv4_input(pkt);
	}

	NET_DBG("Unknown IP family packet (0x%x)", NET_IPV6_HDR(pkt)->vtc & 0xf0);
	net_stats_update_ip_errors_protoerr(net_pkt_iface(pkt));
	net_stats_update_ip_errors_vhlerr(net_pkt_iface(pkt));
	return NET_DROP;
}

static inline enum net_verdict process_data(struct net_pkt *pkt, struct net_gro *gro)
{
	const struct net_l2 *l2 = NULL;

	net_packet_socket_input(pkt, ETH_P_ALL, NET_SOCK_RAW);

	/* If there is no data, then drop the packet. */
	if (!pkt->frags) {
		NET_DBG("Corrupted packet (frags %p)", pkt->frags);
		net_stats_update_processing_error(net_pkt_iface(pkt));

		return NET_DROP;
	}

	if (!net_pkt_is_l2_processed(pkt)) {
		enum net_verdict verdict;

		/* The L2 can move the packet to another interface, such as a VLAN one */
		l2 = net_if_l2(net_pkt_iface(pkt));

		verdict = net_if_recv_data(net_pkt_iface(pkt), pkt);
		if (verdict != NET_CONTINUE) {
			if (verdict == NET_DROP) {
				NET_DBG("Packet %p discarded by L2", pkt);
				net_stats_update_processing_error(
							net_pkt_iface(pkt));
			}

			return verdict;
		}
	}

	net_pkt_set_l2_processed(pkt, true);

	/* L2 has modified the buffer starting point, it is easier
	 * to re-initialize the cursor rather than updating it.
	 */
	net_pkt_cursor_init(pkt);

	if (IS_ENABLED(CONFIG_NET_SOCKETS_PACKET_DGRAM)) {
		net_packet_socket_input(pkt, net_pkt_ll_proto_type(pkt), NET_SOCK_DGRAM);
	}

	uint8_t family = net_pkt_family(pkt);

	if (l2_passed_non_ip(l2, family)) {
		NET_DBG("Frame of EtherType 0x%04x is not IP, pkt %p dropped",
			net_pkt_ll_proto_type(pkt), pkt);
		return NET_DROP;
	}

	if (IS_ENABLED(CONFIG_NET_IP) && (family == NET_AF_INET || family == NET_AF_INET6 ||
					  family == NET_AF_UNSPEC || family == NET_AF_PACKET)) {
		if (gro != NULL && net_gro_receive(gro, pkt)) {
			/* Held back to be merged, or merged already */
			return NET_OK;
		}

		return ip_input(pkt);
	} else if (IS_ENABLED(CONFIG_NET_SOCKETS_CAN) && family == NET_AF_CAN) {
		return net_canbus_socket_input(pkt);
	}

	NET_DBG("Unknown protocol family packet (0x%x)", family);
	return NET_DROP;
}

static void processing_verdict(struct net_pkt *pkt, enum net_verdict verdict, struct net_gro *gro)
{
	/* If we have a tunneling packet, feed it back to the stack */
	while (IS_ENABLED(CONFIG_NET_L2_VIRTUAL) && verdict == NET_CONTINUE) {
		verdict = process_data(pkt, gro);
	}

	switch (verdict) {
	case NET_OK:
		NET_DBG("Consumed pkt %p", pkt);
		break;
	case NET_CONTINUE:
	case NET_DROP:
	default:
		NET_DBG("Dropping pkt %p", pkt);
		net_pkt_unref(pkt);
		break;
	}
}

static void processing_data(struct net_pkt *pkt, struct net_gro *gro)
{
	processing_verdict(pkt, process_data(pkt, gro), gro);
}

#if defined(CONFIG_NET_GRO)
void net_core_gro_ip_input(struct net_pkt *pkt)
{
	net_pkt_cursor_init(pkt);

	/* Nothing is held back from a packet that a flush passes on, so
	 * that the flush does not change the table it walks.
	 */
	processing_verdict(pkt, ip_input(pkt), NULL);
}
#endif /* CONFIG_NET_GRO */

/* Things to setup after we are able to RX and TX */
static void net_post_init(void)
{
#if defined(CONFIG_NET_ARP)
	net_arp_init();
#endif
#if defined(CONFIG_NET_GPTP)
	net_gptp_init();
#endif
}

static inline void copy_ll_addr(struct net_pkt *pkt)
{
	struct net_linkaddr *lladdr_if = net_pkt_lladdr_if(pkt);

	NET_ASSERT(lladdr_if != NULL);

	memcpy(net_pkt_lladdr_src(pkt), lladdr_if, sizeof(struct net_linkaddr));
	memcpy(net_pkt_lladdr_dst(pkt), lladdr_if, sizeof(struct net_linkaddr));
}

/* Fail the send here rather than have the packet dropped later in L2, which
 * the sender would never hear about. A packet with its link address or next
 * hop already given needs no next hop looked up.
 */
static bool ipv4_pkt_has_next_hop(struct net_pkt *pkt)
{
	struct net_if *iface = net_pkt_iface(pkt);
	struct net_in_addr src;
	struct net_in_addr dst;

	if (net_pkt_lladdr_dst(pkt)->len != 0U ||
	    net_pkt_ipv4_ll_resolve_addr(pkt) != NULL) {
		return true;
	}

	/* A VLAN interface passes its packets on to the Ethernet interface
	 * it is attached to, through here again and with the VLAN tag set.
	 * ARP resolves them on the VLAN interface, so look there.
	 */
	if (IS_ENABLED(CONFIG_NET_VLAN) &&
	    net_pkt_vlan_tag(pkt) != NET_VLAN_TAG_UNSPEC &&
	    net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		iface = net_eth_get_vlan_iface(iface, net_pkt_vlan_tag(pkt));
	}

	net_ipv4_addr_copy_raw(src.s4_addr, NET_IPV4_HDR(pkt)->src);
	net_ipv4_addr_copy_raw(dst.s4_addr, NET_IPV4_HDR(pkt)->dst);

	if (!net_ipv4_has_next_hop(iface, &src, &dst)) {
		NET_DBG("DROP: no next hop for %s", net_sprint_ipv4_addr(&dst));
		return false;
	}

	return true;
}

/* Check if the IPv{4|6} addresses are proper. As this can be expensive,
 * make this optional. We still check the IPv4 TTL and IPv6 hop limit
 * if the corresponding protocol family is enabled.
 */
static inline int check_ip(struct net_pkt *pkt)
{
	uint8_t family;
	int ret;

	if (!IS_ENABLED(CONFIG_NET_IP)) {
		return 0;
	}

	family = net_pkt_family(pkt);
	ret = 0;

	if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6 &&
	    net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_IPV6) {
		/* Drop IPv6 packet if hop limit is 0 */
		if (NET_IPV6_HDR(pkt)->hop_limit == 0) {
			NET_DBG("DROP: IPv6 hop limit");
			ret = -ENOMSG; /* silently drop the pkt, not an error */
			goto drop;
		}

		if (!IS_ENABLED(CONFIG_NET_IP_ADDR_CHECK)) {
			return 0;
		}

#if defined(CONFIG_NET_LOOPBACK)
		/* If loopback driver is enabled, then send packets to it
		 * as the address check is not needed.
		 */
		if (net_if_l2(net_pkt_iface(pkt)) == &NET_L2_GET_NAME(DUMMY)) {
			return 0;
		}
#endif
		if (net_ipv6_addr_cmp_raw(NET_IPV6_HDR(pkt)->dst,
					  (const uint8_t *)net_ipv6_unspecified_address())) {
			NET_DBG("DROP: IPv6 dst address missing");
			ret = -EADDRNOTAVAIL;
			goto drop;
		}

		/* If the destination address is our own, then route it
		 * back to us (if it is not already forwarded).
		 */
		if ((net_ipv6_is_addr_loopback_raw(NET_IPV6_HDR(pkt)->dst) ||
		    net_ipv6_is_my_addr_raw(NET_IPV6_HDR(pkt)->dst)) &&
		    !net_pkt_forwarding(pkt)) {
			struct net_in6_addr addr;

			/* Swap the addresses so that in receiving side
			 * the packet is accepted.
			 */
			net_ipv6_addr_copy_raw((uint8_t *)&addr, NET_IPV6_HDR(pkt)->src);
			net_ipv6_addr_copy_raw(NET_IPV6_HDR(pkt)->src,
					       NET_IPV6_HDR(pkt)->dst);
			net_ipv6_addr_copy_raw(NET_IPV6_HDR(pkt)->dst, (uint8_t *)&addr);

			net_pkt_set_ll_proto_type(pkt, ETH_P_IPV6);
			copy_ll_addr(pkt);

			return 1;
		}

		/* If the destination address is interface local scope
		 * multicast address, then loop the data back to us.
		 * The FF01:: multicast addresses are only meant to be used
		 * in local host, so this is similar as how ::1 unicast
		 * addresses are handled. See RFC 3513 ch 2.7 for details.
		 */
		if (net_ipv6_is_addr_mcast_iface_raw(NET_IPV6_HDR(pkt)->dst)) {
			NET_DBG("IPv6 interface scope mcast dst address");
			return 1;
		}

		/* The source check must be done after the destination check
		 * as having src ::1 is perfectly ok if dst is ::1 too.
		 */
		if (net_ipv6_is_addr_loopback_raw(NET_IPV6_HDR(pkt)->src)) {
			NET_DBG("DROP: IPv6 loopback src address");
			ret = -EADDRNOTAVAIL;
			goto drop;
		}

	} else if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET &&
		   net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_IP) {
		/* Drop IPv4 packet if ttl is 0 */
		if (NET_IPV4_HDR(pkt)->ttl == 0) {
			NET_DBG("DROP: IPv4 ttl");
			ret = -ENOMSG; /* silently drop the pkt, not an error */
			goto drop;
		}

		if (!IS_ENABLED(CONFIG_NET_IP_ADDR_CHECK)) {
			if (!ipv4_pkt_has_next_hop(pkt)) {
				ret = -ENETUNREACH;
				goto drop;
			}

			return 0;
		}

#if defined(CONFIG_NET_LOOPBACK)
		/* If loopback driver is enabled, then send packets to it
		 * as the address check is not needed.
		 */
		if (net_if_l2(net_pkt_iface(pkt)) == &NET_L2_GET_NAME(DUMMY)) {
			return 0;
		}
#endif
		if (net_ipv4_addr_cmp_raw(NET_IPV4_HDR(pkt)->dst,
					  net_ipv4_unspecified_address()->s4_addr)) {
			NET_DBG("DROP: IPv4 dst address missing");
			ret = -EADDRNOTAVAIL;
			goto drop;
		}

		/* If the destination address is our own, then route it
		 * back to us. The limited broadcast address is never our own.
		 * The address lookup comes before the subnet broadcast check:
		 * that check takes the interface lock, and it is necessary only
		 * when the destination is one of our addresses.
		 */
		if (net_ipv4_is_addr_loopback_raw(NET_IPV4_HDR(pkt)->dst) ||
		    (!net_ipv4_addr_cmp_raw(NET_IPV4_HDR(pkt)->dst,
					    net_ipv4_broadcast_address()->s4_addr) &&
		     net_if_ipv4_addr_lookup_raw(NET_IPV4_HDR(pkt)->dst, NULL) != NULL &&
		     net_ipv4_is_addr_bcast_raw(net_pkt_iface(pkt),
						NET_IPV4_HDR(pkt)->dst) == false)) {
			struct net_in_addr addr;

			/* Swap the addresses so that in receiving side
			 * the packet is accepted.
			 */
			net_ipv4_addr_copy_raw((uint8_t *)&addr, NET_IPV4_HDR(pkt)->src);
			net_ipv4_addr_copy_raw(NET_IPV4_HDR(pkt)->src,
					       NET_IPV4_HDR(pkt)->dst);
			net_ipv4_addr_copy_raw(NET_IPV4_HDR(pkt)->dst, (uint8_t *)&addr);

			net_pkt_set_ll_proto_type(pkt, ETH_P_IP);
			copy_ll_addr(pkt);

			return 1;
		}

		/* The source check must be done after the destination check
		 * as having src 127.0.0.0/8 is perfectly ok if dst is in
		 * localhost subnet too.
		 */
		if (net_ipv4_is_addr_loopback_raw(NET_IPV4_HDR(pkt)->src)) {
			NET_DBG("DROP: IPv4 loopback src address");
			ret = -EADDRNOTAVAIL;
			goto drop;
		}

		if (!ipv4_pkt_has_next_hop(pkt)) {
			ret = -ENETUNREACH;
			goto drop;
		}
	}

	return ret;

drop:
	if (IS_ENABLED(CONFIG_NET_STATISTICS)) {
		if (family == NET_AF_INET6) {
			net_stats_update_ipv6_drop(net_pkt_iface(pkt));
		} else {
			net_stats_update_ipv4_drop(net_pkt_iface(pkt));
		}
	}

	return ret;
}

#if defined(CONFIG_NET_IPV4) || defined(CONFIG_NET_IPV6)
static inline bool process_multicast(struct net_pkt *pkt)
{
	struct net_context *ctx = net_pkt_context(pkt);
	net_sa_family_t family = net_pkt_family(pkt);

	if (ctx == NULL) {
		return false;
	}

#if defined(CONFIG_NET_IPV4)
	if (family == NET_AF_INET) {
		return net_ipv4_is_addr_mcast_raw(NET_IPV4_HDR(pkt)->dst) &&
		       net_context_get_ipv4_mcast_loop(ctx);
	}
#endif
#if defined(CONFIG_NET_IPV6)
	if (family == NET_AF_INET6) {
		return net_ipv6_is_addr_mcast_raw(NET_IPV6_HDR(pkt)->dst) &&
		       net_context_get_ipv6_mcast_loop(ctx);
	}
#endif
	return false;
}
#endif

static void net_queue_rx(struct net_if *iface, struct net_pkt *pkt);

static void gso_queue_rx(struct net_pkt *seg, void *user_data)
{
	ARG_UNUSED(user_data);

	net_queue_rx(net_pkt_iface(seg), seg);
}

#if defined(CONFIG_NET_IPV4) || defined(CONFIG_NET_IPV6)
/* Deliver a local copy of a multicast packet to our own listeners */
static void mcast_loop_deliver(struct net_pkt *clone, void *user_data)
{
	struct net_pkt *pkt = user_data;

	net_pkt_set_iface(clone, net_pkt_iface(pkt));
	/* The clone has no L2 header yet, so mark it as already
	 * processed. Otherwise the receive path passes it to the
	 * L2, which reads the network header as a link layer one
	 * and drops the packet.
	 */
	net_pkt_set_loopback(clone, true);
	net_pkt_set_l2_processed(clone, true);
	if (net_recv_data(net_pkt_iface(clone), clone) < 0) {
		if (IS_ENABLED(CONFIG_NET_STATISTICS)) {
			switch (net_pkt_family(pkt)) {
#if defined(CONFIG_NET_IPV4)
			case NET_AF_INET:
				net_stats_update_ipv4_sent(net_pkt_iface(pkt));
				break;
#endif
#if defined(CONFIG_NET_IPV6)
			case NET_AF_INET6:
				net_stats_update_ipv6_sent(net_pkt_iface(pkt));
				break;
#endif
			}
		}
		net_pkt_unref(clone);
	}
}
#endif

int net_try_send_data(struct net_pkt *pkt, k_timeout_t timeout)
{
	enum net_verdict verdict;
	struct net_if *iface;
	bool is_block = false;
	bool block_looped = false;
	int family;
	int status;
	int ret;

	SYS_PORT_TRACING_FUNC_ENTER(net, send_data, pkt);

	if (!pkt || !pkt->frags) {
		ret = -ENODATA;
		goto err;
	}

	if (!net_pkt_iface(pkt)) {
		ret = -EINVAL;
		goto err;
	}

	if (!net_if_is_up(net_pkt_iface(pkt))) {
		ret = -ENETDOWN;
		goto err;
	}

	net_pkt_trim_buffer(pkt);
	net_pkt_cursor_init(pkt);

	status = check_ip(pkt);
	if (status < 0) {
		/* Special handling for ENOMSG which is returned if packet
		 * TTL is 0 or hop limit is 0. This is not an error as it is
		 * perfectly valid case to set the limit to 0. In this case
		 * we just silently drop the packet by returning 0.
		 */
		if (status == -ENOMSG) {
			net_pkt_unref(pkt);
			ret = 0;
			goto err;
		}

		return status;
	} else if (status > 0) {
		/* Packet is destined back to us so send it directly
		 * to RX processing.
		 */
		NET_DBG("Loopback pkt %p back to us", pkt);
		net_pkt_set_loopback(pkt, true);
		net_pkt_set_l2_processed(pkt, true);

		/* A receiver never sees a block */
		if (net_pkt_gso_type(pkt) != NET_GSO_NONE) {
			ret = net_gso_segment(pkt, false, timeout, gso_queue_rx, NULL);
		} else {
			net_queue_rx(net_pkt_iface(pkt), pkt);
			ret = 0;
		}

		goto err;
	}

#if defined(CONFIG_NET_IPV4) || defined(CONFIG_NET_IPV6)
	if (process_multicast(pkt)) {
		if (net_pkt_gso_type(pkt) != NET_GSO_NONE) {
			block_looped = true;

			if (net_gso_segment(pkt, true, K_NO_WAIT, mcast_loop_deliver, pkt) < 0) {
				NET_DBG("Failed to segment multicast packet");
			}
		} else {
			struct net_pkt *clone = net_pkt_clone(pkt, K_NO_WAIT);

			if (clone != NULL) {
				mcast_loop_deliver(clone, pkt);
			} else {
				NET_DBG("Failed to clone multicast packet");
			}
		}
	}
#endif

	/* The pkt might contain garbage already after the call to
	 * net_if_try_send_data(), so do not use pkt after that call.
	 * Remember the iface and family for statistics update.
	 */
	if (IS_ENABLED(CONFIG_NET_STATISTICS)) {
		iface = net_pkt_iface(pkt);
		family = net_pkt_family(pkt);

		/* net_if_try_send_data() counts the datagrams of a block as
		 * they are queued.
		 */
		is_block = net_pkt_gso_type(pkt) != NET_GSO_NONE;
	}

	ret = -EIO;
	verdict = net_if_try_send_data_err(net_pkt_iface(pkt), pkt, timeout, &ret);
	if (verdict == NET_DROP) {
		/* -ENOBUFS makes the socket layer send the block again, and
		 * our own listeners would get it twice.
		 */
		if (block_looped && ret == -ENOBUFS) {
			ret = -ENOMEM;
		}

		goto err;
	}

	/* NET_CONTINUE means the packet was fragmented or is waiting for
	 * neighbor discovery. Each fragment, or the packet itself once the
	 * neighbor is known, comes back through this function and is counted
	 * then.
	 */
	if (IS_ENABLED(CONFIG_NET_STATISTICS) && verdict == NET_OK && !is_block) {
		switch (family) {
		case NET_AF_INET:
			net_stats_update_ipv4_sent(iface);
			break;
		case NET_AF_INET6:
			net_stats_update_ipv6_sent(iface);
			break;
		}
	}

	ret = 0;

err:
	SYS_PORT_TRACING_FUNC_EXIT(net, send_data, pkt, ret);

	return ret;
}

static void net_rx(struct net_if *iface, struct net_pkt *pkt, struct net_gro *gro)
{
	/* Only walk the fragment chain to get the packet length if
	 * someone is going to use it.
	 */
	if (IS_ENABLED(CONFIG_NET_STATISTICS) ||
	    CONFIG_NET_CORE_LOG_LEVEL >= LOG_LEVEL_DBG) {
		size_t pkt_len = net_pkt_get_len(pkt);

		NET_DBG("Received pkt %p len %zu", pkt, pkt_len);

		net_stats_update_bytes_recv(iface, pkt_len);
	}

	if (IS_ENABLED(CONFIG_NET_LOOPBACK)) {
#ifdef CONFIG_NET_L2_DUMMY
		if (net_if_l2(iface) == &NET_L2_GET_NAME(DUMMY)) {
			net_pkt_set_loopback(pkt, true);
			net_pkt_set_l2_processed(pkt, true);
		}
#endif
	}

	processing_data(pkt, gro);

	net_print_statistics();
	net_pkt_print();
}

/* The interface of the packet must not be unregistered while this runs. */
void net_process_rx_packet_gro(struct net_pkt *pkt, struct net_gro *gro)
{
	struct net_if *iface = net_pkt_iface(pkt);

	if (!net_if_is_registered(iface)) {
		net_pkt_unref(pkt);
		return;
	}

	net_pkt_set_rx_stats_tick(pkt, k_cycle_get_32());

	net_capture_pkt(iface, pkt);

	net_rx(iface, pkt, gro);
}

void net_process_rx_packet(struct net_pkt *pkt)
{
	net_process_rx_packet_gro(pkt, NULL);
}

static void net_queue_rx(struct net_if *iface, struct net_pkt *pkt)
{
	size_t len = IS_ENABLED(CONFIG_NET_STATISTICS) ? net_pkt_get_len(pkt) : 0;
	uint8_t prio = net_pkt_priority(pkt);
	uint8_t tc = net_rx_priority2tc(prio);

#if NET_TC_RX_COUNT > 1
	NET_DBG("TC %d with prio %d pkt %p", tc, prio, pkt);
#endif
	if (!net_if_users_get(iface)) {
		goto drop;
	}

	if (net_tc_rx_is_immediate(tc, prio)) {
		net_process_rx_packet(pkt);
		net_if_users_put(iface);
	} else {
		if (net_tc_submit_to_rx_queue(tc, pkt) != NET_OK) {
			net_if_users_put(iface);
			goto drop;
		}
	}

	net_stats_update_tc_recv_pkt(iface, tc);
	net_stats_update_tc_recv_bytes(iface, tc, len);
	net_stats_update_tc_recv_priority(iface, tc, prio);
	return;

drop:
	net_pkt_unref(pkt);
	net_stats_update_tc_recv_dropped(iface, tc);
	return;
}

/* Called by driver when a packet has been received */
int net_recv_data(struct net_if *iface, struct net_pkt *pkt)
{
	bool drop = false;
	int ret;
#if defined(CONFIG_NET_DSA)
	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		struct ethernet_context *eth_ctx = net_if_l2_data(iface);

		NET_ASSERT(eth_ctx != NULL);

		/* DSA driver handles first to untag and to redirect to user interface. */
		if (eth_ctx->dsa_port == DSA_CONDUIT_PORT) {
			iface = dsa_recv(iface, pkt);
		}
	}
#endif

	SYS_PORT_TRACING_FUNC_ENTER(net, recv_data, iface, pkt);

	if (!pkt || !iface) {
		ret = -EINVAL;
		goto err;
	}

	if (net_pkt_is_empty(pkt)) {
		ret = -ENODATA;
		goto err;
	}

	if (!net_if_flag_is_set(iface, NET_IF_UP)) {
		ret = -ENETDOWN;
		goto err;
	}

	if (!net_if_users_get(iface)) {
		ret = -ENETDOWN;
		goto err;
	}

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	NET_DBG("prio %d iface %p pkt %p len %zu", net_pkt_priority(pkt),
		iface, pkt, net_pkt_get_len(pkt));

	if (IS_ENABLED(CONFIG_NET_PKT_ORIG_IFACE)) {
		net_pkt_set_orig_iface(pkt, iface);
	}

	net_pkt_set_iface(pkt, iface);

	/* The checks below are for the frames of the L2 layer and look at their
	 * link layer header. A packet that the L2 has processed already does not
	 * have one: a looped back packet never had it, and the frames that a
	 * reassembled packet came in have passed the checks before.
	 */
	if (!net_pkt_is_l2_processed(pkt)) {
		if (net_eth_8021x_frame_blocked(iface, pkt)) {
			/* The frame of a port that is not authorized does not enter
			 * the stack: nothing gets it, not the packet capture nor the
			 * packet sockets either.
			 */
			NET_DBG("Port of iface %d not authorized, pkt %p dropped",
				net_if_get_by_iface(iface), pkt);
			drop = true;
		} else if (!net_pkt_filter_recv_ok(pkt)) {
			/* Silently drop the packet, but update the statistics in
			 * order to be able to monitor filter activity.
			 */
			net_stats_update_filter_rx_drop(net_pkt_iface(pkt));
			drop = true;
		}
	}

	if (drop) {
		net_pkt_unref(pkt);
	} else {
		net_queue_rx(iface, pkt);
	}

	net_if_users_put(iface);

	ret = 0;

err:
	SYS_PORT_TRACING_FUNC_EXIT(net, recv_data, iface, pkt, ret);

	return ret;
}

static inline void l3_init(void)
{
	net_pmtu_init();
	net_dplpmtud_init();
	net_icmpv4_init();
	net_icmpv6_init();
	net_ipv4_init();
	net_ipv6_init();

	if (IS_ENABLED(CONFIG_NET_UDP) ||
	    IS_ENABLED(CONFIG_NET_TCP) ||
	    IS_ENABLED(CONFIG_NET_SOCKETS_PACKET) ||
	    IS_ENABLED(CONFIG_NET_SOCKETS_CAN)) {
		net_conn_init();
	}

	net_tcp_init();

	net_route_ipv4_init();
	net_route_ipv6_init();

	NET_DBG("Network L3 init done");
}
#else /* CONFIG_NET_NATIVE */
#define l3_init(...)
#define net_post_init(...)
int net_try_send_data(struct net_pkt *pkt, k_timeout_t timeout)
{
	ARG_UNUSED(pkt);
	ARG_UNUSED(timeout);

	return -ENOTSUP;
}
int net_recv_data(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	return -ENOTSUP;
}
#endif /* CONFIG_NET_NATIVE */

static void init_rx_queues(void)
{
	net_tc_rx_init();

	/* Starting TX side. The ordering is important here and the TX
	 * can only be started when RX side is ready to receive packets.
	 */
	net_if_init();

	/* Things to init after network interface is initialized */
	net_post_init();
}

static inline void services_init(void)
{
	int status;

	socket_service_init();

	status = net_dhcpv4_init();
	if (status != 0) {
		return;
	}

	status = net_dhcpv6_init();
	if (status != 0) {
		return;
	}

	net_dhcpv4_server_init();

	dns_init_resolver();
	mdns_init_responder();

	websocket_init();

	net_coap_init();

	net_quic_init();

	net_shell_init();
}

static int net_init(void)
{
	net_hostname_init();

	NET_DBG("Priority %d", CONFIG_NET_INIT_PRIO);

	net_pkt_init();

	l3_init();

	net_mgmt_event_init();

	init_rx_queues();

	services_init();

	/* This will take all interfaces up, that have autostart enabled. */
	net_if_post_init();

	return 0;
}

SYS_INIT(net_init, POST_KERNEL, CONFIG_NET_INIT_PRIO);
