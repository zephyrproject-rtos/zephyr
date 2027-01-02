/*
 * Copyright (c) 2018-2020 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_tcp, CONFIG_NET_TCP_LOG_LEVEL);

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <zephyr/kernel.h>
#include <zephyr/random/random.h>

#if defined(CONFIG_NET_TCP_ISN_RFC6528)
#include <psa/crypto.h>
#endif
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/udp.h>
#include "ipv4.h"
#include "ipv6.h"
#include "connection.h"
#include "net_stats.h"
#include "net_private.h"
#include "tcp_internal.h"
#include "pmtu.h"

#define ACK_DELAY K_MSEC(CONFIG_NET_TCP_ACK_DELAY)
#define ZWP_MAX_DELAY_MS 120000
#define DUPLICATE_ACK_RETRANSMIT_TRHESHOLD 3
#define TCP_RTO_SYN_FALLBACK_MS 3000U

static int tcp_retries = CONFIG_NET_TCP_RETRY_COUNT;
static uint32_t tcp_rx_window =
#if (CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE != 0)
	CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE;
#else
#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
	MIN((uint32_t)((CONFIG_NET_BUF_RX_COUNT * CONFIG_NET_BUF_DATA_SIZE) / 3),
	    NET_TCP_MAX_WINDOW);
#else
	MIN((uint32_t)(CONFIG_NET_PKT_BUF_RX_DATA_POOL_SIZE / 3), NET_TCP_MAX_WINDOW);
#endif /* CONFIG_NET_BUF_FIXED_DATA_SIZE */
#endif
static uint32_t tcp_tx_window =
#if (CONFIG_NET_TCP_MAX_SEND_WINDOW_SIZE != 0)
	CONFIG_NET_TCP_MAX_SEND_WINDOW_SIZE;
#else
#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
	MIN((uint32_t)((CONFIG_NET_BUF_TX_COUNT * CONFIG_NET_BUF_DATA_SIZE) / 3),
	    NET_TCP_MAX_WINDOW);
#else
	MIN((uint32_t)(CONFIG_NET_PKT_BUF_TX_DATA_POOL_SIZE / 3), NET_TCP_MAX_WINDOW);
#endif /* CONFIG_NET_BUF_FIXED_DATA_SIZE */
#endif

/* Define the number of MSS sections the congestion window is initialized at */
#define TCP_CONGESTION_INITIAL_WIN 1
#define TCP_CONGESTION_INITIAL_SSTHRESH 3

static sys_slist_t tcp_conns = SYS_SLIST_STATIC_INIT(&tcp_conns);

static K_MUTEX_DEFINE(tcp_lock);

K_MEM_SLAB_DEFINE_STATIC_TYPE(tcp_conns_slab, struct tcp,
			      CONFIG_NET_MAX_CONTEXTS);

static struct k_work_q tcp_work_q;
static K_KERNEL_STACK_DEFINE(work_q_stack, CONFIG_NET_TCP_WORKQ_STACK_SIZE);

/* Connections waiting for tcp_release_work to release them. */
static sys_slist_t tcp_release_list = SYS_SLIST_STATIC_INIT(&tcp_release_list);
static struct k_spinlock tcp_release_lock;

static void tcp_release_work_handler(struct k_work *work);

/* The work item is not part of struct tcp, as the work queue still uses it
 * after the handler has freed the connection.
 */
static K_WORK_DEFINE(tcp_release_work, tcp_release_work_handler);

static enum net_verdict tcp_in(struct tcp *conn, struct net_pkt *pkt,
			       struct tcphdr *th);
static bool is_destination_local(struct net_pkt *pkt);
static void tcp_out(struct tcp *conn, uint8_t flags);
static const char *tcp_state_to_str(enum tcp_state state, bool prefix);
static int tcp_pkt_peek(struct net_pkt *to, struct net_pkt *from, size_t pos, size_t len);

int (*tcp_send_cb)(struct net_pkt *pkt) = NULL;

static bool tcp_backlog_is_full(struct tcp *conn)
{
	return atomic_get(&conn->backlog) <= 0;
}

static void tcp_backlog_dec(struct tcp *conn)
{
	atomic_dec(&conn->backlog);
}

static void tcp_backlog_inc(struct tcp *conn)
{
	atomic_inc(&conn->backlog);
}

void net_tcp_conn_accepted(struct net_context *child_ctx)
{
	struct tcp *conn = child_ctx->tcp;

	if (net_context_get_state(child_ctx) == NET_CONTEXT_LISTENING ||
	    conn == NULL) {
		return;
	}

	k_mutex_lock(&conn->lock, K_FOREVER);

	if (conn->accepted_conn != NULL) {
		tcp_backlog_inc(conn->accepted_conn);
		conn->accepted_conn = NULL;
	}

	k_mutex_unlock(&conn->lock);
}

static uint8_t tcp_send_options_len(struct tcp *conn);
static bool tcp_sack_in_recovery(struct tcp *conn);

static uint32_t tcp_get_seq(struct net_buf *buf)
{
	return *(uint32_t *)net_buf_user_data(buf);
}

/*
 * SACK permitted is offered when either side uses SACK. Reporting received
 * data needs the receive queue, since only it holds data out of order.
 */
static inline bool tcp_sack_supported(void)
{
	return IS_ENABLED(CONFIG_NET_TCP_SACK_RECV) || IS_ENABLED(CONFIG_NET_TCP_SACK_SEND);
}

/* The SACK blocks of the peer are used for loss recovery */
static inline bool tcp_sack_send_active(struct tcp *conn)
{
	return IS_ENABLED(CONFIG_NET_TCP_SACK_SEND) && conn->sack_perm;
}

/*
 * One SACK block, when out of order data is held. The queue keeps a single
 * contiguous run, so one block is all there ever is to report.
 */
static bool tcp_sack_block(struct tcp *conn, uint32_t *left, uint32_t *right)
{
	if (!IS_ENABLED(CONFIG_NET_TCP_SACK_RECV) || !conn->sack_perm ||
	    (conn->queue_recv_data == NULL)) {
		return false;
	}

	*left = tcp_get_seq(conn->queue_recv_data);
	*right = *left + net_buf_frags_len(conn->queue_recv_data);

	return true;
}

static void tcp_set_seq(struct net_buf *buf, uint32_t seq)
{
	*(uint32_t *)net_buf_user_data(buf) = seq;
}

static int tcp_pkt_linearize(struct net_pkt *pkt, size_t pos, size_t len)
{
	struct net_buf *buf, *first = pkt->cursor.buf, *second = first->frags;
	int ret = 0;
	size_t len1, len2;

	if (net_pkt_get_len(pkt) < (pos + len)) {
		NET_ERR("Insufficient packet len=%zd (pos+len=%zu)",
			net_pkt_get_len(pkt), pos + len);
		ret = -EINVAL;
		goto out;
	}

	buf = net_pkt_get_frag(pkt, len, TCP_PKT_ALLOC_TIMEOUT);

	if (!buf || net_buf_tailroom(buf) < len) {
		if (buf) {
			net_buf_unref(buf);
		}
		ret = -ENOBUFS;
		goto out;
	}

	net_buf_linearize(buf->data, net_buf_tailroom(buf), pkt->frags, pos, len);
	net_buf_add(buf, len);

	len1 = first->len - (pkt->cursor.pos - pkt->cursor.buf->data);
	len2 = len - len1;

	first->len -= len1;

	while (len2) {
		size_t pull_len = MIN(second->len, len2);
		struct net_buf *next;

		len2 -= pull_len;
		net_buf_pull(second, pull_len);

		/* Only discard an emptied buffer. Detach its frag chain first:
		 * net_buf_unref() frees the entire frags list, which would
		 * otherwise drop remaining payload buffers still needed below.
		 * If second still has data, it holds leftover payload - keep it.
		 */
		if (second->len == 0) {
			next = second->frags;
			second->frags = NULL;
			net_buf_unref(second);
			second = next;
		}
	}

	buf->frags = second;
	first->frags = buf;
 out:
	return ret;
}

/* Locate the TCP header inside a received packet.
 *
 * The returned pointer aims into pkt->buffer, at ip_hdr_len + ip_opts_len, and
 * stays valid only while that fragment keeps its data pointer and its place in
 * the chain. It does not survive anything that pulls, trims, splices or
 * replaces buffers, nor handing the packet to another owner. In the receive
 * path that means tcp_pkt_trim_data(), tcp_pkt_pull(), the k_fifo_put() in
 * tcp_data_get() and the final net_pkt_unref(); re-derive after those rather
 * than carrying the old pointer across.
 *
 * Note the packet is left in overwrite mode with the cursor parked on the TCP
 * header, and neither is restored.
 */
static struct tcphdr *th_get(struct net_pkt *pkt)
{
	size_t ip_len = net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt);
	struct tcphdr *th = NULL;
 again:
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	if (net_pkt_skip(pkt, ip_len) != 0) {
		goto out;
	}

	if (!net_pkt_is_contiguous(pkt, sizeof(*th))) {
		if (tcp_pkt_linearize(pkt, ip_len, sizeof(*th)) < 0) {
			goto out;
		}

		goto again;
	}

	th = net_pkt_cursor_get_pos(pkt);
 out:
	return th;
}

static size_t tcp_endpoint_len(net_sa_family_t af)
{
	return (af == NET_AF_INET) ? sizeof(struct net_sockaddr_in) :
		sizeof(struct net_sockaddr_in6);
}

static int tcp_endpoint_set(union tcp_endpoint *ep, struct net_pkt *pkt,
			    struct tcphdr *th, enum pkt_addr src)
{
	int ret = 0;

	if (th == NULL) {
		return -ENOBUFS;
	}

	switch (net_pkt_family(pkt)) {
	case NET_AF_INET:
		if (IS_ENABLED(CONFIG_NET_IPV4)) {
			struct net_ipv4_hdr *ip = NET_IPV4_HDR(pkt);

			memset(ep, 0, sizeof(*ep));

			ep->sin.sin_port = src == TCP_EP_SRC ? th_sport(th) :
							       th_dport(th);
			net_ipv4_addr_copy_raw((uint8_t *)&ep->sin.sin_addr,
					       src == TCP_EP_SRC ?
							ip->src : ip->dst);
			ep->sa.sa_family = NET_AF_INET;
		} else {
			ret = -EINVAL;
		}

		break;

	case NET_AF_INET6:
		if (IS_ENABLED(CONFIG_NET_IPV6)) {
			struct net_ipv6_hdr *ip = NET_IPV6_HDR(pkt);

			memset(ep, 0, sizeof(*ep));

			ep->sin6.sin6_port = src == TCP_EP_SRC ? th_sport(th) :
								 th_dport(th);
			net_ipv6_addr_copy_raw((uint8_t *)&ep->sin6.sin6_addr,
					       src == TCP_EP_SRC ?
							ip->src : ip->dst);
			ep->sa.sa_family = NET_AF_INET6;
		} else {
			ret = -EINVAL;
		}

		break;

	default:
		NET_ERR("Unknown address family: %hu", net_pkt_family(pkt));
		ret = -EINVAL;
	}

	return ret;
}

int net_tcp_endpoint_copy(struct net_context *ctx,
			  struct net_sockaddr *local,
			  struct net_sockaddr *peer,
			  net_socklen_t *addrlen)
{
	const struct tcp *conn = ctx->tcp;
	net_socklen_t newlen = ctx->local.sa_family == NET_AF_INET ?
		sizeof(struct net_sockaddr_in) :
		sizeof(struct net_sockaddr_in6);

	if (local != NULL) {
		/* If we are connected, then get the address we are actually
		 * using, otherwise get the address we are bound as these might
		 * be different if we are bound to any address.
		 */
		if (conn->state < TCP_ESTABLISHED) {
			if (IS_ENABLED(CONFIG_NET_IPV4) && ctx->local.sa_family == NET_AF_INET) {
				memcpy(&net_sin(local)->sin_addr,
				       &net_sin(&ctx->local)->sin_addr,
				       sizeof(struct net_in_addr));
				net_sin(local)->sin_port = net_sin(&ctx->local)->sin_port;
				net_sin(local)->sin_family = NET_AF_INET;
			} else if (IS_ENABLED(CONFIG_NET_IPV6) &&
				   ctx->local.sa_family == NET_AF_INET6) {
				memcpy(&net_sin6(local)->sin6_addr,
				       &net_sin6(&ctx->local)->sin6_addr,
				       sizeof(struct net_in6_addr));
				net_sin6(local)->sin6_port =
					net_sin6(&ctx->local)->sin6_port;
				net_sin6(local)->sin6_family = NET_AF_INET6;
				net_sin6(local)->sin6_scope_id =
					net_sin6(&ctx->local)->sin6_scope_id;
			} else {
				return -EINVAL;
			}
		} else {
			memcpy(local, &conn->src.sa, newlen);
		}
	}

	if (peer != NULL) {
		memcpy(peer, &conn->dst.sa, newlen);
	}

	return 0;
}

static const char *tcp_flags(uint8_t flags)
{
#define BUF_SIZE 25 /* 6 * 4 + 1 */
	static char buf[BUF_SIZE];
	int len = 0;

	buf[0] = '\0';

	if (flags) {
		if (flags & SYN) {
			len += snprintk(buf + len, BUF_SIZE - len, "SYN,");
		}
		if (flags & FIN) {
			len += snprintk(buf + len, BUF_SIZE - len, "FIN,");
		}
		if (flags & ACK) {
			len += snprintk(buf + len, BUF_SIZE - len, "ACK,");
		}
		if (flags & PSH) {
			len += snprintk(buf + len, BUF_SIZE - len, "PSH,");
		}
		if (flags & RST) {
			len += snprintk(buf + len, BUF_SIZE - len, "RST,");
		}
		if (flags & URG) {
			len += snprintk(buf + len, BUF_SIZE - len, "URG,");
		}

		if (len > 0) {
			buf[len - 1] = '\0'; /* delete the last comma */
		}
	}
#undef BUF_SIZE
	return buf;
}

static size_t tcp_data_len(struct net_pkt *pkt, struct tcphdr *th)
{
	size_t tcp_options_len;
	int len;

	/* An offset below the header size would make the option length
	 * underflow, and the payload length derived from it is then whatever
	 * the subtraction wraps to. Such a segment carries no usable data.
	 */
	if (th == NULL || th_off(th) < 5) {
		return 0;
	}

	tcp_options_len = (th_off(th) - 5) * 4;
	len = net_pkt_get_len(pkt) - net_pkt_ip_hdr_len(pkt) -
		net_pkt_ip_opts_len(pkt) - sizeof(*th) - tcp_options_len;

	return len > 0 ? (size_t)len : 0;
}

static const char *tcp_th(struct net_pkt *pkt, struct tcphdr *th,
			  uint32_t *seq_ptr, uint32_t *ack_ptr)
{
#define BUF_SIZE 80
	static char buf[BUF_SIZE];
	int len = 0;
	uint32_t seq, ack;

	buf[0] = '\0';

	if (th == NULL) {
		len += snprintk(buf + len, BUF_SIZE - len, "no header");
		goto end;
	}

	if (th_off(th) < 5) {
		len += snprintk(buf + len, BUF_SIZE - len,
				"bogus th_off: %hu", (uint16_t)th_off(th));
		goto end;
	}

	seq = th_seq(th);

	len += snprintk(buf + len, BUF_SIZE - len,
			"%s Seq=%u{%u}", tcp_flags(th_flags(th)),
			ack_ptr != NULL ? (uint32_t)(seq - *ack_ptr) : 0U,
			seq);

	if (th_flags(th) & ACK) {
		ack = th_ack(th);

		len += snprintk(buf + len, BUF_SIZE - len,
				" Ack=%u{%u}",
				seq_ptr != NULL ? (uint32_t)(ack - *seq_ptr) : 0U,
				ack);

		if (seq_ptr != NULL) {
			*seq_ptr = ack;
		}
	}

	if (ack_ptr != NULL) {
		*ack_ptr = seq;
	}

	len += snprintk(buf + len, BUF_SIZE - len,
			" Len=%ld", (long)tcp_data_len(pkt, th));
end:
#undef BUF_SIZE
	return buf;
}

/* 6lo compresses the IPv6 header in place, so tcp_send() sends a copy of
 * each packet on such an interface. The copy does not carry the GSO marking.
 */
static bool tcp_is_6lo_iface(struct net_if *iface, net_sa_family_t family)
{
	return IS_ENABLED(CONFIG_NET_IPV6) && IS_ENABLED(CONFIG_NET_L2_IEEE802154) &&
	       family == NET_AF_INET6 && iface != NULL &&
	       net_if_get_link_addr(iface)->type == NET_LINK_IEEE802154;
}

static void tcp_send(struct net_pkt *pkt)
{
	tcp_pkt_ref(pkt);

	if (tcp_send_cb) {
		if (tcp_send_cb(pkt) < 0) {
			NET_ERR("net_send_data()");
			tcp_pkt_unref(pkt);
		}
		goto out;
	}

	/* We must have special handling for some network technologies that
	 * tweak the IP protocol headers during packet sending. This happens
	 * with Bluetooth and IEEE 802.15.4 which use IPv6 header compression
	 * (6lo) and alter the sent network packet. So in order to avoid any
	 * corruption of the original data buffer, we must copy the sent data.
	 * For Bluetooth, its fragmentation code will even mangle the data
	 * part of the message so we need to copy those too.
	 */
	if (tcp_is_6lo_iface(net_pkt_iface(pkt), net_pkt_family(pkt))) {
		struct net_pkt *new_pkt;

		new_pkt = tcp_pkt_clone(pkt);
		if (!new_pkt) {
			/* The caller of this func assumes that the net_pkt
			 * is consumed by this function. We call unref here
			 * so that the unref at the end of the func will
			 * free the net_pkt.
			 */
			tcp_pkt_unref(pkt);
			NET_WARN("net_pkt alloc failure");
			goto out;
		}

		if (net_send_data(new_pkt) < 0) {
			tcp_pkt_unref(new_pkt);
		}

		/* We simulate sending of the original pkt and unref it like
		 * the device driver would do.
		 */
		tcp_pkt_unref(pkt);
	} else {
		if (net_send_data(pkt) < 0) {
			NET_ERR("net_send_data()");
			tcp_pkt_unref(pkt);
		}
	}
out:
	tcp_pkt_unref(pkt);
}

static void tcp_derive_rto(struct tcp *conn)
{
#ifdef CONFIG_NET_TCP_RANDOMIZED_RTO
	/* Pick a gain between 1 and 1.5 for the RTO */
	uint8_t gain8;

	/* Getting random is computational expensive, so only use 8 bits */
	sys_rand_get(&gain8, sizeof(uint8_t));

	conn->rto_gain = (uint16_t)(gain8 + (1U << 9));
#else
	ARG_UNUSED(conn);
#endif
}

/* RTO before the first RTT sample */
#define TCP_INIT_RTO_MS \
	((uint32_t)MAX(CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT, CONFIG_NET_TCP_MIN_RTO))

/* Back off an RTO by a factor 1.5 per retransmission, up to the maximum RTO. */
static uint32_t tcp_rto_backoff(uint32_t rto, uint32_t backoff)
{
	uint32_t val = rto;

	for (uint32_t i = 0U; (i < backoff) && (val < (uint32_t)CONFIG_NET_TCP_MAX_RTO); i++) {
		val += val >> 1;
	}

	return MIN(val, (uint32_t)CONFIG_NET_TCP_MAX_RTO);
}

/* RTO of the connection with its randomization, backed off the given
 * number of times.
 */
static uint32_t tcp_rto_ms(const struct tcp *conn, uint32_t backoff)
{
	uint32_t rto = conn->rto;

#ifdef CONFIG_NET_TCP_RANDOMIZED_RTO
	rto = (rto * conn->rto_gain) >> 9;
#endif

	return tcp_rto_backoff(rto, backoff);
}

/* Current RTO of the connection */
static uint32_t tcp_cur_rto_ms(const struct tcp *conn)
{
	return tcp_rto_ms(conn, conn->rto_backoff);
}

/* Longest time the retransmissions of a segment can take before the
 * connection is closed, starting from an RTO and its backoff.
 */
static uint32_t tcp_retries_timeout_ms(uint32_t rto, uint32_t backoff)
{
	/* The last retransmission waits for one RTO without backoff */
	uint32_t timeout = rto;

	for (int i = 0; i < tcp_retries; i++) {
		timeout += tcp_rto_backoff(rto, backoff + (uint32_t)i);
	}

	/* The randomized RTO is up to 1.5 times larger */
	if (IS_ENABLED(CONFIG_NET_TCP_RANDOMIZED_RTO)) {
		timeout += timeout >> 1;
	}

	return timeout;
}

/* Longest time the retransmissions of a segment can take before the
 * connection is closed, starting from the current RTO.
 */
static uint32_t tcp_max_timeout_ms(const struct tcp *conn)
{
	return tcp_retries_timeout_ms(conn->rto, conn->rto_backoff);
}

/* Time a connection the application has closed waits for the peer in
 * FIN_WAIT_1, FIN_WAIT_2 and LAST_ACK. A peer that delays its ACKs can raise
 * the RTO up to the maximum, so the time is limited to the longer of twice
 * the maximum RTO and the time from the initial RTO. Twice the maximum RTO
 * leaves room for one FIN retransmission and the wait for its ACK. The limit
 * takes precedence over the later FIN retransmissions: with a large RTO the
 * connection is closed before the last of them.
 */
static uint32_t tcp_close_timeout_ms(const struct tcp *conn)
{
	uint32_t timeout = tcp_max_timeout_ms(conn);
	uint32_t limit = tcp_retries_timeout_ms(TCP_INIT_RTO_MS, 0U);

	limit = MAX(limit, 2U * (uint32_t)CONFIG_NET_TCP_MAX_RTO);

	return MIN(timeout, limit);
}

/* Update SRTT, RTTVAR and the RTO from an RTT sample (RFC 6298, section 2) */
static void tcp_rtt_update(struct tcp *conn, uint32_t sample)
{
	uint32_t rtt = MIN(sample, (uint32_t)CONFIG_NET_TCP_MAX_RTO);
	/* Clock granularity G: one kernel tick */
	uint32_t granularity = k_ticks_to_ms_ceil32(1U);
	uint32_t rto;

	granularity = MAX(granularity, 1U);

	if (!conn->rtt_sampled) {
		/* SRTT <- R, RTTVAR <- R/2 */
		conn->srtt = rtt << 3;
		conn->rttvar = rtt << 1;
		conn->rtt_sampled = true;
	} else {
		/* RTTVAR <- 3/4 * RTTVAR + 1/4 * |SRTT - R'|, with the SRTT
		 * before this sample, then SRTT <- 7/8 * SRTT + 1/8 * R'.
		 */
		uint32_t srtt = conn->srtt >> 3;
		uint32_t delta = (rtt > srtt) ? (rtt - srtt) : (srtt - rtt);

		conn->rttvar = conn->rttvar - (conn->rttvar >> 2) + delta;
		conn->srtt = conn->srtt - (conn->srtt >> 3) + rtt;
	}

	/* RTO <- SRTT + max(G, 4 * RTTVAR). A valid sample ends the backoff
	 * (RFC 6298, section 5).
	 */
	rto = (conn->srtt >> 3) + MAX(granularity, conn->rttvar);
	conn->rto = CLAMP(rto, (uint32_t)CONFIG_NET_TCP_MIN_RTO, (uint32_t)CONFIG_NET_TCP_MAX_RTO);
	conn->rto_backoff = 0U;

	NET_DBG("[%p] rtt=%u srtt=%u rttvar=%u rto=%u", conn, rtt, conn->srtt >> 3,
		conn->rttvar >> 2, conn->rto);
}

/* Time a segment ending at end_seq, unless one is being timed already */
static void tcp_rtt_start(struct tcp *conn, uint32_t end_seq)
{
	if (!conn->rtt_pending) {
		conn->rtt_seq = end_seq;
		conn->rtt_time = k_uptime_get_32();
		conn->rtt_pending = true;
	}
}

/* Take the RTT sample when the ACK covers the segment being timed */
static void tcp_rtt_ack(struct tcp *conn, uint32_t ack)
{
	if (conn->rtt_pending && (net_tcp_seq_cmp(ack, conn->rtt_seq) >= 0)) {
		conn->rtt_pending = false;
		tcp_rtt_update(conn, k_uptime_get_32() - conn->rtt_time);
	}
}

/* Karn's algorithm: an ACK received after a retransmission gives no RTT
 * sample (RFC 6298, section 3).
 */
static void tcp_rtt_cancel(struct tcp *conn)
{
	conn->rtt_pending = false;
}

/* Take the RTT sample of the handshake when the ACK of the SYN or SYN-ACK
 * arrives. If the SYN or SYN-ACK was retransmitted there is no sample, and
 * the data starts with an RTO of at least 3 seconds (RFC 6298, rule 5.7).
 */
static void tcp_rtt_handshake_ack(struct tcp *conn, uint32_t ack)
{
	tcp_rtt_ack(conn, ack);

	if ((conn->send_data_retries > 0U) && !conn->rtt_sampled) {
		uint32_t rto = tcp_rto_backoff(conn->rto, conn->rto_backoff);

		/* A backoff beyond 3 seconds is kept */
		conn->rto = MAX(rto, TCP_RTO_SYN_FALLBACK_MS);
		conn->rto_backoff = 0U;
	}
}

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE

/* Implementation according to RFC6582 */

static void tcp_new_reno_log(struct tcp *conn, const char *step)
{
	NET_DBG("[%p] ca %s, cwnd=%u, ssthres=%u, fast_pend=%u",
		conn, step, conn->ca.cwnd, conn->ca.ssthresh,
		conn->ca.pending_fast_retransmit_bytes);
}

static void tcp_new_reno_init(struct tcp *conn)
{
	conn->ca.cwnd = conn_mss(conn) * TCP_CONGESTION_INITIAL_WIN;
	conn->ca.ssthresh = conn_mss(conn) * TCP_CONGESTION_INITIAL_SSTHRESH;
	conn->ca.pending_fast_retransmit_bytes = 0;
	/* One below the first data byte, so that also the loss of the first
	 * segment can start a fast retransmit
	 */
	conn->ca.recover = conn->seq - 1U;
	tcp_new_reno_log(conn, "init");
}

static void tcp_new_reno_timeout(struct tcp *conn)
{
	conn->ca.ssthresh = MAX(conn_mss(conn) * 2, conn->unacked_len / 2);
	conn->ca.cwnd = conn_mss(conn);
	/* An RTO ends the fast recovery (RFC 6582 section 3.2, step 4), so
	 * the ACKs that follow are not partial ACKs that deflate the cwnd of
	 * 1 MSS. tcp_new_reno_rto_sent() then sets recover.
	 */
	conn->ca.pending_fast_retransmit_bytes = 0;
	tcp_new_reno_log(conn, "timeout");
}

/* RFC 6582 section 3.2, step 4: after an RTO, record the highest sequence
 * number sent in recover. The data up to there can go out again, and the
 * duplicate ACKs of these copies do not start a fast retransmit. Call it after
 * each retransmission: it can be longer than the first segment was, and then
 * it moves send_max. When the timer expires in a zero window with no data in
 * flight, no data goes out again, and recover does not change.
 */
static void tcp_new_reno_rto_sent(struct tcp *conn)
{
	if (net_tcp_seq_cmp(conn->send_max, conn->seq) > 0) {
		conn->ca.recover = conn->send_max;
	}
}

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
static void tcp_new_reno_fast_retransmit(struct tcp *conn)
{
	if (conn->ca.pending_fast_retransmit_bytes == 0) {
		/* The data that limited transmit sent beyond cwnd is not in
		 * the FlightSize of this calculation (RFC 5681 section 3.2,
		 * step 2). When the data in flight is above cwnd for another
		 * reason, for example after a fast recovery that ended with
		 * cwnd at ssthresh, the result is lower: step 2 sets ssthresh
		 * to "no more than" FlightSize / 2.
		 */
		uint32_t flight_size = MIN((uint32_t)conn->unacked_len, conn->ca.cwnd);

		conn->ca.ssthresh = MAX((uint32_t)conn_mss(conn) * 2U, flight_size / 2U);
		/* Account for the lost segments */
		conn->ca.cwnd = conn_mss(conn) * 3 + conn->ca.ssthresh;
		conn->ca.pending_fast_retransmit_bytes = conn->unacked_len;
		conn->ca.recover = conn->send_max;
		tcp_new_reno_log(conn, "fast_retransmit");
	}
}

#ifdef CONFIG_NET_TCP_SACK_SEND
/* SACK-based loss recovery, RFC 6675 step (4.2): the pipe algorithm takes
 * the place of the window inflation.
 */
static void tcp_new_reno_sack_recovery(struct tcp *conn, uint32_t flight_size)
{
	uint32_t min_ssthresh = (uint32_t)conn_mss(conn) * 2U;

	conn->ca.ssthresh = MAX(min_ssthresh, flight_size / 2U);
	conn->ca.cwnd = conn->ca.ssthresh;
	conn->ca.pending_fast_retransmit_bytes = 0;
	tcp_new_reno_log(conn, "sack_recovery");
}

static void tcp_new_reno_recovery_end(struct tcp *conn)
{
	conn->ca.cwnd = conn->ca.ssthresh;
	tcp_new_reno_log(conn, "recovery_end");
}
#endif /* CONFIG_NET_TCP_SACK_SEND */

/* RFC 5681 section 3.2: the first and second duplicate ACK do not change
 * cwnd (step 1), and the third one can start the fast retransmit, which sets
 * cwnd (steps 2 and 3). In fast recovery, each further duplicate ACK adds
 * 1 MSS for the segment that has left the network (step 4).
 */
static void tcp_new_reno_dup_ack(struct tcp *conn)
{
	int32_t new_win = conn->ca.cwnd;

	if (conn->ca.pending_fast_retransmit_bytes == 0) {
		return;
	}

	new_win += conn_mss(conn);
	conn->ca.cwnd = MIN(new_win, NET_TCP_MAX_WINDOW);
	tcp_new_reno_log(conn, "dup_ack");
}
#endif /* CONFIG_NET_TCP_FAST_RETRANSMIT */

/* Returns true for a partial ACK in fast recovery */
static bool tcp_new_reno_pkts_acked(struct tcp *conn, uint32_t acked_len)
{
	int32_t new_win = conn->ca.cwnd;
	int32_t win_inc = MIN(acked_len, conn_mss(conn));
	uint32_t ack_seq = conn->seq + acked_len;
	bool partial_ack = false;

	/* Once the ACKs are past recover, move it along with them, so that the
	 * comparison stays correct after 2^31 bytes. An ACK up to recover does
	 * not move it: that would allow the next fast retransmit too early.
	 */
	if (net_tcp_seq_cmp(ack_seq, conn->ca.recover) > 0) {
		conn->ca.recover = ack_seq - 1U;
	}

	if (conn->ca.pending_fast_retransmit_bytes == 0) {
		if (conn->ca.cwnd < conn->ca.ssthresh) {
			new_win += win_inc;
		} else {
			/* Implement a div_ceil	to avoid rounding to 0 */
			new_win += ((win_inc * win_inc) + conn->ca.cwnd - 1) / conn->ca.cwnd;
		}
		conn->ca.cwnd = MIN(new_win, NET_TCP_MAX_WINDOW);
	} else {
		/* Check if it is still in fast recovery mode */
		if (conn->ca.pending_fast_retransmit_bytes <= acked_len) {
			conn->ca.pending_fast_retransmit_bytes = 0;
			conn->ca.cwnd = conn->ca.ssthresh;
		} else {
			uint32_t mss = conn_mss(conn);

			/* Partial ACK: do the deflation part of RFC 6582
			 * section 3.2, step 3. Deflate cwnd by the ACKed data,
			 * and add back 1 MSS if the ACK covers at least 1 MSS.
			 * When duplicate ACKs are lost, the ACKed data can be
			 * more than cwnd: stop at 0 to not wrap. The MAX() acts
			 * only on a partial ACK of less than 1 MSS, which adds
			 * back nothing: it keeps cwnd at 1 MSS or more, so that
			 * the send path does not stall until the RTO.
			 * The caller does the retransmission part of step 3.
			 */
			conn->ca.pending_fast_retransmit_bytes -= acked_len;
			conn->ca.cwnd =
				(conn->ca.cwnd > acked_len) ? (conn->ca.cwnd - acked_len) : 0U;
			if (acked_len >= mss) {
				conn->ca.cwnd += mss;
			}
			conn->ca.cwnd = MAX(conn->ca.cwnd, mss);
			partial_ack = true;
		}
	}
	tcp_new_reno_log(conn, "pkts_acked");

	return partial_ack;
}

static void tcp_ca_init(struct tcp *conn)
{
	tcp_new_reno_init(conn);
}

static void tcp_ca_timeout(struct tcp *conn)
{
	tcp_new_reno_timeout(conn);
}

static void tcp_ca_rto_sent(struct tcp *conn)
{
	tcp_new_reno_rto_sent(conn);
}

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
static void tcp_ca_fast_retransmit(struct tcp *conn)
{
	tcp_new_reno_fast_retransmit(conn);
}

#ifdef CONFIG_NET_TCP_SACK_SEND
static inline void tcp_ca_sack_recovery(struct tcp *conn, uint32_t flight_size)
{
	tcp_new_reno_sack_recovery(conn, flight_size);
}

static inline void tcp_ca_recovery_end(struct tcp *conn)
{
	tcp_new_reno_recovery_end(conn);
}

static inline uint32_t tcp_ca_cwnd(struct tcp *conn)
{
	return conn->ca.cwnd;
}
#endif /* CONFIG_NET_TCP_SACK_SEND */

static void tcp_ca_dup_ack(struct tcp *conn)
{
	tcp_new_reno_dup_ack(conn);
}

static bool tcp_ca_in_fast_recovery(struct tcp *conn)
{
	return conn->ca.pending_fast_retransmit_bytes > 0U;
}

/* RFC 6582 section 3.2, step 2: the fast retransmit starts only when the ACK
 * covers more than recover. Otherwise the duplicate ACKs can come from the
 * copies that the last recovery sent, and not from a loss.
 */
static bool tcp_ca_ack_past_recover(struct tcp *conn)
{
	return net_tcp_seq_cmp(conn->seq, conn->ca.recover) > 0;
}

/* Limited transmit (RFC 3042, RFC 5681 section 3.2, step 1): on the first
 * and second duplicate ACK, outside the fast recovery, one segment of data
 * not sent before can go out for each duplicate ACK, up to cwnd + 2 MSS of
 * data in flight, so that a small window still brings the third duplicate
 * ACK. cwnd does not change. After an RTO, the data from conn->seq is sent
 * again up to send_max: that is not new data. With SACK, the loss recovery
 * of RFC 6675 chooses what to send.
 */
static bool tcp_ca_limited_transmit(struct tcp *conn)
{
	return !tcp_sack_send_active(conn) && (conn->data_mode == TCP_DATA_MODE_SEND) &&
	       (conn->dup_ack_cnt > 0U) &&
	       (conn->dup_ack_cnt < DUPLICATE_ACK_RETRANSMIT_TRHESHOLD) &&
	       (conn->ca.pending_fast_retransmit_bytes == 0U) &&
	       (net_tcp_seq_cmp(conn->seq + (uint32_t)conn->unacked_len, conn->send_max) >= 0);
}
#endif /* CONFIG_NET_TCP_FAST_RETRANSMIT */

/* Returns true for a partial ACK in fast recovery (RFC 6582 section 3.2,
 * step 3): the caller sends the first unacknowledged segment again.
 */
static bool tcp_ca_pkts_acked(struct tcp *conn, uint32_t acked_len)
{
	return tcp_new_reno_pkts_acked(conn, acked_len);
}

/* The congestion window of the send limits: cwnd, and 1 MSS more for each
 * duplicate ACK of limited transmit
 */
static uint32_t tcp_ca_send_cwnd(struct tcp *conn)
{
	uint32_t cwnd = conn->ca.cwnd;

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
	if (tcp_ca_limited_transmit(conn)) {
		cwnd += (uint32_t)conn->dup_ack_cnt * (uint32_t)conn_mss(conn);
	}
#endif

	return cwnd;
}
#else

static void tcp_ca_init(struct tcp *conn) { }

static void tcp_ca_timeout(struct tcp *conn) { }

static void tcp_ca_rto_sent(struct tcp *conn)
{
	ARG_UNUSED(conn);
}

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
static void tcp_ca_fast_retransmit(struct tcp *conn) { }

#ifdef CONFIG_NET_TCP_SACK_SEND
static inline void tcp_ca_sack_recovery(struct tcp *conn, uint32_t flight_size)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(flight_size);
}

static inline void tcp_ca_recovery_end(struct tcp *conn)
{
	ARG_UNUSED(conn);
}

static inline uint32_t tcp_ca_cwnd(struct tcp *conn)
{
	ARG_UNUSED(conn);

	return NET_TCP_MAX_WINDOW;
}
#endif /* CONFIG_NET_TCP_SACK_SEND */

static void tcp_ca_dup_ack(struct tcp *conn) { }

/* Without congestion avoidance there is no fast recovery state */
static bool tcp_ca_in_fast_recovery(struct tcp *conn)
{
	ARG_UNUSED(conn);

	return false;
}

static bool tcp_ca_ack_past_recover(struct tcp *conn)
{
	ARG_UNUSED(conn);

	return true;
}

/* Without a congestion window, only the send window limits the data */
static bool tcp_ca_limited_transmit(struct tcp *conn)
{
	ARG_UNUSED(conn);

	return false;
}
#endif /* CONFIG_NET_TCP_FAST_RETRANSMIT */

static bool tcp_ca_pkts_acked(struct tcp *conn, uint32_t acked_len)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(acked_len);

	return false;
}

#endif

#if defined(CONFIG_NET_TCP_KEEPALIVE)

static void tcp_send_keepalive_probe(struct k_work *work);

static void keep_alive_timer_init(struct tcp *conn)
{
	conn->keep_alive = false;
	conn->keep_idle = CONFIG_NET_TCP_KEEPIDLE_DEFAULT;
	conn->keep_intvl = CONFIG_NET_TCP_KEEPINTVL_DEFAULT;
	conn->keep_cnt = CONFIG_NET_TCP_KEEPCNT_DEFAULT;
	NET_DBG("[%p] keepalive timer init idle = %d, interval = %d, cnt = %d",
		conn, conn->keep_idle, conn->keep_intvl, conn->keep_cnt);
	k_work_init_delayable(&conn->keepalive_timer, tcp_send_keepalive_probe);
}

static void keep_alive_param_copy(struct tcp *to, struct tcp *from)
{
	to->keep_alive = from->keep_alive;
	to->keep_idle = from->keep_idle;
	to->keep_intvl = from->keep_intvl;
	to->keep_cnt = from->keep_cnt;
}

static void keep_alive_timer_restart(struct tcp *conn)
{
	if (!conn->keep_alive || conn->state != TCP_ESTABLISHED) {
		return;
	}

	conn->keep_cur = 0;
	k_work_reschedule_for_queue(&tcp_work_q, &conn->keepalive_timer,
				    K_SECONDS(conn->keep_idle));
}

static void keep_alive_timer_stop(struct tcp *conn)
{
	k_work_cancel_delayable(&conn->keepalive_timer);
}

static int set_tcp_keep_alive(struct tcp *conn, const void *value, size_t len)
{
	int keep_alive;

	if (conn == NULL || value == NULL || len != sizeof(int)) {
		return -EINVAL;
	}

	keep_alive = *(int *)value;
	if ((keep_alive < 0) || (keep_alive > 1)) {
		return -EINVAL;
	}

	conn->keep_alive = (bool)keep_alive;

	if (keep_alive) {
		keep_alive_timer_restart(conn);
	} else {
		keep_alive_timer_stop(conn);
	}

	return 0;
}

static int set_tcp_keep_idle(struct tcp *conn, const void *value, size_t len)
{
	int keep_idle;

	if (conn == NULL || value == NULL || len != sizeof(int)) {
		return -EINVAL;
	}

	keep_idle = *(int *)value;
	if (keep_idle < 1) {
		return -EINVAL;
	}

	conn->keep_idle = keep_idle;

	keep_alive_timer_restart(conn);

	return 0;
}

static int set_tcp_keep_intvl(struct tcp *conn, const void *value, size_t len)
{
	int keep_intvl;

	if (conn == NULL || value == NULL || len != sizeof(int)) {
		return -EINVAL;
	}

	keep_intvl = *(int *)value;
	if (keep_intvl < 1) {
		return -EINVAL;
	}

	conn->keep_intvl = keep_intvl;

	keep_alive_timer_restart(conn);

	return 0;
}

static int set_tcp_keep_cnt(struct tcp *conn, const void *value, size_t len)
{
	int keep_cnt;

	if (conn == NULL || value == NULL || len != sizeof(int)) {
		return -EINVAL;
	}

	keep_cnt = *(int *)value;
	if (keep_cnt < 1) {
		return -EINVAL;
	}

	conn->keep_cnt = keep_cnt;

	keep_alive_timer_restart(conn);

	return 0;
}

static int get_tcp_keep_alive(struct tcp *conn, void *value, uint32_t *len)
{
	if (conn == NULL || value == NULL || len == NULL ||
	    *len != sizeof(int)) {
		return -EINVAL;
	}

	*((int *)value) = (int)conn->keep_alive;

	return 0;
}

static int get_tcp_keep_idle(struct tcp *conn, void *value, uint32_t *len)
{
	if (conn == NULL || value == NULL || len == NULL ||
	    *len != sizeof(int)) {
		return -EINVAL;
	}

	*((int *)value) = (int)conn->keep_idle;

	return 0;
}

static int get_tcp_keep_intvl(struct tcp *conn, void *value, uint32_t *len)
{
	if (conn == NULL || value == NULL || len == NULL ||
	    *len != sizeof(int)) {
		return -EINVAL;
	}

	*((int *)value) = (int)conn->keep_intvl;

	return 0;
}

static int get_tcp_keep_cnt(struct tcp *conn, void *value, uint32_t *len)
{
	if (conn == NULL || value == NULL || len == NULL ||
	    *len != sizeof(int)) {
		return -EINVAL;
	}

	*((int *)value) = (int)conn->keep_cnt;

	return 0;
}

#else /* CONFIG_NET_TCP_KEEPALIVE */

#define keep_alive_timer_init(...)
#define keep_alive_param_copy(...)
#define keep_alive_timer_restart(...)
#define keep_alive_timer_stop(...)
#define set_tcp_keep_alive(...) (-ENOPROTOOPT)
#define set_tcp_keep_idle(...) (-ENOPROTOOPT)
#define set_tcp_keep_intvl(...) (-ENOPROTOOPT)
#define set_tcp_keep_cnt(...) (-ENOPROTOOPT)
#define get_tcp_keep_alive(...) (-ENOPROTOOPT)
#define get_tcp_keep_idle(...) (-ENOPROTOOPT)
#define get_tcp_keep_intvl(...) (-ENOPROTOOPT)
#define get_tcp_keep_cnt(...) (-ENOPROTOOPT)

#endif /* CONFIG_NET_TCP_KEEPALIVE */

static void tcp_send_queue_flush(struct tcp *conn)
{
	struct net_pkt *pkt;

	k_work_cancel_delayable(&conn->send_timer);

	while ((pkt = tcp_slist(conn, &conn->send_queue, get,
				struct net_pkt, next))) {
		tcp_pkt_unref(pkt);
	}
}

static void tcp_conn_clear_accepted(struct tcp *accepted_conn)
{
	struct tcp *conn;

	k_mutex_lock(&tcp_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER(&tcp_conns, conn, next) {
		k_mutex_lock(&conn->lock, K_FOREVER);

		/* A connection is on the list before it gets its context */
		if (conn->context != NULL &&
		    net_context_get_state(conn->context) != NET_CONTEXT_LISTENING &&
		    conn->accepted_conn == accepted_conn) {
			conn->accepted_conn = NULL;
		}

		k_mutex_unlock(&conn->lock);
	}

	k_mutex_unlock(&tcp_lock);
}

static void tcp_conn_release(struct tcp *conn)
{
	struct net_pkt *pkt;

#if defined(CONFIG_NET_TEST)
	if (conn->test_closed_cb != NULL) {
		conn->test_closed_cb(conn, conn->test_user_data);
	}
#endif

	/* Application is no longer there, unref any remaining packets on the
	 * fifo (although there shouldn't be any at this point.)
	 */
	while ((pkt = k_fifo_get(&conn->recv_data, K_NO_WAIT)) != NULL) {
		tcp_pkt_unref(pkt);
	}

	if (net_context_get_state(conn->context) == NET_CONTEXT_LISTENING) {
		/* If listening context, loop over active connections and clear
		 * any `accepted_conn` backpointer if set to current context.
		 * The context stops referring to the listener under the same
		 * lock, so that tcp_recv() cannot set such a pointer after
		 * the loop.
		 */
		k_mutex_lock(&tcp_lock, K_FOREVER);
		conn->context->tcp = NULL;
		tcp_conn_clear_accepted(conn);
		k_mutex_unlock(&tcp_lock);
	}

	k_mutex_lock(&conn->lock, K_FOREVER);

	if (net_context_get_state(conn->context) != NET_CONTEXT_LISTENING &&
	    conn->accepted_conn != NULL) {
		/* If for non-listening context `accepted_conn` pointer is still
		 * set - the connection hasn't been passed to the application yet.
		 * Therefore, need to increment back the backlog parameter here.
		 */
		tcp_backlog_inc(conn->accepted_conn);
		conn->accepted_conn = NULL;
	}

	if (conn->context->conn_handler) {
		net_conn_unregister(conn->context->conn_handler);
		conn->context->conn_handler = NULL;
	}

	/* As the TCP socket could be closed without connect being called,
	 * check if the address reference is done before releasing the address.
	 */
	if (conn->iface != NULL && conn->addr_ref_done) {
		net_if_addr_unref(conn->iface, conn->src.sa.sa_family,
				  conn->src.sa.sa_family == NET_AF_INET ?
				  (const void *)&conn->src.sin.sin_addr :
				  (const void *)&conn->src.sin6.sin6_addr,
				  NULL);
	}

	conn->context->tcp = NULL;
	conn->state = TCP_UNUSED;

	tcp_send_queue_flush(conn);

	(void)k_work_cancel_delayable(&conn->send_data_timer);
	if (conn->send_data.frags != NULL) {
		net_pkt_frag_unref(conn->send_data.frags);
	}

	if (CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT) {
		if (conn->queue_recv_data != NULL) {
			net_buf_drop(&conn->queue_recv_data);
		}
	}

	(void)k_work_cancel_delayable(&conn->timewait_timer);
	(void)k_work_cancel_delayable(&conn->fin_timer);
	(void)k_work_cancel_delayable(&conn->persist_timer);
	(void)k_work_cancel_delayable(&conn->ack_timer);
	(void)k_work_cancel_delayable(&conn->send_timer);
	(void)k_work_cancel_delayable(&conn->recv_queue_timer);
#if defined(CONFIG_NET_CONTEXT_LINGER)
	(void)k_work_cancel_delayable(&conn->linger_timer);
#endif /* CONFIG_NET_CONTEXT_LINGER */
	keep_alive_timer_stop(conn);

	k_mutex_unlock(&conn->lock);

	k_mutex_lock(&tcp_lock, K_FOREVER);
	net_context_unref(conn->context);
	conn->context = NULL;
	sys_slist_find_and_remove(&tcp_conns, &conn->next);
	k_mutex_unlock(&tcp_lock);

	k_mem_slab_free(&tcp_conns_slab, (void *)conn);
}

static void tcp_release_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	while (true) {
		k_spinlock_key_t key = k_spin_lock(&tcp_release_lock);
		sys_snode_t *node = sys_slist_get(&tcp_release_list);

		k_spin_unlock(&tcp_release_lock, key);

		if (node == NULL) {
			break;
		}

		tcp_conn_release(CONTAINER_OF(node, struct tcp, release_node));
	}
}

#if defined(CONFIG_NET_TEST)
void tcp_install_close_cb(struct net_context *ctx,
			  net_tcp_closed_cb_t cb,
			  void *user_data)
{
	NET_ASSERT(ctx->tcp != NULL);

	((struct tcp *)ctx->tcp)->test_closed_cb = cb;
	((struct tcp *)ctx->tcp)->test_user_data = user_data;
}
#endif

static int tcp_conn_unref(struct tcp *conn)
{
	int ref_count = atomic_get(&conn->ref_count);
	k_spinlock_key_t key;

	NET_DBG("[%p] ref_count=%d", conn, ref_count);

	ref_count = atomic_dec(&conn->ref_count) - 1;
	if (ref_count != 0) {
		return ref_count;
	}

	/* Release the TCP context from the TCP workqueue. This will ensure,
	 * that all pending TCP works are cancelled properly, when the context
	 * is released.
	 */
	key = k_spin_lock(&tcp_release_lock);
	sys_slist_append(&tcp_release_list, &conn->release_node);
	k_spin_unlock(&tcp_release_lock, key);

	k_work_submit_to_queue(&tcp_work_q, &tcp_release_work);

	return ref_count;
}

#if CONFIG_NET_TCP_LOG_LEVEL >= LOG_LEVEL_DBG
#define tcp_conn_close(conn, status)				\
	tcp_conn_close_debug(conn, status, __func__, __LINE__)

static int tcp_conn_close_debug(struct tcp *conn, int status,
				const char *caller, int line)
#else
static int tcp_conn_close(struct tcp *conn, int status)
#endif
{
#if CONFIG_NET_TCP_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("[%p] closed by TCP stack (%s():%d)", conn, caller, line);
#endif
	k_mutex_lock(&conn->lock, K_FOREVER);
	conn_state(conn, TCP_CLOSED);
	keep_alive_timer_stop(conn);
	k_mutex_unlock(&conn->lock);

	if (conn->in_connect) {
		if (conn->connect_cb) {
			conn->connect_cb(conn->context, status, conn->context->user_data);

			/* Make sure the connect_cb is only called once. */
			conn->connect_cb = NULL;
		}

		conn->in_connect = false;
		k_sem_give(&conn->connect_sem);
	} else if (conn->context->recv_cb) {
		conn->context->recv_cb(conn->context, NULL, NULL, NULL,
				       status, conn->recv_user_data);
	}

	k_sem_give(&conn->tx_sem);

	/* Wake up any close() blocked on SO_LINGER for this connection. */
	if (conn->context != NULL) {
		net_context_signal_linger(conn->context);
	}

	return tcp_conn_unref(conn);
}

static void tcp_send_process_no_lock(struct tcp *conn)
{
	struct net_pkt *pkt;

	while ((pkt = tcp_slist(conn, &conn->send_queue, get, struct net_pkt, next))) {
		tcp_send(pkt);
	}
}

static void tcp_send_process(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, send_timer);

	k_mutex_lock(&conn->lock, K_FOREVER);

	tcp_send_process_no_lock(conn);

	k_mutex_unlock(&conn->lock);
}

#if defined(CONFIG_NET_TCP_IPV6_ND_REACHABILITY_HINT)

static void tcp_nbr_reachability_hint(struct tcp *conn)
{
	int64_t now;
	struct net_if *iface;

	if (net_context_get_family(conn->context) != NET_AF_INET6) {
		return;
	}

	now = k_uptime_get();
	iface = net_context_get_iface(conn->context);

	/* Ensure that Neighbor Reachability hints are rate-limited (using threshold
	 * of half of reachable time).
	 */
	if ((now - conn->last_nd_hint_time) > (net_if_ipv6_get_reachable_time(iface) / 2)) {
		net_ipv6_nbr_reachability_hint(iface, &conn->dst.sin6.sin6_addr);
		conn->last_nd_hint_time = now;
	}
}

#else /* CONFIG_NET_TCP_IPV6_ND_REACHABILITY_HINT */

#define tcp_nbr_reachability_hint(...)

#endif /* CONFIG_NET_TCP_IPV6_ND_REACHABILITY_HINT */

static const char *tcp_state_to_str(enum tcp_state state, bool prefix)
{
	const char *s = NULL;
#define _(_x) case _x: do { s = #_x; goto out; } while (0)
	switch (state) {
	_(TCP_UNUSED);
	_(TCP_LISTEN);
	_(TCP_SYN_SENT);
	_(TCP_SYN_RECEIVED);
	_(TCP_ESTABLISHED);
	_(TCP_FIN_WAIT_1);
	_(TCP_FIN_WAIT_2);
	_(TCP_CLOSE_WAIT);
	_(TCP_CLOSING);
	_(TCP_LAST_ACK);
	_(TCP_TIME_WAIT);
	_(TCP_CLOSED);
	}
#undef _
	NET_ASSERT(s, "Invalid TCP state: %u", state);
out:
	return prefix ? s : (s + 4);
}

static const char *tcp_conn_state(struct tcp *conn, struct net_pkt *pkt,
				  struct tcphdr *th)
{
#define BUF_SIZE 160
	static char buf[BUF_SIZE];
	uint32_t seq = conn->isn, ack = conn->isn_peer;

	snprintk(buf, BUF_SIZE, "%s [%s Seq=%u{%u} Ack=%u{%u}]",
		 pkt ? tcp_th(pkt, th, &seq, &ack) : "",
		 tcp_state_to_str(conn->state, false),
		 conn->seq - seq, conn->seq,
		 conn->ack - ack, conn->ack);
#undef BUF_SIZE
	return buf;
}

static uint8_t *tcp_options_get(struct net_pkt *pkt, int tcp_options_len,
				uint8_t *buf, size_t buf_len)
{
	struct net_pkt_cursor backup;
	int ret;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);
	if (net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt) +
				      sizeof(struct tcphdr)) < 0) {
		net_pkt_cursor_restore(pkt, &backup);
		return NULL;
	}
	ret = net_pkt_read(pkt, buf, MIN(tcp_options_len, buf_len));
	if (ret < 0) {
		buf = NULL;
	}

	net_pkt_cursor_restore(pkt, &backup);

	return buf;
}

/* Parse the options of a received segment. The SACK blocks are stored in
 * sack when it is not NULL, otherwise SACK options are skipped.
 */
static bool tcp_options_check(struct tcp_options *recv_options, struct tcp_sack_blocks *sack,
			      struct net_pkt *pkt, ssize_t len)
{
	uint8_t options_buf[40]; /* TCP header max options size is 40 */
	bool result = len > 0 && ((len % 4) == 0) ? true : false;
	uint8_t *options = tcp_options_get(pkt, len, options_buf,
					   sizeof(options_buf));
	uint8_t opt, opt_len;

	NET_DBG("len=%zd", len);

	recv_options->mss_found = false;
	recv_options->wnd_found = false;
	recv_options->sack_perm_found = false;

	for ( ; options && len >= 1; options += opt_len, len -= opt_len) {
		opt = options[0];

		if (opt == NET_TCP_END_OPT) {
			break;
		} else if (opt == NET_TCP_NOP_OPT) {
			opt_len = 1;
			continue;
		} else {
			if (len < 2) { /* Only END and NOP can have length 1 */
				NET_ERR("Illegal option %d with length %zd",
					opt, len);
				result = false;
				break;
			}
			opt_len = options[1];
		}

		NET_DBG("opt: %hu, opt_len: %hu",
			(uint16_t)opt, (uint16_t)opt_len);

		if (opt_len < 2 || opt_len > len) {
			result = false;
			break;
		}

		switch (opt) {
		case NET_TCP_MSS_OPT:
			if (opt_len != 4) {
				result = false;
				goto end;
			}

			recv_options->mss =
				net_ntohs(UNALIGNED_GET((uint16_t *)(options + 2)));
			recv_options->mss_found = true;
			NET_DBG("MSS=%hu", recv_options->mss);
			break;
		case NET_TCP_WINDOW_SCALE_OPT:
			if (opt_len != 3) {
				result = false;
				goto end;
			}

			recv_options->wnd_shift = options[2];
			recv_options->wnd_found = true;
			break;
		case NET_TCP_SACK_PERM_OPT:
			if (opt_len != NET_TCP_SACK_PERM_SIZE) {
				result = false;
				goto end;
			}

			recv_options->sack_perm_found = true;
			break;
		case NET_TCP_SACK_OPT:
			if (sack == NULL) {
				break;
			}

			/* SACK is only advisory, so a SACK option that holds
			 * no whole number of blocks is ignored.
			 */
			if ((opt_len < (2 + NET_TCP_SACK_BLOCK_SIZE)) ||
			    (opt_len > (2 + (NET_TCP_SACK_MAX_BLOCKS * NET_TCP_SACK_BLOCK_SIZE))) ||
			    (((opt_len - 2) % NET_TCP_SACK_BLOCK_SIZE) != 0)) {
				NET_DBG("Ignoring SACK option of %u bytes", opt_len);
				break;
			}

			sack->count = (opt_len - 2) / NET_TCP_SACK_BLOCK_SIZE;
			for (uint8_t i = 0U; i < sack->count; i++) {
				const uint8_t *edges = options + 2 + (i * NET_TCP_SACK_BLOCK_SIZE);

				sack->block[i].left = sys_get_be32(edges);
				sack->block[i].right = sys_get_be32(edges + 4);
			}
			break;
		default:
			continue;
		}
	}
end:
	if (false == result) {
		NET_WARN("Invalid TCP options");
	}

	return result;
}

static bool tcp_short_window(struct tcp *conn)
{
	int32_t threshold = MIN(conn_mss(conn), conn->recv_win_max / 2);

	if (conn->recv_win > threshold) {
		return false;
	}

	return true;
}

static bool tcp_should_ack_immediately(struct tcp *conn, bool psh)
{
	uint16_t mss = conn_mss(conn);

	/* RFC 1122: ACK at least every second full-sized segment. */
	if (conn->recv_since_ack >= (uint16_t)(2U * mss)) {
		return true;
	}

	/* RFC 813: interactive/small-window heuristic, unless TCP_QUICKACK
	 * was turned off to let a reply carry the ACK.
	 */
	if (!conn->delay_psh_ack && !tcp_short_window(conn) && psh) {
		return true;
	}

	return false;
}

static bool tcp_need_window_update(struct tcp *conn)
{
	int32_t threshold = MAX(conn_mss(conn), conn->recv_win_max / 2);

	/* In case window is full again, and we didn't send a window update
	 * since the window size dropped below threshold, do it now.
	 */
	return (conn->recv_win == conn->recv_win_max &&
		conn->recv_win_sent <= threshold);
}

/**
 * @brief Update TCP receive window
 *
 * @param conn TCP network connection
 * @param delta Receive window delta
 *
 * @return 0 on success, -EINVAL
 *         if the receive window delta is out of bounds
 */
static int tcp_update_recv_wnd(struct tcp *conn, int32_t delta)
{
	int32_t new_win;
	bool short_win_before;
	bool short_win_after;

	new_win = (int32_t)conn->recv_win + delta;
	if (new_win < 0) {
		new_win = 0;
	} else if (new_win > (int32_t)conn->recv_win_max) {
		new_win = (int32_t)conn->recv_win_max;
	}

	short_win_before = tcp_short_window(conn);

	conn->recv_win = new_win;

	short_win_after = tcp_short_window(conn);

	if (((short_win_before && !short_win_after) ||
	     tcp_need_window_update(conn)) &&
	    conn->state == TCP_ESTABLISHED) {
		k_work_cancel_delayable(&conn->ack_timer);
		tcp_out(conn, ACK);
	}

	return 0;
}

static size_t tcp_check_pending_data(struct tcp *conn, struct net_pkt *pkt,
				     size_t len)
{
	size_t pending_len = 0;

	if (CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT && conn->queue_recv_data != NULL) {
		/* Some potentential cases:
		 * Note: MI = MAX_INT
		 * Packet | Queued| End off   | Gap size | Required handling
		 * Seq|Len|Seq|Len|           |          |
		 *  3 | 3 | 6 | 4 | 3+3-6=  0 | 6-3-3=0  | Append
		 *  3 | 4 | 6 | 4 | 3+4-6 = 1 | 6-3-4=-1 | Append, pull from queue
		 *  3 | 7 | 6 | 4 | 3+7-6 = 4 | 6-3-7=-4 | Drop queued data
		 *  3 | 8 | 6 | 4 | 3+8-6 = 5 | 6-3-8=-5 | Drop queued data
		 *  6 | 5 | 6 | 4 | 6+5-6 = 5 | 6-6-5=-5 | Drop queued data
		 *  6 | 4 | 6 | 4 | 6+4-6 = 4 | 6-6-4=-4 | Drop queued data / packet
		 * 10 | 2 | 6 | 4 | 10+2-6= 6 | 6-10-2=-6| Should not happen, dropping queue
		 *  7 | 4 | 6 | 4 | 7+4-6 = 5 | 6-7-4=-5 | Should not happen, dropping queue
		 * 11 | 2 | 6 | 4 | 11+2-6= 7 | 6-11-2=-7| Should not happen, dropping queue
		 *  2 | 3 | 6 | 4 | 2+3-6= MI | 6-2-3=1  | Keep queued data
		 */
		struct tcphdr *th = th_get(pkt);
		uint32_t expected_seq = th_seq(th) + len;
		uint32_t pending_seq;
		int32_t gap_size;
		uint32_t end_offset;

		pending_seq = tcp_get_seq(conn->queue_recv_data);
		end_offset = expected_seq - pending_seq;
		gap_size = (int32_t)(pending_seq - th_seq(th) - ((uint32_t)len));
		pending_len = net_buf_frags_len(conn->queue_recv_data);
		if (end_offset < pending_len) {
			if (end_offset) {
				net_pkt_remove_tail(pkt, end_offset);
				pending_len -= end_offset;
			}

			NET_DBG("[%p] Found pending data seq %u len %zd", conn,
				expected_seq, pending_len);

			net_buf_frag_add(pkt->buffer,
					 conn->queue_recv_data);
			conn->queue_recv_data = NULL;

			k_work_cancel_delayable(&conn->recv_queue_timer);
		} else {
			/* Check if the queued data is just a section of the incoming data */
			if (gap_size <= 0) {
				net_buf_drop(&conn->queue_recv_data);

				k_work_cancel_delayable(&conn->recv_queue_timer);
			}

			pending_len = 0;
		}
	}

	return pending_len;
}

static enum net_verdict tcp_data_get(struct tcp *conn, struct net_pkt *pkt, size_t *len)
{
	enum net_verdict ret = NET_DROP;

	if (conn->context->recv_cb) {
		/* If there is any out-of-order pending data, then pass it
		 * to the application here.
		 */
		*len += tcp_check_pending_data(conn, pkt, *len);

		net_pkt_cursor_init(pkt);
		net_pkt_set_overwrite(pkt, true);

		if (net_pkt_skip(pkt, net_pkt_get_len(pkt) - *len) < 0) {
			return NET_DROP;
		}

		tcp_update_recv_wnd(conn, -*len);
		if (*len > conn->recv_win_sent) {
			conn->recv_win_sent = 0;
		} else {
			conn->recv_win_sent -= *len;
		}

		/* Do not pass data to application with TCP conn
		 * locked as there could be an issue when the app tries
		 * to send the data and the conn is locked. So the recv
		 * data is placed in fifo which is flushed in tcp_in()
		 * after unlocking the conn
		 */
		k_fifo_put(&conn->recv_data, pkt);

		ret = NET_OK;
	}

	return ret;
}

static int tcp_finalize_pkt(struct net_pkt *pkt)
{
	net_pkt_cursor_init(pkt);

	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET) {
		return net_ipv4_finalize(pkt, NET_IPPROTO_TCP);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(pkt) == NET_AF_INET6) {
		return net_ipv6_finalize(pkt, NET_IPPROTO_TCP);
	}

	return -EINVAL;
}

/* Window field of an outgoing segment. A SYN or SYN-ACK carries the window
 * unscaled (RFC 7323 section 2.2). Other segments carry it right-shifted by
 * the receive shift and rounded up, so the advertised right edge never moves
 * left only because of the scale granularity (RFC 7323 section 2.4).
 */
static uint16_t tcp_adv_win(struct tcp *conn, uint8_t flags)
{
	uint32_t win;
	uint32_t edge;

	if ((flags & SYN) != 0) {
		return (uint16_t)MIN(conn->recv_win, UINT16_MAX);
	}

	if (conn->recv_win_shift == 0U) {
		return (uint16_t)MIN(conn->recv_win, UINT16_MAX);
	}

	win = DIV_ROUND_UP(conn->recv_win, 1U << conn->recv_win_shift);
	win = MIN(win, UINT16_MAX);

	if ((flags & ACK) != 0) {
		edge = conn->ack + (win << conn->recv_win_shift);
		if (net_tcp_seq_cmp(edge, conn->recv_adv_edge) > 0) {
			conn->recv_adv_edge = edge;
		}
	}

	return (uint16_t)win;
}

static int tcp_header_add(struct tcp *conn, struct net_pkt *pkt, uint8_t flags,
			  uint32_t seq)
{
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct tcphdr);
	struct tcphdr *th;

	th = (struct tcphdr *)net_pkt_get_data(pkt, &tcp_access);
	if (!th) {
		return -ENOBUFS;
	}

	memset(th, 0, sizeof(struct tcphdr));

	UNALIGNED_PUT(conn->src.sin.sin_port, UNALIGNED_MEMBER_ADDR(th, th_sport));
	UNALIGNED_PUT(conn->dst.sin.sin_port, UNALIGNED_MEMBER_ADDR(th, th_dport));
	th->th_off = 5 + (tcp_send_options_len(conn) / 4U);

	UNALIGNED_PUT(flags, &th->th_flags);
	UNALIGNED_PUT(net_htons(tcp_adv_win(conn, flags)), UNALIGNED_MEMBER_ADDR(th, th_win));
	UNALIGNED_PUT(net_htonl(seq), UNALIGNED_MEMBER_ADDR(th, th_seq));

	if (ACK & flags) {
		UNALIGNED_PUT(net_htonl(conn->ack), UNALIGNED_MEMBER_ADDR(th, th_ack));
	}

	return net_pkt_set_data(pkt, &tcp_access);
}

static int ip_header_add(struct tcp *conn, struct net_pkt *pkt)
{
	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET) {
		return net_context_create_ipv4_new(conn->context, pkt,
						&conn->src.sin.sin_addr,
						&conn->dst.sin.sin_addr);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(pkt) == NET_AF_INET6) {
		net_pkt_set_ipv6_iface_bound(pkt, net_context_is_bound_to_iface(conn->context));
		return net_context_create_ipv6_new(conn->context, pkt,
						&conn->src.sin6.sin6_addr,
						&conn->dst.sin6.sin6_addr);
	}

	return -EINVAL;
}

static int set_tcp_nodelay(struct tcp *conn, const void *value, uint32_t len)
{
	int no_delay_int;

	if (len != sizeof(int)) {
		return -EINVAL;
	}

	no_delay_int = *(int *)value;

	if ((no_delay_int < 0) || (no_delay_int > 1)) {
		return -EINVAL;
	}

	conn->tcp_nodelay = (bool)no_delay_int;

	return 0;
}

static int get_tcp_nodelay(struct tcp *conn, void *value, uint32_t *len)
{
	int no_delay_int = (int)conn->tcp_nodelay;

	*((int *)value) = no_delay_int;

	if (len) {
		*len = sizeof(int);
	}
	return 0;
}

static int set_tcp_quickack(struct tcp *conn, const void *value, uint32_t len)
{
	int quickack;

	if (len != sizeof(int)) {
		return -EINVAL;
	}

	quickack = *(int *)value;

	if ((quickack < 0) || (quickack > 1)) {
		return -EINVAL;
	}

	conn->delay_psh_ack = (quickack == 0);

	/* Like Linux, turning the option on sends a delayed ACK at once */
	if (quickack == 1 && k_work_delayable_is_pending(&conn->ack_timer)) {
		tcp_out(conn, ACK);
	}

	return 0;
}

static int get_tcp_quickack(struct tcp *conn, void *value, uint32_t *len)
{
	*((int *)value) = conn->delay_psh_ack ? 0 : 1;

	if (len) {
		*len = sizeof(int);
	}

	return 0;
}

static int net_tcp_set_mss_opt(struct tcp *conn, struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_DEFINE(mss_opt_access, struct tcp_mss_option);
	struct tcp_mss_option *mss;
	uint32_t recv_mss;

	mss = net_pkt_get_data(pkt, &mss_opt_access);
	if (!mss) {
		return -ENOBUFS;
	}

	recv_mss = net_tcp_get_supported_mss(conn);
	recv_mss |= (NET_TCP_MSS_OPT << 24) | (NET_TCP_MSS_SIZE << 16);

	UNALIGNED_PUT(net_htonl(recv_mss), (uint32_t *)mss);

	return net_pkt_set_data(pkt, &mss_opt_access);
}

/*
 * Bytes of TCP options this packet will carry. Used both to size the header
 * and to keep the payload within the MSS.
 */
static uint8_t tcp_send_options_len(struct tcp *conn)
{
	uint8_t len = 0;

	if (conn->send_options.mss_found) {
		len += NET_TCP_MSS_SIZE + 2;
	}

	if (conn->send_options.wnd_found) {
		len += NET_TCP_NOP_SIZE + NET_TCP_WINDOW_SCALE_SIZE;
	}

	if (conn->send_options.sack_perm_found) {
		len += 2 + NET_TCP_SACK_PERM_SIZE;
	} else {
		uint32_t left, right;

		if (tcp_sack_block(conn, &left, &right)) {
			len += 2 + 2 + NET_TCP_SACK_BLOCK_SIZE;
		}
	}

	return len;
}

struct tcp_sack_option {
	uint8_t nop[2];
	uint8_t kind;
	uint8_t len;
	uint32_t left;
	uint32_t right;
} __packed;

static int net_tcp_set_sack_opt(struct tcp *conn, struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_DEFINE(sack_access, struct tcp_sack_option);
	struct tcp_sack_option *opt;
	uint32_t left, right;

	if (!tcp_sack_block(conn, &left, &right)) {
		return 0;
	}

	opt = net_pkt_get_data(pkt, &sack_access);
	if (!opt) {
		return -ENOBUFS;
	}

	opt->nop[0] = NET_TCP_NOP_OPT;
	opt->nop[1] = NET_TCP_NOP_OPT;
	opt->kind = NET_TCP_SACK_OPT;
	opt->len = 2 + NET_TCP_SACK_BLOCK_SIZE;
	UNALIGNED_PUT(net_htonl(left), UNALIGNED_MEMBER_ADDR(opt, left));
	UNALIGNED_PUT(net_htonl(right), UNALIGNED_MEMBER_ADDR(opt, right));

	return net_pkt_set_data(pkt, &sack_access);
}

struct tcp_sack_perm_option {
	uint8_t nop[2];
	uint8_t kind;
	uint8_t len;
} __packed;

static int net_tcp_set_sack_perm_opt(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_DEFINE(sack_opt_access, struct tcp_sack_perm_option);
	struct tcp_sack_perm_option *opt;

	opt = net_pkt_get_data(pkt, &sack_opt_access);
	if (!opt) {
		return -ENOBUFS;
	}

	/* Two NOPs keep the option list aligned to a 4 byte word. */
	opt->nop[0] = NET_TCP_NOP_OPT;
	opt->nop[1] = NET_TCP_NOP_OPT;
	opt->kind = NET_TCP_SACK_PERM_OPT;
	opt->len = NET_TCP_SACK_PERM_SIZE;

	return net_pkt_set_data(pkt, &sack_opt_access);
}

struct tcp_wnd_scale_option {
	uint8_t nop;
	uint8_t kind;
	uint8_t len;
	uint8_t shift;
} __packed;

static int net_tcp_set_wnd_scale_opt(struct tcp *conn, struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_DEFINE(wnd_scale_access, struct tcp_wnd_scale_option);
	struct tcp_wnd_scale_option *opt;

	opt = net_pkt_get_data(pkt, &wnd_scale_access);
	if (opt == NULL) {
		return -ENOBUFS;
	}

	/* The NOP keeps the option list aligned to a 4 byte word. */
	opt->nop = NET_TCP_NOP_OPT;
	opt->kind = NET_TCP_WINDOW_SCALE_OPT;
	opt->len = NET_TCP_WINDOW_SCALE_SIZE;
	opt->shift = conn->recv_win_shift;

	return net_pkt_set_data(pkt, &wnd_scale_access);
}

static bool is_destination_local(struct net_pkt *pkt)
{
	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET) {
		if (net_ipv4_is_addr_loopback_raw(NET_IPV4_HDR(pkt)->dst) ||
		    net_ipv4_is_my_addr_raw(NET_IPV4_HDR(pkt)->dst)) {
			return true;
		}
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(pkt) == NET_AF_INET6) {
		if (net_ipv6_is_addr_loopback_raw(NET_IPV6_HDR(pkt)->dst) ||
		    net_ipv6_is_my_addr_raw(NET_IPV6_HDR(pkt)->dst)) {
			return true;
		}
	}

	return false;
}

void net_tcp_reply_rst(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access_rst, struct tcphdr);
	struct tcphdr *th_pkt = th_get(pkt);
	struct tcphdr *th_rst;
	struct net_pkt *rst;
	int ret;

	if (th_pkt == NULL || (th_flags(th_pkt) & RST)) {
		/* Don't reply to a RST segment. */
		return;
	}

	rst = tcp_pkt_alloc_no_conn(pkt->iface, pkt->family,
				    sizeof(struct tcphdr));
	if (rst == NULL) {
		return;
	}

	/* IP header */
	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET) {
		struct net_in_addr src, dst;

		net_ipv4_addr_copy_raw(src.s4_addr, NET_IPV4_HDR(pkt)->src);
		net_ipv4_addr_copy_raw(dst.s4_addr, NET_IPV4_HDR(pkt)->dst);

		ret = net_ipv4_create(rst, &dst, &src);
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(pkt) == NET_AF_INET6) {
		struct net_in6_addr src, dst;

		net_ipv6_addr_copy_raw(src.s6_addr, NET_IPV6_HDR(pkt)->src);
		net_ipv6_addr_copy_raw(dst.s6_addr, NET_IPV6_HDR(pkt)->dst);

		ret =  net_ipv6_create(rst, &dst, &src);
	} else {
		ret = -EINVAL;
	}

	if (ret < 0) {
		goto err;
	}

	/* TCP header */
	th_rst = (struct tcphdr *)net_pkt_get_data(rst, &tcp_access_rst);
	if (th_rst == NULL) {
		goto err;
	}

	memset(th_rst, 0, sizeof(struct tcphdr));

	UNALIGNED_PUT(th_pkt->th_dport, UNALIGNED_MEMBER_ADDR(th_rst, th_sport));
	UNALIGNED_PUT(th_pkt->th_sport, UNALIGNED_MEMBER_ADDR(th_rst, th_dport));
	th_rst->th_off = 5;

	if (th_flags(th_pkt) & ACK) {
		UNALIGNED_PUT(RST, &th_rst->th_flags);
		UNALIGNED_PUT(th_pkt->th_ack, UNALIGNED_MEMBER_ADDR(th_rst, th_seq));
	} else {
		uint32_t ack = net_ntohl(th_pkt->th_seq) +
			tcp_data_len(pkt, th_pkt);

		if (th_flags(th_pkt) & SYN) {
			ack++;
		}

		if (th_flags(th_pkt) & FIN) {
			ack++;
		}

		UNALIGNED_PUT(RST | ACK, &th_rst->th_flags);
		UNALIGNED_PUT(net_htonl(ack), UNALIGNED_MEMBER_ADDR(th_rst, th_ack));
	}

	ret = net_pkt_set_data(rst, &tcp_access_rst);
	if (ret < 0) {
		goto err;
	}

	ret = tcp_finalize_pkt(rst);
	if (ret < 0) {
		goto err;
	}

	NET_DBG("%s", tcp_th(rst, th_get(rst), NULL, NULL));

	tcp_send(rst);

	return;

err:
	tcp_pkt_unref(rst);
}

#if defined(CONFIG_NET_TCP_TX_SEGMENT_VIEWS)
/* A segment from views has a buffer for its IP and TCP headers, and may get
 * one more for the link layer header.
 */
#define TCP_TX_VIEW_HDR_FRAGS 2U

/* Views of len bytes of the send queue from pos, or NULL to copy them */
static struct net_buf *tcp_payload_views(struct tcp *conn, size_t pos, size_t len)
{
	uint8_t if_frags = net_if_get_tx_sg_frags(conn->iface);
	size_t max_views;

	if (if_frags <= TCP_TX_VIEW_HDR_FRAGS) {
		return NULL;
	}

	/* Each view has to carry the minimum length on average */
	max_views = MIN((size_t)if_frags - TCP_TX_VIEW_HDR_FRAGS,
			len / CONFIG_NET_TCP_TX_SEGMENT_VIEW_MIN_LEN);
	if (max_views == 0U) {
		return NULL;
	}

	return net_pkt_get_view(&conn->send_data, pos, len, max_views);
}
#else
static struct net_buf *tcp_payload_views(struct tcp *conn, size_t pos, size_t len)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(pos);
	ARG_UNUSED(len);

	return NULL;
}
#endif /* CONFIG_NET_TCP_TX_SEGMENT_VIEWS */

#if defined(CONFIG_NET_TCP_GSO)
/* Copy len bytes of the send queue from pos into the empty buffers from buf
 * on, which have room for exactly len bytes.
 */
static int tcp_copy_to_bufs(struct tcp *conn, size_t pos, struct net_buf *buf, size_t len)
{
	struct net_pkt *from = &conn->send_data;
	int ret;

	net_pkt_cursor_init(from);
	net_pkt_set_overwrite(from, true);

	ret = net_pkt_skip(from, pos);
	if (ret < 0) {
		return ret;
	}

	for (; buf != NULL && len > 0U; buf = buf->frags) {
		size_t room = net_buf_tailroom(buf);
		size_t chunk = MIN(room, len);

		ret = net_pkt_read(from, net_buf_add(buf, chunk), chunk);
		if (ret < 0) {
			return ret;
		}

		len -= chunk;
	}

	return (len == 0U) ? 0 : -ENOBUFS;
}

/* Append the payload of a block, at most len bytes of the send queue from
 * pos, as one buffer chain per segment of gso_size bytes: views when the
 * segment can be sent from views, a copy otherwise. Every segment then starts
 * and ends on a buffer boundary, so the segmenter moves its buffers instead
 * of copying them.
 *
 * No segment waits for buffers. The block ends before the first segment for
 * which none are free.
 *
 * Returns the number of payload bytes appended, or a negative errno if not
 * even the first segment could be.
 */
static int tcp_block_payload(struct tcp *conn, struct net_pkt *pkt, size_t pos, size_t len,
			     size_t gso_size)
{
	size_t hdr_len = net_pkt_get_len(pkt);
	struct net_buf *spare = NULL;
	size_t done = 0U;
	int ret = 0;

	/* Header buffers left unused would sit between the headers and the
	 * payload of the first segment.
	 */
	if (pkt->buffer->frags != NULL) {
		net_pkt_trim_buffer(pkt);
	}

	while (done < len) {
		size_t seg_len = MIN(gso_size, len - done);
		struct net_buf *last;
		struct net_buf *views;

		/* Splitting the block in software takes a buffer for the
		 * headers of every segment. One is kept free while the block
		 * is built, so that the split does not wait for a buffer that
		 * only the block itself would give back.
		 */
		if (done > 0U && spare == NULL) {
			spare = net_pkt_get_frag(pkt, hdr_len, K_NO_WAIT);
			if (spare == NULL) {
				break;
			}
		}

		views = tcp_payload_views(conn, pos + done, seg_len);
		if (views != NULL) {
			net_pkt_append_buffer(pkt, views);
			done += seg_len;
			continue;
		}

		last = net_buf_frag_last(pkt->buffer);

		ret = net_pkt_alloc_buffer_exact(pkt, seg_len, K_NO_WAIT);
		if (ret < 0) {
			break;
		}

		ret = tcp_copy_to_bufs(conn, pos + done, last->frags, seg_len);
		if (ret < 0) {
			done = 0U;
			break;
		}

		done += seg_len;
	}

	if (spare != NULL) {
		net_buf_unref(spare);
	}

	if (done == 0U) {
		return (ret < 0) ? ret : -ENOBUFS;
	}

	return (int)done;
}
#else
static int tcp_block_payload(struct tcp *conn, struct net_pkt *pkt, size_t pos, size_t len,
			     size_t gso_size)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(pkt);
	ARG_UNUSED(pos);
	ARG_UNUSED(len);
	ARG_UNUSED(gso_size);

	return -ENOTSUP;
}
#endif /* CONFIG_NET_TCP_GSO */

/* Send a segment, or with a gso_size a block of segments of gso_size payload
 * bytes each. A block can end up shorter than data_len, or as a single
 * segment, when buffers run short. The payload bytes put in the packet are
 * stored in sent_len unless it is NULL.
 *
 * Returns -EAGAIN if not even the first segment of a block found its buffers
 * free. Nothing is sent then.
 */
static int tcp_out_block(struct tcp *conn, uint8_t flags, size_t data_len, uint32_t seq,
			 size_t gso_size, size_t *sent_len)
{
	struct net_buf *views = NULL;
	struct net_pkt *pkt;
	int ret = 0;

	/* The payload is sent from views into the send queue when it can be.
	 * The queued data is dropped only when the peer acknowledges it, and
	 * each view keeps its part allocated until the segment is sent. A
	 * block gets its payload segment by segment below.
	 */
	if (gso_size == 0U) {
		views = tcp_payload_views(conn, (size_t)(seq - conn->seq), data_len);
	}

	/* The allocation adds the IP and TCP header estimate on top of the
	 * requested length, so the headers written below and a copied
	 * payload share the same buffer. The whole segment ends up in a
	 * single net_buf when it fits in one buffer, larger segments span
	 * multiple fragments.
	 */
	pkt = tcp_pkt_alloc(conn, (views != NULL || gso_size != 0U) ? 0U : data_len);
	if (pkt == NULL) {
		ret = -ENOBUFS;
		goto out;
	}

	ret = ip_header_add(conn, pkt);
	if (ret < 0) {
		tcp_pkt_unref(pkt);
		goto out;
	}

	ret = tcp_header_add(conn, pkt, flags, seq);
	if (ret < 0) {
		tcp_pkt_unref(pkt);
		goto out;
	}

	if (conn->send_options.mss_found) {
		ret = net_tcp_set_mss_opt(conn, pkt);
		if (ret < 0) {
			tcp_pkt_unref(pkt);
			goto out;
		}
	}

	if (conn->send_options.sack_perm_found) {
		ret = net_tcp_set_sack_perm_opt(pkt);
		if (ret < 0) {
			tcp_pkt_unref(pkt);
			goto out;
		}
	} else {
		ret = net_tcp_set_sack_opt(conn, pkt);
		if (ret < 0) {
			tcp_pkt_unref(pkt);
			goto out;
		}
	}

	if (conn->send_options.wnd_found) {
		ret = net_tcp_set_wnd_scale_opt(conn, pkt);
		if (ret < 0) {
			tcp_pkt_unref(pkt);
			goto out;
		}
	}

	if (gso_size != 0U) {
		ret = tcp_block_payload(conn, pkt, (size_t)(seq - conn->seq), data_len, gso_size);
		if (ret < 0) {
			tcp_pkt_unref(pkt);
			ret = -EAGAIN;
			goto out;
		}

		data_len = (size_t)ret;

		/* A block cut down to one segment is sent as one */
		if (data_len > gso_size) {
			net_pkt_set_gso(pkt, (net_pkt_family(pkt) == NET_AF_INET6) ?
					     NET_GSO_TCPV6 : NET_GSO_TCPV4, (uint16_t)gso_size);
		}
	} else if (views != NULL) {
		/* The headers are complete, so nothing below writes past them
		 * into the views. Header buffers left unused are dropped first.
		 */
		if (pkt->buffer->frags != NULL) {
			net_pkt_trim_buffer(pkt);
		}

		net_pkt_append_buffer(pkt, views);
		views = NULL;
	} else if (data_len > 0) {
		/* Copy the payload right after the headers, without
		 * consuming the send queue.
		 */
		ret = tcp_pkt_peek(pkt, &conn->send_data, (size_t)(seq - conn->seq), data_len);
		if (ret < 0) {
			tcp_pkt_unref(pkt);
			ret = -ENOBUFS;
			goto out;
		}
	}

	ret = tcp_finalize_pkt(pkt);
	if (ret < 0) {
		tcp_pkt_unref(pkt);
		goto out;
	}

	if (sent_len != NULL) {
		*sent_len = data_len;
	}

	if (tcp_send_cb) {
		ret = tcp_send_cb(pkt);
		goto out;
	}

	if (flags & ACK) {
		conn->recv_win_sent = conn->recv_win;
		conn->recv_since_ack = 0;
		/* This segment ACKs all the data received so far, so a
		 * delayed ACK still pending would only repeat it.
		 */
		k_work_cancel_delayable(&conn->ack_timer);
	}

	if (is_destination_local(pkt)) {
		/* If the destination is local, we have to let the current
		 * thread to finish with any state-machine changes before
		 * sending the packet, or it might lead to state inconsistencies
		 */
		sys_slist_append(&conn->send_queue, &pkt->next);
		k_work_schedule_for_queue(&tcp_work_q,
					  &conn->send_timer, K_NO_WAIT);
	} else {
		tcp_send(pkt);
	}
out:
	if (views != NULL) {
		net_pkt_frag_unref(views);
	}

	return ret;
}

static int tcp_out_ext(struct tcp *conn, uint8_t flags, size_t data_len, uint32_t seq)
{
	return tcp_out_block(conn, flags, data_len, seq, 0U, NULL);
}

static void tcp_out(struct tcp *conn, uint8_t flags)
{
	(void)tcp_out_ext(conn, flags, 0 /* no data */, conn->seq + conn->unacked_len);
}

/* Send a SYN or SYN-ACK. The handshake options go on every one of them,
 * retransmissions included, as the peer may only receive a retransmitted one.
 */
static int tcp_out_syn(struct tcp *conn, uint8_t flags, uint32_t seq)
{
	int ret;

	conn->send_options.mss_found = true;
	if ((flags & ACK) != 0) {
		conn->send_options.sack_perm_found = conn->sack_perm;
		conn->send_options.wnd_found = conn->win_scale;
	} else {
		conn->send_options.sack_perm_found = tcp_sack_supported();
		conn->send_options.wnd_found = IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE);
	}

	ret = tcp_out_ext(conn, flags, 0, seq);

	conn->send_options.mss_found = false;
	conn->send_options.sack_perm_found = false;
	conn->send_options.wnd_found = false;

	return ret;
}

/* Smallest shift count that fits the window in the 16 bit window field.
 * tcp_adv_win() rounds the scaled window up, so the rounded value has to fit.
 */
static uint8_t tcp_win_shift(uint32_t win)
{
	uint8_t shift = 0U;

	while (shift < NET_TCP_MAX_WINDOW_SHIFT &&
	       DIV_ROUND_UP(win, 1U << shift) > UINT16_MAX) {
		shift++;
	}

	return shift;
}

/* Decide on window scaling once the peer's SYN or SYN-ACK has arrived. Both
 * SYN segments must carry the option to enable scaling in either direction
 * (RFC 7323 section 2.2), otherwise both shift counts are zero and the
 * receive window has to fit the 16 bit field. recv_win_shift holds the shift
 * count of our own SYN or SYN-ACK.
 */
static void tcp_win_scale_negotiate(struct tcp *conn)
{
	conn->win_scale = IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE) && conn->recv_options.wnd_found;

	if (!conn->win_scale) {
		conn->send_win_shift = 0U;
		conn->recv_win_shift = 0U;
		conn->recv_win_max = MIN(conn->recv_win_max, UINT16_MAX);
		conn->recv_win = MIN(conn->recv_win, conn->recv_win_max);
		return;
	}

	if (conn->recv_options.wnd_shift > NET_TCP_MAX_WINDOW_SHIFT) {
		NET_DBG("[%p] Window scale shift %u above %u, using %u", conn,
			conn->recv_options.wnd_shift, NET_TCP_MAX_WINDOW_SHIFT,
			NET_TCP_MAX_WINDOW_SHIFT);
		conn->send_win_shift = NET_TCP_MAX_WINDOW_SHIFT;
	} else {
		conn->send_win_shift = conn->recv_options.wnd_shift;
	}

	/* The window of our SYN or SYN-ACK was not scaled */
	conn->recv_adv_edge = conn->ack + MIN(conn->recv_win, UINT16_MAX);
}

static int tcp_pkt_pull(struct net_pkt *pkt, size_t len, size_t total)
{
	int ret = 0;

	if (len > total) {
		ret = -EINVAL;
		goto out;
	}

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	net_pkt_pull(pkt, len);
	net_pkt_trim_buffer(pkt);
 out:
	return ret;
}

static int tcp_pkt_trim_data(struct tcp *conn, struct net_pkt *pkt, size_t data_len,
			     size_t trim_len)
{
	struct net_pkt *new_pkt = NULL;
	int total = net_pkt_get_len(pkt);
	int ret = 0;
	struct tcphdr *th = NULL;
	size_t hdrlen;

	if ((data_len > total) || (trim_len > data_len)) {
		ret = -EINVAL;
		goto out;
	}

	hdrlen = total - data_len;

	/* First allocate a new pkt with header room only - 4B reserved room */
	new_pkt = tcp_pkt_alloc(conn, 4);
	if (new_pkt == NULL) {
		ret = -ENOBUFS;
		goto out;
	}

	/* Then, copy the header part */
	net_pkt_cursor_init(pkt);
	ret = net_pkt_copy(new_pkt, pkt, hdrlen);
	if (ret < 0) {
		goto out;
	}

	/* Last, append the valid data part to the new_pkt */
	ret = tcp_pkt_pull(pkt, hdrlen + trim_len, total);
	if (ret < 0) {
		goto out;
	}
	net_pkt_append_buffer(new_pkt, pkt->buffer);

	/* After trim, re-link the data to the 'pkt' */
	pkt->buffer = new_pkt->buffer;
	new_pkt->buffer = NULL;

	net_pkt_cursor_init(pkt);

	/* Adjust TCP seqnum */
	th = th_get(pkt);
	UNALIGNED_PUT(net_htonl(th_seq(th) + trim_len), UNALIGNED_MEMBER_ADDR(th, th_seq));

out:
	if (new_pkt != NULL) {
		net_pkt_unref(new_pkt);
	}
	return ret;
}

/* Copy len bytes of data from the "from" packet at offset pos to the current
 * cursor position of the "to" packet, without consuming the copied data.
 */
static int tcp_pkt_peek(struct net_pkt *to, struct net_pkt *from, size_t pos,
			size_t len)
{
	net_pkt_cursor_init(from);

	if (pos) {
		int ret;
		net_pkt_set_overwrite(from, true);

		ret = net_pkt_skip(from, pos);
		if (ret < 0) {
			return ret;
		}
	}

	return net_pkt_copy(to, from, len);
}

static int tcp_pkt_append(struct net_pkt *pkt, const uint8_t *data, size_t len)
{
	size_t alloc_len = len;
	struct net_buf *buf = NULL;
	int ret = 0;

	if (pkt->buffer) {
		buf = net_buf_frag_last(pkt->buffer);

		if (len > net_buf_tailroom(buf)) {
			alloc_len -= net_buf_tailroom(buf);
		} else {
			alloc_len = 0;
		}
	}

	if (alloc_len > 0) {
		ret = net_pkt_alloc_buffer_raw(pkt, alloc_len,
					       TCP_PKT_ALLOC_TIMEOUT);
		if (ret < 0) {
			return -ENOBUFS;
		}
	}

	if (buf == NULL) {
		buf = pkt->buffer;
	}

	while (buf != NULL && len > 0) {
		size_t write_len = MIN(len, net_buf_tailroom(buf));

		net_buf_add_mem(buf, data, write_len);

		data += write_len;
		len -= write_len;
		buf = buf->frags;
	}

	NET_ASSERT(len == 0, "Not all bytes written");

	return ret;
}

static bool tcp_window_full(struct tcp *conn)
{
	bool window_full = (conn->send_data_total >= conn->send_win);

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	window_full = window_full || (conn->send_data_total >= tcp_ca_send_cwnd(conn));
#endif

	if (window_full) {
		NET_DBG("[%p] TX window_full", conn);
	}

	return window_full;
}

static int tcp_unsent_len(struct tcp *conn)
{
	int unsent_len;
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	uint32_t cwnd = tcp_ca_send_cwnd(conn);
#endif

	if (conn->unacked_len > conn->send_data_total) {
		NET_ERR("total=%zu, unacked_len=%d",
			conn->send_data_total, conn->unacked_len);
		unsent_len = -ERANGE;
		goto out;
	}

	unsent_len = conn->send_data_total - conn->unacked_len;
	if (conn->unacked_len >= conn->send_win) {
		unsent_len = 0;
	} else {
		unsent_len = MIN(unsent_len, conn->send_win - conn->unacked_len);

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
		if (conn->unacked_len >= cwnd) {
			unsent_len = 0;
		} else {
			unsent_len = MIN(unsent_len, cwnd - conn->unacked_len);
		}
#endif
	}
 out:
	return unsent_len;
}

/* A helper function to reduce code repeat. It should already be protected by mutex
 * and the 'conn' parameter is not NULL.
 */
static void tcp_setup_retransmission(struct tcp *conn)
{
	conn->send_data_retries = 0;
	k_work_reschedule_for_queue(&tcp_work_q, &conn->send_data_timer,
				    K_MSEC(tcp_cur_rto_ms(conn)));
}

/* Largest payload of a segment, after the options */
static int tcp_send_seg_max(struct tcp *conn)
{
	return (int)conn_mss(conn) - (int)tcp_send_options_len(conn);
}

/* Send *len bytes of the send queue from seq on, which must be at or after
 * conn->seq, as one segment or, with a gso_size, as a block of segments of
 * gso_size bytes. Data from send_max on is new, data below it was sent before.
 * A block can send less when buffers run short; *len is then set to what was
 * sent.
 */
static int tcp_send_block(struct tcp *conn, uint32_t seq, size_t *len, size_t gso_size)
{
	bool new_data = net_tcp_seq_cmp(seq, conn->send_max) >= 0;
	uint32_t end_seq;
	size_t segs;
	int ret;

	ret = tcp_out_block(conn, PSH | ACK, *len, seq, gso_size, len);
	if (ret == -EAGAIN) {
		/* The payload of a single segment shares the buffers of its
		 * headers, the first segment of a block takes buffers of its
		 * own. So a single segment can still fit, and it waits for
		 * buffers where the block did not.
		 */
		*len = MIN(*len, gso_size);
		gso_size = 0U;
		ret = tcp_out_block(conn, PSH | ACK, *len, seq, 0U, len);
	}

	if (ret < 0) {
		if (ret == -ENOBUFS) {
			NET_ERR("[%p] packet allocation failed, len=%zu", conn, *len);
		}

		return ret;
	}

	end_seq = seq + (uint32_t)*len;
	segs = (gso_size != 0U) ? DIV_ROUND_UP(*len, gso_size) : 1U;

	/* Time one segment of new data at a time. Data below send_max
	 * was sent before, so it is never timed (Karn's algorithm). In loss
	 * recovery the ACK of new data also covers retransmitted data. Of a
	 * block, the first segment is timed: the later ones wait behind it.
	 */
	if (new_data && !tcp_sack_in_recovery(conn)) {
		tcp_rtt_start(conn, seq + (uint32_t)((gso_size != 0U) ? gso_size : *len));
	}
	if (net_tcp_seq_cmp(end_seq, conn->send_max) > 0) {
		conn->send_max = end_seq;
	}

	if (new_data) {
		net_stats_update_tcp_sent(conn->iface, *len);

		while (segs-- > 0U) {
			net_stats_update_tcp_seg_sent(conn->iface);
		}
	} else {
		net_stats_update_tcp_resent(conn->iface, *len);
		net_stats_update_tcp_seg_rexmit(conn->iface);
	}

	return 0;
}

#if defined(CONFIG_NET_TCP_GSO)
/* Most segments in a block split in software. Splitting takes a TX packet
 * for every segment while the block holds one of its own.
 */
#define TCP_GSO_SW_MAX_SEGMENTS MIN(CONFIG_NET_TCP_GSO_MAX_SEGMENTS, CONFIG_NET_PKT_TX_COUNT - 1)

/* Largest block of new data, a whole number of segments of seg_max bytes */
static int tcp_send_block_max(struct tcp *conn, int seg_max)
{
	enum net_gso_type type = (net_context_get_family(conn->context) == NET_AF_INET6) ?
					 NET_GSO_TCPV6 : NET_GSO_TCPV4;
	size_t hdr_len = ((type == NET_GSO_TCPV6) ? NET_IPV6TCPH_LEN : NET_IPV4TCPH_LEN) +
			 tcp_send_options_len(conn);
	size_t max_len;

	if (seg_max <= 0 || conn->iface == NULL) {
		return seg_max;
	}

	if (tcp_is_6lo_iface(conn->iface, net_context_get_family(conn->context))) {
		return seg_max;
	}

	if ((net_if_get_gso_types(conn->iface) & BIT(type)) != 0U) {
		uint32_t dev_max = net_if_get_gso_max_size(conn->iface);

		max_len = (size_t)net_if_get_gso_max_segs(conn->iface) * (size_t)seg_max;
		max_len = MIN(max_len, (dev_max > hdr_len) ? (size_t)dev_max - hdr_len : 0U);
	} else {
		max_len = (size_t)TCP_GSO_SW_MAX_SEGMENTS * (size_t)seg_max;
	}

	/* The IP length fields are 16 bits */
	max_len = MIN(max_len, (size_t)UINT16_MAX - hdr_len);
	max_len -= max_len % (size_t)seg_max;

	return MAX((int)max_len, seg_max);
}
#else
static int tcp_send_block_max(struct tcp *conn, int seg_max)
{
	ARG_UNUSED(conn);

	return seg_max;
}
#endif /* CONFIG_NET_TCP_GSO */

/* Send at most max_len bytes after the unacknowledged data. Data sent before
 * goes out one segment at a time, new data may go out as a block of several.
 */
static int tcp_send_data_max(struct tcp *conn, int max_len)
{
	int seg_max = tcp_send_seg_max(conn);
	uint32_t seq = conn->seq + (uint32_t)conn->unacked_len;
	int blk_max = seg_max;
	size_t sent;
	int ret = 0;
	int len;

	len = tcp_unsent_len(conn);

	if (len > seg_max && net_tcp_seq_cmp(seq, conn->send_max) >= 0) {
		blk_max = tcp_send_block_max(conn, seg_max);
	}

	len = MIN(len, blk_max);
	len = MIN(len, max_len);
	if (len < 0) {
		ret = len;
		goto out;
	}

	/* Nagle's algorithm holds back a last segment shorter than the
	 * maximum while data is unacknowledged, as tcp_send_queued_data()
	 * does between separate segments. The segments of a block before it
	 * leave data unacknowledged.
	 */
	if (len > seg_max && !conn->tcp_nodelay) {
		len -= len % seg_max;
	}
	if (len == 0) {
		NET_DBG("[%p] no data to send", conn);
		ret = -ENODATA;
		goto out;
	}

	sent = (size_t)len;
	ret = tcp_send_block(conn, seq, &sent, (len > seg_max) ? (size_t)seg_max : 0U);
	if (ret == 0) {
		conn->unacked_len += (int)sent;
	}

	conn_send_data_dump(conn);

 out:
	return ret;
}

static int tcp_send_data(struct tcp *conn)
{
	return tcp_send_data_max(conn, INT_MAX);
}

/* Send the first unacknowledged segment again. It resends the start of the
 * unacknowledged data only: data not sent yet would move send_max beyond the
 * restored unacked_len. The ACK of a resent segment gives no RTT sample
 * (Karn).
 */
static void tcp_resend_first_unacked(struct tcp *conn)
{
	int temp_unacked_len = conn->unacked_len;

	conn->unacked_len = 0;

	(void)tcp_send_data_max(conn, temp_unacked_len);
	tcp_rtt_cancel(conn);

	/* Restore the current transmission */
	conn->unacked_len = temp_unacked_len;
}

#ifdef CONFIG_NET_TCP_SACK_SEND

/* Loss recovery sends one segment at a time */
static int tcp_send_segment(struct tcp *conn, uint32_t seq, size_t len)
{
	return tcp_send_block(conn, seq, &len, 0U);
}

static bool tcp_sack_in_recovery(struct tcp *conn)
{
	return conn->sack_recovery;
}

/* Largest segment for loss recovery, at least one byte */
static uint32_t tcp_sack_seg_max(struct tcp *conn)
{
	int seg_max = tcp_send_seg_max(conn);

	return (seg_max > 0) ? (uint32_t)seg_max : 1U;
}

/* Start of the hole below the scoreboard range idx */
static uint32_t tcp_sack_hole_start(struct tcp *conn, uint8_t idx)
{
	return (idx == 0U) ? conn->seq : conn->sack_ranges[idx - 1U].right;
}

/* RFC 6675 IsLost() for the hole below range idx. Every octet of a hole has
 * the same SACKed data above it, so the whole hole is lost or none of it:
 * lost when DupThresh discontiguous ranges, or more than (DupThresh - 1) *
 * SMSS octets, are SACKed above it.
 */
static bool tcp_sack_hole_lost(struct tcp *conn, uint8_t idx)
{
	uint32_t sacked = 0U;

	if ((conn->sack_count - idx) >= DUPLICATE_ACK_RETRANSMIT_TRHESHOLD) {
		return true;
	}

	for (uint8_t i = idx; i < conn->sack_count; i++) {
		sacked += conn->sack_ranges[i].right - conn->sack_ranges[i].left;
	}

	return sacked > ((DUPLICATE_ACK_RETRANSMIT_TRHESHOLD - 1U) * (uint32_t)conn_mss(conn));
}

/* Forget the ranges the cumulative ACK una covers */
static void tcp_sack_trim(struct tcp *conn, uint32_t una)
{
	uint8_t kept = 0U;

	/* Keep sack_high between una and send_max, so that it compares
	 * correctly across a sequence number wrap.
	 */
	if ((net_tcp_seq_cmp(conn->sack_high, una) < 0) ||
	    (net_tcp_seq_cmp(conn->sack_high, conn->send_max) > 0)) {
		conn->sack_high = una;
	}

	for (uint8_t i = 0U; i < conn->sack_count; i++) {
		struct tcp_sack_block range = conn->sack_ranges[i];

		if (net_tcp_seq_cmp(range.right, una) <= 0) {
			continue;
		}

		if (net_tcp_seq_cmp(range.left, una) < 0) {
			range.left = una;
		}

		conn->sack_ranges[kept] = range;
		kept++;
	}

	conn->sack_count = kept;
}

/* Merge a block into the scoreboard. Returns true when the block reports
 * octets that were not SACKed before, also when it does not fit.
 */
static bool tcp_sack_insert(struct tcp *conn, uint32_t left, uint32_t right)
{
	struct tcp_sack_block *ranges = conn->sack_ranges;
	bool above_high = net_tcp_seq_cmp(right, conn->sack_high) > 0;
	uint8_t i = 0U;
	uint8_t j;

	if (above_high) {
		conn->sack_high = right;
	}

	/* Skip the ranges below the block, a range that touches it merges */
	while ((i < conn->sack_count) && (net_tcp_seq_cmp(ranges[i].right, left) < 0)) {
		i++;
	}

	if ((i < conn->sack_count) && (net_tcp_seq_cmp(ranges[i].left, left) <= 0) &&
	    (net_tcp_seq_cmp(ranges[i].right, right) >= 0)) {
		return false;
	}

	/* Ranges i up to j overlap or touch the block */
	for (j = i; (j < conn->sack_count) && (net_tcp_seq_cmp(ranges[j].left, right) <= 0); j++) {
		if (net_tcp_seq_cmp(ranges[j].left, left) < 0) {
			left = ranges[j].left;
		}

		if (net_tcp_seq_cmp(ranges[j].right, right) > 0) {
			right = ranges[j].right;
		}
	}

	if (j > i) {
		ranges[i].left = left;
		ranges[i].right = right;
		memmove(&ranges[i + 1U], &ranges[j], (conn->sack_count - j) * sizeof(ranges[0]));
		conn->sack_count -= j - i - 1U;

		return true;
	}

	/* A full scoreboard forgets its highest range. That data then counts
	 * as in flight, so it is neither skipped nor resent early. A block
	 * that is not recorded still counts as new information when it ends
	 * above all octets SACKed so far (RFC 6675 section 2).
	 */
	if (conn->sack_count == ARRAY_SIZE(conn->sack_ranges)) {
		if (i == conn->sack_count) {
			return above_high;
		}

		conn->sack_count--;
	}

	memmove(&ranges[i + 1U], &ranges[i], (conn->sack_count - i) * sizeof(ranges[0]));
	ranges[i].left = left;
	ranges[i].right = right;
	conn->sack_count++;

	return true;
}

/* RFC 6675 Update(). Returns true when the blocks report octets that were
 * not SACKed before, which makes the ACK a duplicate ACK in the sense of
 * RFC 6675 section 2.
 */
static bool tcp_sack_update(struct tcp *conn, const struct tcp_sack_blocks *sack, uint32_t una)
{
	bool new_info = false;

	for (uint8_t i = 0U; i < sack->count; i++) {
		uint32_t left = sack->block[i].left;
		uint32_t right = sack->block[i].right;

		/* Only data that was sent and is not acknowledged yet. This
		 * leaves out D-SACK blocks (RFC 2883) below una.
		 */
		if ((net_tcp_seq_cmp(left, una) < 0) ||
		    (net_tcp_seq_cmp(right, conn->send_max) > 0) ||
		    (net_tcp_seq_cmp(left, right) >= 0)) {
			NET_DBG("[%p] Ignoring SACK block %u-%u (una %u, max %u)", conn, left,
				right, una, conn->send_max);
			continue;
		}

		if (tcp_sack_insert(conn, left, right)) {
			new_info = true;
		}
	}

	return new_info;
}

/* Process the SACK information of an ACK for una, before the cumulative ACK
 * is applied (RFC 6675 section 5). dup_ack is set for a duplicate ACK in
 * the sense of RFC 5681, which counts as one as well: the peer may send no
 * SACK option (RFC 2018 section 4), or repeat a block when it drops data
 * after a second hole. Returns true when the ACK starts loss recovery.
 */
static bool tcp_sack_ack(struct tcp *conn, const struct tcp_sack_blocks *sack, uint32_t una,
			 bool dup_ack)
{
	bool new_info;

	tcp_sack_trim(conn, una);
	new_info = tcp_sack_update(conn, sack, una);

	if (net_tcp_seq_cmp(una, conn->seq) > 0) {
		conn->dup_ack_cnt = 0U;
	}

	if (conn->sack_rto_hold && (net_tcp_seq_cmp(una, conn->recovery_point) >= 0)) {
		conn->sack_rto_hold = false;
	}

	if (conn->sack_recovery) {
		if (net_tcp_seq_cmp(una, conn->recovery_point) >= 0) {
			NET_DBG("[%p] SACK recovery done at %u", conn, una);
			conn->sack_recovery = false;
			tcp_ca_recovery_end(conn);
		}

		return false;
	}

	if ((new_info || dup_ack) && (conn->dup_ack_cnt < DUPLICATE_ACK_RETRANSMIT_TRHESHOLD)) {
		conn->dup_ack_cnt++;
	}

	/* After an RTO, no recovery before the data sent until then is
	 * acknowledged (RFC 6675 section 5.1).
	 */
	if (conn->sack_rto_hold || (conn->data_mode != TCP_DATA_MODE_SEND) ||
	    (net_tcp_seq_cmp(conn->send_max, una) <= 0)) {
		return false;
	}

	if ((conn->dup_ack_cnt < DUPLICATE_ACK_RETRANSMIT_TRHESHOLD) &&
	    !tcp_sack_hole_lost(conn, 0U)) {
		return false;
	}

	/* RFC 6675 steps (4.1) and (4.2) */
	conn->sack_recovery = true;
	conn->recovery_point = conn->send_max;
	conn->high_rxt = una;
	conn->rescue_rxt = una;
	tcp_ca_sack_recovery(conn, conn->send_max - una);

	NET_DBG("[%p] SACK recovery from %u to %u, %u ranges", conn, una, conn->recovery_point,
		conn->sack_count);

	return true;
}

/* RFC 6675 SetPipe(): the octets still in flight */
static uint32_t tcp_sack_pipe(struct tcp *conn)
{
	uint32_t top = conn->seq;
	uint32_t pipe = 0U;

	for (uint8_t i = 0U; i < conn->sack_count; i++) {
		uint32_t start = tcp_sack_hole_start(conn, i);
		uint32_t end = conn->sack_ranges[i].left;

		if (!tcp_sack_hole_lost(conn, i)) {
			pipe += end - start;
		}

		/* Retransmitted octets count once more */
		if (net_tcp_seq_cmp(conn->high_rxt, start) > 0) {
			if (net_tcp_seq_cmp(conn->high_rxt, end) < 0) {
				end = conn->high_rxt;
			}

			pipe += end - start;
		}

		top = conn->sack_ranges[i].right;
	}

	/* Data above the highest SACKed octet is never considered lost. Only
	 * with no SACK information has some of it been retransmitted.
	 */
	if (net_tcp_seq_cmp(conn->send_max, top) > 0) {
		pipe += conn->send_max - top;

		if (net_tcp_seq_cmp(conn->high_rxt, top) > 0) {
			pipe += conn->high_rxt - top;
		}
	}

	return pipe;
}

/* New data that fits in the window of the peer, for NextSeg() rule (2) */
static uint32_t tcp_sack_new_data_len(struct tcp *conn, uint32_t seg_max)
{
	uint32_t unacked = (uint32_t)conn->unacked_len;
	uint32_t len;

	if ((conn->send_data_total <= unacked) || (conn->send_win <= unacked)) {
		return 0U;
	}

	len = (uint32_t)MIN(conn->send_data_total - unacked, conn->send_win - unacked);

	/* Nagle's algorithm, as in tcp_send_queued_data() */
	if (!conn->tcp_nodelay && (len < seg_max)) {
		return 0U;
	}

	return MIN(len, seg_max);
}

/* NextSeg() rule (4): one segment that ends with the highest unSACKed octet */
static uint32_t tcp_sack_rescue_seg(struct tcp *conn, uint32_t seg_max, uint32_t *seq)
{
	uint32_t start;
	uint32_t end;
	uint8_t i;

	if (net_tcp_seq_cmp(conn->seq, conn->rescue_rxt) <= 0) {
		return 0U;
	}

	start = (conn->sack_count > 0U) ? conn->sack_ranges[conn->sack_count - 1U].right
					: conn->seq;
	end = conn->send_max;

	/* Nothing after the highest range, take the highest hole */
	for (i = conn->sack_count; (i > 0U) && (net_tcp_seq_cmp(start, end) >= 0); i--) {
		start = tcp_sack_hole_start(conn, i - 1U);
		end = conn->sack_ranges[i - 1U].left;
	}

	if (net_tcp_seq_cmp(start, end) >= 0) {
		return 0U;
	}

	if ((end - start) > seg_max) {
		start = end - seg_max;
	}

	*seq = start;

	return end - start;
}

/* RFC 6675 NextSeg(). Returns the length of the segment to send from *seq,
 * or 0 when there is none. *rescue is set for a rescue retransmission.
 */
static uint32_t tcp_sack_next_seg(struct tcp *conn, uint32_t *seq, bool *rescue)
{
	uint32_t seg_max = tcp_sack_seg_max(conn);
	uint32_t len;

	*rescue = false;

	/* Rule (1) on the first pass: the first lost hole above high_rxt.
	 * Rule (3) on the second pass: the first hole above high_rxt.
	 */
	for (uint8_t pass = 0U; pass < 2U; pass++) {
		for (uint8_t i = 0U; i < conn->sack_count; i++) {
			uint32_t start = tcp_sack_hole_start(conn, i);
			uint32_t end = conn->sack_ranges[i].left;

			if (net_tcp_seq_cmp(start, conn->high_rxt) < 0) {
				start = conn->high_rxt;
			}

			if ((net_tcp_seq_cmp(start, end) >= 0) ||
			    ((pass == 0U) && !tcp_sack_hole_lost(conn, i))) {
				continue;
			}

			*seq = start;

			return MIN(end - start, seg_max);
		}

		/* Rule (2): new data */
		if (pass == 0U) {
			len = tcp_sack_new_data_len(conn, seg_max);
			if (len > 0U) {
				*seq = conn->seq + (uint32_t)conn->unacked_len;

				return len;
			}
		}
	}

	len = tcp_sack_rescue_seg(conn, seg_max, seq);
	if (len > 0U) {
		*rescue = true;
	}

	return len;
}

/* Send what loss recovery allows after an ACK, once the cumulative ACK is
 * applied: the first lost segment when the ACK started the recovery
 * (step 4.3), then segments while cwnd - pipe allows one (step C).
 */
static int tcp_sack_recover(struct tcp *conn, bool started)
{
	uint32_t cwnd = tcp_ca_cwnd(conn);
	uint32_t mss = conn_mss(conn);
	uint32_t pipe;
	int ret = 0;

	if (!conn->sack_recovery) {
		return 0;
	}

	if (started) {
		uint32_t seg_max = tcp_sack_seg_max(conn);
		uint32_t end = (conn->sack_count > 0U) ? conn->sack_ranges[0].left : conn->send_max;
		uint32_t len = MIN(end - conn->seq, seg_max);

		tcp_rtt_cancel(conn);

		if (len > 0U) {
			ret = tcp_send_segment(conn, conn->seq, len);
			if (ret < 0) {
				return ret;
			}

			conn->high_rxt = conn->seq + len;
			conn->rescue_rxt = conn->high_rxt;
		}
	}

	pipe = tcp_sack_pipe(conn);

	while ((cwnd > pipe) && ((cwnd - pipe) >= mss)) {
		uint32_t seq;
		uint32_t len;
		bool rescue;
		bool new_data;

		len = tcp_sack_next_seg(conn, &seq, &rescue);
		if (len == 0U) {
			break;
		}

		new_data = net_tcp_seq_cmp(seq, conn->send_max) >= 0;

		ret = tcp_send_segment(conn, seq, len);
		if (ret < 0) {
			break;
		}

		if (new_data) {
			conn->unacked_len += (int)len;
		} else if (rescue) {
			tcp_rtt_cancel(conn);
			conn->rescue_rxt = conn->recovery_point;
		} else {
			tcp_rtt_cancel(conn);
			conn->high_rxt = seq + len;
		}

		pipe += len;
	}

	return ret;
}

/* RFC 2018 section 5 and RFC 6675 section 5.1: after a timeout the SACK
 * information is discarded and loss recovery ends.
 */
static void tcp_sack_rto(struct tcp *conn)
{
	if (!tcp_sack_send_active(conn)) {
		return;
	}

	conn->sack_count = 0U;
	conn->sack_high = conn->seq;
	conn->sack_recovery = false;
	conn->recovery_point = conn->send_max;
	conn->sack_rto_hold = true;
}

#else

static inline bool tcp_sack_in_recovery(struct tcp *conn)
{
	ARG_UNUSED(conn);

	return false;
}

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
static inline bool tcp_sack_ack(struct tcp *conn, const struct tcp_sack_blocks *sack, uint32_t una,
				bool dup_ack)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(sack);
	ARG_UNUSED(una);
	ARG_UNUSED(dup_ack);

	return false;
}
#endif /* CONFIG_NET_TCP_FAST_RETRANSMIT */

static inline int tcp_sack_recover(struct tcp *conn, bool started)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(started);

	return 0;
}

static inline void tcp_sack_rto(struct tcp *conn)
{
	ARG_UNUSED(conn);
}

#endif /* CONFIG_NET_TCP_SACK_SEND */

/* Send all queued but unsent data from the send_data packet by packet
 * until the receiver's window is full. */
static int tcp_send_queued_data(struct tcp *conn)
{
	int ret = 0;
	bool subscribe = false;

	/* Loss recovery chooses what to send */
	if ((conn->data_mode == TCP_DATA_MODE_RESEND) || tcp_sack_in_recovery(conn)) {
		goto out;
	}

	while (tcp_unsent_len(conn) > 0) {
		/* Implement Nagle's algorithm */
		if ((conn->tcp_nodelay == false) && (conn->unacked_len > 0)) {
			/* If there is already pending data */
			if (tcp_unsent_len(conn) < conn_mss(conn)) {
				/* The number of bytes to be transmitted is less than an MSS,
				 * skip transmission for now.
				 * Wait for more data to be transmitted or all pending data
				 * being acknowledged.
				 */
				break;
			}
		}

		ret = tcp_send_data(conn);
		if (ret < 0) {
			break;
		}
	}

	if (conn->send_data_total) {
		subscribe = true;
	}

	if (k_work_delayable_remaining_get(&conn->send_data_timer)) {
		subscribe = false;
	}

	if (subscribe) {
		tcp_setup_retransmission(conn);
	}
 out:
	return ret;
}

/* The peer opened its zero window again with an ACK of no new data. An ACK
 * of new data sends the queued data that is not sent yet, but a window
 * update alone does not, so send it here. Without this send, the data waits
 * for a later event, such as a new write of the application or the
 * retransmission timer:
 * - If the zero window lasted longer than the RTO, tcp_resend_data() found
 *   nothing that it could send, and the timer stopped.
 * - If the timer runs, tcp_resend_data() treats the data as lost when the
 *   timer expires, although nothing was lost: it backs off the RTO, sets
 *   TCP_DATA_MODE_RESEND and, with congestion avoidance, drops the
 *   congestion window.
 * In TCP_DATA_MODE_RESEND and in SACK loss recovery, tcp_send_queued_data()
 * sends nothing: the loss recovery chooses what to send.
 */
static void tcp_send_after_zero_window(struct tcp *conn)
{
	bool idle;

	/* The states in which tcp_resend_data() sends data */
	if ((conn->state != TCP_ESTABLISHED) && (conn->state != TCP_CLOSE_WAIT)) {
		return;
	}

	if (conn->send_data_total == 0) {
		return;
	}

	/* No data in flight for the stack: the peer has acknowledged all the
	 * data sent, or after an RTO the stack has set unacked_len to 0 to send
	 * the data again from conn->seq (tcp_resend_data() keeps it at 0 when it
	 * finds nothing that it can send).
	 */
	idle = (conn->unacked_len == 0);

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
	/* The ACKs with no data in flight, for example the answers to the zero
	 * window probes, and this window update are not duplicate ACKs
	 * (RFC 5681, section 2, see tcp_dup_ack_check()). But the count can
	 * still hold duplicate ACKs from before an RTO, and these must not
	 * start a fast retransmit of the data sent here (RFC 6582, sections
	 * 3.2 and 4). So with no data in flight, the count starts again here.
	 */
	if (idle) {
		conn->dup_ack_cnt = 0;
	}
#endif

	/* Unlike on an ACK of new data, a send error does not close the
	 * connection here: the retransmission timer runs after this call, tries
	 * again, and closes the connection after the last retry.
	 */
	(void)tcp_send_queued_data(conn);

	/* Start the retransmission timer for the first data in flight
	 * (RFC 6298, section 5.1). A timer that runs at this point does not
	 * time data in flight: for example, the ACK that closed the window or
	 * the close of the application started it for the queued data. If that
	 * timer continued, the data would get only the time that is left, and
	 * a window update near its end would cause a false RTO.
	 */
	if (idle && (conn->unacked_len > 0)) {
		tcp_setup_retransmission(conn);
	}
}

static void tcp_cleanup_recv_queue(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, recv_queue_timer);

	k_mutex_lock(&conn->lock, K_FOREVER);

	/* The queue may have been dropped after this work was scheduled. */
	if (conn->queue_recv_data != NULL) {
		NET_DBG("[%p] cleanup recv queue len %zd seq %u", conn,
			net_buf_frags_len(conn->queue_recv_data),
			tcp_get_seq(conn->queue_recv_data));

		net_buf_drop(&conn->queue_recv_data);
	}

	k_mutex_unlock(&conn->lock);
}

static void tcp_resend_data(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, send_data_timer);
	bool conn_unref = false;
	uint32_t timeout;
	int ret;

	k_mutex_lock(&conn->lock, K_FOREVER);

	NET_DBG("[%p] send_data_retries=%hu", conn, conn->send_data_retries);

	if (conn->send_data_retries >= tcp_retries) {
		NET_DBG("[%p] close, data retransmissions exceeded (%d >= %d)",
			conn, (int)conn->send_data_retries, (int)tcp_retries);
		conn_unref = true;
		goto out;
	}

	tcp_rtt_cancel(conn);

	switch (conn->state) {
	case TCP_SYN_SENT:
		(void)tcp_out_syn(conn, SYN, conn->seq - 1);
		break;
	case TCP_SYN_RECEIVED:
		(void)tcp_out_syn(conn, SYN | ACK, conn->seq - 1);
		break;
	case TCP_ESTABLISHED:
	case TCP_CLOSE_WAIT:
		/* Set the resend mode before the window check: limited
		 * transmit, which allows more than cwnd, does not apply to
		 * the retransmission after an RTO.
		 */
		conn->data_mode = TCP_DATA_MODE_RESEND;
		if (IS_ENABLED(CONFIG_NET_TCP_CONGESTION_AVOIDANCE) &&
		    (conn->send_data_retries == 0)) {
			tcp_ca_timeout(conn);
			if (tcp_window_full(conn)) {
				(void)k_sem_take(&conn->tx_sem, K_NO_WAIT);
			}
		}

		tcp_sack_rto(conn);
		conn->unacked_len = 0;

		ret = tcp_send_data(conn);
		tcp_ca_rto_sent(conn);
		if (ret == -ENODATA) {
			/* A zero window that lasts longer than the RTO is an
			 * expected case: the persist timer probes the window,
			 * and the data is sent when the window opens.
			 */
			if (conn->send_win == 0) {
				NET_DBG("[%p] no data for retransmission, zero window", conn);
			} else {
				NET_ERR("TCP exception with no data for retransmission");
			}
			conn->data_mode = TCP_DATA_MODE_SEND;
			goto out;
		} else if (ret == -ENOBUFS) {
			NET_ERR("TCP failed to allocate buffer in retransmission");
		}
		break;
	case TCP_FIN_WAIT_1:
	case TCP_CLOSING:
	case TCP_LAST_ACK:
		(void)tcp_out_ext(conn, FIN | ACK, 0, conn->seq - 1);
		break;
	default:
		goto out;
	}

	conn->send_data_retries++;

	/* The last retransmit does not need to wait that long */
	if (conn->send_data_retries < tcp_retries) {
		/* Every retransmit backs off the RTO. The backoff is kept until
		 * the next RTT sample, so an ACK of the retransmitted data does
		 * not bring the RTO back down.
		 */
		if (conn->rto_backoff < UINT8_MAX) {
			conn->rto_backoff++;
		}
		timeout = tcp_cur_rto_ms(conn);
	} else {
		timeout = tcp_rto_ms(conn, 0U);
	}

	k_work_reschedule_for_queue(&tcp_work_q, &conn->send_data_timer, K_MSEC(timeout));

 out:
	k_mutex_unlock(&conn->lock);

	if (conn_unref && conn->state != TCP_UNUSED && conn->state != TCP_CLOSED) {
		tcp_conn_close(conn, -ETIMEDOUT);
	}
}

static void tcp_timewait_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, timewait_timer);

	/* no need to acquire the conn->lock as there is nothing scheduled here */
	NET_DBG("[%p] %s", conn, tcp_conn_state(conn, NULL, NULL));

	(void)tcp_conn_close(conn, -ETIMEDOUT);
}

static void tcp_establish_timeout(struct tcp *conn)
{
	NET_DBG("[%p] Did not receive %s in time", conn, "ACK");
	NET_DBG("[%p] %s", conn, tcp_conn_state(conn, NULL, NULL));

	(void)tcp_conn_close(conn, -ETIMEDOUT);
}

static void tcp_fin_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, fin_timer);

	/* no need to acquire the conn->lock as there is nothing scheduled here */
	if (conn->state == TCP_SYN_RECEIVED) {
		tcp_establish_timeout(conn);
		return;
	}

	NET_DBG("[%p] Did not receive %s in time", conn, "FIN");
	NET_DBG("[%p] %s", conn, tcp_conn_state(conn, NULL, NULL));

	(void)tcp_conn_close(conn, -ETIMEDOUT);
}

#if defined(CONFIG_NET_CONTEXT_LINGER)
static void tcp_linger_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, linger_timer);

	k_mutex_lock(&conn->lock, K_FOREVER);

	/* The graceful close (SO_LINGER) may have completed already; only
	 * abort with a RST if the connection is still open.
	 */
	if (conn->state != TCP_CLOSED && conn->state != TCP_UNUSED) {
		NET_DBG("[%p] Linger timeout, aborting connection", conn);

		tcp_out(conn, RST);
		(void)tcp_conn_close(conn, -ECONNRESET);
	}

	k_mutex_unlock(&conn->lock);
}
#endif /* CONFIG_NET_CONTEXT_LINGER */

static void tcp_last_ack_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, fin_timer);

	NET_DBG("[%p] Did not receive %s in time", conn, "last ACK");
	NET_DBG("[%p] %s", conn, tcp_conn_state(conn, NULL, NULL));

	(void)tcp_conn_close(conn, -ETIMEDOUT);
}

static void tcp_setup_last_ack_timer(struct tcp *conn)
{
	uint32_t timeout = tcp_close_timeout_ms(conn);

	/* Just in case the last ack is lost, install a timer that will
	 * close the connection in that case. Use the fin_timer for that
	 * as the fin handling cannot be done in this passive close state.
	 * Instead of default tcp_fin_timeout() function, have a separate
	 * function to catch this last ack case.
	 */
	k_work_init_delayable(&conn->fin_timer, tcp_last_ack_timeout);

	NET_DBG("[%p] TCP connection in %s close, not disposing yet (waiting %ums)",
		conn, "passive", timeout);

	k_work_reschedule_for_queue(&tcp_work_q,
				    &conn->fin_timer,
				    K_MSEC(timeout));
}

static void tcp_cancel_last_ack_timer(struct tcp *conn)
{
	NET_DBG("[%p] Cancel last ack timer", conn);

	k_work_cancel_delayable(&conn->fin_timer);
}

#if defined(CONFIG_NET_TCP_KEEPALIVE)
static void tcp_send_keepalive_probe(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, keepalive_timer);

	if (conn->state != TCP_ESTABLISHED) {
		NET_DBG("[%p] TCP connection not established", conn);
		return;
	}

	if (!conn->keep_alive) {
		NET_DBG("[%p] keepalive is not enabled", conn);
		return;
	}

	conn->keep_cur++;
	if (conn->keep_cur > conn->keep_cnt) {
		NET_DBG("[%p] keepalive probe failed multiple times",
			conn);
		tcp_conn_close(conn, -ETIMEDOUT);
		return;
	}

	NET_DBG("[%p] keepalive probe", conn);
	k_work_reschedule_for_queue(&tcp_work_q, &conn->keepalive_timer,
				    K_SECONDS(conn->keep_intvl));

	(void)tcp_out_ext(conn, ACK, 0, conn->seq + conn->unacked_len - 1);
}
#endif /* CONFIG_NET_TCP_KEEPALIVE */

static void tcp_send_zwp(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, persist_timer);

	k_mutex_lock(&conn->lock, K_FOREVER);

	(void)tcp_out_ext(conn, ACK, 0, conn->seq + conn->unacked_len - 1);

	tcp_derive_rto(conn);

	if (conn->send_win == 0) {
		uint64_t timeout = tcp_cur_rto_ms(conn);

		/* Make sure the bitwise shift does not result in undefined behaviour */
		if (conn->zwp_retries < 63) {
			conn->zwp_retries++;
		}

		timeout <<= conn->zwp_retries;
		if (timeout == 0 || timeout > ZWP_MAX_DELAY_MS) {
			timeout = ZWP_MAX_DELAY_MS;
		}

		(void)k_work_reschedule_for_queue(
			&tcp_work_q, &conn->persist_timer, K_MSEC(timeout));
	}

	k_mutex_unlock(&conn->lock);
}

static void tcp_send_ack(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tcp *conn = CONTAINER_OF(dwork, struct tcp, ack_timer);

	k_mutex_lock(&conn->lock, K_FOREVER);

	tcp_out(conn, ACK);

	k_mutex_unlock(&conn->lock);
}

static void tcp_conn_ref(struct tcp *conn)
{
	int ref_count = atomic_inc(&conn->ref_count) + 1;

	NET_DBG("[%p] ref_count: %d", conn, ref_count);
}

/* Take a reference to a connection, unless it is already about to be released */
static bool tcp_conn_ref_unless_released(struct tcp *conn)
{
	atomic_val_t ref_count;

	do {
		ref_count = atomic_get(&conn->ref_count);
		if (ref_count == 0) {
			return false;
		}
	} while (!atomic_cas(&conn->ref_count, ref_count, ref_count + 1));

	return true;
}

static struct tcp *tcp_conn_alloc(void)
{
	struct tcp *conn = NULL;
	int ret;

	ret = k_mem_slab_alloc(&tcp_conns_slab, (void **)&conn, K_NO_WAIT);
	if (ret) {
		NET_ERR("Cannot allocate slab");
		goto out;
	}

	memset(conn, 0, sizeof(*conn));
	net_pkt_tx_init(&conn->send_data);

	atomic_clear(&conn->backlog);

	k_mutex_init(&conn->lock);
	k_fifo_init(&conn->recv_data);
	k_sem_init(&conn->connect_sem, 0, K_SEM_MAX_LIMIT);
	k_sem_init(&conn->tx_sem, 1, 1);

	conn->in_connect = false;
	conn->state = TCP_LISTEN;
	conn->recv_win_max = tcp_rx_window;
	conn->recv_win = conn->recv_win_max;
	conn->recv_win_sent = conn->recv_win_max;
	conn->send_win_max = MAX(tcp_tx_window, (uint32_t)NET_IPV6_MTU);
	conn->send_win = conn->send_win_max;
	conn->tcp_nodelay = false;
	conn->delay_psh_ack = false;
	conn->addr_ref_done = false;
	conn->rto = TCP_INIT_RTO_MS;
	tcp_derive_rto(conn);
#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
	conn->dup_ack_cnt = 0;
#endif
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	/* Initially set the congestion window at its max size, since only the MSS
	 * is available as soon as the connection is established
	 */
	conn->ca.cwnd = NET_TCP_MAX_WINDOW;
#endif

	/* The ISN value will be set when we get the connection attempt or
	 * when trying to create a connection.
	 */
	conn->seq = 0U;

	sys_slist_init(&conn->send_queue);

	k_work_init_delayable(&conn->send_timer, tcp_send_process);
	k_work_init_delayable(&conn->timewait_timer, tcp_timewait_timeout);
	k_work_init_delayable(&conn->fin_timer, tcp_fin_timeout);
	k_work_init_delayable(&conn->send_data_timer, tcp_resend_data);
	k_work_init_delayable(&conn->recv_queue_timer, tcp_cleanup_recv_queue);
	k_work_init_delayable(&conn->persist_timer, tcp_send_zwp);
	k_work_init_delayable(&conn->ack_timer, tcp_send_ack);
#if defined(CONFIG_NET_CONTEXT_LINGER)
	k_work_init_delayable(&conn->linger_timer, tcp_linger_timeout);
#endif /* CONFIG_NET_CONTEXT_LINGER */
	keep_alive_timer_init(conn);

	tcp_conn_ref(conn);

	k_mutex_lock(&tcp_lock, K_FOREVER);
	sys_slist_append(&tcp_conns, &conn->next);
	k_mutex_unlock(&tcp_lock);
out:
	NET_DBG("[%p] Allocated", conn);

	return conn;
}

int net_tcp_get(struct net_context *context)
{
	int ret = 0;
	struct tcp *conn;

	conn = tcp_conn_alloc();
	if (conn == NULL) {
		ret = -ENOMEM;
		return ret;
	}

	/* Mutually link the net_context and tcp connection */
	conn->context = context;
	context->tcp = conn;

	return ret;
}

static bool tcp_endpoint_cmp(const union tcp_endpoint *ep,
			     const union tcp_endpoint *ep_pkt)
{
	/* The length comes from the connection's endpoint, as before, so a
	 * connection of one address family never matches a packet of another:
	 * the family byte is part of the compared region.
	 */
	return !memcmp(ep, ep_pkt, tcp_endpoint_len(ep->sa.sa_family));
}

static struct tcp *tcp_conn_search(struct net_pkt *pkt, struct tcphdr *th)
{
	union tcp_endpoint src_ep, dst_ep;
	bool found = false;
	struct tcp *conn;
	struct tcp *tmp;

	/* Build the packet's endpoints once instead of rebuilding them for
	 * every connection examined below.
	 */
	if (tcp_endpoint_set(&src_ep, pkt, th, TCP_EP_SRC) < 0 ||
	    tcp_endpoint_set(&dst_ep, pkt, th, TCP_EP_DST) < 0) {
		return NULL;
	}

	k_mutex_lock(&tcp_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&tcp_conns, conn, tmp, next) {
		found = tcp_endpoint_cmp(&conn->src, &dst_ep) &&
			tcp_endpoint_cmp(&conn->dst, &src_ep) &&
			(!net_context_is_bound_to_iface(conn->context) ||
			 net_context_get_iface(conn->context) == net_pkt_iface(pkt));
		if (found) {
			break;
		}
	}

	k_mutex_unlock(&tcp_lock);

	return found ? conn : NULL;
}

static struct tcp *tcp_conn_new(struct net_pkt *pkt, struct tcphdr *th,
				struct net_context *listener);

static enum net_verdict tcp_recv(struct net_conn *net_conn,
				 struct net_pkt *pkt,
				 union net_ip_header *ip,
				 union net_proto_header *proto,
				 void *user_data)
{
	struct tcp *conn;
	struct tcphdr *th;
	enum net_verdict verdict = NET_DROP;

	ARG_UNUSED(net_conn);
	ARG_UNUSED(proto);

	th = th_get(pkt);
	if (th == NULL || th_off(th) < 5) {
		goto out;
	}

	conn = tcp_conn_search(pkt, th);
	if (conn) {
		goto in;
	}


	if (th_flags(th) & SYN && !(th_flags(th) & ACK)) {
		struct net_context *listen_ctx = user_data;
		struct tcp *conn_old;

		/* A listening connection is released under tcp_lock. The
		 * reference keeps it and its context from being released,
		 * and used for another listener, until the new connection
		 * points to it.
		 */
		k_mutex_lock(&tcp_lock, K_FOREVER);
		conn_old = listen_ctx->tcp;
		if (conn_old != NULL && !tcp_conn_ref_unless_released(conn_old)) {
			conn_old = NULL;
		}
		k_mutex_unlock(&tcp_lock);

		if (conn_old == NULL || tcp_backlog_is_full(conn_old)) {
			/* If the connection backlog is full, ignore the SYN
			 * packet (same behavior as on Linux). Retransmitted SYN
			 * attempts may be successful later.
			 */
			if (conn_old != NULL) {
				(void)tcp_conn_unref(conn_old);
			}

			goto out;
		}

		conn = tcp_conn_new(pkt, th, conn_old->context);
		if (!conn) {
			NET_ERR("Cannot allocate a new TCP connection");
			(void)tcp_conn_unref(conn_old);
			goto in;
		}

		k_mutex_lock(&tcp_lock, K_FOREVER);
		conn->accepted_conn = conn_old;

		/* The buffer sizes set on the listener apply to the
		 * connections it accepts. tcp_in() applies them before the
		 * SYN-ACK is sent.
		 */
#if defined(CONFIG_NET_CONTEXT_RCVBUF)
		conn->context->options.rcvbuf = conn_old->context->options.rcvbuf;
#endif
#if defined(CONFIG_NET_CONTEXT_SNDBUF)
		conn->context->options.sndbuf = conn_old->context->options.sndbuf;
#endif
		k_mutex_unlock(&tcp_lock);

		(void)tcp_conn_unref(conn_old);
	}
in:
	if (conn) {
		verdict = tcp_in(conn, pkt, th);
	} else {
		net_tcp_reply_rst(pkt);
	}

out:
	return verdict;
}

#if defined(CONFIG_NET_TCP_ISN_RFC6528)

static uint32_t seq_scale(uint32_t seq)
{
	return seq + (uint32_t)(k_ticks_to_ns_floor64(k_uptime_ticks()) >> 6);
}

ZTESTABLE_STATIC uint8_t unique_key[16]; /* Secret key hashed into the ISN, RFC 6528 ch 3 */
static bool unique_key_valid;

/* The secret key must not be known to an off-path attacker, otherwise the
 * ISN can be computed from the four-tuple alone. RFC 6528 ch 3
 */
static int tcp_init_isn_key(void)
{
	int ret = 0;

	k_mutex_lock(&tcp_lock, K_FOREVER);

	if (!unique_key_valid) {
		ret = sys_csrand_get(unique_key, sizeof(unique_key));
		if (ret == 0) {
			unique_key_valid = true;
		} else {
			NET_ERR("Cannot generate secret key for TCP ISN");
		}
	}

	k_mutex_unlock(&tcp_lock);

	return ret;
}

/* ISN hash: the first 32 bits of SHA-256 over the secret key and the four-tuple */
static int tcp_isn_hash(const void *buf, size_t len, uint32_t *isn)
{
	static bool failure_logged;
	uint8_t hash[PSA_HASH_LENGTH(PSA_ALG_SHA_256)];
	size_t hash_len;
	psa_status_t status;

	status = psa_hash_compute(PSA_ALG_SHA_256, buf, len, hash, sizeof(hash), &hash_len);
	if (status != PSA_SUCCESS) {
		if (!failure_logged) {
			NET_ERR("Cannot compute TCP ISN hash (%d), using random ISN", status);
			failure_logged = true;
		}

		return -EIO;
	}

	*isn = UNALIGNED_GET((uint32_t *)&hash[0]);

	return 0;
}

static int tcpv6_isn_hash(struct net_in6_addr *saddr, struct net_in6_addr *daddr, uint16_t sport,
			  uint16_t dport, uint32_t *isn)
{
	struct {
		uint8_t key[sizeof(unique_key)];
		struct net_in6_addr saddr;
		struct net_in6_addr daddr;
		uint16_t sport;
		uint16_t dport;
	} buf = {
		.saddr = *(struct net_in6_addr *)saddr,
		.daddr = *(struct net_in6_addr *)daddr,
		.sport = sport,
		.dport = dport
	};

	memcpy(buf.key, unique_key, sizeof(buf.key));

	return tcp_isn_hash(&buf, sizeof(buf), isn);
}

static int tcpv4_isn_hash(struct net_in_addr *saddr, struct net_in_addr *daddr, uint16_t sport,
			  uint16_t dport, uint32_t *isn)
{
	struct {
		uint8_t key[sizeof(unique_key)];
		struct net_in_addr saddr;
		struct net_in_addr daddr;
		uint16_t sport;
		uint16_t dport;
	} buf = {
		.saddr = *(struct net_in_addr *)saddr,
		.daddr = *(struct net_in_addr *)daddr,
		.sport = sport,
		.dport = dport
	};

	memcpy(buf.key, unique_key, sizeof(buf.key));

	return tcp_isn_hash(&buf, sizeof(buf), isn);
}

ZTESTABLE_STATIC int tcp_isn_hash_addr(struct net_sockaddr *saddr, struct net_sockaddr *daddr,
				       uint32_t *isn)
{
	int ret;

	ret = tcp_init_isn_key();
	if (ret != 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && saddr->sa_family == NET_AF_INET6) {
		return tcpv6_isn_hash(&net_sin6(saddr)->sin6_addr, &net_sin6(daddr)->sin6_addr,
				      net_sin6(saddr)->sin6_port, net_sin6(daddr)->sin6_port, isn);
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && saddr->sa_family == NET_AF_INET) {
		return tcpv4_isn_hash(&net_sin(saddr)->sin_addr, &net_sin(daddr)->sin_addr,
				      net_sin(saddr)->sin_port, net_sin(daddr)->sin_port, isn);
	}

	return -EAFNOSUPPORT;
}

#else

#define tcp_isn_hash_addr(saddr, daddr, isn) (-ENOTSUP)
#define seq_scale(seq) (seq)

#endif /* CONFIG_NET_TCP_ISN_RFC6528 */

static uint32_t tcp_init_isn(struct net_sockaddr *saddr, struct net_sockaddr *daddr)
{
	uint32_t isn = 0U;

	if (IS_ENABLED(CONFIG_NET_TCP_ISN_RFC6528) && tcp_isn_hash_addr(saddr, daddr, &isn) == 0) {
		return seq_scale(isn);
	}

	return sys_rand32_get();
}

/* Create a new tcp connection, as a part of it, create and register
 * net_context
 */
static struct tcp *tcp_conn_new(struct net_pkt *pkt, struct tcphdr *th,
				struct net_context *listener)
{
	struct tcp *conn = NULL;
	struct net_context *context = NULL;
	net_sa_family_t af = net_pkt_family(pkt);
	struct net_sockaddr_storage local_addr_storage = { 0 };
	struct net_sockaddr *local_addr = net_sad(&local_addr_storage);
	int ret;

	ret = net_context_get(af, NET_SOCK_STREAM, NET_IPPROTO_TCP, &context);
	if (ret < 0) {
		NET_ERR("net_context_get(): %d", ret);
		goto err;
	}

	conn = context->tcp;
	conn->iface = pkt->iface;
	tcp_derive_rto(conn);

	net_context_set_family(conn->context, net_pkt_family(pkt));

	if (tcp_endpoint_set(&conn->dst, pkt, th, TCP_EP_SRC) < 0) {
		net_context_put(context);
		conn = NULL;
		goto err;
	}

	if (tcp_endpoint_set(&conn->src, pkt, th, TCP_EP_DST) < 0) {
		net_context_put(context);
		conn = NULL;
		goto err;
	}

	NET_DBG("[%p] src: %s, dst: %s", conn,
		net_sprint_addr(conn->src.sa.sa_family,
				(const void *)&conn->src.sin.sin_addr),
		net_sprint_addr(conn->dst.sa.sa_family,
				(const void *)&conn->dst.sin.sin_addr));

	memcpy(&context->remote, &conn->dst, sizeof(context->remote));
	context->flags |= NET_CONTEXT_REMOTE_ADDR_SET;

	net_sin(&context->local)->sin_family = af;

	local_addr->sa_family = net_context_get_family(context);

	if (IS_ENABLED(CONFIG_NET_IPV6) &&
	    net_context_get_family(context) == NET_AF_INET6) {
		net_ipaddr_copy(&net_sin6(local_addr)->sin6_addr,
				&conn->src.sin6.sin6_addr);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) &&
		   net_context_get_family(context) == NET_AF_INET) {
		net_ipaddr_copy(&net_sin(local_addr)->sin_addr,
				&conn->src.sin.sin_addr);
	}

	ret = net_context_bind(context, local_addr,
			       local_addr->sa_family == NET_AF_INET6 ?
			       sizeof(struct net_sockaddr_in6) :
			       sizeof(struct net_sockaddr_in));
	if (ret < 0) {
		NET_DBG("[%p] Cannot bind accepted context, connection reset", conn);
		net_context_put(context);
		conn = NULL;
		goto err;
	}

	/* Look up the local address on any interface before restricting the child
	 * connection to the listener's device for registration and traffic.
	 */
	if (net_context_is_bound_to_iface(listener)) {
		net_context_bind_iface(context, net_context_get_iface(listener));
	}

	/* The newly created context object for the new TCP client connection needs
	 * all four parameters of the tuple (local address, local port, remote
	 * address, remote port) to be properly identified. Remote address and port
	 * are already copied above from conn->dst. The call to net_context_bind
	 * with the prepared local_addr further copies the local address. However,
	 * this call won't copy the local port, as the bind would then fail due to
	 * an address/port reuse without the REUSEPORT option enables for both
	 * connections. Therefore, we copy the port after the bind call.
	 * It is safe to bind to this address/port combination, as the new TCP
	 * client connection is separated from the local listening connection
	 * by the specified remote address and remote port.
	 */
	if (IS_ENABLED(CONFIG_NET_IPV6) &&
	    net_context_get_family(context) == NET_AF_INET6) {
		net_sin6(&context->local)->sin6_port = conn->src.sin6.sin6_port;
	} else if (IS_ENABLED(CONFIG_NET_IPV4) &&
		   net_context_get_family(context) == NET_AF_INET) {
		net_sin(&context->local)->sin_port = conn->src.sin.sin_port;
	}

	if (!IS_ENABLED(CONFIG_NET_TEST)) {
		conn->seq = tcp_init_isn(local_addr, &context->remote);
	}

	conn->isn = conn->seq;

	NET_DBG("[%p] local: %s, remote: %s", conn,
		net_sprint_addr(local_addr->sa_family,
				(const void *)&net_sin(local_addr)->sin_addr),
		net_sprint_addr(context->remote.sa_family,
				(const void *)&net_sin(&context->remote)->sin_addr));

	ret = net_conn_register(NET_IPPROTO_TCP, NET_SOCK_STREAM, af,
				&context->remote, local_addr,
				net_ntohs(conn->dst.sin.sin_port),/* local port */
				net_ntohs(conn->src.sin.sin_port),/* remote port */
				context, tcp_recv, context,
				&context->conn_handler);
	if (ret < 0) {
		NET_ERR("net_conn_register(): %d", ret);
		net_context_put(context);
		conn = NULL;
		goto err;
	}

	net_if_addr_ref(conn->iface, conn->dst.sa.sa_family,
			conn->src.sa.sa_family == NET_AF_INET ?
			(const void *)&conn->src.sin.sin_addr :
			(const void *)&conn->src.sin6.sin6_addr);
	conn->addr_ref_done = true;

err:
	if (!conn) {
		net_stats_update_tcp_seg_conndrop(net_pkt_iface(pkt));
	}

	return conn;
}

/* According to RFC 793, the seqnum test includes 4 cases when STATE > TCP_SYN_SENT
 *
 *	Seg-len	Recv-win	Test
 *	-------	--------	-----------------------------------------------
 *	  0	  0		SEG.SEQ = RCV.NXT
 *	  0	 >0		RCV.NXT =< SEG.SEQ < RCV.NXT+RCV.WND
 *			     or SEG.SEQ = RCV.NXT+RCV.WND for an ACK
 *			     without SYN, FIN or RST
 *	 >0	  0		not acceptable
 *	 >0	 >0		RCV.NXT =< SEG.SEQ < RCV.NXT+RCV.WND
 *			     or RCV.NXT =< SEG.SEQ+SEG.LEN-1 <RCV.NXT+RCV.WND
 */
static bool tcp_validate_seq(struct tcp *conn, struct tcphdr *hdr, size_t len)
{
	uint32_t wnd_end;

	if ((conn->state == TCP_LISTEN) || (conn->state == TCP_SYN_SENT)) {
		return true;
	}

	/* With a scaled window, a segment is in window if it is within any
	 * window advertised so far (RFC 7323 section 2.4).
	 */
	wnd_end = conn->ack + conn->recv_win;
	if (conn->recv_win_shift > 0U && net_tcp_seq_cmp(conn->recv_adv_edge, wnd_end) > 0) {
		wnd_end = conn->recv_adv_edge;
	}

	if (wnd_end != conn->ack) {
		if (len == 0) {
			int32_t right = net_tcp_seq_cmp(th_seq(hdr), wnd_end);

			/* Accept an ACK at the right edge, as a peer that has sent
			 * the whole window uses that SEQ (Linux and BSD do the same).
			 * SYN and FIN would fall outside the window; a RST must be
			 * inside it.
			 */
			return ((net_tcp_seq_cmp(th_seq(hdr), conn->ack) >= 0) &&
				((right < 0) ||
				 ((right == 0) &&
				  ((th_flags(hdr) & (ACK | SYN | FIN | RST)) == ACK))));
		}
		return (((net_tcp_seq_cmp(th_seq(hdr), conn->ack) >= 0) &&
			 (net_tcp_seq_cmp(th_seq(hdr), wnd_end) < 0)) ||
			((net_tcp_seq_cmp(th_seq(hdr) + len - 1, conn->ack) >= 0) &&
			 (net_tcp_seq_cmp(th_seq(hdr) + len - 1, wnd_end) < 0)));
	}

	if (len == 0) {
		return (net_tcp_seq_cmp(th_seq(hdr), conn->ack) == 0);
	}

	return false;
}

static int32_t tcp_compute_new_length(struct tcp *conn, struct tcphdr *hdr, size_t len,
				      bool fin_received)
{
	int32_t new_len = 0;

	if (len > 0) {
		/* Cases:
		 * - Data already received earlier: new_len <= 0
		 * - Partially new data new_len > 0
		 * - Out of order data new_len > 0,
		 *   should be checked by sequence number
		 */
		new_len = (int32_t)(len) - net_tcp_seq_cmp(conn->ack, th_seq(hdr));
		if (fin_received) {
			/* Add with one additional byte as the FIN flag has to be subtracted */
			new_len++;
		}
	}
	return new_len;
}

static enum tcp_state tcp_enter_time_wait(struct tcp *conn)
{
	/* Entering TIME-WAIT, so cancel the timer and start the TIME-WAIT timer */
	k_work_cancel_delayable(&conn->fin_timer);
	k_work_reschedule_for_queue(
		&tcp_work_q, &conn->timewait_timer,
		K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
	return TCP_TIME_WAIT;
}

static bool check_seq_list(struct net_buf *buf)
{
	struct net_buf *last = NULL;
	struct net_buf *tmp = buf;
	uint32_t seq;
	uint32_t next_seq = 0;
	bool result = true;

	while (tmp) {
		seq = tcp_get_seq(tmp);

		NET_DBG("buf %p seq %u len %d", tmp, seq, tmp->len);

		if (last != NULL) {
			if (next_seq != seq) {
				result = false;
			}
		}

		next_seq = seq + tmp->len;
		last = tmp;
		tmp = tmp->frags;
	}
	return result;
}

static void tcp_queue_recv_data(struct tcp *conn, struct net_pkt *pkt,
				size_t len, uint32_t seq)
{
	uint32_t seq_start = seq;
	bool inserted = false;
	struct net_buf *tmp;

	NET_DBG("[%p] len %zd seq %u ack %u", conn, len, seq, conn->ack);

	tmp = pkt->buffer;

	tcp_set_seq(tmp, seq);
	seq += tmp->len;
	tmp = tmp->frags;

	while (tmp) {
		tcp_set_seq(tmp, seq);
		seq += tmp->len;
		tmp = tmp->frags;
	}

	if (IS_ENABLED(CONFIG_NET_TCP_LOG_LEVEL_DBG)) {
		NET_DBG("[%p] Queuing data", conn);
	}

	if (conn->queue_recv_data != NULL) {
		/* Place the data to correct place in the list. If the data
		 * would not be sequential, then drop this packet.
		 *
		 * Only work with subtractions between sequence numbers in uint32_t format
		 * to proper handle cases that are around the wrapping point.
		 */

		/* Some potentential cases:
		 * Note: MI = MAX_INT
		 * Packet | Queued| End off1  | Start off| End off2    | Required handling
		 * Seq|Len|Seq|Len|           |          |             |
		 *  3 | 3 | 6 | 4 | 3+3-6=  0 | NA       | NA          | Prepend
		 *  3 | 4 | 6 | 4 | 3+4-6 = 1 | NA       | NA          | Prepend, pull from buffer
		 *  3 | 7 | 6 | 4 | 3+7-6 = 4 | 6-3=3    | 6+4-3=7     | Drop queued data
		 *  3 | 8 | 6 | 4 | 3+8-6 = 5 | 6-3=3    | 6+4-3=7     | Drop queued data
		 *  6 | 5 | 6 | 4 | 6+5-6 = 5 | 6-6=0    | 6+4-6=4     | Drop queued data
		 *  6 | 4 | 6 | 4 | 6+4-6 = 4 | 6-6=0    | 6+4-6=4     | Drop queued data / packet
		 *  7 | 2 | 6 | 4 | 7+2-6 = 3 | 6-7=MI   | 6+4-7=3     | Drop packet
		 * 10 | 2 | 6 | 4 | 10+2-6= 6 | 6-10=MI-3| 6+4-10=0    | Append
		 *  7 | 4 | 6 | 4 | 7+4-6 = 5 | 6-7 =MI  | 6+4-7 =3    | Append, pull from packet
		 * 11 | 2 | 6 | 4 | 11+2-6= 7 | 6-11=MI-6| 6+4-11=MI-1 | Drop incoming packet
		 *  2 | 3 | 6 | 4 | 2+3-6= MI | 6-2=4    | 6+4-2=8     | Drop incoming packet
		 */

		uint32_t pending_seq;
		uint32_t start_offset;
		uint32_t end_offset;
		size_t pending_len;

		pending_seq = tcp_get_seq(conn->queue_recv_data);
		end_offset = seq - pending_seq;
		pending_len = net_buf_frags_len(conn->queue_recv_data);
		if (end_offset < pending_len) {
			if (end_offset < len) {
				if (end_offset) {
					net_pkt_remove_tail(pkt, end_offset);
				}

				/* Put new data before the pending data */
				net_buf_frag_add(pkt->buffer,
						 conn->queue_recv_data);
				NET_DBG("[%p] Adding at before queue, "
					"end_offset %i, pending_len %zu",
					conn, end_offset, pending_len);
				conn->queue_recv_data = pkt->buffer;
				inserted = true;
			}
		} else {
			struct net_buf *last;

			last = net_buf_frag_last(conn->queue_recv_data);
			pending_seq = tcp_get_seq(last);

			start_offset = pending_seq - seq_start;
			/* Compute the offset w.r.t. the start point of the new packet */
			end_offset = (pending_seq + last->len) - seq_start;

			/* Check if queue start with within the within the new packet */
			if ((start_offset < len) && (end_offset <= len)) {
				/* The queued data is irrelevant since the new packet overlaps the
				 * new packet, take the new packet as contents
				 */
				net_buf_unref(conn->queue_recv_data);
				conn->queue_recv_data = pkt->buffer;
				inserted = true;
			} else {
				if (end_offset < len) {
					/* The new packet starts inside the last
					 * queued fragment, so trim the overlap off
					 * the end of that fragment.
					 */
					if (end_offset > 0) {
						net_buf_remove_mem(last, end_offset);
					}

					/* Put new data after pending data */
					NET_DBG("[%p] Adding at end of queue, "
						"start %i, end %i, len %zu",
						conn, start_offset, end_offset, len);
					net_buf_frag_add(conn->queue_recv_data,
							 pkt->buffer);
					inserted = true;
				}
			}
		}

		if (inserted) {
			NET_DBG("[%p] All pending data", conn);
			if (check_seq_list(conn->queue_recv_data) == false) {
				NET_ERR("Incorrect order in out of order sequence for conn %p",
					conn);
				/* error in sequence list, drop it */
				net_buf_drop(&conn->queue_recv_data);
				k_work_cancel_delayable(&conn->recv_queue_timer);
			}
		} else {
			NET_DBG("[%p] Cannot add new data to queue", conn);
		}
	} else {
		conn->queue_recv_data = pkt->buffer;
		inserted = true;
	}

	if (inserted) {
		/* The buffer is owned by the queue now, or was freed with it */
		pkt->buffer = NULL;

		if (conn->queue_recv_data != NULL &&
		    !k_work_delayable_is_pending(&conn->recv_queue_timer)) {
			k_work_reschedule_for_queue(
				&tcp_work_q, &conn->recv_queue_timer,
				K_MSEC(CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT));
		}
	}
}

static enum net_verdict tcp_data_received(struct tcp *conn, struct net_pkt *pkt,
					  size_t *len, bool psh, bool fin)
{
	enum net_verdict ret;

	if (*len == 0) {
		return NET_DROP;
	}

	ret = tcp_data_get(conn, pkt, len);

	net_stats_update_tcp_seg_recv(conn->iface);
	conn_ack(conn, *len);
	conn->recv_since_ack += *len;

	/* In case FIN was received, don't send ACK just yet, FIN,ACK will be
	 * sent instead.
	 */
	if (fin) {
		return ret;
	}

	if (tcp_should_ack_immediately(conn, psh)) {
		k_work_cancel_delayable(&conn->ack_timer);
		tcp_out(conn, ACK);
	} else {
		k_work_schedule_for_queue(&tcp_work_q, &conn->ack_timer,
					  ACK_DELAY);
	}

	return ret;
}

static void tcp_out_of_order_data(struct tcp *conn, struct net_pkt *pkt,
				  size_t data_len, uint32_t seq)
{
	size_t headers_len;
	size_t total_len;

	if (data_len == 0) {
		return;
	}

	total_len = net_pkt_get_len(pkt);
	headers_len = total_len - data_len;

	/* Get rid of protocol headers from the data */
	if (tcp_pkt_pull(pkt, headers_len, total_len) < 0) {
		return;
	}

	/* We received out-of-order data. Try to queue it.
	 */
	tcp_queue_recv_data(conn, pkt, data_len, seq);
}

static void tcp_check_sock_options(struct tcp *conn)
{
	int sndbuf_opt = 0;
	int rcvbuf_opt = 0;

	if (IS_ENABLED(CONFIG_NET_CONTEXT_SNDBUF)) {
		(void)net_context_get_option(conn->context, NET_OPT_SNDBUF,
					     &sndbuf_opt, NULL);
	}

	if (IS_ENABLED(CONFIG_NET_CONTEXT_RCVBUF)) {
		(void)net_context_get_option(conn->context, NET_OPT_RCVBUF,
					     &rcvbuf_opt, NULL);
	}

	if (sndbuf_opt > 0 && (uint32_t)sndbuf_opt != conn->send_win_max) {
		k_mutex_lock(&conn->lock, K_FOREVER);

		conn->send_win_max = sndbuf_opt;
		if (conn->send_win > conn->send_win_max) {
			conn->send_win = conn->send_win_max;
		}

		k_mutex_unlock(&conn->lock);
	}

	if (rcvbuf_opt > 0) {
		uint32_t rcvbuf = (uint32_t)rcvbuf_opt;

		/* Once the SYN is sent the window scale is fixed, and the
		 * window has to fit the 16 bit field shifted by it.
		 */
		if (conn->state != TCP_LISTEN) {
			rcvbuf = MIN(rcvbuf, (uint32_t)UINT16_MAX << conn->recv_win_shift);
		}

		if (rcvbuf != conn->recv_win_max) {
			int diff;

			k_mutex_lock(&conn->lock, K_FOREVER);

			diff = (int)rcvbuf - (int)conn->recv_win_max;
			conn->recv_win_max = rcvbuf;
			tcp_update_recv_wnd(conn, diff);

			k_mutex_unlock(&conn->lock);
		}
	}
}

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
/* Test if a segment is a duplicate ACK as RFC 5681, section 2, defines it,
 * and record the window that it advertises for the next test. win is that
 * window, scaled but not limited to send_win_max: two windows above that
 * limit are different windows too.
 *
 * An ACK that advertises a zero window does not count as an RFC 5681
 * duplicate ACK. RFC 5681 does not say this. But with a zero send window,
 * the fast retransmit cannot send. With SACK, tcp_sack_ack() still counts
 * such an ACK when it brings new SACK information.
 *
 * Call it before the segment changes the data in flight. When a zero window
 * opens, tcp_send_after_zero_window() puts data in flight, and the ACK that
 * opened the window cannot be a duplicate ACK of that data. A retransmission
 * timeout that finds a zero window leaves unacked_len at 0 until the window
 * opens, so the answers to the zero window probes do not count.
 */
static bool tcp_dup_ack_check(struct tcp *conn, struct tcphdr *th, size_t len, uint32_t win)
{
	bool same_win = (win == conn->send_win_adv);

	conn->send_win_adv = win;

	return (conn->unacked_len > 0) && (len == 0) && ((th_flags(th) & (SYN | FIN)) == 0) &&
	       (net_tcp_seq_cmp(th_ack(th), conn->seq) == 0) && same_win && (win != 0U);
}
#endif /* CONFIG_NET_TCP_FAST_RETRANSMIT */

/* TCP state machine, everything happens here */
static enum net_verdict tcp_in(struct tcp *conn, struct net_pkt *pkt,
			       struct tcphdr *th)
{
	uint8_t next = 0, fl = 0;
	bool do_close = false;
	bool connection_ok = false;
	size_t tcp_options_len;
	struct net_conn *conn_handler = NULL;
	struct net_pkt *recv_pkt;
	void *recv_user_data;
	struct k_fifo *recv_data_fifo;
	struct tcp_sack_blocks sack;
	bool sack_recovering = false;
	bool sack_started = false;
	size_t len;
	int ret;
	int close_status = 0;
	enum net_verdict verdict = NET_DROP;
	uint32_t prev_send_win;
#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
	bool dup_ack;
#endif

	if (conn == NULL || pkt == NULL || th == NULL) {
		NET_ERR("Invalid parameters");
		return NET_DROP;
	}

	tcp_options_len = (th_off(th) - 5) * 4;

	/* Currently we ignore ECN and CWR flags */
	fl = th_flags(th) & ~(ECN | CWR);

	if (conn->state != TCP_SYN_SENT) {
		tcp_check_sock_options(conn);
	}

	k_mutex_lock(&conn->lock, K_FOREVER);

	/* Connection context was already freed. */
	if (conn->state == TCP_UNUSED) {
		k_mutex_unlock(&conn->lock);
		return NET_DROP;
	}

	NET_DBG("[%p] %s", conn, tcp_conn_state(conn, pkt, th));

	len = tcp_data_len(pkt, th);

	/* first validate the seqnum */
	if (!tcp_validate_seq(conn, th, len)) {
		/* send ACK for non-RST packet */
		if (FL(&fl, &, RST)) {
			net_stats_update_tcp_seg_rsterr(net_pkt_iface(pkt));
		} else if ((len > 0) || FL(&fl, &, FIN) ||
			   /* Keep-alive probe */
			   ((len == 0) && FL(&fl, &, ACK))) {
			tcp_out(conn, ACK);
		}
		k_mutex_unlock(&conn->lock);
		return NET_DROP;
	}

	if (FL(&fl, &, RST)) {
		/* Valid RST received. */
		verdict = NET_OK;
		net_stats_update_tcp_seg_rst(net_pkt_iface(pkt));
		do_close = true;
		close_status = -ECONNRESET;
		conn->rst_received = true;

		/* If we receive RST and ACK for the sent SYN, it means
		 * that there is no socket listening the port we are trying
		 * to connect to. Set the errno properly in this case.
		 */
		if (conn->in_connect) {
			fl = th_flags(th);
			if (FL(&fl, ==, RST | ACK)) {
				if (th_ack(th) != conn->seq) {
					/* Invalid ACKnum - drop it */
					net_stats_update_tcp_seg_rsterr(net_pkt_iface(pkt));
					k_mutex_unlock(&conn->lock);
					return NET_DROP;
				}

				close_status = -ECONNREFUSED;
			}
		}

		goto out;
	}

	sack.count = 0U;

	if (tcp_options_len > 0) {
		struct tcp_options options = { 0 };

		if (!tcp_options_check(&options, tcp_sack_send_active(conn) ? &sack : NULL, pkt,
				       tcp_options_len)) {
			NET_DBG("[%p] DROP: Invalid TCP option list", conn);
			net_tcp_reply_rst(pkt);
			do_close = true;
			close_status = -ECONNRESET;
			goto out;
		}

		/* MSS, window scale and SACK permitted are only negotiated in
		 * SYN segments. Options on later segments, such as SACK blocks,
		 * must not discard the negotiated values.
		 */
		if ((th_flags(th) & SYN) != 0) {
			conn->recv_options = options;
		}
	}

	if ((conn->state != TCP_LISTEN) && (conn->state != TCP_SYN_SENT) && FL(&fl, &, SYN)) {
		/* According to RFC 793, ch 3.9 Event Processing, receiving SYN
		 * once the connection has been established is an error
		 * condition, reset should be sent and connection closed.
		 */
		NET_DBG("[%p] SYN received in %s state, dropping connection",
			conn, tcp_state_to_str(conn->state, false));
		net_stats_update_tcp_seg_drop(conn->iface);
		net_tcp_reply_rst(pkt);
		do_close = true;
		close_status = -ECONNRESET;
		goto out;
	}

	/* Now validate the ACK flag and ACKnum */
	if ((conn->state != TCP_LISTEN) && (conn->state != TCP_SYN_SENT)) {
		uint32_t snduna = conn->seq;

		/* According to RFC 793 ch 3.9 Event Processing,
		 * drop any received segment if the ACK bit is off.
		 */
		if (!FL(&fl, &, ACK)) {
			net_stats_update_tcp_seg_ackerr(net_pkt_iface(pkt));
			net_stats_update_tcp_seg_drop(net_pkt_iface(pkt));
			k_mutex_unlock(&conn->lock);
			return NET_DROP;
		}

		/* According to RFC 793, the ACKnum is acceptable if in scope
		 * SND.UNA =< SEG.ACK =< SND.NXT
		 * Otherwise, drop the packet and send an ACK back.
		 */

		if ((conn->state == TCP_SYN_RECEIVED) || (conn->state == TCP_FIN_WAIT_1) ||
		    (conn->state == TCP_CLOSING) || (conn->state == TCP_LAST_ACK)) {
			/* SYN or FIN sent, so the snduna should be conn->seq - 1 */
			snduna -= 1;
		}

		if (net_tcp_seq_cmp(th_ack(th), snduna) < 0 ||
		    net_tcp_seq_cmp(th_ack(th), conn->seq + conn->send_data_total) > 0) {
			net_stats_update_tcp_seg_ackerr(net_pkt_iface(pkt));
			net_stats_update_tcp_seg_drop(net_pkt_iface(pkt));
			tcp_out(conn, ACK);
			k_mutex_unlock(&conn->lock);
			return NET_DROP;
		}
	}

	/* Both the seqnum and the acknum are valid, then do processing. */
	/* The window of a SYN or SYN-ACK is never scaled */
	prev_send_win = conn->send_win;
	conn->send_win = net_ntohs(th_win(th));
	if ((th_flags(th) & SYN) == 0) {
		conn->send_win <<= conn->send_win_shift;
	}

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
	/* tcp_dup_ack_check() records the window of a SYN-ACK unscaled. After
	 * an active open with a window scale shift above 0, it compares the
	 * scaled window of the next segment with this unscaled window, so that
	 * segment does not count as a duplicate ACK. This is acceptable: it
	 * affects one ACK only.
	 */
	dup_ack = tcp_dup_ack_check(conn, th, len, conn->send_win);
#endif

	if (conn->send_win > conn->send_win_max) {
		NET_DBG("[%p] Lowering send window from %u to %u",
			conn, conn->send_win, conn->send_win_max);
		conn->send_win = conn->send_win_max;
	}

	if (conn->send_win == 0) {
		if (!k_work_delayable_is_pending(&conn->persist_timer)) {
			conn->zwp_retries = 0;
			(void)k_work_reschedule_for_queue(&tcp_work_q, &conn->persist_timer,
							  K_MSEC(tcp_cur_rto_ms(conn)));
		}
	} else {
		(void)k_work_cancel_delayable(&conn->persist_timer);

		/* An ACK of new data sends the queued data and starts the
		 * retransmission timer again later in this function.
		 */
		if ((prev_send_win == 0) && (net_tcp_seq_cmp(th_ack(th), conn->seq) == 0)) {
			tcp_send_after_zero_window(conn);
		}
	}

	if (tcp_window_full(conn)) {
		(void)k_sem_take(&conn->tx_sem, K_NO_WAIT);
	} else {
		k_sem_give(&conn->tx_sem);
	}

	switch (conn->state) {
	case TCP_LISTEN:
		if (FL(&fl, ==, SYN)) {
			/* Decrement the connection backlog as soon as SYN arrives,
			 * otherwise it'd be possible to overflow the backlog
			 * while waiting for final handshake ACK
			 */
			if (conn->accepted_conn != NULL) {
				tcp_backlog_dec(conn->accepted_conn);
			}

			conn->sack_perm = tcp_sack_supported() &&
				conn->recv_options.sack_perm_found;
			conn->isn_peer = th_seq(th);
			conn_ack(conn, th_seq(th) + 1); /* capture peer's isn */
			conn->recv_win_shift = tcp_win_shift(conn->recv_win_max);
			tcp_win_scale_negotiate(conn);
			(void)tcp_out_syn(conn, SYN | ACK, conn->seq);
			conn_seq(conn, + 1);
			tcp_rtt_start(conn, conn->seq);
			next = TCP_SYN_RECEIVED;

			tcp_setup_retransmission(conn);

			/* Close the connection if we do not receive ACK on time.
			 */
			k_work_reschedule_for_queue(&tcp_work_q,
						    &conn->establish_timer,
						    K_MSEC(tcp_max_timeout_ms(conn)));
			verdict = NET_OK;
		} else {
			k_mutex_unlock(&conn->lock);
			return NET_DROP;
		}
		break;
	case TCP_SYN_RECEIVED:
		if (th_ack(th) == conn->seq && th_seq(th) == conn->ack) {
			struct tcp *listener = conn->accepted_conn;
			net_tcp_accept_cb_t accept_cb = NULL;
			struct net_context *context = NULL;

			if (listener != NULL) {
				/* Held until the callback has returned, so that
				 * net_tcp_accept() cannot take the callback
				 * away while it is being called.
				 */
				k_mutex_lock(&listener->lock, K_FOREVER);
				accept_cb = listener->accept_cb;
				context = listener->context;
				keep_alive_param_copy(conn, listener);
			}

			k_work_cancel_delayable(&conn->establish_timer);
			k_work_cancel_delayable(&conn->send_data_timer);
			tcp_rtt_handshake_ack(conn, th_ack(th));
			tcp_conn_ref(conn);
			net_context_set_state(conn->context,
					      NET_CONTEXT_CONNECTED);

			if (accept_cb == NULL) {
				/* In case of no accept_cb registered,
				 * application will not take ownership of the
				 * connection. To prevent connection leak, unref
				 * the TCP context and put the connection into
				 * active close (TCP_FIN_WAIT_1).
				 */
				if (listener != NULL) {
					k_mutex_unlock(&listener->lock);
				}

				net_tcp_put(conn->context, false);
				break;
			}

			memcpy(&conn->context->remote, &conn->dst.sa, sizeof(conn->dst.sa));

			/* Check if v4-mapping-to-v6 needs to be done for
			 * the accepted socket.
			 */
			if (IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6) &&
			    net_context_get_family(conn->context) == NET_AF_INET &&
			    net_context_get_family(context) == NET_AF_INET6 &&
			    !net_context_is_v6only_set(context)) {
				struct net_in6_addr mapped;

				net_ipv6_addr_create_v4_mapped(
					&net_sin(&conn->context->remote)->sin_addr,
					&mapped);
				net_ipaddr_copy(&net_sin6(&conn->context->remote)->sin6_addr,
						&mapped);

				net_sin6(&conn->context->remote)->sin6_family = NET_AF_INET6;

				NET_DBG("[%p] Setting v4 mapped address %s", conn,
					net_sprint_ipv6_addr(&mapped));

				/* Note that we cannot set the local address to IPv6 one
				 * as that is used to match the connection, and not just
				 * for printing. The remote address is only used for
				 * passing it to accept() and printing it by "net conn"
				 * command.
				 */
			}

			/* Report a link-local peer with the index of the
			 * connection's interface as the zone; conn->dst keeps
			 * no zone.
			 */
			if (IS_ENABLED(CONFIG_NET_IPV6) &&
			    conn->context->remote.sa_family == NET_AF_INET6 &&
			    net_ipv6_is_ll_addr(&net_sin6(&conn->context->remote)->sin6_addr)) {
				int ifindex = net_if_get_by_iface(conn->iface);

				if (ifindex > 0 && ifindex <= UINT8_MAX) {
					net_sin6(&conn->context->remote)->sin6_scope_id =
						(uint8_t)ifindex;
				}
			}

			accept_cb(conn->context, &conn->context->remote,
				  net_context_get_family(context) == NET_AF_INET6 ?
				  sizeof(struct net_sockaddr_in6) : sizeof(struct net_sockaddr_in),
				  0, context->user_data);

			k_mutex_unlock(&listener->lock);

			next = TCP_ESTABLISHED;
			conn->send_max = conn->seq;

			tcp_ca_init(conn);

			if (len) {
				verdict = tcp_data_get(conn, pkt, &len);
				if (verdict == NET_OK) {
					/* net_pkt owned by the recv fifo now */
					pkt = NULL;
				}

				conn_ack(conn, + len);
				tcp_out(conn, ACK);
			} else {
				verdict = NET_OK;
			}

			/* ACK for SYN | ACK has been received. This signilizes that
			 * the connection makes a "forward progress".
			 */
			tcp_nbr_reachability_hint(conn);
		}
		break;
	case TCP_SYN_SENT:
		/* if we are in SYN SENT and receive only a SYN without an
		 * ACK , shouldn't we go to SYN RECEIVED state? See Figure
		 * 6 of RFC 793
		 */
		if (FL(&fl, &, SYN | ACK, th && th_ack(th) == conn->seq)) {
			k_work_cancel_delayable(&conn->send_data_timer);
			tcp_rtt_handshake_ack(conn, th_ack(th));
			/* We offered SACK in the SYN; the peer agreed if it
			 * came back in the SYN-ACK.
			 */
			conn->sack_perm = tcp_sack_supported() &&
				conn->recv_options.sack_perm_found;
			conn->isn_peer = th_seq(th);
			conn_ack(conn, th_seq(th) + 1);
			tcp_win_scale_negotiate(conn);
			if (len) {
				verdict = tcp_data_get(conn, pkt, &len);
				if (verdict == NET_OK) {
					/* net_pkt owned by the recv fifo now */
					pkt = NULL;
				}

				conn_ack(conn, + len);
			} else {
				verdict = NET_OK;
			}

			next = TCP_ESTABLISHED;
			conn->send_max = conn->seq;
			net_context_set_state(conn->context,
					      NET_CONTEXT_CONNECTED);
			tcp_ca_init(conn);
			tcp_out(conn, ACK);

			/* The connection semaphore is released *after*
			 * we have changed the connection state. This way
			 * the application can send data and it is queued
			 * properly even if this thread is running in lower
			 * priority.
			 */
			connection_ok = true;

			/* ACK for SYN has been received. This signilizes that
			 * the connection makes a "forward progress".
			 */
			tcp_nbr_reachability_hint(conn);
		} else {
			net_tcp_reply_rst(pkt);
		}

		break;
	case TCP_ESTABLISHED: {
		bool fin = FL(&fl, &, FIN, th_seq(th) == conn->ack);

		/* Whatever we've received, we know that peer is alive, so reset
		 * the keepalive timer.
		 */
		keep_alive_timer_restart(conn);

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
		if (tcp_sack_send_active(conn)) {
			sack_recovering = tcp_sack_in_recovery(conn);
			sack_started = tcp_sack_ack(conn, &sack, th_ack(th), dup_ack);
		} else if (net_tcp_seq_cmp(th_ack(th), conn->seq) == 0) {
			/* Only if there is pending data, increment the duplicate ack count */
			if (conn->send_data_total > 0) {
				/* An ACK with payload or a window update does
				 * not count, and does not reset the count.
				 */
				if (dup_ack) {
					/* Increment the duplicate acc counter,
					 * but maximize the value
					 */
					conn->dup_ack_cnt = MIN(conn->dup_ack_cnt + 1,
						DUPLICATE_ACK_RETRANSMIT_TRHESHOLD + 1);
					tcp_ca_dup_ack(conn);

					/* Limited transmit: send the new data that
					 * the send limits now allow. A send error
					 * does not close the connection here: the
					 * retransmission timer runs, tries again, and
					 * closes the connection after the last retry.
					 */
					if (tcp_ca_limited_transmit(conn)) {
						(void)tcp_send_queued_data(conn);
					}
				}
			} else {
				conn->dup_ack_cnt = 0;
			}

			/* Only do fast retransmit when not already in a resend
			 * state, and only on the duplicate ACK that brings the
			 * count to the threshold: the other ACKs do not change
			 * the count. In fast recovery, a partial ACK resets the
			 * count and resends the first unacknowledged segment
			 * already, and duplicate ACKs do not start the fast
			 * retransmit again (RFC 6582 section 3.2, step 3).
			 * After a fast recovery or an RTO, it starts again
			 * only when the ACKs are past recover (step 2).
			 */
			if (dup_ack && (conn->data_mode == TCP_DATA_MODE_SEND) &&
			    (conn->dup_ack_cnt == DUPLICATE_ACK_RETRANSMIT_TRHESHOLD) &&
			    !tcp_ca_in_fast_recovery(conn) && tcp_ca_ack_past_recover(conn)) {
				/* Apply a fast retransmit */
				tcp_resend_first_unacked(conn);
				tcp_ca_fast_retransmit(conn);
				if (tcp_window_full(conn)) {
					(void)k_sem_take(&conn->tx_sem, K_NO_WAIT);
				}
			}

			/* In fast recovery, also on the duplicate ACK that
			 * started it, send the data not sent before that the
			 * inflated cwnd allows (RFC 5681 section 3.2, step 5).
			 * After an RTO, the data up to recover is sent again
			 * from conn->seq, but no fast recovery starts before
			 * the ACKs are past it. A send error does not close
			 * the connection here: the retransmission timer runs,
			 * tries again, and closes the connection after the
			 * last retry.
			 */
			if (dup_ack && tcp_ca_in_fast_recovery(conn)) {
				(void)tcp_send_queued_data(conn);
			}
		}
#endif
		/* An ACK of new data starts the retransmission timer again
		 * below, also when a zero window has stopped it.
		 */
		NET_ASSERT((conn->send_data_total == 0) || (conn->send_win == 0) ||
			   k_work_delayable_is_pending(&conn->send_data_timer) ||
			   (net_tcp_seq_cmp(th_ack(th), conn->seq) > 0),
			   "conn: %p, Missing a subscription "
				"of the send_data queue timer", conn);

		if (net_tcp_seq_cmp(th_ack(th), conn->seq) > 0) {
			uint32_t len_acked = th_ack(th) - conn->seq;
			bool partial_ack = false;

			NET_DBG("[%p] len_acked=%u", conn, len_acked);

			if ((conn->send_data_total < len_acked) ||
					(tcp_pkt_pull(&conn->send_data, len_acked,
						      conn->send_data_total) < 0)) {
				NET_ERR("[%p] Invalid len_acked=%u "
					"(total=%zu)", conn, len_acked,
					conn->send_data_total);
				net_stats_update_tcp_seg_drop(conn->iface);
				net_tcp_reply_rst(pkt);
				do_close = true;
				close_status = -ECONNRESET;
				break;
			}

#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
			/* New segment, reset duplicate ack counter. With SACK,
			 * tcp_sack_ack() has counted this ACK already.
			 */
			if (!tcp_sack_send_active(conn)) {
				conn->dup_ack_cnt = 0;
			}
#endif
			tcp_rtt_ack(conn, th_ack(th));

			/* The pipe algorithm sets the pace in loss recovery, and
			 * the ACK that ends it leaves cwnd at ssthresh.
			 */
			if (!sack_recovering && !tcp_sack_in_recovery(conn)) {
				partial_ack = tcp_ca_pkts_acked(conn, len_acked);
			}

			conn->send_data_total -= len_acked;
			if (conn->unacked_len < len_acked) {
				conn->unacked_len = 0;
			} else {
				conn->unacked_len -= len_acked;
			}

			if (!tcp_window_full(conn)) {
				k_sem_give(&conn->tx_sem);
			}

			conn_seq(conn, + len_acked);
			net_stats_update_tcp_seg_recv(conn->iface);

			/* Receipt of an acknowledgment that covers a sequence number
			 * not previously acknowledged indicates that the connection
			 * makes a "forward progress".
			 */
			tcp_nbr_reachability_hint(conn);

			conn_send_data_dump(conn);

			/* A partial ACK in fast recovery: the next segment
			 * after the acknowledged data is lost too, so send it
			 * again now, not at the RTO (RFC 6582 section 3.2,
			 * step 3). Then the queued data that cwnd allows
			 * follows below. After an RTO, the data is resent from
			 * conn->seq already.
			 */
			if (partial_ack && (conn->data_mode == TCP_DATA_MODE_SEND)) {
				tcp_resend_first_unacked(conn);
			}

			if (conn->data_mode == TCP_DATA_MODE_RESEND) {
				conn->unacked_len = 0;
				tcp_derive_rto(conn);
			}
			conn->data_mode = TCP_DATA_MODE_SEND;
			if (conn->send_data_total > 0) {
				tcp_setup_retransmission(conn);
			}

			/* We are closing the connection, send a FIN to peer */
			if (conn->in_close && conn->send_data_total == 0) {
				if (fin) {
					/* If FIN was also present in the processed
					 * packet, acknowledge that and jump directly
					 * to TCP_LAST_ACK.
					 */
					conn_ack(conn, + 1);
					next = TCP_LAST_ACK;
					tcp_setup_last_ack_timer(conn);
				} else {
					/* Otherwise, wait for FIN in TCP_FIN_WAIT_1 */
					next = TCP_FIN_WAIT_1;
					k_work_reschedule_for_queue(
						&tcp_work_q, &conn->fin_timer,
						K_MSEC(tcp_close_timeout_ms(conn)));
				}

				tcp_out(conn, FIN | ACK);
				conn_seq(conn, + 1);
				tcp_setup_retransmission(conn);
				verdict = NET_OK;
				keep_alive_timer_stop(conn);
				break;
			}

			ret = tcp_send_queued_data(conn);
			if (ret < 0 && ret != -ENOBUFS) {
				net_tcp_reply_rst(pkt);
				do_close = true;
				close_status = ret;
				verdict = NET_OK;
				break;
			}

			if (tcp_window_full(conn)) {
				(void)k_sem_take(&conn->tx_sem, K_NO_WAIT);
			}
		}

		ret = tcp_sack_recover(conn, sack_started);
		if (ret < 0 && ret != -ENOBUFS) {
			net_tcp_reply_rst(pkt);
			do_close = true;
			close_status = ret;
			verdict = NET_OK;
			break;
		}

		if (th_seq(th) == conn->ack) {
			if (len > 0) {
				bool psh;

data_recv:
				psh = FL(&fl, &, PSH);

				verdict = tcp_data_received(conn, pkt, &len, psh, fin);
				if (verdict == NET_OK) {
					/* net_pkt owned by the recv fifo now */
					pkt = NULL;
				}
			} else {
				/* ACK, no data */
				verdict = NET_OK;
			}
		} else if (net_tcp_seq_greater(conn->ack, th_seq(th))) {
			/* Here must have new data, otherwise the seq_validation
			 * has handled it, like the acknowledgements of keep alive.
			 */
			int32_t new_len = tcp_compute_new_length(conn, th, len, false);

			if (tcp_pkt_trim_data(conn, pkt, len, (size_t)(len - new_len)) == 0) {
				/* Trimming replaces pkt->buffer, so the header
				 * derived on entry no longer points into this
				 * packet.
				 */
				th = th_get(pkt);
				if (th == NULL) {
					verdict = NET_DROP;
					break;
				}

				len = new_len;
				goto data_recv;
			} else {
				tcp_out(conn, ACK);
			}
			verdict = NET_OK;
		} else if (CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT) {
			tcp_out_of_order_data(conn, pkt, len, th_seq(th));
			/* Send out a duplicated ACK */
			if ((len > 0) || FL(&fl, &, FIN)) {
				tcp_out(conn, ACK);
			}

			verdict = NET_OK;
		}

		/* Check if there is any data left to retransmit possibly*/
		if (conn->send_data_total == 0) {
			k_work_cancel_delayable(&conn->send_data_timer);
		}

		/* A lot could have happened to the transmission window check the situation here */
		if (tcp_window_full(conn)) {
			(void)k_sem_take(&conn->tx_sem, K_NO_WAIT);
		} else {
			k_sem_give(&conn->tx_sem);
		}

		/* Finally, after all Data/ACK processing, check for FIN flag. */
		if (fin) {
			keep_alive_timer_stop(conn);
			conn_ack(conn, + 1);
			tcp_out(conn, FIN | ACK);
			conn_seq(conn, + 1);
			tcp_setup_retransmission(conn);
			tcp_setup_last_ack_timer(conn);
			next = TCP_LAST_ACK;
		}

		break;
	}
	case TCP_CLOSE_WAIT:
		/* Half-close is not supported, so do nothing here */
		break;
	case TCP_LAST_ACK:
		if (th_ack(th) == conn->seq) {
			k_work_cancel_delayable(&conn->send_data_timer);
			do_close = true;
			verdict = NET_OK;
			close_status = 0;

			/* Remove the last ack timer if we received it in time */
			tcp_cancel_last_ack_timer(conn);
		}
		break;
	case TCP_CLOSED:
		break;
	case TCP_FIN_WAIT_1: {
		/*
		 * FIN1:
		 * Acknowledge path and sequence path are independent, treat them that way
		 * The table of incoming messages and their destination states:
		 * -   & -   -> TCP_FIN_WAIT_1
		 * FIN & -   -> TCP_CLOSING
		 * -   & ACK -> TCP_FIN_WAIT_2
		 * FIN & ACK -> TCP_TIME_WAIT
		 */
		bool fin_acked = false;

		if (tcp_compute_new_length(conn, th, len, false) > 0) {
			/* We do not implement half closed sockets, therefore
			 * cannot accept new data in after sending our FIN, as
			 * we are in sequence can send a reset now.
			 */
			net_stats_update_tcp_seg_drop(conn->iface);

			k_work_cancel_delayable(&conn->send_data_timer);
			next = tcp_enter_time_wait(conn);

			net_tcp_reply_rst(pkt);
			break;
		}
		if (th_ack(th) == conn->seq) {
			NET_DBG("[%p] FIN acknowledged, going to FIN_WAIT_2 "
				"state seq %u, ack %u",
				conn, conn->seq, conn->ack);
			k_work_cancel_delayable(&conn->send_data_timer);
			fin_acked = true;
			next = TCP_FIN_WAIT_2;
			verdict = NET_OK;
		}

		/*
		 * There can also be data in the message, so compute with the length
		 * of the packet to check the sequence number of the FIN flag with the ACK
		 */
		if (FL(&fl, &, FIN, net_tcp_seq_cmp(th_seq(th) + len, conn->ack) == 0)) {
			conn_ack(conn, + 1);

			/* State path is dependent on if the acknowledge is in */
			if (fin_acked) {
				/* Already acknowledged, we can go further */
				NET_DBG("[%p] FIN received, going to TIME WAIT", conn);

				next = tcp_enter_time_wait(conn);
			} else {
				/* Fin not yet acknowledged, waiting for the ack in CLOSING
				 */
				NET_DBG("[%p] FIN received, going to CLOSING as no "
					"ACK has been received",
					conn);
				next = TCP_CLOSING;
			}
			tcp_out(conn, ACK);
			verdict = NET_OK;
		}
	}
	break;
	case TCP_FIN_WAIT_2:
		/*
		 * FIN2:
		 * Only FIN is relevant in this state, as our FIN was already acknowledged
		 * -   -> TCP_FIN_WAIT_2
		 * FIN -> TCP_TIME_WAIT
		 */

		/* Compute if there is new data after our close */
		if (tcp_compute_new_length(conn, th, len, false) > 0) {
			/* We do not implement half closed sockets, therefore
			 * cannot accept new data in after sending our FIN, as
			 * we are in sequence can send a reset now.
			 */
			net_stats_update_tcp_seg_drop(conn->iface);

			next = tcp_enter_time_wait(conn);

			net_tcp_reply_rst(pkt);
			break;
		}
		/*
		 * There can also be data in the message, so compute with the length
		 * of the packet to check the sequence number of the FIN flag with the ACK
		 */
		if (FL(&fl, &, FIN, net_tcp_seq_cmp(th_seq(th) + len, conn->ack) == 0)) {
			conn_ack(conn, + 1);
			NET_DBG("[%p] FIN received, going to TIME WAIT", conn);

			next = tcp_enter_time_wait(conn);

			verdict = NET_OK;
			tcp_out(conn, ACK);
		}
		break;
	case TCP_CLOSING: {
		/*
		 * Closing:
		 * Our FIN has to be acknowledged
		 * -   -> TCP_CLOSING
		 * ACK -> TCP_TIME_WAIT
		 */
		int32_t new_len = tcp_compute_new_length(conn, th, len, true);

		if (new_len > 0) {
			/* This should not happen here, as no data can be send after
			 * the FIN flag has been send.
			 */
			NET_ERR("[%p] new bytes %u during CLOSING state "
				"sending reset",
				conn, new_len);
			net_stats_update_tcp_seg_drop(conn->iface);

			k_work_cancel_delayable(&conn->send_data_timer);
			next = tcp_enter_time_wait(conn);

			net_tcp_reply_rst(pkt);
			break;
		}

		if (th_ack(th) == conn->seq) {
			NET_DBG("[%p] FIN acknowledged, going to TIME WAIT "
				"state seq %u, ack %u",
				conn, conn->seq, conn->ack);

			k_work_cancel_delayable(&conn->send_data_timer);
			next = tcp_enter_time_wait(conn);

			verdict = NET_OK;
		}
	}
	break;
	case TCP_TIME_WAIT: {
		int32_t new_len = tcp_compute_new_length(conn, th, len, true);

		if (new_len > 0) {
			/* This should not happen here, as no data can be send after
			 * the FIN flag has been send.
			 */
			NET_ERR("[%p] new bytes %u during TIME-WAIT state "
				"sending reset",
				conn, new_len);
			net_stats_update_tcp_seg_drop(conn->iface);

			net_tcp_reply_rst(pkt);
		}
	}
	break;
	default:
		NET_ASSERT(false, "%s is unimplemented", tcp_state_to_str(conn->state, true));
	}

out:
	if (pkt) {
		if (verdict == NET_OK) {
			net_pkt_unref(pkt);
		}

		pkt = NULL;
	}

	if (next) {
		th = NULL;
		conn_state(conn, next);

		if (next == TCP_ESTABLISHED) {
			keep_alive_timer_restart(conn);
		}

		next = 0;

		if (connection_ok) {
			conn->in_connect = false;
			conn->connect_done = true;
			if (conn->connect_cb) {
				conn->connect_cb(conn->context, 0, conn->context->user_data);

				/* Make sure the connect_cb is only called once. */
				conn->connect_cb = NULL;
			}

			k_sem_give(&conn->connect_sem);
		}
	}

	if (conn->context) {
		/* If the conn->context is not set, then the connection was
		 * already closed.
		 */
		conn_handler = (struct net_conn *)conn->context->conn_handler;
	}

	recv_user_data = conn->recv_user_data;
	recv_data_fifo = &conn->recv_data;

	k_mutex_unlock(&conn->lock);

	/* Pass all the received data stored in recv fifo to the application.
	 * This is done like this so that we do not have any connection lock
	 * held.
	 */
	while (conn_handler && atomic_get(&conn->ref_count) > 0 &&
	       (recv_pkt = k_fifo_get(recv_data_fifo, K_NO_WAIT)) != NULL) {
		if (net_context_packet_received(conn_handler, recv_pkt, NULL,
						NULL, recv_user_data) ==
		    NET_DROP) {
			/* Application is no longer there, unref the pkt */
			tcp_pkt_unref(recv_pkt);
		}
	}

	/* Make sure we close the connection only once by checking connection
	 * state.
	 */
	if (do_close && conn->state != TCP_UNUSED && conn->state != TCP_CLOSED) {
		tcp_conn_close(conn, close_status);
	}

	return verdict;
}

/* Active connection close: send FIN and go to FIN_WAIT_1 state */
int net_tcp_put(struct net_context *context, bool force_close)
{
	struct tcp *conn = context->tcp;
	bool linger_abort = false;

	if (!conn) {
		return -ENOENT;
	}

	k_mutex_lock(&conn->lock, K_FOREVER);

	NET_DBG("[%p] %s", conn, conn ? tcp_conn_state(conn, NULL, NULL) : "");
	NET_DBG("[%p] context %p %s", conn, context,
		({ const char *state = net_context_state(context);
					state ? state : "<unknown>"; }));

	if (force_close) {
		k_work_cancel_delayable(&conn->send_data_timer);
		keep_alive_timer_stop(conn);

		k_mutex_unlock(&conn->lock);

		tcp_conn_close(conn, -ENETRESET);

		return 0;
	}

#if defined(CONFIG_NET_CONTEXT_LINGER)
	/* SO_LINGER with a zero timeout requests an abortive close: send a RST
	 * to the peer and tear down the connection immediately, instead of
	 * performing a graceful FIN handshake.
	 */
	linger_abort = context->options.linger.l_onoff != 0 &&
		       context->options.linger.l_linger == 0 &&
		       (conn->state == TCP_ESTABLISHED ||
			conn->state == TCP_SYN_RECEIVED ||
			conn->state == TCP_CLOSE_WAIT);
#endif /* CONFIG_NET_CONTEXT_LINGER */

	if (linger_abort) {
		NET_DBG("[%p] Aborting connection (SO_LINGER)", conn);

		k_work_cancel_delayable(&conn->send_data_timer);
		keep_alive_timer_stop(conn);

		tcp_out(conn, RST);

		/* An established connection holds two references. Like the
		 * graceful close path below, this falls through to the common
		 * tcp_conn_unref() at the end: tcp_conn_close() drops one
		 * reference and the common epilogue drops the other, fully
		 * releasing the (immediately closed) connection.
		 */
		tcp_conn_close(conn, -ECONNRESET);
	} else if (conn->state == TCP_ESTABLISHED ||
		   conn->state == TCP_SYN_RECEIVED) {
#if defined(CONFIG_NET_CONTEXT_LINGER)
		/* SO_LINGER with a non-zero timeout: arm a timer that aborts
		 * the connection with a RST if the graceful close does not
		 * complete within the linger period. The timer is cancelled
		 * once the connection is released (tcp_conn_release()).
		 */
		if (context->options.linger.l_onoff != 0 &&
		    context->options.linger.l_linger > 0) {
			k_work_reschedule_for_queue(
				&tcp_work_q, &conn->linger_timer,
				K_SECONDS(context->options.linger.l_linger));
		}
#endif /* CONFIG_NET_CONTEXT_LINGER */

		/* Send all remaining data if possible. */
		if (conn->send_data_total > 0) {
			NET_DBG("[%p] pending %zu bytes", conn,
				conn->send_data_total);
			conn->in_close = true;

			/* How long to wait until all the data has been sent? */
			k_work_reschedule_for_queue(&tcp_work_q,
						    &conn->send_data_timer,
						    K_MSEC(tcp_cur_rto_ms(conn)));

		} else {
			uint32_t timeout = tcp_close_timeout_ms(conn);

			NET_DBG("[%p] TCP connection in %s close, "
				"not disposing yet (waiting %ums)",
				conn, "active", timeout);
			k_work_reschedule_for_queue(&tcp_work_q,
							&conn->fin_timer,
							K_MSEC(timeout));

			tcp_out(conn, FIN | ACK);
			conn_seq(conn, + 1);
			tcp_setup_retransmission(conn);

			conn_state(conn, TCP_FIN_WAIT_1);

			keep_alive_timer_stop(conn);
		}
	} else if (conn->in_connect && conn->state != TCP_CLOSED && conn->state != TCP_UNUSED) {
		conn->in_connect = false;
		k_sem_give(&conn->connect_sem);
		tcp_conn_close(conn, -ECONNABORTED);
	}

	k_mutex_unlock(&conn->lock);

	tcp_conn_unref(conn);

	return 0;
}

int net_tcp_listen(struct net_context *context, int backlog)
{
	struct tcp *conn = context->tcp;

	if (conn == NULL) {
		return -ENOENT;
	}

	if (backlog <= 0) {
		backlog = 1;
	}

	if (backlog > CONFIG_NET_MAX_CONN) {
		backlog = CONFIG_NET_MAX_CONN;
	}

	(void)atomic_set(&conn->backlog, backlog);

	NET_DBG("[%p] backlog set to %d", conn, backlog);

	/* when created, tcp connections are in state TCP_LISTEN */
	net_context_set_state(context, NET_CONTEXT_LISTENING);

	return 0;
}

int net_tcp_update_recv_wnd(struct net_context *context, int32_t delta)
{
	struct tcp *conn = context->tcp;
	int ret;

	if (!conn) {
		NET_ERR("context->tcp == NULL");
		return -EPROTOTYPE;
	}

	k_mutex_lock(&conn->lock, K_FOREVER);

	ret = tcp_update_recv_wnd((struct tcp *)context->tcp, delta);

	k_mutex_unlock(&conn->lock);

	return ret;
}

int net_tcp_queue(struct net_context *context, const void *data, size_t len,
		  const struct net_msghdr *msg)
{
	struct tcp *conn = context->tcp;
	size_t queued_len = 0;
	int ret = 0;

	if (!conn || conn->state != TCP_ESTABLISHED) {
		return -ENOTCONN;
	}

	k_mutex_lock(&conn->lock, K_FOREVER);

	/* If there is no space to transmit, try at a later time.
	 * The ZWP will make sure the window becomes available at
	 * some point in time.
	 */
	if (tcp_window_full(conn)) {
		ret = -EAGAIN;
		goto out;
	}

	if (msg) {
		len = 0;

		for (int i = 0; i < msg->msg_iovlen; i++) {
			len += msg->msg_iov[i].iov_len;
		}
	}

	/* Queue no more than TX window permits. It's guaranteed at this point
	 * that conn->send_data_total is less than conn->send_win, as it was
	 * verified in tcp_window_full() check above. As the connection mutex
	 * is held, their values shall not change since.
	 */
	len = MIN(conn->send_win - conn->send_data_total, len);

	if (msg) {
		for (int i = 0; i < msg->msg_iovlen; i++) {
			int iovlen = MIN(msg->msg_iov[i].iov_len, len);

			ret = tcp_pkt_append(&conn->send_data,
					     msg->msg_iov[i].iov_base,
					     iovlen);
			if (ret < 0) {
				if (queued_len == 0) {
					goto out;
				} else {
					break;
				}
			}

			queued_len += iovlen;
			len -= iovlen;

			if (len == 0) {
				break;
			}
		}
	} else {
		ret = tcp_pkt_append(&conn->send_data, data, len);
		if (ret < 0) {
			goto out;
		}

		queued_len = len;
	}

	conn->send_data_total += queued_len;

	/* Successfully queued data for transmission. Even if there's a transmit
	 * failure now (out-of-buf case), it can be ignored for now, retransmit
	 * timer will take care of queued data retransmission.
	 */
	ret = tcp_send_queued_data(conn);
	if (ret < 0 && ret != -ENOBUFS) {
		tcp_conn_close(conn, ret);
		goto out;
	}

	if (tcp_window_full(conn)) {
		(void)k_sem_take(&conn->tx_sem, K_NO_WAIT);
	}

	ret = queued_len;
out:
	k_mutex_unlock(&conn->lock);

	return ret;
}

/* net context is about to send out queued data - inform caller only */
int net_tcp_send_data(struct net_context *context, net_context_send_cb_t cb,
		      void *user_data)
{
	if (cb) {
		cb(context, 0, user_data);
	}

	return 0;
}

static int tcp_start_handshake(struct tcp *conn)
{
	int ret;

	/* Start the connection handshake */
	k_mutex_lock(&conn->lock, K_FOREVER);
	tcp_check_sock_options(conn);
	if (IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE)) {
		conn->recv_win_shift = tcp_win_shift(conn->recv_win_max);
	}
	ret = tcp_out_syn(conn, SYN, conn->seq);
	if (ret < 0) {
		k_mutex_unlock(&conn->lock);
		return ret;
	}
	tcp_setup_retransmission(conn);

	conn_seq(conn, + 1);
	tcp_rtt_start(conn, conn->seq);
	conn_state(conn, TCP_SYN_SENT);
	tcp_conn_ref(conn);
	k_mutex_unlock(&conn->lock);

	return 0;
}

/* When connect() is called on a TCP socket, register the socket for incoming
 * traffic with net context and give the TCP packet receiving function, which
 * in turn will call tcp_in() to deliver the TCP packet to the stack
 */
int net_tcp_connect(struct net_context *context,
		    const struct net_sockaddr *remote_addr,
		    struct net_sockaddr *local_addr,
		    uint16_t remote_port, uint16_t local_port,
		    k_timeout_t timeout, net_context_connect_cb_t cb,
		    void *user_data)
{
	struct tcp *conn;
	int ret = 0;

	conn = context->tcp;

	NET_DBG("[%p] context: %p, local: %s, remote: %s", conn, context,
		net_sprint_addr(local_addr->sa_family,
				(const void *)&net_sin6(local_addr)->sin6_addr),
		net_sprint_addr(remote_addr->sa_family,
				(const void *)&net_sin6(remote_addr)->sin6_addr));

	conn->iface = net_context_get_iface(context);
	tcp_derive_rto(conn);

	switch (net_context_get_family(context)) {
		const struct net_in_addr *ip4;
		const struct net_in6_addr *ip6;

	case NET_AF_INET:
		if (!IS_ENABLED(CONFIG_NET_IPV4)) {
			ret = -EINVAL;
			goto out;
		}

		memset(&conn->src, 0, sizeof(struct net_sockaddr_in));
		memset(&conn->dst, 0, sizeof(struct net_sockaddr_in));

		conn->src.sa.sa_family = NET_AF_INET;
		conn->dst.sa.sa_family = NET_AF_INET;

		conn->dst.sin.sin_port = remote_port;
		conn->src.sin.sin_port = local_port;

		/* we have to select the source address here as
		 * net_context_create_ipv4_new() is not called in the packet
		 * output chain
		 */
		if (net_ipv4_is_addr_unspecified(
			&net_sin(local_addr)->sin_addr)) {
			ip4 = net_if_ipv4_select_src_addr(
				net_context_get_iface(context),
				&net_sin(remote_addr)->sin_addr);
			net_ipaddr_copy(&conn->src.sin.sin_addr, ip4);
		} else {
			net_ipaddr_copy(&conn->src.sin.sin_addr,
					&net_sin(local_addr)->sin_addr);
		}
		net_ipaddr_copy(&conn->dst.sin.sin_addr,
				&net_sin(remote_addr)->sin_addr);
		break;

	case NET_AF_INET6:
		if (!IS_ENABLED(CONFIG_NET_IPV6)) {
			ret = -EINVAL;
			goto out;
		}

		memset(&conn->src, 0, sizeof(struct net_sockaddr_in6));
		memset(&conn->dst, 0, sizeof(struct net_sockaddr_in6));

		conn->src.sin6.sin6_family = NET_AF_INET6;
		conn->dst.sin6.sin6_family = NET_AF_INET6;

		conn->dst.sin6.sin6_port = remote_port;
		conn->src.sin6.sin6_port = local_port;

		if (net_ipv6_is_addr_unspecified(
			&net_sin6(local_addr)->sin6_addr)) {
			ip6 = net_if_ipv6_select_src_addr(
				net_context_get_iface(context),
				&net_sin6(remote_addr)->sin6_addr);
			net_ipaddr_copy(&conn->src.sin6.sin6_addr, ip6);
		} else {
			net_ipaddr_copy(&conn->src.sin6.sin6_addr,
					&net_sin6(local_addr)->sin6_addr);
		}
		net_ipaddr_copy(&conn->dst.sin6.sin6_addr,
				&net_sin6(remote_addr)->sin6_addr);
		break;

	default:
		ret = -EPROTONOSUPPORT;
	}

	if (!IS_ENABLED(CONFIG_NET_TEST)) {
		conn->seq = tcp_init_isn(&conn->src.sa, &conn->dst.sa);
	}

	NET_DBG("[%p] src: %s, dst: %s", conn,
		net_sprint_addr(conn->src.sa.sa_family,
				(const void *)&conn->src.sin6.sin6_addr),
		net_sprint_addr(conn->dst.sa.sa_family,
				(const void *)&conn->dst.sin6.sin6_addr));

	net_context_set_state(context, NET_CONTEXT_CONNECTING);

	ret = net_conn_register(net_context_get_proto(context),
				net_context_get_type(context),
				net_context_get_family(context),
				remote_addr, local_addr,
				net_ntohs(remote_port), net_ntohs(local_port),
				context, tcp_recv, context,
				&context->conn_handler);
	if (ret < 0) {
		goto out;
	}

	net_if_addr_ref(conn->iface, conn->src.sa.sa_family,
			conn->src.sa.sa_family == NET_AF_INET ?
			(const void *)&conn->src.sin.sin_addr :
			(const void *)&conn->src.sin6.sin6_addr);
	conn->addr_ref_done = true;

	conn->connect_cb = cb;
	context->user_data = user_data;

	/* Input of a (nonexistent) packet with no flags set will cause
	 * a TCP connection to be established
	 */
	conn->in_connect = true;
	conn->connect_done = false;

	conn->isn = conn->seq;

	ret = tcp_start_handshake(conn);
	if (ret < 0) {
		/* No SYN was sent and tcp_start_handshake() took no reference: without this,
		 * net_tcp_put() unrefs twice and the second unref hits whatever connection took
		 * the freed slot.
		 */
		conn->in_connect = false;
		goto out;
	}

	if (!conn->connect_done && (conn->state == TCP_UNUSED || conn->state == TCP_CLOSED)) {
		if (conn->rst_received) {
			ret = -ECONNREFUSED;
		} else {
			ret = -ENOTCONN;
		}
		goto out;
	} else if ((K_TIMEOUT_EQ(timeout, K_NO_WAIT)) && !conn->connect_done) {
		ret = -EINPROGRESS;
		goto out;
	}

	(void)k_sem_take(&conn->connect_sem, timeout);

	if (!conn->connect_done) {
		if (conn->in_connect) {
			conn->in_connect = false;
			tcp_conn_close(conn, -ETIMEDOUT);
		}

		if (conn->rst_received) {
			ret = -ECONNREFUSED;
		} else {
			ret = -ETIMEDOUT;
		}
		goto out;
	}

	conn->in_connect = false;

out:
	NET_DBG("[%p] ret=%d", conn, ret);

	return ret;
}

int net_tcp_accept(struct net_context *context, net_tcp_accept_cb_t cb,
		   void *user_data)
{
	struct tcp *conn = context->tcp;
	struct net_sockaddr_storage local_addr_storage = { 0 };
	struct net_sockaddr *local_addr = net_sad(&local_addr_storage);
	uint16_t local_port, remote_port;

	if (!conn) {
		return -EINVAL;
	}

	NET_DBG("[%p] context: %p, cb: %p", conn, context, cb);

	if (conn->state != TCP_LISTEN) {
		return -EINVAL;
	}

	/* tcp_in() calls the callback with the lock held */
	k_mutex_lock(&conn->lock, K_FOREVER);
	conn->accept_cb = cb;
	context->user_data = user_data;
	k_mutex_unlock(&conn->lock);

	local_addr->sa_family = net_context_get_family(context);

	switch (local_addr->sa_family) {
		struct net_sockaddr_in *in;
		struct net_sockaddr_in6 *in6;

	case NET_AF_INET:
		if (!IS_ENABLED(CONFIG_NET_IPV4)) {
			return -EINVAL;
		}

		in = (struct net_sockaddr_in *)local_addr;

		if (net_context_is_local_addr_set(context)) {
			net_ipaddr_copy(&in->sin_addr,
					&net_sin(&context->local)->sin_addr);
		}

		in->sin_port =
			net_sin(&context->local)->sin_port;
		local_port = net_ntohs(in->sin_port);
		remote_port = net_ntohs(net_sin(&context->remote)->sin_port);

		break;

	case NET_AF_INET6:
		if (!IS_ENABLED(CONFIG_NET_IPV6)) {
			return -EINVAL;
		}

		in6 = (struct net_sockaddr_in6 *)local_addr;

		if (net_context_is_local_addr_set(context)) {
			net_ipaddr_copy(&in6->sin6_addr,
				&net_sin6(&context->local)->sin6_addr);
		}

		in6->sin6_port =
			net_sin6(&context->local)->sin6_port;
		local_port = net_ntohs(in6->sin6_port);
		remote_port = net_ntohs(net_sin6(&context->remote)->sin6_port);

		break;

	default:
		return -EINVAL;
	}

	/* Remove the temporary connection handler and register
	 * a proper now as we have an established connection.
	 */
	net_conn_unregister(context->conn_handler);

	return net_conn_register(net_context_get_proto(context),
				 net_context_get_type(context),
				 local_addr->sa_family,
				 context->flags & NET_CONTEXT_REMOTE_ADDR_SET ?
				 &context->remote : NULL,
				 local_addr,
				 remote_port, local_port,
				 context, tcp_recv, context,
				 &context->conn_handler);
}

int net_tcp_recv(struct net_context *context, net_context_recv_cb_t cb,
		 void *user_data)
{
	struct tcp *conn = context->tcp;

	NET_DBG("[%p] context: %p, cb: %p, user_data: %p", conn, context, cb, user_data);

	context->recv_cb = cb;

	if (conn) {
		conn->recv_user_data = user_data;
	}

	return 0;
}

int net_tcp_finalize(struct net_pkt *pkt, bool force_chksum)
{
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct net_tcp_hdr);
	struct net_tcp_hdr *tcp_hdr;
	enum net_if_checksum_type type = net_pkt_family(pkt) == NET_AF_INET6 ?
		NET_IF_CHECKSUM_IPV6_TCP : NET_IF_CHECKSUM_IPV4_TCP;

	tcp_hdr = (struct net_tcp_hdr *)net_pkt_get_data(pkt, &tcp_access);
	if (!tcp_hdr) {
		return -ENOBUFS;
	}

	tcp_hdr->chksum = 0U;

	/* Every segment of a block gets its own checksum when it is split */
	if (net_pkt_gso_type(pkt) != NET_GSO_NONE) {
		return net_pkt_set_data(pkt, &tcp_access);
	}

	if (net_if_need_calc_tx_checksum(net_pkt_iface(pkt), type) || force_chksum) {
		int ret;
		uint16_t chksum = 0;

		ret = net_calc_chksum_tcp(pkt, &chksum);
		if (ret < 0) {
			return ret;
		}

		tcp_hdr->chksum = chksum;
		net_pkt_set_chksum_done(pkt, true);
	}

	return net_pkt_set_data(pkt, &tcp_access);
}

struct net_tcp_hdr *net_tcp_input(struct net_pkt *pkt,
				  struct net_pkt_data_access *tcp_access)
{
	struct net_tcp_hdr *tcp_hdr;
	enum net_if_checksum_type type = net_pkt_family(pkt) == NET_AF_INET6 ?
		NET_IF_CHECKSUM_IPV6_TCP : NET_IF_CHECKSUM_IPV4_TCP;

	if (IS_ENABLED(CONFIG_NET_TCP_CHECKSUM) && !net_pkt_is_rx_chksum_ok(pkt) &&
	    (net_if_need_calc_rx_checksum(net_pkt_iface(pkt), type) ||
	     net_pkt_is_ip_reassembled(pkt))) {
		uint16_t chksum = 0;
		int ret;

		ret = net_calc_chksum_tcp(pkt, &chksum);
		if (ret < 0 || chksum != 0U) {
			NET_DBG("DROP: checksum mismatch");
			goto drop;
		}
	}

	tcp_hdr = (struct net_tcp_hdr *)net_pkt_get_data(pkt, tcp_access);
	if (tcp_hdr && !net_pkt_set_data(pkt, tcp_access)) {
		return tcp_hdr;
	}

drop:
	net_stats_update_tcp_seg_chkerr(net_pkt_iface(pkt));
	return NULL;
}

void net_tcp_foreach(net_tcp_cb_t cb, void *user_data)
{
	struct tcp *conn;
	struct tcp *tmp;

	k_mutex_lock(&tcp_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&tcp_conns, conn, tmp, next) {
		/* Keep tcp_lock held while invoking the callback.
		 * tcp_conn_release() removes entries from this list and
		 * frees both conn->context and the conn slab under
		 * tcp_lock, so dropping the lock here would allow a
		 * concurrent release to free the *next* node saved by
		 * the _SAFE iterator, causing a use-after-free when the
		 * loop advances.
		 *
		 * All current callbacks are read-only diagnostics and
		 * never acquire tcp_lock, so holding it is safe.
		 */
		if (atomic_get(&conn->ref_count) > 0) {
			cb(conn, user_data);
		}
	}

	k_mutex_unlock(&tcp_lock);
}

static uint16_t get_ipv6_destination_mtu(struct net_if *iface,
					 const struct net_in6_addr *dest)
{
#if defined(CONFIG_NET_IPV6_PMTU)
	int mtu = net_pmtu_get_mtu((struct net_sockaddr *)&(struct net_sockaddr_in6){
			.sin6_family = NET_AF_INET6,
			.sin6_addr = *dest });

	if (mtu < 0) {
		if (iface != NULL) {
			return net_if_get_mtu(iface);
		}

		return NET_IPV6_MTU;
	}

	return (uint16_t)mtu;
#else
	if (iface != NULL) {
		return net_if_get_mtu(iface);
	}

	return NET_IPV6_MTU;
#endif /* CONFIG_NET_IPV6_PMTU */
}

static uint16_t get_ipv4_destination_mtu(struct net_if *iface,
					 const struct net_in_addr *dest)
{
#if defined(CONFIG_NET_IPV4_PMTU)
	int mtu = net_pmtu_get_mtu((struct net_sockaddr *)&(struct net_sockaddr_in){
			.sin_family = NET_AF_INET,
			.sin_addr = *dest });

	if (mtu < 0) {
		if (iface != NULL) {
			return net_if_get_mtu(iface);
		}

		return NET_IPV4_MTU;
	}

	return (uint16_t)mtu;
#else
	if (iface != NULL) {
		return net_if_get_mtu(iface);
	}

	return NET_IPV4_MTU;
#endif /* CONFIG_NET_IPV4_PMTU */
}

uint32_t net_tcp_get_rto(const struct tcp *conn)
{
	return tcp_cur_rto_ms(conn);
}

uint16_t net_tcp_get_supported_mss(const struct tcp *conn)
{
	net_sa_family_t family = net_context_get_family(conn->context);

	if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		struct net_if *iface = net_context_get_iface(conn->context);
		uint16_t dest_mtu;

		dest_mtu = get_ipv4_destination_mtu(iface, &conn->dst.sin.sin_addr);

		/* Detect MSS based on interface MTU minus "TCP,IP header size" */
		return dest_mtu - NET_IPV4TCPH_LEN;

	} else if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		struct net_if *iface = net_context_get_iface(conn->context);
		uint16_t dest_mtu;

		dest_mtu = get_ipv6_destination_mtu(iface, &conn->dst.sin6.sin6_addr);

		/* Detect MSS based on interface MTU minus "TCP,IP header size" */
		return dest_mtu - NET_IPV6TCPH_LEN;
	}

	return 0;
}

#if defined(CONFIG_NET_TEST)
struct testing_user_data {
	struct net_sockaddr_storage remote;
	uint16_t mtu;
};

static void testing_find_conn(struct tcp *conn, void *user_data)
{
	struct testing_user_data *data = user_data;

	if (IS_ENABLED(CONFIG_NET_IPV6) && data->remote.ss_family == NET_AF_INET6 &&
	    net_ipv6_addr_cmp(&conn->dst.sin6.sin6_addr,
			      &net_sin6(net_sad(&data->remote))->sin6_addr)) {
		if (data->mtu > 0) {
			/* Set it only once */
			return;
		}

		NET_DBG("Found connection %p mtu %u", conn,
			net_tcp_get_supported_mss(conn) + NET_IPV6TCPH_LEN);
		data->mtu = net_tcp_get_supported_mss(conn) + NET_IPV6TCPH_LEN;
		return;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && data->remote.ss_family == NET_AF_INET &&
	    net_ipv4_addr_cmp(&conn->dst.sin.sin_addr,
			      &net_sin(net_sad(&data->remote))->sin_addr)) {
		if (data->mtu > 0) {
			/* Set it only once */
			return;
		}

		NET_DBG("Found connection %p mtu %u", conn,
			net_tcp_get_supported_mss(conn) + NET_IPV4TCPH_LEN);
		data->mtu = net_tcp_get_supported_mss(conn) + NET_IPV4TCPH_LEN;
		return;
	}
}

uint16_t net_tcp_get_mtu(struct net_sockaddr *dst)
{
	struct testing_user_data data = {
		.mtu = 0,
	};
	size_t addrlen;

	/* Copy only the family-specific portion of the address. The caller
	 * may pass a pointer to a net_sockaddr_in / net_sockaddr_in6, which is
	 * smaller than the generic struct net_sockaddr, so copying the whole
	 * struct would read past the end of the caller's object.
	 */
	addrlen = net_family2size(dst->sa_family);
	if (addrlen == 0) {
		return 0;
	}

	memcpy(&data.remote, dst, addrlen);

	net_tcp_foreach(testing_find_conn, &data);

	return data.mtu;
}
#endif /* CONFIG_NET_TEST */

int net_tcp_set_option(struct net_context *context,
		       enum tcp_conn_option option,
		       const void *value, uint32_t len)
{
	int ret = 0;

	NET_ASSERT(context);

	struct tcp *conn = context->tcp;

	NET_ASSERT(conn);

	k_mutex_lock(&conn->lock, K_FOREVER);

	switch (option) {
	case TCP_OPT_NODELAY:
		ret = set_tcp_nodelay(conn, value, len);
		break;
	case TCP_OPT_KEEPALIVE:
		ret = set_tcp_keep_alive(conn, value, len);
		break;
	case TCP_OPT_KEEPIDLE:
		ret = set_tcp_keep_idle(conn, value, len);
		break;
	case TCP_OPT_KEEPINTVL:
		ret = set_tcp_keep_intvl(conn, value, len);
		break;
	case TCP_OPT_KEEPCNT:
		ret = set_tcp_keep_cnt(conn, value, len);
		break;
	case TCP_OPT_QUICKACK:
		ret = set_tcp_quickack(conn, value, len);
		break;
	}

	k_mutex_unlock(&conn->lock);

	return ret;
}

int net_tcp_get_option(struct net_context *context,
		       enum tcp_conn_option option,
		       void *value, uint32_t *len)
{
	int ret = 0;

	NET_ASSERT(context);

	struct tcp *conn = context->tcp;

	NET_ASSERT(conn);

	k_mutex_lock(&conn->lock, K_FOREVER);

	switch (option) {
	case TCP_OPT_NODELAY:
		ret = get_tcp_nodelay(conn, value, len);
		break;
	case TCP_OPT_KEEPALIVE:
		ret = get_tcp_keep_alive(conn, value, len);
		break;
	case TCP_OPT_KEEPIDLE:
		ret = get_tcp_keep_idle(conn, value, len);
		break;
	case TCP_OPT_KEEPINTVL:
		ret = get_tcp_keep_intvl(conn, value, len);
		break;
	case TCP_OPT_KEEPCNT:
		ret = get_tcp_keep_cnt(conn, value, len);
		break;
	case TCP_OPT_QUICKACK:
		ret = get_tcp_quickack(conn, value, len);
		break;
	}

	k_mutex_unlock(&conn->lock);

	return ret;
}

int net_tcp_get_outq(struct net_context *context, int *outq_bytes)
{
	NET_ASSERT(context);

	struct tcp *conn = context->tcp;

	NET_ASSERT(conn);

	if (outq_bytes == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&conn->lock, K_FOREVER);
	*outq_bytes = (int)MIN(conn->send_data_total, (size_t)INT_MAX);
	k_mutex_unlock(&conn->lock);

	return 0;
}

const char *net_tcp_state_str(enum tcp_state state)
{
	return tcp_state_to_str(state, false);
}

struct k_sem *net_tcp_tx_sem_get(struct net_context *context)
{
	struct tcp *conn = context->tcp;

	return &conn->tx_sem;
}

struct k_sem *net_tcp_conn_sem_get(struct net_context *context)
{
	struct tcp *conn = context->tcp;

	return &conn->connect_sem;
}

static bool is_bind_addr_unspecified(struct net_context *context)
{
	struct net_sockaddr_storage local = { 0 };
	net_socklen_t addrlen = sizeof(local);
	bool ret = true;

	if (net_tcp_endpoint_copy(context, net_sad(&local), 0, &addrlen) != 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && local.ss_family == NET_AF_INET) {
		ret = net_ipv4_is_addr_unspecified(&net_sin(net_sad(&local))->sin_addr);
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && local.ss_family == NET_AF_INET6) {
		ret = net_ipv6_is_addr_unspecified(&net_sin6(net_sad(&local))->sin6_addr);
	}

	return ret;
}

static void close_tcp_conn(struct tcp *conn, void *user_data)
{
	struct net_if *iface = user_data;
	struct net_context *context = conn->context;

	if (!net_context_is_used(context)) {
		return;
	}

	if (net_context_get_iface(context) != iface) {
		return;
	}

	if (is_bind_addr_unspecified(context)) {
		return;
	}

	if (conn->state == TCP_CLOSED) {
		return;
	}

	/* net_tcp_put() will handle decrementing refcount on stack's behalf */
	if (net_context_get_state(context) != NET_CONTEXT_LISTENING) {
		net_tcp_put(context, true);
	} else {
		k_mutex_lock(&conn->lock, K_FOREVER);

		if (context->conn_handler) {
			net_conn_unregister(context->conn_handler);
			context->conn_handler = NULL;
		}

		if (conn->accept_cb != NULL) {
			conn->accept_cb(conn->context, NULL, 0, -ENETDOWN, context->user_data);
			conn->accept_cb = NULL;
		}

		k_mutex_unlock(&conn->lock);
	}
}

void net_tcp_close_all_for_iface(struct net_if *iface)
{
	if (IS_ENABLED(CONFIG_NET_TCP_PRESERVE_CONTEXT_STATE_ON_IFACE_DOWN)) {
		NET_INFO("Not closing TCP connections at interface down");
		return;
	}

	net_tcp_foreach(close_tcp_conn, iface);
}

void net_tcp_init(void)
{
#if defined(CONFIG_NET_TC_THREAD_COOPERATIVE)
#define THREAD_PRIORITY K_PRIO_COOP(CONFIG_NET_TCP_WORKER_PRIO)
#else
#define THREAD_PRIORITY K_PRIO_PREEMPT(CONFIG_NET_TCP_WORKER_PRIO)
#endif

	/* Use private workqueue in order not to block the system work queue.
	 */
	k_work_queue_start(&tcp_work_q, work_q_stack,
			   K_KERNEL_STACK_SIZEOF(work_q_stack), THREAD_PRIORITY,
			   NULL);

	k_thread_name_set(tcp_work_q.thread_id, "tcp_work");
	NET_DBG("Workq started. Thread ID: %p", tcp_work_q.thread_id);
}
