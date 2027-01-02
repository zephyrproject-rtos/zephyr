/*
 * Copyright (c) 2017 Linaro Limited
 * Copyright (c) 2021 Nordic Semiconductor
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_SOCKETS_LOG_LEVEL);

#include <stdio.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/sem.h>
#include <zephyr/ztest_assert.h>

#include <zephyr/net/socket.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/ptp_time.h>

#include "ipv6.h"
#include "net_private.h"
#include "../../socket_helpers.h"

#if defined(CONFIG_NET_SOCKETS_LOG_LEVEL_DBG)
#define DBG(fmt, ...) printk(fmt, ##__VA_ARGS__)
#else
#define DBG(fmt, ...)
#endif

#define BUF_AND_SIZE(buf) buf, sizeof(buf) - 1
#define STRLEN(buf) (sizeof(buf) - 1)

#define TEST_STR_SMALL "test"
/* More than 256 bytes, to use >1 net_buf. */
#define TEST_STR2 \
	"The Zephyr Project, a Linux Foundation hosted Collaboration " \
	"Project, is an open source collaborative effort uniting leaders " \
	"from across the industry to build a best-in-breed small, scalable, " \
	"real-time operating system (RTOS) optimized for resource-" \
	"constrained devices, across multiple architectures."
/* More than available TX buffers */
static const char test_str_all_tx_bufs[] =
#include <string_all_tx_bufs.inc>
"!"
;

#define MY_IPV4_ADDR "127.0.0.1"
#define MY_IPV4_MAPPED_ADDR "::ffff:127.0.0.1"
#define MY_IPV6_ADDR "::1"
#define MY_MCAST_IPV4_ADDR "224.0.0.1"
#define MY_MCAST_IPV6_ADDR "ff01::1"
#define ANY_IPV6_ADDR "::"

#define ANY_PORT 0
#define SERVER_PORT 4242
#define CLIENT_PORT 9898

static ZTEST_BMEM char rx_buf[NET_ETH_MTU + 1];
static ZTEST_BMEM uint8_t dontfrag_tx_buf[1300];

/* Common routine to communicate packets over pair of sockets. */
static void comm_sendto_recvfrom(int client_sock,
				 struct net_sockaddr *client_addr,
				 net_socklen_t client_addrlen,
				 int server_sock,
				 struct net_sockaddr *server_addr,
				 net_socklen_t server_addrlen)
{
	int avail;
	ssize_t sent = 0;
	ssize_t recved = 0;
	struct net_sockaddr addr;
	net_socklen_t addrlen;
	struct net_sockaddr addr2;
	net_socklen_t addrlen2;

	zassert_not_null(client_addr, "null client addr");
	zassert_not_null(server_addr, "null server addr");

	/*
	 * Test client -> server sending
	 */

	sent = zsock_sendto(client_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL),
			    0, server_addr, server_addrlen);
	zassert_equal(sent, strlen(TEST_STR_SMALL), "sendto failed");

	k_msleep(100);

	avail = 42;
	zassert_ok(zsock_ioctl(server_sock, ZFD_IOCTL_FIONREAD, &avail));
	zassert_equal(avail, strlen(TEST_STR_SMALL));

	/* Test recvfrom(MSG_PEEK) */
	addrlen = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
				ZSOCK_MSG_PEEK, &addr, &addrlen);
	zassert_true(recved >= 0, "recvfrom fail");
	zassert_equal(recved, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR_SMALL), "wrong data");
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Test normal recvfrom() */
	addrlen = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
				0, &addr, &addrlen);
	zassert_true(recved >= 0, "recvfrom fail");
	zassert_equal(recved, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR_SMALL), "wrong data");
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Check the client port */
	if (net_sin(client_addr)->sin_port != ANY_PORT) {
		zassert_equal(net_sin(client_addr)->sin_port,
			      net_sin(&addr)->sin_port,
			      "unexpected client port");
	}

	/*
	 * Test server -> client sending
	 */

	sent = zsock_sendto(server_sock, TEST_STR2, sizeof(TEST_STR2) - 1,
			    0, &addr, addrlen);
	zassert_equal(sent, STRLEN(TEST_STR2), "sendto failed");

	/* Test normal recvfrom() */
	addrlen2 = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(client_sock, rx_buf, sizeof(rx_buf),
				0, &addr2, &addrlen2);
	zassert_true(recved >= 0, "recvfrom fail");
	zassert_equal(recved, STRLEN(TEST_STR2),
		      "unexpected received bytes");
	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR2), "wrong data");
	zassert_equal(addrlen2, server_addrlen, "unexpected addrlen");

	/* Check the server port */
	zassert_equal(net_sin(server_addr)->sin_port,
		      net_sin(&addr2)->sin_port,
		      "unexpected server port");

	/* Test that unleft leftover data from datagram is discarded. */

	/* Send 2 datagrams */
	sent = zsock_sendto(server_sock, TEST_STR2, sizeof(TEST_STR2) - 1,
			    0, &addr, addrlen);
	zassert_equal(sent, STRLEN(TEST_STR2), "sendto failed");
	sent = zsock_sendto(server_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1,
			    0, &addr, addrlen);
	zassert_equal(sent, STRLEN(TEST_STR_SMALL), "sendto failed");

	/* Receive just beginning of 1st datagram */
	addrlen2 = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(client_sock, rx_buf, 16, 0, &addr2, &addrlen2);
	zassert_true(recved == 16, "recvfrom fail");
	zassert_mem_equal(rx_buf, TEST_STR2, 16, "wrong data");

	/* Make sure that now we receive 2nd datagram */
	addrlen2 = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(client_sock, rx_buf, 16, 0, &addr2, &addrlen2);
	zassert_true(recved == STRLEN(TEST_STR_SMALL), "recvfrom fail");
	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR_SMALL), "wrong data");
}

ZTEST(net_socket_udp, test_v4_sendto_recvfrom)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	comm_sendto_recvfrom(client_sock,
			     (struct net_sockaddr *)&client_addr,
			     sizeof(client_addr),
			     server_sock,
			     (struct net_sockaddr *)&server_addr,
			     sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v6_sendto_recvfrom)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	comm_sendto_recvfrom(client_sock,
			     (struct net_sockaddr *)&client_addr,
			     sizeof(client_addr),
			     server_sock,
			     (struct net_sockaddr *)&server_addr,
			     sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

/* recvfrom() with a src_addr but no addrlen returns the data and leaves
 * src_addr untouched, from user mode as from supervisor mode.
 */
ZTEST_USER(net_socket_udp, test_v4_recvfrom_null_addrlen)
{
	int rv;
	int client_sock;
	int server_sock;
	ssize_t len;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_sockaddr_in src_addr;
	struct net_sockaddr_in unchanged;
	char buf[sizeof(TEST_STR_SMALL)];

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	len = zsock_sendto(client_sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), 0,
			   (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "sendto failed (%d)", errno);

	(void)memset(&src_addr, 0xaa, sizeof(src_addr));
	(void)memset(&unchanged, 0xaa, sizeof(unchanged));

	len = zsock_recvfrom(server_sock, buf, sizeof(buf), 0,
			     (struct net_sockaddr *)&src_addr, NULL);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "recvfrom failed (%d)", errno);
	zassert_mem_equal(buf, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), "wrong data");
	zassert_mem_equal(&src_addr, &unchanged, sizeof(src_addr), "src_addr was written");

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

/* recvfrom() with an addrlen too short for the source address fails and
 * leaves src_addr untouched.
 */
static void test_v4_recvfrom_short_addrlen_common(net_socklen_t addrlen)
{
	int rv;
	int err;
	int client_sock;
	int server_sock;
	ssize_t len;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_sockaddr_in src_addr;
	struct net_sockaddr_in unchanged;
	char buf[sizeof(TEST_STR_SMALL)];

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	len = zsock_sendto(client_sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), 0,
			   (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "sendto failed (%d)", errno);

	(void)memset(&src_addr, 0xaa, sizeof(src_addr));
	(void)memset(&unchanged, 0xaa, sizeof(unchanged));

	len = zsock_recvfrom(server_sock, buf, sizeof(buf), 0,
			     (struct net_sockaddr *)&src_addr, &addrlen);
	err = errno;
	zassert_equal(len, -1, "recvfrom should fail (was %zd)", len);
	zassert_equal(err, EINVAL, "unexpected errno (%d)", err);
	zassert_mem_equal(&src_addr, &unchanged, sizeof(src_addr), "src_addr was written");

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v4_recvfrom_short_addrlen)
{
	test_v4_recvfrom_short_addrlen_common(1U);
	test_v4_recvfrom_short_addrlen_common(0U);
}

ZTEST_USER(net_socket_udp, test_v4_recvfrom_short_addrlen_user)
{
	test_v4_recvfrom_short_addrlen_common(1U);
	test_v4_recvfrom_short_addrlen_common(0U);
}

ZTEST(net_socket_udp, test_v4_bind_sendto)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;

	prepare_sock_udp_v4(MY_IPV4_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr, sizeof(client_addr));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	comm_sendto_recvfrom(client_sock,
			     (struct net_sockaddr *)&client_addr,
			     sizeof(client_addr),
			     server_sock,
			     (struct net_sockaddr *)&server_addr,
			     sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v6_bind_sendto)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;

	prepare_sock_udp_v6(MY_IPV6_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr, sizeof(client_addr));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	comm_sendto_recvfrom(client_sock,
			     (struct net_sockaddr *)&client_addr,
			     sizeof(client_addr),
			     server_sock,
			     (struct net_sockaddr *)&server_addr,
			     sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_send_recv_2_sock)
{
	int sock1, sock2;
	struct net_sockaddr_in bind_addr, conn_addr;
	char buf[10];
	int len, rv;

	prepare_sock_udp_v4(MY_IPV4_ADDR, 55555, &sock1, &bind_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, 55555, &sock2, &conn_addr);

	rv = zsock_bind(sock1, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_connect(sock2, (struct net_sockaddr *)&conn_addr, sizeof(conn_addr));
	zassert_equal(rv, 0, "connect failed");

	len = zsock_send(sock2, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "invalid send len");

	clear_buf(buf);
	len = zsock_recv(sock1, buf, sizeof(buf), ZSOCK_MSG_PEEK);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "Invalid recv len");
	zassert_mem_equal(buf, BUF_AND_SIZE(TEST_STR_SMALL), "Wrong data");

	clear_buf(buf);
	len = zsock_recv(sock1, buf, sizeof(buf), 0);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "Invalid recv len");
	zassert_mem_equal(buf, BUF_AND_SIZE(TEST_STR_SMALL), "Wrong data");

	rv = zsock_close(sock1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock2);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_so_priority)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	uint8_t optval;

	prepare_sock_udp_v4(MY_IPV4_ADDR, 55555, &sock1, &bind_addr4);
	prepare_sock_udp_v6(MY_IPV6_ADDR, 55555, &sock2, &bind_addr6);

	rv = zsock_bind(sock1, (struct net_sockaddr *)&bind_addr4, sizeof(bind_addr4));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_bind(sock2, (struct net_sockaddr *)&bind_addr6, sizeof(bind_addr6));
	zassert_equal(rv, 0, "bind failed");

	optval = 2;
	rv = zsock_setsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_PRIORITY, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	optval = 6;
	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_PRIORITY, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed");

	rv = zsock_close(sock1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock2);
	zassert_equal(rv, 0, "close failed");
}

static void comm_sendmsg_recvfrom(int client_sock,
				  struct net_sockaddr *client_addr,
				  net_socklen_t client_addrlen,
				  const struct net_msghdr *client_msg,
				  int server_sock,
				  struct net_sockaddr *server_addr,
				  net_socklen_t server_addrlen)
{
	ssize_t sent;
	ssize_t recved;
	struct net_sockaddr addr;
	net_socklen_t addrlen;
	int len, i;

	zassert_not_null(client_addr, "null client addr");
	zassert_not_null(server_addr, "null server addr");

	/*
	 * Test client -> server sending
	 */

	sent = zsock_sendmsg(client_sock, client_msg, 0);
	zassert_true(sent > 0, "sendmsg failed (%d)", -errno);

	for (i = 0, len = 0; i < client_msg->msg_iovlen; i++) {
		len += client_msg->msg_iov[i].iov_len;
	}

	zassert_equal(sent, len, "iovec len (%d) vs sent (%zd)", len, sent);

	/* Test recvfrom(MSG_PEEK) */
	addrlen = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
			  ZSOCK_MSG_PEEK, &addr, &addrlen);
	zassert_true(recved >= 0, "recvfrom fail");
	zassert_equal(recved, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zassert_equal(sent, recved, "sent(%zd)/received(%zd) mismatch",
		      sent, recved);

	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR_SMALL),
			  "wrong data (%s)", rx_buf);
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Test normal recvfrom() */
	addrlen = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
			  0, &addr, &addrlen);
	zassert_true(recved >= 0, "recvfrom fail");
	zassert_equal(recved, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR_SMALL), "wrong data");
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Check the client port */
	if (net_sin(client_addr)->sin_port != ANY_PORT) {
		zassert_equal(net_sin(client_addr)->sin_port,
			      net_sin(&addr)->sin_port,
			      "unexpected client port");
	}
}

ZTEST_USER(net_socket_udp, test_v4_sendmsg_recvfrom)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_msghdr msg;
	struct net_cmsghdr *cmsg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
	cmsg->cmsg_level = ZSOCK_SOL_SOCKET;
	cmsg->cmsg_type = 1122;
	*(int *)NET_CMSG_DATA(cmsg) = 42;

	comm_sendmsg_recvfrom(client_sock,
			      (struct net_sockaddr *)&client_addr,
			      sizeof(client_addr),
			      &msg,
			      server_sock,
			      (struct net_sockaddr *)&server_addr,
			      sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

/* A control message header with a length that cannot be valid ends the walk
 * over the control buffer: one that is shorter than a header, and one that
 * is longer than the rest of the buffer, where the largest value makes the
 * aligned length wrap around to zero on 32-bit targets. A length of zero is
 * what the stack finds when the buffer is larger than the control messages
 * placed in it and the rest is zeroed.
 */
ZTEST_USER(net_socket_udp, test_v4_sendmsg_invalid_control_length)
{
	static const net_socklen_t lengths[] = {
		0,
		sizeof(struct net_cmsghdr) - 1,
		NET_CMSG_SPACE(sizeof(int)) + 1,
		UINT32_MAX,
	};
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_msghdr msg;
	struct net_cmsghdr *cmsg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[2 * NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	ARRAY_FOR_EACH(lengths, i) {
		memset(&cmsgbuf, 0, sizeof(cmsgbuf));
		memset(&msg, 0, sizeof(msg));
		msg.msg_control = &cmsgbuf.buf;
		msg.msg_controllen = sizeof(cmsgbuf.buf);
		msg.msg_iov = io_vector;
		msg.msg_iovlen = 1;
		msg.msg_name = &server_addr;
		msg.msg_namelen = sizeof(server_addr);

		cmsg = NET_CMSG_FIRSTHDR(&msg);
		cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
		cmsg->cmsg_level = ZSOCK_SOL_SOCKET;
		cmsg->cmsg_type = 1122;
		*(int *)NET_CMSG_DATA(cmsg) = 42;

		cmsg = NET_CMSG_NXTHDR(&msg, cmsg);
		zassert_not_null(cmsg, "no room for a second header");
		cmsg->cmsg_len = lengths[i];
		zassert_is_null(NET_CMSG_NXTHDR(&msg, cmsg),
				"walk does not stop at a header of length %u", lengths[i]);

		comm_sendmsg_recvfrom(client_sock,
				      (struct net_sockaddr *)&client_addr,
				      sizeof(client_addr),
				      &msg,
				      server_sock,
				      (struct net_sockaddr *)&server_addr,
				      sizeof(server_addr));
	}

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST_USER(net_socket_udp, test_v4_sendmsg_recvfrom_no_aux_data)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_msghdr msg;
	struct net_iovec io_vector[1];

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);

	comm_sendmsg_recvfrom(client_sock,
			      (struct net_sockaddr *)&client_addr,
			      sizeof(client_addr),
			      &msg,
			      server_sock,
			      (struct net_sockaddr *)&server_addr,
			      sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST_USER(net_socket_udp, test_v6_sendmsg_recvfrom)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;
	struct net_msghdr msg;
	struct net_cmsghdr *cmsg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
	cmsg->cmsg_level = ZSOCK_SOL_SOCKET;
	cmsg->cmsg_type = 1122;
	*(int *)NET_CMSG_DATA(cmsg) = 42;

	comm_sendmsg_recvfrom(client_sock,
			      (struct net_sockaddr *)&client_addr,
			      sizeof(client_addr),
			      &msg,
			      server_sock,
			      (struct net_sockaddr *)&server_addr,
			      sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST_USER(net_socket_udp, test_v4_sendmsg_recvfrom_connected)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_msghdr msg;
	struct net_cmsghdr *cmsg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_connect(client_sock, (struct net_sockaddr *)&server_addr,
			   sizeof(server_addr));
	zassert_equal(rv, 0, "connect failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
	cmsg->cmsg_level = ZSOCK_SOL_SOCKET;
	cmsg->cmsg_type = 1122;
	*(int *)NET_CMSG_DATA(cmsg) = 42;

	comm_sendmsg_recvfrom(client_sock,
			      (struct net_sockaddr *)&client_addr,
			      sizeof(client_addr),
			      &msg,
			      server_sock,
			      (struct net_sockaddr *)&server_addr,
			      sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST_USER(net_socket_udp, test_v6_sendmsg_recvfrom_connected)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;
	struct net_msghdr msg;
	struct net_cmsghdr *cmsg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_connect(client_sock, (struct net_sockaddr *)&server_addr,
			   sizeof(server_addr));
	zassert_equal(rv, 0, "connect failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
	cmsg->cmsg_level = ZSOCK_SOL_SOCKET;
	cmsg->cmsg_type = 1122;
	*(int *)NET_CMSG_DATA(cmsg) = 42;

	comm_sendmsg_recvfrom(client_sock,
			      (struct net_sockaddr *)&client_addr,
			      sizeof(client_addr),
			      &msg,
			      server_sock,
			      (struct net_sockaddr *)&server_addr,
			      sizeof(server_addr));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST_USER(net_socket_udp, test_v6_sendmsg_dontfrag_ancillary)
{
	int rv;
	int recved;
	int client_sock;
	int server_sock;
	int mtu;
	int dontfrag;
	net_socklen_t optlen;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;
	struct net_msghdr msg;
	struct net_cmsghdr *cmsg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_FRAGMENT);

	memset(dontfrag_tx_buf, 'x', sizeof(dontfrag_tx_buf));

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock, (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock, (struct net_sockaddr *)&client_addr, sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	mtu = 1200;
	rv = zsock_setsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MTU, &mtu,
			      sizeof(mtu));
	zassert_equal(rv, 0, "setsockopt(IPV6_MTU) failed (%d)", errno);

	dontfrag = -1;
	optlen = sizeof(dontfrag);
	rv = zsock_getsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_DONTFRAG,
			      &dontfrag, &optlen);
	zassert_equal(rv, 0, "getsockopt(IPV6_DONTFRAG) failed (%d)", errno);
	zassert_equal(dontfrag, 0, "Unexpected socket-wide DONTFRAG state (%d)", dontfrag);

	io_vector[0].iov_base = dontfrag_tx_buf;
	io_vector[0].iov_len = sizeof(dontfrag_tx_buf);

	memset(&msg, 0, sizeof(msg));
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;

	rv = zsock_sendmsg(client_sock, &msg, 0);
	zassert_equal(rv, sizeof(dontfrag_tx_buf), "baseline sendmsg failed (%d)", errno);

	memset(rx_buf, 0, sizeof(rx_buf));
	recved = zsock_recv(server_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, sizeof(dontfrag_tx_buf), "recv failed (%d)", recved);
	zassert_mem_equal(rx_buf, dontfrag_tx_buf, sizeof(dontfrag_tx_buf), "wrong data");

	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
	cmsg->cmsg_level = NET_IPPROTO_IPV6;
	cmsg->cmsg_type = ZSOCK_IPV6_DONTFRAG;
	*(int *)NET_CMSG_DATA(cmsg) = 1;

	errno = 0;
	rv = zsock_sendmsg(client_sock, &msg, 0);
	zassert_equal(rv, -1, "sendmsg unexpectedly succeeded");
	zassert_equal(errno, EMSGSIZE, "Unexpected sendmsg errno %d", errno);

	dontfrag = -1;
	optlen = sizeof(dontfrag);
	rv = zsock_getsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_DONTFRAG,
			      &dontfrag, &optlen);
	zassert_equal(rv, 0, "getsockopt(IPV6_DONTFRAG) failed (%d)", errno);
	zassert_equal(dontfrag, 0, "Ancillary DONTFRAG mutated socket option (%d)", dontfrag);

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_so_type)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	int optval;
	net_socklen_t optsize = sizeof(optval);

	prepare_sock_udp_v4(MY_IPV4_ADDR, 55555, &sock1, &bind_addr4);
	prepare_sock_udp_v6(MY_IPV6_ADDR, 55555, &sock2, &bind_addr6);

	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_TYPE, &optval, &optsize);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, NET_SOCK_DGRAM, "getsockopt got invalid type");
	zassert_equal(optsize, sizeof(optval), "getsockopt got invalid size");

	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_TYPE, &optval, &optsize);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, NET_SOCK_DGRAM, "getsockopt got invalid type");
	zassert_equal(optsize, sizeof(optval), "getsockopt got invalid size");

	rv = zsock_close(sock1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock2);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_so_txtime)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	net_socklen_t optlen;
	int optval;

	prepare_sock_udp_v4(MY_IPV4_ADDR, 55555, &sock1, &bind_addr4);
	prepare_sock_udp_v6(MY_IPV6_ADDR, 55555, &sock2, &bind_addr6);

	rv = zsock_bind(sock1, (struct net_sockaddr *)&bind_addr4, sizeof(bind_addr4));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_bind(sock2, (struct net_sockaddr *)&bind_addr6, sizeof(bind_addr6));
	zassert_equal(rv, 0, "bind failed");

	optval = true;
	rv = zsock_setsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_TXTIME, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	optval = false;
	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_TXTIME, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed");

	optlen = sizeof(optval);
	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_TXTIME, &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optlen, sizeof(optval), "invalid optlen %d vs %zu",
		      optlen, sizeof(optval));
	zassert_equal(optval, true, "getsockopt txtime");

	optlen = sizeof(optval);
	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_TXTIME, &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optlen, sizeof(optval), "invalid optlen %d vs %zu",
		      optlen, sizeof(optval));
	zassert_equal(optval, false, "getsockopt txtime");

	rv = zsock_close(sock1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock2);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_so_rcvtimeo)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	ssize_t recved = 0;
	struct net_sockaddr addr;
	net_socklen_t addrlen;
	uint32_t start_time, time_diff;

	struct timeval optval = {
		.tv_sec = 0,
		.tv_usec = 300000,
	};

	prepare_sock_udp_v4(MY_IPV4_ADDR, 55555, &sock1, &bind_addr4);
	prepare_sock_udp_v6(MY_IPV6_ADDR, 55555, &sock2, &bind_addr6);

	rv = zsock_bind(sock1, (struct net_sockaddr *)&bind_addr4, sizeof(bind_addr4));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_bind(sock2, (struct net_sockaddr *)&bind_addr6, sizeof(bind_addr6));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_setsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	optval.tv_usec = 400000;
	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	(void)memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	clear_buf(rx_buf);
	start_time = k_uptime_get_32();
	recved = zsock_recvfrom(sock1, rx_buf, sizeof(rx_buf),
				0, &addr, &addrlen);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(recved, -1, "Unexpected return code");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 300, "Expected timeout after 300ms but "
			"was %dms", time_diff);

	(void)memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	start_time = k_uptime_get_32();
	recved = zsock_recvfrom(sock2, rx_buf, sizeof(rx_buf),
				0, &addr, &addrlen);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(recved, -1, "Unexpected return code");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 400, "Expected timeout after 400ms but "
			"was %dms", time_diff);

	rv = zsock_close(sock1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock2);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_so_sndtimeo)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;

	struct timeval optval = {
		.tv_sec = 2,
		.tv_usec = 500000,
	};

	prepare_sock_udp_v4(MY_IPV4_ADDR, 55555, &sock1, &bind_addr4);
	prepare_sock_udp_v6(MY_IPV6_ADDR, 55555, &sock2, &bind_addr6);

	rv = zsock_bind(sock1, (struct net_sockaddr *)&bind_addr4, sizeof(bind_addr4));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_bind(sock2, (struct net_sockaddr *)&bind_addr6, sizeof(bind_addr6));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_setsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	optval.tv_usec = 0;
	rv = zsock_setsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed");

	rv = zsock_close(sock1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock2);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_so_protocol)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	int optval;
	net_socklen_t optsize = sizeof(optval);

	prepare_sock_udp_v4(MY_IPV4_ADDR, 55555, &sock1, &bind_addr4);
	prepare_sock_udp_v6(MY_IPV6_ADDR, 55555, &sock2, &bind_addr6);

	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_PROTOCOL, &optval, &optsize);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, NET_IPPROTO_UDP, "getsockopt got invalid protocol");
	zassert_equal(optsize, sizeof(optval), "getsockopt got invalid size");

	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_PROTOCOL, &optval, &optsize);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, NET_IPPROTO_UDP, "getsockopt got invalid protocol");
	zassert_equal(optsize, sizeof(optval), "getsockopt got invalid size");

	rv = zsock_close(sock1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock2);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_udp_options_sockopt_api)
{
	struct net_sockaddr_in bind_addr4;
	struct net_udp_opt_mrds mrds_set = {
		.size = 1400,
		.segs = 7,
	};
	struct net_udp_opt_mrds mrds_get = { 0 };
	uint16_t mds = 1234;
	int sock, rv;
	int optval;
	net_socklen_t optlen;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_OPTIONS);

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &sock, &bind_addr4);

	rv = zsock_bind(sock, (struct net_sockaddr *)&bind_addr4, sizeof(bind_addr4));
	zassert_equal(rv, 0, "bind failed");

	optlen = sizeof(optval);
	rv = zsock_getsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_OCS,
			      &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt UDP_OPT_OCS failed (%d)", errno);
	zassert_equal(optval, 0, "default UDP_OPT_OCS state invalid");

	optval = 1;
	rv = zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_APC,
			      &optval, sizeof(optval));
	zassert_equal(rv, 0, "setsockopt UDP_OPT_APC failed (%d)", errno);

	optlen = sizeof(optval);
	optval = 0;
	rv = zsock_getsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_APC,
			      &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt UDP_OPT_APC failed (%d)", errno);
	zassert_equal(optval, 1, "UDP_OPT_APC did not enable");

	optval = 0;
	rv = zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_APC,
			      &optval, sizeof(optval));
	zassert_equal(rv, 0, "setsockopt UDP_OPT_APC clear failed (%d)", errno);

	optlen = sizeof(optval);
	optval = 1;
	rv = zsock_getsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_APC,
			      &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt UDP_OPT_APC failed (%d)", errno);
	zassert_equal(optval, 0, "UDP_OPT_APC did not clear");

	rv = zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_MDS,
			      &mds, sizeof(mds));
	zassert_equal(rv, 0, "setsockopt UDP_OPT_MDS failed (%d)", errno);

	mds = 0;
	optlen = sizeof(mds);
	rv = zsock_getsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_MDS,
			      &mds, &optlen);
	zassert_equal(rv, 0, "getsockopt UDP_OPT_MDS failed (%d)", errno);
	zassert_equal(mds, 1234, "UDP_OPT_MDS mismatch");

	rv = zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_MRDS,
			      &mrds_set, sizeof(mrds_set));
	zassert_equal(rv, 0, "setsockopt UDP_OPT_MRDS failed (%d)", errno);

	optlen = sizeof(mrds_get);
	rv = zsock_getsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_MRDS,
			      &mrds_get, &optlen);
	zassert_equal(rv, 0, "getsockopt UDP_OPT_MRDS failed (%d)", errno);
	zassert_equal(mrds_get.size, mrds_set.size, "UDP_OPT_MRDS size mismatch");
	zassert_equal(mrds_get.segs, mrds_set.segs, "UDP_OPT_MRDS segs mismatch");

	optval = 70000;
	errno = 0;
	rv = zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_MDS,
			      &optval, sizeof(optval));
	zassert_equal(rv, -1, "setsockopt UDP_OPT_MDS unexpectedly succeeded");
	zassert_equal(errno, EINVAL, "unexpected errno for invalid MDS");

	optval = 0;
	rv = zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT,
			      &optval, sizeof(optval));
	zassert_equal(rv, 0, "setsockopt UDP_OPT clear failed (%d)", errno);

	optlen = sizeof(optval);
	optval = 1;
	rv = zsock_getsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_OCS,
			      &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt UDP_OPT_OCS failed (%d)", errno);
	zassert_equal(optval, 0, "UDP_OPT clear did not disable OCS");

	optval = 1;
	rv = zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT,
			      &optval, sizeof(optval));
	zassert_equal(rv, 0, "setsockopt UDP_OPT enable failed (%d)", errno);

	optlen = sizeof(optval);
	optval = 0;
	rv = zsock_getsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT,
			      &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt UDP_OPT failed (%d)", errno);
	zassert_equal(optval, 1, "UDP_OPT enable state mismatch");

	optval = 1;
	errno = 0;
	rv = zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_AUTH,
			      &optval, sizeof(optval));
	zassert_equal(rv, -1, "setsockopt UDP_OPT_AUTH unexpectedly succeeded");
	zassert_true(errno == ENOTSUP || errno == EOPNOTSUPP,
		     "unexpected errno for unsupported option (%d)", errno);

	rv = zsock_close(sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_udp_options_surplus_not_delivered)
{
	static const char payload_even[] = "ABCD";
	static const char payload_odd[] = "ABCDE";
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_sockaddr addr;
	int client_sock, server_sock;
	net_socklen_t addrlen;
	ssize_t recved;
	int rv;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_OPTIONS);

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock, (struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_sendto(client_sock, payload_even, sizeof(payload_even) - 1, 0,
			  (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, sizeof(payload_even) - 1, "sendto even failed (%d)", errno);

	addrlen = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
				0, &addr, &addrlen);
	zassert_equal(recved, sizeof(payload_even) - 1, "recv even length mismatch");
	zassert_mem_equal(rx_buf, payload_even, sizeof(payload_even) - 1,
			  "recv even data mismatch");

	rv = zsock_sendto(client_sock, payload_odd, sizeof(payload_odd) - 1, 0,
			  (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, sizeof(payload_odd) - 1, "sendto odd failed (%d)", errno);

	addrlen = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
				0, &addr, &addrlen);
	zassert_equal(recved, sizeof(payload_odd) - 1, "recv odd length mismatch");
	zassert_mem_equal(rx_buf, payload_odd, sizeof(payload_odd) - 1,
			  "recv odd data mismatch");

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_udp_options_sendmsg_cmsg_mds)
{
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_sockaddr addr;
	struct net_msghdr msg = { 0 };
	struct net_msghdr server_msg = { 0 };
	struct net_iovec io_vector[1];
	struct net_cmsghdr *cmsg, *prevcmsg;
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(uint16_t))];
	} cmsgbuf;
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(uint16_t))];
	} server_cmsgbuf;
	uint16_t mds_tx = 1200U;
	uint16_t mds_rx = 0U;
	net_socklen_t addrlen;
	int client_sock, server_sock;
	bool found = false;
	ssize_t sent;
	ssize_t recved;
	int rv;
	int zero = 0;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_OPTIONS);

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock, (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock, (struct net_sockaddr *)&client_addr, sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	/* Keep socket-level UDP options off so this test exercises only cmsg input. */
	rv = zsock_setsockopt(client_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT, &zero, sizeof(zero));
	zassert_equal(rv, 0, "clear UDP options failed (%d)", errno);

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = STRLEN(TEST_STR_SMALL);

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(mds_tx));
	cmsg->cmsg_level = NET_IPPROTO_UDP;
	cmsg->cmsg_type = ZSOCK_UDP_OPT_CMSG_MDS;
	memcpy(NET_CMSG_DATA(cmsg), &mds_tx, sizeof(mds_tx));

	sent = zsock_sendmsg(client_sock, &msg, 0);
	zassert_equal(sent, STRLEN(TEST_STR_SMALL), "sendmsg failed (%d)", errno);

	io_vector[0].iov_base = rx_buf;
	io_vector[0].iov_len = sizeof(rx_buf);
	addrlen = sizeof(addr);
	memset(&server_cmsgbuf, 0, sizeof(server_cmsgbuf));
	server_msg.msg_name = &addr;
	server_msg.msg_namelen = addrlen;
	server_msg.msg_iov = io_vector;
	server_msg.msg_iovlen = 1;
	server_msg.msg_control = &server_cmsgbuf.buf;
	server_msg.msg_controllen = sizeof(server_cmsgbuf.buf);

	clear_buf(rx_buf);
	recved = zsock_recvmsg(server_sock, &server_msg, 0);
	zassert_equal(recved, STRLEN(TEST_STR_SMALL), "recvmsg failed (%d)", errno);
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), "wrong payload");

	for (prevcmsg = NULL, cmsg = NET_CMSG_FIRSTHDR(&server_msg);
	     cmsg != NULL && prevcmsg != cmsg;
	     prevcmsg = cmsg, cmsg = NET_CMSG_NXTHDR(&server_msg, cmsg)) {
		if (cmsg->cmsg_level == NET_IPPROTO_UDP &&
		    cmsg->cmsg_type == ZSOCK_UDP_OPT_CMSG_MDS) {
			memcpy(&mds_rx, NET_CMSG_DATA(cmsg), sizeof(mds_rx));
			found = true;
			break;
		}
	}

	zassert_true(found, "missing UDP MDS control message");
	zassert_equal(mds_rx, mds_tx, "UDP MDS value mismatch");

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_udp_options_sendmsg_cmsg_multi)
{
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_sockaddr addr;
	struct net_msghdr msg = { 0 };
	struct net_msghdr server_msg = { 0 };
	struct net_iovec io_vector[1];
	struct net_cmsghdr *cmsg, *prevcmsg;
	struct net_udp_opt_time time_tx = {
		.tsval = 0x12345678U,
		.tsecr = 0x87654321U,
	};
	struct net_udp_opt_time time_rx = { 0 };
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(uint16_t)) +
				  NET_CMSG_SPACE(sizeof(uint32_t)) +
				  NET_CMSG_SPACE(sizeof(time_tx))];
	} cmsgbuf;
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(uint16_t)) +
				  NET_CMSG_SPACE(sizeof(uint32_t)) +
				  NET_CMSG_SPACE(sizeof(time_tx))];
	} server_cmsgbuf;
	uint16_t mds_tx = 1100U, mds_rx = 0U, mds_sock = 0U;
	uint32_t req_tx = 0x11223344U, req_rx = 0U;
	net_socklen_t addrlen;
	net_socklen_t optlen;
	int client_sock, server_sock;
	bool found_mds = false;
	bool found_req = false;
	bool found_time = false;
	ssize_t sent;
	ssize_t recved;
	int rv;
	int zero = 0;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_OPTIONS);

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock, (struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock, (struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_setsockopt(client_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT,
			      &zero, sizeof(zero));
	zassert_equal(rv, 0, "clear UDP options failed (%d)", errno);

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = STRLEN(TEST_STR_SMALL);

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(mds_tx));
	cmsg->cmsg_level = NET_IPPROTO_UDP;
	cmsg->cmsg_type = ZSOCK_UDP_OPT_CMSG_MDS;
	memcpy(NET_CMSG_DATA(cmsg), &mds_tx, sizeof(mds_tx));

	cmsg = NET_CMSG_NXTHDR(&msg, cmsg);
	zassert_not_null(cmsg, "missing second cmsg slot");
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(req_tx));
	cmsg->cmsg_level = NET_IPPROTO_UDP;
	cmsg->cmsg_type = ZSOCK_UDP_OPT_CMSG_REQ;
	memcpy(NET_CMSG_DATA(cmsg), &req_tx, sizeof(req_tx));

	cmsg = NET_CMSG_NXTHDR(&msg, cmsg);
	zassert_not_null(cmsg, "missing third cmsg slot");
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(time_tx));
	cmsg->cmsg_level = NET_IPPROTO_UDP;
	cmsg->cmsg_type = ZSOCK_UDP_OPT_CMSG_TIME;
	memcpy(NET_CMSG_DATA(cmsg), &time_tx, sizeof(time_tx));

	sent = zsock_sendmsg(client_sock, &msg, 0);
	zassert_equal(sent, STRLEN(TEST_STR_SMALL), "sendmsg failed (%d)", errno);

	io_vector[0].iov_base = rx_buf;
	io_vector[0].iov_len = sizeof(rx_buf);
	addrlen = sizeof(addr);
	memset(&server_cmsgbuf, 0, sizeof(server_cmsgbuf));
	server_msg.msg_name = &addr;
	server_msg.msg_namelen = addrlen;
	server_msg.msg_iov = io_vector;
	server_msg.msg_iovlen = 1;
	server_msg.msg_control = &server_cmsgbuf.buf;
	server_msg.msg_controllen = sizeof(server_cmsgbuf.buf);

	clear_buf(rx_buf);
	recved = zsock_recvmsg(server_sock, &server_msg, 0);
	zassert_equal(recved, STRLEN(TEST_STR_SMALL), "recvmsg failed (%d)", errno);
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL),
			  "wrong payload");

	for (prevcmsg = NULL, cmsg = NET_CMSG_FIRSTHDR(&server_msg);
	     cmsg != NULL && prevcmsg != cmsg;
	     prevcmsg = cmsg, cmsg = NET_CMSG_NXTHDR(&server_msg, cmsg)) {
		if (cmsg->cmsg_level != NET_IPPROTO_UDP) {
			continue;
		}

		if (cmsg->cmsg_type == ZSOCK_UDP_OPT_CMSG_MDS) {
			memcpy(&mds_rx, NET_CMSG_DATA(cmsg), sizeof(mds_rx));
			found_mds = true;
		} else if (cmsg->cmsg_type == ZSOCK_UDP_OPT_CMSG_REQ) {
			memcpy(&req_rx, NET_CMSG_DATA(cmsg), sizeof(req_rx));
			found_req = true;
		} else if (cmsg->cmsg_type == ZSOCK_UDP_OPT_CMSG_TIME) {
			memcpy(&time_rx, NET_CMSG_DATA(cmsg), sizeof(time_rx));
			found_time = true;
		}
	}

	zassert_true(found_mds, "missing UDP MDS control message");
	zassert_true(found_req, "missing UDP REQ control message");
	zassert_true(found_time, "missing UDP TIME control message");
	zassert_equal(mds_rx, mds_tx, "UDP MDS mismatch");
	zassert_equal(req_rx, req_tx, "UDP REQ mismatch");
	zassert_equal(time_rx.tsval, time_tx.tsval, "UDP TIME tsval mismatch");
	zassert_equal(time_rx.tsecr, time_tx.tsecr, "UDP TIME tsecr mismatch");

	optlen = sizeof(mds_sock);
	rv = zsock_getsockopt(client_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_MDS,
			      &mds_sock, &optlen);
	zassert_equal(rv, 0, "getsockopt UDP_OPT_MDS failed (%d)", errno);
	zassert_equal(mds_sock, 0U, "per-packet MDS leaked into socket option");

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

#if defined(CONFIG_NET_UDP_OPTIONS_DPLPMTUD)
ZTEST(net_socket_udp, test_udp_options_dplpmtud_sockopt)
{
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	int client_sock, server_sock;
	net_socklen_t optlen;
	int optval;
	int rv;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_OPTIONS_DPLPMTUD);

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock, (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");
	rv = zsock_bind(client_sock, (struct net_sockaddr *)&client_addr, sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	/* The responder can be enabled on an unconnected (bound) socket. */
	optval = 1;
	rv = zsock_setsockopt(server_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_DPLPMTUD,
			      &optval, sizeof(optval));
	zassert_equal(rv, 0, "server enable DPLPMTUD failed (%d)", errno);

	optlen = sizeof(optval);
	optval = 0;
	rv = zsock_getsockopt(server_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_DPLPMTUD,
			      &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt DPLPMTUD failed (%d)", errno);
	zassert_equal(optval, 1, "DPLPMTUD not reported as enabled");

	/* APP_RESPOND get/set round-trips. */
	optval = 1;
	rv = zsock_setsockopt(server_sock, NET_IPPROTO_UDP,
			      ZSOCK_UDP_OPT_DPLPMTUD_APP_RESPOND, &optval, sizeof(optval));
	zassert_equal(rv, 0, "set APP_RESPOND failed (%d)", errno);

	optlen = sizeof(optval);
	optval = 0;
	rv = zsock_getsockopt(server_sock, NET_IPPROTO_UDP,
			      ZSOCK_UDP_OPT_DPLPMTUD_APP_RESPOND, &optval, &optlen);
	zassert_equal(rv, 0, "get APP_RESPOND failed (%d)", errno);
	zassert_equal(optval, 1, "APP_RESPOND not reported as set");

	/* The prober can be enabled on a connected socket. */
	rv = zsock_connect(client_sock, (struct net_sockaddr *)&server_addr,
			   sizeof(server_addr));
	zassert_equal(rv, 0, "client connect failed (%d)", errno);

	optval = 1;
	rv = zsock_setsockopt(client_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_DPLPMTUD,
			      &optval, sizeof(optval));
	zassert_equal(rv, 0, "client enable DPLPMTUD failed (%d)", errno);

	/* Disabling clears the enabled state. */
	optval = 0;
	rv = zsock_setsockopt(client_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_DPLPMTUD,
			      &optval, sizeof(optval));
	zassert_equal(rv, 0, "disable DPLPMTUD failed (%d)", errno);

	optlen = sizeof(optval);
	optval = 1;
	rv = zsock_getsockopt(client_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_DPLPMTUD,
			      &optval, &optlen);
	zassert_equal(rv, 0, "getsockopt DPLPMTUD failed (%d)", errno);
	zassert_equal(optval, 0, "DPLPMTUD not reported as disabled");

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_udp_options_dplpmtud_responder_echo)
{
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_sockaddr addr;
	struct net_msghdr msg = { 0 };
	struct net_msghdr rmsg = { 0 };
	struct net_iovec io_vector[1];
	struct net_cmsghdr *cmsg, *prevcmsg;
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(uint32_t))];
	} cmsgbuf;
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(uint32_t))];
	} rcmsgbuf;
	uint32_t req_token = 0xabcd1234U;
	uint32_t res_token = 0U;
	net_socklen_t addrlen;
	int client_sock, server_sock;
	bool found = false;
	ssize_t sent, recved;
	int optval;
	int rv;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_OPTIONS_DPLPMTUD);

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock, (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");
	rv = zsock_bind(client_sock, (struct net_sockaddr *)&client_addr, sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	/* Enable the DPLPMTUD responder on the server. */
	optval = 1;
	rv = zsock_setsockopt(server_sock, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_DPLPMTUD,
			      &optval, sizeof(optval));
	zassert_equal(rv, 0, "server enable DPLPMTUD failed (%d)", errno);

	/* The client sends a datagram carrying an application-supplied REQ. */
	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = STRLEN(TEST_STR_SMALL);
	memset(&cmsgbuf, 0, sizeof(cmsgbuf));
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(req_token));
	cmsg->cmsg_level = NET_IPPROTO_UDP;
	cmsg->cmsg_type = ZSOCK_UDP_OPT_CMSG_REQ;
	memcpy(NET_CMSG_DATA(cmsg), &req_token, sizeof(req_token));

	sent = zsock_sendmsg(client_sock, &msg, 0);
	zassert_equal(sent, STRLEN(TEST_STR_SMALL), "sendmsg failed (%d)", errno);

	/* Drain the datagram on the server; the RES echo was generated during
	 * its reception, independently of the application.
	 */
	clear_buf(rx_buf);
	recved = zsock_recv(server_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, STRLEN(TEST_STR_SMALL), "server recv failed (%zd)", recved);

	/* The client receives the auto-generated RES echo. */
	io_vector[0].iov_base = rx_buf;
	io_vector[0].iov_len = sizeof(rx_buf);
	addrlen = sizeof(addr);
	memset(&rcmsgbuf, 0, sizeof(rcmsgbuf));
	rmsg.msg_name = &addr;
	rmsg.msg_namelen = addrlen;
	rmsg.msg_iov = io_vector;
	rmsg.msg_iovlen = 1;
	rmsg.msg_control = &rcmsgbuf.buf;
	rmsg.msg_controllen = sizeof(rcmsgbuf.buf);

	clear_buf(rx_buf);
	recved = zsock_recvmsg(client_sock, &rmsg, 0);
	zassert_true(recved >= 0, "client recvmsg failed (%d)", errno);

	for (prevcmsg = NULL, cmsg = NET_CMSG_FIRSTHDR(&rmsg);
	     cmsg != NULL && prevcmsg != cmsg;
	     prevcmsg = cmsg, cmsg = NET_CMSG_NXTHDR(&rmsg, cmsg)) {
		if (cmsg->cmsg_level == NET_IPPROTO_UDP &&
		    cmsg->cmsg_type == ZSOCK_UDP_OPT_CMSG_RES) {
			memcpy(&res_token, NET_CMSG_DATA(cmsg), sizeof(res_token));
			found = true;
			break;
		}
	}

	zassert_true(found, "no RES echo received from responder");
	zassert_equal(res_token, req_token, "echoed RES token mismatch (0x%x != 0x%x)",
		      res_token, req_token);

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}
#endif /* CONFIG_NET_UDP_OPTIONS_DPLPMTUD */

static void comm_sendmsg_with_txtime(int client_sock,
				     struct net_sockaddr *client_addr,
				     net_socklen_t client_addrlen,
				     const struct net_msghdr *client_msg)
{
	ssize_t sent;
	int len, i;

	zassert_not_null(client_addr, "null client addr");

	/*
	 * Test client -> server sending
	 */

	sent = zsock_sendmsg(client_sock, client_msg, 0);
	zassert_true(sent > 0, "sendmsg failed (%d)", -errno);

	for (i = 0, len = 0; i < client_msg->msg_iovlen; i++) {
		len += client_msg->msg_iov[i].iov_len;
	}

	zassert_equal(sent, len, "iovec len (%d) vs sent (%zd)", len, sent);
}

/* In order to verify that the network device driver is able to receive
 * the TXTIME option, create a separate network device and catch the packets
 * we are sending.
 */
struct eth_fake_context {
	struct net_if *iface;
	uint8_t mac_address[6];
};

static struct eth_fake_context eth_fake_data = {
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	.mac_address = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x00 },
};
static ZTEST_BMEM struct net_sockaddr_in6 udp_server_addr;

/* The semaphore is there to wait the data to be received. */
static ZTEST_BMEM struct sys_sem wait_data;

static struct net_if *eth_iface;
static struct net_if *lo0;
static ZTEST_BMEM bool test_started;
static bool bcast_test_started;
static struct net_in_addr bcast_test_dst;
static K_SEM_DEFINE(bcast_sent, 0, 1);
static ZTEST_BMEM bool test_failed;
static struct net_in6_addr my_addr1 = { { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in_addr my_addr2 = { { { 192, 0, 2, 2 } } };
static struct net_in6_addr my_addr3 = { { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x3 } } };
static struct net_in6_addr my_mcast_addr1 = { { { 0xff, 0x01, 0, 0, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in_addr my_mcast_addr2 = { { { 224, 0, 0, 2 } } };
static struct net_linkaddr server_link_addr = {
	.addr = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 },
	.len = NET_ETH_ADDR_LEN,
};
#define MY_IPV6_ADDR_ETH   "2001:db8:100::1"
#define PEER_IPV6_ADDR_ETH "2001:db8:100::2"
#define TEST_TXTIME INT64_MAX
#define WAIT_TIME K_MSEC(250)
#define WAIT_TIME_LONG K_MSEC(1000)

static void eth_fake_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct eth_fake_context *ctx = dev->data;

	ctx->iface = iface;

	net_if_set_link_addr(iface, ctx->mac_address,
			     sizeof(ctx->mac_address),
			     NET_LINK_ETHERNET);

	ethernet_init(iface);
}

/* Match the datagram sent by test_so_broadcast */
static bool is_test_broadcast(struct net_pkt *pkt)
{
	struct {
		struct net_eth_hdr eth;
		struct net_ipv4_hdr ip;
		struct net_udp_hdr udp;
		uint8_t payload[sizeof(TEST_STR_SMALL) - 1];
	} __packed frame;

	net_pkt_cursor_init(pkt);

	if (net_pkt_read(pkt, &frame, sizeof(frame)) < 0) {
		return false;
	}

	return net_eth_is_addr_broadcast(&frame.eth.dst) &&
	       net_ntohs(frame.eth.type) == NET_ETH_PTYPE_IP &&
	       frame.ip.vhl == 0x45 &&
	       frame.ip.proto == NET_IPPROTO_UDP &&
	       net_ipv4_addr_cmp_raw(frame.ip.dst, bcast_test_dst.s4_addr) &&
	       net_ntohs(frame.udp.dst_port) == SERVER_PORT &&
	       net_ntohs(frame.udp.len) == sizeof(frame.udp) + sizeof(frame.payload) &&
	       memcmp(frame.payload, TEST_STR_SMALL, sizeof(frame.payload)) == 0;
}

static int eth_fake_send(const struct device *dev, struct net_pkt *pkt)
{
	net_time_t txtime;

	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	if (bcast_test_started) {
		if (is_test_broadcast(pkt)) {
			k_sem_give(&bcast_sent);
		}

		return 0;
	}

	if (!test_started) {
		return 0;
	}

	txtime = net_pkt_timestamp_ns(pkt);
	if (txtime != TEST_TXTIME) {
		test_failed = true;
	} else {
		test_failed = false;
	}

	(void)sys_sem_give(&wait_data);

	return 0;
}

static DEVICE_API(ethernet, eth_fake_api_funcs) = {
	.iface_api.init = eth_fake_iface_init,
	.send = eth_fake_send,
};

ETH_NET_DEVICE_INIT(eth_fake, "eth_fake", NULL, NULL, &eth_fake_data, NULL,
		    CONFIG_ETH_INIT_PRIORITY, &eth_fake_api_funcs, NET_ETH_MTU);

static void iface_cb(struct net_if *iface, void *user_data)
{
	struct net_if **my_iface = user_data;

	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		if (iface == NET_IF_GET(eth_fake, 0)) {
			*my_iface = iface;
		}
	}

	if (net_if_l2(iface) == &NET_L2_GET_NAME(DUMMY)) {
		lo0 = iface;
		net_if_set_default(iface);
	}
}

enum bcast_send {
	BCAST_SENDTO,
	BCAST_SENDMSG,
	BCAST_SEND_CONNECTED,
	BCAST_SENDMSG_CONNECTED,
};

static void test_broadcast_send(int sock, enum bcast_send how, const struct net_in_addr *dst,
				bool allowed)
{
	struct net_sockaddr_in bcast_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
		.sin_addr = *dst,
	};
	struct net_iovec io_vector = {
		.iov_base = TEST_STR_SMALL,
		.iov_len = strlen(TEST_STR_SMALL),
	};
	struct net_msghdr msg = {
		.msg_iov = &io_vector,
		.msg_iovlen = 1,
	};
	int rv;

	bcast_test_dst = *dst;

	switch (how) {
	case BCAST_SENDTO:
		rv = zsock_sendto(sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
				  (struct net_sockaddr *)&bcast_addr, sizeof(bcast_addr));
		break;
	case BCAST_SENDMSG:
		msg.msg_name = &bcast_addr;
		msg.msg_namelen = sizeof(bcast_addr);
		__fallthrough;
	case BCAST_SENDMSG_CONNECTED:
		rv = zsock_sendmsg(sock, &msg, 0);
		break;
	case BCAST_SEND_CONNECTED:
		rv = zsock_send(sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
		break;
	default:
		zassert_unreachable();
		return;
	}

	if (allowed) {
		zexpect_equal(rv, strlen(TEST_STR_SMALL), "send %d failed (%d)", how, errno);

		rv = k_sem_take(&bcast_sent, WAIT_TIME);
		zexpect_equal(rv, 0, "broadcast %d not sent to the network", how);
	} else {
		zexpect_equal(rv, -1, "send %d succeeded", how);
		zexpect_equal(errno, EACCES, "wrong errno (%d)", errno);

		rv = k_sem_take(&bcast_sent, K_MSEC(50));
		zexpect_equal(rv, -EAGAIN, "broadcast %d sent to the network", how);
	}
}

static void test_broadcast_flag(int sock, int flag)
{
	int optval = flag;
	net_socklen_t optsize = sizeof(optval);
	int rv;

	rv = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);

	optval = !flag;
	rv = zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &optval, &optsize);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, flag, "broadcast flag not updated");
}

static int test_broadcast_socket(void)
{
	struct net_sockaddr_in bind_addr = {
		.sin_family = NET_AF_INET,
		.sin_addr = my_addr2,
	};
	int sock, rv;

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket open failed");

	/* Send from the Ethernet interface, loopback carries no broadcast */
	rv = zsock_bind(sock, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
	zassert_equal(rv, 0, "bind failed (%d)", errno);

	return sock;
}

static void test_broadcast_unconnected(const struct net_in_addr *dst)
{
	bool initial = IS_ENABLED(CONFIG_NET_INITIAL_SO_BROADCAST);
	int sock = test_broadcast_socket();

	test_broadcast_send(sock, BCAST_SENDTO, dst, initial);
	test_broadcast_send(sock, BCAST_SENDMSG, dst, initial);

	test_broadcast_flag(sock, 0);
	test_broadcast_send(sock, BCAST_SENDTO, dst, false);
	test_broadcast_send(sock, BCAST_SENDMSG, dst, false);

	test_broadcast_flag(sock, 1);
	test_broadcast_send(sock, BCAST_SENDTO, dst, true);
	test_broadcast_send(sock, BCAST_SENDMSG, dst, true);

	zassert_ok(zsock_close(sock), "close failed");
}

static void test_broadcast_connect(int sock, const struct net_in_addr *dst, int expected_errno)
{
	struct net_sockaddr_in bcast_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
		.sin_addr = *dst,
	};
	int rv;

	rv = zsock_connect(sock, (struct net_sockaddr *)&bcast_addr, sizeof(bcast_addr));

	if (expected_errno == 0) {
		zassert_equal(rv, 0, "connect failed (%d)", errno);
	} else {
		zassert_equal(rv, -1, "connect succeeded");
		zassert_equal(errno, expected_errno, "wrong errno (%d)", errno);
	}
}

static void test_broadcast_connected(const struct net_in_addr *dst)
{
	int sock = test_broadcast_socket();

	test_broadcast_flag(sock, 0);
	test_broadcast_connect(sock, dst, EACCES);

	test_broadcast_flag(sock, 1);
	test_broadcast_connect(sock, dst, 0);
	test_broadcast_send(sock, BCAST_SEND_CONNECTED, dst, true);
	test_broadcast_send(sock, BCAST_SENDMSG_CONNECTED, dst, true);

	/* The flag also applies to a socket that is already connected */
	test_broadcast_flag(sock, 0);
	test_broadcast_send(sock, BCAST_SEND_CONNECTED, dst, false);
	test_broadcast_send(sock, BCAST_SENDMSG_CONNECTED, dst, false);

	zassert_ok(zsock_close(sock), "close failed");
}

/* The interface of an unbound socket is not known, so the subnet broadcast
 * address of any interface is refused.
 */
static void test_broadcast_unbound(const struct net_in_addr *subnet_bcast)
{
	int sock;

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket open failed");

	test_broadcast_flag(sock, 0);
	test_broadcast_connect(sock, net_ipv4_broadcast_address(), EACCES);
	test_broadcast_connect(sock, subnet_bcast, EACCES);

	zassert_ok(zsock_close(sock), "close failed");
}

/* The subnet broadcast address of the Ethernet interface is an ordinary
 * address for a socket that sends through the loopback interface.
 */
static void test_broadcast_other_iface(const struct net_in_addr *subnet_bcast)
{
	struct net_sockaddr_in bind_addr = {
		.sin_family = NET_AF_INET,
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};
	int sock, rv;

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket open failed");

	rv = zsock_bind(sock, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
	zassert_equal(rv, 0, "bind failed (%d)", errno);

	test_broadcast_flag(sock, 0);
	test_broadcast_connect(sock, net_ipv4_broadcast_address(), EACCES);
	test_broadcast_connect(sock, subnet_bcast, 0);

	rv = zsock_send(sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(rv, strlen(TEST_STR_SMALL), "send failed (%d)", errno);

	zassert_ok(zsock_close(sock), "close failed");
}

static void test_broadcast_mapped(const struct net_in_addr *dst)
{
	struct net_sockaddr_in6 mapped_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(SERVER_PORT),
	};
	int sock, rv;

	if (!IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6)) {
		return;
	}

	net_ipv6_addr_create_v4_mapped(dst, &mapped_addr.sin6_addr);

	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket open failed");

	test_broadcast_flag(sock, 0);

	rv = zsock_connect(sock, (struct net_sockaddr *)&mapped_addr, sizeof(mapped_addr));
	zassert_equal(rv, -1, "connect succeeded");
	zassert_equal(errno, EACCES, "wrong errno (%d)", errno);

	rv = zsock_sendto(sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
			  (struct net_sockaddr *)&mapped_addr, sizeof(mapped_addr));
	zassert_equal(rv, -1, "sendto succeeded");
	zassert_equal(errno, EACCES, "wrong errno (%d)", errno);

	zassert_ok(zsock_close(sock), "close failed");
}

ZTEST(net_socket_udp, test_so_broadcast)
{
	/* my_addr2 has the default /24 netmask */
	struct net_in_addr subnet_bcast = { { { 192, 0, 2, 255 } } };
	int sock, rv;
	int optval;
	net_socklen_t optsize = sizeof(optval);

	BUILD_ASSERT(CONFIG_NET_IPV4_DEFAULT_NETMASK == 24);

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket open failed");

	rv = zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &optval, &optsize);
	zassert_equal(rv, 0, "getsockopt failed (%d)", errno);
	zassert_equal(optval, IS_ENABLED(CONFIG_NET_INITIAL_SO_BROADCAST),
		      "wrong broadcast flag on a new socket");
	zassert_equal(optsize, sizeof(optval), "getsockopt got invalid size");

	zassert_ok(zsock_close(sock), "close failed");

	k_sem_reset(&bcast_sent);
	bcast_test_started = true;

	test_broadcast_unconnected(net_ipv4_broadcast_address());
	test_broadcast_unconnected(&subnet_bcast);
	test_broadcast_connected(net_ipv4_broadcast_address());
	test_broadcast_connected(&subnet_bcast);
	test_broadcast_unbound(&subnet_bcast);
	test_broadcast_other_iface(&subnet_bcast);
	test_broadcast_mapped(net_ipv4_broadcast_address());
	test_broadcast_mapped(&subnet_bcast);
}

ZTEST_USER(net_socket_udp, test_v6_sendmsg_with_txtime)
{
	int rv;
	int client_sock;
	int optval;
	net_time_t txtime;
	struct net_sockaddr_in6 client_addr;
	struct net_msghdr msg;
	struct net_cmsghdr *cmsg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(uint64_t))];
	} cmsgbuf;

	/* Just flush the semaphore */
	(void)sys_sem_take(&wait_data, K_NO_WAIT);

	prepare_sock_udp_v6(MY_IPV6_ADDR_ETH, ANY_PORT, &client_sock, &client_addr);

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &udp_server_addr;
	msg.msg_namelen = sizeof(udp_server_addr);

	txtime = TEST_TXTIME;

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(txtime));
	cmsg->cmsg_level = ZSOCK_SOL_SOCKET;
	cmsg->cmsg_type = ZSOCK_SCM_TXTIME;
	*(net_time_t *)NET_CMSG_DATA(cmsg) = txtime;

	optval = true;
	rv = zsock_setsockopt(client_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_TXTIME, &optval,
			      sizeof(optval));

	test_started = true;

	comm_sendmsg_with_txtime(client_sock,
				 (struct net_sockaddr *)&client_addr,
				 sizeof(client_addr),
				 &msg);

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");

	if (sys_sem_take(&wait_data, WAIT_TIME) != 0) {
		zassert_true(false, "Timeout DNS query not received");
	}

	zassert_false(test_failed, "Invalid txtime received");

	test_started = false;
}

void test_msg_trunc(int sock_c, int sock_s, struct net_sockaddr *addr_c,
		    net_socklen_t addrlen_c, struct net_sockaddr *addr_s,
		    net_socklen_t addrlen_s)
{
	int rv;
	uint8_t str_buf[sizeof(TEST_STR_SMALL) - 1];

	rv = zsock_bind(sock_s, addr_s, addrlen_s);
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(sock_c, addr_c, addrlen_c);
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_connect(sock_c, addr_s, addrlen_s);
	zassert_equal(rv, 0, "connect failed");

	/* MSG_TRUNC */

	rv = zsock_send(sock_c, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0);
	zassert_equal(rv, sizeof(TEST_STR_SMALL) - 1, "send failed");

	memset(str_buf, 0, sizeof(str_buf));
	rv = zsock_recv(sock_s, str_buf, 2, ZSOCK_MSG_TRUNC);
	zassert_equal(rv, sizeof(TEST_STR_SMALL) - 1, "MSG_TRUNC flag failed");
	zassert_mem_equal(str_buf, TEST_STR_SMALL, 2, "invalid rx data");
	zassert_equal(str_buf[2], 0, "received more than requested");

	/* The remaining data should've been discarded */
	rv = zsock_recv(sock_s, str_buf, sizeof(str_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, -1, "consecutive recv should've failed");
	zassert_equal(errno, EAGAIN, "incorrect errno value");

	/* MSG_TRUNC & MSG_PEEK combo */

	rv = zsock_send(sock_c, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0);
	zassert_equal(rv, sizeof(TEST_STR_SMALL) - 1, "send failed");

	memset(str_buf, 0, sizeof(str_buf));
	rv = zsock_recv(sock_s, str_buf, 2, ZSOCK_MSG_TRUNC | ZSOCK_MSG_PEEK);
	zassert_equal(rv, sizeof(TEST_STR_SMALL) - 1, "MSG_TRUNC flag failed");

	/* The packet should still be available due to MSG_PEEK */
	rv = zsock_recv(sock_s, str_buf, sizeof(str_buf), ZSOCK_MSG_TRUNC);
	zassert_equal(rv, sizeof(TEST_STR_SMALL) - 1,
		      "recv after MSG_PEEK failed");
	zassert_mem_equal(str_buf, BUF_AND_SIZE(TEST_STR_SMALL),
			  "invalid rx data");

	rv = zsock_close(sock_c);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock_s);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v4_msg_trunc)
{
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	test_msg_trunc(client_sock, server_sock,
		       (struct net_sockaddr *)&client_addr, sizeof(client_addr),
		       (struct net_sockaddr *)&server_addr, sizeof(server_addr));
}

ZTEST(net_socket_udp, test_v6_msg_trunc)
{
	int client_sock;
	int server_sock;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	test_msg_trunc(client_sock, server_sock,
		       (struct net_sockaddr *)&client_addr, sizeof(client_addr),
		       (struct net_sockaddr *)&server_addr, sizeof(server_addr));
}

static void test_dgram_overflow(int sock_c, int sock_s,
				struct net_sockaddr *addr_c, net_socklen_t addrlen_c,
				struct net_sockaddr *addr_s, net_socklen_t addrlen_s,
				const void *buf, size_t buf_size)
{
	int rv;

	rv = zsock_bind(sock_s, addr_s, addrlen_s);
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(sock_c, addr_c, addrlen_c);
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_connect(sock_c, addr_s, addrlen_s);
	zassert_equal(rv, 0, "connect failed");

	rv = zsock_send(sock_c, buf, buf_size, 0);
	zassert_equal(rv, -1, "send succeeded");
	zassert_equal(errno, ENOMEM, "incorrect errno value");

	rv = zsock_close(sock_c);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock_s);
	zassert_equal(rv, 0, "close failed");
}

static void test_dgram_fragmented(int sock_c, int sock_s,
				  struct net_sockaddr *addr_c, net_socklen_t addrlen_c,
				  struct net_sockaddr *addr_s, net_socklen_t addrlen_s,
				  const void *buf, size_t buf_size)
{
	int rv;

	rv = zsock_bind(sock_s, addr_s, addrlen_s);
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(sock_c, addr_c, addrlen_c);
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_connect(sock_c, addr_s, addrlen_s);
	zassert_equal(rv, 0, "connect failed");

	rv = zsock_send(sock_c, buf, buf_size, 0);
	zassert_equal(rv, buf_size, "send failed");

	memset(rx_buf, 0, sizeof(rx_buf));
	rv = zsock_recv(sock_s, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(rv, buf_size, "recv failed");
	zassert_mem_equal(rx_buf, buf, buf_size, "wrong data");

	rv = zsock_close(sock_c);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock_s);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v4_dgram_overflow)
{
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	test_dgram_overflow(client_sock, server_sock,
			    (struct net_sockaddr *)&client_addr, sizeof(client_addr),
			    (struct net_sockaddr *)&server_addr, sizeof(server_addr),
			    test_str_all_tx_bufs, NET_ETH_MTU + 1);
}

ZTEST(net_socket_udp, test_v6_dgram_fragmented_or_overflow)
{
	int client_sock;
	int server_sock;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	if (IS_ENABLED(CONFIG_NET_IPV6_FRAGMENT)) {
		test_dgram_fragmented(client_sock, server_sock,
				      (struct net_sockaddr *)&client_addr, sizeof(client_addr),
				      (struct net_sockaddr *)&server_addr, sizeof(server_addr),
				      test_str_all_tx_bufs, NET_ETH_MTU + 1);
	} else {
		test_dgram_overflow(client_sock, server_sock,
				    (struct net_sockaddr *)&client_addr, sizeof(client_addr),
				    (struct net_sockaddr *)&server_addr, sizeof(server_addr),
				    test_str_all_tx_bufs, NET_ETH_MTU + 1);
	}
}

ZTEST(net_socket_udp, test_v6_dgram_overflow)
{
	int client_sock;
	int server_sock;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	test_dgram_overflow(client_sock, server_sock,
			    (struct net_sockaddr *)&client_addr, sizeof(client_addr),
			    (struct net_sockaddr *)&server_addr, sizeof(server_addr),
			    BUF_AND_SIZE(test_str_all_tx_bufs));
}

static void test_dgram_connected(int sock_c, int sock_s1, int sock_s2,
				 struct net_sockaddr *addr_c, net_socklen_t addrlen_c,
				 struct net_sockaddr *addr_s1, net_socklen_t addrlen_s1,
				 struct net_sockaddr *addr_s2, net_socklen_t addrlen_s2)
{
	uint8_t tx_buf = 0xab;
	uint8_t rx_buf;
	int rv;

	rv = zsock_bind(sock_c, addr_c, addrlen_c);
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_bind(sock_s1, addr_s1, addrlen_s1);
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(sock_s2, addr_s2, addrlen_s2);
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_connect(sock_c, addr_s1, addrlen_s1);
	zassert_equal(rv, 0, "connect failed");

	/* Verify that a datagram can be received from the connected address */
	rv = zsock_sendto(sock_s1, &tx_buf, sizeof(tx_buf), 0, addr_c, addrlen_c);
	zassert_equal(rv, sizeof(tx_buf), "send failed %d", errno);

	/* Give the packet a chance to go through the net stack */
	k_msleep(10);

	rx_buf = 0;
	rv = zsock_recv(sock_c, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, sizeof(rx_buf), "recv failed");
	zassert_equal(rx_buf, tx_buf, "wrong data");

	/* Verify that a datagram is not received from other address */
	rv = zsock_sendto(sock_s2, &tx_buf, sizeof(tx_buf), 0, addr_c, addrlen_c);
	zassert_equal(rv, sizeof(tx_buf), "send failed");

	/* Give the packet a chance to go through the net stack */
	k_msleep(10);

	rv = zsock_recv(sock_c, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, -1, "recv should've failed");
	zassert_equal(errno, EAGAIN, "incorrect errno");

	rv = zsock_close(sock_c);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock_s1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock_s2);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v4_dgram_connected)
{
	int client_sock;
	int server_sock_1;
	int server_sock_2;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr_1;
	struct net_sockaddr_in server_addr_2;

	prepare_sock_udp_v4(MY_IPV4_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock_1, &server_addr_1);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT + 1, &server_sock_2, &server_addr_2);

	test_dgram_connected(client_sock, server_sock_1, server_sock_2,
			     (struct net_sockaddr *)&client_addr, sizeof(client_addr),
			     (struct net_sockaddr *)&server_addr_1, sizeof(server_addr_1),
			     (struct net_sockaddr *)&server_addr_2, sizeof(server_addr_2));
}

ZTEST(net_socket_udp, test_v6_dgram_connected)
{
	int client_sock;
	int server_sock_1;
	int server_sock_2;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr_1;
	struct net_sockaddr_in6 server_addr_2;

	prepare_sock_udp_v6(MY_IPV6_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock_1, &server_addr_1);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT + 1, &server_sock_2, &server_addr_2);

	test_dgram_connected(client_sock, server_sock_1, server_sock_2,
			     (struct net_sockaddr *)&client_addr, sizeof(client_addr),
			     (struct net_sockaddr *)&server_addr_1, sizeof(server_addr_1),
			     (struct net_sockaddr *)&server_addr_2, sizeof(server_addr_2));
}

ZTEST_USER(net_socket_udp, test_recvmsg_invalid)
{
	struct net_msghdr msg;
	struct net_sockaddr_in6 server_addr;
	struct net_cmsghdr *cmsg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;
	int ret;

	/* Userspace is needed for this test */
	Z_TEST_SKIP_IFNDEF(CONFIG_USERSPACE);

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	ret = zsock_recvmsg(0, NULL, 0);
	zassert_true(ret < 0 && errno == EINVAL, "Wrong errno (%d)", errno);

	/* Set various pointers to NULL or invalid value which should cause failure */
	memset(&msg, 0, sizeof(msg));
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	ret = zsock_recvmsg(0, &msg, 0);
	zassert_true(ret < 0, "recvmsg() succeed");

	msg.msg_control = &cmsgbuf.buf;

	ret = zsock_recvmsg(0, &msg, 0);
	zassert_true(ret < 0 && errno == ENOMEM, "Wrong errno (%d)", errno);

	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = (void *)1;
	msg.msg_namelen = sizeof(server_addr);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
	cmsg->cmsg_level = ZSOCK_SOL_SOCKET;
	cmsg->cmsg_type = 1122;
	*(int *)NET_CMSG_DATA(cmsg) = 42;

	ret = zsock_recvmsg(0, &msg, 0);
	zassert_true(ret < 0, "recvmsg() succeed");
}

static void comm_sendmsg_recvmsg(int client_sock,
				 struct net_sockaddr *client_addr,
				 net_socklen_t client_addrlen,
				 const struct net_msghdr *client_msg,
				 int server_sock,
				 struct net_sockaddr *server_addr,
				 net_socklen_t server_addrlen,
				 struct net_msghdr *msg,
				 void *cmsgbuf, int cmsgbuf_len,
				 bool expect_control_data)
{
#define MAX_BUF_LEN 64
#define SMALL_BUF_LEN (sizeof(TEST_STR_SMALL) - 1 - 2)
	char buf[MAX_BUF_LEN];
	char buf2[SMALL_BUF_LEN];
	struct net_iovec io_vector[2];
	ssize_t sent;
	ssize_t recved;
	struct net_sockaddr addr;
	net_socklen_t addrlen = server_addrlen;
	int len, i;

	zassert_not_null(client_addr, "null client addr");
	zassert_not_null(server_addr, "null server addr");

	/*
	 * Test client -> server sending
	 */

	sent = zsock_sendmsg(client_sock, client_msg, 0);
	zassert_true(sent > 0, "sendmsg failed, %s (%d)", strerror(errno), -errno);

	/* One negative test with invalid msg_iov */
	memset(msg, 0, sizeof(*msg));
	recved = zsock_recvmsg(server_sock, msg, 0);
	zassert_true(recved < 0 && errno == ENOMEM, "Wrong errno (%d)", errno);

	for (i = 0, len = 0; i < client_msg->msg_iovlen; i++) {
		len += client_msg->msg_iov[i].iov_len;
	}

	zassert_equal(sent, len, "iovec len (%d) vs sent (%zd)", len, sent);

	/* Test first with one iovec */
	io_vector[0].iov_base = buf;
	io_vector[0].iov_len = sizeof(buf);

	memset(msg, 0, sizeof(*msg));
	if (cmsgbuf != NULL) {
		memset(cmsgbuf, 0, cmsgbuf_len);
	}
	msg->msg_control = cmsgbuf;
	msg->msg_controllen = cmsgbuf_len;
	msg->msg_iov = io_vector;
	msg->msg_iovlen = 1;
	msg->msg_name = &addr;
	msg->msg_namelen = addrlen;

	/* Test recvmsg(MSG_PEEK) */
	recved = zsock_recvmsg(server_sock, msg, ZSOCK_MSG_PEEK);
	zassert_true(recved > 0, "recvmsg fail, %s (%d)", strerror(errno), -errno);
	zassert_equal(recved, len, "unexpected received bytes (%zd vs %d)",
		      recved, len);
	zassert_equal(sent, recved, "sent(%zd)/received(%zd) mismatch",
		      sent, recved);
	zassert_equal(msg->msg_iovlen, 1, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg->msg_iov[0].iov_len, sizeof(buf),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(buf, TEST_STR_SMALL, len,
			  "wrong data (%s)", rx_buf);
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Test normal recvmsg() */
	clear_buf(rx_buf);
	recved = zsock_recvmsg(server_sock, msg, 0);
	zassert_true(recved > 0, "recvfrom fail");
	zassert_equal(recved, len, "unexpected received bytes");
	zassert_equal(msg->msg_iovlen, 1, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg->msg_iov[0].iov_len, sizeof(buf),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(buf, TEST_STR_SMALL, len,
			  "wrong data (%s)", rx_buf);
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Control data should be empty */
	if (!expect_control_data) {
		zassert_equal(msg->msg_controllen, 0,
			      "We received control data (%u vs %zu)",
			      0U, msg->msg_controllen);
	}

	/* Check the client port */
	if (addr.sa_family == NET_AF_INET) {
		if (net_sin(client_addr)->sin_port != ANY_PORT) {
			zassert_equal(net_sin(client_addr)->sin_port,
				      net_sin(&addr)->sin_port,
				      "unexpected client port");
		}
	}

	if (addr.sa_family == NET_AF_INET6) {
		if (net_sin6(client_addr)->sin6_port != ANY_PORT) {
			zassert_equal(net_sin6(client_addr)->sin6_port,
				      net_sin6(&addr)->sin6_port,
				      "unexpected client port");
		}
	}

	/* Then send the message again and verify that we could receive
	 * the full message in smaller chunks too.
	 */
	sent = zsock_sendmsg(client_sock, client_msg, 0);
	zassert_true(sent > 0, "sendmsg failed (%d)", -errno);

	for (i = 0, len = 0; i < client_msg->msg_iovlen; i++) {
		len += client_msg->msg_iov[i].iov_len;
	}

	zassert_equal(sent, len, "iovec len (%d) vs sent (%zd)", len, sent);

	/* and then test with two iovec */
	io_vector[0].iov_base = buf2;
	io_vector[0].iov_len = sizeof(buf2);
	io_vector[1].iov_base = buf;
	io_vector[1].iov_len = sizeof(buf);

	memset(msg, 0, sizeof(*msg));
	if (cmsgbuf != NULL) {
		memset(cmsgbuf, 0, cmsgbuf_len);
	}
	msg->msg_control = cmsgbuf;
	msg->msg_controllen = cmsgbuf_len;
	msg->msg_iov = io_vector;
	msg->msg_iovlen = 2;
	msg->msg_name = &addr;
	msg->msg_namelen = addrlen;

	/* Test recvmsg(MSG_PEEK) */
	recved = zsock_recvmsg(server_sock, msg, ZSOCK_MSG_PEEK);
	zassert_true(recved >= 0, "recvfrom fail (errno %d)", errno);
	zassert_equal(recved, len,
		      "unexpected received bytes (%zd vs %d)", recved, len);
	zassert_equal(sent, recved, "sent(%zd)/received(%zd) mismatch",
		      sent, recved);

	zassert_equal(msg->msg_iovlen, 2, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg->msg_iov[0].iov_len, sizeof(buf2),
		      "recvmsg should not modify buffer length");
	zassert_equal(msg->msg_iov[1].iov_len, sizeof(buf),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(msg->msg_iov[0].iov_base, TEST_STR_SMALL, msg->msg_iov[0].iov_len,
			  "wrong data in %s", "iov[0]");
	zassert_mem_equal(msg->msg_iov[1].iov_base, &TEST_STR_SMALL[msg->msg_iov[0].iov_len],
			  len - msg->msg_iov[0].iov_len,
			  "wrong data in %s", "iov[1]");
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Test normal recvfrom() */
	recved = zsock_recvmsg(server_sock, msg, ZSOCK_MSG_PEEK);
	zassert_true(recved >= 0, "recvfrom fail (errno %d)", errno);
	zassert_equal(recved, len,
		      "unexpected received bytes (%zu vs %d)", recved, len);
	zassert_equal(sent, recved, "sent(%zu)/received(%zu) mismatch",
		      sent, recved);

	zassert_equal(msg->msg_iovlen, 2, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg->msg_iov[0].iov_len, sizeof(buf2),
		      "recvmsg should not modify buffer length");
	zassert_equal(msg->msg_iov[1].iov_len, sizeof(buf),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(msg->msg_iov[0].iov_base, TEST_STR_SMALL, msg->msg_iov[0].iov_len,
			  "wrong data in %s", "iov[0]");
	zassert_mem_equal(msg->msg_iov[1].iov_base, &TEST_STR_SMALL[msg->msg_iov[0].iov_len],
			  len - msg->msg_iov[0].iov_len,
			  "wrong data in %s", "iov[1]");
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Control data should be empty */
	if (!expect_control_data) {
		zassert_equal(msg->msg_controllen, 0,
			      "We received control data (%u vs %zu)",
			      0U, msg->msg_controllen);
	}

	/* Then check that the truncation flag is set correctly */
	sent = zsock_sendmsg(client_sock, client_msg, 0);
	zassert_true(sent > 0, "sendmsg failed (%d)", -errno);

	for (i = 0, len = 0; i < client_msg->msg_iovlen; i++) {
		len += client_msg->msg_iov[i].iov_len;
	}

	zassert_equal(sent, len, "iovec len (%d) vs sent (%zd)", len, sent);

	/* Test first with one iovec */
	io_vector[0].iov_base = buf2;
	io_vector[0].iov_len = sizeof(buf2);

	memset(msg, 0, sizeof(*msg));
	if (cmsgbuf != NULL) {
		memset(cmsgbuf, 0, cmsgbuf_len);
	}
	msg->msg_control = cmsgbuf;
	msg->msg_controllen = cmsgbuf_len;
	msg->msg_iov = io_vector;
	msg->msg_iovlen = 1;
	msg->msg_name = &addr;
	msg->msg_namelen = addrlen;

	/* Test recvmsg */
	recved = zsock_recvmsg(server_sock, msg, 0);
	zassert_true(recved > 0, "recvmsg fail, %s (%d)", strerror(errno), errno);
	zassert_equal(recved, sizeof(buf2),
		      "unexpected received bytes (%zu vs %zu)",
		      recved, sizeof(buf2));
	zassert_true(msg->msg_flags & ZSOCK_MSG_TRUNC, "Message not truncated");

	zassert_equal(msg->msg_iovlen, 1, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg->msg_iov[0].iov_len, sizeof(buf2),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(buf2, TEST_STR_SMALL, sizeof(buf2),
			  "wrong data (%s)", buf2);
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Control data should be empty */
	if (!expect_control_data) {
		zassert_equal(msg->msg_controllen, 0,
			      "We received control data (%u vs %zu)",
			      0U, msg->msg_controllen);
	}
}

ZTEST_USER(net_socket_udp, test_recvmsg_user)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_msghdr msg, server_msg;
	struct net_iovec io_vector[1];

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);

	comm_sendmsg_recvmsg(client_sock,
			     (struct net_sockaddr *)&client_addr,
			     sizeof(client_addr),
			     &msg,
			     server_sock,
			     (struct net_sockaddr *)&server_addr,
			     sizeof(server_addr),
			     &server_msg, NULL, 0, false);

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

static void run_ancillary_recvmsg_test(int client_sock,
				       struct net_sockaddr *client_addr,
				       int client_addr_len,
				       int server_sock,
				       struct net_sockaddr *server_addr,
				       int server_addr_len)
{
	int rv;
	int opt;
	int ifindex = 0;
	net_socklen_t optlen;
	struct net_sockaddr addr = { 0 };
	struct net_if *iface;
	struct net_msghdr msg;
	struct net_msghdr server_msg;
	struct net_iovec io_vector[1];
	struct net_cmsghdr *cmsg, *prevcmsg;
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(struct net_in6_pktinfo))];
	} cmsgbuf;
#define SMALL_BUF_LEN (sizeof(TEST_STR_SMALL) - 1 - 2)
	char buf[MAX_BUF_LEN];

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_CONTEXT_RECV_PKTINFO);

	rv = zsock_bind(server_sock, server_addr, server_addr_len);
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock, client_addr, client_addr_len);
	zassert_equal(rv, 0, "client bind failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = server_addr;
	msg.msg_namelen = server_addr_len;

	comm_sendmsg_recvmsg(client_sock,
			     client_addr,
			     client_addr_len,
			     &msg,
			     server_sock,
			     server_addr,
			     server_addr_len,
			     &server_msg,
			     &cmsgbuf.buf,
			     sizeof(cmsgbuf.buf),
			     true);

	for (prevcmsg = NULL, cmsg = NET_CMSG_FIRSTHDR(&server_msg);
	     cmsg != NULL && prevcmsg != cmsg;
	     prevcmsg = cmsg, cmsg = NET_CMSG_NXTHDR(&server_msg, cmsg)) {
		if (cmsg->cmsg_level == NET_IPPROTO_IP &&
		    cmsg->cmsg_type == ZSOCK_IP_PKTINFO) {
			net_sin(&addr)->sin_addr =
				((struct net_in_pktinfo *)NET_CMSG_DATA(cmsg))->ipi_addr;
			break;
		}
	}

	/* As we have not set the socket option, the address should not be set */
	if (server_addr->sa_family == NET_AF_INET) {
		zassert_equal(net_sin(&addr)->sin_addr.s_addr, NET_INADDR_ANY,
			      "Source address set!");
	}

	if (server_addr->sa_family == NET_AF_INET6) {
		zassert_true(net_sin6(&addr)->sin6_addr.s6_addr32[0] == 0 &&
			     net_sin6(&addr)->sin6_addr.s6_addr32[1] == 0 &&
			     net_sin6(&addr)->sin6_addr.s6_addr32[2] == 0 &&
			     net_sin6(&addr)->sin6_addr.s6_addr32[3] == 0,
			     "Source address set!");
	}

	opt = 1;
	optlen = sizeof(opt);
	if (server_addr->sa_family == NET_AF_INET) {
		rv = zsock_setsockopt(server_sock, NET_IPPROTO_IP,
				      ZSOCK_IP_PKTINFO, &opt, optlen);
	} else {
		rv = zsock_setsockopt(server_sock, NET_IPPROTO_IPV6,
				      ZSOCK_IPV6_RECVPKTINFO, &opt, optlen);
	}
	zassert_equal(rv, 0, "setsockopt failed (%d)", -errno);

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = server_addr;
	msg.msg_namelen = server_addr_len;

	comm_sendmsg_recvmsg(client_sock,
			     client_addr,
			     client_addr_len,
			     &msg,
			     server_sock,
			     server_addr,
			     server_addr_len,
			     &server_msg,
			     &cmsgbuf.buf,
			     sizeof(cmsgbuf.buf),
			     true);

	for (cmsg = NET_CMSG_FIRSTHDR(&server_msg); cmsg != NULL;
	     cmsg = NET_CMSG_NXTHDR(&server_msg, cmsg)) {
		if (cmsg->cmsg_level == NET_IPPROTO_IP &&
		    cmsg->cmsg_type == ZSOCK_IP_PKTINFO) {
			net_sin(&addr)->sin_addr =
				((struct net_in_pktinfo *)NET_CMSG_DATA(cmsg))->ipi_addr;
			ifindex = ((struct net_in_pktinfo *)NET_CMSG_DATA(cmsg))->ipi_ifindex;
			break;
		}

		if (cmsg->cmsg_level == NET_IPPROTO_IPV6 &&
		    cmsg->cmsg_type == ZSOCK_IPV6_PKTINFO) {
			net_ipaddr_copy(&net_sin6(&addr)->sin6_addr,
				   &((struct net_in6_pktinfo *)NET_CMSG_DATA(cmsg))->ipi6_addr);
			ifindex = ((struct net_in6_pktinfo *)NET_CMSG_DATA(cmsg))->ipi6_ifindex;
			break;
		}
	}

	if (server_addr->sa_family == NET_AF_INET) {
		zassert_equal(net_sin(&addr)->sin_addr.s_addr,
			      net_sin(server_addr)->sin_addr.s_addr,
			      "Source address not set properly!");
	}

	if (server_addr->sa_family == NET_AF_INET6) {
		zassert_mem_equal(&net_sin6(&addr)->sin6_addr,
				  &net_sin6(server_addr)->sin6_addr,
				  sizeof(struct net_in6_addr),
				  "Source address not set properly!");
	}

	if (!k_is_user_context()) {
		compiler_barrier();
		iface = net_if_get_default();
		zassert_equal(ifindex, net_if_get_by_iface(iface));
	}

	/* Make sure that the recvmsg() fails if control area is too small */
	rv = zsock_sendto(client_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			  server_addr, server_addr_len);
	zassert_equal(rv, STRLEN(TEST_STR_SMALL), "sendto failed (%d)", -errno);

	io_vector[0].iov_base = buf;
	io_vector[0].iov_len = sizeof(buf);

	memset(&msg, 0, sizeof(msg));
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = 1; /* making sure the control buf is always too small */
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;

	rv = zsock_recvmsg(server_sock, &msg, 0);
	zassert_true(rv, "recvmsg succeed (%d)", rv);

	zassert_true(msg.msg_flags & ZSOCK_MSG_CTRUNC, "Control message not truncated");

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST_USER(net_socket_udp, test_recvmsg_ancillary_ipv4_pktinfo_data_user)
{
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	int client_sock;
	int server_sock;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	run_ancillary_recvmsg_test(client_sock,
				   (struct net_sockaddr *)&client_addr,
				   sizeof(client_addr),
				   server_sock,
				   (struct net_sockaddr *)&server_addr,
				   sizeof(server_addr));
}

ZTEST_USER(net_socket_udp, test_recvmsg_ancillary_ipv6_pktinfo_data_user)
{
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;
	int client_sock;
	int server_sock;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	run_ancillary_recvmsg_test(client_sock,
				   (struct net_sockaddr *)&client_addr,
				   sizeof(client_addr),
				   server_sock,
				   (struct net_sockaddr *)&server_addr,
				   sizeof(server_addr));
}

static int bind_socket(int sock, struct net_if *iface)
{
	struct net_sockaddr_ll addr;

	memset(&addr, 0, sizeof(addr));

	addr.sll_ifindex = net_if_get_by_iface(iface);
	addr.sll_family = NET_AF_PACKET;

	return zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr));
}

static void test_check_ttl(int sock_c, int sock_s, int sock_p,
			   struct net_sockaddr *addr_c, net_socklen_t addrlen_c,
			   struct net_sockaddr *addr_s, net_socklen_t addrlen_s,
			   struct net_sockaddr *addr_sendto, net_socklen_t addrlen_sendto,
			   net_sa_family_t family, uint8_t expected_ttl,
			   uint8_t expected_mcast_ttl)
{
	uint8_t tx_buf = 0xab;
	uint8_t rx_buf;
	int ret, count = 10, opt;
#define IPV4_HDR_SIZE sizeof(struct net_ipv4_hdr)
#define IPV6_HDR_SIZE sizeof(struct net_ipv6_hdr)
#define UDP_HDR_SIZE sizeof(struct net_udp_hdr)
#define V4_HDR_SIZE (IPV4_HDR_SIZE + UDP_HDR_SIZE)
#define V6_HDR_SIZE (IPV6_HDR_SIZE + UDP_HDR_SIZE)
#define MAX_HDR_SIZE (IPV6_HDR_SIZE + UDP_HDR_SIZE)
	uint8_t data_to_receive[sizeof(tx_buf) + MAX_HDR_SIZE];
	struct net_sockaddr_ll src;
	net_socklen_t addrlen = sizeof(src);
	char ifname[CONFIG_NET_INTERFACE_NAME_LEN];
	struct net_ifreq ifreq = { 0 };
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 100000,
	};
#if defined(CONFIG_NET_STATISTICS)
	struct net_stats_ip ipv4_stats_before, ipv4_stats_after;
	struct net_stats_ip ipv6_stats_before, ipv6_stats_after;
#endif

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_INTERFACE_NAME);

	ret = zsock_bind(sock_c, addr_c, addrlen_c);
	zassert_equal(ret, 0, "client bind failed");

	ret = net_if_get_name(lo0, ifname, sizeof(ifname));
	zassert_true(ret > 0, "cannot get interface name (%d)", ret);

	strncpy(ifreq.ifr_name, ifname, sizeof(ifreq.ifr_name));
	ret = zsock_setsockopt(sock_c, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &ifreq,
			       sizeof(ifreq));
	zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", -errno);

	ret = zsock_connect(sock_c, addr_s, addrlen_s);
	zassert_equal(ret, 0, "connect failed");

	ret = zsock_setsockopt(sock_s, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO,
			       &timeo_optval, sizeof(timeo_optval));
	zassert_equal(ret, 0, "Cannot set receive timeout (%d)", -errno);

	while (count > 0) {
		ret = zsock_sendto(sock_c, &tx_buf, sizeof(tx_buf), 0,
				   addr_sendto, addrlen_sendto);
		zassert_equal(ret, sizeof(tx_buf), "send failed (%d)", -errno);

		ret = zsock_recv(sock_s, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
		if (ret > 0) {
			zassert_equal(ret, sizeof(rx_buf), "recv failed (%d)", ret);
			zassert_equal(rx_buf, tx_buf, "wrong data");
		}

		ret = zsock_recvfrom(sock_p, data_to_receive, sizeof(data_to_receive), 0,
				     (struct net_sockaddr *)&src, &addrlen);
		if (ret > 0) {
			int hdr_size = family == NET_AF_INET ?
				V4_HDR_SIZE : V6_HDR_SIZE;
			zassert_equal(ret, sizeof(tx_buf) + hdr_size,
				      "Cannot receive all data (%d vs %zd) (%d)",
				      ret, sizeof(tx_buf), -errno);
			zassert_mem_equal(&data_to_receive[hdr_size], &tx_buf,
					  sizeof(tx_buf),
					  "Sent and received buffers do not match");

			if (family == NET_AF_INET) {
				struct net_ipv4_hdr *ipv4 =
					(struct net_ipv4_hdr *)&data_to_receive[0];

				if (expected_ttl > 0) {
					zassert_equal(ipv4->ttl, expected_ttl,
						      "Invalid ttl (%d vs %d)",
						      ipv4->ttl, expected_ttl);
				} else if (expected_mcast_ttl > 0) {
					zassert_equal(ipv4->ttl, expected_mcast_ttl,
						      "Invalid mcast ttl (%d vs %d)",
						      ipv4->ttl, expected_mcast_ttl);
				}
			} else if (family == NET_AF_INET6) {
				struct net_ipv6_hdr *ipv6 =
					(struct net_ipv6_hdr *)&data_to_receive[0];

				if (expected_ttl > 0) {
					zassert_equal(ipv6->hop_limit, expected_ttl,
						      "Invalid hop limit (%d vs %d)",
						      ipv6->hop_limit, expected_ttl);
				} else if (expected_mcast_ttl > 0) {
					zassert_equal(ipv6->hop_limit, expected_mcast_ttl,
						      "Invalid mcast hop limit (%d vs %d)",
						      ipv6->hop_limit, expected_mcast_ttl);
				}
			} else {
				zassert_true(false, "Invalid address family (%d)",
					     family);
			}

			break;
		}

		count--;
	}

	zassert_true(count > 0, "timeout while waiting data");

	if (family == NET_AF_INET) {
		/* Set TTL to 0 and make sure the packet is dropped and not
		 * received
		 */
		int option;

		if (expected_ttl > 0) {
			option = ZSOCK_IP_TTL;
		} else {
			option = ZSOCK_IP_MULTICAST_TTL;
		}

		opt = 0;
		ret = zsock_setsockopt(sock_c, NET_IPPROTO_IP, option, &opt, sizeof(opt));
		zassert_equal(ret, 0, "Cannot set %s TTL (%d)",
			      option == ZSOCK_IP_TTL ? "unicast" : "multicast",
			      -errno);

#if defined(CONFIG_NET_STATISTICS)
		/* Get IPv4 stats and verify they are updated for dropped
		 * packets.
		 */
		net_mgmt(NET_REQUEST_STATS_GET_IPV4, lo0,
			 &ipv4_stats_before, sizeof(ipv4_stats_before));
#endif
		ret = zsock_sendto(sock_c, &tx_buf, sizeof(tx_buf), 0,
				   addr_sendto, addrlen_sendto);
		zassert_equal(ret, sizeof(tx_buf), "send failed (%d)", -errno);

#if defined(CONFIG_NET_STATISTICS)
		net_mgmt(NET_REQUEST_STATS_GET_IPV4, lo0,
			 &ipv4_stats_after, sizeof(ipv4_stats_after));

		zassert_equal(ipv4_stats_before.drop + 1,
			      ipv4_stats_after.drop,
			      "Dropped statistics not updated (%d vs %d)",
			      ipv4_stats_before.drop + 1,
			      ipv4_stats_after.drop);
#endif
		ret = zsock_recv(sock_s, &rx_buf, sizeof(rx_buf), 0);
		zassert_true(ret < 0 && errno == EAGAIN, "recv succeed (%d)", -errno);
	}

	if (family == NET_AF_INET6) {
		/* Set hoplimit to 0 and make sure the packet is dropped and not
		 * received.
		 */
		int option;

		if (expected_ttl > 0) {
			option = ZSOCK_IPV6_UNICAST_HOPS;
		} else {
			option = ZSOCK_IPV6_MULTICAST_HOPS;
		}

		opt = 0;
		ret = zsock_setsockopt(sock_c, NET_IPPROTO_IPV6, option,
				       &opt, sizeof(opt));
		zassert_equal(ret, 0, "Cannot set %s hops (%d)",
			      option == ZSOCK_IPV6_UNICAST_HOPS ? "unicast" : "multicast",
			      -errno);

#if defined(CONFIG_NET_STATISTICS)
		/* Get IPv6 stats and verify they are updated for dropped
		 * packets.
		 */
		net_mgmt(NET_REQUEST_STATS_GET_IPV6, lo0,
			 &ipv6_stats_before, sizeof(ipv6_stats_before));
#endif
		ret = zsock_sendto(sock_c, &tx_buf, sizeof(tx_buf), 0,
				   addr_sendto, addrlen_sendto);
		zassert_equal(ret, sizeof(tx_buf), "send failed (%d)", -errno);

#if defined(CONFIG_NET_STATISTICS)
		net_mgmt(NET_REQUEST_STATS_GET_IPV6, lo0,
			 &ipv6_stats_after, sizeof(ipv6_stats_after));

		zassert_equal(ipv6_stats_before.drop + 1,
			      ipv6_stats_after.drop,
			      "Dropped statistics not updated (%d vs %d)",
			      ipv6_stats_before.drop + 1,
			      ipv6_stats_after.drop);
#endif
		ret = zsock_recv(sock_s, &rx_buf, sizeof(rx_buf), 0);
		zassert_true(ret < 0 && errno == EAGAIN, "recv succeed (%d)", -errno);

	}

	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed");
	ret = zsock_close(sock_s);
	zassert_equal(ret, 0, "close failed");
	ret = zsock_close(sock_p);
	zassert_equal(ret, 0, "close failed");
}

ZTEST(net_socket_udp, test_v4_ttl)
{
	int ret;
	int client_sock;
	int server_sock;
	int packet_sock;
	int ttl, verify;
	net_socklen_t optlen;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_PACKET);

	prepare_sock_udp_v4(MY_IPV4_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	packet_sock = zsock_socket(NET_AF_PACKET, NET_SOCK_RAW, net_htons(ETH_P_ALL));
	zassert_true(packet_sock >= 0, "Cannot create packet socket (%d)", -errno);

	ret = bind_socket(packet_sock, lo0);
	zassert_equal(ret, 0, "packet socket bind failed");

	zassert_not_null(lo0->config.ip.ipv4,
			 "Interface %d (%p) no IPv4 configured",
			 net_if_get_by_iface(lo0), lo0);

	ttl = 16;
	net_if_ipv4_set_ttl(lo0, ttl);
	verify = net_if_ipv4_get_ttl(lo0);
	zassert_equal(verify, ttl, "Different TTLs (%d vs %d)", ttl, verify);

	ttl = 128;
	ret = zsock_setsockopt(client_sock, NET_IPPROTO_IP, ZSOCK_IP_TTL, &ttl, sizeof(ttl));
	zassert_equal(ret, 0, "Cannot set unicast TTL (%d)", -errno);

	optlen = sizeof(verify);
	ret = zsock_getsockopt(client_sock, NET_IPPROTO_IP, ZSOCK_IP_TTL, &verify, &optlen);
	zassert_equal(ret, 0, "Cannot get unicast TTL (%d)", -errno);
	zassert_equal(verify, ttl, "Different unicast TTL (%d vs %d)",
		      ttl, verify);

	test_check_ttl(client_sock, server_sock, packet_sock,
		       (struct net_sockaddr *)&client_addr, sizeof(client_addr),
		       (struct net_sockaddr *)&server_addr, sizeof(server_addr),
		       (struct net_sockaddr *)&server_addr, sizeof(server_addr),
		       NET_AF_INET, ttl, 0);
}

/* A multicast sender must be handed a copy of its own datagram while
 * IP_MULTICAST_LOOP is enabled. Run this over Ethernet on purpose: the copy is
 * cloned before the L2 header is written, so only an L2 that has a header of
 * its own catches the copy being run through L2 processing on receive.
 */
ZTEST(net_socket_udp, test_v4_mcast_loop)
{
	struct net_sockaddr_in bind_addr = { 0 };
	struct net_sockaddr_in mcast_addr = { 0 };
	struct net_ip_mreqn mreqn = { 0 };
	int loop = 1;
	int send_sock;
	int recv_sock;
	int ret;

	memcpy(&mreqn.imr_multiaddr, &my_mcast_addr2, sizeof(mreqn.imr_multiaddr));
	mreqn.imr_ifindex = net_if_get_by_iface(eth_iface);

	mcast_addr.sin_family = NET_AF_INET;
	mcast_addr.sin_port = net_htons(SERVER_PORT);
	memcpy(&mcast_addr.sin_addr, &my_mcast_addr2, sizeof(mcast_addr.sin_addr));

	recv_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(recv_sock >= 0, "Cannot create socket (%d)", -errno);

	bind_addr.sin_family = NET_AF_INET;
	bind_addr.sin_port = net_htons(SERVER_PORT);
	bind_addr.sin_addr.s_addr = net_htonl(NET_INADDR_ANY);
	ret = zsock_bind(recv_sock, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
	zassert_ok(ret, "Cannot bind socket (%d)", -errno);

	ret = zsock_setsockopt(recv_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreqn, sizeof(mreqn));
	zassert_ok(ret, "Cannot join multicast group (%d)", -errno);

	/* Bind the sender to the Ethernet address so the datagram leaves over
	 * Ethernet, and to a different port because a datagram whose source is
	 * one of our own addresses is rejected when the ports match.
	 */
	send_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(send_sock >= 0, "Cannot create socket (%d)", -errno);

	bind_addr.sin_port = net_htons(CLIENT_PORT);
	memcpy(&bind_addr.sin_addr, &my_addr2, sizeof(bind_addr.sin_addr));
	ret = zsock_bind(send_sock, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
	zassert_ok(ret, "Cannot bind socket (%d)", -errno);

	ret = zsock_setsockopt(send_sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_LOOP,
			       &loop, sizeof(loop));
	zassert_ok(ret, "Cannot enable multicast loop (%d)", -errno);

	ret = zsock_sendto(send_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
			   (struct net_sockaddr *)&mcast_addr, sizeof(mcast_addr));
	zassert_equal(ret, strlen(TEST_STR_SMALL), "Cannot send (%d)", -errno);

	k_msleep(10);

	memset(rx_buf, 0, sizeof(rx_buf));
	ret = zsock_recv(recv_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, strlen(TEST_STR_SMALL),
		      "Sender did not get its own multicast back (%d)", -errno);
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, strlen(TEST_STR_SMALL),
			  "Wrong data received");

	ret = zsock_close(send_sock);
	zassert_ok(ret, "Cannot close socket (%d)", -errno);

	ret = zsock_close(recv_sock);
	zassert_ok(ret, "Cannot close socket (%d)", -errno);
}

static void udp_opt_mcast_check_listener(int sock, const char *name, uint16_t mds_tx)
{
	struct net_sockaddr_in addr;
	struct net_msghdr msg = { 0 };
	struct net_iovec io_vector[1];
	struct net_cmsghdr *cmsg, *prevcmsg;
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(uint16_t))];
	} cmsgbuf;
	uint16_t mds_rx = 0U;
	bool found = false;
	ssize_t recved;

	io_vector[0].iov_base = rx_buf;
	io_vector[0].iov_len = sizeof(rx_buf);
	memset(&cmsgbuf, 0, sizeof(cmsgbuf));
	msg.msg_name = &addr;
	msg.msg_namelen = sizeof(addr);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	clear_buf(rx_buf);
	recved = zsock_recvmsg(sock, &msg, ZSOCK_MSG_DONTWAIT);
	zexpect_equal(recved, STRLEN(TEST_STR_SMALL), "%s: wrong length %zd (%d)", name,
		      recved, errno);
	zexpect_mem_equal(rx_buf, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), "%s: wrong payload",
			  name);

	for (prevcmsg = NULL, cmsg = NET_CMSG_FIRSTHDR(&msg);
	     cmsg != NULL && prevcmsg != cmsg;
	     prevcmsg = cmsg, cmsg = NET_CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level == NET_IPPROTO_UDP &&
		    cmsg->cmsg_type == ZSOCK_UDP_OPT_CMSG_MDS) {
			memcpy(&mds_rx, NET_CMSG_DATA(cmsg), sizeof(mds_rx));
			found = true;
			break;
		}
	}

	zexpect_true(found, "%s: missing UDP MDS control message", name);
	zexpect_equal(mds_rx, mds_tx, "%s: UDP MDS value mismatch", name);
}

/* Every listener of a multicast datagram gets the packet: a clone, or the
 * packet itself for the last listener. Each one must keep the UDP options
 * surplus area out of the user data and still report the options.
 */
ZTEST(net_socket_udp, test_udp_options_mcast_each_listener)
{
	struct net_sockaddr_in bind_addr = { 0 };
	struct net_sockaddr_in mcast_addr = { 0 };
	struct net_ip_mreqn mreqn = { 0 };
	struct net_msghdr msg = { 0 };
	struct net_iovec io_vector[1];
	struct net_cmsghdr *cmsg;
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(uint16_t))];
	} cmsgbuf;
	uint16_t mds_tx = 1200U;
	int recv_sock[2];
	int send_sock;
	int loop = 1;
	int one = 1;
	ssize_t sent;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_OPTIONS);

	memcpy(&mreqn.imr_multiaddr, &my_mcast_addr2, sizeof(mreqn.imr_multiaddr));
	mreqn.imr_ifindex = net_if_get_by_iface(eth_iface);

	mcast_addr.sin_family = NET_AF_INET;
	mcast_addr.sin_port = net_htons(SERVER_PORT);
	memcpy(&mcast_addr.sin_addr, &my_mcast_addr2, sizeof(mcast_addr.sin_addr));

	bind_addr.sin_family = NET_AF_INET;
	bind_addr.sin_port = net_htons(SERVER_PORT);
	bind_addr.sin_addr.s_addr = net_htonl(NET_INADDR_ANY);

	ARRAY_FOR_EACH(recv_sock, i) {
		recv_sock[i] = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
		zassert_true(recv_sock[i] >= 0, "Cannot create socket (%d)", -errno);

		ret = zsock_setsockopt(recv_sock[i], ZSOCK_SOL_SOCKET, ZSOCK_SO_REUSEPORT,
				       &one, sizeof(one));
		zassert_ok(ret, "Cannot set SO_REUSEPORT (%d)", -errno);

		ret = zsock_bind(recv_sock[i], (struct net_sockaddr *)&bind_addr,
				 sizeof(bind_addr));
		zassert_ok(ret, "Cannot bind socket (%d)", -errno);
	}

	/* Group membership is per interface, so one join covers both sockets. */
	ret = zsock_setsockopt(recv_sock[0], NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreqn, sizeof(mreqn));
	zassert_ok(ret, "Cannot join multicast group (%d)", -errno);

	send_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(send_sock >= 0, "Cannot create socket (%d)", -errno);

	bind_addr.sin_port = net_htons(CLIENT_PORT);
	memcpy(&bind_addr.sin_addr, &my_addr2, sizeof(bind_addr.sin_addr));
	ret = zsock_bind(send_sock, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
	zassert_ok(ret, "Cannot bind socket (%d)", -errno);

	ret = zsock_setsockopt(send_sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_LOOP,
			       &loop, sizeof(loop));
	zassert_ok(ret, "Cannot enable multicast loop (%d)", -errno);

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = STRLEN(TEST_STR_SMALL);

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));
	msg.msg_name = &mcast_addr;
	msg.msg_namelen = sizeof(mcast_addr);
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(mds_tx));
	cmsg->cmsg_level = NET_IPPROTO_UDP;
	cmsg->cmsg_type = ZSOCK_UDP_OPT_CMSG_MDS;
	memcpy(NET_CMSG_DATA(cmsg), &mds_tx, sizeof(mds_tx));

	sent = zsock_sendmsg(send_sock, &msg, 0);
	zassert_equal(sent, STRLEN(TEST_STR_SMALL), "sendmsg failed (%d)", errno);

	k_msleep(10);

	udp_opt_mcast_check_listener(recv_sock[0], "listener 0", mds_tx);
	udp_opt_mcast_check_listener(recv_sock[1], "listener 1", mds_tx);

	ret = zsock_close(send_sock);
	zassert_ok(ret, "Cannot close socket (%d)", -errno);

	ARRAY_FOR_EACH(recv_sock, i) {
		ret = zsock_close(recv_sock[i]);
		zassert_ok(ret, "Cannot close socket (%d)", -errno);
	}
}

ZTEST(net_socket_udp, test_v4_mcast_ttl)
{
	int ret;
	int client_sock;
	int server_sock;
	int packet_sock;
	int mcast_ttl, verify;
	net_socklen_t optlen;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_sockaddr_in sendto_addr = { 0 };

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_PACKET);

	prepare_sock_udp_v4(MY_IPV4_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	packet_sock = zsock_socket(NET_AF_PACKET, NET_SOCK_RAW, net_htons(ETH_P_ALL));
	zassert_true(packet_sock >= 0, "Cannot create packet socket (%d)", -errno);

	ret = bind_socket(packet_sock, lo0);
	zassert_equal(ret, 0, "packet socket bind failed");

	zassert_not_null(lo0->config.ip.ipv4,
			 "Interface %d (%p) no IPv4 configured",
			 net_if_get_by_iface(lo0), lo0);

	mcast_ttl = 8;
	ret = zsock_setsockopt(client_sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_TTL, &mcast_ttl,
			       sizeof(mcast_ttl));
	zassert_equal(ret, 0, "Cannot set multicast ttl (%d)", -errno);

	optlen = sizeof(verify);
	ret = zsock_getsockopt(client_sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_TTL, &verify,
			       &optlen);
	zassert_equal(ret, 0, "Cannot get multicast ttl (%d)", -errno);
	zassert_equal(verify, mcast_ttl, "Different multicast TTLs (%d vs %d)",
		      mcast_ttl, verify);

	sendto_addr.sin_family = NET_AF_INET;
	sendto_addr.sin_port = net_htons(SERVER_PORT);
	ret = net_addr_pton(NET_AF_INET, MY_MCAST_IPV4_ADDR, &sendto_addr.sin_addr);
	zassert_equal(ret, 0, "Cannot get IPv4 address (%d)", ret);

	test_check_ttl(client_sock, server_sock, packet_sock,
		       (struct net_sockaddr *)&client_addr, sizeof(client_addr),
		       (struct net_sockaddr *)&server_addr, sizeof(server_addr),
		       (struct net_sockaddr *)&sendto_addr, sizeof(sendto_addr),
		       NET_AF_INET, 0, mcast_ttl);
}

ZTEST(net_socket_udp, test_v6_mcast_hops)
{
	int ret;
	int client_sock;
	int server_sock;
	int packet_sock;
	int mcast_hops, if_mcast_hops;
	int verify, opt;
	net_socklen_t optlen;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;
	struct net_sockaddr_in6 sendto_addr = { 0 };

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_PACKET);

	prepare_sock_udp_v6(MY_IPV6_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	packet_sock = zsock_socket(NET_AF_PACKET, NET_SOCK_RAW, net_htons(ETH_P_ALL));
	zassert_true(packet_sock >= 0, "Cannot create packet socket (%d)", -errno);

	ret = bind_socket(packet_sock, lo0);
	zassert_equal(ret, 0, "packet socket bind failed");

	zassert_not_null(lo0->config.ip.ipv6,
			 "Interface %d (%p) no IPv6 configured",
			 net_if_get_by_iface(lo0), lo0);

	/* First make sure setting hop limit to -1 works as expected (route default
	 * value should be used).
	 */
	if_mcast_hops = net_if_ipv6_get_mcast_hop_limit(lo0);

	opt = -1;
	ret = zsock_setsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_HOPS, &opt,
			       sizeof(opt));
	zassert_equal(ret, 0, "Cannot set multicast hop limit (%d)", -errno);

	optlen = sizeof(verify);
	ret = zsock_getsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_HOPS, &verify,
			       &optlen);
	zassert_equal(ret, 0, "Cannot get multicast hop limit (%d)", -errno);
	zassert_equal(verify, if_mcast_hops, "Different multicast hop limit (%d vs %d)",
		      if_mcast_hops, verify);

	/* Then test the normal case where we set the value */
	mcast_hops = 8;
	ret = zsock_setsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_HOPS,
			       &mcast_hops, sizeof(mcast_hops));
	zassert_equal(ret, 0, "Cannot set multicast hop limit (%d)", -errno);

	optlen = sizeof(verify);
	ret = zsock_getsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_HOPS, &verify,
			       &optlen);
	zassert_equal(ret, 0, "Cannot get multicast hop limit (%d)", -errno);
	zassert_equal(verify, mcast_hops, "Different multicast hop limit (%d vs %d)",
		      mcast_hops, verify);

	sendto_addr.sin6_family = NET_AF_INET6;
	sendto_addr.sin6_port = net_htons(SERVER_PORT);
	ret = net_addr_pton(NET_AF_INET6, MY_MCAST_IPV6_ADDR, &sendto_addr.sin6_addr);
	zassert_equal(ret, 0, "Cannot get IPv6 address (%d)", ret);

	test_check_ttl(client_sock, server_sock, packet_sock,
		       (struct net_sockaddr *)&client_addr, sizeof(client_addr),
		       (struct net_sockaddr *)&server_addr, sizeof(server_addr),
		       (struct net_sockaddr *)&sendto_addr, sizeof(sendto_addr),
		       NET_AF_INET6, 0, mcast_hops);
}

ZTEST(net_socket_udp, test_v6_hops)
{
	int ret;
	int client_sock;
	int server_sock;
	int packet_sock;
	int hops, verify;
	net_socklen_t optlen;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_PACKET);

	prepare_sock_udp_v6(MY_IPV6_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	packet_sock = zsock_socket(NET_AF_PACKET, NET_SOCK_RAW, net_htons(ETH_P_ALL));
	zassert_true(packet_sock >= 0, "Cannot create packet socket (%d)", -errno);

	ret = bind_socket(packet_sock, lo0);
	zassert_equal(ret, 0, "packet socket bind failed");

	zassert_not_null(lo0->config.ip.ipv6,
			 "Interface %d (%p) no IPv6 configured",
			 net_if_get_by_iface(lo0), lo0);

	hops = 16;
	net_if_ipv6_set_hop_limit(lo0, hops);
	verify = net_if_ipv6_get_hop_limit(lo0);
	zassert_equal(verify, hops, "Different hop limit (%d vs %d)", hops, verify);

	hops = 8;
	ret = zsock_setsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_UNICAST_HOPS, &hops,
			       sizeof(hops));
	zassert_equal(ret, 0, "Cannot set unicast hops (%d)", -errno);

	optlen = sizeof(verify);
	ret = zsock_getsockopt(client_sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_UNICAST_HOPS, &verify,
			       &optlen);
	zassert_equal(ret, 0, "Cannot get unicast hops (%d)", -errno);
	zassert_equal(verify, hops, "Different unicast hops (%d vs %d)",
		      hops, verify);

	test_check_ttl(client_sock, server_sock, packet_sock,
		       (struct net_sockaddr *)&client_addr, sizeof(client_addr),
		       (struct net_sockaddr *)&server_addr, sizeof(server_addr),
		       (struct net_sockaddr *)&server_addr, sizeof(server_addr),
		       NET_AF_INET6, hops, 0);
}

ZTEST_USER(net_socket_udp, test_recvmsg_msg_controllen_update)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_msghdr msg, server_msg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(struct net_in6_pktinfo))];
	} cmsgbuf;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);

	comm_sendmsg_recvmsg(client_sock,
			     (struct net_sockaddr *)&client_addr,
			     sizeof(client_addr),
			     &msg,
			     server_sock,
			     (struct net_sockaddr *)&server_addr,
			     sizeof(server_addr),
			     &server_msg,
			     &cmsgbuf.buf,
			     sizeof(cmsgbuf.buf),
			     false);

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

/* A cmsg_len larger than the control buffer makes the stack sum up more
 * control data than the buffer holds; recvmsg() must neither report nor
 * copy out more than msg_controllen bytes.
 */
ZTEST_USER(net_socket_udp, test_recvmsg_cmsg_len_too_large)
{
	int rv;
	int client_sock;
	int server_sock;
	ssize_t len;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_msghdr msg;
	struct net_iovec io_vector[1];
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;
	char buf[sizeof(TEST_STR_SMALL)];

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	len = zsock_sendto(client_sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), 0,
			   (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "sendto failed (%d)", errno);

	(void)memset(&cmsgbuf, 0, sizeof(cmsgbuf));
	cmsgbuf.hdr.cmsg_len = 0x40000U;

	io_vector[0].iov_base = buf;
	io_vector[0].iov_len = sizeof(buf);

	(void)memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	len = zsock_recvmsg(server_sock, &msg, 0);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "recvmsg failed (%d)", errno);
	zassert_true(msg.msg_controllen <= sizeof(cmsgbuf.buf),
		     "msg_controllen %zu exceeds the %zu byte buffer",
		     (size_t)msg.msg_controllen, sizeof(cmsgbuf.buf));

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST_USER(net_socket_udp, test_recvmsg_timestamping_msg_controllen_update)
{
	int rv;
	int client_sock;
	int server_sock;
	uint8_t timestamping = ZSOCK_SOF_TIMESTAMPING_RX_HARDWARE;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct net_msghdr msg, server_msg;
	struct net_iovec io_vector[1];
	struct net_cmsghdr *cmsg;
	union {
		struct net_cmsghdr hdr;
		unsigned char buf[NET_CMSG_SPACE(sizeof(struct net_ptp_time))];
	} cmsgbuf;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock, (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock, (struct net_sockaddr *)&client_addr, sizeof(client_addr));
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_setsockopt(server_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_TIMESTAMPING, &timestamping,
			      sizeof(timestamping));
	zassert_equal(rv, 0, "timestamping setsockopt failed (%d)", errno);

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_name = &server_addr;
	msg.msg_namelen = sizeof(server_addr);

	comm_sendmsg_recvmsg(client_sock, (struct net_sockaddr *)&client_addr, sizeof(client_addr),
			     &msg, server_sock, (struct net_sockaddr *)&server_addr,
			     sizeof(server_addr), &server_msg, &cmsgbuf.buf, sizeof(cmsgbuf.buf),
			     true);

	cmsg = NET_CMSG_FIRSTHDR(&server_msg);
	zassert_not_null(cmsg, "Missing timestamp control message");
	zassert_equal(server_msg.msg_controllen, NET_CMSG_SPACE(sizeof(struct net_ptp_time)),
		      "Unexpected msg_controllen %zu", server_msg.msg_controllen);
	zassert_equal(cmsg->cmsg_level, ZSOCK_SOL_SOCKET, "Unexpected cmsg level");
	zassert_equal(cmsg->cmsg_type, ZSOCK_SO_TIMESTAMPING, "Unexpected cmsg type");
	zassert_equal(cmsg->cmsg_len, NET_CMSG_LEN(sizeof(struct net_ptp_time)),
		      "Unexpected cmsg length %u", cmsg->cmsg_len);

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v6_address_removal)
{
	int ret;
	bool status;
	int client_sock;
	struct net_sockaddr_in6 client_addr;
	struct net_if_addr *ifaddr;
	struct net_if *iface;

	if (!IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		return;
	}

	ifaddr = net_if_ipv6_addr_lookup(&my_addr1, &iface);
	zassert_equal(ifaddr->atomic_ref, 1, "Ref count is wrong (%ld vs %d)",
		      ifaddr->atomic_ref, 1);

	prepare_sock_udp_v6(MY_IPV6_ADDR_ETH, CLIENT_PORT, &client_sock, &client_addr);

	ret = zsock_bind(client_sock,
			 (struct net_sockaddr *)&client_addr,
			 sizeof(client_addr));
	zassert_equal(ret, 0, "client bind failed");

	status = net_if_ipv6_addr_rm(eth_iface, &my_addr1);
	zassert_false(status, "Address could be removed");

	ifaddr = net_if_ipv6_addr_lookup(&my_addr1, &iface);
	zassert_not_null(ifaddr, "Address %s not found",
			 net_sprint_ipv6_addr(&my_addr1));

	ret = zsock_close(client_sock);
	zassert_equal(ret, 0, "close failed");

	ifaddr = net_if_ipv6_addr_lookup(&my_addr1, &iface);
	zassert_equal(iface, eth_iface, "Invalid interface %p vs %p",
		      iface, eth_iface);
	zassert_is_null(ifaddr, "Address %s found",
			net_sprint_ipv6_addr(&my_addr1));
}

static void send_recv_peer_v6(int client_sock, const struct net_sockaddr_in6 *dst, int server_sock,
			      struct net_sockaddr_in6 *peer)
{
	net_socklen_t addrlen = sizeof(*peer);
	ssize_t ret;

	ret = zsock_sendto(client_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
			   (const struct net_sockaddr *)dst, sizeof(*dst));
	zassert_equal(ret, strlen(TEST_STR_SMALL), "sendto failed (%d)", errno);

	k_msleep(100);

	/* Poison the result, as stack garbage would be */
	(void)memset(peer, 0xff, sizeof(*peer));
	ret = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT,
			     (struct net_sockaddr *)peer, &addrlen);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "recvfrom failed (%d)", errno);
	zassert_equal(addrlen, sizeof(*peer), "unexpected addrlen");
	zassert_equal(peer->sin6_family, NET_AF_INET6, "unexpected family");
}

ZTEST(net_socket_udp, test_v6_recvfrom_scope_id)
{
	const struct net_in6_addr ll_addr = {
		{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x5c}}};
	const int lo_index = net_if_get_by_iface(lo0);
	struct net_sockaddr_in6 server_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(SERVER_PORT),
		.sin6_addr = NET_IN6ADDR_ANY_INIT,
	};
	struct net_sockaddr_in6 dst = server_addr;
	struct net_sockaddr_in6 peer;
	struct net_if_addr *ifaddr;
	int client_sock;
	int server_sock;
	int ret;

	ifaddr = net_if_ipv6_addr_add(lo0, &ll_addr, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add %s", net_sprint_ipv6_addr(&ll_addr));

	server_sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(server_sock >= 0, "socket open failed");
	client_sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(client_sock >= 0, "socket open failed");

	ret = zsock_bind(server_sock, (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_equal(ret, 0, "bind failed (%d)", errno);

	/* A link-local peer carries the receiving interface as its zone */
	dst.sin6_addr = ll_addr;
	dst.sin6_scope_id = (uint8_t)lo_index;
	send_recv_peer_v6(client_sock, &dst, server_sock, &peer);
	zassert_true(net_ipv6_addr_cmp(&peer.sin6_addr, &ll_addr), "unexpected peer %s",
		     net_sprint_ipv6_addr(&peer.sin6_addr));
	zassert_equal(peer.sin6_scope_id, lo_index,
		      "link-local peer scope id %" PRIu8 ", expected %d", peer.sin6_scope_id,
		      lo_index);

	/* Any other peer has no zone */
	dst.sin6_addr = (struct net_in6_addr)NET_IN6ADDR_LOOPBACK_INIT;
	dst.sin6_scope_id = 0U;
	send_recv_peer_v6(client_sock, &dst, server_sock, &peer);
	zassert_true(net_ipv6_is_addr_loopback(&peer.sin6_addr), "unexpected peer %s",
		     net_sprint_ipv6_addr(&peer.sin6_addr));
	zassert_equal(peer.sin6_scope_id, 0U, "loopback peer scope id %" PRIu8 ", expected 0",
		      peer.sin6_scope_id);

	ret = zsock_close(client_sock);
	zassert_equal(ret, 0, "close failed");
	ret = zsock_close(server_sock);
	zassert_equal(ret, 0, "close failed");
	zassert_true(net_if_ipv6_addr_rm(lo0, &ll_addr), "Cannot remove address");
}

static void check_ipv6_address_preferences(struct net_if *iface,
					   uint16_t preference,
					   const struct net_in6_addr *addr,
					   const struct net_in6_addr *dest)
{
	const struct net_in6_addr *selected;
	net_socklen_t optlen;
	int optval;
	int sock;
	int ret;

	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	optval = preference;
	ret = zsock_setsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_ADDR_PREFERENCES,
			       &optval, sizeof(optval));
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);

	optval = 0; optlen = 0U;
	ret = zsock_getsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_ADDR_PREFERENCES,
			       &optval, &optlen);
	zassert_equal(ret, 0, "setsockopt failed (%d)", errno);
	zassert_equal(optlen, sizeof(optval), "invalid optlen %d vs %zu",
		      optlen, sizeof(optval));
	zassert_equal(optval, preference,
		      "getsockopt address preferences");

	selected = net_if_ipv6_select_src_addr_hint(iface,
						    dest,
						    preference);
	ret = net_ipv6_addr_cmp(addr, selected);
	zassert_true(ret, "Wrong address %s selected, expected %s",
		     net_sprint_ipv6_addr(selected),
		     net_sprint_ipv6_addr(addr));

	ret = zsock_close(sock);
	zassert_equal(sock, 0, "Cannot close socket (%d)", -errno);
}

ZTEST(net_socket_udp, test_ipv6_src_addr_select)
{
	struct net_if_addr *ifaddr;
	const struct net_in6_addr dest = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x2 } } };

	net_if_foreach(iface_cb, &eth_iface);
	zassert_not_null(eth_iface, "No ethernet interface found");

	ifaddr = net_if_ipv6_addr_add(eth_iface, &my_addr1,
				      NET_ADDR_AUTOCONF, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&my_addr1));
		zassert_not_null(ifaddr, "addr1");
	}

	ifaddr->is_temporary = false;

	ifaddr = net_if_ipv6_addr_add(eth_iface, &my_addr3,
				      NET_ADDR_AUTOCONF, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&my_addr3));
		zassert_not_null(ifaddr, "addr1");
	}

	ifaddr->is_temporary = true;

	net_if_up(eth_iface);

	check_ipv6_address_preferences(NULL, ZSOCK_IPV6_PREFER_SRC_PUBLIC,
				       &my_addr1, &dest);
	check_ipv6_address_preferences(NULL, ZSOCK_IPV6_PREFER_SRC_TMP,
				       &my_addr3, &dest);
}

ZTEST(net_socket_udp, test_ipv6_multicast_ifindex)
{
	struct net_sockaddr_in6 saddr6 = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(SERVER_PORT),
		.sin6_addr = my_mcast_addr1,
	};
	struct net_if_mcast_addr *ifmaddr;
	struct net_if_addr *ifaddr;
	int server_sock;
	net_socklen_t addrlen;
	net_socklen_t optlen;
	int ifindex;
	int optval;
	int sock;
	int ret;
	int err;

	net_if_foreach(iface_cb, &eth_iface);
	zassert_not_null(eth_iface, "No ethernet interface found");

	ifmaddr = net_if_ipv6_maddr_add(eth_iface, &my_mcast_addr1);
	if (!ifmaddr) {
		DBG("Cannot add IPv6 multicast address %s\n",
		       net_sprint_ipv6_addr(&my_mcast_addr1));
		zassert_not_null(ifmaddr, "mcast_addr1");
	}

	ifaddr = net_if_ipv6_addr_add(eth_iface, &my_addr3,
				      NET_ADDR_AUTOCONF, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&my_addr3));
		zassert_not_null(ifaddr, "addr1");
	}

	net_if_up(eth_iface);

	/* Check that we get the default interface */
	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	optval = 0; optlen = 0U;
	ret = zsock_getsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_IF,
			       &optval, &optlen);
	zexpect_equal(ret, 0, "setsockopt failed (%d)", errno);
	zexpect_equal(optlen, sizeof(optval), "invalid optlen %d vs %zu",
		      optlen, sizeof(optval));
	ifindex = net_if_get_by_iface(net_if_get_default());
	zexpect_equal(optval, ifindex,
		      "getsockopt multicast ifindex (expected %d got %d)",
		      ifindex, optval);

	ret = zsock_close(sock);
	zassert_equal(sock, 0, "Cannot close socket (%d)", -errno);

	/* Check failure for IPv4 socket */
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	optval = 0; optlen = 0U;
	ret = zsock_getsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_IF,
			       &optval, &optlen);
	err = -errno;
	zexpect_equal(ret, -1, "setsockopt failed (%d)", errno);
	zexpect_equal(err, -EAFNOSUPPORT, "setsockopt failed (%d)", errno);
	zexpect_equal(optlen, 0U, "setsockopt optlen (%d)", optlen);

	ret = zsock_close(sock);
	zassert_equal(sock, 0, "Cannot close socket (%d)", -errno);

	/* Check that we can set the interface */
	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	/* Clear any existing interface value by setting it to 0 */
	optval = 0; optlen = sizeof(int);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_IF,
			       &optval, optlen);
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);
	zexpect_equal(optlen, sizeof(optval), "invalid optlen %d vs %zu",
		      optlen, sizeof(optval));

	/* Set the output multicast packet interface to the default interface */
	optval = net_if_get_by_iface(net_if_get_default()); optlen = sizeof(int);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_IF,
			       &optval, optlen);
	zexpect_equal(ret, 0, "setsockopt failed (%d)", errno);
	zexpect_equal(optlen, sizeof(optval), "invalid optlen %d vs %zu",
		      optlen, sizeof(optval));

	optval = 0; optlen = 0U;
	ret = zsock_getsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_IF,
			       &optval, &optlen);
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);
	zexpect_equal(optlen, sizeof(int), "setsockopt optlen (%d)", optlen);
	zexpect_equal(optval, net_if_get_by_iface(net_if_get_default()),
		      "getsockopt multicast ifindex (expected %d got %d)",
		      net_if_get_by_iface(net_if_get_default()), optval);

	server_sock = prepare_listen_sock_udp_v6(&saddr6);
	zassert_not_equal(server_sock, -1, "Cannot create server socket (%d)", -errno);

	test_started = true;
	loopback_enable_address_swap(false);

	ret = zsock_sendto(sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			   (struct net_sockaddr *)&saddr6, sizeof(saddr6));
	zexpect_equal(ret, STRLEN(TEST_STR_SMALL),
		      "invalid send len (was %d expected %zu) (%d)",
		      ret, STRLEN(TEST_STR_SMALL), -errno);

	/* Test that the sent data is received from default interface and
	 * not the Ethernet one.
	 */
	addrlen = sizeof(saddr6);
	ret = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
			     0, (struct net_sockaddr *)&saddr6, &addrlen);
	zexpect_true(ret >= 0, "recvfrom fail");
	zexpect_equal(ret, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zexpect_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1,
			  "wrong data");

	ret = zsock_close(sock);
	zassert_equal(ret, 0, "Cannot close socket (%d)", -errno);

	ret = zsock_close(server_sock);
	zassert_equal(ret, 0, "Cannot close socket (%d)", -errno);

	test_started = false;
	loopback_enable_address_swap(true);
}

ZTEST(net_socket_udp, test_ipv4_multicast_ifindex)
{
	struct net_sockaddr_in saddr4 = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
		.sin_addr = my_mcast_addr2,
	};
	struct net_sockaddr_in dst_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
		.sin_addr = my_mcast_addr2,
	};
	struct net_if_mcast_addr *ifmaddr;
	struct net_if_addr *ifaddr;
	struct net_in_addr addr = { 0 };
	struct net_ip_mreqn mreqn;
	struct net_ip_mreqn mreqn_join;
	struct net_ip_mreq mreq;
	struct net_if *iface;
	int server_sock;
	net_socklen_t addrlen;
	net_socklen_t optlen;
	int ifindex;
	int sock;
	int ret;
	int err;

	net_if_foreach(iface_cb, &eth_iface);
	zassert_not_null(eth_iface, "No ethernet interface found");

	ifmaddr = net_if_ipv4_maddr_add(eth_iface, &my_mcast_addr2);
	if (!ifmaddr) {
		DBG("Cannot add IPv4 multicast address %s\n",
		       net_sprint_ipv4_addr(&my_mcast_addr2));
		zassert_not_null(ifmaddr, "mcast_addr2");
	}

	ifaddr = net_if_ipv4_addr_add(eth_iface, &my_addr2,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv4 address %s\n",
		       net_sprint_ipv4_addr(&my_addr2));
		zassert_not_null(ifaddr, "addr2");
	}

	net_if_up(eth_iface);

	/* Check that we get the default interface */
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	optlen = sizeof(addr);
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, &optlen);
	zexpect_equal(ret, 0, "setsockopt failed (%d)", errno);
	zexpect_equal(optlen, sizeof(addr), "invalid optlen %d vs %zu",
		      optlen, sizeof(addr));
	ifindex = net_if_get_by_iface(net_if_get_default());
	ret = net_if_ipv4_addr_lookup_by_index(&addr);
	zexpect_equal(ret, ifindex,
		      "getsockopt multicast ifindex (expected %d got %d)",
		      ifindex, ret);

	ret = zsock_close(sock);
	zassert_equal(sock, 0, "Cannot close socket (%d)", -errno);

	/* Check failure for IPv6 socket */
	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	optlen = 0U;
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, &optlen);
	err = -errno;
	zexpect_equal(ret, -1, "setsockopt failed (%d)", errno);
	zexpect_equal(err, -EAFNOSUPPORT, "setsockopt failed (%d)", errno);
	zexpect_equal(optlen, 0U, "setsockopt optlen (%d)", optlen);

	ret = zsock_close(sock);
	zassert_equal(sock, 0, "Cannot close socket (%d)", -errno);

	/* Check that we can set the interface */
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	/* Clear any existing interface value by setting it to 0 */
	optlen = sizeof(mreqn);
	mreqn.imr_ifindex = 0;
	mreqn.imr_address.s_addr = 0;

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &mreqn, optlen);
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	/* Verify that we get the empty value */
	optlen = sizeof(addr);
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, &optlen);
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);
	zexpect_equal(optlen, sizeof(addr), "setsockopt optlen (%d)", optlen);

	/* Set the output multicast packet interface to the default interface */
	optlen = sizeof(mreqn);
	mreqn.imr_ifindex = net_if_get_by_iface(net_if_get_default());
	mreqn.imr_address.s_addr = 0;

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &mreqn, optlen);
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	/* Verify that we get the default interface */
	optlen = sizeof(addr);
	memset(&addr, 0, sizeof(addr));
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, &optlen);
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);
	zexpect_equal(optlen, sizeof(addr), "setsockopt optlen (%d)", optlen);

	ifaddr = net_if_ipv4_addr_lookup(&addr, &iface);
	zexpect_not_null(ifaddr, "Address %s not found",
			 net_sprint_ipv4_addr(&addr));
	zexpect_equal(net_if_get_by_iface(iface),
		      net_if_get_by_iface(net_if_get_default()),
		      "Invalid interface %d vs %d",
		      net_if_get_by_iface(iface),
		      net_if_get_by_iface(net_if_get_default()));

	/* Now send a packet and verify that it is sent via the default
	 * interface instead of the Ethernet interface.
	 */
	server_sock = prepare_listen_sock_udp_v4(&saddr4);
	zassert_not_equal(server_sock, -1, "Cannot create server socket (%d)", -errno);

	memset(&mreqn_join, 0, sizeof(mreqn_join));
	mreqn_join.imr_multiaddr = my_mcast_addr2;
	mreqn_join.imr_ifindex = net_if_get_by_iface(net_if_get_default());
	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreqn_join, sizeof(mreqn_join));
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	test_started = true;
	loopback_enable_address_swap(false);

	ret = zsock_sendto(sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			   (struct net_sockaddr *)&dst_addr, sizeof(dst_addr));
	zexpect_equal(ret, STRLEN(TEST_STR_SMALL),
		      "invalid send len (was %d expected %zu) (%d)",
		      ret, STRLEN(TEST_STR_SMALL), -errno);

	/* Test that the sent data is received from Ethernet interface. */
	addrlen = sizeof(saddr4);
	ret = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
			     0, (struct net_sockaddr *)&saddr4, &addrlen);
	zexpect_true(ret >= 0, "recvfrom fail");
	zexpect_equal(ret, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zexpect_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1,
			  "wrong data");

	/* Clear the old interface value by setting it to 0 */
	optlen = sizeof(mreqn);
	mreqn.imr_ifindex = 0;
	mreqn.imr_address.s_addr = 0;

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &mreqn, optlen);
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	/* Then do it the other way around, set the address but leave the
	 * interface number unassigned.
	 */
	optlen = sizeof(mreqn);
	mreqn.imr_ifindex = 0;

	/* Get the address of default interface and set it as a target
	 * interface.
	 */
	ifaddr = net_if_ipv4_addr_get_first_by_index(net_if_get_by_iface(net_if_get_default()));
	zexpect_not_null(ifaddr, "No address found for interface %d",
			 net_if_get_by_iface(net_if_get_default()));
	mreqn.imr_address.s_addr = ifaddr->address.in_addr.s_addr;

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &mreqn, optlen);
	zexpect_equal(ret, 0, "setsockopt failed (%d)", errno);

	/* Verify that we get the default interface address */
	optlen = sizeof(struct net_in_addr);
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, &optlen);
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);
	zexpect_equal(optlen, sizeof(struct net_in_addr), "setsockopt optlen (%d)", optlen);
	ret = net_if_ipv4_addr_lookup_by_index(&addr);
	zexpect_equal(ret, net_if_get_by_iface(net_if_get_default()),
		      "getsockopt multicast ifindex (expected %d got %d)",
		      net_if_get_by_iface(net_if_get_default()), ret);
	zexpect_equal(ifaddr->address.in_addr.s_addr,
		      addr.s_addr,
		      "getsockopt iface address mismatch (expected %s got %s)",
		      net_sprint_ipv4_addr(&ifaddr->address.in_addr),
		      net_sprint_ipv4_addr(&addr));

	ret = zsock_sendto(sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			   (struct net_sockaddr *)&dst_addr, sizeof(dst_addr));
	zexpect_equal(ret, STRLEN(TEST_STR_SMALL),
		      "invalid send len (was %d expected %zu) (%d)",
		      ret, STRLEN(TEST_STR_SMALL), -errno);

	/* Test that the sent data is received from default interface. */
	addrlen = sizeof(saddr4);
	ret = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
			     0, (struct net_sockaddr *)&saddr4, &addrlen);
	zexpect_true(ret >= 0, "recvfrom fail");
	zexpect_equal(ret, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zexpect_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1,
			  "wrong data");

	/* Then use mreq structure to set the interface */
	optlen = sizeof(mreq);
	ifaddr = net_if_ipv4_addr_get_first_by_index(net_if_get_by_iface(net_if_get_default()));
	zexpect_not_null(ifaddr, "No address found for interface %d",
			 net_if_get_by_iface(net_if_get_default()));
	mreq.imr_interface.s_addr = ifaddr->address.in_addr.s_addr;

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &mreq, optlen);
	zexpect_equal(ret, 0, "setsockopt failed (%d)", errno);

	ret = zsock_sendto(sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			   (struct net_sockaddr *)&dst_addr, sizeof(dst_addr));
	zexpect_equal(ret, STRLEN(TEST_STR_SMALL),
		      "invalid send len (was %d expected %zu) (%d)",
		      ret, STRLEN(TEST_STR_SMALL), -errno);

	/* Test that the sent data is received from default interface. */
	addrlen = sizeof(saddr4);
	ret = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
			     0, (struct net_sockaddr *)&saddr4, &addrlen);
	zexpect_true(ret >= 0, "recvfrom fail");
	zexpect_equal(ret, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zexpect_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1,
			  "wrong data");

	/* Clear multicast interface using a bare struct net_in_addr (INADDR_ANY) */
	addr.s_addr = NET_INADDR_ANY;
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, sizeof(addr));
	zexpect_equal(ret, 0, "setsockopt(IP_MULTICAST_IF, in_addr ANY) failed (%d)", errno);

	optlen = sizeof(addr);
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, &optlen);
	zexpect_equal(ret, 0, "getsockopt failed (%d)", errno);
	zexpect_equal(optlen, sizeof(addr), "getsockopt optlen (%d)", optlen);
	zexpect_equal(net_if_ipv4_addr_lookup_by_index(&addr),
		      net_if_get_by_iface(net_if_get_default()),
		      "expected default interface after reset");

	/* Unknown address for IP_MULTICAST_IF with in_addr must return ENOENT */
	zassert_equal(zsock_inet_pton(NET_AF_INET, "192.0.2.250", &addr), 1,
		      "inet_pton failed");
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, sizeof(addr));
	zexpect_equal(ret, -1, "expected failure for unknown in_addr");
	zexpect_equal(errno, ENOENT, "expected ENOENT, got %d", errno);

	/* Set multicast interface using a bare struct net_in_addr */
	ifaddr = net_if_ipv4_addr_get_first_by_index(net_if_get_by_iface(net_if_get_default()));
	zassert_not_null(ifaddr, "No address found for default interface");
	addr.s_addr = ifaddr->address.in_addr.s_addr;

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, sizeof(addr));
	zexpect_equal(ret, 0, "setsockopt(IP_MULTICAST_IF, in_addr) failed (%d)", errno);

	optlen = sizeof(addr);
	memset(&addr, 0, sizeof(addr));
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, &optlen);
	zexpect_equal(ret, 0, "getsockopt failed (%d)", errno);
	zexpect_equal(addr.s_addr, ifaddr->address.in_addr.s_addr,
		      "getsockopt iface address mismatch");

	/* Invalid optlen and NULL optval for IP_MULTICAST_IF must return EINVAL */
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, sizeof(addr) - 1);
	zexpect_equal(ret, -1, "expected failure for short optlen");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &mreqn, sizeof(mreqn) + 1);
	zexpect_equal(ret, -1, "expected failure for oversized optlen");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       NULL, sizeof(addr));
	zexpect_equal(ret, -1, "expected failure for NULL optval");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	/* Select non-default (eth_iface) interface using a bare struct net_in_addr */
	zassert_not_equal(eth_iface, net_if_get_default(),
			  "eth_iface must differ from default interface");
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &my_addr2, sizeof(my_addr2));
	zexpect_equal(ret, 0, "setsockopt(IP_MULTICAST_IF, eth in_addr) failed (%d)", errno);

	optlen = sizeof(addr);
	memset(&addr, 0, sizeof(addr));
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, &optlen);
	zexpect_equal(ret, 0, "getsockopt failed (%d)", errno);
	zexpect_equal(addr.s_addr, my_addr2.s_addr,
		      "expected eth_iface address");
	zexpect_equal(net_if_ipv4_addr_lookup_by_index(&addr),
		      net_if_get_by_iface(eth_iface),
		      "expected eth_iface index");

	/* Restore default interface via in_addr for the multicast traffic test below */
	addr.s_addr = ifaddr->address.in_addr.s_addr;
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF,
			       &addr, sizeof(addr));
	zexpect_equal(ret, 0, "setsockopt(IP_MULTICAST_IF, default in_addr) failed (%d)", errno);

	/* Drop and re-join my_mcast_addr2 on non-default eth_iface via ip_mreq */
	{
		struct net_if *mcast_iface = eth_iface;

		memset(&mreq, 0, sizeof(mreq));
		mreq.imr_multiaddr = my_mcast_addr2;
		mreq.imr_interface = my_addr2;

		ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_DROP_MEMBERSHIP,
				       &mreq, sizeof(mreq));
		zexpect_equal(ret, 0, "setsockopt(IP_DROP_MEMBERSHIP, eth ip_mreq) failed (%d)",
			      errno);
		zexpect_is_null(net_if_ipv4_maddr_lookup(&my_mcast_addr2, &mcast_iface),
				"multicast group still present on eth_iface after drop");

		ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
				       &mreq, sizeof(mreq));
		zexpect_equal(ret, 0, "setsockopt(IP_ADD_MEMBERSHIP, eth ip_mreq) failed (%d)",
			      errno);
		mcast_iface = eth_iface;
		zexpect_not_null(net_if_ipv4_maddr_lookup(&my_mcast_addr2, &mcast_iface),
				 "multicast group not joined on eth_iface");
	}

	/* Invalid optlen and NULL optval for IP_ADD/DROP_MEMBERSHIP must return EINVAL */
	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &addr, sizeof(addr));
	zexpect_equal(ret, -1, "expected failure for in_addr optlen on IP_ADD_MEMBERSHIP");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_DROP_MEMBERSHIP,
			       &mreq, sizeof(mreq) - 1);
	zexpect_equal(ret, -1, "expected failure for short optlen on IP_DROP_MEMBERSHIP");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreqn, sizeof(mreqn) + 1);
	zexpect_equal(ret, -1, "expected failure for oversized optlen on IP_ADD_MEMBERSHIP");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       NULL, sizeof(mreq));
	zexpect_equal(ret, -1, "expected failure for NULL optval on IP_ADD_MEMBERSHIP");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_DROP_MEMBERSHIP,
			       NULL, sizeof(mreq));
	zexpect_equal(ret, -1, "expected failure for NULL optval on IP_DROP_MEMBERSHIP");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	/* Drop and re-join multicast group using struct net_ip_mreq */
	memset(&mreq, 0, sizeof(mreq));
	mreq.imr_multiaddr = my_mcast_addr2;
	mreq.imr_interface.s_addr = ifaddr->address.in_addr.s_addr;

	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_DROP_MEMBERSHIP,
			       &mreq, sizeof(mreq));
	zexpect_equal(ret, 0, "setsockopt(IP_DROP_MEMBERSHIP, ip_mreq) failed (%d)", errno);

	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreq, sizeof(mreq));
	zexpect_equal(ret, 0, "setsockopt(IP_ADD_MEMBERSHIP, ip_mreq) failed (%d)", errno);

	/* Also verify ip_mreq with INADDR_ANY interface and invalid multiaddr */
	mreq.imr_interface.s_addr = NET_INADDR_ANY;
	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_DROP_MEMBERSHIP,
			       &mreq, sizeof(mreq));
	zexpect_equal(ret, 0, "setsockopt(IP_DROP_MEMBERSHIP, ip_mreq ANY) failed (%d)", errno);

	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreq, sizeof(mreq));
	zexpect_equal(ret, 0, "setsockopt(IP_ADD_MEMBERSHIP, ip_mreq ANY) failed (%d)", errno);

	mreq.imr_multiaddr.s_addr = NET_INADDR_ANY;
	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreq, sizeof(mreq));
	zexpect_equal(ret, -1, "expected failure for INADDR_ANY multiaddr");
	zexpect_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	/* An interface address that is not local must not fall back to another interface */
	mreq.imr_multiaddr = my_mcast_addr2;
	zassert_equal(zsock_inet_pton(NET_AF_INET, "192.0.2.250", &mreq.imr_interface), 1,
		      "inet_pton failed");
	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreq, sizeof(mreq));
	zexpect_equal(ret, -1, "expected failure for unknown interface address");
	zexpect_equal(errno, ENODEV, "expected ENODEV, got %d", errno);

	/* A nonexistent interface index must also fail with ENODEV on join */
	memset(&mreqn_join, 0, sizeof(mreqn_join));
	mreqn_join.imr_multiaddr = my_mcast_addr2;
	mreqn_join.imr_ifindex = 99;
	ret = zsock_setsockopt(server_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreqn_join, sizeof(mreqn_join));
	zexpect_equal(ret, -1, "expected failure for unknown ifindex");
	zexpect_equal(errno, ENODEV, "expected ENODEV, got %d", errno);

	/* Verify multicast traffic still flows after ip_mreq join + in_addr MULTICAST_IF */
	ret = zsock_sendto(sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			   (struct net_sockaddr *)&dst_addr, sizeof(dst_addr));
	zexpect_equal(ret, STRLEN(TEST_STR_SMALL),
		      "invalid send len (was %d expected %zu) (%d)",
		      ret, STRLEN(TEST_STR_SMALL), -errno);

	addrlen = sizeof(saddr4);
	ret = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
			     0, (struct net_sockaddr *)&saddr4, &addrlen);
	zexpect_true(ret >= 0, "recvfrom fail");
	zexpect_equal(ret, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zexpect_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1,
			  "wrong data");

	ret = zsock_close(sock);
	zassert_equal(ret, 0, "Cannot close socket (%d)", -errno);

	ret = zsock_close(server_sock);
	zassert_equal(ret, 0, "Cannot close socket (%d)", -errno);

	test_started = false;
	loopback_enable_address_swap(true);
}

#if defined(CONFIG_NET_CONTEXT_CLAMP_PORT_RANGE)

#define PORT_RANGE(lower, upper) \
	(uint32_t)(((uint16_t)(upper) << 16) | (uint16_t)(lower))

static void check_port_range(struct net_sockaddr *my_addr,
			     size_t my_addr_len,
			     struct net_sockaddr *local_addr,
			     size_t local_addr_len)
{
	net_sa_family_t family = NET_AF_UNSPEC;
	uint32_t optval;
	net_socklen_t addr_len;
	net_socklen_t optlen;
	int sock;
	int ret, err;

	addr_len = local_addr_len;

	if (my_addr->sa_family == NET_AF_INET) {
		family = NET_AF_INET;
	} else if (my_addr->sa_family == NET_AF_INET6) {
		family = NET_AF_INET6;
	} else {
		zassert_true(false, "Invalid address family %d",
			     my_addr->sa_family);
	}

	sock = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	optval = PORT_RANGE(1024, 1500);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, sizeof(optval));
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	optval = 0; optlen = 0U;
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, optlen);
	err = -errno;
	zexpect_equal(ret, -1, "setsockopt failed (%d)", err);

	optval = 0; optlen = sizeof(uint64_t);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, optlen);
	err = -errno;
	zexpect_equal(ret, -1, "setsockopt failed (%d)", err);

	optval = PORT_RANGE(0, 0);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, sizeof(optval));
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	/* Linux allows setting the invalid port range but that is not
	 * then taken into use when we bind the socket.
	 */
	optval = PORT_RANGE(1024, 0);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, sizeof(optval));
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	optval = PORT_RANGE(0, 1024);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, sizeof(optval));
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	/* Then set a valid range and verify that bound socket is using it */
	optval = PORT_RANGE(10000, 10010);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, sizeof(optval));
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	optval = 0; optlen = sizeof(optval);
	ret = zsock_getsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, &optlen);
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);
	zexpect_equal(optval, PORT_RANGE(10000, 10010), "Invalid port range");

	ret = zsock_bind(sock, my_addr, my_addr_len);
	err = -errno;
	zexpect_equal(ret, 0, "bind failed (%d)", err);

	ret = zsock_getsockname(sock, local_addr, &addr_len);
	err = -errno;
	zexpect_equal(ret, 0, "getsockname failed (%d)", err);

	/* The port should be in the range */
	zexpect_true(net_ntohs(net_sin(local_addr)->sin_port) >= 10000 &&
		     net_ntohs(net_sin(local_addr)->sin_port) <= 10010,
		     "Invalid port %d", net_ntohs(net_sin(local_addr)->sin_port));

	(void)zsock_close(sock);

	/* Try setting invalid range and verify that we do not net a port from that
	 * range.
	 */
	sock = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);

	optval = PORT_RANGE(1001, 1000);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, sizeof(optval));
	err = -errno;
	zexpect_equal(ret, -1, "setsockopt failed (%d)", err);
	zexpect_equal(err, -EINVAL, "Invalid errno (%d)", -err);

	/* Port range cannot be just one port */
	optval = PORT_RANGE(1001, 1001);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, sizeof(optval));
	err = -errno;
	zexpect_equal(ret, -1, "setsockopt failed (%d)", err);
	zexpect_equal(err, -EINVAL, "Invalid errno (%d)", -err);

	optval = PORT_RANGE(0, 1000);
	ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_LOCAL_PORT_RANGE,
			       &optval, sizeof(optval));
	err = -errno;
	zexpect_equal(ret, 0, "setsockopt failed (%d)", err);

	ret = zsock_bind(sock, my_addr, my_addr_len);
	err = -errno;
	zexpect_equal(ret, 0, "bind failed (%d)", err);

	addr_len = local_addr_len;
	ret = zsock_getsockname(sock, local_addr, &addr_len);
	err = -errno;
	zexpect_equal(ret, 0, "getsockname failed (%d)", err);

	/* The port should not be in the range */
	zexpect_false(net_ntohs(net_sin(local_addr)->sin_port) >= 1000 &&
		      net_ntohs(net_sin(local_addr)->sin_port) <= 1001,
		      "Invalid port %d", net_ntohs(net_sin(local_addr)->sin_port));

	(void)zsock_close(sock);
}
#endif

ZTEST(net_socket_udp, test_clamp_udp_tcp_port_range)
{
#if defined(CONFIG_NET_CONTEXT_CLAMP_PORT_RANGE)
	struct net_sockaddr_in my_addr4 = {
		.sin_family = NET_AF_INET,
		.sin_port = 0,
		.sin_addr = { { { 192, 0, 2, 2 } } },
	};
	struct net_sockaddr_in6 my_addr6 = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = 0,
		.sin6_addr = net_in6addr_loopback,
	};
	struct net_sockaddr_in local_addr4;
	struct net_sockaddr_in6 local_addr6;

	/* First try with a IPv4 socket */
	check_port_range((struct net_sockaddr *)&my_addr4, sizeof(my_addr4),
			 (struct net_sockaddr *)&local_addr4, sizeof(local_addr4));

	/* Finally try with a IPv6 socket */
	check_port_range((struct net_sockaddr *)&my_addr6, sizeof(my_addr6),
			 (struct net_sockaddr *)&local_addr6, sizeof(local_addr6));
#else
	ztest_test_skip();
#endif
}

static void test_dgram_peer_addr_reset(int sock_c, int sock_s1, int sock_s2,
				       struct net_sockaddr *addr_c, net_socklen_t addrlen_c,
				       struct net_sockaddr *addr_s1, net_socklen_t addrlen_s1,
				       struct net_sockaddr *addr_s2, net_socklen_t addrlen_s2)
{
	uint8_t tx_buf = 0xab;
	uint8_t rx_buf;
	struct net_sockaddr_storage unspec = {
		.ss_family = NET_AF_UNSPEC,
	};
	int rv;

	rv = zsock_bind(sock_c, addr_c, addrlen_c);
	zassert_equal(rv, 0, "client bind failed");

	rv = zsock_bind(sock_s1, addr_s1, addrlen_s1);
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(sock_s2, addr_s2, addrlen_s2);
	zassert_equal(rv, 0, "server bind failed");

	/* Connect client socket to a specific peer address. */
	rv = zsock_connect(sock_c, addr_s1, addrlen_s1);
	zassert_equal(rv, 0, "connect failed");

	/* Verify that a datagram is not received from other address */
	rv = zsock_sendto(sock_s2, &tx_buf, sizeof(tx_buf), 0, addr_c, addrlen_c);
	zassert_equal(rv, sizeof(tx_buf), "send failed");

	/* Give the packet a chance to go through the net stack */
	k_msleep(10);

	rv = zsock_recv(sock_c, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, -1, "recv should've failed");
	zassert_equal(errno, EAGAIN, "incorrect errno");

	/* Reset peer address */
	rv = zsock_connect(sock_c, (struct net_sockaddr *)&unspec, sizeof(unspec));
	zassert_equal(rv, 0, "connect failed");

	/* Verify that a datagram can be received from other address */
	rv = zsock_sendto(sock_s2, &tx_buf, sizeof(tx_buf), 0, addr_c, addrlen_c);
	zassert_equal(rv, sizeof(tx_buf), "send failed");

	/* Give the packet a chance to go through the net stack */
	k_msleep(10);

	rx_buf = 0;
	rv = zsock_recv(sock_c, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, sizeof(rx_buf), "recv failed %d", errno);
	zassert_equal(rx_buf, tx_buf, "wrong data");

	rv = zsock_close(sock_c);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock_s1);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(sock_s2);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v4_dgram_peer_addr_reset)
{
	int client_sock;
	int server_sock_1;
	int server_sock_2;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr_1;
	struct net_sockaddr_in server_addr_2;

	prepare_sock_udp_v4(MY_IPV4_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock_1, &server_addr_1);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT + 1, &server_sock_2, &server_addr_2);

	test_dgram_peer_addr_reset(client_sock, server_sock_1, server_sock_2,
				   (struct net_sockaddr *)&client_addr, sizeof(client_addr),
				   (struct net_sockaddr *)&server_addr_1, sizeof(server_addr_1),
				   (struct net_sockaddr *)&server_addr_2, sizeof(server_addr_2));
}

ZTEST(net_socket_udp, test_v6_dgram_peer_addr_reset)
{
	int client_sock;
	int server_sock_1;
	int server_sock_2;
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr_1;
	struct net_sockaddr_in6 server_addr_2;

	prepare_sock_udp_v6(MY_IPV6_ADDR, CLIENT_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock_1, &server_addr_1);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT + 1, &server_sock_2, &server_addr_2);

	test_dgram_peer_addr_reset(client_sock, server_sock_1, server_sock_2,
				   (struct net_sockaddr *)&client_addr, sizeof(client_addr),
				   (struct net_sockaddr *)&server_addr_1, sizeof(server_addr_1),
				   (struct net_sockaddr *)&server_addr_2, sizeof(server_addr_2));
}

static void comm_sendmsg_recvmsg_hop_limit(int client_sock,
					   struct net_sockaddr *client_addr,
					   net_socklen_t client_addrlen,
					   const struct net_msghdr *client_msg,
					   int server_sock,
					   struct net_sockaddr *server_addr,
					   net_socklen_t server_addrlen,
					   struct net_msghdr *msg,
					   void *cmsgbuf, int cmsgbuf_len,
					   bool expect_control_data)
{
#define MAX_BUF_LEN 64
	char buf[MAX_BUF_LEN];
	struct net_iovec io_vector[1];
	ssize_t sent;
	ssize_t recved;
	struct net_sockaddr addr;
	net_socklen_t addrlen = server_addrlen;
	int len, i;

	zassert_not_null(client_addr, "null client addr");
	zassert_not_null(server_addr, "null server addr");

	/*
	 * Test client -> server sending
	 */

	sent = zsock_sendmsg(client_sock, client_msg, 0);
	zassert_true(sent > 0, "sendmsg failed, %s (%d)", strerror(errno), -errno);

	/* One negative test with invalid msg_iov */
	memset(msg, 0, sizeof(*msg));
	recved = zsock_recvmsg(server_sock, msg, 0);
	zassert_true(recved < 0 && errno == ENOMEM, "Wrong errno (%d)", errno);

	for (i = 0, len = 0; i < client_msg->msg_iovlen; i++) {
		len += client_msg->msg_iov[i].iov_len;
	}

	zassert_equal(sent, len, "iovec len (%d) vs sent (%zu)", len, sent);

	/* Test first with one iovec */
	io_vector[0].iov_base = buf;
	io_vector[0].iov_len = sizeof(buf);

	memset(msg, 0, sizeof(*msg));
	if (cmsgbuf != NULL) {
		memset(cmsgbuf, 0, cmsgbuf_len);
	}
	msg->msg_control = cmsgbuf;
	msg->msg_controllen = cmsgbuf_len;
	msg->msg_iov = io_vector;
	msg->msg_iovlen = 1;
	msg->msg_name = &addr;
	msg->msg_namelen = addrlen;

	/* Test normal recvmsg() */
	clear_buf(rx_buf);
	recved = zsock_recvmsg(server_sock, msg, 0);
	zassert_true(recved > 0, "recvfrom fail");
	zassert_equal(recved, len, "unexpected received bytes");
	zassert_equal(msg->msg_iovlen, 1, "recvmsg should not modify msg_iovlen");
	zassert_equal(msg->msg_iov[0].iov_len, sizeof(buf),
		      "recvmsg should not modify buffer length");
	zassert_mem_equal(buf, TEST_STR_SMALL, len,
			  "wrong data (%s)", rx_buf);
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/* Control data should be empty */
	if (!expect_control_data) {
		zassert_equal(msg->msg_controllen, 0,
			      "We received control data (%u vs %zu)",
			      0U, msg->msg_controllen);
	}
}

static void run_ancillary_recvmsg_hoplimit_test(int client_sock,
						struct net_sockaddr *client_addr,
						int client_addr_len,
						int server_sock,
						struct net_sockaddr *server_addr,
						int server_addr_len)
{
	int rv;
	int opt;
	net_socklen_t optlen;
	struct net_msghdr msg;
	struct net_msghdr server_msg;
	struct net_iovec io_vector[1];
	struct net_cmsghdr *cmsg, *prevcmsg;
	int send_hop_limit = 90, recv_hop_limit = 0;
	union {
		struct net_cmsghdr hdr;
		unsigned char  buf[NET_CMSG_SPACE(sizeof(int))];
	} cmsgbuf;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_CONTEXT_RECV_HOPLIMIT);

	rv = zsock_bind(server_sock, server_addr, server_addr_len);
	zassert_equal(rv, 0, "server bind failed");

	rv = zsock_bind(client_sock, client_addr, client_addr_len);
	zassert_equal(rv, 0, "client bind failed");

	io_vector[0].iov_base = TEST_STR_SMALL;
	io_vector[0].iov_len = strlen(TEST_STR_SMALL);

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));

	memset(&msg, 0, sizeof(msg));
	msg.msg_name = server_addr;
	msg.msg_namelen = server_addr_len;
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
	if (client_addr->sa_family == NET_AF_INET) {
		cmsg->cmsg_level = NET_IPPROTO_IP;
		cmsg->cmsg_type = ZSOCK_IP_TTL;
	} else {
		cmsg->cmsg_level = NET_IPPROTO_IPV6;
		cmsg->cmsg_type = ZSOCK_IPV6_HOPLIMIT;
	}

	*(int *)NET_CMSG_DATA(cmsg) = send_hop_limit;

	comm_sendmsg_recvmsg_hop_limit(client_sock,
				       client_addr,
				       client_addr_len,
				       &msg,
				       server_sock,
				       server_addr,
				       server_addr_len,
				       &server_msg,
				       &cmsgbuf.buf,
				       sizeof(cmsgbuf.buf),
				       true);

	for (prevcmsg = NULL, cmsg = NET_CMSG_FIRSTHDR(&server_msg);
	     cmsg != NULL && prevcmsg != cmsg;
	     prevcmsg = cmsg, cmsg = NET_CMSG_NXTHDR(&server_msg, cmsg)) {
		if (client_addr->sa_family == NET_AF_INET) {
			if (cmsg->cmsg_level == NET_IPPROTO_IP &&
			    cmsg->cmsg_type == ZSOCK_IP_TTL) {
				recv_hop_limit = *(int *)NET_CMSG_DATA(cmsg);
				break;
			}
		} else {
			if (cmsg->cmsg_level == NET_IPPROTO_IPV6 &&
			    cmsg->cmsg_type == ZSOCK_IPV6_HOPLIMIT) {
				recv_hop_limit = *(int *)NET_CMSG_DATA(cmsg);
				break;
			}
		}
	}

	/* As we have not set the socket option, the hop_limit should not be set */
	zassert_equal(recv_hop_limit, 0, "Hop limit set!");

	opt = 1;
	optlen = sizeof(opt);
	if (server_addr->sa_family == NET_AF_INET) {
		rv = zsock_setsockopt(server_sock, NET_IPPROTO_IP,
				      ZSOCK_IP_RECVTTL, &opt, optlen);
	} else {
		rv = zsock_setsockopt(server_sock, NET_IPPROTO_IPV6,
				      ZSOCK_IPV6_RECVHOPLIMIT, &opt, optlen);
	}
	zassert_equal(rv, 0, "setsockopt failed (%d)", -errno);

	memset(&cmsgbuf, 0, sizeof(cmsgbuf));

	memset(&msg, 0, sizeof(msg));
	msg.msg_name = server_addr;
	msg.msg_namelen = server_addr_len;
	msg.msg_iov = io_vector;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = NET_CMSG_LEN(sizeof(int));
	if (client_addr->sa_family == NET_AF_INET) {
		cmsg->cmsg_level = NET_IPPROTO_IP;
		cmsg->cmsg_type = ZSOCK_IP_TTL;
	} else {
		cmsg->cmsg_level = NET_IPPROTO_IPV6;
		cmsg->cmsg_type = ZSOCK_IPV6_HOPLIMIT;
	}

	*(int *)NET_CMSG_DATA(cmsg) = send_hop_limit;

	comm_sendmsg_recvmsg_hop_limit(client_sock,
				       client_addr,
				       client_addr_len,
				       &msg,
				       server_sock,
				       server_addr,
				       server_addr_len,
				       &server_msg,
				       &cmsgbuf.buf,
				       sizeof(cmsgbuf.buf),
				       true);

	for (prevcmsg = NULL, cmsg = NET_CMSG_FIRSTHDR(&server_msg);
	     cmsg != NULL && prevcmsg != cmsg;
	     prevcmsg = cmsg, cmsg = NET_CMSG_NXTHDR(&server_msg, cmsg)) {
		if (client_addr->sa_family == NET_AF_INET) {
			if (cmsg->cmsg_level == NET_IPPROTO_IP &&
			    cmsg->cmsg_type == ZSOCK_IP_TTL) {
				recv_hop_limit = *(int *)NET_CMSG_DATA(cmsg);
				break;
			}
		} else {
			if (cmsg->cmsg_level == NET_IPPROTO_IPV6 &&
			    cmsg->cmsg_type == ZSOCK_IPV6_HOPLIMIT) {
				recv_hop_limit = *(int *)NET_CMSG_DATA(cmsg);
				break;
			}
		}
	}

	zassert_equal(send_hop_limit, recv_hop_limit, "Hop limit not parsed correctly");
}

ZTEST_USER(net_socket_udp, test_recvmsg_ancillary_ipv4_hoplimit_data_user)
{
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	int client_sock;
	int server_sock;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	run_ancillary_recvmsg_hoplimit_test(client_sock,
					    (struct net_sockaddr *)&client_addr,
					    sizeof(client_addr),
					    server_sock,
					    (struct net_sockaddr *)&server_addr,
					    sizeof(server_addr));
}

ZTEST_USER(net_socket_udp, test_recvmsg_ancillary_ipv6_hoplimit_data_user)
{
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;
	int client_sock;
	int server_sock;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	run_ancillary_recvmsg_hoplimit_test(client_sock,
					    (struct net_sockaddr *)&client_addr,
					    sizeof(client_addr),
					    server_sock,
					    (struct net_sockaddr *)&server_addr,
					    sizeof(server_addr));
}

static void sendto_recvfrom(int client_sock,
			    struct net_sockaddr *client_addr,
			    net_socklen_t client_addrlen,
			    int server_sock,
			    struct net_sockaddr *server_addr,
			    net_socklen_t server_addrlen,
			    bool expect_failure)
{
	ssize_t sent = 0;
	ssize_t recved = 0;
	struct net_sockaddr addr;
	net_socklen_t addrlen;
	struct net_sockaddr addr2;
	net_socklen_t addrlen2;

	zassert_not_null(client_addr, "null client addr");
	zassert_not_null(server_addr, "null server addr");

	/*
	 * Test client -> server sending
	 */

	sent = zsock_sendto(client_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL),
			    0, server_addr, server_addrlen);
	zassert_equal(sent, strlen(TEST_STR_SMALL), "sendto failed");

	k_msleep(100);

	/* Test normal recvfrom() */
	(void)memset(&addr, 0, sizeof(addr));
	addrlen = sizeof(addr);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(server_sock, rx_buf, sizeof(rx_buf),
				0, &addr, &addrlen);
	zassert_true(recved >= 0, "recvfrom fail");
	zassert_equal(recved, strlen(TEST_STR_SMALL),
		      "unexpected received bytes");
	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR_SMALL), "wrong data");
	zassert_equal(addrlen, client_addrlen, "unexpected addrlen");

	/*
	 * Test server -> client sending
	 */

	sent = zsock_sendto(server_sock, TEST_STR2, sizeof(TEST_STR2) - 1,
			    0, &addr, addrlen);
	zassert_equal(sent, STRLEN(TEST_STR2), "sendto failed");

	/* Test normal recvfrom() */
	(void)memset(&addr2, 0, sizeof(addr2));
	addrlen2 = sizeof(addr2);
	clear_buf(rx_buf);
	recved = zsock_recvfrom(client_sock, rx_buf, sizeof(rx_buf),
				expect_failure ? ZSOCK_MSG_DONTWAIT : 0,
				&addr2, &addrlen2);
	if (!expect_failure) {
		zassert_true(recved >= 0, "recvfrom fail");
		zassert_equal(recved, STRLEN(TEST_STR2),
			      "unexpected received bytes");
		zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR2), "wrong data");
		zassert_equal(addrlen2, server_addrlen, "unexpected addrlen");
	} else {
		/* We should not receive anything as the socket is shutdown for
		 * receiving.
		 */
		zassert_equal(recved, -1, "recvfrom should fail (got %zu)", recved);
	}
}

ZTEST_USER(net_socket_udp, test_udp_shutdown_recv)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	rv = zsock_bind(server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr));
	zassert_equal(rv, 0, "bind failed");

	sendto_recvfrom(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr),
			server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr),
			false);

	/* Shutdown UDP socket for receiving and verify that we do not get any data. */
	rv = zsock_shutdown(client_sock, ZSOCK_SHUT_RD);
	zassert_equal(rv, 0, "shutdown failed (%d)", -errno);

	sendto_recvfrom(client_sock,
			(struct net_sockaddr *)&client_addr,
			sizeof(client_addr),
			server_sock,
			(struct net_sockaddr *)&server_addr,
			sizeof(server_addr),
			true);

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

#define BLOCKED_RECV_TIMEOUT_MS 500

static K_THREAD_STACK_DEFINE(blocked_recv_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread blocked_recv_thread;
static ssize_t blocked_recv_ret;
static int blocked_recv_errno;

static void blocked_recv_fn(void *p1, void *p2, void *p3)
{
	char buf[sizeof(TEST_STR_SMALL)];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	blocked_recv_ret = zsock_recv(POINTER_TO_INT(p1), buf, sizeof(buf), 0);
	blocked_recv_errno = errno;
}

static int prepare_blocked_recv_sock(struct net_sockaddr_in *addr)
{
	struct zsock_timeval timeout = {
		.tv_usec = BLOCKED_RECV_TIMEOUT_MS * USEC_PER_MSEC,
	};
	int sock;
	int ret;

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock, addr);

	ret = zsock_bind(sock, (struct net_sockaddr *)addr, sizeof(*addr));
	zassert_ok(ret, "bind failed (%d)", errno);
	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
			       sizeof(timeout));
	zassert_ok(ret, "setsockopt failed (%d)", errno);

	return sock;
}

static void check_blocked_recv_waits(void)
{
	int ret = k_thread_join(&blocked_recv_thread, K_MSEC(BLOCKED_RECV_TIMEOUT_MS / 5));

	zassert_equal(ret, -EAGAIN, "the thread did not wait (%d)", ret);
}

static void wait_for_blocked_thread(void)
{
	char state[32];
	int i;

	for (i = 0; i < BLOCKED_RECV_TIMEOUT_MS; i++) {
		(void)k_thread_state_str(&blocked_recv_thread, state, sizeof(state));
		if (strstr(state, "pending") != NULL) {
			return;
		}

		k_msleep(1);
	}

	zassert_unreachable("the thread did not block");
}

static void start_blocked_recv(int sock, k_thread_entry_t fn)
{
	k_thread_create(&blocked_recv_thread, blocked_recv_stack,
			K_THREAD_STACK_SIZEOF(blocked_recv_stack), fn,
			INT_TO_POINTER(sock), NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
}

static void check_blocked_recv_returns(ssize_t expected)
{
	int ret = k_thread_join(&blocked_recv_thread, K_MSEC(2 * BLOCKED_RECV_TIMEOUT_MS));

	if (ret != 0) {
		k_thread_abort(&blocked_recv_thread);
	}

	zassert_ok(ret, "the thread did not return (%d)", ret);
	zassert_equal(blocked_recv_ret, expected, "returned %d (%d)", (int)blocked_recv_ret,
		      blocked_recv_errno);
}

static void send_to_blocked_recv(struct net_sockaddr_in *server_addr, size_t len)
{
	struct net_sockaddr_in addr;
	ssize_t sent;
	int sock;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &sock, &addr);

	sent = zsock_sendto(sock, TEST_STR_SMALL, len, 0, (struct net_sockaddr *)server_addr,
			    sizeof(*server_addr));
	zassert_equal(sent, len, "sendto returned %d (%d)", (int)sent, errno);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_shutdown_wakes_blocked_recv)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_waits();

	zassert_ok(zsock_shutdown(sock, ZSOCK_SHUT_RD), "shutdown failed (%d)", errno);
	check_blocked_recv_returns(0);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

static K_THREAD_STACK_DEFINE(second_recv_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread second_recv_thread;
static ssize_t second_recv_ret;
static int second_recv_errno;

static void second_recv_fn(void *p1, void *p2, void *p3)
{
	char buf[sizeof(TEST_STR_SMALL)];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	second_recv_ret = zsock_recv(POINTER_TO_INT(p1), buf, sizeof(buf), 0);
	second_recv_errno = errno;
}

ZTEST(net_socket_udp, test_shutdown_wakes_every_blocked_recv)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	int ret;

	start_blocked_recv(sock, blocked_recv_fn);
	k_thread_create(&second_recv_thread, second_recv_stack,
			K_THREAD_STACK_SIZEOF(second_recv_stack), second_recv_fn,
			INT_TO_POINTER(sock), NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	check_blocked_recv_waits();

	zassert_ok(zsock_shutdown(sock, ZSOCK_SHUT_RD), "shutdown failed (%d)", errno);
	check_blocked_recv_returns(0);

	ret = k_thread_join(&second_recv_thread, K_MSEC(BLOCKED_RECV_TIMEOUT_MS / 5));
	if (ret != 0) {
		k_thread_abort(&second_recv_thread);
	}

	zassert_ok(ret, "the second thread did not return (%d)", ret);
	zassert_equal(second_recv_ret, 0, "returned %d (%d)", (int)second_recv_ret,
		      second_recv_errno);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_recv_after_shutdown)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);

	zassert_ok(zsock_shutdown(sock, ZSOCK_SHUT_RD), "shutdown failed (%d)", errno);

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_returns(0);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_nonblocking_recv_after_shutdown)
{
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	ssize_t ret;

	zassert_ok(zsock_shutdown(sock, ZSOCK_SHUT_RD), "shutdown failed (%d)", errno);

	ret = zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv returned %d", (int)ret);
	zassert_equal(errno, EAGAIN, "errno %d", errno);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_recv_after_empty_datagram)
{
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	ssize_t ret;

	send_to_blocked_recv(&addr, 0);
	send_to_blocked_recv(&addr, STRLEN(TEST_STR_SMALL));

	ret = zsock_recv(sock, buf, sizeof(buf), 0);
	zassert_ok(ret, "recv returned %d (%d)", (int)ret, errno);
	ret = zsock_recv(sock, buf, sizeof(buf), 0);
	zassert_equal(ret, STRLEN(TEST_STR_SMALL), "recv returned %d (%d)", (int)ret, errno);
	zassert_mem_equal(buf, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL));

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

static void pass_null_packet(int sock, int status)
{
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);

	zassert_not_null(ctx, "no net_context behind the socket");
	ctx->recv_cb(ctx, NULL, NULL, NULL, status, ctx->user_data);
}

static void pass_datagram(int sock, const char *data, size_t len)
{
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);
	struct net_pkt *pkt;

	zassert_not_null(ctx, "no net_context behind the socket");

	pkt = net_pkt_alloc_with_buffer(net_if_get_default(), len, NET_AF_INET, NET_IPPROTO_UDP,
					K_NO_WAIT);
	zassert_not_null(pkt, "no packet");
	zassert_ok(net_pkt_write(pkt, data, len), "write failed");
	net_pkt_cursor_init(pkt);

	ctx->recv_cb(ctx, pkt, NULL, NULL, 0, ctx->user_data);
}

static void check_so_error(int sock, int expected)
{
	int error = -1;
	net_socklen_t optlen = sizeof(error);

	zassert_ok(zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &error, &optlen),
		   "getsockopt failed (%d)", errno);
	zassert_equal(error, expected, "SO_ERROR %d", error);
}

ZTEST(net_socket_udp, test_so_error_clears_the_error)
{
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	struct zsock_pollfd pfd = {
		.events = ZSOCK_POLLIN,
	};
	int client_sock;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &pfd.fd, &server_addr);
	zassert_ok(zsock_bind(pfd.fd, (struct net_sockaddr *)&server_addr, sizeof(server_addr)),
		   "bind failed (%d)", errno);

	for (int i = 0; i < 2; i++) {
		zassert_equal(zsock_sendto(client_sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), 0,
					   (struct net_sockaddr *)&server_addr,
					   sizeof(server_addr)),
			      STRLEN(TEST_STR_SMALL), "sendto failed (%d)", errno);
		zassert_equal(zsock_poll(&pfd, 1, 1000), 1);
		zassert_equal(pfd.revents, ZSOCK_POLLIN, "revents 0x%x", pfd.revents);

		pass_null_packet(pfd.fd, -ENOTCONN);
		zassert_equal(zsock_poll(&pfd, 1, 0), 1);
		zassert_equal(pfd.revents, ZSOCK_POLLIN | ZSOCK_POLLERR, "revents 0x%x",
			      pfd.revents);

		check_so_error(pfd.fd, ENOTCONN);
		check_so_error(pfd.fd, 0);
		zassert_equal(zsock_poll(&pfd, 1, 0), 1);
		zassert_equal(pfd.revents, ZSOCK_POLLIN, "revents 0x%x", pfd.revents);

		zassert_equal(zsock_recv(pfd.fd, buf, sizeof(buf), 0), STRLEN(TEST_STR_SMALL),
			      "recv failed (%d)", errno);
		zassert_ok(zsock_poll(&pfd, 1, 0), "revents 0x%x", pfd.revents);
	}

	zassert_ok(zsock_close(client_sock), "close failed (%d)", errno);
	zassert_ok(zsock_close(pfd.fd), "close failed (%d)", errno);
}

static short blocked_poll_revents;

static void blocked_poll_fn(void *p1, void *p2, void *p3)
{
	struct zsock_pollfd pfd = {
		.fd = POINTER_TO_INT(p1),
		.events = ZSOCK_POLLIN,
	};

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	blocked_recv_ret = zsock_poll(&pfd, 1, 4 * BLOCKED_RECV_TIMEOUT_MS);
	blocked_recv_errno = errno;
	blocked_poll_revents = pfd.revents;
}

ZTEST(net_socket_udp, test_null_packet_keeps_recv_waiting)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_waits();

	pass_null_packet(sock, 0);
	check_blocked_recv_waits();

	send_to_blocked_recv(&addr, STRLEN(TEST_STR_SMALL));
	check_blocked_recv_returns(STRLEN(TEST_STR_SMALL));

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_null_packet_keeps_poll_waiting)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);

	start_blocked_recv(sock, blocked_poll_fn);
	check_blocked_recv_waits();

	pass_null_packet(sock, 0);
	check_blocked_recv_waits();

	send_to_blocked_recv(&addr, STRLEN(TEST_STR_SMALL));
	check_blocked_recv_returns(1);
	zassert_equal(blocked_poll_revents, ZSOCK_POLLIN, "revents 0x%x", blocked_poll_revents);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

static void null_packet_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	pass_null_packet(POINTER_TO_INT(p1), 0);
	blocked_recv_ret = 0;
}

ZTEST(net_socket_udp, test_null_packet_does_not_wait_for_socket_lock)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);
	int ret;

	zassert_not_null(ctx, "no net_context behind the socket");

	blocked_recv_ret = -1;
	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	start_blocked_recv(sock, null_packet_fn);
	ret = k_thread_join(&blocked_recv_thread, K_MSEC(BLOCKED_RECV_TIMEOUT_MS / 5));
	(void)k_mutex_unlock(ctx->cond.lock);

	check_blocked_recv_returns(0);
	zassert_ok(ret, "the callback waited for the socket lock (%d)", ret);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_driver_error_ends_blocked_recv)
{
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	ssize_t ret;

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_waits();

	pass_null_packet(sock, -ENETDOWN);
	check_blocked_recv_returns(-1);
	zassert_equal(blocked_recv_errno, ENETDOWN, "errno %d", blocked_recv_errno);
	check_so_error(sock, 0);

	pass_datagram(sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL));
	ret = zsock_recv(sock, buf, sizeof(buf), 0);
	zassert_equal(ret, STRLEN(TEST_STR_SMALL), "recv returned %d (%d)", (int)ret, errno);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_driver_error_before_recv_fails_blocked_recv)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);

	pass_null_packet(sock, -ENOTCONN);

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_returns(-1);
	zassert_equal(blocked_recv_errno, ENOTCONN, "errno %d", blocked_recv_errno);
	check_so_error(sock, 0);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

static void check_recv_fails(int sock, int flags, int expected)
{
	char buf[sizeof(TEST_STR_SMALL)];
	ssize_t ret = zsock_recv(sock, buf, sizeof(buf), flags);

	zassert_equal(ret, -1, "recv returned %d", (int)ret);
	zassert_equal(errno, expected, "errno %d", errno);
}

ZTEST(net_socket_udp, test_recv_clears_driver_error)
{
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
	};
	ssize_t ret;

	pass_null_packet(sock, -ENETDOWN);

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_returns(-1);
	zassert_equal(blocked_recv_errno, ENETDOWN, "errno %d", blocked_recv_errno);

	zassert_ok(zsock_poll(&pfd, 1, 0), "revents 0x%x", pfd.revents);
	check_recv_fails(sock, ZSOCK_MSG_DONTWAIT, EAGAIN);
	check_so_error(sock, 0);

	pass_datagram(sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL));
	ret = zsock_recv(sock, buf, sizeof(buf), 0);
	zassert_equal(ret, STRLEN(TEST_STR_SMALL), "recv returned %d (%d)", (int)ret, errno);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_datagram_after_driver_error_is_read)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
	};

	pass_null_packet(sock, -ENETDOWN);
	check_so_error(sock, ENETDOWN);
	check_so_error(sock, 0);
	zassert_ok(zsock_poll(&pfd, 1, 0), "revents 0x%x", pfd.revents);

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_waits();

	send_to_blocked_recv(&addr, STRLEN(TEST_STR_SMALL));
	check_blocked_recv_returns(STRLEN(TEST_STR_SMALL));

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_recv_waits_on_if_so_error_is_read_first)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);

	zassert_not_null(ctx, "no net_context behind the socket");

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_waits();

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	pass_null_packet(sock, -ENETDOWN);
	check_so_error(sock, ENETDOWN);
	(void)k_mutex_unlock(ctx->cond.lock);
	check_blocked_recv_waits();

	send_to_blocked_recv(&addr, STRLEN(TEST_STR_SMALL));
	check_blocked_recv_returns(STRLEN(TEST_STR_SMALL));

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_driver_error_ends_one_blocked_recv)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	bool first_done;
	bool second_done;
	int ret;

	start_blocked_recv(sock, blocked_recv_fn);
	k_thread_create(&second_recv_thread, second_recv_stack,
			K_THREAD_STACK_SIZEOF(second_recv_stack), second_recv_fn,
			INT_TO_POINTER(sock), NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	check_blocked_recv_waits();

	pass_null_packet(sock, -ENETDOWN);
	first_done = k_thread_join(&blocked_recv_thread,
				   K_MSEC(BLOCKED_RECV_TIMEOUT_MS / 5)) == 0;
	second_done = k_thread_join(&second_recv_thread,
				    K_MSEC(BLOCKED_RECV_TIMEOUT_MS / 5)) == 0;

	zassert_ok(zsock_shutdown(sock, ZSOCK_SHUT_RD), "shutdown failed (%d)", errno);
	ret = k_thread_join(&second_recv_thread, K_MSEC(2 * BLOCKED_RECV_TIMEOUT_MS));
	if (ret != 0) {
		k_thread_abort(&second_recv_thread);
	}

	check_blocked_recv_returns(first_done ? -1 : 0);
	zassert_ok(ret, "the second thread did not return (%d)", ret);
	zassert_true(first_done != second_done, "the first thread %s, the second %s",
		     first_done ? "returned" : "waited", second_done ? "returned" : "waited");
	zassert_equal(second_recv_ret, second_done ? -1 : 0, "returned %d",
		      (int)second_recv_ret);
	zassert_equal(first_done ? blocked_recv_errno : second_recv_errno, ENETDOWN,
		      "errno %d", first_done ? blocked_recv_errno : second_recv_errno);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_datagram_and_error_before_recv_wakes)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);

	zassert_not_null(ctx, "no net_context behind the socket");

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_waits();

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	pass_datagram(sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL));
	pass_null_packet(sock, -ENETDOWN);
	(void)k_mutex_unlock(ctx->cond.lock);
	check_blocked_recv_returns(STRLEN(TEST_STR_SMALL));

	start_blocked_recv(sock, blocked_recv_fn);
	check_blocked_recv_returns(-1);
	zassert_equal(blocked_recv_errno, ENETDOWN, "errno %d", blocked_recv_errno);
	check_so_error(sock, 0);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_nonblocking_recv_reports_driver_error)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	int flags;

	pass_null_packet(sock, -ENETDOWN);
	check_recv_fails(sock, ZSOCK_MSG_DONTWAIT, ENETDOWN);
	check_recv_fails(sock, ZSOCK_MSG_DONTWAIT, EAGAIN);

	flags = zsock_fcntl(sock, ZVFS_F_GETFL, 0);
	zassert_true(flags >= 0, "fcntl failed (%d)", errno);
	zassert_ok(zsock_fcntl(sock, ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK), "fcntl failed (%d)",
		   errno);

	pass_null_packet(sock, -ENETDOWN);
	check_recv_fails(sock, 0, ENETDOWN);
	check_recv_fails(sock, 0, EAGAIN);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_nonblocking_recv_reads_datagram_before_error)
{
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	ssize_t ret;

	pass_datagram(sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL));
	pass_null_packet(sock, -ENETDOWN);

	ret = zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, STRLEN(TEST_STR_SMALL), "recv returned %d (%d)", (int)ret, errno);
	check_recv_fails(sock, ZSOCK_MSG_DONTWAIT, ENETDOWN);
	check_recv_fails(sock, ZSOCK_MSG_DONTWAIT, EAGAIN);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_peek_leaves_driver_error)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);

	pass_null_packet(sock, -ENETDOWN);
	check_recv_fails(sock, ZSOCK_MSG_PEEK | ZSOCK_MSG_DONTWAIT, EAGAIN);
	check_recv_fails(sock, ZSOCK_MSG_PEEK, ENETDOWN);
	check_recv_fails(sock, ZSOCK_MSG_PEEK, ENETDOWN);
	check_so_error(sock, ENETDOWN);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_peek_reads_datagram_before_error)
{
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	ssize_t ret;

	pass_datagram(sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL));
	pass_null_packet(sock, -ENETDOWN);

	ret = zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_PEEK | ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, STRLEN(TEST_STR_SMALL), "recv returned %d (%d)", (int)ret, errno);
	ret = zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, STRLEN(TEST_STR_SMALL), "recv returned %d (%d)", (int)ret, errno);
	check_recv_fails(sock, ZSOCK_MSG_DONTWAIT, ENETDOWN);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_driver_error_ends_blocked_poll)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);

	start_blocked_recv(sock, blocked_poll_fn);
	check_blocked_recv_waits();

	pass_null_packet(sock, -ENETDOWN);
	check_blocked_recv_returns(1);
	zassert_equal(blocked_poll_revents, ZSOCK_POLLERR, "revents 0x%x", blocked_poll_revents);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_poll_waits_on_if_so_error_is_read_first)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);

	zassert_not_null(ctx, "no net_context behind the socket");

	start_blocked_recv(sock, blocked_poll_fn);
	check_blocked_recv_waits();

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	pass_null_packet(sock, -ENETDOWN);
	check_so_error(sock, ENETDOWN);
	(void)k_mutex_unlock(ctx->cond.lock);
	check_blocked_recv_waits();

	send_to_blocked_recv(&addr, STRLEN(TEST_STR_SMALL));
	check_blocked_recv_returns(1);
	zassert_equal(blocked_poll_revents, ZSOCK_POLLIN, "revents 0x%x", blocked_poll_revents);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_poll_waits_on_if_recv_takes_error_first)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);
	char buf[sizeof(TEST_STR_SMALL)];
	ssize_t ret;
	int err;

	zassert_not_null(ctx, "no net_context behind the socket");

	start_blocked_recv(sock, blocked_poll_fn);
	check_blocked_recv_waits();

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	pass_null_packet(sock, -ENETDOWN);
	ret = zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	err = errno;
	(void)k_mutex_unlock(ctx->cond.lock);
	if (ret != -1 || err != ENETDOWN) {
		k_thread_abort(&blocked_recv_thread);
	}

	zassert_equal(ret, -1, "recv returned %d", (int)ret);
	zassert_equal(err, ENETDOWN, "errno %d", err);
	check_blocked_recv_waits();

	send_to_blocked_recv(&addr, STRLEN(TEST_STR_SMALL));
	check_blocked_recv_returns(1);
	zassert_equal(blocked_poll_revents, ZSOCK_POLLIN, "revents 0x%x", blocked_poll_revents);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_shutdown_ends_poll_after_so_error_was_read)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);

	zassert_not_null(ctx, "no net_context behind the socket");

	start_blocked_recv(sock, blocked_poll_fn);
	check_blocked_recv_waits();

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	pass_null_packet(sock, -ENETDOWN);
	check_so_error(sock, ENETDOWN);
	(void)k_mutex_unlock(ctx->cond.lock);
	check_blocked_recv_waits();

	zassert_ok(zsock_shutdown(sock, ZSOCK_SHUT_RD), "shutdown failed (%d)", errno);
	check_blocked_recv_returns(1);
	zassert_equal(blocked_poll_revents, ZSOCK_POLLIN | ZSOCK_POLLHUP, "revents 0x%x",
		      blocked_poll_revents);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_poll_reports_error_read_after_prepare)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);

	zassert_not_null(ctx, "no net_context behind the socket");

	pass_null_packet(sock, -ENETDOWN);

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	start_blocked_recv(sock, blocked_poll_fn);
	wait_for_blocked_thread();
	(void)k_mutex_unlock(ctx->cond.lock);
	check_so_error(sock, ENETDOWN);

	check_blocked_recv_returns(1);
	zassert_equal(blocked_poll_revents, ZSOCK_POLLERR, "revents 0x%x", blocked_poll_revents);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_shutdown_after_driver_error_ends_blocked_recv)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);

	zassert_not_null(ctx, "no net_context behind the socket");

	start_blocked_recv(sock, blocked_recv_fn);
	wait_for_blocked_thread();

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	pass_null_packet(sock, -ENOTCONN);
	zassert_ok(zsock_shutdown(sock, ZSOCK_SHUT_RD), "shutdown failed (%d)", errno);
	(void)k_mutex_unlock(ctx->cond.lock);

	check_blocked_recv_returns(0);

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_close_fails_blocked_recv_with_eintr)
{
	struct net_sockaddr_in addr;
	int sock = prepare_blocked_recv_sock(&addr);

	start_blocked_recv(sock, blocked_recv_fn);
	wait_for_blocked_thread();

	zassert_ok(zsock_close(sock), "close failed (%d)", errno);
	check_blocked_recv_returns(-1);
	zassert_equal(blocked_recv_errno, EINTR, "errno %d", blocked_recv_errno);
}

enum ipv4_mapped_to_ipv6_send_mode {
	IPV4_MAPPED_TO_IPV6_SENDTO,
	IPV4_MAPPED_TO_IPV6_SENDMSG,
};

void test_ipv4_mapped_to_ipv6_send_common(enum ipv4_mapped_to_ipv6_send_mode test_mode)
{
	int off = 0;
	int ret;
	int sock_s, sock_c;
	net_socklen_t addrlen;
	struct net_sockaddr_in addr_c4 = { 0 };
	struct net_sockaddr_in addr_s4 = { 0 };
	struct net_sockaddr_in6 addr_s6 = { 0 };
	struct net_sockaddr_in6 addr_recv = { 0 };
	struct net_in6_addr mapped_address = { 0 };

	/* Create IPv4 client socket */
	prepare_sock_udp_v4(MY_IPV4_ADDR, CLIENT_PORT, &sock_c, &addr_c4);
	/* Create IPv6 server socket */
	prepare_sock_udp_v6(ANY_IPV6_ADDR, SERVER_PORT, &sock_s, &addr_s6);

	/* Prepare server's IPv4 address and expected mapped address */
	addr_s4.sin_family = NET_AF_INET;
	addr_s4.sin_port = net_htons(SERVER_PORT);
	ret = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &addr_s4.sin_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	ret = zsock_inet_pton(NET_AF_INET6, MY_IPV4_MAPPED_ADDR, &mapped_address);
	zassert_equal(ret, 1, "inet_pton failed");

	/* Bind the client socket to ensure we check the correct address */
	ret = zsock_bind(sock_c, (struct net_sockaddr *)&addr_c4, sizeof(addr_c4));
	zassert_ok(ret, "bind failed, %d", errno);

	/* Turn off IPV6_V6ONLY on the server socket, so the socket becomes
	 * dual-stack.
	 */
	ret = zsock_setsockopt(sock_s, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &off, sizeof(off));
	zassert_ok(ret, "setsockopt failed, %d", errno);

	/* And bind it to ANY address */
	ret = zsock_bind(sock_s, (struct net_sockaddr *)&addr_s6, sizeof(addr_s6));
	zassert_ok(ret, "bind failed, %d", errno);

	/* Send datagram from IPv4 client socket to dual-stack server */
	ret = zsock_sendto(sock_c, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			   (struct net_sockaddr *)&addr_s4, sizeof(addr_s4));
	zexpect_equal(ret, sizeof(TEST_STR_SMALL) - 1,
		      "invalid send len (was %d expected %zu) (%d)",
		      ret, sizeof(TEST_STR_SMALL) - 1, errno);

	/* Give the packet a chance to go through the net stack */
	k_msleep(10);

	/* Server should get the datagram, with IPv4-to-IPv6 mapped address */
	addrlen = sizeof(addr_recv);
	clear_buf(rx_buf);
	ret = zsock_recvfrom(sock_s, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT,
			     (struct net_sockaddr *)&addr_recv, &addrlen);
	zassert_true(ret >= 0, "recvfrom fail (%d)", errno);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "unexpected received bytes");
	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR_SMALL), "wrong data");
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "unexpected addrlen");
	zassert_equal(addr_recv.sin6_family, NET_AF_INET6,
		      "IPv4-to-IPv6 mapped address should be NET_AF_INET6");
	zassert_equal(addr_recv.sin6_port, net_htons(CLIENT_PORT), "invalid port");
	zassert_mem_equal(&addr_recv.sin6_addr, &mapped_address,
			  sizeof(mapped_address), "invalid mapped address");

	/* Echo data back */
	if (test_mode == IPV4_MAPPED_TO_IPV6_SENDTO) {
		ret = zsock_sendto(sock_s, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
				   (struct net_sockaddr *)&addr_recv, addrlen);
		zexpect_equal(ret, sizeof(TEST_STR_SMALL) - 1,
			      "invalid send len (was %d expected %zu) (%d)",
			      ret, sizeof(TEST_STR_SMALL) - 1, errno);
	} else if (test_mode == IPV4_MAPPED_TO_IPV6_SENDMSG) {
		struct net_msghdr msg = { 0 };
		struct net_iovec io_vector[1] = { 0 };

		io_vector[0].iov_base = TEST_STR_SMALL;
		io_vector[0].iov_len = strlen(TEST_STR_SMALL);

		msg.msg_iov = io_vector;
		msg.msg_iovlen = 1;
		msg.msg_name = &addr_recv;
		msg.msg_namelen = addrlen;

		ret = zsock_sendmsg(sock_s, &msg, 0);
		zexpect_equal(ret, sizeof(TEST_STR_SMALL) - 1,
			      "invalid send len (was %d expected %zu) (%d)",
			      ret, sizeof(TEST_STR_SMALL) - 1, errno);
	} else {
		zassert_unreachable("invalid test mode");
	}

	/* Give the packet a chance to go through the net stack */
	k_msleep(10);

	/* Client should get the echoed datagram */
	clear_buf(rx_buf);
	ret = zsock_recv(sock_c, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_true(ret >= 0, "recvfrom fail (%d)", errno);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "unexpected received bytes");
	zassert_mem_equal(rx_buf, BUF_AND_SIZE(TEST_STR_SMALL), "wrong data");

	ret = zsock_close(sock_c);
	zassert_ok(ret, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_ok(ret, "close failed, %d", errno);
}

ZTEST(net_socket_udp, test_ipv4_mapped_to_ipv6_sendto)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_MAPPING_TO_IPV6);

	test_ipv4_mapped_to_ipv6_send_common(IPV4_MAPPED_TO_IPV6_SENDTO);
}

ZTEST(net_socket_udp, test_ipv4_mapped_to_ipv6_sendmsg)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_MAPPING_TO_IPV6);

	test_ipv4_mapped_to_ipv6_send_common(IPV4_MAPPED_TO_IPV6_SENDMSG);
}

/* A dual-stack socket bound to an IPv6 address other than the unspecified one
 * has no IPv4 address to send from, so a send to an IPv4-mapped address fails.
 */
ZTEST(net_socket_udp, test_ipv4_mapped_to_ipv6_send_from_bound_v6)
{
	int off = 0;
	int ret;
	int err;
	int sock_s, sock_c;
	net_socklen_t addrlen;
	struct net_sockaddr_in addr_s4 = { 0 };
	struct net_sockaddr_in addr_recv = { 0 };
	struct net_sockaddr_in6 addr_c6 = { 0 };
	struct net_sockaddr_in6 addr_dst = { 0 };

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_MAPPING_TO_IPV6);

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_s, &addr_s4);
	ret = zsock_bind(sock_s, (struct net_sockaddr *)&addr_s4, sizeof(addr_s4));
	zassert_ok(ret, "bind failed, %d", errno);

	prepare_sock_udp_v6(MY_IPV6_ADDR_ETH, CLIENT_PORT, &sock_c, &addr_c6);
	ret = zsock_setsockopt(sock_c, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &off, sizeof(off));
	zassert_ok(ret, "setsockopt failed, %d", errno);
	ret = zsock_bind(sock_c, (struct net_sockaddr *)&addr_c6, sizeof(addr_c6));
	zassert_ok(ret, "bind failed, %d", errno);

	addr_dst.sin6_family = NET_AF_INET6;
	addr_dst.sin6_port = net_htons(SERVER_PORT);
	ret = zsock_inet_pton(NET_AF_INET6, MY_IPV4_MAPPED_ADDR, &addr_dst.sin6_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	ret = zsock_sendto(sock_c, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			   (struct net_sockaddr *)&addr_dst, sizeof(addr_dst));
	err = errno;
	zexpect_equal(ret, -1, "sendto should fail (was %d)", ret);
	zexpect_equal(err, EINVAL, "unexpected errno (%d)", err);

	/* Give a datagram sent by mistake a chance to go through the net stack */
	k_msleep(10);

	addrlen = sizeof(addr_recv);
	ret = zsock_recvfrom(sock_s, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT,
			     (struct net_sockaddr *)&addr_recv, &addrlen);
	zexpect_equal(ret, -1, "server received %d bytes from 0x%08x", ret,
		      net_ntohl(addr_recv.sin_addr.s_addr));

	ret = zsock_close(sock_c);
	zassert_ok(ret, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_ok(ret, "close failed, %d", errno);
}

/* A dual-stack socket reports an IPv4 peer as an IPv4-mapped IPv6 address,
 * so an addrlen that only holds an IPv4 address is too short: recvfrom()
 * fails and leaves src_addr untouched.
 */
ZTEST(net_socket_udp, test_ipv4_mapped_to_ipv6_recvfrom_short_addrlen)
{
	int off = 0;
	int ret;
	int err;
	int sock_s, sock_c;
	net_socklen_t addrlen = sizeof(struct net_sockaddr_in);
	struct net_sockaddr_in addr_c4 = { 0 };
	struct net_sockaddr_in addr_s4 = { 0 };
	struct net_sockaddr_in6 addr_s6 = { 0 };
	struct net_sockaddr_in6 addr_recv;
	struct net_sockaddr_in6 unchanged;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_MAPPING_TO_IPV6);

	prepare_sock_udp_v4(MY_IPV4_ADDR, CLIENT_PORT, &sock_c, &addr_c4);
	prepare_sock_udp_v6(ANY_IPV6_ADDR, SERVER_PORT, &sock_s, &addr_s6);

	addr_s4.sin_family = NET_AF_INET;
	addr_s4.sin_port = net_htons(SERVER_PORT);
	ret = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &addr_s4.sin_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	ret = zsock_setsockopt(sock_s, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &off, sizeof(off));
	zassert_ok(ret, "setsockopt failed, %d", errno);
	ret = zsock_bind(sock_s, (struct net_sockaddr *)&addr_s6, sizeof(addr_s6));
	zassert_ok(ret, "bind failed, %d", errno);

	ret = zsock_sendto(sock_c, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0,
			   (struct net_sockaddr *)&addr_s4, sizeof(addr_s4));
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "sendto failed (%d)", errno);

	/* Give the packet a chance to go through the net stack */
	k_msleep(10);

	(void)memset(&addr_recv, 0xaa, sizeof(addr_recv));
	(void)memset(&unchanged, 0xaa, sizeof(unchanged));

	ret = zsock_recvfrom(sock_s, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT,
			     (struct net_sockaddr *)&addr_recv, &addrlen);
	err = errno;
	zassert_equal(ret, -1, "recvfrom should fail (was %d)", ret);
	zassert_equal(err, EINVAL, "unexpected errno (%d)", err);
	zassert_mem_equal(&addr_recv, &unchanged, sizeof(addr_recv), "src_addr was written");

	ret = zsock_close(sock_c);
	zassert_ok(ret, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_ok(ret, "close failed, %d", errno);
}

static void test_rebinding_common(net_sa_family_t family)
{
	int rv;
	int client_sock;
	int server_sock;
	struct net_sockaddr client_addr;
	struct net_sockaddr server_addr;
	net_socklen_t addrlen;

	if (family == NET_AF_INET) {
		prepare_sock_udp_v4(MY_IPV4_ADDR, CLIENT_PORT, &client_sock,
				    (struct net_sockaddr_in *)&client_addr);
		prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock,
				    (struct net_sockaddr_in *)&server_addr);
		addrlen = sizeof(struct net_sockaddr_in);
	} else {
		prepare_sock_udp_v6(MY_IPV6_ADDR, CLIENT_PORT, &client_sock,
				    (struct net_sockaddr_in6 *)&client_addr);
		prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock,
				    (struct net_sockaddr_in6 *)&server_addr);
		addrlen = sizeof(struct net_sockaddr_in6);
	}

	rv = zsock_bind(client_sock, &client_addr, addrlen);
	zassert_equal(rv, 0, "bind failed");

	rv = zsock_bind(server_sock, &server_addr, addrlen);
	zassert_equal(rv, 0, "bind failed");

	/* Initial datagram exchange */
	comm_sendto_recvfrom(client_sock, &client_addr, addrlen,
			     server_sock, &server_addr, addrlen);

	/* Rebind client socket */
	if (family == NET_AF_INET) {
		net_sin(&client_addr)->sin_port = net_htons(CLIENT_PORT + 1);
	} else {
		net_sin6(&client_addr)->sin6_port = net_htons(CLIENT_PORT + 1);
	}
	rv = zsock_bind(client_sock, &client_addr, addrlen);
	zassert_equal(rv, 0, "rebinding failed");

	/* Datagram exchange with rebound client socket */
	comm_sendto_recvfrom(client_sock, &client_addr, addrlen,
			     server_sock, &server_addr, addrlen);

	/* Rebind server socket */
	if (family == NET_AF_INET) {
		net_sin(&server_addr)->sin_port = net_htons(SERVER_PORT + 1);
	} else {
		net_sin6(&server_addr)->sin6_port = net_htons(SERVER_PORT + 1);
	}
	rv = zsock_bind(server_sock, &server_addr, addrlen);
	zassert_equal(rv, 0, "rebinding failed");

	/* Datagram exchange with rebound server socket */
	comm_sendto_recvfrom(client_sock, &client_addr, addrlen,
			     server_sock, &server_addr, addrlen);

	rv = zsock_close(client_sock);
	zassert_equal(rv, 0, "close failed");
	rv = zsock_close(server_sock);
	zassert_equal(rv, 0, "close failed");
}

ZTEST(net_socket_udp, test_v4_rebinding)
{
	test_rebinding_common(NET_AF_INET);
}

ZTEST(net_socket_udp, test_v6_rebinding)
{
	test_rebinding_common(NET_AF_INET6);
}

#define CLOSE_READERS 2

static K_THREAD_STACK_ARRAY_DEFINE(close_reader_stack, CLOSE_READERS, 2048);
static struct k_thread close_reader_thread[CLOSE_READERS];
static bool close_reader_created[CLOSE_READERS];
static K_SEM_DEFINE(close_reader_started, 0, CLOSE_READERS);
static volatile bool close_reader_done[CLOSE_READERS];
static volatile int close_reader_ret[CLOSE_READERS];
static volatile int close_reader_errno[CLOSE_READERS];

static void close_reader(void *p1, void *p2, void *p3)
{
	int i = POINTER_TO_INT(p2);
	char buf[sizeof(TEST_STR_SMALL)];

	k_sem_give(&close_reader_started);
	if (POINTER_TO_INT(p3) != 0) {
		close_reader_ret[i] = zvfs_read(POINTER_TO_INT(p1), buf, sizeof(buf), NULL);
	} else {
		close_reader_ret[i] = zsock_recv(POINTER_TO_INT(p1), buf, sizeof(buf), 0);
	}
	close_reader_errno[i] = errno;
	close_reader_done[i] = true;
}

static void start_close_reader(int i, int sock, bool use_read)
{
	char state[32];

	close_reader_done[i] = false;
	close_reader_created[i] = true;
	k_thread_create(&close_reader_thread[i], close_reader_stack[i],
			K_THREAD_STACK_SIZEOF(close_reader_stack[i]), close_reader,
			INT_TO_POINTER(sock), INT_TO_POINTER(i), INT_TO_POINTER(use_read),
			K_PRIO_PREEMPT(9), 0, K_NO_WAIT);
	zexpect_ok(k_sem_take(&close_reader_started, K_NO_WAIT), "reader %d did not start", i);
	zexpect_not_null(strstr(k_thread_state_str(&close_reader_thread[i], state, sizeof(state)),
				"pending"),
			 "reader %d is not blocked: %s", i, state);
}

static void join_close_reader(int i)
{
	zassert_ok(k_thread_join(&close_reader_thread[i], K_SECONDS(1)),
		   "reader %d did not return", i);
	close_reader_created[i] = false;
	zassert_equal(close_reader_ret[i], -1, "reader on a closed socket returned %d",
		      close_reader_ret[i]);
	zassert_equal(close_reader_errno[i], EINTR, "wrong errno %d", close_reader_errno[i]);
}

static void close_during_read_then_reuse(bool use_read)
{
	struct zsock_timeval optval = { .tv_sec = 1 };
	int prio = k_thread_priority_get(k_current_get());
	struct net_sockaddr_in addr_a, addr_b, addr_c;
	char buf[sizeof(TEST_STR_SMALL)];
	int sock_a, sock_b, sock_c;
	void *ctx_a, *ctx_b;
	int rv;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_a, &addr_a);
	rv = zsock_bind(sock_a, (struct net_sockaddr *)&addr_a, sizeof(addr_a));
	zassert_equal(rv, 0, "bind failed (%d)", errno);
	ctx_a = zvfs_get_fd_obj(sock_a, NULL, 0);
	zassert_not_null(ctx_a, "no context for socket A");

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	start_close_reader(0, sock_a, use_read);

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	zassert_equal(zsock_close(sock_a), 0, "close failed (%d)", errno);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_b, &addr_b);
	ctx_b = zvfs_get_fd_obj(sock_b, NULL, 0);
	rv = zsock_bind(sock_b, (struct net_sockaddr *)&addr_b, sizeof(addr_b));
	zassert_false(close_reader_done[0], "reader ran between close() and bind()");
	zassert_equal(rv, 0, "bind to the port of the closed socket failed (%d)", errno);
	zassert_not_equal(sock_b, sock_a, "socket B got fd %d, which the reader still holds",
			  sock_b);
	zassert_not_equal(ctx_b, ctx_a, "socket B got context %p, which the reader still waits on",
			  ctx_b);

	k_thread_priority_set(k_current_get(), prio);
	join_close_reader(0);

	rv = zsock_setsockopt(sock_b, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);
	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &sock_c, &addr_c);
	rv = zsock_sendto(sock_c, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), 0,
			  (struct net_sockaddr *)&addr_b, sizeof(addr_b));
	zassert_equal(rv, STRLEN(TEST_STR_SMALL), "sendto failed (%d)", errno);
	rv = zsock_recv(sock_b, buf, sizeof(buf), 0);
	zassert_equal(rv, STRLEN(TEST_STR_SMALL), "recv() on socket B failed (%d)", errno);
	zassert_mem_equal(buf, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), "wrong data");

	zassert_equal(zsock_close(sock_b), 0, "close failed");
	zassert_equal(zsock_close(sock_c), 0, "close failed");
}

ZTEST(net_socket_udp, test_close_during_recv_then_reuse)
{
	close_during_read_then_reuse(false);
}

ZTEST(net_socket_udp, test_close_during_read_then_reuse)
{
	close_during_read_then_reuse(true);
}

ZTEST(net_socket_udp, test_close_before_wait_gets_ebadf)
{
	int prio = k_thread_priority_get(k_current_get());
	const struct fd_op_vtable *vtable;
	struct net_sockaddr_in addr_a;
	struct k_mutex *lock;
	int sock_a;
	int rv;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_a, &addr_a);
	rv = zsock_bind(sock_a, (struct net_sockaddr *)&addr_a, sizeof(addr_a));
	zassert_equal(rv, 0, "bind failed (%d)", errno);
	zassert_not_null(zvfs_get_fd_obj_and_vtable(sock_a, &vtable, &lock), "no context");

	k_mutex_lock(lock, K_FOREVER);
	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	start_close_reader(0, sock_a, false);

	zexpect_equal(zsock_close(sock_a), 0, "close failed (%d)", errno);
	zexpect_false(close_reader_done[0], "reader ran before close() returned");
	k_mutex_unlock(lock);

	k_thread_priority_set(k_current_get(), prio);
	zassert_ok(k_thread_join(&close_reader_thread[0], K_SECONDS(1)),
		   "reader waits on a closed socket");
	close_reader_created[0] = false;
	zassert_equal(close_reader_ret[0], -1, "reader on a closed socket returned %d",
		      close_reader_ret[0]);
	zassert_equal(close_reader_errno[0], EBADF, "wrong errno %d", close_reader_errno[0]);
}

ZTEST(net_socket_udp, test_close_as_recv_times_out)
{
	struct zsock_timeval optval = { .tv_usec = 100 * USEC_PER_MSEC };
	int prio = k_thread_priority_get(k_current_get());
	const struct fd_op_vtable *vtable;
	struct net_sockaddr_in addr_a;
	struct k_mutex *lock;
	int sock_a;
	int rv;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_a, &addr_a);
	rv = zsock_bind(sock_a, (struct net_sockaddr *)&addr_a, sizeof(addr_a));
	zassert_equal(rv, 0, "bind failed (%d)", errno);
	rv = zsock_setsockopt(sock_a, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			      sizeof(optval));
	zassert_equal(rv, 0, "setsockopt failed (%d)", errno);
	zassert_not_null(zvfs_get_fd_obj_and_vtable(sock_a, &vtable, &lock), "no context");

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	start_close_reader(0, sock_a, false);

	zassert_ok(k_mutex_lock(lock, K_FOREVER));
	(void)k_msleep(200);
	zexpect_false(close_reader_done[0], "reader returned while its fd was locked");
	zexpect_equal(zsock_close(sock_a), 0, "close failed (%d)", errno);
	zassert_ok(k_mutex_unlock(lock));

	k_thread_priority_set(k_current_get(), prio);
	join_close_reader(0);
}

static K_THREAD_STACK_DEFINE(close_helper_stack, 2048);
static struct k_thread close_helper_thread;
static bool close_helper_created;
static net_context_recv_cb_t close_recv_cb;

static void start_close_helper(k_thread_entry_t entry, void *p1, int prio)
{
	char state[32];

	close_helper_created = true;
	k_thread_create(&close_helper_thread, close_helper_stack,
			K_THREAD_STACK_SIZEOF(close_helper_stack), entry, p1, NULL, NULL,
			K_PRIO_PREEMPT(prio), 0, K_NO_WAIT);
	zassert_is_null(strstr(k_thread_state_str(&close_helper_thread, state, sizeof(state)),
			       "dead"),
			"helper did not block");
}

static void stop_close_helper(void)
{
	if (close_helper_created) {
		if (k_thread_join(&close_helper_thread, K_SECONDS(1)) != 0) {
			k_thread_abort(&close_helper_thread);
		}
		close_helper_created = false;
	}
}

static void deliver_error(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	close_recv_cb(p1, NULL, NULL, NULL, -ECONNREFUSED, NULL);
}

ZTEST(net_socket_udp, test_close_drops_queued_driver_error)
{
	int prio = k_thread_priority_get(k_current_get());
	const struct fd_op_vtable *vtable;
	struct net_sockaddr_in addr;
	struct net_context *ctx;
	struct k_mutex *lock;
	int sock;
	int rv;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock, &addr);
	rv = zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr));
	zassert_equal(rv, 0, "bind failed (%d)", errno);
	ctx = zvfs_get_fd_obj_and_vtable(sock, &vtable, &lock);
	zassert_not_null(ctx, "no context");
	close_recv_cb = ctx->recv_cb;
	zassert_not_null(close_recv_cb, "no receive callback");

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	start_close_reader(0, sock, false);

	zassert_ok(k_mutex_lock(lock, K_FOREVER));
	start_close_helper(deliver_error, ctx, 8);
	zexpect_equal(zsock_close(sock), 0, "close failed (%d)", errno);
	zassert_ok(k_mutex_unlock(lock));

	k_thread_priority_set(k_current_get(), prio);
	stop_close_helper();
	join_close_reader(0);
}

static void check_callback_after_reuse(int type, int proto)
{
	struct zsock_pollfd pfd = {.events = ZSOCK_POLLIN};
	const struct fd_op_vtable *vtable;
	struct net_sockaddr_in addr;
	struct net_sockaddr_in addr_c;
	struct zvfs_fd_ref *ref;
	struct k_mutex *lock;
	void *ctx;
	int sock_a;
	int sock_c;
	int rv;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	k_msleep(10);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &sock_a, &addr);
	rv = zsock_bind(sock_a, (struct net_sockaddr *)&addr, sizeof(addr));
	zassert_equal(rv, 0, "bind failed (%d)", errno);
	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &sock_c, &addr_c);
	ctx = zvfs_get_fd_obj_and_vtable(sock_a, &vtable, &lock);
	zassert_not_null(ctx, "no context");
	ref = zvfs_fd_get(sock_a);
	zassert_not_null(ref, "fd not held");

	zassert_ok(k_mutex_lock(lock, K_FOREVER));
	rv = zsock_sendto(sock_c, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), 0,
			  (struct net_sockaddr *)&addr, sizeof(addr));
	k_msleep(10);
	zexpect_equal(rv, STRLEN(TEST_STR_SMALL), "sendto failed (%d)", errno);
	zexpect_equal(zsock_close(sock_a), 0, "close failed (%d)", errno);

	pfd.fd = zsock_socket(NET_AF_INET, type, proto);
	zexpect_true(pfd.fd >= 0, "socket failed (%d)", errno);
	zexpect_equal_ptr(zvfs_get_fd_obj(pfd.fd, NULL, 0), ctx, "context not reused");
	if (type == NET_SOCK_STREAM) {
		rv = zsock_bind(pfd.fd, (struct net_sockaddr *)&addr, sizeof(addr));
		zexpect_equal(rv, 0, "bind failed (%d)", errno);
		zexpect_equal(zsock_listen(pfd.fd, 1), 0, "listen failed (%d)", errno);
	}
	zassert_ok(k_mutex_unlock(lock));
	zvfs_fd_put(ref);
	k_msleep(10);

	rv = zsock_poll(&pfd, 1, 0);
	zexpect_equal(rv, 0, "the new socket got the packet of the closed one");
	if (rv != 0) {
		k_fifo_init(&((struct net_context *)ctx)->recv_q);
	}

	zassert_equal(zsock_close(pfd.fd), 0, "close failed");
	zassert_equal(zsock_close(sock_c), 0, "close failed");
}

ZTEST(net_socket_udp, test_packet_of_closed_socket_not_on_new_socket)
{
	check_callback_after_reuse(NET_SOCK_DGRAM, NET_IPPROTO_UDP);
}

ZTEST(net_socket_udp, test_packet_of_closed_socket_not_on_new_listener)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_TCP);

	check_callback_after_reuse(NET_SOCK_STREAM, NET_IPPROTO_TCP);
}

static volatile ssize_t close_send_ret;
static volatile int close_send_errno;

static void close_sender(void *p1, void *p2, void *p3)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	close_send_ret = zsock_sendto(POINTER_TO_INT(p1), TEST_STR_SMALL, STRLEN(TEST_STR_SMALL),
				      0, (struct net_sockaddr *)&addr, sizeof(addr));
	close_send_errno = errno;
}

ZTEST(net_socket_udp, test_close_during_send_then_reuse)
{
	int prio = k_thread_priority_get(k_current_get());
	struct net_pkt *pkts[CONFIG_NET_PKT_TX_COUNT];
	const struct fd_op_vtable *vtable;
	struct net_sockaddr_in addr;
	struct k_mutex *lock;
	int sock_a, sock_b;
	int count;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &sock_a, &addr);

	for (count = 0; count < ARRAY_SIZE(pkts); count++) {
		pkts[count] = net_pkt_alloc(K_NO_WAIT);
		if (pkts[count] == NULL) {
			break;
		}
	}

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	start_close_helper(close_sender, INT_TO_POINTER(sock_a), 9);
	k_msleep(50);

	zexpect_equal(zsock_close(sock_a), 0, "close failed (%d)", errno);
	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &sock_b, &addr);
	while (count > 0) {
		count--;
		net_pkt_unref(pkts[count]);
	}

	zexpect_ok(k_thread_join(&close_helper_thread, K_SECONDS(5)), "sendto() did not return");
	k_thread_priority_set(k_current_get(), prio);
	stop_close_helper();
	zexpect_equal(close_send_ret, -1, "sendto() on a closed socket returned %zd",
		      close_send_ret);
	zexpect_equal(close_send_errno, EBADF, "wrong errno %d", close_send_errno);

	zassert_not_null(zvfs_get_fd_obj_and_vtable(sock_b, &vtable, &lock), "no context");
	zassert_is_null(lock->owner, "sendto() left the new socket locked");
	zassert_equal(zsock_close(sock_b), 0, "close failed (%d)", errno);
}

ZTEST(net_socket_udp, test_close_during_send_with_blocked_recv)
{
	int prio = k_thread_priority_get(k_current_get());
	struct net_pkt *pkts[CONFIG_NET_PKT_TX_COUNT];
	struct net_sockaddr_in addr;
	bool asleep = false;
	char state[32];
	int count;
	int sock;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &sock, &addr);
	zassert_ok(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)),
		   "bind failed (%d)", errno);

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
	start_close_reader(0, sock, false);
	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	k_thread_priority_set(&close_reader_thread[0], K_PRIO_PREEMPT(10));

	for (count = 0; count < ARRAY_SIZE(pkts); count++) {
		pkts[count] = net_pkt_alloc(K_NO_WAIT);
		if (pkts[count] == NULL) {
			break;
		}
	}
	start_close_helper(close_sender, INT_TO_POINTER(sock), 9);
	for (int i = 0; (i < 3 * MSEC_PER_SEC) && !asleep; i++) {
		k_msleep(1);
		asleep = strstr(k_thread_state_str(&close_helper_thread, state, sizeof(state)),
				"sleeping") != NULL;
	}
	zexpect_true(asleep, "sendto() does not wait for buffers");

	zexpect_equal(zsock_close(sock), 0, "close failed (%d)", errno);
	while (count > 0) {
		count--;
		net_pkt_unref(pkts[count]);
	}
	k_busy_wait(200 * USEC_PER_MSEC);
	zexpect_false(close_reader_done[0], "the reader ran before the sender");

	zexpect_ok(k_thread_join(&close_helper_thread, K_SECONDS(5)), "sendto() did not return");
	k_thread_priority_set(k_current_get(), prio);
	stop_close_helper();
	zexpect_equal(close_send_ret, -1, "sendto() on a closed socket returned %zd",
		      close_send_ret);
	zexpect_equal(close_send_errno, EBADF, "wrong errno %d", close_send_errno);
	join_close_reader(0);
}

static void stop_close_readers(k_timeout_t timeout)
{
	for (int i = 0; i < CLOSE_READERS; i++) {
		if (close_reader_created[i]) {
			if (k_thread_join(&close_reader_thread[i], timeout) != 0) {
				k_thread_abort(&close_reader_thread[i]);
			}
			close_reader_created[i] = false;
		}
	}
	k_sem_reset(&close_reader_started);
}

static void after(void *arg)
{
	ARG_UNUSED(arg);

	bcast_test_started = false;

	for (int i = 0; i < ZVFS_OPEN_SIZE; ++i) {
		(void)zsock_close(i);
	}

	stop_close_helper();
	stop_close_readers(K_SECONDS(1));
}

static void *setup(void)
{
	struct net_if_addr *ifaddr;
	int ret;


	net_if_foreach(iface_cb, &eth_iface);
	zassert_not_null(eth_iface, "No ethernet interface found");

	net_if_down(eth_iface);

	ifaddr = net_if_ipv6_addr_add(eth_iface, &my_addr1,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&my_addr1));
		zassert_not_null(ifaddr, "addr1");
	}

	ifaddr = net_if_ipv4_addr_add(eth_iface, &my_addr2,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv4 address %s\n",
		       net_sprint_ipv4_addr(&my_addr2));
		zassert_not_null(ifaddr, "addr2");
	}

	net_if_up(eth_iface);

	(void)memset(&udp_server_addr, 0, sizeof(udp_server_addr));
	udp_server_addr.sin6_family = NET_AF_INET6;
	udp_server_addr.sin6_port = net_htons(1234);
	ret = zsock_inet_pton(NET_AF_INET6, PEER_IPV6_ADDR_ETH, &udp_server_addr.sin6_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	/* In order to avoid neighbor discovery, populate neighbor cache */
	net_ipv6_nbr_add(eth_iface, &udp_server_addr.sin6_addr, &server_link_addr,
			 true, NET_IPV6_NBR_STATE_REACHABLE);

	(void)sys_sem_init(&wait_data, 0, 1);

	return NULL;
}

/* A datagram from a socket that is neither bound nor connected comes from an
 * ephemeral port, and the reply to that port reaches the socket.
 */
static void check_sendmsg_unbound(int client_sock, int server_sock,
				  struct net_sockaddr *server_addr,
				  net_socklen_t server_addrlen)
{
	struct net_sockaddr_storage client_addr = { 0 };
	net_socklen_t client_addrlen = sizeof(client_addr);
	struct net_iovec io_vector = {
		.iov_base = TEST_STR_SMALL,
		.iov_len = STRLEN(TEST_STR_SMALL),
	};
	struct net_msghdr msg = {
		.msg_name = server_addr,
		.msg_namelen = server_addrlen,
		.msg_iov = &io_vector,
		.msg_iovlen = 1,
	};
	struct zsock_pollfd pfd = {
		.events = ZSOCK_POLLIN,
	};
	char buf[10];
	ssize_t len;
	int rv;

	rv = zsock_bind(server_sock, server_addr, server_addrlen);
	zassert_ok(rv, "server bind failed (%d)", errno);

	len = zsock_sendmsg(client_sock, &msg, 0);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "sendmsg failed (%d)", errno);

	pfd.fd = server_sock;
	rv = zsock_poll(&pfd, 1, 1000);
	zassert_equal(rv, 1, "The datagram was not received");

	clear_buf(buf);
	len = zsock_recvfrom(server_sock, buf, sizeof(buf), 0, net_sad(&client_addr),
			     &client_addrlen);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "Invalid recv len");
	zassert_mem_equal(buf, BUF_AND_SIZE(TEST_STR_SMALL), "Wrong data");
	zassert_not_equal(net_sin(net_sad(&client_addr))->sin_port, 0,
			  "The datagram has no source port");

	len = zsock_sendto(server_sock, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), 0,
			   net_sad(&client_addr), client_addrlen);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "Reply failed (%d)", errno);

	pfd.fd = client_sock;
	rv = zsock_poll(&pfd, 1, 1000);
	zassert_equal(rv, 1, "The reply was not received");

	clear_buf(buf);
	len = zsock_recv(client_sock, buf, sizeof(buf), 0);
	zassert_equal(len, STRLEN(TEST_STR_SMALL), "Invalid recv len");
	zassert_mem_equal(buf, BUF_AND_SIZE(TEST_STR_SMALL), "Wrong data");

	rv = zsock_close(client_sock);
	zassert_ok(rv, "close failed");
	rv = zsock_close(server_sock);
	zassert_ok(rv, "close failed");
}

ZTEST_USER(net_socket_udp, test_v4_sendmsg_unbound)
{
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	int client_sock;
	int server_sock;

	prepare_sock_udp_v4(MY_IPV4_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);

	check_sendmsg_unbound(client_sock, server_sock, (struct net_sockaddr *)&server_addr,
			      sizeof(server_addr));
}

ZTEST_USER(net_socket_udp, test_v6_sendmsg_unbound)
{
	struct net_sockaddr_in6 client_addr;
	struct net_sockaddr_in6 server_addr;
	int client_sock;
	int server_sock;

	prepare_sock_udp_v6(MY_IPV6_ADDR, ANY_PORT, &client_sock, &client_addr);
	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);

	check_sendmsg_unbound(client_sock, server_sock, (struct net_sockaddr *)&server_addr,
			      sizeof(server_addr));
}

/* The same for a context that is used without a socket */
static void check_context_sendto_unbound(int server_sock, const struct net_sockaddr *server_addr,
					 net_socklen_t server_addrlen)
{
	struct net_sockaddr_storage client_addr = { 0 };
	net_socklen_t client_addrlen = sizeof(client_addr);
	struct zsock_pollfd pfd = {
		.fd = server_sock,
		.events = ZSOCK_POLLIN,
	};
	struct net_context *ctx;
	char buf[10];
	ssize_t len;
	int rv;

	rv = zsock_bind(server_sock, server_addr, server_addrlen);
	zassert_ok(rv, "server bind failed (%d)", errno);

	rv = net_context_get(server_addr->sa_family, NET_SOCK_DGRAM, NET_IPPROTO_UDP, &ctx);
	zassert_ok(rv, "Cannot get a context (%d)", rv);

	rv = net_context_sendto(ctx, TEST_STR_SMALL, STRLEN(TEST_STR_SMALL), server_addr,
				server_addrlen, NULL, K_NO_WAIT, NULL);
	zexpect_equal(rv, STRLEN(TEST_STR_SMALL), "sendto failed (%d)", rv);

	rv = zsock_poll(&pfd, 1, 1000);
	zassert_equal(rv, 1, "The datagram was not received");

	len = zsock_recvfrom(server_sock, buf, sizeof(buf), 0, net_sad(&client_addr),
			     &client_addrlen);
	zexpect_equal(len, STRLEN(TEST_STR_SMALL), "Invalid recv len");
	zexpect_not_equal(net_sin(net_sad(&client_addr))->sin_port, 0,
			  "The datagram has no source port");

	rv = net_context_put(ctx);
	zexpect_ok(rv, "Cannot release the context (%d)", rv);
	rv = zsock_close(server_sock);
	zexpect_ok(rv, "close failed");
}

ZTEST(net_socket_udp, test_v4_context_sendto_unbound)
{
	struct net_sockaddr_in server_addr;
	int server_sock;

	prepare_sock_udp_v4(MY_IPV4_ADDR, SERVER_PORT, &server_sock, &server_addr);
	check_context_sendto_unbound(server_sock, (struct net_sockaddr *)&server_addr,
				     sizeof(server_addr));
}

ZTEST(net_socket_udp, test_v6_context_sendto_unbound)
{
	struct net_sockaddr_in6 server_addr;
	int server_sock;

	prepare_sock_udp_v6(MY_IPV6_ADDR, SERVER_PORT, &server_sock, &server_addr);
	check_context_sendto_unbound(server_sock, (struct net_sockaddr *)&server_addr,
				     sizeof(server_addr));
}

ZTEST_SUITE(net_socket_udp, NULL, setup, NULL, after, NULL);

static K_THREAD_STACK_DEFINE(close_thread_stack, 2048);
static struct k_thread close_thread;
static int close_ret;

static void close_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	if (POINTER_TO_INT(p2) != 0) {
		close_ret = zsock_shutdown(POINTER_TO_INT(p1), ZSOCK_SHUT_RD);
	} else {
		close_ret = zsock_close(POINTER_TO_INT(p1));
	}
}

/* Close a socket while a multicast packet is being delivered to it. The
 * receive callback waits for the descriptor lock that close() holds, so
 * delivery must not hold the connection lock that close() takes next, and
 * the callback must drop the packet once close() has released the socket.
 * A deadlock leaves the stack wedged, so this runs in its own suite, after
 * the others, and leaves the sockets open when it fails.
 */
static void mcast_close_during_delivery(bool blocked_reader, bool use_shutdown)
{
	int prio = k_thread_priority_get(k_current_get());
	struct net_sockaddr_in bind_addr = { 0 };
	struct net_sockaddr_in mcast_addr = { 0 };
	struct net_ip_mreqn mreqn = { 0 };
	char buf[sizeof(TEST_STR_SMALL)];
	struct net_context *ctx;
	struct k_mem_slab *rx;
	struct k_mem_slab *tx;
	uint32_t rx_free;
	uint32_t tx_free;
	int loop = 1;
	int send_sock;
	int recv_sock;
	int ret;

	if (blocked_reader && arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	memcpy(&mreqn.imr_multiaddr, &my_mcast_addr2, sizeof(mreqn.imr_multiaddr));
	mreqn.imr_ifindex = net_if_get_by_iface(eth_iface);

	mcast_addr.sin_family = NET_AF_INET;
	mcast_addr.sin_port = net_htons(SERVER_PORT);
	memcpy(&mcast_addr.sin_addr, &my_mcast_addr2, sizeof(mcast_addr.sin_addr));

	recv_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(recv_sock >= 0, "Cannot create socket (%d)", -errno);

	bind_addr.sin_family = NET_AF_INET;
	bind_addr.sin_port = net_htons(SERVER_PORT);
	bind_addr.sin_addr.s_addr = net_htonl(NET_INADDR_ANY);
	ret = zsock_bind(recv_sock, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
	zassert_ok(ret, "Cannot bind socket (%d)", -errno);

	ret = zsock_setsockopt(recv_sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP,
			       &mreqn, sizeof(mreqn));
	zassert_ok(ret, "Cannot join multicast group (%d)", -errno);

	send_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(send_sock >= 0, "Cannot create socket (%d)", -errno);

	bind_addr.sin_port = net_htons(CLIENT_PORT);
	memcpy(&bind_addr.sin_addr, &my_addr2, sizeof(bind_addr.sin_addr));
	ret = zsock_bind(send_sock, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
	zassert_ok(ret, "Cannot bind socket (%d)", -errno);

	ret = zsock_setsockopt(send_sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_LOOP,
			       &loop, sizeof(loop));
	zassert_ok(ret, "Cannot enable multicast loop (%d)", -errno);

	ctx = zvfs_get_fd_obj(recv_sock, NULL, 0);
	zassert_not_null(ctx, "No context for socket %d", recv_sock);

	if (blocked_reader) {
		k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
		start_close_reader(0, recv_sock, false);
		k_thread_priority_set(k_current_get(), prio);
	}

	/* The looped back copy is cloned from the TX packet, so check both
	 * pools.
	 */
	k_msleep(10);
	net_pkt_get_info(&rx, &tx, NULL, NULL);
	rx_free = k_mem_slab_num_free_get(rx);
	tx_free = k_mem_slab_num_free_get(tx);

	/* Holding the context lock stops the closer after it has taken the
	 * descriptor lock, with the receive callback still installed.
	 */
	(void)k_mutex_lock(&ctx->lock, K_FOREVER);

	k_thread_create(&close_thread, close_thread_stack,
			K_THREAD_STACK_SIZEOF(close_thread_stack), close_thread_fn,
			INT_TO_POINTER(recv_sock), INT_TO_POINTER(use_shutdown), NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	k_msleep(10);

	/* The RX thread delivers the looped back copy to the socket and waits
	 * for the context lock as well.
	 */
	ret = zsock_sendto(send_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0,
			   (struct net_sockaddr *)&mcast_addr, sizeof(mcast_addr));
	zassert_equal(ret, strlen(TEST_STR_SMALL), "Cannot send (%d)", -errno);
	k_msleep(10);

	/* The RX thread has the higher priority and gets the context lock
	 * first: it finds the callback installed and waits in it for the
	 * descriptor lock, which the closer holds.
	 */
	(void)k_mutex_unlock(&ctx->lock);

	ret = k_thread_join(&close_thread, K_SECONDS(1));
	zassert_ok(ret, "close() deadlocked with multicast delivery");
	zassert_ok(close_ret, "Cannot close socket");

	if (use_shutdown) {
		ret = zsock_recv(recv_sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
		zassert_true(ret <= 0, "recv() after shutdown() returned %d", ret);
	}

	if (blocked_reader) {
		join_close_reader(0);
	}

	ret = zsock_close(send_sock);
	zassert_ok(ret, "Cannot close socket (%d)", -errno);

	k_msleep(10);
	zassert_equal(k_mem_slab_num_free_get(rx), rx_free,
		      "RX packet leaked (%u free, expected %u)",
		      k_mem_slab_num_free_get(rx), rx_free);
	zassert_equal(k_mem_slab_num_free_get(tx), tx_free,
		      "TX packet leaked (%u free, expected %u)",
		      k_mem_slab_num_free_get(tx), tx_free);

	if (use_shutdown) {
		ret = zsock_close(recv_sock);
		zassert_ok(ret, "Cannot close socket (%d)", -errno);
	}
}

ZTEST(net_socket_udp_close, test_v4_mcast_close_during_delivery)
{
	mcast_close_during_delivery(false, false);
}

ZTEST(net_socket_udp_close, test_v4_mcast_close_during_delivery_blocked_reader)
{
	mcast_close_during_delivery(true, false);
}

ZTEST(net_socket_udp_close, test_v4_mcast_shutdown_during_delivery)
{
	mcast_close_during_delivery(false, true);
}

static void close_after(void *arg)
{
	ARG_UNUSED(arg);

	stop_close_readers(K_NO_WAIT);
}

ZTEST_SUITE(net_socket_udp_close, NULL, setup, NULL, close_after, NULL);
