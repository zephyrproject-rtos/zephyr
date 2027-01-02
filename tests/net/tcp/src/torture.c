/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Pathological peers. A scripted peer that keeps its own sequence state
 * drives the stack with segments a well-behaved peer rarely sends, and
 * every test checks that buffers and connections come back afterwards.
 */

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/dummy.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "ipv4.h"
#include "tcp_internal.h"
#include "tcp_test.h"

#define TT_DUT_PORT 5001
#define TT_PEER_PORT 5002

/* Payload bytes kept of each segment the stack sends */
#define TT_SEG_DATA_MAX 128
#define TT_SEG_QUEUE_LEN 96

/* Bytes the receive tests can collect */
#define TT_RX_MAX 16384

/* Packets the application can hold back unread */
#define TT_HOLD_MAX 64

static const struct net_in_addr tt_dut_addr = { { { 192, 0, 2, 1 } } };
static const struct net_in_addr tt_peer_addr = { { { 192, 0, 2, 2 } } };

/* A segment the stack sent */
struct tt_seg {
	uint32_t seq;
	uint32_t ack;
	uint16_t win;
	uint16_t len;
	uint8_t flags;
	uint8_t opts_len;
	uint8_t opts[40];
	uint8_t data[TT_SEG_DATA_MAX];
};

K_MSGQ_DEFINE(tt_segq, sizeof(struct tt_seg), TT_SEG_QUEUE_LEN, 4);

/* State of the scripted peer */
static struct {
	struct net_if *iface;
	/* Peer sequence space */
	uint32_t iss;
	uint32_t snd_nxt;
	/* Stack sequence space, as the peer sees it */
	uint32_t dut_iss;
	uint32_t rcv_nxt;
	/* Window and options the peer puts on its segments */
	uint16_t win;
	/* Window the stack advertised last */
	uint16_t dut_win;
	const uint8_t *syn_opts;
	uint8_t syn_opts_len;
	/* Answer a SYN of the stack with a SYN-ACK from the hook */
	bool auto_synack;
	/* Segments that did not fit in tt_segq */
	atomic_t lost;
	struct net_context *listener;
	struct net_context *ctx;
} tt;

static K_SEM_DEFINE(tt_accept_sem, 0, 1);

/* Data the application received */
static uint8_t tt_rx_data[TT_RX_MAX];
static size_t tt_rx_len;
static int tt_rx_bad = -1;
static bool tt_rx_eof;
static int tt_rx_status;
static bool tt_rx_hold;
static struct net_pkt *tt_held[TT_HOLD_MAX];
static size_t tt_held_len[TT_HOLD_MAX];
static size_t tt_held_count;
/* Bytes read beyond TT_HOLD_MAX packets, whose window is still held */
static size_t tt_held_extra;

/* The byte at offset off of every stream in these tests */
static uint8_t tt_byte(uint32_t off)
{
	return (uint8_t)((off * 131U) ^ (off >> 8) ^ 0x5aU);
}

static void tt_fill(uint8_t *buf, uint32_t off, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		buf[i] = tt_byte(off + (uint32_t)i);
	}
}

/* Pseudo random numbers from a fixed seed, so that a failure repeats */
static uint32_t tt_rand_state;

static uint32_t tt_rand(void)
{
	uint32_t x = tt_rand_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	tt_rand_state = x;

	return x;
}

static uint32_t tt_rand_range(uint32_t lo, uint32_t hi)
{
	return lo + (tt_rand() % (hi - lo + 1U));
}

/* Buffer and connection usage, to find leaks */
struct tt_usage {
	size_t rx_pkts;
	size_t tx_pkts;
	long rx_bufs;
	long tx_bufs;
	int conns;
	int contexts;
};

static void tt_count_conn(struct tcp *conn, void *user_data)
{
	ARG_UNUSED(conn);

	(*(int *)user_data)++;
}

static void tt_count_context(struct net_context *context, void *user_data)
{
	ARG_UNUSED(context);

	(*(int *)user_data)++;
}

static void tt_usage_get(struct tt_usage *usage)
{
	struct k_mem_slab *rx;
	struct k_mem_slab *tx;
	struct net_buf_pool *rx_data;
	struct net_buf_pool *tx_data;

	net_pkt_get_info(&rx, &tx, &rx_data, &tx_data);

	usage->rx_pkts = k_mem_slab_num_free_get(rx);
	usage->tx_pkts = k_mem_slab_num_free_get(tx);
	usage->rx_bufs = atomic_get(&rx_data->avail_count);
	usage->tx_bufs = atomic_get(&tx_data->avail_count);
	usage->conns = 0;
	net_tcp_foreach(tt_count_conn, &usage->conns);
	usage->contexts = 0;
	net_context_foreach(tt_count_context, &usage->contexts);
}

static bool tt_usage_back(const struct tt_usage *before, const struct tt_usage *now)
{
	return (now->rx_pkts >= before->rx_pkts) && (now->tx_pkts >= before->tx_pkts) &&
	       (now->rx_bufs >= before->rx_bufs) && (now->tx_bufs >= before->tx_bufs) &&
	       (now->conns <= before->conns) && (now->contexts <= before->contexts);
}

static struct tt_usage tt_baseline;

/* Wait until everything a test took is back. Connections of earlier
 * tests may still be going away, so usage only has to get back to the
 * level at the start of the test, not to equal it.
 */
static void tt_leak_check(void)
{
	struct tt_usage now;

	for (int i = 0; i < 150; i++) {
		tt_usage_get(&now);
		if (tt_usage_back(&tt_baseline, &now)) {
			return;
		}

		k_msleep(20);
	}

	zexpect_true(now.rx_pkts >= tt_baseline.rx_pkts, "RX packets leaked: %zu free, was %zu",
		     now.rx_pkts, tt_baseline.rx_pkts);
	zexpect_true(now.tx_pkts >= tt_baseline.tx_pkts, "TX packets leaked: %zu free, was %zu",
		     now.tx_pkts, tt_baseline.tx_pkts);
	zexpect_true(now.rx_bufs >= tt_baseline.rx_bufs, "RX buffers leaked: %ld free, was %ld",
		     now.rx_bufs, tt_baseline.rx_bufs);
	zexpect_true(now.tx_bufs >= tt_baseline.tx_bufs, "TX buffers leaked: %ld free, was %ld",
		     now.tx_bufs, tt_baseline.tx_bufs);
	zexpect_true(now.conns <= tt_baseline.conns, "%d TCP connections left, was %d",
		     now.conns, tt_baseline.conns);
	zexpect_true(now.contexts <= tt_baseline.contexts, "%d contexts left, was %d",
		     now.contexts, tt_baseline.contexts);
}

/* Build a segment from the peer to the stack. The options must be a
 * multiple of 4 bytes long.
 */
static struct net_pkt *tt_build(uint8_t flags, uint32_t seq, uint32_t ack, uint16_t win,
				 const uint8_t *opts, size_t opts_len, const uint8_t *data,
				 size_t len)
{
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct tcphdr);
	struct net_pkt *pkt;
	struct tcphdr *th;

	pkt = net_pkt_rx_alloc_with_buffer(tt.iface, sizeof(struct tcphdr) + opts_len + len,
					   NET_AF_INET, NET_IPPROTO_TCP, K_NO_WAIT);
	if (pkt == NULL) {
		return NULL;
	}

	if (net_ipv4_create(pkt, &tt_peer_addr, &tt_dut_addr) < 0) {
		goto fail;
	}

	th = (struct tcphdr *)net_pkt_get_data(pkt, &tcp_access);
	if (th == NULL) {
		goto fail;
	}

	memset(th, 0, sizeof(*th));
	th->th_sport = net_htons(TT_PEER_PORT);
	th->th_dport = net_htons(TT_DUT_PORT);
	th->th_off = 5U + (opts_len / 4U);
	th->th_flags = flags;
	th->th_win = net_htons(win);
	th->th_seq = net_htonl(seq);
	th->th_ack = net_htonl(ack);

	if (net_pkt_set_data(pkt, &tcp_access) < 0) {
		goto fail;
	}

	if ((opts_len > 0U) && (net_pkt_write(pkt, opts, opts_len) < 0)) {
		goto fail;
	}

	if ((len > 0U) && (net_pkt_write(pkt, data, len) < 0)) {
		goto fail;
	}

	net_pkt_cursor_init(pkt);

	if (net_ipv4_finalize(pkt, NET_IPPROTO_TCP) < 0) {
		goto fail;
	}

	return pkt;

fail:
	net_pkt_unref(pkt);
	return NULL;
}

/* Hand a segment to the stack. Fails only when no buffer is free, which
 * the tests treat as a segment lost on the way.
 */
static bool tt_inject_opts(uint8_t flags, uint32_t seq, uint32_t ack, uint16_t win,
			   const uint8_t *opts, size_t opts_len, const uint8_t *data, size_t len)
{
	struct net_pkt *pkt;

	pkt = tt_build(flags, seq, ack, win, opts, opts_len, data, len);
	if (pkt == NULL) {
		return false;
	}

	zassert_ok(net_recv_data(tt.iface, pkt), "Cannot pass a segment to the stack");

	return true;
}

static bool tt_inject(uint8_t flags, uint32_t seq, uint32_t ack, uint16_t win,
		      const uint8_t *data, size_t len)
{
	return tt_inject_opts(flags, seq, ack, win, NULL, 0U, data, len);
}

/* Send stream data from offset off of the peer stream, with the current
 * ACK and window of the peer.
 */
static bool tt_send_data(uint32_t off, size_t len, uint8_t extra_flags)
{
	uint8_t data[TT_SEG_DATA_MAX];

	zassert_true(len <= sizeof(data), "Segment of %zu bytes", len);
	tt_fill(data, off, len);

	return tt_inject(PSH | ACK | extra_flags, tt.iss + 1U + off, tt.rcv_nxt, tt.win, data,
			 len);
}

/* Control segments wait for a buffer, as the stack may still be working
 * through earlier segments.
 */
static void tt_inject_wait(uint8_t flags, uint32_t seq, uint32_t ack, uint16_t win)
{
	for (int i = 0; i < 200; i++) {
		if (tt_inject(flags, seq, ack, win, NULL, 0U)) {
			return;
		}

		k_msleep(5);
	}

	zassert_true(false, "No buffer for a segment with flags 0x%02x", flags);
}

static void tt_send_ack(uint32_t ack, uint16_t win)
{
	tt_inject_wait(ACK, tt.snd_nxt, ack, win);
}

/* Take every segment the stack sends */
static int tt_tx_hook(struct net_pkt *pkt)
{
	struct tt_seg seg = { 0 };
	struct tcphdr th;
	size_t hdr_len;
	size_t len;

	if ((net_pkt_family(pkt) != NET_AF_INET) ||
	    (NET_IPV4_HDR(pkt)->proto != NET_IPPROTO_TCP)) {
		return 0;
	}

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	hdr_len = net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt);
	if ((net_pkt_skip(pkt, hdr_len) < 0) || (net_pkt_read(pkt, &th, sizeof(th)) < 0)) {
		goto out;
	}

	seg.seq = net_ntohl(th.th_seq);
	seg.ack = net_ntohl(th.th_ack);
	seg.win = net_ntohs(th.th_win);
	seg.flags = th.th_flags;
	seg.opts_len = (uint8_t)((th.th_off * 4U) - sizeof(th));
	if ((seg.opts_len > 0U) && (net_pkt_read(pkt, seg.opts, seg.opts_len) < 0)) {
		goto out;
	}

	len = net_pkt_get_len(pkt) - hdr_len - (th.th_off * 4U);
	seg.len = (uint16_t)len;
	if (net_pkt_read(pkt, seg.data, MIN(len, sizeof(seg.data))) < 0) {
		goto out;
	}

	if (tt.auto_synack && ((seg.flags & (SYN | ACK)) == SYN)) {
		tt.dut_iss = seg.seq;
		tt.rcv_nxt = seg.seq + 1U;
		tt.snd_nxt = tt.iss + 1U;
		(void)tt_inject_opts(SYN | ACK, tt.iss, tt.rcv_nxt, tt.win, tt.syn_opts,
				     tt.syn_opts_len, NULL, 0U);
	}

	if (k_msgq_put(&tt_segq, &seg, K_NO_WAIT) != 0) {
		atomic_inc(&tt.lost);
	}

out:
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, false);

	return 0;
}

static bool tt_get(struct tt_seg *seg, k_timeout_t timeout)
{
	return k_msgq_get(&tt_segq, seg, timeout) == 0;
}

/* Wait for a segment with exactly these flags, skipping others */
static void tt_expect_flags(struct tt_seg *seg, uint8_t flags, int line)
{
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(1000));

	while (tt_get(seg, sys_timepoint_timeout(end))) {
		if (seg->flags == flags) {
			return;
		}
	}

	zassert_true(false, "No segment with flags 0x%02x (line %d)", flags, line);
}

/* Drain the segments the stack sends until it is quiet for quiet_ms.
 * Returns the highest ACK number seen and the window that came with it,
 * or false if nothing came.
 */
static bool tt_last_ack(uint32_t *ack, uint16_t *win, uint32_t quiet_ms)
{
	struct tt_seg seg;
	bool seen = false;

	while (tt_get(&seg, K_MSEC(quiet_ms))) {
		if ((seg.flags & ACK) == 0U) {
			continue;
		}

		if (!seen || net_tcp_seq_cmp(seg.ack, *ack) >= 0) {
			*ack = seg.ack;
			*win = seg.win;
		}

		seen = true;
	}

	return seen;
}

/* Offset in the peer stream of an ACK number of the stack */
static uint32_t tt_off(uint32_t ack)
{
	return ack - (tt.iss + 1U);
}

/* The highest ACK of the stack so far, as an offset in the peer stream */
static uint32_t tt_acked;

static void tt_update_acked(uint32_t quiet_ms)
{
	uint32_t ack;
	uint16_t win;

	if (tt_last_ack(&ack, &win, quiet_ms) &&
	    (net_tcp_seq_cmp(ack, tt.iss + 1U + tt_acked) >= 0)) {
		tt_acked = tt_off(ack);
		tt.dut_win = win;
	}
}

/* Act as a plain sender: send the peer stream in order from what the
 * stack acknowledged, up to end, resending until it is all acknowledged.
 * A FIN goes on the last segment when fin is set. Returns false if the
 * stack makes no progress.
 */
static bool tt_send_in_order(uint32_t end, bool fin, uint32_t timeout_ms)
{
	k_timepoint_t deadline = sys_timepoint_calc(K_MSEC(timeout_ms));
	uint32_t mss = net_tcp_get_supported_mss(tt.ctx->tcp);
	uint32_t fin_len = fin ? 1U : 0U;

	while ((tt_acked < (end + fin_len)) && !sys_timepoint_expired(deadline)) {
		uint32_t off = tt_acked;
		uint32_t limit = MIN(end, tt_acked + tt.dut_win);

		while (off < limit) {
			uint32_t len = MIN(mss, limit - off);
			bool last = fin && ((off + len) == end);

			if (!tt_send_data(off, len, last ? FIN : 0U)) {
				break;
			}

			off += len;
		}

		/* All data is acknowledged but the FIN is not */
		if (fin && (tt_acked == end)) {
			(void)tt_inject(FIN | ACK, tt.iss + 1U + end, tt.rcv_nxt, tt.win, NULL,
					0U);
		}

		tt_update_acked(20U);
	}

	return tt_acked >= (end + fin_len);
}

static void tt_recv_cb(struct net_context *context, struct net_pkt *pkt,
		       union net_ip_header *ip_hdr, union net_proto_header *proto_hdr, int status,
		       void *user_data)
{
	size_t len;

	ARG_UNUSED(ip_hdr);
	ARG_UNUSED(proto_hdr);
	ARG_UNUSED(user_data);

	if (pkt == NULL) {
		if (status == 0) {
			tt_rx_eof = true;
		} else {
			tt_rx_status = status;
		}

		return;
	}

	len = net_pkt_remaining_data(pkt);
	if ((tt_rx_len + len) > sizeof(tt_rx_data)) {
		tt_rx_bad = (int)tt_rx_len;
		net_pkt_unref(pkt);
		return;
	}

	(void)net_pkt_read(pkt, &tt_rx_data[tt_rx_len], len);
	for (size_t i = 0U; i < len; i++) {
		if ((tt_rx_bad < 0) &&
		    (tt_rx_data[tt_rx_len + i] != tt_byte((uint32_t)(tt_rx_len + i)))) {
			tt_rx_bad = (int)(tt_rx_len + i);
		}
	}

	tt_rx_len += len;

	if (tt_rx_hold) {
		if (tt_held_count < TT_HOLD_MAX) {
			tt_held[tt_held_count] = pkt;
			tt_held_len[tt_held_count] = len;
			tt_held_count++;
		} else {
			tt_held_extra += len;
			net_pkt_unref(pkt);
		}

		return;
	}

	net_pkt_unref(pkt);
	(void)net_context_update_recv_wnd(context, (int32_t)len);
}

/* The application reads what it held back */
static void tt_release_held(void)
{
	tt_rx_hold = false;

	if ((tt_held_extra > 0U) && (tt.ctx != NULL)) {
		(void)net_context_update_recv_wnd(tt.ctx, (int32_t)tt_held_extra);
	}

	tt_held_extra = 0U;

	while (tt_held_count > 0U) {
		tt_held_count--;
		net_pkt_unref(tt_held[tt_held_count]);
		if (tt.ctx != NULL) {
			(void)net_context_update_recv_wnd(tt.ctx,
							  (int32_t)tt_held_len[tt_held_count]);
		}
	}
}

static void tt_accept_cb(struct net_context *ctx, struct net_sockaddr *addr,
			 net_socklen_t addrlen, int status, void *user_data)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(addrlen);
	ARG_UNUSED(user_data);

	if (status != 0) {
		return;
	}

	ctx->recv_cb = tt_recv_cb;
	net_context_ref(ctx);
	tt.ctx = ctx;
	k_sem_give(&tt_accept_sem);
}

/* The peer connects to a listening stack, with its own ISN iss. Returns
 * the accepted context.
 */
static struct net_context *tt_accept_rcvbuf(uint32_t iss, uint16_t win, int rcvbuf)
{
	struct net_sockaddr_storage local = { 0 };
	struct net_sockaddr_in *local4 = (struct net_sockaddr_in *)&local;
	struct tt_seg seg;
	int ret;

	tt.iss = iss;
	tt.win = win;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &tt.listener);
	zassert_ok(ret, "Cannot get a context (%d)", ret);

	local4->sin_family = NET_AF_INET;
	local4->sin_port = net_htons(TT_DUT_PORT);
	net_ipv4_addr_copy_raw((uint8_t *)&local4->sin_addr, (const uint8_t *)&tt_dut_addr);

	ret = net_context_bind(tt.listener, net_sad(&local), sizeof(struct net_sockaddr_in));
	zassert_ok(ret, "Cannot bind (%d)", ret);
	if (rcvbuf > 0) {
		zassert_ok(net_context_set_option(tt.listener, NET_OPT_RCVBUF, &rcvbuf,
						  sizeof(rcvbuf)),
			   "Cannot set SO_RCVBUF");
	}

	zassert_ok(net_context_listen(tt.listener, 1), "Cannot listen");
	zassert_ok(net_context_accept(tt.listener, tt_accept_cb, K_NO_WAIT, NULL),
		   "Cannot accept");

	zassert_true(tt_inject(SYN, iss, 0U, win, NULL, 0U), "No buffer for the SYN");
	tt_expect_flags(&seg, SYN | ACK, __LINE__);
	zassert_equal(seg.ack, iss + 1U, "SYN-ACK acknowledges %u, expected %u", seg.ack,
		      iss + 1U);

	tt.dut_iss = seg.seq;
	tt.rcv_nxt = seg.seq + 1U;
	tt.snd_nxt = iss + 1U;
	tt.dut_win = seg.win;
	tt_send_ack(tt.rcv_nxt, win);

	zassert_ok(k_sem_take(&tt_accept_sem, K_MSEC(1000)), "Connection not accepted");

	return tt.ctx;
}

static struct net_context *tt_accept(uint32_t iss, uint16_t win)
{
	return tt_accept_rcvbuf(iss, win, 0);
}

/* The stack connects to the peer, which answers from the hook with a
 * SYN-ACK that carries win and syn_opts.
 */
static struct net_context *tt_connect(uint32_t iss, uint16_t win, const uint8_t *syn_opts,
				      size_t syn_opts_len)
{
	struct net_sockaddr_storage local = { 0 };
	struct net_sockaddr_storage peer = { 0 };
	struct net_sockaddr_in *local4 = (struct net_sockaddr_in *)&local;
	struct net_sockaddr_in *peer4 = (struct net_sockaddr_in *)&peer;
	struct tt_seg seg;
	int ret;

	tt.iss = iss;
	tt.win = win;
	tt.syn_opts = syn_opts;
	tt.syn_opts_len = (uint8_t)syn_opts_len;
	tt.auto_synack = true;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &tt.ctx);
	zassert_ok(ret, "Cannot get a context (%d)", ret);
	net_context_ref(tt.ctx);

	local4->sin_family = NET_AF_INET;
	local4->sin_port = net_htons(TT_DUT_PORT);
	net_ipv4_addr_copy_raw((uint8_t *)&local4->sin_addr, (const uint8_t *)&tt_dut_addr);
	ret = net_context_bind(tt.ctx, net_sad(&local), sizeof(struct net_sockaddr_in));
	zassert_ok(ret, "Cannot bind (%d)", ret);

	peer4->sin_family = NET_AF_INET;
	peer4->sin_port = net_htons(TT_PEER_PORT);
	net_ipv4_addr_copy_raw((uint8_t *)&peer4->sin_addr, (const uint8_t *)&tt_peer_addr);

	ret = net_context_connect(tt.ctx, net_sad(&peer), sizeof(struct net_sockaddr_in), NULL,
				  K_MSEC(1000), NULL);
	zassert_ok(ret, "Cannot connect (%d)", ret);
	tt.auto_synack = false;

	/* The SYN and the ACK of the handshake */
	tt_expect_flags(&seg, SYN, __LINE__);
	tt_expect_flags(&seg, ACK, __LINE__);

	return tt.ctx;
}

/* The application of the stack queues its stream from a thread of its
 * own, as it has to wait for the peer to open the windows.
 */
#define TT_APP_STACK_SIZE 2048

static K_THREAD_STACK_DEFINE(tt_app_stack, TT_APP_STACK_SIZE);
static struct k_thread tt_app_thread;
static uint32_t tt_app_off;
static size_t tt_app_len;
static size_t tt_app_queued;
static int tt_app_err;

static void tt_app_send(void *p1, void *p2, void *p3)
{
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(3000));
	uint8_t data[128];

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while ((tt_app_queued < tt_app_len) && !sys_timepoint_expired(end)) {
		size_t chunk = MIN(tt_app_len - tt_app_queued, sizeof(data));
		uint32_t off = tt_app_off + (uint32_t)tt_app_queued;
		int ret;

		tt_fill(data, off, chunk);
		ret = net_context_send(tt.ctx, data, chunk, NULL, K_NO_WAIT, NULL);
		if (ret == -EAGAIN) {
			k_msleep(2);
			continue;
		}

		if (ret < 0) {
			tt_app_err = ret;
			return;
		}

		tt_app_queued += (size_t)ret;
	}
}

/* Queue len bytes of the stack's stream from offset off, in the
 * background
 */
static void tt_dut_send_start(uint32_t off, size_t len)
{
	tt_app_off = off;
	tt_app_len = len;
	tt_app_queued = 0U;
	tt_app_err = 0;

	k_thread_create(&tt_app_thread, tt_app_stack, K_THREAD_STACK_SIZEOF(tt_app_stack),
			tt_app_send, NULL, NULL, NULL, K_PRIO_PREEMPT(8), 0, K_NO_WAIT);
}

static void tt_dut_send_wait(void)
{
	zassert_ok(k_thread_join(&tt_app_thread, K_MSEC(5000)), "Application stuck");
	zexpect_ok(tt_app_err, "Send failed (%d)", tt_app_err);
	zexpect_equal(tt_app_queued, tt_app_len, "%zu of %zu bytes queued", tt_app_queued,
		      tt_app_len);
}

/* Queue data that fits in the windows now */
static void tt_dut_send(uint32_t off, size_t len)
{
	uint8_t data[128];
	int ret;

	zassert_true(len <= sizeof(data), "%zu bytes", len);
	tt_fill(data, off, len);

	ret = net_context_send(tt.ctx, data, len, NULL, K_NO_WAIT, NULL);
	zassert_equal(ret, (int)len, "Queued %d of %zu bytes", ret, len);
}

/* What the peer saw of the stack's stream */
struct tt_sink {
	uint32_t received;
	uint32_t segments;
	uint32_t max_len;
	uint32_t rexmits;
	int bad;
};

/* Act as the receiver of the stack's stream: check every segment against
 * the pattern and acknowledge the in-order data with window win, until
 * total bytes have arrived or timeout_ms passes.
 */
static void tt_sink_run(struct tt_sink *sink, uint32_t total, uint16_t win, uint32_t timeout_ms)
{
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(timeout_ms));
	struct tt_seg seg;

	sink->bad = -1;

	while (sink->received < total) {
		uint32_t off;
		uint32_t start;

		if (!tt_get(&seg, sys_timepoint_timeout(end))) {
			return;
		}

		if (seg.len == 0U) {
			continue;
		}

		sink->segments++;
		sink->max_len = MAX(sink->max_len, seg.len);

		off = seg.seq - (tt.dut_iss + 1U);
		if (net_tcp_seq_cmp(seg.seq, tt.rcv_nxt) > 0) {
			/* Out of order: ask for the missing data again */
			tt_send_ack(tt.rcv_nxt, win);
			continue;
		}

		start = tt.rcv_nxt - seg.seq;
		if (start > 0U) {
			sink->rexmits++;
		}

		if (start >= seg.len) {
			tt_send_ack(tt.rcv_nxt, win);
			continue;
		}

		for (uint32_t i = 0U; i < MIN(seg.len, TT_SEG_DATA_MAX); i++) {
			if ((sink->bad < 0) && (seg.data[i] != tt_byte(off + i))) {
				sink->bad = (int)(off + i);
			}
		}

		sink->received += seg.len - start;
		tt.rcv_nxt += seg.len - start;
		tt_send_ack(tt.rcv_nxt, win);
	}
}

static void tt_reset(void)
{
	k_msgq_purge(&tt_segq);
	atomic_set(&tt.lost, 0);
	tt.auto_synack = false;
	tt.syn_opts = NULL;
	tt.syn_opts_len = 0U;
	tt.listener = NULL;
	tt.ctx = NULL;
	tt_rx_len = 0U;
	tt_rx_bad = -1;
	tt_rx_eof = false;
	tt_rx_status = 0;
	tt_rx_hold = false;
	tt_held_count = 0U;
	tt_held_extra = 0U;
	tt_acked = 0U;
	k_sem_reset(&tt_accept_sem);
}

static void *tt_setup(void)
{
	tt.iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	zassert_not_null(tt.iface, "No test interface");

	zassert_not_null(net_if_ipv4_addr_add(tt.iface, (struct net_in_addr *)&tt_dut_addr,
					      NET_ADDR_MANUAL, 0),
			 "Cannot add the IPv4 address");

	return NULL;
}

static void tt_before(void *fixture)
{
	ARG_UNUSED(fixture);

	tt_reset();
	tt_usage_get(&tt_baseline);
	tcp_test_tx_hook = tt_tx_hook;
}

static void tt_after(void *fixture)
{
	ARG_UNUSED(fixture);

	tt_release_held();

	if ((tt.ctx != NULL) || (tt.listener != NULL)) {
		/* Abort the connection; the RST is in window at snd_nxt */
		(void)tt_inject(RST, tt.snd_nxt, 0U, 0U, NULL, 0U);
		k_msleep(20);
	}

	if (tt.ctx != NULL) {
		net_context_put(tt.ctx);
	}

	if (tt.listener != NULL) {
		net_context_put(tt.listener);
	}

	tt_leak_check();
	zexpect_equal(atomic_get(&tt.lost), 0, "%ld segments not captured",
		      (long)atomic_get(&tt.lost));

	tcp_test_tx_hook = NULL;
}

/* Test case scenario IPv4
 *   connect with Nagle's algorithm on, send 10 bytes and then 10 more,
 *   which Nagle's algorithm holds back while the first are unacknowledged,
 *   the peer acknowledges all 20 bytes, beyond the data sent (SND.NXT);
 *   expect the ACK to be dropped and answered with an ACK at SND.NXT
 *   (RFC 9293 section 3.10.7.4), so SND.UNA does not move,
 *   then expect all 20 bytes to arrive once the peer acknowledges only what
 *   it received.
 */
ZTEST(net_tcp_torture, test_ack_beyond_snd_nxt)
{
	struct tt_sink sink = { 0 };
	struct tcp *conn;
	struct tt_seg seg;
	uint32_t una;
	uint32_t snd_nxt;

	(void)tt_connect(1000U, 1000U, NULL, 0U);
	conn = tt.ctx->tcp;

	tt_dut_send(0U, 10U);
	tt_dut_send(10U, 10U);
	k_msleep(20);

	una = conn->seq;
	snd_nxt = conn->send_max;
	zassert_equal(snd_nxt - una, 10U, "%u bytes sent, expected 10 with 10 held",
		      snd_nxt - una);
	k_msgq_purge(&tt_segq);

	tt_send_ack(una + 20U, 1000U);
	k_msleep(20);

	zexpect_equal(conn->seq, una, "SND.UNA moved by %u on an ACK beyond SND.NXT",
		      conn->seq - una);

	if (tt_get(&seg, K_MSEC(100))) {
		zexpect_equal(seg.seq, snd_nxt, "Reply at %u, SND.NXT is %u", seg.seq, snd_nxt);
		zexpect_equal(seg.len, 0U, "Data on the reply");
	} else {
		zexpect_true(false, "No ACK in reply to an ACK beyond SND.NXT");
	}

	/* Now behave: acknowledge only what arrives, from the start */
	k_msgq_purge(&tt_segq);
	tt.rcv_nxt = una;
	tt_send_ack(una, 1000U);
	tt_sink_run(&sink, 20U, 1000U, 3000U);

	zexpect_equal(sink.received, 20U, "%u of 20 bytes arrived", sink.received);
	zexpect_equal(sink.bad, -1, "Stream corrupt at offset %d", sink.bad);
}

/* Test case scenario IPv4
 *   for a peer MSS of 0, 1, 8 and 65535,
 *   connect with that MSS in the SYN-ACK, send 200 bytes;
 *   expect every byte to arrive in order within the retransmission budget,
 *   and no segment larger than a non-zero peer MSS (RFC 9293 section 3.7.1,
 *   MUST-16).
 */
ZTEST(net_tcp_torture, test_peer_mss_extremes)
{
	static const uint16_t mss_values[] = { 0U, 1U, 8U, 65535U };

	for (size_t i = 0U; i < ARRAY_SIZE(mss_values); i++) {
		uint8_t opts[4] = { NET_TCP_MSS_OPT, NET_TCP_MSS_SIZE };
		struct tt_sink sink = { 0 };
		uint16_t mss = mss_values[i];

		sys_put_be16(mss, &opts[2]);

		/* A small window keeps the 1-byte segments in flight below
		 * what the capture holds
		 */
		(void)tt_connect(2000U, 64U, opts, sizeof(opts));

		tt_dut_send_start(0U, 200U);
		tt_sink_run(&sink, 200U, 64U, 3000U);
		tt_dut_send_wait();

		zexpect_equal(sink.received, 200U, "MSS %u: %u of 200 bytes arrived", mss,
			      sink.received);
		zexpect_equal(sink.bad, -1, "MSS %u: stream corrupt at offset %d", mss, sink.bad);
		if (mss > 0U) {
			zexpect_true(sink.max_len <= mss, "MSS %u: segment of %u bytes", mss,
				     sink.max_len);
		}

		/* Abort this connection and start the next one clean */
		(void)tt_inject(RST, tt.snd_nxt, 0U, 0U, NULL, 0U);
		k_msleep(20);
		net_context_put(tt.ctx);
		tt.ctx = NULL;
		tt_leak_check();
		k_msgq_purge(&tt_segq);
	}
}

/* Test case scenario IPv4
 *   connect, open the congestion window, send three segments,
 *   the peer sends three ACKs of SND.UNA without data, each with a new
 *   window;
 *   expect no fast retransmission, since an ACK that changes the advertised
 *   window is not a duplicate ACK (RFC 5681 section 2, condition (e)).
 */
ZTEST(net_tcp_torture, test_window_update_not_dup_ack)
{
	struct tcp *conn;
	struct tt_seg seg;
	uint32_t una;
	int data_segs = 0;

	(void)tt_connect(3000U, 1000U, NULL, 0U);
	conn = tt.ctx->tcp;

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	conn->ca.cwnd = 8U * conn_mss(conn);
#endif

	una = conn->seq;
	tt_dut_send_start(0U, 3U * conn_mss(conn));
	tt_dut_send_wait();
	k_msleep(20);

	while (tt_get(&seg, K_NO_WAIT)) {
		if (seg.len > 0U) {
			data_segs++;
		}
	}

	zassert_equal(data_segs, 3, "%d segments sent", data_segs);

	tt_send_ack(una, 1100U);
	tt_send_ack(una, 1200U);
	tt_send_ack(una, 1300U);
	k_msleep(20);

	data_segs = 0;
	while (tt_get(&seg, K_NO_WAIT)) {
		if (seg.len > 0U) {
			data_segs++;
		}
	}

	zexpect_equal(data_segs, 0, "%d segments retransmitted after window updates", data_segs);
}

/* Test case scenario IPv4
 *   connect with Nagle's algorithm on, send 10 bytes and hold 10 more,
 *   the peer acknowledges the 10 bytes sent with a zero window, then sends
 *   three more ACKs of the same data and window;
 *   expect no duplicate ACK to be counted, as no data is outstanding
 *   (RFC 5681 section 2, condition (a)), and no change to ssthresh,
 *   then expect the held data once the window opens.
 */
ZTEST(net_tcp_torture, test_zero_window_acks_not_dup_ack)
{
#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT)
	struct tt_sink sink = { 0 };
	struct tcp *conn;
	uint32_t una;
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	uint32_t ssthresh;
#endif

	(void)tt_connect(5000U, 1000U, NULL, 0U);
	conn = tt.ctx->tcp;

	tt_dut_send(0U, 10U);
	tt_dut_send(10U, 10U);
	k_msleep(20);

	una = conn->seq;
	zassert_equal(conn->send_max - una, 10U, "%u bytes sent, expected 10 with 10 held",
		      conn->send_max - una);

	tt.rcv_nxt = una + 10U;
	tt_send_ack(tt.rcv_nxt, 0U);
	k_msleep(20);
	zassert_equal(conn->unacked_len, 0, "%d bytes outstanding", conn->unacked_len);
	zassert_equal(conn->send_data_total, 10U, "%zu bytes queued", conn->send_data_total);

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	ssthresh = conn->ca.ssthresh;
#endif

	for (int i = 0; i < 3; i++) {
		tt_send_ack(tt.rcv_nxt, 0U);
		k_msleep(5);
	}

	zexpect_equal(conn->dup_ack_cnt, 0U, "%u duplicate ACKs counted with nothing outstanding",
		      conn->dup_ack_cnt);
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	zexpect_equal(conn->ca.ssthresh, ssthresh, "ssthresh changed from %u to %u", ssthresh,
		      conn->ca.ssthresh);
#endif

	k_msgq_purge(&tt_segq);
	tt_send_ack(tt.rcv_nxt, 1000U);
	tt_sink_run(&sink, 10U, 1000U, 3000U);
	zexpect_equal(sink.received, 10U, "%u of 10 held bytes arrived", sink.received);
	zexpect_equal(sink.bad, -1, "Stream corrupt at offset %d", sink.bad);
#else
	ztest_test_skip();
#endif
}

/* Test case scenario IPv4
 *   connect, open the congestion window, send one full-sized segment,
 *   the peer acknowledges it one byte at a time;
 *   expect the congestion window to grow by the bytes acknowledged, not by
 *   one MSS per ACK (RFC 5681 section 3.1: cwnd += min (N, SMSS)).
 */
ZTEST(net_tcp_torture, test_ack_division)
{
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	struct tcp *conn;
	uint32_t cwnd;
	uint32_t una;
	uint16_t mss;

	(void)tt_connect(4000U, 1000U, NULL, 0U);
	conn = tt.ctx->tcp;
	mss = conn_mss(conn);
	cwnd = conn->ca.cwnd;
	una = conn->seq;

	zassert_true(conn->ca.ssthresh > cwnd + mss, "Not in slow start");

	tt_dut_send(0U, mss);
	k_msleep(20);

	for (uint32_t i = 1U; i <= mss; i++) {
		tt_send_ack(una + i, 1000U);
		k_msleep(1);
	}

	k_msleep(20);

	zexpect_true(conn->ca.cwnd <= cwnd + mss,
		     "cwnd grew from %u to %u on %u bytes acknowledged", cwnd, conn->ca.cwnd, mss);
#else
	ztest_test_skip();
#endif
}

/* Segments of one flight of the reassembly test */
#define TT_FLIGHT_MAX 48

struct tt_piece {
	uint32_t off;
	uint32_t len;
};

/* Send the window from tt_acked on as a flight of random pieces: shuffled,
 * some lost, some duplicated, some reaching back over data before them.
 */
static void tt_random_flight(uint32_t end, uint32_t mss)
{
	struct tt_piece pieces[TT_FLIGHT_MAX];
	uint32_t limit = MIN(end, tt_acked + tt.dut_win);
	uint32_t off = tt_acked;
	size_t count = 0U;

	while ((off < limit) && (count < ARRAY_SIZE(pieces))) {
		uint32_t len = tt_rand_range(1U, MIN(mss, limit - off));

		pieces[count].off = off;
		pieces[count].len = len;
		count++;
		off += len;
	}

	for (size_t i = count; i > 1U; i--) {
		size_t j = tt_rand() % i;
		struct tt_piece tmp = pieces[i - 1U];

		pieces[i - 1U] = pieces[j];
		pieces[j] = tmp;
	}

	for (size_t i = 0U; i < count; i++) {
		uint32_t p_off = pieces[i].off;
		uint32_t p_len = pieces[i].len;
		uint32_t roll = tt_rand() % 16U;

		if (roll == 0U) {
			continue;
		}

		if ((roll == 1U) && (p_off > tt_acked)) {
			uint32_t back = tt_rand_range(1U, MIN(p_off - tt_acked, 20U));

			p_off -= back;
			p_len = MIN(p_len + back, mss);
		}

		(void)tt_send_data(p_off, p_len, 0U);

		if (roll == 2U) {
			(void)tt_send_data(p_off, p_len, 0U);
		}

		if ((tt_rand() % 4U) == 0U) {
			k_yield();
		}
	}
}

static void tt_reassembly(uint32_t seed, uint32_t iss)
{
	uint32_t stalls = 0U;
	uint32_t mss;

	tt_rand_state = seed;
	(void)tt_accept(iss, 65535U);
	mss = net_tcp_get_supported_mss(tt.ctx->tcp);

	while ((tt_acked < TT_RX_MAX) && (stalls < 100U)) {
		uint32_t before = tt_acked;

		tt_random_flight(TT_RX_MAX, mss);
		tt_update_acked(10U);

		stalls = (tt_acked == before) ? (stalls + 1U) : 0U;
	}

	zexpect_equal(tt_acked, TT_RX_MAX, "Seed 0x%08x: %u of %u bytes acknowledged", seed,
		      tt_acked, TT_RX_MAX);
	zexpect_equal(tt_rx_len, TT_RX_MAX, "Seed 0x%08x: %zu of %u bytes received", seed,
		      tt_rx_len, TT_RX_MAX);
	zexpect_equal(tt_rx_bad, -1, "Seed 0x%08x: stream corrupt at offset %d", seed,
		      tt_rx_bad);

	tt.snd_nxt = tt.iss + 1U + tt_acked;
}

/* Test case scenario IPv4
 *   the peer sends a 16 KB stream in pieces of 1 byte to one MSS, shuffled
 *   within the window, with losses, duplicates and pieces that overlap the
 *   data before them, and resends from the ACK of the stack;
 *   with the sequence numbers wrapping during the transfer,
 *   expect the stream to arrive intact and all of it to be acknowledged.
 */
ZTEST(net_tcp_torture, test_reassembly_wrap)
{
	tt_reassembly(0x2545f491U, 0xffffffffU - 6000U);
}

ZTEST(net_tcp_torture, test_reassembly_seed_2)
{
	tt_reassembly(0x9e3779b9U, 0x12345678U);
}

ZTEST(net_tcp_torture, test_reassembly_seed_3)
{
	tt_reassembly(0x7f4a7c15U, 0x80000000U - 8000U);
}

/* Wait for an ACK from the stack and return its offset in the peer stream */
static uint32_t tt_next_ack_off(void)
{
	tt_update_acked(20U);

	return tt_acked;
}

/* Test case scenario IPv4
 *   the peer sends bytes 10-19 and 30-39, leaving two holes, then 0-9;
 *   expect bytes 0-19 delivered (0-9 without a receive queue) and nothing
 *   acknowledged past a hole,
 *   then the peer fills the holes in order;
 *   expect all 40 bytes intact.
 */
ZTEST(net_tcp_torture, test_two_holes)
{
	uint32_t acked;

	(void)tt_accept(1000U, 65535U);

	(void)tt_send_data(10U, 10U, 0U);
	(void)tt_send_data(30U, 10U, 0U);
	zexpect_equal(tt_next_ack_off(), 0U, "%u bytes acknowledged before the first hole",
		      tt_acked);

	(void)tt_send_data(0U, 10U, 0U);
	acked = tt_next_ack_off();
	zexpect_true((acked == 20U) || ((acked == 10U) && (CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT == 0)),
		     "%u bytes acknowledged after filling the first hole", acked);
	zexpect_equal(tt_rx_len, acked, "%zu bytes received, %u acknowledged", tt_rx_len, acked);

	zexpect_true(tt_send_in_order(40U, false, 2000U), "Stuck at %u of 40 bytes", tt_acked);
	zexpect_equal(tt_rx_len, 40U, "%zu of 40 bytes received", tt_rx_len);
	zexpect_equal(tt_rx_bad, -1, "Stream corrupt at offset %d", tt_rx_bad);

	tt.snd_nxt = tt.iss + 1U + tt_acked;
}

/* Test case scenario IPv4
 *   the peer sends one segment that runs 20 bytes past the right edge of
 *   the window, then one that lies wholly beyond the new right edge;
 *   expect the first segment to be accepted at least up to the edge, the
 *   second one to be answered with an ACK that acknowledges nothing new
 *   (RFC 9293 section 3.10.7.4), and the stream to stay intact.
 */
ZTEST(net_tcp_torture, test_window_edge)
{
	uint32_t win;
	uint32_t acked;

	if (!IS_ENABLED(CONFIG_NET_CONTEXT_RCVBUF)) {
		ztest_test_skip();
	}

	/* A window smaller than a segment the test interface carries */
	(void)tt_accept_rcvbuf(2000U, 65535U, 50);
	win = tt.dut_win;
	zassert_equal(win, 50U, "Window of %u bytes with SO_RCVBUF 50", win);

	zassert_true(tt_send_data(0U, win + 20U, 0U), "No buffer for the segment");
	acked = tt_next_ack_off();
	TC_PRINT("%u bytes of a %u byte segment accepted into a %u byte window\n", acked,
		 win + 20U, win);
	zexpect_true((acked == win) || (acked == (win + 20U)),
		     "%u bytes acknowledged of a %u byte segment into a %u byte window", acked,
		     win + 20U, win);
	zexpect_equal(tt_rx_len, acked, "%zu bytes received, %u acknowledged", tt_rx_len, acked);

	/* Wholly beyond the window the stack advertised last. Holding it as
	 * out-of-order data would not show in the ACK, so look at the queue.
	 */
	(void)tt_send_data(acked + tt.dut_win + 10U, 10U, 0U);
	zexpect_equal(tt_next_ack_off(), acked, "Out of window data acknowledged");
	zexpect_is_null(((struct tcp *)tt.ctx->tcp)->queue_recv_data,
			"Out of window data queued");

	zexpect_true(tt_send_in_order(win + 100U, false, 2000U), "Stuck at %u bytes", tt_acked);
	zexpect_equal(tt_rx_len, win + 100U, "%zu of %u bytes received", tt_rx_len, win + 100U);
	zexpect_equal(tt_rx_bad, -1, "Stream corrupt at offset %d", tt_rx_bad);

	tt.snd_nxt = tt.iss + 1U + tt_acked;
}

/* Test case scenario IPv4
 *   the peer sends bytes 10-19 with FIN before bytes 0-9;
 *   expect the FIN not to be acknowledged while bytes 0-9 are missing,
 *   then the peer sends 0-9 and resends from the ACK;
 *   expect all 20 bytes and the FIN acknowledged, and the stack to close
 *   its side too, as it does not support half-close (LAST_ACK),
 *   then a duplicate FIN, a FIN at another sequence number, and data after
 *   the FIN;
 *   expect the duplicate FIN to be acknowledged again and nothing else to
 *   change (RFC 9293 section 3.10.7.4, steps seven and eight),
 *   then the peer acknowledges the FIN of the stack;
 *   expect the end of the stream.
 */
ZTEST(net_tcp_torture, test_fin_out_of_order)
{
	struct tcp *conn;
	struct tt_seg seg;
	bool reack = false;
	bool dut_fin = false;
	uint32_t fin_seq = 0U;

	(void)tt_accept(3000U, 65535U);
	conn = tt.ctx->tcp;

	(void)tt_send_data(10U, 10U, FIN);
	zexpect_equal(tt_next_ack_off(), 0U, "FIN or data acknowledged across the hole");

	(void)tt_send_data(0U, 10U, 0U);
	tt_update_acked(20U);
	zexpect_true(tt_send_in_order(20U, true, 2000U), "Stuck at %u of 20 bytes and FIN",
		     tt_acked);

	zexpect_equal(tt_rx_len, 20U, "%zu of 20 bytes received", tt_rx_len);
	zexpect_equal(tt_rx_bad, -1, "Stream corrupt at offset %d", tt_rx_bad);
	zexpect_true((conn->state == TCP_CLOSE_WAIT) || (conn->state == TCP_LAST_ACK),
		     "State %d after FIN", conn->state);

	/* Duplicate FIN */
	(void)tt_inject(FIN | ACK, tt.iss + 1U + 20U, tt.rcv_nxt, tt.win, NULL, 0U);
	while (tt_get(&seg, K_MSEC(50))) {
		if ((seg.flags & FIN) != 0U) {
			dut_fin = true;
			fin_seq = seg.seq;
		}

		if (((seg.flags & ACK) != 0U) && (seg.ack == (tt.iss + 1U + 21U))) {
			reack = true;
		}
	}

	zexpect_true(reack, "Duplicate FIN not acknowledged again");

	/* A FIN further on, and data after the FIN */
	(void)tt_inject(FIN | ACK, tt.iss + 1U + 25U, tt.rcv_nxt, tt.win, NULL, 0U);
	(void)tt_send_data(21U, 10U, 0U);
	k_msleep(50);

	zexpect_equal(tt_rx_len, 20U, "%zu bytes received after the FIN", tt_rx_len - 20U);
	zexpect_true((conn->state == TCP_CLOSE_WAIT) || (conn->state == TCP_LAST_ACK),
		     "State %d after segments beyond the FIN", conn->state);
	zexpect_equal(conn->ack, tt.iss + 1U + 21U, "RCV.NXT moved to %u past the FIN",
		      conn->ack - (tt.iss + 1U));

	tt.snd_nxt = tt.iss + 1U + 21U;

	if (dut_fin) {
		tt_send_ack(fin_seq + 1U, tt.win);
		k_msleep(50);
		zexpect_true(tt_rx_eof, "No end of stream after the close");
	}
}

/* Test case scenario IPv4
 *   the peer leaves a hole at byte 0 and floods 1-byte segments after it
 *   until no receive buffer is left for even the segment that fills the hole;
 *   expect the stack to free its out-of-order data within the receive queue
 *   timeout, so that the hole can be filled,
 *   and the whole stream to arrive intact after the peer resends it.
 */
ZTEST(net_tcp_torture, test_one_byte_flood)
{
	k_timepoint_t deadline;
	uint32_t sent = 0U;
	bool filled = false;

	(void)tt_accept(4000U, 65535U);

	while ((sent + 2U) < MIN(tt.dut_win, 1000U)) {
		if (!tt_send_data(1U + sent, 1U, 0U)) {
			break;
		}

		sent++;
		if ((sent % 8U) == 0U) {
			/* The duplicate ACKs are of no interest here */
			k_msleep(1);
			k_msgq_purge(&tt_segq);
		}
	}

	TC_PRINT("%u 1-byte segments queued behind the hole\n", sent);

	deadline = sys_timepoint_calc(K_MSEC(CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT + 1000));
	while (!sys_timepoint_expired(deadline)) {
		if (tt_send_data(0U, 1U, 0U)) {
			filled = true;
			break;
		}

		k_msleep(10);
	}

	zexpect_true(filled, "No buffer for the hole within the receive queue timeout");

	tt_update_acked(20U);
	zexpect_true(tt_send_in_order(sent + 1U, false, 3000U), "Stuck at %u of %u bytes",
		     tt_acked, sent + 1U);
	zexpect_equal(tt_rx_len, sent + 1U, "%zu of %u bytes received", tt_rx_len, sent + 1U);
	zexpect_equal(tt_rx_bad, -1, "Stream corrupt at offset %d", tt_rx_bad);

	tt.snd_nxt = tt.iss + 1U + tt_acked;
}

/* Test case scenario IPv4
 *   the application reads nothing, the peer fills the window;
 *   expect a zero window,
 *   the peer probes with one byte;
 *   expect an ACK that acknowledges nothing and keeps the window at zero,
 *   and the byte not delivered (RFC 9293 section 3.8.6.1),
 *   the application reads;
 *   expect a window update, after which the probe byte is accepted.
 */
ZTEST(net_tcp_torture, test_zero_window_probe_received)
{
	struct tt_seg seg;
	uint32_t filled;
	bool update = false;

	/* Without SO_RCVBUF the window is larger than the receive buffers can
	 * hold in segments that fit the test interface, so the buffers would
	 * run out before the window closes.
	 */
	if (!IS_ENABLED(CONFIG_NET_CONTEXT_RCVBUF)) {
		ztest_test_skip();
	}

	/* A window that a few segments fill, so that buffers remain for the
	 * probe
	 */
	(void)tt_accept_rcvbuf(5000U, 65535U, 400);
	tt_rx_hold = true;

	for (int i = 0; (i < 200) && (tt.dut_win > 0U); i++) {
		uint32_t len = MIN((uint32_t)tt.dut_win, 80U);

		(void)tt_send_data(tt_acked, len, 0U);
		tt_update_acked(20U);
	}

	zassert_equal(tt.dut_win, 0U, "Window still %u", tt.dut_win);
	filled = tt_acked;

	(void)tt_send_data(filled, 1U, 0U);
	zassert_true(tt_last_ack(&seg.ack, &seg.win, 50U), "Probe not answered");
	zexpect_equal(seg.ack, tt.iss + 1U + filled, "Probe byte acknowledged");
	zexpect_equal(seg.win, 0U, "Window %u after the probe", seg.win);
	zexpect_equal(tt_rx_len, filled, "Probe byte delivered into a zero window");

	tt_release_held();
	while (tt_get(&seg, K_MSEC(100))) {
		if (((seg.flags & ACK) != 0U) && (seg.win > 0U)) {
			update = true;
		}
	}

	zexpect_true(update, "No window update after the application read");

	(void)tt_send_data(filled, 1U, 0U);
	zexpect_equal(tt_next_ack_off(), filled + 1U, "Probe byte not accepted after the update");
	zexpect_equal(tt_rx_bad, -1, "Stream corrupt at offset %d", tt_rx_bad);

	tt.snd_nxt = tt.iss + 1U + tt_acked;
}

/* Test case scenario IPv4
 *   connect, send six segments into a window of 1000 bytes,
 *   the peer shrinks the window to 200 bytes without acknowledging anything,
 *   while the application queues more;
 *   expect no new data past the right edge,
 *   the peer acknowledges everything with a zero window;
 *   expect a zero-window probe,
 *   the peer reopens the window with a window update at the same ACK;
 *   expect the queued data to follow without resending old data.
 */
ZTEST(net_tcp_torture, test_window_shrink)
{
	struct tt_sink sink = { 0 };
	struct tcp *conn;
	struct tt_seg seg;
	uint32_t una;
	uint32_t snd_nxt;
	uint32_t mss;
	int no_delay = 1;
	bool new_data = false;
	bool probe = false;

	(void)tt_connect(6000U, 1000U, NULL, 0U);
	conn = tt.ctx->tcp;
	mss = conn_mss(conn);
	zassert_ok(net_tcp_set_option(tt.ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Cannot disable Nagle's algorithm");

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	conn->ca.cwnd = 16U * mss;
#endif

	una = conn->seq;
	tt_dut_send_start(0U, 6U * mss);
	tt_dut_send_wait();
	k_msleep(20);
	snd_nxt = conn->send_max;
	zassert_equal(snd_nxt - una, 6U * mss, "%u bytes sent", snd_nxt - una);
	k_msgq_purge(&tt_segq);

	tt_send_ack(una, 200U);
	tt_dut_send_start(6U * mss, 2U * mss);

	while (tt_get(&seg, K_MSEC(50))) {
		if ((seg.len > 0U) && (net_tcp_seq_cmp(seg.seq, snd_nxt) >= 0)) {
			new_data = true;
		}
	}

	zexpect_false(new_data, "New data sent past a shrunk window");

	tt.rcv_nxt = snd_nxt;
	tt_send_ack(snd_nxt, 0U);

	while (tt_get(&seg, K_MSEC(2000))) {
		if (seg.len > 0U) {
			zexpect_true(false, "Data sent into a zero window");
		} else if (net_tcp_seq_cmp(seg.seq, snd_nxt) < 0) {
			probe = true;
			break;
		}
	}

	zexpect_true(probe, "No zero-window probe");

	k_msgq_purge(&tt_segq);
	tt_send_ack(snd_nxt, 1000U);
	tt_sink_run(&sink, 2U * mss, 1000U, 3000U);
	tt_dut_send_wait();

	zexpect_equal(sink.received, 2U * mss, "%u of %u bytes after the window opened",
		      sink.received, 2U * mss);
	zexpect_equal(sink.rexmits, 0U, "%u segments of old data resent", sink.rexmits);
	zexpect_equal(sink.bad, -1, "Stream corrupt at offset %d", sink.bad);
}

ZTEST_SUITE(net_tcp_torture, NULL, tt_setup, tt_before, tt_after, NULL);
