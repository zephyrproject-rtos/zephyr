/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/mgmt/mcumgr/transport/smp_udp.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/ztest.h>

/* The server certificate is self-signed: it is also the CA, and a client that
 * holds the same certificate and key is a client the server trusts.
 */
static const unsigned char certificate[] = {
#include "echo-apps-cert.der.inc"
};

static const unsigned char private_key[] = {
#include "echo-apps-key.der.inc"
};

/* Tags of the client: what it trusts, and what it presents. */
#define CLIENT_CA_TAG   10
#define CLIENT_CERT_TAG 11

/* SMP echo request: header, then {"d": "hi"}. */
static const uint8_t echo_request[] = {0x02, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00,
				       0x00, 0xa1, 0x61, 0x64, 0x62, 0x68, 0x69};
/* The response: a write response header, then {"r": "hi"} as an indefinite-length map. */
static const uint8_t echo_reply[] = {0x03, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x00,
				     0xbf, 0x61, 0x72, 0x62, 0x68, 0x69, 0xff};

/* Open a DTLS client socket to the transport. */
static int client_connect(bool with_certificate)
{
	struct net_sockaddr_in server = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(CONFIG_MCUMGR_TRANSPORT_UDP_PORT),
	};
	sec_tag_t tags[] = {CLIENT_CA_TAG, CLIENT_CERT_TAG};
	struct zsock_timeval timeout = {.tv_sec = 2};
	int verify = ZSOCK_TLS_PEER_VERIFY_NONE;
	int sock;
	int ret;

	zassert_ok(net_addr_pton(NET_AF_INET, "127.0.0.1", &server.sin_addr));

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM,
			    IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS) ? NET_IPPROTO_DTLS_1_2
									 : NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket: %d", errno);

	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)) {
		zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, tags,
					    with_certificate ? sizeof(tags) : sizeof(tags[0])));
		zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY, &verify,
					    sizeof(verify)));
	}
	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
				    sizeof(timeout)));

	ret = zsock_connect(sock, (struct net_sockaddr *)&server, sizeof(server));
	if (ret < 0) {
		ret = -errno;
		(void)zsock_close(sock);
		return ret;
	}

	return sock;
}

static void expect_echo(int sock)
{
	uint8_t reply[64];
	ssize_t len;

	zassert_equal(zsock_send(sock, echo_request, sizeof(echo_request), 0),
		      (ssize_t)sizeof(echo_request), "send: %d", errno);

	len = zsock_recv(sock, reply, sizeof(reply), 0);
	zassert_equal(len, (ssize_t)sizeof(echo_reply), "recv: %d (%d)", (int)len, errno);
	zassert_mem_equal(reply, echo_reply, sizeof(echo_reply));
}

ZTEST(transport_udp_dtls, test_client_with_certificate)
{
	int sock;

	Z_TEST_SKIP_IFNDEF(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS);
	sock = client_connect(true);
	zassert_true(sock >= 0, "connect: %d", sock);
	expect_echo(sock);
	zassert_ok(zsock_close(sock));
}

ZTEST(transport_udp_dtls, test_client_without_certificate)
{
	int sock;

	Z_TEST_SKIP_IFNDEF(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS);
	sock = client_connect(false);
	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_CLIENT_AUTH)) {
		zassert_true(sock < 0, "a client without a certificate was accepted");
		return;
	}

	zassert_true(sock >= 0, "connect: %d", sock);
	expect_echo(sock);
	zassert_ok(zsock_close(sock));
}

static int64_t stop_duration_ms;
static K_THREAD_STACK_DEFINE(stop_stack, 2048);
static struct k_thread stop_thread;

static void stop_fn(void *p1, void *p2, void *p3)
{
	int64_t start = k_uptime_get();

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)smp_udp_close();
	stop_duration_ms = k_uptime_get() - start;
}

static void stop_begin(int prio)
{
	k_thread_create(&stop_thread, stop_stack, K_THREAD_STACK_SIZEOF(stop_stack), stop_fn,
			NULL, NULL, NULL, prio, 0, K_NO_WAIT);
}

static void stop_end(k_timeout_t budget)
{
	int ret = k_thread_join(&stop_thread, budget);

	if (ret != 0) {
		k_thread_abort(&stop_thread);
	}
	zassert_ok(ret, "the transport did not stop: %d", ret);
}

static void stop_transport(void)
{
	stop_begin(k_thread_priority_get(k_current_get()));
	stop_end(K_MSEC(500));
}

static void start_transport(void)
{
	zassert_ok(smp_udp_open());
	k_sleep(K_MSEC(100));
}

static void check_echo_ipv6(void)
{
	struct net_sockaddr_in6 server = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(CONFIG_MCUMGR_TRANSPORT_UDP_PORT),
		.sin6_addr = NET_IN6ADDR_LOOPBACK_INIT,
	};
	struct zsock_timeval timeout = {.tv_sec = 2};
	int sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);

	zassert_true(sock >= 0, "socket: %d", errno);
	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
				    sizeof(timeout)));
	zassert_ok(zsock_connect(sock, (struct net_sockaddr *)&server, sizeof(server)));
	expect_echo(sock);
	zassert_ok(zsock_close(sock));
}

static void check_echo(void)
{
	int sock = client_connect(true);

	zassert_true(sock >= 0, "connect: %d", sock);
	expect_echo(sock);
	zassert_ok(zsock_close(sock));

	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_IPV6)) {
		check_echo_ipv6();
	}
}

ZTEST(transport_udp_dtls, test_stop_idle)
{
	for (int i = 0; i < CONFIG_NET_SOCKETS_TLS_MAX_CONTEXTS + 1; i++) {
		stop_transport();
		start_transport();
	}

	check_echo();
}

ZTEST(transport_udp_dtls, test_stop_after_start)
{
	stop_transport();
	zassert_ok(smp_udp_open());
	stop_transport();

	start_transport();
	check_echo();
}

ZTEST(transport_udp_dtls, test_stop_without_network)
{
	struct net_if *iface = net_if_get_default();

	stop_transport();
	zassert_ok(net_if_down(iface));
	start_transport();
	stop_transport();
	zassert_ok(net_if_up(iface));

	start_transport();
	check_echo();
}

ZTEST(transport_udp_dtls, test_stop_after_handshake)
{
	int sock;

	Z_TEST_SKIP_IFNDEF(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS);
	sock = client_connect(true);
	zassert_true(sock >= 0, "connect: %d", sock);

	stop_transport();
	zassert_ok(zsock_close(sock));

	start_transport();
	check_echo();
}

enum hook {
	HOOK_NONE,
	HOOK_BIND,
	HOOK_RECV,
	HOOK_POLL,
};

static atomic_t hook_point = ATOMIC_INIT(HOOK_NONE);
static K_SEM_DEFINE(hook_reached, 0, 1);
static K_SEM_DEFINE(hook_release, 0, 1);
static int server_sock = -1;
static atomic_t fail_shutdown;

int __real_z_impl_zsock_bind(int sock, const struct net_sockaddr *addr, net_socklen_t addrlen);
ssize_t __real_z_impl_zsock_recvfrom(int sock, void *buf, size_t max_len, int flags,
				     struct net_sockaddr *src_addr, net_socklen_t *addrlen);
int __real_z_impl_k_poll(struct k_poll_event *events, int num_events, k_timeout_t timeout);
int __real_z_impl_zsock_shutdown(int sock, int how);

static bool in_receive_thread(void)
{
	const char *name = k_thread_name_get(k_current_get());

	return name != NULL && strcmp(name, "smp_udp4") == 0;
}

static bool hook_take(enum hook point)
{
	return in_receive_thread() && atomic_cas(&hook_point, point, HOOK_NONE);
}

static void hook_park(void)
{
	k_sem_give(&hook_reached);
	(void)k_sem_take(&hook_release, K_FOREVER);
}

static void hook_arm(enum hook point)
{
	k_sem_reset(&hook_reached);
	k_sem_reset(&hook_release);
	(void)atomic_set(&hook_point, point);
}

int __wrap_z_impl_zsock_bind(int sock, const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	bool park = hook_take(HOOK_BIND);
	int ret = __real_z_impl_zsock_bind(sock, addr, addrlen);

	if (park) {
		hook_park();
	}

	return ret;
}

ssize_t __wrap_z_impl_zsock_recvfrom(int sock, void *buf, size_t max_len, int flags,
				     struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	if (flags == 0 && in_receive_thread()) {
		server_sock = sock;
	}

	if (hook_take(HOOK_RECV)) {
		hook_park();
	}

	return __real_z_impl_zsock_recvfrom(sock, buf, max_len, flags, src_addr, addrlen);
}

int __wrap_z_impl_k_poll(struct k_poll_event *events, int num_events, k_timeout_t timeout)
{
	if (K_TIMEOUT_EQ(timeout, K_FOREVER) && hook_take(HOOK_POLL)) {
		hook_park();
	}

	return __real_z_impl_k_poll(events, num_events, timeout);
}

int __wrap_z_impl_zsock_shutdown(int sock, int how)
{
	if (atomic_cas(&fail_shutdown, 1, 0)) {
		errno = ENOTSUP;
		return -1;
	}

	return __real_z_impl_zsock_shutdown(sock, how);
}

static void stop_at_hook(enum hook point, k_timeout_t hold)
{
	stop_transport();
	hook_arm(point);
	zassert_ok(smp_udp_open());
	zassert_ok(k_sem_take(&hook_reached, K_SECONDS(1)), "the transport did not reach the hook");

	stop_begin(k_thread_priority_get(k_current_get()) - 1);
	k_sleep(hold);
	k_sem_give(&hook_release);
	stop_end(K_MSEC(500));

	start_transport();
	check_echo();
}

ZTEST(transport_udp_dtls, test_stop_before_publish)
{
	stop_at_hook(HOOK_BIND, K_MSEC(1500));
}

ZTEST(transport_udp_dtls, test_stop_before_receive)
{
	stop_at_hook(HOOK_RECV, K_NO_WAIT);
}

ZTEST(transport_udp_dtls, test_stop_before_wait)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS);
	stop_at_hook(HOOK_POLL, K_NO_WAIT);
}

ZTEST(transport_udp_dtls, test_stop_without_shutdown)
{
	stop_transport();
	start_transport();

	(void)atomic_set(&fail_shutdown, 1);
	stop_transport();

	start_transport();
	check_echo();
}

static void busy_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_busy_wait(USEC_PER_MSEC * 1500);
}

static void send_datagram(void)
{
	struct net_sockaddr_in server = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(CONFIG_MCUMGR_TRANSPORT_UDP_PORT),
	};
	int sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);

	zassert_true(sock >= 0, "socket: %d", errno);
	zassert_ok(net_addr_pton(NET_AF_INET, "127.0.0.1", &server.sin_addr));
	zassert_equal(zsock_sendto(sock, echo_request, sizeof(echo_request), 0,
				   (struct net_sockaddr *)&server, sizeof(server)),
		      (ssize_t)sizeof(echo_request), "sendto: %d", errno);
	zassert_ok(zsock_close(sock));
}

ZTEST(transport_udp_dtls, test_stop_when_thread_is_starved)
{
	static K_THREAD_STACK_DEFINE(busy_stack, 1024);
	static struct k_thread busy_thread;
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	int prio = k_thread_priority_get(k_current_get());

	zassert_not_null(zvfs_get_fd_obj_and_vtable(server_sock, &vtable, &lock));

	zassert_ok(k_mutex_lock(lock, K_FOREVER));
	send_datagram();
	k_sleep(K_MSEC(10));
	stop_begin(prio - 2);
	k_sleep(K_MSEC(10));
	k_thread_create(&busy_thread, busy_stack, K_THREAD_STACK_SIZEOF(busy_stack), busy_fn,
			NULL, NULL, NULL, prio - 1, 0, K_NO_WAIT);
	zassert_ok(k_mutex_unlock(lock));
	stop_end(K_SECONDS(3));
	zassert_true(stop_duration_ms >= 1000, "the transport did not wait for its thread: %lld ms",
		     stop_duration_ms);
	zassert_ok(k_thread_join(&busy_thread, K_SECONDS(3)));

	start_transport();
	check_echo();
}

static void *suite_setup(void)
{
#if defined(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)
	zassert_ok(tls_credential_add(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_TLS_TAG,
				      TLS_CREDENTIAL_PUBLIC_CERTIFICATE, certificate,
				      sizeof(certificate)));
	zassert_ok(tls_credential_add(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_TLS_TAG,
				      TLS_CREDENTIAL_PRIVATE_KEY, private_key,
				      sizeof(private_key)));

	/* With client authentication the transport refuses to start without the CA. */
	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_CLIENT_AUTH)) {
		zassert_equal(smp_udp_open(), -ENOENT, "started without a CA certificate");
	}

	zassert_ok(tls_credential_add(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_TLS_TAG,
				      TLS_CREDENTIAL_CA_CERTIFICATE, certificate,
				      sizeof(certificate)));
#else
	stop_transport();
#endif

	zassert_ok(tls_credential_add(CLIENT_CA_TAG, TLS_CREDENTIAL_CA_CERTIFICATE, certificate,
				      sizeof(certificate)));
	zassert_ok(tls_credential_add(CLIENT_CERT_TAG, TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
				      certificate, sizeof(certificate)));
	zassert_ok(tls_credential_add(CLIENT_CERT_TAG, TLS_CREDENTIAL_PRIVATE_KEY, private_key,
				      sizeof(private_key)));

	zassert_ok(smp_udp_open());
	/* Let the transport thread bind its socket. */
	k_sleep(K_MSEC(100));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	/* Let the server finish with the session of the previous test. */
	k_sleep(K_MSEC(100));
}

ZTEST_SUITE(transport_udp_dtls, NULL, suite_setup, before, NULL, NULL);
