/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(npf_l4, CONFIG_NET_PKT_FILTER_LOG_LEVEL);

#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_pkt_filter.h>
#include <zephyr/net_buf.h>

/* Conditions on the header that follows the IP header and its options or
 * extension headers. They are for the local-in rules, which are applied once
 * the IP input has processed the IP headers, and use what it stored in the
 * packet instead of parsing the options and extension headers again.
 */

/* Get the protocol and the offset of the header that follows the IP headers */
static bool l4_hdr_get(struct net_pkt *pkt, uint8_t *proto, size_t *offset)
{
	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET) {
		*proto = NET_IPV4_HDR(pkt)->proto;
		*offset = net_pkt_ip_hdr_len(pkt) + net_pkt_ipv4_opts_len(pkt);

		return true;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(pkt) == NET_AF_INET6) {
		*proto = net_pkt_ipv6_next_hdr(pkt);
		*offset = net_pkt_ip_hdr_len(pkt) + net_pkt_ipv6_ext_len(pkt);

		return true;
	}

	return false;
}

/* Copy data out of the packet. A header is not read in place, as it may be
 * in any buffer of the packet and may be split between two of them.
 */
static bool l4_hdr_read(struct net_pkt *pkt, size_t offset, void *data, size_t len)
{
	return net_buf_linearize(data, len, pkt->buffer, offset, len) == len;
}

/* The ports are at the same place in the UDP and in the TCP header */
BUILD_ASSERT(offsetof(struct net_tcp_hdr, src_port) == offsetof(struct net_udp_hdr, src_port));
BUILD_ASSERT(offsetof(struct net_tcp_hdr, dst_port) == offsetof(struct net_udp_hdr, dst_port));

static bool port_match(struct npf_test *test, struct net_pkt *pkt, size_t port_offset)
{
	struct npf_test_port *test_port = CONTAINER_OF(test, struct npf_test_port, test);
	uint16_t port;
	size_t offset;
	uint8_t proto;

	if (!l4_hdr_get(pkt, &proto, &offset) || proto != test_port->proto) {
		return false;
	}

	if (!l4_hdr_read(pkt, offset + port_offset, &port, sizeof(port))) {
		return false;
	}

	NET_DBG("proto %u port %u pkt %u", proto, net_ntohs(test_port->port), net_ntohs(port));

	return port == test_port->port;
}

bool npf_src_port_match(struct npf_test *test, struct net_pkt *pkt)
{
	return port_match(test, pkt, offsetof(struct net_udp_hdr, src_port));
}

bool npf_dst_port_match(struct npf_test *test, struct net_pkt *pkt)
{
	return port_match(test, pkt, offsetof(struct net_udp_hdr, dst_port));
}

bool npf_tcp_flags_match(struct npf_test *test, struct net_pkt *pkt)
{
	struct npf_test_tcp_flags *test_flags = CONTAINER_OF(test, struct npf_test_tcp_flags, test);
	size_t offset;
	uint8_t proto;
	uint8_t flags;

	if (!l4_hdr_get(pkt, &proto, &offset) || proto != NET_IPPROTO_TCP) {
		return false;
	}

	offset += offsetof(struct net_tcp_hdr, flags);
	if (!l4_hdr_read(pkt, offset, &flags, sizeof(flags))) {
		return false;
	}

	NET_DBG("mask 0x%02x flags 0x%02x pkt 0x%02x", test_flags->mask, test_flags->flags, flags);

	return (flags & test_flags->mask) == test_flags->flags;
}

static bool is_icmp(struct net_pkt *pkt, net_sa_family_t family, uint8_t icmp_proto, size_t *offset)
{
	uint8_t proto;

	return net_pkt_family(pkt) == family && l4_hdr_get(pkt, &proto, offset) &&
	       proto == icmp_proto;
}

static bool icmp_type_match(struct npf_test *test, struct net_pkt *pkt, size_t offset)
{
	struct npf_test_icmp_type *test_icmp = CONTAINER_OF(test, struct npf_test_icmp_type, test);
	struct net_icmp_hdr hdr;

	if (!l4_hdr_read(pkt, offset, &hdr, sizeof(hdr))) {
		return false;
	}

	NET_DBG("icmp type %u pkt %u", test_icmp->type, hdr.type);

	return hdr.type == test_icmp->type;
}

bool npf_icmpv4_match(struct npf_test *test, struct net_pkt *pkt)
{
	size_t offset;

	ARG_UNUSED(test);

	return is_icmp(pkt, NET_AF_INET, NET_IPPROTO_ICMP, &offset);
}

bool npf_icmpv6_match(struct npf_test *test, struct net_pkt *pkt)
{
	size_t offset;

	ARG_UNUSED(test);

	return is_icmp(pkt, NET_AF_INET6, NET_IPPROTO_ICMPV6, &offset);
}

bool npf_icmpv4_type_match(struct npf_test *test, struct net_pkt *pkt)
{
	size_t offset;

	return is_icmp(pkt, NET_AF_INET, NET_IPPROTO_ICMP, &offset) &&
	       icmp_type_match(test, pkt, offset);
}

bool npf_icmpv6_type_match(struct npf_test *test, struct net_pkt *pkt)
{
	size_t offset;

	return is_icmp(pkt, NET_AF_INET6, NET_IPPROTO_ICMPV6, &offset) &&
	       icmp_type_match(test, pkt, offset);
}

bool npf_igmp_match(struct npf_test *test, struct net_pkt *pkt)
{
	size_t offset;
	uint8_t proto;

	ARG_UNUSED(test);

	return net_pkt_family(pkt) == NET_AF_INET && l4_hdr_get(pkt, &proto, &offset) &&
	       proto == NET_IPPROTO_IGMP;
}
