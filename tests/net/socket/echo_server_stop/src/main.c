/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#include "common.h"
#include "stop_wraps.h"

#define IPV4_PEER "127.0.0.1:4242"
#define IPV6_PEER "[::1]:4242"
#define SETTLE_MS 100U
#define STOP_MS (CONFIG_NET_SOCKET_MAX_SEND_WAIT + 2 * MSEC_PER_SEC)

int echo_server_main(void);

extern const k_tid_t udp4_thread_id;
extern const k_tid_t udp6_thread_id;
extern const k_tid_t tcp4_thread_id;
extern const k_tid_t tcp6_thread_id;

void __real_quit(void);
void __wrap_quit(void);

static atomic_t quits;

static K_THREAD_STACK_DEFINE(server_stack, 4096);
static struct k_thread server_thread;

void __wrap_quit(void)
{
	(void)atomic_inc(&quits);
	__real_quit();
}

static void server(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)echo_server_main();
}

static void start_server(void)
{
	stop_wraps_init();

	(void)k_thread_create(&server_thread, server_stack,
			      K_THREAD_STACK_SIZEOF(server_stack), server,
			      NULL, NULL, NULL, CONFIG_MAIN_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_msleep(SETTLE_MS);
	net_mgmt_event_notify(NET_EVENT_L4_CONNECTED, net_if_get_default());
	k_msleep(SETTLE_MS);
}

/* Waits for the sample to return */
static void join_server(void)
{
	zassert_ok(k_thread_join(&server_thread, K_SECONDS(30)), "server did not stop");
	k_msleep(SETTLE_MS);
}

static void check_stopped(int asked)
{
	const k_tid_t listeners[] = {
		udp4_thread_id, udp6_thread_id, tcp4_thread_id, tcp6_thread_id,
	};

	ARRAY_FOR_EACH(listeners, i) {
		zexpect_ok(k_thread_join(listeners[i], K_NO_WAIT), "listener %zu still runs", i);
	}

	zexpect_equal(atomic_get(&quits), asked, "a stopped listener asked for a stop");
	zexpect_equal(stop_wraps_bad_closes(), 0, "close() failed or socket closed twice");
	zexpect_equal(stop_wraps_live_closes(), 0, "socket closed under a live call");
	zexpect_equal(stop_wraps_open_sockets(), 0, "socket left open");
}

static __maybe_unused int try_connect(const char *peer, int *sock)
{
	struct net_sockaddr_storage addr = { 0 };
	struct net_sockaddr *sa = (struct net_sockaddr *)&addr;
	net_socklen_t len;
	int ret;

	zassert_true(net_ipaddr_parse(peer, strlen(peer), sa));

	if (sa->sa_family == NET_AF_INET6) {
		len = sizeof(struct net_sockaddr_in6);
	} else {
		len = sizeof(struct net_sockaddr_in);
	}

	*sock = zsock_socket(sa->sa_family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(*sock >= 0, "socket: %d", errno);
	ret = zsock_connect(*sock, sa, len);
	k_msleep(SETTLE_MS);

	return ret;
}

static __maybe_unused int connect_client(const char *peer)
{
	int sock;

	zassert_ok(try_connect(peer, &sock), "connect: %d", errno);

	return sock;
}

#if defined(CONFIG_ECHO_STOP_SETUP)

/*
 * Quit while every listener is still in its setup, with no descriptor to shut
 * down. Both IPv4 setups then fail.
 */
ZTEST(echo_server_stop, test_quit_in_setup)
{
	int64_t start;

	stop_wraps_hold_bind();
	stop_wraps_fail_bind(NET_AF_INET);
	start_server();
	zassert_equal(stop_wraps_in_flight(STOP_BIND), 4, "listeners not in their setup");

	start = k_uptime_get();
	quit();
	k_msleep(3 * SETTLE_MS);
	stop_wraps_release_bind();
	join_server();

	zexpect_true(k_uptime_get() - start < STOP_MS, "a listener was not woken");
	zexpect_equal(stop_wraps_entered(STOP_ACCEPT) + stop_wraps_entered(STOP_RECV), 0,
		      "a listener waited after the stop");
	/* The test and the two listeners that failed to bind */
	check_stopped(3);
}

#elif defined(CONFIG_ECHO_STOP_STUCK)

/*
 * Stop with two listeners that do not end, parked while they create a handler,
 * and one whose socket cannot be shut down
 */
ZTEST(echo_server_stop, test_stuck_threads)
{
	int64_t start;
	int64_t elapsed;

	/* One parks before its handler is marked as started, one after */
	stop_wraps_park(STOP_THREAD_CREATE, tcp4_thread_id);
	stop_wraps_park(STOP_THREAD_START, tcp6_thread_id);
	start_server();
	stop_wraps_refuse_shutdown(udp4_thread_id, 0);
	(void)connect_client(IPV4_PEER);
	(void)connect_client(IPV6_PEER);
	zassert_not_null(stop_wraps_parked(STOP_THREAD_CREATE));
	zassert_not_null(stop_wraps_parked(STOP_THREAD_START));

	start = k_uptime_get();
	quit();
	join_server();
	elapsed = k_uptime_get() - start;

	/* Only the two parked listeners are waited for */
	zexpect_true(elapsed >= 2 * STOP_MS && elapsed < 2 * STOP_MS + STOP_MS / 2,
		     "stop took %lld ms", elapsed);
	zexpect_equal(stop_wraps_live_calls(), 0, "a socket call did not return");
	check_stopped(1);
}

#else

static void send_byte(int sock)
{
	zassert_equal(zsock_send(sock, "x", 1, 0), 1);
	k_msleep(SETTLE_MS);
}

static void expect_echo(int sock)
{
	char c;

	zexpect_equal(zsock_recv(sock, &c, 1, ZSOCK_MSG_DONTWAIT), 1, "client not served");
}

static void expect_closed(int sock)
{
	struct zsock_pollfd fd = { .fd = sock, .events = ZSOCK_POLLIN };
	char c;

	zexpect_equal(zsock_poll(&fd, 1, MSEC_PER_SEC), 1, "client not closed");
	zexpect_equal(zsock_recv(sock, &c, 1, ZSOCK_MSG_DONTWAIT), 0, "client not closed");
	zassert_ok(zsock_close(sock));
}

ZTEST(echo_server_stop, test_stop)
{
	int client;
	int late;

	start_server();

	/* A handler that waits in recv() */
	client = connect_client(IPV6_PEER);
	send_byte(client);
	expect_echo(client);

	/* A handler that waits in send(), and a listener on its way into accept() */
	stop_wraps_hold(STOP_ACCEPT);
	client = connect_client(IPV4_PEER);
	stop_wraps_hold(STOP_SENDTO);
	send_byte(client);

	/* A handler that is closing, and a client that gets a free slot */
	client = connect_client(IPV6_PEER);
	stop_wraps_hold_close(10 * SETTLE_MS, false);
	zassert_ok(zsock_close(client));
	k_msleep(SETTLE_MS);
	client = connect_client(IPV6_PEER);
	send_byte(client);
	expect_echo(client);

	/* No slot is free: the next client is closed */
	expect_closed(connect_client(IPV6_PEER));

	/* The closing handler has ended: its slot is used again */
	k_msleep(10 * SETTLE_MS);
	client = connect_client(IPV6_PEER);
	send_byte(client);
	expect_echo(client);

	/* A handler that is closing when the sample stops, for longer than a join */
	stop_wraps_hold_close(STOP_MS + MSEC_PER_SEC, true);
	zassert_ok(zsock_close(client));
	k_msleep(SETTLE_MS);

	/* Two UDP receives and two handlers' receives */
	zassert_true(stop_wraps_in_flight(STOP_RECV) >= 4);
	zassert_true(stop_wraps_in_flight(STOP_ACCEPT) >= 2);
	zassert_equal(stop_wraps_in_flight(STOP_SENDTO), 1);

	/* A later shutdown() that fails must not end the wait for a handler */
	stop_wraps_refuse_shutdown(stop_wraps_held(STOP_SENDTO), 1);
	quit();
	k_msleep(SETTLE_MS);

	/* The stop waits for that handler and the listener is gone by now */
	(void)try_connect(IPV6_PEER, &late);
	join_server();
	zexpect_true(stop_wraps_late_close_waited_for(), "closing handler not waited for");

	zexpect_equal(stop_wraps_in_flight(STOP_ACCEPT), 0, "accept() did not return");
	zexpect_equal(stop_wraps_in_flight(STOP_RECV), 0, "recv() did not return");
	zexpect_equal(stop_wraps_in_flight(STOP_SENDTO), 0, "send() did not return");
	zexpect_equal(stop_wraps_reused(), 1, "slot reused before its handler ended");
	check_stopped(1);
}

#endif

ZTEST_SUITE(echo_server_stop, NULL, NULL, NULL, NULL, NULL);
