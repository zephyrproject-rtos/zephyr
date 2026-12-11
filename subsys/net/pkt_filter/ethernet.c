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

	if (!eth_hdr_present(pkt, sizeof(struct net_eth_hdr))) {
		return false;
	}

	eth_hdr = NET_ETH_HDR(pkt);

	return addr_match(test, &eth_hdr->src);
}

bool npf_eth_src_addr_unmatch(struct npf_test *test, struct net_pkt *pkt)
{
	return has_eth_hdr(pkt) && !npf_eth_src_addr_match(test, pkt);
}

bool npf_eth_dst_addr_match(struct npf_test *test, struct net_pkt *pkt)
{
	struct net_eth_hdr *eth_hdr;

	if (!eth_hdr_present(pkt, sizeof(struct net_eth_hdr))) {
		return false;
	}

	eth_hdr = NET_ETH_HDR(pkt);

	return addr_match(test, &eth_hdr->dst);
}

bool npf_eth_dst_addr_unmatch(struct npf_test *test, struct net_pkt *pkt)
{
	return has_eth_hdr(pkt) && !npf_eth_dst_addr_match(test, pkt);
}

bool npf_eth_type_match(struct npf_test *test, struct net_pkt *pkt)
{
	struct npf_test_eth_type *test_eth_type =
			CONTAINER_OF(test, struct npf_test_eth_type, test);
	struct net_eth_hdr *eth_hdr;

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
	return has_eth_hdr(pkt) && !npf_eth_type_match(test, pkt);
}

bool npf_eth_vlan_type_match(struct npf_test *test, struct net_pkt *pkt)
{
	struct npf_test_eth_type *test_eth_type =
			CONTAINER_OF(test, struct npf_test_eth_type, test);
	struct net_eth_vlan_hdr *eth_hdr;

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
	return has_eth_hdr(pkt) && !npf_eth_vlan_type_match(test, pkt);
}
