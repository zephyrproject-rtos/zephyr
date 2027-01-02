/*
 * Copyright (c) 2021 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_SOCKETS_LOG_LEVEL);

#include <limits.h>

#include <zephyr/ztest_assert.h>
#include <zephyr/net/loopback.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>

/* The BIO callbacks of a socket are needed to build a datagram that carries
 * two DTLS records.
 */
#if !defined(MBEDTLS_ALLOW_PRIVATE_ACCESS)
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#endif

#include <mbedtls/ssl.h>
#include <psa/crypto.h>

#include "../../socket_helpers.h"

struct mbedtls_ssl_context *ztls_get_mbedtls_ssl_context(int fd);
uint32_t ztls_get_session_count(void);

#define TEST_STR_SMALL "test"

#define MY_IPV4_ADDR "127.0.0.1"
#define MY_IPV6_ADDR "::1"

#define ANY_PORT 0
#define SERVER_PORT 4242
#define CLIENT_1_PORT 4243
#define CLIENT_2_PORT 4244
#define CLIENT_3_PORT 4245

#define PSK_TAG 1

#define MAX_CONNS 5

#define TCP_TEARDOWN_TIMEOUT K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY)

#define TLS_TEST_WORK_QUEUE_STACK_SIZE 4096

K_THREAD_STACK_DEFINE(tls_test_work_queue_stack, TLS_TEST_WORK_QUEUE_STACK_SIZE);
static struct k_work_q tls_test_work_queue;

int c_sock = -1, c_sock_2 = -1, c_sock_3 = -1, s_sock = -1, new_sock = -1, new_sock_2 = -1;

static void test_work_reschedule(struct k_work_delayable *dwork,
				 k_timeout_t delay)
{
	k_work_reschedule_for_queue(&tls_test_work_queue, dwork, delay);
}

static void test_work_wait(struct k_work_delayable *dwork)
{
	struct k_work_sync sync;

	k_work_cancel_delayable_sync(dwork, &sync);
}

static const unsigned char psk[] = {
	0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
};
static const char psk_id[] = "test_identity";

static void test_config_psk(int s_sock, int c_sock)
{
	sec_tag_t sec_tag_list[] = {
		PSK_TAG
	};
	const int cipher_list[] = {
		MBEDTLS_TLS_PSK_WITH_AES_256_CBC_SHA384,
	};

	(void)tls_credential_delete(PSK_TAG, TLS_CREDENTIAL_PSK);
	(void)tls_credential_delete(PSK_TAG, TLS_CREDENTIAL_PSK_ID);

	zassert_equal(tls_credential_add(PSK_TAG, TLS_CREDENTIAL_PSK,
					 psk, sizeof(psk)),
		      0, "Failed to register PSK");
	zassert_equal(tls_credential_add(PSK_TAG, TLS_CREDENTIAL_PSK_ID,
					 psk_id, strlen(psk_id)),
		      0, "Failed to register PSK ID");

	if (s_sock >= 0) {
		zassert_equal(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
					 sec_tag_list, sizeof(sec_tag_list)),
			      0, "Failed to set PSK on server socket");
		zassert_equal(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_CIPHERSUITE_LIST,
					 cipher_list, sizeof(cipher_list)),
			      0, "Failed to set ciphersuite list on server socket");
	}

	if (c_sock >= 0) {
		zassert_equal(zsock_setsockopt(c_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
					 sec_tag_list, sizeof(sec_tag_list)),
			      0, "Failed to set PSK on client socket");
		zassert_equal(zsock_setsockopt(c_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_CIPHERSUITE_LIST,
					 cipher_list, sizeof(cipher_list)),
			      0, "Failed to set ciphersuite list on client socket");
	}
}

static void test_fcntl(int sock, int cmd, int val)
{
	zassert_equal(zsock_fcntl(sock, cmd, val), 0, "fcntl failed");
}

static void test_bind(int sock, struct net_sockaddr *addr, net_socklen_t addrlen)
{
	zassert_equal(zsock_bind(sock, addr, addrlen),
		      0,
		      "bind failed");
}

static void test_listen(int sock)
{
	zassert_equal(zsock_listen(sock, MAX_CONNS),
		      0,
		      "listen failed");
}

static void test_connect(int sock, struct net_sockaddr *addr, net_socklen_t addrlen)
{
	k_yield();

	zassert_equal(zsock_connect(sock, addr, addrlen), 0, "zsock_connect() failed");

	if (IS_ENABLED(CONFIG_NET_TC_THREAD_PREEMPTIVE)) {
		/* Let the connection proceed */
		k_yield();
	}
}

static void test_send(int sock, const void *buf, size_t len, int flags)
{
	zassert_equal(zsock_send(sock, buf, len, flags),
		      len,
		      "send failed");
}

static void test_sendto(int sock, const void *buf, size_t len, int flags,
			struct net_sockaddr *addr, net_socklen_t addrlen)
{
	zassert_equal(zsock_sendto(sock, buf, len, flags, addr, addrlen),
		      len,
		      "sendto failed");
}

static void test_accept(int sock, int *new_sock, struct net_sockaddr *addr,
			net_socklen_t *addrlen)
{
	zassert_not_null(new_sock, "null newsock");

	*new_sock = zsock_accept(sock, addr, addrlen);
	zassert_true(*new_sock >= 0, "zsock_accept() failed");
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

static void test_sockets_close(void)
{
	if (c_sock >= 0) {
		test_close(c_sock);
		c_sock = -1;
	}

	if (c_sock_2 >= 0) {
		test_close(c_sock_2);
		c_sock_2 = -1;
	}

	if (c_sock_3 >= 0) {
		test_close(c_sock_3);
		c_sock_3 = -1;
	}

	if (s_sock >= 0) {
		test_close(s_sock);
		s_sock = -1;
	}

	if (new_sock >= 0) {
		test_close(new_sock);
		new_sock = -1;
	}

	if (new_sock_2 >= 0) {
		test_close(new_sock_2);
		new_sock_2 = -1;
	}
}

static void close_and_invalidate(int *sock)
{
	(void)zsock_close(*sock);
	*sock = -1;
}

static void test_eof(int sock)
{
	char rx_buf[1];
	ssize_t recved;

	/* Test that EOF properly detected. */
	recved = zsock_recv(sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(recved, 0, "");

	/* Calling again should be OK. */
	recved = zsock_recv(sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(recved, 0, "");

	/* Calling when TCP connection is fully torn down should be still OK. */
	k_sleep(TCP_TEARDOWN_TIMEOUT);
	recved = zsock_recv(sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(recved, 0, "");
}

ZTEST(net_socket_tls, test_so_type)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	int optval;
	net_socklen_t optlen = sizeof(optval);

	prepare_sock_tls_v4(MY_IPV4_ADDR, ANY_PORT, &sock1, &bind_addr4, NET_IPPROTO_TLS_1_2);
	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &sock2, &bind_addr6, NET_IPPROTO_TLS_1_2);

	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_TYPE, &optval, &optlen);
	zassert_equal(rv, 0, "zsock_getsockopt() failed (%d)", errno);
	zassert_equal(optval, NET_SOCK_STREAM, "zsock_getsockopt() got invalid type");
	zassert_equal(optlen, sizeof(optval), "zsock_getsockopt() got invalid size");

	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_TYPE, &optval, &optlen);
	zassert_equal(rv, 0, "zsock_getsockopt() failed (%d)", errno);
	zassert_equal(optval, NET_SOCK_STREAM, "zsock_getsockopt() got invalid type");
	zassert_equal(optlen, sizeof(optval), "zsock_getsockopt() got invalid size");

	test_close(sock1);
	test_close(sock2);
}

ZTEST(net_socket_tls, test_so_protocol)
{
	struct net_sockaddr_in bind_addr4;
	struct net_sockaddr_in6 bind_addr6;
	int sock1, sock2, rv;
	int optval;
	net_socklen_t optlen = sizeof(optval);

	prepare_sock_tls_v4(MY_IPV4_ADDR, ANY_PORT, &sock1, &bind_addr4, NET_IPPROTO_TLS_1_2);
	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &sock2, &bind_addr6, NET_IPPROTO_TLS_1_1);

	rv = zsock_getsockopt(sock1, ZSOCK_SOL_SOCKET, ZSOCK_SO_PROTOCOL, &optval, &optlen);
	zassert_equal(rv, 0, "zsock_getsockopt() failed (%d)", errno);
	zassert_equal(optval, NET_IPPROTO_TLS_1_2, "zsock_getsockopt() got invalid protocol");
	zassert_equal(optlen, sizeof(optval), "zsock_getsockopt() got invalid size");

	rv = zsock_getsockopt(sock2, ZSOCK_SOL_SOCKET, ZSOCK_SO_PROTOCOL, &optval, &optlen);
	zassert_equal(rv, 0, "zsock_getsockopt() failed (%d)", errno);
	zassert_equal(optval, NET_IPPROTO_TLS_1_1, "zsock_getsockopt() got invalid protocol");
	zassert_equal(optlen, sizeof(optval), "zsock_getsockopt() got invalid size");

	test_close(sock1);
	test_close(sock2);
}

struct test_msg_waitall_data {
	struct k_work_delayable tx_work;
	int sock;
	int *peer_sock;
	const uint8_t *data;
	size_t offset;
	int retries;
};

static void test_msg_waitall_tx_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct test_msg_waitall_data *test_data =
		CONTAINER_OF(dwork, struct test_msg_waitall_data, tx_work);
	int ret;

	while (test_data->retries > 0) {
		ret = zsock_send(test_data->sock, test_data->data + test_data->offset, 1, 0);
		if (ret < 0) {
			printk("zsock_send() failed (%d)\n", errno);
			close_and_invalidate(test_data->peer_sock);
			return;
		}
		if (ret != 1) {
			printk("zsock_send() sent %d instead of 1\n", ret);
			close_and_invalidate(test_data->peer_sock);
			return;
		}

		test_data->offset++;
		test_data->retries--;
		k_msleep(10);
	}
}

struct connect_data {
	struct k_work_delayable work;
	int sock;
	int *peer_sock;
	struct net_sockaddr *addr;
};

static void client_connect_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct connect_data *data =
		CONTAINER_OF(dwork, struct connect_data, work);
	int ret;

	ret = zsock_connect(data->sock, data->addr, data->addr->sa_family == NET_AF_INET ?
			    sizeof(struct net_sockaddr_in) : sizeof(struct net_sockaddr_in6));
	if (ret < 0) {
		printk("zsock_connect() failed (%d)\n", errno);
		close_and_invalidate(data->peer_sock);
		return;
	}
}

static void client_connect_send_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct connect_data *data =
		CONTAINER_OF(dwork, struct connect_data, work);
	uint8_t tx_buf = 0;
	int ret;

	ret = zsock_connect(data->sock, data->addr, data->addr->sa_family == NET_AF_INET ?
			    sizeof(struct net_sockaddr_in) : sizeof(struct net_sockaddr_in6));
	if (ret < 0) {
		printk("zsock_connect() failed (%d)\n", errno);
		close_and_invalidate(data->peer_sock);
		return;
	}

	ret = zsock_send(data->sock, &tx_buf, sizeof(tx_buf), 0);
	if (ret < 0) {
		printk("zsock_send() failed (%d)\n", errno);
		close_and_invalidate(data->peer_sock);
		return;
	}
	if (ret != sizeof(tx_buf)) {
		printk("zsock_send() sent %d instead of %zu\n", ret, sizeof(tx_buf));
		close_and_invalidate(data->peer_sock);
		return;
	}
}

static void test_prepare_tls_connection(net_sa_family_t family)
{
	struct net_sockaddr c_saddr;
	struct net_sockaddr s_saddr;
	net_socklen_t exp_addrlen = family == NET_AF_INET6 ?
				sizeof(struct net_sockaddr_in6) :
				sizeof(struct net_sockaddr_in);
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	struct connect_data test_data;

	if (family == NET_AF_INET6) {
		prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock,
				    (struct net_sockaddr_in6 *)&c_saddr,
				    NET_IPPROTO_TLS_1_2);
		prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &s_sock,
				    (struct net_sockaddr_in6 *)&s_saddr,
				    NET_IPPROTO_TLS_1_2);
	} else {
		prepare_sock_tls_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock,
				    (struct net_sockaddr_in *)&c_saddr,
				    NET_IPPROTO_TLS_1_2);
		prepare_sock_tls_v4(MY_IPV4_ADDR, ANY_PORT, &s_sock,
				    (struct net_sockaddr_in *)&s_saddr,
				    NET_IPPROTO_TLS_1_2);
	}

	test_config_psk(s_sock, c_sock);

	test_bind(s_sock, &s_saddr, exp_addrlen);
	test_listen(s_sock);

	/* Helper work for the connect operation - need to handle client/server
	 * in parallel due to handshake.
	 */
	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	test_accept(s_sock, &new_sock, &addr, &addrlen);
	zassert_equal(addrlen, exp_addrlen, "Wrong addrlen");

	test_work_wait(&test_data.work);
}

/* A socket family that hands out the next native UDP socket with recvmsg()
 * removed from its vtable, as offloaded sockets without recvmsg() support do.
 * It is placed ahead of both the TLS layer and the native sockets, and only
 * accepts a socket while wrap_next_udp_socket is set.
 */
static bool wrap_next_udp_socket;
static int wrapped_udp_sockets;
static struct socket_op_vtable no_recvmsg_vtable;

static bool no_recvmsg_is_supported(int family, int type, int proto)
{
	return wrap_next_udp_socket && type == NET_SOCK_DGRAM && proto == NET_IPPROTO_UDP;
}

static int no_recvmsg_socket(int family, int type, int proto)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	void *obj;
	int fd;

	wrap_next_udp_socket = false;

	fd = zsock_socket(family, type, proto);
	if (fd < 0) {
		return fd;
	}

	obj = zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock);
	zassert_not_null(obj, "No object for the native socket");

	no_recvmsg_vtable = *(const struct socket_op_vtable *)vtable;
	no_recvmsg_vtable.recvmsg = NULL;
	zvfs_finalize_typed_fd(fd, obj, &no_recvmsg_vtable.fd_vtable, ZVFS_MODE_IFSOCK);

	wrapped_udp_sockets++;

	return fd;
}

NET_SOCKET_REGISTER(no_recvmsg_udp, 40, NET_AF_UNSPEC, no_recvmsg_is_supported,
		    no_recvmsg_socket);

static void prepare_dtls_connection(net_sa_family_t family, bool server_without_recvmsg)
{
	struct net_sockaddr c_saddr;
	struct net_sockaddr s_saddr;
	net_socklen_t exp_addrlen = family == NET_AF_INET6 ?
				sizeof(struct net_sockaddr_in6) :
				sizeof(struct net_sockaddr_in);
	struct connect_data test_data;
	int role = ZSOCK_TLS_DTLS_ROLE_SERVER;
	struct zsock_pollfd fds[1];
	uint8_t rx_buf;
	int ret;


	if (family == NET_AF_INET6) {
		prepare_sock_dtls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock,
				     (struct net_sockaddr_in6 *)&c_saddr,
				     NET_IPPROTO_DTLS_1_2);
		wrap_next_udp_socket = server_without_recvmsg;
		prepare_sock_dtls_v6(MY_IPV6_ADDR, ANY_PORT, &s_sock,
				     (struct net_sockaddr_in6 *)&s_saddr,
				     NET_IPPROTO_DTLS_1_2);
	} else {
		prepare_sock_dtls_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock,
				     (struct net_sockaddr_in *)&c_saddr,
				     NET_IPPROTO_DTLS_1_2);
		wrap_next_udp_socket = server_without_recvmsg;
		prepare_sock_dtls_v4(MY_IPV4_ADDR, ANY_PORT, &s_sock,
				     (struct net_sockaddr_in *)&s_saddr,
				     NET_IPPROTO_DTLS_1_2);
	}

	test_config_psk(s_sock, c_sock);

	zassert_equal(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_ROLE,
				 &role, sizeof(role)),
		      0, "setsockopt() failed");

	test_bind(s_sock, &s_saddr, exp_addrlen);

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_send_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* DTLS has no separate call like accept() to know when the handshake
	 * is complete, therefore send a dummy byte once handshake is done to
	 * unblock poll().
	 */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() did not report data ready");

	/* Flush the dummy byte. */
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(rx_buf), "zsock_recv() failed");

	test_work_wait(&test_data.work);
}

static void test_prepare_dtls_connection(net_sa_family_t family)
{
	prepare_dtls_connection(family, false);
}

ZTEST(net_socket_tls, test_v4_msg_waitall)
{
	struct test_msg_waitall_data test_data = {
		.data = TEST_STR_SMALL,
	};
	int ret;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 500000,
	};

	test_prepare_tls_connection(NET_AF_INET);

	/* Regular MSG_WAITALL - make sure recv returns only after
	 * requested amount is received.
	 */
	test_data.offset = 0;
	test_data.retries = sizeof(rx_buf);
	test_data.sock = c_sock;
	test_data.peer_sock = &new_sock;
	k_work_init_delayable(&test_data.tx_work,
			      test_msg_waitall_tx_work_handler);
	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(rx_buf), "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf),
			  "Invalid data received");
	test_work_wait(&test_data.tx_work);

	/* MSG_WAITALL + SO_RCVTIMEO - make sure recv returns the amount of data
	 * received so far
	 */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	memset(rx_buf, 0, sizeof(rx_buf));
	test_data.offset = 0;
	test_data.retries = sizeof(rx_buf) - 1;
	test_data.sock = c_sock;
	test_data.peer_sock = &new_sock;
	k_work_init_delayable(&test_data.tx_work,
			      test_msg_waitall_tx_work_handler);
	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(rx_buf) - 1, "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf) - 1,
			  "Invalid data received");
	test_work_wait(&test_data.tx_work);

	/* MSG_WAITALL + MSG_DONTWAIT - make sure recv returns the data that is
	 * already queued
	 */
	memset(rx_buf, 0, sizeof(rx_buf));
	test_send(c_sock, TEST_STR_SMALL, sizeof(rx_buf) - 1, 0);
	k_msleep(100);

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL | ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(rx_buf) - 1, "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf) - 1,
			  "Invalid data received");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_v6_msg_waitall)
{
	struct test_msg_waitall_data test_data = {
		.data = TEST_STR_SMALL,
	};
	int ret;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 500000,
	};

	test_prepare_tls_connection(NET_AF_INET6);

	/* Regular MSG_WAITALL - make sure recv returns only after
	 * requested amount is received.
	 */
	test_data.offset = 0;
	test_data.retries = sizeof(rx_buf);
	test_data.sock = c_sock;
	test_data.peer_sock = &new_sock;
	k_work_init_delayable(&test_data.tx_work,
			      test_msg_waitall_tx_work_handler);
	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(rx_buf), "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf),
			  "Invalid data received");
	test_work_wait(&test_data.tx_work);

	/* MSG_WAITALL + SO_RCVTIMEO - make sure recv returns the amount of data
	 * received so far
	 */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	memset(rx_buf, 0, sizeof(rx_buf));
	test_data.offset = 0;
	test_data.retries = sizeof(rx_buf) - 1;
	test_data.sock = c_sock;
	test_data.peer_sock = &new_sock;
	k_work_init_delayable(&test_data.tx_work,
			      test_msg_waitall_tx_work_handler);
	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(rx_buf) - 1, "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf) - 1,
			  "Invalid data received");
	test_work_wait(&test_data.tx_work);

	/* MSG_WAITALL + MSG_DONTWAIT - make sure recv returns the data that is
	 * already queued
	 */
	memset(rx_buf, 0, sizeof(rx_buf));
	test_send(c_sock, TEST_STR_SMALL, sizeof(rx_buf) - 1, 0);
	k_msleep(100);

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL | ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(rx_buf) - 1, "Invalid length received");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(rx_buf) - 1,
			  "Invalid data received");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

struct send_data {
	struct k_work_delayable tx_work;
	int sock;
	int *peer_sock;
	const uint8_t *data;
	size_t datalen;
};

static void send_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct send_data *test_data =
		CONTAINER_OF(dwork, struct send_data, tx_work);
	int ret;

	ret = zsock_send(test_data->sock, test_data->data, test_data->datalen, 0);
	if (ret < 0) {
		printk("zsock_send() failed (%d)\n", errno);
		close_and_invalidate(test_data->peer_sock);
		return;
	}
	if (ret != test_data->datalen) {
		printk("zsock_send() sent %d instead of %zu\n", ret, test_data->datalen);
		close_and_invalidate(test_data->peer_sock);
		return;
	}
}

void test_msg_trunc(net_sa_family_t family)
{
	int rv;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	struct send_data test_data = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};

	test_prepare_dtls_connection(family);

	/* MSG_TRUNC */

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	k_work_init_delayable(&test_data.tx_work, send_work_handler);
	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	memset(rx_buf, 0, sizeof(rx_buf));
	rv = zsock_recv(s_sock, rx_buf, 2, ZSOCK_MSG_TRUNC);
	zassert_equal(rv, sizeof(TEST_STR_SMALL) - 1, "MSG_TRUNC flag failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, 2, "invalid rx data");
	zassert_equal(rx_buf[2], 0, "received more than requested");

	/* The remaining data should've been discarded */
	rv = zsock_recv(s_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(rv, -1, "consecutive recv should've failed");
	zassert_equal(errno, EAGAIN, "incorrect errno value");

	/* MSG_PEEK not supported by DTLS socket */

	test_sockets_close();

	test_work_wait(&test_data.tx_work);

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

ZTEST(net_socket_tls, test_v4_msg_trunc)
{
	test_msg_trunc(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_msg_trunc)
{
	test_msg_trunc(NET_AF_INET6);
}

struct test_sendmsg_data {
	struct k_work_delayable tx_work;
	int sock;
	int *peer_sock;
	const struct net_msghdr *msg;
};

static void test_sendmsg_tx_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct test_sendmsg_data *test_data =
		CONTAINER_OF(dwork, struct test_sendmsg_data, tx_work);
	size_t total_len = 0;
	int ret;

	for (int i = 0; i < test_data->msg->msg_iovlen; i++) {
		struct net_iovec *vec = test_data->msg->msg_iov + i;

		total_len += vec->iov_len;
	}

	ret = zsock_sendmsg(test_data->sock, test_data->msg, 0);
	if (ret < 0) {
		printk("zsock_sendmsg() failed (%d)\n", errno);
		close_and_invalidate(test_data->peer_sock);
		return;
	}
	if (ret != total_len) {
		printk("zsock_sendmsg() sent %d instead of %zu\n", ret, total_len);
		close_and_invalidate(test_data->peer_sock);
		return;
	}
}

static void test_dtls_sendmsg_no_buf(net_sa_family_t family)
{
	int rv;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	struct net_iovec iov[3] = {
		{},
		{
			.iov_base = TEST_STR_SMALL,
			.iov_len = sizeof(TEST_STR_SMALL) - 1,
		},
		{},
	};
	struct net_msghdr msg = {};
	struct test_sendmsg_data test_data = {
		.msg = &msg,
	};

	test_prepare_dtls_connection(family);

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	k_work_init_delayable(&test_data.tx_work, test_sendmsg_tx_work_handler);

	/* sendmsg() with single fragment */

	msg.msg_iov = &iov[1];
	msg.msg_iovlen = 1,

	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	memset(rx_buf, 0, sizeof(rx_buf));
	rv = zsock_recv(s_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(rv, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, "invalid rx data");

	test_work_wait(&test_data.tx_work);

	/* sendmsg() with single non-empty fragment */

	msg.msg_iov = iov;
	msg.msg_iovlen = ARRAY_SIZE(iov);

	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	memset(rx_buf, 0, sizeof(rx_buf));
	rv = zsock_recv(s_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(rv, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, "invalid rx data");

	test_work_wait(&test_data.tx_work);

	/* sendmsg() with multiple non-empty fragments */

	iov[0].iov_base = TEST_STR_SMALL;
	iov[0].iov_len = sizeof(TEST_STR_SMALL) - 1;

	rv = zsock_sendmsg(c_sock, &msg, 0);
	zassert_equal(rv, -1, "zsock_sendmsg() succeeded");
	zassert_equal(errno, EMSGSIZE, "incorrect errno value");

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

ZTEST(net_socket_tls, test_v4_dtls_sendmsg_no_buf)
{
	if (CONFIG_NET_SOCKETS_DTLS_SENDMSG_BUF_SIZE > 0) {
		ztest_test_skip();
	}

	test_dtls_sendmsg_no_buf(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_sendmsg_no_buf)
{
	if (CONFIG_NET_SOCKETS_DTLS_SENDMSG_BUF_SIZE > 0) {
		ztest_test_skip();
	}

	test_dtls_sendmsg_no_buf(NET_AF_INET6);
}

static void test_dtls_sendmsg(net_sa_family_t family)
{
	int rv;
	uint8_t buf[128 + 1] = { 0 };
	static const char expected_str[] = "testtest";
	struct net_iovec iov[3] = {
		{
			.iov_base = TEST_STR_SMALL,
			.iov_len = sizeof(TEST_STR_SMALL) - 1,
		},
		{
			.iov_base = TEST_STR_SMALL,
			.iov_len = sizeof(TEST_STR_SMALL) - 1,
		},
		{},
	};
	struct net_msghdr msg = {};
	struct test_sendmsg_data test_data = {
		.msg = &msg,
	};

	test_prepare_dtls_connection(family);

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	k_work_init_delayable(&test_data.tx_work, test_sendmsg_tx_work_handler);

	/* sendmsg() with multiple fragments */

	msg.msg_iov = iov;
	msg.msg_iovlen = 2,

	test_work_reschedule(&test_data.tx_work, K_NO_WAIT);

	memset(buf, 0, sizeof(buf));
	rv = zsock_recv(s_sock, buf, sizeof(buf), 0);
	zassert_equal(rv, sizeof(expected_str) - 1, "zsock_recv() failed");
	zassert_mem_equal(buf, expected_str, sizeof(expected_str) - 1, "invalid rx data");

	test_work_wait(&test_data.tx_work);

	/* sendmsg() with multiple fragments and empty fragment inbetween */

	iov[1].iov_base = NULL;
	iov[1].iov_len = 0;
	iov[2].iov_base = TEST_STR_SMALL;
	iov[2].iov_len = sizeof(TEST_STR_SMALL) - 1;
	msg.msg_iov = iov;
	msg.msg_iovlen = 3;

	test_work_reschedule(&test_data.tx_work, K_NO_WAIT);

	memset(buf, 0, sizeof(buf));
	rv = zsock_recv(s_sock, buf, sizeof(buf), 0);
	zassert_equal(rv, sizeof(expected_str) - 1, "zsock_recv() failed");
	zassert_mem_equal(buf, expected_str, sizeof(expected_str) - 1, "invalid rx data");

	test_work_wait(&test_data.tx_work);

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

static void test_dtls_sendmsg_overflow(net_sa_family_t family)
{
	int rv;
	uint8_t buf[128 + 1] = { 0 };
	uint8_t dummy_byte = 0;
	struct net_iovec iov[3] = {
		{
			.iov_base = TEST_STR_SMALL,
			.iov_len = sizeof(TEST_STR_SMALL) - 1,
		},
		{
			.iov_base = TEST_STR_SMALL,
			.iov_len = sizeof(TEST_STR_SMALL) - 1,
		},
		{},
	};
	struct net_msghdr msg = {};
	struct test_sendmsg_data test_data = {
		.msg = &msg,
	};

	test_prepare_dtls_connection(family);

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	k_work_init_delayable(&test_data.tx_work, test_sendmsg_tx_work_handler);

	/* sendmsg() with single fragment should still work even if larger than
	 * intermediate buffer size
	 */

	memset(buf, 'a', sizeof(buf));
	iov[0].iov_base = buf;
	iov[0].iov_len = sizeof(buf);
	msg.msg_iov = iov;
	msg.msg_iovlen = 1;

	test_work_reschedule(&test_data.tx_work, K_NO_WAIT);

	/* We reuse the buffer, so wait to make sure the message is sent. */
	k_msleep(10);

	memset(buf, 0, sizeof(buf));
	rv = zsock_recv(s_sock, buf, sizeof(buf), 0);
	zassert_equal(rv, sizeof(buf), "zsock_recv() failed");
	for (int i = 0; i < sizeof(buf); i++) {
		zassert_equal(buf[i], 'a', "invalid rx data");
	}

	test_work_wait(&test_data.tx_work);

	/* sendmsg() exceeding intermediate buf size */

	iov[0].iov_base = buf;
	iov[0].iov_len = sizeof(buf);
	iov[1].iov_base = &dummy_byte;
	iov[1].iov_len = sizeof(dummy_byte);
	msg.msg_iov = iov;
	msg.msg_iovlen = 2;

	rv = zsock_sendmsg(c_sock, &msg, 0);
	zassert_equal(rv, -1, "zsock_sendmsg() succeeded");
	zassert_equal(errno, EMSGSIZE, "incorrect errno value");

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

ZTEST(net_socket_tls, test_v4_dtls_sendmsg)
{
	if (CONFIG_NET_SOCKETS_DTLS_SENDMSG_BUF_SIZE == 0) {
		ztest_test_skip();
	}

	test_dtls_sendmsg(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_sendmsg)
{
	if (CONFIG_NET_SOCKETS_DTLS_SENDMSG_BUF_SIZE == 0) {
		ztest_test_skip();
	}

	test_dtls_sendmsg(NET_AF_INET6);
}

ZTEST(net_socket_tls, test_v4_dtls_sendmsg_overflow)
{
	if ((CONFIG_NET_SOCKETS_DTLS_SENDMSG_BUF_SIZE == 0) ||
	     IS_ENABLED(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)) {
		ztest_test_skip();
	}

	test_dtls_sendmsg_overflow(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_sendmsg_overflow)
{
	if ((CONFIG_NET_SOCKETS_DTLS_SENDMSG_BUF_SIZE == 0) ||
	     IS_ENABLED(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)) {
		ztest_test_skip();
	}

	test_dtls_sendmsg_overflow(NET_AF_INET6);
}

struct close_data {
	struct k_work_delayable work;
	int *fd;
};

static void close_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct close_data *data = CONTAINER_OF(dwork, struct close_data, work);

	zsock_close(*data->fd);
	*data->fd = -1;
}

ZTEST(net_socket_tls, test_close_while_accept)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr addr;
	net_socklen_t addrlen = sizeof(addr);
	struct close_data close_work_data;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &s_sock, &s_saddr, NET_IPPROTO_TLS_1_2);

	test_config_psk(s_sock, -1);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	/* Schedule close() from workqueue */
	k_work_init_delayable(&close_work_data.work, close_work);
	close_work_data.fd = &s_sock;
	test_work_reschedule(&close_work_data.work, K_MSEC(10));

	/* Start blocking accept(), which should be unblocked by close() from
	 * another thread and return an error.
	 */
	new_sock = zsock_accept(s_sock, &addr, &addrlen);
	zassert_equal(new_sock, -1, "zsock_accept() did not return error");
	zassert_equal(errno, EINTR, "Unexpected errno value: %d", errno);

	test_work_wait(&close_work_data.work);
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_close_while_recv)
{
	int ret;
	struct close_data close_work_data;
	uint8_t rx_buf;

	test_prepare_tls_connection(NET_AF_INET6);

	/* Schedule close() from workqueue */
	k_work_init_delayable(&close_work_data.work, close_work);
	close_work_data.fd = &new_sock;
	test_work_reschedule(&close_work_data.work, K_MSEC(10));

	ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "zsock_recv() did not return error");
	zassert_equal(errno, EINTR, "Unexpected errno value: %d", errno);

	test_work_wait(&close_work_data.work);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

#define STOP_TEST_RCVTIMEO_S 2
#define STOP_TEST_POLL_TIMEOUT_MS 2000
#define STOP_TEST_WAKE_LIMIT_MS (STOP_TEST_RCVTIMEO_S * MSEC_PER_SEC / 2)
#define STOPPER_JOIN_TIMEOUT K_SECONDS(STOP_TEST_RCVTIMEO_S + 1)
#define STOPPER_STACK_SIZE 4096U
#define STOPPER_PRIORITY (CONFIG_ZTEST_THREAD_PRIORITY - 1)

static K_THREAD_STACK_DEFINE(stopper_stack, STOPPER_STACK_SIZE);
static struct k_thread stopper_thread;
static bool stopper_started;
static int stopper_ret;
static int stopper_errno;
static int reopened_sock = -1;

static void stopper_close(void *p1, void *p2, void *p3)
{
	int *sock = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_thread_priority_set(k_current_get(), STOPPER_PRIORITY);
	stopper_ret = zsock_close(*sock);
	stopper_errno = errno;
	*sock = -1;
}

static void stopper_close_and_reopen(void *p1, void *p2, void *p3)
{
	stopper_close(p1, p2, p3);

	reopened_sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_DTLS_1_2);
}

static void test_set_stop_rcvtimeo(int sock)
{
	struct timeval optval = {
		.tv_sec = STOP_TEST_RCVTIMEO_S,
	};

	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
				    sizeof(optval)),
		   "setsockopt() failed (%d)", errno);
}

static void test_expect_early_wake(uint32_t timestamp)
{
	uint32_t elapsed = k_uptime_get_32() - timestamp;

	zexpect_true(elapsed < STOP_TEST_WAKE_LIMIT_MS,
		     "zsock_recv() returned only after %u ms", elapsed);
}

static void test_start_stopper_at(k_thread_entry_t stop_fn, int *sock, int prio)
{
	(void)k_thread_create(&stopper_thread, stopper_stack, K_THREAD_STACK_SIZEOF(stopper_stack),
			      stop_fn, sock, NULL, NULL, prio, 0, K_NO_WAIT);
	stopper_started = true;
}

static void test_start_stopper(k_thread_entry_t stop_fn, int *sock)
{
	test_start_stopper_at(stop_fn, sock, K_LOWEST_APPLICATION_THREAD_PRIO);
}

static int test_wait_stopper(void)
{
	int ret;

	ret = k_thread_join(&stopper_thread, STOPPER_JOIN_TIMEOUT);
	if (ret != 0) {
		k_thread_abort(&stopper_thread);
	}

	return ret;
}

static void test_join_stopper(void)
{
	zassert_ok(test_wait_stopper(), "Stop call did not return");
	zexpect_ok(stopper_ret, "Stop call failed (%d)", stopper_errno);
}

static void test_stop_while_recv(int *sock, k_thread_entry_t stop_fn, ssize_t expected_ret,
				 int expected_errno)
{
	uint8_t rx_buf;
	uint32_t timestamp;
	ssize_t ret;
	int err;

	test_set_stop_rcvtimeo(*sock);
	test_start_stopper(stop_fn, sock);

	timestamp = k_uptime_get_32();
	ret = zsock_recv(*sock, &rx_buf, sizeof(rx_buf), 0);
	err = errno;
	test_expect_early_wake(timestamp);

	test_join_stopper();
	zexpect_equal(ret, expected_ret, "Unexpected zsock_recv() result: %zd", ret);
	if (ret < 0) {
		zexpect_equal(err, expected_errno, "Unexpected errno value: %d", err);
	}
}

ZTEST(net_socket_tls, test_close_while_recv_closer_first)
{
	test_prepare_tls_connection(NET_AF_INET6);

	test_stop_while_recv(&new_sock, stopper_close, -1, EINTR);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_close_while_recv_waitall_partial)
{
	struct zsock_pollfd fds = {
		.events = ZSOCK_POLLIN,
	};
	uint8_t rx_buf[2];
	uint8_t tx_buf = 0;
	uint32_t timestamp;
	ssize_t ret;

	test_prepare_tls_connection(NET_AF_INET6);
	test_set_stop_rcvtimeo(new_sock);

	test_send(c_sock, &tx_buf, sizeof(tx_buf), 0);
	fds.fd = new_sock;
	zassert_equal(zsock_poll(&fds, 1, STOP_TEST_POLL_TIMEOUT_MS), 1,
		      "poll() did not report data");

	test_start_stopper(stopper_close, &new_sock);

	timestamp = k_uptime_get_32();
	ret = zsock_recv(fds.fd, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	test_expect_early_wake(timestamp);

	test_join_stopper();
	zexpect_equal(ret, sizeof(tx_buf), "Unexpected zsock_recv() result: %zd, errno %d", ret,
		      errno);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_dtls_server_close_while_recv)
{
	test_prepare_dtls_connection(NET_AF_INET6);

	test_stop_while_recv(&s_sock, stopper_close, -1, EINTR);
}

ZTEST(net_socket_tls, test_dtls_client_close_while_recv)
{
	test_prepare_dtls_connection(NET_AF_INET6);

	test_stop_while_recv(&c_sock, stopper_close, -1, EINTR);
}

ZTEST(net_socket_tls, test_dtls_server_close_while_recv_slot_reused)
{
	struct net_sockaddr_in6 addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = NET_IN6ADDR_LOOPBACK_INIT,
	};

	test_prepare_dtls_connection(NET_AF_INET6);

	test_stop_while_recv(&s_sock, stopper_close_and_reopen, -1, EINTR);

	zassert_true(reopened_sock >= 0, "socket() failed");
	test_bind(reopened_sock, (struct net_sockaddr *)&addr, sizeof(addr));
	test_close(reopened_sock);
	reopened_sock = -1;
}

ZTEST(net_socket_tls, test_dtls_server_close_while_recv_closer_last)
{
	struct close_data close_work_data;
	uint8_t rx_buf;
	uint32_t timestamp;
	ssize_t ret;

	test_prepare_dtls_connection(NET_AF_INET6);
	test_set_stop_rcvtimeo(s_sock);

	k_work_init_delayable(&close_work_data.work, close_work);
	close_work_data.fd = &s_sock;
	test_work_reschedule(&close_work_data.work, K_NO_WAIT);

	timestamp = k_uptime_get_32();
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), 0);
	test_expect_early_wake(timestamp);
	zexpect_equal(ret, -1, "zsock_recv() did not return error");
	zexpect_equal(errno, EINTR, "Unexpected errno value: %d", errno);

	test_work_wait(&close_work_data.work);
}

static void stopper_shutdown_rd(void *p1, void *p2, void *p3)
{
	int *sock = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_thread_priority_set(k_current_get(), STOPPER_PRIORITY);
	stopper_ret = zsock_shutdown(*sock, ZSOCK_SHUT_RD);
	stopper_errno = errno;
}

static void test_eof_after_shutdown_rd(int sock)
{
	struct zsock_pollfd fds = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
	};
	uint8_t rx_buf;
	ssize_t ret;

	ret = zsock_poll(&fds, 1, STOP_TEST_POLL_TIMEOUT_MS);
	zexpect_equal(ret, 1, "Unexpected zsock_poll() result: %zd", ret);
	zexpect_true((fds.revents & ZSOCK_POLLIN) != 0, "Unexpected revents 0x%x", fds.revents);

	ret = zsock_recv(sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zexpect_equal(ret, 0, "Unexpected zsock_recv() result: %zd, errno %d", ret, errno);
}

ZTEST(net_socket_tls, test_dtls_server_shutdown_rd_while_recv)
{
	test_prepare_dtls_connection(NET_AF_INET6);

	test_stop_while_recv(&s_sock, stopper_shutdown_rd, 0, 0);
	test_eof_after_shutdown_rd(s_sock);
}

ZTEST(net_socket_tls, test_dtls_client_shutdown_rd_while_recv)
{
	test_prepare_dtls_connection(NET_AF_INET6);

	test_stop_while_recv(&c_sock, stopper_shutdown_rd, 0, 0);
	test_eof_after_shutdown_rd(c_sock);
}

static void test_prepare_dtls_server_no_session(void)
{
	struct net_sockaddr_in6 s_saddr;
	int role = ZSOCK_TLS_DTLS_ROLE_SERVER;

	prepare_sock_dtls_v6(MY_IPV6_ADDR, ANY_PORT, &s_sock, &s_saddr, NET_IPPROTO_DTLS_1_2);
	test_config_psk(s_sock, -1);
	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_ROLE, &role,
				    sizeof(role)),
		   "setsockopt() failed (%d)", errno);
	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
}

ZTEST(net_socket_tls, test_dtls_server_shutdown_rd_no_session)
{
	test_prepare_dtls_server_no_session();

	zassert_ok(zsock_shutdown(s_sock, ZSOCK_SHUT_RD), "shutdown() failed (%d)", errno);
	test_eof_after_shutdown_rd(s_sock);
}

ZTEST(net_socket_tls, test_dtls_server_close_while_recv_no_session)
{
	test_prepare_dtls_server_no_session();

	test_stop_while_recv(&s_sock, stopper_close, -1, EINTR);
}

ZTEST(net_socket_tls, test_dtls_server_shutdown_rd_while_recv_no_session)
{
	test_prepare_dtls_server_no_session();

	test_stop_while_recv(&s_sock, stopper_shutdown_rd, 0, 0);
	test_eof_after_shutdown_rd(s_sock);
}

ZTEST(net_socket_tls, test_dtls_client_shutdown_rd_unconnected)
{
	struct net_sockaddr_in6 c_saddr;
	struct zsock_pollfd fds = {
		.events = ZSOCK_POLLIN,
	};
	uint8_t rx_buf;
	ssize_t ret;

	prepare_sock_dtls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr, NET_IPPROTO_DTLS_1_2);
	test_config_psk(-1, c_sock);

	zassert_ok(zsock_shutdown(c_sock, ZSOCK_SHUT_RD), "shutdown() failed (%d)", errno);

	fds.fd = c_sock;
	ret = zsock_poll(&fds, 1, STOP_TEST_POLL_TIMEOUT_MS);
	zexpect_equal(ret, 1, "Unexpected zsock_poll() result: %zd", ret);
	zexpect_true((fds.revents & ZSOCK_POLLHUP) != 0, "Unexpected revents 0x%x", fds.revents);

	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zexpect_equal(ret, 0, "Unexpected zsock_recv() result: %zd, errno %d", ret, errno);
}

#define STOPPER_SPARE_SOCKS 2U
#define STOPPER_PEND_POLL_INTERVAL K_MSEC(10)
#define STOPPER_PEND_POLL_COUNT 200U

static int spare_socks[STOPPER_SPARE_SOCKS];

static void test_open_spare_socks(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(spare_socks); i++) {
		spare_socks[i] = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
		zassert_true(spare_socks[i] >= 0, "socket() failed");
	}
}

static void test_close_spare_socks(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(spare_socks); i++) {
		(void)zsock_close(spare_socks[i]);
	}
}

static void stopper_accept(void *p1, void *p2, void *p3)
{
	struct net_sockaddr_storage addr = { 0 };
	net_socklen_t addrlen = sizeof(addr);
	int *sock = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	stopper_ret = zsock_accept(*sock, net_sad(&addr), &addrlen);
	stopper_errno = errno;
}

static void stopper_close_listener(void *p1, void *p2, void *p3)
{
	stopper_close(p1, p2, p3);
	test_close_spare_socks();

	reopened_sock = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
}

static int test_close_reopened(void)
{
	int ret;

	test_start_stopper(stopper_close, &reopened_sock);

	ret = test_wait_stopper();
	if (ret != 0) {
		reopened_sock = -1;
	}

	return ret;
}

static void test_prepare_tls_listener(struct net_sockaddr_in6 *s_saddr)
{
	net_socklen_t addrlen = sizeof(*s_saddr);
	int optval = 0;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &s_sock, s_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(s_sock, -1);
	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT, &optval,
				    sizeof(optval)),
		   "setsockopt() failed (%d)", errno);
	test_bind(s_sock, (struct net_sockaddr *)s_saddr, sizeof(*s_saddr));
	test_listen(s_sock);
	zassert_ok(zsock_getsockname(s_sock, (struct net_sockaddr *)s_saddr, &addrlen),
		   "getsockname() failed (%d)", errno);
}

static K_THREAD_STACK_DEFINE(caller_stack, STOPPER_STACK_SIZE);
static struct k_thread caller_thread;
static int caller_ret;
static int caller_errno;

static void caller_accept(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	caller_ret = zsock_accept(POINTER_TO_INT(p1), NULL, NULL);
	caller_errno = errno;
}

static void caller_recv(void *p1, void *p2, void *p3)
{
	uint8_t rx_buf;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	caller_ret = zsock_recv(POINTER_TO_INT(p1), &rx_buf, sizeof(rx_buf), 0);
	caller_errno = errno;
}

static void stopper_close_and_listen(void *p1, void *p2, void *p3)
{
	struct net_sockaddr_in6 addr;

	stopper_close(p1, p2, p3);

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &reopened_sock, &addr);
	test_bind(reopened_sock, (struct net_sockaddr *)&addr, sizeof(addr));
	test_listen(reopened_sock);
}

static void test_close_before_transport_wait(int *sock, k_thread_entry_t call)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	int ret;

	zassert_not_null(zvfs_get_fd_obj_and_vtable(*sock, &vtable, &lock));
	zassert_ok(k_mutex_lock(lock, K_FOREVER));

	(void)k_thread_create(&caller_thread, caller_stack, K_THREAD_STACK_SIZEOF(caller_stack),
			      call, INT_TO_POINTER(*sock), NULL, NULL,
			      CONFIG_ZTEST_THREAD_PRIORITY + 1, 0, K_NO_WAIT);
	k_msleep(10);
	zassert_ok(k_mutex_unlock(lock));
	zassert_equal_ptr(lock->owner, &caller_thread, "the call did not wait for the lock");

	test_start_stopper_at(stopper_close_and_listen, sock, STOPPER_PRIORITY);
	test_join_stopper();

	ret = k_thread_join(&caller_thread, K_SECONDS(1));
	if (ret != 0) {
		k_thread_abort(&caller_thread);
	}
	zassert_ok(ret, "the call waits on the new listener, fd %d", reopened_sock);
	zexpect_equal(caller_ret, -1, "the call returned %d", caller_ret);
	zexpect_equal(caller_errno, EINTR, "Unexpected errno value: %d", caller_errno);
}

ZTEST(net_socket_tls, test_close_before_accept_waits)
{
	struct net_sockaddr_in6 s_saddr;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	test_prepare_tls_listener(&s_saddr);

	test_close_before_transport_wait(&s_sock, caller_accept);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_close_before_recv_waits)
{
	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	test_prepare_tls_connection(NET_AF_INET6);

	test_close_before_transport_wait(&new_sock, caller_recv);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

static int test_transport_of(int sock)
{
	struct net_sockaddr_in6 peer, addr;
	net_socklen_t len = sizeof(peer);

	zassert_ok(zsock_getpeername(sock, (struct net_sockaddr *)&peer, &len));
	for (int i = 0; i < ZVFS_OPEN_SIZE; i++) {
		len = sizeof(addr);
		if (i != sock && zsock_getpeername(i, (struct net_sockaddr *)&addr, &len) == 0 &&
		    addr.sin6_port == peer.sin6_port) {
			return i;
		}
	}

	return -1;
}

ZTEST(net_socket_tls, test_transport_closed_while_recv_waits)
{
	int prio = k_thread_priority_get(k_current_get());
	int transport;
	int ret;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	test_prepare_tls_connection(NET_AF_INET6);
	transport = test_transport_of(new_sock);
	zassert_true(transport >= 0, "transport not found");

	(void)k_thread_create(&caller_thread, caller_stack, K_THREAD_STACK_SIZEOF(caller_stack),
			      caller_recv, INT_TO_POINTER(new_sock), NULL, NULL,
			      K_PRIO_PREEMPT(7), 0, K_NO_WAIT);
	k_msleep(10);
	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(8));
	ret = zsock_close(transport);
	k_thread_priority_set(k_current_get(), prio);
	zassert_ok(ret, "close() failed");
	ret = k_thread_join(&caller_thread, K_SECONDS(1));
	if (ret != 0) {
		k_thread_abort(&caller_thread);
	}
	zassert_ok(ret, "recv() still waits");
	zexpect_equal(caller_ret, -1, "recv() returned %d", caller_ret);
	zexpect_equal(caller_errno, EINTR, "Unexpected errno value: %d", caller_errno);

	(void)zsock_close(new_sock);
	new_sock = -1;
	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_close_while_accept_new_socket)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_storage addr = { 0 };
	net_socklen_t addrlen = sizeof(addr);
	const struct fd_op_vtable *vtable;
	void *listener_obj;
	bool reused;
	int accept_ret, accept_errno;
	int close_join, close_ret, close_errno, reopened_join;

	test_open_spare_socks();
	test_prepare_tls_listener(&s_saddr);

	listener_obj = zvfs_get_fd_obj_and_vtable(s_sock, &vtable, NULL);
	zassert_not_null(listener_obj, "no object for the listener");

	test_start_stopper(stopper_close_listener, &s_sock);

	accept_ret = zsock_accept(s_sock, net_sad(&addr), &addrlen);
	accept_errno = errno;

	close_join = test_wait_stopper();
	close_ret = stopper_ret;
	close_errno = stopper_errno;
	reused = (reopened_sock >= 0) &&
		 (zvfs_get_fd_obj_and_vtable(reopened_sock, &vtable, NULL) == listener_obj);

	reopened_join = test_close_reopened();

	zassert_ok(close_join, "close() of the listener did not return");
	zassert_ok(close_ret, "close() of the listener failed (%d)", close_errno);
	zassert_true(reused, "the new socket did not take the listener's TLS context");
	zexpect_equal(accept_ret, -1, "accept() did not return error");
	zexpect_equal(accept_errno, EINTR, "Unexpected errno value: %d", accept_errno);
	zexpect_ok(reopened_join, "close() of the new socket did not return");
	zexpect_ok(stopper_ret, "close() of the new socket failed (%d)", stopper_errno);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_close_while_accept_slot_reused)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 c_saddr;
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	void *listener_obj;
	bool waits_on_lock = false;
	bool reused;
	int connect_ret, close_ret, opt_ret, unlock_ret;
	int accept_join, accept_ret, accept_errno, reopened_join;
	int optval = 0;

	test_open_spare_socks();
	test_prepare_tls_listener(&s_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);

	listener_obj = zvfs_get_fd_obj_and_vtable(s_sock, &vtable, &lock);
	zassert_not_null(listener_obj, "no object for the listener");

	test_start_stopper_at(stopper_accept, &s_sock, STOPPER_PRIORITY);
	k_yield();

	zassert_ok(k_mutex_lock(lock, K_FOREVER), "k_mutex_lock() failed");

	connect_ret = zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	/* No socket call shows that accept() has taken the connection and now
	 * waits for the listener's lock, so check the lock's wait queue.
	 */
	for (unsigned int i = 0U; i < STOPPER_PEND_POLL_COUNT; i++) {
		if (stopper_thread.base.pended_on == &lock->wait_q) {
			waits_on_lock = true;
			break;
		}

		k_sleep(STOPPER_PEND_POLL_INTERVAL);
	}

	close_ret = zsock_close(s_sock);
	s_sock = -1;
	test_close_spare_socks();
	reopened_sock = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
	reused = (reopened_sock >= 0) &&
		 (zvfs_get_fd_obj_and_vtable(reopened_sock, &vtable, NULL) == listener_obj);
	opt_ret = zsock_setsockopt(reopened_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT,
				   &optval, sizeof(optval));

	unlock_ret = k_mutex_unlock(lock);

	accept_join = test_wait_stopper();
	accept_ret = stopper_ret;
	accept_errno = stopper_errno;
	if ((accept_join == 0) && (accept_ret >= 0)) {
		(void)zsock_close(accept_ret);
	}

	reopened_join = test_close_reopened();

	zassert_ok(unlock_ret, "k_mutex_unlock() failed");
	zassert_ok(connect_ret, "connect() failed");
	zassert_true(waits_on_lock, "accept() did not wait for the listener's lock");
	zassert_ok(close_ret, "close() of the listener failed");
	zassert_true(reused, "the new socket did not take the listener's TLS context");
	zassert_ok(opt_ret, "setsockopt() failed");
	zassert_ok(accept_join, "accept() did not return");
	zexpect_equal(accept_ret, -1, "accept() did not return error");
	zexpect_equal(accept_errno, EINTR, "Unexpected errno value: %d", accept_errno);
	zexpect_ok(reopened_join, "close() of the new socket did not return");
	zexpect_ok(stopper_ret, "close() of the new socket failed (%d)", stopper_errno);

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_connect_timeout)
{
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	int ret;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr,
			    NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, c_sock);

	s_saddr.sin6_family = NET_AF_INET6;
	s_saddr.sin6_port = net_htons(SERVER_PORT);
	ret = zsock_inet_pton(NET_AF_INET6, MY_IPV6_ADDR, &s_saddr.sin6_addr);
	zassert_equal(ret, 1, "zsock_inet_pton() failed");

	loopback_set_packet_drop_ratio(1.0f);

	zassert_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr)), -1,
		      "zsock_connect() succeed");
	zassert_equal(errno, ETIMEDOUT, "zsock_connect() should be timed out, got %d", errno);

	test_sockets_close();

	loopback_set_packet_drop_ratio(0.0f);
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_connect_closed_port)
{
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	int ret;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr,
			    NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, c_sock);

	s_saddr.sin6_family = NET_AF_INET6;
	s_saddr.sin6_port = net_htons(SERVER_PORT);
	ret = zsock_inet_pton(NET_AF_INET6, MY_IPV6_ADDR, &s_saddr.sin6_addr);
	zassert_equal(ret, 1, "zsock_inet_pton() failed");

	zassert_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr)), -1,
		      "zsock_connect() succeed");
	zassert_equal(errno, ECONNREFUSED, "zsock_connect() should fail, got %d", errno);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

struct fake_tcp_server_data {
	struct k_work_delayable work;
	int sock;
	int *peer_sock;
	bool reply;
};

static void fake_tcp_server_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct fake_tcp_server_data *data =
		CONTAINER_OF(dwork, struct fake_tcp_server_data, work);
	int ret;

	new_sock = zsock_accept(data->sock, NULL, 0);
	if (new_sock < 0) {
		printk("zsock_accept() failed (%d)\n", errno);
		close_and_invalidate(data->peer_sock);
		return;
	}

	if (!data->reply) {
		/* Add small delay to avoid race between incoming data and
		 * sending FIN.
		 */
		k_msleep(10);
		goto out;
	}

	while (true) {
		char rx_buf[32];

		ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
		if (ret <= 0) {
			break;
		}

		ret = zsock_send(new_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL), 0);
		if (ret < 0) {
			printk("zsock_send() failed (%d)\n", errno);
			close_and_invalidate(data->peer_sock);
			break;
		}
		if (ret != sizeof(TEST_STR_SMALL)) {
			printk("zsock_send() sent %d instead of %zu\n", ret,
			       sizeof(TEST_STR_SMALL));
			close_and_invalidate(data->peer_sock);
			break;
		}
	}

out:
	ret = zsock_close(new_sock);
	if (ret < 0) {
		printk("zsock_close() failed (%d)\n", errno);
	}

	new_sock = -1;
}

static void test_prepare_fake_tcp_server(struct fake_tcp_server_data *s_data,
					 net_sa_family_t family, int *s_sock,
					 struct net_sockaddr *s_saddr, bool reply)
{
	net_socklen_t exp_addrlen = family == NET_AF_INET6 ?
				sizeof(struct net_sockaddr_in6) :
				sizeof(struct net_sockaddr_in);

	if (family == NET_AF_INET6) {
		prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, s_sock,
				    (struct net_sockaddr_in6 *)s_saddr);
	} else {
		prepare_sock_tcp_v4(MY_IPV4_ADDR, SERVER_PORT, s_sock,
				    (struct net_sockaddr_in *)s_saddr);
	}

	test_bind(*s_sock, s_saddr, exp_addrlen);
	test_listen(*s_sock);

	s_data->sock = *s_sock;
	s_data->peer_sock = &c_sock;
	s_data->reply = reply;
	k_work_init_delayable(&s_data->work, fake_tcp_server_work);
	test_work_reschedule(&s_data->work, K_NO_WAIT);
}

ZTEST(net_socket_tls, test_connect_invalid_handshake_data)
{
	struct fake_tcp_server_data server_data;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr,
			    NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, c_sock);
	test_prepare_fake_tcp_server(&server_data, NET_AF_INET6, &s_sock,
				     (struct net_sockaddr *)&s_saddr, true);

	zassert_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr)), -1,
		      "zsock_connect() succeed");
	zassert_equal(errno, ECONNABORTED, "zsock_connect() should fail, got %d", errno);

	test_close(c_sock);
	c_sock = -1;

	test_work_wait(&server_data.work);
	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_connect_no_handshake_data)
{
	struct fake_tcp_server_data server_data;
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr s_saddr;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr,
			    NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, c_sock);
	test_prepare_fake_tcp_server(&server_data, NET_AF_INET6, &s_sock,
				     (struct net_sockaddr *)&s_saddr, false);

	zassert_equal(zsock_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr)), -1,
		      "zsock_connect() succeed");
	zassert_equal(errno, ECONNABORTED, "zsock_connect() should fail, got %d", errno);

	test_work_wait(&server_data.work);
	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_accept_non_block)
{
	uint32_t timestamp;
	struct net_sockaddr_in6 s_saddr;

	prepare_sock_tls_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr,
			    NET_IPPROTO_TLS_1_2);

	test_config_psk(s_sock, -1);
	test_fcntl(s_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);
	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	timestamp = k_uptime_get_32();
	new_sock = zsock_accept(s_sock, NULL, NULL);
	zassert_true(k_uptime_get_32() - timestamp <= 100, "");
	zassert_equal(new_sock, -1, "zsock_accept() did not return error");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_accept_invalid_handshake_data)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 c_saddr;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &s_sock, &s_saddr,
			    NET_IPPROTO_TLS_1_2);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);

	test_config_psk(s_sock, -1);
	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);

	/* Connect at TCP level and send some unexpected data. */
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_send(c_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL), 0);

	new_sock = zsock_accept(s_sock, NULL, NULL);
	zassert_equal(new_sock, -1, "zsock_accept() did not return error");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

static void test_prepare_deferred_handshake_server(struct net_sockaddr_in6 *s_saddr)
{
	int optval = 0;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &s_sock, s_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(s_sock, -1);
	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT, &optval,
				    sizeof(optval)),
		   "setsockopt() failed (%d)", errno);
	test_bind(s_sock, (struct net_sockaddr *)s_saddr, sizeof(*s_saddr));
	test_listen(s_sock);
}

static void test_start_deferred_handshake_client(struct connect_data *data,
						 struct net_sockaddr_in6 *s_saddr)
{
	struct net_sockaddr_in6 c_saddr;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, c_sock);

	/* Connect and send one byte once the handshake is complete. */
	data->sock = c_sock;
	data->peer_sock = &s_sock;
	data->addr = (struct net_sockaddr *)s_saddr;
	k_work_init_delayable(&data->work, client_connect_send_work_handler);
	test_work_reschedule(&data->work, K_NO_WAIT);
}

ZTEST(net_socket_tls, test_handshake_on_accept_sockopt)
{
	struct net_sockaddr_in6 saddr;
	net_socklen_t optlen = sizeof(int);
	int optval;

	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &s_sock, &saddr, NET_IPPROTO_TLS_1_2);
	prepare_sock_dtls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &saddr, NET_IPPROTO_DTLS_1_2);

	zassert_ok(zsock_getsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT, &optval,
				    &optlen));
	zassert_equal(optval, 1, "Handshake on accept should be the default");

	optval = 0;
	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT, &optval,
				    sizeof(optval)));
	optval = 1;
	zassert_ok(zsock_getsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT, &optval,
				    &optlen));
	zassert_equal(optval, 0, "Option was not cleared");

	zassert_equal(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT,
				       &optval, sizeof(optval) - 1),
		      -1);
	zassert_equal(errno, EINVAL, "Unexpected errno value: %d", errno);

	zassert_equal(zsock_setsockopt(c_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT,
				       &optval, sizeof(optval)),
		      -1);
	zassert_equal(errno, ENOPROTOOPT, "Unexpected errno value: %d", errno);

	test_sockets_close();
}

ZTEST(net_socket_tls, test_accept_deferred_handshake)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 c_saddr;
	net_socklen_t optlen = sizeof(int);
	struct zsock_pollfd fds[1];
	uint32_t timestamp;
	uint8_t rx_buf;
	int optval;
	int ret;

	test_prepare_deferred_handshake_server(&s_saddr);

	/* A client that connects at TCP level and sends nothing. */
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));

	timestamp = k_uptime_get_32();
	test_accept(s_sock, &new_sock, NULL, NULL);
	zassert_true(k_uptime_get_32() - timestamp <= 100, "accept() waited for the handshake");

	zassert_ok(zsock_getsockopt(new_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT, &optval,
				    &optlen));
	zassert_equal(optval, 0, "Accepted socket did not inherit the option");

	ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	ret = zsock_send(new_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	/* Neither readable nor writable while the handshake is in progress. */
	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLIN | ZSOCK_POLLOUT;
	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 0, "Unexpected poll() event");

	k_msleep(CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT);

	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_true(fds[0].revents & ZSOCK_POLLERR, "No POLLERR event");

	ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, ETIMEDOUT, "Unexpected errno value: %d", errno);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_deferred_handshake_poll)
{
	struct net_sockaddr_in6 s_saddr;
	struct connect_data test_data;
	struct zsock_pollfd fds[1];
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	int ret;

	test_prepare_deferred_handshake_server(&s_saddr);
	test_start_deferred_handshake_client(&test_data, &s_saddr);

	test_accept(s_sock, &new_sock, NULL, NULL);

	/* POLLOUT is reported once poll() has completed the handshake. */
	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLOUT;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLOUT, "No POLLOUT event");

	/* POLLIN is reported once the client's data is available. */
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLIN, "No POLLIN event");

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, 1, "zsock_recv() failed");

	test_work_wait(&test_data.work);

	test_send(new_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0);
	ret = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_deferred_handshake_poll_small_window)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 c_saddr;
	struct connect_data test_data;
	struct zsock_pollfd fds[1];
	int rcvbuf = 32;
	int ret;

	test_prepare_deferred_handshake_server(&s_saddr);

	/* A receive window smaller than the server's first flight makes the
	 * server's handshake stop on WANT_WRITE, with the client waiting for the
	 * rest of the flight and sending nothing.
	 */
	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, c_sock);
	zassert_ok(zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &rcvbuf,
				    sizeof(rcvbuf)),
		   "setsockopt() failed (%d)", errno);

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = (struct net_sockaddr *)&s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_send_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	test_accept(s_sock, &new_sock, NULL, NULL);

	/* poll() has to wait for the window to open, not for the client. */
	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLOUT;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLOUT, "No POLLOUT event (revents 0x%x)",
		      fds[0].revents);

	test_work_wait(&test_data.work);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_deferred_handshake_poll_small_window_no_data)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 c_saddr;
	struct connect_data test_data;
	struct zsock_pollfd fds[1];
	uint32_t timestamp;
	int rcvbuf = 32;
	int ret;

	test_prepare_deferred_handshake_server(&s_saddr);

	/* The server's last handshake step stops on WANT_WRITE, see above, and
	 * the client sends no data once the handshake has completed.
	 */
	prepare_sock_tls_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, c_sock);
	zassert_ok(zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &rcvbuf,
				    sizeof(rcvbuf)),
		   "setsockopt() failed (%d)", errno);

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = (struct net_sockaddr *)&s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	test_accept(s_sock, &new_sock, NULL, NULL);

	/* poll() completes the handshake and then sleeps until its timeout,
	 * it must not keep waking up on the writable socket.
	 */
	timestamp = k_uptime_get_32();
	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 150);
	zassert_equal(ret, 0, "poll() should've timed out (revents 0x%x)", fds[0].revents);
	zassert_true(k_uptime_get_32() - timestamp >= 150, "poll() returned too early");

	test_work_wait(&test_data.work);

	fds[0].events = ZSOCK_POLLOUT;
	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLOUT, "No POLLOUT event (revents 0x%x)",
		      fds[0].revents);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_deferred_handshake_silent_client)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 c_saddr;
	struct connect_data test_data;
	struct zsock_pollfd fds[2];
	uint32_t timestamp;
	uint8_t rx_buf;
	int ret;

	test_prepare_deferred_handshake_server(&s_saddr);

	/* A client that connects at TCP level and sends nothing. */
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock_2, &c_saddr);
	test_connect(c_sock_2, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_accept(s_sock, &new_sock, NULL, NULL);

	timestamp = k_uptime_get_32();

	test_start_deferred_handshake_client(&test_data, &s_saddr);
	test_accept(s_sock, &new_sock_2, NULL, NULL);

	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLIN;
	fds[1].fd = new_sock_2;
	fds[1].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 2, 1000);
	zassert_equal(ret, 1, "poll() should've report one event");
	zassert_equal(fds[0].revents, 0, "Unexpected event on the silent client");
	zassert_equal(fds[1].revents, ZSOCK_POLLIN, "No POLLIN event");
	zassert_true(k_uptime_get_32() - timestamp < CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT,
		     "The silent client delayed the second one");

	ret = zsock_recv(new_sock_2, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, 1, "zsock_recv() failed");

	test_work_wait(&test_data.work);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_deferred_handshake_invalid_handshake_data)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 c_saddr;
	net_socklen_t optlen = sizeof(int);
	struct zsock_pollfd fds[1];
	uint8_t rx_buf;
	int optval;
	int ret;

	test_prepare_deferred_handshake_server(&s_saddr);

	/* Connect at TCP level and send some unexpected data. */
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_send(c_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL), 0);

	/* accept() succeeds, the failure is reported on the new socket. */
	test_accept(s_sock, &new_sock, NULL, NULL);

	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_true(fds[0].revents & ZSOCK_POLLERR, "No POLLERR event");

	zassert_ok(zsock_getsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &optval, &optlen));
	zassert_equal(optval, ECONNABORTED, "Unexpected error %d", optval);

	ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "zsock_recv() did not report error");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_deferred_handshake_recv_block)
{
	struct net_sockaddr_in6 s_saddr;
	struct connect_data test_data;
	uint8_t rx_buf;
	int ret;

	test_prepare_deferred_handshake_server(&s_saddr);
	test_start_deferred_handshake_client(&test_data, &s_saddr);

	test_accept(s_sock, &new_sock, NULL, NULL);

	/* A blocking recv() completes the handshake, then returns the data. */
	ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, 1, "zsock_recv() failed");

	test_work_wait(&test_data.work);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

static int deferred_recv_ret;
static int deferred_recv_errno;

static void deferred_recv_work_handler(struct k_work *work)
{
	uint8_t rx_buf;

	ARG_UNUSED(work);

	deferred_recv_ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), 0);
	deferred_recv_errno = errno;
}

ZTEST(net_socket_tls, test_deferred_handshake_recv_block_unlocked)
{
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_in6 c_saddr;
	struct k_work_delayable recv_work;
	struct zsock_pollfd fds[1];
	uint32_t timestamp;
	int ret;

	test_prepare_deferred_handshake_server(&s_saddr);

	/* A client that connects at TCP level and sends nothing. */
	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_accept(s_sock, &new_sock, NULL, NULL);

	/* A blocking recv() waits for the handshake in another thread. */
	k_work_init_delayable(&recv_work, deferred_recv_work_handler);
	test_work_reschedule(&recv_work, K_NO_WAIT);
	k_msleep(20);

	/* poll() on the same socket does not wait for that recv() to return. */
	timestamp = k_uptime_get_32();
	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 10);
	zassert_equal(ret, 0, "poll() should've timed out");
	zassert_true(k_uptime_get_32() - timestamp < CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT / 2,
		     "poll() waited for the blocked recv()");

	/* The recv() gives up at the handshake deadline. */
	test_work_wait(&recv_work);
	zassert_equal(deferred_recv_ret, -1, "zsock_recv() should've failed");
	zassert_equal(deferred_recv_errno, ETIMEDOUT, "Unexpected errno value: %d",
		      deferred_recv_errno);

	test_sockets_close();
	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_recv_non_block)
{
	int ret;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };

	test_prepare_tls_connection(NET_AF_INET6);

	/* Verify ZSOCK_MSG_DONTWAIT flag first */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	/* Verify zsock_fcntl() and ZVFS_O_NONBLOCK */
	test_fcntl(new_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	/* Let the data got through. */
	k_sleep(K_MSEC(10));

	/* Should get data now */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	/* And EAGAIN on consecutive read */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_recv_block)
{
	int ret;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };
	struct send_data test_data = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};

	test_prepare_tls_connection(NET_AF_INET6);

	test_data.sock = c_sock;
	test_data.peer_sock = &new_sock;
	k_work_init_delayable(&test_data.tx_work, send_work_handler);
	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	/* recv() shall block until send work sends the data. */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_recv_eof_on_close)
{
	test_prepare_tls_connection(NET_AF_INET6);

	test_close(c_sock);
	c_sock = -1;

	/* Verify recv() reports EOF */
	test_eof(new_sock);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

#define TLS_RECORD_OVERHEAD 81

ZTEST(net_socket_tls, test_send_non_block)
{
	int ret;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };
	int buf_optval = TLS_RECORD_OVERHEAD + sizeof(TEST_STR_SMALL) - 1;

	test_prepare_tls_connection(NET_AF_INET6);

	/* Simulate window full scenario with SO_RCVBUF option. */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &buf_optval,
			       sizeof(buf_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	/* Fill out the window */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	/* Wait for ACK (empty window, min. 100 ms due to silly window
	 * protection).
	 */
	k_sleep(K_MSEC(150));

	/* Verify ZSOCK_MSG_DONTWAIT flag first */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL),
			 ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	/* Verify zsock_fcntl() and ZVFS_O_NONBLOCK */
	test_fcntl(c_sock, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	/* Wait for the window to update. */
	k_sleep(K_MSEC(10));

	/* Should succeed now. */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	/* Flush the data */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	/* And make sure there's no more data left. */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* Data of the send that stops with a held record in the held record tests. */
#define HELD_TEST_STR "BBBB"

/* Fill the window of the peer, then make a TLS send of data stop on a full
 * window: mbed TLS then holds the record of data. On return the peer has
 * TEST_STR_SMALL unread. With send_timeout, the send that stops is a blocking
 * send that ends on SO_SNDTIMEO, else a send with MSG_DONTWAIT.
 */
static void held_record_prepare_data(bool send_timeout, const char *data)
{
	int buf_optval = TLS_RECORD_OVERHEAD + sizeof(TEST_STR_SMALL) - 1;
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 100000,
	};
	int flags = ZSOCK_MSG_DONTWAIT;
	int ret;

	test_prepare_tls_connection(NET_AF_INET6);

	/* Room for one record of TEST_STR_SMALL only. */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &buf_optval,
			       sizeof(buf_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	/* Wait for the ACK with the empty window (min. 100 ms due to silly
	 * window protection).
	 */
	k_sleep(K_MSEC(150));

	if (send_timeout) {
		ret = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &timeo_optval,
				       sizeof(timeo_optval));
		zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);
		flags = 0;
	}

	ret = zsock_send(c_sock, data, strlen(data), flags);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
}

/* As held_record_prepare_data(), with the record of HELD_TEST_STR. */
static void held_record_prepare(bool send_timeout)
{
	held_record_prepare_data(send_timeout, HELD_TEST_STR);
}

/* The peer must get exactly the expected record now. The timeout, far above
 * the normal time, makes a missing record fail the test instead of blocking
 * it.
 */
static void held_record_expect_rx(const char *expected)
{
	struct timeval timeo_optval = {
		.tv_sec = 3,
		.tv_usec = 0,
	};
	uint8_t rx_buf[16] = {0};
	ssize_t ret;

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, strlen(expected), "zsock_recv() gave %zd bytes, expected %zu", ret,
		      strlen(expected));
	zassert_mem_equal(rx_buf, expected, ret, "Invalid data received");
}

/* The peer must have no more data. */
static void held_record_expect_no_rx(void)
{
	uint8_t rx_buf[16];
	ssize_t ret;

	k_sleep(K_MSEC(100));

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "the peer got %zd more bytes", ret);
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
}

/* Close the sender while the window of the peer is open. close() flushes a
 * record that mbed TLS still holds, so the peer must get no data here: this
 * shows that the held record was dropped.
 */
static void held_record_close_expect_no_rx(void)
{
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 500000,
	};
	uint8_t rx_buf[16];
	ssize_t ret;

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	test_close(c_sock);
	c_sock = -1;

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_true(ret <= 0, "the peer got %zd bytes after the close", ret);
}

/* A retry with the held data and more data after it reports only the held
 * data as sent. The rest goes in the next call.
 */
ZTEST(net_socket_tls, test_send_held_record_longer_retry)
{
	ssize_t ret;

	held_record_prepare(false);

	held_record_expect_rx(TEST_STR_SMALL);

	/* Wait for the window to update. */
	k_sleep(K_MSEC(10));

	ret = zsock_send(c_sock, HELD_TEST_STR "DDDD", 8, ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, strlen(HELD_TEST_STR),
		      "zsock_send() reported %zd bytes, only the held record went out", ret);

	held_record_expect_rx(HELD_TEST_STR);
	k_sleep(K_MSEC(10));

	ret = zsock_send(c_sock, "DDDD", 4, ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, 4, "zsock_send() failed (%zd, errno %d)", ret, errno);

	held_record_expect_rx("DDDD");
	held_record_expect_no_rx();

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* A zero-length send that stops on a full window leaves an empty record in
 * mbed TLS. The next send flushes that record first and then sends its own
 * data, so the data is not reported as sent without going out.
 */
ZTEST(net_socket_tls, test_send_empty_record_pending)
{
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 300000,
	};
	uint8_t rx_buf[16];
	ssize_t ret;

	held_record_prepare_data(false, "");

	held_record_expect_rx(TEST_STR_SMALL);

	/* Wait for the window to update. */
	k_sleep(K_MSEC(10));

	/* The empty record goes out and fills the window again, so mbed TLS
	 * now holds the record of HELD_TEST_STR.
	 */
	ret = zsock_send(c_sock, HELD_TEST_STR, strlen(HELD_TEST_STR), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	/* The peer reads the empty record, which gives no data, so the receive
	 * ends on its timeout.
	 */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "the peer got %zd bytes of an empty record", ret);
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	/* Wait for the window to update (min. 100 ms due to silly window
	 * protection).
	 */
	k_sleep(K_MSEC(150));

	ret = zsock_send(c_sock, HELD_TEST_STR, strlen(HELD_TEST_STR), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, strlen(HELD_TEST_STR), "zsock_send() failed (%zd, errno %d)", ret,
		      errno);

	held_record_expect_rx(HELD_TEST_STR);
	held_record_expect_no_rx();

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* A retry with other data fails, the peer gets no plaintext of the held
 * record, and the socket cannot send any more.
 */
ZTEST(net_socket_tls, test_send_held_record_other_data)
{
	ssize_t ret;

	held_record_prepare(false);

	ret = zsock_send(c_sock, "CC", 2, ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_send() with other data should've failed");
	zassert_equal(errno, EINVAL, "Unexpected errno value: %d", errno);

	ret = zsock_send(c_sock, "CC", 2, ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_send() after the failed retry should've failed");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	/* The window opens, but neither the held record nor the other data
	 * goes out, also not at the close.
	 */
	held_record_expect_rx(TEST_STR_SMALL);
	held_record_expect_no_rx();
	held_record_close_expect_no_rx();

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* A retry with less data than the held record fails. */
ZTEST(net_socket_tls, test_send_held_record_shorter_retry)
{
	ssize_t ret;

	held_record_prepare(false);

	ret = zsock_send(c_sock, HELD_TEST_STR, 2, ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_send() with less data should've failed");
	zassert_equal(errno, EINVAL, "Unexpected errno value: %d", errno);

	ret = zsock_send(c_sock, HELD_TEST_STR, strlen(HELD_TEST_STR), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_send() after the failed retry should've failed");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	held_record_expect_rx(TEST_STR_SMALL);
	held_record_expect_no_rx();
	held_record_close_expect_no_rx();

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* A zero-length send while a record is held does not flush it, so the
 * caller's retry still sends the data one time.
 */
ZTEST(net_socket_tls, test_send_held_record_zero_length)
{
	ssize_t ret;

	held_record_prepare(false);

	held_record_expect_rx(TEST_STR_SMALL);
	k_sleep(K_MSEC(10));

	ret = zsock_send(c_sock, HELD_TEST_STR, 0, ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, 0, "zsock_send() of 0 bytes failed (%zd, errno %d)", ret, errno);

	ret = zsock_send(c_sock, HELD_TEST_STR, strlen(HELD_TEST_STR), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, strlen(HELD_TEST_STR), "zsock_send() failed (%zd, errno %d)", ret,
		      errno);

	held_record_expect_rx(HELD_TEST_STR);
	held_record_expect_no_rx();

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* A blocking send that ends on its send timeout holds the record as a
 * non-blocking send does, and a retry with the same data sends it one time.
 */
ZTEST(net_socket_tls, test_send_held_record_send_timeout)
{
	ssize_t ret;

	held_record_prepare(true);

	held_record_expect_rx(TEST_STR_SMALL);
	k_sleep(K_MSEC(10));

	ret = zsock_send(c_sock, HELD_TEST_STR, strlen(HELD_TEST_STR), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, strlen(HELD_TEST_STR), "zsock_send() failed (%zd, errno %d)", ret,
		      errno);

	held_record_expect_rx(HELD_TEST_STR);
	held_record_expect_no_rx();

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

struct recv_data {
	struct k_work_delayable work;
	int sock;
	int *peer_sock;
	const uint8_t *data;
	size_t datalen;
	bool failed;
};

static void recv_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct recv_data *test_data = CONTAINER_OF(dwork, struct recv_data, work);
	char rx_buf[30] = { 0 };
	size_t off = 0;
	int ret;

	while (off < test_data->datalen) {
		size_t recvlen = MIN(sizeof(rx_buf), test_data->datalen - off);

		ret = zsock_recv(test_data->sock, rx_buf, recvlen, 0);
		if (ret <= 0) {
			test_data->failed = true;
			printk("zsock_recv() failed (%d/%d)\n", ret, errno);
			close_and_invalidate(test_data->peer_sock);
			return;
		}

		if (memcmp(rx_buf, test_data->data + off, ret) != 0) {
			test_data->failed = true;
			printk("unexpected data at offset %zu\n", off);
			close_and_invalidate(test_data->peer_sock);
			return;
		}

		off += ret;
		if (off > test_data->datalen) {
			test_data->failed = true;
			printk("received more than expected\n");
			close_and_invalidate(test_data->peer_sock);
			return;
		}
	}
}

ZTEST(net_socket_tls, test_send_block)
{
	int ret;
	int buf_optval = TLS_RECORD_OVERHEAD + sizeof(TEST_STR_SMALL) - 1;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };
	struct recv_data test_data = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};

	test_prepare_tls_connection(NET_AF_INET6);

	/* Simulate window full scenario with SO_RCVBUF option. */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &buf_optval,
			       sizeof(buf_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	/* Fill out the window */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	/* Wait for ACK (empty window, min. 100 ms due to silly window
	 * protection).
	 */
	k_sleep(K_MSEC(150));

	test_data.sock = new_sock;
	test_data.peer_sock = &c_sock;
	k_work_init_delayable(&test_data.work, recv_work_handler);
	test_work_reschedule(&test_data.work, K_MSEC(10));

	/* Should block and succeed. */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	/* Flush the data */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	/* And make sure there's no more data left. */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	/* Check that the recv work received correct data */
	test_work_wait(&test_data.work);
	zassert_false(test_data.failed);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* Two buffers, a 4 byte header and a payload. After the prime, the peer window
 * has room for the record of the header only, so the write stops between the
 * buffers.
 */
#define PARTIAL_TEST_HDR_LEN     4
#define PARTIAL_TEST_PAYLOAD_LEN 1000
#define PARTIAL_TEST_RCVBUF      300

/* One buffer that is a little larger than the payload of two TLS records. Here
 * a record carries 1024 bytes at most: sockets_tls.c sets the maximum fragment
 * length from CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN (1500). After the prime, the
 * peer window has room for the first record only, so the write stops between
 * two records of the same buffer. The third record makes sure that the retry
 * also writes data after the record that mbed TLS holds.
 * The prime record stays in the peer until the first EAGAIN. With the cipher
 * suite of this test, an SO_RCVBUF from 1194 to 2302 bytes lets one record of
 * 1024 bytes in, but not two. 1700 is near the middle of this range.
 */
#define PARTIAL_TEST_CHUNKED_PAYLOAD_LEN 2100
#define PARTIAL_TEST_CHUNKED_RCVBUF      1700

#define PARTIAL_TEST_PAYLOAD_MAX MAX(PARTIAL_TEST_PAYLOAD_LEN, PARTIAL_TEST_CHUNKED_PAYLOAD_LEN)
#define PARTIAL_TEST_RCVBUF_OPEN 8192
#define PARTIAL_TEST_MAX_TRIES   20

static const char partial_test_prime[] = "PRIM";
static const char partial_test_hdr[] = "H001";
static uint8_t partial_test_payload[PARTIAL_TEST_PAYLOAD_MAX];
static uint8_t partial_test_expected[sizeof(partial_test_prime) - 1 + sizeof(partial_test_hdr) - 1 +
				     PARTIAL_TEST_PAYLOAD_MAX];
/* Room for the expected data and one more copy of it, enough to see duplicated
 * data. The drain stops when the buffer is full.
 */
static uint8_t partial_test_rx[2 * sizeof(partial_test_expected)];

/* Read all the data the socket has now, without blocking. */
static size_t partial_test_drain(int sock, size_t rx_len)
{
	ssize_t ret;

	while (rx_len < sizeof(partial_test_rx)) {
		ret = zsock_recv(sock, partial_test_rx + rx_len, sizeof(partial_test_rx) - rx_len,
				 ZSOCK_MSG_DONTWAIT);
		if (ret <= 0) {
			break;
		}

		rx_len += ret;
	}

	return rx_len;
}

/* Skip the bytes that sendmsg() reported as sent, as the callers in the tree
 * do (websocket sendmsg_all(), mqtt_client_tls_write_msg()).
 */
static void partial_test_skip_sent(struct net_msghdr *msg, size_t sent)
{
	for (int i = 0; i < msg->msg_iovlen && sent > 0; i++) {
		size_t len = MIN(sent, msg->msg_iov[i].iov_len);

		msg->msg_iov[i].iov_base = (uint8_t *)msg->msg_iov[i].iov_base + len;
		msg->msg_iov[i].iov_len -= len;
		sent -= len;
	}
}

/* A sender that writes a message with MSG_DONTWAIT into a peer window that
 * has room for the first part of it only, then retries like the websocket
 * sendmsg_all(): the same message after -1/EAGAIN, the rest of it after a
 * positive return. The peer must get each byte exactly once, and a call that
 * returned -1/EAGAIN must not have sent anything.
 *
 * The first buffer has hdr_len bytes of partial_test_hdr (0 for an empty
 * buffer), the second one payload_len bytes. rcvbuf is the SO_RCVBUF of the
 * peer until the first EAGAIN.
 */
static void test_sendmsg_non_block_partial(int tx_sock, int rx_sock, const char *name,
					   size_t hdr_len, size_t payload_len, int rcvbuf)
{
	const size_t prime_len = sizeof(partial_test_prime) - 1;
	const size_t msg_len = hdr_len + payload_len;
	const size_t expected_len = prime_len + msg_len;
	struct net_iovec iov[2] = {
		{.iov_base = (void *)partial_test_hdr, .iov_len = hdr_len},
		{.iov_base = partial_test_payload, .iov_len = payload_len},
	};
	struct net_msghdr msg = {.msg_iov = iov, .msg_iovlen = ARRAY_SIZE(iov)};
	int optval = rcvbuf;
	size_t msg_sent = 0;
	size_t rx_len = 0;
	size_t rx_after_eagain = 0;
	size_t sent_before_eagain = 0;
	size_t first_diff;
	size_t extra_copies = 0;
	bool eagain_seen = false;
	int tries = 0;
	ssize_t ret;

	zassert_true(hdr_len <= sizeof(partial_test_hdr) - 1, "header too long");
	zassert_true(payload_len > 0 && payload_len <= sizeof(partial_test_payload),
		     "invalid payload length");

	/* The pattern repeats every 251 bytes. This period does not divide the
	 * record payload of 1024 bytes, so a record that is sent two times
	 * does not look like the correct data.
	 */
	for (size_t i = 0; i < payload_len; i++) {
		partial_test_payload[i] = (uint8_t)((i % 251U) * 7U + 3U);
	}

	memcpy(partial_test_expected, partial_test_prime, prime_len);
	memcpy(partial_test_expected + prime_len, partial_test_hdr, hdr_len);
	memcpy(partial_test_expected + prime_len + hdr_len, partial_test_payload, payload_len);

	ret = zsock_setsockopt(rx_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &optval, sizeof(optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	/* The sender learns the small window from the ACK of this data. */
	ret = zsock_send(tx_sock, partial_test_prime, prime_len, 0);
	zassert_equal(ret, prime_len, "zsock_send() failed (%d)", errno);
	k_sleep(K_MSEC(150));

	while (msg_sent < msg_len && tries < PARTIAL_TEST_MAX_TRIES) {
		ret = zsock_sendmsg(tx_sock, &msg, ZSOCK_MSG_DONTWAIT);
		printk("%s: sendmsg() try %d: %zd (errno %d)\n", name, tries, ret,
		       ret < 0 ? errno : 0);
		tries++;

		if (ret < 0) {
			struct zsock_pollfd pfd = {.fd = tx_sock, .events = ZSOCK_POLLOUT};

			zassert_equal(errno, EAGAIN, "zsock_sendmsg() failed (%d)", errno);

			k_sleep(K_MSEC(50));
			rx_len = partial_test_drain(rx_sock, rx_len);
			if (!eagain_seen) {
				/* Only the prime and the bytes reported as sent
				 * may be there.
				 */
				rx_after_eagain = rx_len;
				sent_before_eagain = msg_sent;
				eagain_seen = true;

				/* Open the window so that the retries can finish. */
				optval = PARTIAL_TEST_RCVBUF_OPEN;
				ret = zsock_setsockopt(rx_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF,
						       &optval, sizeof(optval));
				zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);
			}

			(void)zsock_poll(&pfd, 1, 200);
			continue;
		}

		msg_sent += ret;
		partial_test_skip_sent(&msg, ret);
	}

	zassert_equal(msg_sent, msg_len, "sender did not finish (%zu of %zu bytes)", msg_sent,
		      msg_len);

	/* Let everything that the sender put on the wire arrive. */
	for (int i = 0; i < 5; i++) {
		k_sleep(K_MSEC(100));
		rx_len = partial_test_drain(rx_sock, rx_len);
	}

	for (first_diff = 0; first_diff < MIN(rx_len, expected_len); first_diff++) {
		if (partial_test_rx[first_diff] != partial_test_expected[first_diff]) {
			break;
		}
	}

	/* Count the copies of the payload after the expected data. */
	for (size_t off = expected_len; off + payload_len <= rx_len; off += payload_len) {
		if (memcmp(partial_test_rx + off, partial_test_payload, payload_len) != 0) {
			break;
		}

		extra_copies++;
	}

	printk("%s: at the first EAGAIN the peer had %zu bytes (prime %zu + %zu reported "
	       "as sent), sender reported %zu of %zu message bytes, peer got %zu bytes "
	       "in total (expected %zu), first difference at %zu, extra payload copies %zu\n",
	       name, rx_after_eagain, prime_len, sent_before_eagain, msg_sent, msg_len, rx_len,
	       expected_len, first_diff, extra_copies);

	zassert_true(eagain_seen, "the window was never full, the test proves nothing");
	zassert_equal(rx_after_eagain, prime_len + sent_before_eagain,
		      "sendmsg() returned -1/EAGAIN, but the peer got %zu unreported bytes",
		      rx_after_eagain - prime_len - sent_before_eagain);
	zassert_equal(rx_len, expected_len, "peer got %zu bytes, expected %zu", rx_len,
		      expected_len);
	zassert_mem_equal(partial_test_rx, partial_test_expected, expected_len,
			  "invalid data received");

	/* The data is correct. Also make sure that the first call stopped part
	 * way, else the case did not test a partial count.
	 */
	zassert_true(sent_before_eagain > 0 && sent_before_eagain < msg_len,
		     "no partial count before the first EAGAIN, the test proves nothing");
}

ZTEST(net_socket_tls, test_sendmsg_non_block_partial_tls)
{
	test_prepare_tls_connection(NET_AF_INET6);

	test_sendmsg_non_block_partial(c_sock, new_sock, "tls", PARTIAL_TEST_HDR_LEN,
				       PARTIAL_TEST_PAYLOAD_LEN, PARTIAL_TEST_RCVBUF);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* One buffer, and the write stops between two TLS records of it. */
ZTEST(net_socket_tls, test_sendmsg_non_block_partial_tls_chunked)
{
	test_prepare_tls_connection(NET_AF_INET6);

	test_sendmsg_non_block_partial(c_sock, new_sock, "tls chunked", 0,
				       PARTIAL_TEST_CHUNKED_PAYLOAD_LEN,
				       PARTIAL_TEST_CHUNKED_RCVBUF);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* Control: the same sender on plain TCP. */
ZTEST(net_socket_tls, test_sendmsg_non_block_partial_tcp)
{
	struct net_sockaddr_in6 c_saddr;
	struct net_sockaddr_in6 s_saddr;
	struct net_sockaddr_storage addr = { 0 };
	net_socklen_t addrlen = sizeof(addr);

	prepare_sock_tcp_v6(MY_IPV6_ADDR, ANY_PORT, &c_sock, &c_saddr);
	prepare_sock_tcp_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock, &s_saddr);

	test_bind(s_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_listen(s_sock);
	test_connect(c_sock, (struct net_sockaddr *)&s_saddr, sizeof(s_saddr));
	test_accept(s_sock, &new_sock, net_sad(&addr), &addrlen);

	test_sendmsg_non_block_partial(c_sock, new_sock, "tcp", PARTIAL_TEST_HDR_LEN,
				       PARTIAL_TEST_PAYLOAD_LEN, PARTIAL_TEST_RCVBUF);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* A sendmsg() of three buffers stops in the TLS record of the second buffer.
 * The caller then merges the two unsent buffers into one and retries with
 * send(). The retry starts with the held data, so it is accepted, and it
 * reports only the held data (the second buffer) as sent.
 */
ZTEST(net_socket_tls, test_send_held_record_merged_buffers)
{
	const size_t prime_len = sizeof(partial_test_prime) - 1;
	const size_t hdr_len = sizeof(partial_test_hdr) - 1;
	const size_t payload_len = PARTIAL_TEST_PAYLOAD_LEN;
	const size_t part_len = payload_len / 2;
	const size_t expected_len = prime_len + hdr_len + payload_len;
	struct net_iovec iov[3] = {
		{.iov_base = (void *)partial_test_hdr, .iov_len = hdr_len},
		{.iov_base = partial_test_payload, .iov_len = part_len},
		{.iov_base = partial_test_payload + part_len, .iov_len = part_len},
	};
	struct net_msghdr msg = {.msg_iov = iov, .msg_iovlen = ARRAY_SIZE(iov)};
	int optval = PARTIAL_TEST_RCVBUF;
	size_t first_count = 0;
	size_t sent = 0;
	size_t rx_len = 0;
	bool window_open = false;
	int tries = 0;
	ssize_t ret;

	for (size_t i = 0; i < payload_len; i++) {
		partial_test_payload[i] = (uint8_t)((i % 251U) * 7U + 3U);
	}

	memcpy(partial_test_expected, partial_test_prime, prime_len);
	memcpy(partial_test_expected + prime_len, partial_test_hdr, hdr_len);
	memcpy(partial_test_expected + prime_len + hdr_len, partial_test_payload, payload_len);

	test_prepare_tls_connection(NET_AF_INET6);

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &optval,
			       sizeof(optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	/* The sender learns the small window from the ACK of this data. */
	ret = zsock_send(c_sock, partial_test_prime, prime_len, 0);
	zassert_equal(ret, prime_len, "zsock_send() failed (%d)", errno);
	k_sleep(K_MSEC(150));

	/* The record of the first buffer fits in the window, the record of
	 * the second one does not.
	 */
	ret = zsock_sendmsg(c_sock, &msg, ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, hdr_len, "zsock_sendmsg() gave %zd (errno %d), expected %zu", ret,
		      ret < 0 ? errno : 0, hdr_len);

	/* The second and third buffers are next to each other in memory, so
	 * the merged buffer is the whole payload.
	 */
	while (sent < payload_len && tries < PARTIAL_TEST_MAX_TRIES) {
		ret = zsock_send(c_sock, partial_test_payload + sent, payload_len - sent,
				 ZSOCK_MSG_DONTWAIT);
		tries++;

		if (ret < 0) {
			struct zsock_pollfd pfd = {.fd = c_sock, .events = ZSOCK_POLLOUT};

			zassert_equal(errno, EAGAIN, "zsock_send() failed (%d)", errno);

			k_sleep(K_MSEC(50));
			rx_len = partial_test_drain(new_sock, rx_len);
			if (!window_open) {
				optval = PARTIAL_TEST_RCVBUF_OPEN;
				ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF,
						       &optval, sizeof(optval));
				zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);
				window_open = true;
			}

			(void)zsock_poll(&pfd, 1, 200);
			continue;
		}

		if (first_count == 0) {
			first_count = ret;
		}

		sent += ret;
	}

	zassert_equal(sent, payload_len, "sender did not finish (%zu of %zu bytes)", sent,
		      payload_len);

	for (int i = 0; i < 5; i++) {
		k_sleep(K_MSEC(100));
		rx_len = partial_test_drain(new_sock, rx_len);
	}

	zassert_equal(first_count, part_len,
		      "the merged retry reported %zu bytes, only the held record went out",
		      first_count);
	zassert_equal(rx_len, expected_len, "peer got %zu bytes, expected %zu", rx_len,
		      expected_len);
	zassert_mem_equal(partial_test_rx, partial_test_expected, expected_len,
			  "invalid data received");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_send_on_close)
{
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1] = { 0 };
	int ret;

	test_prepare_tls_connection(NET_AF_INET6);

	test_close(new_sock);
	new_sock = -1;

	/* Small delay for packets to propagate. */
	k_msleep(10);

	/* Verify send() reports the error of the underlying socket after connection is closed. */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, ENOTCONN, "Unexpected errno value: %d", errno);

	/* recv() on closed connection marked error on a socket. */
	ret = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	test_sockets_close();

	/* And in reverse order */

	test_prepare_tls_connection(NET_AF_INET6);

	test_close(new_sock);
	new_sock = -1;

	/* Small delay for packets to propagate. */
	k_msleep(10);

	/* Graceful connection close should be reported first. */
	ret = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, 0, "zsock_recv() should've reported connection close");

	/* And consecutive send() should fail. */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_so_rcvtimeo)
{
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	uint32_t start_time, time_diff;
	struct timeval optval = {
		.tv_sec = 0,
		.tv_usec = 500000,
	};
	struct send_data test_data = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};
	int ret;

	test_prepare_tls_connection(NET_AF_INET6);

	ret = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			       sizeof(optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	start_time = k_uptime_get_32();
	ret = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 500, "Expected timeout after 500ms but "
		     "was %dms", time_diff);

	test_data.sock = c_sock;
	test_data.peer_sock = &new_sock;
	k_work_init_delayable(&test_data.tx_work, send_work_handler);
	test_work_reschedule(&test_data.tx_work, K_MSEC(10));

	/* recv() shall return as soon as it gets data, regardless of timeout. */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_so_sndtimeo)
{
	int buf_optval = TLS_RECORD_OVERHEAD + sizeof(TEST_STR_SMALL) - 1;
	uint32_t start_time, time_diff;
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = 500000,
	};
	struct recv_data test_data = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};
	int ret;

	test_prepare_tls_connection(NET_AF_INET6);

	ret = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	/* Simulate window full scenario with SO_RCVBUF option. */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &buf_optval,
			       sizeof(buf_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	ret = zsock_send(c_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_send() failed");

	/* Wait for ACK (empty window). */
	k_msleep(150);

	/* Client should not be able to send now and time out after SO_SNDTIMEO */
	start_time = k_uptime_get_32();
	ret = zsock_send(c_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0);
	time_diff = k_uptime_get_32() - start_time;

	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);
	zassert_true(time_diff >= 500, "Expected timeout after 500ms but "
			"was %dms", time_diff);

	test_data.sock = new_sock;
	test_data.peer_sock = &c_sock;
	k_work_init_delayable(&test_data.work, recv_work_handler);
	test_work_reschedule(&test_data.work, K_MSEC(10));

	/* Should block and succeed. */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	/* Check that the recv work received correct data */
	test_work_wait(&test_data.work);
	zassert_false(test_data.failed);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* A blocking sendmsg() of several TLS records to a peer that reads slowly. The
 * peer window has room for one record, and the peer reads all its data every
 * SLOW_PEER_READ_INTERVAL_MS, which is shorter than the send timeout. So the
 * sender can write one more record each time. SO_SNDTIMEO must limit the whole
 * call, as on a TCP socket: when the time ends, the call returns the count of
 * the records sent. With a new timeout for each record, the call waits for all
 * of them: about 930 ms on native_sim. The partial count shows the old
 * behavior. The time check only shows that the call ends near the send
 * timeout, with a margin for platforms that run in real time, such as
 * qemu_x86.
 */
#define SLOW_PEER_SNDTIMEO_MS      500
#define SLOW_PEER_READ_INTERVAL_MS 300
#define SLOW_PEER_MAX_CALL_MS      (SLOW_PEER_SNDTIMEO_MS + 2 * SLOW_PEER_READ_INTERVAL_MS)
/* One buffer per record: a record carries 1024 bytes at most here (see
 * PARTIAL_TEST_CHUNKED_PAYLOAD_LEN).
 */
#define SLOW_PEER_RECORD_LEN       1024
#define SLOW_PEER_RECORDS          6
/* Room for one record of 1024 bytes, but not two (see
 * PARTIAL_TEST_CHUNKED_RCVBUF).
 */
#define SLOW_PEER_RCVBUF           1700
#define SLOW_PEER_MAX_TRIES        20
#define SLOW_PEER_MAX_WAITS        10

struct slow_peer {
	struct k_work_delayable work;
	int sock;
	atomic_t rx_len;
};

static struct slow_peer slow_peer_state;
static uint8_t slow_peer_payload[SLOW_PEER_RECORDS * SLOW_PEER_RECORD_LEN];
/* Room for one more record, to see duplicated data */
static uint8_t slow_peer_rx[sizeof(partial_test_prime) - 1 + sizeof(slow_peer_payload) +
			    SLOW_PEER_RECORD_LEN];

/* Read all the data that the socket has now, then read again later. Stop when
 * the socket is closed, so that a failed test does not read from the sockets of
 * a later test.
 */
static void slow_peer_read(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct slow_peer *peer = CONTAINER_OF(dwork, struct slow_peer, work);
	size_t rx_len = (size_t)atomic_get(&peer->rx_len);
	bool closed = false;
	ssize_t ret;

	while (rx_len < sizeof(slow_peer_rx)) {
		ret = zsock_recv(peer->sock, slow_peer_rx + rx_len, sizeof(slow_peer_rx) - rx_len,
				 ZSOCK_MSG_DONTWAIT);
		if (ret > 0) {
			rx_len += ret;
			continue;
		}

		closed = !((ret < 0) && (errno == EAGAIN));
		break;
	}

	atomic_set(&peer->rx_len, rx_len);

	if (!closed) {
		test_work_reschedule(dwork, K_MSEC(SLOW_PEER_READ_INTERVAL_MS));
	}
}

ZTEST(net_socket_tls, test_sendmsg_sndtimeo_whole_call)
{
	const size_t prime_len = sizeof(partial_test_prime) - 1;
	const size_t expected_len = prime_len + sizeof(slow_peer_payload);
	struct timeval timeo_optval = {
		.tv_sec = 0,
		.tv_usec = SLOW_PEER_SNDTIMEO_MS * USEC_PER_MSEC,
	};
	struct net_iovec iov[SLOW_PEER_RECORDS];
	struct net_msghdr msg = {.msg_iov = iov, .msg_iovlen = ARRAY_SIZE(iov)};
	int optval = SLOW_PEER_RCVBUF;
	uint32_t start_time, time_diff;
	size_t rx_len;
	ssize_t first_ret;
	int first_errno;
	size_t sent;
	int tries = 0;
	ssize_t ret;

	for (size_t i = 0; i < sizeof(slow_peer_payload); i++) {
		slow_peer_payload[i] = (uint8_t)((i % 251U) * 7U + 3U);
	}

	for (int i = 0; i < SLOW_PEER_RECORDS; i++) {
		iov[i].iov_base = slow_peer_payload + i * SLOW_PEER_RECORD_LEN;
		iov[i].iov_len = SLOW_PEER_RECORD_LEN;
	}

	test_prepare_tls_connection(NET_AF_INET6);

	ret = zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &timeo_optval,
			       sizeof(timeo_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &optval,
			       sizeof(optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	/* The sender learns the small window from the ACK of this data. */
	ret = zsock_send(c_sock, partial_test_prime, prime_len, 0);
	zassert_equal(ret, prime_len, "zsock_send() failed (%d)", errno);
	k_sleep(K_MSEC(150));

	slow_peer_state.sock = new_sock;
	atomic_set(&slow_peer_state.rx_len, 0);
	k_work_init_delayable(&slow_peer_state.work, slow_peer_read);
	test_work_reschedule(&slow_peer_state.work, K_MSEC(SLOW_PEER_READ_INTERVAL_MS));

	start_time = k_uptime_get_32();
	first_ret = zsock_sendmsg(c_sock, &msg, 0);
	first_errno = errno;
	time_diff = k_uptime_get_32() - start_time;

	/* Send the rest, as the callers in the tree do. */
	sent = (first_ret > 0) ? first_ret : 0;
	partial_test_skip_sent(&msg, sent);

	while (sent < sizeof(slow_peer_payload) && tries < SLOW_PEER_MAX_TRIES) {
		ret = zsock_sendmsg(c_sock, &msg, 0);
		tries++;

		if (ret < 0) {
			if (errno != EAGAIN) {
				break;
			}

			continue;
		}

		sent += ret;
		partial_test_skip_sent(&msg, ret);
	}

	/* Let the peer read the last records, and once more to see any data after
	 * them. Stop it before the checks, so that it does not stay active after a
	 * failed check.
	 */
	for (int i = 0; i < SLOW_PEER_MAX_WAITS; i++) {
		if ((size_t)atomic_get(&slow_peer_state.rx_len) >= expected_len) {
			break;
		}

		k_sleep(K_MSEC(SLOW_PEER_READ_INTERVAL_MS));
	}

	k_sleep(K_MSEC(SLOW_PEER_READ_INTERVAL_MS));
	test_work_wait(&slow_peer_state.work);
	rx_len = (size_t)atomic_get(&slow_peer_state.rx_len);

	printk("first sendmsg() returned %zd after %u ms\n", first_ret, time_diff);
	zassert_true(first_ret > 0 && (size_t)first_ret < sizeof(slow_peer_payload),
		     "expected a partial count, got %zd (errno %d)", first_ret, first_errno);
	zassert_true(time_diff >= SLOW_PEER_SNDTIMEO_MS,
		     "sendmsg() returned after %u ms, before the send timeout", time_diff);
	zassert_true(time_diff < SLOW_PEER_MAX_CALL_MS,
		     "sendmsg() took %u ms, the send timeout did not limit the whole call",
		     time_diff);
	zassert_equal(sent, sizeof(slow_peer_payload),
		      "sender did not finish (%zu of %zu bytes, errno %d)", sent,
		      sizeof(slow_peer_payload), errno);
	zassert_equal(rx_len, expected_len, "peer got %zu bytes, expected %zu", rx_len,
		      expected_len);
	zassert_mem_equal(slow_peer_rx, partial_test_prime, prime_len, "invalid data received");
	zassert_mem_equal(slow_peer_rx + prime_len, slow_peer_payload, sizeof(slow_peer_payload),
			  "invalid data received");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_shutdown_rd_synchronous)
{
	test_prepare_tls_connection(NET_AF_INET6);

	/* Shutdown reception */
	test_shutdown(c_sock, ZSOCK_SHUT_RD);

	/* EOF should be notified by recv() */
	test_eof(c_sock);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

struct shutdown_data {
	struct k_work_delayable work;
	int sock;
	int how;
};

static void shutdown_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct shutdown_data *data = CONTAINER_OF(dwork, struct shutdown_data,
						  work);

	zsock_shutdown(data->sock, data->how);
}

ZTEST(net_socket_tls, test_shutdown_rd_while_recv)
{
	struct shutdown_data test_data = {
		.how = ZSOCK_SHUT_RD,
	};

	test_prepare_tls_connection(NET_AF_INET6);

	/* Schedule reception shutdown from workqueue */
	k_work_init_delayable(&test_data.work, shutdown_work);
	test_data.sock = c_sock;
	test_work_reschedule(&test_data.work, K_MSEC(10));

	/* EOF should be notified by recv() */
	test_eof(c_sock);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_send_while_recv)
{
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	struct send_data test_data_c = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};
	struct send_data test_data_s = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};
	int ret;

	test_prepare_tls_connection(NET_AF_INET6);

	test_data_c.sock = c_sock;
	test_data_c.peer_sock = &new_sock;
	k_work_init_delayable(&test_data_c.tx_work, send_work_handler);
	test_work_reschedule(&test_data_c.tx_work, K_MSEC(10));

	test_data_s.sock = new_sock;
	test_data_s.peer_sock = &c_sock;
	k_work_init_delayable(&test_data_s.tx_work, send_work_handler);
	test_work_reschedule(&test_data_s.tx_work, K_MSEC(20));

	/* recv() shall block until the second work is executed. The second work
	 * will execute only if the first one won't block.
	 */
	ret = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	/* Check if the server sock got its data. */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_poll_tls_pollin)
{
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	int ret;
	struct zsock_pollfd fds[1];

	test_prepare_tls_connection(NET_AF_INET6);

	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLIN;

	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 0, "Unexpected poll() event");

	ret = zsock_send(c_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLIN, "No POLLIN event");

	/* Check that data is really available */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_poll_dtls_pollin)
{
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	struct send_data test_data = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};
	int ret;
	struct zsock_pollfd fds[1];

	test_prepare_dtls_connection(NET_AF_INET6);

	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;

	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 0, "Unexpected poll() event");

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	k_work_init_delayable(&test_data.tx_work, send_work_handler);
	test_work_reschedule(&test_data.tx_work, K_NO_WAIT);

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLIN, "No POLLIN event");

	/* Check that data is really available */
	ret = zsock_recv(s_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

/* A DTLS server whose underlying socket has no recvmsg() must still complete
 * the handshake and exchange data, reading the datagrams with recvfrom().
 */
static void test_dtls_server_without_recvmsg(net_sa_family_t family)
{
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	struct send_data test_data = {
		.data = TEST_STR_SMALL,
		.datalen = sizeof(TEST_STR_SMALL) - 1
	};
	struct zsock_pollfd fds[1];
	int ret;

	wrapped_udp_sockets = 0;

	prepare_dtls_connection(family, true);

	zassert_equal(wrapped_udp_sockets, 1, "Server socket was not created without recvmsg()");

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	k_work_init_delayable(&test_data.tx_work, send_work_handler);
	test_work_reschedule(&test_data.tx_work, K_NO_WAIT);

	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");
	zexpect_equal(fds[0].revents, ZSOCK_POLLIN, "No POLLIN event");

	ret = zsock_recv(s_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zexpect_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	test_work_wait(&test_data.tx_work);

	/* The reply goes out with sendto(), as no local address is known. */
	ret = zsock_send(s_sock, TEST_STR_SMALL, sizeof(TEST_STR_SMALL) - 1, 0);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_send() failed");

	fds[0].fd = c_sock;

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");

	ret = zsock_recv(c_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zexpect_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

ZTEST(net_socket_tls, test_v4_dtls_server_without_recvmsg)
{
	test_dtls_server_without_recvmsg(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_without_recvmsg)
{
	test_dtls_server_without_recvmsg(NET_AF_INET6);
}

static uint8_t coalesce_buf[512];
static size_t coalesce_len;

/* Collect the ciphertext of a record instead of sending it. */
static int coalesce_send(void *ctx, const unsigned char *buf, size_t len)
{
	ARG_UNUSED(ctx);

	if (len > sizeof(coalesce_buf) - coalesce_len) {
		return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
	}

	memcpy(coalesce_buf + coalesce_len, buf, len);
	coalesce_len += len;

	return (int)len;
}

/* A datagram can carry more than one DTLS record. Mbed TLS reads the whole
 * datagram in and processes one record at a time, so once the application
 * has consumed the first record, the socket has no readiness left to report
 * while Mbed TLS still holds the second one. poll() has to report that
 * record instead of waiting for a datagram which never comes.
 */
ZTEST(net_socket_tls, test_poll_dtls_second_record_in_datagram)
{
	static const uint8_t rec_a = 'A';
	static const uint8_t rec_b = 'B';
	mbedtls_ssl_context *ssl;
	mbedtls_ssl_send_t *orig_send;
	mbedtls_ssl_recv_t *orig_recv;
	struct zsock_pollfd fds[1];
	void *p_bio;
	uint8_t byte;
	int ret;

	test_prepare_dtls_connection(NET_AF_INET6);

	ssl = ztls_get_mbedtls_ssl_context(s_sock);
	zassert_not_null(ssl, "No Mbed TLS context for the server socket");

	orig_send = ssl->MBEDTLS_PRIVATE(f_send);
	orig_recv = ssl->MBEDTLS_PRIVATE(f_recv);
	p_bio = ssl->MBEDTLS_PRIVATE(p_bio);

	/* Hold both records back, so that they can be handed over in one
	 * datagram below.
	 */
	coalesce_len = 0;
	mbedtls_ssl_set_bio(ssl, p_bio, coalesce_send, orig_recv, NULL);

	ret = zsock_send(s_sock, &rec_a, sizeof(rec_a), 0);
	zassert_equal(ret, sizeof(rec_a), "Cannot write the first record");

	ret = zsock_send(s_sock, &rec_b, sizeof(rec_b), 0);
	zassert_equal(ret, sizeof(rec_b), "Cannot write the second record");

	mbedtls_ssl_set_bio(ssl, p_bio, orig_send, orig_recv, NULL);

	ret = orig_send(p_bio, coalesce_buf, coalesce_len);
	zassert_equal(ret, coalesce_len, "Cannot send the records");

	fds[0].fd = c_sock;
	fds[0].events = ZSOCK_POLLIN;

	ret = zsock_poll(fds, 1, 500);
	zassert_equal(ret, 1, "poll() did not report the datagram");

	ret = zsock_recv(c_sock, &byte, 1, 0);
	zassert_equal(ret, 1, "Cannot read the first record");
	zassert_equal(byte, rec_a, "Wrong first record");

	/* The datagram is gone from the socket at this point, the second
	 * record only exists inside Mbed TLS.
	 */
	ret = zsock_poll(fds, 1, 500);
	zassert_equal(ret, 1, "poll() did not report the second record");
	zassert_true(fds[0].revents & ZSOCK_POLLIN, "No POLLIN event");

	ret = zsock_recv(c_sock, &byte, 1, 0);
	zassert_equal(ret, 1, "Cannot read the second record");
	zassert_equal(byte, rec_b, "Wrong second record");

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

ZTEST(net_socket_tls, test_poll_tls_pollout)
{
	int buf_optval = TLS_RECORD_OVERHEAD + sizeof(TEST_STR_SMALL) - 1;
	uint8_t rx_buf[sizeof(TEST_STR_SMALL) - 1];
	int ret;
	struct zsock_pollfd fds[1];

	test_prepare_tls_connection(NET_AF_INET6);

	fds[0].fd = c_sock;
	fds[0].events = ZSOCK_POLLOUT;

	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLOUT, "No POLLOUT event");

	/* Simulate window full scenario with SO_RCVBUF option. */
	ret = zsock_setsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &buf_optval,
			       sizeof(buf_optval));
	zassert_equal(ret, 0, "zsock_setsockopt() failed (%d)", errno);

	/* Fill out the window */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, strlen(TEST_STR_SMALL), "zsock_send() failed");

	/* Wait for ACK (empty window, min. 100 ms due to silly window
	 * protection).
	 */
	k_sleep(K_MSEC(150));

	/* poll() shouldn't report POLLOUT now */
	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 0, "Unexpected poll() event");

	/* Consume the data, and check if the client sock is writeable again */
	ret = zsock_recv(new_sock, rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof(TEST_STR_SMALL) - 1, "zsock_recv() failed");
	zassert_mem_equal(rx_buf, TEST_STR_SMALL, ret, "Invalid data received");

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLOUT, "No POLLOUT event");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_poll_dtls_pollout)
{
	struct zsock_pollfd fds[1];
	int ret;

	test_prepare_dtls_connection(NET_AF_INET6);

	fds[0].fd = c_sock;
	fds[0].events = ZSOCK_POLLOUT;

	/* DTLS socket should always be writeable. */
	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLOUT, "No POLLOUT event");

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

ZTEST(net_socket_tls, test_poll_tls_pollhup)
{
	struct zsock_pollfd fds[1];
	uint8_t rx_buf;
	int ret;

	test_prepare_tls_connection(NET_AF_INET6);

	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLIN;

	test_close(c_sock);
	c_sock = -1;

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_true(fds[0].revents & ZSOCK_POLLIN, "No POLLIN event");
	zassert_true(fds[0].revents & ZSOCK_POLLHUP, "No POLLHUP event");

	/* Check that connection was indeed closed */
	ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, 0, "zsock_recv() did not report connection close");

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_poll_dtls_pollhup)
{
	struct zsock_pollfd fds[1];
	uint8_t rx_buf;
	int ret;

	test_prepare_dtls_connection(NET_AF_INET6);

	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;

	test_close(c_sock);
	c_sock = -1;

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLHUP, "No POLLHUP event");

	/* Check that connection was indeed closed */
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should report EAGAIN");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

ZTEST(net_socket_tls, test_poll_tls_pollerr)
{
	uint8_t rx_buf;
	int ret;
	struct zsock_pollfd fds[1];
	int optval;
	net_socklen_t optlen = sizeof(optval);
	mbedtls_ssl_context *ssl_ctx;

	test_prepare_tls_connection(NET_AF_INET6);

	fds[0].fd = new_sock;
	fds[0].events = ZSOCK_POLLIN;

	/* Get access to the underlying ssl context, and send alert. */
	ssl_ctx = ztls_get_mbedtls_ssl_context(c_sock);
	mbedtls_ssl_send_alert_message(ssl_ctx, MBEDTLS_SSL_ALERT_LEVEL_FATAL,
				       MBEDTLS_SSL_ALERT_MSG_INTERNAL_ERROR);

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_true(fds[0].revents & ZSOCK_POLLERR, "No POLLERR event");

	ret = zsock_getsockopt(new_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &optval, &optlen);
	zassert_equal(ret, 0, "zsock_getsockopt() failed (%d)", errno);
	zassert_equal(optval, ECONNABORTED, "zsock_getsockopt() got invalid error %d", optval);

	ret = zsock_recv(new_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() did not report error");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_poll_dtls_pollerr)
{
	uint8_t rx_buf;
	int ret;
	struct zsock_pollfd fds[1];
	int optval;
	net_socklen_t optlen = sizeof(optval);
	mbedtls_ssl_context *ssl_ctx;

	test_prepare_dtls_connection(NET_AF_INET6);

	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;

	/* Get access to the underlying ssl context, and send alert. */
	ssl_ctx = ztls_get_mbedtls_ssl_context(c_sock);
	mbedtls_ssl_send_alert_message(ssl_ctx, MBEDTLS_SSL_ALERT_LEVEL_FATAL,
				       MBEDTLS_SSL_ALERT_MSG_INTERNAL_ERROR);

	ret = zsock_poll(fds, 1, 100);
	zassert_equal(ret, 1, "poll() should've report event");
	zassert_true(fds[0].revents & ZSOCK_POLLERR, "No POLLERR event");

	ret = zsock_getsockopt(s_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &optval, &optlen);
	zassert_equal(ret, 0, "zsock_getsockopt() failed (%d)", errno);
	zassert_equal(optval, ECONNABORTED, "zsock_getsockopt() got invalid error %d", optval);

	/* DTLS server socket should recover and be ready to accept new session. */
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() did not report error");
	zassert_equal(errno, EAGAIN, "Unexpected errno value: %d", errno);

	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

#define BAD_CA_CERT_TAG 11
#define BAD_OWN_CERT_TAG 12
#define BAD_PRIV_KEY_TAG 13
#define BAD_NO_CRED_TAG 15

static void remove_bad_cred(void)
{
	(void)tls_credential_delete(BAD_CA_CERT_TAG, TLS_CREDENTIAL_CA_CERTIFICATE);
	(void)tls_credential_delete(BAD_OWN_CERT_TAG, TLS_CREDENTIAL_PUBLIC_CERTIFICATE);
	(void)tls_credential_delete(BAD_PRIV_KEY_TAG, TLS_CREDENTIAL_PRIVATE_KEY);
}

static void test_netif_up(struct net_if *iface)
{
	struct net_in6_addr ipv6_loopback = NET_IN6ADDR_LOOPBACK_INIT;

	zassert_ok(net_if_up(iface), "Failed to bring the interface up");

	/* net_if_down() removed ::1, restore it for the other tests */
	zassert_not_null(net_if_ipv6_addr_add(iface, &ipv6_loopback, NET_ADDR_AUTOCONF, 0),
			 "Failed to restore the IPv6 loopback address");
}

ZTEST(net_socket_tls, test_recv_on_netif_down)
{
	struct net_if *iface = net_if_get_default();
	uint8_t rx_buf;
	int ret;

	test_prepare_tls_connection(NET_AF_INET);

	zassert_ok(net_if_down(iface), "Failed to bring the interface down");

	/* recv() reports the error of the underlying socket */
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, ENETRESET, "Unexpected errno value: %d", errno);

	test_netif_up(iface);
	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_poll_recv_on_netif_down)
{
	struct net_if *iface = net_if_get_default();
	struct zsock_pollfd fds[1];
	uint8_t rx_buf;
	int ret;

	test_prepare_tls_connection(NET_AF_INET);

	zassert_ok(net_if_down(iface), "Failed to bring the interface down");

	fds[0].fd = c_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 0);
	zassert_equal(ret, 1, "Expected one event, got %d", ret);

	/* recv() after poll() still reports the error of the underlying socket */
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, ENETRESET, "Unexpected errno value: %d", errno);

	test_netif_up(iface);
	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

/* A fatal receive error while a record is held resets the session, so the
 * retry of the send fails at once and does not flush the held record to the
 * session that failed.
 */
ZTEST(net_socket_tls, test_send_held_record_after_recv_error)
{
	struct net_if *iface = net_if_get_default();
	uint8_t rx_buf;
	ssize_t ret;

	held_record_prepare(false);

	zassert_ok(net_if_down(iface), "Failed to bring the interface down");

	/* recv() reports the error of the underlying socket */
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_recv() should've failed");
	zassert_equal(errno, ENETRESET, "Unexpected errno value: %d", errno);

	test_netif_up(iface);

	ret = zsock_send(c_sock, HELD_TEST_STR, strlen(HELD_TEST_STR), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_send_on_netif_down)
{
	struct net_if *iface = net_if_get_default();
	int ret;

	test_prepare_tls_connection(NET_AF_INET);

	zassert_ok(net_if_down(iface), "Failed to bring the interface down");

	/* send() reports the error of the underlying socket */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, ENETDOWN, "Unexpected errno value: %d", errno);

	test_netif_up(iface);

	/* The session was reset, so the socket stays aborted after the interface is back up */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, ECONNABORTED, "Unexpected errno value: %d", errno);

	test_sockets_close();

	k_sleep(TCP_TEARDOWN_TIMEOUT);
}

ZTEST(net_socket_tls, test_dtls_send_on_netif_down)
{
	struct net_if *iface = net_if_get_default();
	int ret;

	test_prepare_dtls_connection(NET_AF_INET);

	zassert_ok(net_if_down(iface), "Failed to bring the interface down");

	/* send() reports the error of the underlying socket */
	ret = zsock_send(c_sock, TEST_STR_SMALL, strlen(TEST_STR_SMALL), 0);
	zassert_equal(ret, -1, "zsock_send() should've failed");
	zassert_equal(errno, ENETDOWN, "Unexpected errno value: %d", errno);

	test_netif_up(iface);
	test_sockets_close();

	/* Small delay for the final alert exchange */
	k_msleep(10);
}

static void test_bad_cred_common(bool test_dtls)
{
	static uint8_t bad_ca_cert[] = "bad ca cert";
	static uint8_t bad_own_cert[] = "bad own cert";
	static uint8_t bad_priv_key[] = "bad priv key";
	sec_tag_t bad_tags[] = {
		BAD_CA_CERT_TAG,
		BAD_OWN_CERT_TAG,
		BAD_PRIV_KEY_TAG,
		BAD_NO_CRED_TAG,
	};

	/* Preconfigure "bad" credentials */
	remove_bad_cred();

	zassert_ok(tls_credential_add(BAD_CA_CERT_TAG, TLS_CREDENTIAL_CA_CERTIFICATE,
				      bad_ca_cert, sizeof(bad_ca_cert)),
				      "Failed to add ca cert");
	zassert_ok(tls_credential_add(BAD_OWN_CERT_TAG, TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
				      bad_own_cert, sizeof(bad_own_cert)),
				      "Failed to add own cert");
	zassert_ok(tls_credential_add(BAD_PRIV_KEY_TAG, TLS_CREDENTIAL_PRIVATE_KEY,
				      bad_priv_key, sizeof(bad_priv_key)),
				      "Failed to add priv key");

	if (test_dtls) {
		s_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_DTLS_1_2);
	} else {
		s_sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
	}

	zassert_true(s_sock >= 0, "zsock_socket() failed");

	for (int i = 0; i < ARRAY_SIZE(bad_tags); i++) {
		sec_tag_t test_tag = bad_tags[i];
		int ret;

		ret = zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
				       &test_tag, sizeof(test_tag));
		zassert_equal(ret, -1,
			      "zsock_setsockopt() should've failed with invalid credential");
		if (test_tag == BAD_NO_CRED_TAG) {
			zassert_equal(errno, ENOENT, "Unfound credential should fail with ENOENT");
		} else {
			zassert_equal(errno, EINVAL, "Bad credential should fail with EINVAL");
		}
	}

	test_sockets_close();
	remove_bad_cred();
}

ZTEST(net_socket_tls, test_tls_bad_cred)
{
	test_bad_cred_common(false);
}

ZTEST(net_socket_tls, test_dtls_bad_cred)
{
	test_bad_cred_common(true);
}

#define PSK_PAIR_1_TAG 21
#define PSK_PAIR_2_TAG 22
#define PSK_ONLY_TAG 23
#define PSK_ID_ONLY_TAG 24
#define PSK_TOO_LONG_TAG 25
#define PSK_PSA_PAIR_TAG 26
#define PSK_PSA_ONLY_TAG 27
#define PSK_PSA_RAW_DATA_TAG 28
#define PSK_PSA_NO_DERIVE_TAG 29
#define PSK_PSA_NULL_KEY_TAG 30
#define PSK_PSA_BAD_LEN_TAG 31
#define PSK_AND_PSK_PSA_TAG 32

static void remove_psk_tag_list_cred(void)
{
	(void)tls_credential_delete(PSK_PAIR_1_TAG, TLS_CREDENTIAL_PSK);
	(void)tls_credential_delete(PSK_PAIR_1_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_PAIR_2_TAG, TLS_CREDENTIAL_PSK);
	(void)tls_credential_delete(PSK_PAIR_2_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_ONLY_TAG, TLS_CREDENTIAL_PSK);
	(void)tls_credential_delete(PSK_ID_ONLY_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_TOO_LONG_TAG, TLS_CREDENTIAL_PSK);
	(void)tls_credential_delete(PSK_TOO_LONG_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_PSA_PAIR_TAG, TLS_CREDENTIAL_PSK_PSA);
	(void)tls_credential_delete(PSK_PSA_PAIR_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_PSA_ONLY_TAG, TLS_CREDENTIAL_PSK_PSA);
	(void)tls_credential_delete(PSK_PSA_RAW_DATA_TAG, TLS_CREDENTIAL_PSK_PSA);
	(void)tls_credential_delete(PSK_PSA_RAW_DATA_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_PSA_NO_DERIVE_TAG, TLS_CREDENTIAL_PSK_PSA);
	(void)tls_credential_delete(PSK_PSA_NO_DERIVE_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_PSA_NULL_KEY_TAG, TLS_CREDENTIAL_PSK_PSA);
	(void)tls_credential_delete(PSK_PSA_NULL_KEY_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_PSA_BAD_LEN_TAG, TLS_CREDENTIAL_PSK_PSA);
	(void)tls_credential_delete(PSK_PSA_BAD_LEN_TAG, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(PSK_AND_PSK_PSA_TAG, TLS_CREDENTIAL_PSK);
	(void)tls_credential_delete(PSK_AND_PSK_PSA_TAG, TLS_CREDENTIAL_PSK_PSA);
	(void)tls_credential_delete(PSK_AND_PSK_PSA_TAG, TLS_CREDENTIAL_PSK_ID);
}

static void test_psk_tag_list_check(const sec_tag_t *tags, size_t tags_size,
				    int expected_errno)
{
	int ret;

	ret = zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
			       tags, tags_size);
	if (expected_errno == 0) {
		zassert_ok(ret, "zsock_setsockopt() failed (%d)", errno);
	} else {
		zassert_equal(ret, -1, "zsock_setsockopt() should've failed");
		zassert_equal(errno, expected_errno, "Unexpected errno %d", errno);
	}
}

static psa_key_id_t import_psk_psa_key(psa_key_type_t type, psa_key_usage_t usage)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id = PSA_KEY_ID_NULL;
	psa_status_t status;

	psa_set_key_type(&attr, type);
	psa_set_key_usage_flags(&attr, usage);
	psa_set_key_algorithm(&attr, PSA_ALG_NONE);

	status = psa_import_key(&attr, psk, sizeof(psk), &key_id);
	psa_reset_key_attributes(&attr);
	zassert_equal(status, PSA_SUCCESS, "psa_import_key() failed (%d)", status);

	return key_id;
}

ZTEST(net_socket_tls, test_tls_psk_tag_list)
{
	static psa_key_id_t psk_psa_key;
	static psa_key_id_t psk_psa_raw_data_key;
	static psa_key_id_t psk_psa_no_derive_key;
	static const psa_key_id_t psk_psa_null_key_id = PSA_KEY_ID_NULL;
	static const uint8_t psk_psa_bad_len_key_id[sizeof(psa_key_id_t) - 1];
	/* PSK exceeding the maximum length supported by Mbed TLS */
	static uint8_t psk_too_long[CONFIG_MBEDTLS_PSK_MAX_LEN + 1];
	/* Single PSK/PSK ID pair */
	static const sec_tag_t one_pair[] = {
		PSK_PAIR_1_TAG,
	};
	/* PSK ID is valid per se, but the pair is rejected because of the
	 * invalid PSK.
	 */
	static const sec_tag_t bad_psk_len[] = {
		PSK_TOO_LONG_TAG,
	};
	/* PSK without PSK ID */
	static const sec_tag_t psk_no_id[] = {
		PSK_ONLY_TAG,
	};
	/* PSK ID without PSK */
	static const sec_tag_t psk_id_no_psk[] = {
		PSK_ID_ONLY_TAG,
	};
	/* Only one PSK/PSK ID pair allowed in the tag list */
	static const sec_tag_t two_pairs[] = {
		PSK_PAIR_1_TAG,
		PSK_PAIR_2_TAG,
	};
	/* PSK and PSK ID must be provided by the same tag */
	static const sec_tag_t split_pair[] = {
		PSK_ONLY_TAG,
		PSK_ID_ONLY_TAG,
	};
	/* No additional PSK ID allowed once a pair has been found */
	static const sec_tag_t pair_and_psk_id[] = {
		PSK_PAIR_1_TAG,
		PSK_ID_ONLY_TAG,
	};
	/* Single PSK_PSA/PSK ID pair */
	static const sec_tag_t psk_psa_pair[] = {
		PSK_PSA_PAIR_TAG,
	};
	/* PSK_PSA without PSK ID */
	static const sec_tag_t psk_psa_no_id[] = {
		PSK_PSA_ONLY_TAG,
	};
	/* PSK ID is valid per se, but the pair is rejected because of the
	 * invalid PSA key: wrong key type.
	 */
	static const sec_tag_t psk_psa_raw_data[] = {
		PSK_PSA_RAW_DATA_TAG,
	};
	/* Same as above: missing derive usage */
	static const sec_tag_t psk_psa_no_derive[] = {
		PSK_PSA_NO_DERIVE_TAG,
	};
	/* Same as above: key not present in PSA */
	static const sec_tag_t psk_psa_null_key[] = {
		PSK_PSA_NULL_KEY_TAG,
	};
	/* Same as above: credential too short to hold a PSA key ID */
	static const sec_tag_t psk_psa_bad_len[] = {
		PSK_PSA_BAD_LEN_TAG,
	};
	/* PSK and PSK_PSA cannot be provided by the same tag */
	static const sec_tag_t psk_and_psk_psa[] = {
		PSK_AND_PSK_PSA_TAG,
	};
	/* Only one pair allowed in the tag list, whatever the PSK format */
	static const sec_tag_t psk_pair_and_psk_psa_pair[] = {
		PSK_PAIR_1_TAG,
		PSK_PSA_PAIR_TAG,
	};

	remove_psk_tag_list_cred();

	zassert_ok(tls_credential_add(PSK_PAIR_1_TAG, TLS_CREDENTIAL_PSK,
				      psk, sizeof(psk)), "Failed to add psk");
	zassert_ok(tls_credential_add(PSK_PAIR_1_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");
	zassert_ok(tls_credential_add(PSK_PAIR_2_TAG, TLS_CREDENTIAL_PSK,
				      psk, sizeof(psk)), "Failed to add psk");
	zassert_ok(tls_credential_add(PSK_PAIR_2_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");
	zassert_ok(tls_credential_add(PSK_ONLY_TAG, TLS_CREDENTIAL_PSK,
				      psk, sizeof(psk)), "Failed to add psk");
	zassert_ok(tls_credential_add(PSK_ID_ONLY_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");
	zassert_ok(tls_credential_add(PSK_TOO_LONG_TAG, TLS_CREDENTIAL_PSK,
				      psk_too_long, sizeof(psk_too_long)), "Failed to add psk");
	zassert_ok(tls_credential_add(PSK_TOO_LONG_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");

	psk_psa_key = import_psk_psa_key(PSA_KEY_TYPE_DERIVE, PSA_KEY_USAGE_DERIVE);
	psk_psa_raw_data_key = import_psk_psa_key(PSA_KEY_TYPE_RAW_DATA, PSA_KEY_USAGE_DERIVE);
	psk_psa_no_derive_key = import_psk_psa_key(PSA_KEY_TYPE_DERIVE, PSA_KEY_USAGE_EXPORT);

	zassert_ok(tls_credential_add(PSK_PSA_PAIR_TAG, TLS_CREDENTIAL_PSK_PSA,
				      &psk_psa_key, sizeof(psk_psa_key)), "Failed to add psk psa");
	zassert_ok(tls_credential_add(PSK_PSA_PAIR_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");
	zassert_ok(tls_credential_add(PSK_PSA_ONLY_TAG, TLS_CREDENTIAL_PSK_PSA,
				      &psk_psa_key, sizeof(psk_psa_key)), "Failed to add psk psa");
	zassert_ok(tls_credential_add(PSK_PSA_RAW_DATA_TAG, TLS_CREDENTIAL_PSK_PSA,
				      &psk_psa_raw_data_key, sizeof(psk_psa_raw_data_key)),
		   "Failed to add psk psa");
	zassert_ok(tls_credential_add(PSK_PSA_RAW_DATA_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");
	zassert_ok(tls_credential_add(PSK_PSA_NO_DERIVE_TAG, TLS_CREDENTIAL_PSK_PSA,
				      &psk_psa_no_derive_key, sizeof(psk_psa_no_derive_key)),
		   "Failed to add psk psa");
	zassert_ok(tls_credential_add(PSK_PSA_NO_DERIVE_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");
	zassert_ok(tls_credential_add(PSK_PSA_NULL_KEY_TAG, TLS_CREDENTIAL_PSK_PSA,
				      &psk_psa_null_key_id, sizeof(psk_psa_null_key_id)),
		   "Failed to add psk psa");
	zassert_ok(tls_credential_add(PSK_PSA_NULL_KEY_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");
	zassert_ok(tls_credential_add(PSK_PSA_BAD_LEN_TAG, TLS_CREDENTIAL_PSK_PSA,
				      psk_psa_bad_len_key_id, sizeof(psk_psa_bad_len_key_id)),
		   "Failed to add psk psa");
	zassert_ok(tls_credential_add(PSK_PSA_BAD_LEN_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");
	zassert_ok(tls_credential_add(PSK_AND_PSK_PSA_TAG, TLS_CREDENTIAL_PSK,
				      psk, sizeof(psk)), "Failed to add psk");
	zassert_ok(tls_credential_add(PSK_AND_PSK_PSA_TAG, TLS_CREDENTIAL_PSK_PSA,
				      &psk_psa_key, sizeof(psk_psa_key)), "Failed to add psk psa");
	zassert_ok(tls_credential_add(PSK_AND_PSK_PSA_TAG, TLS_CREDENTIAL_PSK_ID,
				      psk_id, strlen(psk_id)), "Failed to add psk id");

	s_sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
	zassert_true(s_sock >= 0, "zsock_socket() failed");

	test_psk_tag_list_check(one_pair, sizeof(one_pair), 0);
	test_psk_tag_list_check(bad_psk_len, sizeof(bad_psk_len), EINVAL);
	test_psk_tag_list_check(psk_no_id, sizeof(psk_no_id), EINVAL);
	test_psk_tag_list_check(psk_id_no_psk, sizeof(psk_id_no_psk), EINVAL);
	test_psk_tag_list_check(two_pairs, sizeof(two_pairs), EINVAL);
	test_psk_tag_list_check(split_pair, sizeof(split_pair), EINVAL);
	test_psk_tag_list_check(pair_and_psk_id, sizeof(pair_and_psk_id), EINVAL);
	test_psk_tag_list_check(psk_psa_pair, sizeof(psk_psa_pair), 0);
	test_psk_tag_list_check(psk_psa_no_id, sizeof(psk_psa_no_id), EINVAL);
	test_psk_tag_list_check(psk_psa_raw_data, sizeof(psk_psa_raw_data), EINVAL);
	test_psk_tag_list_check(psk_psa_no_derive, sizeof(psk_psa_no_derive), EINVAL);
	test_psk_tag_list_check(psk_psa_null_key, sizeof(psk_psa_null_key), EINVAL);
	test_psk_tag_list_check(psk_psa_bad_len, sizeof(psk_psa_bad_len), EINVAL);
	test_psk_tag_list_check(psk_and_psk_psa, sizeof(psk_and_psk_psa), EINVAL);
	test_psk_tag_list_check(psk_pair_and_psk_psa_pair, sizeof(psk_pair_and_psk_psa_pair),
				EINVAL);

	test_sockets_close();
	remove_psk_tag_list_cred();

	(void)psa_destroy_key(psk_psa_key);
	(void)psa_destroy_key(psk_psa_raw_data_key);
	(void)psa_destroy_key(psk_psa_no_derive_key);
}

static void dtls_client_connect_send_no_assert_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct connect_data *data =
		CONTAINER_OF(dwork, struct connect_data, work);
	uint8_t tx_buf = 0;
	int ret;

	ret = zsock_connect(data->sock, data->addr, data->addr->sa_family == NET_AF_INET ?
			    sizeof(struct net_sockaddr_in) : sizeof(struct net_sockaddr_in6));
	if (ret < 0) {
		printk("zsock_connect() failed (%d)\n", errno);
		close_and_invalidate(data->peer_sock);
		return;
	}

	ret = zsock_send(data->sock, &tx_buf, sizeof(tx_buf), 0);
	if (ret < 0) {
		printk("zsock_send() failed (%d)\n", errno);
		close_and_invalidate(data->peer_sock);
		return;
	}
	if (ret != sizeof(tx_buf)) {
		printk("zsock_send() sent %d instead of %zu\n", ret, sizeof(tx_buf));
		close_and_invalidate(data->peer_sock);
		return;
	}
}

static void dtls_verify_address(struct net_sockaddr *addr, net_socklen_t addrlen,
				struct net_sockaddr *expected)
{
	if (expected->sa_family == NET_AF_INET) {
		zassert_equal(addrlen, sizeof(struct net_sockaddr_in), "Address length mismatch");
		zassert_equal(net_sin(addr)->sin_family, NET_AF_INET, "Address family mismatch");
		zassert_equal(net_sin(addr)->sin_port, net_sin(expected)->sin_port,
			      "Address port mismatch");
		zassert_equal(net_sin(addr)->sin_addr.s_addr, net_sin(expected)->sin_addr.s_addr,
			      "Address mismatch");
	} else {
		zassert_equal(addrlen, sizeof(struct net_sockaddr_in6), "Address length mismatch");
		zassert_equal(net_sin6(addr)->sin6_family, NET_AF_INET6, "Address family mismatch");
		zassert_equal(net_sin6(addr)->sin6_port, net_sin6(expected)->sin6_port,
			      "Address port mismatch");
		zassert_mem_equal(net_sin6(addr)->sin6_addr.s6_addr,
				  net_sin6(expected)->sin6_addr.s6_addr,
				  NET_IPV6_ADDR_SIZE, "Address mismatch");
	}
}

static void test_dtls_server_multi_client_prepare_socks(net_sa_family_t family,
							struct net_sockaddr *s_saddr,
							struct net_sockaddr *c_saddr_1,
							struct net_sockaddr *c_saddr_2)
{
	net_socklen_t exp_addrlen = family == NET_AF_INET6 ?
				sizeof(struct net_sockaddr_in6) :
				sizeof(struct net_sockaddr_in);
	struct timeval timeo_optval = {
		.tv_sec = 1,
		.tv_usec = 0,
	};
	int role = ZSOCK_TLS_DTLS_ROLE_SERVER;

	if (family == NET_AF_INET6) {
		prepare_sock_dtls_v6(MY_IPV6_ADDR, CLIENT_1_PORT, &c_sock,
				     (struct net_sockaddr_in6 *)c_saddr_1,
				     NET_IPPROTO_DTLS_1_2);
		prepare_sock_dtls_v6(MY_IPV6_ADDR, CLIENT_2_PORT, &c_sock_2,
				     (struct net_sockaddr_in6 *)c_saddr_2,
				     NET_IPPROTO_DTLS_1_2);
		prepare_sock_dtls_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock,
				     (struct net_sockaddr_in6 *)s_saddr,
				     NET_IPPROTO_DTLS_1_2);
	} else {
		prepare_sock_dtls_v4(MY_IPV4_ADDR, CLIENT_1_PORT, &c_sock,
				     (struct net_sockaddr_in *)c_saddr_1,
				     NET_IPPROTO_DTLS_1_2);
		prepare_sock_dtls_v4(MY_IPV4_ADDR, CLIENT_2_PORT, &c_sock_2,
				     (struct net_sockaddr_in *)c_saddr_2,
				     NET_IPPROTO_DTLS_1_2);
		prepare_sock_dtls_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock,
				     (struct net_sockaddr_in *)s_saddr,
				     NET_IPPROTO_DTLS_1_2);
	}

	test_config_psk(s_sock, c_sock);
	test_config_psk(s_sock, c_sock_2);

	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_ROLE,
				    &role, sizeof(role)),
		   "setsockopt failed (%d)", errno);
	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO,
				    &timeo_optval, sizeof(timeo_optval)),
		   "setsockopt failed (%d)", errno);
	zassert_ok(zsock_setsockopt(c_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO,
				    &timeo_optval, sizeof(timeo_optval)),
		   "setsockopt failed (%d)", errno);
	zassert_ok(zsock_setsockopt(c_sock_2, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO,
				    &timeo_optval, sizeof(timeo_optval)),
		   "setsockopt failed (%d)", errno);

	test_bind(c_sock, c_saddr_1, exp_addrlen);
	test_bind(c_sock_2, c_saddr_2, exp_addrlen);
	test_bind(s_sock, s_saddr, exp_addrlen);
}

static void test_dtls_server_multi_client_hs_in_poll(net_sa_family_t family)
{
	struct net_sockaddr c_saddr_1;
	struct net_sockaddr c_saddr_2;
	struct net_sockaddr s_saddr;
	struct net_sockaddr recv_addr;
	net_socklen_t recv_addrlen;
	struct connect_data test_data;
	struct zsock_pollfd fds[1];
	uint8_t tx_buf = 0;
	uint8_t rx_buf;
	int ret;

	test_dtls_server_multi_client_prepare_socks(family, &s_saddr, &c_saddr_1,
						    &c_saddr_2);
	zassert_equal(ztls_get_session_count(), 3, "Expected session count mismatch");

	/* Client 1 handshake */
	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_send_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* DTLS has no separate call like accept() to know when the handshake
	 * is complete, therefore send a dummy byte once handshake is done to
	 * unblock poll().
	 */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() did not report data ready");
	zassert_equal(ztls_get_session_count(), 3,
		      "Server shouldn't have allocated extra session yet");

	/* Flush the dummy byte. */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_1);

	/* Client 2 handshake */
	test_data.sock = c_sock_2;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, dtls_client_connect_send_no_assert_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* DTLS has no separate call like accept() to know when the handshake
	 * is complete, therefore send a dummy byte once handshake is done to
	 * unblock poll().
	 */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() did not report data ready");
	zassert_equal(ztls_get_session_count(), 4, "Server should've allocated extra session");

	/* Flush the dummy byte. */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_2);

	/* Now as two sessions are established, send data from client 1 again. */
	test_send(c_sock, &tx_buf, sizeof(tx_buf), 0);

	/* And verify the server receives the data with correct address */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() did not report data ready");

	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_1);

	/* Repeat for client 2 again */
	test_send(c_sock_2, &tx_buf, sizeof(tx_buf), 0);

	/* And verify the server receives the data with correct address */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() did not report data ready");

	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_2);

	/* Close the first client session */
	test_close(c_sock);
	c_sock = -1;

	/* Let the server update sessions, poll should report POLLHUP. */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 10);
	zassert_equal(ret, 1, "poll() should report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLHUP, "No POLLHUP event");

	/* Two sessions should've been released (one for client, one for server)
	 * and the server should still be able to receive data from the second client.
	 */
	zassert_equal(ztls_get_session_count(), 2, "Expected session count mismatch");

	test_send(c_sock_2, &tx_buf, sizeof(tx_buf), 0);

	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 1000);
	zassert_equal(ret, 1, "poll() did not report data ready");

	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_2);

	/* Close the second client session. */
	test_close(c_sock_2);
	c_sock_2 = -1;

	/* Let the server update sessions. */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, 10);
	zassert_equal(ret, 1, "poll() should report event");
	zassert_equal(fds[0].revents, ZSOCK_POLLHUP, "No POLLHUP event");

	/* One session should be released (client), server socket needs at least
	 * one DTLS session to work with (even disconnected one).
	 */
	zassert_equal(ztls_get_session_count(), 1, "Expected session count mismatch");

	test_work_wait(&test_data.work);
}

ZTEST(net_socket_tls, test_v4_dtls_server_multi_client_hs_in_poll)
{
	test_dtls_server_multi_client_hs_in_poll(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_multi_client_hs_in_poll)
{
	test_dtls_server_multi_client_hs_in_poll(NET_AF_INET6);
}

static void test_dtls_server_multi_client_hs_in_recvfrom(net_sa_family_t family)
{
	struct net_sockaddr c_saddr_1;
	struct net_sockaddr c_saddr_2;
	struct net_sockaddr s_saddr;
	struct net_sockaddr recv_addr;
	net_socklen_t recv_addrlen;
	struct connect_data test_data;
	uint8_t tx_buf = 0;
	uint8_t rx_buf;
	int ret;

	test_dtls_server_multi_client_prepare_socks(family, &s_saddr, &c_saddr_1,
						    &c_saddr_2);
	zassert_equal(ztls_get_session_count(), 3, "Expected session count mismatch");

	/* Client 1 handshake */
	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_send_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* Block in recv for the handshake to complete. */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_1);
	zassert_equal(ztls_get_session_count(), 3,
		      "Server shouldn't have allocated extra session yet");

	/* Client 2 handshake */
	test_data.sock = c_sock_2;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, dtls_client_connect_send_no_assert_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* Block in recv for the second handshake to complete. */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_2);
	zassert_equal(ztls_get_session_count(), 4, "Server should've allocated extra session");

	/* Now as two sessions are established, send data from client 1 again. */
	test_send(c_sock, &tx_buf, sizeof(tx_buf), 0);

	/* And verify the server receives the data with correct address */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_1);

	/* Repeat for client 2 again */
	test_send(c_sock_2, &tx_buf, sizeof(tx_buf), 0);

	/* And verify the server receives the data with correct address */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_2);

	/* Close the second client session */
	test_close(c_sock_2);
	c_sock_2 = -1;

	/* Small delay for the alerts exchange */
	k_msleep(10);

	/* Let the server update sessions. */
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've reported EAGAIN");
	zassert_equal(errno, EAGAIN, "wrong errno value");

	/* Two sessions should've been released (one for client, one for server)
	 * and the server should still be able to receive data from the second client.
	 */
	zassert_equal(ztls_get_session_count(), 2, "Expected session count mismatch");

	test_send(c_sock, &tx_buf, sizeof(tx_buf), 0);

	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_1);

	/* Close the first client session. */
	test_close(c_sock);
	c_sock = -1;

	/* Small delay for the alerts exchange */
	k_msleep(10);

	/* Let the server update sessions. */
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've reported EAGAIN");
	zassert_equal(errno, EAGAIN, "wrong errno value");

	/* One session should be released (client), server socket needs at least
	 * one DTLS session to work with (even disconnected one).
	 */
	zassert_equal(ztls_get_session_count(), 1, "Expected session count mismatch");

	test_work_wait(&test_data.work);
}

ZTEST(net_socket_tls, test_v4_dtls_server_multi_client_hs_in_recvfrom)
{
	test_dtls_server_multi_client_hs_in_recvfrom(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_multi_client_hs_in_recvfrom)
{
	test_dtls_server_multi_client_hs_in_recvfrom(NET_AF_INET6);
}

static void test_dtls_server_multi_client_prepare_two_connections(
	net_sa_family_t family, struct net_sockaddr *s_saddr,
	struct net_sockaddr *c_saddr_1, struct net_sockaddr *c_saddr_2,
	int32_t delay)
{
	struct connect_data test_data;
	uint8_t rx_buf;
	int ret;

	test_dtls_server_multi_client_prepare_socks(family, s_saddr, c_saddr_1,
						    c_saddr_2);
	/* Client 1 handshake */
	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_send_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* Block in recv for the handshake to complete. */
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0, NULL, NULL);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");

	if (delay > 0) {
		k_msleep(delay);
	}

	/* Client 2 handshake */
	test_data.sock = c_sock_2;
	test_data.peer_sock = &s_sock;
	test_data.addr = s_saddr;
	k_work_init_delayable(&test_data.work, dtls_client_connect_send_no_assert_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* Block in recv for the second handshake to complete. */
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0, NULL, NULL);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");

	test_work_wait(&test_data.work);
}

static void test_dtls_server_multi_client_sendto(net_sa_family_t family)
{
	struct net_sockaddr c_saddr_1;
	struct net_sockaddr c_saddr_2;
	struct net_sockaddr s_saddr;
	net_socklen_t addrlen = family == NET_AF_INET6 ?
			    sizeof(struct net_sockaddr_in6) :
			    sizeof(struct net_sockaddr_in);
	uint8_t tx_buf = 0;
	uint8_t rx_buf;
	int ret;

	test_dtls_server_multi_client_prepare_two_connections(family, &s_saddr,
							      &c_saddr_1, &c_saddr_2, 0);
	zassert_equal(ztls_get_session_count(), 4, "Expected session count mismatch");

	/* As two sessions are established, send data from server to client 1. */
	test_sendto(s_sock, &tx_buf, sizeof(tx_buf), 0, &c_saddr_1, addrlen);
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");

	/* Now to client 2. */
	test_sendto(s_sock, &tx_buf, sizeof(tx_buf), 0, &c_saddr_2, addrlen);
	ret = zsock_recv(c_sock_2, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");

	/* And back to client 1 again. */
	test_sendto(s_sock, &tx_buf, sizeof(tx_buf), 0, &c_saddr_1, addrlen);
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");

	/* Close the first client session */
	test_close(c_sock);
	c_sock = -1;

	/* Small delay for the alerts exchange */
	k_msleep(10);

	/* Let the server update sessions. */
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've reported EAGAIN");
	zassert_equal(errno, EAGAIN, "wrong errno value");

	/* Two sessions should've been released (one for client, one for server)
	 * and the server should still be able to receive data from the second client.
	 */
	zassert_equal(ztls_get_session_count(), 2, "Expected session count mismatch");

	/* Sending to second client should still work */
	test_sendto(s_sock, &tx_buf, sizeof(tx_buf), 0, &c_saddr_2, addrlen);
	ret = zsock_recv(c_sock_2, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");

	/* Sending to the first client should fail though. */
	ret = zsock_sendto(s_sock, &tx_buf, sizeof(tx_buf), 0, &c_saddr_1, addrlen);
	zassert_equal(ret, -1, "zsock_sendto() should've failed");
	zassert_equal(errno, ENOTCONN, "wrong errno");

	/* Close the second client session. */
	test_close(c_sock_2);
	c_sock_2 = -1;

	/* Small delay for the alerts exchange */
	k_msleep(10);

	/* Let the server update sessions. */
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've reported EAGAIN");
	zassert_equal(errno, EAGAIN, "wrong errno value");

	/* One session should be released (client), server socket needs at least
	 * one DTLS session to work with (even disconnected one).
	 */
	zassert_equal(ztls_get_session_count(), 1, "Expected session count mismatch");

	/* But sending to the second client should fail now. */
	ret = zsock_sendto(s_sock, &tx_buf, sizeof(tx_buf), 0, &c_saddr_2, addrlen);
	zassert_equal(ret, -1, "zsock_sendto() should've failed");
	zassert_equal(errno, ENOTCONN, "wrong errno");
}

ZTEST(net_socket_tls, test_v4_dtls_server_multi_client_sendto)
{
	test_dtls_server_multi_client_sendto(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_multi_client_sendto)
{
	test_dtls_server_multi_client_sendto(NET_AF_INET6);
}

static void test_dtls_server_cid_matching_on_addr_change(net_sa_family_t family)
{
	struct net_sockaddr c_saddr_1;
	struct net_sockaddr c_saddr_2;
	struct net_sockaddr c_saddr_1_backup;
	struct net_sockaddr s_saddr;
	struct net_sockaddr recv_addr;
	net_socklen_t recv_addrlen;
	net_socklen_t addrlen = family == NET_AF_INET6 ?
				sizeof(struct net_sockaddr_in6) :
				sizeof(struct net_sockaddr_in);
	struct connect_data test_data;
	uint8_t tx_buf = 0;
	uint8_t rx_buf;
	int cid, ret;

	if (!IS_ENABLED(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)) {
		ztest_test_skip();
	}

	test_dtls_server_multi_client_prepare_socks(family, &s_saddr, &c_saddr_1,
						    &c_saddr_2);
	zassert_equal(ztls_get_session_count(), 3, "Expected session count mismatch");

	/* Enable DTLS CID for clients */
	cid = ZSOCK_TLS_DTLS_CID_ENABLED;
	zassert_ok(zsock_setsockopt(c_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_CID,
		   &cid, sizeof(cid)), "setsockopt failed (%d)", errno);
	zassert_ok(zsock_setsockopt(c_sock_2, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_CID,
		   &cid, sizeof(cid)), "setsockopt failed (%d)", errno);

	/* And enable CID processing for server */
	cid = ZSOCK_TLS_DTLS_CID_SUPPORTED;
	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_CID,
		   &cid, sizeof(cid)), "setsockopt failed (%d)", errno);

	/* Client 1 handshake */
	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_send_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* Block in recv for the handshake to complete. */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_1);
	zassert_equal(ztls_get_session_count(), 3,
		      "Server shouldn't have allocated extra session");

	/* Rebind the client socket to a different port */
	c_saddr_1_backup = c_saddr_1;
	if (family == NET_AF_INET) {
		net_sin(&c_saddr_1)->sin_port = net_htons(CLIENT_3_PORT);
	} else {
		net_sin6(&c_saddr_1)->sin6_port = net_htons(CLIENT_3_PORT);
	}

	test_bind(c_sock, &c_saddr_1, addrlen);

	/* After rebinding, try to send some data to the server. */
	test_send(c_sock, &tx_buf, sizeof(tx_buf), 0);

	/* And verify the server receives the data with correct address */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_1);

	/* No new session should've been spawned */
	zassert_equal(ztls_get_session_count(), 3,
		      "Server shouldn't have allocated extra session");

	/* Sending back with the old address should fail */
	ret = zsock_sendto(s_sock, &tx_buf, sizeof(tx_buf), 0, &c_saddr_1_backup,
			   addrlen);
	zassert_equal(ret, -1, "zsock_sendto() should've failed");
	zassert_equal(errno, ENOTCONN, "wrong errno");

	/* Sending back with the new address should succeed */
	test_sendto(s_sock, &tx_buf, sizeof(tx_buf), 0, &c_saddr_1, addrlen);
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), 0);
	zassert_equal(ret, sizeof(tx_buf), "recv() failed");

	/* New client connecting with the "old" address but different CID */
	c_saddr_2 = c_saddr_1_backup;
	test_bind(c_sock_2, &c_saddr_2, addrlen);

	/* Client 2 handshake */
	test_data.sock = c_sock_2;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_send_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	/* Block in recv for the handshake to complete. */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_2);
	/* New session should be spawned */
	zassert_equal(ztls_get_session_count(), 4,
		      "Server should have allocated new session");

	/* Rebind the second client socket to a different port */
	if (family == NET_AF_INET) {
		net_sin(&c_saddr_2)->sin_port = net_htons(CLIENT_2_PORT);
	} else {
		net_sin6(&c_saddr_2)->sin6_port = net_htons(CLIENT_2_PORT);
	}

	test_bind(c_sock_2, &c_saddr_2, addrlen);

	/* After rebinding, try to send some data to the server. */
	test_send(c_sock_2, &tx_buf, sizeof(tx_buf), 0);

	/* And verify the server receives the data with correct address */
	recv_addrlen = sizeof(recv_addr);
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0,
			     &recv_addr, &recv_addrlen);
	zassert_equal(ret, sizeof(rx_buf), "recv() failed");
	dtls_verify_address(&recv_addr, recv_addrlen, &c_saddr_2);

	/* No new session should've been spawned */
	zassert_equal(ztls_get_session_count(), 4,
		      "Server shouldn't have allocated extra session");

	/* Close both clients and verify session count dropped. */
	test_close(c_sock);
	test_close(c_sock_2);
	c_sock = -1;
	c_sock_2 = -1;

	/* Small delay for the alerts exchange */
	k_msleep(10);

	/* Let the server update sessions. */
	ret = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've reported EAGAIN");
	zassert_equal(errno, EAGAIN, "wrong errno value");

	zassert_equal(ztls_get_session_count(), 1, "Leftover sessions!");

	test_work_wait(&test_data.work);
}

ZTEST(net_socket_tls, test_v4_dtls_server_cid_matching_on_addr_change)
{
	test_dtls_server_cid_matching_on_addr_change(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_cid_matching_on_addr_change)
{
	test_dtls_server_cid_matching_on_addr_change(NET_AF_INET6);
}

static void test_dtls_server_session_timeout_poll(net_sa_family_t family)
{
	struct net_sockaddr c_saddr_1;
	struct net_sockaddr c_saddr_2;
	struct net_sockaddr s_saddr;
	int32_t delay = CONFIG_NET_SOCKETS_DTLS_TIMEOUT / 2 + 100;
	struct zsock_pollfd fds[1];
	uint8_t rx_buf;
	int ret;

	test_dtls_server_multi_client_prepare_two_connections(
		family, &s_saddr, &c_saddr_1, &c_saddr_2, delay);
	zassert_equal(ztls_get_session_count(), 4, "Expected session count mismatch");

	/* First client session should time out */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, delay);
	zassert_equal(ret, 1, "poll() did not report data ready");
	zassert_equal(fds[0].revents, ZSOCK_POLLHUP, "expected ZSOCK_POLLHUP");
	zassert_equal(ztls_get_session_count(), 3, "Expected session count mismatch");

	/* Small delay for the alerts exchange */
	k_msleep(10);

	/* Verify client socket reports error (server closed the session) */
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, ENOTCONN, "Wrong errno, expected ENOTCONN");

	/* Second client should still be operational */
	ret = zsock_recv(c_sock_2, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	/* Not really an error (EAGAIN) */
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, EAGAIN, "Wrong errno, expected EAGAIN");

	/* Second client session should time out */
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, delay);
	zassert_equal(ret, 1, "poll() did not report data ready");
	zassert_equal(fds[0].revents, ZSOCK_POLLHUP, "expected ZSOCK_POLLHUP");
	zassert_equal(ztls_get_session_count(), 3, "Expected session count mismatch");

	/* Small delay for the alerts exchange */
	k_msleep(10);

	/* Verify second client socket reports error (server closed the session) */
	ret = zsock_recv(c_sock_2, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, ENOTCONN, "Wrong errno, expected ENOTCONN");
}

ZTEST(net_socket_tls, test_v4_dtls_server_session_timeout_poll)
{
	test_dtls_server_session_timeout_poll(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_session_timeout_poll)
{
	test_dtls_server_session_timeout_poll(NET_AF_INET6);
}

static void test_dtls_server_session_timeout_recvfrom(net_sa_family_t family)
{
	struct net_sockaddr c_saddr_1;
	struct net_sockaddr c_saddr_2;
	struct net_sockaddr s_saddr;
	int32_t delay = CONFIG_NET_SOCKETS_DTLS_TIMEOUT / 2 + 100;
	struct timeval timeo_optval;
	uint8_t rx_buf;
	int ret;

	timeo_optval.tv_sec = 0;
	timeo_optval.tv_usec = delay * USEC_PER_MSEC;

	test_dtls_server_multi_client_prepare_two_connections(
		family, &s_saddr, &c_saddr_1, &c_saddr_2, delay);
	zassert_equal(ztls_get_session_count(), 4, "Expected session count mismatch");

	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO,
				    &timeo_optval, sizeof(timeo_optval)),
		   "setsockopt failed (%d)", errno);

	/* Block in recv, it should timeout, and the first client should've timed
	 * out at this point.
	 */
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0, NULL, NULL);
	zassert_equal(ret, -1, "recv() should've timed out");
	zassert_equal(errno, EAGAIN, "Wrong errno, expected EAGAIN");
	zassert_equal(ztls_get_session_count(), 3, "Expected session count mismatch");

	/* Small delay for the alerts exchange */
	k_msleep(10);

	/* Verify client socket reports error (server closed the session) */
	ret = zsock_recv(c_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, ENOTCONN, "Wrong errno, expected ENOTCONN");

	/* Second client should still be operational */
	ret = zsock_recv(c_sock_2, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	/* Not really an error (EAGAIN) */
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, EAGAIN, "Wrong errno, expected EAGAIN");

	/* Second client session should time out */
	ret = zsock_recvfrom(s_sock, &rx_buf, sizeof(rx_buf), 0, NULL, NULL);
	zassert_equal(ret, -1, "recv() should've timed out");
	zassert_equal(errno, EAGAIN, "Wrong errno, expected EAGAIN");
	zassert_equal(ztls_get_session_count(), 3, "Expected session count mismatch");

	/* Verify second client socket reports error (server closed the session) */
	ret = zsock_recv(c_sock_2, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "recv() should've failed");
	zassert_equal(errno, ENOTCONN, "Wrong errno, expected ENOTCONN");
}

ZTEST(net_socket_tls, test_v4_dtls_server_session_timeout_recvfrom)
{
	test_dtls_server_session_timeout_recvfrom(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_session_timeout_recvfrom)
{
	test_dtls_server_session_timeout_recvfrom(NET_AF_INET6);
}

ZTEST(net_socket_tls, test_mfl_sockopt)
{
	int sock;
	int mfl;
	int ret;

	if (!IS_ENABLED(CONFIG_NET_SOCKETS_TLS_SET_MAX_FRAGMENT_LENGTH)) {
		ztest_test_skip();
	}

	sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
	zassert_not_equal(sock, -1, "socket() failed (%d)", errno);

	/* Valid values */
	mfl = ZSOCK_TLS_MFL_DEFAULT;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
			      &mfl, sizeof(mfl));
	zassert_equal(ret, 0, "setsockopt(MFL_DEFAULT) failed (%d)", errno);

	mfl = ZSOCK_TLS_MFL_DISABLED;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
			      &mfl, sizeof(mfl));
	zassert_equal(ret, 0, "setsockopt(MFL_DISABLED) failed (%d)", errno);

	mfl = ZSOCK_TLS_MFL_512;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
			      &mfl, sizeof(mfl));
	zassert_equal(ret, 0, "setsockopt(MFL_512) failed (%d)", errno);

	mfl = ZSOCK_TLS_MFL_4096;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
			      &mfl, sizeof(mfl));
	zassert_equal(ret, 0, "setsockopt(MFL_4096) failed (%d)", errno);

	/* Out-of-range code */
	mfl = ZSOCK_TLS_MFL_4096 + 1;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
			      &mfl, sizeof(mfl));
	zassert_equal(ret, -1, "setsockopt(invalid) should have failed");
	zassert_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	mfl = ZSOCK_TLS_MFL_DEFAULT - 1;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
			      &mfl, sizeof(mfl));
	zassert_equal(ret, -1, "setsockopt(below MFL_DEFAULT) should have failed");
	zassert_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	/* Wrong optlen */
	mfl = ZSOCK_TLS_MFL_512;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
			      &mfl, sizeof(uint8_t));
	zassert_equal(ret, -1, "setsockopt(wrong len) should have failed");
	zassert_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	test_close(sock);
}

static void prepare_tls_client_with_sockopt_mfl(int *client_sock,
						struct net_sockaddr *s_saddr, int mfl_value)
{
	struct net_sockaddr c_saddr, addr;
	net_socklen_t addrlen = sizeof(addr);
	struct connect_data test_data;
	int accepted;
	int mfl = mfl_value;

	prepare_sock_tls_v4(MY_IPV4_ADDR, ANY_PORT, client_sock,
			    (struct net_sockaddr_in *)&c_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, *client_sock);
	zassert_ok(zsock_setsockopt(*client_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
				    &mfl, sizeof(mfl)), "setsockopt(MFL) failed (%d)", errno);

	test_data.sock = *client_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	test_accept(s_sock, &accepted, &addr, &addrlen);
	test_work_wait(&test_data.work);
	test_close(accepted);
}

ZTEST(net_socket_tls, test_mfl_handshake)
{
	struct net_sockaddr s_saddr;
	mbedtls_ssl_context *ssl;

	if (!IS_ENABLED(CONFIG_NET_SOCKETS_TLS_SET_MAX_FRAGMENT_LENGTH)) {
		ztest_test_skip();
	}

	prepare_sock_tls_v4(MY_IPV4_ADDR, ANY_PORT, &s_sock,
			    (struct net_sockaddr_in *)&s_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(s_sock, -1);
	test_bind(s_sock, &s_saddr, sizeof(struct net_sockaddr_in));
	test_listen(s_sock);

	prepare_tls_client_with_sockopt_mfl(&c_sock, &s_saddr, ZSOCK_TLS_MFL_512);
	prepare_tls_client_with_sockopt_mfl(&c_sock_2, &s_saddr, ZSOCK_TLS_MFL_1024);

	ssl = ztls_get_mbedtls_ssl_context(c_sock);
	zassert_not_null(ssl, "Failed to get mbedTLS context for client 1");
	zassert_equal(mbedtls_ssl_get_max_out_record_payload(ssl), 512,
		      "MFL not negotiated to 512");

	ssl = ztls_get_mbedtls_ssl_context(c_sock_2);
	zassert_not_null(ssl, "Failed to get mbedTLS context for client 2");
	zassert_equal(mbedtls_ssl_get_max_out_record_payload(ssl), 1024,
		      "MFL not negotiated to 1024");
}

ZTEST(net_socket_tls, test_mfl_reset_to_default)
{
	struct net_sockaddr s_saddr, c_saddr, addr;
	net_socklen_t addrlen = sizeof(addr);
	struct connect_data test_data;
	mbedtls_ssl_context *ssl;
	int accepted;
	int mfl;

	if (!IS_ENABLED(CONFIG_NET_SOCKETS_TLS_SET_MAX_FRAGMENT_LENGTH)) {
		ztest_test_skip();
	}

	prepare_sock_tls_v4(MY_IPV4_ADDR, ANY_PORT, &s_sock,
			    (struct net_sockaddr_in *)&s_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(s_sock, -1);
	test_bind(s_sock, &s_saddr, sizeof(struct net_sockaddr_in));
	test_listen(s_sock);

	prepare_sock_tls_v4(MY_IPV4_ADDR, ANY_PORT, &c_sock,
			    (struct net_sockaddr_in *)&c_saddr, NET_IPPROTO_TLS_1_2);
	test_config_psk(-1, c_sock);

	/* Override to MFL_512, then reset back to the global default before
	 * connecting, the handshake should reflect the reset, not the
	 * earlier override.
	 */
	mfl = ZSOCK_TLS_MFL_512;
	zassert_ok(zsock_setsockopt(c_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
				    &mfl, sizeof(mfl)), "setsockopt(MFL_512) failed (%d)", errno);

	mfl = ZSOCK_TLS_MFL_DEFAULT;
	zassert_ok(zsock_setsockopt(c_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_MAX_FRAGMENT_LENGTH,
				    &mfl, sizeof(mfl)),
		   "setsockopt(MFL_DEFAULT) failed (%d)", errno);

	test_data.sock = c_sock;
	test_data.peer_sock = &s_sock;
	test_data.addr = &s_saddr;
	k_work_init_delayable(&test_data.work, client_connect_work_handler);
	test_work_reschedule(&test_data.work, K_NO_WAIT);

	test_accept(s_sock, &accepted, &addr, &addrlen);
	test_work_wait(&test_data.work);
	test_close(accepted);

	/* CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN and CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN
	 * are set to 1500 in prj.conf, which auto-derives to MFL_1024.
	 */
	ssl = ztls_get_mbedtls_ssl_context(c_sock);
	zassert_not_null(ssl, "Failed to get mbedTLS context");
	zassert_equal(mbedtls_ssl_get_max_out_record_payload(ssl), 1024,
		      "MFL not reset to global default (1024)");
}

#define RELAY_CLIENT_SIDE_PORT 4246U
#define RELAY_SERVER_SIDE_PORT 4247U
#define RELAY_STACK_SIZE 2048U
#define RELAY_STOP_CHECK_MS 50U
#define RELAY_DROP_ALL INT_MAX

#define DTLS_RECORD_HEADER_LEN 13U

#define SERVER_HS_TIMEOUT_MIN_MS 100U
#define SERVER_HS_TWO_CLIENTS_MIN_MS 500U
#define SERVER_HS_TIMEOUT_MAX_MS 2000U
#define SERVER_HS_SHORT_MAX_MS 400U
#define CLIENT_HS_TIMEOUT_MIN_MS 5000U
#define CLIENT_HS_TIMEOUT_MAX_MS 10000U

#define RETRANSMIT_POLL_WINDOW_MS 8000U
#define RETRANSMIT_MAX_MS 1000U
#define TIMER_ONLY_POLL_WINDOW_MS 600U
#define CLIENT_DONE_MAX_MS 12000U
#define CLIENT_DONE_CHECK_MS 100U
#define TWO_CLIENTS_POLL_WINDOW_MS 2000U
#define TWO_CLIENTS_REPLY_WAIT_MS 1000U
#define TWO_POLLERS_POLL_WINDOW_MS 750U
#define HS_TIMEOUT_TEST_SESSIONS 6
#define SERVER_HELLO_CHECK_MS 10U

K_THREAD_STACK_DEFINE(relay_stack, RELAY_STACK_SIZE);
K_THREAD_STACK_DEFINE(second_client_stack, TLS_TEST_WORK_QUEUE_STACK_SIZE);

static struct {
	struct k_thread thread;
	bool started;
} second_client;

static struct {
	struct k_thread thread;
	bool started;
	atomic_t stop;
	atomic_t drop_left;
	atomic_t server_hellos;
	int client_side;
	int server_side;
	struct net_sockaddr_storage client_addr;
	net_socklen_t client_addrlen;
	struct net_sockaddr_storage server_addr;
	net_socklen_t server_addrlen;
} relay = {
	.client_side = -1,
	.server_side = -1,
};

static bool relay_is_server_hello(const uint8_t *buf, ssize_t len)
{
	return (len > (ssize_t)DTLS_RECORD_HEADER_LEN) &&
	       (buf[0] == MBEDTLS_SSL_MSG_HANDSHAKE) &&
	       (buf[DTLS_RECORD_HEADER_LEN] == MBEDTLS_SSL_HS_SERVER_HELLO);
}

static void relay_forward_to_server(uint8_t *buf, size_t size)
{
	ssize_t len;

	relay.client_addrlen = sizeof(relay.client_addr);
	len = zsock_recvfrom(relay.client_side, buf, size, ZSOCK_MSG_DONTWAIT,
			     net_sad(&relay.client_addr), &relay.client_addrlen);
	if (len < 0) {
		return;
	}

	(void)zsock_sendto(relay.server_side, buf, len, 0,
			   net_sad(&relay.server_addr), relay.server_addrlen);
}

static void relay_forward_to_client(uint8_t *buf, size_t size)
{
	ssize_t len;

	len = zsock_recv(relay.server_side, buf, size, ZSOCK_MSG_DONTWAIT);
	if (len < 0) {
		return;
	}

	if (relay_is_server_hello(buf, len)) {
		(void)atomic_inc(&relay.server_hellos);

		if (atomic_get(&relay.drop_left) > 0) {
			if (atomic_get(&relay.drop_left) != RELAY_DROP_ALL) {
				(void)atomic_dec(&relay.drop_left);
			}

			return;
		}
	}

	(void)zsock_sendto(relay.client_side, buf, len, 0,
			   net_sad(&relay.client_addr), relay.client_addrlen);
}

static void relay_thread_fn(void *p1, void *p2, void *p3)
{
	static uint8_t buf[1500];
	struct zsock_pollfd fds[2];

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	fds[0].fd = relay.client_side;
	fds[0].events = ZSOCK_POLLIN;
	fds[1].fd = relay.server_side;
	fds[1].events = ZSOCK_POLLIN;

	while (atomic_get(&relay.stop) == 0) {
		if (zsock_poll(fds, ARRAY_SIZE(fds), RELAY_STOP_CHECK_MS) <= 0) {
			continue;
		}

		if ((fds[0].revents & ZSOCK_POLLIN) != 0) {
			relay_forward_to_server(buf, sizeof(buf));
		}

		if ((fds[1].revents & ZSOCK_POLLIN) != 0) {
			relay_forward_to_client(buf, sizeof(buf));
		}
	}
}

static void relay_start(net_sa_family_t family, int drop, struct net_sockaddr *client_side_addr)
{
	struct net_sockaddr_storage server_side_addr = { 0 };
	net_socklen_t addrlen = family == NET_AF_INET6 ? sizeof(struct net_sockaddr_in6) :
							  sizeof(struct net_sockaddr_in);

	if (family == NET_AF_INET6) {
		prepare_sock_udp_v6(MY_IPV6_ADDR, RELAY_CLIENT_SIDE_PORT, &relay.client_side,
				    net_sin6(client_side_addr));
		prepare_sock_udp_v6(MY_IPV6_ADDR, RELAY_SERVER_SIDE_PORT, &relay.server_side,
				    net_sin6(net_sad(&server_side_addr)));
	} else {
		prepare_sock_udp_v4(MY_IPV4_ADDR, RELAY_CLIENT_SIDE_PORT, &relay.client_side,
				    net_sin(client_side_addr));
		prepare_sock_udp_v4(MY_IPV4_ADDR, RELAY_SERVER_SIDE_PORT, &relay.server_side,
				    net_sin(net_sad(&server_side_addr)));
	}

	(void)memcpy(&relay.server_addr, &server_side_addr, sizeof(server_side_addr));
	if (family == NET_AF_INET6) {
		net_sin6(net_sad(&relay.server_addr))->sin6_port = net_htons(SERVER_PORT);
	} else {
		net_sin(net_sad(&relay.server_addr))->sin_port = net_htons(SERVER_PORT);
	}

	relay.server_addrlen = addrlen;
	test_bind(relay.client_side, client_side_addr, addrlen);
	test_bind(relay.server_side, net_sad(&server_side_addr), addrlen);

	(void)atomic_set(&relay.stop, 0);
	(void)atomic_set(&relay.drop_left, drop);
	(void)atomic_set(&relay.server_hellos, 0);

	(void)k_thread_create(&relay.thread, relay_stack, K_THREAD_STACK_SIZEOF(relay_stack),
			      relay_thread_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	relay.started = true;
}

static void relay_stop(void)
{
	if (relay.started) {
		(void)atomic_set(&relay.stop, 1);
		(void)k_thread_join(&relay.thread, K_FOREVER);
		relay.started = false;
	}

	if (relay.client_side >= 0) {
		test_close(relay.client_side);
		relay.client_side = -1;
	}

	if (relay.server_side >= 0) {
		test_close(relay.server_side);
		relay.server_side = -1;
	}
}

struct client_handshake_data {
	struct k_work_delayable work;
	struct k_sem done;
	int sock;
	struct net_sockaddr *addr;
	ssize_t sent;
};

static void client_handshake_send(struct client_handshake_data *data)
{
	uint8_t tx_buf = 0;

	data->sent = -1;

	if (zsock_connect(data->sock, data->addr, data->addr->sa_family == NET_AF_INET ?
			  sizeof(struct net_sockaddr_in) : sizeof(struct net_sockaddr_in6)) == 0) {
		data->sent = zsock_send(data->sock, &tx_buf, sizeof(tx_buf), 0);
	}

	k_sem_give(&data->done);
}

static void client_handshake_send_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct client_handshake_data *data =
		CONTAINER_OF(dwork, struct client_handshake_data, work);

	client_handshake_send(data);
}

static void second_client_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	client_handshake_send(p1);
}

static void second_client_stop(void)
{
	if (second_client.started) {
		(void)k_thread_join(&second_client.thread, K_FOREVER);
		second_client.started = false;
	}
}

static void set_hs_timeouts(int sock, uint32_t min_ms, uint32_t max_ms)
{
	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MIN,
				    &min_ms, sizeof(min_ms)));
	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MAX,
				    &max_ms, sizeof(max_ms)));
}

static void prepare_dtls_client(net_sa_family_t family, int *sock)
{
	struct net_sockaddr_storage c_saddr = { 0 };
	int on_connect = 0;

	if (family == NET_AF_INET6) {
		prepare_sock_dtls_v6(MY_IPV6_ADDR, ANY_PORT, sock, net_sin6(net_sad(&c_saddr)),
				     NET_IPPROTO_DTLS_1_2);
	} else {
		prepare_sock_dtls_v4(MY_IPV4_ADDR, ANY_PORT, sock, net_sin(net_sad(&c_saddr)),
				     NET_IPPROTO_DTLS_1_2);
	}

	test_config_psk(-1, *sock);

	zassert_ok(zsock_setsockopt(*sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_HANDSHAKE_ON_CONNECT,
				    &on_connect, sizeof(on_connect)));
	set_hs_timeouts(*sock, CLIENT_HS_TIMEOUT_MIN_MS, CLIENT_HS_TIMEOUT_MAX_MS);
}

static void dtls_relay_prepare(net_sa_family_t family, int drop, uint32_t server_hs_min_ms,
			       struct client_handshake_data *data,
			       struct net_sockaddr *relay_addr)
{
	struct net_sockaddr_storage s_saddr = { 0 };
	net_socklen_t addrlen = family == NET_AF_INET6 ? sizeof(struct net_sockaddr_in6) :
							  sizeof(struct net_sockaddr_in);
	int role = ZSOCK_TLS_DTLS_ROLE_SERVER;

	if (family == NET_AF_INET6) {
		prepare_sock_dtls_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock,
				     net_sin6(net_sad(&s_saddr)), NET_IPPROTO_DTLS_1_2);
	} else {
		prepare_sock_dtls_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock,
				     net_sin(net_sad(&s_saddr)), NET_IPPROTO_DTLS_1_2);
	}

	test_config_psk(s_sock, -1);
	prepare_dtls_client(family, &c_sock);

	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_ROLE,
				    &role, sizeof(role)));
	set_hs_timeouts(s_sock, server_hs_min_ms, SERVER_HS_TIMEOUT_MAX_MS);

	test_bind(s_sock, net_sad(&s_saddr), addrlen);

	relay_start(family, drop, relay_addr);

	(void)k_sem_init(&data->done, 0, 1);
	data->sock = c_sock;
	data->addr = relay_addr;
	k_work_init_delayable(&data->work, client_handshake_send_work_handler);
	test_work_reschedule(&data->work, K_NO_WAIT);
}

static void dtls_server_poll_once(int timeout_ms)
{
	struct zsock_pollfd fds[1];
	uint8_t rx_buf;

	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	if ((zsock_poll(fds, 1, timeout_ms) > 0) && ((fds[0].revents & ZSOCK_POLLIN) != 0)) {
		(void)zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	}
}

static void dtls_server_drive_until_done(struct k_sem *done)
{
	int64_t start = k_uptime_get();

	while (k_sem_take(done, K_NO_WAIT) != 0) {
		if (k_uptime_get() - start > (int64_t)CLIENT_DONE_MAX_MS) {
			break;
		}

		dtls_server_poll_once(CLIENT_DONE_CHECK_MS);
	}
}

static void dtls_relay_drive_until_client_done(struct client_handshake_data *data)
{
	dtls_server_drive_until_done(&data->done);
	test_work_wait(&data->work);
}

static void second_client_run(struct client_handshake_data *data, int sock,
			      struct net_sockaddr *addr)
{
	(void)k_sem_init(&data->done, 0, 1);
	data->sock = sock;
	data->addr = addr;
	(void)k_thread_create(&second_client.thread, second_client_stack,
			      K_THREAD_STACK_SIZEOF(second_client_stack), second_client_thread_fn,
			      data, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	second_client.started = true;
	dtls_server_drive_until_done(&data->done);
	second_client_stop();
}

static void test_dtls_server_poll_retransmits(net_sa_family_t family)
{
	struct client_handshake_data data;
	struct net_sockaddr_storage relay_addr = { 0 };
	struct zsock_pollfd fds[1];
	int64_t start;
	int64_t elapsed = 0;
	short revents = 0;
	ssize_t received = -1;
	uint8_t rx_buf;
	int ret = 0;

	dtls_relay_prepare(family, 1, SERVER_HS_TIMEOUT_MIN_MS, &data, net_sad(&relay_addr));

	start = k_uptime_get();
	while ((ret == 0) && (elapsed < (int64_t)RETRANSMIT_POLL_WINDOW_MS)) {
		fds[0].fd = s_sock;
		fds[0].events = ZSOCK_POLLIN;
		ret = zsock_poll(fds, 1, (int64_t)RETRANSMIT_POLL_WINDOW_MS - elapsed);
		elapsed = k_uptime_get() - start;
	}

	if (ret > 0) {
		revents = fds[0].revents;
	}

	if ((revents & ZSOCK_POLLIN) != 0) {
		received = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	}

	dtls_relay_drive_until_client_done(&data);

	zexpect_true(elapsed < (int64_t)RETRANSMIT_MAX_MS,
		     "server poll() returned after %lld ms, revents 0x%x", (long long)elapsed,
		     revents);
	zexpect_equal(revents, ZSOCK_POLLIN, "unexpected revents 0x%x", revents);
	zexpect_equal(received, sizeof(rx_buf), "recv() failed");
	zexpect_equal(data.sent, sizeof(rx_buf), "client send() failed");
}

ZTEST(net_socket_tls, test_v4_dtls_server_poll_retransmits)
{
	test_dtls_server_poll_retransmits(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_poll_retransmits)
{
	test_dtls_server_poll_retransmits(NET_AF_INET6);
}

static void test_dtls_server_poll_timer_no_pollin(net_sa_family_t family)
{
	struct client_handshake_data data;
	struct net_sockaddr_storage relay_addr = { 0 };
	struct zsock_pollfd fds[1];
	atomic_val_t server_hellos;
	short revents;
	int ret;

	dtls_relay_prepare(family, RELAY_DROP_ALL, SERVER_HS_TIMEOUT_MIN_MS, &data,
			   net_sad(&relay_addr));

	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	ret = zsock_poll(fds, 1, TIMER_ONLY_POLL_WINDOW_MS);
	revents = fds[0].revents;
	server_hellos = atomic_get(&relay.server_hellos);

	(void)atomic_set(&relay.drop_left, 0);
	dtls_relay_drive_until_client_done(&data);

	zexpect_equal(ret, 0, "poll() reported an event, revents 0x%x", revents);
	zexpect_true(server_hellos >= 2, "server sent %ld ServerHello flights",
		     (long)server_hellos);
}

ZTEST(net_socket_tls, test_v4_dtls_server_poll_timer_no_pollin)
{
	test_dtls_server_poll_timer_no_pollin(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_poll_timer_no_pollin)
{
	test_dtls_server_poll_timer_no_pollin(NET_AF_INET6);
}

static void test_dtls_server_poll_timer_two_clients(net_sa_family_t family)
{
	struct client_handshake_data data_hs;
	struct client_handshake_data data_est;
	struct net_sockaddr_storage relay_addr = { 0 };
	struct zsock_pollfd fds[1];
	int64_t start;
	atomic_val_t server_hellos;
	ssize_t reply_sent;
	ssize_t reply_received = -1;
	int reply_errno = 0;
	uint8_t tx_buf = 0;
	uint8_t rx_buf;

	prepare_dtls_client(family, &c_sock_2);
	dtls_relay_prepare(family, 1, SERVER_HS_TWO_CLIENTS_MIN_MS, &data_hs,
			   net_sad(&relay_addr));

	start = k_uptime_get();
	while ((atomic_get(&relay.server_hellos) == 0) &&
	       (k_uptime_get() - start <= (int64_t)CLIENT_DONE_MAX_MS)) {
		dtls_server_poll_once(SERVER_HELLO_CHECK_MS);
	}

	second_client_run(&data_est, c_sock_2, net_sad(&relay.server_addr));
	(void)atomic_set(&relay.drop_left, RELAY_DROP_ALL);

	start = k_uptime_get();
	while ((atomic_get(&relay.server_hellos) < 2) &&
	       (k_uptime_get() - start < (int64_t)TWO_CLIENTS_POLL_WINDOW_MS)) {
		dtls_server_poll_once(CLIENT_DONE_CHECK_MS);
	}

	server_hellos = atomic_get(&relay.server_hellos);

	reply_sent = zsock_send(s_sock, &tx_buf, sizeof(tx_buf), 0);
	if (reply_sent < 0) {
		reply_errno = errno;
	}

	fds[0].fd = c_sock_2;
	fds[0].events = ZSOCK_POLLIN;
	if (zsock_poll(fds, 1, TWO_CLIENTS_REPLY_WAIT_MS) > 0) {
		reply_received = zsock_recv(c_sock_2, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	}

	(void)atomic_set(&relay.drop_left, 0);
	dtls_relay_drive_until_client_done(&data_hs);

	zexpect_equal(data_est.sent, 1, "established client send() failed");
	zexpect_true(server_hellos >= 2, "server sent %ld ServerHello flights",
		     (long)server_hellos);
	zexpect_equal(reply_sent, sizeof(tx_buf), "server send() failed, errno %d", reply_errno);
	zexpect_equal(reply_received, sizeof(rx_buf), "established client recv() failed");
	zexpect_equal(data_hs.sent, 1, "handshaking client send() failed");
}

ZTEST(net_socket_tls, test_v4_dtls_server_poll_timer_two_clients)
{
	test_dtls_server_poll_timer_two_clients(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_poll_timer_two_clients)
{
	test_dtls_server_poll_timer_two_clients(NET_AF_INET6);
}

static void test_dtls_server_poll_timer_hs_timeout(net_sa_family_t family)
{
	struct client_handshake_data data_hs;
	struct client_handshake_data data_first;
	struct client_handshake_data data_last;
	struct net_sockaddr_storage relay_addr = { 0 };
	struct zsock_pollfd fds[1];
	int64_t start;
	uint32_t sessions;
	uint32_t sessions_after;
	ssize_t reply_sent;
	ssize_t reply_received = -1;
	int reply_errno = 0;
	uint8_t tx_buf = 0;
	uint8_t rx_buf;

	if (CONFIG_NET_SOCKETS_TLS_MAX_SESSION_CONTEXTS < HS_TIMEOUT_TEST_SESSIONS) {
		ztest_test_skip();
	}

	prepare_dtls_client(family, &c_sock_2);
	prepare_dtls_client(family, &c_sock_3);
	dtls_relay_prepare(family, RELAY_DROP_ALL, SERVER_HS_TIMEOUT_MIN_MS, &data_hs,
			   net_sad(&relay_addr));
	set_hs_timeouts(s_sock, SERVER_HS_TIMEOUT_MIN_MS, SERVER_HS_SHORT_MAX_MS);

	start = k_uptime_get();
	while ((atomic_get(&relay.server_hellos) == 0) &&
	       (k_uptime_get() - start <= (int64_t)CLIENT_DONE_MAX_MS)) {
		dtls_server_poll_once(SERVER_HELLO_CHECK_MS);
	}

	second_client_run(&data_first, c_sock_3, net_sad(&relay.server_addr));
	second_client_run(&data_last, c_sock_2, net_sad(&relay.server_addr));
	sessions = ztls_get_session_count();

	start = k_uptime_get();
	while ((ztls_get_session_count() == sessions) &&
	       (k_uptime_get() - start < (int64_t)TWO_CLIENTS_POLL_WINDOW_MS)) {
		dtls_server_poll_once(CLIENT_DONE_CHECK_MS);
	}

	sessions_after = ztls_get_session_count();

	reply_sent = zsock_send(s_sock, &tx_buf, sizeof(tx_buf), 0);
	if (reply_sent < 0) {
		reply_errno = errno;
	}

	fds[0].fd = c_sock_2;
	fds[0].events = ZSOCK_POLLIN;
	if (zsock_poll(fds, 1, TWO_CLIENTS_REPLY_WAIT_MS) > 0) {
		reply_received = zsock_recv(c_sock_2, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	}

	(void)atomic_set(&relay.drop_left, 0);
	dtls_relay_drive_until_client_done(&data_hs);

	zexpect_equal(data_first.sent, 1, "first established client send() failed");
	zexpect_equal(data_last.sent, 1, "last established client send() failed");
	zexpect_equal(sessions_after, sessions - 1U, "handshake did not end, %u of %u sessions",
		      sessions_after, sessions);
	zexpect_equal(reply_sent, sizeof(tx_buf), "server send() failed, errno %d", reply_errno);
	zexpect_equal(reply_received, sizeof(rx_buf), "last established client recv() failed");
	zexpect_equal(data_hs.sent, 1, "handshaking client send() failed");
}

ZTEST(net_socket_tls, test_v4_dtls_server_poll_timer_hs_timeout)
{
	test_dtls_server_poll_timer_hs_timeout(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_poll_timer_hs_timeout)
{
	test_dtls_server_poll_timer_hs_timeout(NET_AF_INET6);
}

static void blocked_poller_thread_fn(void *p1, void *p2, void *p3)
{
	struct zsock_pollfd *pfd = p1;
	int *ret = p2;

	ARG_UNUSED(p3);

	*ret = zsock_poll(pfd, 1, TWO_POLLERS_POLL_WINDOW_MS);
}

static void test_dtls_server_poll_timer_two_pollers(net_sa_family_t family)
{
	struct client_handshake_data data;
	struct net_sockaddr_storage relay_addr = { 0 };
	struct zsock_pollfd blocked_fds[1];
	struct zsock_pollfd fds[1];
	int64_t start;
	atomic_val_t server_hellos;
	atomic_val_t server_hellos_after;
	int blocked_ret = -1;
	int ret;

	dtls_relay_prepare(family, RELAY_DROP_ALL, SERVER_HS_TWO_CLIENTS_MIN_MS, &data,
			   net_sad(&relay_addr));

	start = k_uptime_get();
	while ((atomic_get(&relay.server_hellos) == 0) &&
	       (k_uptime_get() - start <= (int64_t)CLIENT_DONE_MAX_MS)) {
		dtls_server_poll_once(SERVER_HELLO_CHECK_MS);
	}

	blocked_fds[0].fd = s_sock;
	blocked_fds[0].events = ZSOCK_POLLIN;
	(void)k_thread_create(&second_client.thread, second_client_stack,
			      K_THREAD_STACK_SIZEOF(second_client_stack), blocked_poller_thread_fn,
			      blocked_fds, &blocked_ret, NULL, CONFIG_ZTEST_THREAD_PRIORITY - 1, 0,
			      K_NO_WAIT);
	second_client.started = true;
	k_yield();

	server_hellos = atomic_get(&relay.server_hellos);
	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN | ZSOCK_POLLOUT;
	ret = zsock_poll(fds, 1, 0);

	second_client_stop();
	server_hellos_after = atomic_get(&relay.server_hellos);

	(void)atomic_set(&relay.drop_left, 0);
	dtls_relay_drive_until_client_done(&data);

	zexpect_equal(ret, 1, "poll() returned %d", ret);
	zexpect_equal(fds[0].revents, ZSOCK_POLLOUT, "unexpected revents 0x%x", fds[0].revents);
	zexpect_true(server_hellos_after > server_hellos,
		     "no ServerHello resent while another thread polled, %ld flights",
		     (long)server_hellos_after);
	zexpect_equal(blocked_ret, 0, "blocked poll() returned %d, revents 0x%x", blocked_ret,
		      blocked_fds[0].revents);
	zexpect_equal(data.sent, 1, "client send() failed");
}

ZTEST(net_socket_tls, test_v4_dtls_server_poll_timer_two_pollers)
{
	test_dtls_server_poll_timer_two_pollers(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_poll_timer_two_pollers)
{
	test_dtls_server_poll_timer_two_pollers(NET_AF_INET6);
}

static void test_dtls_server_full_poll_set(net_sa_family_t family)
{
	struct zsock_pollfd fds[CONFIG_ZVFS_POLL_MAX];
	struct net_sockaddr_storage s_saddr = { 0 };
	net_socklen_t addrlen = family == NET_AF_INET6 ? sizeof(struct net_sockaddr_in6) :
							  sizeof(struct net_sockaddr_in);
	int role = ZSOCK_TLS_DTLS_ROLE_SERVER;
	bool opened = true;
	int ret;
	int err;

	if (family == NET_AF_INET6) {
		prepare_sock_dtls_v6(MY_IPV6_ADDR, SERVER_PORT, &s_sock,
				     net_sin6(net_sad(&s_saddr)), NET_IPPROTO_DTLS_1_2);
	} else {
		prepare_sock_dtls_v4(MY_IPV4_ADDR, SERVER_PORT, &s_sock,
				     net_sin(net_sad(&s_saddr)), NET_IPPROTO_DTLS_1_2);
	}

	zassert_ok(zsock_setsockopt(s_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_ROLE,
				    &role, sizeof(role)));
	test_bind(s_sock, net_sad(&s_saddr), addrlen);

	fds[0].fd = s_sock;
	fds[0].events = ZSOCK_POLLIN;
	for (size_t i = 1U; i < ARRAY_SIZE(fds); i++) {
		fds[i].fd = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
		fds[i].events = ZSOCK_POLLIN;
		if (fds[i].fd < 0) {
			opened = false;
		}
	}

	errno = 0;
	ret = zsock_poll(fds, ARRAY_SIZE(fds), 0);
	err = errno;

	for (size_t i = 1U; i < ARRAY_SIZE(fds); i++) {
		if (fds[i].fd >= 0) {
			(void)zsock_close(fds[i].fd);
		}
	}

	zexpect_true(opened, "a UDP socket of the poll set was not created");
	zexpect_false((ret < 0) && (err == ENOMEM), "poll() of a full set failed with ENOMEM");
	zexpect_equal(ret, 0, "poll() returned %d, errno %d", ret, err);
}

ZTEST(net_socket_tls, test_v4_dtls_server_full_poll_set)
{
	test_dtls_server_full_poll_set(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_full_poll_set)
{
	test_dtls_server_full_poll_set(NET_AF_INET6);
}

static void test_dtls_server_full_set_retransmits(net_sa_family_t family)
{
	struct client_handshake_data data;
	struct net_sockaddr_storage relay_addr = { 0 };
	struct zsock_pollfd fds[CONFIG_ZVFS_POLL_MAX];
	const size_t server = ARRAY_SIZE(fds) - 1U;
	bool opened = true;
	int64_t start;
	int64_t elapsed = 0;
	short revents = 0;
	ssize_t received = -1;
	uint8_t rx_buf;
	int ret = 0;

	dtls_relay_prepare(family, 1, SERVER_HS_TIMEOUT_MIN_MS, &data, net_sad(&relay_addr));

	for (size_t i = 0U; i < server; i++) {
		fds[i].fd = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
		if (fds[i].fd < 0) {
			opened = false;
		}
	}

	start = k_uptime_get();
	while ((ret == 0) && (elapsed < (int64_t)RETRANSMIT_POLL_WINDOW_MS)) {
		for (size_t i = 0U; i < ARRAY_SIZE(fds); i++) {
			fds[i].events = ZSOCK_POLLIN;
		}

		fds[server].fd = s_sock;
		ret = zsock_poll(fds, ARRAY_SIZE(fds),
				 (int64_t)RETRANSMIT_POLL_WINDOW_MS - elapsed);
		elapsed = k_uptime_get() - start;
	}

	if (ret > 0) {
		revents = fds[server].revents;
	}

	if ((revents & ZSOCK_POLLIN) != 0) {
		received = zsock_recv(s_sock, &rx_buf, sizeof(rx_buf), ZSOCK_MSG_DONTWAIT);
	}

	dtls_relay_drive_until_client_done(&data);

	for (size_t i = 0U; i < server; i++) {
		if (fds[i].fd >= 0) {
			(void)zsock_close(fds[i].fd);
		}
	}

	zexpect_true(opened, "a UDP socket of the poll set was not created");
	zexpect_true(elapsed < (int64_t)RETRANSMIT_MAX_MS,
		     "server poll() returned after %lld ms, revents 0x%x", (long long)elapsed,
		     revents);
	zexpect_equal(revents, ZSOCK_POLLIN, "unexpected revents 0x%x", revents);
	zexpect_equal(received, sizeof(rx_buf), "recv() failed");
	zexpect_equal(data.sent, sizeof(rx_buf), "client send() failed");
}

ZTEST(net_socket_tls, test_v4_dtls_server_full_set_retransmits)
{
	test_dtls_server_full_set_retransmits(NET_AF_INET);
}

ZTEST(net_socket_tls, test_v6_dtls_server_full_set_retransmits)
{
	test_dtls_server_full_set_retransmits(NET_AF_INET6);
}

static void *tls_tests_setup(void)
{
	k_work_queue_init(&tls_test_work_queue);
	k_work_queue_start(&tls_test_work_queue, tls_test_work_queue_stack,
			   K_THREAD_STACK_SIZEOF(tls_test_work_queue_stack),
			   K_LOWEST_APPLICATION_THREAD_PRIO, NULL);

	return NULL;
}

static void tls_tests_after(void *arg)
{
	ARG_UNUSED(arg);

	if (stopper_started) {
		(void)test_wait_stopper();
		stopper_started = false;
	}

	if (reopened_sock >= 0) {
		test_close(reopened_sock);
		reopened_sock = -1;
	}

	relay_stop();
	second_client_stop();
	test_sockets_close();
}

ZTEST_SUITE(net_socket_tls, NULL, tls_tests_setup, NULL, tls_tests_after, NULL);
