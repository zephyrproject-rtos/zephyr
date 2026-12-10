/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Dev It Wise
 * SPDX-FileCopyrightText: Copyright (c) 2026 Embeint Inc
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Tests for what the SNTP client accepts and rejects in a server's response.
 *
 * parse_response() is static with no test-only export, so it is reached
 * the way a client reaches it: bind to the SNTP port on loopback, let
 * the client run a real sntp_init()/sntp_send_async(), read its request
 * to learn the ephemeral port, and answer with a built response.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/sntp.h>
#include <zephyr/sys/clock.h>
#include <zephyr/ztest.h>

#include "sntp_pkt.h"

#define MODE_CLIENT 3
#define MODE_SERVER 4
#define VERSION     4

/* The loopback datagram is delivered inside zsock_sendto(), so it is
 * already waiting by the time the client polls for it.
 */
#define RECV_TIMEOUT_MS 100

static int server_fd = -1;

/* Ticks to move the recorded send time back by, to reach a round trip
 * that does not fit in 32 bits of microseconds.
 */
static int64_t extra_round_trip_ticks;

/* A well-formed response; a test overrides only the field it exercises.
 * The originate timestamp is left zero, filled in by exchange().
 */
static struct sntp_pkt response_template(void)
{
	struct sntp_pkt pkt = {0};

	pkt.li = 0;
	pkt.vn = VERSION;
	pkt.mode = MODE_SERVER;
	pkt.stratum = 2;
	pkt.poll = 4;
	pkt.precision = -6;
	pkt.rx_tm_s = net_htonl(OFFSET_1970_JAN_1);
	pkt.tx_tm_s = net_htonl(OFFSET_1970_JAN_1 + 1);

	return pkt;
}

/* Run one query/response exchange. echo_originate false leaves the
 * originate timestamp as the caller set it, to test the replay check.
 */
static int exchange(struct sntp_pkt *response, bool echo_originate, struct sntp_time *ts)
{
	struct net_sockaddr_in server = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SNTP_PORT),
		.sin_addr = {{{127, 0, 0, 1}}},
	};
	struct net_sockaddr_in client;
	net_socklen_t client_len = sizeof(client);
	struct sntp_pkt request;
	struct sntp_ctx ctx;
	int ret;

	ret = sntp_init(&ctx, (struct net_sockaddr *)&server, sizeof(server));
	zassert_ok(ret, "sntp_init failed: %d", ret);

	ret = sntp_send_async(&ctx);
	zassert_ok(ret, "sntp_send_async failed: %d", ret);

	ret = zsock_recvfrom(server_fd, &request, sizeof(request), 0,
			     (struct net_sockaddr *)&client, &client_len);
	zassert_equal(ret, (int)sizeof(request), "no request from the client: %d", ret);

	ctx.tx_uptime_ticks -= extra_round_trip_ticks;

	if (echo_originate) {
		response->orig_tm_s = net_htonl((uint32_t)ctx.expected_orig_ts.seconds);
		response->orig_tm_f = net_htonl(ctx.expected_orig_ts.fraction);
	}

	ret = zsock_sendto(server_fd, response, sizeof(*response), 0,
			   (struct net_sockaddr *)&client, client_len);
	zassert_equal(ret, (int)sizeof(*response), "could not send the response: %d", ret);

	ret = sntp_recv_response(&ctx, RECV_TIMEOUT_MS, ts);

	sntp_close(&ctx);

	return ret;
}

static int query_with_precision(int8_t precision)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	response.precision = precision;

	return exchange(&response, true, &ts);
}

/* precision is a shift count on a 32-bit value; checks both range
 * boundaries, one step to either side.
 */
ZTEST(sntp_response, test_precision_range)
{
	zassert_ok(query_with_precision(0), "precision 0 should be accepted");
	zassert_ok(query_with_precision(-6), "precision -6 should be accepted");
	zassert_ok(query_with_precision(-31), "precision -31 should be accepted");
	zassert_ok(query_with_precision(10), "precision 10 should be accepted");

	zassert_equal(query_with_precision(-32), -EINVAL,
		      "precision -32 shifts by the width of the type");
	zassert_equal(query_with_precision(INT8_MIN), -EINVAL,
		      "precision -128 shifts past the width of the type");
	zassert_equal(query_with_precision(11), -EINVAL,
		      "precision 11 is above the range the client accepts");
	zassert_equal(query_with_precision(INT8_MAX), -EINVAL,
		      "precision 127 is above the range the client accepts");
}

ZTEST(sntp_response, test_well_formed_response_is_accepted)
{
	struct sntp_pkt response = response_template();
	/* A sentinel rather than a zero-initializer: uptime 0 is a valid
	 * reading, so only "the field changed" proves it was populated.
	 */
	struct sntp_time ts = {.uptime_us = UINT64_MAX};

	zassert_ok(exchange(&response, true, &ts), "a valid response was rejected");
	zassert_not_equal(ts.uptime_us, UINT64_MAX, "the uptime timestamp was not filled in");
}

/* A stratum of zero is a kiss-o'-death packet: the server is telling
 * the client to stop asking, not reporting a time.
 */
ZTEST(sntp_response, test_kiss_o_death_is_rejected)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	response.stratum = 0;

	zassert_equal(exchange(&response, true, &ts), -EBUSY, "kiss-o'-death was not reported");
}

ZTEST(sntp_response, test_non_server_mode_is_rejected)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	response.mode = MODE_CLIENT;

	zassert_equal(exchange(&response, true, &ts), -EINVAL,
		      "a response in client mode was accepted");
}

ZTEST(sntp_response, test_zero_transmit_timestamp_is_rejected)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	response.tx_tm_s = 0;
	response.tx_tm_f = 0;

	zassert_equal(exchange(&response, true, &ts), -EINVAL,
		      "a response with no transmit timestamp was accepted");
}

/* The originate timestamp is the client's own transmit timestamp echoed
 * back, and a response that does not carry it belongs to some other
 * exchange.
 */
ZTEST(sntp_response, test_originate_timestamp_must_match)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	response.orig_tm_s = net_htonl(1);
	response.orig_tm_f = net_htonl(1);

	zassert_equal(exchange(&response, false, &ts), -ERANGE,
		      "a response for another exchange was accepted");
}

/* The server claims to have sent its answer before the request reached
 * it, which makes the round-trip computation meaningless.
 */
ZTEST(sntp_response, test_reversed_server_timestamps_are_rejected)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	response.rx_tm_s = net_htonl(OFFSET_1970_JAN_1 + 100);
	response.tx_tm_s = net_htonl(OFFSET_1970_JAN_1 + 1);

	zassert_equal(exchange(&response, true, &ts), -EINVAL,
		      "reversed server timestamps were accepted");
}

/* The delay and the uncertainty are reported in unsigned fields but are
 * computed from timestamps the server chose, so a server whose turnaround
 * exceeds the round trip the client measured drives both negative.
 */
ZTEST(sntp_response, test_negative_delay_and_uncertainty_are_clamped)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	/* A second of server turnaround, far beyond the loopback round trip */
	response.rx_tm_s = net_htonl(OFFSET_1970_JAN_1);
	response.tx_tm_s = net_htonl(OFFSET_1970_JAN_1 + 1);

	zassert_ok(exchange(&response, true, &ts), "a valid response was rejected");

	zexpect_equal(ts.rsp_delay_us, 0, "negative delay reported as %u", ts.rsp_delay_us);
	zexpect_equal(ts.uncertainty_us, 0, "negative uncertainty reported as %u",
		      ts.uncertainty_us);
}

/* Root delay and root dispersion are seconds in Q16.16, so they reach about
 * 65536 s, past what the microsecond field can express.
 */
ZTEST(sntp_response, test_excessive_uncertainty_is_clamped)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	response.root_delay = net_htonl(UINT32_MAX);
	response.root_dispersion = net_htonl(UINT32_MAX);

	zassert_ok(exchange(&response, true, &ts), "a valid response was rejected");

	zexpect_equal(ts.uncertainty_us, UINT32_MAX, "uncertainty reported as %u",
		      ts.uncertainty_us);
}

/* A round trip longer than 32 bits of microseconds can hold, which the
 * asynchronous read path has no timeout to bound.
 */
ZTEST(sntp_response, test_long_round_trip_is_measured)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	/* No server turnaround, so the delay is half the round trip */
	response.rx_tm_s = net_htonl(OFFSET_1970_JAN_1);
	response.tx_tm_s = net_htonl(OFFSET_1970_JAN_1);

	extra_round_trip_ticks = k_sec_to_ticks_ceil64(3600);
	zassert_ok(exchange(&response, true, &ts), "a valid response was rejected");
	extra_round_trip_ticks = 0;

	zexpect_within(ts.rsp_delay_us, 1800 * USEC_PER_SEC, USEC_PER_SEC,
		       "half of an hour long round trip reported as %u", ts.rsp_delay_us);
}

/* The clamps must not swallow what an ordinary exchange produces */
ZTEST(sntp_response, test_plausible_delay_and_uncertainty_are_reported)
{
	struct sntp_pkt response = response_template();
	struct sntp_time ts;

	response.rx_tm_s = net_htonl(OFFSET_1970_JAN_1);
	response.tx_tm_s = net_htonl(OFFSET_1970_JAN_1);

	zassert_ok(exchange(&response, true, &ts), "a valid response was rejected");

	zexpect_true(ts.rsp_delay_us < USEC_PER_SEC, "implausible delay %u", ts.rsp_delay_us);
	zexpect_true(ts.uncertainty_us < USEC_PER_SEC, "implausible uncertainty %u",
		     ts.uncertainty_us);
}

/* 2030-01-01 00:00:00 UTC */
#define SERVER_UNIX_SECONDS 1893456000U
/* Server timestamps are half a second past SERVER_UNIX_SECONDS */
#define SERVER_FRACTION     0x80000000U
#define SERVER_FRACTION_US  (USEC_PER_SEC / 2)
/* Time the server takes to respond */
#define SERVER_DELAY_MS     100
/* Step applied to the client realtime clock while the request is in flight */
#define REALTIME_STEP_S     1000

/* The realtime clock is stepped while the request is in flight, which must
 * not affect the measured round trip time or the reported time.
 */
ZTEST(sntp_response, test_query)
{
	struct net_sockaddr_in server = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SNTP_PORT),
		.sin_addr = {{{127, 0, 0, 1}}},
	};
	struct net_sockaddr_in client;
	net_socklen_t client_len = sizeof(client);
	struct sntp_pkt pkt;
	struct sntp_ctx ctx;
	struct sntp_time ts;
	struct timespec now;
	uint64_t uptime_before_us;
	uint64_t uptime_after_us;
	uint32_t fraction_us;
	int ret;

	zassert_ok(sntp_init(&ctx, (struct net_sockaddr *)&server, sizeof(server)));
	zassert_ok(sntp_send_async(&ctx));

	ret = zsock_recvfrom(server_fd, &pkt, sizeof(pkt), 0, (struct net_sockaddr *)&client,
			     &client_len);
	zassert_equal(ret, (int)sizeof(pkt), "no request from the client: %d", ret);

	zassert_ok(sys_clock_gettime(SYS_CLOCK_REALTIME, &now), "could not read the clock");
	now.tv_sec += REALTIME_STEP_S;
	zassert_ok(sys_clock_settime(SYS_CLOCK_REALTIME, &now), "could not set the clock");

	k_msleep(SERVER_DELAY_MS);

	/* Server receive and transmit at the same instant, at a known time */
	pkt.mode = MODE_SERVER;
	pkt.stratum = 1;
	pkt.precision = -20;
	pkt.root_delay = 0;
	pkt.root_dispersion = 0;
	pkt.orig_tm_s = pkt.tx_tm_s;
	pkt.orig_tm_f = pkt.tx_tm_f;
	pkt.rx_tm_s = net_htonl(SERVER_UNIX_SECONDS + OFFSET_1970_JAN_1);
	pkt.rx_tm_f = net_htonl(SERVER_FRACTION);
	pkt.tx_tm_s = pkt.rx_tm_s;
	pkt.tx_tm_f = pkt.rx_tm_f;

	ret = zsock_sendto(server_fd, &pkt, sizeof(pkt), 0, (struct net_sockaddr *)&client,
			   client_len);
	zassert_equal(ret, (int)sizeof(pkt), "could not send the response: %d", ret);

	uptime_before_us = k_ticks_to_us_near64(k_uptime_ticks());
	ret = sntp_recv_response(&ctx, RECV_TIMEOUT_MS, &ts);
	uptime_after_us = k_ticks_to_us_near64(k_uptime_ticks());
	sntp_close(&ctx);

	/* Leave the clock where the rest of the suite expects it */
	zassert_ok(sys_clock_gettime(SYS_CLOCK_REALTIME, &now), "could not read the clock");
	now.tv_sec -= REALTIME_STEP_S;
	zassert_ok(sys_clock_settime(SYS_CLOCK_REALTIME, &now), "could not set the clock");

	zassert_ok(ret, "a valid response was rejected");

	/* The server takes no time to respond, so the response delay is half of the
	 * round trip time, which is dominated by the server delay.
	 */
	zassert_between_inclusive(ts.rsp_delay_us, SERVER_DELAY_MS * USEC_PER_MSEC / 2,
				  SERVER_DELAY_MS * USEC_PER_MSEC, "response delay %u us",
				  ts.rsp_delay_us);

	/* The reported time is the server time advanced by the response delay, with
	 * the fraction in NTP format (units of 2^-32 seconds).
	 */
	fraction_us = ((uint64_t)ts.fraction * USEC_PER_SEC) >> 32;
	zassert_equal(ts.seconds, SERVER_UNIX_SECONDS);
	zassert_within(fraction_us, SERVER_FRACTION_US + ts.rsp_delay_us, 2,
		       "fraction %u us, expected %u us", fraction_us,
		       SERVER_FRACTION_US + ts.rsp_delay_us);
	/* The reported time is valid at the uptime the response was received */
	zassert_between_inclusive(ts.uptime_us, uptime_before_us, uptime_after_us, "uptime %llu us",
				  ts.uptime_us);
	zassert_between_inclusive(ts.uncertainty_us, ts.rsp_delay_us,
				  ts.rsp_delay_us + USEC_PER_MSEC, "uncertainty %u us",
				  ts.uncertainty_us);
}

/* sntp_simple_addr() waits 100 ms for the response to its first request
 * and 200 ms for the second, so a first response sent after 150 ms is
 * read while the client waits for the response to its second request.
 */
#define STALE_RESPONSE_DELAY_MS 150

#define LATE_SERVER_STACK_SIZE 2048
#define LATE_SERVER_PRIORITY   K_PRIO_PREEMPT(8)

static struct k_thread late_server_thread_data;
static K_THREAD_STACK_DEFINE(late_server_stack, LATE_SERVER_STACK_SIZE);

/* Answer the first request late, never answer the second and answer the
 * third at once. Returns when a request does not arrive within the server
 * socket's receive timeout.
 */
static void late_server_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (int i = 0; i < 3; i++) {
		struct sntp_pkt response = response_template();
		struct net_sockaddr_in client;
		net_socklen_t client_len = sizeof(client);
		struct sntp_pkt request;
		int ret;

		ret = zsock_recvfrom(server_fd, &request, sizeof(request), 0,
				     (struct net_sockaddr *)&client, &client_len);
		if (ret != (int)sizeof(request)) {
			return;
		}

		if (i == 1) {
			continue;
		}

		if (i == 0) {
			k_msleep(STALE_RESPONSE_DELAY_MS);
		}

		response.orig_tm_s = request.tx_tm_s;
		response.orig_tm_f = request.tx_tm_f;

		(void)zsock_sendto(server_fd, &response, sizeof(response), 0,
				   (struct net_sockaddr *)&client, client_len);
	}
}

/* A response to an earlier request, read while waiting for the response
 * to the current one, must not end sntp_simple_addr() before its timeout
 * when the current response is lost as well.
 */
ZTEST(sntp_response, test_simple_retries_after_stale_response)
{
	struct net_sockaddr_in server = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SNTP_PORT),
		.sin_addr = {{{127, 0, 0, 1}}},
	};
	struct sntp_time ts;
	int ret;

	k_thread_create(&late_server_thread_data, late_server_stack,
			K_THREAD_STACK_SIZEOF(late_server_stack), late_server_thread, NULL, NULL,
			NULL, LATE_SERVER_PRIORITY, 0, K_NO_WAIT);

	ret = sntp_simple_addr((struct net_sockaddr *)&server, sizeof(server), 2000, &ts);

	zassert_ok(k_thread_join(&late_server_thread_data, K_SECONDS(2)),
		   "the server thread did not stop");

	zassert_ok(ret, "sntp_simple_addr() gave up before its timeout: %d", ret);
}

static void *setup(void)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SNTP_PORT),
		.sin_addr = {{{127, 0, 0, 1}}},
	};
	/* Bounds the server's wait for the client's request, so a client
	 * that fails to send fails the test instead of hanging the run.
	 */
	struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};

	server_fd = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(server_fd >= 0, "could not open the server socket");

	zassert_ok(zsock_bind(server_fd, (struct net_sockaddr *)&addr, sizeof(addr)),
		   "could not bind the server socket");

	zassert_ok(zsock_setsockopt(server_fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
				     sizeof(timeout)),
		   "could not set the server socket's receive timeout");

	return NULL;
}

static void teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)zsock_close(server_fd);
	server_fd = -1;
}

ZTEST_SUITE(sntp_response, NULL, setup, NULL, NULL, teardown);
