/** @file
 * @brief IPv4 related functions
 */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_ipv4, CONFIG_NET_IPV4_LOG_LEVEL);

#include <errno.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_stats.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/virtual.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ipv4_nat.h>
#include "net_private.h"
#include "connection.h"
#include "net_stats.h"
#include "icmpv4.h"
#include "igmp.h"
#include "udp_internal.h"
#include "tcp_internal.h"
#include "dhcpv4/dhcpv4_internal.h"
#include "ipv4.h"
#include "pmtu.h"
#include "route_ipv4.h"

BUILD_ASSERT(sizeof(struct net_in_addr) == NET_IPV4_ADDR_SIZE);

/* Timeout for various buffer allocations in this file. */
#define NET_BUF_TIMEOUT K_MSEC(50)

int net_ipv4_create_full(struct net_pkt *pkt,
			 const struct net_in_addr *src,
			 const struct net_in_addr *dst,
			 uint8_t tos,
			 uint16_t id,
			 uint8_t flags,
			 uint16_t offset)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	struct net_ipv4_hdr *ipv4_hdr;

	ipv4_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (!ipv4_hdr) {
		return -ENOBUFS;
	}

	ipv4_hdr->vhl       = 0x45;
	ipv4_hdr->tos       = tos;
	ipv4_hdr->len       = 0U;
	ipv4_hdr->id[0]     = id >> 8;
	ipv4_hdr->id[1]     = id;
	ipv4_hdr->offset[0] = (offset >> 8) | (flags << 5);
	ipv4_hdr->offset[1] = offset;

	ipv4_hdr->ttl = net_pkt_ipv4_ttl(pkt);
	if (ipv4_hdr->ttl == 0U) {
		if (net_ipv4_is_addr_mcast(dst)) {
			if (net_pkt_context(pkt) != NULL) {
				ipv4_hdr->ttl =
					net_context_get_ipv4_mcast_ttl(net_pkt_context(pkt));
			} else {
				ipv4_hdr->ttl = net_if_ipv4_get_mcast_ttl(net_pkt_iface(pkt));
			}
		} else {
			if (net_pkt_context(pkt) != NULL) {
				ipv4_hdr->ttl =
					net_context_get_ipv4_ttl(net_pkt_context(pkt));
			} else {
				ipv4_hdr->ttl = net_if_ipv4_get_ttl(net_pkt_iface(pkt));
			}
		}
	}

	ipv4_hdr->proto     = 0U;
	ipv4_hdr->chksum    = 0U;

	net_ipv4_addr_copy_raw(ipv4_hdr->dst, (uint8_t *)dst);
	net_ipv4_addr_copy_raw(ipv4_hdr->src, (uint8_t *)src);

	net_pkt_set_ip_hdr_len(pkt, sizeof(struct net_ipv4_hdr));

	return net_pkt_set_data(pkt, &ipv4_access);
}

int net_ipv4_create(struct net_pkt *pkt,
		    const struct net_in_addr *src,
		    const struct net_in_addr *dst)
{
	uint8_t tos = 0;
	uint8_t flags = 0U;

	if (IS_ENABLED(CONFIG_NET_IP_DSCP_ECN)) {
		net_ipv4_set_dscp(&tos, net_pkt_ip_dscp(pkt));
		net_ipv4_set_ecn(&tos, net_pkt_ip_ecn(pkt));
	}

	if ((IS_ENABLED(CONFIG_NET_IPV4_PMTU) && net_pkt_ipv4_pmtu(pkt)) ||
	    net_pkt_dont_fragment(pkt)) {
		flags = NET_IPV4_DF;
	}

	return net_ipv4_create_full(pkt, src, dst, tos, 0U, flags, 0U);
}

int net_ipv4_finalize(struct net_pkt *pkt, uint8_t next_header_proto)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	struct net_ipv4_hdr *ipv4_hdr;
	int ret;

	net_pkt_set_overwrite(pkt, true);

	ipv4_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (!ipv4_hdr) {
		return -ENOBUFS;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4_HDR_OPTIONS)) {
		if (net_pkt_ipv4_opts_len(pkt)) {
			ipv4_hdr->vhl = 0x40 | (0x0F &
					((net_pkt_ip_hdr_len(pkt) +
					  net_pkt_ipv4_opts_len(pkt)) / 4U));
		}
	}

	ipv4_hdr->len   = net_htons(net_pkt_get_len(pkt));
	ipv4_hdr->proto = next_header_proto;
	ipv4_hdr->chksum = 0U;

	if (net_if_need_calc_tx_checksum(net_pkt_iface(pkt), NET_IF_CHECKSUM_IPV4_HEADER)) {
		uint16_t chksum = 0;

		ret = net_calc_chksum_ipv4(pkt, &chksum);
		if (ret < 0) {
			return ret;
		}

		ipv4_hdr->chksum = chksum;
	}

	ret = net_pkt_set_data(pkt, &ipv4_access);
	if (ret < 0) {
		return ret;
	}

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	if (IS_ENABLED(CONFIG_NET_UDP) &&
	    next_header_proto == NET_IPPROTO_UDP) {
		return net_udp_finalize(pkt, false);
	} else if (IS_ENABLED(CONFIG_NET_TCP) &&
		   next_header_proto == NET_IPPROTO_TCP) {
		return net_tcp_finalize(pkt, false);
	} else if (next_header_proto == NET_IPPROTO_ICMP) {
		return net_icmpv4_finalize(pkt, false);
	}

	return 0;
}

#if defined(CONFIG_NET_IPV4_HDR_OPTIONS)
int net_ipv4_parse_hdr_options(struct net_pkt *pkt,
			       net_ipv4_parse_hdr_options_cb_t cb,
			       void *user_data)
{
	struct net_pkt_cursor cur;
	uint8_t opt_data[NET_IPV4_HDR_OPTNS_MAX_LEN];
	uint8_t total_opts_len;

	if (!cb) {
		return -EINVAL;
	}

	net_pkt_cursor_backup(pkt, &cur);
	net_pkt_cursor_init(pkt);

	if (net_pkt_skip(pkt, sizeof(struct net_ipv4_hdr))) {
		return -EINVAL;
	}

	total_opts_len = net_pkt_ipv4_opts_len(pkt);

	while (total_opts_len) {
		uint8_t opt_len = 0U;
		uint8_t opt_type;

		if (net_pkt_read_u8(pkt, &opt_type)) {
			return -EINVAL;
		}

		total_opts_len--;

		if (!(opt_type == NET_IPV4_OPTS_EO ||
		      opt_type == NET_IPV4_OPTS_NOP)) {
			if (net_pkt_read_u8(pkt, &opt_len)) {
				return -EINVAL;
			}

			if (opt_len < 2U || total_opts_len < 1U) {
				return -EINVAL;
			}

			opt_len -= 2U;
			total_opts_len--;
		}

		if (opt_len > total_opts_len) {
			return -EINVAL;
		}

		switch (opt_type) {
		case NET_IPV4_OPTS_NOP:
			break;

		case NET_IPV4_OPTS_EO:
			/* Options length should be zero, when cursor reaches to
			 * End of options.
			 */
			if (total_opts_len) {
				return -EINVAL;
			}

			break;
		case NET_IPV4_OPTS_RR:
		case NET_IPV4_OPTS_TS:
		case NET_IPV4_OPTS_RA:
			if (net_pkt_read(pkt, opt_data, opt_len)) {
				return -EINVAL;
			}

			if (cb(opt_type, opt_data, opt_len, user_data)) {
				return -EINVAL;
			}

			break;
		default:
			if (net_pkt_skip(pkt, opt_len)) {
				return -EINVAL;
			}

			break;
		}

		total_opts_len -= opt_len;
	}

	net_pkt_cursor_restore(pkt, &cur);

	return 0;
}
#endif

#if defined(CONFIG_NET_IPV4_FORWARDING)
static enum net_verdict ipv4_route_packet(struct net_pkt *pkt,
					  struct net_ipv4_hdr *hdr)
{
	struct net_route_entry *route;
	struct net_in_addr *nexthop;
	struct net_if *iface = NULL;
	struct net_in_addr dst_ip;
	int ret;

	/* Broadcasts stay on the link they were sent to, RFC 1812 ch. 5.3.5 */
	if (net_ipv4_is_addr_bcast_raw(NULL, hdr->dst) ||
	    net_ipv4_is_addr_unspecified_raw(hdr->dst)) {
		return NET_DROP;
	}

	net_ipv4_addr_copy_raw(dst_ip.s4_addr, hdr->dst);

	if (net_route_ipv4_get_info(NULL, &dst_ip, &route, &nexthop)) {
		net_pkt_set_orig_iface(pkt, net_pkt_iface(pkt));

		if (route != NULL) {
			net_pkt_set_iface(pkt, route->iface);
		}

		/* Re-sending a packet received for another host is forwarding
		 * even when it leaves through the interface it arrived on. The
		 * flag makes the send path decrement the TTL. The transport
		 * layer checksum is the sender's.
		 */
		net_pkt_set_forwarding(pkt, true);
		net_pkt_set_chksum_done(pkt, true);

		ret = net_route_ipv4_packet(pkt, nexthop);
		if (ret < 0) {
			NET_DBG("Cannot re-route pkt %p via %s at iface %p (%d)",
				pkt, net_sprint_ipv4_addr(nexthop),
				net_pkt_iface(pkt), ret);
			goto out;
		}

		return NET_OK;
	}

	/* iface is NULL here so that net_if_ipv4_addr_onlink() searches all
	 * interfaces for the best on-link match, mirroring the IPv6 path.
	 */
	if (net_if_ipv4_addr_onlink(&iface, &dst_ip)) {
		ret = net_route_packet_if(pkt, iface);
		if (ret < 0) {
			NET_DBG("Cannot re-route pkt %p at iface %p (%d)",
				pkt, net_pkt_iface(pkt), ret);
			goto out;
		}

		return NET_OK;
	}

out:
	return NET_DROP;
}
#else
static inline enum net_verdict ipv4_route_packet(struct net_pkt *pkt,
						 struct net_ipv4_hdr *hdr)
{
	ARG_UNUSED(pkt);
	ARG_UNUSED(hdr);

	return NET_DROP;
}
#endif /* CONFIG_NET_IPV4_FORWARDING */

enum net_verdict net_ipv4_input(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(icmp_access, struct net_icmp_hdr);
	NET_PKT_DATA_ACCESS_DEFINE(udp_access, struct net_udp_hdr);
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct net_tcp_hdr);
#if defined(CONFIG_NET_IPV4_IGMP)
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(igmp_access, struct net_igmp_hdr);
#endif
	int real_len = net_pkt_get_len(pkt);
	enum net_verdict verdict = NET_DROP;
	union net_proto_header proto_hdr;
	struct net_ipv4_hdr *hdr;
	union net_ip_header ip;
	uint8_t hdr_len;
	uint8_t opts_len;
	int pkt_len;
	int ret;

#if defined(CONFIG_NET_L2_IPIP)
	struct net_pkt_cursor hdr_start;

	net_pkt_cursor_backup(pkt, &hdr_start);
#endif

	net_stats_update_ipv4_recv(net_pkt_iface(pkt));

	hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (!hdr) {
		NET_DBG("DROP: no buffer");
		goto drop;
	}

	hdr_len = (hdr->vhl & NET_IPV4_IHL_MASK) * 4U;
	if (hdr_len < sizeof(struct net_ipv4_hdr)) {
		NET_DBG("DROP: Invalid hdr length");
		goto drop;
	}

	net_pkt_set_ip_hdr_len(pkt, sizeof(struct net_ipv4_hdr));

	if (IS_ENABLED(CONFIG_NET_IP_DSCP_ECN)) {
		net_pkt_set_ip_dscp(pkt, net_ipv4_get_dscp(hdr->tos));
		net_pkt_set_ip_ecn(pkt, net_ipv4_get_ecn(hdr->tos));
	}

	opts_len = hdr_len - sizeof(struct net_ipv4_hdr);
	if (opts_len > NET_IPV4_HDR_OPTNS_MAX_LEN) {
		return -EINVAL;
	}

	if (hdr->ttl == 0) {
		goto drop;
	}

	net_pkt_set_ipv4_opts_len(pkt, opts_len);

	pkt_len = net_ntohs(hdr->len);
	if (pkt_len < hdr_len) {
		NET_DBG("DROP: pkt len per hdr %d < hdr len %u", pkt_len, hdr_len);
		goto drop;
	}

	if (real_len < pkt_len) {
		NET_DBG("DROP: pkt len per hdr %d != pkt real len %d",
			pkt_len, real_len);
		goto drop;
	} else if (real_len > pkt_len) {
		net_pkt_update_length(pkt, pkt_len);

		/* The payload sum of a reassembled packet covers the bytes cut
		 * here. This occurs only when the reassembled datagram is longer
		 * than 65535 bytes, so that its total length wrapped. The sum that
		 * a device gives a fragment stops at the IPv4 total length (see
		 * net_pkt_set_rx_payload_sum()), so a fragment with link layer
		 * padding keeps its sum.
		 */
		if (net_pkt_is_ip_reassembled(pkt)) {
			net_pkt_clear_rx_payload_sum(pkt);
		}
	}

	if (!net_pkt_is_loopback(pkt)) {
		if (net_ipv4_is_addr_loopback_raw(hdr->dst) ||
		    net_ipv4_is_addr_loopback_raw(hdr->src)) {
			NET_DBG("DROP: localhost packet");
			goto drop;
		}

		if (net_ipv4_is_my_addr_raw(hdr->src)) {
			NET_DBG("DROP: src addr is %s", "mine");
			goto drop;
		}
	}

	if (net_ipv4_is_addr_mcast_raw(hdr->src)) {
		NET_DBG("DROP: src addr is %s", "mcast");
		goto drop;
	}

	/* For a packet that is not looped back, net_ipv4_is_my_addr_raw() above
	 * has already tested the source against the broadcast addresses of all
	 * the interfaces, so do it again for a looped back packet only.
	 */
	if (net_pkt_is_loopback(pkt) && net_ipv4_is_addr_bcast_raw(net_pkt_iface(pkt), hdr->src)) {
		NET_DBG("DROP: src addr is %s", "bcast");
		goto drop;
	}

	if (net_ipv4_is_addr_unspecified_raw(hdr->src) &&
	    !net_ipv4_is_addr_bcast_raw(net_pkt_iface(pkt), hdr->dst) &&
	    (hdr->proto != NET_IPPROTO_IGMP)) {
		NET_DBG("DROP: src addr is %s", "unspecified");
		goto drop;
	}

	if (net_if_need_calc_rx_checksum(net_pkt_iface(pkt), NET_IF_CHECKSUM_IPV4_HEADER)) {
		uint16_t chksum = 0;

		ret = net_calc_chksum_ipv4(pkt, &chksum);
		if (ret < 0 || chksum != 0U) {
			NET_DBG("DROP: invalid chksum or error %d", ret);
			goto drop;
		}
	}

	net_pkt_set_ipv4_ttl(pkt, hdr->ttl);

	net_pkt_set_family(pkt, NET_PF_INET);

	if (!net_pkt_filter_ip_recv_ok(pkt)) {
		/* drop the packet */
		net_stats_update_filter_rx_ipv4_drop(net_pkt_iface(pkt));
		return NET_DROP;
	}

	if ((!net_ipv4_is_my_addr_raw(hdr->dst) &&
	     !net_ipv4_is_addr_mcast_raw(hdr->dst) &&
	     !(hdr->proto == NET_IPPROTO_UDP &&
	       (net_ipv4_addr_cmp_raw(hdr->dst, net_ipv4_broadcast_address()->s4_addr) ||
		/* RFC 1122 ch. 3.3.6 The 0.0.0.0 is non-standard bcast addr */
		(IS_ENABLED(CONFIG_NET_IPV4_ACCEPT_ZERO_BROADCAST) &&
		 net_ipv4_addr_cmp_raw(hdr->dst,
				       net_ipv4_unspecified_address()->s4_addr)) ||
		net_dhcpv4_accept_unicast(pkt)))) ||
	    (hdr->proto == NET_IPPROTO_TCP &&
	     net_ipv4_is_addr_bcast_raw(net_pkt_iface(pkt), hdr->dst))) {
		/* Only a forwarder may keep a packet that is not for us */
		if (ipv4_route_packet(pkt, hdr) == NET_OK) {
			return NET_OK;
		}

		NET_DBG("DROP: not for me");
		goto drop;
	}

	if (net_ipv4_is_addr_mcast_raw(hdr->dst)) {
		struct net_if *iface = net_pkt_iface(pkt);
		struct net_if_mcast_addr *if_mcast_addr;
		struct net_in_addr dst;

		net_ipv4_addr_copy_raw(dst.s4_addr, hdr->dst);
		if_mcast_addr = net_if_ipv4_maddr_lookup(&dst, &iface);
		if (!net_if_ipv4_maddr_is_joined(if_mcast_addr)) {
			NET_DBG("DROP: mcast not for me");
			goto drop;
		}
	}

	ret = net_pkt_acknowledge_data(pkt, &ipv4_access);
	if (ret < 0) {
		NET_DBG("DROP: cannot acknowledge data");
		goto drop;
	}

	if (opts_len) {
		/* Only few options are handled in EchoRequest, rest skipped */
		if (net_pkt_skip(pkt, opts_len)) {
			NET_DBG("Header too big? %u", hdr_len);
			goto drop;
		}
	}

	if (IS_ENABLED(CONFIG_NET_IPV4_FRAGMENT)) {
		/* Check if this is a fragmented packet, and if so, handle reassembly */
		if ((net_ntohs(*((uint16_t *)&hdr->offset[0])) &
		     (NET_IPV4_FRAGH_OFFSET_MASK | NET_IPV4_MORE_FRAG_MASK)) != 0) {
			return net_ipv4_handle_fragment_hdr(pkt, hdr);
		}
	}

	NET_DBG("IPv4 packet received from %s to %s",
		net_sprint_ipv4_addr(&hdr->src),
		net_sprint_ipv4_addr(&hdr->dst));

	ip.ipv4 = hdr;

	if (IS_ENABLED(CONFIG_NET_SOCKETS_INET_RAW)) {
		if (net_conn_raw_ip_input(pkt, &ip, hdr->proto) == NET_DROP) {
			goto drop;
		}
	}

	switch (hdr->proto) {
	case NET_IPPROTO_ICMP:
		proto_hdr.icmp = net_icmpv4_input(pkt, &icmp_access);
		if (proto_hdr.icmp) {
			verdict = NET_OK;
		}
		break;
#if defined(CONFIG_NET_IPV4_IGMP)
	case NET_IPPROTO_IGMP:
		proto_hdr.igmp = net_ipv4_igmp_input(pkt, &igmp_access);
		if (proto_hdr.igmp) {
			verdict = NET_OK;
		}
		break;
#endif
	case NET_IPPROTO_TCP:
		proto_hdr.tcp = net_tcp_input(pkt, &tcp_access);
		if (proto_hdr.tcp) {
			verdict = NET_OK;
		}
		break;
	case NET_IPPROTO_UDP:
		proto_hdr.udp = net_udp_input(pkt, &udp_access);
		if (proto_hdr.udp) {
			verdict = NET_OK;
		}
		break;

#if defined(CONFIG_NET_L2_IPIP)
	case NET_IPPROTO_IPV6:
	case NET_IPPROTO_IPIP: {
		struct net_sockaddr_in remote_addr = { 0 };
		struct net_if *tunnel_iface;

		remote_addr.sin_family = NET_AF_INET;
		net_ipv4_addr_copy_raw((uint8_t *)&remote_addr.sin_addr, hdr->src);

		net_pkt_set_remote_address(pkt, (struct net_sockaddr *)&remote_addr,
					   sizeof(struct net_sockaddr_in));

		/* Get rid of the old IP header */
		net_pkt_cursor_restore(pkt, &hdr_start);
		net_pkt_pull(pkt, net_pkt_ip_hdr_len(pkt) +
			     net_pkt_ipv4_opts_len(pkt));

		/* A payload sum of the outer packet would cover the inner header */
		net_pkt_clear_rx_payload_sum(pkt);

		tunnel_iface = net_ipip_get_virtual_interface(net_pkt_iface(pkt));
		if (tunnel_iface != NULL && net_if_l2(tunnel_iface)->recv != NULL) {
			return net_if_l2(tunnel_iface)->recv(net_pkt_iface(pkt), pkt);
		}
	}
#endif
	}

	/* The transport input above used the payload sum, or does not use it
	 * (TCP, IGMP, UDP without a checksum). Clear it before the packet goes
	 * up, so that no later check takes a sum that may no longer agree.
	 */
	net_pkt_clear_rx_payload_sum(pkt);

	if (verdict == NET_DROP) {
		goto drop;
	}

	if (!net_pkt_filter_local_in_recv_ok(pkt)) {
		NET_DBG("DROP: pkt filter");
		net_stats_update_filter_rx_local_drop(net_pkt_iface(pkt));
		goto drop;
	}

	if (hdr->proto == NET_IPPROTO_ICMP) {
		verdict = net_icmpv4_process(pkt, hdr, proto_hdr.icmp);
	} else if (IS_ENABLED(CONFIG_NET_IPV4_IGMP) && hdr->proto == NET_IPPROTO_IGMP) {
		verdict = net_ipv4_igmp_process(pkt, hdr, proto_hdr.igmp);
	} else {
		verdict = net_conn_input(pkt, &ip, hdr->proto, &proto_hdr);
	}

	if (verdict != NET_DROP) {
		return verdict;
	}

drop:
	net_stats_update_ipv4_drop(net_pkt_iface(pkt));
	return NET_DROP;
}

bool net_ipv4_has_next_hop(struct net_if *iface, const struct net_in_addr *src,
			   const struct net_in_addr *dst)
{
	struct net_route_entry *route;
	struct net_in_addr *nexthop;
	struct net_in_addr gw;

	if (!IS_ENABLED(CONFIG_NET_ARP) || iface == NULL) {
		return true;
	}

	if (!(IS_ENABLED(CONFIG_NET_L2_ETHERNET) &&
	      net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) &&
	    !net_eth_is_vlan_interface(iface)) {
		return true;
	}

	/* The rest follows how net_arp_prepare() picks the address to resolve */
	if (iface->config.ip.ipv4 == NULL) {
		return true;
	}

	/* A subnet broadcast address of iface is in the subnet of the iface
	 * address that it comes from, so net_if_ipv4_addr_mask_cmp() below
	 * accepts it. Only the limited broadcast address needs a check here.
	 */
	if (net_ipv4_is_addr_mcast(dst) ||
	    net_ipv4_addr_cmp(dst, net_ipv4_broadcast_address())) {
		return true;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4_AUTO) &&
	    ((src != NULL && net_ipv4_is_ll_addr(src)) || net_ipv4_is_ll_addr(dst))) {
		return true;
	}

	if (net_if_ipv4_addr_mask_cmp(iface, dst)) {
		return true;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4_ROUTE) &&
	    net_route_ipv4_get_info(iface, dst, &route, &nexthop)) {
		return true;
	}

	gw = net_if_ipv4_get_gw(iface);

	return !net_ipv4_is_addr_unspecified(&gw);
}

enum net_verdict net_ipv4_prepare_for_send(struct net_pkt *pkt)
{
	/* ARP packets share the AF_INET family but are not IPv4 datagrams, so
	 * their L2 protocol type is used to skip them here. Otherwise the code
	 * below would read the ARP body as an IPv4 header and create bogus PMTU
	 * cache entries.
	 */
	if (IS_ENABLED(CONFIG_NET_IPV4_PMTU) &&
	    net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_IP) {
		struct net_pmtu_entry *entry;
		struct net_sockaddr_in dst = {
			.sin_family = NET_AF_INET,
		};
		int ret;

		net_ipv4_addr_copy_raw((uint8_t *)&dst.sin_addr,
				       NET_IPV4_HDR(pkt)->dst);
		entry = net_pmtu_get_entry((struct net_sockaddr *)&dst);
		if (entry == NULL) {
			ret = net_pmtu_update_mtu((struct net_sockaddr *)&dst,
						  net_if_get_mtu(net_pkt_iface(pkt)));
			if (ret < 0) {
				NET_DBG("Cannot update PMTU for %s (%d)",
					net_sprint_ipv4_addr(&dst.sin_addr),
					ret);
			}
		}
	}

#if defined(CONFIG_NET_IPV4_FRAGMENT)
	return net_ipv4_prepare_for_send_fragment(pkt);
#else
	return NET_OK;
#endif
}

void net_ipv4_init(void)
{
	if (IS_ENABLED(CONFIG_NET_IPV4_FRAGMENT)) {
		net_ipv4_setup_fragment_buffers();
	}

	if (IS_ENABLED(CONFIG_NET_IPV4_NAT)) {
		net_ipv4_nat_init();
	}
}
