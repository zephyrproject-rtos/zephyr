/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/net/latmon.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#include "stop_wraps.h"

#define SETTLE_MS 100U
#define REPORT_MS 1000U
#define PERIOD_US 100000U
#define CELLS 10U
#define XFER_STOP_MS (CONFIG_NET_SOCKET_MAX_SEND_WAIT + 2 * MSEC_PER_SEC)

/* One report of latmon: a frame without samples comes before the histogram */
struct report {
	uint32_t sum_lat[2];
	uint32_t min_lat;
	uint32_t max_lat;
	uint32_t overruns;
	uint32_t samples;
};

static K_THREAD_STACK_DEFINE(latmon_stack, 2048);
static struct k_thread latmon_thread;
static uint32_t latency_us = 1U;
static atomic_t fail_wait;
static k_tid_t failed;

int __real_z_impl_k_poll(struct k_poll_event *events, int num_events, k_timeout_t timeout);
int __wrap_z_impl_k_poll(struct k_poll_event *events, int num_events, k_timeout_t timeout);

/* The transfer thread is the one that waits for the message queue */
int __wrap_z_impl_k_poll(struct k_poll_event *events, int num_events, k_timeout_t timeout)
{
	if (num_events == 2 && events[1].type == K_POLL_TYPE_MSGQ_DATA_AVAILABLE &&
	    atomic_cas(&fail_wait, 1, 0)) {
		failed = k_current_get();
		return -EINTR;
	}

	return __real_z_impl_k_poll(events, num_events, timeout);
}

static int measure(uint32_t *delta)
{
	*delta = k_us_to_cyc_ceil32(latency_us);

	return 0;
}

static void latmon(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	net_latmon_start(POINTER_TO_INT(p1), measure);
}

static void request(int sock, uint32_t period)
{
	uint32_t req[] = { net_htonl(period), net_htonl(CELLS) };

	zassert_equal(zsock_send(sock, req, sizeof(req), 0), sizeof(req));
}

static void receive(int sock, void *buf, size_t len)
{
	zassert_equal(zsock_recv(sock, buf, len, ZSOCK_MSG_WAITALL), len,
		      "no reply from latmon: %d", errno);
}

/* A stop request, answered with the reports left and then the histogram */
static void stop(int sock)
{
	uint32_t histogram[CELLS];
	struct report frame;

	request(sock, 0);

	do {
		receive(sock, &frame, sizeof(frame));
	} while (frame.samples != 0);

	receive(sock, histogram, sizeof(histogram));
	k_msleep(SETTLE_MS);
}

/* The test is Latmus, the client of latmon */
ZTEST(latmon, test_stop)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(CONFIG_NET_LATMON_PORT),
	};
	struct zsock_timeval timeout = { .tv_sec = 10 };
	struct report frame;
	int server;
	int client;
	int peer;
	int64_t start;
	int64_t elapsed;

	stop_wraps_init();
	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &addr.sin_addr), 1);

	server = net_latmon_get_socket(NULL);
	zassert_true(server >= 0);

	client = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(client >= 0, "socket: %d", errno);
	zassert_ok(zsock_setsockopt(client, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO,
				    &timeout, sizeof(timeout)));
	zassert_ok(zsock_connect(client, (struct net_sockaddr *)&addr, sizeof(addr)),
		   "connect: %d", errno);

	peer = zsock_accept(server, NULL, NULL);
	zassert_true(peer >= 0, "accept: %d", errno);

	(void)k_thread_create(&latmon_thread, latmon_stack,
			      K_THREAD_STACK_SIZEOF(latmon_stack), latmon,
			      INT_TO_POINTER(peer), NULL, NULL,
			      K_PRIO_PREEMPT(8), 0, K_NO_WAIT);

	/* Hold the first report that the transfer thread sends */
	stop_wraps_hold(STOP_SENDTO);
	request(client, PERIOD_US);
	zassert_true(WAIT_FOR(stop_wraps_in_flight(STOP_SENDTO) == 1,
			      10 * USEC_PER_SEC, k_msleep(SETTLE_MS)),
		     "no report was sent");

	/* Let one more report reach the queue */
	k_msleep(REPORT_MS + SETTLE_MS);

	start = k_uptime_get();
	stop(client);
	zexpect_true(k_uptime_get() - start < XFER_STOP_MS, "transfer thread not told to stop");
	zexpect_equal(stop_wraps_in_flight(STOP_SENDTO), 0, "send() did not return");

	/* A second start sends the reports of its own measurement */
	latency_us = 2U;
	request(client, PERIOD_US);
	receive(client, &frame, sizeof(frame));
	zexpect_not_equal(frame.samples, 0);
	zexpect_equal(net_ntohl(frame.min_lat),
		      k_cyc_to_ns_floor64(k_us_to_cyc_ceil32(latency_us)),
		      "report of the first measurement");
	stop(client);

	/* A transfer thread whose wait fails ends by itself */
	(void)atomic_set(&fail_wait, 1);
	request(client, PERIOD_US);
	zassert_true(WAIT_FOR(failed != NULL, 10 * USEC_PER_SEC, k_msleep(SETTLE_MS)),
		     "transfer thread did not wait");
	k_msleep(SETTLE_MS);
	zexpect_ok(k_thread_join(failed, K_NO_WAIT), "transfer thread still runs");
	stop(client);

	/* A transfer thread that does not end is aborted */
	stop_wraps_park(STOP_SENDTO, NULL);
	request(client, PERIOD_US);
	zassert_true(WAIT_FOR(stop_wraps_parked(STOP_SENDTO) != NULL,
			      10 * USEC_PER_SEC, k_msleep(SETTLE_MS)),
		     "no report was sent");

	start = k_uptime_get();
	stop(client);
	elapsed = k_uptime_get() - start;
	zexpect_true(elapsed >= XFER_STOP_MS && elapsed < XFER_STOP_MS + MSEC_PER_SEC,
		     "stop took %lld ms", elapsed);
	zexpect_ok(k_thread_join(stop_wraps_parked(STOP_SENDTO), K_NO_WAIT),
		   "transfer thread still runs");
}

ZTEST_SUITE(latmon, NULL, NULL, NULL, NULL, NULL);
