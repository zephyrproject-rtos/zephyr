/* main.c - Application main entry point
 *
 * This is a self-contained test for exercising the TCP protocol stack. Both
 * the server and client side run on ths same device using a DUMMY interface
 * as a loopback of the IP packets.
 *
 */

/*
 * Copyright (c) 2020 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_TCP_LOG_LEVEL);

#include <errno.h>
#include <zephyr/types.h>
#include <stddef.h>
#include <string.h>
#include <zephyr/sys/printk.h>
#include <zephyr/linker/sections.h>
#include <zephyr/tc_util.h>

#include <zephyr/misc/lorem_ipsum.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>

#include "ipv4.h"
#include "ipv6.h"
#include "net_private.h"
#include "tcp_internal.h"
#include "net_stats.h"

#include <zephyr/ztest.h>

#define MY_PORT 4242
#define PEER_PORT 4242

#define LINEARIZE_TCP_FIRST 8
#define LINEARIZE_TCP_REST  (NET_TCPH_LEN - LINEARIZE_TCP_FIRST)
#define LINEARIZE_PAYLOAD   16

/* Data (1280 bytes) to be sent */
static const char lorem_ipsum[] = LOREM_IPSUM;

static struct net_in_addr my_addr  = { { { 192, 0, 2, 1 } } };
static struct net_sockaddr_in my_addr_s = {
	.sin_family = NET_AF_INET,
	.sin_port = net_htons(PEER_PORT),
	.sin_addr = { { { 192, 0, 2, 1 } } },
};

static struct net_in_addr peer_addr  = { { { 192, 0, 2, 2 } } };
static struct net_sockaddr_in peer_addr_s = {
	.sin_family = NET_AF_INET,
	.sin_port = net_htons(PEER_PORT),
	.sin_addr = { { { 192, 0, 2, 2 } } },
};

static struct net_in6_addr my_addr_v6  = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					   0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_sockaddr_in6 my_addr_v6_s = {
	.sin6_family = NET_AF_INET6,
	.sin6_port = net_htons(PEER_PORT),
	.sin6_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
			   0, 0, 0, 0, 0, 0, 0, 0x1 } } },
};

static struct net_in6_addr peer_addr_v6  = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					     0, 0, 0, 0, 0, 0, 0, 0x2 } } };
static struct net_sockaddr_in6 peer_addr_v6_s = {
	.sin6_family = NET_AF_INET6,
	.sin6_port = net_htons(PEER_PORT),
	.sin6_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
			   0, 0, 0, 0, 0, 0, 0, 0x2 } } },
};

static struct net_if *net_iface;
static uint32_t seq;
static uint32_t device_initial_seq;
static uint32_t ack;

static K_SEM_DEFINE(test_sem, 0, 1);
static bool sem;

enum test_state {
	T_SYN = 0,
	T_SYN_ACK,
	T_DATA,
	T_DATA_ACK,
	T_FIN,
	T_FIN_ACK,
	T_FIN_1,
	T_FIN_2,
	T_CLOSING,
	T_RST,
};

static enum test_case_no {
	TEST_CLIENT_IPV4 = 1,
	TEST_CLIENT_IPV6 = 2,
	TEST_SERVER_IPV4 = 3,
	TEST_SERVER_WITH_OPTIONS_IPV4 = 4,
	TEST_SERVER_IPV6 = 5,
	TEST_CLIENT_SYN_RESEND = 6,
	TEST_CLIENT_FIN_WAIT_2_IPV4 = 7,
	TEST_CLIENT_CLOSING_IPV6 = 8,
	TEST_SERVER_RECV_OUT_OF_ORDER_DATA = 9,
	TEST_CLIENT_FIN_WAIT_1_RETRANSMIT_IPV4 = 10,
	TEST_CLIENT_DATA_DURING_FIN_1_IPV4 = 11,
	TEST_CLIENT_SYN_RST_ACK = 12,
	TEST_SERVER_RST_ON_CLOSED_PORT = 13,
	TEST_SERVER_RST_ON_LISTENING_PORT_NO_ACTIVE_CONNECTION = 14,
	TEST_CLIENT_RST_ON_UNEXPECTED_ACK_ON_SYN = 15,
	TEST_CLIENT_CLOSING_FAILURE_IPV6 = 16,
	TEST_CLIENT_FIN_WAIT_2_IPV4_FAILURE = 17,
	TEST_CLIENT_FIN_ACK_WITH_DATA = 18,
	TEST_CLIENT_SEQ_VALIDATION = 19,
	TEST_SERVER_ACK_VALIDATION = 20,
	TEST_SERVER_FIN_ACK_AFTER_DATA = 21,
	TEST_SERVER_RST_ON_CLOSED_PORT_FIN = 22,
	TEST_ADVERTISED_RECV_WINDOW = 23,
	TEST_TCP_PKT_LINEARIZE_FRAG_CHAIN = 24,
	TEST_SERVER_MSS_AFTER_OPTIONS = 25,
	TEST_SERVER_ACK_AT_WINDOW_EDGE = 26,
	TEST_SERVER_SYN_ACK_RESEND = 27,
	TEST_CLIENT_WIN_SCALE = 28,
	TEST_CLIENT_WIN_SCALE_NO_PEER = 29,
	TEST_CLIENT_WIN_SCALE_CLAMP = 30,
	TEST_SERVER_BUF_INHERIT = 31,
	TEST_SERVER_WIN_SCALE = 32,
	TEST_CLIENT_PEER_CLOSE_ON_CONNECT = 33,
	TEST_CLIENT_RTT = 34,
	TEST_SERVER_RTT = 35,
	TEST_CLIENT_SACK = 36,
	TEST_CLIENT_CWND = 37,
	TEST_SERVER_GRO = 38,
	TEST_SERVER_NO_SYN_PROBE = 39,
} test_case_no;

static enum test_state t_state;

static struct k_work_delayable test_server;
static void test_server_timeout(struct k_work *work);

static int tester_send(const struct device *dev, struct net_pkt *pkt);

static void handle_client_test(net_sa_family_t af, struct tcphdr *th);
static void handle_server_test(net_sa_family_t af, struct tcphdr *th);
static void handle_syn_resend(struct net_pkt *pkt, struct tcphdr *th);
static void handle_syn_ack_resend(struct net_pkt *pkt, struct tcphdr *th);
static void handle_win_scale_client(struct net_pkt *pkt, struct tcphdr *th);
static void handle_server_handshake(struct net_pkt *pkt, struct tcphdr *th);
static void handle_rtt_client(struct net_pkt *pkt, struct tcphdr *th);
static void handle_server_rtt(struct tcphdr *th);
static void handle_advertised_recv_window(struct tcphdr *th);
static void handle_syn_rst_ack(net_sa_family_t af, struct tcphdr *th);
static void handle_client_peer_close_on_connect(net_sa_family_t af, struct tcphdr *th);
static void handle_client_fin_wait_2_test(net_sa_family_t af, struct tcphdr *th);
static void handle_client_fin_wait_2_failure_test(net_sa_family_t af, struct tcphdr *th);
static void handle_client_closing_test(net_sa_family_t af, struct tcphdr *th);
static void handle_client_closing_failure_test(net_sa_family_t af, struct tcphdr *th);
static void handle_data_fin1_test(net_sa_family_t af, struct tcphdr *th);
static void handle_data_during_fin1_test(net_sa_family_t af, struct tcphdr *th);
static void handle_server_recv_out_of_order(struct net_pkt *pkt);
static void handle_server_rst_on_closed_port(net_sa_family_t af, struct tcphdr *th);
static void handle_server_rst_on_closed_port_fin(net_sa_family_t af, struct tcphdr *th);
static void handle_server_rst_on_listening_port(net_sa_family_t af, struct tcphdr *th);
static void handle_syn_invalid_ack(net_sa_family_t af, struct tcphdr *th);
static void handle_client_fin_ack_with_data_test(net_sa_family_t af, struct tcphdr *th);
static void handle_client_seq_validation_test(net_sa_family_t af, struct tcphdr *th);
static void handle_server_ack_validation_test(struct net_pkt *pkt);
static void handle_server_fin_ack_after_data_test(net_sa_family_t af, struct tcphdr *th);
static void handle_server_ack_at_window_edge_test(struct tcphdr *th);
static void handle_server_gro(struct tcphdr *th);
static void handle_no_syn_probe(struct tcphdr *th);

static void verify_flags(struct tcphdr *th, uint8_t flags,
			 const char *fun, int line)
{
	if (!(th && FL(&th->th_flags, ==, flags))) {
		zassert_true(false,
			     "%s:%d flags mismatch (0x%04x vs 0x%04x)",
			     fun, line, th->th_flags, flags);
	}
}

#define test_verify_flags(_th, _flags) \
	verify_flags(_th, _flags, __func__, __LINE__)

/* State captured by the tcp_send_cb TX intercept hook (see
 * test_contiguous_tx).
 */
static int send_cb_total_calls;
static int send_cb_data_calls;
static int send_cb_data_frags;
static size_t send_cb_data_payload_len;

struct net_tcp_context {
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

static int net_tcp_dev_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static uint8_t *net_tcp_get_mac(const struct device *dev)
{
	struct net_tcp_context *context = dev->data;

	if (context->mac_addr[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		context->mac_addr[0] = 0x00;
		context->mac_addr[1] = 0x00;
		context->mac_addr[2] = 0x5E;
		context->mac_addr[3] = 0x00;
		context->mac_addr[4] = 0x53;
		context->mac_addr[5] = 0x01;
	}

	return context->mac_addr;
}

static void net_tcp_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_tcp_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, 6, NET_LINK_ETHERNET);

	/* The tester only reads the packets it is given */
	net_if_set_tx_sg_frags(iface, NET_IF_TX_SG_FRAGS_UNLIMITED);
}

struct net_tcp_context net_tcp_context_data;

static DEVICE_API(dummy, net_tcp_if_api) = {
	.iface_api.init = net_tcp_iface_init,
	.send = tester_send,
};

NET_DEVICE_INIT(net_tcp_test, "net_tcp_test",
		net_tcp_dev_init, NULL,
		&net_tcp_context_data, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		&net_tcp_if_api, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);

static void test_sem_give(void)
{
	sem = false;
	k_sem_give(&test_sem);
}

static void test_sem_take(k_timeout_t timeout, int line)
{
	sem = true;

	if (k_sem_take(&test_sem, timeout) != 0) {
		zassert_true(false, "semaphore timed out (line %d)", line);
	}
}

static void test_sem_take_failure(k_timeout_t timeout, int line)
{
	sem = true;

	if (k_sem_take(&test_sem, timeout) == 0) {
		zassert_true(false, "semaphore succeed out (line %d)", line);
	}
}

/* The stack offers SACK permitted when either side of SACK is enabled */
#define TCP_SACK_OFFERED                                                                           \
	(IS_ENABLED(CONFIG_NET_TCP_SACK_RECV) || IS_ENABLED(CONFIG_NET_TCP_SACK_SEND))

/* MSS carried by tcp_options[] */
#define TESTER_MSS 1460

static uint8_t tcp_options[20] = {
	0x02, 0x04, 0x05, 0xb4, /* Max segment */
	0x04, 0x02, /* SACK */
	0x08, 0x0a, 0xc2, 0x7b, 0xef, 0x0f, 0x00, 0x00, 0x00, 0x00, /* Time */
	0x01, /* NOP */
	0x03, 0x03, 0x07 /* Win scale*/ };

/* Window scale shift count carried by tcp_options[] */
#define TESTER_WS_SHIFT 7U

/* Window scale shift count of 15, above the limit of RFC 7323 */
static uint8_t tcp_ws15_options[4] = {
	0x01, /* NOP */
	0x03, 0x03, 0x0f /* Win scale */ };

/* Window scale option on a segment without SYN, which must be ignored */
static uint8_t tcp_ws_late_options[4] = {
	0x01, /* NOP */
	0x03, 0x03, 0x03 /* Win scale */ };

/* Window field the tester advertises */
static uint16_t tester_win = NET_IPV6_MTU;

/* Options a peer sends after the handshake: a single SACK block. */
static uint8_t tcp_sack_options[12] = {
	0x01, 0x01, /* NOP, NOP */
	0x05, 0x0a, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0xc8 /* SACK 100-200 */ };

/* MSS the tester offers in the SACK tests, below the MSS the MTU of the
 * test interface allows
 */
#define TESTER_SACK_MSS 80U

/* Offset of segment n in the SACK tests, with full-sized and with small
 * segments
 */
#define SEG(n) ((n) * TESTER_SACK_MSS)
#define SMALL_SEG(n) ((n) * 20U)

/* Options on the SYN-ACK of the SACK tests */
static uint8_t tcp_sack_syn_options[8] = {
	0x02, 0x04, 0x00, TESTER_SACK_MSS, /* Max segment */
	0x01, 0x01, /* NOP, NOP */
	0x04, 0x02 /* SACK permitted */ };

/* Options on the SYN-ACK of the congestion window tests: no SACK */
static uint8_t tcp_mss_syn_options[4] = {0x02, 0x04, 0x00, TESTER_SACK_MSS /* Max segment */};

/* Options on the other segments of the SACK tests */
static uint8_t tester_sack_opts[4 + (NET_TCP_SACK_MAX_BLOCKS * NET_TCP_SACK_BLOCK_SIZE)];
static uint8_t tester_sack_opts_len;

/* Options the tester puts on the segment it is about to send. */
static uint8_t tester_options(uint8_t flags, const uint8_t **opts)
{
	switch (test_case_no) {
	case TEST_SERVER_WITH_OPTIONS_IPV4:
	case TEST_SERVER_SYN_ACK_RESEND:
		if ((flags & SYN) != 0) {
			*opts = tcp_options;
			return sizeof(tcp_options);
		}
		break;
	case TEST_SERVER_MSS_AFTER_OPTIONS:
		if ((flags & SYN) != 0) {
			*opts = tcp_options;
			return sizeof(tcp_options);
		}

		*opts = tcp_sack_options;
		return sizeof(tcp_sack_options);
	case TEST_CLIENT_WIN_SCALE:
		if ((flags & SYN) != 0) {
			*opts = tcp_options;
			return sizeof(tcp_options);
		}

		*opts = tcp_ws_late_options;
		return sizeof(tcp_ws_late_options);
	case TEST_CLIENT_WIN_SCALE_CLAMP:
		if ((flags & SYN) != 0) {
			*opts = tcp_ws15_options;
			return sizeof(tcp_ws15_options);
		}
		break;
	case TEST_SERVER_WIN_SCALE:
		if ((flags & SYN) != 0) {
			*opts = tcp_options;
			return sizeof(tcp_options);
		}
		break;
	case TEST_CLIENT_SACK:
		if ((flags & SYN) != 0) {
			*opts = tcp_sack_syn_options;
			return sizeof(tcp_sack_syn_options);
		}

		*opts = tester_sack_opts;
		return tester_sack_opts_len;
	case TEST_CLIENT_CWND:
		if ((flags & SYN) != 0) {
			*opts = tcp_mss_syn_options;
			return sizeof(tcp_mss_syn_options);
		}
		break;
	default:
		break;
	}

	*opts = NULL;
	return 0;
}

static struct net_pkt *tester_prepare_tcp_pkt(net_sa_family_t af,
					      uint16_t src_port,
					      uint16_t dst_port,
					      uint8_t flags,
					      const uint8_t *data,
					      size_t len)
{
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct tcphdr);
	struct net_pkt *pkt;
	struct tcphdr *th;
	const uint8_t *opts;
	uint8_t opts_len = tester_options(flags, &opts);
	int ret = -EINVAL;

	/* Allocate buffer */
	pkt = net_pkt_alloc_with_buffer(net_iface,
					sizeof(struct tcphdr) + len + opts_len,
					af, NET_IPPROTO_TCP, K_NO_WAIT);
	if (!pkt) {
		return NULL;
	}

	/* Create IP header */
	if (af == NET_AF_INET) {
		ret = net_ipv4_create(pkt, &peer_addr, &my_addr);
	} else if (af == NET_AF_INET6) {
		ret = net_ipv6_create(pkt, &peer_addr_v6, &my_addr_v6);
	} else {
		goto fail;
	}

	/* Create TCP header */
	if (ret < 0) {
		goto fail;
	}

	th = (struct tcphdr *)net_pkt_get_data(pkt, &tcp_access);
	if (!th) {
		goto fail;
	}

	memset(th, 0U, sizeof(struct tcphdr));

	th->th_sport = src_port;
	th->th_dport = dst_port;

	th->th_off = 5U + opts_len / 4U;

	th->th_flags = flags;
	th->th_win = net_htons(tester_win);
	th->th_seq = net_htonl(seq);

	if (ACK & flags) {
		th->th_ack = net_htonl(ack);
	}

	ret = net_pkt_set_data(pkt, &tcp_access);
	if (ret < 0) {
		goto fail;
	}

	if (opts_len > 0) {
		ret = net_pkt_write(pkt, opts, opts_len);
		if (ret < 0) {
			goto fail;
		}
	}

	if (data && len) {
		ret = net_pkt_write(pkt, data, len);
		if (ret < 0) {
			goto fail;
		}
	}

	net_pkt_cursor_init(pkt);

	if (af == NET_AF_INET) {
		ret = net_ipv4_finalize(pkt, NET_IPPROTO_TCP);
	} else if (af == NET_AF_INET6) {
		ret = net_ipv6_finalize(pkt, NET_IPPROTO_TCP);
	} else {
		goto fail;
	}

	if (ret < 0) {
		goto fail;
	}

	return pkt;
fail:
	net_pkt_unref(pkt);
	return NULL;
}

static struct net_pkt *prepare_syn_packet(net_sa_family_t af, uint16_t src_port,
					  uint16_t dst_port)
{
	return tester_prepare_tcp_pkt(af, src_port, dst_port, SYN, NULL, 0U);
}

static struct net_pkt *prepare_syn_ack_packet(net_sa_family_t af, uint16_t src_port,
					      uint16_t dst_port)
{
	return tester_prepare_tcp_pkt(af, src_port, dst_port, SYN | ACK,
				      NULL, 0U);
}

static struct net_pkt *prepare_rst_ack_packet(net_sa_family_t af, uint16_t src_port,
					      uint16_t dst_port)
{
	return tester_prepare_tcp_pkt(af, src_port, dst_port, RST | ACK,
				      NULL, 0U);
}

static struct net_pkt *prepare_ack_packet(net_sa_family_t af, uint16_t src_port,
					  uint16_t dst_port)
{
	return tester_prepare_tcp_pkt(af, src_port, dst_port, ACK, NULL, 0U);
}

static struct net_pkt *prepare_data_packet(net_sa_family_t af, uint16_t src_port,
					   uint16_t dst_port,
					   const uint8_t *data,
					   size_t len)
{
	return tester_prepare_tcp_pkt(af, src_port, dst_port, PSH | ACK, data,
				      len);
}

static struct net_pkt *prepare_fin_ack_packet(net_sa_family_t af, uint16_t src_port,
					      uint16_t dst_port)
{
	return tester_prepare_tcp_pkt(af, src_port, dst_port, FIN | ACK,
				      NULL, 0U);
}

static struct net_pkt *prepare_fin_packet(net_sa_family_t af, uint16_t src_port,
					  uint16_t dst_port)
{
	return tester_prepare_tcp_pkt(af, src_port, dst_port, FIN, NULL, 0U);
}

static struct net_pkt *prepare_rst_packet(net_sa_family_t af, uint16_t src_port,
					  uint16_t dst_port)
{
	return tester_prepare_tcp_pkt(af, src_port, dst_port, RST, NULL, 0U);
}

static bool is_icmp_pkt(struct net_pkt *pkt)
{
	if (net_pkt_family(pkt) == NET_AF_INET) {
		return NET_IPV4_HDR(pkt)->proto == NET_IPPROTO_ICMP;
	} else {
		return NET_IPV6_HDR(pkt)->nexthdr == NET_IPPROTO_ICMPV6;
	}
}

static int read_tcp_header(struct net_pkt *pkt, struct tcphdr *th)
{
	int ret;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	ret = net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt) +
			   net_pkt_ip_opts_len(pkt));
	if (ret < 0) {
		goto fail;
	}

	ret = net_pkt_read(pkt, th, sizeof(struct tcphdr));
	if (ret < 0) {
		goto fail;
	}

	net_pkt_cursor_init(pkt);

	return 0;
fail:
	return -EINVAL;
}

/*
 * Walk the option list of a received segment. Reports whether SACK permitted
 * was offered, the MSS if one is present (0 otherwise), the window scale
 * shift count if the option is present (-1 otherwise), and the edges of the
 * first SACK block if one is present.
 */
static int read_tcp_options(struct net_pkt *pkt, struct tcphdr *th,
			    bool *sack_perm, uint16_t *mss, int *wnd_shift,
			    uint32_t *left, uint32_t *right)
{
	uint8_t opts[40];
	size_t len = (th->th_off - 5) * 4;
	size_t i = 0;
	int ret;

	*sack_perm = false;
	if (mss != NULL) {
		*mss = 0;
	}
	if (wnd_shift != NULL) {
		*wnd_shift = -1;
	}
	if (left != NULL) {
		*left = 0;
		*right = 0;
	}

	if (len == 0) {
		return 0;
	}

	if (len > sizeof(opts)) {
		return -EINVAL;
	}

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	ret = net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt) +
			   net_pkt_ip_opts_len(pkt) + sizeof(struct tcphdr));
	if (ret < 0) {
		return ret;
	}

	ret = net_pkt_read(pkt, opts, len);
	if (ret < 0) {
		return ret;
	}

	net_pkt_cursor_init(pkt);

	while (i < len) {
		uint8_t kind = opts[i];
		uint8_t opt_len;

		if (kind == NET_TCP_END_OPT) {
			break;
		}

		if (kind == NET_TCP_NOP_OPT) {
			i++;
			continue;
		}

		if (i + 1 >= len) {
			return -EINVAL;
		}

		opt_len = opts[i + 1];
		if (opt_len < 2 || i + opt_len > len) {
			return -EINVAL;
		}

		if (kind == NET_TCP_SACK_PERM_OPT && opt_len == 2) {
			*sack_perm = true;
		} else if (kind == NET_TCP_MSS_OPT && mss != NULL &&
			   opt_len == NET_TCP_MSS_SIZE) {
			*mss = net_ntohs(UNALIGNED_GET(
				(uint16_t *)&opts[i + 2]));
		} else if (kind == NET_TCP_WINDOW_SCALE_OPT && wnd_shift != NULL &&
			   opt_len == NET_TCP_WINDOW_SCALE_SIZE) {
			*wnd_shift = opts[i + 2];
		} else if (kind == NET_TCP_SACK_OPT && left != NULL &&
			   opt_len >= 2 + 8) {
			*left = net_ntohl(UNALIGNED_GET(
				(uint32_t *)&opts[i + 2]));
			*right = net_ntohl(UNALIGNED_GET(
				(uint32_t *)&opts[i + 6]));
		}

		i += opt_len;
	}

	return 0;
}

/* TX intercept hook used by test_contiguous_tx. It exercises the tcp_send_cb
 * branch of tcp_out_ext(), records how the data segment was assembled, and
 * then hands the packet to the normal send path. The hook takes ownership of
 * pkt: net_send_data() consumes the reference on success, and we release it
 * explicitly on failure.
 */
static int test_tcp_send_cb(struct net_pkt *pkt)
{
	struct tcphdr th;
	int ret;

	send_cb_total_calls++;

	if (read_tcp_header(pkt, &th) == 0 && (th.th_flags & PSH)) {
		size_t hdr_len = net_pkt_ip_hdr_len(pkt) +
				 net_pkt_ip_opts_len(pkt) + (th.th_off * 4U);
		struct net_buf *buf = pkt->buffer;
		int frags = 0;

		while (buf != NULL) {
			frags++;
			buf = buf->frags;
		}

		send_cb_data_calls++;
		send_cb_data_frags = frags;
		send_cb_data_payload_len = net_pkt_get_len(pkt) - hdr_len;
	}

	/* Restore the packet state that read_tcp_header() changed before the
	 * packet continues down the send path.
	 */
	net_pkt_set_overwrite(pkt, false);
	net_pkt_cursor_init(pkt);

	ret = net_send_data(pkt);
	if (ret < 0) {
		net_pkt_unref(pkt);
	}

	return ret;
}

/* Data segments sent while seg_hold_on is set, each with a reference held
 * so its payload can be checked after the stack is done with it.
 */
#define SEG_HOLD_MAX 8
static struct net_pkt *seg_held[SEG_HOLD_MAX];
static size_t seg_held_count;
static bool seg_hold_on;

static size_t seg_hdr_len(struct net_pkt *pkt, struct tcphdr *th)
{
	return net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt) + th->th_off * 4U;
}

static void seg_hold(struct net_pkt *pkt, struct tcphdr *th)
{
	if (!seg_hold_on || (net_pkt_get_len(pkt) == seg_hdr_len(pkt, th))) {
		return;
	}

	zassert_true(seg_held_count < SEG_HOLD_MAX, "Too many segments to hold");
	seg_held[seg_held_count++] = net_pkt_ref(pkt);
}

static void seg_release(void)
{
	seg_hold_on = false;

	while (seg_held_count > 0U) {
		net_pkt_unref(seg_held[--seg_held_count]);
	}
}

static int tester_send(const struct device *dev, struct net_pkt *pkt)
{
	struct tcphdr th;
	int ret;

	/* Ignore ICMP explicitly */
	if (is_icmp_pkt(pkt)) {
		return 0;
	}

	ret = read_tcp_header(pkt, &th);
	if (ret < 0) {
		goto fail;
	}

	seg_hold(pkt, &th);

	switch (test_case_no) {
	case TEST_CLIENT_IPV4:
	case TEST_CLIENT_IPV6:
		if (th.th_flags & SYN) {
			bool sack_perm;
			int wnd_shift;

			zassert_ok(read_tcp_options(pkt, &th, &sack_perm,
						    NULL, &wnd_shift, NULL, NULL),
				   "Cannot read TCP options");
			/* SACK is offered only when one side of it is
			 * enabled.
			 */
			zassert_equal(sack_perm, TCP_SACK_OFFERED,
				      "SACK permitted in the SYN does not "
				      "match the SACK configuration");
			zexpect_equal(wnd_shift >= 0,
				      IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE),
				      "Window scale in the SYN does not match "
				      "CONFIG_NET_TCP_WINDOW_SCALE");
		}
		handle_client_test(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_WITH_OPTIONS_IPV4:
		if ((th.th_flags & SYN) && (th.th_flags & ACK)) {
			bool sack_perm;
			int wnd_shift;

			zassert_ok(read_tcp_options(pkt, &th, &sack_perm,
						    NULL, &wnd_shift, NULL, NULL),
				   "Cannot read TCP options");
			/* The peer offered SACK and window scaling; they are
			 * offered back only when enabled here.
			 */
			zassert_equal(sack_perm, TCP_SACK_OFFERED,
				      "SACK permitted in the SYN-ACK does not "
				      "match the SACK configuration");
			zexpect_equal(wnd_shift >= 0,
				      IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE),
				      "Window scale in the SYN-ACK does not "
				      "match CONFIG_NET_TCP_WINDOW_SCALE");
			zexpect_true(wnd_shift <= (int)NET_TCP_MAX_WINDOW_SHIFT,
				     "Window scale shift %d above 14", wnd_shift);
		}
		handle_server_test(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_IPV4:
	case TEST_SERVER_IPV6:
		if ((th.th_flags & SYN) && (th.th_flags & ACK)) {
			bool sack_perm;
			int wnd_shift;

			zassert_ok(read_tcp_options(pkt, &th, &sack_perm,
						    NULL, &wnd_shift, NULL, NULL),
				   "Cannot read TCP options");
			/* The peer did not offer window scaling */
			zexpect_equal(wnd_shift, -1,
				      "Window scale in the SYN-ACK without an offer");
		}
		handle_server_test(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_MSS_AFTER_OPTIONS:
		handle_server_test(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_SYN_RESEND:
		handle_syn_resend(pkt, &th);
		break;
	case TEST_SERVER_SYN_ACK_RESEND:
		handle_syn_ack_resend(pkt, &th);
		break;
	case TEST_CLIENT_WIN_SCALE:
	case TEST_CLIENT_WIN_SCALE_NO_PEER:
	case TEST_CLIENT_WIN_SCALE_CLAMP:
		handle_win_scale_client(pkt, &th);
		break;
	case TEST_SERVER_BUF_INHERIT:
	case TEST_SERVER_WIN_SCALE:
		handle_server_handshake(pkt, &th);
		break;
	case TEST_CLIENT_RTT:
	case TEST_CLIENT_SACK:
	case TEST_CLIENT_CWND:
		handle_rtt_client(pkt, &th);
		break;
	case TEST_SERVER_RTT:
		handle_server_rtt(&th);
		break;
	case TEST_ADVERTISED_RECV_WINDOW:
		handle_advertised_recv_window(&th);
		break;
	case TEST_CLIENT_FIN_WAIT_2_IPV4:
		handle_client_fin_wait_2_test(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_CLOSING_IPV6:
		handle_client_closing_test(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_RECV_OUT_OF_ORDER_DATA:
		handle_server_recv_out_of_order(pkt);
		break;
	case TEST_CLIENT_FIN_WAIT_1_RETRANSMIT_IPV4:
		handle_data_fin1_test(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_DATA_DURING_FIN_1_IPV4:
		handle_data_during_fin1_test(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_SYN_RST_ACK:
		handle_syn_rst_ack(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_PEER_CLOSE_ON_CONNECT:
		handle_client_peer_close_on_connect(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_RST_ON_CLOSED_PORT:
		handle_server_rst_on_closed_port(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_RST_ON_CLOSED_PORT_FIN:
		handle_server_rst_on_closed_port_fin(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_RST_ON_LISTENING_PORT_NO_ACTIVE_CONNECTION:
		handle_server_rst_on_listening_port(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_RST_ON_UNEXPECTED_ACK_ON_SYN:
		handle_syn_invalid_ack(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_CLOSING_FAILURE_IPV6:
		handle_client_closing_failure_test(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_FIN_WAIT_2_IPV4_FAILURE:
		handle_client_fin_wait_2_failure_test(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_FIN_ACK_WITH_DATA:
		handle_client_fin_ack_with_data_test(net_pkt_family(pkt), &th);
		break;
	case TEST_CLIENT_SEQ_VALIDATION:
		handle_client_seq_validation_test(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_ACK_VALIDATION:
		handle_server_ack_validation_test(pkt);
		break;
	case TEST_SERVER_FIN_ACK_AFTER_DATA:
		handle_server_fin_ack_after_data_test(net_pkt_family(pkt), &th);
		break;
	case TEST_SERVER_ACK_AT_WINDOW_EDGE:
		handle_server_ack_at_window_edge_test(&th);
		break;
	case TEST_SERVER_GRO:
		handle_server_gro(&th);
		break;
	case TEST_SERVER_NO_SYN_PROBE:
		handle_no_syn_probe(&th);
		break;
	case TEST_TCP_PKT_LINEARIZE_FRAG_CHAIN:
		/* Ignore RST/response TX while exercising tcp_pkt_linearize(). */
		break;
	default:
		zassert_true(false, "Undefined test case");
	}

	return 0;
fail:
	zassert_true(false, "%s failed", __func__);

	net_pkt_unref(pkt);

	return -EINVAL;
}

/* Initial setup for the tests */
static void *presetup(void)
{
	struct net_if_addr *ifaddr;

	net_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	if (!net_iface) {
		zassert_true(false, "Interface not available");
	}

	ifaddr = net_if_ipv4_addr_add(net_iface, &my_addr, NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		zassert_true(false, "Failed to add IPv4 address");
	}

	ifaddr = net_if_ipv6_addr_add(net_iface, &my_addr_v6, NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		zassert_true(false, "Failed to add IPv6 address");
	}

	k_work_init_delayable(&test_server, test_server_timeout);
	return NULL;
}

static void handle_client_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		/* connection is success */
		t_state = T_DATA;
		test_sem_give();
		return;
	case T_DATA:
		test_verify_flags(th, PSH | ACK);
		seq++;
		ack = ack + 1U;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		t_state = T_FIN;
		test_sem_give();
		break;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		ack = ack + 1U;
		t_state = T_FIN_ACK;
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		break;
	case T_FIN_ACK:
		test_verify_flags(th, ACK);
		test_sem_give();
		return;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	ret = net_recv_data(net_iface, reply);
	if (ret < 0) {
		goto fail;
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

/* Test case scenario IPv4
 *   send SYN,
 *   expect SYN ACK,
 *   send ACK,
 *   send Data,
 *   expect ACK,
 *   send FIN,
 *   expect FIN ACK,
 *   send ACK.
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_ipv4)
{
	struct net_context *ctx;
	uint8_t data = 0x41; /* "A" */
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_IPV4;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL,
				  K_MSEC(100), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to connect to peer");
	}

	/* Peer will release the semaphore after it receives
	 * proper ACK to SYN | ACK
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	ret = net_context_send(ctx, &data, 1, NULL, K_NO_WAIT, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to send data to peer");
	}

	/* Peer will release the semaphore after it sends ACK for data */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);

	/* Peer will release the semaphore after it receives
	 * proper ACK to FIN | ACK
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	/* Connection is in TIME_WAIT state, context will be released
	 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

/* Test case scenario IPv6
 *   send SYN,
 *   expect SYN ACK,
 *   send ACK,
 *   send Data,
 *   expect ACK,
 *   send FIN,
 *   expect FIN ACK,
 *   send ACK.
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_ipv6)
{
	struct net_context *ctx;
	uint8_t data = 0x41; /* "A" */
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_IPV6;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_v6_s,
				  sizeof(struct net_sockaddr_in6),
				  NULL,
				  K_MSEC(100), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to connect to peer");
	}

	/* Peer will release the semaphore after it receives
	 * proper ACK to SYN | ACK
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	ret = net_context_send(ctx, &data, 1, NULL, K_NO_WAIT, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to send data to peer");
	}

	/* Peer will release the semaphore after it sends ACK for data */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);

	/* Peer will release the semaphore after it receives
	 * proper ACK to FIN | ACK
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	/* Connection is in TIME_WAIT state, context will be released
	 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

static void handle_server_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

	switch (t_state) {
	case T_SYN:
		reply = prepare_syn_packet(af, net_htons(MY_PORT),
					   net_htons(PEER_PORT));
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, SYN | ACK);
		seq++;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_ack_packet(af, net_htons(MY_PORT),
					   net_htons(PEER_PORT));
		t_state = T_DATA;
		break;
	case T_DATA:
		reply = prepare_data_packet(af, net_htons(MY_PORT),
					    net_htons(PEER_PORT), "A", 1U);
		t_state = T_DATA_ACK;
		break;
	case T_DATA_ACK:
		test_verify_flags(th, ACK);
		seq++;
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT),
					       net_htons(PEER_PORT));
		t_state = T_FIN;
		break;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		seq++;
		ack++;
		reply = prepare_ack_packet(af, net_htons(MY_PORT),
					   net_htons(PEER_PORT));
		t_state = T_FIN_ACK;
		break;
	case T_FIN_ACK:
		return;
	default:
		zassert_true(false, "%s: unexpected state", __func__);
		return;
	}

	ret = net_recv_data(net_iface, reply);
	if (ret < 0) {
		goto fail;
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

static void test_server_timeout(struct k_work *work)
{
	if (test_case_no == TEST_SERVER_IPV4 ||
	    test_case_no == TEST_SERVER_WITH_OPTIONS_IPV4 ||
	    test_case_no == TEST_SERVER_MSS_AFTER_OPTIONS ||
	    test_case_no == TEST_SERVER_SYN_ACK_RESEND ||
	    test_case_no == TEST_SERVER_RST_ON_CLOSED_PORT ||
	    test_case_no == TEST_SERVER_RST_ON_LISTENING_PORT_NO_ACTIVE_CONNECTION) {
		handle_server_test(NET_AF_INET, NULL);
	} else if (test_case_no == TEST_SERVER_IPV6) {
		handle_server_test(NET_AF_INET6, NULL);
	} else if (test_case_no == TEST_SERVER_RST_ON_CLOSED_PORT_FIN) {
		struct net_pkt *reply;

		/* Inject a FIN-only segment (no ACK) targeting a closed port. */
		reply = prepare_fin_packet(NET_AF_INET, net_htons(MY_PORT),
					   net_htons(PEER_PORT));
		zassert_not_null(reply, "Failed to prepare FIN packet");

		if (net_recv_data(net_iface, reply) < 0) {
			zassert_true(false, "%s failed to inject FIN", __func__);
		}
	} else {
		zassert_true(false, "Invalid test case");
	}
}

static void test_tcp_recv_cb(struct net_context *context,
			     struct net_pkt *pkt,
			     union net_ip_header *ip_hdr,
			     union net_proto_header *proto_hdr,
			     int status,
			     void *user_data)
{
	if (status && status != -ECONNRESET) {
		zassert_true(false, "failed to recv the data");
	}

	if (pkt) {
		net_pkt_unref(pkt);
	}
}

static struct net_context *accepted_ctx;

static void test_tcp_accept_cb(struct net_context *ctx,
			       struct net_sockaddr *addr,
			       net_socklen_t addrlen,
			       int status,
			       void *user_data)
{
	if (status) {
		zassert_true(false, "failed to accept the conn");
	}

	/* set callback on newly created context */
	ctx->recv_cb = test_tcp_recv_cb;
	accepted_ctx = ctx;

	/* Ref the context on the app behalf. */
	net_context_ref(ctx);

	test_sem_give();
}

/* Test case scenario IPv4
 *   Expect SYN
 *   send SYN ACK,
 *   expect ACK,
 *   expect DATA,
 *   send ACK,
 *   expect FIN,
 *   send FIN ACK,
 *   expect ACK.
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_server_ipv4)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_SERVER_IPV4;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_s,
			       sizeof(struct net_sockaddr_in));
	if (ret < 0) {
		zassert_true(false, "Failed to bind net_context");
	}

	ret = net_context_listen(ctx, 1);
	if (ret < 0) {
		zassert_true(false, "Failed to listen on net_context");
	}

	/* Trigger the peer to send SYN */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_accept(ctx, test_tcp_accept_cb, K_FOREVER, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to set accept on net_context");
	}

	/* test_tcp_accept_cb will release the semaphore after successful
	 * connection.
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	/* Trigger the peer to send DATA  */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_recv(accepted_ctx, test_tcp_recv_cb, K_MSEC(200), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to recv data from peer");
	}

	/* Trigger the peer to send FIN after timeout */
	k_work_reschedule(&test_server, K_NO_WAIT);

	/* Let the receiving thread run */
	k_msleep(50);

	net_context_put(ctx);
	net_context_put(accepted_ctx);
}

/* Test case scenario IPv4
 *   Expect SYN with TCP options
 *   send SYN ACK,
 *   expect ACK,
 *   expect DATA,
 *   send ACK,
 *   expect FIN,
 *   send FIN ACK,
 *   expect ACK.
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_server_with_options_ipv4)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_SERVER_WITH_OPTIONS_IPV4;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_s,
			       sizeof(struct net_sockaddr_in));
	if (ret < 0) {
		zassert_true(false, "Failed to bind net_context");
	}

	ret = net_context_listen(ctx, 1);
	if (ret < 0) {
		zassert_true(false, "Failed to listen on net_context");
	}

	/* Trigger the peer to send SYN */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_accept(ctx, test_tcp_accept_cb, K_FOREVER, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to set accept on net_context");
	}

	/* test_tcp_accept_cb will release the semaphore after successful
	 * connection.
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	/* Trigger the peer to send DATA  */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_recv(accepted_ctx, test_tcp_recv_cb, K_MSEC(200), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to recv data from peer");
	}

	/* Trigger the peer to send FIN after timeout */
	k_work_reschedule(&test_server, K_NO_WAIT);

	/* Let the receiving thread run */
	k_msleep(50);

	net_context_put(ctx);
	net_context_put(accepted_ctx);
}

/* The peer negotiates the MSS in the SYN and then adds a SACK block to
 * every later segment. The negotiated MSS must survive those options.
 */
ZTEST(net_tcp, test_server_mss_kept_after_options_ipv4)
{
	struct net_context *ctx;
	struct tcp *conn;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_SERVER_MSS_AFTER_OPTIONS;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_ok(ret, "Failed to get net_context");

	net_context_ref(ctx);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_s,
			       sizeof(struct net_sockaddr_in));
	zassert_ok(ret, "Failed to bind net_context");

	ret = net_context_listen(ctx, 1);
	zassert_ok(ret, "Failed to listen on net_context");

	/* Trigger the peer to send SYN */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_accept(ctx, test_tcp_accept_cb, K_FOREVER, NULL);
	zassert_ok(ret, "Failed to set accept on net_context");

	/* test_tcp_accept_cb will release the semaphore after successful
	 * connection.
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	/* The handshake ACK already carried a SACK block. */
	conn = accepted_ctx->tcp;
	zassert_true(conn->recv_options.mss_found,
		     "MSS from the SYN dropped by the handshake ACK");
	zassert_equal(conn->recv_options.mss, TESTER_MSS,
		      "MSS %u instead of %u after the handshake ACK",
		      conn->recv_options.mss, TESTER_MSS);

	/* Trigger the peer to send DATA with a SACK block */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_recv(accepted_ctx, test_tcp_recv_cb, K_MSEC(200), NULL);
	zassert_ok(ret, "Failed to recv data from peer");

	zassert_true(conn->recv_options.mss_found,
		     "MSS from the SYN dropped by a data segment");
	zassert_equal(conn->recv_options.mss, TESTER_MSS,
		      "MSS %u instead of %u after a data segment",
		      conn->recv_options.mss, TESTER_MSS);
	zassert_equal(conn_mss(conn),
		      MIN(TESTER_MSS, net_tcp_get_supported_mss(conn)),
		      "Connection MSS %u does not follow the negotiated MSS",
		      conn_mss(conn));

	/* Trigger the peer to send FIN after timeout */
	k_work_reschedule(&test_server, K_NO_WAIT);

	/* Let the receiving thread run */
	k_msleep(50);

	net_context_put(ctx);
	net_context_put(accepted_ctx);
}

/* Test case scenario IPv6
 *   Expect SYN
 *   send SYN ACK,
 *   expect ACK,
 *   expect DATA,
 *   send ACK,
 *   expect FIN,
 *   send FIN ACK,
 *   expect ACK.
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_server_ipv6)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_SERVER_IPV6;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_v6_s,
			       sizeof(struct net_sockaddr_in6));
	if (ret < 0) {
		zassert_true(false, "Failed to bind net_context");
	}

	ret = net_context_listen(ctx, 1);
	if (ret < 0) {
		zassert_true(false, "Failed to listen on net_context");
	}

	/* Trigger the peer to send SYN  */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_accept(ctx, test_tcp_accept_cb, K_FOREVER, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to set accept on net_context");
	}

	/* test_tcp_accept_cb will release the semaphore after successful
	 * connection.
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	/* Trigger the peer to send DATA  */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_recv(accepted_ctx, test_tcp_recv_cb, K_MSEC(200), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to recv data from peer");
	}

	/* Trigger the peer to send FIN after timeout */
	k_work_reschedule(&test_server, K_NO_WAIT);

	/* Let the receiving thread run */
	k_msleep(50);

	net_context_put(ctx);
	net_context_put(accepted_ctx);
}

/* Every SYN and SYN-ACK, retransmissions included, has to carry the options
 * of the handshake: the peer may only ever see the retransmitted one.
 */
static void verify_handshake_options(struct net_pkt *pkt, struct tcphdr *th,
				     uint8_t times)
{
	bool sack_perm;
	uint16_t mss;
	int wnd_shift;

	zassert_ok(read_tcp_options(pkt, th, &sack_perm, &mss, &wnd_shift, NULL, NULL),
		   "Cannot read TCP options");
	zexpect_not_equal(mss, 0, "No MSS in handshake segment %u", times);
	zexpect_equal(sack_perm, TCP_SACK_OFFERED,
		      "SACK permitted in handshake segment %u does not match "
		      "the SACK configuration", times);
	zexpect_equal(wnd_shift >= 0, IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE),
		      "Window scale in handshake segment %u does not match "
		      "CONFIG_NET_TCP_WINDOW_SCALE", times);
}

static void handle_syn_resend(struct net_pkt *pkt, struct tcphdr *th)
{
	static uint8_t syn_times;

	test_verify_flags(th, SYN);

	syn_times++;

	verify_handshake_options(pkt, th, syn_times);

	if (syn_times == 2) {
		test_sem_give();
	}
}

/* Test case scenario IPv4
 *   send SYN,
 *   peer doesn't reply SYN ACK,
 *   send SYN again,
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_syn_resend)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_SYN_RESEND;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL,
				  K_MSEC(300 + 50), NULL);

	zassert_true(ret < 0, "Connect on no response from peer");

	/* test handler will release the sem once it receives SYN again */
	test_sem_take(K_MSEC(500), __LINE__);

	net_context_put(ctx);
}

static void handle_syn_ack_resend(struct net_pkt *pkt, struct tcphdr *th)
{
	static uint8_t syn_ack_times;
	struct net_pkt *reply;

	test_verify_flags(th, SYN | ACK);

	syn_ack_times++;

	verify_handshake_options(pkt, th, syn_ack_times);

	if (syn_ack_times < 2) {
		return;
	}

	/* Retransmission seen, drop the half-open connection. */
	seq = 1U;
	reply = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT),
				   net_htons(PEER_PORT));
	zassert_not_null(reply, "Failed to prepare RST packet");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send RST");

	test_sem_give();
}

/* Test case scenario IPv4
 *   send SYN with MSS and SACK permitted,
 *   expect SYN ACK,
 *   do not ACK it,
 *   expect the SYN ACK again, with the same options.
 */
ZTEST(net_tcp, test_server_syn_ack_resend)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_SERVER_SYN_ACK_RESEND;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_equal(ret, 0, "Failed to get net_context");

	net_context_ref(ctx);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_s,
			       sizeof(struct net_sockaddr_in));
	zassert_equal(ret, 0, "Failed to bind net_context");

	ret = net_context_listen(ctx, 1);
	zassert_equal(ret, 0, "Failed to listen on net_context");

	ret = net_context_accept(ctx, test_tcp_accept_cb, K_NO_WAIT, NULL);
	zassert_equal(ret, 0, "Failed to set accept on net_context");

	/* Trigger the peer to send SYN */
	k_work_reschedule(&test_server, K_NO_WAIT);

	/* handle_syn_ack_resend releases the semaphore on the second SYN ACK */
	test_sem_take(K_MSEC(500), __LINE__);

	/* Let the RST be processed */
	k_msleep(50);

	net_context_put(ctx);
}

static uint16_t srv_syn_ack_win;
static int srv_syn_ack_shift;
static uint16_t srv_ack_win;
static uint32_t srv_ack_recv_win;

/* Record the window and the window scale of the SYN-ACK and complete the
 * handshake. In T_DATA_ACK, record the window of the ACK of data.
 */
static void handle_server_handshake(struct net_pkt *pkt, struct tcphdr *th)
{
	struct tcp *conn;
	struct net_pkt *reply;
	bool sack_perm;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN | ACK);
		zassert_ok(read_tcp_options(pkt, th, &sack_perm, NULL, &srv_syn_ack_shift,
					    NULL, NULL),
			   "Cannot read TCP options");
		srv_syn_ack_win = net_ntohs(th->th_win);
		seq++;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_ack_packet(NET_AF_INET, net_htons(MY_PORT), net_htons(PEER_PORT));
		t_state = T_DATA;
		break;
	case T_DATA_ACK:
		test_verify_flags(th, ACK);
		srv_ack_win = net_ntohs(th->th_win);
		conn = accepted_ctx->tcp;
		srv_ack_recv_win = conn->recv_win;
		t_state = T_DATA;
		test_sem_give();
		return;
	default:
		return;
	}

	zassert_not_null(reply, "Failed to prepare ACK");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send ACK");
}

/* Listen with the given buffer sizes, zero for none, send a SYN and return
 * the listening context once the connection is accepted. The accepted
 * context is in accepted_ctx.
 */
static struct net_context *server_accept(enum test_case_no tc, int rcvbuf, int sndbuf)
{
	struct net_context *ctx;
	struct net_pkt *pkt;
	int ret;

	t_state = T_SYN;
	test_case_no = tc;
	seq = ack = 0;
	accepted_ctx = NULL;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_equal(ret, 0, "Failed to get net_context");

	net_context_ref(ctx);

	if (rcvbuf > 0) {
		zassert_ok(net_context_set_option(ctx, NET_OPT_RCVBUF, &rcvbuf, sizeof(rcvbuf)),
			   "Failed to set SO_RCVBUF");
	}

	if (sndbuf > 0) {
		zassert_ok(net_context_set_option(ctx, NET_OPT_SNDBUF, &sndbuf, sizeof(sndbuf)),
			   "Failed to set SO_SNDBUF");
	}

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_s,
			       sizeof(struct net_sockaddr_in));
	zassert_equal(ret, 0, "Failed to bind net_context");

	ret = net_context_listen(ctx, 1);
	zassert_equal(ret, 0, "Failed to listen on net_context");

	ret = net_context_accept(ctx, test_tcp_accept_cb, K_NO_WAIT, NULL);
	zassert_equal(ret, 0, "Failed to set accept on net_context");

	pkt = prepare_syn_packet(NET_AF_INET, net_htons(MY_PORT), net_htons(PEER_PORT));
	zassert_not_null(pkt, "Failed to prepare SYN");
	zassert_ok(net_recv_data(net_iface, pkt), "Failed to send SYN");

	/* test_tcp_accept_cb releases the semaphore */
	test_sem_take(K_MSEC(100), __LINE__);
	zassert_not_null(accepted_ctx, "No connection accepted");

	return ctx;
}

static void server_close(struct net_context *ctx)
{
	struct net_pkt *pkt;

	pkt = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), net_htons(PEER_PORT));
	zassert_not_null(pkt, "Failed to prepare RST");
	zassert_ok(net_recv_data(net_iface, pkt), "Failed to send RST");

	k_msleep(10);

	net_context_put(accepted_ctx);
	net_context_put(ctx);
}

/* Test case scenario IPv4
 *   set SO_RCVBUF and SO_SNDBUF on the listening socket,
 *   send SYN,
 *   expect a SYN ACK that advertises SO_RCVBUF,
 *   expect the accepted connection to use both buffer sizes.
 */
ZTEST(net_tcp, test_server_buf_inherit)
{
	/* Below the window derived from the buffer pools in every scenario */
	const int rcvbuf = 1000;
	const int sndbuf = 1100;
	struct net_context *ctx;
	struct tcp *conn;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_CONTEXT_RCVBUF);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_CONTEXT_SNDBUF);

	ctx = server_accept(TEST_SERVER_BUF_INHERIT, rcvbuf, sndbuf);
	conn = accepted_ctx->tcp;

	zexpect_equal(srv_syn_ack_win, rcvbuf, "SYN-ACK window %u, SO_RCVBUF %d",
		      srv_syn_ack_win, rcvbuf);
	zexpect_equal(conn->recv_win_max, rcvbuf, "Receive window max %u, SO_RCVBUF %d",
		      conn->recv_win_max, rcvbuf);
	zexpect_equal(conn->send_win_max, sndbuf, "Send window max %u, SO_SNDBUF %d",
		      conn->send_win_max, sndbuf);

	server_close(ctx);
}

/* Shift count a TCP offering a window of win bytes has to use */
static int test_win_shift(uint32_t win)
{
	int shift = 0;

	/* The window is rounded up when it is scaled */
	while (shift < (int)NET_TCP_MAX_WINDOW_SHIFT &&
	       DIV_ROUND_UP(win, 1U << shift) > UINT16_MAX) {
		shift++;
	}

	return shift;
}

static struct tcp *ws_conn;
static uint16_t ws_port;
static size_t ws_sent_bytes;
static uint16_t ws_ack_win;
static uint32_t ws_ack_recv_win;

static void handle_win_scale_client(struct net_pkt *pkt, struct tcphdr *th)
{
	struct net_pkt *reply;
	bool sack_perm;
	int wnd_shift;
	int expected_shift;

	zassert_ok(read_tcp_options(pkt, th, &sack_perm, NULL, &wnd_shift, NULL, NULL),
		   "Cannot read TCP options");

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		expected_shift = IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE) ?
				 test_win_shift(ws_conn->recv_win_max) : -1;
		zexpect_equal(wnd_shift, expected_shift,
			      "Window scale %d in the SYN, expected %d",
			      wnd_shift, expected_shift);
		zexpect_equal(net_ntohs(th->th_win), MIN(ws_conn->recv_win, UINT16_MAX),
			      "Window of the SYN is scaled");
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		ws_port = th->th_sport;
		reply = prepare_syn_ack_packet(NET_AF_INET, net_htons(MY_PORT), ws_port);
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		zexpect_equal(wnd_shift, -1, "Window scale on a segment without SYN");
		ws_ack_win = net_ntohs(th->th_win);
		ws_ack_recv_win = ws_conn->recv_win;
		seq++;
		t_state = T_DATA;
		test_sem_give();
		return;
	case T_DATA:
		/* Count what the stack sends, acknowledge nothing */
		ws_sent_bytes += net_pkt_get_len(pkt) - net_pkt_ip_hdr_len(pkt) -
				 net_pkt_ip_opts_len(pkt) - th->th_off * 4U;
		return;
	case T_DATA_ACK:
		test_verify_flags(th, ACK);
		ws_ack_win = net_ntohs(th->th_win);
		ws_ack_recv_win = ws_conn->recv_win;
		t_state = T_DATA;
		test_sem_give();
		return;
	default:
		zassert_true(false, "%s: unexpected state", __func__);
		return;
	}

	zassert_ok(net_recv_data(net_iface, reply), "Failed to send reply");
}

/* Connect to the tester, which answers the SYN with the options of the test
 * case, and return once the handshake is complete. SO_RCVBUF is set before
 * connecting unless rcvbuf is zero.
 */
static struct net_context *win_scale_connect_rcvbuf(enum test_case_no tc, uint16_t win,
						    int rcvbuf)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = tc;
	seq = ack = 0;
	tester_win = win;
	ws_sent_bytes = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_equal(ret, 0, "Failed to get net_context");

	net_context_ref(ctx);
	ws_conn = ctx->tcp;

	if (rcvbuf > 0) {
		zassert_ok(net_context_set_option(ctx, NET_OPT_RCVBUF, &rcvbuf, sizeof(rcvbuf)),
			   "Failed to set SO_RCVBUF");
	}

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in), NULL, K_MSEC(100), NULL);
	zassert_equal(ret, 0, "Failed to connect to peer");

	/* The tester releases the semaphore on the ACK of the handshake */
	test_sem_take(K_MSEC(100), __LINE__);

	return ctx;
}

static struct net_context *win_scale_connect(enum test_case_no tc, uint16_t win)
{
	return win_scale_connect_rcvbuf(tc, win, 0);
}

/* Send a segment without SYN, so the stack takes the tester's window from a
 * segment that is scaled.
 */
static void win_scale_send_ack(void)
{
	struct net_pkt *reply;

	reply = prepare_ack_packet(NET_AF_INET, net_htons(MY_PORT), ws_port);
	zassert_not_null(reply, "Failed to prepare ACK");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send ACK");

	k_msleep(10);
}

static void win_scale_close(struct net_context *ctx)
{
	struct net_pkt *reply;

	reply = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), ws_port);
	zassert_not_null(reply, "Failed to prepare RST");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send RST");

	k_msleep(10);

	net_context_put(ctx);
	tester_win = NET_IPV6_MTU;
}

/* Test case scenario IPv4
 *   send SYN with window scale,
 *   expect SYN ACK with window scale,
 *   send ACK with a window field that is scaled,
 *   expect both shift counts in use, the peer's window scaled and the window
 *   scale option on the later segment ignored.
 */
ZTEST(net_tcp, test_client_win_scale)
{
	struct net_context *ctx;
	struct tcp *conn;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_WINDOW_SCALE);

	ctx = win_scale_connect(TEST_CLIENT_WIN_SCALE, 1000U);
	conn = ctx->tcp;

	zexpect_true(conn->win_scale, "Window scaling not in use");
	zexpect_equal(conn->send_win_shift, TESTER_WS_SHIFT, "Wrong send shift %u",
		      conn->send_win_shift);
	zexpect_equal(conn->recv_win_shift, test_win_shift(conn->recv_win_max),
		      "Wrong receive shift %u", conn->recv_win_shift);
	zexpect_equal(ws_ack_win,
		      DIV_ROUND_UP(ws_ack_recv_win, 1U << conn->recv_win_shift),
		      "ACK window %u for a window of %u", ws_ack_win, ws_ack_recv_win);

	win_scale_send_ack();

	zexpect_equal(conn->send_win_shift, TESTER_WS_SHIFT,
		      "Window scale on a segment without SYN was used");
	zexpect_equal(conn->send_win, MIN(1000U << TESTER_WS_SHIFT, conn->send_win_max),
		      "Send window %u not scaled", conn->send_win);

	win_scale_close(ctx);
}

/* Test case scenario IPv4
 *   send SYN, with window scale when enabled,
 *   expect SYN ACK without window scale,
 *   expect no scaling in either direction and a receive window that fits
 *   the 16 bit window field.
 */
ZTEST(net_tcp, test_client_win_scale_no_peer)
{
	struct net_context *ctx;
	struct tcp *conn;

	ctx = win_scale_connect(TEST_CLIENT_WIN_SCALE_NO_PEER, 1000U);
	conn = ctx->tcp;

	zexpect_false(conn->win_scale, "Window scaling in use without an offer");
	zexpect_equal(conn->send_win_shift, 0U, "Send shift without an offer");
	zexpect_equal(conn->recv_win_shift, 0U, "Receive shift without an offer");
	zexpect_true(conn->recv_win_max <= UINT16_MAX, "Receive window %u above 16 bits",
		     conn->recv_win_max);
	zexpect_equal(ws_ack_win, ws_ack_recv_win, "ACK window %u for a window of %u",
		      ws_ack_win, ws_ack_recv_win);

	win_scale_send_ack();

	zexpect_equal(conn->send_win, 1000U, "Send window %u scaled", conn->send_win);

	win_scale_close(ctx);
}

/* Test case scenario IPv4
 *   send SYN with window scale,
 *   expect SYN ACK with a shift count of 15,
 *   expect a shift count of 14 to be used.
 */
ZTEST(net_tcp, test_client_win_scale_clamp)
{
	struct net_context *ctx;
	struct tcp *conn;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_WINDOW_SCALE);

	ctx = win_scale_connect(TEST_CLIENT_WIN_SCALE_CLAMP, 1000U);
	conn = ctx->tcp;

	zexpect_equal(conn->send_win_shift, NET_TCP_MAX_WINDOW_SHIFT,
		      "Send shift %u not limited to 14", conn->send_win_shift);

	win_scale_close(ctx);
}

/* Test case scenario IPv4
 *   connect with window scaling,
 *   send one byte, so the receive window is not a multiple of the scale,
 *   expect an ACK whose window is rounded up, not down,
 *   send RST right after the receive window but within the advertised one,
 *   expect it to be accepted as in window.
 */
ZTEST(net_tcp, test_client_win_scale_round_up)
{
	struct net_context *ctx;
	struct tcp *conn;
	struct net_pkt *reply;
	uint32_t scale;
	int rsterr;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_WINDOW_SCALE);

	ctx = win_scale_connect(TEST_CLIENT_WIN_SCALE, 1000U);
	conn = ctx->tcp;
	scale = 1U << conn->recv_win_shift;
	if (scale == 1U) {
		/* The receive window fits 16 bits, nothing is rounded */
		win_scale_close(ctx);
		ztest_test_skip();
	}

	zassert_ok(net_context_recv(ctx, test_tcp_recv_cb, K_NO_WAIT, NULL),
		   "Failed to set the receive callback");

	t_state = T_DATA_ACK;
	reply = prepare_data_packet(NET_AF_INET, net_htons(MY_PORT), ws_port, "A", 1U);
	zassert_not_null(reply, "Failed to prepare data");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send data");

	/* The tester releases the semaphore on the ACK of the data */
	test_sem_take(K_MSEC(100), __LINE__);
	seq++;

	zassert_not_equal(ws_ack_recv_win % scale, 0U,
			  "Receive window %u is a multiple of the scale", ws_ack_recv_win);
	zexpect_equal(ws_ack_win, DIV_ROUND_UP(ws_ack_recv_win, scale),
		      "ACK window %u for a window of %u, scale %u", ws_ack_win,
		      ws_ack_recv_win, scale);

	rsterr = GET_STAT(net_iface, tcp.rsterr);
	seq += ws_ack_recv_win;
	reply = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), ws_port);
	zassert_not_null(reply, "Failed to prepare RST");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send RST");
	k_msleep(10);
	zexpect_equal(GET_STAT(net_iface, tcp.rsterr), rsterr,
		      "RST within the advertised window was dropped");

	/* Close with an RST at the left edge in case the one above was dropped */
	seq -= ws_ack_recv_win;
	win_scale_close(ctx);
}

/* Test case scenario IPv4
 *   connect with window scaling and a peer window above 64 KB,
 *   queue data until the window is full,
 *   expect more than 64 KB on the wire without an ACK.
 *
 * Without congestion avoidance only the windows limit the data in flight.
 */
ZTEST(net_tcp, test_client_win_scale_in_flight)
{
	static uint8_t data[1024];
	struct net_context *ctx;
	struct tcp *conn;
	size_t queued = 0;
	int no_delay = 1;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_WINDOW_SCALE);
	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

	ctx = win_scale_connect(TEST_CLIENT_WIN_SCALE, 1000U);
	conn = ctx->tcp;
	zassert_true(conn->send_win_max > UINT16_MAX, "Send window %u fits 16 bits",
		     conn->send_win_max);

	win_scale_send_ack();
	zassert_true(conn->send_win > UINT16_MAX, "Send window %u fits 16 bits",
		     conn->send_win);

	/* Send the last partial segment too, without waiting for an ACK */
	zassert_ok(net_tcp_set_option(ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Failed to disable Nagle");

	do {
		ret = net_context_send(ctx, data, sizeof(data), NULL, K_NO_WAIT, NULL);
		if (ret > 0) {
			queued += ret;
		}
	} while (ret > 0);

	/* Less than the retransmission timeout, so nothing is sent twice */
	k_msleep(20);

	zexpect_true(ws_sent_bytes > UINT16_MAX, "Only %zu bytes sent", ws_sent_bytes);
	zexpect_equal(ws_sent_bytes, queued, "%zu bytes sent of %zu queued", ws_sent_bytes,
		      queued);

	win_scale_close(ctx);
}

/* Test case scenario IPv4
 *   connect, with and without window scaling from the peer,
 *   raise SO_RCVBUF above what the receive shift can express,
 *   expect the receive window limited to 65535 << shift.
 */
ZTEST(net_tcp, test_client_win_scale_rcvbuf_after_handshake)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t limit;
	int rcvbuf;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_WINDOW_SCALE);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_CONTEXT_RCVBUF);

	/* Peer without window scaling: the window has to fit 16 bits */
	ctx = win_scale_connect(TEST_CLIENT_WIN_SCALE_NO_PEER, 1000U);
	conn = ctx->tcp;
	rcvbuf = (int)((uint32_t)UINT16_MAX << 2);
	zassert_ok(net_context_set_option(ctx, NET_OPT_RCVBUF, &rcvbuf, sizeof(rcvbuf)),
		   "Failed to set SO_RCVBUF");
	/* The option is applied when the next segment arrives */
	win_scale_send_ack();
	zexpect_equal(conn->recv_win_max, UINT16_MAX, "Receive window max %u without scaling",
		      conn->recv_win_max);
	zexpect_true(conn->recv_win <= UINT16_MAX, "Receive window %u without scaling",
		     conn->recv_win);
	win_scale_close(ctx);

	/* Peer with window scaling: the window is limited by our shift */
	ctx = win_scale_connect(TEST_CLIENT_WIN_SCALE, 1000U);
	conn = ctx->tcp;
	limit = (uint32_t)UINT16_MAX << conn->recv_win_shift;
	rcvbuf = (int)(limit + 4096U);
	zassert_ok(net_context_set_option(ctx, NET_OPT_RCVBUF, &rcvbuf, sizeof(rcvbuf)),
		   "Failed to set SO_RCVBUF");
	win_scale_send_ack();
	zexpect_equal(conn->recv_win_max, limit, "Receive window max %u, limit %u",
		      conn->recv_win_max, limit);
	zexpect_true(conn->recv_win <= limit, "Receive window %u, limit %u", conn->recv_win,
		     limit);
	win_scale_close(ctx);
}

/* Test case scenario IPv4
 *   set SO_RCVBUF above 64 KB before connecting,
 *   send SYN with the window scale for SO_RCVBUF,
 *   expect SYN ACK with window scale,
 *   expect the receive shift and window to follow SO_RCVBUF.
 */
ZTEST(net_tcp, test_client_win_scale_rcvbuf_before_connect)
{
	/* Needs a larger shift than the default window of the scenario */
	const int rcvbuf = 400000;
	struct net_context *ctx;
	struct tcp *conn;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_WINDOW_SCALE);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_CONTEXT_RCVBUF);

	ctx = win_scale_connect_rcvbuf(TEST_CLIENT_WIN_SCALE, 1000U, rcvbuf);
	conn = ctx->tcp;

	zexpect_true(conn->win_scale, "Window scaling not in use");
	zexpect_equal(conn->recv_win_max, rcvbuf, "Receive window max %u, SO_RCVBUF %d",
		      conn->recv_win_max, rcvbuf);
	zexpect_equal(conn->recv_win_shift, test_win_shift(rcvbuf), "Wrong receive shift %u",
		      conn->recv_win_shift);
	zexpect_equal(ws_ack_win,
		      DIV_ROUND_UP(ws_ack_recv_win, 1U << conn->recv_win_shift),
		      "ACK window %u for a window of %u", ws_ack_win, ws_ack_recv_win);

	win_scale_close(ctx);
}

/* Test case scenario IPv4
 *   set SO_RCVBUF above 64 KB on the listening socket,
 *   send SYN with window scale,
 *   expect SYN ACK with the window scale for SO_RCVBUF and a window that is
 *   not scaled,
 *   send ACK with a window field that is scaled,
 *   send data,
 *   expect both shift counts in use and the window of the ACK scaled.
 */
ZTEST(net_tcp, test_server_win_scale)
{
	const int rcvbuf = 400000;
	struct net_context *ctx;
	struct net_pkt *pkt;
	struct tcp *conn;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_WINDOW_SCALE);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_CONTEXT_RCVBUF);

	ctx = server_accept(TEST_SERVER_WIN_SCALE, rcvbuf, 0);
	conn = accepted_ctx->tcp;

	zexpect_equal(srv_syn_ack_shift, test_win_shift(rcvbuf),
		      "Window scale %d in the SYN-ACK", srv_syn_ack_shift);
	zexpect_equal(srv_syn_ack_win, UINT16_MAX, "SYN-ACK window %u", srv_syn_ack_win);
	zexpect_true(conn->win_scale, "Window scaling not in use");
	zexpect_equal(conn->send_win_shift, TESTER_WS_SHIFT, "Wrong send shift %u",
		      conn->send_win_shift);
	zexpect_equal(conn->recv_win_shift, test_win_shift(rcvbuf), "Wrong receive shift %u",
		      conn->recv_win_shift);
	zexpect_equal(conn->recv_win_max, rcvbuf, "Receive window max %u, SO_RCVBUF %d",
		      conn->recv_win_max, rcvbuf);
	zexpect_equal(conn->send_win,
		      MIN((uint32_t)tester_win << TESTER_WS_SHIFT, conn->send_win_max),
		      "Send window %u not scaled", conn->send_win);

	zassert_ok(net_context_recv(accepted_ctx, test_tcp_recv_cb, K_NO_WAIT, NULL),
		   "Failed to set the receive callback");

	t_state = T_DATA_ACK;
	pkt = prepare_data_packet(NET_AF_INET, net_htons(MY_PORT), net_htons(PEER_PORT), "A",
				  1U);
	zassert_not_null(pkt, "Failed to prepare data");
	zassert_ok(net_recv_data(net_iface, pkt), "Failed to send data");

	/* handle_server_handshake releases the semaphore on the ACK of the data */
	test_sem_take(K_MSEC(100), __LINE__);
	seq++;

	zexpect_true(srv_ack_recv_win > UINT16_MAX, "Receive window %u fits 16 bits",
		     srv_ack_recv_win);
	zexpect_equal(srv_ack_win,
		      DIV_ROUND_UP(srv_ack_recv_win, 1U << conn->recv_win_shift),
		      "ACK window %u for a window of %u", srv_ack_win, srv_ack_recv_win);

	server_close(ctx);
}

/* State of the RTT tests. The tester answers each segment after
 * rtt_delay_ms, and drops the next segment when rtt_drop_next is set.
 */
static struct net_pkt *rtt_reply;
static bool rtt_reply_give_sem;
static uint32_t rtt_delay_ms;
static bool rtt_drop_next;
static uint16_t rtt_port;
static bool rtt_seen_data;
static uint32_t rtt_last_seq;
static size_t rtt_last_len;
static uint32_t rtt_last_time;
static uint32_t rtt_rexmit;
static uint32_t rtt_rexmit_interval;
/* The tester answers no data while set; the test sends the ACKs itself */
static bool rtt_hold;
static uint32_t rtt_segments;
/* Sequence number and length of the first data segments since rtt_segments
 * was cleared
 */
static uint32_t rtt_tx_seq[16];
static uint32_t rtt_tx_len[16];
/* The stack sent a RST */
static bool rtt_rst_seen;
/* SACK block of the last ACK without data the stack sent, 0 and 0 if none */
static uint32_t rtt_ack_sack_left;
static uint32_t rtt_ack_sack_right;

static void rtt_reply_send(struct k_work *work)
{
	struct net_pkt *reply = rtt_reply;

	ARG_UNUSED(work);

	rtt_reply = NULL;
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send reply");

	if (rtt_reply_give_sem) {
		test_sem_give();
	}
}

static K_WORK_DELAYABLE_DEFINE(rtt_reply_work, rtt_reply_send);

/* Send the reply after rtt_delay_ms, and release the semaphore after it
 * when give_sem is set.
 */
static void rtt_reply_after(struct net_pkt *reply, bool give_sem)
{
	zassert_not_null(reply, "Failed to prepare reply");
	zassert_is_null(rtt_reply, "Reply already pending");

	rtt_reply = reply;
	rtt_reply_give_sem = give_sem;
	k_work_reschedule(&rtt_reply_work, K_MSEC(rtt_delay_ms));
}

static void handle_rtt_client(struct net_pkt *pkt, struct tcphdr *th)
{
	uint32_t th_seq = net_ntohl(th->th_seq);
	uint32_t now = k_uptime_get_32();
	size_t len;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		if (rtt_drop_next) {
			rtt_drop_next = false;
			return;
		}
		seq = 0U;
		ack = th_seq + 1U;
		rtt_port = th->th_sport;
		t_state = T_SYN_ACK;
		rtt_reply_after(prepare_syn_ack_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port),
				false);
		return;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		seq++;
		t_state = T_DATA;
		test_sem_give();
		return;
	case T_DATA:
		if ((th->th_flags & RST) != 0U) {
			rtt_rst_seen = true;
		}

		len = net_pkt_get_len(pkt) - net_pkt_ip_hdr_len(pkt) - net_pkt_ip_opts_len(pkt) -
		      th->th_off * 4U;
		if (len == 0U) {
			bool sack_perm;

			zassert_ok(read_tcp_options(pkt, th, &sack_perm, NULL, NULL,
						    &rtt_ack_sack_left, &rtt_ack_sack_right),
				   "Cannot read TCP options");
			return;
		}

		if (rtt_seen_data && (th_seq == rtt_last_seq)) {
			rtt_rexmit++;
			rtt_rexmit_interval = now - rtt_last_time;
		}
		rtt_seen_data = true;
		rtt_last_seq = th_seq;
		rtt_last_len = len;
		rtt_last_time = now;

		if (rtt_segments < ARRAY_SIZE(rtt_tx_seq)) {
			rtt_tx_seq[rtt_segments] = th_seq;
			rtt_tx_len[rtt_segments] = (uint32_t)len;
		}

		rtt_segments++;
		if (rtt_hold) {
			return;
		}

		/* A retransmission before the pending ACK is sent */
		if (rtt_reply != NULL) {
			return;
		}

		if (rtt_drop_next) {
			rtt_drop_next = false;
			return;
		}

		ack = th_seq + (uint32_t)len;
		rtt_reply_after(prepare_ack_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port),
				true);
		return;
	default:
		return;
	}
}

static void handle_server_rtt(struct tcphdr *th)
{
	if (t_state != T_SYN) {
		return;
	}

	test_verify_flags(th, SYN | ACK);
	seq++;
	ack = net_ntohl(th->th_seq) + 1U;
	t_state = T_DATA;

	/* test_tcp_accept_cb releases the semaphore */
	rtt_reply_after(prepare_ack_packet(NET_AF_INET, net_htons(MY_PORT), net_htons(PEER_PORT)),
			false);
}

/* Connect to the tester, which answers the SYN after delay_ms, or only the
 * retransmitted SYN when drop_syn is set.
 */
static struct net_context *rtt_connect_as(enum test_case_no tc, uint32_t delay_ms, bool drop_syn)
{
	struct net_context *ctx;
	int no_delay = 1;
	int ret;

	t_state = T_SYN;
	test_case_no = tc;
	seq = ack = 0;
	rtt_delay_ms = delay_ms;
	rtt_drop_next = drop_syn;
	rtt_hold = false;
	rtt_seen_data = false;
	rtt_rexmit = 0U;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_equal(ret, 0, "Failed to get net_context");

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in), NULL, K_MSEC(1000), NULL);
	zassert_equal(ret, 0, "Failed to connect to peer");

	/* The tester releases the semaphore on the ACK of the handshake */
	test_sem_take(K_MSEC(100), __LINE__);

	zassert_ok(net_tcp_set_option(ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Failed to disable Nagle");

	return ctx;
}

static struct net_context *rtt_connect(uint32_t delay_ms, bool drop_syn)
{
	return rtt_connect_as(TEST_CLIENT_RTT, delay_ms, drop_syn);
}

/* Send one byte and wait until the tester has acknowledged it after
 * delay_ms.
 */
static void rtt_exchange(struct net_context *ctx, uint32_t delay_ms)
{
	int ret;

	rtt_delay_ms = delay_ms;

	ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
	zassert_equal(ret, 1, "Failed to send data (%d)", ret);

	test_sem_take(K_MSEC(delay_ms + 1000U), __LINE__);

	/* Let the stack process the ACK */
	k_msleep(10);
}

static void rtt_close(struct net_context *ctx)
{
	struct net_pkt *reply;

	(void)k_work_cancel_delayable(&rtt_reply_work);
	if (rtt_reply != NULL) {
		net_pkt_unref(rtt_reply);
		rtt_reply = NULL;
	}

	reply = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	zassert_not_null(reply, "Failed to prepare RST");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send RST");

	k_msleep(10);

	net_context_put(ctx);
}

/* Test case scenario IPv4
 *   send SYN,
 *   expect SYN ACK after 60 ms,
 *   expect the first RTT sample from the handshake: SRTT of 60 ms,
 *   RTTVAR of 30 ms and an RTO of SRTT + 4 * RTTVAR (RFC 6298, rule 2.2).
 */
ZTEST(net_tcp, test_client_rtt_handshake)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t srtt;

	ctx = rtt_connect(60U, false);
	conn = ctx->tcp;
	srtt = conn->srtt >> 3;

	zexpect_true(conn->rtt_sampled, "No RTT sample from the handshake");
	/* On qemu the delay runs in host time and host scheduling can add to it,
	 * so the upper bound is only below twice the delay.
	 */
	zexpect_true((srtt >= 60U) && (srtt < 120U), "SRTT %u for a 60 ms RTT", srtt);
	zexpect_equal(conn->rttvar >> 2, srtt / 2U, "RTTVAR %u for SRTT %u", conn->rttvar >> 2,
		      srtt);
	zexpect_equal(conn->rto, 3U * srtt, "RTO %u for SRTT %u", conn->rto, srtt);

	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   receive SYN,
 *   send SYN ACK,
 *   expect ACK after 60 ms,
 *   expect the first RTT sample of the accepted connection from the handshake.
 */
ZTEST(net_tcp, test_server_rtt_handshake)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t srtt;

	rtt_delay_ms = 60U;
	ctx = server_accept(TEST_SERVER_RTT, 0, 0);
	conn = accepted_ctx->tcp;
	srtt = conn->srtt >> 3;

	zexpect_true(conn->rtt_sampled, "No RTT sample from the handshake");
	zexpect_true((srtt >= 60U) && (srtt < 120U), "SRTT %u for a 60 ms RTT", srtt);
	zexpect_equal(conn->rto, 3U * srtt, "RTO %u for SRTT %u", conn->rto, srtt);

	server_close(ctx);
}

/* Test case scenario IPv4
 *   send SYN,
 *   peer doesn't reply,
 *   send SYN again, the peer replies SYN ACK,
 *   expect no RTT sample and an RTO of 3 seconds for the data
 *   (RFC 6298, rule 5.7),
 *   expect the first sample from the data to replace it.
 */
ZTEST(net_tcp, test_client_rtt_syn_retransmitted)
{
	struct net_context *ctx;
	struct tcp *conn;

	ctx = rtt_connect(0U, true);
	conn = ctx->tcp;

	zexpect_false(conn->rtt_sampled, "RTT sample from a retransmitted SYN");
	zexpect_equal(conn->rto, MAX(3000U, CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT),
		      "RTO %u after a retransmitted SYN", conn->rto);
	zexpect_equal(conn->rto_backoff, 0U, "Backoff %u kept after the handshake",
		      conn->rto_backoff);

	rtt_exchange(ctx, 0U);

	zexpect_true(conn->rtt_sampled, "No RTT sample from the data");
	zexpect_equal(conn->rto, CONFIG_NET_TCP_MIN_RTO, "RTO %u after an RTT of 0 ms",
		      conn->rto);

	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   connect,
 *   send data, the peer acknowledges it after a delay that grows to three
 *   times the initial RTO,
 *   expect the RTO to stay above the delay, so nothing is retransmitted,
 *   send data, the peer acknowledges it at once,
 *   expect the RTO to fall back to the minimum.
 */
ZTEST(net_tcp, test_client_rtt_follows_delay)
{
	/* Each delay stays below the RTO derived from the ones before it */
	static const uint32_t delays[] = { 50U, 70U, 90U, 120U, 160U, 220U, 300U };
	struct net_context *ctx;
	struct tcp *conn;

	BUILD_ASSERT(CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT == 100,
		     "The delays are chosen for an initial RTO of 100 ms");

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;

	ARRAY_FOR_EACH(delays, i) {
		rtt_exchange(ctx, delays[i]);
		zexpect_equal(rtt_rexmit, 0U, "Retransmission with an RTT of %u ms, RTO %u",
			      delays[i], conn->rto);
	}

	zexpect_true(conn->rto > delays[ARRAY_SIZE(delays) - 1U], "RTO %u below the RTT",
		     conn->rto);

	for (int i = 0; i < 30; i++) {
		rtt_exchange(ctx, 0U);
	}

	zexpect_equal(conn->rto, CONFIG_NET_TCP_MIN_RTO, "RTO %u after an RTT of 0 ms",
		      conn->rto);
	zexpect_equal(rtt_rexmit, 0U, "%u retransmissions", rtt_rexmit);

	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   connect,
 *   send data, the peer drops it and acknowledges the retransmission,
 *   expect no RTT sample from it (Karn's algorithm) and the backoff kept,
 *   send data, the peer drops it again,
 *   expect the retransmission after the backed off RTO,
 *   send data, the peer acknowledges it,
 *   expect the sample to end the backoff.
 */
ZTEST(net_tcp, test_client_rtt_karn)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t srtt;
	uint32_t rttvar;
	uint32_t backed_off;

	BUILD_ASSERT(CONFIG_NET_TCP_RETRY_COUNT >= 2, "Two retransmissions are needed");
	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_RANDOMIZED_RTO);

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;
	srtt = conn->srtt;
	rttvar = conn->rttvar;

	rtt_drop_next = true;
	rtt_exchange(ctx, 0U);

	zexpect_equal(rtt_rexmit, 1U, "%u retransmissions", rtt_rexmit);
	zexpect_equal(conn->srtt, srtt, "SRTT changed by a retransmitted segment");
	zexpect_equal(conn->rttvar, rttvar, "RTTVAR changed by a retransmitted segment");
	zexpect_equal(conn->rto_backoff, 1U, "Backoff %u after the ACK of a retransmission",
		      conn->rto_backoff);

	rtt_drop_next = true;
	rtt_exchange(ctx, 0U);

	/* Less one tick, as the send time is read after the timer was set */
	backed_off = conn->rto + (conn->rto >> 1) - k_ticks_to_ms_ceil32(1U);
	zexpect_equal(rtt_rexmit, 2U, "%u retransmissions", rtt_rexmit);
	zexpect_true(rtt_rexmit_interval >= backed_off,
		     "Retransmission after %u ms, backed off RTO %u", rtt_rexmit_interval,
		     backed_off);

	rtt_exchange(ctx, 0U);

	zexpect_equal(rtt_rexmit, 2U, "%u retransmissions", rtt_rexmit);
	zexpect_equal(conn->rto_backoff, 0U, "Backoff %u after an RTT sample",
		      conn->rto_backoff);

	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   connect,
 *   raise the RTO close to the maximum and back it off,
 *   send data, the peer drops it,
 *   expect the retransmission timer limited to CONFIG_NET_TCP_MAX_RTO.
 */
ZTEST(net_tcp, test_client_rtt_max_rto)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t remaining;
	int ret;

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;

	conn->rto = CONFIG_NET_TCP_MAX_RTO - 1000U;
	conn->rto_backoff = 2U;

	rtt_drop_next = true;
	ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
	zassert_equal(ret, 1, "Failed to send data (%d)", ret);

	/* The kernel adds one tick to a relative timeout */
	remaining = k_ticks_to_ms_floor32(k_work_delayable_remaining_get(&conn->send_data_timer) -
					  1);
	zexpect_true(remaining <= CONFIG_NET_TCP_MAX_RTO, "RTO %u above the maximum", remaining);
	zexpect_true(remaining > CONFIG_NET_TCP_MAX_RTO - 1000U, "RTO %u not backed off",
		     remaining);

	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   connect with a retransmitted SYN, so the RTO is 3 seconds,
 *   close the connection,
 *   expect the FIN timer to outlast the retransmissions of the FIN.
 */
ZTEST(net_tcp, test_client_rtt_fin_timeout)
{
	struct net_context *ctx;
	struct net_pkt *reply;
	struct tcp *conn;
	uint32_t last_rexmit = 0U;
	uint32_t remaining;
	uint32_t rto;

	ctx = rtt_connect(0U, true);
	conn = ctx->tcp;
	zassert_true(conn->rto > CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT,
		     "RTO %u not raised", conn->rto);

	/* Time from the FIN to its last retransmission */
	rto = conn->rto;
	for (int i = 0; i < CONFIG_NET_TCP_RETRY_COUNT; i++) {
		last_rexmit += rto;
		rto += rto >> 1;
	}

	net_context_put(ctx);

	remaining = k_ticks_to_ms_floor32(k_work_delayable_remaining_get(&conn->fin_timer));
	zexpect_true(remaining > last_rexmit,
		     "FIN timer %u ms, last FIN retransmission after %u ms", remaining,
		     last_rexmit);

	reply = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	zassert_not_null(reply, "Failed to prepare RST");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send RST");

	k_msleep(10);
}

/* Test case scenario IPv4
 *   connect,
 *   raise the RTO to the maximum, as a peer that delays its ACKs can,
 *   close the connection,
 *   expect the FIN timer limited to twice CONFIG_NET_TCP_MAX_RTO, not the time of
 *   all the FIN retransmissions at that RTO.
 */
ZTEST(net_tcp, test_client_rtt_fin_timeout_limit)
{
	struct net_context *ctx;
	struct net_pkt *reply;
	struct tcp *conn;
	uint32_t remaining;

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;

	conn->rto = CONFIG_NET_TCP_MAX_RTO;

	net_context_put(ctx);

	/* The kernel adds one tick to a relative timeout */
	remaining = k_ticks_to_ms_floor32(k_work_delayable_remaining_get(&conn->fin_timer) - 1);
	zexpect_true(remaining <= 2U * CONFIG_NET_TCP_MAX_RTO,
		     "FIN timer %u ms above twice the maximum RTO", remaining);
	zexpect_true(remaining > 2U * CONFIG_NET_TCP_MAX_RTO - 1000U,
		     "FIN timer %u ms does not follow the RTO", remaining);

	reply = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	zassert_not_null(reply, "Failed to prepare RST");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send RST");

	k_msleep(10);
}

/* Test case scenario IPv4
 *   connect,
 *   raise the RTO to the maximum,
 *   close the connection,
 *   expect the FIN timer to expire after the FIN retransmission and the wait
 *   for its ACK.
 */
ZTEST(net_tcp, test_client_rtt_fin_rexmit_at_max_rto)
{
	struct net_context *ctx;
	struct net_pkt *reply;
	struct tcp *conn;
	uint32_t rexmit;
	uint32_t fin;

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;

	conn->rto = CONFIG_NET_TCP_MAX_RTO;

	net_context_put(ctx);

	/* send_data_timer retransmits the FIN, fin_timer closes the connection */
	rexmit = k_ticks_to_ms_floor32(k_work_delayable_remaining_get(&conn->send_data_timer));
	fin = k_ticks_to_ms_floor32(k_work_delayable_remaining_get(&conn->fin_timer));
	zexpect_true(rexmit > 0U, "FIN retransmission not scheduled");
	zexpect_true(fin > rexmit, "FIN timer %u ms, FIN retransmission after %u ms", fin,
		     rexmit);
	zexpect_true(fin >= rexmit + CONFIG_NET_TCP_MAX_RTO - 1000U,
		     "FIN timer %u ms leaves no RTO after the FIN retransmission at %u ms", fin,
		     rexmit);

	reply = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	zassert_not_null(reply, "Failed to prepare RST");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send RST");

	k_msleep(10);
}

/* Send an ACK of ack_seq to the stack */
static void rtt_inject_ack(uint32_t ack_seq)
{
	struct net_pkt *reply;

	ack = ack_seq;
	reply = prepare_ack_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	zassert_not_null(reply, "Failed to prepare ACK");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send ACK");

	/* Let the stack process the ACK */
	k_msleep(5);
}

/* Test case scenario IPv4
 *   connect,
 *   send three segments, the peer answers none,
 *   expect the first one again after the RTO,
 *   the peer acknowledges the first one only,
 *   expect the stack to send the rest again without timing it,
 *   the peer acknowledges the rest,
 *   expect no RTT sample (Karn's algorithm) and the backoff kept,
 *   send new data, expect the sample to end the backoff.
 */
ZTEST(net_tcp, test_client_rtt_karn_go_back_n)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	uint32_t srtt;
	uint32_t rttvar;
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_RANDOMIZED_RTO);

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;
	base = conn->seq;
	srtt = conn->srtt;
	rttvar = conn->rttvar;

	rtt_hold = true;
	for (int i = 0; i < 3; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zassert_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	zexpect_true(conn->rtt_pending, "First segment not timed");
	zexpect_equal(conn->rtt_seq, base + 1U, "Timed segment ends at %u, not %u",
		      conn->rtt_seq, base + 1U);

	/* The RTO fires and the first segment is sent again */
	k_msleep(conn->rto + 20U);
	zexpect_false(conn->rtt_pending, "Sample kept across the RTO");
	zexpect_equal(conn->rto_backoff, 1U, "Backoff %u after the RTO", conn->rto_backoff);

	/* The ACK of the first segment makes the stack go back to the rest */
	rtt_inject_ack(base + 1U);
	zexpect_false(conn->rtt_pending, "Retransmitted data is being timed");

	rtt_inject_ack(base + 3U);
	zexpect_equal(conn->srtt, srtt, "SRTT changed by retransmitted data");
	zexpect_equal(conn->rttvar, rttvar, "RTTVAR changed by retransmitted data");
	zexpect_equal(conn->rto_backoff, 1U, "Backoff %u after the ACK of retransmitted data",
		      conn->rto_backoff);

	rtt_hold = false;
	rtt_exchange(ctx, 0U);
	zexpect_equal(conn->rto_backoff, 0U, "Backoff %u after an RTT sample",
		      conn->rto_backoff);

	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   connect,
 *   send two segments, the peer answers three duplicate ACKs,
 *   expect the fast retransmit to cancel the running RTT sample,
 *   the peer acknowledges everything,
 *   expect no RTT sample, as the timed segment was sent twice.
 */
ZTEST(net_tcp, test_client_rtt_fast_retransmit)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	uint32_t srtt;
	uint32_t rttvar;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;
	base = conn->seq;
	srtt = conn->srtt;
	rttvar = conn->rttvar;

	rtt_hold = true;
	for (int i = 0; i < 2; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zassert_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	zexpect_true(conn->rtt_pending, "First segment not timed");
	rtt_segments = 0U;

	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base);
	}

	zexpect_equal(rtt_segments, 1U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_false(conn->rtt_pending, "Sample kept across a fast retransmit");

	rtt_inject_ack(base + 2U);
	zexpect_equal(conn->srtt, srtt, "SRTT changed by a retransmitted segment");
	zexpect_equal(conn->rttvar, rttvar, "RTTVAR changed by a retransmitted segment");

	rtt_hold = false;
	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   connect with Nagle's algorithm on,
 *   send one byte, then one more that Nagle's algorithm holds back,
 *   the peer answers three duplicate ACKs,
 *   expect the fast retransmit to resend the first byte only,
 *   the peer acknowledges it,
 *   expect the held byte to be sent once and timed.
 */
ZTEST(net_tcp, test_client_rtt_fast_retransmit_unsent)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	int no_delay = 0;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;
	base = conn->seq;

	zassert_ok(net_tcp_set_option(ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Failed to enable Nagle");

	rtt_hold = true;
	rtt_segments = 0U;
	for (int i = 0; i < 2; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zassert_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	zassert_equal(rtt_segments, 1U, "%u segments with Nagle's algorithm", rtt_segments);

	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base);
	}

	zexpect_equal(rtt_segments, 2U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Fast retransmit from %u, expected %u", rtt_last_seq,
		      base);
	zexpect_equal(rtt_last_len, 1U, "Fast retransmit of %zu bytes, expected 1", rtt_last_len);
	zexpect_equal(conn->send_max, base + 1U, "send_max %u moved by the fast retransmit",
		      conn->send_max - base);

	rtt_inject_ack(base + 1U);

	zexpect_equal(rtt_segments, 3U, "%u segments after the ACK", rtt_segments);
	zexpect_equal(rtt_last_seq, base + 1U, "Held byte sent from %u, expected %u",
		      rtt_last_seq, base + 1U);
	zexpect_true(conn->rtt_pending, "Held byte not timed");

	rtt_inject_ack(base + 2U);
	zexpect_false(conn->rtt_pending, "No RTT sample from the held byte");

	rtt_hold = false;
	rtt_close(ctx);
}

/* Connect to a tester that does not use SACK, send count segments of one
 * byte that the tester does not answer, let the tester acknowledge the first
 * one with a zero window, and wait for the RTO. The retransmission timer then
 * stops, as nothing can be sent.
 */
static struct net_context *zero_window_stall(int count)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	int ret;

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;
	base = conn->seq;

	rtt_hold = true;
	for (int i = 0; i < count; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zassert_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	tester_win = 0U;
	rtt_inject_ack(base + 1U);
	zassert_equal(conn->send_win, 0U, "Send window %u, expected 0", conn->send_win);

	k_msleep(conn->rto + 20U);
	zassert_false(k_work_delayable_is_pending(&conn->send_data_timer),
		      "Retransmission timer runs with a zero window");

	return ctx;
}

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, send two segments, the peer answers none,
 *   the peer acknowledges the first one with a zero window,
 *   expect the retransmission timer to stop at the RTO, as it cannot send,
 *   the peer answers two zero window probes,
 *   the peer opens its window with an ACK of no new data,
 *   expect the second segment to be sent once (no fast retransmit from the
 *   probe answers), and the retransmission timer to run again.
 */
ZTEST(net_tcp, test_client_zero_window_reopen)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_RANDOMIZED_RTO);

	ctx = zero_window_stall(2);
	conn = ctx->tcp;
	base = conn->seq;

	rtt_inject_ack(base);
	rtt_inject_ack(base);

	rtt_segments = 0U;
	tester_win = NET_IPV6_MTU;
	rtt_inject_ack(base);

	zexpect_equal(rtt_segments, 1U, "%u segments after the window update", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Segment sent from %u, expected %u", rtt_last_seq, base);
	zexpect_true(k_work_delayable_is_pending(&conn->send_data_timer),
		     "Retransmission timer not running after the window update");

	rtt_hold = false;
	rtt_close(ctx);
}

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, send three segments, the peer answers none,
 *   the peer acknowledges the first one with a zero window,
 *   expect the retransmission timer to stop at the RTO,
 *   the peer opens its window with an ACK of the second segment,
 *   expect the third segment to be sent once, and the retransmission timer
 *   to run again.
 */
ZTEST(net_tcp, test_client_zero_window_reopen_with_ack)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_RANDOMIZED_RTO);

	ctx = zero_window_stall(3);
	conn = ctx->tcp;
	base = conn->seq;

	rtt_segments = 0U;
	tester_win = NET_IPV6_MTU;
	rtt_inject_ack(base + 1U);

	zexpect_equal(rtt_segments, 1U, "%u segments after the window update", rtt_segments);
	zexpect_equal(rtt_last_seq, base + 1U, "Segment sent from %u, expected %u", rtt_last_seq,
		      base + 1U);
	zexpect_true(k_work_delayable_is_pending(&conn->send_data_timer),
		     "Retransmission timer not running after the window update");

	rtt_hold = false;
	rtt_close(ctx);
}

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect with Nagle's algorithm on,
 *   send one byte, then one more that Nagle's algorithm holds back,
 *   the peer acknowledges the first byte with a zero window, which starts
 *   the retransmission timer for the held byte,
 *   half an RTO later, the peer opens its window with an ACK of no new data,
 *   expect the held byte to be sent at once and only once, and the
 *   retransmission timer to start again for it: a full RTO from the window
 *   update, not only the half RTO that is left.
 */
ZTEST(net_tcp, test_client_zero_window_reopen_before_rto)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	k_ticks_t update_time;
	k_ticks_t timeout;
	int no_delay = 0;
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_RANDOMIZED_RTO);

	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;
	base = conn->seq;

	zassert_ok(net_tcp_set_option(ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Failed to enable Nagle");

	rtt_hold = true;
	rtt_segments = 0U;
	for (int i = 0; i < 2; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zassert_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	zassert_equal(rtt_segments, 1U, "%u segments with Nagle's algorithm", rtt_segments);

	tester_win = 0U;
	rtt_inject_ack(base + 1U);
	zassert_equal(conn->send_win, 0U, "Send window %u, expected 0", conn->send_win);
	zassert_true(k_work_delayable_is_pending(&conn->send_data_timer),
		     "Retransmission timer not running with queued data");

	k_msleep(conn->rto / 2U);

	rtt_segments = 0U;
	tester_win = NET_IPV6_MTU;
	update_time = k_uptime_ticks();
	rtt_inject_ack(base + 1U);
	timeout = k_work_delayable_expires_get(&conn->send_data_timer) - update_time;

	zexpect_equal(rtt_segments, 1U, "%u segments after the window update", rtt_segments);
	zexpect_equal(rtt_last_seq, base + 1U, "Segment sent from %u, expected %u", rtt_last_seq,
		      base + 1U);
	zassert_true(k_work_delayable_is_pending(&conn->send_data_timer),
		     "Retransmission timer not running after the window update");
	zexpect_true(timeout >= (k_ticks_t)k_ms_to_ticks_floor64(conn->rto),
		     "Retransmission timer expires %u ms after the window update, RTO %u ms",
		     k_ticks_to_ms_floor32((uint64_t)timeout), conn->rto);

	rtt_hold = false;
	rtt_close(ctx);
}

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, send two segments, the peer answers none,
 *   the peer acknowledges the first one with a zero window,
 *   expect the retransmission timer to stop at the RTO, as it cannot send,
 *   the peer answers two zero window probes,
 *   the application closes the connection with data queued, which starts
 *   the retransmission timer again,
 *   before that timer expires, the peer opens its window with an ACK of no
 *   new data,
 *   expect the second segment to be sent once (no fast retransmit from the
 *   probe answers).
 */
ZTEST(net_tcp, test_client_zero_window_reopen_after_close)
{
	struct net_context *ctx;
	struct net_pkt *reply;
	struct tcp *conn;
	uint32_t base;

	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_RANDOMIZED_RTO);

	ctx = zero_window_stall(2);
	conn = ctx->tcp;
	base = conn->seq;

	rtt_inject_ack(base);
	rtt_inject_ack(base);

	net_context_put(ctx);
	zassert_true(k_work_delayable_is_pending(&conn->send_data_timer),
		     "Retransmission timer not running after the close");

	rtt_segments = 0U;
	tester_win = NET_IPV6_MTU;
	rtt_inject_ack(base);

	zexpect_equal(rtt_segments, 1U, "%u segments after the window update", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Segment sent from %u, expected %u", rtt_last_seq, base);

	/* The application has released the context: only reset the connection */
	rtt_hold = false;
	reply = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	zassert_not_null(reply, "Failed to prepare RST");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send RST");
	k_msleep(10);
}

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
/* Full-sized segments in flight in the congestion window test */
#define CWND_TEST_SEGMENTS 6U

/* Run the losses of test_client_cwnd_rto_in_fast_recovery on a new
 * connection. The first segment and segment acked_segs are lost.
 */
static void cwnd_rto_in_fast_recovery(uint32_t acked_segs)
{
	static const uint8_t data[TESTER_SACK_MSS];
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t mss;
	uint32_t base;
	int ret;

	tester_win = NET_IPV6_MTU;
	ctx = rtt_connect_as(TEST_CLIENT_CWND, 70U, false);
	conn = ctx->tcp;
	mss = conn_mss(conn);
	zassert_equal(mss, TESTER_SACK_MSS, "MSS %u", mss);
	zassert_false(conn->sack_perm, "SACK negotiated");

	/* Open the congestion window, so that all segments are sent at once */
	conn->ca.cwnd = 16U * mss;
	conn->ca.ssthresh = conn->ca.cwnd;

	base = conn->seq;
	rtt_hold = true;
	rtt_segments = 0U;
	for (uint32_t i = 0U; i < CWND_TEST_SEGMENTS; i++) {
		ret = net_context_send(ctx, data, mss, NULL, K_NO_WAIT, NULL);
		zassert_equal(ret, (int)mss, "Failed to send data (%d)", ret);
	}

	zassert_equal(rtt_segments, CWND_TEST_SEGMENTS, "%u segments sent", rtt_segments);

	/* The segments after the first loss bring three duplicate ACKs */
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base);
	}

	zassert_equal(rtt_segments, CWND_TEST_SEGMENTS + 1U, "No fast retransmit");
	zassert_equal(rtt_last_seq, base, "Fast retransmit of %u", rtt_last_seq - base);
	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, CWND_TEST_SEGMENTS * mss,
		      "Not in fast recovery (%u bytes)", conn->ca.pending_fast_retransmit_bytes);

	/* The fast retransmit is lost. One RTO, the next one comes after
	 * 1.5 times as long.
	 */
	k_msleep((net_tcp_get_rto(conn) * 5U) / 4U);
	zassert_equal(rtt_segments, CWND_TEST_SEGMENTS + 2U, "No retransmission after the RTO");
	zexpect_equal(rtt_last_seq, base, "Retransmission of %u", rtt_last_seq - base);
	zexpect_equal(conn->ca.cwnd, mss, "cwnd %u after the RTO", conn->ca.cwnd);

	/* The retransmission arrives, the next loss stops the ACK */
	rtt_segments = 0U;
	rtt_inject_ack(base + (acked_segs * mss));

	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, 0U,
		      "Fast recovery kept across the RTO (%u bytes)",
		      conn->ca.pending_fast_retransmit_bytes);
	zexpect_equal(conn->ca.cwnd, 2U * mss, "cwnd %u, expected %u", conn->ca.cwnd, 2U * mss);
	zexpect_equal(rtt_segments, 2U, "%u segments sent after the ACK of %u", rtt_segments,
		      acked_segs);
	if (rtt_segments > 0U) {
		zexpect_equal(rtt_tx_seq[0], base + (acked_segs * mss), "Sent %u",
			      rtt_tx_seq[0] - base);
	}

	rtt_hold = false;
	rtt_close(ctx);
}
#endif /* CONFIG_NET_TCP_FAST_RETRANSMIT && CONFIG_NET_TCP_CONGESTION_AVOIDANCE */

/* Test case scenario IPv4, the peer does not offer SACK
 *   send 6 segments, the first one is lost,
 *   the segments after it bring three duplicate ACKs,
 *   expect a fast retransmit of the first segment, which is lost too,
 *   expect the first segment again after the RTO,
 *   the peer acknowledges the segments up to a second loss,
 *   expect the RTO to have ended the fast recovery (RFC 6582 section 3.2,
 *   step 4: exit the fast recovery procedure), so that cwnd starts again
 *   from the loss window of 1 MSS (RFC 5681 section 3.1) and the ACK adds
 *   1 MSS: a cwnd of 2 MSS and two segments sent.
 *   Run it with the second loss right after the first segment (an ACK of
 *   one segment) and one segment later (an ACK of two segments).
 */
ZTEST(net_tcp, test_client_cwnd_rto_in_fast_recovery)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	cwnd_rto_in_fast_recovery(1U);
	cwnd_rto_in_fast_recovery(2U);
#endif
}

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
/* Full-sized segments in flight in the partial ACK test */
#define CWND_PARTIAL_ACK_SEGMENTS 10U

/* Run the losses of test_client_cwnd_partial_ack_in_fast_recovery on a new
 * connection. The first segment and segment acked_segs are lost, and the
 * partial ACK acknowledges acked_segs segments.
 */
static void cwnd_partial_ack_in_fast_recovery(uint32_t acked_segs, uint32_t expected_cwnd_segs)
{
	static const uint8_t data[TESTER_SACK_MSS];
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t mss;
	uint32_t base;
	int ret;

	tester_win = NET_IPV6_MTU;
	ctx = rtt_connect_as(TEST_CLIENT_CWND, 70U, false);
	conn = ctx->tcp;
	mss = conn_mss(conn);
	zassert_equal(mss, TESTER_SACK_MSS, "MSS %u", mss);
	zassert_false(conn->sack_perm, "SACK negotiated");

	/* Open the congestion window, so that all segments are sent at once */
	conn->ca.cwnd = 16U * mss;
	conn->ca.ssthresh = conn->ca.cwnd;

	base = conn->seq;
	rtt_hold = true;
	rtt_segments = 0U;
	for (uint32_t i = 0U; i < CWND_PARTIAL_ACK_SEGMENTS; i++) {
		ret = net_context_send(ctx, data, mss, NULL, K_NO_WAIT, NULL);
		zassert_equal(ret, (int)mss, "Failed to send data (%d)", ret);
	}

	zassert_equal(rtt_segments, CWND_PARTIAL_ACK_SEGMENTS, "%u segments sent", rtt_segments);

	/* Three duplicate ACKs arrive, the later ones are lost */
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base);
	}

	/* Only the fast retransmit, no RTO before the partial ACK */
	zassert_equal(rtt_segments, CWND_PARTIAL_ACK_SEGMENTS + 1U, "%u segments sent",
		      rtt_segments);
	zassert_equal(rtt_last_seq, base, "Fast retransmit of %u", rtt_last_seq - base);
	zassert_equal(conn->ca.pending_fast_retransmit_bytes, CWND_PARTIAL_ACK_SEGMENTS * mss,
		      "Not in fast recovery (%u bytes)", conn->ca.pending_fast_retransmit_bytes);
	zassert_equal(conn->ca.ssthresh, 5U * mss, "ssthresh %u", conn->ca.ssthresh);
	zassert_equal(conn->ca.cwnd, 8U * mss, "cwnd %u after the fast retransmit", conn->ca.cwnd);

	/* The fast retransmit arrives, the ACK stops at the second loss */
	rtt_inject_ack(base + (acked_segs * mss));

	zexpect_equal(conn->ca.pending_fast_retransmit_bytes,
		      (CWND_PARTIAL_ACK_SEGMENTS - acked_segs) * mss,
		      "Fast recovery ended (%u bytes)", conn->ca.pending_fast_retransmit_bytes);
	zexpect_equal(conn->ca.cwnd, expected_cwnd_segs * mss, "cwnd %u, expected %u",
		      conn->ca.cwnd, expected_cwnd_segs * mss);

	rtt_hold = false;
	rtt_close(ctx);
}
#endif /* CONFIG_NET_TCP_FAST_RETRANSMIT && CONFIG_NET_TCP_CONGESTION_AVOIDANCE */

/* Test case scenario IPv4, the peer does not offer SACK
 *   send 10 segments, the first one is lost,
 *   three duplicate ACKs arrive, the later ones are lost,
 *   expect a fast retransmit of the first segment with an ssthresh of
 *   5 MSS and a cwnd of 8 MSS,
 *   the fast retransmit arrives and the peer acknowledges the segments up
 *   to a second loss (a partial ACK),
 *   expect cwnd to be deflated by the acknowledged data, but not below 0,
 *   and 1 MSS to be added back (the deflation part of RFC 6582 section 3.2,
 *   step 3): an ACK of one segment keeps a cwnd of 8 MSS, an ACK of nine
 *   segments, more than cwnd, gives a cwnd of 0 + 1 MSS and does not wrap
 *   it.
 */
ZTEST(net_tcp, test_client_cwnd_partial_ack_in_fast_recovery)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	cwnd_partial_ack_in_fast_recovery(1U, 8U);
	cwnd_partial_ack_in_fast_recovery(9U, 1U);
#endif
}

/* Prepare the RTT tester for a new test. An earlier test that failed can
 * leave a reply of the tester pending: the reply would go to the new
 * connection, and rtt_reply_after() would fail in the thread that sends.
 * An assertion in tester_send() stops the thread that sends while that
 * thread holds the TX lock of the interface. Each later send then waits for
 * the lock forever: fail at once in that case.
 */
static void rtt_test_start(void)
{
	(void)k_work_cancel_delayable(&rtt_reply_work);
	if (rtt_reply != NULL) {
		net_pkt_unref(rtt_reply);
		rtt_reply = NULL;
	}

	zassert_ok(k_mutex_lock(&net_iface->tx_lock, K_MSEC(100)),
		   "TX lock of the interface held: an earlier test failed in tester_send()");
	k_mutex_unlock(&net_iface->tx_lock);
}

/* Duplicate ACK count of the connection, 0 without fast retransmit */
static uint8_t dup_ack_count(struct tcp *conn)
{
#ifdef CONFIG_NET_TCP_FAST_RETRANSMIT
	return conn->dup_ack_cnt;
#else
	ARG_UNUSED(conn);
	return 0U;
#endif
}

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, send two segments, the peer answers none,
 *   the peer acknowledges the first one with a zero window,
 *   expect the RTO to set cwnd to one MSS,
 *   the peer answers five zero window probes,
 *   the peer opens its window with an ACK of no new data,
 *   expect cwnd to stay at one MSS: these ACKs acknowledge no new data, and
 *   they are not duplicate ACKs (RFC 5681, section 2), as no data is in
 *   flight after the RTO and the window update changes the window.
 */
ZTEST(net_tcp, test_client_zero_window_reopen_cwnd)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	uint32_t mss;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_RANDOMIZED_RTO);
	rtt_test_start();

	ctx = zero_window_stall(2);
	conn = ctx->tcp;
	base = conn->seq;
	mss = (uint32_t)conn_mss(conn);
	zexpect_equal(conn->ca.cwnd, mss, "cwnd %u after the RTO, MSS %u", conn->ca.cwnd, mss);

	for (int i = 0; i < 5; i++) {
		rtt_inject_ack(base);
	}

	tester_win = NET_IPV6_MTU;
	rtt_inject_ack(base);

	zexpect_equal(conn->ca.cwnd, mss, "cwnd %u (%u MSS) after the window update", conn->ca.cwnd,
		      conn->ca.cwnd / mss);

	rtt_hold = false;
	rtt_close(ctx);
}

/* cwnd must never be 0, and never wrap to a value above the largest window */
static void expect_valid_cwnd(struct tcp *conn, const char *step)
{
	zexpect_true((conn->ca.cwnd > 0U) && (conn->ca.cwnd <= NET_TCP_MAX_WINDOW),
		     "cwnd %u after %s", conn->ca.cwnd, step);
}

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, open cwnd, send four full-sized segments, the peer answers
 *   none,
 *   the peer acknowledges the first one with a zero window, then sends three
 *   more ACKs of it with a zero window, which are not duplicate ACKs: no
 *   data can go into a zero window,
 *   expect no change of cwnd, ssthresh and the duplicate ACK count, and no
 *   fast recovery,
 *   expect the RTO to set cwnd to one MSS,
 *   the peer opens its window with an ACK of the second segment,
 *   expect the third segment to be sent,
 *   the peer acknowledges the third segment, then the fourth,
 *   expect the fourth segment to be sent,
 *   expect cwnd never to be 0 or above the largest window.
 *
 * If the zero window ACKs start a fast retransmit, the fast recovery is
 * still active after the RTO, as tcp_new_reno_timeout() does not clear
 * pending_fast_retransmit_bytes. The ACKs of the data then take cwnd to 0,
 * so nothing is sent, and the next ACK wraps cwnd. That is a separate bug.
 * The checks after the zero window ACKs test the rule directly, so they
 * stay useful when that bug is fixed.
 */
ZTEST(net_tcp, test_client_zero_window_acks_cwnd)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t ssthresh;
	uint32_t base;
	uint32_t cwnd;
	uint32_t mss;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_RANDOMIZED_RTO);
	rtt_test_start();

	/* A handshake of 70 ms gives an RTO of about 210 ms, so that the RTO
	 * comes after all the zero window ACKs.
	 */
	ctx = rtt_connect(70U, false);
	conn = ctx->tcp;
	base = conn->seq;
	mss = (uint32_t)conn_mss(conn);
	if (mss > sizeof(lorem_ipsum)) {
		rtt_close(ctx);
		zassert_unreachable("MSS %u above the test data", mss);
	}

	/* Room for four segments in flight without slow start */
	conn->ca.cwnd = 16U * mss;
	conn->ca.ssthresh = conn->ca.cwnd;

	/* From here on, a zexpect check that fails lets the test go on to
	 * rtt_close(): data in flight from a connection left open would go to
	 * the tester of the next tests. An assertion that fails in a helper,
	 * such as rtt_inject_ack(), still ends the test at once.
	 */
	rtt_hold = true;
	rtt_segments = 0U;
	for (int i = 0; i < 4; i++) {
		ret = net_context_send(ctx, lorem_ipsum, mss, NULL, K_NO_WAIT, NULL);
		zexpect_equal(ret, (int)mss, "Failed to send data (%d)", ret);
	}

	k_msleep(10);
	zexpect_equal(rtt_segments, 4U, "%u of 4 segments sent", rtt_segments);
	zexpect_equal(rtt_tx_len[0], mss, "Segment of %u bytes, MSS %u", rtt_tx_len[0], mss);

	tester_win = 0U;
	rtt_inject_ack(base + mss);
	expect_valid_cwnd(conn, "a zero window ACK");

	/* The ACK of new data can grow cwnd, the next ACKs must not change it */
	cwnd = conn->ca.cwnd;
	ssthresh = conn->ca.ssthresh;
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base + mss);
		expect_valid_cwnd(conn, "a zero window ACK");
	}

	zexpect_equal(conn->send_win, 0U, "Send window %u, expected 0", conn->send_win);
	zexpect_equal(conn->ca.cwnd, cwnd, "cwnd %u after the zero window ACKs, expected %u",
		      conn->ca.cwnd, cwnd);
	zexpect_equal(conn->ca.ssthresh, ssthresh,
		      "ssthresh %u after the zero window ACKs, expected %u", conn->ca.ssthresh,
		      ssthresh);
	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, 0U, "Fast recovery of %u bytes",
		      conn->ca.pending_fast_retransmit_bytes);
	zexpect_equal(dup_ack_count(conn), 0U, "%u duplicate ACKs counted", dup_ack_count(conn));

	k_msleep(conn->rto + 20U);
	zexpect_equal(conn->ca.cwnd, mss, "cwnd %u after the RTO, MSS %u", conn->ca.cwnd, mss);

	rtt_segments = 0U;
	tester_win = NET_IPV6_MTU;
	rtt_inject_ack(base + 2U * mss);
	expect_valid_cwnd(conn, "the window update");
	zexpect_true(rtt_segments > 0U, "No data sent after the window update");
	zexpect_equal(rtt_tx_seq[0], base + 2U * mss, "Segment sent from %u, expected %u",
		      rtt_tx_seq[0] - base, 2U * mss);

	rtt_inject_ack(base + 3U * mss);
	expect_valid_cwnd(conn, "the ACK of the third segment");
	zexpect_equal(rtt_last_seq, base + 3U * mss, "Last segment sent from %u, expected %u",
		      rtt_last_seq - base, 3U * mss);

	rtt_inject_ack(base + 4U * mss);
	expect_valid_cwnd(conn, "the ACK of the fourth segment");

	rtt_hold = false;
	rtt_close(ctx);
}
#endif /* CONFIG_NET_TCP_CONGESTION_AVOIDANCE */

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, send two segments, the peer answers none,
 *   the peer sends two duplicate ACKs, then a window update with an ACK of
 *   no new data,
 *   expect no fast retransmit: a window update is not a duplicate ACK
 *   (RFC 5681, section 2),
 *   the peer sends one more duplicate ACK,
 *   expect the fast retransmit of the first segment.
 */
ZTEST(net_tcp, test_client_window_update_no_dup_ack)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	rtt_test_start();

	/* A handshake of 70 ms gives an RTO of about 210 ms, so that no RTO
	 * resends the data during the test.
	 */
	ctx = rtt_connect(70U, false);
	conn = ctx->tcp;
	base = conn->seq;

	/* A zexpect check that fails lets the test go on to rtt_close(). An
	 * assertion that fails in a helper still ends the test at once.
	 */
	rtt_hold = true;
	for (int i = 0; i < 2; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zexpect_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	rtt_segments = 0U;
	rtt_inject_ack(base);
	rtt_inject_ack(base);

	tester_win = NET_IPV6_MTU / 2U;
	rtt_inject_ack(base);
	zexpect_equal(rtt_segments, 0U, "%u segments after the window update", rtt_segments);

	rtt_inject_ack(base);
	zexpect_equal(rtt_segments, 1U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Fast retransmit from %u, expected %u", rtt_last_seq,
		      base);

	rtt_hold = false;
	rtt_close(ctx);
}

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, send two segments, the peer answers none,
 *   the peer sends three duplicate ACKs,
 *   expect the fast retransmit of the first segment,
 *   the peer sends data after a hole, then a window update, both with an
 *   ACK of no new data,
 *   expect no second fast retransmit: these ACKs are not duplicate ACKs.
 */
ZTEST(net_tcp, test_client_fast_retransmit_once)
{
	struct net_context *ctx;
	struct net_pkt *data;
	struct tcp *conn;
	uint32_t base;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	rtt_test_start();

	/* A handshake of 70 ms gives an RTO of about 210 ms, so that no RTO
	 * resends the data during the test.
	 */
	ctx = rtt_connect(70U, false);
	conn = ctx->tcp;
	base = conn->seq;

	/* A zexpect check that fails lets the test go on to rtt_close(). An
	 * assertion that fails in a helper still ends the test at once.
	 */
	rtt_hold = true;
	for (int i = 0; i < 2; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zexpect_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	rtt_segments = 0U;
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base);
	}

	zexpect_equal(rtt_segments, 1U, "%u segments after three duplicate ACKs", rtt_segments);

	/* Data after a hole, which the stack does not pass to the application */
	ack = base;
	seq += 10U;
	data = prepare_data_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port, "B", 1U);
	seq -= 10U;
	if (data == NULL) {
		rtt_close(ctx);
		zassert_unreachable("Failed to prepare data");
	}

	zexpect_ok(net_recv_data(net_iface, data), "Failed to send data");
	k_msleep(5);
	zexpect_equal(rtt_segments, 1U, "%u segments after data from the peer", rtt_segments);

	tester_win = NET_IPV6_MTU / 2U;
	rtt_inject_ack(base);
	zexpect_equal(rtt_segments, 1U, "%u segments after the window update", rtt_segments);

	rtt_hold = false;
	rtt_close(ctx);
}

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, send two segments, the peer answers none,
 *   the peer sends two duplicate ACKs,
 *   expect a duplicate ACK count of 2,
 *   the peer sends a FIN with an ACK of no new data and the same window,
 *   expect no fast retransmit: a segment with FIN is not a duplicate ACK
 *   (RFC 5681, section 2).
 */
ZTEST(net_tcp, test_client_fin_no_dup_ack)
{
	struct net_context *ctx;
	struct net_pkt *fin;
	struct tcp *conn;
	uint32_t base;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	rtt_test_start();

	/* A handshake of 70 ms gives an RTO of about 210 ms, so that no RTO
	 * resends the data during the test.
	 */
	tester_win = NET_IPV6_MTU;
	ctx = rtt_connect(70U, false);
	conn = ctx->tcp;
	base = conn->seq;

	/* A zexpect check that fails lets the test go on to rtt_close(). An
	 * assertion that fails in a helper still ends the test at once.
	 */
	rtt_hold = true;
	for (int i = 0; i < 2; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zexpect_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	rtt_segments = 0U;
	rtt_inject_ack(base);
	rtt_inject_ack(base);
	zexpect_equal(dup_ack_count(conn), 2U, "%u duplicate ACKs counted", dup_ack_count(conn));

	ack = base;
	fin = prepare_fin_ack_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	if (fin == NULL) {
		rtt_close(ctx);
		zassert_unreachable("Failed to prepare FIN");
	}

	zexpect_ok(net_recv_data(net_iface, fin), "Failed to send FIN");
	/* The FIN takes one sequence number: the RST of rtt_close() follows it */
	seq++;
	k_msleep(5);
	zexpect_equal(rtt_segments, 0U, "%u segments after the FIN", rtt_segments);
	zexpect_equal(dup_ack_count(conn), 2U, "%u duplicate ACKs after the FIN",
		      dup_ack_count(conn));

	rtt_hold = false;
	rtt_close(ctx);
}

/* Test case scenario IPv4, with a peer that does not use SACK
 *   connect, send one segment, the peer acknowledges it with a window above
 *   send_win_max, the limit of the send window,
 *   send two segments, the peer answers none,
 *   the peer sends two duplicate ACKs, then an ACK of no new data with a
 *   different window above the limit,
 *   expect no fast retransmit: the window has changed, also if the stack
 *   limits both windows to the same send window,
 *   the peer sends one more duplicate ACK,
 *   expect the fast retransmit of the second segment.
 */
ZTEST(net_tcp, test_client_window_change_above_limit)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	uint32_t win;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	rtt_test_start();

	/* A handshake of 70 ms gives an RTO of about 210 ms, so that no RTO
	 * resends the data during the test.
	 */
	tester_win = NET_IPV6_MTU;
	ctx = rtt_connect(70U, false);
	conn = ctx->tcp;
	base = conn->seq;

	/* The tester does not scale its window, so the window field of 16 bits
	 * must have room for two windows above the limit.
	 */
	win = conn->send_win_max + 1000U;
	if ((win + 1000U) > UINT16_MAX) {
		rtt_close(ctx);
		ztest_test_skip();
	}

	/* A zexpect check that fails lets the test go on to rtt_close(). An
	 * assertion that fails in a helper still ends the test at once.
	 */
	rtt_hold = true;
	ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, 1, "Failed to send data (%d)", ret);

	tester_win = (uint16_t)win;
	base++;
	rtt_inject_ack(base);

	for (int i = 0; i < 2; i++) {
		ret = net_context_send(ctx, "A", 1U, NULL, K_NO_WAIT, NULL);
		zexpect_equal(ret, 1, "Failed to send data (%d)", ret);
	}

	rtt_segments = 0U;
	rtt_inject_ack(base);
	rtt_inject_ack(base);

	tester_win = (uint16_t)(win + 1000U);
	rtt_inject_ack(base);
	zexpect_equal(rtt_segments, 0U, "%u segments after the window change", rtt_segments);

	rtt_inject_ack(base);
	zexpect_equal(rtt_segments, 1U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Fast retransmit from %u, expected %u", rtt_last_seq,
		      base);

	tester_win = NET_IPV6_MTU;
	rtt_hold = false;
	rtt_close(ctx);
}

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
/* Full-sized segments in flight when a New Reno test starts the fast recovery */
#define NEW_RENO_SEGMENTS 10U

/* Connect to a tester that does not offer SACK, with an MSS of
 * TESTER_SACK_MSS, and set cwnd and ssthresh in segments. The handshake takes
 * 70 ms, so the RTO of about 210 ms leaves time for the ACKs of a test. The
 * tester answers no data: the test sends the ACKs itself.
 */
static struct net_context *new_reno_connect(uint32_t cwnd_segs, uint32_t ssthresh_segs)
{
	struct net_context *ctx;
	struct tcp *conn;

	rtt_test_start();
	tester_win = NET_IPV6_MTU;
	ctx = rtt_connect_as(TEST_CLIENT_CWND, 70U, false);
	conn = ctx->tcp;
	zassert_equal(conn_mss(conn), TESTER_SACK_MSS, "MSS %u", conn_mss(conn));
	zassert_false(conn->sack_perm, "SACK negotiated");

	conn->ca.cwnd = cwnd_segs * TESTER_SACK_MSS;
	conn->ca.ssthresh = ssthresh_segs * TESTER_SACK_MSS;
	rtt_hold = true;
	rtt_segments = 0U;

	return ctx;
}

/* Send one write of segs full-sized segments */
static void new_reno_send(struct net_context *ctx, uint32_t segs)
{
	static const uint8_t data[5U * TESTER_SACK_MSS];
	uint32_t len = segs * TESTER_SACK_MSS;
	int ret;

	zassert_true(len <= sizeof(data), "%u segments in one write", segs);
	ret = net_context_send(ctx, data, len, NULL, K_NO_WAIT, NULL);
	zassert_equal(ret, (int)len, "Failed to send data (%d)", ret);
}

/* Start the fast recovery on a new connection: with cwnd open, send
 * NEW_RENO_SEGMENTS segments, the first one is lost, and three duplicate
 * ACKs arrive. The fast retransmit sets ssthresh to 5 MSS and cwnd to 8 MSS.
 */
static struct net_context *new_reno_fast_recovery(uint32_t *base)
{
	struct net_context *ctx;
	struct tcp *conn;

	ctx = new_reno_connect(16U, 16U);
	conn = ctx->tcp;
	*base = conn->seq;
	for (uint32_t i = 0U; i < NEW_RENO_SEGMENTS; i++) {
		new_reno_send(ctx, 1U);
	}

	zassert_equal(rtt_segments, NEW_RENO_SEGMENTS, "%u segments sent", rtt_segments);

	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(*base);
	}

	zassert_equal(rtt_segments, NEW_RENO_SEGMENTS + 1U, "No fast retransmit");
	zassert_equal(rtt_last_seq, *base, "Fast retransmit of %u", rtt_last_seq - *base);
	zassert_equal(conn->ca.ssthresh, 5U * TESTER_SACK_MSS, "ssthresh %u", conn->ca.ssthresh);
	zassert_equal(conn->ca.cwnd, 8U * TESTER_SACK_MSS, "cwnd %u after the fast retransmit",
		      conn->ca.cwnd);

	return ctx;
}
#endif /* CONFIG_NET_TCP_FAST_RETRANSMIT && CONFIG_NET_TCP_CONGESTION_AVOIDANCE */

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, set cwnd to 4 MSS in slow start, send two segments,
 *   the peer sends two duplicate ACKs,
 *   expect no change of cwnd (RFC 5681 section 3.2, step 1) and no segment,
 *   the peer acknowledges both segments,
 *   expect cwnd to grow only by the slow start increment of 1 MSS.
 */
ZTEST(net_tcp, test_client_new_reno_dup_acks_keep_cwnd)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_connect(4U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	new_reno_send(ctx, 2U);
	zexpect_equal(rtt_segments, 2U, "%u segments sent", rtt_segments);

	rtt_segments = 0U;
	rtt_inject_ack(base);
	rtt_inject_ack(base);
	zexpect_equal(dup_ack_count(conn), 2U, "%u duplicate ACKs counted", dup_ack_count(conn));
	zexpect_equal(conn->ca.cwnd, 4U * mss, "cwnd %u after two duplicate ACKs, expected %u",
		      conn->ca.cwnd, 4U * mss);
	zexpect_equal(rtt_segments, 0U, "%u segments after two duplicate ACKs", rtt_segments);

	rtt_inject_ack(base + (2U * mss));
	zexpect_equal(conn->ca.cwnd, 5U * mss, "cwnd %u after the ACK of all data, expected %u",
		      conn->ca.cwnd, 5U * mss);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   send 10 segments, the first one is lost, three duplicate ACKs start the
 *   fast recovery with a cwnd of 8 MSS,
 *   the peer sends two more duplicate ACKs,
 *   expect each of them to add 1 MSS to cwnd (RFC 5681 section 3.2, step 4),
 *   and no second retransmission.
 */
ZTEST(net_tcp, test_client_new_reno_dup_acks_in_fast_recovery)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_fast_recovery(&base);
	conn = ctx->tcp;

	rtt_segments = 0U;
	rtt_inject_ack(base);
	zexpect_equal(conn->ca.cwnd, 9U * mss, "cwnd %u after the fourth duplicate ACK",
		      conn->ca.cwnd);
	rtt_inject_ack(base);
	zexpect_equal(conn->ca.cwnd, 10U * mss, "cwnd %u after the fifth duplicate ACK",
		      conn->ca.cwnd);
	zexpect_equal(rtt_segments, 0U, "%u segments after the duplicate ACKs", rtt_segments);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   send 10 segments, the first and the second one are lost, three
 *   duplicate ACKs start the fast recovery,
 *   the fast retransmit arrives and the peer acknowledges the first segment
 *   (a partial ACK),
 *   expect the second segment again at once, not after the RTO
 *   (RFC 6582 section 3.2, step 3), and the fast recovery to go on.
 */
ZTEST(net_tcp, test_client_new_reno_partial_ack_resend)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_fast_recovery(&base);
	conn = ctx->tcp;

	rtt_segments = 0U;
	rtt_inject_ack(base + mss);
	zexpect_equal(rtt_segments, 1U, "%u segments after the partial ACK", rtt_segments);
	if (rtt_segments > 0U) {
		zexpect_equal(rtt_tx_seq[0], base + mss, "Resent %u, expected %u",
			      rtt_tx_seq[0] - base, mss);
	}

	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, (NEW_RENO_SEGMENTS - 1U) * mss,
		      "Fast recovery ended (%u bytes)", conn->ca.pending_fast_retransmit_bytes);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   send 10 segments, the first and the second one are lost, three
 *   duplicate ACKs start the fast recovery,
 *   the peer acknowledges the first segment (a partial ACK), the stack sends
 *   the second one again,
 *   the peer sends three duplicate ACKs for the second segment,
 *   expect no second copy of it: in fast recovery, duplicate ACKs do not
 *   start the fast retransmit again, and each of them adds 1 MSS to cwnd
 *   (RFC 5681 section 3.2, step 4, RFC 6582 section 3.2).
 */
ZTEST(net_tcp, test_client_new_reno_partial_ack_resend_once)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_fast_recovery(&base);
	conn = ctx->tcp;

	rtt_inject_ack(base + mss);
	zexpect_equal(conn->ca.cwnd, 8U * mss, "cwnd %u after the partial ACK", conn->ca.cwnd);

	rtt_segments = 0U;
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base + mss);
	}

	zexpect_equal(rtt_segments, 0U, "%u segments after three more duplicate ACKs",
		      rtt_segments);
	zexpect_equal(conn->ca.cwnd, 11U * mss, "cwnd %u after three more duplicate ACKs",
		      conn->ca.cwnd);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, set cwnd to 6 MSS in slow start, send 5 segments, then one
 *   write of 3 segments: cwnd lets only one of them out,
 *   the peer sends two duplicate ACKs,
 *   expect one new segment for each of them and no change of cwnd (limited
 *   transmit, RFC 3042 and RFC 5681 section 3.2, step 1),
 *   the peer sends a third duplicate ACK,
 *   expect the fast retransmit of the first segment, with an ssthresh of
 *   half the 6 segments that cwnd allowed: the data that limited transmit
 *   sent is not in the calculation (RFC 5681 section 3.2, step 2).
 */
ZTEST(net_tcp, test_client_new_reno_limited_transmit)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_connect(6U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	for (int i = 0; i < 5; i++) {
		new_reno_send(ctx, 1U);
	}

	new_reno_send(ctx, 3U);
	zassert_equal(rtt_segments, 6U, "%u segments sent", rtt_segments);

	for (uint32_t i = 1U; i <= 2U; i++) {
		rtt_inject_ack(base);
		zexpect_equal(rtt_segments, 6U + i, "%u segments after duplicate ACK %u",
			      rtt_segments, i);
		if (rtt_segments == (6U + i)) {
			zexpect_equal(rtt_tx_seq[5U + i], base + ((5U + i) * mss),
				      "Sent %u, expected %u", rtt_tx_seq[5U + i] - base,
				      (5U + i) * mss);
		}

		zexpect_equal(conn->ca.cwnd, 6U * mss, "cwnd %u after duplicate ACK %u",
			      conn->ca.cwnd, i);
	}

	rtt_inject_ack(base);
	zexpect_equal(rtt_segments, 9U, "%u segments after the third duplicate ACK", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Fast retransmit of %u", rtt_last_seq - base);
	zexpect_equal(conn->ca.ssthresh, 3U * mss, "ssthresh %u, expected %u", conn->ca.ssthresh,
		      3U * mss);
	zexpect_equal(conn->ca.cwnd, 6U * mss, "cwnd %u, expected %u", conn->ca.cwnd, 6U * mss);
	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, 8U * mss, "%u bytes in fast recovery",
		      conn->ca.pending_fast_retransmit_bytes);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, set cwnd to 2 MSS in slow start, send two segments with one
 *   write each,
 *   expect a third write to fail: cwnd is full,
 *   the peer sends a duplicate ACK,
 *   expect room for 1 MSS more (limited transmit, RFC 3042), so that a
 *   blocked writer wakes up, and the next write to go out at once,
 *   the same for the second duplicate ACK,
 *   expect no change of cwnd.
 */
ZTEST(net_tcp, test_client_new_reno_limited_transmit_writes)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	static const uint8_t data[TESTER_SACK_MSS];
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	int ret;

	ctx = new_reno_connect(2U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	new_reno_send(ctx, 1U);
	new_reno_send(ctx, 1U);
	zassert_equal(rtt_segments, 2U, "%u segments sent", rtt_segments);

	ret = net_context_send(ctx, data, mss, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, -EAGAIN, "Write with a full cwnd (%d)", ret);
	zexpect_equal(k_sem_count_get(&conn->tx_sem), 0U, "Send window open with a full cwnd");

	for (uint32_t i = 1U; i <= 2U; i++) {
		rtt_inject_ack(base);
		zexpect_equal(k_sem_count_get(&conn->tx_sem), 1U,
			      "Send window closed after duplicate ACK %u", i);

		/* No assertion here: a write that fails must still let the
		 * test close the connection.
		 */
		ret = net_context_send(ctx, data, mss, NULL, K_NO_WAIT, NULL);
		zexpect_equal(ret, (int)mss, "Write after duplicate ACK %u (%d)", i, ret);
		if (ret != (int)mss) {
			break;
		}

		zexpect_equal(rtt_segments, 2U + i, "%u segments after duplicate ACK %u",
			      rtt_segments, i);
		zexpect_equal(rtt_last_seq, base + ((1U + i) * mss), "Sent %u, expected %u",
			      rtt_last_seq - base, (1U + i) * mss);
	}

	zexpect_equal(conn->ca.cwnd, 2U * mss, "cwnd %u after two duplicate ACKs", conn->ca.cwnd);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, set cwnd to 4 MSS in slow start, send four segments, the
 *   peer answers none,
 *   expect the first segment again after the RTO,
 *   the peer acknowledges it,
 *   expect the second and the third segment again (cwnd of 2 MSS), not
 *   new data,
 *   the peer sends a duplicate ACK,
 *   expect no segment: the fourth segment was sent before, and limited
 *   transmit sends only data that was not sent before (RFC 3042).
 */
ZTEST(net_tcp, test_client_new_reno_no_limited_transmit_of_sent_data)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_connect(4U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	for (int i = 0; i < 4; i++) {
		new_reno_send(ctx, 1U);
	}

	zassert_equal(rtt_segments, 4U, "%u segments sent", rtt_segments);

	/* Wait for the RTO, but not for the second one after the backoff */
	k_msleep((net_tcp_get_rto(conn) * 5U) / 4U);
	zexpect_equal(rtt_segments, 5U, "%u segments after the RTO", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Resent %u after the RTO", rtt_last_seq - base);
	if ((rtt_segments != 5U) || (rtt_last_seq != base)) {
		/* The next steps need the retransmission after the RTO; the
		 * test must still close the connection.
		 */
		goto close;
	}

	rtt_segments = 0U;
	rtt_inject_ack(base + mss);
	zexpect_equal(rtt_segments, 2U, "%u segments after the ACK of the first one", rtt_segments);
	if (rtt_segments == 2U) {
		zexpect_equal(rtt_tx_seq[1], base + (2U * mss), "Resent %u, expected %u",
			      rtt_tx_seq[1] - base, 2U * mss);
	}

	rtt_segments = 0U;
	rtt_inject_ack(base + mss);
	zexpect_equal(dup_ack_count(conn), 1U, "%u duplicate ACKs counted", dup_ack_count(conn));
	zexpect_equal(rtt_segments, 0U, "%u segments after the duplicate ACK", rtt_segments);

close:
	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, set cwnd to 4 MSS in slow start, write 30 bytes, then one
 *   full-sized segment, the peer answers the first segment with a
 *   duplicate ACK,
 *   expect the first segment again after the RTO, with a cwnd of 1 MSS,
 *   expect the send window to be closed and a write to fail: the data in
 *   the queue is above cwnd, and limited transmit (1 MSS more for the
 *   duplicate ACK) does not apply to the retransmission after an RTO.
 */
ZTEST(net_tcp, test_client_new_reno_rto_send_window)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	static const uint8_t data[TESTER_SACK_MSS];
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	int ret;

	ctx = new_reno_connect(4U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	ret = net_context_send(ctx, data, 30U, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, 30, "Failed to send 30 bytes (%d)", ret);
	ret = net_context_send(ctx, data, mss, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, (int)mss, "Failed to send %u bytes (%d)", mss, ret);
	zexpect_equal(rtt_segments, 2U, "%u segments sent", rtt_segments);

	rtt_inject_ack(base);
	zexpect_equal(dup_ack_count(conn), 1U, "%u duplicate ACKs counted", dup_ack_count(conn));

	/* Wait for the RTO, but not for the second one after the backoff */
	k_msleep((net_tcp_get_rto(conn) * 5U) / 4U);
	zexpect_equal(rtt_segments, 3U, "%u segments after the RTO", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Resent %u after the RTO", rtt_last_seq - base);
	zexpect_equal(conn->ca.cwnd, mss, "cwnd %u after the RTO", conn->ca.cwnd);

	zexpect_equal(k_sem_count_get(&conn->tx_sem), 0U, "Send window open after the RTO");
	ret = net_context_send(ctx, data, mss, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, -EAGAIN, "Write after the RTO (%d)", ret);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   send 10 segments, three duplicate ACKs start the fast recovery,
 *   the peer acknowledges all the data: the fast recovery ends with an ACK
 *   of recover (RFC 6582 section 3.2), ssthresh and cwnd are 5 MSS,
 *   send five segments with one write each: cwnd is full,
 *   the peer sends two duplicate ACKs, each of them lets one more write go
 *   out (limited transmit),
 *   the peer sends a third duplicate ACK,
 *   expect no fast retransmit and no change of ssthresh and cwnd: the ACK
 *   does not cover more than recover (step 2),
 *   expect the send window to be closed and a write to fail: limited
 *   transmit ends at the third duplicate ACK.
 */
ZTEST(net_tcp, test_client_new_reno_no_fast_retransmit_at_recover)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	static const uint8_t data[TESTER_SACK_MSS];
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t recover;
	uint32_t base;
	int ret;

	ctx = new_reno_fast_recovery(&base);
	conn = ctx->tcp;
	recover = base + (NEW_RENO_SEGMENTS * mss);

	rtt_inject_ack(recover);
	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, 0U, "Still in fast recovery");
	zexpect_equal(conn->ca.cwnd, 5U * mss, "cwnd %u after the fast recovery", conn->ca.cwnd);

	rtt_segments = 0U;
	for (uint32_t i = 0U; i < 7U; i++) {
		if (i >= 5U) {
			rtt_inject_ack(recover);
		}

		ret = net_context_send(ctx, data, mss, NULL, K_NO_WAIT, NULL);
		zexpect_equal(ret, (int)mss, "Write %u (%d)", i, ret);
	}

	zexpect_equal(rtt_segments, 7U, "%u segments sent", rtt_segments);

	rtt_segments = 0U;
	rtt_inject_ack(recover);
	zexpect_equal(dup_ack_count(conn), 3U, "%u duplicate ACKs counted", dup_ack_count(conn));
	zexpect_equal(rtt_segments, 0U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, 0U, "Fast recovery started");
	zexpect_equal(conn->ca.ssthresh, 5U * mss, "ssthresh %u", conn->ca.ssthresh);
	zexpect_equal(conn->ca.cwnd, 5U * mss, "cwnd %u", conn->ca.cwnd);

	zexpect_equal(k_sem_count_get(&conn->tx_sem), 0U, "Send window open with a full cwnd");
	ret = net_context_send(ctx, data, mss, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, -EAGAIN, "Write with a full cwnd (%d)", ret);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   send 10 segments, three duplicate ACKs start the fast recovery, and an
 *   ACK of all the data (recover) ends it,
 *   send five segments, the peer acknowledges the first one: the ACK is now
 *   past recover,
 *   expect recover to move along, to the last acknowledged byte,
 *   the second segment is lost, the peer sends three duplicate ACKs,
 *   expect the fast retransmit of the second segment and a new fast
 *   recovery (RFC 6582 section 3.2, step 2).
 */
ZTEST(net_tcp, test_client_new_reno_fast_retransmit_past_recover)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t recover;
	uint32_t base;

	ctx = new_reno_fast_recovery(&base);
	conn = ctx->tcp;
	recover = base + (NEW_RENO_SEGMENTS * mss);

	rtt_inject_ack(recover);
	zexpect_equal(conn->ca.recover, recover, "recover moved by %d after an ACK up to it",
		      (int)(conn->ca.recover - recover));

	for (int i = 0; i < 5; i++) {
		new_reno_send(ctx, 1U);
	}

	rtt_inject_ack(recover + mss);
	zexpect_equal(conn->ca.recover, recover + mss - 1U, "recover %d after an ACK past it",
		      (int)(conn->ca.recover - recover));

	rtt_segments = 0U;
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(recover + mss);
	}

	zexpect_true(conn->ca.pending_fast_retransmit_bytes > 0U, "Not in fast recovery");
	zexpect_true(rtt_segments > 0U, "No fast retransmit");
	if (rtt_segments > 0U) {
		zexpect_equal(rtt_tx_seq[0], recover + mss, "Fast retransmit of %u, expected %u",
			      rtt_tx_seq[0] - base, recover + mss - base);
	}

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, write 30 bytes, the peer does not answer,
 *   expect the same 30 bytes again after the RTO,
 *   write 50 bytes: they wait for the ACKs,
 *   expect a segment of 80 bytes after the second RTO: it also takes the
 *   bytes that waited,
 *   the peer acknowledges it, send two segments,
 *   the peer sends three duplicate ACKs,
 *   expect no fast retransmit: recover is the end of the last
 *   retransmission (RFC 6582 section 3.2, step 4), and the ACK does not
 *   cover more than that.
 */
ZTEST(net_tcp, test_client_new_reno_no_fast_retransmit_after_long_resend)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	static const uint8_t data[50];
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	int ret;

	ctx = new_reno_connect(4U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	ret = net_context_send(ctx, data, 30U, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, 30, "Failed to send 30 bytes (%d)", ret);

	/* Wait for the RTO, but not for the second one after the backoff */
	k_msleep((net_tcp_get_rto(conn) * 5U) / 4U);
	zexpect_equal(rtt_segments, 2U, "%u segments after the RTO", rtt_segments);
	zexpect_equal(rtt_last_len, 30U, "Resent %zu bytes", rtt_last_len);

	ret = net_context_send(ctx, data, 50U, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, 50, "Failed to queue 50 bytes (%d)", ret);

	/* The RTO now has the backoff. A part of it is over already, so this
	 * waits for the second RTO, but not for the end of the last retry.
	 */
	k_msleep(net_tcp_get_rto(conn));
	zexpect_equal(rtt_segments, 3U, "%u segments after the second RTO", rtt_segments);
	zexpect_equal(rtt_last_len, mss, "Resent %zu bytes", rtt_last_len);
	if ((rtt_segments != 3U) || (rtt_last_len != mss)) {
		/* The next steps need this retransmission; the test must
		 * still close the connection.
		 */
		goto close;
	}

	rtt_inject_ack(base + mss);
	rtt_segments = 0U;
	new_reno_send(ctx, 1U);
	new_reno_send(ctx, 1U);
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base + mss);
	}

	zexpect_equal(dup_ack_count(conn), 3U, "%u duplicate ACKs counted", dup_ack_count(conn));
	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, 0U, "Fast recovery started");
	zexpect_equal(rtt_segments, 2U, "%u segments after three duplicate ACKs", rtt_segments);

close:
	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect with a cwnd of 1 MSS, write two segments: cwnd lets only the
 *   first one out,
 *   the peer acknowledges it with a zero window, and the retransmission
 *   timer expires with no data in flight,
 *   the peer opens the window, expect the second segment, which was not
 *   sent before,
 *   it is lost, the peer sends three duplicate ACKs,
 *   expect the fast retransmit: no data went out twice, so the timer did
 *   not move recover.
 */
ZTEST(net_tcp, test_client_new_reno_fast_retransmit_after_zero_window)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_connect(1U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	new_reno_send(ctx, 2U);
	zexpect_equal(rtt_segments, 1U, "%u segments sent", rtt_segments);

	tester_win = 0U;
	rtt_inject_ack(base + mss);
	k_msleep((net_tcp_get_rto(conn) * 5U) / 4U);
	zexpect_false(k_work_delayable_is_pending(&conn->send_data_timer),
		      "Retransmission timer runs with a zero window");
	zexpect_equal(rtt_segments, 1U, "%u segments with a zero window", rtt_segments);

	tester_win = NET_IPV6_MTU;
	rtt_inject_ack(base + mss);
	zexpect_equal(rtt_segments, 2U, "%u segments after the window update", rtt_segments);

	rtt_segments = 0U;
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base + mss);
	}

	zexpect_true(conn->ca.pending_fast_retransmit_bytes > 0U, "Not in fast recovery");
	zexpect_equal(rtt_segments, 1U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_equal(rtt_last_seq, base + mss, "Fast retransmit of %u", rtt_last_seq - base);

	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, set cwnd to 4 MSS in slow start, send four segments, the
 *   peer answers none,
 *   expect the first segment again after the RTO,
 *   the peer acknowledges it, and the second and third segment go out
 *   again,
 *   the peer sends three duplicate ACKs,
 *   expect no segment and no fast recovery: the RTO set recover to the end
 *   of the fourth segment, and the ACK does not cover more than that
 *   (RFC 6582 section 3.2, steps 2 and 4).
 */
ZTEST(net_tcp, test_client_new_reno_no_fast_retransmit_after_rto)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_connect(4U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	for (int i = 0; i < 4; i++) {
		new_reno_send(ctx, 1U);
	}

	zassert_equal(rtt_segments, 4U, "%u segments sent", rtt_segments);

	/* Wait for the RTO, but not for the second one after the backoff */
	k_msleep((net_tcp_get_rto(conn) * 5U) / 4U);
	zexpect_equal(rtt_segments, 5U, "%u segments after the RTO", rtt_segments);
	if (rtt_segments != 5U) {
		/* The next steps need the retransmission after the RTO; the
		 * test must still close the connection.
		 */
		goto close;
	}

	rtt_inject_ack(base + mss);
	zexpect_equal(rtt_segments, 7U, "%u segments after the ACK of the first one", rtt_segments);
	if (rtt_segments != 7U) {
		goto close;
	}

	rtt_segments = 0U;
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base + mss);
	}

	zexpect_equal(dup_ack_count(conn), 3U, "%u duplicate ACKs counted", dup_ack_count(conn));
	zexpect_equal(conn->ca.pending_fast_retransmit_bytes, 0U, "Fast recovery started");
	zexpect_equal(rtt_segments, 0U, "%u segments after three duplicate ACKs", rtt_segments);

close:
	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, set cwnd to 10 MSS in slow start, send 9 segments, then one
 *   write of 5 segments: cwnd lets only one of them out,
 *   the first segment is lost, the peer sends two duplicate ACKs, and
 *   limited transmit sends two new segments,
 *   the third duplicate ACK starts the fast recovery: ssthresh 5 MSS,
 *   cwnd 8 MSS, 12 MSS in flight,
 *   the peer sends five more duplicate ACKs,
 *   expect cwnd to grow by 1 MSS for each of them (RFC 5681 section 3.2,
 *   step 4), and the next new segment as soon as cwnd is above the data
 *   in flight, without a new write of the application (step 5).
 */
ZTEST(net_tcp, test_client_new_reno_fast_recovery_new_data)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_connect(10U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	for (int i = 0; i < 9; i++) {
		new_reno_send(ctx, 1U);
	}

	new_reno_send(ctx, 5U);
	zassert_equal(rtt_segments, 10U, "%u segments sent", rtt_segments);

	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base);
	}

	/* Two segments of limited transmit and the fast retransmit */
	zexpect_equal(rtt_segments, 13U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_equal(rtt_last_seq, base, "Fast retransmit of %u", rtt_last_seq - base);
	zexpect_equal(conn->ca.cwnd, 8U * mss, "cwnd %u after the fast retransmit", conn->ca.cwnd);
	if ((rtt_segments != 13U) || (conn->ca.cwnd != (8U * mss))) {
		/* The next steps need this state; the test must still close
		 * the connection.
		 */
		goto close;
	}

	rtt_segments = 0U;
	for (int i = 0; i < 4; i++) {
		rtt_inject_ack(base);
	}

	zexpect_equal(rtt_segments, 0U, "%u segments with cwnd %u at or below the flight",
		      rtt_segments, conn->ca.cwnd);

	rtt_inject_ack(base);
	zexpect_equal(conn->ca.cwnd, 13U * mss, "cwnd %u after eight duplicate ACKs",
		      conn->ca.cwnd);
	zexpect_equal(rtt_segments, 1U, "%u segments after the eighth duplicate ACK", rtt_segments);
	if (rtt_segments > 0U) {
		zexpect_equal(rtt_tx_seq[0], base + (12U * mss), "Sent %u, expected %u",
			      rtt_tx_seq[0] - base, 12U * mss);
	}

close:
	rtt_hold = false;
	rtt_close(ctx);
#endif
}

/* Test case scenario IPv4, the peer does not offer SACK
 *   connect, set cwnd to 2 MSS in slow start, send one segment, then one
 *   write of 4 segments: cwnd lets one of them out,
 *   the first segment is lost, the peer sends two duplicate ACKs, and
 *   limited transmit sends two new segments: 4 MSS in flight,
 *   the third duplicate ACK starts the fast recovery: ssthresh 2 MSS,
 *   cwnd 5 MSS,
 *   expect the fast retransmit and, on the same duplicate ACK, the last
 *   new segment (RFC 5681 section 3.2, step 5).
 */
ZTEST(net_tcp, test_client_new_reno_fast_recovery_new_data_at_start)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_FAST_RETRANSMIT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

#if defined(CONFIG_NET_TCP_FAST_RETRANSMIT) && defined(CONFIG_NET_TCP_CONGESTION_AVOIDANCE)
	const uint32_t mss = TESTER_SACK_MSS;
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = new_reno_connect(2U, 16U);
	conn = ctx->tcp;
	base = conn->seq;
	new_reno_send(ctx, 1U);
	new_reno_send(ctx, 4U);
	zassert_equal(rtt_segments, 2U, "%u segments sent", rtt_segments);

	rtt_inject_ack(base);
	rtt_inject_ack(base);
	zexpect_equal(rtt_segments, 4U, "%u segments after two duplicate ACKs", rtt_segments);
	if (rtt_segments != 4U) {
		/* The next step needs this state; the test must still close
		 * the connection.
		 */
		goto close;
	}

	rtt_segments = 0U;
	rtt_inject_ack(base);
	zexpect_equal(conn->ca.ssthresh, 2U * mss, "ssthresh %u after the fast retransmit",
		      conn->ca.ssthresh);
	zexpect_equal(conn->ca.cwnd, 5U * mss, "cwnd %u after the fast retransmit", conn->ca.cwnd);
	zexpect_equal(rtt_segments, 2U, "%u segments after the third duplicate ACK", rtt_segments);
	if (rtt_segments == 2U) {
		zexpect_equal(rtt_tx_seq[0], base, "Fast retransmit of %u", rtt_tx_seq[0] - base);
		zexpect_equal(rtt_tx_seq[1], base + (4U * mss), "Sent %u, expected %u",
			      rtt_tx_seq[1] - base, 4U * mss);
	}

close:
	rtt_hold = false;
	rtt_close(ctx);
#endif
}

#if defined(CONFIG_NET_TCP_SACK_RECV) || defined(CONFIG_NET_TCP_SACK_SEND)
/* Connect to a tester that offers SACK and an MSS of TESTER_SACK_MSS. The
 * handshake takes 70 ms, so the RTO of about 210 ms leaves time for the ACKs
 * of a test. The congestion window is opened, so that a test can have many
 * segments in flight without slow start.
 */
static struct net_context *sack_connect(void)
{
	struct net_context *ctx;
	struct tcp *conn;

	tester_sack_opts_len = 0U;
	tester_win = NET_IPV6_MTU;
	rtt_rst_seen = false;

	ctx = rtt_connect_as(TEST_CLIENT_SACK, 70U, false);
	conn = ctx->tcp;
	zassert_true(conn->sack_perm, "SACK not negotiated");

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	conn->ca.cwnd = 16U * TESTER_SACK_MSS;
	conn->ca.ssthresh = conn->ca.cwnd;
#endif

	return ctx;
}

static void sack_close(struct net_context *ctx)
{
	tester_sack_opts_len = 0U;
	rtt_hold = false;
	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   connect with SACK, the peer sends a segment after a hole,
 *   expect the duplicate ACK to report the segment in a SACK block only when
 *   CONFIG_NET_TCP_SACK_RECV is enabled.
 */
ZTEST(net_tcp, test_client_sack_recv_block)
{
	struct net_context *ctx;
	struct net_pkt *data;

	ctx = sack_connect();
	rtt_ack_sack_left = 0U;
	rtt_ack_sack_right = 0U;

	seq += 10U;
	data = prepare_data_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port, "BBBBB", 5U);
	seq -= 10U;
	zassert_not_null(data, "Failed to prepare data");
	zassert_ok(net_recv_data(net_iface, data), "Failed to send data");
	k_msleep(10);

	if (IS_ENABLED(CONFIG_NET_TCP_SACK_RECV)) {
		zexpect_equal(rtt_ack_sack_left, seq + 10U, "SACK block from %u",
			      rtt_ack_sack_left - seq);
		zexpect_equal(rtt_ack_sack_right, seq + 15U, "SACK block to %u",
			      rtt_ack_sack_right - seq);
	} else {
		zexpect_equal(rtt_ack_sack_right, 0U, "SACK block with SACK_RECV disabled");
	}

	sack_close(ctx);
}

#if defined(CONFIG_NET_TCP_SACK_SEND)
/* Send count segments of len bytes, which the tester does not answer */
static void sack_send(struct net_context *ctx, uint32_t count, uint32_t len)
{
	static const uint8_t data[TESTER_SACK_MSS];
	int ret;

	zassert_true(len <= TESTER_SACK_MSS, "Segments of %u bytes", len);

	rtt_hold = true;
	rtt_segments = 0U;

	for (uint32_t i = 0U; i < count; i++) {
		ret = net_context_send(ctx, data, len, NULL, K_NO_WAIT, NULL);
		zassert_equal(ret, len, "Failed to send data (%d)", ret);
	}

	k_msleep(10);
	zassert_equal(rtt_segments, count, "%u of %u segments sent", rtt_segments, count);
	zassert_equal(rtt_tx_len[0], len, "Segment of %u bytes", rtt_tx_len[0]);

	rtt_segments = 0U;
}

/* Put count SACK blocks on the next segment of the tester. The edges are
 * pairs of left and right edges, as offsets from base.
 */
static void sack_opts_set(uint32_t base, const int32_t *edges, size_t count)
{
	zassert_true(count <= NET_TCP_SACK_MAX_BLOCKS, "%zu SACK blocks", count);

	if (count > 0U) {
		tester_sack_opts[0] = NET_TCP_NOP_OPT;
		tester_sack_opts[1] = NET_TCP_NOP_OPT;
		tester_sack_opts[2] = NET_TCP_SACK_OPT;
		tester_sack_opts[3] = (uint8_t)(2U + (count * NET_TCP_SACK_BLOCK_SIZE));

		for (size_t i = 0U; i < count; i++) {
			uint8_t *block = &tester_sack_opts[4U + (i * NET_TCP_SACK_BLOCK_SIZE)];

			sys_put_be32(base + (uint32_t)edges[2U * i], block);
			sys_put_be32(base + (uint32_t)edges[(2U * i) + 1U], block + 4);
		}

		tester_sack_opts_len = (uint8_t)(4U + (count * NET_TCP_SACK_BLOCK_SIZE));
	}
}

/* Send an ACK of base + ack_off that carries count SACK blocks */
static void sack_inject(uint32_t base, uint32_t ack_off, const int32_t *edges, size_t count)
{
	sack_opts_set(base, edges, count);
	rtt_inject_ack(base + ack_off);
	tester_sack_opts_len = 0U;
}

/* As sack_inject(), but the blocks come on a segment with data after a hole,
 * which is not a duplicate ACK in the sense of RFC 5681.
 */
static void sack_inject_data(uint32_t base, uint32_t ack_off, const int32_t *edges, size_t count)
{
	struct net_pkt *data;

	sack_opts_set(base, edges, count);
	ack = base + ack_off;
	seq += 10U;
	data = prepare_data_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port, "BBBBB", 5U);
	seq -= 10U;
	tester_sack_opts_len = 0U;
	zassert_not_null(data, "Failed to prepare data");
	zassert_ok(net_recv_data(net_iface, data), "Failed to send data");
	k_msleep(5);
}


/* Test case scenario IPv4
 *   connect with SACK, send 8 segments of 20 bytes,
 *   the peer loses the third one and SACKs the ones after it,
 *   expect only the lost segment to be resent, on the third duplicate ACK,
 *   although less than two full-sized segments are SACKed (RFC 6675
 *   section 5, step 1),
 *   expect no further retransmission when the rest is SACKed,
 *   expect the recovery to end on the ACK of all data, with cwnd at ssthresh.
 */
ZTEST(net_tcp, test_client_sack_single_loss)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 8U, SMALL_SEG(1));

	sack_inject(base, SMALL_SEG(2), (const int32_t[]){SMALL_SEG(3), SMALL_SEG(4)}, 1U);
	sack_inject(base, SMALL_SEG(2), (const int32_t[]){SMALL_SEG(3), SMALL_SEG(5)}, 1U);
	zexpect_equal(rtt_segments, 0U, "Retransmission before three duplicate ACKs");

	sack_inject(base, SMALL_SEG(2), (const int32_t[]){SMALL_SEG(3), SMALL_SEG(6)}, 1U);
	zexpect_true(conn->sack_recovery, "No loss recovery");
	zexpect_equal(rtt_segments, 1U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base + SMALL_SEG(2), "Resent %u", rtt_tx_seq[0] - base);
	zexpect_equal(rtt_tx_len[0], SMALL_SEG(1), "Resent %u bytes", rtt_tx_len[0]);

	sack_inject(base, SMALL_SEG(2), (const int32_t[]){SMALL_SEG(3), SMALL_SEG(7)}, 1U);
	sack_inject(base, SMALL_SEG(2), (const int32_t[]){SMALL_SEG(3), SMALL_SEG(8)}, 1U);
	zexpect_equal(rtt_segments, 1U, "%u segments resent", rtt_segments);

	rtt_inject_ack(base + SMALL_SEG(8));
	zexpect_false(conn->sack_recovery, "Recovery did not end");
	zexpect_equal(conn->sack_count, 0U, "%u ranges left", conn->sack_count);
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	zexpect_equal(conn->ca.cwnd, conn->ca.ssthresh, "cwnd %u, ssthresh %u", conn->ca.cwnd,
		      conn->ca.ssthresh);
#endif

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 8 segments of 20 bytes, the third one arrives late,
 *   two duplicate ACKs with SACK blocks, then the ACK of the late segment,
 *   then a duplicate ACK for another segment out of order,
 *   expect no retransmission, as the cumulative ACK resets the count of
 *   duplicate ACKs (RFC 6675 section 5).
 */
ZTEST(net_tcp, test_client_sack_reordering)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 8U, SMALL_SEG(1));

	sack_inject(base, SMALL_SEG(2), (const int32_t[]){SMALL_SEG(3), SMALL_SEG(4)}, 1U);
	sack_inject(base, SMALL_SEG(2), (const int32_t[]){SMALL_SEG(3), SMALL_SEG(5)}, 1U);
	rtt_inject_ack(base + SMALL_SEG(5));
	sack_inject(base, SMALL_SEG(5), (const int32_t[]){SMALL_SEG(6), SMALL_SEG(7)}, 1U);
	zexpect_false(conn->sack_recovery, "Loss recovery after reordering");
	zexpect_equal(rtt_segments, 0U, "%u segments resent", rtt_segments);

	rtt_inject_ack(base + SMALL_SEG(8));
	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 8 segments, the peer loses the first one and sends duplicate ACKs
 *   without a SACK option, which RFC 2018 section 4 allows,
 *   expect the first segment to be resent on the third duplicate ACK,
 *   expect the send window to be closed, as the queued data exceeds the
 *   reduced cwnd.
 */
ZTEST(net_tcp, test_client_sack_plain_dup_acks)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 8U, TESTER_SACK_MSS);
	zassert_equal(k_sem_count_get(&conn->tx_sem), 1U, "Send window closed");

	rtt_inject_ack(base);
	rtt_inject_ack(base);
	zexpect_equal(rtt_segments, 0U, "Retransmission before three duplicate ACKs");

	rtt_inject_ack(base);
	zexpect_true(conn->sack_recovery, "No loss recovery");
	zexpect_equal(rtt_segments, 1U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base, "Resent %u", rtt_tx_seq[0] - base);
	zexpect_equal(rtt_tx_len[0], TESTER_SACK_MSS, "Resent %u bytes", rtt_tx_len[0]);
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	zexpect_equal(k_sem_count_get(&conn->tx_sem), 0U, "Send window open with cwnd %u",
		      conn->ca.cwnd);
#endif

	rtt_inject_ack(base + SEG(8));
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   connect with SACK and with Nagle's algorithm on, send one full-sized
 *   segment, then a small one that Nagle's algorithm holds back,
 *   the peer acknowledges the first segment with a zero window,
 *   before the RTO, the peer opens its window with an ACK of no new data,
 *   expect the small segment to be sent, and the window update not to count
 *   as a duplicate ACK (RFC 5681, section 2): it changes the window, and
 *   the data in flight was sent after it,
 *   the peer sends two duplicate ACKs,
 *   expect no loss recovery,
 *   the peer sends one more duplicate ACK,
 *   expect the loss recovery to send the small segment again.
 */
ZTEST(net_tcp, test_client_sack_zero_window_reopen)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	int no_delay = 0;
	int ret;

	rtt_test_start();

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;

	/* A zexpect check that fails lets the test go on to sack_close(). An
	 * assertion that fails in a helper still ends the test at once.
	 */
	zexpect_ok(net_tcp_set_option(ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Failed to enable Nagle");

	sack_send(ctx, 1U, TESTER_SACK_MSS);
	ret = net_context_send(ctx, "BBBBB", 5U, NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, 5, "Failed to send data (%d)", ret);
	zexpect_equal(rtt_segments, 0U, "%u segments with Nagle's algorithm", rtt_segments);

	tester_win = 0U;
	rtt_inject_ack(base + SEG(1));
	zexpect_equal(conn->send_win, 0U, "Send window %u, expected 0", conn->send_win);

	tester_win = NET_IPV6_MTU;
	rtt_inject_ack(base + SEG(1));
	zexpect_equal(rtt_segments, 1U, "%u segments after the window update", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base + SEG(1), "Sent %u", rtt_tx_seq[0] - base);

	rtt_inject_ack(base + SEG(1));
	rtt_inject_ack(base + SEG(1));
	zexpect_false(conn->sack_recovery, "Loss recovery after two duplicate ACKs");
	zexpect_equal(rtt_segments, 1U, "%u segments after two duplicate ACKs", rtt_segments);

	rtt_inject_ack(base + SEG(1));
	zexpect_true(conn->sack_recovery, "No loss recovery");
	zexpect_equal(rtt_segments, 2U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_equal(rtt_tx_seq[1], base + SEG(1), "Resent %u", rtt_tx_seq[1] - base);

	rtt_inject_ack(base + SEG(1) + 5U);
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   connect with SACK, send one segment, the peer acknowledges it,
 *   the peer sends three more ACKs of it, with no data in flight,
 *   expect no duplicate ACK count: with no data in flight, these ACKs are
 *   not duplicate ACKs (RFC 5681, section 2),
 *   send one segment, the peer answers none,
 *   the peer sends one duplicate ACK,
 *   expect no loss recovery,
 *   the peer sends two more duplicate ACKs,
 *   expect the loss recovery to send the segment again.
 */
ZTEST(net_tcp, test_client_sack_idle_acks)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	rtt_test_start();

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;

	/* A zexpect check that fails lets the test go on to sack_close(). An
	 * assertion that fails in a helper still ends the test at once.
	 */
	sack_send(ctx, 1U, TESTER_SACK_MSS);
	rtt_inject_ack(base + SEG(1));
	for (int i = 0; i < 3; i++) {
		rtt_inject_ack(base + SEG(1));
	}

	zexpect_equal(dup_ack_count(conn), 0U, "%u duplicate ACKs with no data in flight",
		      dup_ack_count(conn));

	sack_send(ctx, 1U, TESTER_SACK_MSS);
	rtt_inject_ack(base + SEG(1));
	zexpect_false(conn->sack_recovery, "Loss recovery after one duplicate ACK");
	zexpect_equal(rtt_segments, 0U, "%u segments after one duplicate ACK", rtt_segments);

	rtt_inject_ack(base + SEG(1));
	rtt_inject_ack(base + SEG(1));
	zexpect_true(conn->sack_recovery, "No loss recovery");
	zexpect_equal(rtt_segments, 1U, "%u segments after three duplicate ACKs", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base + SEG(1), "Resent %u", rtt_tx_seq[0] - base);

	rtt_inject_ack(base + SEG(2));
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 8 segments, the peer loses the second and the fifth, SACKs the
 *   third and the fourth, and drops the segments after the fifth, so its
 *   next duplicate ACK repeats the same SACK block,
 *   expect the second segment to be resent on that third duplicate ACK.
 */
ZTEST(net_tcp, test_client_sack_repeated_block)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 8U, TESTER_SACK_MSS);

	sack_inject(base, SEG(1), (const int32_t[]){SEG(2), SEG(3)}, 1U);
	sack_inject(base, SEG(1), (const int32_t[]){SEG(2), SEG(4)}, 1U);
	zexpect_equal(rtt_segments, 0U, "Retransmission before three duplicate ACKs");

	sack_inject(base, SEG(1), (const int32_t[]){SEG(2), SEG(4)}, 1U);
	zexpect_true(conn->sack_recovery, "No loss recovery");
	zexpect_equal(rtt_segments, 1U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base + SEG(1), "Resent %u", rtt_tx_seq[0] - base);

	rtt_inject_ack(base + SEG(8));
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   with a scoreboard of one or two ranges, send 8 segments, the peer loses
 *   every other one and reports the others on segments that carry data,
 *   expect a block that does not fit the scoreboard to count as new SACK
 *   information only when it reports octets not reported before (RFC 6675
 *   section 2),
 *   expect the first segment to be resent on the third segment with new
 *   SACK information.
 */
ZTEST(net_tcp, test_client_sack_scoreboard_full_dup_acks)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	/* With three ranges, IsLost() starts the recovery on its own */
	if (CONFIG_NET_TCP_SACK_SCOREBOARD > 2) {
		ztest_test_skip();
	}

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 8U, TESTER_SACK_MSS);

	sack_inject_data(base, 0U, (const int32_t[]){SEG(1), SEG(2)}, 1U);
	sack_inject_data(base, 0U, (const int32_t[]){SEG(3), SEG(4), SEG(1), SEG(2)}, 2U);
	sack_inject_data(base, 0U, (const int32_t[]){SEG(3), SEG(4), SEG(1), SEG(2)}, 2U);
	zexpect_false(conn->sack_recovery, "Loss recovery on a repeated block");
	zexpect_equal(rtt_segments, 0U, "%u segments resent", rtt_segments);

	sack_inject_data(base, 0U,
			 (const int32_t[]){SEG(5), SEG(6), SEG(3), SEG(4), SEG(1), SEG(2)}, 3U);
	zexpect_true(conn->sack_recovery, "No loss recovery");
	zexpect_equal(rtt_segments, 1U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base, "Resent %u", rtt_tx_seq[0] - base);

	rtt_inject_ack(base + SEG(8));
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 8 segments, the peer loses the first one and SACKs the next three
 *   in one ACK,
 *   expect the first segment to be resent at once, as more than two segments
 *   are SACKed above it (IsLost() of RFC 6675),
 *   expect no RTT sample from the ACK that follows (Karn's algorithm).
 */
ZTEST(net_tcp, test_client_sack_lost_entry)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	uint32_t srtt;
	uint32_t rttvar;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	srtt = conn->srtt;
	rttvar = conn->rttvar;
	sack_send(ctx, 8U, TESTER_SACK_MSS);
	zassert_true(conn->rtt_pending, "First segment not timed");

	sack_inject(base, 0U, (const int32_t[]){SEG(1), SEG(4)}, 1U);
	zexpect_true(conn->sack_recovery, "No loss recovery");
	zexpect_equal(rtt_segments, 1U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base, "Resent %u", rtt_tx_seq[0] - base);
	zexpect_false(conn->rtt_pending, "Sample kept across a retransmission");

	rtt_inject_ack(base + SEG(8));
	zexpect_false(conn->sack_recovery, "Recovery did not end");
	zexpect_equal(conn->srtt, srtt, "SRTT changed by a retransmitted segment");
	zexpect_equal(conn->rttvar, rttvar, "RTTVAR changed by a retransmitted segment");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 10 segments, the peer loses the second and the fifth,
 *   expect both to be resent once, in order, without a timeout.
 */
ZTEST(net_tcp, test_client_sack_holes)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	if (CONFIG_NET_TCP_SACK_SCOREBOARD < 2) {
		ztest_test_skip();
	}

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 10U, TESTER_SACK_MSS);

	sack_inject(base, SEG(1), (const int32_t[]){SEG(2), SEG(4)}, 1U);
	zexpect_equal(rtt_segments, 0U, "Retransmission after one duplicate ACK");

	sack_inject(base, SEG(1), (const int32_t[]){SEG(5), SEG(7), SEG(2), SEG(4)}, 2U);
	zexpect_true(conn->sack_recovery, "No loss recovery");

	sack_inject(base, SEG(1), (const int32_t[]){SEG(5), SEG(10), SEG(2), SEG(4)}, 2U);
	zexpect_equal(rtt_segments, 2U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base + SEG(1), "First resent %u", rtt_tx_seq[0] - base);
	zexpect_equal(rtt_tx_seq[1], base + SEG(4), "Second resent %u", rtt_tx_seq[1] - base);

	rtt_inject_ack(base + SEG(10));
	zexpect_false(conn->sack_recovery, "Recovery did not end");
	zexpect_equal(rtt_segments, 2U, "%u segments resent", rtt_segments);

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 10 segments, the peer loses the second and the eighth and reports
 *   the rest in one ACK,
 *   expect the second segment to be resent as lost, and the eighth one too,
 *   since cwnd allows it, although only two segments are SACKed above it
 *   (RFC 6675 NextSeg() rule 3).
 */
ZTEST(net_tcp, test_client_sack_unlost_hole)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	if (CONFIG_NET_TCP_SACK_SCOREBOARD < 2) {
		ztest_test_skip();
	}

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 10U, TESTER_SACK_MSS);

	sack_inject(base, SEG(1), (const int32_t[]){SEG(8), SEG(10), SEG(2), SEG(7)}, 2U);
	zexpect_true(conn->sack_recovery, "No loss recovery");
	zexpect_equal(rtt_segments, 2U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base + SEG(1), "First resent %u", rtt_tx_seq[0] - base);
	zexpect_equal(rtt_tx_seq[1], base + SEG(7), "Second resent %u", rtt_tx_seq[1] - base);

	rtt_inject_ack(base + SEG(10));
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   queue 12 segments with cwnd at 6 segments, so 6 are sent,
 *   the peer loses the first two and SACKs the other four,
 *   expect cwnd to drop to 3 segments, both lost segments to be resent and
 *   one new segment to be sent, as pipe allows (RFC 6675 NextSeg() rule 2),
 *   and not timed, since its ACK also covers the resent segments,
 *   the peer acknowledges the first segment,
 *   expect one more new segment.
 */
ZTEST(net_tcp, test_client_sack_new_data)
{
	static const uint8_t data[12U * TESTER_SACK_MSS];
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	conn->ca.cwnd = SEG(6);
#endif
	rtt_hold = true;
	rtt_segments = 0U;

	ret = net_context_send(ctx, data, sizeof(data), NULL, K_NO_WAIT, NULL);
	zassert_equal(ret, sizeof(data), "Failed to send data (%d)", ret);
	k_msleep(10);
	zassert_equal(rtt_segments, 6U, "%u segments sent", rtt_segments);
	rtt_segments = 0U;

	sack_inject(base, 0U, (const int32_t[]){SEG(2), SEG(6)}, 1U);
	zexpect_true(conn->sack_recovery, "No loss recovery");
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	zexpect_equal(conn->ca.cwnd, SEG(3), "cwnd %u", conn->ca.cwnd);
#endif
	zexpect_equal(rtt_segments, 3U, "%u segments sent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base, "First sent %u", rtt_tx_seq[0] - base);
	zexpect_equal(rtt_tx_seq[1], base + SEG(1), "Second sent %u", rtt_tx_seq[1] - base);
	zexpect_equal(rtt_tx_seq[2], base + SEG(6), "Third sent %u", rtt_tx_seq[2] - base);
	zexpect_false(conn->rtt_pending, "New data timed in loss recovery");

	sack_inject(base, SEG(1), (const int32_t[]){SEG(2), SEG(6)}, 1U);
	zexpect_equal(rtt_segments, 4U, "%u segments sent", rtt_segments);
	zexpect_equal(rtt_tx_seq[3], base + SEG(7), "Fourth sent %u", rtt_tx_seq[3] - base);

	rtt_inject_ack(base + SEG(8));
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 10 segments, the peer loses the first six,
 *   expect loss recovery with cwnd = ssthresh = five segments, half the data
 *   in flight, and only five segments resent, as pipe allows (RFC 6675 step C),
 *   the peer acknowledges the first one,
 *   expect the sixth segment to be resent.
 */
ZTEST(net_tcp, test_client_sack_pipe)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_CONGESTION_AVOIDANCE);

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 10U, TESTER_SACK_MSS);

	sack_inject(base, 0U, (const int32_t[]){SEG(6), SEG(10)}, 1U);
	zexpect_true(conn->sack_recovery, "No loss recovery");
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	zexpect_equal(conn->ca.cwnd, SEG(5), "cwnd %u", conn->ca.cwnd);
	zexpect_equal(conn->ca.ssthresh, SEG(5), "ssthresh %u", conn->ca.ssthresh);
#endif
	zexpect_equal(rtt_segments, 5U, "%u segments resent", rtt_segments);
	for (uint32_t i = 0U; i < MIN(rtt_segments, 5U); i++) {
		zexpect_equal(rtt_tx_seq[i], base + (i * TESTER_SACK_MSS), "Segment %u resent %u",
			      i, rtt_tx_seq[i] - base);
	}

	sack_inject(base, SEG(1), (const int32_t[]){SEG(6), SEG(10)}, 1U);
	zexpect_equal(rtt_segments, 6U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[5], base + SEG(5), "Resent %u", rtt_tx_seq[5] - base);

	rtt_inject_ack(base + SEG(10));
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 6 segments, the peer loses the first and the last,
 *   expect the first one to be resent,
 *   the peer acknowledges all but the last,
 *   expect the last one to be resent at once, as the rescue retransmission
 *   of RFC 6675 NextSeg() rule (4), and not after the RTO.
 */
ZTEST(net_tcp, test_client_sack_rescue)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 6U, TESTER_SACK_MSS);

	sack_inject(base, 0U, (const int32_t[]){SEG(1), SEG(5)}, 1U);
	zexpect_equal(rtt_segments, 1U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base, "Resent %u", rtt_tx_seq[0] - base);

	rtt_inject_ack(base + SEG(5));
	zexpect_true(conn->sack_recovery, "Recovery ended early");
	zexpect_equal(rtt_segments, 2U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[1], base + SEG(5), "Resent %u", rtt_tx_seq[1] - base);

	rtt_inject_ack(base + SEG(6));
	zexpect_false(conn->sack_recovery, "Recovery did not end");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 8 segments, the peer acknowledges them one at a time with SACK
 *   blocks below the cumulative ACK, beyond the data sent, with the edges
 *   swapped and with no data,
 *   expect the blocks to be ignored and no retransmission,
 *   the peer sends one ACK with an invalid and a valid block,
 *   expect the valid one to be recorded.
 */
ZTEST(net_tcp, test_client_sack_invalid_blocks)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 8U, TESTER_SACK_MSS);

	sack_inject(base, SEG(1), (const int32_t[]){0, SEG(1)}, 1U);
	sack_inject(base, SEG(2), (const int32_t[]){SEG(7), SEG(9)}, 1U);
	sack_inject(base, SEG(3), (const int32_t[]){SEG(5), SEG(4)}, 1U);
	sack_inject(base, SEG(4), (const int32_t[]){SEG(5), SEG(5)}, 1U);
	zexpect_equal(conn->sack_count, 0U, "%u ranges recorded", conn->sack_count);
	zexpect_false(conn->sack_recovery, "Loss recovery from invalid blocks");
	zexpect_equal(rtt_segments, 0U, "%u segments resent", rtt_segments);
	zexpect_false(rtt_rst_seen, "Connection reset");

	sack_inject(base, SEG(4), (const int32_t[]){0, SEG(1), SEG(5), SEG(6)}, 2U);
	zexpect_equal(conn->sack_count, 1U, "%u ranges recorded", conn->sack_count);
	zexpect_equal(conn->sack_ranges[0].left, base + SEG(5), "Range from %u",
		      conn->sack_ranges[0].left - base);
	zexpect_equal(conn->sack_ranges[0].right, base + SEG(6), "Range to %u",
		      conn->sack_ranges[0].right - base);

	rtt_inject_ack(base + SEG(8));
	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 2 segments, the peer sends a SACK option of 6 bytes, which holds no
 *   complete block,
 *   expect the option to be ignored, as SACK is only advisory, and the ACK
 *   to be processed without a reset.
 */
ZTEST(net_tcp, test_client_sack_bad_length)
{
	static const uint8_t bad_sack[8] = {
		0x01, 0x01, /* NOP, NOP */
		0x05, 0x06, 0x00, 0x00, 0x00, 0x64 /* SACK, 6 bytes */ };
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 2U, TESTER_SACK_MSS);

	memcpy(tester_sack_opts, bad_sack, sizeof(bad_sack));
	tester_sack_opts_len = sizeof(bad_sack);
	rtt_inject_ack(base + SEG(1));
	tester_sack_opts_len = 0U;
	zexpect_false(rtt_rst_seen, "RST for an invalid SACK option");
	zexpect_equal(conn->seq, base + SEG(1), "ACK not processed, seq at %u",
		      conn->seq - base);
	zexpect_equal(conn->sack_count, 0U, "%u ranges recorded", conn->sack_count);

	rtt_inject_ack(base + SEG(2));
	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 8 segments, the peer loses the third and SACKs the fourth,
 *   expect the RTO to resend the third segment and the SACK information to be
 *   discarded (RFC 2018 section 5),
 *   the peer acknowledges the third segment,
 *   expect the fourth one to be resent although it was SACKed, since the peer
 *   may have discarded it (RFC 2018 section 8),
 *   the peer sends three duplicate ACKs with new SACK information,
 *   expect no loss recovery before all data sent before the timeout is
 *   acknowledged (RFC 6675 section 5.1).
 */
ZTEST(net_tcp, test_client_sack_rto)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t base;

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, 8U, TESTER_SACK_MSS);

	sack_inject(base, SEG(2), (const int32_t[]){SEG(3), SEG(4)}, 1U);
	zassert_equal(conn->sack_count, 1U, "%u ranges recorded", conn->sack_count);

	/* One RTO, the next one comes after 1.5 times as long */
	k_msleep((net_tcp_get_rto(conn) * 5U) / 4U);
	zexpect_equal(rtt_segments, 1U, "%u segments resent", rtt_segments);
	zexpect_equal(rtt_tx_seq[0], base + SEG(2), "Resent %u", rtt_tx_seq[0] - base);
	zexpect_equal(conn->sack_count, 0U, "SACK information kept across the RTO");
	zexpect_true(conn->sack_rto_hold, "No recovery point after the RTO");

	rtt_inject_ack(base + SEG(3));
	zexpect_true(rtt_segments >= 2U, "Nothing resent after the ACK");
	zexpect_equal(rtt_tx_seq[1], base + SEG(3), "Resent %u", rtt_tx_seq[1] - base);

	sack_inject(base, SEG(3), (const int32_t[]){SEG(5), SEG(6)}, 1U);
	sack_inject(base, SEG(3), (const int32_t[]){SEG(5), SEG(7)}, 1U);
	sack_inject(base, SEG(3), (const int32_t[]){SEG(5), SEG(8)}, 1U);
	zexpect_false(conn->sack_recovery, "Loss recovery before the recovery point");

	rtt_inject_ack(base + SEG(8));
	zexpect_false(conn->sack_rto_hold, "Recovery point not reached");

	sack_close(ctx);
}

/* Test case scenario IPv4
 *   send 2 * (N + 1) segments, N being the size of the scoreboard, the peer
 *   loses every other one and SACKs the others from the highest down,
 *   expect the scoreboard to keep the N lowest ranges,
 *   the peer acknowledges all data,
 *   expect the scoreboard to be empty and the recovery to end.
 */
ZTEST(net_tcp, test_client_sack_scoreboard_full)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t count = 2U * (CONFIG_NET_TCP_SACK_SCOREBOARD + 1U);
	uint32_t base;

	if (count > 12U) {
		ztest_test_skip();
	}

	ctx = sack_connect();
	conn = ctx->tcp;
	base = conn->seq;
	sack_send(ctx, count, TESTER_SACK_MSS);

	for (int32_t i = CONFIG_NET_TCP_SACK_SCOREBOARD; i >= 0; i--) {
		int32_t left = ((2 * i) + 1) * (int32_t)TESTER_SACK_MSS;

		sack_inject(base, 0U, (const int32_t[]){left, left + (int32_t)TESTER_SACK_MSS}, 1U);
	}

	zassert_equal(conn->sack_count, CONFIG_NET_TCP_SACK_SCOREBOARD, "%u ranges recorded",
		      conn->sack_count);
	zexpect_equal(conn->sack_ranges[conn->sack_count - 1U].right,
		      base + (2U * CONFIG_NET_TCP_SACK_SCOREBOARD * TESTER_SACK_MSS),
		      "Highest range ends at %u",
		      conn->sack_ranges[conn->sack_count - 1U].right - base);

	rtt_inject_ack(base + (count * TESTER_SACK_MSS));
	zexpect_equal(conn->sack_count, 0U, "%u ranges left", conn->sack_count);
	zexpect_false(conn->sack_recovery, "Recovery did not end");
	zexpect_false(rtt_rst_seen, "Connection reset");

	sack_close(ctx);
}
#endif /* CONFIG_NET_TCP_SACK_SEND */
#endif /* CONFIG_NET_TCP_SACK_RECV || CONFIG_NET_TCP_SACK_SEND */

static void handle_advertised_recv_window(struct tcphdr *th)
{
	test_verify_flags(th, SYN);

	zassert_not_equal(net_ntohs(th_win(th)), 0, "Advertised receive window is zero");

	test_sem_give();
}

/* Test case scenario IPv4
 *   send SYN,
 *   expect the advertised receive window to be usable.
 *
 * The window is derived from the buffer pool but travels in a 16 bit header
 * field, so a pool that works out to 65536 has to be capped rather than
 * truncated to zero.
 */
ZTEST(net_tcp, test_advertised_recv_window)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_ADVERTISED_RECV_WINDOW;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_equal(ret, 0, "Failed to get net_context");

	net_context_ref(ctx);

	/* The peer never answers, so the connect itself is expected to fail.
	 * All this test needs is the SYN the stack puts on the wire.
	 */
	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in), NULL, K_MSEC(150), NULL);
	zassert_true(ret < 0, "Connect on no response from peer");

	test_sem_take(K_MSEC(500), __LINE__);

	net_context_put(ctx);
}

static void handle_syn_rst_ack(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_rst_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		t_state = T_CLOSING;
		break;
	default:
		return;
	}

	ret = net_recv_data(net_iface, reply);
	if (ret < 0) {
		goto fail;
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

/* Test case scenario IPv4
 *   send SYN,
 *   peer replies RST+ACK,
 *   net_context_connect should report an error
 */
ZTEST(net_tcp, test_client_syn_rst_ack)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_SYN_RST_ACK;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL,
				  K_MSEC(1000), NULL);

	zassert_true(ret < 0, "Connect successful on RST+ACK");
	zassert_not_equal(net_context_get_state(ctx), NET_CONTEXT_CONNECTED,
			  "Context should not be connected");

	net_context_put(ctx);
}

static void handle_client_peer_close_on_connect(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		seq++;
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		seq++;
		t_state = T_FIN_ACK;
		break;
	case T_FIN_ACK:
		test_verify_flags(th, FIN | ACK);
		ack++;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		t_state = T_CLOSING;
		break;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	zassert_ok(net_recv_data(net_iface, reply), "%s failed", __func__);
}

static void peer_close_on_connect(k_timeout_t timeout)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_PEER_CLOSE_ON_CONNECT;
	seq = ack = 0;

	zassert_ok(net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx),
		   "Failed to get net_context");

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in), NULL, timeout, NULL);

	zassert_ok(ret, "Connect failed (%d) after a completed handshake", ret);
	zassert_equal(t_state, T_CLOSING, "Peer did not close the connection");

	net_context_put(ctx);
}

/* Test case scenario IPv4
 *   expect SYN,
 *   send SYN ACK,
 *   expect ACK,
 *   send FIN ACK,
 *   expect FIN ACK,
 *   send ACK,
 *   connect() must succeed although the peer closed the connection
 *   before the connecting thread ran again.
 *   Socket buffer options make tcp_in() wait for the context lock, which
 *   connect() holds, so the close cannot overtake connect() with those.
 *   On SMP, the RX thread runs on another CPU, so the order of the close
 *   and the checks in connect() is not deterministic.
 */
ZTEST(net_tcp, test_client_peer_close_on_connect)
{
	Z_TEST_SKIP_IFDEF(CONFIG_NET_CONTEXT_RCVBUF);
	Z_TEST_SKIP_IFDEF(CONFIG_NET_CONTEXT_SNDBUF);
	Z_TEST_SKIP_IFDEF(CONFIG_SMP);

	peer_close_on_connect(K_MSEC(1000));
}

/* As test_client_peer_close_on_connect, with a non-blocking connect().
 * From a preemptible thread, the cooperative RX thread completes the
 * handshake and the close before connect() checks the connection, so
 * connect() must return 0, not -EINPROGRESS. On SMP, the RX thread runs
 * on another CPU, so the thread priority does not decide the order.
 */
ZTEST(net_tcp, test_client_peer_close_on_connect_nonblock)
{
	int prio = k_thread_priority_get(k_current_get());

	Z_TEST_SKIP_IFDEF(CONFIG_NET_CONTEXT_RCVBUF);
	Z_TEST_SKIP_IFDEF(CONFIG_NET_CONTEXT_SNDBUF);
	Z_TEST_SKIP_IFDEF(CONFIG_SMP);

	k_thread_priority_set(k_current_get(), K_LOWEST_APPLICATION_THREAD_PRIO);
	peer_close_on_connect(K_NO_WAIT);
	k_thread_priority_set(k_current_get(), prio);
}

static void handle_client_fin_wait_2_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

send_next:
	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		/* connection is success */
		t_state = T_DATA;
		test_sem_give();
		return;
	case T_DATA:
		test_verify_flags(th, PSH | ACK);
		seq++;
		ack = ack + 1U;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		t_state = T_FIN;
		test_sem_give();
		break;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		ack = ack + 1U;
		t_state = T_FIN_2;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	case T_FIN_2:
		t_state = T_FIN_ACK;
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	case T_FIN_ACK:
		test_verify_flags(th, ACK);
		test_sem_give();
		return;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	ret = net_recv_data(net_iface, reply);
	if (ret < 0) {
		goto fail;
	}

	if (t_state == T_FIN_2) {
		goto send_next;
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

/* Test case scenario IPv4
 *   send SYN,
 *   expect SYN ACK,
 *   send ACK,
 *   send Data,
 *   expect ACK,
 *   send FIN,
 *   expect ACK,
 *   expect FIN,
 *   send ACK,
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_fin_wait_2_ipv4)
{
	struct net_context *ctx;
	uint8_t data = 0x41; /* "A" */
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_FIN_WAIT_2_IPV4;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL,
				  K_MSEC(100), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to connect to peer");
	}

	/* Peer will release the semaphore after it receives
	 * proper ACK to SYN | ACK
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	ret = net_context_send(ctx, &data, 1, NULL, K_NO_WAIT, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to send data to peer");
	}

	/* Peer will release the semaphore after it sends ACK for data */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);

	/* Peer will release the semaphore after it receives
	 * proper ACK to FIN | ACK
	 */
	test_sem_take(K_MSEC(300), __LINE__);

	/* Connection is in TIME_WAIT state, context will be released
	 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

static void handle_client_fin_wait_2_failure_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

send_next:
	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		/* connection is success */
		t_state = T_DATA;
		test_sem_give();
		return;
	case T_DATA:
		test_verify_flags(th, PSH | ACK);
		seq++;
		ack = ack + 1U;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		t_state = T_FIN;
		test_sem_give();
		break;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		ack = ack + 1U;
		t_state = T_FIN_2;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	case T_FIN_2:
		t_state = T_FIN_ACK;
		/* We do not send last FIN that would move the state to TIME_WAIT.
		 * Make sure that the stack can recover from this by closing the
		 * connection.
		 */
		reply = NULL;
		break;
	case T_FIN_ACK:
		reply = NULL;
		return;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	if (reply != NULL) {
		ret = net_recv_data(net_iface, reply);
		if (ret < 0) {
			goto fail;
		}
	}

	if (t_state == T_FIN_2) {
		goto send_next;
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

static bool closed;
static K_SEM_DEFINE(wait_data, 0, 1);

static void connection_closed(struct tcp *conn, void *user_data)
{
	struct k_sem *my_sem = user_data;

	k_sem_give(my_sem);
	closed = true;
}

/* Test case scenario IPv4
 *   send SYN,
 *   expect SYN ACK,
 *   send ACK,
 *   send Data,
 *   expect ACK,
 *   send FIN,
 *   expect ACK,
 *   expect FIN,
 *   send ACK,
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_fin_wait_2_ipv4_failure)
{
	struct net_context *ctx;
	uint8_t data = 0x41; /* "A" */
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_FIN_WAIT_2_IPV4_FAILURE;
	seq = ack = 0;
	closed = false;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL,
				  K_MSEC(100), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to connect to peer");
	}

	/* Peer will release the semaphore after it receives
	 * proper ACK to SYN | ACK
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	ret = net_context_send(ctx, &data, 1, NULL, K_NO_WAIT, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to send data to peer");
	}

	/* Peer will release the semaphore after it sends ACK for data */
	test_sem_take(K_MSEC(100), __LINE__);

	k_sem_reset(&wait_data);
	k_sem_take(&wait_data, K_NO_WAIT);

	tcp_install_close_cb(ctx, connection_closed, &wait_data);

	net_context_put(ctx);

	/* The lock is released after we have closed the connection. */
	k_sem_take(&wait_data, K_MSEC(10000));
	zassert_equal(closed, true, "Connection was not closed!");
}

static struct tcp *release_test_conn;
static k_tid_t release_test_thread;
static bool release_test_work_in_conn;
static K_SEM_DEFINE(release_test_done, 0, 1);

static void release_test_closed(struct tcp *conn, void *user_data)
{
	ARG_UNUSED(user_data);

	release_test_conn = conn;
	release_test_thread = k_current_get();
}

#if defined(CONFIG_TRACING_USER)
/* Check the work item whose handler released the connection. Only its
 * address is used, as the connection is already freed.
 */
void sys_trace_k_work_handler_exit_user(struct k_work *work)
{
	uintptr_t conn_start = (uintptr_t)release_test_conn;
	uintptr_t work_addr = (uintptr_t)work;

	if (release_test_thread == NULL || k_current_get() != release_test_thread) {
		return;
	}

	release_test_thread = NULL;
	release_test_work_in_conn = work_addr >= conn_start &&
				    work_addr < conn_start + sizeof(struct tcp);
	k_sem_give(&release_test_done);
}
#endif /* CONFIG_TRACING_USER */

/* The work queue uses a work item after its handler returns, so the work
 * item that frees a connection must not be a part of that connection.
 */
ZTEST(net_tcp, test_conn_release_work_item)
{
	struct net_context *ctx;
	int ret;

	if (!IS_ENABLED(CONFIG_TRACING_USER)) {
		ztest_test_skip();
	}

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_ok(ret, "Failed to get net_context");

	k_sem_reset(&release_test_done);
	tcp_install_close_cb(ctx, release_test_closed, NULL);

	net_context_put(ctx);

	ret = k_sem_take(&release_test_done, K_SECONDS(1));
	zassert_ok(ret, "Connection was not released");
	zassert_false(release_test_work_in_conn,
		      "Connection freed by a work item that it contains");
}

static uint32_t get_rel_seq(struct tcphdr *th)
{
	return net_ntohl(th->th_seq) - device_initial_seq;
}

static void handle_data_fin1_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

send_next:
	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		device_initial_seq = net_ntohl(th->th_seq);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		seq++;
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		/* connection is success */
		reply = prepare_data_packet(af, net_htons(MY_PORT),
					    th->th_sport, "A", 1U);
		t_state = T_DATA_ACK;
		break;
	case T_DATA_ACK:
		test_verify_flags(th, ACK);
		test_sem_give();
		reply = NULL;
		t_state = T_FIN;
		return;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		zassert_true(get_rel_seq(th) == 1,
			     "%s:%d unexpected sequence number in original FIN, got %d",
			     __func__, __LINE__, get_rel_seq(th));
		zassert_true(net_ntohl(th->th_ack) == 2,
			     "%s:%d unexpected acknowledgment in original FIN, got %d", __func__,
			     __LINE__, net_ntohl(th->th_ack));
		t_state = T_FIN_1;
		/* retransmit the data that we already send*/
		reply = prepare_data_packet(af, net_htons(MY_PORT),
					    th->th_sport, "A", 1U);
		seq++;
		break;
	case T_FIN_1:
		/* The FIN retransmit timer should not yet be expired */
		test_verify_flags(th, ACK);
		/* The ACK to an old data packet should be with the SND.NXT seq,
		 * and the RCV.NXT ack.
		 */
		zassert_true(get_rel_seq(th) == 2,
			     "%s:%i unexpected sequence number in retransmitted FIN, got %d",
			     __func__, __LINE__, get_rel_seq(th));
		zassert_true(net_ntohl(th->th_ack) == 2,
			     "%s:%i unexpected acknowledgment in retransmitted FIN, got %d",
			     __func__, __LINE__, net_ntohl(th->th_ack));
		ack = ack + 1U;
		t_state = T_FIN_2;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	case T_FIN_2:
		t_state = T_FIN_ACK;
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	case T_FIN_ACK:
		test_verify_flags(th, ACK);
		test_sem_give();
		return;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	ret = net_recv_data(net_iface, reply);
	if (ret < 0) {
		goto fail;
	}

	if (t_state == T_FIN_2) {
		goto send_next;
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

/* Test case scenario IPv4
 *   expect SYN,
 *   send SYN ACK,
 *   expect ACK,
 *   expect Data,
 *   send ACK,
 *   expect FIN,
 *   resend Data,
 *   expect FIN,
 *   send ACK,
 *   send FIN,
 *   expect ACK
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_fin_wait_1_retransmit_ipv4)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_FIN_WAIT_1_RETRANSMIT_IPV4;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL,
				  K_MSEC(100), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to connect to peer");
	}

	/* Do not perform a receive, as I cannot get it to work and it is not required to get the
	 * test functional, the receive functionality is covered by other tests.
	 */

	/* Peer will release the semaphore after it sends ACK for data */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);

	/* Peer will release the semaphore after it receives
	 * proper ACK to FIN | ACK
	 */
	test_sem_take(K_MSEC(300), __LINE__);

	/* Connection is in TIME_WAIT state, context will be released
	 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

static void handle_data_during_fin1_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		device_initial_seq = net_ntohl(th->th_seq);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		seq++;
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		test_sem_give();
		t_state = T_FIN;
		return;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		zassert_true(get_rel_seq(th) == 1,
			     "%s:%d unexpected sequence number in original FIN, got %d",
			     __func__, __LINE__, get_rel_seq(th));
		zassert_true(net_ntohl(th->th_ack) == 1,
			     "%s:%d unexpected acknowledgment in original FIN, got %d", __func__,
			     __LINE__, net_ntohl(th->th_ack));

		ack = ack + 1U;

		/* retransmit the data that we already send / missed */
		reply = prepare_data_packet(af, net_htons(MY_PORT),
					    th->th_sport, "A", 1U);

		t_state = T_FIN_1;
		break;
	case T_FIN_1:
		test_verify_flags(th, RST);
		zassert_true(get_rel_seq(th) == 2,
			     "%s:%d unexpected sequence number in original FIN, got %d",
			     __func__, __LINE__, get_rel_seq(th));
		test_sem_give();
		return;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	ret = net_recv_data(net_iface, reply);
	if (ret < 0) {
		goto fail;
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

/* Test case scenario IPv4
 *   expect SYN,
 *   send SYN ACK,
 *   expect ACK,
 *   expect Data,
 *   send ACK,
 *   expect FIN,
 *   resend Data,
 *   expect FIN,
 *   send ACK,
 *   send FIN,
 *   expect ACK
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_data_during_fin_1_ipv4)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_DATA_DURING_FIN_1_IPV4;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL,
				  K_MSEC(100), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to connect to peer");
	}

	/* Peer will release the semaphore after it sends ACK for data */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);

	/* Peer will release the semaphore after it receives
	 * proper ACK to FIN | ACK
	 */
	test_sem_take(K_MSEC(300), __LINE__);

	/* Connection is in TIME_WAIT state, context will be released
	 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}


static void handle_client_closing_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		/* connection is success */
		t_state = T_DATA;
		test_sem_give();
		return;
	case T_DATA:
		test_verify_flags(th, PSH | ACK);
		seq++;
		ack = ack + 1U;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		t_state = T_FIN;
		test_sem_give();
		break;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		ack = ack + 1U;
		t_state = T_CLOSING;
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	case T_CLOSING:
		test_verify_flags(th, ACK);
		t_state = T_FIN_ACK;
		seq++;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	ret = net_recv_data(net_iface, reply);
	if (ret < 0) {
		goto fail;
	}

	if (t_state == T_FIN_ACK) {
		test_sem_give();
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

/* Test case scenario IPv6
 *   send SYN,
 *   expect SYN ACK,
 *   send ACK,
 *   send Data,
 *   expect ACK,
 *   send FIN,
 *   expect FIN,
 *   send ACK,
 *   expect ACK,
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_closing_ipv6)
{
	struct net_context *ctx;
	uint8_t data = 0x41; /* "A" */
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_CLOSING_IPV6;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_v6_s,
				  sizeof(struct net_sockaddr_in6),
				  NULL,
				  K_MSEC(100), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to connect to peer");
	}

	/* Peer will release the semaphore after it receives
	 * proper ACK to SYN | ACK
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	ret = net_context_send(ctx, &data, 1, NULL, K_NO_WAIT, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to send data to peer");
	}

	/* Peer will release the semaphore after it sends ACK for data */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);

	/* Peer will release the semaphore after it receives
	 * proper ACK to FIN | ACK
	 */
	test_sem_take(K_MSEC(300), __LINE__);

	/* Connection is in TIME_WAIT state, context will be released
	 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

/* In this test we check that things work properly if we do not receive
 * the final ACK that leads to TIME_WAIT state.
 */
static void handle_client_closing_failure_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply;
	int ret;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		/* connection is success */
		t_state = T_DATA;
		test_sem_give();
		return;
	case T_DATA:
		test_verify_flags(th, PSH | ACK);
		seq++;
		ack = ack + 1U;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		t_state = T_FIN;
		test_sem_give();
		break;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		t_state = T_FIN_1;
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	case T_FIN_1:
		/* The FIN retransmit timer should not yet be expired */
		test_verify_flags(th, ACK);
		zassert_equal(net_ntohl(th->th_seq), ack + 1, "FIN seq was not correct!");
		zassert_equal(net_ntohl(th->th_ack), seq + 1, "FIN ack was not correct!");
		t_state = T_CLOSING;
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT), th->th_sport);
		break;
	case T_CLOSING:
		/* The FIN retransmit timer could have expired */
		if (th_flags(th) == (FIN | ACK)) {
			zassert_equal(net_ntohl(th->th_seq), ack, "FIN seq was not correct!");
			zassert_equal(net_ntohl(th->th_ack), seq + 1, "FIN ack was not correct!");
		} else if (th_flags(th) == ACK) {
			zassert_equal(net_ntohl(th->th_seq), ack + 1, "FIN seq was not correct!");
			zassert_equal(net_ntohl(th->th_ack), seq + 1, "FIN ack was not correct!");
		} else {
			zassert_true(false, "Wrong flag received: 0x%x", th_flags(th));
		}

		/* Simulate the case where we do not receive final ACK */
		reply = NULL;
		break;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	if (reply != NULL) {
		ret = net_recv_data(net_iface, reply);
		if (ret < 0) {
			goto fail;
		}
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

/* Test case scenario IPv6
 *   send SYN,
 *   expect SYN ACK,
 *   send ACK,
 *   send Data,
 *   expect ACK,
 *   send FIN,
 *   expect FIN,
 *   send ACK,
 *   expect ACK but fail to receive it
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_closing_failure_ipv6)
{
	struct net_context *ctx;
	uint8_t data = 0x41; /* "A" */
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_CLOSING_FAILURE_IPV6;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_v6_s,
				  sizeof(struct net_sockaddr_in6),
				  NULL,
				  K_MSEC(100), NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to connect to peer");
	}

	/* Peer will release the semaphore after it receives
	 * proper ACK to SYN | ACK
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	ret = net_context_send(ctx, &data, 1, NULL, K_NO_WAIT, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to send data to peer");
	}

	/* Peer will release the semaphore after it sends ACK for data */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);

	/* The lock is not released as we do not receive final ACK.
	 */
	test_sem_take_failure(K_MSEC(400), __LINE__);
}

static struct net_context *create_server_socket(uint32_t my_seq,
						uint32_t my_ack)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_SERVER_IPV6;
	seq = my_seq;
	ack = my_ack;

	ret = net_context_get(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_v6_s,
			       sizeof(struct net_sockaddr_in6));
	if (ret < 0) {
		zassert_true(false, "Failed to bind net_context");
	}

	ret = net_context_listen(ctx, 1);
	if (ret < 0) {
		zassert_true(false, "Failed to listen on net_context");
	}

	/* Trigger the peer to send SYN  */
	k_work_reschedule(&test_server, K_NO_WAIT);

	ret = net_context_accept(ctx, test_tcp_accept_cb, K_FOREVER, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to set accept on net_context");
	}

	/* test_tcp_accept_cb will release the semaphore after successful
	 * connection.
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	return ctx;
}

static void check_rst_fail(uint32_t seq_value)
{
	struct net_pkt *reply;
	int rsterr_before, rsterr_after;
	int ret;

	rsterr_before = GET_STAT(net_iface, tcp.rsterr);

	/* Invalid seq in the RST packet */
	seq = seq_value;

	reply = prepare_rst_packet(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT));

	ret = net_recv_data(net_iface, reply);
	zassert_true(ret == 0, "recv data failed (%d)", ret);

	/* Let the receiving thread run */
	k_msleep(50);

	rsterr_after = GET_STAT(net_iface, tcp.rsterr);

	zassert_equal(rsterr_before + 1, rsterr_after,
		      "RST packet not skipped (before %d, after %d)",
		      rsterr_before, rsterr_after);
}

static void check_rst_succeed(struct net_context *ctx,
			      uint32_t seq_value)
{
	struct net_pkt *reply;
	int rsterr_before, rsterr_after;
	int ret;

	/* Make sure that various other corner cases work */
	if (ctx == NULL) {
		ctx = create_server_socket(0, 0);
	}

	/* Another valid seq in the RST packet */
	seq = ack + seq_value;

	reply = prepare_rst_packet(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT));

	rsterr_before = GET_STAT(net_iface, tcp.rsterr);

	ret = net_recv_data(net_iface, reply);
	zassert_true(ret == 0, "recv data failed (%d)", ret);

	/* Let the receiving thread run */
	k_msleep(50);

	rsterr_after = GET_STAT(net_iface, tcp.rsterr);

	zassert_equal(rsterr_before, rsterr_after,
		      "RST packet skipped (before %d, after %d)",
		      rsterr_before, rsterr_after);

	net_context_put(ctx);
	net_context_put(accepted_ctx);

	/* Let other threads run (so the TCP context is actually freed) */
	k_msleep(10);
}

ZTEST(net_tcp, test_client_invalid_rst)
{
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t wnd;

	ctx = create_server_socket(0, 0);

	/* The window of the accepted connection, not of the listener */
	conn = accepted_ctx->tcp;
	wnd = conn->recv_win;

	/* Failure cases, the RST packets should be dropped */
	check_rst_fail(ack - 1);
	check_rst_fail(ack + wnd);

	/* Then send a valid seq in the RST packet */
	check_rst_succeed(ctx, wnd - 1);
	check_rst_succeed(NULL, 0);
	check_rst_succeed(NULL, 1);

	/* net_context is released within check_rst_succeed() */
}

#define MAX_DATA 100
#define OUT_OF_ORDER_SEQ_INIT -15
static uint32_t expected_ack;
static struct net_context *ooo_ctx;

static void handle_server_recv_out_of_order(struct net_pkt *pkt)
{
	struct tcphdr th;
	int ret;

	ret = read_tcp_header(pkt, &th);
	if (ret < 0) {
		goto fail;
	}

	/* Verify that we received all the queued data */
	zassert_equal(expected_ack, net_ntohl(th.th_ack),
		      "Not all pending data received. "
		      "Expected ACK %u but got %u",
		      expected_ack, net_ntohl(th.th_ack));

	/* An ACK that leaves a hole behind carries a SACK block covering
	 * the data held out of order; once the hole is filled it does not.
	 */
	if (th.th_off > 5) {
		bool sack_perm;
		uint32_t left, right;

		zassert_ok(read_tcp_options(pkt, &th, &sack_perm, NULL, NULL,
					    &left, &right),
			   "Cannot read TCP options");

		if (left != 0 || right != 0) {
			zassert_true(net_tcp_seq_greater(left,
							 net_ntohl(th.th_ack)),
				     "SACK block starts at or below the ACK: "
				     "left %u ack %u", left,
				     net_ntohl(th.th_ack));
			zassert_true(net_tcp_seq_greater(right, left),
				     "SACK block is empty or reversed: "
				     "left %u right %u", left, right);
		}
	}

	test_sem_give();

	return;

fail:
	zassert_true(false, "%s failed", __func__);
	net_pkt_unref(pkt);
}

struct out_of_order_check_struct {
	int seq_offset;
	int length;
	int ack_offset;
	int delay_ms;
};

static struct out_of_order_check_struct out_of_order_check_list[] = {
	{ 30, 10, 0, 0}, /* First packet will be out-of-order */
	{ 20, 12, 0, 0},
	{ 10,  9, 0, 0}, /* Section with a gap */
	{ 0,  10, 10, 0},
	{ 10, 10, 40, 0}, /* First sequence complete */
	{ 32,  6, 40, 0}, /* Invalid seqnum (old) */
	{ 30, 16, 46, 0}, /* Partial data valid */
	{ 50,  6, 46, 0},
	{ 50,  3, 46, 0}, /* Discardable packet */
	{ 55,  5, 46, 0},
	{ 30, 20, 60, 0}, /* Partial data valid with pending data merge */
	{ 61,  2, 60, 0},
	{ 60,  5, 65, 0}, /* Over lapped incoming packet */
	{ 66,  4, 65, 0},
	{ 65,  5, 70, 0}, /* Over lapped incoming packet, at boundary */
	{ 72,  2, 70, 0},
	{ 71,  4, 70, 0},
	{ 70,  1, 75, 0}, /* Over lapped in out of order processing */
	{ 78,  2, 75, 0},
	{ 77,  3, 75, 0},
	{ 75,  2, 80, 0}, /* Over lapped in out of order processing, at boundary */
	{ 90, 10, 80, 0}, /* Two queued segments, the third overlaps the tail */
	{ 100, 10, 80, 0},
	{ 105, 10, 80, 0},
	{ 80, 10, 115, 0}, /* Fill the gap, all queued data is acknowledged */
};

static void checklist_based_out_of_order_test(struct out_of_order_check_struct *check_list,
					      int num_checks, int sequence_base)
{
	const uint8_t *data = lorem_ipsum + 10;
	struct net_pkt *pkt;
	int ret, i;
	struct out_of_order_check_struct *check_ptr;

	for (i = 0; i < num_checks; i++) {
		check_ptr = &check_list[i];

		seq = sequence_base + check_ptr->seq_offset;
		pkt = prepare_data_packet(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT),
				  &data[check_ptr->seq_offset], check_ptr->length);
		zassert_not_null(pkt, "Cannot create pkt");

		/* Initial ack for the last correctly received byte = SYN flag */
		expected_ack = sequence_base + check_ptr->ack_offset;

		ret = net_recv_data(net_iface, pkt);
		zassert_true(ret == 0, "recv data failed (%d)", ret);

		/* Let the IP stack to process the packet properly */
		k_yield();

		/* Peer will release the semaphore after it sends proper ACK to the
		 * queued data.
		 */
		test_sem_take(K_MSEC(1000), __LINE__);

		/* Optionally wait between transfers */
		if (check_ptr->delay_ms) {
			k_sleep(K_MSEC(check_ptr->delay_ms));
		}
	}
}

static void test_server_recv_out_of_order_data(void)
{
	/* Only run the tests if queueing is enabled */
	if (CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT == 0) {
		return;
	}

	k_sem_reset(&test_sem);

	/* Start the sequence numbering so that we will wrap it (just for
	 * testing purposes)
	 */
	ooo_ctx = create_server_socket(OUT_OF_ORDER_SEQ_INIT, -15U);

	/* This will force the packet to be routed to our checker func
	 * handle_server_recv_out_of_order()
	 */
	test_case_no = TEST_SERVER_RECV_OUT_OF_ORDER_DATA;

	/* Run over the checklist to complete the test */
	checklist_based_out_of_order_test(out_of_order_check_list,
					  ARRAY_SIZE(out_of_order_check_list),
					  OUT_OF_ORDER_SEQ_INIT + 1);
}

struct out_of_order_check_struct reorder_timeout_list[] = {
	/* Wait more then the receive queue timeout */
	{ 125, 10, 115, CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT * 2},
	/* First message has been timeout, so only this is acknowledged */
	{ 115, 10, 125, 0},
};


/* This test expects that the system is in correct state after a call to
 * test_server_recv_out_of_order_data(), so this test must be run after that
 * test.
 */
static void test_server_timeout_out_of_order_data(void)
{
	struct net_pkt *rst;
	int ret;

	if (CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT == 0) {
		return;
	}

	k_sem_reset(&test_sem);

	checklist_based_out_of_order_test(reorder_timeout_list,
					  ARRAY_SIZE(reorder_timeout_list),
					  OUT_OF_ORDER_SEQ_INIT + 1);

	/* Just send a RST packet to abort the underlying connection, so that
	 * the testcase does not need to implement full TCP closing handshake.
	 */
	seq = expected_ack + 1;
	rst = prepare_rst_packet(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT));

	ret = net_recv_data(net_iface, rst);
	zassert_true(ret == 0, "recv data failed (%d)", ret);

	/* Let the receiving thread run */
	k_msleep(50);

	net_context_put(ooo_ctx);
	net_context_put(accepted_ctx);
}

ZTEST(net_tcp, test_server_out_of_order_data)
{
	test_server_recv_out_of_order_data();
	test_server_timeout_out_of_order_data();
}

#define GRO_SEG_LEN 60U

static uint32_t gro_acks;
static uint32_t gro_last_ack;
static uint32_t gro_rx_pkts;
static size_t gro_rx_len;
static bool gro_rx_bad;

static void handle_server_gro(struct tcphdr *th)
{
	if ((th->th_flags & (SYN | FIN | RST)) == 0U && (th->th_flags & ACK) != 0U) {
		gro_acks++;
		gro_last_ack = net_ntohl(th->th_ack);
	}
}

static void gro_recv_cb(struct net_context *context, struct net_pkt *pkt,
			union net_ip_header *ip_hdr, union net_proto_header *proto_hdr, int status,
			void *user_data)
{
	uint8_t data[GRO_SEG_LEN];
	size_t len;

	if (pkt == NULL) {
		return;
	}

	gro_rx_pkts++;
	len = net_pkt_remaining_data(pkt);

	while (len > 0U) {
		size_t chunk = MIN(len, sizeof(data));

		if (gro_rx_len + chunk > sizeof(lorem_ipsum) ||
		    net_pkt_read(pkt, data, chunk) < 0 ||
		    memcmp(data, &lorem_ipsum[gro_rx_len], chunk) != 0) {
			gro_rx_bad = true;
			break;
		}

		gro_rx_len += chunk;
		len -= chunk;
	}

	net_pkt_unref(pkt);
}

/* Queue the data segments at the given indexes after base while the RX
 * thread cannot run, so that they reach it as one burst. Byte n of the
 * stream is lorem_ipsum[n - data_start].
 */
static void gro_send_burst(uint32_t data_start, uint32_t base, const uint8_t *idx, size_t count)
{
	k_sched_lock();

	for (size_t i = 0; i < count; i++) {
		struct net_pkt *pkt;

		seq = base + idx[i] * GRO_SEG_LEN;
		/* PSH only on the last one, as a sender with segmentation
		 * offload sets it
		 */
		pkt = tester_prepare_tcp_pkt(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT),
					     (i + 1U == count) ? (PSH | ACK) : ACK,
					     (const uint8_t *)&lorem_ipsum[seq - data_start],
					     GRO_SEG_LEN);
		zassert_not_null(pkt, "Cannot create pkt");
		zassert_ok(net_recv_data(net_iface, pkt));
	}

	k_sched_unlock();

	/* Let the RX thread and the ACK out */
	k_msleep(50);
}

/* Segments that arrive together reach TCP as one packet. TCP takes all of
 * it, acknowledges it once, and queues a merged packet that arrives after
 * a gap until the gap is filled.
 */
ZTEST(net_tcp, test_server_gro)
{
	static const uint8_t run[] = {0, 1, 2, 3, 4, 5};
	static const uint8_t after_gap[] = {1, 2, 3, 4};
	static const uint8_t gap[] = {0};
	struct net_context *ctx;
	struct net_pkt *rst;
	uint32_t data_start;
	uint32_t base;

	if (!IS_ENABLED(CONFIG_NET_GRO)) {
		ztest_test_skip();
	}

	ctx = create_server_socket(0, 0);
	zassert_ok(net_context_recv(accepted_ctx, gro_recv_cb, K_NO_WAIT, NULL));

	gro_acks = 0U;
	gro_rx_pkts = 0U;
	gro_rx_len = 0U;
	gro_rx_bad = false;
	test_case_no = TEST_SERVER_GRO;

	/* The first data byte follows the SYN */
	data_start = 1U;
	gro_send_burst(data_start, data_start, run, ARRAY_SIZE(run));

	zexpect_equal(gro_rx_pkts, 1U, "%u packets for one burst", gro_rx_pkts);
	zexpect_equal(gro_rx_len, ARRAY_SIZE(run) * GRO_SEG_LEN);
	zexpect_false(gro_rx_bad, "Received data differs");
	zexpect_equal(gro_acks, 1U, "%u ACKs for one merged packet", gro_acks);
	zexpect_equal(gro_last_ack, data_start + ARRAY_SIZE(run) * GRO_SEG_LEN);

	/* A merged packet after a gap waits in the receive queue */
	base = data_start + ARRAY_SIZE(run) * GRO_SEG_LEN;
	gro_send_burst(data_start, base, after_gap, ARRAY_SIZE(after_gap));

	zexpect_equal(gro_rx_len, ARRAY_SIZE(run) * GRO_SEG_LEN, "Data after a gap delivered");
	zexpect_true(gro_acks >= 2U, "No duplicate ACK for the gap");
	zexpect_equal(gro_last_ack, base);

	gro_send_burst(data_start, base, gap, ARRAY_SIZE(gap));

	zexpect_equal(gro_rx_len, (ARRAY_SIZE(run) + 1U + ARRAY_SIZE(after_gap)) * GRO_SEG_LEN);
	zexpect_false(gro_rx_bad, "Received data differs");
	zexpect_equal(gro_last_ack, base + (1U + ARRAY_SIZE(after_gap)) * GRO_SEG_LEN);

	/* Abort the connection rather than closing it */
	seq = gro_last_ack;
	rst = prepare_rst_packet(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT));
	zassert_not_null(rst);
	zassert_ok(net_recv_data(net_iface, rst));
	k_msleep(50);

	net_context_put(ctx);
	net_context_put(accepted_ctx);
}

static void handle_server_rst_on_closed_port(net_sa_family_t af, struct tcphdr *th)
{
	switch (t_state) {
	case T_SYN_ACK:
		/* Port was closed so expect RST instead of SYN */
		test_verify_flags(th, RST | ACK);
		zassert_equal(net_ntohl(th->th_seq), 0, "Invalid SEQ value");
		zassert_equal(net_ntohl(th->th_ack), seq + 1, "Invalid ACK value");
		t_state = T_CLOSING;
		test_sem_give();
		break;
	default:
		return;
	}
}

/* Test case scenario
 *   Send SYN
 *   expect RST ACK (closed port)
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_server_rst_on_closed_port)
{
	t_state = T_SYN;
	test_case_no = TEST_SERVER_RST_ON_CLOSED_PORT;
	seq = ack = 0;

	k_sem_reset(&test_sem);

	/* Trigger the peer to send SYN */
	k_work_reschedule(&test_server, K_NO_WAIT);

	/* Peer will release the semaphore after it receives RST */
	test_sem_take(K_MSEC(100), __LINE__);
}

static void handle_server_rst_on_closed_port_fin(net_sa_family_t af, struct tcphdr *th)
{
	switch (t_state) {
	case T_FIN:
		/* Port was closed so expect RST instead of accepting the FIN.
		 * The incoming FIN carried no ACK, so per RFC 9293 the RST ACK
		 * field must be SEG.SEQ + SEG.LEN. A FIN occupies one sequence
		 * number, so the expected ACK is SEG.SEQ + 1 (regression check
		 * for the missing FIN increment in net_tcp_reply_rst()).
		 */
		test_verify_flags(th, RST | ACK);
		zassert_equal(net_ntohl(th->th_seq), 0, "Invalid SEQ value");
		zassert_equal(net_ntohl(th->th_ack), seq + 1, "Invalid ACK value");
		t_state = T_CLOSING;
		test_sem_give();
		break;
	default:
		return;
	}
}

/* Test case scenario
 *   Send a FIN-only segment (no ACK) to a closed port
 *   expect RST ACK with ACK == SEG.SEQ + 1 (FIN consumes a sequence number)
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_server_rst_on_closed_port_fin)
{
	t_state = T_FIN;
	test_case_no = TEST_SERVER_RST_ON_CLOSED_PORT_FIN;
	seq = 200;
	ack = 0;

	k_sem_reset(&test_sem);

	/* Trigger the peer to send a FIN-only segment to a closed port */
	k_work_reschedule(&test_server, K_NO_WAIT);

	/* Peer will release the semaphore after it receives RST */
	test_sem_take(K_MSEC(100), __LINE__);
}

static void handle_server_rst_on_listening_port(net_sa_family_t af, struct tcphdr *th)
{
	switch (t_state) {
	case T_DATA_ACK:
		/* No active connection so expect RST instead of ACK */
		test_verify_flags(th, RST);
		zassert_equal(net_ntohl(th->th_seq), ack, "Invalid SEQ value");
		t_state = T_CLOSING;
		test_sem_give();
		break;
	default:
		return;
	}
}

static void dummy_accept_cb(struct net_context *ctx, struct net_sockaddr *addr,
			    net_socklen_t addrlen, int status, void *user_data)
{
	/* Should not ever be called. */
	zassert_unreachable("Should not have called dummy accept cb");
}

/* Test case scenario
 *   Open listening port
 *   Send DATA packet to the listening port
 *   expect RST (no matching connection)
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_server_rst_on_listening_port_no_active_connection)
{
	struct net_context *ctx;
	int ret;

	t_state = T_DATA;
	test_case_no = TEST_SERVER_RST_ON_LISTENING_PORT_NO_ACTIVE_CONNECTION;
	seq = ack = 200;

	k_sem_reset(&test_sem);

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_s,
			       sizeof(struct net_sockaddr_in));
	if (ret < 0) {
		zassert_true(false, "Failed to bind net_context");
	}

	ret = net_context_listen(ctx, 1);
	if (ret < 0) {
		zassert_true(false, "Failed to listen on net_context");
	}

	ret = net_context_accept(ctx, dummy_accept_cb, K_NO_WAIT, NULL);
	if (ret < 0) {
		zassert_true(false, "Failed to set accept on net_context");
	}

	/* Trigger the peer to send data to the listening port w/o active connection */
	k_work_reschedule(&test_server, K_NO_WAIT);

	/* Peer will release the semaphore after it receives RST */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);
}

/* Why a connect cannot build its SYN: no TX packet left, or no source
 * address because the interface has no IPv4 address yet.
 */
enum no_syn_cause {
	NO_SYN_TX_PKTS,
	NO_SYN_NO_ADDRESS,
};

#define NO_SYN_STACK_SIZE 4096
#define NO_SYN_PRIO       K_PRIO_PREEMPT(5)

static struct net_pkt *no_syn_pkts[CONFIG_NET_PKT_TX_COUNT];
static size_t no_syn_pkt_count;
static K_THREAD_STACK_DEFINE(no_syn_closer_stack, NO_SYN_STACK_SIZE);
static K_THREAD_STACK_DEFINE(no_syn_listener_stack, NO_SYN_STACK_SIZE);
static struct k_thread no_syn_closer_thread;
static struct k_thread no_syn_listener_thread;
static K_SEM_DEFINE(no_syn_listener_go, 0, 1);
static struct net_context *no_syn_listener_ctx;
static int no_syn_listener_ret;
static int no_syn_connect_ret;
static int no_syn_released;
static uint8_t no_syn_probe_flags;

static void no_syn_begin(enum no_syn_cause cause)
{
	if (cause == NO_SYN_NO_ADDRESS) {
		(void)net_if_ipv4_addr_rm(net_iface, &my_addr);
		return;
	}

	no_syn_pkt_count = 0U;
	while (no_syn_pkt_count < ARRAY_SIZE(no_syn_pkts)) {
		no_syn_pkts[no_syn_pkt_count] = net_pkt_alloc(K_NO_WAIT);
		if (no_syn_pkts[no_syn_pkt_count] == NULL) {
			break;
		}

		no_syn_pkt_count++;
	}
}

static void no_syn_end(enum no_syn_cause cause)
{
	if (cause == NO_SYN_NO_ADDRESS) {
		(void)net_if_ipv4_addr_add(net_iface, &my_addr, NET_ADDR_MANUAL, 0);
		return;
	}

	while (no_syn_pkt_count > 0U) {
		net_pkt_unref(no_syn_pkts[--no_syn_pkt_count]);
	}
}

/* Connect to the peer while no SYN can be built */
static int no_syn_connect(struct net_context *ctx, enum no_syn_cause cause)
{
	int ret;

	no_syn_begin(cause);
	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in), NULL, K_MSEC(100), NULL);
	no_syn_end(cause);

	return ret;
}

static void no_syn_conn_released(struct tcp *conn, void *user_data)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(user_data);

	no_syn_released++;
}

static void no_syn_unrefs_once(enum no_syn_cause cause)
{
	struct net_context *ctx;
	atomic_val_t ref_count;
	struct tcp *conn;
	int ret;

	zassert_ok(net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx),
		   "Failed to get net_context");
	net_context_ref(ctx);

	ret = no_syn_connect(ctx, cause);
	zassert_true(ret < 0, "Connect without a SYN returned %d", ret);
	zassert_not_null(net_if_ipv4_addr_lookup(&my_addr, NULL), "Address not restored");

	conn = ctx->tcp;
	zassert_equal(conn->state, TCP_LISTEN, "SYN sent");
	zexpect_false(conn->in_connect, "Failed connect still in progress");
	zexpect_equal(atomic_get(&conn->ref_count), 1, "%ld references after the connect",
		      (long)atomic_get(&conn->ref_count));

	no_syn_released = 0;
	tcp_install_close_cb(ctx, no_syn_conn_released, NULL);

	/* The release cannot run between the unrefs */
	k_sched_lock();
	net_context_put(ctx);
	ref_count = atomic_get(&conn->ref_count);
	k_sched_unlock();

	k_msleep(10);

	zexpect_equal(ref_count, 0, "Connection unreffed %ld times on close",
		      (long)(1 - ref_count));
	zexpect_equal(no_syn_released, 1, "Connection released %d times", no_syn_released);
}

/* Test case scenario IPv4
 *   take all TX packets, connect: no SYN can be built, connect fails,
 *   close: the connection is unreffed once.
 */
ZTEST(net_tcp, test_client_no_syn_tx_pkts_unrefs_once)
{
	no_syn_unrefs_once(NO_SYN_TX_PKTS);
}

/* Test case scenario IPv4
 *   remove the IPv4 address, connect: no source address for the SYN,
 *   connect fails, close: the connection is unreffed once.
 */
ZTEST(net_tcp, test_client_no_syn_no_address_unrefs_once)
{
	no_syn_unrefs_once(NO_SYN_NO_ADDRESS);
}

static void no_syn_listener(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_take(&no_syn_listener_go, K_FOREVER);

	no_syn_listener_ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP,
					      &no_syn_listener_ctx);
	if (no_syn_listener_ret < 0) {
		return;
	}

	net_context_ref(no_syn_listener_ctx);

	no_syn_listener_ret =
		net_context_bind(no_syn_listener_ctx, (struct net_sockaddr *)&my_addr_s,
				 sizeof(struct net_sockaddr_in));
	if (no_syn_listener_ret < 0) {
		return;
	}

	no_syn_listener_ret = net_context_listen(no_syn_listener_ctx, 1);
	if (no_syn_listener_ret < 0) {
		return;
	}

	no_syn_listener_ret =
		net_context_accept(no_syn_listener_ctx, dummy_accept_cb, K_NO_WAIT, NULL);
}

static void no_syn_closer(void *p1, void *p2, void *p3)
{
	enum no_syn_cause cause = POINTER_TO_INT(p1);
	struct net_context *ctx;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	no_syn_connect_ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (no_syn_connect_ret < 0) {
		k_sem_give(&no_syn_listener_go);
		return;
	}

	net_context_ref(ctx);

	no_syn_connect_ret = no_syn_connect(ctx, cause);

	/* Readies a thread of the same priority, which does not run yet */
	k_sem_give(&no_syn_listener_go);

	net_context_put(ctx);
}

static void handle_no_syn_probe(struct tcphdr *th)
{
	/* Only the reply to the SYN */
	if (no_syn_probe_flags == 0U) {
		no_syn_probe_flags = th->th_flags;
		test_sem_give();
	}
}

/* When the closer closes, the TCP work queue releases its connection while
 * net_tcp_put() runs. The closer waits behind the listener after giving up
 * the connection lock (priority inheritance), so the listener's connection
 * takes the freed slot before net_tcp_put() returns.
 */
static void no_syn_keeps_listener(enum no_syn_cause cause)
{
	struct net_pkt *pkt;

	no_syn_listener_ctx = NULL;
	no_syn_listener_ret = -EINPROGRESS;
	k_sem_reset(&no_syn_listener_go);

	/* Two application threads of the same priority */
	k_thread_create(&no_syn_listener_thread, no_syn_listener_stack,
			K_THREAD_STACK_SIZEOF(no_syn_listener_stack), no_syn_listener, NULL, NULL,
			NULL, NO_SYN_PRIO, 0, K_NO_WAIT);
	k_thread_create(&no_syn_closer_thread, no_syn_closer_stack,
			K_THREAD_STACK_SIZEOF(no_syn_closer_stack), no_syn_closer,
			INT_TO_POINTER(cause), NULL, NULL, NO_SYN_PRIO, 0, K_NO_WAIT);

	zassert_ok(k_thread_join(&no_syn_closer_thread, K_SECONDS(1)), "Closer did not end");
	zassert_ok(k_thread_join(&no_syn_listener_thread, K_SECONDS(1)), "Listener did not end");

	zassert_true(no_syn_connect_ret < 0, "Connect without a SYN returned %d",
		     no_syn_connect_ret);
	zassert_not_null(net_if_ipv4_addr_lookup(&my_addr, NULL), "Address not restored");
	zassert_ok(no_syn_listener_ret, "Listener setup failed");
	zexpect_not_null(no_syn_listener_ctx->tcp, "Listener lost its connection");

	/* A SYN to the listening port gets a SYN ACK */
	test_case_no = TEST_SERVER_NO_SYN_PROBE;
	seq = ack = 0;
	no_syn_probe_flags = 0U;
	k_sem_reset(&test_sem);

	pkt = prepare_syn_packet(NET_AF_INET, net_htons(MY_PORT), net_htons(PEER_PORT));
	zassert_not_null(pkt, "Failed to prepare SYN");
	zassert_ok(net_recv_data(net_iface, pkt), "Failed to send SYN");
	test_sem_take(K_MSEC(100), __LINE__);

	zexpect_equal(no_syn_probe_flags, SYN | ACK, "Listener answered a SYN with flags 0x%02x",
		      no_syn_probe_flags);

	if (no_syn_probe_flags == (SYN | ACK)) {
		/* Abort the half-open connection */
		seq++;
		pkt = prepare_rst_packet(NET_AF_INET, net_htons(MY_PORT), net_htons(PEER_PORT));
		zassert_not_null(pkt, "Failed to prepare RST");
		zassert_ok(net_recv_data(net_iface, pkt), "Failed to send RST");
		k_msleep(10);
	}

	net_context_put(no_syn_listener_ctx);
}

/* Test case scenario IPv4
 *   thread A: connect while all TX packets are taken (no SYN), wake
 *   thread B, close;
 *   thread B (same priority as A): listen;
 *   send SYN to the listening port, expect SYN ACK.
 */
ZTEST(net_tcp, test_client_no_syn_tx_pkts_keeps_listener)
{
	no_syn_keeps_listener(NO_SYN_TX_PKTS);
}

/* Test case scenario IPv4
 *   thread A: connect without an IPv4 address (no SYN), wake thread B,
 *   close;
 *   thread B (same priority as A): listen;
 *   send SYN to the listening port, expect SYN ACK.
 */
ZTEST(net_tcp, test_client_no_syn_no_address_keeps_listener)
{
	no_syn_keeps_listener(NO_SYN_NO_ADDRESS);
}

/* Test case scenario
 *   Expect SYN
 *   Send ACK (wrong ACK number),
 *   expect RST,
 *   expect SYN (retransmission),
 *   send SYN ACK,
 *   expect ACK (handshake success),
 *   expect FIN,
 *   send FIN ACK,
 *   expect ACK.
 *   any failures cause test case to fail.
 */
static void handle_syn_invalid_ack(net_sa_family_t af, struct tcphdr *th)
{
	static bool invalid_ack = true;
	struct net_pkt *reply;
	int ret;


	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		if (invalid_ack) {
			ack = net_ntohl(th->th_seq) + 1000U;
			reply = prepare_ack_packet(af, net_htons(MY_PORT),
						   th->th_sport);
			/* Expect RST now. */
			t_state = T_RST;
			invalid_ack = false;
		} else {
			ack = net_ntohl(th->th_seq) + 1U;
			reply = prepare_syn_ack_packet(af, net_htons(MY_PORT),
						       th->th_sport);
			/* Proceed with the handshake on second attempt. */
			t_state = T_SYN_ACK;
		}

		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		/* connection is successful */
		t_state = T_FIN;
		return;
	case T_FIN:
		test_verify_flags(th, FIN | ACK);
		seq++;
		ack++;
		t_state = T_FIN_ACK;
		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT),
					       th->th_sport);
		break;
	case T_FIN_ACK:
		test_verify_flags(th, ACK);
		test_sem_give();
		return;
	case T_RST:
		test_verify_flags(th, RST);
		zassert_equal(net_ntohl(th->th_seq), ack, "Invalid SEQ value");

		/* Wait for SYN retransmission. */
		t_state = T_SYN;
		return;
	default:
		return;
	}

	ret = net_recv_data(net_iface, reply);
	if (ret < 0) {
		goto fail;
	}

	return;
fail:
	zassert_true(false, "%s failed", __func__);
}

ZTEST(net_tcp, test_client_rst_on_unexpected_ack_on_syn)
{
	struct net_context *ctx;
	int ret;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_RST_ON_UNEXPECTED_ACK_ON_SYN;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	if (ret < 0) {
		zassert_true(false, "Failed to get net_context");
	}

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL, K_MSEC(1000), NULL);

	zassert_equal(ret, 0, "Connect failed");
	zassert_equal(net_context_get_state(ctx), NET_CONTEXT_CONNECTED,
			  "Context should be connected");

	/* Just wait for the connection teardown. */
	net_context_put(ctx);

	/* Peer will release the semaphore after it receives final ACK */
	test_sem_take(K_MSEC(100), __LINE__);
}

#define TEST_FIN_DATA "test_data"

static enum fin_data_variant {
	FIN_DATA_FIN_ACK,
	FIN_DATA_FIN_ACK_PSH,
} test_fin_data_variant;

static struct k_work_delayable test_fin_data_work;

/* In this test we check that FIN packet containing data is handled correctly
 * by the TCP stack.
 */
static void handle_client_fin_ack_with_data_test(net_sa_family_t af, struct tcphdr *th)
{
	static uint16_t peer_port;
	struct net_pkt *reply;
	uint8_t flags = 0;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		device_initial_seq = net_ntohl(th->th_seq);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		peer_port = th->th_sport;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT), peer_port);
		seq++;
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		t_state = T_DATA;

		/* FIN packet with DATA needs to be rescheduled for later - if
		 * we send it here, the net_context_recv() won't have a chance
		 * to execute, hence no callback will be registered and data
		 * will be dropped.
		 */
		k_work_reschedule(&test_fin_data_work, K_MSEC(1));
		return;
	case T_DATA:
		switch (test_fin_data_variant) {
		case FIN_DATA_FIN_ACK:
			flags = FIN | ACK;
			t_state = T_FIN_ACK;
			break;
		case FIN_DATA_FIN_ACK_PSH:
			flags = FIN | ACK | PSH;
			t_state = T_FIN_ACK;
			break;
		}

		reply = tester_prepare_tcp_pkt(af, net_htons(MY_PORT), peer_port,
					       flags, TEST_FIN_DATA,
					       strlen(TEST_FIN_DATA));
		seq += strlen(TEST_FIN_DATA) + 1;

		break;
	case T_FIN:
		test_verify_flags(th, ACK);
		zassert_equal(get_rel_seq(th), 1, "Unexpected SEQ number in T_FIN, got %d",
			      get_rel_seq(th));
		zassert_equal(net_ntohl(th->th_ack), seq, "Unexpected ACK in T_FIN, got %d",
			      net_ntohl(th->th_ack));

		t_state = T_CLOSING;
		return;
	case T_FIN_ACK:
		test_verify_flags(th, FIN | ACK);
		zassert_equal(get_rel_seq(th), 1, "Unexpected SEQ number in T_FIN_ACK, got %d",
			      get_rel_seq(th));
		zassert_equal(net_ntohl(th->th_ack), seq, "Unexpected ACK in T_FIN_ACK, got %d",
			      net_ntohl(th->th_ack));

		ack++;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), peer_port);
		t_state = T_SYN;
		break;

	case T_CLOSING:
		test_verify_flags(th, FIN | ACK);
		zassert_equal(get_rel_seq(th), 1, "Unexpected SEQ number in T_CLOSING, got %d",
			      get_rel_seq(th));

		ack++;
		reply = prepare_ack_packet(af, net_htons(MY_PORT), peer_port);
		t_state = T_SYN;
		break;

	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	zassert_ok(net_recv_data(net_iface, reply), "%s failed", __func__);
}


static void test_fin_data_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	handle_client_fin_ack_with_data_test(NET_AF_INET, NULL);
}

static void test_fin_ack_data_recv_cb(struct net_context *context,
				      struct net_pkt *pkt,
				      union net_ip_header *ip_hdr,
				      union net_proto_header *proto_hdr,
				      int status,
				      void *user_data)
{
	if (status) {
		zassert_true(false, "failed to recv the data");
	}

	if (pkt) {
		uint8_t buf[sizeof(TEST_FIN_DATA)] = { 0 };
		int data_len = net_pkt_remaining_data(pkt);

		zassert_equal(data_len, strlen(TEST_FIN_DATA),
			      "Invalid packet length, %d", data_len);
		zassert_ok(net_pkt_read(pkt, buf, data_len));
		zassert_mem_equal(buf, TEST_FIN_DATA, data_len);

		net_pkt_unref(pkt);
	}

	test_sem_give();
}

/* Test case scenario IPv4
 *   expect SYN,
 *   send SYN ACK,
 *   expect ACK,
 *   send FIN/FIN,ACK/FIN,ACK,PSH with Data,
 *   expect FIN/FIN,ACK/ACK,
 *   send ACK
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_fin_ack_with_data)
{
	struct net_context *ctx;

	test_case_no = TEST_CLIENT_FIN_ACK_WITH_DATA;

	k_work_init_delayable(&test_fin_data_work, test_fin_data_handler);

	for (enum fin_data_variant variant = FIN_DATA_FIN_ACK;
	     variant <= FIN_DATA_FIN_ACK_PSH; variant++) {
		test_fin_data_variant = variant;
		t_state = T_SYN;
		seq = ack = 0;

		zassert_ok(net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx),
			   "Failed to get net_context");

		net_context_ref(ctx);

		zassert_ok(net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
					       sizeof(struct net_sockaddr_in), NULL,
					       K_MSEC(1000), NULL),
			   "Failed to connect to peer");
		zassert_ok(net_context_recv(ctx, test_fin_ack_data_recv_cb,
					    K_NO_WAIT, NULL),
			   "Failed to recv data from peer");

		/* Take sem twice, one for data packet, second for conn close
		 * (NULL net_pkt).
		 */
		test_sem_take(K_MSEC(100), __LINE__);
		test_sem_take(K_MSEC(100), __LINE__);

		net_context_put(ctx);

		/* Connection is in TIME_WAIT state, context will be released
		 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
		 */
		k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
	}
}

static struct k_work_delayable test_seq_val_work;

static void handle_client_seq_validation_test(net_sa_family_t af, struct tcphdr *th)
{
	static uint16_t peer_port;
	struct net_pkt *reply = NULL;
	static uint8_t round;
	static uint16_t wnd;
	static int rsterr;
	const uint8_t *data = lorem_ipsum;
	size_t len = 500;

	switch (t_state) {
	case T_SYN:
		test_verify_flags(th, SYN);
		device_initial_seq = net_ntohl(th->th_seq);
		seq = 0U;
		ack = net_ntohl(th->th_seq) + 1U;
		peer_port = th->th_sport;
		reply = prepare_syn_ack_packet(af, net_htons(MY_PORT), peer_port);
		seq++;
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, ACK);
		t_state = T_DATA;
		wnd = net_ntohs(th_win(th));
		round = 0;

		k_work_reschedule(&test_seq_val_work, K_MSEC(1));
		return;
	case T_DATA:
		/* Test seqnum on case 'recv_win > 0'. Some scenarios
		 * have been covered by out-of-order test. Here we only
		 * cover the remaining ones.
		 */

		switch (round) {
		case 0: {
			uint32_t t_seq = seq;

			/* len == 0, with seqnum bigger than the scope. */
			seq = 66000;
			reply = prepare_ack_packet(af, net_htons(MY_PORT), peer_port);
			seq = t_seq;
			round++;

			/* The ACK with an invalid seqnum would be silently dropped */
			k_work_reschedule(&test_seq_val_work, K_MSEC(1));
		}
		break;
		case 1: {
			uint32_t t_seq = seq;

			/* len == 0, with seqnum bigger than the scope. */
			seq = 66000;
			reply = prepare_data_packet(af, net_htons(MY_PORT), peer_port, data, 10);
			seq = t_seq;
			round++;
		}
		break;
		case 2: {
			uint32_t t_seq = seq;

			test_verify_flags(th, ACK);
			zassert_equal(get_rel_seq(th), 1,
				      "Unexpected SEQ number in T_DATA_ACK round %d, got %d",
				      round, get_rel_seq(th));
			zassert_equal(net_ntohl(th->th_ack), seq,
				      "Unexpected ACK in T_DATA_ACK round %d, got %d",
				      round, net_ntohl(th->th_ack));

			seq = wnd + 10;
			reply = prepare_data_packet(af, net_htons(MY_PORT), peer_port, data, 1);
			seq = t_seq;
			round++;
		}
		break;
		case 3:
			test_verify_flags(th, ACK);
			zassert_equal(get_rel_seq(th), 1,
				      "Unexpected SEQ number in T_DATA round %d, got %d",
				      round, get_rel_seq(th));
			zassert_equal(net_ntohl(th->th_ack), seq,
				      "Unexpected ACK in T_DATA round %d, got %d",
				      round, net_ntohl(th->th_ack));
			zassert_equal(net_ntohs(th_win(th)), wnd,
				      "Unexpected recv_win in T_DATA round %d, got %d",
				      round, net_ntohs(th_win(th)));

			len = len > wnd ? wnd : len;
			reply = prepare_data_packet(af, net_htons(MY_PORT), peer_port, data, len);
			seq += len;
			wnd -= len;
			if (wnd == 0) {
				t_state = T_DATA_ACK;
				round++;
			}
			break;
		default:
			zassert_true(false, "T_DATA, %d round should never happen", round);
			break;
		}
		break;
	case T_DATA_ACK:
		if (th) {
			test_verify_flags(th, ACK);
			zassert_equal(get_rel_seq(th), 1,
				      "Unexpected SEQ number in T_DATA_ACK round %d, got %d",
				      round, get_rel_seq(th));
			zassert_equal(net_ntohl(th->th_ack), seq,
				      "Unexpected ACK in T_DATA_ACK round %d, got %d",
				      round, net_ntohl(th->th_ack));
			zassert_equal(net_ntohs(th_win(th)), wnd,
				      "Unexpected recv_win in T_DATA_ACK round %d, got %d",
				      round, net_ntohs(th_win(th)));
		}

		switch (round) {
		case 4:
			zassert_true(wnd == 0, "Peer's recv_win is not zero");
			/* test data in 0 window, expect duplicate ACK */
			reply = prepare_data_packet(af, net_htons(MY_PORT), peer_port, data, 1);
			round++;
			break;
		case 5:
			/* test RST with different seqnum, expect no reply */
			seq--;
			reply = prepare_rst_ack_packet(af, net_htons(MY_PORT), peer_port);
			seq++;
			round++;

			rsterr = GET_STAT(net_iface, tcp.rsterr);

			/* reschedule thread due to no reply */
			k_work_reschedule(&test_seq_val_work, K_MSEC(1));
			break;
		case 6: {
			int rsterr_after = GET_STAT(net_iface, tcp.rsterr);

			zassert_equal(rsterr + 1, rsterr_after,
				      "RST packet not skipped (before %d, after %d)",
				      rsterr, rsterr_after);

			/* test RST with correct seqnum, expect ERSET in recv_cb. */
			reply = prepare_rst_ack_packet(af, net_htons(MY_PORT), peer_port);

		}
		break;
		default:
			zassert_true(false, "T_DATA_ACK, %d round should never happen", round);
			break;
		}
		break;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	zassert_ok(net_recv_data(net_iface, reply), "%s failed", __func__);
}

static void test_seq_val_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	handle_client_seq_validation_test(NET_AF_INET, NULL);
}

static void test_seq_val_recv_cb(struct net_context *context,
				 struct net_pkt *pkt,
				 union net_ip_header *ip_hdr,
				 union net_proto_header *proto_hdr,
				 int status,
				 void *user_data)
{
	if (status) {
		zassert_equal(status, -ECONNRESET, "failed to recv data");
		test_sem_give();
	}

	if (pkt) {
		static int i;

		net_pkt_unref(pkt);

		if (i == 0) {
			test_sem_give();
		}
		i++;
	}
}

/* Test case scenario IPv4
 *   expect SYN,
 *   send SYN ACK,
 *   expect ACK,
 *   send Data with seq valid,
 *   expect ACK,
 *   send Data with seq invalid,
 *   expect same ACK,
 *   send Data to make server 0 recv_wnd,
 *   expect ACK with 0 window,
 *   send Data, valid RST,
 *   expect duplicate ACK on Data, check RST stat
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_client_seq_validation)
{
	struct net_context *ctx;

	test_case_no = TEST_CLIENT_SEQ_VALIDATION;

	k_work_init_delayable(&test_seq_val_work, test_seq_val_handler);

	t_state = T_SYN;
	seq = ack = 0;

	zassert_ok(net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx),
		   "Failed to get net_context");

	net_context_ref(ctx);

	zassert_ok(net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				       sizeof(struct net_sockaddr_in), NULL,
				       K_MSEC(1000), NULL),
		   "Failed to connect to peer");
	zassert_ok(net_context_recv(ctx, test_seq_val_recv_cb,
				    K_NO_WAIT, NULL),
		   "Failed to recv data from peer");

	/* Take sem twice, one for data packet, second for conn reset. */
	test_sem_take(K_MSEC(300), __LINE__);
	test_sem_take(K_MSEC(300), __LINE__);

	net_context_put(ctx);

	/* Connection is in TIME_WAIT state, context will be released
	 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

struct ack_check_struct {
	uint32_t s_data_len;
	uint32_t c_ack;
	uint32_t c_exp_seq;
};

/* The Congestion Window is by default enabled to be small (e.g. 67B),
 * so DONT set the s_data_len bigger than it or the expected_seq will
 * fail the check.
 */
static struct ack_check_struct ack_check_list[] = {
	{10, 20, 10},
	{20, 9, 30},
	{30, -2000, 60},
	{50, 111, 110},
};

static int ack_check_index;
static uint32_t expected_seq;
static uint32_t svr_seq_base;
static int ackerr;

static void handle_server_ack_validation_test(struct net_pkt *pkt)
{
	struct tcphdr th;
	struct net_pkt *reply;
	int ret;

	ret = read_tcp_header(pkt, &th);
	if (ret < 0) {
		goto fail;
	}

	if (FL(&th.th_flags, &, PSH)) {
		/* If server data packet, then return with c_ack in the ack_check_list[] */
		uint32_t old_ack = ack;

		ack = svr_seq_base + ack_check_list[ack_check_index].c_ack;
		reply = prepare_ack_packet(net_pkt_family(pkt), net_htons(MY_PORT),
					   net_htons(PEER_PORT));
		zassert_not_null(reply, "Cannot create pkt");
		ack = old_ack;

		expected_seq = svr_seq_base + ack_check_list[ack_check_index].c_exp_seq;
		ackerr = GET_STAT(net_iface, tcp.ackerr);

		ret = net_recv_data(net_iface, reply);
		zassert_true(ret == 0, "recv data failed (%d)", ret);

		/* Let the IP stack to process the packet properly */
		k_yield();
	} else {
		int ackerr_after;

		/* For all non-data packets, we assume it is ACK-only because we use RST to
		 * close the TCP connection later.
		 */
		test_verify_flags(&th, ACK);
		/* Verify that we received the ACK-only packet with the expected seqnum */
		zassert_equal(expected_seq, net_ntohl(th.th_seq),
			      "Wrong seqnum received from server. "
			      "Expected SEQ %u but got %u",
			      expected_seq, net_ntohl(th.th_seq));

		ackerr_after = GET_STAT(net_iface, tcp.ackerr);
		zassert_equal(ackerr + 1, ackerr_after,
			      "Wrong ACK number not detected (before %d, after %d)", ackerr,
			      ackerr_after);

		/* send valid ACK to server to avoid retransmission */
		ack += ack_check_list[ack_check_index].s_data_len;
		reply = prepare_ack_packet(net_pkt_family(pkt), net_htons(MY_PORT),
					   net_htons(PEER_PORT));
		zassert_not_null(reply, "Cannot create pkt");

		ret = net_recv_data(net_iface, reply);
		zassert_true(ret == 0, "recv data failed (%d)", ret);
		k_yield();

		test_sem_give();
	}

	return;

fail:
	zassert_true(false, "%s failed", __func__);
	net_pkt_unref(pkt);
}

static void checklist_based_ack_val_test(struct ack_check_struct *list, int num)
{
	const uint8_t *data = lorem_ipsum + 10;
	int ret;
	struct ack_check_struct *ptr;

	/* Server sends data and client ACKs data */
	for (ack_check_index = 0; ack_check_index < num; ack_check_index++) {
		ptr = &list[ack_check_index];
		ret = net_context_send(accepted_ctx, data, ptr->s_data_len, NULL, K_NO_WAIT, NULL);
		if (ret < 0) {
			zassert_true(false, "Failed to send data to peer %d", ret);
		}

		/* Peer will release the semaphore after the valid ACK for data */
		test_sem_take(K_MSEC(2000), __LINE__);
	}
}

ZTEST(net_tcp, test_server_ack_validation)
{
	struct net_pkt *rst;
	struct net_context *ctx;
	int ret;

	k_sem_reset(&test_sem);

	ctx = create_server_socket(0, 0);
	svr_seq_base = ack;

	/* This will force the packet to be routed to our checker func
	 * handle_server_ack_validation_test()
	 */
	test_case_no = TEST_SERVER_ACK_VALIDATION;

	/* Run over the checklist to complete the test */
	checklist_based_ack_val_test(ack_check_list, ARRAY_SIZE(ack_check_list));

	/* Just send a RST packet to abort the underlying connection, so that
	 * the testcase does not need to implement full TCP closing handshake.
	 */
	rst = tester_prepare_tcp_pkt(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT),
				     RST, NULL, 0);
	zassert_not_null(rst, "Cannot create pkt");

	ret = net_recv_data(net_iface, rst);
	zassert_true(ret == 0, "recv data failed (%d)", ret);

	/* Let the receiving thread run */
	k_msleep(50);

	net_context_put(ctx);
	net_context_put(accepted_ctx);
}

static int edge_ack_replies;
static struct net_context *edge_ctx;

static void handle_server_ack_at_window_edge_test(struct tcphdr *th)
{
	/* Count the ACKs the server sends back. Its data segments,
	 * including retransmissions, carry PSH.
	 */
	if (!FL(&th->th_flags, &, PSH)) {
		edge_ack_replies++;
	}
}

static void send_at_window_edge(struct tcp *conn, uint8_t flags)
{
	struct net_pkt *pkt;
	uint32_t t_seq = seq;
	int ret;

	seq = conn->ack + conn->recv_win;
	pkt = tester_prepare_tcp_pkt(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT), flags,
				     NULL, 0);
	seq = t_seq;
	zassert_not_null(pkt, "Cannot create pkt");

	ret = net_recv_data(net_iface, pkt);
	zassert_true(ret == 0, "recv data failed (%d)", ret);

	/* Let the receiving thread run */
	k_msleep(50);
}

static void send_edge_test_byte(struct tcp *conn)
{
	int ret;

	ret = net_context_send(accepted_ctx, lorem_ipsum, 1, NULL, K_NO_WAIT, NULL);
	zassert_true(ret >= 0, "Failed to send data to peer %d", ret);

	k_msleep(50);
	zassert_equal(conn->unacked_len, 1, "Sent data is not outstanding");

	/* The segments sent next acknowledge the outstanding byte */
	ack++;
}

/* Called from the suite teardown, so that a failed assertion does not
 * leave the connection open for the following tests.
 */
static void ack_at_window_edge_cleanup(void)
{
	struct net_pkt *rst;

	if (edge_ctx == NULL) {
		return;
	}

	/* Abort the connection, no need for the closing handshake */
	rst = prepare_rst_packet(NET_AF_INET6, net_htons(MY_PORT), net_htons(PEER_PORT));
	if (rst != NULL && net_recv_data(net_iface, rst) < 0) {
		net_pkt_unref(rst);
	}

	/* Let the receiving thread run */
	k_msleep(50);

	net_context_put(edge_ctx);
	net_context_put(accepted_ctx);
	edge_ctx = NULL;
}

/* A peer that has sent the whole receive window sends its ACKs with
 * SEG.SEQ == RCV.NXT + RCV.WND. A segment there without data must be
 * processed if it is an ACK without SYN, FIN or RST, whatever other
 * flags it has, and rejected otherwise.
 */
ZTEST(net_tcp, test_server_ack_at_window_edge)
{
	static const uint8_t rejected[] = {RST | ACK, SYN | ACK, FIN | ACK};
	static const uint8_t accepted[] = {ACK, PSH | ACK, ECN | ACK};
	struct tcp *conn;
	int rsterr, replies;

	k_sem_reset(&test_sem);

	edge_ctx = create_server_socket(0, 0);
	conn = accepted_ctx->tcp;

	test_case_no = TEST_SERVER_ACK_AT_WINDOW_EDGE;
	edge_ack_replies = 0;

	send_edge_test_byte(conn);

	ARRAY_FOR_EACH(rejected, i) {
		rsterr = GET_STAT(net_iface, tcp.rsterr);
		replies = edge_ack_replies;

		send_at_window_edge(conn, rejected[i]);

		zassert_equal(conn->state, TCP_ESTABLISHED,
			      "Flags 0x%02x at the window edge changed the state", rejected[i]);
		zassert_equal(conn->unacked_len, 1, "Flags 0x%02x at the window edge were accepted",
			      rejected[i]);

		if (rejected[i] & RST) {
			zassert_equal(GET_STAT(net_iface, tcp.rsterr), rsterr + 1,
				      "RST at the window edge was not dropped");
		} else {
			zassert_equal(edge_ack_replies, replies + 1,
				      "Flags 0x%02x at the window edge got no ACK", rejected[i]);
		}
	}

	ARRAY_FOR_EACH(accepted, i) {
		if (i > 0) {
			send_edge_test_byte(conn);
		}

		replies = edge_ack_replies;

		send_at_window_edge(conn, accepted[i]);

		zassert_equal(conn->unacked_len, 0,
			      "Flags 0x%02x at the window edge did not acknowledge the data",
			      accepted[i]);
		zassert_equal(edge_ack_replies, replies,
			      "Flags 0x%02x at the window edge were answered as unacceptable",
			      accepted[i]);
	}
}

#define TEST_FIN_ACK_AFTER_DATA_REQ "request"
#define TEST_FIN_ACK_AFTER_DATA_RSP "test data response"

/* In this test we check that FIN,ACK packet acknowledging latest data is
 * handled correctly by the TCP stack.
 */
static void handle_server_fin_ack_after_data_test(net_sa_family_t af, struct tcphdr *th)
{
	struct net_pkt *reply = NULL;

	zassert_false(th == NULL && t_state != T_SYN,
		     "NULL pkt only expected in T_SYN state");

	switch (t_state) {
	case T_SYN:
		reply = prepare_syn_packet(af, net_htons(MY_PORT), net_htons(PEER_PORT));
		seq++;
		t_state = T_SYN_ACK;
		break;
	case T_SYN_ACK:
		test_verify_flags(th, SYN | ACK);
		zassert_equal(net_ntohl(th->th_ack), seq,
			      "Unexpected ACK in T_SYN_ACK, got %d, expected %d",
			      net_ntohl(th->th_ack), seq);
		device_initial_seq = net_ntohl(th->th_seq);
		ack = net_ntohl(th->th_seq) + 1U;
		t_state = T_DATA_ACK;

		/* Dummy "request" packet */
		reply = prepare_data_packet(af, net_htons(MY_PORT), net_htons(PEER_PORT),
					    TEST_FIN_ACK_AFTER_DATA_REQ,
					    sizeof(TEST_FIN_ACK_AFTER_DATA_REQ) - 1);
		seq += sizeof(TEST_FIN_ACK_AFTER_DATA_REQ) - 1;
		break;
	case T_DATA_ACK:
		test_verify_flags(th, ACK);
		t_state = T_DATA;
		zassert_equal(net_ntohl(th->th_seq), ack,
			      "Unexpected SEQ in T_DATA_ACK, got %d, expected %d",
			      get_rel_seq(th), ack);
		zassert_equal(net_ntohl(th->th_ack), seq,
			      "Unexpected ACK in T_DATA_ACK, got %d, expected %d",
			      net_ntohl(th->th_ack), seq);
		break;
	case T_DATA:
		test_verify_flags(th, PSH | ACK);
		zassert_equal(net_ntohl(th->th_seq), ack,
			      "Unexpected SEQ in T_DATA, got %d, expected %d",
			      get_rel_seq(th), ack);
		zassert_equal(net_ntohl(th->th_ack), seq,
			      "Unexpected ACK in T_DATA, got %d, expected %d",
			      net_ntohl(th->th_ack), seq);
		ack += sizeof(TEST_FIN_ACK_AFTER_DATA_RSP) - 1;
		t_state = T_FIN_ACK;

		reply = prepare_fin_ack_packet(af, net_htons(MY_PORT), net_htons(PEER_PORT));
		seq++;
		break;
	case T_FIN_ACK:
		test_verify_flags(th, FIN | ACK);
		zassert_equal(net_ntohl(th->th_seq), ack,
			      "Unexpected SEQ in T_FIN_ACK, got %d, expected %d",
			      get_rel_seq(th), ack);
		zassert_equal(net_ntohl(th->th_ack), seq,
			      "Unexpected ACK in T_FIN_ACK, got %d, expected %d",
			      net_ntohl(th->th_ack), seq);

		ack++;
		t_state = T_CLOSING;

		reply = prepare_ack_packet(af, net_htons(MY_PORT), net_htons(PEER_PORT));
		seq++;
		break;
	case T_CLOSING:
		zassert_true(false, "Should not receive anything after final ACK");
		break;
	default:
		zassert_true(false, "%s unexpected state", __func__);
		return;
	}

	if (reply != NULL) {
		zassert_ok(net_recv_data(net_iface, reply), "%s failed", __func__);
	}
}

/* Receive callback to be installed in the accept handler */
static void test_fin_ack_after_data_recv_cb(struct net_context *context,
					    struct net_pkt *pkt,
					    union net_ip_header *ip_hdr,
					    union net_proto_header *proto_hdr,
					    int status,
					    void *user_data)
{
	zassert_ok(status, "failed to recv the data");

	if (pkt != NULL) {
		uint8_t buf[sizeof(TEST_FIN_ACK_AFTER_DATA_REQ)] = { 0 };
		int data_len = net_pkt_remaining_data(pkt);

		zassert_equal(data_len, sizeof(TEST_FIN_ACK_AFTER_DATA_REQ) - 1,
			      "Invalid packet length, %d", data_len);
		zassert_ok(net_pkt_read(pkt, buf, data_len));
		zassert_mem_equal(buf, TEST_FIN_ACK_AFTER_DATA_REQ, data_len);

		net_pkt_unref(pkt);
	}

	test_sem_give();
}

static void test_fin_ack_after_data_accept_cb(struct net_context *ctx,
					      struct net_sockaddr *addr,
					      net_socklen_t addrlen,
					      int status,
					      void *user_data)
{
	int ret;

	zassert_ok(status, "failed to accept the conn");

	/* set callback on newly created context */
	accepted_ctx = ctx;
	ret = net_context_recv(ctx, test_fin_ack_after_data_recv_cb,
			       K_NO_WAIT, NULL);
	zassert_ok(ret, "Failed to recv data from peer");

	/* Ref the context on the app behalf. */
	net_context_ref(ctx);
}

/* Verify that the TCP stack replies with a valid FIN,ACK after the peer
 * acknowledges the latest data in the FIN packet.
 * Test case scenario IPv4
 *   send SYN,
 *   expect SYN ACK,
 *   send ACK with Data,
 *   expect ACK,
 *   expect Data,
 *   send FIN,ACK
 *   expect FIN,ACK
 *   send ACK
 *   any failures cause test case to fail.
 */
ZTEST(net_tcp, test_server_fin_ack_after_data)
{
	struct net_context *ctx;
	int ret;

	test_case_no = TEST_SERVER_FIN_ACK_AFTER_DATA;

	t_state = T_SYN;
	seq = ack = 0;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_ok(ret, "Failed to get net_context");

	net_context_ref(ctx);

	ret = net_context_bind(ctx, (struct net_sockaddr *)&my_addr_s,
			       sizeof(struct net_sockaddr_in));
	zassert_ok(ret, "Failed to bind net_context");

	/* Put context into listening mode and install accept cb */
	ret = net_context_listen(ctx, 1);
	zassert_ok(ret, "Failed to listen on net_context");

	ret = net_context_accept(ctx, test_fin_ack_after_data_accept_cb,
				 K_NO_WAIT, NULL);
	zassert_ok(ret, "Failed to set accept on net_context");

	/* Trigger the peer to send SYN */
	handle_server_fin_ack_after_data_test(NET_AF_INET, NULL);

	/* test_fin_ack_after_data_recv_cb will release the semaphore after
	 * dummy request is read.
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	/* Send dummy "response" */
	ret = net_context_send(accepted_ctx, TEST_FIN_ACK_AFTER_DATA_RSP,
			       sizeof(TEST_FIN_ACK_AFTER_DATA_RSP) - 1, NULL,
			       K_NO_WAIT, NULL);
	zassert_equal(ret, sizeof(TEST_FIN_ACK_AFTER_DATA_RSP) - 1,
		      "Failed to send data to peer %d", ret);

	/* test_fin_ack_after_data_recv_cb will release the semaphore after
	 * the connection is marked closed.
	 */
	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);
	net_context_put(accepted_ctx);

	/* Connection is in TIME_WAIT state, context will be released
	 * after K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY), so wait for it.
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

/* Verify how outgoing TCP data segments are assembled by intercepting them
 * with the tcp_send_cb hook: a small data segment must consist of a single
 * net_buf fragment carrying exactly the sent bytes right after the TCP
 * header. This also verifies that tcp_out_ext() hands the packet off to the
 * hook cleanly, as the hook takes ownership of the outgoing packet.
 */
ZTEST(net_tcp, test_contiguous_tx)
{
	struct net_context *ctx;
	uint8_t data = 0x41;
	int data_frags;
	size_t data_payload_len;
	int data_calls;
	int total_calls;
	int ret;

	send_cb_total_calls = 0;
	send_cb_data_calls = 0;
	send_cb_data_frags = 0;
	send_cb_data_payload_len = 0;

	t_state = T_SYN;
	test_case_no = TEST_CLIENT_IPV4;
	seq = ack = 0;

	/* Install the TX intercept hook. The net_tcp_after() teardown clears it
	 * again so it never leaks into another test, even if an assertion below
	 * aborts this one.
	 */
	tcp_send_cb = test_tcp_send_cb;

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_ok(ret, "Failed to get net_context");

	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&peer_addr_s,
				  sizeof(struct net_sockaddr_in),
				  NULL, K_MSEC(100), NULL);
	zassert_ok(ret, "Failed to connect to peer");

	test_sem_take(K_MSEC(100), __LINE__);

	ret = net_context_send(ctx, &data, 1, NULL, K_NO_WAIT, NULL);
	zassert_true(ret >= 0, "Failed to send data to peer (%d)", ret);

	test_sem_take(K_MSEC(100), __LINE__);

	net_context_put(ctx);

	/* Peer will release the semaphore after it receives ACK to FIN | ACK */
	test_sem_take(K_MSEC(100), __LINE__);

	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));

	/* Snapshot the captured state and uninstall the hook before asserting,
	 * so a failed assertion cannot leave the hook installed.
	 */
	total_calls = send_cb_total_calls;
	data_calls = send_cb_data_calls;
	data_frags = send_cb_data_frags;
	data_payload_len = send_cb_data_payload_len;
	tcp_send_cb = NULL;

	zassert_true(total_calls > 0, "TX intercept hook was never invoked");
	zassert_equal(data_calls, 1, "Expected exactly one data segment, got %d", data_calls);

	zassert_equal(data_frags, 1, "Expected single net_buf fragment, got %d", data_frags);

	zassert_equal(data_payload_len, 1,
		      "Unexpected data segment payload length %zu (expected 1)", data_payload_len);
}

/*
 * Reproduce tcp_pkt_linearize() frag-chain UAF/double-free:
 * TCP header split across net_buf fragments with leftover payload frags.
 *
 * Layout after rebuild:
 *   b0: [IPv4 20][TCP first 8]
 *   b1: [TCP last 12]          <- emptied then unref'd (bug frees b2 too)
 *   b2: [payload]
 *
 * Path: net_recv_data -> net_tcp_input (stack copy OK) -> no listener ->
 *        net_tcp_reply_rst -> th_get -> tcp_pkt_linearize.
 */

static void tcp_pkt_rebuild_split_tcp_header(struct net_pkt *pkt)
{
	uint8_t copy[NET_IPV4H_LEN + NET_TCPH_LEN + LINEARIZE_PAYLOAD];
	struct net_buf *frag;
	struct net_buf *b0;
	struct net_buf *b1;
	struct net_buf *b2;
	size_t len;

	len = net_pkt_get_len(pkt);
	zassert_equal(len, sizeof(copy), "unexpected pkt len %zu", len);

	net_pkt_cursor_init(pkt);
	zassert_ok(net_pkt_read(pkt, copy, len));

	while (pkt->buffer) {
		frag = pkt->buffer;
		pkt->buffer = frag->frags;
		frag->frags = NULL;
		net_buf_unref(frag);
	}

	b0 = net_pkt_get_frag(pkt, NET_IPV4H_LEN + LINEARIZE_TCP_FIRST, K_NO_WAIT);
	zassert_not_null(b0);
	net_buf_add_mem(b0, copy, NET_IPV4H_LEN + LINEARIZE_TCP_FIRST);
	net_pkt_frag_add(pkt, b0);

	b1 = net_pkt_get_frag(pkt, LINEARIZE_TCP_REST, K_NO_WAIT);
	zassert_not_null(b1);
	net_buf_add_mem(b1, copy + NET_IPV4H_LEN + LINEARIZE_TCP_FIRST, LINEARIZE_TCP_REST);
	net_pkt_frag_add(pkt, b1);

	b2 = net_pkt_get_frag(pkt, LINEARIZE_PAYLOAD, K_NO_WAIT);
	zassert_not_null(b2);
	net_buf_add_mem(b2, copy + NET_IPV4H_LEN + NET_TCPH_LEN, LINEARIZE_PAYLOAD);
	net_pkt_frag_add(pkt, b2);

	net_pkt_set_overwrite(pkt, true);
	net_pkt_set_ip_hdr_len(pkt, NET_IPV4H_LEN);
	net_pkt_set_ipv4_opts_len(pkt, 0);
	net_pkt_cursor_init(pkt);
	zassert_ok(net_pkt_skip(pkt, NET_IPV4H_LEN));
	zassert_false(net_pkt_is_contiguous(pkt, NET_TCPH_LEN),
		      "TCP header unexpectedly contiguous");
	net_pkt_cursor_init(pkt);
}

ZTEST(net_tcp, test_tcp_pkt_linearize_frag_chain)
{
	struct net_pkt *pkt;
	uint8_t payload[LINEARIZE_PAYLOAD];
	int ret;
	int i;

	test_case_no = TEST_TCP_PKT_LINEARIZE_FRAG_CHAIN;
	seq = 1U;
	ack = 0U;

	for (i = 0; i < LINEARIZE_PAYLOAD; i++) {
		payload[i] = (uint8_t)i;
	}

	/* Unbound dst port -> RST path calls th_get()/tcp_pkt_linearize(). */
	pkt = tester_prepare_tcp_pkt(NET_AF_INET, net_htons(PEER_PORT),
				     net_htons(9999), SYN, payload,
				     sizeof(payload));
	zassert_not_null(pkt, "failed to allocate TCP pkt");

	tcp_pkt_rebuild_split_tcp_header(pkt);

	ret = net_recv_data(net_iface, pkt);
	zassert_equal(ret, 0, "net_recv_data failed (%d)", ret);

	/* Allow RX/TCP work to finish (RST reply, pkt teardown).
	 * On the buggy code path this panics with a net_buf double-free.
	 */
	k_msleep(50);
}

#if defined(CONFIG_NET_TCP_ISN_RFC6528)
int tcp_isn_hash_addr(struct net_sockaddr *saddr, struct net_sockaddr *daddr, uint32_t *isn);
extern uint8_t unique_key[16];

static void isn_hash_check(struct net_sockaddr *src, struct net_sockaddr *dst, uint16_t *dst_port)
{
	uint32_t isn_a, isn_b, isn_c, isn_d;
	int ret;

	ret = tcp_isn_hash_addr(src, dst, &isn_a);
	zassert_equal(ret, 0, "ISN hash failed (%d)", ret);

	ret = tcp_isn_hash_addr(src, dst, &isn_b);
	zassert_equal(ret, 0, "ISN hash failed (%d)", ret);
	zassert_equal(isn_a, isn_b, "ISN hash differs for the same four-tuple");

	*dst_port = net_htons(net_ntohs(*dst_port) + 1);

	ret = tcp_isn_hash_addr(src, dst, &isn_c);
	zassert_equal(ret, 0, "ISN hash failed (%d)", ret);
	zassert_not_equal(isn_a, isn_c, "ISN hash does not depend on the four-tuple");

	/* The key is initialized by the first hash above. */
	unique_key[0] ^= 0x01;

	ret = tcp_isn_hash_addr(src, dst, &isn_d);
	unique_key[0] ^= 0x01;
	zassert_equal(ret, 0, "ISN hash failed (%d)", ret);
	zassert_not_equal(isn_c, isn_d, "ISN hash does not depend on the secret key");
}
#endif

/* The RFC 6528 ISN hash must succeed, be stable for a four-tuple and change
 * with it. A failed or ignored hash leaves the ISN predictable.
 */
ZTEST(net_tcp, test_isn_rfc6528)
{
#if defined(CONFIG_NET_TCP_ISN_RFC6528)
	struct net_sockaddr_in src4 = my_addr_s;
	struct net_sockaddr_in dst4 = peer_addr_s;
	struct net_sockaddr_in6 src6 = my_addr_v6_s;
	struct net_sockaddr_in6 dst6 = peer_addr_v6_s;

	isn_hash_check((struct net_sockaddr *)&src4, (struct net_sockaddr *)&dst4, &dst4.sin_port);
	isn_hash_check((struct net_sockaddr *)&src6, (struct net_sockaddr *)&dst6, &dst6.sin6_port);
#else
	ztest_test_skip();
#endif
}

#define SEG_VIEW_LEN 60U

/* Check that the payload of a held segment is data, and return how many of
 * its fragments are views into the send queue.
 */
static size_t seg_expect_payload(struct net_pkt *pkt, const uint8_t *data, size_t len)
{
	uint8_t payload[NET_IPV4_MTU];
	struct tcphdr th;
	size_t payload_len;
	size_t views = 0U;

	zassert_ok(read_tcp_header(pkt, &th), "Cannot read the held segment");
	payload_len = net_pkt_get_len(pkt) - seg_hdr_len(pkt, &th);
	zassert_equal(payload_len, len, "Payload of %zu bytes, expected %zu", payload_len, len);

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, seg_hdr_len(pkt, &th)), "Cannot skip the headers");
	zassert_ok(net_pkt_read(pkt, payload, payload_len), "Cannot read the payload");
	zexpect_mem_equal(payload, data, len, "Payload changed after it was sent");

	for (struct net_buf *buf = pkt->buffer; buf != NULL; buf = buf->frags) {
		if ((buf->flags & NET_BUF_EXTERNAL_DATA) != 0U) {
			views++;
		}
	}

	return views;
}

static void seg_send(struct net_context *ctx, const uint8_t *data, size_t len)
{
	int ret;

	ret = net_context_send(ctx, data, len, NULL, K_NO_WAIT, NULL);
	zassert_equal(ret, (int)len, "Failed to send data (%d)", ret);
}

/* Send data, then wait until the tester has acknowledged it */
static void seg_exchange(struct net_context *ctx, const uint8_t *data, size_t len)
{
	seg_send(ctx, data, len);
	test_sem_take(K_MSEC(1000), __LINE__);

	/* Let the stack process the ACK */
	k_msleep(10);
}

static void seg_wait_held(size_t count)
{
	for (int i = 0; (i < 300) && (seg_held_count < count); i++) {
		k_msleep(10);
	}

	zassert_true(seg_held_count >= count, "%zu segments sent, expected %zu", seg_held_count,
		     count);
}

/* The tester acknowledges the data of the last segment it saw */
static void seg_ack_last(void)
{
	struct net_pkt *reply;

	ack = rtt_last_seq + (uint32_t)rtt_last_len;
	reply = prepare_ack_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	zassert_not_null(reply, "Failed to prepare ACK");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send ACK");
	k_msleep(10);
}

static void seg_fill(uint8_t *data, size_t len, uint8_t first)
{
	for (size_t i = 0; i < len; i++) {
		data[i] = (uint8_t)(first + i);
	}
}

/* Test case scenario IPv4
 *   send data A, expect it, ACK it,
 *   send data B, expect it, ACK it,
 *   expect the segment of A to still carry A: its views keep the send queue
 *   buffers allocated after the ACK has dropped them from the queue, so B
 *   cannot be written into them.
 */
ZTEST(net_tcp, test_client_tx_views_after_ack)
{
	uint8_t data_a[SEG_VIEW_LEN];
	uint8_t data_b[SEG_VIEW_LEN];
	struct net_context *ctx;
	size_t views;

	seg_fill(data_a, sizeof(data_a), 0x10);
	seg_fill(data_b, sizeof(data_b), 0x80);

	ctx = rtt_connect(0U, false);
	seg_hold_on = true;

	seg_exchange(ctx, data_a, sizeof(data_a));
	seg_exchange(ctx, data_b, sizeof(data_b));
	seg_hold_on = false;

	zassert_equal(seg_held_count, 2U, "%zu segments sent, expected 2", seg_held_count);

	views = seg_expect_payload(seg_held[0], data_a, sizeof(data_a));
	zexpect_equal(views > 0U, IS_ENABLED(CONFIG_NET_TCP_TX_SEGMENT_VIEWS),
		      "Segment of %zu bytes with %zu views", sizeof(data_a), views);
	(void)seg_expect_payload(seg_held[1], data_b, sizeof(data_b));

	seg_release();
	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   send data A, expect it, do not ACK it,
 *   expect A again after the RTO,
 *   ACK A, send data B, expect it, ACK it,
 *   expect every segment to carry the data it was sent with.
 */
ZTEST(net_tcp, test_client_tx_views_retransmit)
{
	uint8_t data_a[SEG_VIEW_LEN];
	uint8_t data_b[SEG_VIEW_LEN];
	struct net_context *ctx;
	size_t count;

	seg_fill(data_a, sizeof(data_a), 0x20);
	seg_fill(data_b, sizeof(data_b), 0xa0);

	ctx = rtt_connect(0U, false);
	rtt_hold = true;
	seg_hold_on = true;

	seg_send(ctx, data_a, sizeof(data_a));
	seg_wait_held(2U);
	zexpect_true(rtt_rexmit > 0U, "No retransmission");

	rtt_hold = false;
	seg_ack_last();
	seg_exchange(ctx, data_b, sizeof(data_b));
	seg_hold_on = false;

	count = seg_held_count;
	for (size_t i = 0; i < count - 1U; i++) {
		(void)seg_expect_payload(seg_held[i], data_a, sizeof(data_a));
	}

	(void)seg_expect_payload(seg_held[count - 1U], data_b, sizeof(data_b));

	seg_release();
	rtt_close(ctx);
}

/* Test case scenario IPv4, with Nagle's algorithm
 *   send 20 bytes, expect them, do not ACK them,
 *   send 60 bytes in writes of 4 bytes, which wait for the ACK,
 *   ACK the 20 bytes, expect one segment with the 60 bytes.
 * With fixed size buffers the writes fill one buffer and the segment is a
 * view of it. With variable size buffers each write is a buffer of its own,
 * so a view would carry 4 bytes, less than
 * CONFIG_NET_TCP_TX_SEGMENT_VIEW_MIN_LEN, and the segment is copied.
 */
ZTEST(net_tcp, test_client_tx_views_small_writes)
{
	uint8_t data[80];
	struct net_context *ctx;
	int no_delay = 0;
	size_t views;

	seg_fill(data, sizeof(data), 0x30);

	ctx = rtt_connect(0U, false);
	zassert_ok(net_tcp_set_option(ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Failed to enable Nagle");
	rtt_hold = true;
	seg_hold_on = true;

	seg_send(ctx, data, 20U);
	seg_wait_held(1U);

	for (size_t pos = 20U; pos < sizeof(data); pos += 4U) {
		seg_send(ctx, &data[pos], 4U);
	}

	k_msleep(10);
	zexpect_equal(seg_held_count, 1U, "Small writes sent before the ACK");

	rtt_hold = false;
	seg_ack_last();
	test_sem_take(K_MSEC(1000), __LINE__);
	k_msleep(10);
	seg_hold_on = false;

	zassert_equal(seg_held_count, 2U, "%zu segments sent, expected 2", seg_held_count);
	(void)seg_expect_payload(seg_held[0], data, 20U);
	views = seg_expect_payload(seg_held[1], &data[20], sizeof(data) - 20U);

	if (!IS_ENABLED(CONFIG_NET_TCP_TX_SEGMENT_VIEWS)) {
		zexpect_equal(views, 0U, "Views without CONFIG_NET_TCP_TX_SEGMENT_VIEWS");
	} else if (IS_ENABLED(CONFIG_NET_BUF_VARIABLE_DATA_SIZE)) {
		zexpect_equal(views, 0U, "%zu views of %zu small writes", views,
			      (sizeof(data) - 20U) / 4U);
	} else {
		zexpect_equal(views, 1U, "%zu views of one buffer", views);
	}

	seg_release();
	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   send data A, expect it, ACK it,
 *   take all TX packets, send data B: the views of B are taken, then the
 *   packet allocation fails; expect the views back in their pool,
 *   free the TX packets, expect B after the RTO, ACK it.
 */
ZTEST(net_tcp, test_client_tx_views_alloc_failure)
{
#if defined(CONFIG_NET_TCP_TX_SEGMENT_VIEWS) && defined(CONFIG_NET_BUF_POOL_USAGE)
	static struct net_pkt *pkts[CONFIG_NET_PKT_TX_COUNT];
	uint8_t data_a[SEG_VIEW_LEN];
	uint8_t data_b[SEG_VIEW_LEN];
	struct net_buf_pool *view_pool = NULL;
	struct net_context *ctx;
	atomic_val_t view_avail;
	size_t count = 0U;
	int ret;

	seg_fill(data_a, sizeof(data_a), 0x40);
	seg_fill(data_b, sizeof(data_b), 0xc0);

	ctx = rtt_connect(0U, false);
	seg_hold_on = true;
	seg_exchange(ctx, data_a, sizeof(data_a));
	seg_hold_on = false;

	zassert_equal(seg_held_count, 1U, "%zu segments sent, expected 1", seg_held_count);
	for (struct net_buf *buf = seg_held[0]->buffer; buf != NULL; buf = buf->frags) {
		if ((buf->flags & NET_BUF_EXTERNAL_DATA) != 0U) {
			view_pool = net_buf_pool_get(buf->pool_id);
		}
	}

	seg_release();
	zassert_not_null(view_pool, "Segment sent without views");
	view_avail = atomic_get(&view_pool->avail_count);

	while (count < ARRAY_SIZE(pkts)) {
		pkts[count] = net_pkt_alloc(K_NO_WAIT);
		if (pkts[count] == NULL) {
			break;
		}

		count++;
	}

	seg_hold_on = true;
	ret = net_context_send(ctx, data_b, sizeof(data_b), NULL, K_NO_WAIT, NULL);
	zexpect_equal(ret, (int)sizeof(data_b), "Data not queued (%d)", ret);
	zexpect_equal(seg_held_count, 0U, "Segment sent without a packet");
	zexpect_equal(atomic_get(&view_pool->avail_count), view_avail,
		      "Views not freed after the packet allocation failed");

	while (count > 0U) {
		net_pkt_unref(pkts[--count]);
	}

	/* The retransmission timer sends the queued data */
	test_sem_take(K_MSEC(1000), __LINE__);
	k_msleep(10);
	seg_hold_on = false;

	zassert_equal(seg_held_count, 1U, "%zu segments sent, expected 1", seg_held_count);
	(void)seg_expect_payload(seg_held[0], data_b, sizeof(data_b));

	seg_release();
	rtt_close(ctx);
#else
	ztest_test_skip();
#endif
}

/* Always clear the TX intercept hook after every test so a test that installs
 * it (and possibly aborts) cannot affect the following tests.
 */
/* Longest write the test interface MTU sends as one segment */
#define SEG_WRITE_MAX 80U

/* Size of a send queue buffer, 0 when each write is a buffer of its own */
#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
#define SEG_BUF_LEN CONFIG_NET_BUF_DATA_SIZE
#else
#define SEG_BUF_LEN 0U
#endif

/* Whether prefix bytes and a segment of len bytes fit in the congestion
 * window after two acknowledged writes of SEG_WRITE_MAX bytes.
 */
#define SEG_FITS_UNACKED(prefix, len) (((prefix) + (len)) <= (3U * SEG_WRITE_MAX))

/* Send prefix bytes on a new connection with the interface sending
 * max_frags buffers per packet at no extra cost, without the tester acknowledging them, then
 * len bytes. Return the views of the segment that carries the len bytes.
 */
static size_t seg_views_after(uint8_t max_frags, size_t prefix, size_t len)
{
	static uint8_t data[SEG_WRITE_MAX];
	struct net_context *ctx;
	size_t views;

	zassert_true(len <= sizeof(data), "Segment of %zu bytes too long", len);
	seg_fill(data, sizeof(data), max_frags);
	net_if_set_tx_sg_frags(net_iface, max_frags);

	ctx = rtt_connect(0U, false);

	/* Acknowledged writes open the congestion window for the prefix, and
	 * leave the send queue empty.
	 */
	if (prefix > 0U) {
		seg_exchange(ctx, data, SEG_WRITE_MAX);
		seg_exchange(ctx, data, SEG_WRITE_MAX);
	}

	rtt_hold = true;

	for (size_t left = prefix; left > 0U; left -= MIN(left, SEG_WRITE_MAX)) {
		seg_send(ctx, data, MIN(left, SEG_WRITE_MAX));
	}

	seg_hold_on = true;
	seg_send(ctx, data, len);
	seg_wait_held(1U);
	seg_hold_on = false;

	views = seg_expect_payload(seg_held[0], data, len);

	rtt_hold = false;
	seg_ack_last();
	seg_release();
	rtt_close(ctx);

	return views;
}

/* Test case scenario IPv4, for each TX scatter-gather count of the interface
 *   send 60 bytes, expect them in one buffer of the send queue,
 *   expect views only when the headers and the views fit in the count,
 *   where the headers can take two buffers,
 * and with fixed size buffers,
 *   send a buffer less 48 bytes without an ACK, then 60 bytes, which span
 *   two buffers of the send queue,
 *   expect two views only when four buffers are allowed.
 */
ZTEST(net_tcp, test_client_tx_views_iface_limit)
{
	size_t prefix = SEG_BUF_LEN - 48U;
	size_t views;

	if (!IS_ENABLED(CONFIG_NET_TCP_TX_SEGMENT_VIEWS)) {
		ztest_test_skip();
	}

	views = seg_views_after(0U, 0U, 60U);
	zexpect_equal(views, 0U, "%zu views without a count set", views);

	views = seg_views_after(2U, 0U, 60U);
	zexpect_equal(views, 0U, "%zu views with room only for the headers", views);

	views = seg_views_after(3U, 0U, 60U);
	zexpect_equal(views, 1U, "%zu views with room for one", views);

	if ((SEG_BUF_LEN == 0U) || !SEG_FITS_UNACKED(prefix, 60U)) {
		return;
	}

	views = seg_views_after(3U, prefix, 60U);
	zexpect_equal(views, 0U, "%zu views with room for one, two needed", views);

	views = seg_views_after(4U, prefix, 60U);
	zexpect_equal(views, 2U, "%zu views with room for two", views);
}

/* Test case scenario IPv4, fixed size buffers
 *   send 20 bytes, expect them in one view,
 *   send a buffer less 8 bytes without an ACK, then 20 bytes: 8 go into the
 *   first buffer and 12 into a new one,
 *   expect the 20 bytes copied, as two views would carry 10 bytes each,
 *   less than CONFIG_NET_TCP_TX_SEGMENT_VIEW_MIN_LEN.
 */
ZTEST(net_tcp, test_client_tx_views_short_views)
{
#if defined(CONFIG_NET_TCP_TX_SEGMENT_VIEWS) && defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
	size_t prefix = SEG_BUF_LEN - 8U;
	size_t views;

	BUILD_ASSERT(CONFIG_NET_TCP_TX_SEGMENT_VIEW_MIN_LEN > 10,
		     "Two views of 20 bytes must be too short");

	if (!SEG_FITS_UNACKED(prefix, 20U)) {
		ztest_test_skip();
	}

	views = seg_views_after(NET_IF_TX_SG_FRAGS_UNLIMITED, 0U, 20U);
	zexpect_equal(views, 1U, "%zu views of 20 bytes in one buffer", views);

	views = seg_views_after(NET_IF_TX_SG_FRAGS_UNLIMITED, prefix, 20U);
	zexpect_equal(views, 0U, "%zu views of 20 bytes in two buffers", views);
#else
	ztest_test_skip();
#endif
}

/* Port of the listener in test_tx_views_own_address */
#define OWN_PORT 4250

static K_SEM_DEFINE(own_rx_sem, 0, 2);
static struct net_context *own_accepted;
static struct net_pkt *own_rx[2];
static size_t own_rx_count;

/* Hold each packet with data the receiving end gets */
static void own_recv_cb(struct net_context *context, struct net_pkt *pkt,
			union net_ip_header *ip_hdr, union net_proto_header *proto_hdr,
			int status, void *user_data)
{
	if (pkt == NULL) {
		return;
	}

	if (own_rx_count < ARRAY_SIZE(own_rx)) {
		own_rx[own_rx_count++] = pkt;
		k_sem_give(&own_rx_sem);
	} else {
		net_pkt_unref(pkt);
	}
}

static void own_accept_cb(struct net_context *ctx, struct net_sockaddr *addr,
			  net_socklen_t addrlen, int status, void *user_data)
{
	if (status != 0) {
		return;
	}

	net_context_ref(ctx);
	own_accepted = ctx;
	(void)net_context_recv(ctx, own_recv_cb, K_NO_WAIT, NULL);
}

static void own_release(void)
{
	while (own_rx_count > 0U) {
		net_pkt_unref(own_rx[--own_rx_count]);
	}

	k_sem_reset(&own_rx_sem);
}

static void own_wait_acked(struct tcp *conn)
{
	for (int i = 0; (i < 100) && (conn->unacked_len != 0); i++) {
		k_msleep(10);
	}

	zassert_equal(conn->unacked_len, 0, "%d bytes not acknowledged", conn->unacked_len);
}

/* Check that the payload of a received packet is data, and return how many
 * of its fragments are views into a send queue.
 */
static size_t own_expect_payload(struct net_pkt *pkt, const uint8_t *data, size_t len)
{
	uint8_t payload[SEG_VIEW_LEN];
	size_t payload_len = net_pkt_remaining_data(pkt);
	size_t views = 0U;

	zassert_equal(payload_len, len, "Payload of %zu bytes, expected %zu", payload_len, len);
	zassert_true(len <= sizeof(payload), "Payload of %zu bytes too long", len);
	zassert_ok(net_pkt_read(pkt, payload, len), "Cannot read the payload");
	zexpect_mem_equal(payload, data, len, "Payload changed after it was received");

	for (struct net_buf *buf = pkt->buffer; buf != NULL; buf = buf->frags) {
		if ((buf->flags & NET_BUF_EXTERNAL_DATA) != 0U) {
			views++;
		}
	}

	return views;
}

/* Test case scenario IPv4, both ends on the test interface
 *   listen on our own address and connect to it: each segment goes up the
 *   receive path as the same packet, and the tester sees none of them,
 *   send data A, hold the packet the receiving end gets, wait for the ACK,
 *   which drops A from the send queue,
 *   send data B into buffers the send queue allocates again,
 *   expect the held packet to still carry A, from views into the send queue
 *   of the sending end, and the packet of B to carry B.
 */
ZTEST(net_tcp, test_tx_views_own_address)
{
	struct net_sockaddr_in addr = my_addr_s;
	uint8_t data_a[SEG_VIEW_LEN];
	uint8_t data_b[SEG_VIEW_LEN];
	struct net_context *listener;
	struct net_context *ctx;
	size_t views;
	int ret;

	seg_fill(data_a, sizeof(data_a), 0x50);
	seg_fill(data_b, sizeof(data_b), 0xd0);
	addr.sin_port = net_htons(OWN_PORT);

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &listener);
	zassert_ok(ret, "Failed to get net_context");
	net_context_ref(listener);

	ret = net_context_bind(listener, (struct net_sockaddr *)&addr, sizeof(addr));
	zassert_ok(ret, "Failed to bind net_context");
	zassert_ok(net_context_listen(listener, 1), "Failed to listen on net_context");
	ret = net_context_accept(listener, own_accept_cb, K_NO_WAIT, NULL);
	zassert_ok(ret, "Failed to set accept on net_context");

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_ok(ret, "Failed to get net_context");
	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&addr, sizeof(addr), NULL,
				  K_MSEC(1000), NULL);
	zassert_ok(ret, "Failed to connect to our own address (%d)", ret);

	seg_send(ctx, data_a, sizeof(data_a));
	zassert_ok(k_sem_take(&own_rx_sem, K_MSEC(1000)), "Data A not received");
	own_wait_acked(ctx->tcp);

	seg_send(ctx, data_b, sizeof(data_b));
	zassert_ok(k_sem_take(&own_rx_sem, K_MSEC(1000)), "Data B not received");
	own_wait_acked(ctx->tcp);

	views = own_expect_payload(own_rx[0], data_a, sizeof(data_a));
	zexpect_equal(views > 0U, IS_ENABLED(CONFIG_NET_TCP_TX_SEGMENT_VIEWS),
		      "Received %zu bytes with %zu views", sizeof(data_a), views);
	(void)own_expect_payload(own_rx[1], data_b, sizeof(data_b));

	own_release();
	net_context_put(ctx);
	net_context_put(own_accepted);
	net_context_put(listener);

	/* Both ends close, so wait for the end in TIME_WAIT */
	k_msleep(2 * CONFIG_NET_TCP_TIME_WAIT_DELAY);
}

#define GSO_FULL_SEGS 5U
#define GSO_TAIL_LEN 30U
#define GSO_DATA_MAX (GSO_FULL_SEGS * NET_IPV4_MTU)

/* Offsets of the fields that differ between the segments of a block */
#define GSO_IPV4_LEN_OFF 2U
#define GSO_IPV4_CHKSUM_OFF 10U
#define GSO_TCP_SEQ_OFF 4U
#define GSO_TCP_FLAGS_OFF 13U
#define GSO_TCP_CHKSUM_OFF 16U

static uint8_t gso_data[GSO_DATA_MAX];

/* Connect to the tester with the congestion window open, so that the send
 * window alone limits a block.
 */
static struct net_context *gso_connect(void)
{
	struct net_context *ctx;
	struct tcp *conn;

	tester_win = NET_IPV6_MTU;
	ctx = rtt_connect(0U, false);
	conn = ctx->tcp;

#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	conn->ca.cwnd = 16U * conn_mss(conn);
	conn->ca.ssthresh = conn->ca.cwnd;
#else
	ARG_UNUSED(conn);
#endif

	return ctx;
}

/* The tester acknowledges everything up to ack_seq */
static void gso_ack(uint32_t ack_seq)
{
	struct net_pkt *reply;

	ack = ack_seq;
	reply = prepare_ack_packet(NET_AF_INET, net_htons(MY_PORT), rtt_port);
	zassert_not_null(reply, "Failed to prepare ACK");
	zassert_ok(net_recv_data(net_iface, reply), "Failed to send ACK");
	k_msleep(10);
}

static size_t gso_seg_read(struct net_pkt *pkt, uint8_t *buf, size_t size)
{
	size_t len = net_pkt_get_len(pkt);

	zassert_true(len <= size, "Segment of %zu bytes", len);

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_read(pkt, buf, len), "Cannot read the segment");

	return len;
}

/* Expect the held segment pkt to be what one segment of len payload bytes
 * from data at seq_off into the block would be when built on its own: the
 * headers of first, the first segment of the block, with the IP length, the
 * sequence number and the flags of this segment, and a valid checksum.
 * Returns the number of views into the send queue the segment carries.
 */
static size_t gso_expect_segment(struct net_pkt *pkt, const uint8_t *first, size_t hdr_len,
			       uint32_t seq0, size_t seq_off, size_t len, uint8_t flags)
{
	uint8_t expected[NET_IPV4_MTU];
	uint8_t got[NET_IPV4_MTU];
	size_t ip_len = net_pkt_ip_hdr_len(pkt);
	uint16_t chksum = 0U;
	size_t views = 0U;
	size_t got_len;

	got_len = gso_seg_read(pkt, got, sizeof(got));
	zassert_equal(got_len, hdr_len + len, "Segment of %zu bytes, expected %zu", got_len,
		      hdr_len + len);

	memcpy(expected, first, hdr_len);
	sys_put_be16((uint16_t)(hdr_len + len), &expected[GSO_IPV4_LEN_OFF]);
	sys_put_be32(seq0 + (uint32_t)seq_off, &expected[ip_len + GSO_TCP_SEQ_OFF]);
	expected[ip_len + GSO_TCP_FLAGS_OFF] = flags;
	memcpy(&expected[hdr_len], &gso_data[seq_off], len);

	/* The checksums are checked on their own below */
	sys_put_be16(0U, &expected[GSO_IPV4_CHKSUM_OFF]);
	sys_put_be16(0U, &got[GSO_IPV4_CHKSUM_OFF]);
	sys_put_be16(0U, &expected[ip_len + GSO_TCP_CHKSUM_OFF]);
	sys_put_be16(0U, &got[ip_len + GSO_TCP_CHKSUM_OFF]);

	zexpect_mem_equal(got, expected, got_len, "Segment at %zu differs", seq_off);

	zassert_ok(net_calc_chksum_tcp(pkt, &chksum), "Cannot check the checksum");
	zexpect_equal(chksum, 0U, "Bad TCP checksum in the segment at %zu", seq_off);

	for (struct net_buf *buf = pkt->buffer; buf != NULL; buf = buf->frags) {
		if ((buf->flags & NET_BUF_EXTERNAL_DATA) != 0U) {
			views++;
		}
	}

	return views;
}

/* Test case scenario IPv4, without Nagle's algorithm
 *   send 5 MSS and 30 bytes in one write, do not ACK them,
 *   expect 6 segments from one block, each the segment that would have been
 *   sent on its own but for PSH, which is only on the last one,
 *   expect the first segment to be timed and 6 segments to be counted,
 *   ACK all of it, expect the send queue to be empty.
 */
ZTEST(net_tcp, test_client_gso_block)
{
	uint8_t first[NET_IPV4_MTU];
	struct net_context *ctx;
	struct tcp *conn;
	size_t hdr_len;
	size_t mss;
	size_t len;
	uint32_t base;
	struct tcphdr th;
	net_stats_t sent = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_GSO);

	ctx = gso_connect();
	conn = ctx->tcp;
	mss = conn_mss(conn);
	len = GSO_FULL_SEGS * mss + GSO_TAIL_LEN;
	base = conn->seq;
	seg_fill(gso_data, len, 0x31);

#if defined(CONFIG_NET_STATISTICS_TCP)
	sent = GET_STAT(net_iface, tcp.sent);
#endif

	rtt_hold = true;
	seg_hold_on = true;
	seg_send(ctx, gso_data, len);

	zexpect_true(conn->rtt_pending, "First segment not timed");
	zexpect_equal(conn->rtt_seq, base + (uint32_t)mss, "Timed segment ends at %u, not %u",
		      conn->rtt_seq, base + (uint32_t)mss);

	seg_wait_held(GSO_FULL_SEGS + 1U);
	seg_hold_on = false;

#if defined(CONFIG_NET_STATISTICS_TCP)
	zexpect_equal(GET_STAT(net_iface, tcp.sent) - sent, GSO_FULL_SEGS + 1U,
		      "%u segments counted", GET_STAT(net_iface, tcp.sent) - sent);
#else
	ARG_UNUSED(sent);
#endif

	zassert_ok(read_tcp_header(seg_held[0], &th), "Cannot read the first segment");
	hdr_len = seg_hdr_len(seg_held[0], &th);
	(void)gso_seg_read(seg_held[0], first, sizeof(first));

	for (size_t k = 0U; k <= GSO_FULL_SEGS; k++) {
		bool last = (k == GSO_FULL_SEGS);
		size_t views;

		views = gso_expect_segment(seg_held[k], first, hdr_len, base, k * mss,
					   last ? GSO_TAIL_LEN : mss, last ? (PSH | ACK) : ACK);

		/* The segmenter moves the views of a segment, it does not copy */
		zexpect_equal(views > 0U, IS_ENABLED(CONFIG_NET_TCP_TX_SEGMENT_VIEWS),
			      "Segment %zu with %zu views", k, views);
	}

	rtt_hold = false;
	gso_ack(base + (uint32_t)len);
	zexpect_equal(conn->send_data_total, 0U, "%zu bytes still queued", conn->send_data_total);

	seg_release();
	rtt_close(ctx);
}

/* Test case scenario IPv4, with Nagle's algorithm
 *   send 5 MSS and 30 bytes in one write,
 *   expect 5 full segments, the 30 bytes wait for the ACK as they would
 *   behind separate segments,
 *   ACK the 5 segments, expect the 30 bytes in a segment of their own.
 */
ZTEST(net_tcp, test_client_gso_block_nagle)
{
	struct net_context *ctx;
	struct tcphdr th;
	struct tcp *conn;
	int no_delay = 0;
	size_t mss;
	size_t len;
	uint32_t base;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_GSO);

	ctx = gso_connect();
	conn = ctx->tcp;
	zassert_ok(net_tcp_set_option(ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Failed to enable Nagle");

	mss = conn_mss(conn);
	len = GSO_FULL_SEGS * mss + GSO_TAIL_LEN;
	base = conn->seq;
	seg_fill(gso_data, len, 0x47);

	rtt_hold = true;
	seg_hold_on = true;
	seg_send(ctx, gso_data, len);
	seg_wait_held(GSO_FULL_SEGS);
	k_msleep(20);

	zexpect_equal(seg_held_count, GSO_FULL_SEGS, "%zu segments before the ACK",
		      seg_held_count);
	zexpect_equal(conn->unacked_len, (int)(GSO_FULL_SEGS * mss), "%d bytes in flight",
		      conn->unacked_len);

	zassert_ok(read_tcp_header(seg_held[GSO_FULL_SEGS - 1U], &th), "Cannot read a segment");
	zexpect_equal(th.th_flags, PSH | ACK, "Flags 0x%02x on the last segment of the block",
		      th.th_flags);

	rtt_hold = false;
	gso_ack(base + (uint32_t)(GSO_FULL_SEGS * mss));
	seg_wait_held(GSO_FULL_SEGS + 1U);
	seg_hold_on = false;

	(void)seg_expect_payload(seg_held[GSO_FULL_SEGS], &gso_data[GSO_FULL_SEGS * mss],
				 GSO_TAIL_LEN);

	seg_release();
	rtt_close(ctx);
}

/* Test case scenario IPv4
 *   send 5 MSS and 30 bytes in one write, do not ACK them,
 *   expect the retransmission after the RTO to be one segment from the start
 *   of the block, not a block.
 */
ZTEST(net_tcp, test_client_gso_retransmit)
{
	struct net_context *ctx;
	struct tcp *conn;
	size_t mss;
	size_t len;
	uint32_t base;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_GSO);

	ctx = gso_connect();
	conn = ctx->tcp;
	mss = conn_mss(conn);
	len = GSO_FULL_SEGS * mss + GSO_TAIL_LEN;
	base = conn->seq;
	seg_fill(gso_data, len, 0x55);

	rtt_hold = true;
	rtt_segments = 0U;
	seg_send(ctx, gso_data, len);
	zexpect_equal(rtt_segments, GSO_FULL_SEGS + 1U, "%u segments sent", rtt_segments);

	for (int i = 0; (i < 50) && (rtt_segments <= GSO_FULL_SEGS + 1U); i++) {
		k_msleep(10);
	}

	/* The first segment after the block is the retransmission */
	zassert_true(rtt_segments > GSO_FULL_SEGS + 1U, "No retransmission");
	zexpect_equal(rtt_tx_seq[GSO_FULL_SEGS + 1U], base, "Retransmission from %u, not %u",
		      rtt_tx_seq[GSO_FULL_SEGS + 1U], base);
	zexpect_equal(rtt_tx_len[GSO_FULL_SEGS + 1U], (uint32_t)mss,
		      "Retransmission of %u bytes, not %zu", rtt_tx_len[GSO_FULL_SEGS + 1U], mss);

	/* Nothing else is sent before the next RTO, which is 1.5 times as long */
	k_msleep(20);
	zexpect_equal(rtt_segments, GSO_FULL_SEGS + 2U, "%u segments after the RTO",
		      rtt_segments - (GSO_FULL_SEGS + 1U));

	rtt_hold = false;
	gso_ack(base + (uint32_t)len);

	rtt_close(ctx);
}

/* TX buffers taken away from the stack in the tests of short buffers */
static struct net_buf *gso_reserved[CONFIG_NET_BUF_TX_COUNT];
static size_t gso_reserved_count;

#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
/* Take TX buffers until only free_bufs are left */
static void gso_reserve_tx_bufs(size_t free_bufs)
{
	struct net_buf_pool *tx_bufs;

	net_pkt_get_info(NULL, NULL, NULL, &tx_bufs);

	while ((size_t)atomic_get(&tx_bufs->avail_count) > free_bufs) {
		zassert_true(gso_reserved_count < ARRAY_SIZE(gso_reserved), "Too many buffers");
		gso_reserved[gso_reserved_count] = net_buf_alloc(tx_bufs, K_NO_WAIT);
		zassert_not_null(gso_reserved[gso_reserved_count], "Cannot take a buffer");
		gso_reserved_count++;
	}

	zassert_equal((size_t)atomic_get(&tx_bufs->avail_count), free_bufs,
		      "%ld buffers free, not %zu", (long)atomic_get(&tx_bufs->avail_count),
		      free_bufs);
}
#endif

static void gso_release_tx_bufs(void)
{
	while (gso_reserved_count > 0U) {
		net_buf_unref(gso_reserved[--gso_reserved_count]);
	}
}

/* Test case scenario IPv4, payload copied
 *   leave free in the TX buffer pool what the send queue and a block of two
 *   segments need, not what a block of all the data needs,
 *   send 5 MSS and 30 bytes in one write, do not ACK them,
 *   expect all of it to be sent right away and in order from blocks that
 *   end where the buffers run out, with nothing sent twice,
 *   ACK all of it, expect the send queue to be empty.
 */
ZTEST(net_tcp, test_client_gso_buffers_short)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_GSO);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_BUF_FIXED_DATA_SIZE);
	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_TX_SEGMENT_VIEWS);

#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
	struct net_context *ctx;
	struct tcp *conn;
	uint32_t next;
	size_t mss;
	size_t len;
	uint32_t base;

	ctx = gso_connect();
	conn = ctx->tcp;
	mss = conn_mss(conn);
	len = GSO_FULL_SEGS * mss + GSO_TAIL_LEN;
	base = conn->seq;
	seg_fill(gso_data, len, 0x6b);

	/* The send queue, the headers of the block, two segments and the
	 * buffer kept free for splitting the block
	 */
	gso_reserve_tx_bufs(DIV_ROUND_UP(len, SEG_BUF_LEN) + 1U +
			    2U * DIV_ROUND_UP(mss, SEG_BUF_LEN) + 1U);

	rtt_hold = true;
	rtt_segments = 0U;
	seg_send(ctx, gso_data, len);

	zexpect_equal(conn->unacked_len, (int)len, "%d of %zu bytes sent", conn->unacked_len,
		      len);
	zassert_true(rtt_segments <= ARRAY_SIZE(rtt_tx_seq), "%u segments", rtt_segments);

	next = base;
	for (uint32_t i = 0U; i < rtt_segments; i++) {
		zexpect_equal(rtt_tx_seq[i], next, "Segment %u from %u, not %u", i,
			      rtt_tx_seq[i], next);
		next = rtt_tx_seq[i] + rtt_tx_len[i];
	}

	zexpect_equal(next, base + (uint32_t)len, "Sent up to %u, not %u", next,
		      base + (uint32_t)len);

	gso_release_tx_bufs();
	rtt_hold = false;
	gso_ack(base + (uint32_t)len);
	zexpect_equal(conn->send_data_total, 0U, "%zu bytes still queued", conn->send_data_total);

	rtt_close(ctx);
#endif
}

/* Peer MSS in test_client_gso_first_segment_short */
#define GSO_SHORT_MSS 64U

/* Test case scenario IPv4, payload copied, peer MSS GSO_SHORT_MSS
 *   leave free in the TX buffer pool what the send queue and one segment
 *   sent on its own need, one buffer less than the first segment of a
 *   block needs,
 *   send 5 MSS and 30 bytes in one write, do not ACK them,
 *   expect all of it to be sent right away and in order, with nothing
 *   sent twice,
 *   ACK all of it, expect the send queue to be empty.
 */
ZTEST(net_tcp, test_client_gso_first_segment_short)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_GSO);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_BUF_FIXED_DATA_SIZE);
	Z_TEST_SKIP_IFDEF(CONFIG_NET_TCP_TX_SEGMENT_VIEWS);

#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
	struct net_context *ctx;
	struct tcp *conn;
	size_t seg_bufs;
	int64_t start;
	uint32_t next;
	size_t mss;
	size_t len;
	uint32_t base;

	ctx = gso_connect();
	conn = ctx->tcp;

	/* A peer MSS for which a single segment fits in one buffer */
	conn->recv_options.mss = GSO_SHORT_MSS;
	conn->recv_options.mss_found = true;

	mss = conn_mss(conn);
	len = GSO_FULL_SEGS * mss + GSO_TAIL_LEN;
	base = conn->seq;
	seg_fill(gso_data, len, 0x6c);

	/* A single segment gets its payload in one buffer chain with the room
	 * allocated for its headers, the first segment of a block a buffer
	 * for the headers and buffers of its own for the payload.
	 */
	seg_bufs = DIV_ROUND_UP(NET_IPV4H_LEN + NET_TCPH_LEN + NET_TCP_MAX_OPT_SIZE + mss,
				SEG_BUF_LEN);
	zassert_true(seg_bufs < 1U + DIV_ROUND_UP(mss, SEG_BUF_LEN),
		     "A block needs no more buffers than a segment");

	gso_reserve_tx_bufs(DIV_ROUND_UP(len, SEG_BUF_LEN) + seg_bufs);

	rtt_hold = true;
	rtt_segments = 0U;
	start = k_uptime_get();
	seg_send(ctx, gso_data, len);

	/* No block waits for buffers before a single segment is sent */
	zexpect_true(k_uptime_get() - start < CONFIG_NET_TCP_PKT_ALLOC_TIMEOUT,
		     "Sending took %lld ms", (long long)(k_uptime_get() - start));
	zexpect_equal(conn->unacked_len, (int)len, "%d of %zu bytes sent", conn->unacked_len,
		      len);
	zassert_true(rtt_segments <= ARRAY_SIZE(rtt_tx_seq), "%u segments", rtt_segments);

	next = base;
	for (uint32_t i = 0U; i < rtt_segments; i++) {
		zexpect_equal(rtt_tx_seq[i], next, "Segment %u from %u, not %u", i,
			      rtt_tx_seq[i], next);
		next = rtt_tx_seq[i] + rtt_tx_len[i];
	}

	zexpect_equal(next, base + (uint32_t)len, "Sent up to %u, not %u", next,
		      base + (uint32_t)len);

	gso_release_tx_bufs();
	rtt_hold = false;
	gso_ack(base + (uint32_t)len);
	zexpect_equal(conn->send_data_total, 0U, "%zu bytes still queued", conn->send_data_total);

	rtt_close(ctx);
#endif
}

/* Port of the listener in test_gso_own_address */
#define GSO_OWN_PORT 4251

static K_SEM_DEFINE(gso_own_sem, 0, 1);
static uint8_t gso_own_buf[GSO_DATA_MAX];
static size_t gso_own_len;
static size_t gso_own_expected;

/* Collect the data the receiving end gets */
static void gso_own_recv_cb(struct net_context *context, struct net_pkt *pkt,
			    union net_ip_header *ip_hdr, union net_proto_header *proto_hdr,
			    int status, void *user_data)
{
	size_t len;

	if (pkt == NULL) {
		return;
	}

	len = MIN(net_pkt_remaining_data(pkt), sizeof(gso_own_buf) - gso_own_len);
	if (net_pkt_read(pkt, &gso_own_buf[gso_own_len], len) == 0) {
		gso_own_len += len;
	}

	net_pkt_unref(pkt);

	if (gso_own_len >= gso_own_expected) {
		k_sem_give(&gso_own_sem);
	}
}

static void gso_own_accept_cb(struct net_context *ctx, struct net_sockaddr *addr,
			      net_socklen_t addrlen, int status, void *user_data)
{
	if (status != 0) {
		return;
	}

	net_context_ref(ctx);
	own_accepted = ctx;
	(void)net_context_recv(ctx, gso_own_recv_cb, K_NO_WAIT, NULL);
}

/* Test case scenario IPv4, to our own address
 *   send 5 MSS and 30 bytes in one write,
 *   expect them to arrive in order before the RTO, with nothing resent.
 * A segment to a local destination waits on the send queue of the
 * connection before it is sent, so the block must keep its segment size
 * there. A block that lost it would be dropped and only arrive by
 * retransmission.
 */
ZTEST(net_tcp, test_gso_own_address)
{
	struct net_sockaddr_in addr = my_addr_s;
	struct net_context *listener;
	struct net_context *ctx;
	struct tcp *conn;
	net_stats_t resent = 0U;
	int no_delay = 1;
	size_t len;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP_GSO);

	addr.sin_port = net_htons(GSO_OWN_PORT);
	gso_own_len = 0U;
	gso_own_expected = SIZE_MAX;
	k_sem_reset(&gso_own_sem);

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &listener);
	zassert_ok(ret, "Failed to get net_context");
	net_context_ref(listener);

	ret = net_context_bind(listener, (struct net_sockaddr *)&addr, sizeof(addr));
	zassert_ok(ret, "Failed to bind net_context");
	zassert_ok(net_context_listen(listener, 1), "Failed to listen on net_context");
	ret = net_context_accept(listener, gso_own_accept_cb, K_NO_WAIT, NULL);
	zassert_ok(ret, "Failed to set accept on net_context");

	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &ctx);
	zassert_ok(ret, "Failed to get net_context");
	net_context_ref(ctx);

	ret = net_context_connect(ctx, (struct net_sockaddr *)&addr, sizeof(addr), NULL,
				  K_MSEC(1000), NULL);
	zassert_ok(ret, "Failed to connect to our own address (%d)", ret);
	zassert_ok(net_tcp_set_option(ctx, TCP_OPT_NODELAY, &no_delay, sizeof(no_delay)),
		   "Failed to disable Nagle");

	conn = ctx->tcp;
#ifdef CONFIG_NET_TCP_CONGESTION_AVOIDANCE
	conn->ca.cwnd = 16U * conn_mss(conn);
	conn->ca.ssthresh = conn->ca.cwnd;
#endif

	len = GSO_FULL_SEGS * conn_mss(conn) + GSO_TAIL_LEN;
	zassert_true(len <= conn->send_win, "Send window %u below %zu", conn->send_win, len);
	seg_fill(gso_data, len, 0x63);
	gso_own_expected = len;

#if defined(CONFIG_NET_STATISTICS_TCP)
	resent = GET_STAT(net_iface, tcp.resent);
#endif

	seg_send(ctx, gso_data, len);
	zassert_ok(k_sem_take(&gso_own_sem, K_MSEC(conn->rto / 2U)),
		   "%zu of %zu bytes received before the RTO", gso_own_len, len);
	own_wait_acked(conn);

	zexpect_equal(gso_own_len, len, "%zu bytes received", gso_own_len);
	zexpect_mem_equal(gso_own_buf, gso_data, len, "Received data differs");

#if defined(CONFIG_NET_STATISTICS_TCP)
	zexpect_equal(GET_STAT(net_iface, tcp.resent), resent, "%u bytes resent",
		      GET_STAT(net_iface, tcp.resent) - resent);
#else
	ARG_UNUSED(resent);
#endif

	net_context_put(ctx);
	net_context_put(own_accepted);
	net_context_put(listener);

	/* Both ends close, so wait for the end in TIME_WAIT */
	k_msleep(2 * CONFIG_NET_TCP_TIME_WAIT_DELAY);
}

static void net_tcp_after(void *fixture)
{
	ARG_UNUSED(fixture);

	tcp_send_cb = NULL;
	tester_win = NET_IPV6_MTU;
	ack_at_window_edge_cleanup();
	seg_release();
	own_release();
	gso_release_tx_bufs();
	net_if_set_tx_sg_frags(net_iface, NET_IF_TX_SG_FRAGS_UNLIMITED);
}

ZTEST_SUITE(net_tcp, NULL, presetup, NULL, net_tcp_after, NULL);
