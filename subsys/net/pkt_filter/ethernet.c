/*
 * Copyright (c) 2021 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(npf_ethernet, CONFIG_NET_PKT_FILTER_LOG_LEVEL);

#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt_filter.h>

/* A received packet starts with an Ethernet header only on an interface whose
 * L2 says so with NET_L2_ETHERNET_FRAMES, such as an Ethernet interface or a
 * VLAN or bridge interface on top of one. The packets of other interfaces,
 * such as the loopback, PPP, OpenThread or an IP tunnel, start with their
 * network header.
 */
static bool iface_has_eth_hdr(struct net_if *iface)
{
	const struct net_l2 *l2 = net_if_l2(iface);

	if (l2 == NULL || l2->get_flags == NULL) {
		return false;
	}

	return (l2->get_flags(iface) & NET_L2_ETHERNET_FRAMES) != 0;
}

/* The send rules are applied before the Ethernet L2 builds the header of a
 * packet. Only the frame of a raw packet socket and a frame that a bridge
 * forwards have their Ethernet header already.
 */
static bool send_pkt_has_eth_hdr(struct net_pkt *pkt)
{
	if (net_pkt_is_l2_bridged(pkt)) {
		return true;
	}

	if (IS_ENABLED(CONFIG_NET_SOCKETS_PACKET) && net_pkt_family(pkt) == NET_AF_PACKET) {
		struct net_context *context = net_pkt_context(pkt);

		return context == NULL || net_context_get_type(context) != NET_SOCK_DGRAM;
	}

	return false;
}

/* An Ethernet test neither matches nor unmatches a packet without the header */
static bool has_eth_hdr(struct net_pkt *pkt)
{
	if (!iface_has_eth_hdr(net_pkt_iface(pkt))) {
		return false;
	}

	return !net_pkt_is_npf_send(pkt) || send_pkt_has_eth_hdr(pkt);
}

/* The send rules see most packets before the Ethernet L2 builds their header.
 * For these, the tests take what the L2 will write into the header from the
 * packet itself.
 */
static bool eth_hdr_pending(struct net_pkt *pkt)
{
	return iface_has_eth_hdr(net_pkt_iface(pkt)) && net_pkt_is_npf_send(pkt) &&
	       !send_pkt_has_eth_hdr(pkt);
}

/* The Ethernet L2 sends a packet with a VLAN header if the packet has a tag
 * that is enabled on the interface, or only a priority tag. A VLAN interface
 * sets its tag on all of its packets when it passes them to the Ethernet one.
 * This takes the VLAN lock, so it is called before the rules are applied.
 */
static bool pending_vlan_hdr(struct net_pkt *pkt)
{
#if defined(CONFIG_NET_VLAN)
	struct net_if *iface = net_pkt_iface(pkt);
	uint16_t tag = net_pkt_vlan_tag(pkt);

	if (net_eth_is_vlan_interface(iface)) {
		return true;
	}

	if (tag == NET_VLAN_TAG_UNSPEC || net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		return false;
	}

	return tag == NET_VLAN_TAG_PRIORITY ||
	       net_eth_is_vlan_enabled(net_if_l2_data(iface), iface);
#else
	ARG_UNUSED(pkt);

	return false;
#endif
}

/* The source address that the Ethernet L2 copies into the header */
static bool pending_src_addr(struct net_pkt *pkt, struct net_eth_addr *addr)
{
	const struct net_linkaddr *lladdr = net_pkt_lladdr_src(pkt);

	if (lladdr->len != sizeof(struct net_eth_addr)) {
		return false;
	}

	memcpy(addr, lladdr->addr, sizeof(*addr));

	return true;
}

/* An IPv4 broadcast is one of the interface that the packet is sent from, which
 * the Ethernet L2 takes to be the VLAN interface of a tagged packet.
 */
static struct net_if *pending_ipv4_iface(struct net_pkt *pkt)
{
	struct net_if *iface = net_pkt_iface(pkt);

#if defined(CONFIG_NET_VLAN)
	if (net_pkt_vlan_tag(pkt) != NET_VLAN_TAG_UNSPEC &&
	    net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET) &&
	    net_eth_is_vlan_enabled(net_if_l2_data(iface), iface)) {
		struct net_if *vlan_iface = net_eth_get_vlan_iface(iface, net_pkt_vlan_tag(pkt));

		if (vlan_iface != NULL) {
			return vlan_iface;
		}
	}
#endif

	return iface;
}

/* Whether the Ethernet L2 asks ARP for the destination of an IPv4 packet,
 * which it does after the send rules unless the packet is a broadcast.
 */
static bool pending_ipv4_arp(struct net_pkt *pkt)
{
	return IS_ENABLED(CONFIG_NET_ARP) && IS_ENABLED(CONFIG_NET_IPV4) &&
	       net_pkt_family(pkt) == NET_AF_INET &&
	       net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_IP && !net_pkt_ipv4_acd(pkt) &&
	       net_pkt_lladdr_dst(pkt)->len == 0U && !net_pkt_is_empty(pkt) &&
	       pkt->buffer->len >= sizeof(struct net_ipv4_hdr);
}

/* Whether the IPv4 destination of a packet that ARP would be asked for is a
 * broadcast address. This takes the interface lock, so it is called before the
 * rules are applied.
 */
static bool pending_ipv4_bcast(struct net_pkt *pkt)
{
	const uint8_t *dst;

	if (!pending_ipv4_arp(pkt)) {
		return false;
	}

	dst = NET_IPV4_HDR(pkt)->dst;

	return !net_ipv4_is_addr_mcast_raw(dst) &&
	       net_ipv4_is_addr_bcast_raw(pending_ipv4_iface(pkt), dst);
}

void npf_eth_send_prepare(struct net_pkt *pkt)
{
	bool vlan_hdr = false;
	bool ipv4_bcast = false;

	if (eth_hdr_pending(pkt)) {
		vlan_hdr = pending_vlan_hdr(pkt);
		ipv4_bcast = pending_ipv4_bcast(pkt);
	}

	net_pkt_set_npf_vlan_hdr(pkt, vlan_hdr);
	net_pkt_set_npf_ipv4_bcast(pkt, ipv4_bcast);
}

/* The Ethernet L2 sends an IP multicast packet to the address that it maps
 * the IP one to, and any other packet to its link layer destination. An IPv4
 * packet gets that from ARP after the send rules, unless it is a broadcast,
 * and any other packet without one goes to the broadcast address.
 */
static bool pending_dst_addr(struct net_pkt *pkt, struct net_eth_addr *addr)
{
	const struct net_linkaddr *lladdr = net_pkt_lladdr_dst(pkt);
	bool has_ip_hdr = !net_pkt_is_empty(pkt);
	bool is_ipv4 = IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET &&
		       has_ip_hdr && pkt->buffer->len >= sizeof(struct net_ipv4_hdr);
	bool is_ipv6 = IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(pkt) == NET_AF_INET6 &&
		       has_ip_hdr && pkt->buffer->len >= sizeof(struct net_ipv6_hdr);

	if (net_pkt_ll_proto_type(pkt) != NET_ETH_PTYPE_ARP) {
		if (is_ipv4 && net_ipv4_is_addr_mcast_raw(NET_IPV4_HDR(pkt)->dst)) {
			net_eth_ipv4_mcast_to_mac_addr(
				(const struct net_in_addr *)NET_IPV4_HDR(pkt)->dst, addr);
			return true;
		}

		if (is_ipv6 && net_ipv6_is_addr_mcast_raw(NET_IPV6_HDR(pkt)->dst)) {
			net_eth_ipv6_mcast_to_mac_addr(
				(const struct net_in6_addr *)NET_IPV6_HDR(pkt)->dst, addr);
			return true;
		}
	}

	if (lladdr->len == sizeof(struct net_eth_addr)) {
		memcpy(addr, lladdr->addr, sizeof(*addr));
		return true;
	}

	if (lladdr->len != 0U) {
		return false;
	}

	if (pending_ipv4_arp(pkt) && !net_pkt_npf_ipv4_bcast(pkt)) {
		return false;
	}

	memcpy(addr, net_eth_broadcast_addr(), sizeof(*addr));

	return true;
}

/* Whether a type test can tell a packet: the Ethernet L2 does not send a
 * packet without a header that has no type.
 */
static bool eth_type_known(struct net_pkt *pkt)
{
	if (eth_hdr_pending(pkt)) {
		return net_pkt_ll_proto_type(pkt) != 0U;
	}

	return has_eth_hdr(pkt);
}

/* The tests below parse the link layer header of a packet that has not been
 * validated by the L2 layer yet, so make sure the header they read is actually
 * there. A packet too short to hold the header cannot match the test.
 */
static bool eth_hdr_present(struct net_pkt *pkt, size_t hdr_len)
{
	return has_eth_hdr(pkt) && !net_pkt_is_empty(pkt) && pkt->buffer->len >= hdr_len;
}

static bool addr_mask_compare(struct net_eth_addr *addr1,
			      struct net_eth_addr *addr2,
			      struct net_eth_addr *mask)
{
	for (int i = 0; i < 6; i++) {
		if ((addr1->addr[i] & mask->addr[i]) !=
		    (addr2->addr[i] & mask->addr[i])) {
			return false;
		}
	}
	return true;
}

static bool addr_match(struct npf_test *test, struct net_eth_addr *pkt_addr)
{
	struct npf_test_eth_addr *test_eth_addr =
			CONTAINER_OF(test, struct npf_test_eth_addr, test);
	struct net_eth_addr *addr = test_eth_addr->addresses;
	struct net_eth_addr *mask = &test_eth_addr->mask;
	unsigned int nb_addr = test_eth_addr->nb_addresses;

	while (nb_addr) {
		if (addr_mask_compare(addr, pkt_addr, mask)) {
			return true;
		}
		addr++;
		nb_addr--;
	}
	return false;
}

bool npf_eth_src_addr_match(struct npf_test *test, struct net_pkt *pkt)
{
	struct net_eth_hdr *eth_hdr;

	if (eth_hdr_pending(pkt)) {
		struct net_eth_addr addr;

		return eth_type_known(pkt) && pending_src_addr(pkt, &addr) &&
		       addr_match(test, &addr);
	}

	if (!eth_hdr_present(pkt, sizeof(struct net_eth_hdr))) {
		return false;
	}

	eth_hdr = NET_ETH_HDR(pkt);

	return addr_match(test, &eth_hdr->src);
}

bool npf_eth_src_addr_unmatch(struct npf_test *test, struct net_pkt *pkt)
{
	if (eth_hdr_pending(pkt)) {
		struct net_eth_addr addr;

		return eth_type_known(pkt) && pending_src_addr(pkt, &addr) &&
		       !addr_match(test, &addr);
	}

	return has_eth_hdr(pkt) && !npf_eth_src_addr_match(test, pkt);
}

bool npf_eth_dst_addr_match(struct npf_test *test, struct net_pkt *pkt)
{
	struct net_eth_hdr *eth_hdr;

	if (eth_hdr_pending(pkt)) {
		struct net_eth_addr addr;

		return eth_type_known(pkt) && pending_dst_addr(pkt, &addr) &&
		       addr_match(test, &addr);
	}

	if (!eth_hdr_present(pkt, sizeof(struct net_eth_hdr))) {
		return false;
	}

	eth_hdr = NET_ETH_HDR(pkt);

	return addr_match(test, &eth_hdr->dst);
}

bool npf_eth_dst_addr_unmatch(struct npf_test *test, struct net_pkt *pkt)
{
	if (eth_hdr_pending(pkt)) {
		struct net_eth_addr addr;

		return eth_type_known(pkt) && pending_dst_addr(pkt, &addr) &&
		       !addr_match(test, &addr);
	}

	return has_eth_hdr(pkt) && !npf_eth_dst_addr_match(test, pkt);
}

bool npf_eth_type_match(struct npf_test *test, struct net_pkt *pkt)
{
	struct npf_test_eth_type *test_eth_type =
			CONTAINER_OF(test, struct npf_test_eth_type, test);
	struct net_eth_hdr *eth_hdr;

	if (eth_hdr_pending(pkt)) {
		uint16_t type =
			net_pkt_npf_vlan_hdr(pkt) ? NET_ETH_PTYPE_VLAN : net_pkt_ll_proto_type(pkt);

		return eth_type_known(pkt) && net_htons(type) == test_eth_type->type;
	}

	if (!eth_hdr_present(pkt, sizeof(struct net_eth_hdr))) {
		return false;
	}

	eth_hdr = NET_ETH_HDR(pkt);

	/* note: type_match->type is assumed to be in network order already */
	NET_DBG("proto type 0x%04x pkt 0x%04x",
		net_ntohs(test_eth_type->type),
		net_ntohs(eth_hdr->type));

	return eth_hdr->type == test_eth_type->type;
}

bool npf_eth_type_unmatch(struct npf_test *test, struct net_pkt *pkt)
{
	return eth_type_known(pkt) && !npf_eth_type_match(test, pkt);
}

bool npf_eth_vlan_type_match(struct npf_test *test, struct net_pkt *pkt)
{
	struct npf_test_eth_type *test_eth_type =
			CONTAINER_OF(test, struct npf_test_eth_type, test);
	struct net_eth_vlan_hdr *eth_hdr;

	if (eth_hdr_pending(pkt)) {
		return eth_type_known(pkt) && net_pkt_npf_vlan_hdr(pkt) &&
		       net_htons(net_pkt_ll_proto_type(pkt)) == test_eth_type->type;
	}

	if (!eth_hdr_present(pkt, sizeof(struct net_eth_vlan_hdr))) {
		return false;
	}

	eth_hdr = (struct net_eth_vlan_hdr *)NET_ETH_HDR(pkt);

	/* note: type_match->type is assumed to be in network order already */
	NET_DBG("proto type 0x%04x pkt 0x%04x",
		net_ntohs(test_eth_type->type),
		net_ntohs(eth_hdr->type));

	return eth_hdr->type == test_eth_type->type;
}

bool npf_eth_vlan_type_unmatch(struct npf_test *test, struct net_pkt *pkt)
{
	return eth_type_known(pkt) && !npf_eth_vlan_type_match(test, pkt);
}
