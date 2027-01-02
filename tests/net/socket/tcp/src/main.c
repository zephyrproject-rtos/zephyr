/*
 * Copyright (c) 2017 Linaro Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_SOCKETS_LOG_LEVEL);

#include <zephyr/ztest_assert.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/loopback.h>
#include <zephyr/sys/fdtable.h>

#include "../../socket_helpers.h"

#define TEST_STR_SMALL "test"

#define TEST_STR_LONG \
	"The Zephyr Project, a Linux Foundation hosted Collaboration " \
	"Project, is an open source collaborative effort uniting leaders " \
	"from across the industry to build a best-in-breed small, scalable, " \
	"real-time operating system (RTOS) optimized for resource-" \
	"constrained devices, across multiple architectures."

#define MY_IPV4_ADDR "127.0.0.1"
#define MY_IPV6_ADDR "::1"

#define ANY_PORT 0
#define SERVER_PORT 4242
#define CLIENT_PORT 4243

#define MAX_CONNS 5

#define TCP_TEARDOWN_TIMEOUT K_SECONDS(3)
#define THREAD_SLEEP 50 /* ms */

static void test_bind(int sock, struct net_sockaddr *addr, net_socklen_t addrlen)
{
	zassert_equal(zsock_bind(sock, addr, addrlen),
		      0,
		      "bind failed with error %d", errno);
}

static void test_listen(int sock)
{
	zassert_equal(zsock_listen(sock, MAX_CONNS),
		      0,
		      "listen failed with error %d", errno);
}

static void test_connect(int sock, struct net_sockaddr *addr, net_socklen_t addrlen)
{
	zassert_equal(zsock_connect(sock, addr, addrlen),
		      0,
		      "connect failed with error %d", errno);

	if (IS_ENABLED(CONFIG_NET_TC_THREAD_PREEMPTIVE)) {
		/* Let the connection proceed */
		k_msleep(THREAD_SLEEP);
	}
}

static void test_send(int sock, const void *buf, size_t len, int flags)
{
	zassert_equal(zsock_send(sock, buf, len, flags),
		      len,
		      "send failed");
}

static void test_sendto(int sock, const void *buf, size_t len, int flags,
			const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	zassert_equal(zsock_sendto(sock, buf, len, flags, addr, addrlen),
		      len,
		      "send failed");
}

static void test_accept(int sock, int *new_sock, struct net_sockaddr *addr,
			net_socklen_t *addrlen)
{
	zassert_not_null(new_sock, "null newsock");

	if ((addr != NULL) && (addrlen != NULL)) {
		(void)memset(addr, 0, *addrlen);
	}

	*new_sock = zsock_accept(sock, addr, addrlen);
	zassert_true(*new_sock >= 0, "accept failed");
}

static void test_accept_timeout(int sock, int *new_sock, struct net_sockaddr *addr,
				net_socklen_t *addrlen)
{
	zassert_not_null(new_sock, "null newsock");

	if ((addr != NULL) && (addrlen != NULL)) {
		(void)memset(addr, 0, *addrlen);
	}

	*new_sock = zsock_accept(sock, addr, addrlen);
	zassert_equal(*new_sock, -1, "accept succeed");
	zassert_equal(errno, EAGAIN, "");
}

static void test_fcntl(int sock, int cmd, int val)
{
	zassert_equal(zsock_fcntl(sock, cmd, val), 0, "fcntl failed");
}

static void test_recv(int sock, int flags)
{
	ssize_t recved = 0;
	char rx_buf[30] = {0};

	recved = zsock_recv(sock, rx_buf, sizeof(rx_buf), flags);
	zassert_equal(recved,
		      strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zassert_equal(strncmp(rx_buf, TEST_STR_SMALL, strlen(TEST_STR_SMALL)),
		      0,
		      "unexpected data");
}

static void test_recvfrom(int sock,
			  int flags,
			  struct net_sockaddr *addr,
			  net_socklen_t *addrlen)
{
	ssize_t recved = 0;
	char rx_buf[30] = {0};

	recved = zsock_recvfrom(sock, rx_buf, sizeof(rx_buf), flags, addr, addrlen);
	zassert_equal(recved,
		      strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zassert_equal(strncmp(rx_buf, TEST_STR_SMALL, strlen(TEST_STR_SMALL)),
		      0,
		      "unexpected data");
}

static void test_recvmsg(int sock,
			 struct net_msghdr *msg,
			 int flags,
			 size_t expected,
			 int line)
{
	ssize_t recved;

	recved = zsock_recvmsg(sock, msg, flags);

	zassert_equal(recved, expected,
		      "line %d, unexpected received bytes (%zd vs %zu)",
		      line, recved, expected);
}

static void test_shutdown(int sock, int how)
{
	zassert_equal(zsock_shutdown(sock, how),
		      0,
		      "shutdown failed");
}

static void test_close(int sock)
{
	zassert_equal(zsock_close(sock),
		      0,
		      "close failed");
}

/* Test that EOF handling works correctly. Should be called with socket
 * whose peer socket was closed.
 */
static void test_eof(int sock)
{
	char rx_buf[1];
	ssize_t recved;

	/* Test that EOF properly detected. */
	recved = zsock_recv(sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, 0, "");

	/* Calling again should be OK. */
	recved = zsock_recv(sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, 0, "");

	/* Calling when TCP connection is fully torn down should be still OK. */
	k_sleep(TCP_TEARDOWN_TIMEOUT);
	recved = zsock_recv(sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, 0, "");
}

static void calc_net_context(struct net_context *context, void *user_data)
{
	int *count = user_data;

	(*count)++;
}

/* Wait until the number of TCP contexts reaches a certain level
 *   exp_num_contexts : The number of contexts to wait for
 *   timeout :		The time to wait for
 */
int wait_for_n_tcp_contexts(int exp_num_contexts, k_timeout_t timeout)
{
	uint32_t start_time = k_uptime_get_32();
	uint32_t time_diff;
	int context_count = 0;

	/* After the client socket closing, the context count should be 1 less */
	net_context_foreach(calc_net_context, &context_count);

	time_diff = k_uptime_get_32() - start_time;

	/* Eventually the client socket should be cleaned up */
	while (context_count != exp_num_contexts) {
		context_count = 0;
		net_context_foreach(calc_net_context, &context_count);
		k_sleep(K_MSEC(50));
		time_diff = k_uptime_get_32() - start_time;

		if (K_MSEC(time_diff).ticks > timeout.ticks) {
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static void test_context_cleanup(void)
{
	zassert_equal(wait_for_n_tcp_contexts(0, TCP_TEARDOWN_TIMEOUT),
		      0,
		      "Not all TCP contexts properly cleaned up");
}

/* Control the packet drop ratio at the loopback adapter */
static void set_packet_loss_ratio(void)
{
	/* drop one every 8 packets */
	zassert_equal(loopback_set_packet_drop_ratio(0.125f), 0,
		      "Error setting packet drop rate");
}

static void restore_packet_loss_ratio(void)
{
	/* no packet dropping any more */
	zassert_equal(loopback_set_packet_drop_ratio(0.0f), 0,
		      "Error setting packet drop rate");
}

ZTEST_USER(net_socket_tcp, test_v4_send_recv)
{
	/* Test if send() and recv() work on a ipv4 stream socket. */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");

	test_recv(new_sock, ZSOCK_MSG_PEEK);
	test_recv(new_sock, 0);

	test_close(c_sock);
	test_eof(new_sock);

	test_close(new_sock);
	test_close(s_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v6_send_recv)
{
	/* Test if send() and recv() work on a ipv6 stream socket. */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "wrong addrlen");

	test_recv(new_sock, ZSOCK_MSG_PEEK);
	test_recv(new_sock, 0);

	test_close(c_sock);
	test_eof(new_sock);

	test_close(new_sock);
	test_close(s_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

static void test_recv_before_eof_common(int family)
{
	/* Data received before the peer gracefully closes the connection should
	 * still be readable with recv() before EOF (0) is returned.
	 */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr4;
	struct net_sockaddr_in s_saddr4;
	struct net_sockaddr_in6 c_saddr6;
	struct net_sockaddr_in6 s_saddr6;
	struct net_sockaddr *s_saddr;
	net_socklen_t saddrlen;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	char rx_buf[30] = {0};
	ssize_t recved;

	if (family == NET_AF_INET) {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr4);
		prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr4);
		s_saddr = (struct net_sockaddr *)&s_saddr4;
		saddrlen = sizeof(s_saddr4);
	} else {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr6);
		prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr6);
		s_saddr = (struct net_sockaddr *)&s_saddr6;
		saddrlen = sizeof(s_saddr6);
	}

	test_bind(s_sock, s_saddr, saddrlen);
	test_listen(s_sock);

	test_connect(c_sock, s_saddr, saddrlen);

	test_accept(s_sock, &new_sock, &addr, &addrlen);

	/* Server sends some data and immediately closes the connection. */
	test_send(new_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	test_close(new_sock);

	/* Let the data and FIN packets pass through. */
	k_msleep(THREAD_SLEEP);

	/* Client should be able to read the data first... */
	recved = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, strlen(TEST_STR_SMALL),
		      "unexpected received bytes (%zd)", recved);
	zassert_equal(strncmp(rx_buf, TEST_STR_SMALL, strlen(TEST_STR_SMALL)),
		      0, "unexpected data");

	/* ...and only then get EOF (0). */
	recved = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, 0, "expected EOF, got %zd", recved);

	test_close(c_sock);
	test_close(s_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v4_recv_before_eof)
{
	test_recv_before_eof_common(NET_AF_INET);
}

ZTEST_USER(net_socket_tcp, test_v6_recv_before_eof)
{
	test_recv_before_eof_common(NET_AF_INET6);
}

static void test_recv_before_rst_common(int family)
{
	/* Data received before the peer abruptly closes the connection (RST)
	 * should still be readable with recv() before an error is returned.
	 *
	 * The peer is forced to send a RST instead of a graceful FIN by enabling
	 * the SO_LINGER socket option with a zero linger timeout before close().
	 */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr4;
	struct net_sockaddr_in s_saddr4;
	struct net_sockaddr_in6 c_saddr6;
	struct net_sockaddr_in6 s_saddr6;
	struct net_sockaddr *s_saddr;
	net_socklen_t saddrlen;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	struct net_linger linger_opt = {
		.l_onoff = 1,
		.l_linger = 0,
	};
	char rx_buf[30] = {0};
	char rx_buf2[30] = {0};
	ssize_t recved_data;
	ssize_t recved_eof;
	int recv_errno;
	int ret;

	if (family == NET_AF_INET) {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr4);
		prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr4);
		s_saddr = (struct net_sockaddr *)&s_saddr4;
		saddrlen = sizeof(s_saddr4);
	} else {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr6);
		prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr6);
		s_saddr = (struct net_sockaddr *)&s_saddr6;
		saddrlen = sizeof(s_saddr6);
	}

	test_bind(s_sock, s_saddr, saddrlen);
	test_listen(s_sock);

	test_connect(c_sock, s_saddr, saddrlen);

	test_accept(s_sock, &new_sock, &addr, &addrlen);

	/* Server sends some data... */
	test_send(new_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);

	/* ...and forces an abrupt close (RST) by setting SO_LINGER with a zero
	 * timeout before closing the socket.
	 */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_LINGER,
			       &linger_opt, sizeof(linger_opt));
	zassert_equal(ret, 0, "setsockopt SO_LINGER failed (%d)", errno);

	test_close(new_sock);

	/* Let the data and RST packets pass through. */
	k_msleep(THREAD_SLEEP);

	/* Client should still be able to read the data first... */
	recved_data = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);

	/* ...and only then get an error indicating the connection was reset. */
	recved_eof = zsock_recv(c_sock, rx_buf2, sizeof(rx_buf2), 0);
	recv_errno = errno;

	/* Clean up before evaluating the result, so that a failed assertion
	 * does not leak the bound port and poison subsequent test cases.
	 */
	test_close(c_sock);
	test_close(s_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);

	zassert_equal(recved_data, strlen(TEST_STR_SMALL),
		      "unexpected received bytes (%zd)", recved_data);
	zassert_equal(strncmp(rx_buf, TEST_STR_SMALL, strlen(TEST_STR_SMALL)),
		      0, "unexpected data");

	zassert_equal(recved_eof, -1, "expected error, got %zd", recved_eof);
	zassert_equal(recv_errno, ECONNRESET, "unexpected errno value: %d",
		      recv_errno);
}

ZTEST_USER(net_socket_tcp, test_v4_recv_before_rst)
{
	test_recv_before_rst_common(NET_AF_INET);
}

ZTEST_USER(net_socket_tcp, test_v6_recv_before_rst)
{
	test_recv_before_rst_common(NET_AF_INET6);
}

static void test_so_linger_common(int family)
{
	/* SO_LINGER with a non-zero timeout makes close() block until the
	 * connection is closed by the stack (or the timeout expires). A normal
	 * graceful close on the loopback interface completes well before the
	 * timeout, so the peer must observe a graceful EOF rather than a RST.
	 */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr4;
	struct net_sockaddr_in s_saddr4;
	struct net_sockaddr_in6 c_saddr6;
	struct net_sockaddr_in6 s_saddr6;
	struct net_sockaddr *s_saddr;
	net_socklen_t saddrlen;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	struct net_linger linger_opt = {
		.l_onoff = 1,
		.l_linger = 3,
	};
	struct net_linger got_opt = { 0 };
	net_socklen_t optlen = sizeof(got_opt);
	char rx_buf[30] = {0};
	char rx_buf2[30] = {0};
	ssize_t recved;
	int64_t close_start;
	int64_t close_ms;
	int ret;

	if (family == NET_AF_INET) {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr4);
		prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr4);
		s_saddr = (struct net_sockaddr *)&s_saddr4;
		saddrlen = sizeof(s_saddr4);
	} else {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr6);
		prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr6);
		s_saddr = (struct net_sockaddr *)&s_saddr6;
		saddrlen = sizeof(s_saddr6);
	}

	test_bind(s_sock, s_saddr, saddrlen);
	test_listen(s_sock);

	test_connect(c_sock, s_saddr, saddrlen);

	test_accept(s_sock, &new_sock, &addr, &addrlen);

	/* Enable SO_LINGER on the client and read it back. */
	ret = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_LINGER,
			       &linger_opt, sizeof(linger_opt));
	zassert_equal(ret, 0, "setsockopt SO_LINGER failed (%d)", errno);

	ret = zsock_getsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_LINGER,
			       &got_opt, &optlen);
	zassert_equal(ret, 0, "getsockopt SO_LINGER failed (%d)", errno);
	zassert_equal(got_opt.l_onoff, linger_opt.l_onoff,
		      "unexpected l_onoff (%d)", got_opt.l_onoff);
	zassert_equal(got_opt.l_linger, linger_opt.l_linger,
		      "unexpected l_linger (%d)", got_opt.l_linger);

	/* Client sends some data and then closes with SO_LINGER set. */
	test_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);

	close_start = k_uptime_get();
	ret = zsock_close(c_sock);
	close_ms = k_uptime_get() - close_start;
	zassert_equal(ret, 0, "close failed (%d)", errno);
	zassert_true(close_ms < MSEC_PER_SEC * linger_opt.l_linger,
		     "close blocked until the linger timeout (%lld ms)",
		     close_ms);

	/* Server reads the data the client sent before closing... */
	recved = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, strlen(TEST_STR_SMALL),
		      "unexpected received bytes (%zd)", recved);
	zassert_equal(strncmp(rx_buf, TEST_STR_SMALL, strlen(TEST_STR_SMALL)),
		      0, "unexpected data");

	/* ...and then a graceful EOF (0), not a RST. */
	recved = zsock_recv(new_sock, rx_buf2, sizeof(rx_buf2), 0);
	zassert_equal(recved, 0, "expected graceful EOF, got %zd", recved);

	test_close(new_sock);
	test_close(s_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v4_so_linger)
{
	test_so_linger_common(NET_AF_INET);
}

ZTEST_USER(net_socket_tcp, test_v6_so_linger)
{
	test_so_linger_common(NET_AF_INET6);
}

#define TCP_CLOSE_FAILURE_TIMEOUT 90000

ZTEST(net_socket_tcp, test_z_so_linger_timeout)
{
	/* When SO_LINGER is enabled with a non-zero timeout and the graceful
	 * close cannot complete (communication is broken), close() must block
	 * for about the linger period and then the connection must be aborted
	 * with a RST instead of lingering on the FIN retransmissions.
	 */
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	struct net_linger linger_opt = {
		.l_onoff = 1,
		.l_linger = 1,
	};
	int c_sock;
	int s_sock;
	int new_sock;
	int count_before = 0;
	int count_after = 0;
	int64_t close_start;
	int64_t close_ms;
	int ret;

	restore_packet_loss_ratio();

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_accept(s_sock, &new_sock, &addr, &addrlen);

	ret = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_LINGER,
			       &linger_opt, sizeof(linger_opt));
	zassert_equal(ret, 0, "setsockopt SO_LINGER failed (%d)", errno);

	net_context_foreach(calc_net_context, &count_before);

	/* Break communication so the graceful close cannot complete. */
	loopback_set_packet_drop_ratio(1.0f);

	close_start = k_uptime_get();
	ret = zsock_close(c_sock);
	close_ms = k_uptime_get() - close_start;
	zassert_equal(ret, 0, "close failed (%d)", errno);

	/* close() must have blocked for roughly the linger timeout (1s) before
	 * the connection was aborted, then returned.
	 */
	zassert_true(close_ms >= 500 && close_ms <= 3000,
		     "unexpected close duration %lld ms", close_ms);

	/* The aborted connection's context must be released. */
	wait_for_n_tcp_contexts(count_before - 1,
				K_MSEC(TCP_CLOSE_FAILURE_TIMEOUT));
	net_context_foreach(calc_net_context, &count_after);
	zassert_equal(count_before - 1, count_after,
		      "net_context still in use (before %d vs after %d)",
		      count_before - 1, count_after);

	restore_packet_loss_ratio();

	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

static void test_accept_after_client_close_common(int af)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 addr;
	net_socklen_t addrlen;
	char rx_buf[sizeof(TEST_STR_SMALL)];

	switch (af) {
	case NET_AF_INET:
		prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock,
				    (struct net_sockaddr_in *)&c_saddr);
		prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock,
				    (struct net_sockaddr_in *)&s_saddr);
		addrlen = sizeof(struct net_sockaddr_in);
		break;
	case NET_AF_INET6:
		prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
		prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);
		addrlen = sizeof(struct net_sockaddr_in6);
		break;
	default:
		zassert_true(false, "unsupported address family %d", af);
		return;
	}

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, addrlen);
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, addrlen);
	test_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	test_close(c_sock);

	/* Give the stack time to process the close before accept(). */
	k_msleep(THREAD_SLEEP);

	test_accept(s_sock, &new_sock, (struct net_sockaddr *)&addr, &addrlen);
	zassert_equal(addrlen, af == NET_AF_INET ? sizeof(struct net_sockaddr_in) :
		      sizeof(struct net_sockaddr_in6), "wrong addrlen");

	zassert_equal(zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0),
		      strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zassert_equal(strncmp(rx_buf, TEST_STR_SMALL, strlen(TEST_STR_SMALL)),
		      0,
		      "unexpected data");

	test_eof(new_sock);

	test_close(new_sock);
	test_close(s_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v4_accept_after_client_close)
{
	test_accept_after_client_close_common(NET_AF_INET);
}

ZTEST_USER(net_socket_tcp, test_v6_accept_after_client_close)
{
	test_accept_after_client_close_common(NET_AF_INET6);
}

/* Test the stack behavior with a reasonable sized block data, be sure to have multiple packets */
#define TEST_LARGE_TRANSFER_SIZE 60000
#define TEST_PRIME 811

#define TCP_SERVER_STACK_SIZE 2048

K_THREAD_STACK_DEFINE(tcp_server_stack_area, TCP_SERVER_STACK_SIZE);
struct k_thread tcp_server_thread_data;

/* A thread that receives, while the other part transmits */
void tcp_server_block_thread(void *vps_sock, void *unused2, void *unused3)
{
	int new_sock;
	struct net_sockaddr addr;
	int *ps_sock = (int *)vps_sock;
	net_socklen_t addrlen = sizeof(addr);

	test_accept(*ps_sock, &new_sock, &addr, &addrlen);
	zassert_true(addrlen == sizeof(struct net_sockaddr_in)
		|| addrlen == sizeof(struct net_sockaddr_in6), "wrong addrlen");

	/* Check the received data */
	ssize_t recved = 0;
	ssize_t total_received = 0;
	int iteration = 0;
	uint8_t buffer[256];

	while (total_received < TEST_LARGE_TRANSFER_SIZE) {
		/* Compute the remaining contents */
		size_t chunk_size = sizeof(buffer);
		size_t remain = TEST_LARGE_TRANSFER_SIZE - total_received;

		if (chunk_size > remain) {
			chunk_size = remain;
		}

		/* Validate that peeking doesn't affect the next recv */
		recved = zsock_recv(new_sock, buffer, 1, ZSOCK_MSG_PEEK);

		recved = zsock_recv(new_sock, buffer, chunk_size, 0);

		zassert(recved > 0, "received bigger then 0",
			"Error receiving bytes %zu bytes, got %zu on top of %zu in iteration %i, "
			"errno %i",
			chunk_size, recved, total_received, iteration, errno);

		/* Validate the contents */
		for (int i = 0; i < recved; i++) {
			int total_idx = i + total_received;
			uint8_t expValue = (total_idx * TEST_PRIME) & 0xff;

			zassert_equal(buffer[i], expValue, "Unexpected data at %i", total_idx);
		}

		total_received += recved;
		iteration++;
	}

	test_close(new_sock);
}

void test_send_recv_large_common(int tcp_nodelay, int family)
{
	int rv;
	int c_sock = 0;
	int s_sock = 0;
	struct net_sockaddr *c_saddr = NULL;
	struct net_sockaddr *s_saddr = NULL;
	size_t addrlen = 0;

	struct net_sockaddr_in c_saddr_in;
	struct net_sockaddr_in s_saddr_in;
	struct net_sockaddr_in6 c_saddr_in6;
	struct net_sockaddr_in6 s_saddr_in6;

	if (family == NET_AF_INET) {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr_in);
		c_saddr = (struct net_sockaddr *) &c_saddr_in;
		prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr_in);
		s_saddr = (struct net_sockaddr *) &s_saddr_in;
		addrlen = sizeof(s_saddr_in);
	} else if (family == NET_AF_INET6) {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr_in6);
		c_saddr = (struct net_sockaddr *) &c_saddr_in6;
		prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr_in6);
		s_saddr = (struct net_sockaddr *) &s_saddr_in6;
		addrlen = sizeof(s_saddr_in6);
	} else {
		zassert_unreachable();
	}

	test_bind(s_sock, s_saddr, addrlen);
	test_listen(s_sock);

	(void)k_thread_create(&tcp_server_thread_data, tcp_server_stack_area,
		K_THREAD_STACK_SIZEOF(tcp_server_stack_area),
		tcp_server_block_thread,
		&s_sock, NULL, NULL,
		k_thread_priority_get(k_current_get()), 0, K_NO_WAIT);

	test_connect(c_sock, s_saddr, addrlen);

	rv = zsock_setsockopt(c_sock, NET_IPPROTO_TCP, ZSOCK_TCP_NODELAY,
			      (char *)&tcp_nodelay, sizeof(int));
	zassert_equal(rv, 0, "setsockopt failed (%d)", rv);

	/* send piece by piece */
	ssize_t total_send = 0;
	int iteration = 0;
	uint8_t buffer[256];

	while (total_send < TEST_LARGE_TRANSFER_SIZE) {
		/* Fill the buffer with a known pattern */
		for (int i = 0; i < sizeof(buffer); i++) {
			int total_idx = i + total_send;

			buffer[i] = (total_idx * TEST_PRIME) & 0xff;
		}

		size_t chunk_size = sizeof(buffer);
		size_t remain = TEST_LARGE_TRANSFER_SIZE - total_send;

		if (chunk_size > remain) {
			chunk_size = remain;
		}

		int send_bytes = zsock_send(c_sock, buffer, chunk_size, 0);

		zassert(send_bytes > 0, "send_bytes bigger then 0",
			"Error sending %zu bytes on top of %zu, got %i in iteration %i, errno %i",
			chunk_size, total_send, send_bytes, iteration, errno);
		total_send += send_bytes;
		iteration++;
	}

	/* join the thread, to wait for the receiving part */
	zassert_equal(k_thread_join(&tcp_server_thread_data, K_SECONDS(60)), 0,
			"Not successfully wait for TCP thread to finish");

	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tcp, test_v4_send_recv_large_normal)
{
	test_send_recv_large_common(0, NET_AF_INET);
}

ZTEST(net_socket_tcp, test_v4_send_recv_large_packet_loss)
{
	set_packet_loss_ratio();
	test_send_recv_large_common(0, NET_AF_INET);
	restore_packet_loss_ratio();
}

ZTEST(net_socket_tcp, test_v4_send_recv_large_no_delay)
{
	set_packet_loss_ratio();
	test_send_recv_large_common(1, NET_AF_INET);
	restore_packet_loss_ratio();
}

ZTEST(net_socket_tcp, test_v6_send_recv_large_normal)
{
	test_send_recv_large_common(0, NET_AF_INET6);
}

ZTEST(net_socket_tcp, test_v6_send_recv_large_packet_loss)
{
	set_packet_loss_ratio();
	test_send_recv_large_common(0, NET_AF_INET6);
	restore_packet_loss_ratio();
}

ZTEST(net_socket_tcp, test_v6_send_recv_large_no_delay)
{
	set_packet_loss_ratio();
	test_send_recv_large_common(1, NET_AF_INET6);
	restore_packet_loss_ratio();
}

ZTEST(net_socket_tcp, test_v4_broken_link)
{
	/* Test if the data stops transmitting after the send returned with a timeout. */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	struct timeval optval = {
		.tv_sec = 0,
		.tv_usec = 500000,
	};

	struct net_stats before;
	struct net_stats after;
	uint32_t start_time, time_diff;
	ssize_t recved;
	int rv;
	uint8_t rx_buf[10];

	restore_packet_loss_ratio();

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");

	rv = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	test_recv(new_sock, ZSOCK_MSG_PEEK);
	test_recv(new_sock, 0);

	/* At this point break the interface */
	zassert_equal(loopback_set_packet_drop_ratio(1.0f), 0,
		"Error setting packet drop rate");

	test_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);

	/* At this point break the interface */
	start_time = k_uptime_get_32();

	/* Test the loopback packet loss: message should never arrive */
	recved = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(recved, -1, "Unexpected return code");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 500, "Expected timeout after 500ms but "
			"was %dms", time_diff);

	/* Reading from client should indicate the socket has been closed */
	recved = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, -1, "Unexpected return code");
	zassert_equal(errno, ETIMEDOUT, "Unexpected errno value: %d", errno);

	/* At this point there should be no traffic any more, get the current counters */
	net_mgmt(NET_REQUEST_STATS_GET_ALL, NULL, &before, sizeof(before));

	k_sleep(K_MSEC(CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT));
	k_sleep(K_MSEC(CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT));

	net_mgmt(NET_REQUEST_STATS_GET_ALL, NULL, &after, sizeof(after));

	zassert_equal(before.ipv4.sent, after.ipv4.sent, "Data sent after connection timeout");

	test_close(c_sock);
	test_close(new_sock);
	test_close(s_sock);

	restore_packet_loss_ratio();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v4_sendto_recvfrom)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr = { 0 };
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, CLIENT_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(c_sock, (struct net_sockaddr *)&c_saddr, sizeof(c_saddr));
	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_sendto(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
		    (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET, "Wrong family");
	zassert_equal(net_sin(&addr)->sin_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv4_is_addr_loopback(&net_sin(&addr)->sin_addr), "Wrong address");

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	test_recvfrom(new_sock, ZSOCK_MSG_PEEK, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET, "Wrong family");
	zassert_equal(net_sin(&addr)->sin_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv4_is_addr_loopback(&net_sin(&addr)->sin_addr), "Wrong address");

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	test_recvfrom(new_sock, 0, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET, "Wrong family");
	zassert_equal(net_sin(&addr)->sin_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv4_is_addr_loopback(&net_sin(&addr)->sin_addr), "Wrong address");

	/* Verify the other way around */
	test_sendto(new_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
		    (struct net_sockaddr *)&c_saddr, sizeof(c_saddr));

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	test_recvfrom(c_sock, 0, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET, "Wrong family");
	zassert_equal(net_sin(&addr)->sin_port, net_htons(SERVER_PORT), "Wrong port");
	zassert_true(net_ipv4_is_addr_loopback(&net_sin(&addr)->sin_addr), "Wrong address");

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v6_sendto_recvfrom)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr addr = { 0 };
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v6(MY_IPV6_ADDR, CLIENT_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(c_sock, (struct net_sockaddr *)&c_saddr, sizeof(c_saddr));
	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_sendto(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
		    (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET6, "Wrong family");
	zassert_equal(net_sin6(&addr)->sin6_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv6_is_addr_loopback(&net_sin6(&addr)->sin6_addr), "Wrong address");

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	test_recvfrom(new_sock, ZSOCK_MSG_PEEK, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET6, "Wrong family");
	zassert_equal(net_sin6(&addr)->sin6_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv6_is_addr_loopback(&net_sin6(&addr)->sin6_addr), "Wrong address");

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	test_recvfrom(new_sock, 0, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET6, "Wrong family");
	zassert_equal(net_sin6(&addr)->sin6_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv6_is_addr_loopback(&net_sin6(&addr)->sin6_addr), "Wrong address");

	/* Verify the other way around */
	test_sendto(new_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
		    (struct net_sockaddr *)&c_saddr, sizeof(c_saddr));

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	test_recvfrom(c_sock, 0, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET6, "Wrong family");
	zassert_equal(net_sin6(&addr)->sin6_port, net_htons(SERVER_PORT), "Wrong port");
	zassert_true(net_ipv6_is_addr_loopback(&net_sin6(&addr)->sin6_addr), "Wrong address");

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v4_sendto_recvfrom_null_dest)
{
	/* For a stream socket, sendto() should ignore NULL dest address */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_sendto(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
		    (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");

	test_recvfrom(new_sock, 0, NULL, NULL);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v6_sendto_recvfrom_null_dest)
{
	/* For a stream socket, sendto() should ignore NULL dest address */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_sendto(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
		    (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "wrong addrlen");

	test_recvfrom(new_sock, 0, NULL, NULL);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v4_sendto_recvmsg)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr = { 0 };
	net_socklen_t addrlen = sizeof(addr);
#define MAX_BUF_LEN 64
#define SMALL_BUF_LEN (sizeof(TEST_STR_SMALL) - 1 - 2)
	char buf[MAX_BUF_LEN];
	char buf2[SMALL_BUF_LEN];
	char buf3[MAX_BUF_LEN];
	struct net_iovec io_vector[3];
	struct net_msghdr msg;
	int i, len;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, CLIENT_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(c_sock, (struct net_sockaddr *)&c_saddr, sizeof(c_saddr));
	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_sendto(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
		    (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET, "Wrong family");
	zassert_equal(net_sin(&addr)->sin_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv4_is_addr_loopback(&net_sin(&addr)->sin_addr), "Wrong address");

	/* Read data first in one chunk */
	io_vector[0].iov_base = buf;
	io_vector[0].iov_len = sizeof(buf);

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &addr;
	msg.msg_namelen = addrlen;

	len = strlen(TEST_STR_SMALL);
	test_recvmsg(new_sock, &msg, ZSOCK_MSG_PEEK, len, __LINE__);
	zassert_equal(msg.msg_iovlen, 1, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg.msg_iov[0].iov_len, sizeof(buf),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(buf, TEST_STR_SMALL, len, "wrong data (%s)", buf);
	zassert_equal(msg.msg_namelen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET, "Wrong family");
	zassert_equal(net_sin(&addr)->sin_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv4_is_addr_loopback(&net_sin(&addr)->sin_addr), "Wrong address");

	/* Peek in two chunks, the second one continues where the first ends */
	io_vector[0].iov_base = buf2;
	io_vector[0].iov_len = sizeof(buf2);
	io_vector[1].iov_base = buf3;
	io_vector[1].iov_len = sizeof(buf3);

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 2;

	len = strlen(TEST_STR_SMALL);
	test_recvmsg(new_sock, &msg, ZSOCK_MSG_PEEK, len, __LINE__);
	zassert_mem_equal(buf2, TEST_STR_SMALL, sizeof(buf2), "wrong data in %s", "iov[0]");
	zassert_mem_equal(buf3, &TEST_STR_SMALL[sizeof(buf2)], len - sizeof(buf2),
			  "wrong data in %s", "iov[1]");

	/* Then in two chunks */
	io_vector[0].iov_base = buf2;
	io_vector[0].iov_len = sizeof(buf2);
	io_vector[1].iov_base = buf;
	io_vector[1].iov_len = sizeof(buf);

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 2;
	msg.msg_name = &addr;
	msg.msg_namelen = addrlen;

	len = strlen(TEST_STR_SMALL);
	test_recvmsg(new_sock, &msg, 0, len, __LINE__);
	zassert_equal(msg.msg_iovlen, 2, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg.msg_iov[0].iov_len, sizeof(buf2),
		      "recvmsg should not modify buffer length");
	zassert_equal(msg.msg_iov[1].iov_len, sizeof(buf),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(msg.msg_iov[0].iov_base, TEST_STR_SMALL, msg.msg_iov[0].iov_len,
			  "wrong data in %s", "iov[0]");
	len -= msg.msg_iov[0].iov_len;
	zassert_mem_equal(msg.msg_iov[1].iov_base, &TEST_STR_SMALL[msg.msg_iov[0].iov_len],
			  len, "wrong data in %s", "iov[1]");
	zassert_equal(msg.msg_namelen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET, "Wrong family");
	zassert_equal(net_sin(&addr)->sin_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv4_is_addr_loopback(&net_sin(&addr)->sin_addr), "Wrong address");

	/* Send larger test buffer */
	test_sendto(c_sock, TEST_STR_LONG, strlen(TEST_STR_LONG), 0,
		    (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	/* Verify that the data is truncated */
	io_vector[0].iov_base = buf;
	io_vector[0].iov_len = sizeof(buf);
	io_vector[1].iov_base = buf2;
	io_vector[1].iov_len = sizeof(buf2);
	io_vector[2].iov_base = buf3;
	io_vector[2].iov_len = sizeof(buf3);

	memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 3;
	msg.msg_name = &addr;
	msg.msg_namelen = addrlen;

	for (i = 0, len = 0; i < msg.msg_iovlen; i++) {
		len += msg.msg_iov[i].iov_len;
	}

	test_recvmsg(new_sock, &msg, 0, len, __LINE__);
	zassert_equal(msg.msg_iovlen, 3, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg.msg_iov[0].iov_len, sizeof(buf),
		      "recvmsg should not modify buffer length");
	zassert_equal(msg.msg_iov[1].iov_len, sizeof(buf2),
		      "recvmsg should not modify buffer length");
	zassert_equal(msg.msg_iov[2].iov_len, sizeof(buf3),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(msg.msg_iov[0].iov_base, TEST_STR_LONG, msg.msg_iov[0].iov_len,
			  "wrong data in %s", "iov[0]");
	zassert_mem_equal(msg.msg_iov[1].iov_base, &TEST_STR_LONG[msg.msg_iov[0].iov_len],
			  msg.msg_iov[1].iov_len,
			  "wrong data in %s", "iov[1]");
	zassert_mem_equal(msg.msg_iov[2].iov_base,
			  &TEST_STR_LONG[msg.msg_iov[0].iov_len + msg.msg_iov[1].iov_len],
			  msg.msg_iov[2].iov_len,
			  "wrong data in %s", "iov[2]");
	zassert_equal(msg.msg_namelen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_equal(addr.sa_family, NET_AF_INET, "Wrong family");
	zassert_equal(net_sin(&addr)->sin_port, net_htons(CLIENT_PORT), "Wrong port");
	zassert_true(net_ipv4_is_addr_loopback(&net_sin(&addr)->sin_addr), "Wrong address");

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* recvmsg() copies at most msg_namelen bytes of the peer address and still
 * reports the full address size in msg_namelen.
 */
ZTEST_USER(net_socket_tcp, test_v4_recvmsg_short_namelen)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr_in6 addr;
	uint8_t unchanged[sizeof(addr)];
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_iovec io_vector[1];
	struct net_msghdr msg;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, CLIENT_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(c_sock, (struct net_sockaddr *)&c_saddr, sizeof(c_saddr));
	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);

	test_accept(s_sock, &new_sock, NULL, NULL);

	(void)memset(&addr, 0xaa, sizeof(addr));
	(void)memset(unchanged, 0xaa, sizeof(unchanged));

	io_vector[0].iov_base = buf;
	io_vector[0].iov_len = sizeof(buf);

	(void)memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &addr;
	msg.msg_namelen = 1U;

	test_recvmsg(new_sock, &msg, 0, strlen(TEST_STR_SMALL), __LINE__);
	zassert_mem_equal(buf, TEST_STR_SMALL, strlen(TEST_STR_SMALL), "wrong data");
	zassert_equal(msg.msg_namelen, sizeof(struct net_sockaddr_in), "wrong addrlen");
	zassert_mem_equal((uint8_t *)&addr + 1, &unchanged[1], sizeof(addr) - 1,
			  "recvmsg wrote past msg_namelen");

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* recvmsg() with MSG_PEEK and without MSG_WAITALL returns once the queued data is
 * peeked, also when a full iovec is followed by NULL or empty ones. Runs in kernel
 * mode, as the recvmsg() syscall verifier rejects zero-length iovecs.
 */
ZTEST(net_socket_tcp, test_v4_recvmsg_peek_empty_iovec)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr_in addr;
	net_socklen_t addrlen = sizeof(addr);
	struct timeval timeo_optval = {
		.tv_sec = 1,
		.tv_usec = 0,
	};
	char buf[5] = { 0 };
	char buf2[5];
	struct net_iovec io_vector[4] = {
		{ .iov_base = buf, .iov_len = sizeof(buf) },
		{ .iov_base = NULL, .iov_len = 0 },
		{ .iov_base = buf2, .iov_len = 0 },
		{ .iov_base = buf2, .iov_len = sizeof(buf2) },
	};
	struct net_msghdr msg = {
		.msg_iov = io_vector,
		.msg_iovlen = ARRAY_SIZE(io_vector),
	};
	uint32_t start;
	uint32_t elapsed;
	int ret;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_accept(s_sock, &new_sock, (struct net_sockaddr *)&addr, &addrlen);

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	test_send(c_sock, TEST_STR_SMALL, sizeof(buf), 0);
	k_msleep(THREAD_SLEEP);

	start = k_uptime_get_32();
	ret = zsock_recvmsg(new_sock, &msg, ZSOCK_MSG_PEEK);
	elapsed = k_uptime_get_32() - start;

	zassert_equal(ret, sizeof(buf), "Unexpected length %d", ret);
	zassert_mem_equal(buf, TEST_STR_SMALL, sizeof(buf), "Wrong data");
	zassert_true(elapsed < 500, "Waited %u ms", elapsed);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* recvmsg() must skip zero-length iovecs on a non-blocking stream socket
 * instead of returning -EAGAIN. Runs in kernel mode, as the recvmsg() syscall
 * verifier rejects zero-length iovecs.
 */
ZTEST(net_socket_tcp, test_v4_recvmsg_nonblocking_empty_iovec)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct zsock_pollfd poll_fd;
	const size_t len = sizeof(TEST_STR_SMALL) - 1;
	char buf[sizeof(TEST_STR_SMALL)] = { 0 };
	struct net_iovec io_vector[3] = {
		{ .iov_base = NULL, .iov_len = 0 },
		{ .iov_base = buf, .iov_len = len },
		{ .iov_base = NULL, .iov_len = 0 },
	};
	struct net_msghdr msg = {
		.msg_iov = io_vector,
		.msg_iovlen = ARRAY_SIZE(io_vector),
	};
	ssize_t ret;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_send(c_sock, TEST_STR_SMALL, len, 0);

	test_accept(s_sock, &new_sock, NULL, NULL);
	test_fcntl(new_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);

	poll_fd.fd = new_sock;
	poll_fd.events = ZSOCK_POLLIN;
	zassert_equal(zsock_poll(&poll_fd, 1, 500), 1, "poll failed");

	ret = zsock_recvmsg(new_sock, &msg, 0);
	zassert_equal(ret, len, "Unexpected length %zd", ret);
	zassert_mem_equal(buf, TEST_STR_SMALL, len, "Wrong data");
	zassert_equal(msg.msg_iovlen, ARRAY_SIZE(io_vector),
		      "recvmsg should not modify msg_iovlen");
	zassert_equal(msg.msg_iov[0].iov_len, 0, "recvmsg modified iov[0] length");
	zassert_equal(msg.msg_iov[1].iov_len, len, "recvmsg modified iov[1] length");
	zassert_equal(msg.msg_iov[2].iov_len, 0, "recvmsg modified iov[2] length");

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

void _test_recv_enotconn(int c_sock, int s_sock)
{
	char rx_buf[1] = {0};
	int res;

	test_listen(s_sock);

	/* Check "client" socket, just created. */
	res = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(res, -1, "recv() on not connected sock didn't fail");
	zassert_equal(errno, ENOTCONN, "recv() on not connected sock didn't "
				       "lead to ENOTCONN");

	/* Check "server" socket, bound and listen()ed . */
	res = zsock_recv(s_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(res, -1, "recv() on not connected sock didn't fail");
	zassert_equal(errno, ENOTCONN, "recv() on not connected sock didn't "
				       "lead to ENOTCONN");

	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST_USER(net_socket_tcp, test_v4_recv_enotconn)
{
	/* For a stream socket, recv() without connect() or accept()
	 * should lead to ENOTCONN.
	 */
	int c_sock, s_sock;
	struct net_sockaddr_in c_saddr, s_saddr;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	_test_recv_enotconn(c_sock, s_sock);
}

ZTEST_USER(net_socket_tcp, test_v6_recv_enotconn)
{
	/* For a stream socket, recv() without connect() or accept()
	 * should lead to ENOTCONN.
	 */
	int c_sock, s_sock;
	struct net_sockaddr_in6 c_saddr, s_saddr;

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	_test_recv_enotconn(c_sock, s_sock);
}

ZTEST_USER(net_socket_tcp, test_shutdown_rd_synchronous)
{
	/* recv() after shutdown(..., ZSOCK_SHUT_RD) should return 0 (EOF).
	 */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr, s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	/* Connect and accept that connection */
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);

	/* Shutdown reception */
	test_shutdown(c_sock, ZSOCK_SHUT_RD);

	/* EOF should be notified by recv() */
	test_eof(c_sock);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

struct shutdown_data {
	struct k_work_delayable work;
	int fd;
	int how;
};

static void shutdown_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct shutdown_data *data = CONTAINER_OF(dwork, struct shutdown_data,
						  work);

	zsock_shutdown(data->fd, data->how);
}

ZTEST(net_socket_tcp, test_shutdown_rd_while_recv)
{
	/* Blocking recv() should return EOF after shutdown(..., ZSOCK_SHUT_RD) is
	 * called from another thread.
	 */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr, s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	struct shutdown_data shutdown_work_data;

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	/* Connect and accept that connection */
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);

	/* Schedule reception shutdown from workqueue */
	k_work_init_delayable(&shutdown_work_data.work, shutdown_work);
	shutdown_work_data.fd = c_sock;
	shutdown_work_data.how = ZSOCK_SHUT_RD;
	k_work_schedule(&shutdown_work_data.work, K_MSEC(10));

	/* Start blocking recv(), which should be unblocked by shutdown() from
	 * another thread and return EOF (0).
	 */
	test_eof(c_sock);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_open_close_immediately)
{
	/* Test if socket closing works if done immediately after
	 * receiving SYN.
	 */
	int count_before = 0, count_after = 0;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	int c_sock;
	int s_sock;

	test_context_cleanup();

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	/* We should have two contexts open now */
	net_context_foreach(calc_net_context, &count_before);

	/* Try to connect to a port that is not accepting connections.
	 * The end result should be that we do not leak net_context.
	 */
	s_saddr.sin_port = net_htons(SERVER_PORT + 1);

	zassert_not_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr,
					sizeof(s_saddr)),
			  0, "connect succeed");

	test_close(c_sock);

	/* Allow for the close communication to finish,
	 * this makes the test success, no longer scheduling dependent
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT / 2));

	/* After the client socket closing, the context count should be 1 */
	net_context_foreach(calc_net_context, &count_after);

	test_close(s_sock);

	/* Although closing a server socket does not require communication,
	 * wait a little to make the test robust to scheduling order
	 */
	k_sleep(K_MSEC(CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT / 2));

	zassert_equal(count_before - 1, count_after,
		      "net_context still in use (before %d vs after %d)",
		      count_before - 1, count_after);

	/* No need to wait here, as the test success depends on the socket being closed */
	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_connect_timeout)
{
	/* Test if socket connect fails when there is not communication
	 * possible.
	 */
	int count_after = 0;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	int c_sock;
	int rv;

	restore_packet_loss_ratio();

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);

	s_saddr.sin_family = NET_AF_INET;
	s_saddr.sin_port = net_htons(SERVER_PORT);
	rv = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &s_saddr.sin_addr);
	zassert_equal(rv, 1, "inet_pton failed");

	loopback_set_packet_drop_ratio(1.0f);

	zassert_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr,
				    sizeof(s_saddr)),
		      -1, "connect succeed");

	zassert_equal(errno, ETIMEDOUT,
			    "connect should be timed out, got %i", errno);

	test_close(c_sock);

	/* Sleep here in order to allow other part of the system to run and
	 * update itself.
	 */
	k_sleep(K_MSEC(10));

	/* After the client socket closing, the context count should be 0 */
	net_context_foreach(calc_net_context, &count_after);

	zassert_equal(count_after, 0,
		      "net_context %d still in use", count_after);

	restore_packet_loss_ratio();
}

#define ASYNC_POLL_TIMEOUT 2000
#define POLL_FDS_NUM 1


ZTEST(net_socket_tcp, test_async_connect_timeout)
{
	/* Test if asynchronous socket connect fails when there is no communication
	 * possible.
	 */
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	int c_sock;
	int rv;
	struct zsock_pollfd poll_fds[POLL_FDS_NUM];

	loopback_set_packet_drop_ratio(1.0f);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	test_fcntl(c_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);
	s_saddr.sin_family = NET_AF_INET;
	s_saddr.sin_port = net_htons(SERVER_PORT);
	rv = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &s_saddr.sin_addr);
	zassert_equal(rv, 1, "inet_pton failed");

	rv = zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr,
			   sizeof(s_saddr));
	zassert_equal(rv, -1, "connect should not succeed");
	zassert_equal(errno, EINPROGRESS,
		      "connect should be in progress, got %i", errno);

	poll_fds[0].fd = c_sock;
	poll_fds[0].events = ZSOCK_POLLOUT;
	int poll_rc = zsock_poll(poll_fds, POLL_FDS_NUM, ASYNC_POLL_TIMEOUT);

	zassert_equal(poll_rc, 1, "poll should return 1, got %i", poll_rc);
	zassert_equal(poll_fds[0].revents, ZSOCK_POLLERR,
		      "poll should set error event");

	test_close(c_sock);

	test_context_cleanup();

	restore_packet_loss_ratio();
}

ZTEST(net_socket_tcp, test_async_connect)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	struct zsock_pollfd poll_fds[1];
	int poll_rc;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);
	test_fcntl(c_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	zassert_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr)),
		      -1,
		      "connect shouldn't complete right away");

	zassert_equal(errno, EINPROGRESS,
		      "connect should be in progress, got %i", errno);

	poll_fds[0].fd = c_sock;
	poll_fds[0].events = ZSOCK_POLLOUT;
	poll_rc = zsock_poll(poll_fds, 1, ASYNC_POLL_TIMEOUT);
	zassert_equal(poll_rc, 1, "poll should return 1, got %i", poll_rc);
	zassert_equal(poll_fds[0].revents, ZSOCK_POLLOUT,
		      "poll should set POLLOUT");

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "Wrong addrlen");

	test_close(c_sock);
	test_close(s_sock);
	test_close(new_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_async_connect_socket_close)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct zsock_pollfd poll_fds[1];
	int poll_rc;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);
	test_fcntl(c_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);
	test_fcntl(s_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	/* Drop all packets so that initial SYN is lost */
	loopback_set_packet_drop_ratio(1.0f);

	/* And start async TCP handshake */
	zassert_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr)),
		      -1,
		      "connect shouldn't complete right away");
	zassert_equal(errno, EINPROGRESS,
		      "connect should be in progress, got %i", errno);

	/* Add small delay to let other threads run */
	k_msleep(THREAD_SLEEP);

	/* Close client socket during the async handshake and restore the
	 * communication
	 */
	test_close(c_sock);
	restore_packet_loss_ratio();

	/* Monitor server socket for incoming connections - no new connection
	 * should be established
	 */
	poll_fds[0].fd = s_sock;
	poll_fds[0].events = ZSOCK_POLLIN;
	poll_rc = zsock_poll(poll_fds, 1, 500);
	zassert_equal(poll_rc, 0, "poll should return 0, got %i", poll_rc);

	new_sock = zsock_accept(s_sock, NULL, 0);
	zassert_equal(new_sock, -1, "non-blocking zsock_accept() should've failed");
	zassert_equal(errno, EAGAIN, "expected EAGAIN on zsock_accept()");

	test_close(s_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_z_close_obstructed)
{
	/* Test if socket closing even when there is not communication
	 * possible any more
	 */
	int count_before = 0, count_after = 0;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	int c_sock;
	int s_sock;
	int new_sock;
	int dropped_packets_before = 0;
	int dropped_packets_after = 0;

	restore_packet_loss_ratio();

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	zassert_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr,
				    sizeof(s_saddr)),
		      0, "connect not succeed");
	test_accept(s_sock, &new_sock, &addr, &addrlen);

	/* We should have two contexts open now */
	net_context_foreach(calc_net_context, &count_before);

	/* Break the communication */
	loopback_set_packet_drop_ratio(1.0f);

	dropped_packets_before = loopback_get_num_dropped_packets();

	test_close(c_sock);

	wait_for_n_tcp_contexts(count_before-1, K_MSEC(TCP_CLOSE_FAILURE_TIMEOUT));

	net_context_foreach(calc_net_context, &count_after);

	zassert_equal(count_before - 1, count_after,
		      "net_context still in use (before %d vs after %d)",
		      count_before - 1, count_after);

	dropped_packets_after = loopback_get_num_dropped_packets();
	int dropped_packets = dropped_packets_after - dropped_packets_before;

	/* At least some packet should have been dropped */
	zassert_equal(dropped_packets,
			CONFIG_NET_TCP_RETRY_COUNT + 1,
			"Incorrect number of FIN retries, got %i, expected %i",
			dropped_packets, CONFIG_NET_TCP_RETRY_COUNT+1);

	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();

	/* After everything is closed, we expect no more dropped packets */
	dropped_packets_before = loopback_get_num_dropped_packets();
	k_sleep(K_SECONDS(2));
	dropped_packets_after = loopback_get_num_dropped_packets();

	zassert_equal(dropped_packets_before, dropped_packets_after,
		      "packets after close");

	restore_packet_loss_ratio();
}

ZTEST_USER(net_socket_tcp, test_v4_accept_timeout)
{
	/* Test if accept() will timeout properly */
	int s_sock;
	int new_sock;
	uint32_t tstamp;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_fcntl(s_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);

	tstamp = k_uptime_get_32();
	test_accept_timeout(s_sock, &new_sock, &addr, &addrlen);
	zassert_true(k_uptime_get_32() - tstamp <= 100, "");

	test_close(s_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tcp, test_so_type)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	int optval;
	net_socklen_t optlen = sizeof(optval);

	zassert_equal(wait_for_n_tcp_contexts(0, TCP_TEARDOWN_TIMEOUT),
		      0,
		      "Not all TCP contexts properly cleaned up");

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock1, &bind_addr4);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &sock2, &bind_addr6);

	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_TYPE, &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, NET_SOCK_STREAM, "getsockopt got invalid type");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_TYPE, &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, NET_SOCK_STREAM, "getsockopt got invalid type");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	test_close(sock1);
	test_close(sock2);

	zassert_equal(wait_for_n_tcp_contexts(0, TCP_TEARDOWN_TIMEOUT),
		      0,
		      "Not all TCP contexts properly cleaned up");
}

ZTEST(net_socket_tcp, test_so_protocol)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	int optval;
	net_socklen_t optlen = sizeof(optval);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock1, &bind_addr4);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &sock2, &bind_addr6);

	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_PROTOCOL, &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, NET_IPPROTO_TCP, "getsockopt got invalid protocol");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_PROTOCOL, &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, NET_IPPROTO_TCP, "getsockopt got invalid protocol");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	test_close(sock1);
	test_close(sock2);

	test_context_cleanup();
}

/* Largest SO_RCVBUF and SO_SNDBUF, the largest window TCP can use */
#define TEST_MAX_TCP_WINDOW							\
	(IS_ENABLED(CONFIG_NET_TCP_WINDOW_SCALE) ? (UINT16_MAX << 14) : UINT16_MAX)

ZTEST(net_socket_tcp, test_so_rcvbuf)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	int  retval;
	int optval = UINT16_MAX;
	net_socklen_t optlen = sizeof(optval);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock1, &bind_addr4);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &sock2, &bind_addr6);

	rv = zsock_setsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &optval, sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", rv);
	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &retval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", rv);
	zassert_equal(retval, optval, "getsockopt got invalid rcvbuf");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &optval, sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", rv);
	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &retval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", rv);
	zassert_equal(retval, optval, "getsockopt got invalid rcvbuf");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	optval = -1;
	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &optval, sizeof(optval));
	zassert_equal(rv, -1, "setsockopt failed (%d)", rv);

	optval = TEST_MAX_TCP_WINDOW + 1;
	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &optval, sizeof(optval));
	zassert_equal(rv, -1, "setsockopt failed (%d)", rv);

	test_close(sock1);
	test_close(sock2);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_so_rcvbuf_win_size)
{
	int rv;
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	char tx_buf[] = TEST_STR_SMALL;
	int buf_optval = sizeof(TEST_STR_SMALL);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");

	/* Lower server-side RX window size. */
	rv = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &buf_optval,
			      sizeof(buf_optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	rv = zsock_send(c_sock, tx_buf, sizeof(tx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, sizeof(tx_buf), "Unexpected return code %d", rv);

	/* Window should've dropped to 0, so the ACK will be delayed - wait for
	 * it to arrive, so that the client is aware of the new window size.
	 */
	k_msleep(150);

	/* Client should not be able to send now (RX window full). */
	rv = zsock_send(c_sock, tx_buf, 1, ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, -1, "Unexpected return code %d", rv);
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	test_close(c_sock);
	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_so_sndbuf)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	int retval;
	int optval = UINT16_MAX;
	net_socklen_t optlen = sizeof(optval);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock1, &bind_addr4);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &sock2, &bind_addr6);

	rv = zsock_setsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDBUF, &optval, sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", rv);
	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDBUF, &retval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", rv);
	zassert_equal(retval, optval, "getsockopt got invalid rcvbuf");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDBUF, &optval, sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", rv);
	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDBUF, &retval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", rv);
	zassert_equal(retval, optval, "getsockopt got invalid rcvbuf");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	optval = -1;
	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDBUF, &optval, sizeof(optval));
	zassert_equal(rv, -1, "setsockopt failed (%d)", rv);

	optval = TEST_MAX_TCP_WINDOW + 1;
	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDBUF, &optval, sizeof(optval));
	zassert_equal(rv, -1, "setsockopt failed (%d)", rv);

	test_close(sock1);
	test_close(sock2);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_so_sndbuf_win_size)
{
	int rv;
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	char tx_buf[] = TEST_STR_SMALL;
	int buf_optval = sizeof(TEST_STR_SMALL);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	/* Lower client-side TX window size. */
	rv = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDBUF, &buf_optval,
			      sizeof(buf_optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");

	/* Make sure the ACK from the server does not arrive. */
	loopback_set_packet_drop_ratio(1.0f);

	rv = zsock_send(c_sock, tx_buf, sizeof(tx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, sizeof(tx_buf), "Unexpected return code %d", rv);

	/* Client should not be able to send now (TX window full). */
	rv = zsock_send(c_sock, tx_buf, 1, ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, -1, "Unexpected return code %d", rv);
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	restore_packet_loss_ratio();

	test_close(c_sock);
	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_v4_so_rcvtimeo)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	int rv;
	uint32_t start_time, time_diff;
	ssize_t recved = 0;
	char rx_buf[30] = {0};

	struct timeval optval = {
		.tv_sec = 2,
		.tv_usec = 500000,
	};

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");

	rv = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	optval.tv_usec = 0;
	rv = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	start_time = k_uptime_get_32();
	recved = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(recved, -1, "Unexpected return code");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 2500, "Expected timeout after 2500ms but "
			"was %dms", time_diff);

	start_time = k_uptime_get_32();
	recved = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(recved, -1, "Unexpected return code");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 2000, "Expected timeout after 2000ms but "
			"was %dms", time_diff);

	test_close(c_sock);
	test_eof(new_sock);

	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_v6_so_rcvtimeo)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	int rv;
	uint32_t start_time, time_diff;
	ssize_t recved = 0;
	char rx_buf[30] = {0};

	struct timeval optval = {
		.tv_sec = 2,
		.tv_usec = 500000,
	};

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "wrong addrlen");

	rv = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	optval.tv_usec = 0;
	rv = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	start_time = k_uptime_get_32();
	recved = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(recved, -1, "Unexpected return code");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 2500, "Expected timeout after 2500ms but "
			"was %dms", time_diff);

	start_time = k_uptime_get_32();
	recved = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(recved, -1, "Unexpected return code");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 2000, "Expected timeout after 2000ms but "
			"was %dms", time_diff);

	test_close(c_sock);
	test_eof(new_sock);

	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_v4_so_sndtimeo)
{
	int rv;
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	uint32_t start_time, time_diff;
	char tx_buf[] = TEST_STR_SMALL;
	int buf_optval = sizeof(TEST_STR_SMALL);
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 200000,
	};

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");

	rv = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &timeo_optval,
			      sizeof(timeo_optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	/* Simulate window full scenario with SO_RCVBUF option. */
	rv = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &buf_optval,
			      sizeof(buf_optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	rv = zsock_send(c_sock, tx_buf, sizeof(tx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, sizeof(tx_buf), "Unexpected return code %d", rv);

	/* Wait for ACK (empty window). */
	k_msleep(150);

	/* Client should not be able to send now and time out after SO_SNDTIMEO */
	start_time = k_uptime_get_32();
	rv = zsock_send(c_sock, tx_buf, 1, 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(rv, -1, "Unexpected return code %d", rv);
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 200, "Expected timeout after 200ms but "
			"was %dms", time_diff);

	test_close(c_sock);
	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_v6_so_sndtimeo)
{
	int rv;
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	uint32_t start_time, time_diff;
	char tx_buf[] = TEST_STR_SMALL;
	int buf_optval = sizeof(TEST_STR_SMALL);
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 500000,
	};

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "wrong addrlen");

	rv = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &timeo_optval,
			      sizeof(timeo_optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	/* Simulate window full scenario with SO_RCVBUF option. */
	rv = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &buf_optval,
			      sizeof(buf_optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	rv = zsock_send(c_sock, tx_buf, sizeof(tx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, sizeof(tx_buf), "Unexpected return code %d", rv);

	/* Wait for ACK (empty window). */
	k_msleep(150);

	/* Client should not be able to send now and time out after SO_SNDTIMEO */
	start_time = k_uptime_get_32();
	rv = zsock_send(c_sock, tx_buf, 1, 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(rv, -1, "Unexpected return code %d", rv);
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 500, "Expected timeout after 500ms but "
			"was %dms", time_diff);

	test_close(c_sock);
	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

struct test_msg_waitall_data {
	struct k_work_delayable tx_work;
	int sock;
	const uint8_t *data;
	size_t offset;
	int retries;
};

static void test_msg_waitall_tx_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct test_msg_waitall_data *test_data =
		CONTAINER_OF(dwork, struct test_msg_waitall_data, tx_work);

	if (test_data->retries > 0) {
		test_send(test_data->sock, test_data->data + test_data->offset, 1, 0);
		test_data->offset++;
		test_data->retries--;
		k_work_reschedule(&test_data->tx_work, K_MSEC(10));
	}
}

/* recvmsg() with MSG_WAITALL fills each iovec in several reads, one byte each */
static void test_msg_waitall_recvmsg(int c_sock, int new_sock)
{
	static const char data[] = "0123456789";
	struct test_msg_waitall_data test_data = {
		.sock = c_sock,
		.data = (const uint8_t *)data,
		.offset = 0,
		.retries = sizeof(data) - 1,
	};
	uint8_t rx_buf[sizeof(data) - 1] = { 0 };
	struct net_iovec iov[2] = {
		{ .iov_base = rx_buf, .iov_len = sizeof(rx_buf) / 2 },
		{ .iov_base = rx_buf + sizeof(rx_buf) / 2,
		  .iov_len = sizeof(rx_buf) - sizeof(rx_buf) / 2 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	struct k_work_sync sync;
	ssize_t ret;

	k_work_init_delayable(&test_data.tx_work, test_msg_waitall_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recvmsg(new_sock, &msg, ZSOCK_MSG_WAITALL);
	(void)k_work_cancel_delayable_sync(&test_data.tx_work, &sync);

	zexpect_equal(ret, sizeof(rx_buf), "Invalid length received (%zd)", ret);
	zexpect_mem_equal(rx_buf, data, sizeof(rx_buf), "Invalid data received");
}

/* MSG_PEEK | MSG_WAITALL waits for data arriving after what it already peeked */
static void test_msg_waitall_peek(int c_sock, int new_sock)
{
	struct test_msg_waitall_data test_data = {
		.sock = c_sock,
		.data = TEST_STR_SMALL,
		.offset = 0,
		.retries = 5,
	};
	struct timeval timeo_optval = {
		.tv_sec = 1,
		.tv_usec = 0,
	};
	uint8_t rx_buf[5] = { 0 };
	struct k_work_sync sync;
	ssize_t ret;

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	k_work_init_delayable(&test_data.tx_work, test_msg_waitall_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_PEEK | ZSOCK_MSG_WAITALL);
	(void)k_work_cancel_delayable_sync(&test_data.tx_work, &sync);

	zassert_equal(ret, sizeof(rx_buf), "Invalid length peeked (%zd)", ret);
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf), "Invalid data peeked");

	/* The peeked data is still queued */
	memset(rx_buf, 0, sizeof(rx_buf));
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(rx_buf), "Invalid length received (%zd)", ret);
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf), "Invalid data received");
}

/* recvmsg() with MSG_PEEK | MSG_WAITALL fills the iovecs in order while data trickles in */
static void test_msg_waitall_peek_recvmsg(int c_sock, int new_sock)
{
	static const char data[] = "0123456789";
	struct test_msg_waitall_data test_data = {
		.sock = c_sock,
		.data = (const uint8_t *)data,
		.offset = 0,
		.retries = sizeof(data) - 1,
	};
	struct timeval timeo_optval = {
		.tv_sec = 1,
		.tv_usec = 0,
	};
	uint8_t rx_buf[sizeof(data) - 1] = { 0 };
	struct net_iovec iov[2] = {
		{ .iov_base = rx_buf, .iov_len = sizeof(rx_buf) / 2 },
		{ .iov_base = rx_buf + sizeof(rx_buf) / 2,
		  .iov_len = sizeof(rx_buf) - sizeof(rx_buf) / 2 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	struct k_work_sync sync;
	ssize_t ret;

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	k_work_init_delayable(&test_data.tx_work, test_msg_waitall_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recvmsg(new_sock, &msg, ZSOCK_MSG_PEEK | ZSOCK_MSG_WAITALL);
	(void)k_work_cancel_delayable_sync(&test_data.tx_work, &sync);

	zassert_equal(ret, sizeof(rx_buf), "Invalid length peeked (%zd)", ret);
	zassert_mem_equal(rx_buf, data, sizeof(rx_buf), "Invalid data peeked");

	/* The peeked data is still queued */
	memset(rx_buf, 0, sizeof(rx_buf));
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(rx_buf), "Invalid length received (%zd)", ret);
	zassert_mem_equal(rx_buf, data, sizeof(rx_buf), "Invalid data received");
}

ZTEST(net_socket_tcp, test_v4_msg_waitall)
{
	struct test_msg_waitall_data test_data = {
		.data = TEST_STR_SMALL,
	};
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	int ret;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 100000,
	};

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "Wrong addrlen");


	/* Regular MSG_WAITALL - make sure recv returns only after
	 * requested amount is received.
	 */
	test_data.offset = 0;
	test_data.retries = sizeof(rx_buf);
	test_data.sock = c_sock;
	k_work_init_delayable(&test_data.tx_work,
			      test_msg_waitall_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(rx_buf), "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf),
			  "Invalid data received");
	k_work_cancel_delayable(&test_data.tx_work);

	test_msg_waitall_recvmsg(c_sock, new_sock);

	/* MSG_WAITALL + SO_RCVTIMEO - make sure recv returns the amount of data
	 * received so far
	 */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	memset(rx_buf, 0, sizeof(rx_buf));
	test_data.offset = 0;
	test_data.retries = sizeof(rx_buf) - 1;
	test_data.sock = c_sock;
	k_work_init_delayable(&test_data.tx_work,
			      test_msg_waitall_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	if (ret < 0) {
		LOG_ERR("receive return val %i", ret);
	}
	zassert_equal(ret, sizeof(rx_buf) - 1, "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf) - 1,
			  "Invalid data received");
	k_work_cancel_delayable(&test_data.tx_work);

	/* MSG_WAITALL + MSG_DONTWAIT - make sure recv returns the data that is
	 * already queued
	 */
	memset(rx_buf, 0, sizeof(rx_buf));
	test_send(c_sock, TEST_STR_SMALL, sizeof(rx_buf) - 1, 0);
	k_msleep(THREAD_SLEEP);

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL | ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(rx_buf) - 1, "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf) - 1,
			  "Invalid data received");

	test_msg_waitall_peek(c_sock, new_sock);
	test_msg_waitall_peek_recvmsg(c_sock, new_sock);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_v6_msg_waitall)
{
	struct test_msg_waitall_data test_data = {
		.data = TEST_STR_SMALL,
	};
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	int ret;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 100000,
	};

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "Wrong addrlen");

	/* Regular MSG_WAITALL - make sure recv returns only after
	 * requested amount is received.
	 */
	test_data.offset = 0;
	test_data.retries = sizeof(rx_buf);
	test_data.sock = c_sock;
	k_work_init_delayable(&test_data.tx_work,
			      test_msg_waitall_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(rx_buf), "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf),
			  "Invalid data received");
	k_work_cancel_delayable(&test_data.tx_work);

	test_msg_waitall_recvmsg(c_sock, new_sock);

	/* MSG_WAITALL + SO_RCVTIMEO - make sure recv returns the amount of data
	 * received so far
	 */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	memset(rx_buf, 0, sizeof(rx_buf));
	test_data.offset = 0;
	test_data.retries = sizeof(rx_buf) - 1;
	test_data.sock = c_sock;
	k_work_init_delayable(&test_data.tx_work,
			      test_msg_waitall_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(rx_buf) - 1, "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf) - 1,
			  "Invalid data received");
	k_work_cancel_delayable(&test_data.tx_work);

	/* MSG_WAITALL + MSG_DONTWAIT - make sure recv returns the data that is
	 * already queued
	 */
	memset(rx_buf, 0, sizeof(rx_buf));
	test_send(c_sock, TEST_STR_SMALL, sizeof(rx_buf) - 1, 0);
	k_msleep(THREAD_SLEEP);

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL | ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(rx_buf) - 1, "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf) - 1,
			  "Invalid data received");

	test_msg_waitall_peek(c_sock, new_sock);
	test_msg_waitall_peek_recvmsg(c_sock, new_sock);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	test_context_cleanup();
}

struct test_close_work_data {
	struct k_work_delayable work;
	int sock;
};

static void test_close_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct test_close_work_data *data =
		CONTAINER_OF(dwork, struct test_close_work_data, work);

	(void)zsock_close(data->sock);
}

/* MSG_PEEK | MSG_WAITALL returns the data peeked so far when the timeout expires
 * or the peer closes the connection
 */
ZTEST(net_socket_tcp, test_v4_msg_waitall_peek_partial)
{
	struct test_msg_waitall_data test_data = {
		.data = TEST_STR_SMALL,
		.offset = 0,
		.retries = 3,
	};
	struct test_close_work_data close_data;
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr_in addr;
	net_socklen_t addrlen = sizeof(addr);
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 200000,
	};
	uint8_t rx_buf[5] = { 0 };
	struct k_work_sync sync;
	uint32_t start;
	uint32_t elapsed;
	ssize_t ret;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_accept(s_sock, &new_sock, (struct net_sockaddr *)&addr, &addrlen);

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	/* Timeout: only 3 of the 5 bytes arrive */
	test_data.sock = c_sock;
	k_work_init_delayable(&test_data.tx_work, test_msg_waitall_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	start = k_uptime_get_32();
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_PEEK | ZSOCK_MSG_WAITALL);
	elapsed = k_uptime_get_32() - start;
	(void)k_work_cancel_delayable_sync(&test_data.tx_work, &sync);

	zassert_equal(ret, 3, "Invalid length peeked (%zd)", ret);
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, 3, "Invalid data peeked");
	zassert_true(elapsed >= 200, "Returned after %u ms", elapsed);

	/* Peer close: the same 3 bytes are still queued, then the peer closes */
	timeo_optval.tv_sec = 1;
	timeo_optval.tv_usec = 0;
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	close_data.sock = c_sock;
	k_work_init_delayable(&close_data.work, test_close_work_handler);
	k_work_reschedule(&close_data.work, K_MSEC(100));

	memset(rx_buf, 0, sizeof(rx_buf));
	start = k_uptime_get_32();
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_PEEK | ZSOCK_MSG_WAITALL);
	elapsed = k_uptime_get_32() - start;
	(void)k_work_cancel_delayable_sync(&close_data.work, &sync);

	zassert_equal(ret, 3, "Invalid length peeked (%zd)", ret);
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, 3, "Invalid data peeked");
	zassert_true(elapsed < 500, "Waited %u ms", elapsed);

	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

/* Several receive windows: the peer can send it all only if recv() opens the window.
 * The peer may fill the default window before it sees the SO_RCVBUF one, so the
 * length also exceeds the default window.
 */
#define TEST_WAITALL_LARGE_LEN    4096
#define TEST_WAITALL_LARGE_RCVBUF 512
#define TEST_WAITALL_LARGE_CHUNK  256

struct test_msg_waitall_large_data {
	struct k_work_delayable tx_work;
	int sock;
	size_t offset;
};

static void test_msg_waitall_large_tx_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct test_msg_waitall_large_data *test_data =
		CONTAINER_OF(dwork, struct test_msg_waitall_large_data, tx_work);
	uint8_t chunk[TEST_WAITALL_LARGE_CHUNK];
	size_t len = MIN(sizeof(chunk), TEST_WAITALL_LARGE_LEN - test_data->offset);
	ssize_t ret;

	for (size_t i = 0; i < len; i++) {
		chunk[i] = (uint8_t)(test_data->offset + i);
	}

	ret = zsock_send(test_data->sock, chunk, len, ZSOCK_MSG_DONTWAIT);
	if (ret > 0) {
		test_data->offset += ret;
	}

	if (test_data->offset < TEST_WAITALL_LARGE_LEN) {
		k_work_reschedule(&test_data->tx_work, K_MSEC(1));
	}
}

static void test_msg_waitall_large(int c_sock, int new_sock)
{
	static uint8_t rx_buf[TEST_WAITALL_LARGE_LEN];
	struct test_msg_waitall_large_data test_data = {
		.sock = c_sock,
	};
	struct timeval timeo_optval = {
		.tv_sec = 2,
		.tv_usec = 0,
	};
	int rcvbuf_optval = TEST_WAITALL_LARGE_RCVBUF;
	struct k_work_sync sync;
	int ret;

	memset(rx_buf, 0, sizeof(rx_buf));

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &rcvbuf_optval,
			       sizeof(rcvbuf_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	/* Bound the test: without the window update the recv() would block forever */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	k_work_init_delayable(&test_data.tx_work, test_msg_waitall_large_tx_work_handler);
	k_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	(void)k_work_cancel_delayable_sync(&test_data.tx_work, &sync);

	zassert_equal(ret, sizeof(rx_buf), "Invalid length received (%d)", ret);
	for (size_t i = 0; i < sizeof(rx_buf); i++) {
		zassert_equal(rx_buf[i], (uint8_t)i, "Invalid data at offset %zu", i);
	}
}

ZTEST(net_socket_tcp, test_v4_msg_waitall_large)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "Wrong addrlen");

	test_msg_waitall_large(c_sock, new_sock);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_v6_msg_waitall_large)
{
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "Wrong addrlen");

	test_msg_waitall_large(c_sock, new_sock);

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	test_context_cleanup();
}

#ifdef CONFIG_USERSPACE
#define CHILD_STACK_SZ		(2048 + CONFIG_TEST_EXTRA_STACK_SIZE)
struct k_thread child_thread;
K_THREAD_STACK_DEFINE(child_stack, CHILD_STACK_SZ);
ZTEST_BMEM volatile int result;

static void child_entry(void *p1, void *p2, void *p3)
{
	int sock = POINTER_TO_INT(p1);

	result = zsock_close(sock);
}

static void spawn_child(int sock)
{
	k_thread_create(&child_thread, child_stack,
			K_THREAD_STACK_SIZEOF(child_stack), child_entry,
			INT_TO_POINTER(sock), NULL, NULL, 0, K_USER,
			K_FOREVER);
}
#endif

ZTEST(net_socket_tcp, test_socket_permission)
{
#ifdef CONFIG_USERSPACE
	int sock;
	struct net_sockaddr_in saddr;
	struct net_context *ctx;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock, &saddr);

	ctx = zsock_get_context_object(sock);
	zassert_not_null(ctx, "zsock_get_context_object() failed");

	/* Spawn a child thread which doesn't inherit our permissions,
	 * it will try to perform a socket operation and fail due to lack
	 * of permissions on it.
	 */
	spawn_child(sock);
	k_thread_start(&child_thread);
	k_thread_join(&child_thread, K_FOREVER);

	zassert_not_equal(result, 0, "child succeeded with no permission");

	/* Now spawn the same child thread again, but this time we grant
	 * permission on the net_context before we start it, and the
	 * child should now succeed.
	 */
	spawn_child(sock);
	k_object_access_grant(ctx, &child_thread);
	k_thread_start(&child_thread);
	k_thread_join(&child_thread, K_FOREVER);

	zassert_equal(result, 0, "child failed with permissions");
#else
	ztest_test_skip();
#endif /* CONFIG_USERSPACE */
}

static void *setup(void)
{
#ifdef CONFIG_USERSPACE
	/* ztest thread inherit permissions from main */
	k_thread_access_grant(k_current_get(), &child_thread, child_stack);
#endif

	if (IS_ENABLED(CONFIG_NET_TC_THREAD_COOPERATIVE)) {
		k_thread_priority_set(k_current_get(),
				K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1));
	} else {
		k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	}

	return NULL;
}

struct close_data {
	struct k_work_delayable work;
	int fd;
};

static void close_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct close_data *data = CONTAINER_OF(dwork, struct close_data, work);

	zsock_close(data->fd);
}

ZTEST(net_socket_tcp, test_close_while_recv)
{
	/* Blocking recv() should return an error after close() is
	 * called from another thread.
	 */
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 c_saddr, s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	struct close_data close_work_data;
	char rx_buf[1];
	ssize_t ret;

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	/* Connect and accept that connection */
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	test_accept(s_sock, &new_sock, &addr, &addrlen);

	/* Schedule close() from workqueue */
	k_work_init_delayable(&close_work_data.work, close_work);
	close_work_data.fd = c_sock;
	k_work_schedule(&close_work_data.work, K_MSEC(10));

	/* Start blocking recv(), which should be unblocked by close() from
	 * another thread and return an error.
	 */
	ret = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "recv did not return error");
	zassert_equal(errno, EINTR, "Unexpected errno value: %d", errno);

	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_close_while_accept)
{
	/* Blocking accept() should return an error after close() is
	 * called from another thread.
	 */
	int s_sock;
	int new_sock;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 addr = { 0 };
	net_socklen_t addrlen = sizeof(addr);
	struct close_data close_work_data;

	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	/* Schedule close() from workqueue */
	k_work_init_delayable(&close_work_data.work, close_work);
	close_work_data.fd = s_sock;
	k_work_schedule(&close_work_data.work, K_MSEC(10));

	/* Start blocking accept(), which should be unblocked by close() from
	 * another thread and return an error.
	 */
	new_sock = zsock_accept(s_sock, (struct net_sockaddr *)&addr, &addrlen);
	zassert_equal(new_sock, -1, "accept did not return error");
	zassert_equal(errno, EINTR, "Unexpected errno value: %d", errno);

	test_context_cleanup();
}

#undef read
#define read(fd, buf, len) zsock_recv(fd, buf, len, 0)

#undef write
#define write(fd, buf, len) zsock_send(fd, buf, len, 0)

enum test_ioctl_fionread_sockid {
	CLIENT, SERVER, ACCEPT,
};

static void test_ioctl_fionread_setup(int af, int fd[3])
{
	net_socklen_t addrlen;
	net_socklen_t addrlen2;
	struct net_sockaddr_in6 addr;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;

	fd[0] = -1;
	fd[1] = -1;
	fd[2] = -1;

	switch (af) {
	case NET_AF_INET: {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &fd[CLIENT],
				    (struct net_sockaddr_in *)&c_saddr);
		prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &fd[ACCEPT],
				    (struct net_sockaddr_in *)&s_saddr);
		addrlen = sizeof(struct net_sockaddr_in);
	} break;

	case NET_AF_INET6: {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &fd[CLIENT], &c_saddr);
		prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &fd[ACCEPT], &s_saddr);
		addrlen = sizeof(struct net_sockaddr_in6);
	} break;

	default:
		zassert_true(false);
		return;
	}

	addrlen2 = addrlen;

	test_bind(fd[ACCEPT], (struct net_sockaddr *)&s_saddr, addrlen);
	test_listen(fd[ACCEPT]);

	test_connect(fd[CLIENT], (struct net_sockaddr *)&s_saddr, addrlen);
	test_accept(fd[ACCEPT], &fd[SERVER], (struct net_sockaddr *)&addr, &addrlen2);
}

/* note: this is duplicated from tests/net/socket/socketpair/src/fionread.c */
static void test_ioctl_fionread_common(int af)
{
	int avail;
	uint8_t bytes[2];
	/* server fd := 0, client fd := 1, accept fd := 2 */
	enum fde {
		SERVER,
		CLIENT,
		ACCEPT,
	};
	int fd[] = {-1, -1, -1};

	test_ioctl_fionread_setup(af, fd);

	/* both ends should have zero bytes available after being newly created */
	for (enum fde i = SERVER; i <= CLIENT; ++i) {
		avail = 42;
		zassert_ok(zsock_ioctl(fd[i], ZFD_IOCTL_FIONREAD, &avail));
		zassert_equal(0, avail, "exp: %d: act: %d", 0, avail);
	}

	/* write something to one end, check availability from the other end */
	for (enum fde i = SERVER; i <= CLIENT; ++i) {
		enum fde j = (i + 1) % (CLIENT + 1);

		zassert_equal(1, write(fd[i], "\x42", 1));
		zassert_equal(1, write(fd[i], "\x73", 1));
		k_msleep(100);
		zassert_ok(zsock_ioctl(fd[j], ZFD_IOCTL_FIONREAD, &avail));
		zassert_equal(ARRAY_SIZE(bytes), avail, "exp: %zd: act: %d", ARRAY_SIZE(bytes),
			      avail);
	}

	/* read the other end, ensure availability is zero again */
	for (enum fde i = SERVER; i <= CLIENT; ++i) {
		int ex = ARRAY_SIZE(bytes);
		int act = read(fd[i], bytes, ARRAY_SIZE(bytes));

		zassert_equal(ex, act, "read() failed: errno: %d exp: %d act: %d", errno, ex, act);
		zassert_ok(zsock_ioctl(fd[i], ZFD_IOCTL_FIONREAD, &avail));
		zassert_equal(0, avail, "exp: %d: act: %d", 0, avail);
	}

	zsock_close(fd[SERVER]);
	zsock_close(fd[CLIENT]);
	zsock_close(fd[ACCEPT]);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_ioctl_fionread_v4)
{
	test_ioctl_fionread_common(NET_AF_INET);
}
ZTEST(net_socket_tcp, test_ioctl_fionread_v6)
{
	test_ioctl_fionread_common(NET_AF_INET6);
}

/* A listening socket has connections to accept, not bytes to read */
ZTEST(net_socket_tcp, test_ioctl_fionread_listen)
{
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr_in addr;
	net_socklen_t addrlen = sizeof(addr);
	int avail = 42;
	int c_sock;
	int s_sock;
	int new_sock;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	/* Let the connection reach the accept queue */
	k_msleep(100);

	errno = 0;
	zexpect_equal(zsock_ioctl(s_sock, ZFD_IOCTL_FIONREAD, &avail), -1);
	zexpect_equal(errno, EINVAL, "unexpected errno %d", errno);
	zexpect_equal(avail, 42, "avail was written: %d", avail);

	test_accept(s_sock, &new_sock, (struct net_sockaddr *)&addr, &addrlen);

	test_close(new_sock);
	test_close(c_sock);
	test_close(s_sock);

	test_context_cleanup();
}

/* With TCP_QUICKACK off on the receiver, the ACK of data with PSH set is
 * delayed, and a reply sent within the delay carries it. The client's Nagle
 * algorithm makes this visible: it holds its second byte until the first one
 * is ACKed.
 */
static void test_tcp_quickack_common(int af)
{
	enum fde {
		SERVER,
		CLIENT,
		ACCEPT,
	};
	int fd[] = {-1, -1, -1};
	net_socklen_t optlen = sizeof(int);
	int optval = -1;
	int avail;
	char c;

	test_ioctl_fionread_setup(af, fd);

	zassert_ok(zsock_getsockopt(fd[SERVER], NET_IPPROTO_TCP, ZSOCK_TCP_QUICKACK, &optval,
				    &optlen));
	zassert_equal(optval, 1, "TCP_QUICKACK should be on by default");

	optval = 0;
	zassert_ok(zsock_setsockopt(fd[SERVER], NET_IPPROTO_TCP, ZSOCK_TCP_QUICKACK, &optval,
				    sizeof(optval)));
	optval = -1;
	zassert_ok(zsock_getsockopt(fd[SERVER], NET_IPPROTO_TCP, ZSOCK_TCP_QUICKACK, &optval,
				    &optlen));
	zassert_equal(optval, 0, "TCP_QUICKACK should be off");

	zassert_equal(1, zsock_send(fd[CLIENT], "a", 1, 0));
	zassert_equal(1, zsock_send(fd[CLIENT], "b", 1, 0));

	/* The ACK of "a" is delayed, so Nagle still holds "b" */
	k_msleep(CONFIG_NET_TCP_ACK_DELAY / 2);
	zassert_ok(zsock_ioctl(fd[SERVER], ZFD_IOCTL_FIONREAD, &avail));
	zassert_equal(1, avail, "exp: 1: act: %d", avail);

	/* The reply carries the ACK of "a", which releases "b" */
	zassert_equal(1, zsock_send(fd[SERVER], "r", 1, 0));
	k_msleep(CONFIG_NET_TCP_ACK_DELAY / 4);
	zassert_ok(zsock_ioctl(fd[SERVER], ZFD_IOCTL_FIONREAD, &avail));
	zassert_equal(2, avail, "exp: 2: act: %d", avail);
	zassert_equal(1, zsock_recv(fd[CLIENT], &c, 1, 0));
	zassert_equal('r', c);

	zsock_close(fd[SERVER]);
	zsock_close(fd[CLIENT]);
	zsock_close(fd[ACCEPT]);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_tcp_quickack_v4)
{
	test_tcp_quickack_common(NET_AF_INET);
}

ZTEST(net_socket_tcp, test_tcp_quickack_v6)
{
	test_tcp_quickack_common(NET_AF_INET6);
}

/* Turning TCP_QUICKACK on sends a pending delayed ACK at once, which releases
 * the byte held by the client's Nagle algorithm well before the delay ends.
 */
static void test_tcp_quickack_on_sends_ack_common(int af)
{
	enum fde {
		SERVER,
		CLIENT,
		ACCEPT,
	};
	int fd[] = {-1, -1, -1};
	int optval = 0;
	int avail;

	test_ioctl_fionread_setup(af, fd);

	zassert_ok(zsock_setsockopt(fd[SERVER], NET_IPPROTO_TCP, ZSOCK_TCP_QUICKACK, &optval,
				    sizeof(optval)));

	zassert_equal(1, zsock_send(fd[CLIENT], "a", 1, 0));
	zassert_equal(1, zsock_send(fd[CLIENT], "b", 1, 0));

	/* The ACK of "a" is delayed, so Nagle still holds "b" */
	k_msleep(CONFIG_NET_TCP_ACK_DELAY / 4);
	zassert_ok(zsock_ioctl(fd[SERVER], ZFD_IOCTL_FIONREAD, &avail));
	zassert_equal(1, avail, "exp: 1: act: %d", avail);

	/* Turning the option on ACKs "a" at once, which releases "b" */
	optval = 1;
	zassert_ok(zsock_setsockopt(fd[SERVER], NET_IPPROTO_TCP, ZSOCK_TCP_QUICKACK, &optval,
				    sizeof(optval)));
	k_msleep(CONFIG_NET_TCP_ACK_DELAY / 4);
	zassert_ok(zsock_ioctl(fd[SERVER], ZFD_IOCTL_FIONREAD, &avail));
	zassert_equal(2, avail, "exp: 2: act: %d", avail);

	zsock_close(fd[SERVER]);
	zsock_close(fd[CLIENT]);
	zsock_close(fd[ACCEPT]);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_tcp_quickack_on_sends_ack_v4)
{
	test_tcp_quickack_on_sends_ack_common(NET_AF_INET);
}

ZTEST(net_socket_tcp, test_tcp_quickack_on_sends_ack_v6)
{
	test_tcp_quickack_on_sends_ack_common(NET_AF_INET6);
}

/* A reply that carries a delayed ACK cancels it: no redundant ACK goes out
 * when the delay ends. Only IPv4 statistics are enabled in this test suite.
 */
ZTEST(net_socket_tcp, test_tcp_no_redundant_delayed_ack_v4)
{
	enum fde {
		SERVER,
		CLIENT,
		ACCEPT,
	};
	int fd[] = {-1, -1, -1};
	struct net_stats before;
	struct net_stats after;
	int optval = 0;
	char c;

	test_ioctl_fionread_setup(NET_AF_INET, fd);

	zassert_ok(zsock_setsockopt(fd[SERVER], NET_IPPROTO_TCP, ZSOCK_TCP_QUICKACK, &optval,
				    sizeof(optval)));

	/* The ACK of "a" is delayed, and the reply carries it */
	zassert_equal(1, zsock_send(fd[CLIENT], "a", 1, 0));
	k_msleep(CONFIG_NET_TCP_ACK_DELAY / 4);
	zassert_equal(1, zsock_recv(fd[SERVER], &c, 1, 0));
	zassert_equal(1, zsock_send(fd[SERVER], "r", 1, 0));

	/* Let the client ACK the reply, then count what is sent until well
	 * after the delayed ACK of "a" would have expired.
	 */
	k_msleep(CONFIG_NET_TCP_ACK_DELAY / 4);
	net_mgmt(NET_REQUEST_STATS_GET_ALL, NULL, &before, sizeof(before));
	k_msleep(CONFIG_NET_TCP_ACK_DELAY);
	net_mgmt(NET_REQUEST_STATS_GET_ALL, NULL, &after, sizeof(after));

	zassert_equal(before.ipv4.sent, after.ipv4.sent, "Redundant ACK sent (%u packets)",
		      after.ipv4.sent - before.ipv4.sent);

	zassert_equal(1, zsock_recv(fd[CLIENT], &c, 1, 0));
	zassert_equal('r', c);

	zsock_close(fd[SERVER]);
	zsock_close(fd[CLIENT]);
	zsock_close(fd[ACCEPT]);

	test_context_cleanup();
}

static void test_ioctl_fionwrite_wait_until_empty(int sock)
{
	int avail = -1;

	for (int i = 0; i < 300; ++i) {
		zassert_ok(zsock_ioctl(sock, ZFD_IOCTL_FIONWRITE, &avail));
		if (avail == 0) {
			return;
		}

		k_msleep(10);
	}

	zassert_equal(0, avail, "exp: %d: act: %d", 0, avail);
}

static void test_ioctl_fionwrite_common(int af)
{
	int avail = -1;
	int ret;
	int fd[] = {-1, -1, -1};

	test_ioctl_fionread_setup(af, fd);

	/* Send queue should be empty on a newly created socket */
	zassert_ok(zsock_ioctl(fd[CLIENT], ZFD_IOCTL_FIONWRITE, &avail));
	zassert_equal(0, avail, "exp: %d: act: %d", 0, avail);

	zassert_equal(loopback_set_packet_drop_ratio(1.0f), 0,
		      "cannot set packet loss");

	ret = zsock_send(fd[CLIENT], TEST_STR_SMALL, strlen(TEST_STR_SMALL),
			 ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "unexpected small send %d", ret);

	/* With all loopback packets dropped, sent bytes remain queued */
	avail = -1;
	zassert_ok(zsock_ioctl(fd[CLIENT], ZFD_IOCTL_FIONWRITE, &avail));
	zassert_equal(strlen(TEST_STR_SMALL), avail, "exp: %zd: act: %d",
		      strlen(TEST_STR_SMALL), avail);

	/* Once packets are delivered, FIONWRITE returns 0 again */
	restore_packet_loss_ratio();
	test_ioctl_fionwrite_wait_until_empty(fd[CLIENT]);

	test_close(fd[CLIENT]);
	test_close(fd[SERVER]);
	test_close(fd[ACCEPT]);
	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_ioctl_fionwrite_v4)
{
	test_ioctl_fionwrite_common(NET_AF_INET);
}

ZTEST(net_socket_tcp, test_ioctl_fionwrite_v6)
{
	test_ioctl_fionwrite_common(NET_AF_INET6);
}

/* Listening sockets must return EINVAL for FIONWRITE since they don't have a send queue */
ZTEST(net_socket_tcp, test_ioctl_fionwrite_listen)
{
	struct net_sockaddr_in addr;
	int avail = -1;
	int fd;
	int ret;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &fd, &addr);
	test_bind(fd, (struct net_sockaddr *)&addr, sizeof(addr));
	test_listen(fd);

	ret = zsock_ioctl(fd, ZFD_IOCTL_FIONWRITE, &avail);
	zassert_equal(ret, -1, "FIONWRITE unexpectedly succeeded");
	zassert_equal(errno, EINVAL, "unexpected errno %d", errno);

	test_close(fd);
	test_context_cleanup();
}

/* Connect to peer which is not listening the test port and
 * make sure select() returns proper error for the closed
 * connection.
 */
ZTEST(net_socket_tcp, test_connect_and_wait_for_v4_select)
{
	struct net_sockaddr_in addr = { 0 };
	struct net_in_addr v4addr;
	int fd, flags, ret, optval;
	net_socklen_t optlen = sizeof(optval);

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, 0);

	flags = zsock_fcntl(fd, ZVFS_F_GETFL, 0);
	zsock_fcntl(fd, ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK);

	zsock_inet_pton(NET_AF_INET, "127.0.0.1", (void *)&v4addr);

	addr.sin_family = NET_AF_INET;
	net_ipaddr_copy(&addr.sin_addr, &v4addr);

	/* There should be nobody serving this port */
	addr.sin_port = net_htons(8088);

	ret = zsock_connect(fd, (const struct net_sockaddr *)&addr, sizeof(addr));
	zassert_equal(ret, -1, "connect succeed, %d", errno);
	zassert_equal(errno, EINPROGRESS, "connect succeed, %d", errno);

	/* Wait for the connection (this should fail eventually) */
	while (1) {
		zsock_fd_set wfds;
		struct timeval tv = {
			.tv_sec = 1,
			.tv_usec = 0
		};

		ZSOCK_FD_ZERO(&wfds);
		ZSOCK_FD_SET(fd, &wfds);

		/* Check if the connection is there, this should timeout */
		ret = zsock_select(fd + 1,  NULL, &wfds, NULL, &tv);
		if (ret < 0) {
			break;
		}

		if (ret > 0) {
			if (ZSOCK_FD_ISSET(fd, &wfds)) {
				break;
			}
		}
	}

	zassert_true(ret > 0, "select failed, %d", errno);

	/* Get the reason for the connect */
	ret = zsock_getsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed, %d", errno);

	/* If SO_ERROR is 0, then it means that connect succeed. Any
	 * other value (errno) means that it failed.
	 */
	zassert_equal(optval, ECONNREFUSED, "unexpected connect status, %d", optval);

	ret = zsock_close(fd);
	zassert_equal(ret, 0, "close failed, %d", errno);
}

/* Connect to peer which is not listening the test port and
 * make sure poll() returns proper error for the closed
 * connection.
 */
void test_connect_and_wait_for_v4_poll_common(uint16_t events)
{
	struct net_sockaddr_in addr = { 0 };
	struct zsock_pollfd fds[1];
	struct net_in_addr v4addr;
	int fd, flags, ret, optval;
	bool closed = false;
	net_socklen_t optlen = sizeof(optval);
	int64_t start_time, time_diff;
	int timeout_ms = 1000;

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, 0);

	flags = zsock_fcntl(fd, ZVFS_F_GETFL, 0);
	zsock_fcntl(fd, ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK);

	zsock_inet_pton(NET_AF_INET, "127.0.0.1", (void *)&v4addr);

	addr.sin_family = NET_AF_INET;
	net_ipaddr_copy(&addr.sin_addr, &v4addr);

	/* There should be nobody serving this port */
	addr.sin_port = net_htons(8088);

	ret = zsock_connect(fd, (const struct net_sockaddr *)&addr, sizeof(addr));
	zassert_equal(ret, -1, "connect succeed, %d", errno);
	zassert_equal(errno, EINPROGRESS, "connect succeed, %d", errno);

	/* Wait for the connection (this should fail eventually) */
	while (1) {
		memset(fds, 0, sizeof(fds));
		fds[0].fd = fd;
		fds[0].events = events;

		/* Peer should reject the connection with RST as port is closed.
		 * Connection error should be notified as soon as it happens,
		 * not after a timeout. Otherwise, blocking poll() would never
		 * recover.
		 */
		start_time = k_uptime_get();

		ret = zsock_poll(fds, 1, timeout_ms);
		if (ret < 0) {
			break;
		}

		time_diff = k_uptime_get() - start_time;

		zassert(time_diff < timeout_ms, "poll() should quit before a timeout");

		if (fds[0].revents > 0) {
			if (fds[0].revents & ZSOCK_POLLERR) {
				closed = true;
				break;
			}
		}
	}

	zassert_true(closed, "poll failed, %d", errno);

	/* Get the reason for the connect */
	ret = zsock_getsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed, %d", errno);

	/* If SO_ERROR is 0, then it means that connect succeed. Any
	 * other value (errno) means that it failed.
	 */
	zassert_equal(optval, ECONNREFUSED, "unexpected connect status, %d", optval);

	ret = zsock_close(fd);
	zassert_equal(ret, 0, "close failed, %d", errno);
}

ZTEST(net_socket_tcp, test_connect_and_wait_for_v4_poll_pollout)
{
	test_connect_and_wait_for_v4_poll_common(ZSOCK_POLLOUT);
}

ZTEST(net_socket_tcp, test_connect_and_wait_for_v4_poll_pollin)
{
	test_connect_and_wait_for_v4_poll_common(ZSOCK_POLLIN);
}

ZTEST(net_socket_tcp, test_so_keepalive_opt)
{
	struct net_sockaddr_in bind_addr4;
	int sock, ret;
	int optval;
	net_socklen_t optlen = sizeof(optval);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock, &bind_addr4);

	/* Keep-alive should be disabled by default. */
	ret = zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_KEEPALIVE, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, 0, "getsockopt got invalid value");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	/* Enable keep-alive. */
	optval = 1;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_KEEPALIVE,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	ret = zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_KEEPALIVE, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, 1, "getsockopt got invalid value");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	/* Check keep-alive parameters defaults. */
	ret = zsock_getsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPIDLE, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, CONFIG_NET_TCP_KEEPIDLE_DEFAULT,
		      "getsockopt got invalid value");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	ret = zsock_getsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPINTVL, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, CONFIG_NET_TCP_KEEPINTVL_DEFAULT,
		      "getsockopt got invalid value");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	ret = zsock_getsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPCNT, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, CONFIG_NET_TCP_KEEPCNT_DEFAULT,
		      "getsockopt got invalid value");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	/* Check keep-alive parameters update. */
	optval = 123;
	ret = zsock_setsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPIDLE,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	optval = 10;
	ret = zsock_setsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPINTVL,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	optval = 2;
	ret = zsock_setsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPCNT,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	ret = zsock_getsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPIDLE, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, 123, "getsockopt got invalid value");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	ret = zsock_getsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPINTVL, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, 10, "getsockopt got invalid value");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	ret = zsock_getsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPCNT, &optval, &optlen);
	zassert_equal(ret, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, 2, "getsockopt got invalid value");
	zassert_equal(optlen, sizeof(optval), "getsockopt got invalid size");

	test_close(sock);

	test_context_cleanup();
}

static void test_prepare_keepalive_socks(int *c_sock, int *s_sock, int *new_sock)
{
	struct net_sockaddr_in c_saddr, s_saddr;
	int optval;
	int ret;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, s_sock, &s_saddr);

	/* Enable keep-alive on both ends and set timeouts/retries to minimum */
	optval = 1;
	ret = zsock_setsockopt(*c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_KEEPALIVE,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);
	ret = zsock_setsockopt(*s_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_KEEPALIVE,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	optval = 1;
	ret = zsock_setsockopt(*c_sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPIDLE,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);
	ret = zsock_setsockopt(*s_sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPIDLE,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	optval = 1;
	ret = zsock_setsockopt(*c_sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPINTVL,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);
	ret = zsock_setsockopt(*s_sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPINTVL,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	optval = 1;
	ret = zsock_setsockopt(*c_sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPCNT,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);
	ret = zsock_setsockopt(*s_sock, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPCNT,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	/* Establish connection */
	test_bind(*s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(*s_sock);
	test_connect(*c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_accept(*s_sock, new_sock, NULL, NULL);
}

ZTEST(net_socket_tcp, test_keepalive)
{
	int c_sock, s_sock, new_sock;
	struct timeval optval = {
		.tv_sec = 2,
		.tv_usec = 500000,
	};
	uint8_t rx_buf;
	int ret;

	test_prepare_keepalive_socks(&c_sock, &s_sock, &new_sock);

	ret = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			       sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	/* recv() should fail, but due to receive timeout (no data), not
	 * connection timeout (keepalive).
	 */
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, EAGAIN, "wrong errno value, %d", errno);

	test_close(c_sock);
	test_close(new_sock);
	test_close(s_sock);

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_keepalive_timeout)
{
	int c_sock, s_sock, new_sock;
	uint8_t rx_buf;
	int ret;

	test_prepare_keepalive_socks(&c_sock, &s_sock, &new_sock);

	/* Kill communication - expect that connection will be closed after
	 * a timeout period.
	 */
	loopback_set_packet_drop_ratio(1.0f);

	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, ETIMEDOUT, "wrong errno value, %d", errno);

	/* Same on the other end. */
	ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, ETIMEDOUT, "wrong errno value, %d", errno);

	test_close(c_sock);
	test_close(new_sock);
	test_close(s_sock);

	loopback_set_packet_drop_ratio(0.0f);
	test_context_cleanup();
}

#define TEST_BACKLOG_MAX 3

static void test_prepare_backlog_server_sock(int family, int *s_sock,
					     struct net_sockaddr *s_addr,
					     net_socklen_t *addrlen)
{
	if (family == NET_AF_INET) {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, s_sock,
				    (struct net_sockaddr_in *)s_addr);
		*addrlen = sizeof(struct net_sockaddr_in);
	} else {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, s_sock,
				    (struct net_sockaddr_in6 *)s_addr);
		*addrlen = sizeof(struct net_sockaddr_in6);
	}

	test_bind(*s_sock, s_addr, *addrlen);
}

static void test_backlog_connect_ok(int *c_sock, struct net_sockaddr *s_addr,
				    net_socklen_t addrlen)
{
	struct net_sockaddr c_addr;
	int sock;
	int ret;

	if (s_addr->sa_family == NET_AF_INET) {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock,
				    (struct net_sockaddr_in *)&c_addr);
	} else {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &sock,
				    (struct net_sockaddr_in6 *)&c_addr);
	}

	ret = zsock_connect(sock, s_addr, addrlen);
	zassert_ok(ret, "connect failed with error %d", errno);

	if (IS_ENABLED(CONFIG_NET_TC_THREAD_PREEMPTIVE)) {
		/* Let the connection proceed */
		k_msleep(THREAD_SLEEP);
	}

	*c_sock = sock;
}

static void test_backlog_connect_fail(struct net_sockaddr *s_addr, net_socklen_t addrlen)
{
	struct net_sockaddr c_addr;
	int sock;
	int ret;

	if (s_addr->sa_family == NET_AF_INET) {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock,
				    (struct net_sockaddr_in *)&c_addr);
	} else {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &sock,
				    (struct net_sockaddr_in6 *)&c_addr);
	}

	ret = zsock_connect(sock, s_addr, addrlen);
	zassert_equal(ret, -1, "connect should have failed");
	zassert_equal(errno, ETIMEDOUT, "wrong errno, %d", errno);

	test_close(sock);
}

static void test_common_listen_backlog(int family, int backlog)
{
	const int expect_conns = backlog <= 0 ? 1 : backlog;
	int client_socks[TEST_BACKLOG_MAX];
	struct net_sockaddr s_addr;
	net_socklen_t addrlen;
	int s_sock, c_sock, accept_sock;
	int ret;

	test_prepare_backlog_server_sock(family, &s_sock, &s_addr, &addrlen);

	ret = zsock_listen(s_sock, backlog);
	zassert_ok(ret, "listen failed with error %d", errno);

	/* Fill up the server backlog. */
	for (int i = 0; i < expect_conns; i++) {
		test_backlog_connect_ok(&client_socks[i], &s_addr, addrlen);
	}

	/* Backlog full, consecutive attempt should fail. */
	test_backlog_connect_fail(&s_addr, addrlen);

	/* Accept one connection. */
	accept_sock = zsock_accept(s_sock, NULL, NULL);
	zassert_true(accept_sock >= 0, "accept failed");

	/* Server should now allow one more connection. */
	test_backlog_connect_ok(&c_sock, &s_addr, addrlen);
	test_backlog_connect_fail(&s_addr, addrlen);

	/* Cleanup */
	test_close(accept_sock);
	test_close(s_sock);
	test_close(c_sock);

	for (int i = 0; i < expect_conns; i++) {
		test_close(client_socks[i]);
	}

	test_context_cleanup();
}

ZTEST(net_socket_tcp, test_v4_listen_backlog)
{
	test_common_listen_backlog(NET_AF_INET, 0);
	test_common_listen_backlog(NET_AF_INET, 1);
	test_common_listen_backlog(NET_AF_INET, TEST_BACKLOG_MAX);
}

ZTEST(net_socket_tcp, test_v6_listen_backlog)
{
	test_common_listen_backlog(NET_AF_INET6, 0);
	test_common_listen_backlog(NET_AF_INET6, 1);
	test_common_listen_backlog(NET_AF_INET6, TEST_BACKLOG_MAX);
}

enum {
	SEND_DATA_USING_SEND_ALL = 1,
	SEND_DATA_USING_SENDMSG_ALL,
};

#define SENDALL_MAX_BUF_LEN 2048
#define SENDALL_STACK_SIZE (2048 + CONFIG_TEST_EXTRA_STACK_SIZE)

struct send_all_ctx {
	int sock;
	int method;
	char *buf;
	size_t len;
	int ret;
	size_t sent_len;
};

static void send_all_thread(void *p1, void *p2, void *p3)
{
	struct send_all_ctx *ctx = p1;
	struct net_iovec io_vector;
	struct net_msghdr msg;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (ctx->method == SEND_DATA_USING_SEND_ALL) {
		ctx->ret = zsock_send_all(ctx->sock, ctx->buf, ctx->len, 0, K_MSEC(1000),
					  &ctx->sent_len);
		return;
	}

	io_vector.iov_base = ctx->buf;
	io_vector.iov_len = ctx->len;

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &io_vector;
	msg.msg_iovlen = 1;

	ctx->ret = zsock_sendmsg_all(ctx->sock, &msg, 0, K_MSEC(1000), &ctx->sent_len);
}

static void test_zsock_send_all_data(int method)
{
	static K_THREAD_STACK_DEFINE(send_stack, SENDALL_STACK_SIZE);
	static struct k_thread send_thread;
	int c_sock;
	int s_sock;
	int new_sock;
	struct net_sockaddr_in c_saddr;
	struct net_sockaddr_in s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	static char send_buf[SENDALL_MAX_BUF_LEN];
	static char recv_buf[SENDALL_MAX_BUF_LEN];
	struct net_iovec io_vector;
	struct net_msghdr msg;
	struct send_all_ctx ctx = { 0 };
	struct zsock_timeval tv = { .tv_sec = 2 };
	size_t received = 0;
	ssize_t recved;
	int i;

	zassert_true((method == SEND_DATA_USING_SEND_ALL) ||
		     (method == SEND_DATA_USING_SENDMSG_ALL), "invalid send method");

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	/* Set a receive buffer smaller than the data so that the sender has
	 * to wait for the receiver to open the window.
	 */
	zsock_setsockopt(s_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF,
			 &(int){ SENDALL_MAX_BUF_LEN / 2 }, sizeof(int));

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	for (i = 0; i < sizeof(send_buf); i++) {
		send_buf[i] = TEST_STR_LONG[i % (sizeof(TEST_STR_LONG) - 1)];
	}

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "wrong addrlen");

	/* Ends the read loop below if the sender fails */
	zassert_equal(zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv,
				       sizeof(tv)),
		      0, "setsockopt failed (%d)", errno);

	/* The data does not fit in the receive window, so send it from another
	 * thread while this one reads it.
	 */
	ctx.sock = c_sock;
	ctx.method = method;
	ctx.buf = send_buf;
	ctx.len = sizeof(send_buf);

	(void)k_thread_create(&send_thread, send_stack, K_THREAD_STACK_SIZEOF(send_stack),
			      send_all_thread, &ctx, NULL, NULL,
			      k_thread_priority_get(k_current_get()), 0, K_NO_WAIT);

	/* A read can return less than asked for, so read until all data has
	 * arrived.
	 */
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &io_vector;
	msg.msg_iovlen = 1;

	while (received < sizeof(recv_buf)) {
		io_vector.iov_base = recv_buf + received;
		io_vector.iov_len = sizeof(recv_buf) - received;

		recved = zsock_recvmsg(new_sock, &msg, 0);
		if (recved <= 0) {
			break;
		}

		received += recved;
	}

	/* The sender uses ctx, which is on this stack, and the next call
	 * reuses send_thread, so stop the sender before failing.
	 */
	if (k_thread_join(&send_thread, K_SECONDS(2)) != 0) {
		k_thread_abort(&send_thread);
		zassert_unreachable("send thread did not finish");
	}

	zassert_equal(ctx.ret, 0, "send_all failed (%d)", ctx.ret);
	zassert_equal(ctx.sent_len, sizeof(send_buf), "invalid length sent");

	zassert_equal(received, sizeof(recv_buf), "invalid length received");
	zassert_mem_equal(recv_buf, send_buf, sizeof(recv_buf), "invalid data received");

	test_close(new_sock);
	test_close(s_sock);
	test_close(c_sock);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tcp, test_zsock_send_all_data)
{
	test_zsock_send_all_data(SEND_DATA_USING_SEND_ALL);
}

ZTEST(net_socket_tcp, test_zsock_sendmsg_all_data)
{
	test_zsock_send_all_data(SEND_DATA_USING_SENDMSG_ALL);
}

ZTEST(net_socket_tcp, test_zsock_sendmsg_all_failure)
{
	int sock, ret;
	size_t sent_len = 1; /* set to non-zero value to verify it is reset */
	struct net_sockaddr_in addr;
	struct net_msghdr msg = { 0 };

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock,
			    (struct net_sockaddr_in *)&addr);

	ret = zsock_sendmsg_all(sock, &msg, 0, K_FOREVER, &sent_len);
	zassert_equal(sent_len, 0, "sendmsg_all should not have sent data");
	zassert_equal(ret, -EOPNOTSUPP, "sendmsg_all should have failed, ret %d", ret);
	test_close(sock);
}

ZTEST(net_socket_tcp, test_zsock_send_all_failure)
{
	int sock, ret;
	size_t sent_len = 1; /* set to non-zero value to verify it is reset */
	struct net_sockaddr_in addr;
	const char *buf = TEST_STR_SMALL;

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock,
			    (struct net_sockaddr_in *)&addr);

	ret = zsock_send_all(sock, buf, strlen(buf), 0, K_FOREVER, &sent_len);
	zassert_equal(sent_len, 0, "send_all should not have sent data");
	zassert_equal(ret, -EOPNOTSUPP, "send_all should have failed, ret %d", ret);
	test_close(sock);
}

#define CLOSE_ACCEPTORS 2

static K_THREAD_STACK_ARRAY_DEFINE(close_acceptor_stack, CLOSE_ACCEPTORS, 2048);
static struct k_thread close_acceptor_thread[CLOSE_ACCEPTORS];
static bool close_acceptor_created[CLOSE_ACCEPTORS];
static K_SEM_DEFINE(close_acceptor_started, 0, CLOSE_ACCEPTORS);
static volatile bool close_acceptor_done[CLOSE_ACCEPTORS];
static volatile int close_acceptor_ret[CLOSE_ACCEPTORS];
static volatile int close_acceptor_errno[CLOSE_ACCEPTORS];

static void close_acceptor(void *p1, void *p2, void *p3)
{
	int i = POINTER_TO_INT(p2);

	ARG_UNUSED(p3);

	k_sem_give(&close_acceptor_started);
	close_acceptor_ret[i] = zsock_accept(POINTER_TO_INT(p1), NULL, NULL);
	close_acceptor_errno[i] = errno;
	close_acceptor_done[i] = true;
}

static void start_close_acceptor(int i, int sock)
{
	char state[32];

	close_acceptor_done[i] = false;
	close_acceptor_created[i] = true;
	(void)k_thread_create(&close_acceptor_thread[i], close_acceptor_stack[i],
			      K_THREAD_STACK_SIZEOF(close_acceptor_stack[i]), close_acceptor,
			      INT_TO_POINTER(sock), INT_TO_POINTER(i), NULL, K_PRIO_PREEMPT(9), 0,
			      K_NO_WAIT);
	zassert_ok(k_sem_take(&close_acceptor_started, K_NO_WAIT), "acceptor %d did not start", i);
	zassert_not_null(strstr(k_thread_state_str(&close_acceptor_thread[i], state,
						   sizeof(state)),
				"pending"),
			 "acceptor %d is not blocked in accept(): %s", i, state);
}

static void join_close_acceptor(int i)
{
	zassert_ok(k_thread_join(&close_acceptor_thread[i], K_SECONDS(1)),
		   "acceptor %d did not return", i);
	close_acceptor_created[i] = false;
	zassert_equal(close_acceptor_ret[i], -1, "accept() on a closed socket returned %d",
		      close_acceptor_ret[i]);
	zassert_equal(close_acceptor_errno[i], EINTR, "wrong errno %d", close_acceptor_errno[i]);
}

ZTEST(net_socket_tcp, test_close_wakes_all_acceptors)
{
	int prio = k_thread_priority_get(k_current_get());
	struct net_sockaddr_in addr;
	int sock;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock, &addr);
	test_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr));
	test_listen(sock);

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	for (int i = 0; i < CLOSE_ACCEPTORS; i++) {
		start_close_acceptor(i, sock);
	}

	k_thread_priority_set(k_current_get(), prio);
	test_close(sock);

	for (int i = 0; i < CLOSE_ACCEPTORS; i++) {
		join_close_acceptor(i);
	}
}

ZTEST(net_socket_tcp, test_close_during_accept_then_reuse)
{
	int prio = k_thread_priority_get(k_current_get());
	struct net_sockaddr_in addr_a, addr_b, addr_c;
	int sock_a, sock_b, sock_c, new_sock;
	void *ctx_a, *ctx_b;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_a, &addr_a);
	test_bind(sock_a, (struct net_sockaddr *)&addr_a, sizeof(addr_a));
	test_listen(sock_a);
	ctx_a = zvfs_get_fd_obj(sock_a, NULL, 0);
	zassert_not_null(ctx_a, "no context for socket A");

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	start_close_acceptor(0, sock_a);

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	test_close(sock_a);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_b, &addr_b);
	ctx_b = zvfs_get_fd_obj(sock_b, NULL, 0);
	test_bind(sock_b, (struct net_sockaddr *)&addr_b, sizeof(addr_b));
	test_listen(sock_b);
	zassert_false(close_acceptor_done[0], "acceptor ran between close() and listen()");
	zassert_not_equal(ctx_b, ctx_a,
			  "socket B got context %p, which the acceptor still waits on", ctx_b);

	k_thread_priority_set(k_current_get(), prio);
	join_close_acceptor(0);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock_c, &addr_c);
	test_connect(sock_c, (struct net_sockaddr *)&addr_b, sizeof(addr_b));
	test_accept(sock_b, &new_sock, NULL, NULL);

	test_close(sock_c);
	test_close(new_sock);
	test_close(sock_b);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

static K_THREAD_STACK_DEFINE(close_peeker_stack, 2048);
static struct k_thread close_peeker_thread;
static bool close_peeker_created;
static volatile bool close_peeker_done;
static volatile ssize_t close_peeker_ret;

static void close_peeker(void *p1, void *p2, void *p3)
{
	static char buf[2 * sizeof(TEST_STR_SMALL)];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	close_peeker_ret = zsock_recv(POINTER_TO_INT(p1), buf, sizeof(buf),
				      ZSOCK_MSG_PEEK | ZSOCK_MSG_WAITALL);
	close_peeker_done = true;
}

ZTEST(net_socket_tcp, test_close_during_peek_waitall_then_reuse)
{
	int prio = k_thread_priority_get(k_current_get());
	struct net_linger linger = {.l_onoff = 1, .l_linger = 0};
	struct net_sockaddr_in addr_s, addr_c;
	int sock_s, sock_c, sock_a, sock_b;
	char state[32];
	void *ctx_a, *ctx_b;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_s, &addr_s);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock_c, &addr_c);
	test_bind(sock_s, (struct net_sockaddr *)&addr_s, sizeof(addr_s));
	test_listen(sock_s);
	test_connect(sock_c, (struct net_sockaddr *)&addr_s, sizeof(addr_s));
	test_accept(sock_s, &sock_a, NULL, NULL);
	zassert_ok(zsock_setsockopt(sock_a, ZSOCK_SOL_SOCKET, ZSOCK_SO_LINGER, &linger,
				    sizeof(linger)), "setsockopt failed (%d)", errno);
	test_send(sock_c, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	k_msleep(50);
	ctx_a = zvfs_get_fd_obj(sock_a, NULL, 0);
	zassert_not_null(ctx_a, "no context for socket A");

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	close_peeker_done = false;
	close_peeker_created = true;
	(void)k_thread_create(&close_peeker_thread, close_peeker_stack,
			      K_THREAD_STACK_SIZEOF(close_peeker_stack), close_peeker,
			      INT_TO_POINTER(sock_a), NULL, NULL, K_PRIO_PREEMPT(9), 0, K_NO_WAIT);
	zassert_not_null(strstr(k_thread_state_str(&close_peeker_thread, state, sizeof(state)),
				"pending"),
			 "reader is not blocked in recv(): %s", state);

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	test_close(sock_a);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock_b, &addr_c);
	ctx_b = zvfs_get_fd_obj(sock_b, NULL, 0);
	zassert_false(close_peeker_done, "reader ran between close() and socket()");
	zassert_not_equal(ctx_b, ctx_a,
			  "socket B got context %p, which the reader still waits on", ctx_b);

	k_thread_priority_set(k_current_get(), prio);
	zassert_ok(k_thread_join(&close_peeker_thread, K_SECONDS(1)), "reader did not return");
	close_peeker_created = false;
	zassert_equal(close_peeker_ret, strlen(TEST_STR_SMALL), "recv() returned %zd",
		      close_peeker_ret);

	test_close(sock_b);
	test_close(sock_c);
	test_close(sock_s);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

static void test_close_frees_port_during_recv(bool peer_reset)
{
	int prio = k_thread_priority_get(k_current_get());
	struct net_linger linger = {.l_onoff = 1, .l_linger = 0};
	struct net_sockaddr_in addr_s, addr_c, addr_b;
	int sock_s, sock_c, sock_a, sock_b;
	char state[32];
	int ret, err;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_s, &addr_s);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, CLIENT_PORT, &sock_c, &addr_c);
	test_bind(sock_s, (struct net_sockaddr *)&addr_s, sizeof(addr_s));
	test_listen(sock_s);
	test_bind(sock_c, (struct net_sockaddr *)&addr_c, sizeof(addr_c));
	test_connect(sock_c, (struct net_sockaddr *)&addr_s, sizeof(addr_s));
	test_accept(sock_s, &sock_a, NULL, NULL);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, CLIENT_PORT, &sock_b, &addr_b);
	zassert_ok(zsock_setsockopt(peer_reset ? sock_a : sock_c, ZSOCK_SOL_SOCKET,
				    ZSOCK_SO_LINGER, &linger, sizeof(linger)),
		   "setsockopt failed (%d)", errno);

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	close_peeker_done = false;
	close_peeker_created = true;
	(void)k_thread_create(&close_peeker_thread, close_peeker_stack,
			      K_THREAD_STACK_SIZEOF(close_peeker_stack), close_peeker,
			      INT_TO_POINTER(sock_c), NULL, NULL, K_PRIO_PREEMPT(9), 0, K_NO_WAIT);
	zassert_not_null(strstr(k_thread_state_str(&close_peeker_thread, state, sizeof(state)),
				"pending"),
			 "reader is not blocked in recv(): %s", state);

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	if (peer_reset) {
		test_close(sock_a);
	}
	test_close(sock_c);

	ret = zsock_bind(sock_b, (struct net_sockaddr *)&addr_b, sizeof(addr_b));
	err = errno;
	zassert_false(close_peeker_done, "reader ran between close() and bind()");

	k_thread_priority_set(k_current_get(), prio);
	zassert_ok(k_thread_join(&close_peeker_thread, K_SECONDS(1)), "reader did not return");
	close_peeker_created = false;
	zassert_ok(ret, "the port of the closed socket is still in use (%d)", err);

	test_close(sock_b);
	if (!peer_reset) {
		test_close(sock_a);
	}
	test_close(sock_s);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tcp, test_close_frees_port_during_recv)
{
	test_close_frees_port_during_recv(false);
}

ZTEST(net_socket_tcp, test_close_frees_port_during_recv_after_reset)
{
	test_close_frees_port_during_recv(true);
}

ZTEST(net_socket_tcp, test_iface_down_keeps_port)
{
	struct net_if *iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	struct net_sockaddr_in addr_a, addr_b;
	int sock_a, sock_b;
	int optval = 1;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_a, &addr_a);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_b, &addr_b);
	test_bind(sock_a, (struct net_sockaddr *)&addr_a, sizeof(addr_a));

	zassert_ok(net_if_down(iface));
	k_msleep(50);
	zassert_ok(net_if_up(iface));

	zassert_equal(zsock_bind(sock_b, (struct net_sockaddr *)&addr_b, sizeof(addr_b)), -1,
		      "bound to the port of an open socket");
	zassert_equal(errno, EADDRINUSE, "wrong errno %d", errno);

	zassert_ok(zsock_setsockopt(sock_b, ZSOCK_SOL_SOCKET, ZSOCK_SO_REUSEADDR, &optval,
				    sizeof(optval)), "setsockopt failed (%d)", errno);
	zassert_equal(zsock_bind(sock_b, (struct net_sockaddr *)&addr_b, sizeof(addr_b)), -1,
		      "bound to the port of an open socket with SO_REUSEADDR");
	zassert_equal(errno, EADDRINUSE, "wrong errno %d", errno);

	test_close(sock_b);
	test_close(sock_a);
}

ZTEST(net_socket_tcp, test_listen_after_listener_closed)
{
	int prio = k_thread_priority_get(k_current_get());
	struct net_sockaddr_in addr;
	int sock_a, sock_b;
	int ret = -1;
	int err;

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_a, &addr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_b, &addr);
	test_bind(sock_a, (struct net_sockaddr *)&addr, sizeof(addr));
	test_listen(sock_a);

	k_thread_priority_set(k_current_get(), K_PRIO_COOP(0));
	test_close(sock_a);
	for (int i = 0; i < 10 && ret != 0; i++) {
		ret = zsock_bind(sock_b, (struct net_sockaddr *)&addr, sizeof(addr));
		if (ret != 0) {
			k_msleep(THREAD_SLEEP);
		}
	}
	zassert_ok(ret, "bind() failed (%d)", errno);
	ret = zsock_listen(sock_b, 1);
	err = errno;
	k_thread_priority_set(k_current_get(), prio);

	zassert_ok(ret, "listen() failed on a port that bind() took (%d)", err);
	test_close(sock_b);
}

ZTEST(net_socket_tcp, test_close_frees_port_after_iface_down)
{
	struct net_if *iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	int prio = k_thread_priority_get(k_current_get());
	struct net_sockaddr_in addr;
	int sock_a, sock_b;
	int ret, err;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_a, &addr);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_b, &addr);
	test_bind(sock_a, (struct net_sockaddr *)&addr, sizeof(addr));

	zassert_ok(net_if_down(iface));
	k_msleep(THREAD_SLEEP);
	zassert_ok(net_if_up(iface));

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	start_close_acceptor(0, sock_a);

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	test_close(sock_a);
	ret = zsock_bind(sock_b, (struct net_sockaddr *)&addr, sizeof(addr));
	err = errno;
	zassert_false(close_acceptor_done[0], "acceptor ran between close() and bind()");

	k_thread_priority_set(k_current_get(), prio);
	join_close_acceptor(0);
	zassert_ok(ret, "the port of the closed socket is still in use (%d)", err);
	test_close(sock_b);
}

ZTEST(net_socket_tcp, test_reset_during_shutdown)
{
	struct net_linger linger = {.l_onoff = 1, .l_linger = 0};
	struct net_sockaddr_in addr_s, addr_c;
	const struct fd_op_vtable *vtable;
	int sock_s, sock_c, sock_a;
	struct k_mutex *lock;
	int error = 0;
	net_socklen_t len = sizeof(error);

	prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_s, &addr_s);
	prepare_sock_tcp_v4(MY_IPV4_ADDR, ANY_PORT, &sock_c, &addr_c);
	test_bind(sock_s, (struct net_sockaddr *)&addr_s, sizeof(addr_s));
	test_listen(sock_s);
	test_connect(sock_c, (struct net_sockaddr *)&addr_s, sizeof(addr_s));
	test_accept(sock_s, &sock_a, NULL, NULL);
	zassert_ok(zsock_setsockopt(sock_a, ZSOCK_SOL_SOCKET, ZSOCK_SO_LINGER, &linger,
				    sizeof(linger)), "setsockopt failed (%d)", errno);

	zassert_not_null(zvfs_get_fd_obj_and_vtable(sock_c, &vtable, &lock));
	zassert_ok(k_mutex_lock(lock, K_FOREVER));
	test_close(sock_a);
	k_msleep(THREAD_SLEEP);
	test_shutdown(sock_c, ZSOCK_SHUT_RD);
	zassert_ok(k_mutex_unlock(lock));
	k_msleep(THREAD_SLEEP);

	zassert_ok(zsock_getsockopt(sock_c, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &error, &len));
	zassert_equal(error, ECONNRESET, "SO_ERROR is %d", error);

	test_close(sock_c);
	test_close(sock_s);
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

static void after(void *arg)
{
	ARG_UNUSED(arg);

	restore_packet_loss_ratio();

	for (int i = 0; i < ZVFS_OPEN_SIZE; ++i) {
		(void)zsock_close(i);
	}

	for (int i = 0; i < CLOSE_ACCEPTORS; i++) {
		if (close_acceptor_created[i]) {
			if (k_thread_join(&close_acceptor_thread[i], K_SECONDS(1)) != 0) {
				k_thread_abort(&close_acceptor_thread[i]);
			}
			close_acceptor_created[i] = false;
		}
	}
	k_sem_reset(&close_acceptor_started);

	if (close_peeker_created) {
		k_thread_abort(&close_peeker_thread);
		close_peeker_created = false;
	}
}

ZTEST_SUITE(net_socket_tcp, NULL, setup, NULL, after, NULL);
