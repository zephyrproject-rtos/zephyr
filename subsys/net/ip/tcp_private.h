/*
 * Copyright (c) 2018-2019 Intel Corporation
 * Copyright (c) 2023 Arm Limited (or its affiliates). All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain/gcc.h>

#define is(_a, _b) (strcmp((_a), (_b)) == 0)

#ifndef MIN3
#define MIN3(_a, _b, _c) MIN((_a), MIN((_b), (_c)))
#endif

#define th_sport(_x) UNALIGNED_GET(UNALIGNED_MEMBER_ADDR((_x), th_sport))
#define th_dport(_x) UNALIGNED_GET(UNALIGNED_MEMBER_ADDR((_x), th_dport))
#define th_seq(_x) net_ntohl(UNALIGNED_GET(UNALIGNED_MEMBER_ADDR((_x), th_seq)))
#define th_ack(_x) net_ntohl(UNALIGNED_GET(UNALIGNED_MEMBER_ADDR((_x), th_ack)))

#define th_off(_x) ((_x)->th_off)
#define th_flags(_x) UNALIGNED_GET(UNALIGNED_MEMBER_ADDR((_x), th_flags))
#define th_win(_x) UNALIGNED_GET(UNALIGNED_MEMBER_ADDR((_x), th_win))

#define tcp_slist(_conn, _slist, _op, _type, _link)			\
({									\
	k_mutex_lock(&_conn->lock, K_FOREVER);				\
									\
	sys_snode_t *_node = sys_slist_##_op(_slist);			\
									\
	_type * _x = _node ? CONTAINER_OF(_node, _type, _link) : NULL;	\
									\
	k_mutex_unlock(&_conn->lock);					\
									\
	_x;								\
})

#define tcp_malloc(_size) k_malloc(_size)
#define tcp_calloc(_nmemb, _size) k_calloc(_nmemb, _size)
#define tcp_free(_ptr) k_free(_ptr)

#define TCP_PKT_ALLOC_TIMEOUT K_MSEC(CONFIG_NET_TCP_PKT_ALLOC_TIMEOUT)

#define tcp_pkt_clone(_pkt) net_pkt_clone(_pkt, TCP_PKT_ALLOC_TIMEOUT)
#define tcp_pkt_unref(_pkt) net_pkt_unref(_pkt)

#define tcp_pkt_ref(_pkt) net_pkt_ref(_pkt)
/* The allocation includes a headroom estimate for the IP and TCP headers
 * plus options, so a zero length allocates enough buffer space for a
 * segment without payload.
 */
#define tcp_pkt_alloc(_conn, _len)					\
({									\
	struct net_pkt *_pkt;						\
									\
	_pkt = net_pkt_alloc_with_buffer(				\
		(_conn)->iface,						\
		(_len),							\
		net_context_get_family((_conn)->context),		\
		NET_IPPROTO_TCP,					\
		TCP_PKT_ALLOC_TIMEOUT);					\
									\
	_pkt;								\
})

#define tcp_rx_pkt_alloc(_conn, _len)					\
({									\
	struct net_pkt *_pkt;						\
									\
	if ((_len) > 0) {						\
		_pkt = net_pkt_rx_alloc_with_buffer(			\
			(_conn)->iface,					\
			(_len),						\
			net_context_get_family((_conn)->context),	\
			NET_IPPROTO_TCP,				\
			TCP_PKT_ALLOC_TIMEOUT);				\
	} else {							\
		_pkt = net_pkt_rx_alloc(TCP_PKT_ALLOC_TIMEOUT);		\
	}								\
									\
	_pkt;								\
})

#define tcp_pkt_alloc_no_conn(_iface, _family, _len)			\
({									\
	struct net_pkt *_pkt;						\
									\
	if ((_len) > 0) {						\
		_pkt = net_pkt_alloc_with_buffer(			\
			(_iface), (_len), (_family),			\
			NET_IPPROTO_TCP,				\
			TCP_PKT_ALLOC_TIMEOUT);				\
	} else {							\
		_pkt = net_pkt_alloc(TCP_PKT_ALLOC_TIMEOUT);		\
	}								\
									\
	_pkt;								\
})

#define conn_seq(_conn, _req) (_conn)->seq += (_req)
#define conn_ack(_conn, _req) (_conn)->ack += (_req)

#define NET_TCP_DEFAULT_MSS 536

#define conn_mss(_conn)							\
	MIN((_conn)->recv_options.mss_found ? (_conn)->recv_options.mss	\
					    : NET_TCP_DEFAULT_MSS,	\
	    net_tcp_get_supported_mss(_conn))

#define conn_state(_conn, _s)						\
({									\
	NET_DBG("[%p] %s->%s", _conn,					\
		tcp_state_to_str((_conn)->state, false),		\
		tcp_state_to_str((_s), false));				\
	(_conn)->state = _s;						\
})

#define conn_send_data_dump(_conn)                                             \
	({                                                                     \
		NET_DBG("[%p] total=%zd, unacked_len=%d, "		       \
			"send_win=%u, mss=%hu",                                \
			(_conn), net_pkt_get_len(&(_conn)->send_data),         \
			_conn->unacked_len, _conn->send_win,                   \
			(uint16_t)conn_mss((_conn)));                          \
		NET_DBG("[%p] send_data_timer=%hu, send_data_retries=%hu",     \
			(_conn),                                               \
			(bool)k_ticks_to_ms_ceil32(                            \
				k_work_delayable_remaining_get(                \
					&(_conn)->send_data_timer)),           \
			(_conn)->send_data_retries);                           \
	})

enum pkt_addr {
	TCP_EP_SRC = 1,
	TCP_EP_DST = 0
};

struct tcphdr {
	uint16_t th_sport;
	uint16_t th_dport;
	uint32_t th_seq;
	uint32_t th_ack;
#ifdef CONFIG_LITTLE_ENDIAN
	uint8_t th_x2:4;	/* unused */
	uint8_t th_off:4;	/* data offset, in units of 32-bit words */
#else
	uint8_t th_off:4;
	uint8_t th_x2:4;
#endif
	uint8_t th_flags;
	uint16_t th_win;
	uint16_t th_sum;
	uint16_t th_urp;
} __packed;

enum th_flags {
	FIN = BIT(0),
	SYN = BIT(1),
	RST = BIT(2),
	PSH = BIT(3),
	ACK = BIT(4),
	URG = BIT(5),
	ECN = BIT(6),
	CWR = BIT(7),
};

struct tcp_mss_option {
	uint32_t option;
};

enum tcp_state {
	TCP_UNUSED = 0,
	TCP_CLOSED,
	TCP_LISTEN,
	TCP_SYN_SENT,
	TCP_SYN_RECEIVED,
	TCP_ESTABLISHED,
	TCP_FIN_WAIT_1,
	TCP_FIN_WAIT_2,
	TCP_CLOSE_WAIT,
	TCP_CLOSING,
	TCP_LAST_ACK,
	TCP_TIME_WAIT
};

enum tcp_data_mode {
	TCP_DATA_MODE_SEND = 0,
	TCP_DATA_MODE_RESEND = 1
};

union tcp_endpoint {
	struct net_sockaddr sa;
	struct net_sockaddr_in sin;
	struct net_sockaddr_in6 sin6;
};

/* TCP Option codes */
#define NET_TCP_END_OPT          0
#define NET_TCP_NOP_OPT          1
#define NET_TCP_MSS_OPT          2
#define NET_TCP_WINDOW_SCALE_OPT 3
#define NET_TCP_SACK_PERM_OPT    4
#define NET_TCP_SACK_OPT         5

/* SACK permitted, and one block: kind, len, left edge, right edge. */
#define NET_TCP_SACK_PERM_SIZE   2
#define NET_TCP_SACK_BLOCK_SIZE  8

/* Most blocks a SACK option can carry in 40 bytes of options */
#define NET_TCP_SACK_MAX_BLOCKS  4U

/* TCP Option sizes */
#define NET_TCP_END_SIZE          1
#define NET_TCP_NOP_SIZE          1
#define NET_TCP_MSS_SIZE          4
#define NET_TCP_WINDOW_SCALE_SIZE 3

/* Largest window scale shift count, RFC 7323 section 2.3 */
#define NET_TCP_MAX_WINDOW_SHIFT 14U

/* Largest send or receive window this TCP can use */
#define NET_TCP_MAX_WINDOW						\
	(IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE) ?			\
	 ((uint32_t)UINT16_MAX << NET_TCP_MAX_WINDOW_SHIFT) :		\
	 (uint32_t)UINT16_MAX)

struct tcp_options {
	uint16_t mss;
	uint8_t wnd_shift;
	bool mss_found : 1;
	bool wnd_found : 1;
	bool sack_perm_found : 1;
};

/* A SACK block: the peer holds the data from left up to, but not
 * including, right.
 */
struct tcp_sack_block {
	uint32_t left;
	uint32_t right;
};

/* SACK blocks of a received segment */
struct tcp_sack_blocks {
	struct tcp_sack_block block[NET_TCP_SACK_MAX_BLOCKS];
	uint8_t count;
};

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE

struct tcp_collision_avoidance_reno {
	uint32_t cwnd;
	uint32_t ssthresh;
	uint32_t pending_fast_retransmit_bytes;
	/* "recover" of RFC 6582: send_max at the last fast retransmit or RTO,
	 * and seq - 1 once the ACKs are past it
	 */
	uint32_t recover;
};
#endif

struct tcp;
typedef void (*net_tcp_closed_cb_t)(struct tcp *conn, void *user_data);

struct tcp { /* TCP connection */
	sys_snode_t next;
	struct net_context *context;
	struct net_pkt send_data;
	struct net_buf *queue_recv_data;
	struct net_if *iface;
	void *recv_user_data;
	sys_slist_t send_queue;
	union {
		/* For listening TCP context, a pointer to the accept callback,
		 * which informs the application of an incoming connection.
		 */
		net_tcp_accept_cb_t accept_cb;
		/* For non-listening TCP context, a pointer to the parent
		 * (listening) TCP context. The pointer remains valid until the
		 * application "accepts" the connection (notified by net_tcp_conn_accepted()),
		 * after which the pointer is cleared.
		 */
		struct tcp *accepted_conn;
	};
	net_context_connect_cb_t connect_cb;
#if defined(CONFIG_NET_TEST)
	net_tcp_closed_cb_t test_closed_cb;
	void *test_user_data;
#endif
	struct k_mutex lock;
	struct k_sem connect_sem; /* semaphore for blocking connect */
	struct k_sem tx_sem; /* Semaphore indicating if transfers are blocked . */
	struct k_fifo recv_data;  /* temp queue before passing data to app */
	struct tcp_options recv_options;
	struct tcp_options send_options;
	struct k_work_delayable send_timer;
	struct k_work_delayable recv_queue_timer;
	struct k_work_delayable send_data_timer;
	struct k_work_delayable timewait_timer;
	struct k_work_delayable persist_timer;
	struct k_work_delayable ack_timer;
#if defined(CONFIG_NET_CONTEXT_LINGER)
	struct k_work_delayable linger_timer;
#endif /* CONFIG_NET_CONTEXT_LINGER */
#if defined(CONFIG_NET_TCP_KEEPALIVE)
	struct k_work_delayable keepalive_timer;
#endif /* CONFIG_NET_TCP_KEEPALIVE */
	struct k_work conn_release;

	union {
		/* Because FIN and establish timers are never happening
		 * at the same time, share the timer between them to
		 * save memory.
		 */
		struct k_work_delayable fin_timer;
		struct k_work_delayable establish_timer;
	};
	union tcp_endpoint src;
	union tcp_endpoint dst;
#if defined(CONFIG_NET_TCP_IPV6_ND_REACHABILITY_HINT)
	int64_t last_nd_hint_time;
#endif
	size_t send_data_total;
	int unacked_len;
	atomic_t ref_count;
	atomic_t backlog;
	enum tcp_state state;
	enum tcp_data_mode data_mode;
	uint32_t seq;
	uint32_t isn;
	uint32_t isn_peer;
	uint32_t ack;
#if defined(CONFIG_NET_TCP_KEEPALIVE)
	uint32_t keep_idle;
	uint32_t keep_intvl;
	uint32_t keep_cnt;
	uint32_t keep_cur;
#endif /* CONFIG_NET_TCP_KEEPALIVE */
	uint32_t recv_win_sent;
	uint32_t recv_win_max;
	uint32_t recv_win;
	uint32_t send_win_max;
	uint32_t send_win;
	/* Right edge of the receive window last advertised, used when the
	 * receive window is scaled.
	 */
	uint32_t recv_adv_edge;
	uint16_t recv_since_ack;
	/* Window scale shift counts: send applies to the peer's window,
	 * recv to the window we advertise (Snd.Wind.Shift and Rcv.Wind.Shift
	 * of RFC 7323).
	 */
	uint8_t send_win_shift;
	uint8_t recv_win_shift;
	/* End of the highest sequence number sent, telling new data from
	 * retransmitted data.
	 */
	uint32_t send_max;
	/* RTT estimation of RFC 6298, in milliseconds: srtt is scaled by 8
	 * and rttvar by 4.
	 */
	uint32_t srtt;
	uint32_t rttvar;
	/* Send time and end sequence number of the segment being timed */
	uint32_t rtt_time;
	uint32_t rtt_seq;
	/* RTO derived from the RTT samples, or the initial RTO before the
	 * first sample, without randomization and the backoff counted in
	 * rto_backoff. After a retransmitted SYN or SYN-ACK it holds the
	 * backed off RTO of the handshake, at least 3 seconds, until the
	 * first sample.
	 */
	uint32_t rto;
#ifdef CONFIG_NET_TCP_RANDOMIZED_RTO
	/* Randomization gain of the RTO, scaled by 512 */
	uint16_t rto_gain;
#endif
	/* Number of times the RTO was backed off since the last RTT sample */
	uint8_t rto_backoff;
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	struct tcp_collision_avoidance_reno ca;
#endif
	uint8_t send_data_retries;
#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
	uint8_t dup_ack_cnt;
	/* Window of the last segment from the peer, scaled but not limited
	 * to send_win_max. A duplicate ACK advertises the same window
	 * (RFC 5681, section 2).
	 */
	uint32_t send_win_adv;
#endif
#ifdef CONFIG_NET_TCP_SACK_SEND
	/* SACK scoreboard of RFC 6675: the ranges the peer reported above
	 * seq, sorted and disjoint.
	 */
	struct tcp_sack_block sack_ranges[CONFIG_NET_TCP_SACK_SCOREBOARD];
	/* Loss recovery ends when seq reaches recovery_point */
	uint32_t recovery_point;
	/* End of the data retransmitted in this recovery (HighRxt) */
	uint32_t high_rxt;
	/* A rescue retransmission is allowed once seq is past rescue_rxt */
	uint32_t rescue_rxt;
	/* End of the highest block SACKed, also when it did not fit */
	uint32_t sack_high;
	uint8_t sack_count;
#endif
	uint8_t zwp_retries;
	bool in_connect : 1;
	bool connect_done : 1;
	bool in_close : 1;
#if defined(CONFIG_NET_TCP_KEEPALIVE)
	bool keep_alive : 1;
#endif /* CONFIG_NET_TCP_KEEPALIVE */
	bool tcp_nodelay : 1;
	/* TCP_QUICKACK set to 0: delay the ACK of data with PSH set too */
	bool delay_psh_ack : 1;
	bool addr_ref_done : 1;
	bool rst_received : 1;
	/* Both ends offered SACK during the handshake. */
	bool sack_perm : 1;
	/* Both ends offered window scaling during the handshake. */
	bool win_scale : 1;
	/* A segment is being timed for an RTT sample. */
	bool rtt_pending : 1;
	/* At least one RTT sample was taken. */
	bool rtt_sampled : 1;
#ifdef CONFIG_NET_TCP_SACK_SEND
	/* In SACK-based loss recovery. */
	bool sack_recovery : 1;
	/* An RTO happened: no loss recovery before seq reaches recovery_point. */
	bool sack_rto_hold : 1;
#endif
};

#define _flags(_fl, _op, _mask, _cond)					\
({									\
	bool result = false;						\
									\
	if (UNALIGNED_GET(_fl) && (_cond) &&				\
	    (UNALIGNED_GET(_fl) _op(_mask))) {				\
		UNALIGNED_PUT(UNALIGNED_GET(_fl) & ~(_mask), _fl);	\
		result = true;						\
	}								\
									\
	result;								\
})

#define FL(_fl, _op, _mask, _args...)					\
	_flags(_fl, _op, _mask, sizeof(#_args) > 1 ? _args : true)

typedef void (*net_tcp_cb_t)(struct tcp *conn, void *user_data);

#if defined(CONFIG_NET_TEST)
void tcp_install_close_cb(struct net_context *ctx,
			  net_tcp_closed_cb_t cb,
			  void *user_data);
#endif
