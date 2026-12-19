/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#define STACK_SIZE 4096

K_THREAD_STACK_DEFINE(closed_poll_stack, STACK_SIZE);
K_THREAD_STACK_DEFINE(other_poll_stack, STACK_SIZE);

static struct k_thread closed_poll_thread;
static struct k_thread other_poll_thread;

static int udp_socket(void)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};
	int sock;

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket() failed (%d)", errno);
	zassert_ok(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)));

	return sock;
}

static void poll_in(void *p1, void *p2, void *p3)
{
	struct zsock_pollfd pfd = {
		.fd = POINTER_TO_INT(p1),
		.events = ZSOCK_POLLIN,
	};

	ARG_UNUSED(p3);

	(void)zsock_poll(&pfd, 1, POINTER_TO_INT(p2));
}

/*
 * Replace a socket while another thread polls it, as the DNS resolver does
 * with CONFIG_DNS_RESOLVER_RANDOMIZE_SOURCE_PORT. The replacement gets the
 * same descriptor numbers and, from the host allocator, the same memory as the
 * closed socket. A second poll finishing first must not touch the closed
 * socket's poll registration through that memory, and the first poll must
 * still return cleanly.
 */
ZTEST(nsos, test_close_while_polled)
{
	int closed, other, replacement;

	closed = udp_socket();
	other = udp_socket();

	/* The poll on the socket to be closed is registered first */
	k_thread_create(&closed_poll_thread, closed_poll_stack, STACK_SIZE, poll_in,
			INT_TO_POINTER(closed), INT_TO_POINTER(-1), NULL,
			K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	k_sleep(K_MSEC(10));
	k_thread_create(&other_poll_thread, other_poll_stack, STACK_SIZE, poll_in,
			INT_TO_POINTER(other), INT_TO_POINTER(50), NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_sleep(K_MSEC(10));

	/*
	 * Let the other poll time out before either poller runs, so that the
	 * higher priority other poller completes its poll first.
	 */
	k_sched_lock();
	zassert_ok(zsock_close(closed));
	replacement = udp_socket();
	k_busy_wait(100 * USEC_PER_MSEC);
	k_sched_unlock();

	zassert_ok(k_thread_join(&other_poll_thread, K_SECONDS(1)));
	zassert_ok(k_thread_join(&closed_poll_thread, K_SECONDS(1)));

	zassert_ok(zsock_close(replacement));
	zassert_ok(zsock_close(other));
}

static void socket_address(int sock, struct net_sockaddr_in *addr)
{
	net_socklen_t len = sizeof(*addr);

	zassert_ok(zsock_getsockname(sock, (struct net_sockaddr *)addr, &len));
	zassert_equal(len, sizeof(*addr));
}

/* A connected TCP pair over the loopback interface, plus its listener. */
static void tcp_pair(int *listener, int *client, int *server)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};

	*listener = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(*listener >= 0, "socket() failed (%d)", errno);
	zassert_ok(zsock_bind(*listener, (struct net_sockaddr *)&addr, sizeof(addr)));
	zassert_ok(zsock_listen(*listener, 1));
	socket_address(*listener, &addr);

	*client = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(*client >= 0, "socket() failed (%d)", errno);
	zassert_ok(zsock_connect(*client, (struct net_sockaddr *)&addr, sizeof(addr)));
	*server = zsock_accept(*listener, NULL, NULL);
	zassert_true(*server >= 0, "accept() failed (%d)", errno);
}

/* recvmsg() gathers into several buffers and reports the peer address. */
ZTEST(nsos, test_recvmsg)
{
	char first[] = "scatter";
	char second[] = "gather";
	struct net_iovec tx_iov[] = {
		{.iov_base = first, .iov_len = sizeof(first) - 1U},
		{.iov_base = second, .iov_len = sizeof(second) - 1U},
	};
	char head[4];
	char tail[16];
	struct net_iovec rx_iov[] = {
		{.iov_base = head, .iov_len = sizeof(head)},
		{.iov_base = tail, .iov_len = sizeof(tail)},
	};
	struct net_sockaddr_in to, from, sender;
	struct net_msghdr msg;
	ssize_t ret;
	int tx, rx;

	tx = udp_socket();
	rx = udp_socket();
	socket_address(rx, &to);
	socket_address(tx, &sender);

	memset(&msg, 0, sizeof(msg));
	msg.msg_name = &to;
	msg.msg_namelen = sizeof(to);
	msg.msg_iov = tx_iov;
	msg.msg_iovlen = ARRAY_SIZE(tx_iov);
	ret = zsock_sendmsg(tx, &msg, 0);
	zassert_equal(ret, 13, "sendmsg() failed (%d)", errno);

	memset(&msg, 0, sizeof(msg));
	memset(&from, 0, sizeof(from));
	msg.msg_name = &from;
	msg.msg_namelen = sizeof(from);
	msg.msg_iov = rx_iov;
	msg.msg_iovlen = ARRAY_SIZE(rx_iov);
	ret = zsock_recvmsg(rx, &msg, 0);
	zassert_equal(ret, 13, "recvmsg() failed (%d)", errno);

	zexpect_mem_equal(head, "scat", sizeof(head));
	zexpect_mem_equal(tail, "tergather", 9);
	zexpect_equal(msg.msg_namelen, sizeof(from));
	zexpect_equal(from.sin_family, NET_AF_INET);
	zexpect_equal(from.sin_port, sender.sin_port);
	zexpect_equal(from.sin_addr.s_addr, sender.sin_addr.s_addr);
	zexpect_equal(msg.msg_controllen, 0);
	zexpect_equal(msg.msg_flags, 0);

	zassert_ok(zsock_close(tx));
	zassert_ok(zsock_close(rx));
}

/* A datagram longer than the buffers is cut and reported as truncated. */
ZTEST(nsos, test_recvmsg_truncated)
{
	static const char data[] = "0123456789";
	char buf[4];
	struct net_iovec iov = {.iov_base = buf, .iov_len = sizeof(buf)};
	struct net_sockaddr_in to;
	struct net_msghdr msg;
	ssize_t ret;
	int tx, rx;

	tx = udp_socket();
	rx = udp_socket();
	socket_address(rx, &to);
	ret = zsock_sendto(tx, data, sizeof(data) - 1U, 0, (struct net_sockaddr *)&to, sizeof(to));
	zassert_equal(ret, (ssize_t)(sizeof(data) - 1U), "sendto() failed (%d)", errno);

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	ret = zsock_recvmsg(rx, &msg, 0);
	zassert_equal(ret, (ssize_t)sizeof(buf), "recvmsg() failed (%d)", errno);
	zexpect_mem_equal(buf, "0123", sizeof(buf));
	zexpect_equal(msg.msg_flags & ZSOCK_MSG_TRUNC, ZSOCK_MSG_TRUNC);

	zassert_ok(zsock_close(tx));
	zassert_ok(zsock_close(rx));
}

/* On a connected stream socket the host reports no peer address. */
ZTEST(nsos, test_recvmsg_connected)
{
	struct net_sockaddr_in from;
	char buf[4];
	struct net_iovec iov = {.iov_base = buf, .iov_len = sizeof(buf)};
	struct net_msghdr msg;
	ssize_t ret;
	int listener, client, server;

	tcp_pair(&listener, &client, &server);

	ret = zsock_send(client, "x", 1, 0);
	zassert_equal(ret, 1, "send() failed (%d)", errno);

	memset(&msg, 0, sizeof(msg));
	memset(&from, 0xff, sizeof(from));
	msg.msg_name = &from;
	msg.msg_namelen = sizeof(from);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	ret = zsock_recvmsg(server, &msg, 0);
	zassert_equal(ret, 1, "recvmsg() failed (%d)", errno);
	zexpect_equal(msg.msg_namelen, 0);

	zassert_ok(zsock_close(server));
	zassert_ok(zsock_close(client));
	zassert_ok(zsock_close(listener));
}

/* recvfrom() on a connected stream socket reports no peer address either. */
ZTEST(nsos, test_recvfrom_connected)
{
	struct net_sockaddr_in from;
	net_socklen_t fromlen = sizeof(from);
	char buf[4];
	ssize_t ret;
	int listener, client, server;

	tcp_pair(&listener, &client, &server);

	ret = zsock_send(client, "x", 1, 0);
	zassert_equal(ret, 1, "send() failed (%d)", errno);

	memset(&from, 0xff, sizeof(from));
	ret = zsock_recvfrom(server, buf, sizeof(buf), 0, (struct net_sockaddr *)&from, &fromlen);
	zassert_equal(ret, 1, "recvfrom() failed (%d)", errno);
	zexpect_equal(fromlen, 0);

	zassert_ok(zsock_close(server));
	zassert_ok(zsock_close(client));
	zassert_ok(zsock_close(listener));
}

ZTEST(nsos, test_so_broadcast)
{
	int optval;
	net_socklen_t optlen = sizeof(optval);
	int sock;

	sock = udp_socket();

	zassert_ok(zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &optval,
				    &optlen), "getsockopt() failed (%d)", errno);
	zassert_equal(optval, 0);

	optval = 1;
	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &optval,
				    sizeof(optval)), "setsockopt() failed (%d)", errno);

	optval = 0;
	zassert_ok(zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &optval,
				    &optlen), "getsockopt() failed (%d)", errno);
	zassert_not_equal(optval, 0);

	zassert_ok(zsock_close(sock));
}

ZTEST(nsos, test_ipv4_multicast_sockopts)
{
	struct net_in_addr addr = NET_INADDR_ANY_INIT;
	struct net_ip_mreq mreq = {0};
	struct net_ip_mreqn mreqn = {0};
	int sock;
	int ret;

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket() failed (%d)", errno);

	/* IP_MULTICAST_IF must accept in_addr, ip_mreq, and ip_mreqn */
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, sizeof(addr));
	zexpect_equal(ret, 0, "IP_MULTICAST_IF(in_addr) failed (%d)", errno);

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &mreq, sizeof(mreq));
	zexpect_equal(ret, 0, "IP_MULTICAST_IF(ip_mreq) failed (%d)", errno);

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &mreqn, sizeof(mreqn));
	zexpect_equal(ret, 0, "IP_MULTICAST_IF(ip_mreqn) failed (%d)", errno);

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       NULL, sizeof(addr));
	zexpect_equal(ret, -1, "IP_MULTICAST_IF(NULL) should fail");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, sizeof(addr) - 1);
	zexpect_equal(ret, -1, "IP_MULTICAST_IF(short optlen) should fail");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	/* IP_ADD_MEMBERSHIP must reject NULL / invalid optlen and accept ip_mreq */
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       NULL, sizeof(mreq));
	zexpect_equal(ret, -1, "IP_ADD_MEMBERSHIP(NULL) should fail");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &addr, sizeof(addr));
	zexpect_equal(ret, -1, "IP_ADD_MEMBERSHIP(in_addr) should fail");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	zassert_equal(zsock_inet_pton(NET_AF_INET, "224.0.1.99", &mreq.imr_multiaddr), 1,
		      "inet_pton failed");
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreq, sizeof(mreq));
	zexpect_true(ret == 0 || errno != EINVAL,
		     "IP_ADD_MEMBERSHIP(ip_mreq) rejected with EINVAL");

	zassert_ok(zsock_close(sock));
}

#define NUM_CALLS    2
#define BLOCK_TIME   K_MSEC(10)
#define JOIN_TIMEOUT K_SECONDS(1)

struct blocked_call {
	struct k_thread thread;
	k_tid_t tid;
	ssize_t (*fn)(int sock);
	int sock;
	ssize_t ret;
	int err;
};

static K_THREAD_STACK_ARRAY_DEFINE(call_stacks, NUM_CALLS, STACK_SIZE);
static struct blocked_call calls[NUM_CALLS];

static struct net_sockaddr_in full_listener;

static ssize_t call_recvfrom(int sock)
{
	struct net_sockaddr_in from;
	net_socklen_t fromlen = sizeof(from);
	char buf[4];

	return zsock_recvfrom(sock, buf, sizeof(buf), 0, (struct net_sockaddr *)&from, &fromlen);
}

static ssize_t call_recvmsg(int sock)
{
	char buf[4];
	struct net_iovec iov = {.iov_base = buf, .iov_len = sizeof(buf)};
	struct net_msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};

	return zsock_recvmsg(sock, &msg, 0);
}

static ssize_t call_accept(int sock)
{
	return zsock_accept(sock, NULL, NULL);
}

static ssize_t call_connect(int sock)
{
	return zsock_connect(sock, (struct net_sockaddr *)&full_listener, sizeof(full_listener));
}

static ssize_t call_send(int sock)
{
	return zsock_send(sock, "x", 1, 0);
}

static ssize_t call_sendmsg(int sock)
{
	struct net_iovec iov = {.iov_base = "x", .iov_len = 1};
	struct net_msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};

	return zsock_sendmsg(sock, &msg, 0);
}

static ssize_t call_poll(int sock)
{
	struct zsock_pollfd pfd = {.fd = sock, .events = ZSOCK_POLLIN};
	int ret;

	ret = zsock_poll(&pfd, 1, -1);

	return (ret == 1) ? pfd.revents : -1;
}

static void call_thread(void *p1, void *p2, void *p3)
{
	struct blocked_call *call = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	call->ret = call->fn(call->sock);
	call->err = errno;
}

static void start_blocked_call(int idx, ssize_t (*fn)(int sock), int sock)
{
	struct blocked_call *call = &calls[idx];
	int ret;

	call->fn = fn;
	call->sock = sock;
	call->tid = k_thread_create(&call->thread, call_stacks[idx], STACK_SIZE, call_thread, call,
				    NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	ret = k_thread_join(&call->thread, BLOCK_TIME);
	zassert_equal(ret, -EAGAIN, "The call did not block (%d, errno %d)", (int)call->ret,
		      call->err);
}

static bool call_is_waiting(int idx)
{
	char state[32];

	return strcmp(k_thread_state_str(calls[idx].tid, state, sizeof(state)), "pending") == 0;
}

static void join_call(int idx)
{
	zassert_ok(k_thread_join(&calls[idx].thread, JOIN_TIMEOUT), "The call is still blocked");
	calls[idx].tid = NULL;
}

static void expect_interrupted(int idx)
{
	join_call(idx);
	zexpect_equal(calls[idx].ret, -1, "The call returned %d", (int)calls[idx].ret);
	zexpect_equal(calls[idx].err, EINTR, "Expected EINTR, got %d", calls[idx].err);
}

static void check_close_wakes(ssize_t (*fn)(int sock), int sock)
{
	start_blocked_call(0, fn, sock);
	zassert_ok(zsock_close(sock));
	expect_interrupted(0);
}

static void send_to(const struct net_sockaddr_in *to)
{
	int sock = udp_socket();
	ssize_t ret;

	ret = zsock_sendto(sock, "x", 1, 0, (const struct net_sockaddr *)to, sizeof(*to));
	zassert_equal(ret, 1, "sendto() failed (%d)", errno);
	zassert_ok(zsock_close(sock));
}

static int full_tcp_pair(int *listener, int *server)
{
	static const char data[1024];
	ssize_t ret;
	int client;

	tcp_pair(listener, &client, server);
	do {
		ret = zsock_send(client, data, sizeof(data), ZSOCK_MSG_DONTWAIT);
	} while (ret > 0);
	zassert_equal(ret, -1);
	zassert_equal(errno, EAGAIN, "send() failed (%d)", errno);

	return client;
}

ZTEST(nsos, test_close_wakes_recvfrom)
{
	struct net_sockaddr_in addr;
	char buf[4];
	int sock, replacement, ret;

	sock = udp_socket();
	socket_address(sock, &addr);
	start_blocked_call(0, call_recvfrom, sock);

	zassert_ok(zsock_close(sock));
	replacement = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(replacement >= 0, "socket() failed (%d)", errno);
	ret = zsock_bind(replacement, (struct net_sockaddr *)&addr, sizeof(addr));
	zassert_ok(ret, "The port is still bound (%d)", errno);
	send_to(&addr);
	expect_interrupted(0);

	zexpect_equal(zsock_recv(replacement, buf, sizeof(buf), 0), 1);
	zassert_ok(zsock_close(replacement));
}

ZTEST(nsos, test_close_before_datagram)
{
	struct net_sockaddr_in addr;
	int sock;

	sock = udp_socket();
	socket_address(sock, &addr);
	start_blocked_call(0, call_recvfrom, sock);

	zassert_ok(zsock_close(sock));
	send_to(&addr);
	expect_interrupted(0);
}

ZTEST(nsos, test_close_after_datagram)
{
	struct net_sockaddr_in addr;
	int sock;

	sock = udp_socket();
	socket_address(sock, &addr);
	start_blocked_call(0, call_recvfrom, sock);
	zassert_true(call_is_waiting(0));

	send_to(&addr);
	zassert_true(WAIT_FOR(!call_is_waiting(0), USEC_PER_SEC, k_busy_wait(USEC_PER_MSEC)),
		     "The datagram did not end the wait");
	zassert_ok(zsock_close(sock));
	expect_interrupted(0);
}

ZTEST(nsos, test_close_wakes_recvmsg)
{
	check_close_wakes(call_recvmsg, udp_socket());
}

ZTEST(nsos, test_close_wakes_accept)
{
	int listener, client, server;

	tcp_pair(&listener, &client, &server);
	check_close_wakes(call_accept, listener);
	zassert_ok(zsock_close(server));
	zassert_ok(zsock_close(client));
}

ZTEST(nsos, test_close_wakes_connect)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};
	int listener, queued, sock;

	listener = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(listener >= 0, "socket() failed (%d)", errno);
	zassert_ok(zsock_bind(listener, (struct net_sockaddr *)&addr, sizeof(addr)));
	zassert_ok(zsock_listen(listener, 0));
	socket_address(listener, &full_listener);

	queued = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(queued >= 0, "socket() failed (%d)", errno);
	zassert_ok(call_connect(queued));

	sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock >= 0, "socket() failed (%d)", errno);
	check_close_wakes(call_connect, sock);

	zassert_ok(zsock_close(queued));
	zassert_ok(zsock_close(listener));
}

ZTEST(nsos, test_close_wakes_send)
{
	int listener, server;

	check_close_wakes(call_send, full_tcp_pair(&listener, &server));
	zassert_ok(zsock_close(server));
	zassert_ok(zsock_close(listener));
}

ZTEST(nsos, test_close_wakes_sendmsg)
{
	int listener, server;

	check_close_wakes(call_sendmsg, full_tcp_pair(&listener, &server));
	zassert_ok(zsock_close(server));
	zassert_ok(zsock_close(listener));
}

ZTEST(nsos, test_close_wakes_all_receivers)
{
	int sock = udp_socket();

	start_blocked_call(0, call_recvfrom, sock);
	start_blocked_call(1, call_recvfrom, sock);
	zassert_ok(zsock_close(sock));
	expect_interrupted(0);
	expect_interrupted(1);
}

ZTEST(nsos, test_close_wakes_poll_and_recvfrom)
{
	int sock = udp_socket();

	start_blocked_call(0, call_poll, sock);
	start_blocked_call(1, call_recvfrom, sock);
	zassert_ok(zsock_close(sock));
	join_call(0);
	zexpect_equal(calls[0].ret, ZSOCK_POLLNVAL, "poll() gave %d", (int)calls[0].ret);
	expect_interrupted(1);
}

static void nsos_after(void *fixture)
{
	ARG_UNUSED(fixture);

	ARRAY_FOR_EACH_PTR(calls, call) {
		if (call->tid != NULL) {
			k_thread_abort(call->tid);
			call->tid = NULL;
		}
	}
}

ZTEST_SUITE(nsos, NULL, NULL, NULL, nsos_after, NULL);
