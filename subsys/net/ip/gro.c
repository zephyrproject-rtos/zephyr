/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* TCP receive coalescing: the in-order data segments of a flow that wait in
 * an RX queue together are passed to the IP layer as one packet. It has the
 * headers of the first segment and the payload of all of them.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_core, CONFIG_NET_CORE_LOG_LEVEL);

#include <string.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>

#include "net_private.h"
#include "gro.h"

#define GRO_TCP_PSH 0x08
#define GRO_TCP_ACK 0x10

/* More fragments flag and fragment offset of the IPv4 header */
#define GRO_IPV4_FRAGMENT 0x3fff
#define GRO_IPV4_DF       0x4000

enum gro_class {
	/* Not TCP, nothing held can be affected */
	GRO_OTHER,
	/* Might be TCP of a held flow, but the flow is not known */
	GRO_UNKNOWN,
	/* TCP of a known flow that cannot be merged */
	GRO_TCP,
	/* TCP data segment that can be held or merged */
	GRO_CANDIDATE,
};

struct gro_seg {
	uint8_t *ip;
	struct net_tcp_hdr *tcp;
	uint32_t ip_len;
	uint16_t payload;
	uint8_t ip_hdr_len;
	uint8_t hdr_len;
	bool chksum_ok;
};

static bool gro_is_ipv6(const uint8_t *ip)
{
	return (ip[0] & 0xf0) == 0x60;
}

static bool gro_dst_is_local(struct net_pkt *pkt, const struct gro_seg *seg)
{
	struct net_if *iface = net_pkt_iface(pkt);

#if defined(CONFIG_NET_IPV6)
	if (gro_is_ipv6(seg->ip)) {
		const struct net_ipv6_hdr *ipv6 = (const struct net_ipv6_hdr *)seg->ip;

		return !net_ipv6_is_addr_mcast_raw(ipv6->dst) &&
		       net_if_ipv6_addr_lookup_by_iface_raw(iface, ipv6->dst) != NULL;
	}
#endif
#if defined(CONFIG_NET_IPV4)
	if (!gro_is_ipv6(seg->ip)) {
		const struct net_ipv4_hdr *ipv4 = (const struct net_ipv4_hdr *)seg->ip;

		return net_if_ipv4_addr_lookup_by_iface_raw(iface, ipv4->dst) != NULL;
	}
#endif

	return false;
}

/* Verify the checksums of a candidate the way the IP and TCP input would. A
 * segment that fails is passed on unmerged, so that the input drops it and
 * counts it as before.
 */
static bool gro_chksum_ok(struct net_pkt *pkt, struct gro_seg *seg)
{
	struct net_if *iface = net_pkt_iface(pkt);
	enum net_if_checksum_type type;
	uint16_t chksum;

	net_pkt_set_ip_hdr_len(pkt, seg->ip_hdr_len);

	if (gro_is_ipv6(seg->ip)) {
		net_pkt_set_family(pkt, NET_AF_INET6);
		net_pkt_set_ipv6_ext_len(pkt, 0);
		type = NET_IF_CHECKSUM_IPV6_TCP;
	} else {
		net_pkt_set_family(pkt, NET_AF_INET);
		net_pkt_set_ipv4_opts_len(pkt, 0);
		type = NET_IF_CHECKSUM_IPV4_TCP;

		if (net_if_need_calc_rx_checksum(iface, NET_IF_CHECKSUM_IPV4_HEADER)) {
			chksum = 0U;
			if (net_calc_chksum_ipv4(pkt, &chksum) < 0 || chksum != 0U) {
				return false;
			}
		}
	}

	if (IS_ENABLED(CONFIG_NET_TCP_CHECKSUM) && net_if_need_calc_rx_checksum(iface, type)) {
		chksum = 0U;
		if (net_calc_chksum_tcp(pkt, &chksum) < 0 || chksum != 0U) {
			return false;
		}

		seg->chksum_ok = true;
	}

	return true;
}

static enum gro_class gro_classify(struct net_pkt *pkt, struct gro_seg *seg)
{
	struct net_buf *buf = pkt->buffer;
	uint8_t tcp_len;

	if (buf == NULL || buf->len == 0U) {
		return GRO_OTHER;
	}

	seg->ip = buf->data;
	seg->chksum_ok = false;

	if (IS_ENABLED(CONFIG_NET_IPV6) && gro_is_ipv6(seg->ip)) {
		const struct net_ipv6_hdr *ipv6 = (const struct net_ipv6_hdr *)seg->ip;

		if (buf->len < NET_IPV6H_LEN) {
			return GRO_UNKNOWN;
		}

		if (ipv6->nexthdr == NET_IPPROTO_UDP || ipv6->nexthdr == NET_IPPROTO_ICMPV6) {
			return GRO_OTHER;
		}

		/* An extension header can be followed by TCP */
		if (ipv6->nexthdr != NET_IPPROTO_TCP) {
			return GRO_UNKNOWN;
		}

		seg->ip_hdr_len = NET_IPV6H_LEN;
		seg->ip_len = NET_IPV6H_LEN + net_ntohs(ipv6->len);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && (seg->ip[0] & 0xf0) == 0x40) {
		const struct net_ipv4_hdr *ipv4 = (const struct net_ipv4_hdr *)seg->ip;

		if (buf->len < NET_IPV4H_LEN) {
			return GRO_UNKNOWN;
		}

		if (ipv4->proto != NET_IPPROTO_TCP) {
			return GRO_OTHER;
		}

		/* Options, or a fragment that reassembly may join with held data */
		if (ipv4->vhl != 0x45 || (sys_get_be16(ipv4->offset) & GRO_IPV4_FRAGMENT) != 0U) {
			return GRO_UNKNOWN;
		}

		seg->ip_hdr_len = NET_IPV4H_LEN;
		seg->ip_len = net_ntohs(ipv4->len);
	} else {
		return GRO_OTHER;
	}

	if (buf->len < seg->ip_hdr_len + NET_TCPH_LEN) {
		return GRO_UNKNOWN;
	}

	seg->tcp = (struct net_tcp_hdr *)(seg->ip + seg->ip_hdr_len);
	tcp_len = (seg->tcp->offset >> 4) * 4U;
	if (tcp_len < NET_TCPH_LEN || buf->len < seg->ip_hdr_len + tcp_len) {
		return GRO_UNKNOWN;
	}

	/* The flow is known from here on */
	seg->hdr_len = seg->ip_hdr_len + tcp_len;

	/* A length that differs from the IP header is left to the IP input */
	if (seg->ip_len <= seg->hdr_len || seg->ip_len != net_pkt_get_len(pkt)) {
		return GRO_TCP;
	}

	seg->payload = seg->ip_len - seg->hdr_len;

	if ((seg->tcp->flags & ~GRO_TCP_PSH) != GRO_TCP_ACK) {
		return GRO_TCP;
	}

	/* A device cannot check the TCP checksum of a fragmented segment, so
	 * TCP checks a reassembled one itself. Merged, that check would cover
	 * the payload of other segments with this segment's checksum.
	 */
	if (net_pkt_is_ip_reassembled(pkt)) {
		return GRO_TCP;
	}

	if (!gro_dst_is_local(pkt, seg) || !gro_chksum_ok(pkt, seg)) {
		return GRO_TCP;
	}

	return GRO_CANDIDATE;
}

static bool gro_same_flow(const struct net_gro_flow *flow, struct net_pkt *pkt,
			  const struct gro_seg *seg)
{
	const uint8_t *ip = flow->head->buffer->data;
	const struct net_tcp_hdr *tcp;
	size_t addr_off;
	size_t addr_len;

	if (net_pkt_iface(flow->head) != net_pkt_iface(pkt) ||
	    gro_is_ipv6(ip) != gro_is_ipv6(seg->ip)) {
		return false;
	}

	if (gro_is_ipv6(ip)) {
		addr_off = offsetof(struct net_ipv6_hdr, src);
		addr_len = 2U * NET_IPV6_ADDR_SIZE;
		tcp = (const struct net_tcp_hdr *)(ip + NET_IPV6H_LEN);
	} else {
		addr_off = offsetof(struct net_ipv4_hdr, src);
		addr_len = 2U * NET_IPV4_ADDR_SIZE;
		tcp = (const struct net_tcp_hdr *)(ip + NET_IPV4H_LEN);
	}

	return memcmp(ip + addr_off, seg->ip + addr_off, addr_len) == 0 &&
	       tcp->src_port == seg->tcp->src_port && tcp->dst_port == seg->tcp->dst_port;
}

static bool gro_can_merge(const struct net_gro_flow *flow, const struct gro_seg *seg)
{
	const uint8_t *ip = flow->head->buffer->data;
	const struct net_tcp_hdr *tcp = (const struct net_tcp_hdr *)(ip + seg->ip_hdr_len);
	size_t opts_len = seg->hdr_len - seg->ip_hdr_len - NET_TCPH_LEN;
	uint32_t max_len;

	if (sys_get_be32(seg->tcp->seq) != flow->next_seq ||
	    memcmp(tcp->ack, seg->tcp->ack, sizeof(tcp->ack)) != 0 ||
	    seg->hdr_len != flow->hdr_len ||
	    memcmp(tcp->optdata, seg->tcp->optdata, opts_len) != 0 ||
	    seg->payload > flow->seg_len) {
		return false;
	}

	if (gro_is_ipv6(ip)) {
		const struct net_ipv6_hdr *ipv6 = (const struct net_ipv6_hdr *)ip;
		const struct net_ipv6_hdr *seg_ipv6 = (const struct net_ipv6_hdr *)seg->ip;

		/* Version, traffic class and flow label, then the hop limit */
		if (memcmp(ipv6, seg_ipv6, offsetof(struct net_ipv6_hdr, len)) != 0 ||
		    ipv6->hop_limit != seg_ipv6->hop_limit) {
			return false;
		}

		max_len = NET_IPV6H_LEN + UINT16_MAX;
	} else {
		const struct net_ipv4_hdr *ipv4 = (const struct net_ipv4_hdr *)ip;
		const struct net_ipv4_hdr *seg_ipv4 = (const struct net_ipv4_hdr *)seg->ip;
		uint16_t flags = sys_get_be16(ipv4->offset) ^ sys_get_be16(seg_ipv4->offset);

		if (ipv4->tos != seg_ipv4->tos || ipv4->ttl != seg_ipv4->ttl ||
		    (flags & GRO_IPV4_DF) != 0U) {
			return false;
		}

		max_len = UINT16_MAX;
	}

	return flow->ip_len + seg->payload <= max_len;
}

static void gro_deliver(struct net_gro *gro, struct net_gro_flow *flow)
{
	struct net_pkt *pkt = flow->head;
	struct net_if *iface = net_pkt_iface(pkt);
	uint8_t *ip = pkt->buffer->data;

	flow->head = NULL;
	flow->tail = NULL;
	gro->held--;

	if (flow->segs > 1U) {
		if (gro_is_ipv6(ip)) {
			struct net_ipv6_hdr *ipv6 = (struct net_ipv6_hdr *)ip;

			ipv6->len = net_htons(flow->ip_len - NET_IPV6H_LEN);
		} else {
			struct net_ipv4_hdr *ipv4 = (struct net_ipv4_hdr *)ip;

			ipv4->len = net_htons(flow->ip_len);

			if (net_if_need_calc_rx_checksum(net_pkt_iface(pkt),
							 NET_IF_CHECKSUM_IPV4_HEADER)) {
				uint16_t chksum = 0U;

				ipv4->chksum = 0U;
				(void)net_calc_chksum_ipv4(pkt, &chksum);
				ipv4->chksum = chksum;
			}
		}
	}

	NET_DBG("pkt %p, %u segments, IP length %u", pkt, flow->segs, flow->ip_len);

	net_core_gro_ip_input(pkt);

	net_if_users_put(iface);
}

static void gro_flush_flow(struct net_gro *gro, struct net_gro_flow *flow)
{
	if (flow->head != NULL) {
		gro_deliver(gro, flow);
	}
}

static void gro_flush_all(struct net_gro *gro)
{
	ARRAY_FOR_EACH_PTR(gro->flows, flow) {
		gro_flush_flow(gro, flow);
	}
}

static struct net_gro_flow *gro_find(struct net_gro *gro, struct net_pkt *pkt,
				     const struct gro_seg *seg)
{
	ARRAY_FOR_EACH_PTR(gro->flows, flow) {
		if (flow->head != NULL && gro_same_flow(flow, pkt, seg)) {
			return flow;
		}
	}

	return NULL;
}

/* A free entry, or the oldest one after passing its packet on */
static struct net_gro_flow *gro_alloc(struct net_gro *gro)
{
	struct net_gro_flow *oldest = &gro->flows[0];

	ARRAY_FOR_EACH_PTR(gro->flows, flow) {
		if (flow->head == NULL) {
			return flow;
		}

		if ((int32_t)(flow->stamp - oldest->stamp) < 0) {
			oldest = flow;
		}
	}

	gro_deliver(gro, oldest);

	return oldest;
}

/* The last segment of a packet: pushed, short, or the limit reached */
static bool gro_ends_flow(const struct net_gro_flow *flow, const struct gro_seg *seg)
{
	return (seg->tcp->flags & GRO_TCP_PSH) != 0U || seg->payload < flow->seg_len ||
	       flow->segs >= CONFIG_NET_GRO_MAX_SEGS;
}

static void gro_hold(struct net_gro *gro, struct net_gro_flow *flow, struct net_pkt *pkt,
		     const struct gro_seg *seg)
{
	net_pkt_set_rx_chksum_ok(pkt, seg->chksum_ok);

	flow->head = pkt;
	flow->tail = net_buf_frag_last(pkt->buffer);
	flow->stamp = gro->stamp;
	gro->stamp++;
	flow->next_seq = sys_get_be32(seg->tcp->seq) + seg->payload;
	flow->ip_len = seg->ip_len;
	flow->seg_len = seg->payload;
	flow->hdr_len = seg->hdr_len;
	flow->segs = 1U;
	gro->held++;
}

static void gro_merge(struct net_gro_flow *flow, struct net_pkt *pkt, const struct gro_seg *seg)
{
	uint8_t *ip = flow->head->buffer->data;
	struct net_tcp_hdr *tcp = (struct net_tcp_hdr *)(ip + seg->ip_hdr_len);

	/* The window of the newest segment, which has the same ACK */
	memcpy(tcp->wnd, seg->tcp->wnd, sizeof(tcp->wnd));
	tcp->flags |= seg->tcp->flags & GRO_TCP_PSH;

	net_buf_pull(pkt->buffer, seg->hdr_len);

	/* Free a buffer that held only headers. Some readers of a packet,
	 * such as the checksum calculation, stop at an empty buffer.
	 */
	if (pkt->buffer->len == 0U) {
		pkt->buffer = net_buf_frag_del(NULL, pkt->buffer);
	}

	net_buf_frag_add(flow->tail, pkt->buffer);
	flow->tail = net_buf_frag_last(pkt->buffer);
	pkt->buffer = NULL;
	net_pkt_unref(pkt);

	flow->next_seq += seg->payload;
	flow->ip_len += seg->payload;
	flow->segs++;
}

bool net_gro_receive(struct net_gro *gro, struct net_pkt *pkt)
{
	struct net_gro_flow *flow;
	struct gro_seg seg = {0};

	switch (gro_classify(pkt, &seg)) {
	case GRO_OTHER:
		return false;
	case GRO_UNKNOWN:
		gro_flush_all(gro);
		return false;
	case GRO_TCP:
		flow = gro_find(gro, pkt, &seg);
		if (flow != NULL) {
			gro_deliver(gro, flow);
		}

		return false;
	case GRO_CANDIDATE:
		break;
	default:
		return false;
	}

	flow = gro_find(gro, pkt, &seg);
	if (flow != NULL && gro_can_merge(flow, &seg)) {
		gro_merge(flow, pkt, &seg);
	} else {
		if (flow != NULL) {
			gro_deliver(gro, flow);
		} else {
			flow = gro_alloc(gro);
		}

		/* A held packet keeps its interface in use until it is delivered */
		if (!net_if_users_get(net_pkt_iface(pkt))) {
			return false;
		}

		gro_hold(gro, flow, pkt, &seg);
	}

	if (gro_ends_flow(flow, &seg)) {
		gro_deliver(gro, flow);
	}

	return true;
}

void net_gro_flush(struct net_gro *gro)
{
	if (gro->held != 0U) {
		gro_flush_all(gro);
	}
}
