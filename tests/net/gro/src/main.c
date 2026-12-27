/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, LOG_LEVEL_INF);

#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>

#include "connection.h"
#include "gro.h"
#include "net_private.h"
#include "net_stats.h"

#define SRC_PORT   4242
#define DST_PORT   4243
#define SEG_LEN    1000
#define FRAME_MAX  (NET_ETH_MTU + sizeof(struct net_eth_hdr))
#define MAX_RECS   32
#define RX_WAIT_MS 500

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

#define ISN 1000000U

/* Packets one RX queue can hold */
#if NET_TC_RX_EFFECTIVE_COUNT > 1
#define RX_QUEUE_PKTS (CONFIG_NET_PKT_RX_COUNT / NET_TC_RX_EFFECTIVE_COUNT)
#else
#define RX_QUEUE_PKTS CONFIG_NET_PKT_RX_COUNT
#endif

enum test_iface {
	IF_SW,      /* the stack checks the RX checksums */
	IF_OFFLOAD, /* the device has checked them */
	IF_COUNT,
};

struct gro_eth_ctx {
	struct net_if *iface;
	uint8_t mac[6];
};

static struct gro_eth_ctx eth_ctx[IF_COUNT];

static const uint8_t peer_mac[] = {0x00, 0x00, 0x5e, 0x00, 0x53, 0xff};

static struct net_in_addr my_addr4[IF_COUNT] = {
	{{{192, 0, 2, 1}}},
	{{{198, 51, 100, 1}}},
};
static struct net_in_addr peer_addr4 = {{{192, 0, 2, 2}}};
static struct net_in_addr other_addr4 = {{{192, 0, 2, 3}}};
static struct net_in6_addr my_addr6[IF_COUNT] = {
	{{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1}}},
	{{{0x20, 0x01, 0x0d, 0xb8, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1}}},
};
static struct net_in6_addr peer_addr6 = {
	{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x2}}};

/* One TCP segment as the peer sends it */
struct seg {
	net_sa_family_t family;
	enum test_iface iface;
	uint16_t sport;
	uint32_t seq;
	uint32_t ack;
	uint16_t len;
	uint8_t flags;
	uint16_t wnd;
	uint8_t ttl;
	uint8_t tos;
	uint8_t opts_len;
	/* Timestamp option value, sent with two NOPs in place of opts_len */
	uint32_t tsval;
	uint8_t ipv4_opts_len;
	bool ipv4_mf;
	bool ipv4_no_df;
	bool ipv6_hbh;
	bool bad_tcp_chksum;
	bool bad_ip_chksum;
	bool not_local;
	/* Length of the first buffer of the frame, 0 for full buffers */
	uint16_t first_len;
	/* Bytes of Ethernet padding after the IP packet */
	uint8_t pad;
};

/* A packet as it reached the TCP layer */
struct rec {
	net_sa_family_t family;
	uint16_t sport;
	uint32_t ip_len;
	uint32_t seq;
	uint8_t flags;
	uint16_t wnd;
	uint32_t payload;
	bool payload_ok;
	bool empty_buf;
	bool chksum_ok;
	/* UDP packets received before this one */
	int udp_before;
};

static struct rec recs[MAX_RECS];
static int rec_count;
static int udp_count;
static K_SEM_DEFINE(rx_sem, 0, K_SEM_MAX_LIMIT);

static uint8_t pattern(uint32_t seq)
{
	return (uint8_t)(seq * 7U + (seq >> 8));
}

static struct seg seg_default(net_sa_family_t family, uint32_t seq, uint16_t len)
{
	return (struct seg){
		.family = family,
		.iface = IF_SW,
		.sport = SRC_PORT,
		.seq = seq,
		.ack = 5000U,
		.len = len,
		.flags = TCP_ACK,
		.wnd = 2000U,
		.ttl = 64U,
	};
}

static uint32_t chksum_add(uint32_t sum, const uint8_t *data, size_t len)
{
	for (size_t i = 0; i + 1U < len; i += 2U) {
		sum += sys_get_be16(&data[i]);
	}

	if ((len & 1U) != 0U) {
		sum += (uint32_t)data[len - 1U] << 8;
	}

	return sum;
}

static uint16_t chksum_fold(uint32_t sum)
{
	while ((sum >> 16) != 0U) {
		sum = (sum & 0xffffU) + (sum >> 16);
	}

	return (uint16_t)~sum;
}

/* Build an Ethernet frame for a segment, return its length */
static size_t build_frame(uint8_t *frame, const struct seg *s)
{
	struct net_eth_hdr *eth = (struct net_eth_hdr *)frame;
	uint8_t *ip = frame + sizeof(*eth);
	size_t ip_hdr_len;
	size_t tcp_len = NET_TCPH_LEN + s->opts_len;
	uint8_t *tcp;
	uint8_t *payload;
	uint32_t sum;

	memcpy(eth->dst.addr, eth_ctx[s->iface].mac, sizeof(eth->dst.addr));
	memcpy(eth->src.addr, peer_mac, sizeof(eth->src.addr));

	if (s->family == NET_AF_INET6) {
		struct net_ipv6_hdr *ipv6 = (struct net_ipv6_hdr *)ip;
		size_t ext_len = s->ipv6_hbh ? 8U : 0U;

		eth->type = net_htons(NET_ETH_PTYPE_IPV6);
		ip_hdr_len = NET_IPV6H_LEN + ext_len;
		memset(ipv6, 0, NET_IPV6H_LEN);
		ipv6->vtc = 0x60;
		ipv6->len = net_htons(ext_len + tcp_len + s->len);
		ipv6->nexthdr = s->ipv6_hbh ? NET_IPV6_NEXTHDR_HBHO : NET_IPPROTO_TCP;
		ipv6->hop_limit = s->ttl;
		net_ipv6_addr_copy_raw(ipv6->src, peer_addr6.s6_addr);
		net_ipv6_addr_copy_raw(ipv6->dst, my_addr6[s->iface].s6_addr);

		if (s->ipv6_hbh) {
			uint8_t *hbh = ip + NET_IPV6H_LEN;

			memset(hbh, 0, 8);
			hbh[0] = NET_IPPROTO_TCP;
			/* PadN over the rest */
			hbh[2] = 1U;
			hbh[3] = 4U;
		}

		sum = chksum_add(0U, ipv6->src, 2U * NET_IPV6_ADDR_SIZE);
		sum += tcp_len + s->len + NET_IPPROTO_TCP;
	} else {
		struct net_ipv4_hdr *ipv4 = (struct net_ipv4_hdr *)ip;

		eth->type = net_htons(NET_ETH_PTYPE_IP);
		ip_hdr_len = NET_IPV4H_LEN + s->ipv4_opts_len;
		memset(ipv4, 0, ip_hdr_len);
		ipv4->vhl = 0x40 | (ip_hdr_len / 4U);
		ipv4->tos = s->tos;
		ipv4->len = net_htons(ip_hdr_len + tcp_len + s->len);
		sys_put_be16(s->ipv4_mf ? 0x2000 : (s->ipv4_no_df ? 0 : 0x4000), ipv4->offset);
		ipv4->ttl = s->ttl;
		ipv4->proto = NET_IPPROTO_TCP;
		net_ipv4_addr_copy_raw(ipv4->src, peer_addr4.s4_addr);
		net_ipv4_addr_copy_raw(ipv4->dst, s->not_local ? other_addr4.s4_addr
							       : my_addr4[s->iface].s4_addr);
		/* NOP options */
		memset(ip + NET_IPV4H_LEN, 1, s->ipv4_opts_len);
		ipv4->chksum = net_htons(chksum_fold(chksum_add(0U, ip, ip_hdr_len)));
		if (s->bad_ip_chksum) {
			ipv4->chksum ^= 0x0101;
		}

		sum = chksum_add(0U, ipv4->src, 2U * NET_IPV4_ADDR_SIZE);
		sum += tcp_len + s->len + NET_IPPROTO_TCP;
	}

	tcp = ip + ip_hdr_len;
	memset(tcp, 0, tcp_len);
	sys_put_be16(s->sport, &tcp[0]);
	sys_put_be16(DST_PORT, &tcp[2]);
	sys_put_be32(s->seq, &tcp[4]);
	sys_put_be32(s->ack, &tcp[8]);
	tcp[12] = (uint8_t)((tcp_len / 4U) << 4);
	tcp[13] = s->flags;
	sys_put_be16(s->wnd, &tcp[14]);
	if (s->tsval != 0U) {
		uint8_t *opt = tcp + NET_TCPH_LEN;

		opt[0] = 1U;
		opt[1] = 1U;
		opt[2] = 8U;
		opt[3] = 10U;
		sys_put_be32(s->tsval, &opt[4]);
		sys_put_be32(0U, &opt[8]);
	} else {
		/* NOP options */
		memset(tcp + NET_TCPH_LEN, 1, s->opts_len);
	}

	payload = tcp + tcp_len;
	for (uint16_t i = 0; i < s->len; i++) {
		payload[i] = pattern(s->seq + i);
	}

	sum = chksum_add(sum, tcp, tcp_len + s->len);
	sys_put_be16(chksum_fold(sum), &tcp[16]);
	if (s->bad_tcp_chksum) {
		tcp[16] ^= 0x01;
	}

	memset(payload + s->len, 0, s->pad);

	return sizeof(*eth) + ip_hdr_len + tcp_len + s->len + s->pad;
}

/* Put a frame into a packet, in buffers of at most first_len and 128 bytes */
static struct net_pkt *frame_pkt(struct net_if *iface, const uint8_t *frame, size_t len,
				 size_t first_len)
{
	struct net_pkt *pkt = net_pkt_rx_alloc_on_iface(iface, K_NO_WAIT);
	size_t off = 0;

	zassert_not_null(pkt, "no RX packet");

	while (off < len) {
		size_t chunk = MIN(len - off, (off == 0U && first_len > 0U) ? first_len : 128U);
		struct net_buf *buf = net_pkt_get_reserve_rx_data(chunk, K_NO_WAIT);

		zassert_not_null(buf, "no RX buffer");
		chunk = MIN(chunk, net_buf_tailroom(buf));
		net_buf_add_mem(buf, frame + off, chunk);
		net_pkt_append_buffer(pkt, buf);
		off += chunk;
	}

	return pkt;
}

static void inject(const struct seg *s)
{
	static uint8_t frame[FRAME_MAX + 64];
	struct net_if *iface = eth_ctx[s->iface].iface;
	size_t len = build_frame(frame, s);

	zassert_ok(net_recv_data(iface, frame_pkt(iface, frame, len, s->first_len)));
}

/* Inject segments while the RX thread cannot run, so that they wait in its
 * queue together, then let it process them.
 */
static void inject_burst(const struct seg *segs, size_t count)
{
	k_sched_lock();

	for (size_t i = 0; i < count; i++) {
		inject(&segs[i]);
	}

	k_sched_unlock();
}

/* Send an IPv4 segment as two fragments. Their reassembly puts the segment
 * back at the end of the RX queue as one packet.
 */
static void inject_fragmented(const struct seg *s)
{
	static uint8_t frame[FRAME_MAX + 64];
	static uint8_t frag[FRAME_MAX + 64];
	struct net_if *iface = eth_ctx[s->iface].iface;
	struct net_ipv4_hdr *ipv4 = (struct net_ipv4_hdr *)(frag + sizeof(struct net_eth_hdr));
	size_t hdr_len = sizeof(struct net_eth_hdr) + NET_IPV4H_LEN;
	size_t ip_payload = build_frame(frame, s) - hdr_len;
	size_t first = ROUND_UP(ip_payload / 2U, 8U);

	for (size_t off = 0U; off < ip_payload; off += first) {
		size_t chunk = MIN(first, ip_payload - off);
		bool more = off + chunk < ip_payload;

		memcpy(frag, frame, hdr_len);
		memcpy(frag + hdr_len, frame + hdr_len + off, chunk);
		ipv4->len = net_htons(NET_IPV4H_LEN + chunk);
		sys_put_be16((uint16_t)s->seq, ipv4->id);
		sys_put_be16((more ? 0x2000U : 0U) | (off / 8U), ipv4->offset);
		ipv4->chksum = 0U;
		ipv4->chksum =
			net_htons(chksum_fold(chksum_add(0U, (uint8_t *)ipv4, NET_IPV4H_LEN)));

		zassert_ok(net_recv_data(iface, frame_pkt(iface, frag, hdr_len + chunk, 0U)));
	}
}

/* Wait for count packets at the TCP layer, and check that no more come */
static void wait_recs(int count)
{
	for (int i = 0; i < count; i++) {
		zassert_ok(k_sem_take(&rx_sem, K_MSEC(RX_WAIT_MS)), "got %d of %d packets", i,
			   count);
	}

	zexpect_equal(k_sem_take(&rx_sem, K_MSEC(50)), -EAGAIN, "more than %d packets", count);
	zassert_equal(rec_count, count);
}

static void expect_rec(int idx, uint32_t seq, uint32_t payload, uint8_t flags)
{
	const struct rec *r = &recs[idx];
	uint32_t ip_hdr_len = (r->family == NET_AF_INET) ? NET_IPV4H_LEN : NET_IPV6H_LEN;

	zexpect_equal(r->seq, seq, "rec %d seq %u", idx, r->seq);
	zexpect_equal(r->payload, payload, "rec %d payload %u", idx, r->payload);
	zexpect_equal(r->flags, flags, "rec %d flags 0x%02x", idx, r->flags);
	zexpect_true(r->payload_ok, "rec %d payload bytes", idx);
	zexpect_false(r->empty_buf, "rec %d has an empty buffer", idx);
	zexpect_equal(r->ip_len, ip_hdr_len + NET_TCPH_LEN + payload, "rec %d IP length %u", idx,
		      r->ip_len);
}

static enum net_verdict tcp_cb(struct net_conn *conn, struct net_pkt *pkt,
			       union net_ip_header *ip_hdr, union net_proto_header *proto_hdr,
			       void *user_data)
{
	struct rec *r = &recs[rec_count < MAX_RECS ? rec_count : MAX_RECS - 1];
	struct net_tcp_hdr *tcp = proto_hdr->tcp;
	size_t hdr_len;
	uint8_t data[64];

	ARG_UNUSED(conn);
	ARG_UNUSED(user_data);

	r->family = net_pkt_family(pkt);
	r->udp_before = udp_count;
	if (r->family == NET_AF_INET) {
		r->ip_len = net_ntohs(ip_hdr->ipv4->len);
		hdr_len = NET_IPV4H_LEN + net_pkt_ipv4_opts_len(pkt);
	} else {
		r->ip_len = NET_IPV6H_LEN + net_ntohs(ip_hdr->ipv6->len);
		hdr_len = NET_IPV6H_LEN + net_pkt_ipv6_ext_len(pkt);
	}

	hdr_len += (tcp->offset >> 4) * 4U;
	r->sport = net_ntohs(tcp->src_port);
	r->seq = sys_get_be32(tcp->seq);
	r->flags = tcp->flags;
	r->wnd = sys_get_be16(tcp->wnd);
	r->payload = net_pkt_get_len(pkt) - hdr_len;
	r->chksum_ok = net_pkt_is_rx_chksum_ok(pkt);

	r->empty_buf = false;
	for (struct net_buf *buf = pkt->buffer; buf != NULL; buf = buf->frags) {
		if (buf->len == 0U) {
			r->empty_buf = true;
		}
	}

	r->payload_ok = true;
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	if (net_pkt_skip(pkt, hdr_len) < 0) {
		r->payload_ok = false;
	}

	for (uint32_t off = 0; r->payload_ok && off < r->payload; off += sizeof(data)) {
		size_t chunk = MIN(sizeof(data), r->payload - off);

		if (net_pkt_read(pkt, data, chunk) < 0) {
			r->payload_ok = false;
			break;
		}

		for (size_t i = 0; i < chunk; i++) {
			if (data[i] != pattern(r->seq + off + i)) {
				r->payload_ok = false;
				break;
			}
		}
	}

	rec_count++;
	net_pkt_unref(pkt);
	k_sem_give(&rx_sem);

	return NET_OK;
}

static enum net_verdict udp_cb(struct net_conn *conn, struct net_pkt *pkt,
			       union net_ip_header *ip_hdr, union net_proto_header *proto_hdr,
			       void *user_data)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(ip_hdr);
	ARG_UNUSED(proto_hdr);
	ARG_UNUSED(user_data);

	udp_count++;
	net_pkt_unref(pkt);

	return NET_OK;
}

static enum ethernet_hw_caps eth_caps_none(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return 0;
}

static enum ethernet_hw_caps eth_caps_offload(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return ETHERNET_HW_RX_CHKSUM_OFFLOAD;
}

static int eth_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static void eth_iface_init(struct net_if *iface)
{
	struct gro_eth_ctx *ctx = net_if_get_device(iface)->data;
	int idx = ctx - eth_ctx;

	ctx->iface = iface;
	ctx->mac[0] = 0x00;
	ctx->mac[1] = 0x00;
	ctx->mac[2] = 0x5e;
	ctx->mac[3] = 0x00;
	ctx->mac[4] = 0x53;
	ctx->mac[5] = idx;

	net_if_set_link_addr(iface, ctx->mac, sizeof(ctx->mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
}

static int eth_dev_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static DEVICE_API(ethernet, eth_api_sw) = {
	.iface_api.init = eth_iface_init,
	.get_capabilities = eth_caps_none,
	.send = eth_send,
};

static DEVICE_API(ethernet, eth_api_offload) = {
	.iface_api.init = eth_iface_init,
	.get_capabilities = eth_caps_offload,
	.send = eth_send,
};

ETH_NET_DEVICE_INIT(eth_gro_sw, "eth_gro_sw", eth_dev_init, NULL, &eth_ctx[IF_SW], NULL,
		    CONFIG_ETH_INIT_PRIORITY, &eth_api_sw, NET_ETH_MTU);
ETH_NET_DEVICE_INIT(eth_gro_offload, "eth_gro_offload", eth_dev_init, NULL, &eth_ctx[IF_OFFLOAD],
		    NULL, CONFIG_ETH_INIT_PRIORITY, &eth_api_offload, NET_ETH_MTU);

static void register_conn(uint16_t proto, enum net_sock_type type, net_sa_family_t family,
			  net_conn_cb_t cb)
{
	struct net_conn_handle *handle;

	zassert_ok(net_conn_register(proto, type, family, NULL, NULL, 0, DST_PORT, NULL, cb, NULL,
				     &handle));
}

static void *gro_setup(void)
{
	for (int i = 0; i < IF_COUNT; i++) {
		struct net_if *iface = eth_ctx[i].iface;

		zassert_not_null(iface);
		zassert_not_null(net_if_ipv4_addr_add(iface, &my_addr4[i], NET_ADDR_MANUAL, 0));
		zassert_not_null(net_if_ipv6_addr_add(iface, &my_addr6[i], NET_ADDR_MANUAL, 0));
		net_if_up(iface);
	}

	register_conn(NET_IPPROTO_TCP, NET_SOCK_STREAM, NET_AF_INET, tcp_cb);
	register_conn(NET_IPPROTO_TCP, NET_SOCK_STREAM, NET_AF_INET6, tcp_cb);
	register_conn(NET_IPPROTO_UDP, NET_SOCK_DGRAM, NET_AF_INET, udp_cb);

	return NULL;
}

static void gro_before(void *fixture)
{
	ARG_UNUSED(fixture);

	memset(recs, 0, sizeof(recs));
	rec_count = 0;
	udp_count = 0;
	k_sem_reset(&rx_sem);
}

/* A run of segments, each following the previous one */
static void make_run(struct seg *segs, size_t count, net_sa_family_t family, uint32_t seq)
{
	for (size_t i = 0; i < count; i++) {
		segs[i] = seg_default(family, seq + i * SEG_LEN, SEG_LEN);
	}
}

static void check_in_order(net_sa_family_t family)
{
	struct seg segs[5];

	make_run(segs, ARRAY_SIZE(segs), family, ISN);
	segs[4].wnd = 3000U;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(1);
	expect_rec(0, ISN, 5U * SEG_LEN, TCP_ACK);
	zexpect_equal(recs[0].wnd, 3000U, "window of the last segment");
	zexpect_true(recs[0].chksum_ok);
}

ZTEST(net_gro, test_in_order_ipv4)
{
	check_in_order(NET_AF_INET);
}

ZTEST(net_gro, test_in_order_ipv6)
{
	check_in_order(NET_AF_INET6);
}

/* Without a burst, every segment is passed on as it is */
ZTEST(net_gro, test_no_burst)
{
	struct seg segs[3];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);

	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		inject(&segs[i]);
		zassert_ok(k_sem_take(&rx_sem, K_MSEC(RX_WAIT_MS)));
		zassert_equal(rec_count, i + 1);
	}

	for (int i = 0; i < 3; i++) {
		expect_rec(i, ISN + i * SEG_LEN, SEG_LEN, TCP_ACK);
	}
}

ZTEST(net_gro, test_psh_ends_packet)
{
	struct seg segs[6];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].flags |= TCP_PSH;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 3U * SEG_LEN, TCP_ACK | TCP_PSH);
	expect_rec(1, ISN + 3U * SEG_LEN, 3U * SEG_LEN, TCP_ACK);
}

ZTEST(net_gro, test_short_segment_ends_packet)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET6, ISN);
	segs[1].len = 400U;
	for (size_t i = 2; i < ARRAY_SIZE(segs); i++) {
		segs[i].seq = segs[i - 1].seq + segs[i - 1].len;
	}

	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, SEG_LEN + 400U, TCP_ACK);
	expect_rec(1, ISN + SEG_LEN + 400U, 2U * SEG_LEN, TCP_ACK);
}

/* A segment longer than the first one starts a new packet */
ZTEST(net_gro, test_longer_segment_not_merged)
{
	struct seg segs[3];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[0].len = 500U;
	segs[1].seq = ISN + 500U;
	segs[2].seq = segs[1].seq + SEG_LEN;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 500U, TCP_ACK);
	expect_rec(1, ISN + 500U, 2U * SEG_LEN, TCP_ACK);
}

ZTEST(net_gro, test_seq_gap)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].seq += SEG_LEN;
	segs[3].seq += SEG_LEN;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + 3U * SEG_LEN, 2U * SEG_LEN, TCP_ACK);
}

static void check_split_at(struct seg *segs, size_t count)
{
	inject_burst(segs, count);

	wait_recs(2);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + 2U * SEG_LEN, (count - 2U) * SEG_LEN, TCP_ACK);
}

ZTEST(net_gro, test_ack_change)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].ack += 100U;
	segs[3].ack += 100U;
	check_split_at(segs, ARRAY_SIZE(segs));
}

ZTEST(net_gro, test_option_change)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET6, ISN);
	for (size_t i = 2; i < ARRAY_SIZE(segs); i++) {
		segs[i].opts_len = 4U;
	}

	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	zexpect_equal(recs[1].seq, ISN + 2U * SEG_LEN);
	zexpect_equal(recs[1].payload, 2U * SEG_LEN);
	zexpect_true(recs[1].payload_ok);
}

/* A timestamp that ticks keeps the length of the options */
ZTEST(net_gro, test_option_value_change)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		segs[i].opts_len = 12U;
		segs[i].tsval = (i < 2U) ? 1000U : 1001U;
	}

	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	zexpect_equal(recs[0].seq, ISN);
	zexpect_equal(recs[0].payload, 2U * SEG_LEN);
	zexpect_equal(recs[1].seq, ISN + 2U * SEG_LEN);
	zexpect_equal(recs[1].payload, 2U * SEG_LEN);
	zexpect_true(recs[0].payload_ok && recs[1].payload_ok);
}

ZTEST(net_gro, test_ttl_change)
{
	struct seg segs[3];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].ttl = 63U;
	check_split_at(segs, ARRAY_SIZE(segs));
}

ZTEST(net_gro, test_tos_change)
{
	struct seg segs[3];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	/* CE mark */
	segs[2].tos = 0x03;
	check_split_at(segs, ARRAY_SIZE(segs));
}

ZTEST(net_gro, test_hop_limit_change)
{
	struct seg segs[3];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET6, ISN);
	segs[2].ttl = 63U;
	check_split_at(segs, ARRAY_SIZE(segs));
}

/* A control segment comes after the data held before it */
static void check_control(uint8_t flags)
{
	struct seg segs[4];

	make_run(segs, 3, NET_AF_INET, ISN);
	segs[3] = seg_default(NET_AF_INET, ISN + 3U * SEG_LEN, 0U);
	segs[3].flags = flags;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 3U * SEG_LEN, TCP_ACK);
	zexpect_equal(recs[1].flags, flags);
	zexpect_equal(recs[1].seq, ISN + 3U * SEG_LEN);
}

ZTEST(net_gro, test_fin_after_data)
{
	check_control(TCP_FIN | TCP_ACK);
}

ZTEST(net_gro, test_rst_after_data)
{
	check_control(TCP_RST | TCP_ACK);
}

ZTEST(net_gro, test_syn_after_data)
{
	check_control(TCP_SYN);
}

/* FIN with data is not merged either */
ZTEST(net_gro, test_fin_with_data)
{
	struct seg segs[3];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].flags |= TCP_FIN;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + 2U * SEG_LEN, SEG_LEN, TCP_ACK | TCP_FIN);
}

/* Pure ACKs and duplicate ACKs pass through one by one, in order */
ZTEST(net_gro, test_pure_acks)
{
	struct seg segs[5];

	make_run(segs, 2, NET_AF_INET, ISN);
	for (size_t i = 2; i < ARRAY_SIZE(segs); i++) {
		segs[i] = seg_default(NET_AF_INET, ISN + 2U * SEG_LEN, 0U);
	}

	segs[3].ack += 10U;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(4);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	for (int i = 1; i < 4; i++) {
		zexpect_equal(recs[i].payload, 0U, "rec %d", i);
	}
}

ZTEST(net_gro, test_max_segs)
{
	static struct seg segs[CONFIG_NET_GRO_MAX_SEGS + 2];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, CONFIG_NET_GRO_MAX_SEGS * SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + CONFIG_NET_GRO_MAX_SEGS * SEG_LEN, 2U * SEG_LEN, TCP_ACK);
}

/* Segments of this length that fit in the 16-bit IPv4 total length */
#define LIMIT_SEG_LEN 1440U
#define LIMIT_FIT     ((UINT16_MAX - NET_IPV4H_LEN - NET_TCPH_LEN) / LIMIT_SEG_LEN)

/* The IPv4 total length must stay within 16 bits. Only a segment limit above
 * LIMIT_FIT reaches it.
 */
ZTEST(net_gro, test_ip_length_limit)
{
	static struct seg segs[LIMIT_FIT + 2];

	if (CONFIG_NET_GRO_MAX_SEGS <= LIMIT_FIT) {
		ztest_test_skip();
	}

	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		segs[i] = seg_default(NET_AF_INET, ISN + i * LIMIT_SEG_LEN, LIMIT_SEG_LEN);
	}

	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, LIMIT_FIT * LIMIT_SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + LIMIT_FIT * LIMIT_SEG_LEN, 2U * LIMIT_SEG_LEN, TCP_ACK);
}

ZTEST(net_gro, test_interleaved_flows)
{
	struct seg segs[6];

	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		segs[i] = seg_default(NET_AF_INET, ISN + (i / 2U) * SEG_LEN, SEG_LEN);
		segs[i].sport = SRC_PORT + (i % 2U);
	}

	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	for (int i = 0; i < 2; i++) {
		expect_rec(i, ISN, 3U * SEG_LEN, TCP_ACK);
	}

	zexpect_not_equal(recs[0].sport, recs[1].sport);
}

/* With more flows than entries, the oldest one is passed on first */
ZTEST(net_gro, test_flow_table_full)
{
	struct seg segs[2 * (CONFIG_NET_GRO_MAX_FLOWS + 1)];
	const size_t flows = CONFIG_NET_GRO_MAX_FLOWS + 1;
	int first_seen[CONFIG_NET_GRO_MAX_FLOWS + 1];

	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		segs[i] = seg_default(NET_AF_INET, ISN + (i / flows) * SEG_LEN, SEG_LEN);
		segs[i].sport = SRC_PORT + 10U + (i % flows);
	}

	inject_burst(segs, ARRAY_SIZE(segs));

	/* Every flow is evicted once in its first round and then held again */
	wait_recs(2 * flows);

	for (size_t f = 0; f < flows; f++) {
		first_seen[f] = -1;
	}

	for (int i = 0; i < rec_count; i++) {
		size_t f = recs[i].sport - SRC_PORT - 10U;

		zassert_true(f < flows);
		zexpect_true(recs[i].payload_ok);
		if (first_seen[f] < 0) {
			first_seen[f] = i;
			zexpect_equal(recs[i].seq, ISN, "flow %zu out of order", f);
		} else {
			zexpect_equal(recs[i].seq, ISN + SEG_LEN, "flow %zu out of order", f);
		}
	}
}

/* An IPv4 UDP frame to the software checksum interface, returns its length */
static size_t build_udp_frame(uint8_t *frame)
{
	struct net_eth_hdr *eth = (struct net_eth_hdr *)frame;
	struct net_ipv4_hdr *ipv4 = (struct net_ipv4_hdr *)(frame + sizeof(*eth));
	uint8_t *udp = (uint8_t *)ipv4 + NET_IPV4H_LEN;
	size_t len = sizeof(*eth) + NET_IPV4H_LEN + NET_UDPH_LEN + 4U;

	memset(frame, 0, len);
	memcpy(eth->dst.addr, eth_ctx[IF_SW].mac, sizeof(eth->dst.addr));
	memcpy(eth->src.addr, peer_mac, sizeof(eth->src.addr));
	eth->type = net_htons(NET_ETH_PTYPE_IP);
	ipv4->vhl = 0x45;
	ipv4->len = net_htons(NET_IPV4H_LEN + NET_UDPH_LEN + 4U);
	ipv4->ttl = 64U;
	ipv4->proto = NET_IPPROTO_UDP;
	net_ipv4_addr_copy_raw(ipv4->src, peer_addr4.s4_addr);
	net_ipv4_addr_copy_raw(ipv4->dst, my_addr4[IF_SW].s4_addr);
	ipv4->chksum = net_htons(chksum_fold(chksum_add(0U, (uint8_t *)ipv4, NET_IPV4H_LEN)));
	sys_put_be16(SRC_PORT, &udp[0]);
	sys_put_be16(DST_PORT, &udp[2]);
	sys_put_be16(NET_UDPH_LEN + 4U, &udp[4]);
	/* No UDP checksum */

	return len;
}

/* Other protocols pass through and do not end what is held */
ZTEST(net_gro, test_udp_between)
{
	static uint8_t frame[128];
	struct seg segs[4];
	struct net_if *iface = eth_ctx[IF_SW].iface;
	size_t len = build_udp_frame(frame);

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);

	k_sched_lock();
	inject(&segs[0]);
	inject(&segs[1]);
	zassert_ok(net_recv_data(iface, frame_pkt(iface, frame, len, 0)));
	inject(&segs[2]);
	inject(&segs[3]);
	k_sched_unlock();

	wait_recs(1);
	expect_rec(0, ISN, 4U * SEG_LEN, TCP_ACK);
	zexpect_equal(udp_count, 1);
}

/* A held segment is passed on after a budget of packets even when other
 * traffic keeps the queue from becoming empty.
 */
ZTEST(net_gro, test_busy_queue_budget)
{
	static uint8_t frame[128];
	struct seg held = seg_default(NET_AF_INET, ISN, SEG_LEN);
	struct net_if *iface = eth_ctx[IF_SW].iface;
	size_t len = build_udp_frame(frame);
	int udp_total = NET_GRO_BUDGET + 8;

	if (udp_total + 1 > RX_QUEUE_PKTS) {
		ztest_test_skip();
	}

	k_sched_lock();
	inject(&held);
	for (int i = 0; i < udp_total; i++) {
		zassert_ok(net_recv_data(iface, frame_pkt(iface, frame, len, 0)));
	}
	k_sched_unlock();

	wait_recs(1);
	expect_rec(0, ISN, SEG_LEN, TCP_ACK);
	zexpect_equal(recs[0].udp_before, NET_GRO_BUDGET - 1, "passed on after %d UDP packets",
		      recs[0].udp_before);
	zexpect_equal(udp_count, udp_total);
}

/* A packet that cannot be classified passes everything held on first */
static void check_unknown(struct seg *odd)
{
	struct seg segs[4];

	make_run(segs, 3, odd->family, ISN);
	segs[3] = *odd;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 3U * SEG_LEN, TCP_ACK);
	zexpect_equal(recs[1].seq, odd->seq);
	zexpect_equal(recs[1].payload, odd->len);
	zexpect_true(recs[1].payload_ok);
}

ZTEST(net_gro, test_ipv4_options)
{
	struct seg odd = seg_default(NET_AF_INET, ISN + 3U * SEG_LEN, SEG_LEN);

	odd.ipv4_opts_len = 4U;
	check_unknown(&odd);
}

ZTEST(net_gro, test_ipv6_ext_header)
{
	struct seg odd = seg_default(NET_AF_INET6, ISN + 3U * SEG_LEN, SEG_LEN);

	odd.ipv6_hbh = true;
	check_unknown(&odd);
}

ZTEST(net_gro, test_split_headers)
{
	struct seg odd = seg_default(NET_AF_INET, ISN + 3U * SEG_LEN, SEG_LEN);

	odd.first_len = sizeof(struct net_eth_hdr) + NET_IPV4H_LEN + 10U;
	check_unknown(&odd);
}

/* A fragment is not merged. It never reaches TCP on its own, since its
 * reassembly does not complete.
 */
ZTEST(net_gro, test_ipv4_fragment)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].ipv4_mf = true;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + 3U * SEG_LEN, SEG_LEN, TCP_ACK);
}

/* A device cannot check the TCP checksum of a fragmented segment, so TCP
 * checks a reassembled one itself. Reassembled segments are not merged, as
 * that check would cover the payload of all of them with the checksum of
 * one.
 */
ZTEST(net_gro, test_reassembled_offload)
{
	struct seg segs[3];
	struct net_if *iface = eth_ctx[IF_OFFLOAD].iface;
	uint32_t tcp_err = GET_STAT(iface, tcp.chkerr);

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);

	k_sched_lock();
	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		segs[i].iface = IF_OFFLOAD;
		inject_fragmented(&segs[i]);
	}
	k_sched_unlock();

	wait_recs(ARRAY_SIZE(segs));
	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		expect_rec((int)i, ISN + (uint32_t)i * SEG_LEN, SEG_LEN, TCP_ACK);
	}

	zexpect_equal(GET_STAT(iface, tcp.chkerr), tcp_err);
}

/* A reassembled segment does not join a packet that the device has checked,
 * where its own checksum would never be checked.
 */
ZTEST(net_gro, test_reassembled_bad_chksum_offload)
{
	struct seg segs[2];
	struct net_if *iface = eth_ctx[IF_OFFLOAD].iface;
	uint32_t tcp_err = GET_STAT(iface, tcp.chkerr);

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[0].iface = IF_OFFLOAD;
	segs[1].iface = IF_OFFLOAD;
	/* A peer that does not set DF, so the segments could be merged */
	segs[0].ipv4_no_df = true;
	segs[1].bad_tcp_chksum = true;

	/* The reassembled second segment is queued after the first one */
	k_sched_lock();
	inject_fragmented(&segs[1]);
	inject(&segs[0]);
	k_sched_unlock();

	wait_recs(1);
	expect_rec(0, ISN, SEG_LEN, TCP_ACK);
	zexpect_equal(GET_STAT(iface, tcp.chkerr), tcp_err + 1U);
}

/* A segment with a bad checksum is dropped, the ones around it are merged */
static void check_bad_chksum(struct seg *segs, size_t count, bool tcp)
{
	struct net_if *iface = eth_ctx[IF_SW].iface;
	uint32_t tcp_err = GET_STAT(iface, tcp.chkerr);
	uint32_t ip_drop = GET_STAT(iface, ipv4.drop);

	inject_burst(segs, count);

	wait_recs(2);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + 3U * SEG_LEN, 2U * SEG_LEN, TCP_ACK);

	if (tcp) {
		zexpect_equal(GET_STAT(iface, tcp.chkerr), tcp_err + 1U);
	} else {
		zexpect_equal(GET_STAT(iface, ipv4.drop), ip_drop + 1U);
	}
}

ZTEST(net_gro, test_bad_tcp_chksum)
{
	struct seg segs[5];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].bad_tcp_chksum = true;
	check_bad_chksum(segs, ARRAY_SIZE(segs), true);
}

ZTEST(net_gro, test_bad_tcp_chksum_ipv6)
{
	struct seg segs[5];
	struct net_if *iface = eth_ctx[IF_SW].iface;
	uint32_t tcp_err = GET_STAT(iface, tcp.chkerr);

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET6, ISN);
	segs[2].bad_tcp_chksum = true;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + 3U * SEG_LEN, 2U * SEG_LEN, TCP_ACK);
	zexpect_equal(GET_STAT(iface, tcp.chkerr), tcp_err + 1U);
}

ZTEST(net_gro, test_bad_ip_chksum)
{
	struct seg segs[5];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].bad_ip_chksum = true;
	check_bad_chksum(segs, ARRAY_SIZE(segs), false);
}

/* With RX checksum offload nothing is checked, as without coalescing */
ZTEST(net_gro, test_offload_iface)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		segs[i].iface = IF_OFFLOAD;
	}

	/* The device would have dropped it, so the stack does not look */
	segs[2].bad_tcp_chksum = true;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(1);
	expect_rec(0, ISN, 4U * SEG_LEN, TCP_ACK);
	zexpect_false(recs[0].chksum_ok);
}

/* A segment for another host is never merged; it is dropped as before */
ZTEST(net_gro, test_not_local)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].not_local = true;
	segs[3].not_local = true;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(1);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
}

/* Bytes after the IP packet are left to the IP input, which trims them. The
 * Ethernet L2 removes only the padding of minimum size frames.
 */
static void check_trailing_bytes(enum test_iface iface)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		segs[i].iface = iface;
	}

	segs[2].pad = 2U;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(3);
	expect_rec(0, ISN, 2U * SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + 2U * SEG_LEN, SEG_LEN, TCP_ACK);
	expect_rec(2, ISN + 3U * SEG_LEN, SEG_LEN, TCP_ACK);
}

ZTEST(net_gro, test_trailing_bytes)
{
	check_trailing_bytes(IF_SW);
}

/* Without the checksum check, only the IP length shows the extra bytes */
ZTEST(net_gro, test_trailing_bytes_offload)
{
	check_trailing_bytes(IF_OFFLOAD);
}

/* A short segment in a minimum size frame is merged as the last one, as
 * the Ethernet L2 has removed its padding.
 */
ZTEST(net_gro, test_padded_frame)
{
	struct seg segs[3];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[2].len = 4U;
	segs[2].pad = 2U;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(1);
	expect_rec(0, ISN, 2U * SEG_LEN + 4U, TCP_ACK);
}

/* The headers of a merged segment fill its first buffer exactly */
ZTEST(net_gro, test_header_only_buffer)
{
	struct seg segs[4];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET6, ISN);
	for (size_t i = 0; i < ARRAY_SIZE(segs); i++) {
		segs[i].first_len = sizeof(struct net_eth_hdr) + NET_IPV6H_LEN + NET_TCPH_LEN;
	}

	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(1);
	expect_rec(0, ISN, 4U * SEG_LEN, TCP_ACK);
}

/* A segment that arrives alone has nothing to be merged with, so it skips
 * coalescing and TCP checks its checksum.
 */
ZTEST(net_gro, test_single_segment)
{
	struct seg alone = seg_default(NET_AF_INET, ISN, SEG_LEN);

	inject_burst(&alone, 1);

	wait_recs(1);
	expect_rec(0, ISN, SEG_LEN, TCP_ACK);
	zexpect_false(recs[0].chksum_ok);
}

/* A held segment that is passed on alone keeps its verified checksum mark */
ZTEST(net_gro, test_held_segment_alone)
{
	struct seg segs[2];

	make_run(segs, ARRAY_SIZE(segs), NET_AF_INET, ISN);
	segs[1].seq += SEG_LEN;
	inject_burst(segs, ARRAY_SIZE(segs));

	wait_recs(2);
	expect_rec(0, ISN, SEG_LEN, TCP_ACK);
	expect_rec(1, ISN + 2U * SEG_LEN, SEG_LEN, TCP_ACK);
	zexpect_true(recs[0].chksum_ok);
	zexpect_true(recs[1].chksum_ok);
}

ZTEST_SUITE(net_gro, NULL, gro_setup, gro_before, NULL, NULL);
