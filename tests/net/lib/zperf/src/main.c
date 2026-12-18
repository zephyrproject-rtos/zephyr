/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Self-test for the zperf network performance library.
 */

#include <inttypes.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/zperf.h>

#include "zperf_internal.h"

#define LOOPBACK_IPV4_ADDR "127.0.0.1"
#define TEST_PORT          5001
#define TEST_DURATION_MS   1000
#define TEST_PACKET_SIZE   256
#define TEST_RATE_KBPS     1000

/* Upper bound for the server callback to fire after the (already completed)
 * upload. The server processes the stream almost immediately, so this only
 * needs to be a safety margin.
 */
#define TEST_TIMEOUT       K_SECONDS(2)

/* An asynchronous upload runs the whole transfer on a work queue before the
 * FINISHED callback fires, so allow for the full duration plus a margin.
 */
#define UPLOAD_TIMEOUT     K_MSEC(TEST_DURATION_MS + 2000)

static K_SEM_DEFINE(session_finished, 0, 1);
static K_SEM_DEFINE(upload_finished, 0, 1);

static struct zperf_results server_results;
static enum zperf_status server_last_status = ZPERF_SESSION_ERROR;

static struct zperf_results client_async_results;
static enum zperf_status client_last_status = ZPERF_SESSION_ERROR;

struct test_udp_stat {
	struct zperf_udp_datagram datagram;
	struct zperf_server_hdr server;
} __packed;

static void server_session_cb(enum zperf_status status, struct zperf_results *result,
			      void *user_data)
{
	ARG_UNUSED(user_data);

	switch (status) {
	case ZPERF_SESSION_STARTED:
		break;
	case ZPERF_SESSION_FINISHED:
		if (result == NULL) {
			/* A FINISHED event must carry results; a missing result
			 * is treated as an error so the failure is explicit.
			 */
			server_last_status = ZPERF_SESSION_ERROR;
		} else {
			memcpy(&server_results, result, sizeof(server_results));
			server_last_status = status;
		}
		k_sem_give(&session_finished);
		break;
	case ZPERF_SESSION_ERROR:
		server_last_status = status;
		k_sem_give(&session_finished);
		break;
	default:
		break;
	}
}

static void client_upload_cb(enum zperf_status status,
			     struct zperf_results *result,
			     void *user_data)
{
	ARG_UNUSED(user_data);

	switch (status) {
	case ZPERF_SESSION_STARTED:
		break;
	case ZPERF_SESSION_FINISHED:
		if (result == NULL) {
			/* A FINISHED event must carry results; a missing result
			 * is treated as an error so the failure is explicit.
			 */
			client_last_status = ZPERF_SESSION_ERROR;
		} else {
			memcpy(&client_async_results, result,
			       sizeof(client_async_results));
			client_last_status = status;
		}
		k_sem_give(&upload_finished);
		break;
	case ZPERF_SESSION_ERROR:
		client_last_status = status;
		k_sem_give(&upload_finished);
		break;
	default:
		break;
	}
}

static void fill_upload_params(struct zperf_upload_params *param)
{
	struct net_sockaddr_in peer = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(TEST_PORT),
	};

	zassert_equal(net_addr_pton(NET_AF_INET, LOOPBACK_IPV4_ADDR,
				    &peer.sin_addr), 0,
		      "Failed to parse loopback address");

	memset(param, 0, sizeof(*param));
	memcpy(&param->peer_addr_storage, &peer, sizeof(peer));
	param->duration_ms = TEST_DURATION_MS;
	param->packet_size = TEST_PACKET_SIZE;
	param->rate_kbps = TEST_RATE_KBPS;
	param->unix_offset_us = (uint64_t)k_uptime_get() * USEC_PER_MSEC;
	param->options.priority = -1;
}

static void zperf_before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_reset(&session_finished);
	k_sem_reset(&upload_finished);
	memset(&server_results, 0, sizeof(server_results));
	memset(&client_async_results, 0, sizeof(client_async_results));
	server_last_status = ZPERF_SESSION_ERROR;
	client_last_status = ZPERF_SESSION_ERROR;
}

static void zperf_after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Only one server runs per test; stopping the idle one returns
	 * -EALREADY, which is harmless here. This makes sure the server is
	 * always torn down, even if the test aborted early.
	 */
	(void)zperf_udp_download_stop();
	(void)zperf_tcp_download_stop();
}

ZTEST(zperf_api, test_packet_duration_zero_rate)
{
	/* 1000 bytes at 10 kbps:
	 * (1000 * 8 * 1000000) / (10 * 1024) = 781250 us
	 */
	zassert_equal(zperf_packet_duration(1000, 10), 781250U,
		      "Unexpected pacing delay for a non-zero rate");
	zassert_equal(zperf_packet_duration(1000, 0), 0U,
		      "A zero rate must not divide and means no pacing");
	zassert_equal(zperf_packet_duration(1000, 4194304U), 1U,
		      "A large rate must not wrap the duration divisor");
}

ZTEST(zperf_api, test_udp_upload_unlimited_rate)
{
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.rate_kbps = 0U;
	/* Short run: POSIX waits 1 ms/packet; long enough to hit compensation. */
	upload_param.duration_ms = 200;

	ret = zperf_udp_upload(&upload_param, &client_results);
	zassert_ok(ret, "Unlimited-rate UDP upload failed (%d)", ret);
	zassert_true(client_results.nb_packets_sent > 0,
		     "Unlimited-rate upload did not send any packets");

	ret = k_sem_take(&session_finished, TEST_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for UDP server session to finish");
	zassert_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "UDP server session did not finish cleanly (status %d)",
		      server_last_status);
	zassert_true(server_results.nb_packets_rcvd > 0,
		     "UDP server did not receive any packets");
}

ZTEST(zperf_api, test_udp_upload_download)
{
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);

	/* Blocking upload for TEST_DURATION_MS. */
	ret = zperf_udp_upload(&upload_param, &client_results);
	zassert_ok(ret, "UDP upload failed (%d)", ret);

	/* Client side: we sent packets and collected the server statistics. */
	zassert_true(client_results.nb_packets_sent > 0, "Client did not send any UDP packets");
	zassert_equal(client_results.packet_size, TEST_PACKET_SIZE,
		      "Unexpected client packet size %u", client_results.packet_size);
	zassert_true(client_results.client_time_in_us > 0, "Client transfer time not reported");
	zassert_true(client_results.nb_packets_rcvd > 0,
		     "Server did not report any received packets to client");
	zassert_true(client_results.nb_packets_rcvd <= client_results.nb_packets_sent,
		     "Server received more packets (%u) than were sent (%u)",
		     client_results.nb_packets_rcvd, client_results.nb_packets_sent);
	zassert_equal(client_results.nb_packets_rcvd + client_results.nb_packets_lost,
		      client_results.nb_packets_sent,
		      "Server packet accounting does not match the sent total");

	/* Server side: wait for the FINISHED callback and verify its stats. */
	ret = k_sem_take(&session_finished, TEST_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for UDP server session to finish");
	zassert_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "UDP server session did not finish cleanly (status %d)", server_last_status);
	zassert_true(server_results.nb_packets_rcvd > 0, "UDP server did not receive any packets");
	zassert_true(server_results.total_len > 0, "UDP server did not report any received data");
	zassert_true(server_results.time_in_us > 0, "UDP server did not report a transfer time");
}

/* An iperf2 client sends one more datagram to end the test, an iperf3 client
 * ends it on the control connection.
 */
#define UDP_FIN_PACKETS (IS_ENABLED(CONFIG_NET_ZPERF_IPERF3) ? 0U : 1U)

/* The datagrams of one send call that fit CONFIG_NET_ZPERF_UDP_GSO_BUF_SIZE */
#define TEST_GSO_SEGMENTS 4U

#if defined(CONFIG_NET_UDP_GSO)
BUILD_ASSERT(CONFIG_NET_ZPERF_UDP_GSO_BUF_SIZE / TEST_PACKET_SIZE == TEST_GSO_SEGMENTS &&
	     TEST_GSO_SEGMENTS <= CONFIG_NET_UDP_GSO_MAX_SEGMENTS,
	     "The send buffer must hold exactly TEST_GSO_SEGMENTS test datagrams");
#endif

/* The server got every datagram of an upload once and in order */
static void check_udp_upload_complete(const struct zperf_results *client_results)
{
	int ret;

	zexpect_equal(client_results->nb_packets_lost, 0U, "%u datagrams lost",
		      client_results->nb_packets_lost);
	zexpect_equal(client_results->nb_packets_outorder, 0U, "%u datagrams out of order",
		      client_results->nb_packets_outorder);
	zexpect_equal(client_results->nb_packets_rcvd, client_results->nb_packets_sent,
		      "Server received %u of %u datagrams", client_results->nb_packets_rcvd,
		      client_results->nb_packets_sent);

	ret = k_sem_take(&session_finished, TEST_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for UDP server session to finish");
	zassert_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "UDP server session did not finish cleanly (status %d)", server_last_status);

	/* An iperf3 client does not get the reordering count back, so check
	 * the sequence numbers on the server too.
	 */
	zexpect_equal(server_results.nb_packets_lost, 0U, "Server lost %u datagrams",
		      server_results.nb_packets_lost);
	zexpect_equal(server_results.nb_packets_outorder, 0U,
		      "Server saw %u datagrams out of order", server_results.nb_packets_outorder);
}

static void check_udp_upload_gso(uint16_t segments)
{
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.udp_segments = segments;

	ret = zperf_udp_upload(&upload_param, &client_results);
	zassert_ok(ret, "UDP upload with UDP_SEGMENT failed (%d)", ret);

	/* Each datagram of a block has its own sequence number, so the
	 * server sees them all and in order, as with one datagram per call.
	 * A block sent as one datagram would show up as lost datagrams.
	 */
	zexpect_true(client_results.nb_packets_sent > TEST_GSO_SEGMENTS,
		     "Only %u datagrams sent", client_results.nb_packets_sent);
	zexpect_equal((client_results.nb_packets_sent - UDP_FIN_PACKETS) % TEST_GSO_SEGMENTS,
		      0U, "%u datagrams sent, not whole blocks of %u",
		      client_results.nb_packets_sent - UDP_FIN_PACKETS, TEST_GSO_SEGMENTS);
	check_udp_upload_complete(&client_results);
}

ZTEST(zperf_api, test_udp_upload_gso)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_GSO);

	check_udp_upload_gso(TEST_GSO_SEGMENTS);
}

ZTEST(zperf_api, test_udp_upload_gso_limited_to_buffer)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_GSO);

	/* More datagrams per call than the send buffer holds */
	check_udp_upload_gso(UINT16_MAX);
}

/* There is one send buffer for blocks: while an upload has it, another upload
 * that asks for several datagrams per call fails, and once it is released it
 * can be had again.
 */
ZTEST(zperf_api, test_udp_upload_gso_busy)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_UDP_GSO);

	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	uint8_t *buf = NULL;
	int segments;
	int sock;
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.udp_segments = TEST_GSO_SEGMENTS;

	/* Stands for an upload that is sending blocks */
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Failed to create a socket (%d)", errno);

	segments = zperf_udp_gso_setup(sock, &upload_param, TEST_PACKET_SIZE, &buf);
	zassert_equal(segments, TEST_GSO_SEGMENTS, "Setup returned %d", segments);
	zassert_not_null(buf, "No send buffer");

	ret = zperf_udp_upload(&upload_param, &client_results);
	zexpect_equal(ret, -EBUSY, "Upload with the send buffer taken returned %d", ret);

	zperf_udp_gso_release(segments);

	buf = NULL;
	segments = zperf_udp_gso_setup(sock, &upload_param, TEST_PACKET_SIZE, &buf);
	zexpect_equal(segments, TEST_GSO_SEGMENTS, "Setup after the release returned %d",
		      segments);
	zexpect_not_null(buf, "No send buffer after the release");

	zperf_udp_gso_release(segments);
	zsock_close(sock);
}

ZTEST(zperf_api, test_udp_upload_gso_not_supported)
{
	Z_TEST_SKIP_IFDEF(CONFIG_NET_UDP_GSO);

	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.udp_segments = TEST_GSO_SEGMENTS;

	ret = zperf_udp_upload(&upload_param, &client_results);
	zexpect_equal(ret, -ENOTSUP, "UDP_SEGMENT upload without NET_UDP_GSO returned %d",
		      ret);
}

#if defined(CONFIG_NET_SOCKETS_ZEROCOPY)
#define TEST_ZC_BUF_COUNT CONFIG_NET_ZPERF_ZEROCOPY_BUF_COUNT
#else
#define TEST_ZC_BUF_COUNT 0
#endif

ZTEST(zperf_api, test_udp_upload_zerocopy)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_ZEROCOPY);

	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.zerocopy = true;

	ret = zperf_udp_upload(&upload_param, &client_results);
	zassert_ok(ret, "UDP upload with zero copy failed (%d)", ret);

	/* A buffer is used again only after its send completed, so an upload
	 * that sends more datagrams than there are buffers has read the
	 * completions from the error queue.
	 */
	zexpect_true(client_results.nb_packets_sent > 2U * TEST_ZC_BUF_COUNT,
		     "Only %u datagrams sent", client_results.nb_packets_sent);

	check_udp_upload_complete(&client_results);
}

/* There is one set of zero-copy buffers: while an upload has it, another
 * upload that asks for zero copy fails, and once it is released it can be
 * had again.
 */
ZTEST(zperf_api, test_udp_upload_zerocopy_busy)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_ZEROCOPY);

	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int sock;
	int zc;
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.zerocopy = true;

	/* Stands for an upload that is sending with zero copy */
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Failed to create a socket (%d)", errno);

	zc = zperf_zc_setup(sock, &upload_param, NET_IPPROTO_UDP);
	zassert_equal(zc, 1, "Setup returned %d", zc);

	ret = zperf_udp_upload(&upload_param, &client_results);
	zexpect_equal(ret, -EBUSY, "Upload with the buffers taken returned %d", ret);

	zperf_zc_release(sock, zc);

	zc = zperf_zc_setup(sock, &upload_param, NET_IPPROTO_UDP);
	zexpect_equal(zc, 1, "Setup after the release returned %d", zc);

	zperf_zc_release(sock, zc);
	zsock_close(sock);
}

/* The clients write their headers into the buffers, which faults on targets
 * without unaligned access unless the buffers are aligned.
 */
ZTEST(zperf_api, test_zerocopy_buffers_aligned)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_ZEROCOPY);

	struct zperf_upload_params upload_param;
	uint8_t *buf;
	int sock;
	int zc;
	int ret;

	fill_upload_params(&upload_param);
	upload_param.options.zerocopy = true;

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Failed to create a socket (%d)", errno);

	zc = zperf_zc_setup(sock, &upload_param, NET_IPPROTO_UDP);
	zassert_equal(zc, 1, "Setup returned %d", zc);

	/* Nothing is sent, so every buffer is free */
	for (int i = 0; i < TEST_ZC_BUF_COUNT; i++) {
		ret = zperf_zc_buf(sock, &buf);
		zexpect_ok(ret, "Buffer %d not given (%d)", i, ret);
		zexpect_true(IS_ALIGNED(buf, __alignof__(z_max_align_t)), "Buffer %d at %p", i,
			     (void *)buf);
	}

	zperf_zc_release(sock, zc);
	zsock_close(sock);
}

ZTEST(zperf_api, test_udp_upload_zerocopy_with_gso)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_ZEROCOPY);

	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.zerocopy = true;
	upload_param.options.udp_segments = TEST_GSO_SEGMENTS;

	ret = zperf_udp_upload(&upload_param, &client_results);
	zexpect_equal(ret, -EINVAL, "Zero copy with several datagrams per call returned %d",
		      ret);
}

ZTEST(zperf_api, test_udp_upload_zerocopy_not_supported)
{
	Z_TEST_SKIP_IFDEF(CONFIG_NET_SOCKETS_ZEROCOPY);

	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.zerocopy = true;

	ret = zperf_udp_upload(&upload_param, &client_results);
	zexpect_equal(ret, -ENOTSUP, "Zero copy upload without NET_SOCKETS_ZEROCOPY returned %d",
		      ret);
}

static void verify_udp_packet_sequence(const int32_t *packet_ids, size_t packet_count,
				       uint32_t expected_lost, uint32_t expected_outorder,
				       uint32_t expected_total)
{
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct net_sockaddr_in peer = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(TEST_PORT),
	};
	struct timeval timeout = {
		.tv_sec = 2,
	};
	struct test_udp_stat stat = {0};
	struct zperf_udp_datagram packet = {0};
	int sock;
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);
	zassert_equal(net_addr_pton(NET_AF_INET, LOOPBACK_IPV4_ADDR, &peer.sin_addr), 0,
		      "Failed to parse loopback address");

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Failed to create UDP socket (%d)", errno);
	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
			       sizeof(timeout));
	zassert_ok(ret, "Failed to set UDP receive timeout (%d)", errno);

	for (size_t i = 0; i < packet_count; i++) {
		packet.id = net_htonl((uint32_t)packet_ids[i]);
		ret = zsock_sendto(sock, &packet, sizeof(packet), 0, (struct net_sockaddr *)&peer,
				   sizeof(peer));
		zassert_equal(ret, sizeof(packet), "Failed to send packet ID %d (%d)",
			      packet_ids[i], errno);
	}

	ret = zsock_recv(sock, &stat, sizeof(stat), 0);
	zassert_equal(ret, sizeof(stat), "Failed to receive UDP statistics (%d)", errno);
	zsock_close(sock);

	ret = k_sem_take(&session_finished, TEST_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for UDP server session to finish");
	zassert_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "UDP server session did not finish cleanly (status %d)", server_last_status);
	zassert_equal(server_results.nb_packets_rcvd, packet_count,
		      "Expected %zu received packets, got %u", packet_count,
		      server_results.nb_packets_rcvd);
	zassert_equal(server_results.nb_packets_lost, expected_lost,
		      "Expected %u lost packets, got %u", expected_lost,
		      server_results.nb_packets_lost);
	zassert_equal(server_results.nb_packets_outorder, expected_outorder,
		      "Expected %u out-of-order packets, got %u", expected_outorder,
		      server_results.nb_packets_outorder);
	zassert_equal(net_ntohl(stat.server.error_cnt), expected_lost,
		      "UDP ACK reported %u lost packets instead of %u",
		      net_ntohl(stat.server.error_cnt), expected_lost);
	zassert_equal(net_ntohl(stat.server.outorder_cnt), expected_outorder,
		      "UDP ACK reported %u out-of-order packets instead of %u",
		      net_ntohl(stat.server.outorder_cnt), expected_outorder);
	zassert_equal(net_ntohl(stat.server.datagrams), expected_total,
		      "UDP ACK reported a total of %u datagrams instead of %u",
		      net_ntohl(stat.server.datagrams), expected_total);
}

ZTEST(zperf_api, test_udp_fin_accounts_for_trailing_loss)
{
	/* The iperf2 end of test handshake; iperf3 has none */
	Z_TEST_SKIP_IFDEF(CONFIG_NET_ZPERF_IPERF3);

	const int32_t packet_ids[] = {1, 2, -5};

	verify_udp_packet_sequence(packet_ids, ARRAY_SIZE(packet_ids), 2, 0, 5);
}

ZTEST(zperf_api, test_udp_fin_reconciles_out_of_order_gap)
{
	/* The iperf2 end of test handshake; iperf3 has none */
	Z_TEST_SKIP_IFDEF(CONFIG_NET_ZPERF_IPERF3);

	const int32_t packet_ids[] = {1, 3, 2, -4};

	verify_udp_packet_sequence(packet_ids, ARRAY_SIZE(packet_ids), 0, 1, 4);
}

ZTEST(zperf_api, test_udp_fin_does_not_reconcile_duplicate)
{
	/* The iperf2 end of test handshake; iperf3 has none */
	Z_TEST_SKIP_IFDEF(CONFIG_NET_ZPERF_IPERF3);

	const int32_t packet_ids[] = {1, 3, 3, -5};

	verify_udp_packet_sequence(packet_ids, ARRAY_SIZE(packet_ids), 2, 1, 5);
}

ZTEST(zperf_api, test_udp_fin_does_not_reconcile_recovered_duplicate)
{
	/* The iperf2 end of test handshake; iperf3 has none */
	Z_TEST_SKIP_IFDEF(CONFIG_NET_ZPERF_IPERF3);

	const int32_t packet_ids[] = {1, 4, 2, 2, -5};

	verify_udp_packet_sequence(packet_ids, ARRAY_SIZE(packet_ids), 1, 2, 5);
}

ZTEST(zperf_api, test_udp_stop_while_fin_is_handled)
{
	/* The iperf2 end of test handshake; iperf3 has none */
	Z_TEST_SKIP_IFDEF(CONFIG_NET_ZPERF_IPERF3);

	const int32_t packet_ids[] = {1, -2};
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct net_sockaddr_in peer = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(TEST_PORT),
	};
	struct timeval timeout = {
		.tv_sec = 2,
	};
	struct test_udp_stat stat = {0};
	struct zperf_udp_datagram packet = {0};
	int sock;
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);
	zassert_equal(net_addr_pton(NET_AF_INET, LOOPBACK_IPV4_ADDR, &peer.sin_addr), 0,
		      "Failed to parse loopback address");

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Failed to create UDP socket (%d)", errno);
	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
			       sizeof(timeout));
	zassert_ok(ret, "Failed to set UDP receive timeout (%d)", errno);

	ARRAY_FOR_EACH(packet_ids, i) {
		packet.id = net_htonl((uint32_t)packet_ids[i]);
		ret = zsock_sendto(sock, &packet, sizeof(packet), 0, (struct net_sockaddr *)&peer,
				   sizeof(peer));
		zassert_equal(ret, sizeof(packet), "Failed to send packet ID %d (%d)",
			      packet_ids[i], errno);
	}

	/* The server thread has the lowest priority, so the statistics it
	 * sends for the FIN wake this thread before the server has finished
	 * handling the FIN. Stopping the server here must not tear down the
	 * session under the handler.
	 */
	ret = zsock_recv(sock, &stat, sizeof(stat), 0);
	zassert_equal(ret, sizeof(stat), "Failed to receive UDP statistics (%d)", errno);

	ret = zperf_udp_download_stop();
	zexpect_ok(ret, "Failed to stop UDP server (%d)", ret);
	zsock_close(sock);

	/* Let the server thread run, so that a handler the stop did not
	 * wait for continues on the reset session now.
	 */
	k_msleep(10);

	/* The handler finished the session before the stop took effect */
	ret = k_sem_take(&session_finished, K_NO_WAIT);
	zassert_ok(ret, "UDP server session did not finish before the stop");
	zexpect_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "UDP server session did not finish cleanly (status %d)", server_last_status);
	zexpect_equal(server_results.nb_packets_rcvd, ARRAY_SIZE(packet_ids),
		      "Expected %zu received packets, got %u", ARRAY_SIZE(packet_ids),
		      server_results.nb_packets_rcvd);
	zexpect_equal(server_results.packet_size, sizeof(packet),
		      "Expected a packet size of %zu, got %u", sizeof(packet),
		      server_results.packet_size);
}

#define STOP_PEER_WARMUP  50
#define STOP_PEER_ROUNDS  500
#define STOP_PEER_STACK   2048
/* Above the stopping thread, so that a reply is answered before the server
 * handler can look for the next datagram.
 */
#define STOP_PEER_PRIO    K_PRIO_PREEMPT(1)
#define STOP_THREAD_PRIO  K_PRIO_PREEMPT(2)

static K_THREAD_STACK_DEFINE(stop_peer_stack, STOP_PEER_STACK);
static struct k_thread stop_peer_thread;
static K_SEM_DEFINE(stop_peer_warm, 0, 1);
static atomic_t stop_peer_rounds;

/* Answers each statistics reply with a new FIN. The server always has a
 * datagram waiting, until the stop or the round limit ends it.
 */
static void stop_peer_run(void *p1, void *p2, void *p3)
{
	int sock = POINTER_TO_INT(p1);
	struct zperf_udp_datagram packet = {
		.id = net_htonl((uint32_t)-2),
	};
	struct test_udp_stat stat;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (atomic_get(&stop_peer_rounds) < STOP_PEER_ROUNDS) {
		if (zsock_recv(sock, &stat, sizeof(stat), 0) != sizeof(stat)) {
			break;
		}

		if (atomic_inc(&stop_peer_rounds) == STOP_PEER_WARMUP) {
			k_sem_give(&stop_peer_warm);
		}

		if (zsock_send(sock, &packet, sizeof(packet), 0) < 0) {
			break;
		}
	}
}

ZTEST(zperf_api, test_udp_stop_while_client_keeps_sending)
{
	/* The iperf2 end of test handshake; iperf3 has none */
	Z_TEST_SKIP_IFDEF(CONFIG_NET_ZPERF_IPERF3);

	const int32_t packet_ids[] = {1, -2};
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct net_sockaddr_in peer = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(TEST_PORT),
	};
	struct timeval timeout = {
		.tv_usec = 100 * USEC_PER_MSEC,
	};
	struct zperf_udp_datagram packet = {0};
	int old_prio = k_thread_priority_get(k_current_get());
	int sock;
	int ret;

	atomic_clear(&stop_peer_rounds);
	k_sem_reset(&stop_peer_warm);

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);
	zassert_equal(net_addr_pton(NET_AF_INET, LOOPBACK_IPV4_ADDR, &peer.sin_addr), 0,
		      "Failed to parse loopback address");

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Failed to create UDP socket (%d)", errno);
	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
			       sizeof(timeout));
	zassert_ok(ret, "Failed to set UDP receive timeout (%d)", errno);
	ret = zsock_connect(sock, (struct net_sockaddr *)&peer, sizeof(peer));
	zassert_ok(ret, "Failed to connect UDP socket (%d)", errno);

	k_thread_create(&stop_peer_thread, stop_peer_stack,
			K_THREAD_STACK_SIZEOF(stop_peer_stack), stop_peer_run,
			INT_TO_POINTER(sock), NULL, NULL, STOP_PEER_PRIO, 0, K_NO_WAIT);

	/* Preemptible, so that the server handler does not become cooperative
	 * by priority inheritance while the stop waits for it.
	 */
	k_thread_priority_set(k_current_get(), STOP_THREAD_PRIO);

	ARRAY_FOR_EACH(packet_ids, i) {
		packet.id = net_htonl((uint32_t)packet_ids[i]);
		ret = zsock_send(sock, &packet, sizeof(packet), 0);
		zexpect_equal(ret, sizeof(packet), "Failed to send packet ID %d (%d)",
			      packet_ids[i], errno);
	}

	ret = k_sem_take(&stop_peer_warm, K_SECONDS(1));
	zexpect_ok(ret, "The client did not get its replies");

	ret = zperf_udp_download_stop();
	zexpect_ok(ret, "Failed to stop UDP server (%d)", ret);

	ret = atomic_get(&stop_peer_rounds);
	zexpect_true(ret < STOP_PEER_ROUNDS,
		     "The stop waited for the client to end (%d rounds)", ret);

	k_thread_priority_set(k_current_get(), old_prio);
	ret = k_thread_join(&stop_peer_thread, K_SECONDS(3));
	zexpect_ok(ret, "The client thread did not end");
	zsock_close(sock);
}

/* The server's byte count against what the client sent over TCP. An iperf2
 * server counts until the client closes the connection, so it sees every
 * byte. An iperf3 server counts until the client ends the test on the
 * control connection, which can overtake the last of the data, so it may
 * see a little less, as iperf3 itself reports.
 */
static void check_tcp_total(uint64_t server_len, uint64_t client_len)
{
	if (IS_ENABLED(CONFIG_NET_ZPERF_IPERF3)) {
		zassert_true(server_len <= client_len,
			     "TCP server received %" PRIu64 " bytes, client sent %" PRIu64,
			     server_len, client_len);
		zassert_true(client_len - server_len < client_len / 10,
			     "TCP server received %" PRIu64 " bytes, client sent %" PRIu64,
			     server_len, client_len);
		return;
	}

	zassert_equal(server_len, client_len,
		      "TCP server received %" PRIu64 " bytes, client sent %" PRIu64,
		      server_len, client_len);
}

ZTEST(zperf_api, test_tcp_upload_download)
{
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_tcp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start TCP server (%d)", ret);

	fill_upload_params(&upload_param);

	/* Blocking upload for TEST_DURATION_MS. */
	ret = zperf_tcp_upload(&upload_param, &client_results);
	zassert_ok(ret, "TCP upload failed (%d)", ret);

	/* Client side stats. */
	zassert_true(client_results.nb_packets_sent > 0,
		     "Client did not send any TCP packets");
	zassert_true(client_results.total_len > 0,
		     "Client did not transfer any TCP data");
	zassert_equal(client_results.packet_size, TEST_PACKET_SIZE,
		      "Unexpected client packet size %u",
		      client_results.packet_size);
	zassert_true(client_results.client_time_in_us > 0,
		     "Client transfer time not reported");

	/* Server side: the FINISHED callback fires when the client closes. */
	ret = k_sem_take(&session_finished, TEST_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for TCP server session to finish");
	zassert_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "TCP server session did not finish cleanly (status %d)",
		      server_last_status);
	zassert_true(server_results.total_len > 0,
		     "TCP server did not report any received data");

	check_tcp_total(server_results.total_len, client_results.total_len);
}

/* TCP copies the data of zero-copy sends for now, but the upload still goes
 * through its buffers and the completions of the sends from them.
 */
ZTEST(zperf_api, test_tcp_upload_zerocopy)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_SOCKETS_ZEROCOPY);

	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_tcp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start TCP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.zerocopy = true;

	ret = zperf_tcp_upload(&upload_param, &client_results);
	zassert_ok(ret, "TCP upload with zero copy failed (%d)", ret);

	/* More blocks than buffers, so the buffers were filled again */
	zexpect_true(client_results.nb_packets_sent > TEST_ZC_BUF_COUNT,
		     "Only %u blocks sent", client_results.nb_packets_sent);
	zexpect_equal(client_results.nb_packets_errors, 0U, "%u send errors",
		      client_results.nb_packets_errors);

	ret = k_sem_take(&session_finished, TEST_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for TCP server session to finish");
	zassert_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "TCP server session did not finish cleanly (status %d)",
		      server_last_status);

	check_tcp_total(server_results.total_len, client_results.total_len);
}

ZTEST(zperf_api, test_tcp_upload_zerocopy_not_supported)
{
	Z_TEST_SKIP_IFDEF(CONFIG_NET_SOCKETS_ZEROCOPY);

	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	struct zperf_results client_results = { 0 };
	int ret;

	ret = zperf_tcp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start TCP server (%d)", ret);

	fill_upload_params(&upload_param);
	upload_param.options.zerocopy = true;

	ret = zperf_tcp_upload(&upload_param, &client_results);
	zexpect_equal(ret, -ENOTSUP, "Zero copy upload without NET_SOCKETS_ZEROCOPY returned %d",
		      ret);
}

ZTEST(zperf_api, test_udp_upload_async)
{
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	int ret;

	ret = zperf_udp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start UDP server (%d)", ret);

	fill_upload_params(&upload_param);

	/* Non-blocking upload, results are delivered through the callback. */
	ret = zperf_udp_upload_async(&upload_param, client_upload_cb, NULL);
	zassert_ok(ret, "UDP async upload failed to start (%d)", ret);

	/* Client side: wait for the upload to complete via the callback. */
	ret = k_sem_take(&upload_finished, UPLOAD_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for UDP async upload to finish");
	zassert_equal(client_last_status, ZPERF_SESSION_FINISHED,
		      "UDP async upload did not finish cleanly (status %d)",
		      client_last_status);
	zassert_true(client_async_results.nb_packets_sent > 0,
		     "Client did not send any UDP packets");
	zassert_true(client_async_results.nb_packets_rcvd > 0,
		     "Server did not report any received packets to client");
	zassert_true(client_async_results.nb_packets_rcvd <=
			     client_async_results.nb_packets_sent,
		     "Server received more packets (%u) than were sent (%u)",
		     client_async_results.nb_packets_rcvd,
		     client_async_results.nb_packets_sent);

	/* Server side: verify the FINISHED callback stats. */
	ret = k_sem_take(&session_finished, TEST_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for UDP server session to finish");
	zassert_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "UDP server session did not finish cleanly (status %d)",
		      server_last_status);
	zassert_true(server_results.nb_packets_rcvd > 0,
		     "UDP server did not receive any packets");
	zassert_true(server_results.total_len > 0,
		     "UDP server did not report any received data");
}

ZTEST(zperf_api, test_tcp_upload_async)
{
	struct zperf_download_params download_param = {
		.port = TEST_PORT,
	};
	struct zperf_upload_params upload_param;
	int ret;

	ret = zperf_tcp_download(&download_param, server_session_cb, NULL);
	zassert_ok(ret, "Failed to start TCP server (%d)", ret);

	fill_upload_params(&upload_param);

	/* Non-blocking upload, results are delivered through the callback. */
	ret = zperf_tcp_upload_async(&upload_param, client_upload_cb, NULL);
	zassert_ok(ret, "TCP async upload failed to start (%d)", ret);

	/* Client side: wait for the upload to complete via the callback. */
	ret = k_sem_take(&upload_finished, UPLOAD_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for TCP async upload to finish");
	zassert_equal(client_last_status, ZPERF_SESSION_FINISHED,
		      "TCP async upload did not finish cleanly (status %d)",
		      client_last_status);
	zassert_true(client_async_results.nb_packets_sent > 0,
		     "Client did not send any TCP packets");
	zassert_true(client_async_results.total_len > 0,
		     "Client did not transfer any TCP data");

	/* Server side: the FINISHED callback fires when the client closes. */
	ret = k_sem_take(&session_finished, TEST_TIMEOUT);
	zassert_ok(ret, "Timed out waiting for TCP server session to finish");
	zassert_equal(server_last_status, ZPERF_SESSION_FINISHED,
		      "TCP server session did not finish cleanly (status %d)",
		      server_last_status);
	zassert_true(server_results.total_len > 0,
		     "TCP server did not report any received data");

	check_tcp_total(server_results.total_len, client_async_results.total_len);
}

ZTEST_SUITE(zperf_api, NULL, NULL, zperf_before, zperf_after, NULL);
