/*
 * Copyright 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_QUIC_LOG_LEVEL);

#include <stdio.h>
#include <zephyr/ztest_assert.h>
#include <zephyr/misc/lorem_ipsum.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/loopback.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/net/quic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/fdtable.h>

#include "net_private.h"
#include "pmtu.h"
#include "quic_internal.h"
#include "quic_stats.h"
#include "quic_test.h"
#include "certificate.h"
#include "certificate_chain.h"

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
#define DBG(fmt, ...) printk(fmt, ##__VA_ARGS__)
#else
#define DBG(fmt, ...)
#endif

#define LOCAL_ADDR_IPV4 "192.0.2.1"
#define LOCAL_ADDR_IPV6 "2001:db8::1"

#define REMOTE_ADDR_IPV4 "192.0.2.2"
#define REMOTE_ADDR_IPV6 "2001:db8::2"

#define QUIC_EXTERNAL_PSK_TAG 42426

static const uint8_t quic_external_psk[] = {
	0x61, 0x02, 0x33, 0x74, 0x95, 0xa6, 0x17, 0x28,
	0x39, 0x4a, 0x5b, 0x6c, 0x7d, 0x8e, 0x9f, 0xb0,
};
static const uint8_t quic_external_psk_id[] = "quic-external-psk";

static struct net_sockaddr_in local_addr_ipv4;
static struct net_sockaddr_in6 local_addr_ipv6;

static struct net_sockaddr_in remote_addr_ipv4;
static struct net_sockaddr_in6 remote_addr_ipv6;

static struct quic_endpoint test_ep_a;
static struct quic_endpoint test_ep_b;

static bool test_started;
static bool test_failure;

/*
 * RFC 9001 Appendix A Test Vectors
 */

/* RFC 9001 Appendix A.1 - Destination Connection ID */
static const uint8_t rfc9001_dcid[] = {
	0x83, 0x94, 0xc8, 0xf0, 0x3e, 0x51, 0x57, 0x08
};

/* RFC 9001 Appendix A.1 - Client Initial Secret */
static const uint8_t rfc9001_client_initial_secret[] = {
	0xc0, 0x0c, 0xf1, 0x51, 0xca, 0x5b, 0xe0, 0x75,
	0xed, 0x0e, 0xbf, 0xb5, 0xc8, 0x03, 0x23, 0xc4,
	0x2d, 0x6b, 0x7d, 0xb6, 0x78, 0x81, 0x28, 0x9a,
	0xf4, 0x00, 0x8f, 0x1f, 0x6c, 0x35, 0x7a, 0xea,
};

/* RFC 9001 Appendix A.1 - Server Initial Secret */
static const uint8_t rfc9001_server_initial_secret[] = {
	0x3c, 0x19, 0x98, 0x28, 0xfd, 0x13, 0x9e, 0xfd,
	0x21, 0x6c, 0x15, 0x5a, 0xd8, 0x44, 0xcc, 0x81,
	0xfb, 0x82, 0xfa, 0x8d, 0x74, 0x46, 0xfa, 0x7d,
	0x78, 0xbe, 0x80, 0x3a, 0xcd, 0xda, 0x95, 0x1b
};

/* RFC 9001 Appendix A.1 - Client Key */
static const uint8_t rfc9001_client_key[] = {
	0x1f, 0x36, 0x96, 0x13, 0xdd, 0x76, 0xd5, 0x46,
	0x77, 0x30, 0xef, 0xcb, 0xe3, 0xb1, 0xa2, 0x2d
};

/* RFC 9001 Appendix A.1 - Client IV */
static const uint8_t rfc9001_client_iv[] = {
	0xfa, 0x04, 0x4b, 0x2f, 0x42, 0xa3, 0xfd, 0x3b,
	0x46, 0xfb, 0x25, 0x5c
};

/* RFC 9001 Appendix A.1 - Client HP Key */
static const uint8_t rfc9001_client_hp[] = {
	0x9f, 0x50, 0x44, 0x9e, 0x04, 0xa0, 0xe8, 0x10,
	0x28, 0x3a, 0x1e, 0x99, 0x33, 0xad, 0xed, 0xd2
};

/* RFC 9001 Appendix A.1 - Server Key */
static const uint8_t rfc9001_server_key[] = {
	0xcf, 0x3a, 0x53, 0x31, 0x65, 0x3c, 0x36, 0x4c,
	0x88, 0xf0, 0xf3, 0x79, 0xb6, 0x06, 0x7e, 0x37
};

/* RFC 9001 Appendix A.1 - Server IV */
static const uint8_t rfc9001_server_iv[] = {
	0x0a, 0xc1, 0x49, 0x3c, 0xa1, 0x90, 0x58, 0x53,
	0xb0, 0xbb, 0xa0, 0x3e
};

/* RFC 9001 Appendix A.1 - Server HP Key */
static const uint8_t rfc9001_server_hp[] = {
	0xc2, 0x06, 0xb8, 0xd9, 0xb9, 0xf0, 0xf3, 0x76,
	0x44, 0x43, 0x0b, 0x49, 0x0e, 0xea, 0xa3, 0x14
};

/*
 * RFC 9001 Appendix A.2 - Client Initial Packet
 *
 * IMPORTANT: The unprotected first byte is 0xc3, which means:
 * - Bits 7-6: 11 = Long header
 * - Bits 5-4: 00 = Initial packet
 * - Bits 3-2: 00 = Reserved
 * - Bits 1-0: 11 = PN Length encoding (3 means 4-byte PN)
 *
 * So the packet number is 4 bytes:  00 00 00 00 (value = 0)
 *
 * Structure:
 * Byte 0: First byte (0xc0 protected / 0xc3 unprotected)
 * Bytes 1-4: Version (00 00 00 01)
 * Byte 5: DCID length (08)
 * Bytes 6-13: DCID (83 94 c8 f0 3e 51 57 08)
 * Byte 14: SCID length (00)
 * Byte 15: Token length (00)
 * Bytes 16-17: Length (44 9e = 1182 as 2-byte varint)
 * Byte 18: PN (7b protected / 00 unprotected)
 * Bytes 19+: Ciphertext
 *
 * pn_offset = 18
 * sample_offset = pn_offset + 4 = 22
 */
static const uint8_t rfc9001_client_initial_protected[] = {
	0xc0, 0x00, 0x00, 0x00, 0x01, 0x08, 0x83, 0x94,
	0xc8, 0xf0, 0x3e, 0x51, 0x57, 0x08, 0x00, 0x00,
	0x44, 0x9e, 0x7b, 0x9a, 0xec, 0x34, 0xd1, 0xb1,
	0xc9, 0x8d, 0xd7, 0x68, 0x9f, 0xb8, 0xec, 0x11,
	0xd2, 0x42, 0xb1, 0x23, 0xdc, 0x9b, 0xd8, 0xba,
	0xb9, 0x36, 0xb4, 0x7d, 0x92, 0xec, 0x35, 0x6c,
	0x0b, 0xab, 0x7d, 0xf5, 0x97, 0x6d, 0x27, 0xcd,
	0x44, 0x9f, 0x63, 0x30, 0x00, 0x99, 0xf3, 0x99
};

struct eth_fake_context {
	struct net_if *iface;
	uint8_t mac_address[6];
};

static struct eth_fake_context eth_fake_data = {
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	.mac_address = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x00 }
};

static struct quic_endpoint *reset_test_ep(struct quic_endpoint *ep)
{
	/* A previous test that recorded an ack-eliciting packet may have left
	 * the PTO timer armed, so ep->recovery.pto_work is still linked in the
	 * system timeout list. Cancel it before memset(): wiping a delayable
	 * work item out from under the timeout list leaves a dangling node that
	 * faults when the timer subsystem next walks it. Safe on the first call
	 * too -- a zeroed work item reads as inactive.
	 */
	k_work_cancel_delayable(&ep->recovery.pto_work);

	memset(ep, 0, sizeof(*ep));
	ep->sock = -1;
	ARRAY_FOR_EACH_PTR(ep->rx_fc.closed, closed) {
		closed->stream_id = QUIC_STREAM_ID_UNASSIGNED;
	}

	quic_recovery_init(ep);
	k_mutex_init(&ep->pending.lock);
	k_mutex_init(&ep->send_lock);

	/* The stream limits a real endpoint starts with, so that frames for
	 * the first streams of the peer are within them.
	 */
	ep->rx_sl.max_bidi = CONFIG_QUIC_INITIAL_MAX_STREAMS_BIDI;
	ep->rx_sl.max_uni = CONFIG_QUIC_INITIAL_MAX_STREAMS_UNI;

	return ep;
}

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

static int eth_fake_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	if (!test_started) {
		return 0;
	}

	return 0;
}

static DEVICE_API(ethernet, eth_fake_api_funcs) = {
	.iface_api.init = eth_fake_iface_init,
	.send = eth_fake_send,
};

ETH_NET_DEVICE_INIT(eth_fake, "eth_fake", NULL, NULL, &eth_fake_data, NULL,
		    CONFIG_ETH_INIT_PRIORITY, &eth_fake_api_funcs, NET_ETH_MTU);

static struct net_if *eth_iface;
static struct net_if *lo0;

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

static void setup_interfaces(void)
{
	struct net_if_addr *ifaddr;

	net_if_foreach(iface_cb, &eth_iface);
	zassert_not_null(eth_iface, "No ethernet interface found");

	ifaddr = net_if_ipv6_addr_add(eth_iface, &local_addr_ipv6.sin6_addr,
				      NET_ADDR_MANUAL, 0);
	if (ifaddr == NULL) {
		DBG("Cannot add IPv6 address %s\n",
		    net_sprint_ipv6_addr(&local_addr_ipv6.sin6_addr));
		zassert_not_null(ifaddr, "local addr");
	}

	ifaddr = net_if_ipv4_addr_add(eth_iface, &local_addr_ipv4.sin_addr,
				      NET_ADDR_MANUAL, 0);
	if (ifaddr == NULL) {
		DBG("Cannot add IPv4 address %s\n",
		    net_sprint_ipv4_addr(&local_addr_ipv4.sin_addr));
		zassert_not_null(ifaddr, "local addr");
	}

	net_if_up(eth_iface);
}

static void setup_certs(void)
{
	int ret;

	ret = tls_credential_add(CA_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_CA_CERTIFICATE,
				 ca_certificate,
				 sizeof(ca_certificate));
	if (ret < 0) {
		LOG_ERR("Failed to register CA certificate: %d", ret);
	}

	ret = tls_credential_add(SERVER_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
				 server_certificate,
				 sizeof(server_certificate));
	if (ret < 0) {
		LOG_ERR("Failed to register server public certificate: %d", ret);
	}

	ret = tls_credential_add(SERVER_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_PRIVATE_KEY,
				 server_private_key, sizeof(server_private_key));
	if (ret < 0) {
		LOG_ERR("Failed to register server private key: %d", ret);
	}

	/* Register client certificate (both client/server certs are signed by same CA) */
	ret = tls_credential_add(CLIENT_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
				 client_certificate,
				 sizeof(client_certificate));
	if (ret < 0) {
		LOG_ERR("Failed to register client public certificate: %d", ret);
	}

	ret = tls_credential_add(CLIENT_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_PRIVATE_KEY,
				 client_private_key, sizeof(client_private_key));
	if (ret < 0) {
		LOG_ERR("Failed to register client private key: %d", ret);
	}

	ret = tls_credential_add(INTERMEDIATE_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_CA_CERTIFICATE,
				 intermediate_certificate,
				 sizeof(intermediate_certificate));
	if (ret < 0) {
		LOG_ERR("Failed to register intermediate CA certificate: %d", ret);
	}

	ret = tls_credential_add(CHAIN_SERVER_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
				 chain_server_certificate,
				 sizeof(chain_server_certificate));
	if (ret < 0) {
		LOG_ERR("Failed to register chain server public certificate: %d", ret);
	}

	ret = tls_credential_add(CHAIN_SERVER_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_PRIVATE_KEY,
				 chain_server_private_key, sizeof(chain_server_private_key));
	if (ret < 0) {
		LOG_ERR("Failed to register chain server private key: %d", ret);
	}

	ret = tls_credential_add(QUIC_EXTERNAL_PSK_TAG, TLS_CREDENTIAL_PSK,
				 quic_external_psk, sizeof(quic_external_psk));
	if (ret < 0) {
		LOG_ERR("Failed to register QUIC PSK: %d", ret);
	}

	ret = tls_credential_add(QUIC_EXTERNAL_PSK_TAG, TLS_CREDENTIAL_PSK_ID,
				 quic_external_psk_id, sizeof(quic_external_psk_id) - 1);
	if (ret < 0) {
		LOG_ERR("Failed to register QUIC PSK identity: %d", ret);
	}
}

ZTEST(net_socket_quic, test_zzzzzz_must_be_the_last_test)
{
	zassert_false(test_failure, "Test fixture failure");
}

static struct test_config {
	int endpoint_count;
	int stream_count;
	int connection_count;
} test_cfg;

static void *setup(void)
{
	setup_certs();

	return &test_cfg;
}

static void test_endpoint_cb(struct quic_endpoint *ep, void *user_data)
{
	struct test_config *cfg = user_data;

	cfg->endpoint_count++;
}

static void test_stream_cb(struct quic_stream *stream, void *user_data)
{
	struct test_config *cfg = user_data;

	cfg->stream_count++;
}

static void test_stream_close_cb(struct quic_stream *stream, void *user_data)
{
	ARG_UNUSED(user_data);
	(void)zsock_close(stream->sock);
}

static void test_connection_cb(struct quic_context *ctx, void *user_data)
{
	struct test_config *cfg = user_data;

	cfg->connection_count++;
}

static void test_connection_close_cb(struct quic_context *ctx, void *user_data)
{
	ARG_UNUSED(user_data);
	(void)quic_connection_close(ctx->sock);
}

static void before(void *arg)
{
	struct test_config *cfg = arg;
	int ret;

	quic_token_cache_clear();

	ret = zsock_inet_pton(NET_AF_INET, LOCAL_ADDR_IPV4, &local_addr_ipv4.sin_addr);
	zassert_equal(ret, 1, "Invalid local IPv4 address");

	ret = zsock_inet_pton(NET_AF_INET6, LOCAL_ADDR_IPV6, &local_addr_ipv6.sin6_addr);
	zassert_equal(ret, 1, "Invalid local IPv6 address");

	ret = zsock_inet_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &remote_addr_ipv4.sin_addr);
	zassert_equal(ret, 1, "Invalid remote IPv4 address");

	ret = zsock_inet_pton(NET_AF_INET6, REMOTE_ADDR_IPV6, &remote_addr_ipv6.sin6_addr);
	zassert_equal(ret, 1, "Invalid remote IPv6 address");

	local_addr_ipv4.sin_family = NET_AF_INET;
	local_addr_ipv4.sin_port = net_htons(4242);

	local_addr_ipv6.sin6_family = NET_AF_INET6;
	local_addr_ipv6.sin6_port = net_htons(4242);

	remote_addr_ipv4.sin_family = NET_AF_INET;
	remote_addr_ipv4.sin_port = net_htons(4242);

	remote_addr_ipv6.sin6_family = NET_AF_INET6;
	remote_addr_ipv6.sin6_port = net_htons(4242);

	setup_interfaces();

	cfg->stream_count = 0;
	cfg->endpoint_count = 0;
	cfg->connection_count = 0;

	quic_stream_foreach(test_stream_cb, cfg);
	if (cfg->stream_count != 0) {
		LOG_ERR("Expected 0 streams at test start (was %d)",
			cfg->stream_count);
		test_failure = true;
	}

	quic_endpoint_foreach(test_endpoint_cb, cfg);
	if (cfg->endpoint_count != 0) {
		LOG_ERR("Expected 0 endpoints at test start (was %d)",
			cfg->endpoint_count);
		test_failure = true;
	}

	quic_context_foreach(test_connection_cb, cfg);
	if (cfg->connection_count != 0) {
		LOG_ERR("Expected 0 connections at test start (was %d)",
			cfg->connection_count);
		test_failure = true;
	}
}

#define MAX_WAIT_COUNT 3
#define WAIT_DELAY_MS 100

static void multi_server_cleanup(void);

/* A reference that a test holds in place of a connection, dropped here if
 * the test stops before it lets the reference go
 */
static struct quic_endpoint *held_listener;

static void after(void *arg)
{
	struct test_config *cfg = arg;
	int loop = MAX_WAIT_COUNT;
	bool fail;

	if (held_listener != NULL) {
		quic_test_endpoint_unref(held_listener);
		held_listener = NULL;
	}

	/* A test that failed half way did not get to stop its server */
	multi_server_cleanup();

	/* Wait a few iterations to allow any pending cleanup to complete */
	while (loop-- > 0) {
		quic_stream_foreach(test_stream_close_cb, cfg);
		if (cfg->stream_count == 0) {
			fail = false;
			break;
		}

		fail = true;
		cfg->stream_count = 0;
		k_sleep(K_MSEC(WAIT_DELAY_MS));
	}

	if (fail) {
		LOG_ERR("Expected 0 streams at test end (was %d)",
			cfg->stream_count);
		test_failure = true;
	}

	loop = MAX_WAIT_COUNT;

	while (loop-- > 0) {
		quic_context_foreach(test_connection_close_cb, cfg);
		if (cfg->connection_count == 0) {
			fail = false;
			break;
		}

		fail = true;
		cfg->connection_count = 0;
		k_sleep(K_MSEC(WAIT_DELAY_MS));
	}

	if (fail) {
		LOG_ERR("Expected 0 connections at test end (was %d)",
			cfg->connection_count);
		test_failure = true;
	}

	loop = MAX_WAIT_COUNT;

	while (loop-- > 0) {
		quic_endpoint_foreach(test_endpoint_cb, cfg);
		if (cfg->endpoint_count == 0) {
			fail = false;
			break;
		}

		fail = true;
		cfg->endpoint_count = 0;
		k_sleep(K_MSEC(WAIT_DELAY_MS));
	}

	if (fail) {
		LOG_ERR("Expected 0 endpoints at test end (was %d)",
			cfg->endpoint_count);
		test_failure = true;
	}

	quic_token_cache_clear();

	cfg->stream_count = 0;
	cfg->endpoint_count = 0;
	cfg->connection_count = 0;
}

static void assert_stream_type_and_id(int sock, int expected_type)
{
	net_socklen_t optlen = sizeof(int);
	uint64_t stream_id = UINT64_MAX;
	int stream_type = -1;
	int ret;

	zassert_true(quic_is_stream_socket(sock), "Socket %d must be a QUIC stream", sock);
	zassert_false(quic_is_connection_socket(sock),
		      "Socket %d must not be reported as a QUIC connection", sock);

	ret = zsock_getsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_STREAM_TYPE,
			       &stream_type, &optlen);
	zassert_equal(ret, 0, "Failed to get stream type on socket %d (%d)", sock, -errno);
	zassert_equal(optlen, sizeof(int), "Unexpected stream type size %u", optlen);
	zassert_equal(stream_type, expected_type,
		      "Socket %d stream type mismatch (%d != %d)",
		      sock, stream_type, expected_type);

	ret = quic_stream_get_id(sock, &stream_id);
	zassert_equal(ret, 0, "Failed to get stream ID on socket %d (%d)", sock, ret);
	zassert_equal(stream_id & 0x03, expected_type,
		      "Socket %d stream ID bits mismatch (%" PRIu64 ")", sock, stream_id);
}

static void copy_quic_connection_stats(int sock, struct net_stats_quic *stats)
{
	struct quic_context *ctx;

	zassert_not_null(stats, "Missing stats storage");

	ctx = quic_get_context(sock);
	zassert_not_null(ctx, "Failed to get QUIC context for socket %d", sock);

	memcpy(stats, &ctx->stats, sizeof(*stats));
}

static void copy_quic_global_stats(struct net_stats_quic_global *stats)
{
	zassert_not_null(stats, "Missing global stats storage");
	zassert_not_null(quic_stats, "Missing QUIC global stats");

	memcpy(stats, quic_stats, sizeof(*stats));
}

#if defined(CONFIG_QUIC_STATS_HISTORY)
struct quic_closed_stats_snapshot {
	struct quic_closed_context_stats entries[CONFIG_QUIC_STATS_HISTORY_SIZE];
	size_t count;
};

static void copy_quic_closed_context_stats_cb(const struct quic_closed_context_stats *stats,
					      void *user_data)
{
	struct quic_closed_stats_snapshot *snapshot = user_data;

	zassert_not_null(snapshot, "Missing closed stats snapshot");
	zassert_true(snapshot->count < ARRAY_SIZE(snapshot->entries),
		     "Too many closed stats entries (%zu)", snapshot->count);

	snapshot->entries[snapshot->count++] = *stats;
}

static void copy_quic_closed_context_stats(struct quic_closed_stats_snapshot *snapshot)
{
	zassert_not_null(snapshot, "Missing closed stats snapshot");

	memset(snapshot, 0, sizeof(*snapshot));
	quic_closed_context_stats_foreach(copy_quic_closed_context_stats_cb, snapshot);
}

static int max_quic_closed_context_id(const struct quic_closed_stats_snapshot *snapshot)
{
	int max_id = -1;

	for (size_t i = 0; i < snapshot->count; i++) {
		if (snapshot->entries[i].id > max_id) {
			max_id = snapshot->entries[i].id;
		}
	}

	return max_id;
}

static size_t count_new_quic_closed_contexts(const struct quic_closed_stats_snapshot *snapshot,
					     int baseline_id)
{
	size_t count = 0U;

	for (size_t i = 0; i < snapshot->count; i++) {
		if (snapshot->entries[i].id > baseline_id) {
			count++;
		}
	}

	return count;
}

/* A connection context can close a moment after its socket: the QUIC service
 * thread drops the last reference of a stream once it has handled the frame
 * whose data the application read before closing the stream.
 */
static size_t wait_new_quic_closed_contexts(struct quic_closed_stats_snapshot *snapshot,
					    int baseline_id, size_t expected)
{
	size_t count = count_new_quic_closed_contexts(snapshot, baseline_id);

	for (size_t i = 0U; i < 100U && count < expected; i++) {
		k_sleep(K_MSEC(10));
		copy_quic_closed_context_stats(snapshot);
		count = count_new_quic_closed_contexts(snapshot, baseline_id);
	}

	return count;
}

static const struct quic_closed_context_stats *find_new_quic_closed_context_stats(
	const struct quic_closed_stats_snapshot *snapshot, int baseline_id, bool is_server,
	uint16_t local_port, uint16_t remote_port)
{
	for (size_t i = 0; i < snapshot->count; i++) {
		const struct quic_closed_context_stats *stats = &snapshot->entries[i];
		uint16_t port;
		int ret;

		if (stats->id <= baseline_id) {
			continue;
		}

		if (stats->is_server != is_server) {
			continue;
		}

		ret = net_port_get(net_sad(&stats->local_addr), &port);
		if (ret == 0 && port != local_port) {
			continue;
		}

		ret = net_port_get(net_sad(&stats->remote_addr), &port);
		if (ret == 0 && port != remote_port) {
			continue;
		}

		return stats;
	}

	return NULL;
}
#endif /* CONFIG_QUIC_STATS_HISTORY */

static void assert_quic_stats_zero(const struct net_stats_quic *stats, const char *who)
{
	zassert_equal(stats->handshake_init_rx, 0, "%s handshake_init_rx", who);
	zassert_equal(stats->handshake_init_tx, 0, "%s handshake_init_tx", who);
	zassert_equal(stats->handshake_resp_rx, 0, "%s handshake_resp_rx", who);
	zassert_equal(stats->handshake_resp_tx, 0, "%s handshake_resp_tx", who);
	zassert_equal(stats->invalid_handshake, 0, "%s invalid_handshake", who);
	zassert_equal(stats->peer_not_found, 0, "%s peer_not_found", who);
	zassert_equal(stats->invalid_packet, 0, "%s invalid_packet", who);
	zassert_equal(stats->invalid_key, 0, "%s invalid_key", who);
	zassert_equal(stats->invalid_packet_len, 0, "%s invalid_packet_len", who);
	zassert_equal(stats->decrypt_failed, 0, "%s decrypt_failed", who);
	zassert_equal(stats->drop_rx, 0, "%s drop_rx", who);
	zassert_equal(stats->drop_tx, 0, "%s drop_tx", who);
	zassert_equal(stats->alloc_failed, 0, "%s alloc_failed", who);
	zassert_equal(stats->valid_rx, 0, "%s valid_rx", who);
	zassert_equal(stats->valid_tx, 0, "%s valid_tx", who);
}

static void assert_quic_stats_no_errors(const struct net_stats_quic *stats, const char *who)
{
	zassert_equal(stats->invalid_handshake, 0, "%s invalid_handshake", who);
	zassert_equal(stats->peer_not_found, 0, "%s peer_not_found", who);
	zassert_equal(stats->invalid_packet, 0, "%s invalid_packet", who);
	zassert_equal(stats->invalid_key, 0, "%s invalid_key", who);
	zassert_equal(stats->invalid_packet_len, 0, "%s invalid_packet_len", who);
	zassert_equal(stats->decrypt_failed, 0, "%s decrypt_failed", who);
	zassert_equal(stats->drop_rx, 0, "%s drop_rx", who);
	zassert_equal(stats->drop_tx, 0, "%s drop_tx", who);
	zassert_equal(stats->alloc_failed, 0, "%s alloc_failed", who);
}

static size_t append_cid_transport_param(uint8_t *buf, size_t buf_len,
					 uint64_t param_id,
					 const uint8_t *cid, size_t cid_len)
{
	size_t pos = 0;
	int ret;

	ret = quic_put_varint(&buf[pos], buf_len - pos, param_id);
	zassert_true(ret > 0, "Failed to encode transport param id %" PRIu64, param_id);
	pos += ret;

	ret = quic_put_varint(&buf[pos], buf_len - pos, cid_len);
	zassert_true(ret > 0, "Failed to encode transport param len %zu", cid_len);
	pos += ret;

	zassert_true(pos + cid_len <= buf_len,
		     "Transport param buffer too small (%zu > %zu)", pos + cid_len, buf_len);
	memcpy(&buf[pos], cid, cid_len);
	pos += cid_len;

	return pos;
}

static size_t append_varint_transport_param(uint8_t *buf, size_t buf_len,
					    uint64_t param_id, uint64_t value)
{
	uint8_t value_buf[8];
	size_t pos = 0;
	int ret;
	int value_len;

	ret = quic_put_varint(&buf[pos], buf_len - pos, param_id);
	zassert_true(ret > 0, "Failed to encode transport param id %" PRIu64, param_id);
	pos += ret;

	value_len = quic_put_varint(value_buf, sizeof(value_buf), value);
	zassert_true(value_len > 0, "Failed to encode transport param value %" PRIu64, value);

	ret = quic_put_varint(&buf[pos], buf_len - pos, value_len);
	zassert_true(ret > 0, "Failed to encode transport param value len %d", value_len);
	pos += ret;

	zassert_true(pos + value_len <= buf_len,
		     "Transport param buffer too small (%zu > %zu)", pos + value_len, buf_len);
	memcpy(&buf[pos], value_buf, value_len);
	pos += value_len;

	return pos;
}

static void build_test_retry_info(struct quic_long_header_info *info,
				  uint8_t *packet,
				  const uint8_t *src_conn_id,
				  uint8_t src_conn_id_len,
				  const uint8_t *token,
				  size_t token_len)
{
	memset(info, 0, sizeof(*info));
	memset(packet, 0, QUIC_AEAD_TAG_LEN);

	info->packet = packet;
	info->ptype = QUIC_PACKET_TYPE_RETRY;
	info->src_conn_id = src_conn_id;
	info->src_conn_id_len = src_conn_id_len;
	info->token = token;
	info->token_len = token_len;
	info->total_len = QUIC_AEAD_TAG_LEN;
}

/* Test 010: Basic connection open/close */
ZTEST(net_socket_quic, test_010_open_connection_and_close)
{
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	int ret;

	ret = quic_connection_open((struct net_sockaddr *)&remote_addr_ipv4,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);

	ctx = quic_get_context(ret);
	zassert_not_null(ctx, "Failed to get QUIC context for socket %d", ret);
	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	zassert_not_null(ep, "Failed to get QUIC endpoint for socket %d", ret);

	zassert_equal(1, atomic_get(&ctx->refcount),
		      "Invalid refcount %d", (int)atomic_get(&ctx->refcount));
	zassert_equal(ep->crypto.tls.ks.key_exchange_group,
		      MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1,
		      "Unexpected default key exchange group 0x%04x",
		      ep->crypto.tls.ks.key_exchange_group);

	ret = quic_connection_close(ret);
	zassert_equal(0, ret, "Failed to close QUIC connection (%d)", ret);

	zassert_equal(0, atomic_get(&ctx->refcount),
		      "Invalid refcount %d after close", (int)atomic_get(&ctx->refcount));
}

ZTEST(net_socket_quic, test_011_open_connection_family_mismatch)
{
	int ret;

	/* A local address of a different family than the remote cannot be
	 * used for the endpoint. Repeat past the sizes of the endpoint and
	 * context pools: every failed open must return its slab block and
	 * context, otherwise a later valid open fails with -ENOMEM.
	 */
	for (int i = 0; i < CONFIG_QUIC_MAX_ENDPOINTS + 1; i++) {
		ret = quic_connection_open((struct net_sockaddr *)&remote_addr_ipv4,
					   (struct net_sockaddr *)&local_addr_ipv6);
		zassert_equal(ret, -EAFNOSUPPORT,
			      "Expected -EAFNOSUPPORT, got %d", ret);
	}

	/* The pools were not leaked, so a valid open still works. */
	ret = quic_connection_open((struct net_sockaddr *)&remote_addr_ipv4,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	zassert_equal(0, quic_connection_close(ret),
		      "Failed to close QUIC connection");
}

ZTEST(net_socket_quic, test_015_alpn_list_must_leave_room_for_terminator)
{
	/* One more protocol than alpn_list can hold together with its NULL
	 * terminator. Accepting this writes the terminator past the array.
	 */
	static const char * const too_many[ALPN_MAX_PROTOCOLS + 1] = {
		[0 ... ALPN_MAX_PROTOCOLS] = "h3",
	};
	static const char * const just_right[ALPN_MAX_PROTOCOLS] = {
		[0 ... ALPN_MAX_PROTOCOLS - 1] = "h3",
	};
	int sock;
	int ret;

	ret = quic_connection_open((struct net_sockaddr *)&remote_addr_ipv4,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	sock = ret;

	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_ALPN_LIST,
			       too_many, sizeof(too_many));
	zassert_equal(ret, -1, "Oversized ALPN list must be rejected");
	zassert_equal(errno, EINVAL, "Expected EINVAL, got %d", errno);

	/* A full list that still leaves room for the terminator is fine. */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_ALPN_LIST,
			       just_right, sizeof(just_right));
	zassert_equal(ret, 0, "Maximum sized ALPN list must be accepted (%d)", -errno);

	ret = quic_connection_close(sock);
	zassert_equal(0, ret, "Failed to close QUIC connection (%d)", ret);
}

/* Test 020: Stream open/close */
ZTEST(net_socket_quic, test_020_open_stream_and_close)
{
	struct quic_context *ctx;
	int ret, conn_sock, stream_sock;

	/* Use server-side connection (no remote_addr) to avoid handshake */
	ret = quic_connection_open(NULL,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);

	conn_sock = ret;

	ctx = quic_get_context(ret);
	zassert_not_null(ctx, "Failed to get QUIC context for socket %d", ret);

	zassert_equal(1, atomic_get(&ctx->refcount),
		      "Invalid refcount %d", (int)atomic_get(&ctx->refcount));

	ret = quic_stream_open(conn_sock, QUIC_STREAM_SERVER,
			       QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(ret >= 0, "Failed to open QUIC stream (%d)", ret);

	stream_sock = ret;

	/* Stream will keep connection alive */
	zassert_equal(2, atomic_get(&ctx->refcount),
		      "Invalid refcount %d after close", (int)atomic_get(&ctx->refcount));

	ret = quic_stream_close(stream_sock);
	zassert_equal(0, ret, "Failed to close QUIC stream (%d)", ret);

	zassert_equal(1, atomic_get(&ctx->refcount),
		      "Invalid refcount %d after close", (int)atomic_get(&ctx->refcount));

	ret = quic_connection_close(conn_sock);
	zassert_equal(0, ret, "Failed to close QUIC connection (%d)", ret);

	zassert_equal(0, atomic_get(&ctx->refcount),
		      "Invalid refcount %d after close", (int)atomic_get(&ctx->refcount));
}

ZTEST(net_socket_quic, test_030_socket_kind_helpers)
{
	uint64_t stream_id = UINT64_MAX;
	int ret, conn_sock, stream_sock, udp_sock;

	ret = quic_connection_open(NULL,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	conn_sock = ret;

	ret = quic_stream_open(conn_sock, QUIC_STREAM_SERVER,
			       QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(ret >= 0, "Failed to open QUIC stream (%d)", ret);
	stream_sock = ret;

	udp_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(udp_sock >= 0, "Failed to open UDP socket (%d)", -errno);

	zassert_true(quic_is_connection_socket(conn_sock),
		     "Connection socket %d must be recognized", conn_sock);
	zassert_false(quic_is_stream_socket(conn_sock),
		      "Connection socket %d must not be reported as a stream", conn_sock);

	zassert_true(quic_is_stream_socket(stream_sock),
		     "Stream socket %d must be recognized", stream_sock);
	zassert_false(quic_is_connection_socket(stream_sock),
		      "Stream socket %d must not be reported as a connection", stream_sock);

	zassert_false(quic_is_stream_socket(udp_sock),
		      "UDP socket %d must not be reported as a QUIC stream", udp_sock);
	zassert_false(quic_is_connection_socket(udp_sock),
		      "UDP socket %d must not be reported as a QUIC connection", udp_sock);

	ret = quic_stream_get_id(conn_sock, &stream_id);
	zassert_equal(ret, -ENOENT, "Connection socket must reject quic_stream_get_id (%d)", ret);

	ret = quic_stream_get_id(udp_sock, &stream_id);
	zassert_equal(ret, -ENOENT, "UDP socket must reject quic_stream_get_id (%d)", ret);

	ret = zsock_close(udp_sock);
	zassert_equal(ret, 0, "Failed to close UDP socket %d (%d)", udp_sock, -errno);

	ret = quic_stream_close(stream_sock);
	zassert_equal(ret, 0, "Failed to close QUIC stream (%d)", ret);

	ret = quic_connection_close(conn_sock);
	zassert_equal(ret, 0, "Failed to close QUIC connection (%d)", ret);
}

ZTEST(net_socket_quic, test_040_stream_type_helpers_for_local_streams)
{
	int ret, conn_sock, bidi_stream_sock, uni_stream_sock;

	ret = quic_connection_open(NULL,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	conn_sock = ret;

	ret = quic_stream_open(conn_sock, QUIC_STREAM_SERVER,
			       QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(ret >= 0, "Failed to open bidirectional QUIC stream (%d)", ret);
	bidi_stream_sock = ret;

	ret = quic_stream_open(conn_sock, QUIC_STREAM_SERVER,
			       QUIC_STREAM_UNIDIRECTIONAL, 0);
	zassert_true(ret >= 0, "Failed to open unidirectional QUIC stream (%d)", ret);
	uni_stream_sock = ret;

	assert_stream_type_and_id(bidi_stream_sock,
				  QUIC_STREAM_SERVER | QUIC_STREAM_BIDIRECTIONAL);
	assert_stream_type_and_id(uni_stream_sock,
				  QUIC_STREAM_SERVER | QUIC_STREAM_UNIDIRECTIONAL);

	ret = quic_stream_close(uni_stream_sock);
	zassert_equal(ret, 0, "Failed to close unidirectional stream (%d)", ret);

	ret = quic_stream_close(bidi_stream_sock);
	zassert_equal(ret, 0, "Failed to close bidirectional stream (%d)", ret);

	ret = quic_connection_close(conn_sock);
	zassert_equal(ret, 0, "Failed to close QUIC connection (%d)", ret);
}

ZTEST(net_socket_quic, test_041_local_stream_ids_count_per_direction)
{
	static const struct {
		int direction;
		uint64_t id;
	} opens[] = {
		/* The IDs of each type are used in order (RFC 9000 ch. 2.1),
		 * whatever streams of the other direction are opened between
		 * them.
		 */
		{ QUIC_STREAM_BIDIRECTIONAL, 1 },
		{ QUIC_STREAM_UNIDIRECTIONAL, 3 },
		{ QUIC_STREAM_UNIDIRECTIONAL, 7 },
		{ QUIC_STREAM_BIDIRECTIONAL, 5 },
	};
	int socks[ARRAY_SIZE(opens)];
	int ret, conn_sock;

	ret = quic_connection_open(NULL,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	conn_sock = ret;

	ARRAY_FOR_EACH(opens, i) {
		uint64_t stream_id = UINT64_MAX;

		ret = quic_stream_open(conn_sock, QUIC_STREAM_SERVER, opens[i].direction, 0);
		zassert_true(ret >= 0, "Failed to open stream %zu (%d)", i, ret);
		socks[i] = ret;

		ret = quic_stream_get_id(socks[i], &stream_id);
		zassert_equal(ret, 0, "Failed to get the ID of stream %zu (%d)", i, ret);
		zexpect_equal(stream_id, opens[i].id, "Stream %zu got ID %" PRIu64 ", expected %"
			      PRIu64, i, stream_id, opens[i].id);
	}

	ARRAY_FOR_EACH(socks, i) {
		ret = quic_stream_close(socks[i]);
		zassert_equal(ret, 0, "Failed to close stream %zu (%d)", i, ret);
	}

	ret = quic_connection_close(conn_sock);
	zassert_equal(ret, 0, "Failed to close QUIC connection (%d)", ret);
}

/* Test 050: Variable-length integer encoding/decoding */
ZTEST(net_socket_quic, test_050_len_encode_decode)
{
	/* The values here are taken from RFC9000 Appending A.1 */
	uint8_t buf8[] = { 0xc2, 0x19, 0x7c, 0x5e, 0xff, 0x14, 0xe8, 0x8c };
	uint8_t buf4[] = { 0x9d, 0x7f, 0x3e, 0x7d };
	uint8_t buf2[] = { 0x7b, 0xbd };
	uint8_t buf1[] = { 0x25 };
	uint8_t encoded[8];
	uint64_t val;
	int ret;

	ret = quic_get_len(buf8, sizeof(buf8), &val);
	zassert_equal(ret, 8, "Failed to decode length from 8-byte buffer (%d)", ret);
	ret = quic_put_len(encoded, sizeof(encoded), val);
	zassert_ok(ret, "Failed to encode length to 8-byte buffer (%d)", ret);
	zassert_mem_equal(buf8, encoded, sizeof(buf8),
			  "Encoded 8-byte buffer does not match original");
	memset(encoded, 0, sizeof(encoded));

	ret = quic_get_len(buf4, sizeof(buf4), &val);
	zassert_equal(ret, 4, "Failed to decode length from 4-byte buffer (%d)", ret);
	ret = quic_put_len(encoded, sizeof(encoded), val);
	zassert_ok(ret, "Failed to encode length to 4-byte buffer (%d)", ret);
	zassert_mem_equal(buf4, encoded, sizeof(buf4),
			  "Encoded 4-byte buffer does not match original");
	memset(encoded, 0, sizeof(encoded));

	ret = quic_get_len(buf2, sizeof(buf2), &val);
	zassert_equal(ret, 2, "Failed to decode length from 2-byte buffer (%d)", ret);
	ret = quic_put_len(encoded, sizeof(encoded), val);
	zassert_ok(ret, "Failed to encode length to 2-byte buffer (%d)", ret);
	zassert_mem_equal(buf2, encoded, sizeof(buf2),
			  "Encoded 2-byte buffer does not match original");
	memset(encoded, 0, sizeof(encoded));

	ret = quic_get_len(buf1, sizeof(buf1), &val);
	zassert_equal(ret, 1, "Failed to decode length from 1-byte buffer (%d)", ret);
	ret = quic_put_len(encoded, sizeof(encoded), val);
	zassert_ok(ret, "Failed to encode length to 1-byte buffer (%d)", ret);
	zassert_mem_equal(buf1, encoded, sizeof(buf1),
			  "Encoded 1-byte buffer does not match original");
}

ZTEST(net_socket_quic, test_060_varint_helpers_reject_invalid_buffers)
{
	uint8_t buf[1] = { 0 };
	uint64_t val = 0;
	int ret;

	ret = quic_get_len(buf, 0, &val);
	zassert_equal(ret, -EINVAL, "Zero-length varint input must fail (%d)", ret);

	ret = quic_put_varint(buf, sizeof(buf), 0x40);
	zassert_equal(ret, -EINVAL, "Too-small varint output buffer must fail (%d)", ret);
}

ZTEST(net_socket_quic, test_070_version_negotiation_packet)
{
	static const uint8_t peer_scid[] = { 0xaa, 0xbb, 0xcc, 0xdd };
	static const uint8_t peer_dcid[] = { 0x01, 0x02, 0x03, 0x04,
					     0x05, 0x06, 0x07, 0x08 };
	static const uint8_t version0[] = { 0x00, 0x00, 0x00, 0x00 };
	static const uint8_t version1[] = {
		(QUIC_VERSION_1 >> 24) & 0xff,
		(QUIC_VERSION_1 >> 16) & 0xff,
		(QUIC_VERSION_1 >> 8) & 0xff,
		QUIC_VERSION_1 & 0xff
	};
	uint8_t packet[32];
	size_t pos = 0;
	int ret;

	ret = quic_build_version_negotiation_packet(packet, sizeof(packet),
						    peer_scid, sizeof(peer_scid),
						    peer_dcid, sizeof(peer_dcid));
	zassert_true(ret > 0, "Failed to build Version Negotiation packet (%d)", ret);

	zassert_equal(packet[pos++] & 0xc0, 0xc0, "Invalid VN first byte");
	zassert_mem_equal(&packet[pos], version0, 4, "VN packet must use version 0");
	pos += 4;

	zassert_equal(packet[pos++], sizeof(peer_scid), "Unexpected DCID length");
	zassert_mem_equal(&packet[pos], peer_scid, sizeof(peer_scid),
			  "VN DCID must echo peer SCID");
	pos += sizeof(peer_scid);

	zassert_equal(packet[pos++], sizeof(peer_dcid), "Unexpected SCID length");
	zassert_mem_equal(&packet[pos], peer_dcid, sizeof(peer_dcid),
			  "VN SCID must echo peer DCID");
	pos += sizeof(peer_dcid);

	zassert_mem_equal(&packet[pos],
			  version1,
			  4,
			  "VN packet must advertise QUIC v1");
}

ZTEST(net_socket_quic, test_080_frame_type_level_validation)
{
	int ret;

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_STREAM_BASE,
					 QUIC_SECRET_LEVEL_INITIAL);
	zassert_equal(ret, -EPROTO, "STREAM must be forbidden in Initial (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_NEW_TOKEN,
					 QUIC_SECRET_LEVEL_HANDSHAKE);
	zassert_equal(ret, -EPROTO, "NEW_TOKEN must be forbidden in Handshake (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_PATH_CHALLENGE,
					 QUIC_SECRET_LEVEL_INITIAL);
	zassert_equal(ret, -EPROTO, "PATH_CHALLENGE must be forbidden in Initial (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_HANDSHAKE_DONE,
					 QUIC_SECRET_LEVEL_APPLICATION);
	zassert_equal(ret, 0, "HANDSHAKE_DONE must be allowed in Application (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_CRYPTO,
					 QUIC_SECRET_LEVEL_HANDSHAKE);
	zassert_equal(ret, 0, "CRYPTO must be allowed in Handshake (%d)", ret);

	ret = quic_validate_frame_type(0x30, QUIC_SECRET_LEVEL_APPLICATION);
	zassert_equal(ret, -ENOTSUP, "Unknown frame type must be rejected (%d)", ret);

	/* RFC 9000 ch. 12.5: a transport close in every packet number space,
	 * an application close only in the application data one.
	 */
	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT,
				       QUIC_SECRET_LEVEL_INITIAL);
	zassert_equal(ret, 0, "Transport close must be allowed in Initial (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT,
				       QUIC_SECRET_LEVEL_HANDSHAKE);
	zassert_equal(ret, 0, "Transport close must be allowed in Handshake (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
				       QUIC_SECRET_LEVEL_INITIAL);
	zassert_equal(ret, -EPROTO, "Application close must be forbidden in Initial (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
				       QUIC_SECRET_LEVEL_HANDSHAKE);
	zassert_equal(ret, -EPROTO, "Application close must be forbidden in Handshake (%d)",
		      ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
				       QUIC_SECRET_LEVEL_APPLICATION);
	zassert_equal(ret, 0, "Application close must be allowed in Application (%d)", ret);
}

ZTEST(net_socket_quic, test_081_0rtt_frame_type_level_validation)
{
	int ret;

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_STREAM_BASE,
					 QUIC_SECRET_LEVEL_EARLY);
	zassert_equal(ret, 0, "STREAM must be allowed in 0-RTT (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_MAX_DATA,
					 QUIC_SECRET_LEVEL_EARLY);
	zassert_equal(ret, 0, "MAX_DATA must be allowed in 0-RTT (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_PATH_CHALLENGE,
					 QUIC_SECRET_LEVEL_EARLY);
	zassert_equal(ret, 0, "PATH_CHALLENGE must be allowed in 0-RTT (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_ACK,
					 QUIC_SECRET_LEVEL_EARLY);
	zassert_equal(ret, -EPROTO, "ACK must be forbidden in 0-RTT (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_CRYPTO,
					 QUIC_SECRET_LEVEL_EARLY);
	zassert_equal(ret, -EPROTO, "CRYPTO must be forbidden in 0-RTT (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_NEW_TOKEN,
					 QUIC_SECRET_LEVEL_EARLY);
	zassert_equal(ret, -EPROTO, "NEW_TOKEN must be forbidden in 0-RTT (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_PATH_RESPONSE,
					 QUIC_SECRET_LEVEL_EARLY);
	zassert_equal(ret, -EPROTO, "PATH_RESPONSE must be forbidden in 0-RTT (%d)", ret);

	ret = quic_validate_frame_type(QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
				       QUIC_SECRET_LEVEL_EARLY);
	zassert_equal(ret, 0, "Application close must be allowed in 0-RTT (%d)", ret);
}

ZTEST(net_socket_quic, test_082_client_early_data_arming_uses_session_state)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	enum quic_secret_level expected_level;

	ep->is_server = false;
	ep->crypto.tls.is_initialized = true;
	ep->crypto.tls.session_state_valid = true;
	ep->crypto.tls.early_data_offered = true;
	ep->crypto.tls.session_state.max_early_data_size = 4096U;
	ep->crypto.early.initialized = true;

	expected_level = IS_ENABLED(CONFIG_QUIC_0RTT) ?
		QUIC_SECRET_LEVEL_EARLY : QUIC_SECRET_LEVEL_APPLICATION;

	zassert_equal(quic_early_data_is_armed(ep), IS_ENABLED(CONFIG_QUIC_0RTT),
		      "Imported session state should only arm 0-RTT when enabled");
	zassert_equal(quic_stream_send_level(ep), expected_level,
		      "Unexpected send level when early data is configured");

	ep->crypto.tls.session_state_valid = false;
	zassert_false(quic_early_data_is_armed(ep),
		      "Missing resumable session state must disable 0-RTT");
	zassert_equal(quic_stream_send_level(ep), QUIC_SECRET_LEVEL_APPLICATION,
		      "Missing resumable state must fall back to application keys");
}

ZTEST(net_socket_quic, test_083_client_early_data_decision_tracks_encrypted_extensions)
{
	static const uint8_t accept_ee[] = {
		0x00, 0x04,
		0x00, TLS_EXT_EARLY_DATA, 0x00, 0x00,
	};
	static const uint8_t reject_ee[] = { 0x00, 0x00 };
	static const uint8_t early_data_with_body[] = {
		0x00, 0x05,
		0x00, TLS_EXT_EARLY_DATA, 0x00, 0x01, 0x00,
	};
	struct quic_tls_context tls = { 0 };
	int ret;

	/* An early_data reply to a client that did not offer 0-RTT is an
	 * unsolicited extension (RFC 8446 ch. 4.2).
	 */
	ret = parse_encrypted_extensions(&tls, accept_ee, sizeof(accept_ee));
	zexpect_equal(ret, -EPROTONOSUPPORT, "Unsolicited early_data: expected %d, got %d",
		      -EPROTONOSUPPORT, ret);
	zexpect_false(tls.early_data_accepted, "Unsolicited early_data accepted 0-RTT");

	tls.early_data_offered = true;

	if (IS_ENABLED(CONFIG_QUIC_0RTT)) {
		ret = parse_encrypted_extensions(&tls, early_data_with_body,
						 sizeof(early_data_with_body));
		zexpect_equal(ret, -EINVAL, "early_data with a body: expected %d, got %d",
			      -EINVAL, ret);
		zexpect_false(tls.early_data_accepted, "early_data with a body accepted 0-RTT");
	}

	ret = parse_encrypted_extensions(&tls, accept_ee, sizeof(accept_ee));
	if (IS_ENABLED(CONFIG_QUIC_0RTT)) {
		zassert_ok(ret, "EncryptedExtensions with early_data should parse (%d)", ret);
		zassert_true(tls.early_data_accepted,
			     "early_data extension should mark 0-RTT as accepted");
		zassert_false(tls.early_data_rejected,
			      "Accepted early data must not leave rejection state set");
	} else {
		zassert_equal(ret, -EPROTONOSUPPORT,
			      "EncryptedExtensions must reject early_data when disabled");
	}

	tls.early_data_accepted = false;
	tls.early_data_rejected = false;

	ret = parse_encrypted_extensions(&tls, reject_ee, sizeof(reject_ee));
	zassert_ok(ret, "EncryptedExtensions without early_data should parse (%d)", ret);
	zassert_false(tls.early_data_accepted,
		      "Missing early_data extension must reject 0-RTT");
	zassert_true(tls.early_data_rejected,
		     "Rejected 0-RTT must be recorded for replay fallback");
}

/* The client checks the protocol the server chose. One it offered becomes
 * the negotiated protocol. Any other choice, or no choice at all, fails
 * the handshake with no_application_protocol (RFC 9001 ch. 8.1). The
 * reply must name exactly one protocol (RFC 7301 ch. 3.1) in one ALPN
 * extension, and a reply to a client that offered none is an unsolicited
 * extension (RFC 8446 ch. 4.2).
 */
ZTEST(net_socket_quic, test_614_client_checks_the_protocol_the_server_chose)
{
	static const uint8_t selected_h3[] = {
		0x00, 0x09,
		0x00, TLS_EXT_ALPN, 0x00, 0x05,
		0x00, 0x03, 0x02, 'h', '3',
	};
	static const uint8_t selected_not_offered[] = {
		0x00, 0x09,
		0x00, TLS_EXT_ALPN, 0x00, 0x05,
		0x00, 0x03, 0x02, 'h', '2',
	};
	static const uint8_t selected_prefix[] = {
		0x00, 0x08,
		0x00, TLS_EXT_ALPN, 0x00, 0x04,
		0x00, 0x02, 0x01, 'h',
	};
	static const uint8_t no_alpn[] = { 0x00, 0x00 };
	static const uint8_t two_protocols[] = {
		0x00, 0x0c,
		0x00, TLS_EXT_ALPN, 0x00, 0x08,
		0x00, 0x06, 0x02, 'h', '3', 0x02, 'h', '3',
	};
	static const uint8_t empty_name[] = {
		0x00, 0x07,
		0x00, TLS_EXT_ALPN, 0x00, 0x03,
		0x00, 0x01, 0x00,
	};
	static const uint8_t empty_list[] = {
		0x00, 0x06,
		0x00, TLS_EXT_ALPN, 0x00, 0x02,
		0x00, 0x00,
	};
	static const uint8_t trailing_byte[] = {
		0x00, 0x0a,
		0x00, TLS_EXT_ALPN, 0x00, 0x06,
		0x00, 0x03, 0x02, 'h', '3', 0x00,
	};
	static const uint8_t name_past_list[] = {
		0x00, 0x09,
		0x00, TLS_EXT_ALPN, 0x00, 0x05,
		0x00, 0x03, 0x03, 'h', '3',
	};
	static const uint8_t two_alpn_extensions[] = {
		0x00, 0x14,
		0x00, TLS_EXT_ALPN, 0x00, 0x05,
		0x00, 0x03, 0x02, 'h', '3',
		0x00, TLS_EXT_ALPN, 0x00, 0x07,
		0x00, 0x05, 0x04, 'e', 'c', 'h', 'o',
	};
	static const struct {
		const uint8_t *msg;
		size_t len;
		int expected;
		const char *what;
	} cases[] = {
		{ selected_not_offered, sizeof(selected_not_offered), -ENOPROTOOPT,
		  "a protocol that was not offered" },
		{ selected_prefix, sizeof(selected_prefix), -ENOPROTOOPT,
		  "a prefix of an offered protocol" },
		{ no_alpn, sizeof(no_alpn), -ENOPROTOOPT, "no ALPN extension" },
		{ two_protocols, sizeof(two_protocols), -EINVAL, "two protocols" },
		{ empty_name, sizeof(empty_name), -EINVAL, "an empty protocol name" },
		{ empty_list, sizeof(empty_list), -EINVAL, "an empty protocol list" },
		{ trailing_byte, sizeof(trailing_byte), -EINVAL,
		  "a byte after the protocol list" },
		{ name_past_list, sizeof(name_past_list), -EINVAL,
		  "a name longer than the list" },
	};
	struct quic_tls_context tls = { 0 };
	int ret;

	BUILD_ASSERT(ALPN_MAX_PROTOCOLS >= 2, "The test offers two protocols");

	tls.options.alpn_list[0] = "echo";
	tls.options.alpn_list[1] = "h3";

	ret = parse_encrypted_extensions(&tls, selected_h3, sizeof(selected_h3));
	zexpect_ok(ret, "An offered protocol must be accepted (%d)", ret);
	zexpect_equal_ptr(tls.negotiated_alpn, tls.options.alpn_list[1],
			  "The negotiated protocol must be the offered entry");

	ARRAY_FOR_EACH(cases, i) {
		tls.negotiated_alpn = NULL;

		ret = parse_encrypted_extensions(&tls, cases[i].msg, cases[i].len);
		zexpect_equal(ret, cases[i].expected,
			      "Server reply with %s: expected %d, got %d",
			      cases[i].what, cases[i].expected, ret);
		zexpect_is_null(tls.negotiated_alpn,
				"Server reply with %s negotiated a protocol",
				cases[i].what);
	}

	ret = parse_encrypted_extensions(&tls, two_alpn_extensions,
					 sizeof(two_alpn_extensions));
	zexpect_equal(ret, -EINVAL, "Two ALPN extensions: expected %d, got %d", -EINVAL, ret);
	zexpect_equal_ptr(tls.negotiated_alpn, tls.options.alpn_list[1],
			  "The second ALPN extension replaced the first");

	/* A client that offered no protocol accepts no ALPN reply, and a
	 * reply without one is fine.
	 */
	tls.options.alpn_list[0] = NULL;
	tls.options.alpn_list[1] = NULL;
	tls.negotiated_alpn = NULL;

	ret = parse_encrypted_extensions(&tls, selected_h3, sizeof(selected_h3));
	zexpect_equal(ret, -EPROTONOSUPPORT, "Unsolicited ALPN reply: expected %d, got %d",
		      -EPROTONOSUPPORT, ret);
	zexpect_is_null(tls.negotiated_alpn, "Unsolicited ALPN reply negotiated a protocol");

	ret = parse_encrypted_extensions(&tls, no_alpn, sizeof(no_alpn));
	zexpect_ok(ret, "No ALPN offered and none chosen must parse (%d)", ret);
}

/* Ticket lifetime used when seeding the server ticket cache in the unit tests
 * below (matches the production QUIC_SESSION_TICKET_LIFETIME_SEC, kept local as
 * that define is internal to quic_tls.c).
 */
#define QUIC_SESSION_TICKET_LIFETIME_SEC_TEST 86400U

/* A server session ticket must be single-use: once consumed (after the binder
 * is verified) a replayed ClientHello carrying the same ticket can no longer
 * resume the connection or replay its 0-RTT data (RFC 8446 8.1).
 */
ZTEST(net_socket_quic, test_086_server_ticket_single_use)
{
	static const uint8_t ticket[32] = {
		0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
		0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
		0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
		0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
	};
	static const uint8_t psk[32] = {
		0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
		0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10,
		0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
		0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20,
	};
	int ret;

	ret = tls_server_ticket_cache_store(ticket, sizeof(ticket), psk, sizeof(psk),
					    0x1301, QUIC_SESSION_TICKET_LIFETIME_SEC_TEST,
					    0x12345678U, 4096U, "h3");
	zassert_ok(ret, "Failed to store server session ticket (%d)", ret);

	zassert_true(tls_server_ticket_cache_lookup(ticket, sizeof(ticket), NULL),
		     "Stored ticket must be found before use");

	tls_server_ticket_cache_consume(ticket, sizeof(ticket));

	zassert_false(tls_server_ticket_cache_lookup(ticket, sizeof(ticket), NULL),
		      "Consumed ticket must not be reusable (0-RTT replay protection)");
}

/* 0-RTT is only accepted when the age the client reports for the ticket is
 * close to the age the server expects (RFC 8446 8.2).
 */
ZTEST(net_socket_quic, test_087_server_ticket_age_freshness)
{
	const uint64_t issued_at_ms = 1000U;
	const uint32_t age_add = 0x40000000U;
	const uint64_t now_ms = issued_at_ms + 2000U; /* 2s after issue */

	zassert_true(tls_ticket_age_acceptable(issued_at_ms, age_add,
					       2000U + age_add, now_ms),
		     "Ticket age matching the expected age must be accepted");

	zassert_false(tls_ticket_age_acceptable(issued_at_ms, age_add,
						120000U + age_add, now_ms),
		      "Ticket age far outside the freshness window must be rejected");
}

ZTEST(net_socket_quic, test_084_rejected_early_data_clears_inflight_tracking)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_sent_pkt_info *info;
	/* 0-RTT shares the application-data packet number space. */
	int pn_space = 2;
	int ret;

	quic_recovery_init(ep);
	info = &ep->recovery.sent_pkts[pn_space][0];
	info->level = QUIC_SECRET_LEVEL_EARLY;
	info->in_flight = true;
	info->sent_bytes = 123U;
	ep->recovery.bytes_in_flight = 123U;

	ret = quic_mark_rejected_early_data(ep);
	zassert_ok(ret, "Rejected 0-RTT cleanup should succeed (%d)", ret);
	if (IS_ENABLED(CONFIG_QUIC_0RTT)) {
		zassert_false(info->in_flight,
			      "Rejected early packets must stop counting as in-flight");
		zassert_equal(ep->recovery.bytes_in_flight, 0U,
			      "Rejected early packets must be removed from bytes-in-flight");
	} else {
		zassert_true(info->in_flight,
			     "Disabled 0-RTT must leave early-packet state untouched");
		zassert_equal(ep->recovery.bytes_in_flight, 123U,
			      "Disabled 0-RTT must not alter bytes-in-flight accounting");
	}
}

ZTEST(net_socket_quic, test_085_rejected_early_data_disarms_send_path)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);

	ep->is_server = false;
	ep->crypto.tls.is_initialized = true;
	ep->crypto.tls.session_state_valid = true;
	ep->crypto.tls.early_data_offered = true;
	ep->crypto.tls.early_data_rejected = true;
	ep->crypto.tls.session_state.max_early_data_size = 4096U;
	ep->crypto.early.initialized = true;

	zassert_false(quic_early_data_is_armed(ep),
		      "Rejected early data must disarm the 0-RTT send path");
	zassert_equal(quic_stream_send_level(ep), QUIC_SECRET_LEVEL_APPLICATION,
		      "Rejected early data must fall back to application keys");
}

/* RFC 9001 4.6.1: a QUIC NewSessionTicket early_data extension MUST carry the
 * fixed 0xffffffff sentinel; the client MUST reject any other value as a
 * PROTOCOL_VIOLATION instead of interpreting it as a byte limit.
 */
ZTEST(net_socket_quic, test_089_new_session_ticket_early_data_must_be_sentinel)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context *tls = &ep->crypto.tls;
	uint8_t ticket_msg[] = {
		0x00, 0x00, 0x00, 0x00,   /* ticket_lifetime */
		0x00, 0x00, 0x00, 0x00,   /* ticket_age_add */
		0x00,                     /* ticket_nonce_len = 0 */
		0x00, 0x01,               /* ticket_len = 1 */
		0xaa,                     /* ticket identity */
		0x00, 0x08,               /* extensions_len = 8 */
		0x00, TLS_EXT_EARLY_DATA, /* early_data extension */
		0x00, 0x04,               /* ext_len = 4 */
		0x00, 0x00, 0x10, 0x00,   /* max_early_data_size = 4096 (not the sentinel) */
	};
	int ret;

	ep->is_server = false;
	tls->ep = ep;
	/* Short-circuit the resumption-master-secret derivation so the parser
	 * reaches the early_data extension without a full key schedule.
	 */
	tls->ks.hash_alg = PSA_ALG_SHA_256;
	tls->ks.hash_len = 32U;
	tls->resumption_master_secret_len = 32U;

	ret = parse_new_session_ticket(tls, ticket_msg, sizeof(ticket_msg));
	zassert_equal(ret, -EPROTO,
		      "Non-sentinel early_data size must be rejected (%d)", ret);

	/* The RFC-mandated 0xffffffff sentinel must instead be accepted. */
	ticket_msg[18] = 0xFF;
	ticket_msg[19] = 0xFF;
	ticket_msg[20] = 0xFF;
	ticket_msg[21] = 0xFF;

	ret = parse_new_session_ticket(tls, ticket_msg, sizeof(ticket_msg));
	zassert_ok(ret, "Sentinel early_data size must be accepted (%d)", ret);
}

ZTEST(net_socket_quic, test_090_recovery_shutdown_stops_tracking)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);

	quic_recovery_begin_shutdown(ep);
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, 1, 123, true,
				      false, 0);

	zassert_true(ep->recovery.closing, "Recovery must stay in shutdown state");
	zassert_equal(ep->recovery.bytes_in_flight, 0,
		      "Shutdown recovery must not track new in-flight bytes");
}

static void init_test_dplpmtud_endpoint(struct quic_endpoint *ep)
{
	int ret;

	reset_test_ep(ep);
	ep->handshake.completed = true;
	ep->peer_params.max_udp_payload_size = UINT16_MAX;
	memcpy(&ep->remote_addr, &local_addr_ipv4, sizeof(local_addr_ipv4));
	ep->max_tx_payload_size = QUIC_DPLPMTUD_BASE_PLPMTU;

	ret = net_pmtu_update_mtu(net_sad(&ep->remote_addr), 1500U);
	zassert_true(ret >= 0, "Failed to seed PMTU for test path (%d)", ret);

	ret = net_dplpmtud_init_path(&ep->dplpmtud.path, net_sad(&ep->remote_addr), 1452U);
	zassert_ok(ret, "Failed to init test DPLPMTUD path (%d)", ret);

	quic_dplpmtud_refresh_state(ep);
}

static void note_test_probe_sent(struct quic_endpoint *ep, uint16_t probe_size)
{
	int ret;

	ret = net_dplpmtud_on_path_probe_sent(&ep->dplpmtud.path, probe_size);
	zassert_ok(ret, "Failed to report probe send (%d)", ret);
}

ZTEST(net_socket_quic, test_095_dplpmtud_keeps_peer_cap_separate)
{
	struct quic_endpoint *ep = &test_ep_a;

	init_test_dplpmtud_endpoint(ep);
	ep->peer_params.max_udp_payload_size = 1400U;

	quic_dplpmtud_refresh_state(ep);

	zassert_equal(ep->peer_params.max_udp_payload_size, 1400U,
		      "Peer max UDP payload size must be stored separately");
	zassert_equal(ep->max_tx_payload_size, QUIC_DPLPMTUD_BASE_PLPMTU,
		      "TX payload size must stay at the validated base size");
	zassert_true(net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path) > 0,
		     "A larger payload should schedule probing");
}

ZTEST(net_socket_quic, test_096_dplpmtud_probe_ack_raises_payload_limit)
{
	struct quic_endpoint *ep = &test_ep_a;
	uint16_t probe_size = 1326U;

	init_test_dplpmtud_endpoint(ep);
	note_test_probe_sent(ep, probe_size);

	quic_dplpmtud_on_probe_acked(ep, probe_size);

	zassert_equal(net_dplpmtud_get_path_mtu(&ep->dplpmtud.path), probe_size,
		      "ACKed probe must raise the validated payload size");
	zassert_equal(ep->max_tx_payload_size, probe_size,
		      "TX payload size must follow the validated probe size");
	zassert_true(net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path) > 0,
		     "A larger ceiling should keep probing enabled");
}

ZTEST(net_socket_quic, test_097_dplpmtud_probe_loss_retries_then_clamps)
{
	struct quic_endpoint *ep = &test_ep_a;
	uint16_t probe_size = 1400U;

	init_test_dplpmtud_endpoint(ep);
	note_test_probe_sent(ep, probe_size);

	quic_dplpmtud_on_probe_lost(ep, probe_size);

	zassert_false(net_dplpmtud_path_probe_in_flight(&ep->dplpmtud.path),
		      "Lost probe must leave the in-flight state");
	zassert_true(net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path) > 0,
		     "Lost probe below retry limit must be retried");
	zassert_equal(net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path), probe_size,
		      "Retry must keep the same probe size");

	note_test_probe_sent(ep, probe_size);
	quic_dplpmtud_on_probe_lost(ep, probe_size);
	note_test_probe_sent(ep, probe_size);
	quic_dplpmtud_on_probe_lost(ep, probe_size);

	zassert_true(net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path) < probe_size,
		     "Exhausted probe retries must clamp the next probe size");
	zassert_true(net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path) > 0,
		     "A smaller candidate should still be probed");
}

static void init_test_tx_ack_stream(struct quic_stream *stream,
				    struct quic_endpoint *ep)
{
	memset(stream, 0, sizeof(*stream));

	stream->id = 4;
	stream->ep = ep;
	stream->bytes_acked = 0;
	stream->bytes_sent = 1000;
	stream->tx_buf.base_offset = 0;
	stream->tx_buf.len = 1000;
	stream->acked_ooo_count = 0;
	k_mutex_init(&stream->tx_lock);
	k_poll_signal_init(&stream->send.signal);
}

#define TX_STRESS_APPEND_CHUNK 64U
#define TX_STRESS_ITERATIONS 1000
#define TX_STRESS_THREAD_STACK 2048

static uint8_t tx_stress_pattern_byte(uint64_t offset)
{
	return (uint8_t)((offset * 131U + 7U) & 0xffU);
}

static void tx_stress_fill_range(struct quic_stream *stream, uint64_t offset, size_t len)
{
	struct quic_stream_tx_buffer *tx = &stream->tx_buf;
	size_t buf_off = (size_t)(offset - tx->base_offset);

	for (size_t i = 0; i < len; i++) {
		tx->data[buf_off + i] = tx_stress_pattern_byte(offset + i);
	}
}

static bool tx_stress_verify_buffer(struct quic_stream *stream)
{
	struct quic_stream_tx_buffer *tx;
	bool ok = true;

	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	tx = &stream->tx_buf;

	if (tx->base_offset + tx->len > stream->bytes_sent) {
		ok = false;
		goto unlock;
	}

	if (stream->bytes_acked > stream->bytes_sent) {
		ok = false;
		goto unlock;
	}

	for (size_t i = 0; i < tx->len; i++) {
		uint64_t offset = tx->base_offset + i;

		if (tx->data[i] != tx_stress_pattern_byte(offset)) {
			ok = false;
			goto unlock;
		}
	}

unlock:
	k_mutex_unlock(&stream->tx_lock);

	return ok;
}

static void tx_stress_ack_range(struct quic_stream *stream, uint32_t seed)
{
	uint64_t limit = stream->bytes_sent;
	uint64_t start;
	uint64_t end;

	if (limit == 0U) {
		return;
	}

	start = ((uint64_t)seed * 17U) % limit;
	end = MIN(start + 1U + (((uint64_t)seed * 31U) % 200U), limit);

	if (end > start) {
		quic_stream_advance_tx_acked_for_stream(stream, start, end);
	}
}

static atomic_t tx_stress_failed;

static void tx_stress_ack_thread(void *p1, void *p2, void *p3)
{
	struct quic_stream *stream = p1;
	uint32_t seed = (uint32_t)(uintptr_t)p2;

	ARG_UNUSED(p3);

	for (int n = 0; n < TX_STRESS_ITERATIONS; n++) {
		if (atomic_get(&tx_stress_failed) != 0) {
			break;
		}

		tx_stress_ack_range(stream, seed + (uint32_t)n);

		if ((n % 50) == 0 && !tx_stress_verify_buffer(stream)) {
			atomic_set(&tx_stress_failed, 1);
			break;
		}

		k_yield();
	}
}

static void tx_stress_append_thread(void *p1, void *p2, void *p3)
{
	struct quic_stream *stream = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (int n = 0; n < TX_STRESS_ITERATIONS; n++) {
		struct quic_stream_tx_buffer *tx;

		if (atomic_get(&tx_stress_failed) != 0) {
			break;
		}

		k_mutex_lock(&stream->tx_lock, K_FOREVER);
		tx = &stream->tx_buf;

		if (tx->base_offset + tx->len + TX_STRESS_APPEND_CHUNK <= stream->bytes_sent &&
		    tx->len + TX_STRESS_APPEND_CHUNK <= sizeof(tx->data)) {
			uint64_t tail = tx->base_offset + tx->len;

			for (size_t i = 0; i < TX_STRESS_APPEND_CHUNK; i++) {
				tx->data[tx->len + i] = tx_stress_pattern_byte(tail + i);
			}
			tx->len += TX_STRESS_APPEND_CHUNK;
		}

		k_mutex_unlock(&stream->tx_lock);

		if ((n % 50) == 0 && !tx_stress_verify_buffer(stream)) {
			atomic_set(&tx_stress_failed, 1);
			break;
		}

		k_yield();
	}
}

static void tx_stress_rollback_thread(void *p1, void *p2, void *p3)
{
	struct quic_stream *stream = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (int n = 0; n < TX_STRESS_ITERATIONS; n++) {
		struct quic_stream_tx_buffer *tx;
		uint64_t this_offset;
		size_t chunk = 32U;

		if (atomic_get(&tx_stress_failed) != 0) {
			break;
		}

		k_mutex_lock(&stream->tx_lock, K_FOREVER);
		tx = &stream->tx_buf;
		this_offset = stream->bytes_sent;

		if (tx->base_offset + tx->len + chunk <= stream->remote_max_data &&
		    tx->len + chunk <= sizeof(tx->data)) {
			for (size_t i = 0; i < chunk; i++) {
				tx->data[tx->len + i] =
					tx_stress_pattern_byte(this_offset + i);
			}
			tx->len += chunk;
		} else {
			this_offset = UINT64_MAX;
		}

		k_mutex_unlock(&stream->tx_lock);

		if (this_offset != UINT64_MAX) {
			k_mutex_lock(&stream->tx_lock, K_FOREVER);
			tx = &stream->tx_buf;

			if (stream->bytes_sent == this_offset) {
				size_t buf_off = (size_t)(this_offset - tx->base_offset);

				if (buf_off < tx->len && buf_off + chunk <= tx->len) {
					if (buf_off + chunk < tx->len) {
						memmove(&tx->data[buf_off],
							&tx->data[buf_off + chunk],
							tx->len - buf_off - chunk);
					}
					tx->len -= chunk;
				}
			}

			k_mutex_unlock(&stream->tx_lock);
		}

		if ((n % 50) == 0 && !tx_stress_verify_buffer(stream)) {
			atomic_set(&tx_stress_failed, 1);
			break;
		}

		k_yield();
	}
}

static void init_test_tx_stress_stream(struct quic_stream *stream,
				       struct quic_endpoint *ep,
				       size_t initial_len,
				       uint64_t bytes_sent)
{
	init_test_tx_ack_stream(stream, ep);

	stream->bytes_sent = bytes_sent;
	stream->remote_max_data = bytes_sent;
	stream->tx_buf.len = initial_len;

	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	tx_stress_fill_range(stream, stream->tx_buf.base_offset, initial_len);
	k_mutex_unlock(&stream->tx_lock);
}

ZTEST(net_socket_quic, test_098_tx_ack_ooo_coalesce_and_advance)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);

	init_test_tx_ack_stream(&stream, ep);

	quic_stream_advance_tx_acked_for_stream(&stream, 100, 200);
	zassert_equal(stream.acked_ooo_count, 1U, NULL);
	zassert_equal(stream.bytes_acked, 0U, NULL);

	quic_stream_advance_tx_acked_for_stream(&stream, 200, 300);
	zassert_equal(stream.acked_ooo_count, 1U,
		      "Adjacent OOO ACK ranges must coalesce");
	zassert_equal(stream.acked_ooo[0].offset, 100U, NULL);
	zassert_equal(stream.acked_ooo[0].len, 200U, NULL);

	quic_stream_advance_tx_acked_for_stream(&stream, 0, 100);
	zassert_equal(stream.bytes_acked, 300U, NULL);
	zassert_equal(stream.acked_ooo_count, 0U, NULL);
	zassert_equal(stream.tx_buf.len, 700U, "ACKed TX data must be released");
	zassert_equal(stream.tx_buf.base_offset, 300U, NULL);
}

ZTEST(net_socket_quic, test_099_tx_ack_ooo_queue_full_still_advances)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const uint64_t slot_size = 100U;
	const int slot_count = CONFIG_QUIC_STREAM_OOO_SLOTS;

	init_test_tx_ack_stream(&stream, ep);
	stream.bytes_sent = (slot_count + 2U) * slot_size;
	stream.tx_buf.len = stream.bytes_sent;

	for (int i = 0; i < slot_count; i++) {
		uint64_t start = ((i * 2U) + 1U) * slot_size;

		quic_stream_advance_tx_acked_for_stream(&stream, start, start + slot_size);
	}

	zassert_equal(stream.acked_ooo_count, (uint8_t)slot_count,
		      "Expected queue to be full of disjoint OOO ACK ranges");

	quic_stream_advance_tx_acked_for_stream(&stream,
						((slot_count * 2U) + 1U) * slot_size,
						((slot_count * 2U) + 2U) * slot_size);
	zassert_equal(stream.acked_ooo_count, (uint8_t)slot_count,
		      "Queue-full OOO ACK must not abort processing");

	quic_stream_advance_tx_acked_for_stream(&stream, 0, slot_size);
	zassert_equal(stream.bytes_acked, slot_size * 2U,
		      "In-order ACK must still advance contiguous frontier");
	zassert_equal(stream.acked_ooo_count, (uint8_t)(slot_count - 1),
		      "Bridged OOO ACK range must be consumed");
}

ZTEST(net_socket_quic, test_101_tx_lock_concurrent_advance_and_append)
{
	static struct quic_stream stream;
	static struct k_thread ack_thread_data;
	static struct k_thread append_thread_data;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const uint64_t bytes_sent = CONFIG_QUIC_STREAM_TX_BUFFER_SIZE;
	k_tid_t ack_tid;
	k_tid_t append_tid;
	int ret;

	static K_THREAD_STACK_DEFINE(ack_thread_stack, TX_STRESS_THREAD_STACK);
	static K_THREAD_STACK_DEFINE(append_thread_stack, TX_STRESS_THREAD_STACK);

	init_test_tx_stress_stream(&stream, ep, bytes_sent / 2U, bytes_sent);
	atomic_set(&tx_stress_failed, 0);

	ack_tid = k_thread_create(&ack_thread_data, ack_thread_stack,
				  K_THREAD_STACK_SIZEOF(ack_thread_stack),
				  tx_stress_ack_thread, &stream, (void *)1, NULL,
				  K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	append_tid = k_thread_create(&append_thread_data, append_thread_stack,
				     K_THREAD_STACK_SIZEOF(append_thread_stack),
				     tx_stress_append_thread, &stream, NULL, NULL,
				     K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	k_thread_start(ack_tid);
	k_thread_start(append_tid);

	ret = k_thread_join(ack_tid, K_MSEC(5000));
	zassert_equal(ret, 0, "ACK stress thread did not finish (%d)", ret);
	ret = k_thread_join(append_tid, K_MSEC(5000));
	zassert_equal(ret, 0, "Append stress thread did not finish (%d)", ret);

	zassert_equal(atomic_get(&tx_stress_failed), 0,
		      "TX buffer pattern corrupted during concurrent ACK/append");
	zassert_true(tx_stress_verify_buffer(&stream),
		     "Final TX buffer state must remain consistent");
}

ZTEST(net_socket_quic, test_102_tx_lock_send_rollback_under_advance)
{
	static struct quic_stream stream;
	static struct k_thread ack_thread_data;
	static struct k_thread rollback_thread_data;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const uint64_t bytes_sent = CONFIG_QUIC_STREAM_TX_BUFFER_SIZE;
	k_tid_t ack_tid;
	k_tid_t rollback_tid;
	int ret;

	static K_THREAD_STACK_DEFINE(ack_thread_stack, TX_STRESS_THREAD_STACK);
	static K_THREAD_STACK_DEFINE(rollback_thread_stack, TX_STRESS_THREAD_STACK);

	init_test_tx_stress_stream(&stream, ep, bytes_sent / 4U, bytes_sent);
	stream.bytes_sent = bytes_sent / 4U;
	atomic_set(&tx_stress_failed, 0);

	ack_tid = k_thread_create(&ack_thread_data, ack_thread_stack,
				  K_THREAD_STACK_SIZEOF(ack_thread_stack),
				  tx_stress_ack_thread, &stream, (void *)17, NULL,
				  K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	rollback_tid = k_thread_create(&rollback_thread_data, rollback_thread_stack,
				       K_THREAD_STACK_SIZEOF(rollback_thread_stack),
				       tx_stress_rollback_thread, &stream, NULL, NULL,
				       K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	k_thread_start(ack_tid);
	k_thread_start(rollback_tid);

	ret = k_thread_join(ack_tid, K_MSEC(5000));
	zassert_equal(ret, 0, "ACK stress thread did not finish (%d)", ret);
	ret = k_thread_join(rollback_tid, K_MSEC(5000));
	zassert_equal(ret, 0, "Rollback stress thread did not finish (%d)", ret);

	zassert_equal(atomic_get(&tx_stress_failed), 0,
		      "TX buffer pattern corrupted during rollback stress");
	zassert_true(tx_stress_verify_buffer(&stream),
		     "Final TX buffer state must remain consistent after rollback stress");
}

static void init_test_crypto_endpoint(struct quic_endpoint *ep,
				      enum quic_secret_level level)
{
	memset(ep, 0, sizeof(*ep));
	ep->crypto.initial.initialized = true;
	ep->crypto.tls.is_initialized = true;
	ep->crypto.rx_buf_level = level;
}

ZTEST(net_socket_quic, test_100_crypto_frame_duplicate_identical)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t frame[] = { QUIC_FRAME_TYPE_CRYPTO, 0x00, 0x04, 0x11, 0x22, 0x33, 0x44 };
	size_t consumed = 0;
	int ret;

	init_test_crypto_endpoint(ep, QUIC_SECRET_LEVEL_INITIAL);
	memcpy(ep->crypto.rx_buffer, &frame[3], 4);
	ep->crypto.rx_buf_len = 4;
	ep->crypto.stream[QUIC_SECRET_LEVEL_INITIAL].rx_offset = 4;
	ep->crypto.stream[QUIC_SECRET_LEVEL_INITIAL].tls_offset = 4;

	ret = handle_crypto_frame(ep, QUIC_SECRET_LEVEL_INITIAL, frame, sizeof(frame), &consumed);
	zassert_equal(ret, 0, "Identical duplicate CRYPTO data must be accepted (%d)", ret);
	zassert_equal(consumed, sizeof(frame), "Duplicate CRYPTO frame not fully consumed");
	zassert_mem_equal(ep->crypto.rx_buffer, &frame[3], 4,
			  "Duplicate CRYPTO frame must not corrupt buffer");
}

ZTEST(net_socket_quic, test_110_crypto_frame_overlap_mismatch)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t frame[] = { QUIC_FRAME_TYPE_CRYPTO, 0x02, 0x04, 0x33, 0xff, 0x55, 0x66 };
	static const uint8_t orig_buffer[] = { 0x11, 0x22, 0x33, 0x44 };
	size_t consumed = 0;
	int ret;

	init_test_crypto_endpoint(ep, QUIC_SECRET_LEVEL_INITIAL);
	ep->crypto.rx_buffer[0] = 0x11;
	ep->crypto.rx_buffer[1] = 0x22;
	ep->crypto.rx_buffer[2] = 0x33;
	ep->crypto.rx_buffer[3] = 0x44;
	ep->crypto.rx_buf_len = 4;
	ep->crypto.stream[QUIC_SECRET_LEVEL_INITIAL].rx_offset = 4;
	ep->crypto.stream[QUIC_SECRET_LEVEL_INITIAL].tls_offset = 4;

	ret = handle_crypto_frame(ep, QUIC_SECRET_LEVEL_INITIAL, frame, sizeof(frame), &consumed);
	zassert_equal(ret, -EPROTO, "Mismatched overlapping CRYPTO data must fail (%d)", ret);
	zassert_mem_equal(ep->crypto.rx_buffer,
			  orig_buffer,
			  4,
			  "Rejected overlap must leave buffered CRYPTO data unchanged");
}

static int check_empty_client_certificate(void *user_data, enum quic_secret_level level,
					  const uint8_t *data, size_t len)
{
	static const uint8_t expected[] = {
		TLS_HS_CERTIFICATE, 0x00, 0x00, 0x04, /* Handshake header */
		0x00, 0x00, 0x00, 0x00,             /* Empty context and certificate list */
	};
	size_t *sent = user_data;

	zassert_equal(level, QUIC_SECRET_LEVEL_HANDSHAKE);
	zassert_equal(len, sizeof(expected));
	zassert_mem_equal(data, expected, sizeof(expected));
	(*sent)++;

	return 0;
}

ZTEST(net_socket_quic, test_115_client_certificate_preserves_crypto_retransmission)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	static const uint8_t frame[] = {
		QUIC_FRAME_TYPE_CRYPTO, 0x00, 0x04, 0x11, 0x22, 0x33, 0x44
	};
	const enum quic_secret_level level = QUIC_SECRET_LEVEL_HANDSHAKE;
	struct quic_tls_context *tls = &ep->crypto.tls;
	const size_t crypto_len = sizeof(frame) - 3;
	size_t consumed = 0;
	size_t sent = 0;
	int ret;

	init_test_crypto_endpoint(ep, level);
	memcpy(ep->crypto.rx_buffer, &frame[3], crypto_len);
	ep->crypto.rx_buf_len = crypto_len;
	ep->crypto.stream[level].rx_offset = crypto_len;
	ep->crypto.stream[level].tls_offset = crypto_len;

	tls->ep = ep;
	tls->server_requested_cert = true;
	tls->send_cb = check_empty_client_certificate;
	tls->user_data = &sent;
	zassert_equal(psa_hash_setup(&tls->ks.transcript_hash, PSA_ALG_SHA_256),
		      PSA_SUCCESS, "Failed to start transcript hash");

	ret = send_client_certificate(tls);
	psa_hash_abort(&tls->ks.transcript_hash);
	zassert_ok(ret, "Failed to encode the client Certificate");
	zassert_equal(sent, 1, "Expected one empty Certificate message");

	ret = handle_crypto_frame(ep, level, frame, sizeof(frame), &consumed);
	zassert_ok(ret, "A retransmission must match the original CRYPTO data");
	zassert_equal(consumed, sizeof(frame), "Duplicate CRYPTO frame not fully consumed");
	zassert_mem_equal(ep->crypto.rx_buffer, &frame[3], crypto_len,
			  "Sending the client Certificate must preserve received CRYPTO data");
	zassert_equal(ep->crypto.stream[level].tls_offset, crypto_len,
		      "A duplicate CRYPTO frame must not be delivered to TLS again");
}

struct client_auth_check {
	const mbedtls_x509_buf *cert;
	size_t sent;
};

static int check_client_auth_message(void *user_data, enum quic_secret_level level,
				     const uint8_t *data, size_t len)
{
	struct client_auth_check *check = user_data;
	const mbedtls_x509_buf *cert = check->cert;

	zassert_equal(level, QUIC_SECRET_LEVEL_HANDSHAKE);
	zassert_true(len >= 4);
	zassert_equal(sys_get_be24(&data[1]), len - 4, "Incorrect TLS handshake length");

	if (check->sent == 0) {
		zassert_equal(data[0], TLS_HS_CERTIFICATE);
		zassert_equal(len, 13 + cert->len);
		zassert_equal(data[4], 0, "Expected an empty request context");
		zassert_equal(sys_get_be24(&data[5]), cert->len + 5);
		zassert_equal(sys_get_be24(&data[8]), cert->len);
		zassert_mem_equal(&data[11], cert->p, cert->len);
		zassert_equal(sys_get_be16(&data[11 + cert->len]), 0,
			      "Expected no certificate extensions");
	} else {
		zassert_equal(check->sent, 1, "Unexpected extra handshake message");
		zassert_equal(data[0], TLS_HS_CERTIFICATE_VERIFY);
		zassert_true(len > 10, "Missing ECDSA signature");
		zassert_equal(sys_get_be16(&data[4]), 0x0403, "Expected ecdsa_secp256r1_sha256");
		zassert_equal(sys_get_be16(&data[6]), len - 8, "Incorrect signature length");
		zassert_equal(data[8], 0x30, "Expected a DER SEQUENCE");
		zassert_equal(data[9], len - 10, "Incorrect DER SEQUENCE length");
	}

	check->sent++;
	return 0;
}

ZTEST(net_socket_quic, test_116_client_certificate_and_verify_encoding)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context *tls = &ep->crypto.tls;
	struct client_auth_check check = {.cert = &tls->own_cert.raw};
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	int ret;

	tls->ep = ep;
	tls->server_requested_cert = true;
	tls->send_cb = check_client_auth_message;
	tls->user_data = &check;
	tls->ks.hash_len = PSA_HASH_LENGTH(PSA_ALG_SHA_256);
	tls->my_cert = client_certificate;
	tls->my_cert_len = sizeof(client_certificate);
	mbedtls_x509_crt_init(&tls->own_cert);
	mbedtls_pk_init(&tls->priv_key);
	zassert_ok(mbedtls_x509_crt_parse(&tls->own_cert, tls->my_cert, tls->my_cert_len));
	zassert_ok(mbedtls_pk_parse_key(&tls->priv_key, client_private_key,
				       sizeof(client_private_key), NULL, 0));

	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	zassert_equal(mbedtls_pk_import_into_psa(&tls->priv_key, &attr, &tls->signing_key_id),
		      PSA_SUCCESS);
	psa_reset_key_attributes(&attr);
	zassert_equal(psa_hash_setup(&tls->ks.transcript_hash, PSA_ALG_SHA_256), PSA_SUCCESS);

	ret = send_client_certificate(tls);
	psa_hash_abort(&tls->ks.transcript_hash);
	psa_destroy_key(tls->signing_key_id);
	tls->signing_key_id = 0;
	mbedtls_pk_free(&tls->priv_key);
	mbedtls_x509_crt_free(&tls->own_cert);

	zassert_ok(ret, "Failed to send client authentication messages (%d)", ret);
	zassert_equal(check.sent, 2, "Expected Certificate and CertificateVerify messages");
}

struct client_hello_frame {
	uint8_t data[512];
	size_t len;
};

static int capture_client_hello(void *user_data, enum quic_secret_level level,
				const uint8_t *data, size_t len)
{
	struct client_hello_frame *frame = user_data;

	zassert_equal(level, QUIC_SECRET_LEVEL_INITIAL);
	zassert_true(len > 0 && len <= sizeof(frame->data) - 4);
	zassert_equal(data[0], TLS_HS_CLIENT_HELLO);

	frame->data[0] = QUIC_FRAME_TYPE_CRYPTO;
	frame->data[1] = 0; /* Offset */
	sys_put_be16(0x4000U | len, &frame->data[2]); /* Two-byte QUIC varint */
	memcpy(&frame->data[4], data, len);
	frame->len = len + 4;

	return 0;
}

ZTEST(net_socket_quic, test_117_server_accepts_client_hello_retransmission)
{
	struct quic_endpoint *client = reset_test_ep(&test_ep_a);
	struct quic_endpoint *server = reset_test_ep(&test_ep_b);
	struct client_hello_frame frame = {0};
	size_t consumed = 0;
	int ret;

	client->crypto.tls.ep = client;
	client->crypto.tls.send_cb = capture_client_hello;
	client->crypto.tls.user_data = &frame;
	ret = quic_tls_client_start(&client->crypto.tls);
	quic_tls_free(&client->crypto.tls);
	zassert_ok(ret, "Failed to generate ClientHello (%d)", ret);
	zassert_true(frame.len > 0);

	init_test_crypto_endpoint(server, QUIC_SECRET_LEVEL_INITIAL);
	server->is_server = true;
	server->crypto.tls.state = QUIC_TLS_STATE_WAIT_CLIENT_HELLO;
	server->crypto.tls.ep = server;
	ret = handle_crypto_frame(server, QUIC_SECRET_LEVEL_INITIAL,
				  frame.data, frame.len, &consumed);
	quic_tls_free(&server->crypto.tls);
	zassert_ok(ret, "Failed to process ClientHello (%d)", ret);
	zassert_equal(server->crypto.tls.state, QUIC_TLS_STATE_WAIT_FINISHED);
	zassert_equal(consumed, frame.len);

	consumed = 0;
	ret = handle_crypto_frame(server, QUIC_SECRET_LEVEL_INITIAL,
				  frame.data, frame.len, &consumed);
	zassert_ok(ret, "Server rejected the retransmitted ClientHello (%d)", ret);
	zassert_equal(consumed, frame.len);
	zassert_mem_equal(server->crypto.rx_buffer, &frame.data[4], frame.len - 4);
}

ZTEST(net_socket_quic, test_120_crypto_frame_buffer_exceeded)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t frame[] = {
		QUIC_FRAME_TYPE_CRYPTO, 0x7f, 0xfd, 0x02, 0xaa, 0xbb
	};
	size_t consumed = 0;
	int ret;

	init_test_crypto_endpoint(ep, QUIC_SECRET_LEVEL_INITIAL);

	ret = handle_crypto_frame(ep, QUIC_SECRET_LEVEL_INITIAL, frame, sizeof(frame), &consumed);
	zassert_equal(ret, -ENOMEM, "Oversized CRYPTO frame must fail with ENOMEM (%d)", ret);
}

ZTEST(net_socket_quic, test_130_anti_amplification_budget)
{
	struct quic_endpoint *listen_ep = reset_test_ep(&test_ep_a);
	struct quic_endpoint *child_ep = reset_test_ep(&test_ep_b);

	child_ep->is_server = true;
	child_ep->parent = listen_ep;

	quic_endpoint_note_unvalidated_rx(child_ep, 1200);

	zassert_true(quic_endpoint_can_send_unvalidated(child_ep, 0),
		     "Zero-byte send should always fit");

#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
	zassert_equal(child_ep->anti_amplification.bytes_received, 1200,
		      "Unexpected RX credit");
	zassert_true(quic_endpoint_can_send_unvalidated(child_ep, 3600),
		     "3x budget should allow exactly 3600 bytes");
	zassert_equal((uint64_t)child_ep->anti_amplification.bytes_received * 3U, 3600ULL,
		      "Unexpected anti-amplification budget");

	child_ep->anti_amplification.bytes_sent = 3590;
	zassert_true(quic_endpoint_can_send_unvalidated(child_ep, 10),
		     "Remaining budget should allow final bytes");
	zassert_false(quic_endpoint_can_send_unvalidated(child_ep, 11),
		      "Send beyond remaining budget must fail");
	child_ep->anti_amplification.bytes_sent = 1;
	zassert_false(quic_endpoint_can_send_unvalidated(child_ep, SIZE_MAX),
		      "Huge send requests must not wrap anti-amplification accounting");
#else
	zassert_true(quic_endpoint_can_send_unvalidated(child_ep, SIZE_MAX),
		     "Budget check should be disabled");
#endif
}

static void init_test_rx_stream(struct quic_stream *stream,
				struct quic_endpoint *ep,
				uint64_t stream_max_data,
				uint64_t conn_max_data,
				uint64_t stream_id)
{
	memset(stream, 0, sizeof(*stream));
	memset(ep, 0, sizeof(*ep));

	stream->id = stream_id;
	stream->ep = ep;
	stream->local_max_data = stream_max_data;
	stream->local_max_data_sent = stream_max_data;
	stream->rx_buf.size = sizeof(stream->rx_buf.data);
	stream->stop_sending_error_code = QUIC_ERROR_NO_ERROR;

	k_mutex_init(&stream->cond.data_available);
	k_condvar_init(&stream->cond.recv);
	k_poll_signal_init(&stream->recv.signal);

	ep->sock = -1;
	ep->rx_fc.max_data = conn_max_data;
	ep->rx_fc.max_data_sent = conn_max_data;
}

ZTEST(net_socket_quic, test_140_stream_local_rx_limit_by_type)
{
	struct quic_endpoint *client_ep = reset_test_ep(&test_ep_a);
	struct quic_endpoint *server_ep = reset_test_ep(&test_ep_b);

	server_ep->is_server = true;

	zassert_equal(quic_stream_local_rx_limit(client_ep,
						 QUIC_STREAM_CLIENT |
						 QUIC_STREAM_BIDIRECTIONAL),
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL,
		      "Wrong local bidi limit for client");
	zassert_equal(quic_stream_local_rx_limit(client_ep,
						 QUIC_STREAM_SERVER |
						 QUIC_STREAM_BIDIRECTIONAL),
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE,
		      "Wrong remote bidi limit for client");
	zassert_equal(quic_stream_local_rx_limit(client_ep,
						 QUIC_STREAM_SERVER |
						 QUIC_STREAM_UNIDIRECTIONAL),
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_UNI,
		      "Wrong remote uni limit for client");
	zassert_equal(quic_stream_local_rx_limit(client_ep,
						 QUIC_STREAM_CLIENT |
						 QUIC_STREAM_UNIDIRECTIONAL),
		      0, "Local uni stream should not accept peer data");

	zassert_equal(quic_stream_local_rx_limit(server_ep,
						 QUIC_STREAM_SERVER |
						 QUIC_STREAM_BIDIRECTIONAL),
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL,
		      "Wrong local bidi limit for server");
	zassert_equal(quic_stream_local_rx_limit(server_ep,
						 QUIC_STREAM_CLIENT |
						 QUIC_STREAM_BIDIRECTIONAL),
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE,
		      "Wrong remote bidi limit for server");
	zassert_equal(quic_stream_local_rx_limit(server_ep,
						 QUIC_STREAM_CLIENT |
						 QUIC_STREAM_UNIDIRECTIONAL),
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_UNI,
		      "Wrong remote uni limit for server");
	zassert_equal(quic_stream_local_rx_limit(server_ep,
						 QUIC_STREAM_SERVER |
						 QUIC_STREAM_UNIDIRECTIONAL),
		      0, "Local uni stream should not accept peer data");
}

ZTEST(net_socket_quic, test_150_stream_rx_flow_control_limit)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t data[9] = { 0 };
	int ret;

	init_test_rx_stream(&stream, ep, 8, 64, 1);

	ret = quic_stream_receive_data(&stream, 0, data, sizeof(data), false);
	zassert_equal(ret, -EPROTO, "Expected MAX_STREAM_DATA violation (%d)", ret);
	zassert_equal(stream.fc_bytes_received, 0,
		      "Stream RX accounting changed unexpectedly");
	zassert_equal(stream.highest_offset_received, 0,
		      "Highest offset changed on rejected data");
	zassert_equal(ep->rx_fc.bytes_received, 0,
		      "Connection RX accounting changed on rejected data");
	zassert_false(ep->recovery.closing,
		      "Synthetic endpoints must not enter recovery shutdown");
}

ZTEST(net_socket_quic, test_155_stream_rx_buffer_overflow_skips_close_on_test_endpoint)
{
	static struct quic_stream stream;
	static uint8_t oversize[CONFIG_QUIC_STREAM_RX_BUFFER_SIZE + 1];
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	int ret;

	init_test_rx_stream(&stream, ep, sizeof(oversize), sizeof(oversize), 1);

	ret = quic_stream_receive_data(&stream, 0, oversize, sizeof(oversize), false);
	zassert_equal(ret, -EPROTO,
		      "Expected RX buffer overflow to be fatal (%d)", ret);
	zassert_equal(stream.fc_bytes_received, 0,
		      "Overflow must not change stream RX accounting");
	zassert_equal(ep->rx_fc.bytes_received, 0,
		      "Overflow must not change connection RX accounting");
	zassert_false(ep->recovery.closing,
		      "Synthetic endpoints must not enter recovery shutdown");
}

ZTEST(net_socket_quic, test_160_connection_rx_flow_control_limit)
{
	static struct quic_stream stream1;
	static struct quic_stream stream2;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t data4[4] = { 0 };
	uint8_t data1[1] = { 0 };
	int ret;

	init_test_rx_stream(&stream1, ep, 16, 8, 0);
	init_test_rx_stream(&stream2, ep, 16, 8, 4);
	stream2.ep = ep;

	ret = quic_stream_receive_data(&stream1, 0, data4, sizeof(data4), false);
	zassert_equal(ret, 0, "Unexpected receive failure on stream1 (%d)", ret);

	ret = quic_stream_receive_data(&stream2, 0, data4, sizeof(data4), false);
	zassert_equal(ret, 0, "Unexpected receive failure on stream2 (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 8,
		      "Connection RX accounting should reach MAX_DATA");

	ret = quic_stream_receive_data(&stream2, 4, data1, sizeof(data1), false);
	zassert_equal(ret, -EPROTO, "Expected MAX_DATA violation (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 8,
		      "Connection RX accounting should not grow after violation");
}

ZTEST(net_socket_quic, test_165_connection_rx_flow_control_gap_counts_offsets)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t data4[4] = { 0 };
	uint8_t data1[1] = { 0 };
	int ret;

	init_test_rx_stream(&stream, ep, 8, 8, 1);

	ret = quic_stream_receive_data(&stream, 4, data4, sizeof(data4), false);
	zassert_equal(ret, -EAGAIN, "Expected gap data to be queued (%d)", ret);
	zassert_equal(stream.highest_offset_received, 8,
		      "Gap data should advance the highest received end");
	zassert_equal(stream.fc_bytes_received, 8,
		      "Gap data should consume stream flow-control credit");
	zassert_equal(ep->rx_fc.bytes_received, 8,
		      "Gap data should consume connection flow-control credit");

	ret = quic_stream_receive_data(&stream, 0, data4, sizeof(data4), false);
	zassert_equal(ret, 0, "Expected missing prefix to succeed (%d)", ret);
	zassert_equal(stream.rx_buf.ooo_count, 0, "Gap replay should drain the OOO queue");
	zassert_equal(stream.rx_buf.tail - stream.rx_buf.head, 8,
		      "Gap replay should make 8 bytes readable");
	zassert_equal(stream.fc_bytes_received, 8,
		      "Filling the gap must not double-count stream credit");
	zassert_equal(ep->rx_fc.bytes_received, 8,
		      "Filling the gap must not double-count connection credit");

	ret = quic_stream_receive_data(&stream, 8, data1, sizeof(data1), false);
	zassert_equal(ret, -EPROTO, "Expected MAX_DATA violation after gap (%d)", ret);
	zassert_equal(stream.fc_bytes_received, 8,
		      "Violation must not change stream flow-control credit");
	zassert_equal(ep->rx_fc.bytes_received, 8,
		      "Violation must not change connection flow-control credit");
}

ZTEST(net_socket_quic, test_170_rx_flow_control_ooo_no_double_count)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t data4[4] = { 0 };
	int ret;

	init_test_rx_stream(&stream, ep, 16, 8, 1);

	ret = quic_stream_receive_data(&stream, 4, data4, sizeof(data4), false);
	zassert_equal(ret, -EAGAIN, "Expected out-of-order data to be queued (%d)", ret);
	zassert_equal(stream.rx_buf.ooo_count, 1, "Expected one OOO segment");
	zassert_equal(stream.highest_offset_received, 8,
		      "OOO segment should advance highest received end");
	zassert_equal(stream.fc_bytes_received, 8,
		      "OOO segment should count against stream flow control");
	zassert_equal(ep->rx_fc.bytes_received, 8,
		      "OOO segment should count against connection flow control");

	ret = quic_stream_receive_data(&stream, 4, data4, sizeof(data4), false);
	zassert_equal(ret, -EAGAIN, "Expected duplicate OOO data to remain non-fatal (%d)", ret);
	zassert_equal(stream.rx_buf.ooo_count, 1, "Duplicate OOO data should not add slots");
	zassert_equal(stream.fc_bytes_received, 8,
		      "Duplicate OOO data must not double-count stream bytes");
	zassert_equal(ep->rx_fc.bytes_received, 8,
		      "Duplicate OOO data must not double-count connection bytes");

	ret = quic_stream_receive_data(&stream, 0, data4, sizeof(data4), false);
	zassert_equal(ret, 0, "Expected in-order data to succeed (%d)", ret);
	zassert_equal(stream.rx_buf.ooo_count, 0, "OOO queue should be replayed");
	zassert_equal(stream.rx_buf.tail - stream.rx_buf.head, 8,
		      "In-order replay should make 8 bytes readable");
	zassert_equal(stream.fc_bytes_received, 8,
		      "OOO replay must not double-count stream bytes");
	zassert_equal(ep->rx_fc.bytes_received, 8,
		      "OOO replay must not double-count connection bytes");
}

ZTEST(net_socket_quic, test_175_rx_flow_control_ooo_unbufferable_is_fatal)
{
	static struct quic_stream stream;
	static uint8_t oversize[CONFIG_QUIC_STREAM_OOO_SEG_SIZE + 1];
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t data4[4] = { 0 };
	size_t slots = ARRAY_SIZE(stream.rx_buf.ooo);
	uint64_t queued_bytes = 4U * (slots + 1U);
	int ret;

	init_test_rx_stream(&stream, ep, 1024, 1024, 1);

	for (size_t i = 0; i < slots; i++) {
		ret = quic_stream_receive_data(&stream, 4U * (i + 1U),
					       data4, sizeof(data4), false);
		zassert_equal(ret, -EAGAIN,
			      "Expected OOO data %zu to be queued (%d)", i, ret);
	}

	zassert_equal(stream.rx_buf.ooo_count, slots, "Expected OOO queue to be full");
	zassert_equal(stream.highest_offset_received, queued_bytes,
		      "Unexpected highest received end after filling OOO queue");
	zassert_equal(stream.fc_bytes_received, queued_bytes,
		      "Unexpected stream RX accounting after filling OOO queue");
	zassert_equal(ep->rx_fc.bytes_received, queued_bytes,
		      "Unexpected connection RX accounting after filling OOO queue");

	ret = quic_stream_receive_data(&stream, 4, data4, sizeof(data4), false);
	zassert_equal(ret, -EAGAIN,
		      "Expected duplicate OOO data to remain non-fatal when full (%d)",
		      ret);
	zassert_equal(stream.rx_buf.ooo_count, slots,
		      "Duplicate OOO data should not consume extra slots");
	zassert_equal(stream.fc_bytes_received, queued_bytes,
		      "Duplicate OOO data must not change stream accounting");
	zassert_equal(ep->rx_fc.bytes_received, queued_bytes,
		      "Duplicate OOO data must not change connection accounting");

	ret = quic_stream_receive_data(&stream, queued_bytes,
				       data4, sizeof(data4), false);
	zassert_equal(ret, -EPROTO,
		      "Expected unbufferable OOO data to be fatal (%d)", ret);
	zassert_equal(stream.rx_buf.ooo_count, slots,
		      "Fatal OOO data should not change the queued segment count");
	zassert_equal(stream.highest_offset_received, queued_bytes,
		      "Fatal OOO data must not advance highest received end");
	zassert_equal(stream.fc_bytes_received, queued_bytes,
		      "Fatal OOO data must not change stream accounting");
	zassert_equal(ep->rx_fc.bytes_received, queued_bytes,
		      "Fatal OOO data must not change connection accounting");
	zassert_false(ep->recovery.closing,
		      "Synthetic endpoints must not enter recovery shutdown");

	init_test_rx_stream(&stream, ep, 4096, 4096, 1);

	ret = quic_stream_receive_data(&stream, 4, oversize, sizeof(oversize), false);
	zassert_equal(ret, -EPROTO,
		      "Expected oversized OOO data to be fatal (%d)", ret);
	zassert_equal(stream.rx_buf.ooo_count, 0, "Oversized OOO data must not be queued");
	zassert_equal(stream.highest_offset_received, 0,
		      "Oversized OOO data must not advance highest received end");
	zassert_equal(stream.fc_bytes_received, 0,
		      "Oversized OOO data must not change stream accounting");
	zassert_equal(ep->rx_fc.bytes_received, 0,
		      "Oversized OOO data must not change connection accounting");
	zassert_false(ep->recovery.closing,
		      "Synthetic endpoints must not enter recovery shutdown");
}

/*
 * Test 04: RFC 9001 A.1 - Initial secret derivation
 *
 * This test verifies the HKDF functions by deriving secrets directly
 * and comparing against RFC test vectors.
 */
ZTEST(net_socket_quic, test_180_rfc9001_initial_secret_derivation)
{
	uint8_t client_secret[QUIC_HASH_SHA2_256_LEN];
	uint8_t server_secret[QUIC_HASH_SHA2_256_LEN];
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	bool ret;

	ret = quic_setup_initial_secrets(ep,
					 rfc9001_dcid, sizeof(rfc9001_dcid),
					 client_secret, server_secret);
	zassert_true(ret, "Failed to derive initial secrets");

	DBG("Client secret derived:\n");
	for (int i = 0; i < 32; i++) {
		DBG("%02x ", client_secret[i]);
		if ((i + 1) % 16 == 0) {
			DBG("\n");
		}
	}

	DBG("Expected client secret:\n");
	for (int i = 0; i < 32; i++) {
		DBG("%02x ", rfc9001_client_initial_secret[i]);
		if ((i + 1) % 16 == 0) {
			DBG("\n");
		}
	}

	zassert_mem_equal(client_secret, rfc9001_client_initial_secret,
			  QUIC_HASH_SHA2_256_LEN,
			  "Client initial secret mismatch");

	zassert_mem_equal(server_secret, rfc9001_server_initial_secret,
			  QUIC_HASH_SHA2_256_LEN,
			  "Server initial secret mismatch");
}

/* Test 190: RFC 9001 A.1 - Client key derivation */
ZTEST(net_socket_quic, test_190_rfc9001_client_key_derivation)
{
	uint8_t key[QUIC_HASH_SHA2_128_LEN];
	uint8_t iv[TLS13_AEAD_NONCE_LENGTH];
	uint8_t hp[QUIC_HP_SAMPLE_LEN];
	int ret;

	/* Derive key */
	ret = quic_hkdf_expand_label(rfc9001_client_initial_secret,
				     QUIC_HASH_SHA2_256_LEN,
				     (const uint8_t *)"quic key", 8,
				     key, sizeof(key));
	zassert_ok(ret, "Failed to derive client key");
	zassert_mem_equal(key, rfc9001_client_key, sizeof(key),
			  "Client key mismatch");

	/* Derive IV */
	ret = quic_hkdf_expand_label(rfc9001_client_initial_secret,
				     QUIC_HASH_SHA2_256_LEN,
				     (const uint8_t *)"quic iv", 7,
				     iv, sizeof(iv));
	zassert_ok(ret, "Failed to derive client IV");
	zassert_mem_equal(iv, rfc9001_client_iv, sizeof(iv),
			  "Client IV mismatch");

	/* Derive HP key */
	ret = quic_hkdf_expand_label(rfc9001_client_initial_secret,
				     QUIC_HASH_SHA2_256_LEN,
				     (const uint8_t *)"quic hp", 7,
				     hp, sizeof(hp));
	zassert_ok(ret, "Failed to derive client HP key");
	zassert_mem_equal(hp, rfc9001_client_hp, sizeof(hp),
			  "Client HP key mismatch");
}

/* Test 200: RFC 9001 A.1 - Server key derivation */
ZTEST(net_socket_quic, test_200_rfc9001_server_key_derivation)
{
	uint8_t key[QUIC_HASH_SHA2_128_LEN];
	uint8_t iv[TLS13_AEAD_NONCE_LENGTH];
	uint8_t hp[QUIC_HP_SAMPLE_LEN];
	int ret;

	/* Derive key */
	ret = quic_hkdf_expand_label(rfc9001_server_initial_secret,
				     QUIC_HASH_SHA2_256_LEN,
				     (const uint8_t *)"quic key", 8,
				     key, sizeof(key));
	zassert_ok(ret, "Failed to derive server key");
	zassert_mem_equal(key, rfc9001_server_key, sizeof(key),
			  "Server key mismatch");

	/* Derive IV */
	ret = quic_hkdf_expand_label(rfc9001_server_initial_secret,
				     QUIC_HASH_SHA2_256_LEN,
				     (const uint8_t *)"quic iv", 7,
				     iv, sizeof(iv));
	zassert_ok(ret, "Failed to derive server IV");
	zassert_mem_equal(iv, rfc9001_server_iv, sizeof(iv),
			  "Server IV mismatch");

	/* Derive HP key */
	ret = quic_hkdf_expand_label(rfc9001_server_initial_secret,
				     QUIC_HASH_SHA2_256_LEN,
				     (const uint8_t *)"quic hp", 7,
				     hp, sizeof(hp));
	zassert_ok(ret, "Failed to derive server HP key");
	zassert_mem_equal(hp, rfc9001_server_hp, sizeof(hp),
			  "Server HP key mismatch");
}

/* Test 210: RFC 9001 A. 2 - Header protection mask generation */
ZTEST(net_socket_quic, test_210_rfc9001_hp_mask)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hp_key_id;
	psa_status_t status;
	uint8_t mask[QUIC_HP_MASK_LEN];
	int ret;

	/*
	 * From RFC 9001 A.2, sample is taken from bytes 17-32 of the
	 * ciphertext portion of the packet (after pn_offset + 4).
	 *
	 * For the client Initial packet with pn_offset = 17:
	 * sample = ciphertext[4:20] starting from encrypted payload
	 */
	const uint8_t sample[] = {
		0xd1, 0xb1, 0xc9, 0x8d, 0xd7, 0x68, 0x9f, 0xb8,
		0xec, 0x11, 0xd2, 0x42, 0xb1, 0x23, 0xdc, 0x9b
	};

	/* Expected mask from RFC 9001 */
	const uint8_t expected_mask[] = {
		0x43, 0x7b, 0x9a, 0xec, 0x36
	};

	/* Import HP key */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
	psa_set_key_algorithm(&attributes, PSA_ALG_ECB_NO_PADDING);
	psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attributes, 128);

	status = psa_import_key(&attributes, rfc9001_client_hp,
				sizeof(rfc9001_client_hp), &hp_key_id);
	zassert_equal(status, PSA_SUCCESS, "Failed to import HP key");

	/* Generate mask */
	ret = quic_hp_mask(hp_key_id, QUIC_CIPHER_AES_128_GCM, sample, mask);
	zassert_ok(ret, "Failed to generate HP mask");

	zassert_mem_equal(mask, expected_mask, sizeof(expected_mask),
			  "HP mask mismatch");

	psa_destroy_key(hp_key_id);
}

ZTEST(net_socket_quic, test_215_chacha20_header_protection_is_refused)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hp_key_id;
	psa_status_t status;
	uint8_t mask[5] = { 0xa5, 0xa5, 0xa5, 0xa5, 0xa5 };
	uint8_t untouched[5] = { 0xa5, 0xa5, 0xa5, 0xa5, 0xa5 };
	const uint8_t sample[] = {
		0xd1, 0xb1, 0xc9, 0x8d, 0xd7, 0x68, 0x9f, 0xb8,
		0xec, 0x11, 0xd2, 0x42, 0xb1, 0x23, 0xdc, 0x9b
	};
	int ret;

	/* An AES key is fine here; the ChaCha20 branch must bail out before it
	 * ever reaches the key.
	 */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
	psa_set_key_algorithm(&attributes, PSA_ALG_ECB_NO_PADDING);
	psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attributes, 128);

	status = psa_import_key(&attributes, rfc9001_client_hp,
				sizeof(rfc9001_client_hp), &hp_key_id);
	zassert_equal(status, PSA_SUCCESS, "Failed to import HP key");

	ret = quic_hp_mask(hp_key_id, QUIC_CIPHER_CHACHA20_POLY1305, sample, mask);
	zassert_equal(ret, -ENOTSUP,
		      "ChaCha20 header protection must be refused, got %d", ret);
	zassert_mem_equal(mask, untouched, sizeof(mask),
			  "Refused header protection must not write a mask");

	psa_destroy_key(hp_key_id);
}

/* Test 220: RFC 9001 A.2 - Header decryption */
ZTEST(net_socket_quic, test_220_rfc9001_header_decryption)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hp_key_id;
	psa_status_t status;
	uint8_t first_byte;
	uint32_t pn;
	size_t pn_len;
	int ret;

	/*
	 * RFC 9001 A.2 Client Initial:
	 *
	 * Packet structure:
	 * Offset 0: First byte (0xc0 protected)
	 * Offset 1-4: Version (00 00 00 01)
	 * Offset 5: DCID length (08)
	 * Offset 6-13: DCID
	 * Offset 14: SCID length (00)
	 * Offset 15: Token length (00)
	 * Offset 16-17: Length (44 9e)
	 * Offset 18: PN (0x7b protected, 0x00 unprotected)
	 * Offset 19+: Ciphertext
	 */

	/* Import HP key */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
	psa_set_key_algorithm(&attributes, PSA_ALG_ECB_NO_PADDING);
	psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attributes, 128);

	status = psa_import_key(&attributes, rfc9001_client_hp,
				sizeof(rfc9001_client_hp), &hp_key_id);
	zassert_equal(status, PSA_SUCCESS, "Failed to import HP key");

	DBG("Testing header decryption\n");
	DBG("Protected packet (first 20 bytes):\n");
	for (int i = 0; i < 20 && i < sizeof(rfc9001_client_initial_protected); i++) {
		DBG("%02x ", rfc9001_client_initial_protected[i]);
	}
	DBG("\n");

	/*
	 * The pn_offset for the client Initial packet is 18 (after the
	 * 2-byte Length field at offset 16).
	 */
	ret = quic_decrypt_header(rfc9001_client_initial_protected,
				  sizeof(rfc9001_client_initial_protected),
				  18,  /* pn_offset */
				  hp_key_id,
				  QUIC_CIPHER_AES_128_GCM,
				  &first_byte,
				  &pn,
				  &pn_len);
	zassert_ok(ret, "Failed to decrypt header (%d)", ret);

	DBG("Decrypted:  first_byte=0x%02x, pn=%u, pn_len=%zu\n",
	    first_byte, pn, pn_len);

	/* Verify unprotected first byte (0xc3 for Initial with PN len 1) */
	zassert_equal(first_byte, 0xc3, "First byte mismatch: got 0x%02x", first_byte);

	/* Verify packet number length */
	zassert_equal(pn_len, 4, "PN length mismatch (got %zu)", pn_len);

	/* Verify packet number value */
	zassert_equal(pn, 2, "PN value mismatch:  got %u", pn);

	psa_destroy_key(hp_key_id);
}

/* Test 230: Full cipher setup from connection ID */
ZTEST(net_socket_quic, test_230_rfc9001_full_cipher_setup)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	bool ret;

	ep->is_server = true;

	ret = quic_conn_init_setup(ep, rfc9001_dcid, sizeof(rfc9001_dcid));
	zassert_true(ret, "Failed to setup initial ciphers");

	/* Verify TX (server) ciphers are initialized */
	zassert_true(ep->crypto.initial.tx.hp.initialized, "TX HP not initialized");
	zassert_true(ep->crypto.initial.tx.pp.initialized, "TX PP not initialized");

	/* Verify RX (client) ciphers are initialized */
	zassert_true(ep->crypto.initial.rx.hp.initialized, "RX HP not initialized");
	zassert_true(ep->crypto.initial.rx.pp.initialized, "RX PP not initialized");

	/* Verify IV matches expected client IV (since we're server, RX = client) */
	zassert_mem_equal(ep->crypto.initial.rx.pp.iv, rfc9001_client_iv,
			  sizeof(rfc9001_client_iv), "RX IV mismatch");

	/* Verify TX IV matches expected server IV */
	zassert_mem_equal(ep->crypto.initial.tx.pp.iv, rfc9001_server_iv,
			  sizeof(rfc9001_server_iv), "TX IV mismatch");

	/* Clean up */
	quic_crypto_context_destroy(&ep->crypto.initial);
}

/* Test 240: Nonce construction */
ZTEST(net_socket_quic, test_240_nonce_construction)
{
	uint8_t nonce[12];
	uint8_t expected_last;

	/*
	 * RFC 9001 Section 5.3:
	 * nonce = iv XOR packet_number (right-aligned)
	 *
	 * For packet number 0 with client IV, nonce should equal IV.
	 */
	quic_construct_nonce(rfc9001_client_iv, sizeof(rfc9001_client_iv), 0, nonce);
	zassert_mem_equal(nonce, rfc9001_client_iv, sizeof(nonce),
			  "Nonce for PN=0 should equal IV");

	/* For packet number 1 */
	quic_construct_nonce(rfc9001_client_iv, sizeof(rfc9001_client_iv), 1, nonce);

	/* Last byte should be IV[11] XOR 1 */
	expected_last = rfc9001_client_iv[11] ^ 0x01;
	zassert_equal(nonce[11], expected_last, "Nonce last byte mismatch for PN=1");

	/* First 11 bytes should still match IV */
	zassert_mem_equal(nonce, rfc9001_client_iv, 11, "Nonce prefix mismatch");
}

/* Test 250: Packet number reconstruction */
ZTEST(net_socket_quic, test_250_pn_reconstruction)
{
	uint64_t full_pn;

	/*
	 * RFC 9000 Appendix A - Sample Packet Number Decoding
	 */

	/* Case 1: truncated=0, largest=0, bits=8 -> full=0 */
	full_pn = quic_reconstruct_pn(0, 8, 0);
	zassert_equal(full_pn, 0, "PN reconstruction failed for case 1");

	/* Case 2: truncated=1, largest=0, bits=8 -> full=1 */
	full_pn = quic_reconstruct_pn(1, 8, 0);
	zassert_equal(full_pn, 1, "PN reconstruction failed for case 2");

	/* Case 3: truncated=0, largest=255, bits=8 -> full=256 */
	full_pn = quic_reconstruct_pn(0, 8, 255);
	zassert_equal(full_pn, 256, "PN reconstruction failed for case 3");

	/* Case 4: truncated=0xa82f, largest=0xa82e, bits=16 -> full=0xa82f */
	full_pn = quic_reconstruct_pn(0xa82f, 16, 0xa82e);
	zassert_equal(full_pn, 0xa82f, "PN reconstruction failed for case 4");

	/* Case 5: truncated=0x9b32, largest=0xa82f30ea, bits=16 -> full=0xa82f9b32 */
	full_pn = quic_reconstruct_pn(0x9b32, 16, 0xa82f30eaULL);
	zassert_equal(full_pn, 0xa82f9b32ULL, "PN reconstruction failed for case 5");
}

/* Test 260: AEAD encryption/decryption round-trip */
ZTEST(net_socket_quic, test_260_aead_roundtrip)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	struct quic_pp_cipher pp = {0};
	psa_status_t status;
	uint8_t plaintext[] = "Hello, QUIC!";
	uint8_t header[] = {0xc3, 0x00, 0x00, 0x00, 0x01};
	uint8_t ciphertext[64];
	uint8_t decrypted[64];
	size_t ciphertext_len;
	size_t decrypted_len;
	int ret;

	/* Setup PP cipher with client key and IV */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
	psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
	psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attributes, 128);

	status = psa_import_key(&attributes, rfc9001_client_key,
				sizeof(rfc9001_client_key), &pp.key_id);
	zassert_equal(status, PSA_SUCCESS, "Failed to import PP key");

	memcpy(pp.iv, rfc9001_client_iv, sizeof(rfc9001_client_iv));
	pp.iv_len = sizeof(rfc9001_client_iv);
	pp.cipher_algo = QUIC_CIPHER_AES_128_GCM;
	pp.initialized = true;

	ret = quic_encrypt_payload(&pp, 0, header, sizeof(header),
				   plaintext, sizeof(plaintext),
				   ciphertext, sizeof(ciphertext),
				   &ciphertext_len);
	zassert_ok(ret, "Encryption failed");
	zassert_equal(ciphertext_len, sizeof(plaintext) + 16, "Ciphertext length wrong");

	ret = quic_decrypt_payload(&pp, 0, header, sizeof(header),
				   ciphertext, ciphertext_len,
				   decrypted, sizeof(decrypted),
				   &decrypted_len);
	zassert_ok(ret, "Decryption failed");
	zassert_equal(decrypted_len, sizeof(plaintext), "Decrypted length wrong");
	zassert_mem_equal(decrypted, plaintext, sizeof(plaintext), "Decrypted mismatch");

	psa_destroy_key(pp.key_id);
}

/* Test 270: Header protection round-trip */
ZTEST(net_socket_quic, test_270_header_protection_roundtrip)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hp_key_id;
	psa_status_t status;
#define MAX_PACKET_SIZE 64
	uint8_t packet[MAX_PACKET_SIZE];
	uint8_t original_first_byte;
	uint8_t original_pn[4];
	uint8_t first_byte;
	uint32_t pn;
	size_t pn_len;
	int ret;

	/*
	 * Create a minimal test packet:
	 * - First byte: 0xc3 (Initial, PN len = 1)
	 * - Header: some bytes
	 * - PN at offset 18
	 * - Fake ciphertext for sample at offset 14
	 */
	memset(packet, 0xAA, sizeof(packet));

	packet[0] = 0xc3;  /* Long header, Initial, PN len = 1 */
	packet[1] = 0x00;  /* Version */
	packet[2] = 0x00;
	packet[3] = 0x00;
	packet[4] = 0x01;
	packet[5] = 0x08;  /* DCID len */
	/* DCID at 6-13 */
	packet[14] = 0x00; /* SCID len */
	packet[15] = 0x00; /* Token len */
	packet[16] = 0x40; /* Length (2-byte varint) */
	packet[17] = 0x20;
	/* 4-byte PN at offset 18-21 */
	packet[18] = 0x00;
	packet[19] = 0x00;
	packet[20] = 0x00;
	packet[21] = 0x05; /* PN = 5 */
	/* Ciphertext from byte 22 onwards (filled with 0xAA) */

	original_first_byte = packet[0];
	memcpy(original_pn, &packet[18], 4);

	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
	psa_set_key_algorithm(&attributes, PSA_ALG_ECB_NO_PADDING);
	psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attributes, 128);

	status = psa_import_key(&attributes, rfc9001_client_hp,
				sizeof(rfc9001_client_hp), &hp_key_id);
	zassert_equal(status, PSA_SUCCESS, "Failed to import HP key");

	/* Apply header protection */
	ret = quic_encrypt_header(packet, sizeof(packet),
				  18,  /* pn_offset */
				  4,   /* pn_length */
				  hp_key_id,
				  QUIC_CIPHER_AES_128_GCM);
	zassert_ok(ret, "Header protection failed");

	/* Verify modifications */
	zassert_not_equal(packet[0], original_first_byte, "First byte not modified");
	zassert_not_equal(packet[18], original_pn[0], "PN not modified");

	DBG("After HP:  first=0x%02x, pn=0x%02x\n", packet[0], packet[18]);

	/* Remove header protection */
	ret = quic_decrypt_header(packet, sizeof(packet),
				  18,  /* pn_offset */
				  hp_key_id,
				  QUIC_CIPHER_AES_128_GCM,
				  &first_byte, &pn, &pn_len);
	zassert_ok(ret, "Header unprotection failed");

	/* Verify recovered values */
	DBG("Recovered: first=0x%02x, pn=%u, pn_len=%zu\n", first_byte, pn, pn_len);

	zassert_equal(first_byte, original_first_byte,
		      "First byte mismatch:  got 0x%02x, expected 0x%02x",
		      first_byte, original_first_byte);
	zassert_equal(pn, 5, "PN mismatch: got %u", pn);
	zassert_equal(pn_len, 4, "PN length mismatch: got %zu", pn_len);

	psa_destroy_key(hp_key_id);
}

/* Test 280: Full packet decryption simulation */
ZTEST(net_socket_quic, test_280_full_packet_decrypt_setup)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	bool ret;

	/*
	 * Setup endpoint as server to decrypt client Initial packet.
	 * Server RX keys = Client TX keys
	 */
	ep->is_server = true;

	ret = quic_conn_init_setup(ep, rfc9001_dcid, sizeof(rfc9001_dcid));
	zassert_true(ret, "Failed to setup ciphers");

	/* Verify we can access the decryption keys */
	zassert_true(ep->crypto.initial.rx.hp.initialized, "RX HP not ready");
	zassert_true(ep->crypto.initial.rx.pp.initialized, "RX PP not ready");

	/*
	 * At this point, ep->crypto.initial.rx contains the client's
	 * keys (HP and PP), which can be used to decrypt client Initial
	 * packets like rfc9001_client_initial_packet.
	 *
	 * The actual decryption would require parsing the full packet
	 * structure and calling quic_decrypt_packet().
	 */

	/* TBD: Implement full packet decryption test */

	/* Clean up */
	quic_crypto_context_destroy(&ep->crypto.initial);
	zassert_true(ep->crypto.initial.rx.hp.initialized == false, "RX HP not destroyed");
	zassert_true(ep->crypto.initial.rx.pp.initialized == false, "RX PP not destroyed");
	zassert_true(ep->crypto.initial.tx.hp.initialized == false, "TX HP not destroyed");
	zassert_true(ep->crypto.initial.tx.pp.initialized == false, "TX PP not destroyed");
	zassert_true(ep->crypto.initial.initialized == false, "Initial context not cleared");
}

/*
 * Test 15: Header protection with RFC 9001 A.2 vectors
 *
 * Uses the exact packet structure from RFC 9001 Appendix A.2
 */
ZTEST(net_socket_quic, test_290_header_protection_rfc9001)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hp_key_id;
	psa_status_t status;
	int ret;
	uint8_t first_byte;
	uint32_t pn;
	size_t pn_len;

	/* RFC 9001 A.2 protected packet */
	uint8_t protected_pkt[] = {
		0xc0, 0x00, 0x00, 0x00, 0x01, 0x08, 0x83, 0x94,  /* 0-7 */
		0xc8, 0xf0, 0x3e, 0x51, 0x57, 0x08, 0x00, 0x00,  /* 8-15 */
		0x44, 0x9e, 0x7b, 0x9a, 0xec, 0x34, 0xd1, 0xb1,  /* 16-23 */
		0xc9, 0x8d, 0xd7, 0x68, 0x9f, 0xb8, 0xec, 0x11,  /* 24-31 */
		0xd2, 0x42, 0xb1, 0x23, 0xdc, 0x9b, 0xd8, 0xba   /* 32-39 */
	};

	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
	psa_set_key_algorithm(&attributes, PSA_ALG_ECB_NO_PADDING);
	psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attributes, 128);

	status = psa_import_key(&attributes, rfc9001_client_hp,
				sizeof(rfc9001_client_hp), &hp_key_id);
	zassert_equal(status, PSA_SUCCESS, "Failed to import HP key");

	/* Decrypt header */
	ret = quic_decrypt_header(protected_pkt, sizeof(protected_pkt),
				  18,  /* pn_offset */
				  hp_key_id,
				  QUIC_CIPHER_AES_128_GCM,
				  &first_byte, &pn, &pn_len);
	zassert_ok(ret, "Header decryption failed (%d)", ret);

	DBG("RFC 9001 A.2 decryption:\n");
	DBG("  first_byte = 0x%02x (expected 0xc3)\n", first_byte);
	DBG("  pn = %u (expected 2)\n", pn);
	DBG("  pn_len = %zu (expected 4)\n", pn_len);

	zassert_equal(first_byte, 0xc3, "First byte wrong: 0x%02x", first_byte);
	zassert_equal(pn_len, 4, "PN length wrong: %zu", pn_len);
	zassert_equal(pn, 2, "PN wrong: %u", pn);

	/* Now test encryption:  unprotected -> protected */
	uint8_t unprotected_pkt[] = {
		0xc3, 0x00, 0x00, 0x00, 0x01, 0x08, 0x83, 0x94,  /* 0-7 */
		0xc8, 0xf0, 0x3e, 0x51, 0x57, 0x08, 0x00, 0x00,  /* 8-15 */
		0x44, 0x9e, 0x00, 0x00, 0x00, 0x02, 0xd1, 0xb1,  /* 16-23: PN=0x00000002 at 18-21 */
		0xc9, 0x8d, 0xd7, 0x68, 0x9f, 0xb8, 0xec, 0x11,  /* 24-31 */
		0xd2, 0x42, 0xb1, 0x23, 0xdc, 0x9b, 0xd8, 0xba   /* 32-39 */
	};

	ret = quic_encrypt_header(unprotected_pkt, sizeof(unprotected_pkt),
				  18,  /* pn_offset */
				  4,   /* pn_length */
				  hp_key_id,
				  QUIC_CIPHER_AES_128_GCM);
	zassert_ok(ret, "Header encryption failed (%d)", ret);

	DBG("After HP encryption:\n");
	DBG("  first_byte = 0x%02x (expected 0xc0)\n", unprotected_pkt[0]);
	DBG("  pn bytes = %02x %02x %02x %02x (expected 7b 9a ec 34)\n",
	    unprotected_pkt[18], unprotected_pkt[19],
	    unprotected_pkt[20], unprotected_pkt[21]);

	zassert_equal(unprotected_pkt[0], 0xc0,
		      "Protected first byte wrong: 0x%02x", unprotected_pkt[0]);

	/* PN bytes:  00 00 00 02 XOR 7b 9a ec 36 = 7b 9a ec 34 */
	zassert_equal(unprotected_pkt[18], 0x7b, "Protected PN[0] wrong");
	zassert_equal(unprotected_pkt[19], 0x9a, "Protected PN[1] wrong");
	zassert_equal(unprotected_pkt[20], 0xec, "Protected PN[2] wrong");
	zassert_equal(unprotected_pkt[21], 0x34, "Protected PN[3] wrong");

	psa_destroy_key(hp_key_id);
}

#define MAX_BUF_SIZE 1024
#define POLL_TIMEOUT_MS 1000
#define HELPER_POLL_TIMEOUT_MS 50

struct config {
	int sock;             /* Server listening socket */
	int connected_sock;   /* Server accepted connection socket */
	int stream_recv_sock; /* Server accepted stream socket for receiving data */
	int accept_delay_ms;  /* Delay before accepting a queued connection */
	struct k_sem sem;
	int error;
	int counter;
	volatile bool test_done;
};

static int wait_for_pollin(struct config *data, struct zsock_pollfd *pfd)
{
	int ret;

	while (!data->test_done) {
		pfd->revents = 0;

		ret = zsock_poll(pfd, 1, HELPER_POLL_TIMEOUT_MS);
		if (ret < 0) {
			return -errno;
		}

		if (ret == 0) {
			continue;
		}

		if (pfd->revents & ZSOCK_POLLIN) {
			return 0;
		}

		if (pfd->revents & ZSOCK_POLLNVAL) {
			return -EBADF;
		}

		if (pfd->revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP)) {
			return -EIO;
		}
	}

	return -ECANCELED;
}

static int quic_test_send_all(int sock, const uint8_t *buf, size_t len)
{
	size_t sent = 0;

	while (sent < len) {
		ssize_t ret = zsock_send(sock, buf + sent, len - sent, 0);

		if (ret > 0) {
			sent += ret;
			continue;
		}

		if (ret == 0) {
			return -EIO;
		}

		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			struct zsock_pollfd out = {
				.fd = sock,
				.events = ZSOCK_POLLOUT,
			};

			if (zsock_poll(&out, 1, POLL_TIMEOUT_MS) < 0) {
				return -errno;
			}

			continue;
		}

		return -errno;
	}

	return 0;
}

static void server_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct config *data = (struct config *)p1;
	int server_sock = data->sock;
	int connected_sock;
	struct net_sockaddr_storage client_addr;
	net_socklen_t client_addr_len = sizeof(client_addr);
	static uint8_t buf[MAX_BUF_SIZE];
	ssize_t len = 0;
	int stream, ret;

	k_sem_give(&data->sem);

	struct zsock_pollfd pfd = {
		.fd = server_sock,
		.events = ZSOCK_POLLIN,
	};

	ret = wait_for_pollin(data, &pfd);
	if (ret == -ECANCELED) {
		LOG_DBG("Poll cancelled while waiting for client connection");
		return;
	}

	if (ret < 0) {
		data->error = ret;
		LOG_DBG("Poll error while waiting for client connection");
		return;
	}

	if (data->accept_delay_ms > 0) {
		k_msleep(data->accept_delay_ms);
	}

	connected_sock = zsock_accept(server_sock,
				      (struct net_sockaddr *)&client_addr,
				      &client_addr_len);
	if (connected_sock < 0) {
		data->error = errno;
		LOG_DBG("Connection accept failed (%d)", -data->error);
		return;
	}

	data->connected_sock = connected_sock;

	/* Wait that the client creates a stream */
	pfd.fd = connected_sock;
	pfd.events = ZSOCK_POLLIN;
	pfd.revents = 0;

	ret = wait_for_pollin(data, &pfd);
	if (ret == -ECANCELED) {
		LOG_DBG("Poll cancelled while waiting for client stream");
		return;
	}

	if (ret < 0) {
		data->error = ret;
		LOG_DBG("Poll error while waiting for client stream");
		return;
	}

	stream = zsock_accept(connected_sock,
			      (struct net_sockaddr *)&client_addr,
			      &client_addr_len);
	if (stream < 0) {
		data->error = errno;
		LOG_DBG("Stream accept failed (%d)", -data->error);
		return;
	}

	data->stream_recv_sock = stream;

	pfd.fd = stream;
	pfd.events = ZSOCK_POLLIN;
	pfd.revents = 0;

	while (true) {
		bool send_failed = false;

		ret = wait_for_pollin(data, &pfd);
		if (ret == -ECANCELED) {
			break;
		}

		if (ret < 0) {
			data->error = ret;
			LOG_DBG("Poll error on stream (%d)", data->error);
			break;
		}

		len = zsock_recv(stream, buf, sizeof(buf), 0);
		if (len == 0) {
			/* FIN received — client closed its send side cleanly */
			break;
		}

		if (len < 0) {
			data->error = -errno;
			LOG_DBG("Stream recv failed (%d)", data->error);
			break;
		}

		ret = quic_test_send_all(stream, buf, len);
		if (ret < 0) {
			data->error = ret;
			LOG_DBG("Stream send failed (%d)", data->error);
			send_failed = true;
			break;
		}

		if (send_failed) {
			break;
		}

		/* socket poll is edge-triggered; drain any data already queued so
		 * a short read does not leave tail bytes waiting without a new edge.
		 */
		while (true) {
			len = zsock_recv(stream, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
			if (len == 0) {
				return;
			}

			if (len < 0) {
				if (errno != EAGAIN && errno != EWOULDBLOCK) {
					data->error = -errno;
					LOG_DBG("Stream recv failed (%d)", data->error);
					return;
				}

				break;
			}

			ret = quic_test_send_all(stream, buf, len);
			if (ret < 0) {
				data->error = ret;
				LOG_DBG("Stream send failed (%d)", data->error);
				return;
			}
		}
	}
}

static void quic_server_and_client_with_stats(const char *server, const char *client,
					      char *tx_buf, size_t tx_buf_len,
					      char *rx_buf, size_t rx_buf_len,
					      size_t batch_size,
					      int accept_delay_ms,
					      struct net_stats_quic *client_stats,
					      struct net_stats_quic *server_stats)
{
	/* Implement a test that sets up a QUIC server and client
	 * using the socket API, performs a handshake, and exchanges
	 * some data. This would be an end-to-end test of the QUIC
	 * implementation.
	 */
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
	};
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	static const char * const alpn_list[] = {
		"test-quic",
		NULL
	};

	int server_sock, client_sock, client_stream_sock, server_stream_sock;
	int server_connected_sock = -1;
	k_tid_t tid;
	int counter = 5;
	int ret;

#define STACK_SIZE 2048
	static K_THREAD_STACK_DEFINE(server_thread_stack, STACK_SIZE);
	static struct k_thread server_thread_data;

	static struct config data;

	ret = k_sem_init(&data.sem, 0, 1);
	zassert_ok(ret, "Failed to initialize semaphore (%d)", ret);

	ret = net_ipaddr_parse(server, strlen(server),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address %s (%d)",
		     server, ret);

	ret = net_ipaddr_parse(client, strlen(client),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s (%d)",
		     client, ret);

	prepare_quic_socket(&server_sock,
			    NULL,
			    (const struct net_sockaddr *)&server_addr);
	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	zassert_true(server_sock >= 0, "Failed to create server socket");
	zassert_true(client_sock >= 0, "Failed to create client socket");

	setup_quic_certs(server_sock, server_sec_tags, ARRAY_SIZE(server_sec_tags));
	setup_alpn(server_sock, alpn_list, ARRAY_SIZE(alpn_list));

	data.sock = server_sock;
	data.counter = counter * ((tx_buf_len + batch_size - 1) / batch_size);
	data.error = 0;
	data.connected_sock = -1;
	data.stream_recv_sock = -1;
	data.accept_delay_ms = accept_delay_ms;
	data.test_done = false;

	/* Start listening on the server socket in a separate thread */
	tid = k_thread_create(&server_thread_data, server_thread_stack,
			      K_THREAD_STACK_SIZEOF(server_thread_stack),
			      server_thread, &data, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
#define MAX_NAME_LEN sizeof("quicX_test[xxx]")
		char name[MAX_NAME_LEN];

		snprintk(name, sizeof(name), "quic%d_test[%d]",
			 server_addr.ss_family == NET_AF_INET6 ? 6 : 4,
			 server_sock);
		k_thread_name_set(&server_thread_data, name);
	}

	k_thread_start(tid);

	ret = k_sem_take(&data.sem, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);

	setup_quic_certs(client_sock, client_sec_tags, ARRAY_SIZE(client_sec_tags));
	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	/* Create a stream on the client and send some data to server */
	client_stream_sock = quic_stream_open(client_sock, QUIC_STREAM_CLIENT,
					      QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(client_stream_sock >= 0, "Failed to open client stream");

	for (int i = 0; i < counter; i++) {
		int sent = tx_buf_len;
		int idx = 0;
		int total_drained = 0;  /* Track bytes received during send retries */

		do {
			int to_send = MIN((int)batch_size, sent);
			int actually_sent;
			int recvd;

			/* Send with EAGAIN handling, poll and retry if flow control blocks */
			while (true) {
				ret = zsock_send(client_stream_sock, tx_buf + idx, to_send, 0);
				if (ret > 0) {
					break;
				}
				if (errno == EAGAIN || errno == EWOULDBLOCK) {
					struct zsock_pollfd pfd = {
						.fd = client_stream_sock,
						.events = ZSOCK_POLLOUT | ZSOCK_POLLIN,
					};
					int poll_ret;
					int drain_ret;

					poll_ret = zsock_poll(&pfd, 1, POLL_TIMEOUT_MS);
					zassert_true(poll_ret >= 0, "poll failed (%d)", -errno);

					/* Drain any incoming data while waiting to send.
					 * This is critical for flow control, the server may be
					 * waiting to send us MAX_DATA or echo data.
					 */
					if (!(pfd.revents & ZSOCK_POLLIN)) {
						continue;
					}

					drain_ret = zsock_recv(client_stream_sock,
							       rx_buf + total_drained,
							       rx_buf_len - total_drained,
							       ZSOCK_MSG_DONTWAIT);
					if (drain_ret > 0) {
						total_drained += drain_ret;
					}

					continue;
				}
				zassert_true(false, "Failed to send data on client stream %d (%d)",
					     client_stream_sock, -errno);
			}

			/* Don't assert ret == to_send; partial sends are valid */
			actually_sent = ret;

			/* Receive what was sent minus what we already drained */
			recvd = (total_drained > idx) ? (total_drained - idx) : 0;
			if (recvd > actually_sent) {
				recvd = actually_sent;  /* Don't count more than this chunk */
			}
			while (recvd < actually_sent) {
				ret = zsock_recv(client_stream_sock, rx_buf + idx + recvd,
						 actually_sent - recvd, 0);
				if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
					struct zsock_pollfd pfd = {
						.fd = client_stream_sock,
						.events = ZSOCK_POLLIN,
					};

					ret = zsock_poll(&pfd, 1, POLL_TIMEOUT_MS);
					zassert_true(ret >= 0, "poll failed (%d)", -errno);
					continue;
				}
				zassert_true(ret > 0,
					     "Failed to recv data on client stream %d (%d)",
					     client_stream_sock, -errno);
				recvd += ret;
			}

			zassert_mem_equal(rx_buf + idx, tx_buf + idx, actually_sent,
					  "Data mismatch on client stream %d",
					  client_stream_sock);

			idx  += actually_sent;
			sent -= actually_sent;

			/* Update total_drained to reflect idx advancement */
			if (total_drained < idx) {
				total_drained = idx;
			}

			k_msleep(10);
		} while (sent > 0);

		zassert_mem_equal(rx_buf, tx_buf, MIN(tx_buf_len, rx_buf_len),
				  "Received data does not match sent data on "
				  "client stream %d",
				  client_stream_sock);
	}

	data.test_done = true;

	memset(rx_buf, 0, rx_buf_len);
	memset(tx_buf, 0, tx_buf_len);

	/* We could also use zsock_close() here to close the stream and
	 * the connection.
	 */
	ret = quic_stream_close(client_stream_sock);
	zassert_equal(ret, 0, "Failed to close client stream %d (%d)",
		      client_stream_sock, ret);

	ret = k_thread_join(tid, K_MSEC(500));
	zassert_equal(ret, 0, "Cannot join thread (%d)", ret);

	server_stream_sock = data.stream_recv_sock;
	server_connected_sock = data.connected_sock;

	zassert_equal(data.error, 0, "Server thread reported error (%d)", data.error);

	if (client_stats != NULL) {
		copy_quic_connection_stats(client_sock, client_stats);
	}

	if (server_stats != NULL) {
		zassert_true(server_connected_sock >= 0, "Server did not accept a connection");
		copy_quic_connection_stats(server_connected_sock, server_stats);
	}

	ret = quic_stream_close(server_stream_sock);
	zassert_equal(ret, 0, "Failed to close server stream %d (%d)",
		      server_stream_sock, ret);

	ret = quic_connection_close(server_connected_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close client connection (%d)", ret);

	ret = quic_connection_close(server_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);
}

static void quic_server_and_client(const char *server, const char *client,
				   char *tx_buf, size_t tx_buf_len,
				   char *rx_buf, size_t rx_buf_len,
				   size_t batch_size)
{
	quic_server_and_client_with_stats(server, client, tx_buf, tx_buf_len,
					  rx_buf, rx_buf_len, batch_size,
					  0,
					  NULL, NULL);
}

#define LOCAL_ADDR_IPV6_STR "[::1]:12345"
#define REMOTE_ADDR_IPV6_STR "[::1]:9999"

#define SMALL_BUF_SIZE 128

ZTEST(net_socket_quic, test_300_quic_ipv6_server_and_client)
{
	static uint8_t tx_buf[SMALL_BUF_SIZE];
	static uint8_t rx_buf[SMALL_BUF_SIZE];
	int count;
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0); /* No drops for this test */
	zassert_ok(ret, "Failed to set loopback packet drop ratio (%d)", ret);

	count = sys_rand16_get() % sizeof(tx_buf);
	sys_rand_get(tx_buf, count);

	quic_server_and_client(LOCAL_ADDR_IPV6_STR, REMOTE_ADDR_IPV6_STR,
			       tx_buf, sizeof(tx_buf), rx_buf, sizeof(rx_buf),
			       sizeof(tx_buf));
}

#define LOCAL_ADDR_IPV4_STR "127.0.0.1:54321"
#define REMOTE_ADDR_IPV4_STR "127.0.0.1:19999"

ZTEST(net_socket_quic, test_310_quic_ipv4_server_and_client)
{
	static uint8_t tx_buf[SMALL_BUF_SIZE];
	static uint8_t rx_buf[SMALL_BUF_SIZE];
	int count;
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0); /* No drops for this test */
	zassert_ok(ret, "Failed to set loopback packet drop ratio (%d)", ret);

	count = sys_rand16_get() % sizeof(tx_buf);
	sys_rand_get(tx_buf, count);

	quic_server_and_client(LOCAL_ADDR_IPV4_STR, REMOTE_ADDR_IPV4_STR,
			       tx_buf, sizeof(tx_buf), rx_buf, sizeof(rx_buf),
			       sizeof(tx_buf));
}

ZTEST(net_socket_quic, test_315_quic_ipv4_stream_before_accept)
{
	static uint8_t tx_buf[] = { 0x5a };
	static uint8_t rx_buf[sizeof(tx_buf)];
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set loopback packet drop ratio (%d)", ret);

	/* Regression: a peer-created stream may arrive before the server
	 * application accepts the connection socket.
	 */
	quic_server_and_client_with_stats(LOCAL_ADDR_IPV4_STR, REMOTE_ADDR_IPV4_STR,
					  tx_buf, sizeof(tx_buf),
					  rx_buf, sizeof(rx_buf),
					  sizeof(tx_buf),
					  200,
					  NULL, NULL);
}

/* IPv4 UDP packet with QUIC Initial header (too short payload)
 * QUIC: Initial, DCID=fb2d975016f72831, SCID=c0e644e9be5f36dc, PKN: 0, CRYPTO, PADDING
 */
static const uint8_t too_short_initial_msg[] =
	/* QUIC header and payload (partial and too short) */
"\xcf\x00\x00\x00\x01\x08"
"\xfb\x2d\x97\x50\x16\xf7\x28\x31\x08\xc0\xe6\x44\xe9\xbe\x5f\x36"
"\xdc\x00\x44\x96\x98\x17\xe1\x48\xa3\x61\xed\x5a\xa6\x85\x82\x57"
"\xba\xa5\xa3\x0b\x55\x75\xfe\x6b\x9a\xd6\xce\xa9\x51\xb9\x39\xe6"
"\x54\x12\x91\xce\x40\x2f\xa2\xcc\x29\xdb\xf4\xd2\x41\x7c\x51\x24"
"\xdf\x60\x11\x80\x4c\xc5\x0e\x4a\x37\x30\x4e\x94\x13\x9d\x24\x8e"
"\x5f\x31\xf8\x0f\xdc\x2c\xdd\xf0\xef\x2c\x9d\x42\x12\xfd\x89\x49"
"\x2f\x3c\xac\x57\x6b\x79\x07\x9f\x87\xcd\x9c\xcb\x70\x18\xb5\xb1"
"\x3a\x27\x31\x42\xf6\xa6\xf2\x15\xd8\x9a\x4c\xeb\x2d\xe5\x8f\x82"
"\xcc\x94\x78\x60\xd7\xfe\xaf\x94\x3c\x59\x38\xc4\xd0\x79\x8a\x08"
"\xb5\xcf\x15\x01\x1f\xa9\xf7\xf5\x5f\xcc\xdd\x2e\xd0\x4c\x25\x2f"
"\xbf\x16\x4b\x2e\x40\xaa\xf1\x1f\x8a\x16\xb0\x93\x0c\xf5\xa9\x8f"
"\xdc\x66\x8e\xdb\xb3\x53\x5b\x74\x7e\x53\x02\x03\xc9\xd8\x3e\x2a"
"\x4f\xd5\x55\xa0\xd3\x2b\xc1\xef\x32\x14\x81\xc9\xed\x7d\xd5\x05"
"\x49\x5d\xf2\x0f\xc2\x4a\xf0\x86\xb1\xad\xb9\x2d\x77\x41\x98\x94"
"\x2e\x74\x4b\x52\x65\x2a\x0f\xcf\xe8\x85\xd9\xe5\x25\xda\x26\x10"
"\x94\xf8\xbf\x2f\xa4\x77\xa1\xe4\x04\x13\x15\x2e\xac\xc8\x56\xa4"
"\x8a\x73\x41\x66\x63\x1b\x24\x32\x37\xc2\x4a\x05\x08\xf0\x76\x24"
"\x57\x13\x42\x98\xbe\xa4\x5d\xda\x50\xc4\xa4\xab\x58\x99\x18\x19"
"\xe1\x0d\x8f\xc3\xef\xa3\xe1\x76\xe9\x3c\x45\xf1\xa3\x1e\x60\x1c"
"\xf1\x5b\xa6\x33\x3d\x28\x4f\xcd\x9c\xa6\x0a\xc1\xb4\x2c\xce\xc8"
"\x85\x01\xad\xe1\x73\x4a\x9d\xba\x1c\xf5\xe4\xee\xb4\xf7\x33\xb1"
"\x4a\x64\xfa\xa0\x6e\xf7\x63\xf8\x6f\x26\x43\x39\xf3\x88\x40\x10"
"\x9c\x60\xb3\x22\x7b\x67\x3f\x2e\x0c\x14\xa7\xe8\x7f\x17\xf5\x7f"
"\x92\x18\x92\x4c\xe7\xc1\x96\x31\xa0\xd7\xe4\x1d\xac\x79\x8d\xb4"
"\xf3\xd1\x90\x8e\xd3\x1d\x6e\x4b\x46\x49\x6b\x55\x3e\x14\x7d\x3c"
"\xec\x1f\x41\xb9\xbe\x95\xfd\xef\xe7\xe3\x6b\xc4\xc9\xca\x6d\xa8"
"\xd8\x66\x19\xd8\x5f\x26\x69\x8a\xe3\xe5\xf7\xc4\x73\xfc\x0e\xa1"
"\xc7\x57\x61\x38\x60\xfa\x27\xeb\xc3\x4e\xd8\xb8\x43\x72\x1e\x95"
"\x4c\x15\x61\x1d\x6e\x01\x22\x4d\x57\x78\xfa\x6a\xb7\x1e\x56\xd0"
"\x95\xe0\x8d\x7e\x31\x0a\x14\x3e\x03\x63\x59\xb3\x12\xd8\x74\x66"
"\x56\xbd\xc9\xfc\xf4\x06\x6f\x60\x5f\x08\xa9\x95\x71\xc2\x77\x64"
"\x60\x9b\xcb\xd9\x20\x08\x07\x6b\xe8\x69\xc1\x2f\x01\x34\x84\x34"
"\xec\x45\x72\x36\xd6\xc4\x67\x24\x82\xfb\x6d\x9e\x83\xa4\x59\x4a"
"\x2d\xaa\x56\x61\x6d\xb0\x07\xe1\xf5\x51\x1a\x22\xe8\x95\xdc\xf0"
"\xdb\x66\x5c\x31\x03\x6b\x12\x00\x78\x50\x9c\x0f\xf9\xf0\xd6\x79"
"\x7c\xa2\x30\x58\x81\x8f\x3d\xa3\xfd\x30\x64\xfb\xc2\xaf\x93\x7c"
"\x9c\x10\x2f\xaa\x76\x3b\xd9\xab\x57\x53\x14\x81\xd4\x55\x1b\xd2"
"\xc8\x52\xd0\x4e\x5c\x37\xb8\xd8\x89\xfe\xae\x70\xe4\x52\x54\x53"
"\x5e\x6f\x97\x98\x9f\x0d\xa0\xf0\xf6\x6a\xb0\x68\x78\x11\xa4\xc2";

#define MULTI_CONN_COUNT 2
#define MULTI_SERVER_ADDR_STR "127.0.0.1:54330"
#define MULTI_CLIENT_ADDR_FMT "127.0.0.1:%d"
#define MULTI_CLIENT_BASE_PORT 19930

/* A lost handshake packet is only recovered after one probe timeout, which
 * is about one second. A handshake over loopback must stay well below that.
 * This is only checked where the test runs at the speed of the host: on an
 * emulated target the handshake computations alone can take longer.
 */
#define MULTI_HANDSHAKE_MAX_MS 500

struct multi_server {
	int sock;
	int conn[MULTI_CONN_COUNT];
	int stream[MULTI_CONN_COUNT];
	int conn_count;
	int error;
	struct k_sem started;
	volatile bool done;
};

static void multi_server_echo(struct multi_server *srv, int stream)
{
	static uint8_t buf[SMALL_BUF_SIZE];

	while (true) {
		ssize_t len = zsock_recv(stream, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);

		if (len <= 0) {
			if (len < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
				srv->error = -errno;
			}

			return;
		}

		len = quic_test_send_all(stream, buf, len);
		if (len < 0) {
			srv->error = len;
			return;
		}
	}
}

/* Accept connections and one stream on each, and echo what the streams
 * receive, until told to stop.
 */
static void multi_server_thread(void *p1, void *p2, void *p3)
{
	struct multi_server *srv = p1;
	struct zsock_pollfd fds[1 + 2 * MULTI_CONN_COUNT];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&srv->started);

	while (!srv->done && srv->error == 0) {
		int ret;

		fds[0].fd = srv->sock;

		for (int i = 0; i < MULTI_CONN_COUNT; i++) {
			/* A connection is only polled until its stream arrives */
			fds[1 + i].fd = srv->stream[i] < 0 ? srv->conn[i] : -1;
			fds[1 + MULTI_CONN_COUNT + i].fd = srv->stream[i];
		}

		for (int i = 0; i < ARRAY_SIZE(fds); i++) {
			fds[i].events = ZSOCK_POLLIN;
			fds[i].revents = 0;
		}

		ret = zsock_poll(fds, ARRAY_SIZE(fds), HELPER_POLL_TIMEOUT_MS);
		if (ret < 0) {
			srv->error = -errno;
			break;
		}

		if ((fds[0].revents & ZSOCK_POLLIN) != 0 && srv->conn_count < MULTI_CONN_COUNT) {
			ret = zsock_accept(srv->sock, NULL, NULL);
			if (ret < 0) {
				srv->error = -errno;
				break;
			}

			srv->conn[srv->conn_count++] = ret;
		}

		for (int i = 0; i < MULTI_CONN_COUNT; i++) {
			if ((fds[1 + i].revents & ZSOCK_POLLIN) != 0) {
				ret = zsock_accept(srv->conn[i], NULL, NULL);
				if (ret < 0) {
					srv->error = -errno;
					break;
				}

				srv->stream[i] = ret;
			}

			if (srv->stream[i] >= 0) {
				multi_server_echo(srv, srv->stream[i]);
			}
		}
	}
}

static void multi_client_echo(int stream, uint8_t value)
{
	struct zsock_pollfd pfd = {
		.fd = stream,
		.events = ZSOCK_POLLIN,
	};
	uint8_t reply = 0;
	int ret;

	ret = quic_test_send_all(stream, &value, sizeof(value));
	zassert_ok(ret, "Failed to send on stream %d (%d)", stream, ret);

	ret = zsock_poll(&pfd, 1, 5 * POLL_TIMEOUT_MS);
	zassert_true(ret > 0, "No echo on stream %d (%d)", stream, ret);

	ret = zsock_recv(stream, &reply, sizeof(reply), 0);
	zassert_equal(ret, sizeof(reply), "Failed to recv on stream %d (%d)", stream, -errno);
	zassert_equal(reply, value, "Wrong echo on stream %d", stream);
}

static K_THREAD_STACK_DEFINE(multi_server_stack, 2048);
static struct k_thread multi_server_thread_data;
static struct multi_server multi_srv;
static bool multi_server_active;
static bool multi_server_thread_started;
static struct net_sockaddr_storage multi_server_addr;
static int multi_client_sock[MULTI_CONN_COUNT];
static int multi_client_stream[MULTI_CONN_COUNT];

static const char * const multi_alpn_list[] = {
	"test-quic",
	NULL
};

static void multi_server_start(void)
{
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
	};
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set loopback packet drop ratio (%d)", ret);

	ret = net_ipaddr_parse(MULTI_SERVER_ADDR_STR, strlen(MULTI_SERVER_ADDR_STR),
			       (struct net_sockaddr *)&multi_server_addr);
	zassert_true(ret, "Failed to parse server IP address");

	memset(&multi_srv, 0, sizeof(multi_srv));
	k_sem_init(&multi_srv.started, 0, 1);

	multi_srv.sock = -1;

	for (int i = 0; i < MULTI_CONN_COUNT; i++) {
		multi_srv.conn[i] = -1;
		multi_srv.stream[i] = -1;
		multi_client_sock[i] = -1;
		multi_client_stream[i] = -1;
	}

	/* From here on the after hook cleans up whatever a failing test
	 * leaves behind.
	 */
	multi_server_active = true;

	prepare_quic_socket(&multi_srv.sock, NULL,
			    (const struct net_sockaddr *)&multi_server_addr);
	setup_quic_certs(multi_srv.sock, server_sec_tags, ARRAY_SIZE(server_sec_tags));
	setup_alpn(multi_srv.sock, multi_alpn_list, ARRAY_SIZE(multi_alpn_list));

	(void)k_thread_create(&multi_server_thread_data, multi_server_stack,
			      K_THREAD_STACK_SIZEOF(multi_server_stack),
			      multi_server_thread, &multi_srv, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	multi_server_thread_started = true;

	ret = k_sem_take(&multi_srv.started, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);
}

/* Open client connection idx with one stream and check that data flows */
static void multi_client_connect(int idx)
{
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	struct net_sockaddr_storage client_addr;
	char client_str[sizeof("127.0.0.1:65535")];
	int ret;

	snprintk(client_str, sizeof(client_str), MULTI_CLIENT_ADDR_FMT,
		 MULTI_CLIENT_BASE_PORT + idx);
	ret = net_ipaddr_parse(client_str, strlen(client_str),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s", client_str);

	prepare_quic_socket(&multi_client_sock[idx],
			    (const struct net_sockaddr *)&multi_server_addr,
			    (const struct net_sockaddr *)&client_addr);
	setup_quic_certs(multi_client_sock[idx], client_sec_tags, ARRAY_SIZE(client_sec_tags));
	setup_alpn(multi_client_sock[idx], multi_alpn_list, ARRAY_SIZE(multi_alpn_list));

	multi_client_stream[idx] = quic_stream_open(multi_client_sock[idx], QUIC_STREAM_CLIENT,
						    QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(multi_client_stream[idx] >= 0,
		     "Failed to open stream on connection %d (%d)",
		     idx, multi_client_stream[idx]);

	multi_client_echo(multi_client_stream[idx], 0xa0 + idx);
}

static void multi_close_fd(int *fd)
{
	if (*fd >= 0) {
		(void)zsock_close(*fd);
		*fd = -1;
	}
}

/* Stop the server thread and close every socket that is still open. This
 * does not assert, so that it can also run after a test has failed.
 */
static void multi_server_cleanup(void)
{
	if (!multi_server_active) {
		return;
	}

	if (multi_server_thread_started) {
		multi_srv.done = true;
		(void)k_thread_join(&multi_server_thread_data, K_MSEC(500));
		multi_server_thread_started = false;
	}

	for (int i = 0; i < MULTI_CONN_COUNT; i++) {
		multi_close_fd(&multi_client_stream[i]);
		multi_close_fd(&multi_srv.stream[i]);
		multi_close_fd(&multi_srv.conn[i]);
		multi_close_fd(&multi_client_sock[i]);
	}

	multi_close_fd(&multi_srv.sock);

	multi_server_active = false;
}

static void multi_server_stop(int expected_conn_count)
{
	int ret;

	multi_srv.done = true;
	ret = k_thread_join(&multi_server_thread_data, K_MSEC(500));
	multi_server_thread_started = false;
	zassert_ok(ret, "Cannot join thread (%d)", ret);
	zassert_ok(multi_srv.error, "Server thread reported error (%d)", multi_srv.error);
	zassert_equal(multi_srv.conn_count, expected_conn_count,
		      "Server accepted %d connections", multi_srv.conn_count);

	for (int i = 0; i < expected_conn_count; i++) {
		ret = quic_stream_close(multi_client_stream[i]);
		multi_client_stream[i] = -1;
		zassert_ok(ret, "Failed to close client stream %d (%d)", i, ret);

		ret = quic_stream_close(multi_srv.stream[i]);
		multi_srv.stream[i] = -1;
		zassert_ok(ret, "Failed to close server stream %d (%d)", i, ret);

		ret = quic_connection_close(multi_srv.conn[i]);
		multi_srv.conn[i] = -1;
		zassert_ok(ret, "Failed to close server connection %d (%d)", i, ret);

		ret = quic_connection_close(multi_client_sock[i]);
		multi_client_sock[i] = -1;
		zassert_ok(ret, "Failed to close client connection %d (%d)", i, ret);
	}

	ret = quic_connection_close(multi_srv.sock);
	multi_srv.sock = -1;
	zassert_ok(ret, "Failed to close server socket (%d)", ret);

	multi_server_active = false;
}

ZTEST(net_socket_quic, test_316_quic_ipv4_concurrent_connections)
{
	multi_server_start();

	/* Open the connections one after the other and keep them all open,
	 * so every handshake but the first runs next to a live connection.
	 */
	for (int i = 0; i < MULTI_CONN_COUNT; i++) {
		int64_t start = k_uptime_get();
		int64_t took;

		multi_client_connect(i);

		took = k_uptime_delta(&start);
		if (IS_ENABLED(CONFIG_ARCH_POSIX)) {
			zassert_true(took < MULTI_HANDSHAKE_MAX_MS,
				     "Connection %d took %lld ms to become usable", i, took);
		}
	}

	/* Every connection is still usable after the later ones were set up */
	for (int i = 0; i < MULTI_CONN_COUNT; i++) {
		multi_client_echo(multi_client_stream[i], 0xb0 + i);
	}

	multi_server_stop(MULTI_CONN_COUNT);
}

/* The longest idle timeout this test is willing to sit through */
#define IDLE_TEST_MAX_TIMEOUT_MS 2000

ZTEST(net_socket_quic, test_317_quic_ipv4_traffic_keeps_connection_alive)
{
	int64_t end;

	if (CONFIG_QUIC_MAX_IDLE_TIMEOUT == 0 ||
	    CONFIG_QUIC_MAX_IDLE_TIMEOUT > IDLE_TEST_MAX_TIMEOUT_MS) {
		ztest_test_skip();
	}

	multi_server_start();

	/* Use more than one connection: the server side endpoints share one
	 * UDP socket, and each of them must track its own traffic.
	 */
	for (int i = 0; i < MULTI_CONN_COUNT; i++) {
		multi_client_connect(i);
	}

	/* Keep both directions busy for well over the idle timeout. Neither
	 * end may consider a connection idle.
	 */
	end = k_uptime_get() + 2 * CONFIG_QUIC_MAX_IDLE_TIMEOUT;

	while (k_uptime_get() < end) {
		k_msleep(CONFIG_QUIC_MAX_IDLE_TIMEOUT / 5);

		for (int i = 0; i < MULTI_CONN_COUNT; i++) {
			multi_client_echo(multi_client_stream[i], 0xc0 + i);
		}
	}

	multi_server_stop(MULTI_CONN_COUNT);
}

ZTEST(net_socket_quic, test_320_quic_initial_too_short)
{
	/* Make sure that if we receive an Initial packet that is too short to contain the
	 * full header, we drop the packet.
	 */
	struct quic_context *server_ctx;
	struct net_stats_quic_global stats_before;
	struct net_stats_quic_global stats_after;
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	int server_sock, client_sock;
	int ret;
	const char *server;
	const char *client;

#define LOCAL_ADDR_IPV4_STR2 "127.0.0.1:54322"
#define REMOTE_ADDR_IPV4_STR2 "127.0.0.1:19992"
	server = REMOTE_ADDR_IPV4_STR;
	client = LOCAL_ADDR_IPV4_STR;

	ret = net_ipaddr_parse(server, strlen(server),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address %s (%d)",
		     server, ret);

	prepare_quic_socket(&server_sock,
			    NULL,
			    (const struct net_sockaddr *)&server_addr);
	zassert_true(server_sock >= 0, "Could not create server socket (%d)",
		     -errno);

	ret = net_ipaddr_parse(client, strlen(client),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s (%d)",
		     client, ret);

	client_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(client_sock >= 0, "Could not create client socket (%d)",
		     -errno);

	ret = zsock_bind(client_sock, (const struct net_sockaddr *)&client_addr,
			 sizeof(client_addr));
	zassert_ok(ret, "Could not bind client socket (%d)", client_sock);

	server_ctx = quic_get_context(server_sock);
	zassert_not_null(server_ctx, "Could not get server QUIC context");
	assert_quic_stats_zero(&server_ctx->stats, "listener");
	copy_quic_global_stats(&stats_before);

	/* Send the short Initial packet to the server socket */
	ret = zsock_sendto(client_sock, too_short_initial_msg,
			    sizeof(too_short_initial_msg), 0,
			    (const struct net_sockaddr *)&server_addr,
			    sizeof(server_addr));
	zassert_equal(ret, sizeof(too_short_initial_msg),
		      "Failed to send full Initial packet (%d)", -errno);

	/* Let the socket service to forward the packet to the QUIC server */
	for (int i = 0; i < 10 && server_ctx->stats.drop_rx == 0; i++) {
		k_msleep(10);
	}

	zassert_equal(server_ctx->stats.invalid_packet_len, 1,
		      "Expected one invalid_packet_len update, got %u",
		      server_ctx->stats.invalid_packet_len);
	zassert_equal(server_ctx->stats.drop_rx, 1,
		      "Expected one drop_rx update, got %u",
		      server_ctx->stats.drop_rx);
	zassert_equal(server_ctx->stats.handshake_init_rx, 0,
		      "Too-short Initial must not be counted as valid handshake RX");
	zassert_equal(server_ctx->stats.valid_rx, 0,
		      "Too-short Initial must not be counted as valid RX");
	zassert_equal(server_ctx->stats.valid_tx, 0,
		      "Server must not send application packets for malformed Initial");
	copy_quic_global_stats(&stats_after);
	zassert_equal(stats_after.packets_rx - stats_before.packets_rx, 1U,
		      "Malformed Initial must still count as one received packet");

	ret = zsock_close(client_sock);
	zassert_ok(ret, "Cannot close client socket %d (%d)", client_sock, -errno);

	ret = quic_connection_close(server_sock);
	zassert_ok(ret, "Cannot close server socket %d (%d)", server_sock, -errno);
}

/* Long header packets of a valid version for a connection nobody knows.
 * Both are far below the 1200 bytes an Initial datagram needs and carry
 * no address validation token.
 */
#define UNKNOWN_CONN_LONG_HEADER(first_byte)				\
	{								\
		first_byte,                   /* Long header, type */	\
		0x00, 0x00, 0x00, 0x01,       /* QUIC version 1 */	\
		0x08, 0xa1, 0xa2, 0xa3, 0xa4, /* DCID len=8, DCID */	\
		0xa5, 0xa6, 0xa7, 0xa8,					\
		0x08, 0xb1, 0xb2, 0xb3, 0xb4, /* SCID len=8, SCID */	\
		0xb5, 0xb6, 0xb7, 0xb8,					\
		0x18,                         /* Length = 24 */		\
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,		\
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,		\
		0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,		\
	}

static const uint8_t unknown_conn_handshake_msg[] = UNKNOWN_CONN_LONG_HEADER(0xe0);
static const uint8_t unknown_conn_0rtt_msg[] = UNKNOWN_CONN_LONG_HEADER(0xd0);

ZTEST(net_socket_quic, test_325_quic_only_initial_starts_a_connection)
{
	static const struct {
		const uint8_t *msg;
		size_t len;
		const char *name;
	} packets[] = {
		{ unknown_conn_handshake_msg, sizeof(unknown_conn_handshake_msg), "Handshake" },
		{ unknown_conn_0rtt_msg, sizeof(unknown_conn_0rtt_msg), "0-RTT" },
	};
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	struct quic_context *server_ctx;
	int server_sock;
	int client_sock;
	int ret;

	ret = net_ipaddr_parse("127.0.0.1:54360", strlen("127.0.0.1:54360"),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address");

	ret = net_ipaddr_parse("127.0.0.1:19960", strlen("127.0.0.1:19960"),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address");

	prepare_quic_socket(&server_sock, NULL, (const struct net_sockaddr *)&server_addr);

	client_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(client_sock >= 0, "Could not create client socket (%d)", -errno);

	ret = zsock_bind(client_sock, (const struct net_sockaddr *)&client_addr,
			 sizeof(client_addr));
	zassert_ok(ret, "Could not bind client socket (%d)", -errno);

	server_ctx = quic_get_context(server_sock);
	zassert_not_null(server_ctx, "Could not get server QUIC context");
	assert_quic_stats_zero(&server_ctx->stats, "listener");

	ARRAY_FOR_EACH(packets, i) {
		uint32_t expected = i + 1;

		ret = zsock_sendto(client_sock, packets[i].msg, packets[i].len, 0,
				   (const struct net_sockaddr *)&server_addr,
				   sizeof(server_addr));
		zassert_equal(ret, packets[i].len, "Failed to send the %s packet (%d)",
			      packets[i].name, -errno);

		/* Let the socket service forward the packet to the QUIC server */
		for (int j = 0; j < 10 && server_ctx->stats.drop_rx < expected; j++) {
			k_msleep(10);
		}

		/* The listener itself turns the packet away. Nothing is set up
		 * for a connection that did not start with an Initial packet.
		 */
		zassert_equal(server_ctx->stats.peer_not_found, expected,
			      "%s packet for an unknown connection was not turned away (%u)",
			      packets[i].name, server_ctx->stats.peer_not_found);
		zassert_equal(server_ctx->stats.drop_rx, expected,
			      "%s packet for an unknown connection was not dropped (%u)",
			      packets[i].name, server_ctx->stats.drop_rx);
	}

	zassert_equal(server_ctx->stats.handshake_init_rx, 0,
		      "No handshake may be counted as started");

	ret = zsock_close(client_sock);
	zassert_ok(ret, "Cannot close client socket %d (%d)", client_sock, -errno);

	ret = quic_connection_close(server_sock);
	zassert_ok(ret, "Cannot close server socket %d (%d)", server_sock, -errno);
}

ZTEST(net_socket_quic, test_330_quic_initial_dcid_too_short)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct net_sockaddr_in src_addr = { 0 };
	/* Initial long header with a deliberately too-short 7-byte DCID. */
	uint8_t packet[] = {
		0xc0,                         /* Long header, Initial packet */
		0x00, 0x00, 0x00, 0x01,       /* Version 1 */
		0x07, 0x83, 0x94, 0xc8, 0xf0, /* DCID len=7, DCID bytes */
		0x3e, 0x51, 0x57,
		0x08, 0x10, 0x11, 0x12, 0x13, /* SCID len=8, SCID bytes */
		0x14, 0x15, 0x16, 0x17,
		0x00,                         /* Token length = 0 */
		0x01,                         /* Payload length = 1 (PN only) */
		0x00,                         /* Packet number = 0 */
	};
	struct quic_long_header_info info;
	int ret;

	src_addr.sin_family = NET_AF_INET;
	src_addr.sin_port = net_htons(4242);
	net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &src_addr.sin_addr);

	ep->local_addr.ss_family = NET_AF_INET;

	ret = quic_parse_long_header(&info, packet, sizeof(packet));
	zassert_ok(ret, "Long header parse failed (%d)", ret);

	ret = process_long_header(ep, (struct net_sockaddr *)&src_addr,
				  sizeof(src_addr), &info, 1200);
	zassert_equal(ret, -EINVAL, "Expected too-short DCID to be rejected (%d)", ret);
}

ZTEST(net_socket_quic, test_335_quic_vn_ignores_initial_dcid_check)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_long_header_info info;
	struct net_sockaddr_in src_addr = { 0 };
	/*
	 * Initial-shaped long header with Version Negotiation version 0. The
	 * parser still needs the Initial fields below so version handling runs
	 * before the too-short DCID check.
	 */
	uint8_t packet[] = {
		0xc0,                         /* Long header, Initial packet */
		0x00, 0x00, 0x00, 0x00,       /* Version Negotiation version */
		0x07, 0x83, 0x94, 0xc8, 0xf0, /* DCID len=7, DCID bytes */
		0x3e, 0x51, 0x57,
		0x08, 0x10, 0x11, 0x12, 0x13, /* SCID len=8, SCID bytes */
		0x14, 0x15, 0x16, 0x17,
		0x00,                         /* Token length = 0 */
		0x01,                         /* Payload length = 1 (PN only) */
		0x00,                         /* Packet number = 0 */
	};
	int ret;

	src_addr.sin_family = NET_AF_INET;
	src_addr.sin_port = net_htons(4242);
	net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &src_addr.sin_addr);

	ep->local_addr.ss_family = NET_AF_INET;

	ret = quic_parse_long_header(&info, packet, sizeof(packet));
	zassert_ok(ret, "Long header parse failed (%d)", ret);

	ret = process_long_header(ep, (struct net_sockaddr *)&src_addr,
				  sizeof(src_addr), &info, 1200);
	zassert_equal(ret, 1,
		      "Expected Version Negotiation packet to be ignored (%d)", ret);
}

ZTEST(net_socket_quic, test_336_quic_unsupported_version_before_initial_validation)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_long_header_info info;
	struct net_sockaddr_in src_addr = { 0 };
	/*
	 * Initial-shaped long header with an unsupported version. The remaining
	 * bytes mirror the minimal Initial layout the parser expects.
	 */
	uint8_t packet[] = {
		0xc0,                         /* Long header, Initial packet */
		0x00, 0x00, 0x00, 0x02,       /* Unsupported QUIC version */
		0x07, 0x83, 0x94, 0xc8, 0xf0, /* DCID len=7, DCID bytes */
		0x3e, 0x51, 0x57,
		0x08, 0x10, 0x11, 0x12, 0x13, /* SCID len=8, SCID bytes */
		0x14, 0x15, 0x16, 0x17,
		0x00,                         /* Token length = 0 */
		0x01,                         /* Payload length = 1 (PN only) */
		0x00,                         /* Packet number = 0 */
	};
	int ret;

	src_addr.sin_family = NET_AF_INET;
	src_addr.sin_port = net_htons(4242);
	net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &src_addr.sin_addr);

	ep->local_addr.ss_family = NET_AF_INET;

	ret = quic_parse_long_header(&info, packet, sizeof(packet));
	zassert_ok(ret, "Long header parse failed (%d)", ret);

	ret = process_long_header(ep, (struct net_sockaddr *)&src_addr,
				  sizeof(src_addr), &info, 1200);
	zassert_equal(ret, 1,
		      "Expected unsupported version path before Initial validation (%d)",
		      ret);
}

ZTEST(net_socket_quic, test_338_long_header_truncated_at_scid_len)
{
	/* DCID consumes the last byte of the datagram, so the SCID length
	 * byte that follows lies exactly one past the end of the buffer.
	 */
	uint8_t packet[] = {
		0xc0,                         /* Long header, Initial packet */
		0x00, 0x00, 0x00, 0x01,       /* Version 1 */
		0x01, 0xaa,                   /* DCID len=1, DCID byte */
	};
	struct quic_long_header_info info;
	int ret;

	ret = quic_parse_long_header(&info, packet, sizeof(packet));
	zassert_not_equal(ret, 0,
			  "Header truncated at the SCID length byte must be rejected");
}

ZTEST(net_socket_quic, test_337_long_header_every_truncation_is_safe)
{
	/* A well-formed Initial packet. Parsing any prefix of it must either
	 * fail, or report a total length that stays inside the buffer it was
	 * given. Anything else means the parser walked off the end.
	 */
	uint8_t packet[] = {
		0xc0,                         /* Long header, Initial packet */
		0x00, 0x00, 0x00, 0x01,       /* Version 1 */
		0x08, 0x83, 0x94, 0xc8, 0xf0, /* DCID len=8, DCID bytes */
		0x3e, 0x51, 0x57, 0x08,
		0x08, 0x10, 0x11, 0x12, 0x13, /* SCID len=8, SCID bytes */
		0x14, 0x15, 0x16, 0x17,
		0x00,                         /* Token length = 0 */
		0x01,                         /* Payload length = 1 (PN only) */
		0x00,                         /* Packet number = 0 */
	};
	struct quic_long_header_info info;
	int ret;

	ret = quic_parse_long_header(&info, packet, sizeof(packet));
	zassert_ok(ret, "Reference packet must parse (%d)", ret);

	for (size_t prefix = 0; prefix < sizeof(packet); prefix++) {
		memset(&info, 0, sizeof(info));

		ret = quic_parse_long_header(&info, packet, prefix);
		if (ret != 0) {
			continue;
		}

		zassert_true(info.total_len <= prefix,
			     "Prefix of %zu bytes accepted with total_len %zu",
			     prefix, info.total_len);
	}
}

ZTEST(net_socket_quic, test_340_quic_check_retransmissions)
{
	static uint8_t tx_buf[sizeof(LOREM_IPSUM_LONG)];
	static uint8_t rx_buf[sizeof(LOREM_IPSUM_LONG)];
	int ret;

	ret = loopback_set_packet_drop_ratio(0.1); /* drop every 10th packet */
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	memcpy(tx_buf, LOREM_IPSUM_LONG, sizeof(LOREM_IPSUM_LONG));

	quic_server_and_client(LOCAL_ADDR_IPV4_STR, REMOTE_ADDR_IPV4_STR,
			       tx_buf, sizeof(tx_buf), rx_buf, sizeof(rx_buf),
			       MAX_BUF_SIZE);
}

static void server_uni_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct config *data = (struct config *)p1;
	int server_sock = data->sock;
	int connected_sock;
	struct net_sockaddr_storage client_addr;
	net_socklen_t client_addr_len = sizeof(client_addr);
	static uint8_t buf[MAX_BUF_SIZE];
	ssize_t len = 0;
	int stream_recv_sock, stream_send_sock = -1, ret;

	k_sem_give(&data->sem);

	struct zsock_pollfd pfd = {
		.fd = server_sock,
		.events = ZSOCK_POLLIN,
	};

	/* First accept the incoming client connection */
	ret = wait_for_pollin(data, &pfd);
	if (ret == -ECANCELED) {
		return;
	}
	if (ret < 0) {
		data->error = ret;
		LOG_DBG("Poll error while waiting for client connection");
		return;
	}

	connected_sock = zsock_accept(server_sock,
				      (struct net_sockaddr *)&client_addr,
				      &client_addr_len);
	if (connected_sock < 0) {
		data->error = errno;
		LOG_DBG("Connection accept failed (%d)", -data->error);
		goto out;
	}

	data->connected_sock = connected_sock;

	/* Wait that the client creates a stream */
	pfd.fd = connected_sock;
	pfd.events = ZSOCK_POLLIN;
	pfd.revents = 0;

	ret = wait_for_pollin(data, &pfd);
	if (ret == -ECANCELED) {
		goto out;
	}
	if (ret < 0) {
		data->error = ret;
		LOG_DBG("Poll error while waiting for client stream");
		goto out;
	}

	/* Then accept the incoming client stream */
	stream_recv_sock = zsock_accept(connected_sock,
					(struct net_sockaddr *)&client_addr,
					&client_addr_len);
	if (stream_recv_sock < 0) {
		data->error = errno;
		LOG_DBG("Stream accept failed (%d)", -data->error);
		goto out;
	}

	data->stream_recv_sock = stream_recv_sock;

	/* Now open a server unidirectional stream on the same connection
	 * by using the accepted stream socket to derive the endpoint
	 */
	stream_send_sock = quic_stream_open(connected_sock, QUIC_STREAM_SERVER,
					    QUIC_STREAM_UNIDIRECTIONAL, 0);
	if (stream_send_sock < 0) {
		LOG_ERR("Failed to open server stream send sock (%d)",
			stream_send_sock);
		data->error = stream_send_sock;
		goto out;
	}

	while (true) {
		len = zsock_recv(stream_recv_sock, buf, sizeof(buf), 0);
		if (len == 0) {
			/* FIN received — client closed its send side cleanly */
			break;
		}

		if (len < 0) {
			data->error = -errno;
			LOG_DBG("Stream recv failed (%d)", data->error);
			break;
		}

		ret = quic_test_send_all(stream_send_sock, buf, len);
		if (ret < 0) {
			data->error = ret;
			LOG_DBG("Stream send failed (%d)", data->error);
			goto out;
		}

		k_msleep(10);

		if (data->test_done) {
			break;
		}
	}

out:
	if (stream_send_sock >= 0) {
		ret = zsock_close(stream_send_sock);
		if (ret < 0) {
			ret = -errno;
			LOG_ERR("Failed to close server stream send sock (%d)", ret);
			if (data->error == 0) {
				data->error = ret;
			}
		}
	}
}

static void quic_server_and_client_uni(const char *server, const char *client,
				       char *tx_buf, size_t tx_buf_len,
				       char *rx_buf, size_t rx_buf_len,
				       size_t batch_size)
{
	/* Implement a test that sets up a QUIC server and client
	 * using the socket API, performs a handshake, and exchanges
	 * some data via unidirectional streams. This would be an
	 * end-to-end test of the QUIC implementation.
	 */
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	struct net_sockaddr_storage peer_addr;
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
	};
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	static const char * const alpn_list[] = {
		"test-quic",
		NULL
	};

	int server_sock, client_sock, server_connected_sock;
	int client_stream_send_sock, client_stream_recv_sock;
	int server_stream_recv_sock;
	net_socklen_t peer_addr_len = sizeof(peer_addr);
	k_tid_t tid;
	int counter = 5;
	int ret;

	static K_THREAD_STACK_DEFINE(server_thread_stack, STACK_SIZE);
	static struct k_thread server_thread_data;

	static struct config data;

	ret = k_sem_init(&data.sem, 0, 1);
	zassert_ok(ret, "Failed to initialize semaphore (%d)", ret);

	ret = net_ipaddr_parse(server, strlen(server),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address %s (%d)",
		     server, ret);

	ret = net_ipaddr_parse(client, strlen(client),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s (%d)",
		     client, ret);

	prepare_quic_socket(&server_sock,
			    NULL,
			    (const struct net_sockaddr *)&server_addr);
	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	zassert_true(server_sock >= 0, "Failed to create server socket");
	zassert_true(client_sock >= 0, "Failed to create client socket");

	setup_quic_certs(server_sock, server_sec_tags, ARRAY_SIZE(server_sec_tags));
	setup_alpn(server_sock, alpn_list, ARRAY_SIZE(alpn_list));

	data.sock = server_sock;
	data.counter = counter * ((tx_buf_len + batch_size - 1) / batch_size);
	data.error = 0;
	data.stream_recv_sock = -1;
	data.connected_sock = -1;
	data.accept_delay_ms = 0;
	data.test_done = false;

	/* Start listening on the server socket in a separate thread */
	tid = k_thread_create(&server_thread_data, server_thread_stack,
			      K_THREAD_STACK_SIZEOF(server_thread_stack),
			      server_uni_thread, &data, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		char name[MAX_NAME_LEN];

		snprintk(name, sizeof(name), "quic%d_uni[%d]",
			 server_addr.ss_family == NET_AF_INET6 ? 6 : 4,
			 server_sock);
		k_thread_name_set(&server_thread_data, name);
	}

	k_thread_start(tid);

	ret = k_sem_take(&data.sem, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);

	setup_quic_certs(client_sock, client_sec_tags, ARRAY_SIZE(client_sec_tags));
	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	/* Create a stream on the client and send some data to server */
	client_stream_send_sock = quic_stream_open(client_sock, QUIC_STREAM_CLIENT,
						   QUIC_STREAM_UNIDIRECTIONAL, 0);
	zassert_true(client_stream_send_sock >= 0, "Failed to open client stream send sock");

	/* Client recv socket will be set once we accept the server's response stream */
	client_stream_recv_sock = -1;

	for (int i = 0; i < counter; i++) {
		int sent = tx_buf_len;
		int idx = 0;

		do {
			int to_send = MIN((int)batch_size, sent);
			int actually_sent;
			int recvd;

			/* Send data on client's unidirectional stream */
			while (true) {
				ret = zsock_send(client_stream_send_sock, tx_buf + idx, to_send, 0);
				if (ret > 0) {
					break;
				}
				if (errno == EAGAIN || errno == EWOULDBLOCK) {
					struct zsock_pollfd pfd = {
						.fd = client_sock,
						.events = ZSOCK_POLLIN,
					};
					int poll_ret;

					poll_ret = zsock_poll(&pfd, 1, POLL_TIMEOUT_MS);
					zassert_true(poll_ret >= 0, "poll failed (%d)", -errno);

					/* Try to accept server's response stream if not yet */
					if (client_stream_recv_sock < 0) {
						client_stream_recv_sock = zsock_accept(client_sock,
							(struct net_sockaddr *)&peer_addr,
							&peer_addr_len);
					}
					continue;
				}

				zassert_true(false, "Failed to send data on client stream %d (%d)",
					     client_stream_send_sock, -errno);
			}

			actually_sent = ret;

			/* Now try to accept server's response stream if not yet done */
			if (client_stream_recv_sock < 0) {
				client_stream_recv_sock = zsock_accept(client_sock,
					(struct net_sockaddr *)&peer_addr,
					&peer_addr_len);
				zassert_true(client_stream_recv_sock >= 0,
					     "Failed to accept client stream recv sock");
			}

			/* Receive echoed data from server's unidirectional stream */
			recvd = 0;
			while (recvd < actually_sent) {
				ret = zsock_recv(client_stream_recv_sock, rx_buf + idx + recvd,
						 actually_sent - recvd, 0);
				if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
					struct zsock_pollfd pfd = {
						.fd = client_stream_recv_sock,
						.events = ZSOCK_POLLIN,
					};

					ret = zsock_poll(&pfd, 1, POLL_TIMEOUT_MS);
					zassert_true(ret >= 0, "poll failed (%d)", -errno);
					continue;
				}
				zassert_true(ret > 0,
					     "Failed to recv data on client stream %d (%d)",
					     client_stream_recv_sock, -errno);
				recvd += ret;
			}

			zassert_mem_equal(rx_buf + idx, tx_buf + idx, actually_sent,
					  "Data mismatch on client stream %d",
					  client_stream_recv_sock);

			idx  += actually_sent;
			sent -= actually_sent;

			k_msleep(10);
		} while (sent > 0);

		zassert_mem_equal(rx_buf, tx_buf, MIN(tx_buf_len, rx_buf_len),
				  "Received data does not match sent data on "
				  "client stream %d",
				  client_stream_recv_sock);
	}

	data.test_done = true;

	memset(rx_buf, 0, rx_buf_len);
	memset(tx_buf, 0, tx_buf_len);

	/* We could also use zsock_close() here to close the stream and
	 * the connection.
	 */
	ret = quic_stream_close(client_stream_recv_sock);
	zassert_equal(ret, 0, "Failed to close client recv stream %d (%d)",
		      client_stream_recv_sock, ret);

	ret = quic_stream_close(client_stream_send_sock);
	zassert_equal(ret, 0, "Failed to close client send stream %d (%d)",
		      client_stream_send_sock, ret);

	ret = k_thread_join(tid, K_MSEC(5000));
	zassert_equal(ret, 0, "Cannot join thread (%d)", ret);

	server_stream_recv_sock = data.stream_recv_sock;
	server_connected_sock = data.connected_sock;

	zassert_equal(data.error, 0, "Server thread reported error (%d)", data.error);

	ret = quic_stream_close(server_stream_recv_sock);
	zassert_equal(ret, 0, "Failed to close server stream %d (%d)",
		      server_stream_recv_sock, ret);

	ret = quic_connection_close(server_connected_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close client connection (%d)", ret);

	ret = quic_connection_close(server_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);
}

static void quic_stream_type_roundtrip_uni(const char *server, const char *client)
{
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	struct net_sockaddr_storage peer_addr;
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
	};
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	static const char * const alpn_list[] = {
		"test-quic",
		NULL
	};
	static K_THREAD_STACK_DEFINE(server_thread_stack, STACK_SIZE);
	static struct k_thread server_thread_data;
	static struct config data;
	net_socklen_t peer_addr_len = sizeof(peer_addr);
	k_tid_t tid;
	uint8_t tx_byte = 0x5a;
	uint8_t rx_byte = 0;
	int server_sock, client_sock, server_connected_sock;
	int client_stream_send_sock, client_stream_recv_sock = -1;
	int server_stream_recv_sock;
	int ret;

	ret = k_sem_init(&data.sem, 0, 1);
	zassert_ok(ret, "Failed to initialize semaphore (%d)", ret);

	ret = net_ipaddr_parse(server, strlen(server),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address %s (%d)",
		     server, ret);

	ret = net_ipaddr_parse(client, strlen(client),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s (%d)",
		     client, ret);

	prepare_quic_socket(&server_sock,
			    NULL,
			    (const struct net_sockaddr *)&server_addr);
	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	setup_quic_certs(server_sock, server_sec_tags, ARRAY_SIZE(server_sec_tags));
	setup_alpn(server_sock, alpn_list, ARRAY_SIZE(alpn_list));

	data.sock = server_sock;
	data.error = 0;
	data.stream_recv_sock = -1;
	data.connected_sock = -1;
	data.accept_delay_ms = 0;
	data.test_done = false;

	tid = k_thread_create(&server_thread_data, server_thread_stack,
			      K_THREAD_STACK_SIZEOF(server_thread_stack),
			      server_uni_thread, &data, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	k_thread_start(tid);

	ret = k_sem_take(&data.sem, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);

	setup_quic_certs(client_sock, client_sec_tags, ARRAY_SIZE(client_sec_tags));
	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	client_stream_send_sock = quic_stream_open(client_sock, QUIC_STREAM_CLIENT,
						   QUIC_STREAM_UNIDIRECTIONAL, 0);
	zassert_true(client_stream_send_sock >= 0,
		     "Failed to open client send stream (%d)", client_stream_send_sock);

	assert_stream_type_and_id(client_stream_send_sock,
				  QUIC_STREAM_CLIENT | QUIC_STREAM_UNIDIRECTIONAL);
	zassert_true(quic_is_connection_socket(client_sock),
		     "Client connection socket %d must be recognized", client_sock);

	ret = zsock_send(client_stream_send_sock, &tx_byte, sizeof(tx_byte), 0);
	zassert_equal(ret, sizeof(tx_byte), "Failed to send probe byte (%d)", -errno);

	for (int attempt = 0; attempt < 20 && data.stream_recv_sock < 0; attempt++) {
		k_msleep(10);
	}

	server_stream_recv_sock = data.stream_recv_sock;
	zassert_true(server_stream_recv_sock >= 0, "Server did not accept client stream");
	assert_stream_type_and_id(server_stream_recv_sock,
				  QUIC_STREAM_CLIENT | QUIC_STREAM_UNIDIRECTIONAL);

	for (int attempt = 0; attempt < 20 && client_stream_recv_sock < 0; attempt++) {
		struct zsock_pollfd pfd = {
			.fd = client_sock,
			.events = ZSOCK_POLLIN,
		};

		ret = zsock_poll(&pfd, 1, POLL_TIMEOUT_MS);
		zassert_true(ret >= 0, "poll failed (%d)", -errno);

		if (pfd.revents & ZSOCK_POLLIN) {
			client_stream_recv_sock = zsock_accept(client_sock,
							(struct net_sockaddr *)&peer_addr,
							&peer_addr_len);
		}
	}

	zassert_true(client_stream_recv_sock >= 0, "Client did not accept server stream");
	assert_stream_type_and_id(client_stream_recv_sock,
				  QUIC_STREAM_SERVER | QUIC_STREAM_UNIDIRECTIONAL);

	ret = zsock_recv(client_stream_recv_sock, &rx_byte, sizeof(rx_byte), 0);
	zassert_equal(ret, sizeof(rx_byte), "Failed to receive echoed byte (%d)", -errno);
	zassert_equal(rx_byte, tx_byte, "Echoed byte mismatch");

	data.test_done = true;

	ret = quic_stream_close(client_stream_send_sock);
	zassert_equal(ret, 0, "Failed to close client send stream (%d)", ret);

	ret = k_thread_join(tid, K_MSEC(5000));
	zassert_equal(ret, 0, "Cannot join thread (%d)", ret);

	server_connected_sock = data.connected_sock;
	zassert_true(server_connected_sock >= 0, "Invalid server connected socket (%d)",
		     server_connected_sock);
	zassert_equal(data.error, 0, "Server thread reported error (%d)", data.error);

	ret = quic_stream_close(client_stream_recv_sock);
	zassert_equal(ret, 0, "Failed to close client recv stream (%d)", ret);

	ret = quic_stream_close(server_stream_recv_sock);
	zassert_equal(ret, 0, "Failed to close server recv stream (%d)", ret);

	ret = quic_connection_close(server_connected_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close client connection (%d)", ret);

	ret = quic_connection_close(server_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);
}

ZTEST(net_socket_quic, test_350_quic_unidirectional_streams)
{
	static uint8_t tx_buf[sizeof(LOREM_IPSUM_LONG)];
	static uint8_t rx_buf[sizeof(LOREM_IPSUM_LONG)];
	int ret;

	/* Disable packet drop for this test. We focus is on unidirectional stream
	 * functionality, not retransmission handling under packet loss.
	 */
	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	memcpy(tx_buf, LOREM_IPSUM_LONG, sizeof(LOREM_IPSUM_LONG));

	quic_server_and_client_uni(LOCAL_ADDR_IPV4_STR, REMOTE_ADDR_IPV4_STR,
				   tx_buf, sizeof(tx_buf), rx_buf, sizeof(rx_buf),
				   MAX_BUF_SIZE);
}

ZTEST(net_socket_quic, test_360_quic_stream_type_bits_end_to_end)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	quic_stream_type_roundtrip_uni(LOCAL_ADDR_IPV4_STR, REMOTE_ADDR_IPV4_STR);
}

ZTEST(net_socket_quic, test_370_client_cert_request_option)
{
	int sock;
	int ret;
	int mode;

	/* Create a server socket */
	ret = quic_connection_open(NULL,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	sock = ret;

	/* Test setting client cert request to disabled (0) */
	mode = MBEDTLS_SSL_VERIFY_NONE;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY,
			       &mode, sizeof(mode));
	zassert_equal(ret, 0, "Failed to set client cert request disabled (%d)", -errno);

	/* Test setting client cert request to optional (1) */
	mode = MBEDTLS_SSL_VERIFY_OPTIONAL;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY,
			       &mode, sizeof(mode));
	zassert_equal(ret, 0, "Failed to set client cert request optional (%d)", -errno);

	/* Test setting client cert request to required (2) */
	mode = MBEDTLS_SSL_VERIFY_REQUIRED;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY,
			       &mode, sizeof(mode));
	zassert_equal(ret, 0, "Failed to set client cert request required (%d)", -errno);

	/* Test with invalid optlen */
	mode = 1;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY,
			       &mode, sizeof(char));  /* Wrong size */
	zassert_equal(ret, -1, "Should fail with invalid optlen");
	zassert_equal(errno, EINVAL, "Expected EINVAL, got %d", errno);

	ret = quic_connection_close(sock);
	zassert_equal(ret, 0, "Failed to close connection (%d)", ret);
}

ZTEST(net_socket_quic, test_380_cert_chain_add_option)
{
	int sock;
	int ret;
	sec_tag_t tag = CA_CERTIFICATE_TAG;

	/* Create a server socket */
	ret = quic_connection_open(NULL,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	sock = ret;

	/* Add CA certificate as intermediate cert via sec_tag */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_ADD,
			       &tag, sizeof(tag));
	zassert_equal(ret, 0, "Failed to add intermediate cert (%d)", -errno);

	/* Add same tag again (should succeed, adds to chain) */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_ADD,
			       &tag, sizeof(tag));
	zassert_equal(ret, 0, "Failed to add second intermediate cert (%d)", -errno);

	/* Test with NULL (should fail) */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_ADD,
			       NULL, 0);
	zassert_equal(ret, -1, "Should fail with NULL");

	/* Test with wrong optlen (should fail) */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_ADD,
			       &tag, 1);
	zassert_equal(ret, -1, "Should fail with wrong optlen");

	ret = quic_connection_close(sock);
	zassert_equal(ret, 0, "Failed to close connection (%d)", ret);
}

ZTEST(net_socket_quic, test_390_cert_chain_del_option)
{
	int sock;
	int ret;
	sec_tag_t tag = CA_CERTIFICATE_TAG;

	/* Create a server socket */
	ret = quic_connection_open(NULL,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	sock = ret;

	/* Add CA certificate as intermediate cert via sec_tag */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_ADD,
			       &tag, sizeof(tag));
	zassert_equal(ret, 0, "Failed to add intermediate cert (%d)", -errno);

	/* Delete the tag (should succeed, deletes the chain) */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_DEL,
			       &tag, sizeof(tag));
	zassert_equal(ret, 0, "Failed to delete intermediate cert (%d)", -errno);

	/* Delete same tag again (should fail) */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_DEL,
			       &tag, sizeof(tag));
	zassert_true(ret == -1 && errno == ENOENT,
		     "Succeed to remove intermediate cert (%d)", -errno);

	/* Add again */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_ADD,
			       &tag, sizeof(tag));
	zassert_equal(ret, 0, "Failed to add intermediate cert (%d)", -errno);

	/* Test with NULL (should remove all) */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_DEL,
			       NULL, 0);
	zassert_equal(ret, 0, "Failed with NULL");

	/* Delete same tag again (should fail) */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_DEL,
			       &tag, sizeof(tag));
	zassert_true(ret == -1 && errno == ENOENT,
		     "Succeed to remove intermediate cert (%d)", -errno);

	/* Test with wrong optlen (should fail) */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_DEL,
			       NULL, sizeof(tag));
	zassert_true(ret == -1 && errno == EINVAL, "Should fail with wrong optlen");

	/* If length is 0, then tag is ignored and all certs are removed, so this should succeed */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_DEL,
			       &tag, 0);
	zassert_equal(ret, 0, "Failed with 0 optlen");

	ret = quic_connection_close(sock);
	zassert_equal(ret, 0, "Failed to close connection (%d)", ret);
}

ZTEST(net_socket_quic, test_400_invalid_quic_sockopt)
{
	int sock;
	int ret;
	int val = 0;

	/* Create a server socket */
	ret = quic_connection_open(NULL,
				   (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(ret >= 0, "Failed to open QUIC connection (%d)", ret);
	sock = ret;

	/* Test with invalid option number */
	ret = zsock_setsockopt(sock, ZSOCK_SOL_QUIC, 999,
			       &val, sizeof(val));
	zassert_equal(ret, -1, "Should fail with invalid option");
	zassert_equal(errno, ENOPROTOOPT, "Expected ENOPROTOOPT, got %d", errno);

	ret = quic_connection_close(sock);
	zassert_equal(ret, 0, "Failed to close connection (%d)", ret);
}

/*
 * Server requests client certificate, client provides it, handshake succeeds,
 * and data is exchanged successfully.
 */
#define LOCAL_ADDR_IPV4_STR3 "127.0.0.1:54323"
#define REMOTE_ADDR_IPV4_STR3 "127.0.0.1:19993"

static void quic_server_and_client_with_client_cert(const char *server,
						    const char *client,
						    int client_cert_mode,
						    bool setup_client_cert)
{
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	/* Server needs its own cert + CA to verify client */
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
		CA_CERTIFICATE_TAG,
	};
	/* Client needs CA to verify server + its own cert for authentication */
	sec_tag_t client_sec_tags[] = {
		CLIENT_CERTIFICATE_TAG,
		CA_CERTIFICATE_TAG,
	};
	static const char * const alpn_list[] = {
		"test-quic-cert",
		NULL
	};

	int server_sock, client_sock, client_stream_sock, server_stream_sock;
	int server_connected_sock = -1;
	struct zsock_pollfd pfd;
	k_tid_t tid;
	int ret;
	static uint8_t tx_buf[] = "Hello with client cert!";
	static uint8_t rx_buf[64];

#define CERT_STACK_SIZE 2048
	static K_THREAD_STACK_DEFINE(cert_server_thread_stack, CERT_STACK_SIZE);
	static struct k_thread cert_server_thread_data;

	static struct config cert_data;

	ret = k_sem_init(&cert_data.sem, 0, 1);
	zassert_ok(ret, "Failed to initialize semaphore (%d)", ret);

	ret = net_ipaddr_parse(server, strlen(server),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address %s", server);

	ret = net_ipaddr_parse(client, strlen(client),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s", client);

	prepare_quic_socket(&server_sock, NULL,
			    (const struct net_sockaddr *)&server_addr);
	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	zassert_true(server_sock >= 0, "Failed to create server socket");
	zassert_true(client_sock >= 0, "Failed to create client socket");

	/* Set up server to request client certificate */
	ret = zsock_setsockopt(server_sock, ZSOCK_SOL_TLS,
			       ZSOCK_TLS_PEER_VERIFY,
			       &client_cert_mode, sizeof(client_cert_mode));
	zassert_equal(ret, 0, "Failed to set client cert request mode (%d)", -errno);

	/* Set up TLS credentials */
	ret = zsock_setsockopt(server_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
			       server_sec_tags, sizeof(server_sec_tags));
	zassert_equal(ret, 0, "Failed to set server sec tags (%d)", -errno);

	setup_alpn(server_sock, alpn_list, ARRAY_SIZE(alpn_list));

	cert_data.sock = server_sock;
	cert_data.counter = 1;
	cert_data.error = 0;
	cert_data.connected_sock = -1;
	cert_data.stream_recv_sock = -1;
	cert_data.accept_delay_ms = 0;
	cert_data.test_done = false;

	/* Start server thread */
	tid = k_thread_create(&cert_server_thread_data, cert_server_thread_stack,
			      K_THREAD_STACK_SIZEOF(cert_server_thread_stack),
			      server_thread, &cert_data, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		k_thread_name_set(&cert_server_thread_data, "quic_cert_srv");
	}

	k_thread_start(tid);

	ret = k_sem_take(&cert_data.sem, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);

	if (setup_client_cert) {
		/* Set up client with its certificate */
		ret = zsock_setsockopt(client_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
				       client_sec_tags, sizeof(client_sec_tags));
		zassert_equal(ret, 0, "Failed to set client sec tags (%d)", -errno);
	}

	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	/* Open stream which triggers handshake */
	client_stream_sock = quic_stream_open(client_sock, QUIC_STREAM_CLIENT,
					      QUIC_STREAM_BIDIRECTIONAL, 0);
	if (client_cert_mode == MBEDTLS_SSL_VERIFY_REQUIRED && !setup_client_cert &&
	    client_stream_sock < 0) {
		zassert_equal(client_stream_sock, -ECONNREFUSED,
			      "Unexpected stream open failure without client cert (%d)",
			      client_stream_sock);
	} else {
		zassert_true(client_stream_sock >= 0,
			     "Failed to open client stream with client cert (%d)",
			     client_stream_sock);
	}

	if (client_stream_sock >= 0) {
		/* Send data */
		ret = zsock_send(client_stream_sock, tx_buf, sizeof(tx_buf), 0);
		zassert_equal(ret, sizeof(tx_buf), "Failed to send data (%d)", -errno);

		pfd.fd = client_stream_sock;
		pfd.events = ZSOCK_POLLIN | ZSOCK_POLLHUP;
		pfd.revents = 0;

		ret = zsock_poll(&pfd, 1,
				 (client_cert_mode == MBEDTLS_SSL_VERIFY_REQUIRED &&
				  !setup_client_cert) ? 5000 : SYS_FOREVER_MS);
		zassert_true(ret >= 0, "Poll failed (%d)", -errno);

		if (client_cert_mode == MBEDTLS_SSL_VERIFY_REQUIRED && !setup_client_cert) {
			/* If client cert is required but not set up, handshake should fail and
			 * recv should return error
			 */
			zassert_true(pfd.revents & ZSOCK_POLLHUP,
				     "Expected poll to indicate connection closed (events 0x%02x)",
				     pfd.revents);
		} else {
			/* Receive echo */
			ret = zsock_recv(client_stream_sock, rx_buf, sizeof(rx_buf), 0);

			zassert_true(ret > 0, "Failed to receive data (%d)", -errno);
			zassert_mem_equal(tx_buf, rx_buf, sizeof(tx_buf),
					  "Received data mismatch");
		}
	}

	/* Clean up */
	cert_data.test_done = true;

	if (client_stream_sock >= 0) {
		ret = zsock_close(client_stream_sock);
		zassert_equal(ret, 0, "Failed to close client stream (%d)", ret);
	}

	ret = k_thread_join(&cert_server_thread_data, K_MSEC(500));
	zassert_equal(ret, 0, "Cannot join thread (%d)", ret);

	if (setup_client_cert) {
		server_stream_sock = cert_data.stream_recv_sock;
		zassert_equal(cert_data.error, 0, "Server thread reported error (%d)",
			      cert_data.error);

		ret = quic_stream_close(server_stream_sock);
		zassert_equal(ret, 0, "Failed to close server stream %d (%d)",
		      server_stream_sock, ret);
	}

	if (client_stream_sock >= 0 &&
	    !(client_cert_mode == MBEDTLS_SSL_VERIFY_REQUIRED && !setup_client_cert)) {
		server_connected_sock = cert_data.connected_sock;
		zassert_true(server_connected_sock >= 0, "Invalid connected socket (%d)",
			     server_connected_sock);

		ret = quic_connection_close(server_connected_sock);
		zassert_equal(ret, 0, "Failed to close server connection %d (%d)",
			      server_connected_sock, ret);
	} else if (cert_data.connected_sock >= 0) {
		ret = quic_connection_close(cert_data.connected_sock);
		zassert_equal(ret, 0, "Failed to close rejected server connection %d (%d)",
			      cert_data.connected_sock, ret);
	}

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close client connection (%d)", ret);

	ret = quic_connection_close(server_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);
}

static void quic_server_and_client_with_server_cert(const char *server,
						    const char *client,
						    int client_verify_mode,
						    bool setup_client_ca,
						    bool expect_success,
						    const char *client_hostname,
						    bool server_sets_alpn)
{
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
	};
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	static const char * const alpn_list[] = {
		"test-quic-server-auth",
		NULL
	};
	int server_sock, client_sock, client_stream_sock = -1, server_stream_sock;
	int server_connected_sock = -1;
	struct zsock_pollfd pfd;
	k_tid_t tid;
	int ret;
	static uint8_t tx_buf[] = "Hello with server cert!";
	static uint8_t rx_buf[64];

#define SERVER_AUTH_STACK_SIZE 2048
	static K_THREAD_STACK_DEFINE(server_auth_thread_stack, SERVER_AUTH_STACK_SIZE);
	static struct k_thread server_auth_thread_data;
	static struct config server_auth_data;

	ret = k_sem_init(&server_auth_data.sem, 0, 1);
	zassert_ok(ret, "Failed to initialize semaphore (%d)", ret);

	ret = net_ipaddr_parse(server, strlen(server),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address %s", server);

	ret = net_ipaddr_parse(client, strlen(client),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s", client);

	prepare_quic_socket(&server_sock, NULL,
			    (const struct net_sockaddr *)&server_addr);
	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	zassert_true(server_sock >= 0, "Failed to create server socket");
	zassert_true(client_sock >= 0, "Failed to create client socket");

	ret = zsock_setsockopt(server_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
			       server_sec_tags, sizeof(server_sec_tags));
	zassert_equal(ret, 0, "Failed to set server sec tags (%d)", -errno);

	if (server_sets_alpn) {
		setup_alpn(server_sock, alpn_list, ARRAY_SIZE(alpn_list));
	}

	server_auth_data.sock = server_sock;
	server_auth_data.counter = 1;
	server_auth_data.error = 0;
	server_auth_data.connected_sock = -1;
	server_auth_data.stream_recv_sock = -1;
	server_auth_data.accept_delay_ms = 0;
	server_auth_data.test_done = false;

	tid = k_thread_create(&server_auth_thread_data, server_auth_thread_stack,
			      K_THREAD_STACK_SIZEOF(server_auth_thread_stack),
			      server_thread, &server_auth_data, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		k_thread_name_set(&server_auth_thread_data, "quic_srv_auth");
	}

	k_thread_start(tid);

	ret = k_sem_take(&server_auth_data.sem, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);

	if (setup_client_ca) {
		ret = zsock_setsockopt(client_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
				       client_sec_tags, sizeof(client_sec_tags));
		zassert_equal(ret, 0, "Failed to set client sec tags (%d)", -errno);
	}

	if (client_verify_mode >= 0) {
		ret = zsock_setsockopt(client_sock, ZSOCK_SOL_TLS,
				       ZSOCK_TLS_PEER_VERIFY,
				       &client_verify_mode, sizeof(client_verify_mode));
		zassert_equal(ret, 0, "Failed to set client verify mode (%d)", -errno);
	}

	if (client_hostname != NULL) {
		ret = zsock_setsockopt(client_sock, ZSOCK_SOL_TLS,
				       ZSOCK_TLS_HOSTNAME,
				       client_hostname, strlen(client_hostname));
		zassert_equal(ret, 0, "Failed to set client hostname (%d)", -errno);
	}

	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	client_stream_sock = quic_stream_open(client_sock, QUIC_STREAM_CLIENT,
					      QUIC_STREAM_BIDIRECTIONAL, 0);

	if (!expect_success && client_stream_sock < 0) {
		zassert_equal(client_stream_sock, -ECONNREFUSED,
			      "Unexpected stream open failure without CA (%d)",
			      client_stream_sock);
		goto cleanup;
	}

	zassert_true(client_stream_sock >= 0, "Failed to open client stream (%d)",
		     client_stream_sock);

	ret = zsock_send(client_stream_sock, tx_buf, sizeof(tx_buf), 0);
	zassert_equal(ret, sizeof(tx_buf), "Failed to send data (%d)", -errno);

	pfd.fd = client_stream_sock;
	pfd.events = ZSOCK_POLLIN | ZSOCK_POLLHUP;
	pfd.revents = 0;

	ret = zsock_poll(&pfd, 1, expect_success ? SYS_FOREVER_MS : 5000);
	zassert_true(ret >= 0, "Poll failed (%d)", -errno);

	if (!expect_success) {
		zassert_true(pfd.revents & ZSOCK_POLLHUP,
			     "Expected poll to indicate connection closed (events 0x%02x)",
			     pfd.revents);
		goto cleanup;
	}

	ret = zsock_recv(client_stream_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_true(ret > 0, "Failed to receive data (%d)", -errno);
	zassert_mem_equal(tx_buf, rx_buf, sizeof(tx_buf), "Received data mismatch");

	{
		char negotiated[sizeof("test-quic-server-auth")] = { 0 };
		net_socklen_t optlen = sizeof(negotiated);

		ret = zsock_getsockopt(client_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_ALPN_LIST,
				       negotiated, &optlen);
		zexpect_ok(ret, "Failed to read the negotiated protocol (%d)", -errno);
		zexpect_equal(optlen, sizeof(negotiated),
			      "Unexpected negotiated protocol length %u", optlen);
		zexpect_str_equal(negotiated, alpn_list[0],
				  "Client did not record the protocol the server chose");
	}

cleanup:
	server_auth_data.test_done = true;

	if (client_stream_sock >= 0) {
		ret = zsock_close(client_stream_sock);
		zassert_equal(ret, 0, "Failed to close client stream (%d)", ret);
	}

	ret = k_thread_join(&server_auth_thread_data, K_MSEC(500));
	zassert_equal(ret, 0, "Cannot join thread (%d)", ret);

	if (expect_success) {
		server_stream_sock = server_auth_data.stream_recv_sock;
		zassert_equal(server_auth_data.error, 0, "Server thread reported error (%d)",
			      server_auth_data.error);

		ret = quic_stream_close(server_stream_sock);
		zassert_equal(ret, 0, "Failed to close server stream %d (%d)",
			      server_stream_sock, ret);

		server_connected_sock = server_auth_data.connected_sock;
		zassert_true(server_connected_sock >= 0, "Invalid connected socket (%d)",
			     server_connected_sock);

		ret = quic_connection_close(server_connected_sock);
		zassert_equal(ret, 0, "Failed to close server connection %d (%d)",
			      server_connected_sock, ret);
	} else if (server_auth_data.connected_sock >= 0) {
		ret = quic_connection_close(server_auth_data.connected_sock);
		zassert_equal(ret, 0, "Failed to close rejected server connection %d (%d)",
			      server_auth_data.connected_sock, ret);
	}

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close client connection (%d)", ret);

	ret = quic_connection_close(server_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);
}

static void quic_server_and_client_with_psk(const char *server, const char *client)
{
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	sec_tag_t sec_tags[] = {
		QUIC_EXTERNAL_PSK_TAG,
	};
	static const char * const alpn_list[] = {
		"test-quic-psk",
		NULL
	};
	static uint8_t tx_buf[] = "Hello with external PSK!";
	static uint8_t rx_buf[64];
	struct zsock_pollfd pfd;
	int server_sock, client_sock, client_stream_sock = -1, server_stream_sock;
	int server_connected_sock = -1;
	k_tid_t tid;
	int ret;

#define SERVER_PSK_STACK_SIZE 2048
	static K_THREAD_STACK_DEFINE(server_psk_thread_stack, SERVER_PSK_STACK_SIZE);
	static struct k_thread server_psk_thread_data;
	static struct config server_psk_data;

	ret = k_sem_init(&server_psk_data.sem, 0, 1);
	zassert_ok(ret, "Failed to initialize semaphore (%d)", ret);

	ret = net_ipaddr_parse(server, strlen(server),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address %s", server);

	ret = net_ipaddr_parse(client, strlen(client),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s", client);

	prepare_quic_socket(&server_sock, NULL,
			    (const struct net_sockaddr *)&server_addr);
	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	zassert_true(server_sock >= 0, "Failed to create server socket");
	zassert_true(client_sock >= 0, "Failed to create client socket");

	setup_quic_certs(server_sock, sec_tags, ARRAY_SIZE(sec_tags));
	setup_alpn(server_sock, alpn_list, ARRAY_SIZE(alpn_list));

	server_psk_data.sock = server_sock;
	server_psk_data.counter = 1;
	server_psk_data.error = 0;
	server_psk_data.connected_sock = -1;
	server_psk_data.stream_recv_sock = -1;
	server_psk_data.test_done = false;

	tid = k_thread_create(&server_psk_thread_data, server_psk_thread_stack,
			      K_THREAD_STACK_SIZEOF(server_psk_thread_stack),
			      server_thread, &server_psk_data, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		k_thread_name_set(&server_psk_thread_data, "quic_srv_psk");
	}

	k_thread_start(tid);

	ret = k_sem_take(&server_psk_data.sem, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);

	setup_quic_certs(client_sock, sec_tags, ARRAY_SIZE(sec_tags));
	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	client_stream_sock = quic_stream_open(client_sock, QUIC_STREAM_CLIENT,
					      QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(client_stream_sock >= 0, "Failed to open client stream (%d)",
		     client_stream_sock);

	ret = zsock_send(client_stream_sock, tx_buf, sizeof(tx_buf), 0);
	zassert_equal(ret, sizeof(tx_buf), "Failed to send data (%d)", -errno);

	pfd.fd = client_stream_sock;
	pfd.events = ZSOCK_POLLIN;
	pfd.revents = 0;

	ret = zsock_poll(&pfd, 1, SYS_FOREVER_MS);
	zassert_true(ret >= 0, "Poll failed (%d)", -errno);

	ret = zsock_recv(client_stream_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_true(ret > 0, "Failed to receive data (%d)", -errno);
	zassert_mem_equal(tx_buf, rx_buf, sizeof(tx_buf), "Received PSK echo mismatch");

	server_psk_data.test_done = true;

	if (client_stream_sock >= 0) {
		ret = zsock_close(client_stream_sock);
		zassert_equal(ret, 0, "Failed to close client stream (%d)", ret);
	}

	ret = k_thread_join(&server_psk_thread_data, K_MSEC(500));
	zassert_equal(ret, 0, "Cannot join thread (%d)", ret);

	zassert_equal(server_psk_data.error, 0, "Server thread reported error (%d)",
		      server_psk_data.error);

	server_stream_sock = server_psk_data.stream_recv_sock;
	zassert_true(server_stream_sock >= 0, "Invalid server stream socket (%d)",
		     server_stream_sock);

	ret = quic_stream_close(server_stream_sock);
	zassert_equal(ret, 0, "Failed to close server stream %d (%d)",
		      server_stream_sock, ret);

	server_connected_sock = server_psk_data.connected_sock;
	zassert_true(server_connected_sock >= 0, "Invalid connected socket (%d)",
		     server_connected_sock);

	ret = quic_connection_close(server_connected_sock);
	zassert_equal(ret, 0, "Failed to close server connection %d (%d)",
		      server_connected_sock, ret);

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close client connection (%d)", ret);

	ret = quic_connection_close(server_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);
}

static void quic_server_and_client_with_session_resumption(const char *server, const char *client,
							   uint32_t ticket_early_data_size)
{
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
	};
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	static const char * const alpn_list[] = {
		"test-quic-ticket",
		NULL
	};
	static uint8_t tx_buf[] = "Hello with session resumption!";
	static uint8_t rx_buf[96];
	struct quic_session_state session_state = { 0 };
	struct zsock_pollfd pfd;
	int server_sock = -1, client_sock = -1, client_stream_sock = -1;
	int server_connected_sock = -1, server_stream_sock = -1;
	int enable_session_tickets = 1;
	int ret;
	net_socklen_t optlen;
	k_tid_t tid;

#define SERVER_TICKET_STACK_SIZE 2048
	static K_THREAD_STACK_DEFINE(server_ticket_thread_stack, SERVER_TICKET_STACK_SIZE);
	static struct k_thread server_ticket_thread_data;
	static struct config server_ticket_data;
	uint32_t expected_early_data_size;

	ret = k_sem_init(&server_ticket_data.sem, 0, 1);
	zassert_ok(ret, "Failed to initialize semaphore (%d)", ret);

	ret = net_ipaddr_parse(server, strlen(server),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address %s", server);

	ret = net_ipaddr_parse(client, strlen(client),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address %s", client);

	prepare_quic_socket(&server_sock, NULL,
			    (const struct net_sockaddr *)&server_addr);
	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	zassert_true(server_sock >= 0, "Failed to create server socket");
	zassert_true(client_sock >= 0, "Failed to create client socket");

	ret = zsock_setsockopt(server_sock, ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_SESSION_TICKET_ENABLE,
			       &enable_session_tickets,
			       sizeof(enable_session_tickets));
	zassert_equal(ret, 0, "Failed to enable session tickets (%d)", -errno);

	ret = zsock_setsockopt(server_sock, ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_MAX_EARLY_DATA_SIZE,
			       &ticket_early_data_size,
			       sizeof(ticket_early_data_size));
	if (IS_ENABLED(CONFIG_QUIC_0RTT) || ticket_early_data_size == 0U) {
		zassert_equal(ret, 0, "Failed to set ticket early-data size (%d)", -errno);
	} else {
		zassert_equal(ret, -1, "Expected non-zero 0-RTT policy to be rejected");
		zassert_equal(errno, ENOTSUP, "Expected ENOTSUP, got %d", errno);
	}

	setup_quic_certs(server_sock, server_sec_tags, ARRAY_SIZE(server_sec_tags));
	setup_quic_certs(client_sock, client_sec_tags, ARRAY_SIZE(client_sec_tags));
	setup_alpn(server_sock, alpn_list, ARRAY_SIZE(alpn_list));
	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	server_ticket_data.sock = server_sock;
	server_ticket_data.counter = 1;
	server_ticket_data.error = 0;
	server_ticket_data.connected_sock = -1;
	server_ticket_data.stream_recv_sock = -1;
	server_ticket_data.test_done = false;

	tid = k_thread_create(&server_ticket_thread_data, server_ticket_thread_stack,
			      K_THREAD_STACK_SIZEOF(server_ticket_thread_stack),
			      server_thread, &server_ticket_data, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		k_thread_name_set(&server_ticket_thread_data, "quic_ticket_srv");
	}

	k_thread_start(tid);

	ret = k_sem_take(&server_ticket_data.sem, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);

	client_stream_sock = quic_stream_open(client_sock, QUIC_STREAM_CLIENT,
					      QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(client_stream_sock >= 0, "Failed to open client stream (%d)",
		     client_stream_sock);

	ret = zsock_send(client_stream_sock, tx_buf, sizeof(tx_buf), 0);
	zassert_equal(ret, sizeof(tx_buf), "Failed to send data (%d)", -errno);

	pfd.fd = client_stream_sock;
	pfd.events = ZSOCK_POLLIN;
	pfd.revents = 0;

	ret = zsock_poll(&pfd, 1, SYS_FOREVER_MS);
	zassert_true(ret >= 0, "Poll failed (%d)", -errno);

	ret = zsock_recv(client_stream_sock, rx_buf, sizeof(rx_buf), 0);
	zassert_true(ret > 0, "Failed to receive data (%d)", -errno);
	zassert_mem_equal(tx_buf, rx_buf, sizeof(tx_buf), "Received ticket echo mismatch");

	for (int attempt = 0; attempt < 50; attempt++) {
		optlen = sizeof(session_state);
		ret = zsock_getsockopt(client_sock, ZSOCK_SOL_QUIC,
				       ZSOCK_QUIC_SO_SESSION_STATE,
				       &session_state, &optlen);
		if (ret == 0) {
			break;
		}

		k_sleep(K_MSEC(20));
	}

	zassert_equal(ret, 0, "Failed to export session state (%d)", -errno);
	zassert_equal(optlen, sizeof(session_state), "Unexpected session state size %u",
		      optlen);
	zassert_equal(session_state.version, QUIC_SESSION_STATE_VERSION,
		      "Unexpected session state version %u", session_state.version);
	zassert_true(session_state.ticket_len > 0U, "Expected a non-empty session ticket");
	zassert_true(session_state.psk_len > 0U, "Expected a non-empty resumption PSK");
	/* RFC 9001 4.6.1: QUIC advertises the fixed 0xffffffff sentinel in the
	 * ticket, so a resumable 0-RTT state remembers that value (not the
	 * server's byte cap); the real limit comes from transport parameters.
	 */
	expected_early_data_size = (IS_ENABLED(CONFIG_QUIC_0RTT) && ticket_early_data_size > 0U) ?
		UINT32_MAX : 0U;
	zassert_equal(session_state.max_early_data_size, expected_early_data_size,
		      "Unexpected remembered early-data size %" PRIu32,
		      session_state.max_early_data_size);
	zassert_true(session_state.transport_params.valid,
		     "Expected remembered transport parameters in session state");
	zassert_equal(session_state.transport_params.initial_max_data,
		      CONFIG_QUIC_INITIAL_MAX_DATA,
		      "Unexpected remembered initial_max_data");
	zassert_equal(session_state.transport_params.initial_max_stream_data_bidi_local,
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL,
		      "Unexpected remembered bidi_local stream data limit");
	zassert_equal(session_state.transport_params.initial_max_stream_data_bidi_remote,
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE,
		      "Unexpected remembered bidi_remote stream data limit");
	zassert_equal(session_state.transport_params.initial_max_stream_data_uni,
		      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_UNI,
		      "Unexpected remembered uni stream data limit");
	zassert_equal(session_state.transport_params.initial_max_streams_bidi,
		      CONFIG_QUIC_INITIAL_MAX_STREAMS_BIDI,
		      "Unexpected remembered bidi stream count limit");
	zassert_equal(session_state.transport_params.initial_max_streams_uni,
		      CONFIG_QUIC_INITIAL_MAX_STREAMS_UNI,
		      "Unexpected remembered uni stream count limit");

	server_ticket_data.test_done = true;

	ret = zsock_close(client_stream_sock);
	zassert_equal(ret, 0, "Failed to close client stream (%d)", ret);
	client_stream_sock = -1;

	ret = k_thread_join(&server_ticket_thread_data, K_MSEC(500));
	zassert_equal(ret, 0, "Cannot join thread (%d)", ret);

	zassert_equal(server_ticket_data.error, 0, "Server thread reported error (%d)",
		      server_ticket_data.error);

	server_stream_sock = server_ticket_data.stream_recv_sock;
	server_connected_sock = server_ticket_data.connected_sock;

	zassert_true(server_stream_sock >= 0, "Invalid server stream socket (%d)",
		     server_stream_sock);
	zassert_true(server_connected_sock >= 0, "Invalid connected socket (%d)",
		     server_connected_sock);

	ret = quic_stream_close(server_stream_sock);
	zassert_equal(ret, 0, "Failed to close server stream %d (%d)",
		      server_stream_sock, ret);

	ret = quic_connection_close(server_connected_sock);
	zassert_equal(ret, 0, "Failed to close server connection %d (%d)",
		      server_connected_sock, ret);

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close client connection (%d)", ret);
	client_sock = -1;

	if (server_addr.ss_family == NET_AF_INET) {
		struct net_sockaddr_in *addr = net_sin((struct net_sockaddr *)&client_addr);

		addr->sin_port = net_htons(net_ntohs(addr->sin_port) + 1U);
	} else {
		struct net_sockaddr_in6 *addr = net_sin6((struct net_sockaddr *)&client_addr);

		addr->sin6_port = net_htons(net_ntohs(addr->sin6_port) + 1U);
	}

	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	zassert_true(client_sock >= 0, "Failed to create resumed client socket");

	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));
	setup_quic_certs(client_sock, client_sec_tags, ARRAY_SIZE(client_sec_tags));

	ret = zsock_setsockopt(client_sock, ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_SESSION_STATE,
			       &session_state, sizeof(session_state));
	zassert_equal(ret, 0, "Failed to import session state (%d)", -errno);

	{
		struct quic_session_state imported_state = { 0 };

		optlen = sizeof(imported_state);
		ret = zsock_getsockopt(client_sock, ZSOCK_SOL_QUIC,
				       ZSOCK_QUIC_SO_SESSION_STATE,
				       &imported_state, &optlen);
		zassert_equal(ret, 0, "Failed to read imported session state (%d)", -errno);
		zassert_equal(optlen, sizeof(imported_state),
			      "Unexpected imported session state size %u", optlen);
		zassert_mem_equal(&session_state, &imported_state, sizeof(session_state),
				  "Imported session state mismatch");
	}

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close resumed client connection (%d)", ret);

	ret = quic_connection_close(server_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);
}

ZTEST(net_socket_quic, test_410_client_cert_optional)
{
	int ret;

	/* Disable packet drop for this test */
	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	/* Test with optional client cert (mode=1) */
	quic_server_and_client_with_client_cert(LOCAL_ADDR_IPV4_STR3,
						REMOTE_ADDR_IPV4_STR3,
						MBEDTLS_SSL_VERIFY_OPTIONAL,
						true /* Set up client cert */);
}

ZTEST(net_socket_quic, test_420_client_cert_mandatory)
{
	int ret;

	/* Disable packet drop for this test */
	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	/* Test with optional client cert (mode=1) */
	quic_server_and_client_with_client_cert(LOCAL_ADDR_IPV4_STR3,
						REMOTE_ADDR_IPV4_STR3,
						MBEDTLS_SSL_VERIFY_REQUIRED,
						true /* Set up client cert */);
}

ZTEST(net_socket_quic, test_430_client_cert_mandatory_and_failing)
{
	int ret;

	/* Disable packet drop for this test */
	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	/* Test with optional client cert (mode=1) */
	quic_server_and_client_with_client_cert(LOCAL_ADDR_IPV4_STR3,
						REMOTE_ADDR_IPV4_STR3,
						MBEDTLS_SSL_VERIFY_REQUIRED,
						false /* Don't set up client cert */);
}

ZTEST(net_socket_quic, test_440_client_requires_server_ca_by_default)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	quic_server_and_client_with_server_cert(LOCAL_ADDR_IPV4_STR3,
						REMOTE_ADDR_IPV4_STR3,
						-1, false, false, NULL, true);
}

ZTEST(net_socket_quic, test_450_client_can_disable_server_verification)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	quic_server_and_client_with_server_cert(LOCAL_ADDR_IPV4_STR3,
						REMOTE_ADDR_IPV4_STR3,
						MBEDTLS_SSL_VERIFY_NONE,
						false, true, NULL, true);
}

ZTEST(net_socket_quic, test_456_server_cert_matching_hostname_is_accepted)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	/* The test server certificate carries CN=localhost and a matching
	 * subjectAltName.
	 */
	quic_server_and_client_with_server_cert(LOCAL_ADDR_IPV4_STR3,
						REMOTE_ADDR_IPV4_STR3,
						MBEDTLS_SSL_VERIFY_REQUIRED,
						true, true, "localhost", true);
}

ZTEST(net_socket_quic, test_457_server_cert_wrong_hostname_is_rejected)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	/* Same certificate, issued by a CA the client trusts, but for a
	 * different name. Required verification must reject it.
	 */
	quic_server_and_client_with_server_cert(LOCAL_ADDR_IPV4_STR3,
						REMOTE_ADDR_IPV4_STR3,
						MBEDTLS_SSL_VERIFY_REQUIRED,
						true, false, "not-the-server.example.com", true);
}

ZTEST(net_socket_quic, test_597_client_rejects_a_server_without_alpn)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	/* The server has no protocol list, so it picks no protocol. The
	 * client offered one, so the handshake must fail on the client
	 * (RFC 9001 ch. 8.1).
	 */
	quic_server_and_client_with_server_cert(LOCAL_ADDR_IPV4_STR3,
						REMOTE_ADDR_IPV4_STR3,
						MBEDTLS_SSL_VERIFY_REQUIRED,
						true, false, "localhost", false);
}

/* A ClientHello whose fixed part is well formed. The extensions length is
 * filled in per test so the parser can be pushed past the end of the buffer.
 */
#define TEST_CH_EXT_LEN_OFFSET 41U

static const uint8_t test_client_hello[] = {
	0x03, 0x03,                   /* Legacy version TLS 1.2 */
	0x00, 0x01, 0x02, 0x03, 0x04, /* Client random (32 bytes) */
	0x05, 0x06, 0x07, 0x08, 0x09,
	0x0a, 0x0b, 0x0c, 0x0d, 0x0e,
	0x0f, 0x10, 0x11, 0x12, 0x13,
	0x14, 0x15, 0x16, 0x17, 0x18,
	0x19, 0x1a, 0x1b, 0x1c, 0x1d,
	0x1e, 0x1f,
	0x00,                         /* Legacy session ID length = 0 */
	0x00, 0x02, 0x13, 0x01,       /* Cipher suites: TLS_AES_128_GCM_SHA256 */
	0x01, 0x00,                   /* Compression methods: null */
	0x00, 0x00,                   /* Extensions length (patched per test) */
};

ZTEST(net_socket_quic, test_452_client_hello_extensions_length_must_fit)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t hello[sizeof(test_client_hello)];
	struct quic_tls_context ctx = { 0 };
	int ret;

	ep->is_server = true;
	ctx.ep = ep;

	memcpy(hello, test_client_hello, sizeof(hello));

	/* Claim 65535 bytes of extensions in a buffer that holds none. */
	hello[TEST_CH_EXT_LEN_OFFSET] = 0xff;
	hello[TEST_CH_EXT_LEN_OFFSET + 1] = 0xff;

	ret = parse_client_hello(&ctx, hello, sizeof(hello), hello, sizeof(hello));
	zassert_equal(ret, -EINVAL,
		      "Extensions length past the end of the message must be rejected (%d)",
		      ret);
}

ZTEST(net_socket_quic, test_451_client_hello_chacha20_only_is_refused)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t hello[sizeof(test_client_hello)];
	struct quic_tls_context ctx = { 0 };
	int ret;

	ep->is_server = true;
	ctx.ep = ep;

	memcpy(hello, test_client_hello, sizeof(hello));

	/* Offer only TLS_CHACHA20_POLY1305_SHA256. Header protection for it is
	 * not implemented, so the server must not select it.
	 */
	hello[37] = 0x13;
	hello[38] = 0x03;

	ret = parse_client_hello(&ctx, hello, sizeof(hello), hello, sizeof(hello));
	zassert_equal(ret, -ENOTSUP,
		      "A ChaCha20-only ClientHello must not be accepted (%d)", ret);
}

ZTEST(net_socket_quic, test_458_configured_cipher_suite_list_is_enforced)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t hello[sizeof(test_client_hello)];
	struct quic_tls_context ctx = { 0 };
	int ret;

	ep->is_server = true;
	ctx.ep = ep;

	/* Application restricts the server to AES-256 only. */
	ctx.options.ciphersuites[0] = TLS_AES_256_GCM_SHA384;

	memcpy(hello, test_client_hello, sizeof(hello));
	/* The client offers AES-128, which is now excluded. */

	ret = parse_client_hello(&ctx, hello, sizeof(hello), hello, sizeof(hello));
	zassert_equal(ret, -ENOTSUP,
		      "A suite outside the configured list must not be selected (%d)",
		      ret);

	/* With the offered suite allowed, selection proceeds normally. */
	ctx.options.ciphersuites[0] = TLS_AES_128_GCM_SHA256;

	ret = parse_client_hello(&ctx, hello, sizeof(hello), hello, sizeof(hello));
	zassert_not_equal(ret, -ENOTSUP,
			  "An allowed suite must still be selectable (%d)", ret);
}

ZTEST(net_socket_quic, test_459_server_hello_suite_must_come_from_our_offer)
{
	struct quic_tls_context ctx = { 0 };
	uint8_t hello[40];
	size_t pos = 0;
	int ret;

	/* Minimal ServerHello: version, random, empty session id echo, the
	 * selected suite, compression, empty extensions.
	 */
	hello[pos++] = 0x03;
	hello[pos++] = 0x03;
	memset(&hello[pos], 0xab, 32);
	pos += 32;
	hello[pos++] = 0x00; /* Session ID echo length */
	hello[pos++] = (TLS_AES_256_GCM_SHA384 >> 8) & 0xFF;
	hello[pos++] = TLS_AES_256_GCM_SHA384 & 0xFF;
	hello[pos++] = 0x00; /* Compression */
	hello[pos++] = 0x00; /* Extensions length */
	hello[pos++] = 0x00;

	/* With an external PSK the ClientHello offers AES-128 only. A server
	 * that declines the PSK must still not select a suite the offer left
	 * out, even if the configured list would permit it.
	 */
	ctx.offered_suites[0] = TLS_AES_128_GCM_SHA256;
	ctx.offered_suite_count = 1;

	ret = parse_server_hello(&ctx, hello, sizeof(hello));
	zassert_equal(ret, -ENOTSUP,
		      "A suite absent from our offer must be rejected (%d)", ret);

	/* The same suite passes the check once it is part of the offer; the
	 * parse then fails later on the missing extensions instead.
	 */
	ctx.offered_suites[1] = TLS_AES_256_GCM_SHA384;
	ctx.offered_suite_count = 2;

	ret = parse_server_hello(&ctx, hello, sizeof(hello));
	zassert_not_equal(ret, -ENOTSUP,
			  "An offered suite must pass the offer check (%d)", ret);
}

ZTEST(net_socket_quic, test_453_client_hello_odd_cipher_suites_length)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t hello[sizeof(test_client_hello)];
	struct quic_tls_context ctx = { 0 };
	int ret;

	ep->is_server = true;
	ctx.ep = ep;

	memcpy(hello, test_client_hello, sizeof(hello));

	/* An odd cipher suite list length makes the 2-byte read at the last
	 * entry run one byte past the list.
	 */
	hello[35] = 0x00;
	hello[36] = 0x01;

	ret = parse_client_hello(&ctx, hello, sizeof(hello), hello, sizeof(hello));
	zassert_equal(ret, -EINVAL,
		      "Odd cipher suites length must be rejected (%d)", ret);
}

ZTEST(net_socket_quic, test_454_client_hello_every_truncation_is_safe)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t hello[sizeof(test_client_hello)];

	ep->is_server = true;

	memcpy(hello, test_client_hello, sizeof(hello));

	/* No prefix of a ClientHello may make the parser read past the length
	 * it was handed. The return value is not interesting here; the point
	 * is that none of these run off the end under a sanitizer.
	 */
	for (size_t prefix = 0; prefix <= sizeof(hello); prefix++) {
		struct quic_tls_context ctx = { 0 };

		ctx.ep = ep;

		(void)parse_client_hello(&ctx, hello, prefix, hello, prefix);
	}
}

ZTEST(net_socket_quic, test_455_required_peer_verification_rejects_empty_certificate)
{
	static const uint8_t empty_certificate[] = { 0, 0, 0, 0 };
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context ctx = { 0 };
	int ret;

	ep->is_server = false;
	ctx.ep = ep;
	ctx.options.verify_level = -1;

	ret = parse_certificate(&ctx, empty_certificate, sizeof(empty_certificate));
	zassert_equal(ret, -EACCES,
		      "Expected empty required peer certificate to fail (%d)", ret);
	zassert_equal(ctx.peer_cert_len, 0,
		      "Empty peer certificate must not populate peer_cert_len");
}

ZTEST(net_socket_quic, test_460_required_peer_verification_rejects_finished_without_certificate)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context ctx = { 0 };
	static const uint8_t finished_body[] = { 0 };
	static const uint8_t finished_msg[] = { 0 };
	int ret;

	ep->is_server = false;
	ctx.ep = ep;
	ctx.options.verify_level = -1;
	ctx.peer_cert_len = 0;

	ret = process_handshake_message(&ctx, TLS_HS_FINISHED,
					finished_body, sizeof(finished_body),
					finished_msg, sizeof(finished_msg));
	zassert_equal(ret, -EACCES,
		      "Expected Finished without required peer certificate to fail (%d)",
		      ret);
	zassert_not_equal(ctx.state, QUIC_TLS_STATE_CONNECTED,
			  "Handshake must not reach CONNECTED without peer certificate");
}

ZTEST(net_socket_quic, test_462_forged_finished_is_rejected)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context ctx = { 0 };
	/* Right length for SHA-256, wrong contents. */
	static const uint8_t finished_body[32] = { 0 };
	static const uint8_t finished_msg[4 + 32] = { 0 };
	int ret;

	ep->is_server = false;
	ctx.ep = ep;
	/* No peer verification, so the certificate check cannot be what
	 * rejects this. The Finished MAC has to.
	 */
	ctx.options.verify_level = MBEDTLS_SSL_VERIFY_NONE;
	ctx.peer_cert_len = 0;
	ctx.ks.cipher_suite = TLS_AES_128_GCM_SHA256;
	ctx.ks.hash_alg = PSA_ALG_SHA_256;
	ctx.ks.hash_len = 32;

	/* A running transcript is needed, otherwise the hash lookup fails
	 * before the MAC is ever compared.
	 */
	zassert_equal(psa_hash_setup(&ctx.ks.transcript_hash, PSA_ALG_SHA_256),
		      PSA_SUCCESS, "Failed to start transcript hash");

	ret = process_handshake_message(&ctx, TLS_HS_FINISHED,
					finished_body, sizeof(finished_body),
					finished_msg, sizeof(finished_msg));
	zassert_equal(ret, -EBADMSG,
		      "Expected a Finished with a bad MAC to be rejected (%d)", ret);
	zassert_not_equal(ctx.state, QUIC_TLS_STATE_CONNECTED,
			  "Handshake must not reach CONNECTED on a forged Finished");

	psa_hash_abort(&ctx.ks.transcript_hash);
}

ZTEST(net_socket_quic, test_464_certificate_without_certificate_verify_is_rejected)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context ctx = { 0 };
	static const uint8_t finished_body[32] = { 0 };
	static const uint8_t finished_msg[4 + 32] = { 0 };
	int ret;

	ep->is_server = false;
	ctx.ep = ep;
	ctx.options.verify_level = MBEDTLS_SSL_VERIFY_NONE;
	ctx.ks.cipher_suite = TLS_AES_128_GCM_SHA256;
	ctx.ks.hash_alg = PSA_ALG_SHA_256;
	ctx.ks.hash_len = 32;

	/* The peer presented a certificate but never proved it holds the
	 * matching private key.
	 */
	ctx.peer_cert_len = 64;
	ctx.peer_cert_verified = false;

	zassert_equal(psa_hash_setup(&ctx.ks.transcript_hash, PSA_ALG_SHA_256),
		      PSA_SUCCESS, "Failed to start transcript hash");

	ret = process_handshake_message(&ctx, TLS_HS_FINISHED,
					finished_body, sizeof(finished_body),
					finished_msg, sizeof(finished_msg));
	zassert_equal(ret, -EACCES,
		      "Finished must be refused when CertificateVerify is missing (%d)",
		      ret);
	zassert_not_equal(ctx.state, QUIC_TLS_STATE_CONNECTED,
			  "Handshake must not reach CONNECTED without CertificateVerify");

	/* With CertificateVerify accounted for, the handshake gets past this
	 * check and is only stopped by the Finished MAC, confirming the check
	 * above is specific to CertificateVerify.
	 */
	ctx.peer_cert_verified = true;

	ret = process_handshake_message(&ctx, TLS_HS_FINISHED,
					finished_body, sizeof(finished_body),
					finished_msg, sizeof(finished_msg));
	zassert_equal(ret, -EBADMSG,
		      "Expected the Finished MAC to be what fails now (%d)", ret);

	psa_hash_abort(&ctx.ks.transcript_hash);
}

ZTEST(net_socket_quic, test_463_finished_wrong_length_is_rejected)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context ctx = { 0 };
	static const uint8_t finished_body[8] = { 0 };
	static const uint8_t finished_msg[4 + 8] = { 0 };
	int ret;

	ep->is_server = false;
	ctx.ep = ep;
	ctx.options.verify_level = MBEDTLS_SSL_VERIFY_NONE;
	ctx.ks.cipher_suite = TLS_AES_128_GCM_SHA256;
	ctx.ks.hash_alg = PSA_ALG_SHA_256;
	ctx.ks.hash_len = 32;

	ret = process_handshake_message(&ctx, TLS_HS_FINISHED,
					finished_body, sizeof(finished_body),
					finished_msg, sizeof(finished_msg));
	zassert_equal(ret, -EBADMSG,
		      "Expected a short Finished to be rejected (%d)", ret);
}

/* RFC 9001 6: the TLS KeyUpdate message is prohibited in QUIC and must be
 * rejected with the unexpected_message alert, not silently ignored.
 */
ZTEST(net_socket_quic, test_461_tls_keyupdate_is_rejected)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context ctx = { 0 };
	static const uint8_t body[] = { 0x00 }; /* update_not_requested */
	static const uint8_t full_msg[] = { TLS_HS_KEY_UPDATE, 0x00, 0x00, 0x01, 0x00 };
	int ret;

	ep->is_server = true;
	ctx.ep = ep;

	ret = process_handshake_message(&ctx, TLS_HS_KEY_UPDATE,
					body, sizeof(body), full_msg, sizeof(full_msg));
	zassert_equal(ret, -ENOMSG,
		      "TLS KeyUpdate must be rejected with -ENOMSG (%d)", ret);
}

/* RFC 9001 6: "Endpoints MUST treat the receipt of a TLS KeyUpdate message
 * as a connection error of type 0x010a, equivalent to a fatal TLS alert of
 * unexpected_message".
 */
ZTEST(net_socket_quic, test_593_tls_keyupdate_closes_with_unexpected_message)
{
	static const uint8_t payload[] = {
		QUIC_FRAME_TYPE_CRYPTO, 0x00, 0x05,
		TLS_HS_KEY_UPDATE, 0x00, 0x00, 0x01, 0x00,
	};
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	bool ack_only = false;
	int ret;

	ep->crypto.initial.initialized = true;
	ep->crypto.tls.is_initialized = true;
	ep->crypto.tls.ep = ep;
	ep->crypto.tls.state = QUIC_TLS_STATE_CONNECTED;
	ep->crypto.rx_buf_level = QUIC_SECRET_LEVEL_APPLICATION;
	quic_test_crypto_close_code = UINT64_MAX;

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, sizeof(payload), sizeof(payload),
					 &ack_only);

	zexpect_true(ret < 0, "TLS KeyUpdate must end the connection (%d)", ret);
	zexpect_equal(quic_test_crypto_close_code,
		      QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_UNEXPECTED_MESSAGE,
		      "TLS KeyUpdate closed with 0x%" PRIx64 ", expected 0x10a",
		      quic_test_crypto_close_code);
}

/* RFC 8446 ch. 4: "A peer which receives a handshake message in an
 * unexpected order MUST abort the handshake with an "unexpected_message"
 * alert." Each message also belongs to one encryption level.
 */
struct tls_message_order_case {
	bool is_server;
	bool cert_requested;
	enum quic_tls_state state;
	enum quic_secret_level level;
	uint8_t msg_type;
	int expected;
};

static const struct tls_message_order_case tls_message_order_cases[] = {
	{ true, false, QUIC_TLS_STATE_WAIT_CLIENT_HELLO, QUIC_SECRET_LEVEL_INITIAL,
	  TLS_HS_CLIENT_HELLO, 0 },
	{ true, false, QUIC_TLS_STATE_WAIT_CLIENT_HELLO, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CLIENT_HELLO, -ENOMSG },
	{ true, false, QUIC_TLS_STATE_WAIT_FINISHED, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CLIENT_HELLO, -ENOMSG },
	{ true, false, QUIC_TLS_STATE_WAIT_FINISHED, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_FINISHED, 0 },
	{ true, false, QUIC_TLS_STATE_WAIT_CERT, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CERTIFICATE, 0 },
	{ true, false, QUIC_TLS_STATE_WAIT_CERT, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_FINISHED, -ENOMSG },
	{ true, false, QUIC_TLS_STATE_WAIT_CERT, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CERTIFICATE_REQUEST, -ENOMSG },
	{ true, false, QUIC_TLS_STATE_WAIT_CERT_VERIFY, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_FINISHED, -ENOMSG },
	{ true, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  TLS_HS_NEW_SESSION_TICKET, -ENOMSG },
	{ true, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  TLS_HS_CLIENT_HELLO, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_INITIAL, QUIC_SECRET_LEVEL_INITIAL,
	  TLS_HS_SERVER_HELLO, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_WAIT_SERVER_HELLO, QUIC_SECRET_LEVEL_INITIAL,
	  TLS_HS_SERVER_HELLO, 0 },
	{ false, false, QUIC_TLS_STATE_WAIT_SERVER_HELLO, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_ENCRYPTED_EXTENSIONS, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_WAIT_ENCRYPTED_EXTENSIONS,
	  QUIC_SECRET_LEVEL_HANDSHAKE, TLS_HS_ENCRYPTED_EXTENSIONS, 0 },
	{ false, false, QUIC_TLS_STATE_WAIT_ENCRYPTED_EXTENSIONS,
	  QUIC_SECRET_LEVEL_INITIAL, TLS_HS_ENCRYPTED_EXTENSIONS, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_WAIT_ENCRYPTED_EXTENSIONS,
	  QUIC_SECRET_LEVEL_HANDSHAKE, TLS_HS_SERVER_HELLO, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_WAIT_CERT, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CERTIFICATE_REQUEST, 0 },
	{ false, true, QUIC_TLS_STATE_WAIT_CERT, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CERTIFICATE_REQUEST, -ENOMSG },
	{ false, true, QUIC_TLS_STATE_WAIT_CERT, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CERTIFICATE, 0 },
	{ false, false, QUIC_TLS_STATE_WAIT_CERT, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CERTIFICATE_VERIFY, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_WAIT_CERT, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_FINISHED, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_WAIT_CERT_VERIFY, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CERTIFICATE, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_WAIT_CERT_VERIFY, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_CERTIFICATE_VERIFY, 0 },
	{ false, false, QUIC_TLS_STATE_WAIT_FINISHED, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_ENCRYPTED_EXTENSIONS, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_WAIT_FINISHED, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_FINISHED, 0 },
	{ false, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  TLS_HS_NEW_SESSION_TICKET, 0 },
	{ false, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_HANDSHAKE,
	  TLS_HS_NEW_SESSION_TICKET, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  TLS_HS_FINISHED, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  TLS_HS_ENCRYPTED_EXTENSIONS, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  TLS_HS_CERTIFICATE, -ENOMSG },
	/* RFC 9001 ch. 4.4: no post-handshake client authentication */
	{ false, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  TLS_HS_CERTIFICATE_REQUEST, -EPROTO },
	{ false, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  TLS_HS_KEY_UPDATE, -ENOMSG },
	{ false, false, QUIC_TLS_STATE_CONNECTED, QUIC_SECRET_LEVEL_APPLICATION,
	  0xfe, -ENOMSG },
};

ZTEST_DEFINE_PARAM_VALUES_ARRAY(tls_message_order_values, tls_message_order_cases);

ZTEST_P(net_socket_quic, test_594_tls_message_order)
{
	const struct tls_message_order_case *tc =
		ZTEST_GET_PARAM_PTR(struct tls_message_order_case);
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_tls_context ctx = { 0 };
	int ret;

	ctx.ep = ep;
	ep->is_server = tc->is_server;
	ctx.server_requested_cert = tc->cert_requested;
	ctx.state = tc->state;

	ret = tls_check_message_order(&ctx, tc->level, tc->msg_type);
	zexpect_equal(ret, tc->expected,
		      "Server %d in state %d, message %u at level %d gave %d",
		      tc->is_server, tc->state, tc->msg_type, tc->level, ret);
}

ZTEST_INSTANTIATE_TEST_SUITE_P(cases, net_socket_quic, test_594_tls_message_order,
			       tls_message_order_values);

/* After the handshake, a client refuses a Finished and a CertificateRequest
 * in a 1-RTT packet (RFC 8446 ch. 4, RFC 9001 ch. 4.4) and stays connected.
 */
ZTEST(net_socket_quic, test_595_tls_handshake_message_after_handshake)
{
	static const struct {
		uint8_t msg_type;
		uint64_t close_code;
	} cases[] = {
		{ TLS_HS_FINISHED,
		  QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_UNEXPECTED_MESSAGE },
		{ TLS_HS_CERTIFICATE_REQUEST, QUIC_ERROR_PROTOCOL_VIOLATION },
	};
	uint8_t payload[3 + 4 + 32];
	bool ack_only = false;
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		struct quic_endpoint *ep = reset_test_ep(&test_ep_a);

		memset(payload, 0, sizeof(payload));
		payload[0] = QUIC_FRAME_TYPE_CRYPTO;
		payload[1] = 0x00;
		payload[2] = sizeof(payload) - 3U;
		payload[3] = cases[i].msg_type;
		sys_put_be24(sizeof(payload) - 7U, &payload[4]);

		ep->crypto.initial.initialized = true;
		ep->crypto.tls.is_initialized = true;
		ep->crypto.tls.ep = ep;
		ep->crypto.tls.state = QUIC_TLS_STATE_CONNECTED;
		ep->crypto.rx_buf_level = QUIC_SECRET_LEVEL_APPLICATION;
		quic_test_crypto_close_code = UINT64_MAX;

		ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
						 payload, sizeof(payload), sizeof(payload),
						 &ack_only);

		zexpect_true(ret < 0, "Case %zu: message %u was accepted (%d)",
			     i, cases[i].msg_type, ret);
		zexpect_equal(quic_test_crypto_close_code, cases[i].close_code,
			      "Case %zu: message %u closed with 0x%" PRIx64 ", expected 0x%" PRIx64,
			      i, cases[i].msg_type, quic_test_crypto_close_code,
			      cases[i].close_code);
		zexpect_equal(ep->crypto.tls.state, QUIC_TLS_STATE_CONNECTED,
			      "Case %zu: TLS state changed to %d", i, ep->crypto.tls.state);
		zexpect_false(ep->crypto.tls.server_requested_cert,
			      "Case %zu: a client certificate is now requested", i);
	}
}

/* The error code the client closes the connection with when the server
 * replies with EncryptedExtensions that it must refuse.
 */
ZTEST(net_socket_quic, test_615_refused_encrypted_extensions_close_code)
{
	static const uint8_t alpn_h3[] = {
		0x00, 0x09,
		0x00, TLS_EXT_ALPN, 0x00, 0x05,
		0x00, 0x03, 0x02, 'h', '3',
	};
	static const uint8_t early_data[] = {
		0x00, 0x04,
		0x00, TLS_EXT_EARLY_DATA, 0x00, 0x00,
	};
	static const struct {
		const uint8_t *msg;
		size_t len;
		const char *offered;
		uint64_t close_code;
		const char *what;
	} cases[] = {
		{ alpn_h3, sizeof(alpn_h3), NULL,
		  QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_UNSUPPORTED_EXTENSION,
		  "an unsolicited ALPN extension" },
		{ alpn_h3, sizeof(alpn_h3), "echo",
		  QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_NO_APPLICATION_PROTOCOL,
		  "a protocol that was not offered" },
		{ early_data, sizeof(early_data), NULL,
		  QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_UNSUPPORTED_EXTENSION,
		  "an unsolicited early_data extension" },
	};
	uint8_t payload[3 + 4 + 32];
	bool ack_only = false;
	int ret;

	ARRAY_FOR_EACH(cases, i) {
		struct quic_endpoint *ep = reset_test_ep(&test_ep_a);

		zassert_true(cases[i].len <= sizeof(payload) - 7U, "Case %zu is too long", i);

		payload[0] = QUIC_FRAME_TYPE_CRYPTO;
		payload[1] = 0x00;
		payload[2] = 4U + cases[i].len;
		payload[3] = TLS_HS_ENCRYPTED_EXTENSIONS;
		sys_put_be24(cases[i].len, &payload[4]);
		memcpy(&payload[7], cases[i].msg, cases[i].len);

		ep->crypto.initial.initialized = true;
		ep->crypto.handshake.initialized = true;
		ep->crypto.tls.is_initialized = true;
		ep->crypto.tls.ep = ep;
		ep->crypto.tls.state = QUIC_TLS_STATE_WAIT_ENCRYPTED_EXTENSIONS;
		ep->crypto.tls.options.alpn_list[0] = cases[i].offered;
		ep->crypto.rx_buf_level = QUIC_SECRET_LEVEL_HANDSHAKE;
		quic_test_crypto_close_code = UINT64_MAX;

		ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_HANDSHAKE,
						 payload, 7U + cases[i].len,
						 7U + cases[i].len, &ack_only);

		zexpect_true(ret < 0, "Reply with %s was accepted (%d)", cases[i].what, ret);
		zexpect_equal(quic_test_crypto_close_code, cases[i].close_code,
			      "Reply with %s closed with 0x%" PRIx64 ", expected 0x%" PRIx64,
			      cases[i].what, quic_test_crypto_close_code,
			      cases[i].close_code);
	}
}

ZTEST(net_socket_quic, test_465_external_psk_handshake_can_exchange_data)
{
	int ret;

	Z_TEST_SKIP_IFNDEF(MBEDTLS_SSL_HANDSHAKE_WITH_PSK_ENABLED);

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	quic_server_and_client_with_psk(LOCAL_ADDR_IPV4_STR3, REMOTE_ADDR_IPV4_STR3);
}

ZTEST(net_socket_quic, test_466_session_ticket_resumption_round_trips_0rtt_policy)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	quic_server_and_client_with_session_resumption(LOCAL_ADDR_IPV4_STR3,
							 REMOTE_ADDR_IPV4_STR3,
							 4096U);
}

ZTEST(net_socket_quic, test_467_session_ticket_resumption_round_trips_disabled_0rtt_policy)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	quic_server_and_client_with_session_resumption(LOCAL_ADDR_IPV4_STR3,
							 REMOTE_ADDR_IPV4_STR3,
							 0U);
}

ZTEST(net_socket_quic, test_468_resumed_transport_params_reject_lower_early_data_limits)
{
	static const uint8_t original_dcid[] = {
		0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
	};
	static const uint8_t initial_scid[] = {
		0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
	};
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	size_t pos = 0;
	int ret;

	ep->is_server = false;
	ep->crypto.tls.is_initialized = true;
	ep->crypto.tls.session_state_valid = true;
	ep->crypto.tls.early_data_accepted = true;
	ep->crypto.tls.session_state.transport_params.valid = true;
	ep->crypto.tls.session_state.transport_params.initial_max_data = 4096U;
	ep->crypto.tls.session_state.transport_params.initial_max_stream_data_bidi_local = 2048U;
	ep->crypto.tls.session_state.transport_params.initial_max_stream_data_bidi_remote = 2048U;
	ep->crypto.tls.session_state.transport_params.initial_max_stream_data_uni = 1024U;
	ep->crypto.tls.session_state.transport_params.initial_max_streams_bidi = 4U;
	ep->crypto.tls.session_state.transport_params.initial_max_streams_uni = 4U;
	ep->token.client_initial_dcid_len = sizeof(original_dcid);
	memcpy(ep->token.client_initial_dcid, original_dcid, sizeof(original_dcid));
	ep->peer_cid_len = sizeof(initial_scid);
	memcpy(ep->peer_cid, initial_scid, sizeof(initial_scid));

	pos += append_cid_transport_param(&ep->crypto.tls.peer_tp[pos],
					  sizeof(ep->crypto.tls.peer_tp) - pos,
					  QUIC_ORIGINAL_DESTINATION_CONNECTION_ID,
					  original_dcid, sizeof(original_dcid));
	pos += append_cid_transport_param(&ep->crypto.tls.peer_tp[pos],
					  sizeof(ep->crypto.tls.peer_tp) - pos,
					  QUIC_INITIAL_SOURCE_CONNECTION_ID,
					  initial_scid, sizeof(initial_scid));
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_DATA, 2048U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL, 2048U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE, 2048U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAM_DATA_UNI, 1024U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAMS_BIDI, 4U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAMS_UNI, 4U);
	ep->crypto.tls.peer_tp_len = pos;

	ret = parse_peer_transport_params(ep);
	zassert_equal(ret, -EPROTO,
		      "Lower resumed early-data transport params must fail (%d)", ret);
}

ZTEST(net_socket_quic, test_469_resumed_transport_params_accept_equal_or_larger_limits)
{
	static const uint8_t original_dcid[] = {
		0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
	};
	static const uint8_t initial_scid[] = {
		0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
	};
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	size_t pos = 0;
	int ret;

	ep->is_server = false;
	ep->crypto.tls.is_initialized = true;
	ep->crypto.tls.session_state_valid = true;
	ep->crypto.tls.early_data_accepted = true;
	ep->crypto.tls.session_state.transport_params.valid = true;
	ep->crypto.tls.session_state.transport_params.initial_max_data = 2048U;
	ep->crypto.tls.session_state.transport_params.initial_max_stream_data_bidi_local = 1024U;
	ep->crypto.tls.session_state.transport_params.initial_max_stream_data_bidi_remote = 1024U;
	ep->crypto.tls.session_state.transport_params.initial_max_stream_data_uni = 512U;
	ep->crypto.tls.session_state.transport_params.initial_max_streams_bidi = 2U;
	ep->crypto.tls.session_state.transport_params.initial_max_streams_uni = 2U;
	ep->token.client_initial_dcid_len = sizeof(original_dcid);
	memcpy(ep->token.client_initial_dcid, original_dcid, sizeof(original_dcid));
	ep->peer_cid_len = sizeof(initial_scid);
	memcpy(ep->peer_cid, initial_scid, sizeof(initial_scid));

	pos += append_cid_transport_param(&ep->crypto.tls.peer_tp[pos],
					  sizeof(ep->crypto.tls.peer_tp) - pos,
					  QUIC_ORIGINAL_DESTINATION_CONNECTION_ID,
					  original_dcid, sizeof(original_dcid));
	pos += append_cid_transport_param(&ep->crypto.tls.peer_tp[pos],
					  sizeof(ep->crypto.tls.peer_tp) - pos,
					  QUIC_INITIAL_SOURCE_CONNECTION_ID,
					  initial_scid, sizeof(initial_scid));
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_DATA, 4096U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL, 1024U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE, 2048U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAM_DATA_UNI, 1024U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAMS_BIDI, 3U);
	pos += append_varint_transport_param(&ep->crypto.tls.peer_tp[pos],
					     sizeof(ep->crypto.tls.peer_tp) - pos,
					     QUIC_INITIAL_MAX_STREAMS_UNI, 4U);
	ep->crypto.tls.peer_tp_len = pos;

	ret = parse_peer_transport_params(ep);
	zassert_ok(ret, "Equal or larger resumed early-data transport params must pass (%d)",
		   ret);
	zassert_true(ep->peer_params.parsed, "Peer transport params should be marked parsed");
	zassert_equal(ep->tx_fc.max_data, 4096U,
		      "Expected parsed initial_max_data to update connection flow control");
}

#define LOCAL_ADDR_IPV4_STR4 "127.0.0.1:54324"
#define REMOTE_ADDR_IPV4_STR4 "127.0.0.1:19996"

/* Test 470: Connection statistics are updated for successful traffic */
ZTEST(net_socket_quic, test_470_connection_statistics_track_traffic)
{
	static uint8_t tx_buf[SMALL_BUF_SIZE];
	static uint8_t rx_buf[SMALL_BUF_SIZE];
	struct net_stats_quic client_stats;
	struct net_stats_quic server_stats;
	struct net_stats_quic_global stats_before;
	struct net_stats_quic_global stats_after;
#if defined(CONFIG_QUIC_STATS_HISTORY)
	struct quic_closed_stats_snapshot closed_before;
	struct quic_closed_stats_snapshot closed_after;
	const struct quic_closed_context_stats *closed_client;
	const struct quic_closed_context_stats *closed_server;
	int closed_baseline_id;
	size_t closed_count;
#endif
	int ret;

	memset(tx_buf, 0x5a, sizeof(tx_buf));
	memset(rx_buf, 0, sizeof(rx_buf));
	memset(&client_stats, 0, sizeof(client_stats));
	memset(&server_stats, 0, sizeof(server_stats));
	copy_quic_global_stats(&stats_before);
#if defined(CONFIG_QUIC_STATS_HISTORY)
	copy_quic_closed_context_stats(&closed_before);
	closed_baseline_id = max_quic_closed_context_id(&closed_before);
#endif

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	quic_server_and_client_with_stats(LOCAL_ADDR_IPV4_STR4, REMOTE_ADDR_IPV4_STR4,
					  tx_buf, sizeof(tx_buf),
					  rx_buf, sizeof(rx_buf),
					  sizeof(tx_buf),
					  0,
					  &client_stats, &server_stats);
	copy_quic_global_stats(&stats_after);
#if defined(CONFIG_QUIC_STATS_HISTORY)
	copy_quic_closed_context_stats(&closed_after);
#endif

	zassert_true(client_stats.handshake_init_tx > 0,
		     "Client handshake_init_tx not updated");
	zassert_true(client_stats.handshake_resp_rx > 0,
		     "Client handshake_resp_rx not updated");
	zassert_true(client_stats.valid_tx > 0,
		     "Client valid_tx not updated");
	zassert_true(client_stats.valid_rx > 0,
		     "Client valid_rx not updated");
	assert_quic_stats_no_errors(&client_stats, "client");

	zassert_true(server_stats.handshake_init_rx > 0,
		     "Server handshake_init_rx not updated");
	zassert_true(server_stats.handshake_resp_tx > 0,
		     "Server handshake_resp_tx not updated");
	zassert_true(server_stats.valid_tx > 0,
		     "Server valid_tx not updated");
	zassert_true(server_stats.valid_rx > 0,
		     "Server valid_rx not updated");
	assert_quic_stats_no_errors(&server_stats, "server");
	zassert_equal(stats_after.connections_opened - stats_before.connections_opened, 3U,
		      "Expected listener, client, and accepted server connection opens");
#if defined(CONFIG_QUIC_STATS_HISTORY)
	closed_count = wait_new_quic_closed_contexts(&closed_after, closed_baseline_id, 2U);
	zassert_equal(closed_count, 2U,
		      "Expected only client and accepted server contexts in closed stats history");

	closed_client = find_new_quic_closed_context_stats(&closed_after, closed_baseline_id, false,
							       19996U, 54324U);
	zassert_not_null(closed_client, "Missing closed client stats entry");
	zassert_true(closed_client->duration_ms > 0U, "Closed client lifetime was not tracked");
	zassert_true(closed_client->stats.valid_tx > 0U, "Closed client valid_tx missing");
	zassert_true(closed_client->stats.valid_rx > 0U, "Closed client valid_rx missing");
	assert_quic_stats_no_errors(&closed_client->stats, "closed client");

	closed_server = find_new_quic_closed_context_stats(&closed_after, closed_baseline_id, true,
							       54324U, 19996U);
	zassert_not_null(closed_server, "Missing closed server stats entry");
	zassert_true(closed_server->duration_ms > 0U, "Closed server lifetime was not tracked");
	zassert_true(closed_server->stats.valid_tx > 0U, "Closed server valid_tx missing");
	zassert_true(closed_server->stats.valid_rx > 0U, "Closed server valid_rx missing");
	assert_quic_stats_no_errors(&closed_server->stats, "closed server");
#endif
}

static struct quic_endpoint *quic_test_sock_endpoint(int sock)
{
	struct quic_context *ctx;
	struct quic_endpoint *ep;

	ctx = quic_get_context(sock);
	zassert_not_null(ctx, "Failed to get QUIC context for socket %d", sock);
	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	zassert_not_null(ep, "Failed to get QUIC endpoint for socket %d", sock);

	return ep;
}

static void quic_test_echo_round(int stream_sock, const uint8_t *tx, size_t tx_len,
				 uint8_t *rx, size_t rx_size)
{
	struct zsock_pollfd pfd = {
		.fd = stream_sock,
		.events = ZSOCK_POLLIN,
	};
	size_t rcvd = 0;
	int ret;

	ret = quic_test_send_all(stream_sock, tx, tx_len);
	zassert_ok(ret, "Failed to send data (%d)", ret);

	while (rcvd < tx_len) {
		pfd.revents = 0;

		ret = zsock_poll(&pfd, 1, POLL_TIMEOUT_MS);
		zassert_true(ret > 0, "Poll failed or timed out (%d)",
			     ret < 0 ? -errno : 0);

		ret = zsock_recv(stream_sock, rx + rcvd, rx_size - rcvd, 0);
		zassert_true(ret > 0, "Failed to receive data (%d)", -errno);
		rcvd += ret;
	}

	zassert_equal(rcvd, tx_len, "Echo length mismatch");
	zassert_mem_equal(tx, rx, tx_len, "Echo payload mismatch");
}

/* Test 471: RFC 9001 Section 6 key update. The client initiates an update,
 * data still flows in both directions afterwards, the server follows to the
 * new phase, and repeated updates keep working.
 */
ZTEST(net_socket_quic, test_471_key_update_round_trips)
{
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
	};
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	static const char * const alpn_list[] = {
		"test-quic",
		NULL
	};
	static uint8_t tx_buf[] = "Hello across a key update!";
	static uint8_t rx_buf[64];
	struct quic_endpoint *client_ep;
	struct quic_endpoint *server_ep;
	int server_sock, client_sock, client_stream_sock, server_stream_sock;
	int server_connected_sock;
	k_tid_t tid;
	int ret;

	static K_THREAD_STACK_DEFINE(server_ku_thread_stack, STACK_SIZE);
	static struct k_thread server_ku_thread_data;
	static struct config server_ku_data;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set packet drop ratio (%d)", ret);

	ret = k_sem_init(&server_ku_data.sem, 0, 1);
	zassert_ok(ret, "Failed to initialize semaphore (%d)", ret);

	ret = net_ipaddr_parse(LOCAL_ADDR_IPV4_STR4, strlen(LOCAL_ADDR_IPV4_STR4),
			       (struct net_sockaddr *)&server_addr);
	zassert_true(ret, "Failed to parse server IP address");

	ret = net_ipaddr_parse(REMOTE_ADDR_IPV4_STR4, strlen(REMOTE_ADDR_IPV4_STR4),
			       (struct net_sockaddr *)&client_addr);
	zassert_true(ret, "Failed to parse client IP address");

	prepare_quic_socket(&server_sock, NULL,
			    (const struct net_sockaddr *)&server_addr);
	prepare_quic_socket(&client_sock,
			    (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	zassert_true(server_sock >= 0, "Failed to create server socket");
	zassert_true(client_sock >= 0, "Failed to create client socket");

	setup_quic_certs(server_sock, server_sec_tags, ARRAY_SIZE(server_sec_tags));
	setup_alpn(server_sock, alpn_list, ARRAY_SIZE(alpn_list));

	server_ku_data.sock = server_sock;
	server_ku_data.counter = 1;
	server_ku_data.error = 0;
	server_ku_data.connected_sock = -1;
	server_ku_data.stream_recv_sock = -1;
	server_ku_data.accept_delay_ms = 0;
	server_ku_data.test_done = false;

	tid = k_thread_create(&server_ku_thread_data, server_ku_thread_stack,
			      K_THREAD_STACK_SIZEOF(server_ku_thread_stack),
			      server_thread, &server_ku_data, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		k_thread_name_set(&server_ku_thread_data, "quic_srv_ku");
	}

	k_thread_start(tid);

	ret = k_sem_take(&server_ku_data.sem, K_FOREVER);
	zassert_ok(ret, "Failed to take semaphore (%d)", ret);

	setup_quic_certs(client_sock, client_sec_tags, ARRAY_SIZE(client_sec_tags));
	setup_alpn(client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	client_stream_sock = quic_stream_open(client_sock, QUIC_STREAM_CLIENT,
					      QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(client_stream_sock >= 0, "Failed to open client stream (%d)",
		     client_stream_sock);

	/* Generation 0 exchange, both phases 0 */
	quic_test_echo_round(client_stream_sock, tx_buf, sizeof(tx_buf),
			     rx_buf, sizeof(rx_buf));

	client_ep = quic_test_sock_endpoint(client_sock);
	zassert_true(client_ep->crypto.ku.initialized,
		     "Key update state not initialized after handshake");
	zassert_equal(client_ep->crypto.ku.tx_phase, 0U, "Unexpected initial TX phase");
	zassert_equal(client_ep->crypto.ku.rx_phase, 0U, "Unexpected initial RX phase");

	for (int round = 1; round <= 3; round++) {
		uint8_t expected_phase = round & 1;

		/* Let in-flight acknowledgements drain so the RX thread is
		 * not sending with the TX key the update replaces.
		 */
		k_msleep(50);

		ret = quic_endpoint_initiate_key_update(client_ep);
		zassert_ok(ret, "Failed to initiate key update %d (%d)", round, ret);
		zassert_equal(client_ep->crypto.ku.tx_phase, expected_phase,
			      "TX phase did not flip on update %d", round);

		/* RFC 9001 Section 6.1: no new update until the peer caught
		 * up with this one.
		 */
		ret = quic_endpoint_initiate_key_update(client_ep);
		zassert_equal(ret, -EBUSY,
			      "Second initiate before completion returned %d", ret);

		quic_test_echo_round(client_stream_sock, tx_buf, sizeof(tx_buf),
				     rx_buf, sizeof(rx_buf));

		/* The echo came back protected with the server's updated
		 * keys, so receiving it means our RX side followed.
		 */
		zassert_equal(client_ep->crypto.ku.rx_phase, expected_phase,
			      "RX phase did not follow on update %d", round);
	}

	server_ku_data.test_done = true;

	ret = zsock_close(client_stream_sock);
	zassert_equal(ret, 0, "Failed to close client stream (%d)", ret);

	ret = k_thread_join(&server_ku_thread_data, K_MSEC(500));
	zassert_equal(ret, 0, "Cannot join thread (%d)", ret);

	zassert_equal(server_ku_data.error, 0, "Server thread reported error (%d)",
		      server_ku_data.error);

	server_connected_sock = server_ku_data.connected_sock;
	zassert_true(server_connected_sock >= 0, "Invalid connected socket (%d)",
		     server_connected_sock);

	/* The server followed the client through every update */
	server_ep = quic_test_sock_endpoint(server_connected_sock);
	zassert_equal(server_ep->crypto.ku.tx_phase, 1U,
		      "Server TX phase did not follow the updates");
	zassert_equal(server_ep->crypto.ku.rx_phase, 1U,
		      "Server RX phase did not follow the updates");

	server_stream_sock = server_ku_data.stream_recv_sock;
	zassert_true(server_stream_sock >= 0, "Invalid server stream socket (%d)",
		     server_stream_sock);

	ret = quic_stream_close(server_stream_sock);
	zassert_equal(ret, 0, "Failed to close server stream %d (%d)",
		      server_stream_sock, ret);

	ret = quic_connection_close(server_connected_sock);
	zassert_equal(ret, 0, "Failed to close server connection %d (%d)",
		      server_connected_sock, ret);

	ret = quic_connection_close(client_sock);
	zassert_equal(ret, 0, "Failed to close client connection (%d)", ret);

	ret = quic_connection_close(server_sock);
	zassert_equal(ret, 0, "Failed to close server connection (%d)", ret);
}

/* Test 472: a key update cannot start before the handshake has produced
 * application keys.
 */
ZTEST(net_socket_quic, test_472_key_update_requires_application_keys)
{
	struct quic_endpoint *ep;
	int ret, sock;

	sock = quic_connection_open((struct net_sockaddr *)&remote_addr_ipv4,
				    (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(sock >= 0, "Failed to open QUIC connection (%d)", sock);

	ep = quic_test_sock_endpoint(sock);

	ret = quic_endpoint_initiate_key_update(ep);
	zassert_equal(ret, -ENOTCONN,
		      "Key update before handshake returned %d", ret);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Failed to close connection (%d)", ret);
}

/* Give the endpoint 1-RTT keys and key update state derived from a known
 * secret, as the TLS secret callback would after a real handshake.
 */
static void quic_test_setup_app_keys(struct quic_endpoint *ep,
				     const uint8_t *secret, size_t secret_len)
{
	struct quic_key_update *ku = &ep->crypto.ku;

	memset(ep, 0, sizeof(*ep));

	/* Model an endpoint whose handshake is confirmed: quic_ku_advance_tx()
	 * takes send_lock, and the receive path only rotates keys once the
	 * handshake is confirmed.
	 */
	k_mutex_init(&ep->send_lock);
	ep->handshake_confirmed = true;

	zassert_true(quic_setup_ciphers_ex(&ep->crypto.application.rx,
					   PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM,
					   secret, secret_len),
		     "Failed to set up RX ciphers");
	zassert_true(quic_setup_ciphers_ex(&ep->crypto.application.tx,
					   PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM,
					   secret, secret_len),
		     "Failed to set up TX ciphers");
	ep->crypto.application.initialized = true;

	memcpy(ku->rx_secret, secret, secret_len);
	memcpy(ku->tx_secret, secret, secret_len);
	ku->secret_len = secret_len;
	ku->hash_alg = PSA_ALG_SHA_256;
	ku->cipher_algo = QUIC_CIPHER_AES_128_GCM;
	ku->rx_phase_first_pn = UINT64_MAX;
	ku->initialized = true;
}

/* Build a protected 1-RTT packet the way a peer would: payload protection
 * from the given generation's keys, header protection always from the
 * original one (the HP key never rotates, RFC 9001 Section 6).
 */
static size_t quic_test_build_1rtt_packet(struct quic_pp_cipher *pp,
					  struct quic_hp_cipher *hp,
					  uint64_t pn, bool phase,
					  const uint8_t *payload, size_t payload_len,
					  uint8_t *out, size_t out_size)
{
	const size_t pn_offset = 1;
	const size_t pn_len = 2;
	size_t header_len = pn_offset + pn_len;
	size_t ct_len = 0;
	int ret;

	out[0] = 0x40 | (phase ? QUIC_SHORT_KEY_PHASE_MASK : 0) | (pn_len - 1);
	out[1] = (pn >> 8) & 0xFF;
	out[2] = pn & 0xFF;

	ret = quic_encrypt_payload(pp, pn, out, header_len,
				   payload, payload_len,
				   &out[header_len], out_size - header_len,
				   &ct_len);
	zassert_ok(ret, "Failed to encrypt payload (%d)", ret);

	ret = quic_encrypt_header(out, header_len + ct_len, pn_offset, pn_len,
				  hp->key_id, hp->cipher_algo);
	zassert_ok(ret, "Failed to protect header (%d)", ret);

	return header_len + ct_len;
}

static void quic_test_destroy_ciphers(struct quic_ciphers *ciphers)
{
	if (ciphers->hp.initialized) {
		psa_destroy_key(ciphers->hp.key_id);
		ciphers->hp.initialized = false;
	}

	if (ciphers->pp.initialized) {
		psa_destroy_key(ciphers->pp.key_id);
		ciphers->pp.initialized = false;
	}
}

/* Test 473: after a peer-initiated key update commits, a reordered packet
 * from before the update still decrypts with the retained
 * previous-generation keys and does not disturb the new phase.
 */
ZTEST(net_socket_quic, test_473_key_update_keeps_previous_generation_keys)
{
	static const uint8_t secret[32] = {
		0x3a, 0x5c, 0x11, 0xe9, 0x27, 0x80, 0x4d, 0xb2,
		0x66, 0x0f, 0xc4, 0x39, 0x9d, 0x71, 0x28, 0x5e,
		0xaa, 0x13, 0xf6, 0x42, 0x8b, 0xd0, 0x37, 0x6c,
		0x91, 0x2e, 0x58, 0xc7, 0x04, 0xbf, 0x6a, 0xd5,
	};
	static const uint8_t msg0[16] = "generation zero";
	static const uint8_t msg1[16] = "generation one.";
	struct quic_endpoint *ep = &test_ep_a;
	struct quic_ciphers peer_gen0 = { 0 };
	struct quic_ciphers peer_gen1 = { 0 };
	struct quic_decrypted_packet result;
	uint8_t s1[QUIC_HASH_MAX_LEN];
	uint8_t packet[128];
	uint8_t plaintext[128];
	size_t len;
	int ret;

	quic_test_setup_app_keys(ep, secret, sizeof(secret));

	zassert_true(quic_setup_ciphers_ex(&peer_gen0, PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM,
					   secret, sizeof(secret)),
		     "Failed to set up peer generation 0 ciphers");

	ret = quic_ku_next_secret(&ep->crypto.ku, secret, s1);
	zassert_ok(ret, "Failed to derive the next-generation secret (%d)", ret);

	zassert_true(quic_setup_ciphers_ex(&peer_gen1, PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM,
					   s1, sizeof(secret)),
		     "Failed to set up peer generation 1 ciphers");

	/* Plain generation 0 packet */
	len = quic_test_build_1rtt_packet(&peer_gen0.pp, &peer_gen0.hp, 1, false,
					  msg0, sizeof(msg0),
					  packet, sizeof(packet));
	ret = quic_decrypt_packet(ep, packet, len, 1, QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext), &result);
	zassert_ok(ret, "Failed to decrypt generation 0 packet (%d)", ret);
	zassert_mem_equal(result.payload, msg0, sizeof(msg0),
			  "Generation 0 payload mismatch");

	/* The peer initiates a key update: flipped phase bit, generation 1
	 * payload keys, unchanged header protection.
	 */
	len = quic_test_build_1rtt_packet(&peer_gen1.pp, &peer_gen0.hp, 5, true,
					  msg1, sizeof(msg1),
					  packet, sizeof(packet));
	ret = quic_decrypt_packet(ep, packet, len, 1, QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext), &result);
	zassert_ok(ret, "Failed to decrypt generation 1 packet (%d)", ret);
	zassert_mem_equal(result.payload, msg1, sizeof(msg1),
			  "Generation 1 payload mismatch");
	zassert_equal(ep->crypto.ku.rx_phase, 1U, "RX phase did not advance");
	zassert_equal(ep->crypto.ku.tx_phase, 1U, "TX keys did not follow the peer");
	zassert_equal(ep->crypto.ku.rx_phase_first_pn, 5U,
		      "Wrong first packet number for the new phase");
	zassert_true(ep->crypto.ku.prev_rx_pp.initialized,
		     "Previous-generation keys were not kept");

	/* A generation 0 packet reordered to after the update */
	len = quic_test_build_1rtt_packet(&peer_gen0.pp, &peer_gen0.hp, 2, false,
					  msg0, sizeof(msg0),
					  packet, sizeof(packet));
	ret = quic_decrypt_packet(ep, packet, len, 1, QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext), &result);
	zassert_ok(ret, "Failed to decrypt reordered previous-generation packet (%d)",
		   ret);
	zassert_mem_equal(result.payload, msg0, sizeof(msg0),
			  "Previous-generation payload mismatch");
	zassert_equal(ep->crypto.ku.rx_phase, 1U,
		      "A reordered old packet must not change the phase");
	zassert_equal(ep->crypto.ku.rx_phase_first_pn, 5U,
		      "A reordered old packet must not move the phase boundary");

	quic_test_destroy_ciphers(&peer_gen0);
	quic_test_destroy_ciphers(&peer_gen1);
	quic_crypto_context_destroy(&ep->crypto.application);
	quic_key_update_destroy(&ep->crypto.ku);
}

/* Test 474: a forged key phase flip fails the trial decrypt and leaves the
 * whole key update state untouched, while the derived candidate keys are
 * retained (RFC 9001 Section 6.3) and used when the real update arrives.
 */
ZTEST(net_socket_quic, test_474_forged_key_phase_flip_leaves_state_untouched)
{
	static const uint8_t secret[32] = {
		0xd5, 0x6a, 0xbf, 0x04, 0xc7, 0x58, 0x2e, 0x91,
		0x6c, 0x37, 0xd0, 0x8b, 0x42, 0xf6, 0x13, 0xaa,
		0x5e, 0x28, 0x71, 0x9d, 0x39, 0xc4, 0x0f, 0x66,
		0xb2, 0x4d, 0x80, 0x27, 0xe9, 0x11, 0x5c, 0x3a,
	};
	static const uint8_t msg0[16] = "generation zero";
	static const uint8_t msg1[16] = "generation one.";
	struct quic_endpoint *ep = &test_ep_a;
	struct quic_ciphers peer_gen0 = { 0 };
	struct quic_ciphers peer_gen1 = { 0 };
	struct quic_decrypted_packet result;
	uint8_t rx_secret_snapshot[QUIC_HASH_MAX_LEN];
	uint8_t s1[QUIC_HASH_MAX_LEN];
	uint8_t packet[128];
	uint8_t plaintext[128];
	size_t len;
	int ret;

	quic_test_setup_app_keys(ep, secret, sizeof(secret));

	zassert_true(quic_setup_ciphers_ex(&peer_gen0, PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM,
					   secret, sizeof(secret)),
		     "Failed to set up peer generation 0 ciphers");

	ret = quic_ku_next_secret(&ep->crypto.ku, secret, s1);
	zassert_ok(ret, "Failed to derive the next-generation secret (%d)", ret);

	zassert_true(quic_setup_ciphers_ex(&peer_gen1, PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM,
					   s1, sizeof(secret)),
		     "Failed to set up peer generation 1 ciphers");

	len = quic_test_build_1rtt_packet(&peer_gen0.pp, &peer_gen0.hp, 1, false,
					  msg0, sizeof(msg0),
					  packet, sizeof(packet));
	ret = quic_decrypt_packet(ep, packet, len, 1, QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext), &result);
	zassert_ok(ret, "Failed to decrypt generation 0 packet (%d)", ret);

	memcpy(rx_secret_snapshot, ep->crypto.ku.rx_secret,
	       sizeof(rx_secret_snapshot));

	/* Forged flip: the phase bit is set but the payload is still
	 * protected with generation 0 keys, so the trial decrypt with the
	 * generation 1 keys must fail.
	 */
	len = quic_test_build_1rtt_packet(&peer_gen0.pp, &peer_gen0.hp, 6, true,
					  msg0, sizeof(msg0),
					  packet, sizeof(packet));
	ret = quic_decrypt_packet(ep, packet, len, 1, QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext), &result);
	zassert_equal(ret, -EBADMSG, "Forged phase flip must fail AEAD (%d)", ret);
	zassert_equal(ep->crypto.ku.rx_phase, 0U,
		      "A failed trial must not change the RX phase");
	zassert_equal(ep->crypto.ku.tx_phase, 0U,
		      "A failed trial must not change the TX phase");
	zassert_false(ep->crypto.ku.prev_rx_pp.initialized,
		      "A failed trial must not shift the generations");
	zassert_true(ep->crypto.ku.next_rx_pp.initialized,
		     "The derived candidate keys should be retained");
	zassert_mem_equal(ep->crypto.ku.rx_secret, rx_secret_snapshot,
			  sizeof(rx_secret_snapshot),
			  "A failed trial must not advance the RX secret");

	/* The real update commits with the retained candidate keys */
	len = quic_test_build_1rtt_packet(&peer_gen1.pp, &peer_gen0.hp, 6, true,
					  msg1, sizeof(msg1),
					  packet, sizeof(packet));
	ret = quic_decrypt_packet(ep, packet, len, 1, QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext), &result);
	zassert_ok(ret, "Failed to decrypt the real generation 1 packet (%d)", ret);
	zassert_mem_equal(result.payload, msg1, sizeof(msg1),
			  "Generation 1 payload mismatch");
	zassert_equal(ep->crypto.ku.rx_phase, 1U, "RX phase did not advance");
	zassert_false(ep->crypto.ku.next_rx_pp.initialized,
		      "The candidate keys must be consumed on commit");

	quic_test_destroy_ciphers(&peer_gen0);
	quic_test_destroy_ciphers(&peer_gen1);
	quic_crypto_context_destroy(&ep->crypto.application);
	quic_key_update_destroy(&ep->crypto.ku);
}

/* Test 475: a peer must not initiate a key update before the handshake is
 * confirmed (RFC 9001 Section 6.1). A phase flip received while the handshake
 * is not yet confirmed is rejected without rotating either the receive or the
 * send keys, so the connection can be closed with KEY_UPDATE_ERROR.
 */
ZTEST(net_socket_quic, test_475_key_update_before_handshake_confirmed_is_rejected)
{
	static const uint8_t secret[32] = {
		0x27, 0x6b, 0xd4, 0x0a, 0x8f, 0x13, 0xc9, 0x52,
		0xe0, 0x7d, 0x31, 0xaa, 0x64, 0xb8, 0x1f, 0x46,
		0x9c, 0x02, 0xf5, 0x7e, 0x38, 0xd1, 0x6a, 0x23,
		0xbc, 0x49, 0x85, 0x0e, 0x71, 0xa6, 0x5d, 0xf2,
	};
	static const uint8_t msg[16] = "premature updte";
	struct quic_endpoint *ep = &test_ep_a;
	struct quic_ciphers peer_gen0 = { 0 };
	struct quic_ciphers peer_gen1 = { 0 };
	struct quic_decrypted_packet result;
	uint8_t s1[QUIC_HASH_MAX_LEN];
	uint8_t packet[128];
	uint8_t plaintext[128];
	uint8_t rx_phase_before;
	uint8_t tx_phase_before;
	size_t len;
	int ret;

	quic_test_setup_app_keys(ep, secret, sizeof(secret));

	/* Model a connection whose handshake is not yet confirmed. */
	ep->handshake_confirmed = false;
	rx_phase_before = ep->crypto.ku.rx_phase;
	tx_phase_before = ep->crypto.ku.tx_phase;

	/* Header protection never rotates; payload protection uses the next
	 * generation, and the key phase bit is flipped: a key update.
	 */
	zassert_true(quic_setup_ciphers_ex(&peer_gen0, PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM,
					   secret, sizeof(secret)),
		     "Failed to set up peer generation 0 ciphers");

	ret = quic_ku_next_secret(&ep->crypto.ku, secret, s1);
	zassert_ok(ret, "Failed to derive the next-generation secret (%d)", ret);

	zassert_true(quic_setup_ciphers_ex(&peer_gen1, PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM,
					   s1, sizeof(secret)),
		     "Failed to set up peer generation 1 ciphers");

	len = quic_test_build_1rtt_packet(&peer_gen1.pp, &peer_gen0.hp, 1, true,
					  msg, sizeof(msg), packet, sizeof(packet));

	ret = quic_decrypt_packet(ep, packet, len, 1, QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext), &result);
	zassert_equal(ret, -EPROTO,
		      "A pre-confirmation key update must be rejected (%d)", ret);
	zassert_equal(ep->crypto.ku.rx_phase, rx_phase_before,
		      "The RX phase must not rotate before handshake confirmation");
	zassert_equal(ep->crypto.ku.tx_phase, tx_phase_before,
		      "The TX phase must not advance before handshake confirmation");
	zassert_false(ep->crypto.ku.next_rx_pp.initialized,
		      "No candidate keys should be committed for a rejected update");

	quic_test_destroy_ciphers(&peer_gen0);
	quic_test_destroy_ciphers(&peer_gen1);
	quic_crypto_context_destroy(&ep->crypto.application);
	quic_key_update_destroy(&ep->crypto.ku);
}

ZTEST(net_socket_quic, test_480_retry_token_round_trip)
{
	static const uint8_t orig_dcid[] = {
		0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x11, 0x22,
	};
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4444),
	};
	struct net_sockaddr_in other_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4445),
	};
	struct quic_token_validation validation;
	uint8_t token[CONFIG_QUIC_TOKEN_MAX_LEN];
	size_t token_len;
	int ret;

	ret = net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &addr.sin_addr);
	zassert_equal(ret, 0, "Failed to parse token address (%d)", ret);

	ret = net_addr_pton(NET_AF_INET, LOCAL_ADDR_IPV4, &other_addr.sin_addr);
	zassert_equal(ret, 0, "Failed to parse alternate token address (%d)", ret);

	ret = quic_build_address_token(QUIC_TOKEN_RETRY,
				       (struct net_sockaddr *)&addr,
				       orig_dcid, sizeof(orig_dcid),
				       token, sizeof(token), &token_len);
	zassert_ok(ret, "Failed to build Retry token (%d)", ret);

	ret = quic_validate_address_token((struct net_sockaddr *)&addr,
					  token, token_len, &validation);
	zassert_ok(ret, "Failed to validate Retry token (%d)", ret);
	zassert_equal(validation.type, QUIC_TOKEN_RETRY, "Unexpected token type %d",
		      validation.type);
	zassert_equal(validation.orig_dcid_len, sizeof(orig_dcid),
		      "Unexpected original DCID len %u", validation.orig_dcid_len);
	zassert_mem_equal(validation.orig_dcid, orig_dcid, sizeof(orig_dcid),
			  "Original DCID mismatch");

	ret = quic_validate_address_token((struct net_sockaddr *)&other_addr,
					  token, token_len, &validation);
	zassert_equal(ret, -EADDRNOTAVAIL,
		      "Token must be bound to client address (%d)", ret);
}

ZTEST(net_socket_quic, test_485_streams_blocked_does_not_inflate_the_limit)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	/* Repeated STREAMS_BLOCKED (bidi) frames claiming a huge blocked
	 * limit. Each is two bytes: frame type plus a one byte varint.
	 */
	uint8_t payload[16];
	uint64_t limit_after_first;
	bool ack_only = false;
	int ret;

	for (size_t i = 0; i < sizeof(payload); i += 2) {
		payload[i] = QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI;
		payload[i + 1] = 0x3f; /* varint 63 */
	}

	ep->rx_sl.max_bidi = 0;
	ep->rx_sl.open_bidi = 0;
	ep->rx_sl.total_bidi = 0;

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, 2, 2, &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	limit_after_first = ep->rx_sl.max_bidi;
	zassert_equal(limit_after_first, CONFIG_QUIC_MAX_STREAMS_BIDI,
		      "First frame should open the whole pool, got %" PRIu64,
		      limit_after_first);

	/* The peer has neither opened nor closed anything, so further frames
	 * must not raise the limit any further.
	 */
	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, sizeof(payload),
					 sizeof(payload), &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	zassert_equal(ep->rx_sl.max_bidi, limit_after_first,
		      "Stream limit grew from %" PRIu64 " to %" PRIu64
		      " without any stream being opened or closed",
		      limit_after_first, ep->rx_sl.max_bidi);
}

/* Feed one MAX_STREAMS or STREAMS_BLOCKED frame carrying limit */
static int stream_limit_frame(struct quic_endpoint *ep, uint8_t type, uint64_t limit)
{
	uint8_t payload[1 + 8];
	bool ack_only = false;
	int ret;

	payload[0] = type;
	ret = quic_put_len(&payload[1], sizeof(payload) - 1, limit);
	zassert_ok(ret, "Cannot encode %" PRIu64 " (%d)", limit, ret);

	return handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, payload,
					  sizeof(payload), sizeof(payload), &ack_only);
}

/* The limit a frame changes: the peer's for MAX_STREAMS, ours for STREAMS_BLOCKED */
static uint64_t *stream_limit_of(struct quic_endpoint *ep, uint8_t type)
{
	switch (type) {
	case QUIC_FRAME_TYPE_MAX_STREAMS_BIDI:
		return &ep->peer_params.max_streams_bidi;
	case QUIC_FRAME_TYPE_MAX_STREAMS_UNI:
		return &ep->peer_params.max_streams_uni;
	case QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI:
		return &ep->rx_sl.max_bidi;
	default:
		return &ep->rx_sl.max_uni;
	}
}

/* RFC 9000 ch. 19.11 and 19.14: a stream limit "cannot exceed 2^60, as it is
 * not possible to encode stream IDs larger than 2^62-1". A larger one in
 * MAX_STREAMS "MUST be treated as a connection error of type
 * FRAME_ENCODING_ERROR", and in STREAMS_BLOCKED as one "of type
 * STREAM_LIMIT_ERROR or FRAME_ENCODING_ERROR".
 */
ZTEST(net_socket_quic, test_607_stream_limit_frames_above_2_60_close_the_connection)
{
	static const uint8_t types[] = {
		QUIC_FRAME_TYPE_MAX_STREAMS_BIDI,
		QUIC_FRAME_TYPE_MAX_STREAMS_UNI,
		QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI,
		QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI,
	};
	struct quic_endpoint *ep;
	int ret;

	ARRAY_FOR_EACH(types, i) {
		bool max_streams = types[i] == QUIC_FRAME_TYPE_MAX_STREAMS_BIDI ||
				   types[i] == QUIC_FRAME_TYPE_MAX_STREAMS_UNI;
		bool bidi = types[i] == QUIC_FRAME_TYPE_MAX_STREAMS_BIDI ||
			    types[i] == QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI;
		uint64_t pool = bidi ? CONFIG_QUIC_MAX_STREAMS_BIDI : CONFIG_QUIC_MAX_STREAMS_UNI;
		/* MAX_STREAMS takes the peer's limit as is, STREAMS_BLOCKED
		 * opens our whole pool as nothing has been opened yet
		 */
		uint64_t accepted = max_streams ? BIT64(60) : pool;
		uint64_t *limit;

		/* Start at zero, so that every frame type raises its limit */
		ep = reset_test_ep(&test_ep_a);
		limit = stream_limit_of(ep, types[i]);
		*limit = 0U;

		ret = stream_limit_frame(ep, types[i], BIT64(60));
		zassert_true(ret >= 0, "Frame 0x%02x with 2^60 failed (%d)", types[i], ret);
		zexpect_equal(*limit, accepted, "Frame 0x%02x left limit %" PRIu64,
			      types[i], *limit);

		ep = reset_test_ep(&test_ep_a);
		limit = stream_limit_of(ep, types[i]);
		*limit = 0U;

		ret = stream_limit_frame(ep, types[i], BIT64(60) + 1U);
		zassert_equal(ret, -EPROTO, "Frame 0x%02x with 2^60 + 1 accepted (%d)",
			      types[i], ret);
		zexpect_equal(*limit, 0U, "Frame 0x%02x raised the limit to %" PRIu64,
			      types[i], *limit);
	}
}

/* RFC 9000 ch. 4.6: a stream limit above 2^60 in a transport parameter closes
 * the connection "with a connection error of type TRANSPORT_PARAMETER_ERROR",
 * which quic_handshake_complete() sends when the parsing fails.
 */
ZTEST(net_socket_quic, test_608_stream_limit_parameters_above_2_60_are_invalid)
{
	static const uint16_t params[] = {
		QUIC_INITIAL_MAX_STREAMS_BIDI,
		QUIC_INITIAL_MAX_STREAMS_UNI,
	};
	struct quic_endpoint *ep;
	size_t pos;
	int ret;

	ARRAY_FOR_EACH(params, i) {
		for (uint64_t extra = 0U; extra <= 1U; extra++) {
			/* A server needs no connection ID parameters */
			ep = reset_test_ep(&test_ep_a);
			ep->is_server = true;
			ep->crypto.tls.is_initialized = true;

			pos = append_varint_transport_param(ep->crypto.tls.peer_tp,
							    sizeof(ep->crypto.tls.peer_tp),
							    params[i], BIT64(60) + extra);
			ep->crypto.tls.peer_tp_len = pos;

			ret = parse_peer_transport_params(ep);
			if (extra == 0U) {
				zassert_ok(ret, "Parameter 0x%02x with 2^60 failed (%d)",
					   params[i], ret);
			} else {
				zassert_equal(ret, -EINVAL,
					      "Parameter 0x%02x with 2^60 + 1 accepted (%d)",
					      params[i], ret);
				zassert_false(ep->peer_params.parsed,
					      "Parameters with 2^60 + 1 marked parsed");
			}
		}
	}
}

ZTEST(net_socket_quic, test_486_replies_per_payload_are_capped)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	/* A payload packed with DATA_BLOCKED frames. Each one is two bytes and
	 * would otherwise be answered with a MAX_DATA packet of its own.
	 */
	uint8_t payload[128];
	bool ack_only = false;
	int ret;

	for (size_t i = 0; i < sizeof(payload); i += 2) {
		payload[i] = QUIC_FRAME_TYPE_DATA_BLOCKED;
		payload[i + 1] = 0x00;
	}

	/* Advertise a window above the blocked limit so every frame would
	 * otherwise trigger a reply.
	 */
	ep->rx_fc.max_data = 1000;

	quic_test_reply_budget_spent = 0;

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, sizeof(payload),
					 sizeof(payload), &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	zassert_equal(quic_test_reply_budget_spent, CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD,
		      "Expected replies to stop at %d, got %u",
		      CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD, quic_test_reply_budget_spent);
	zassert_true(sizeof(payload) / 2 > CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD,
		     "Test payload must carry more frames than the budget allows");
}

ZTEST(net_socket_quic, test_498_nothing_is_sent_at_a_discarded_level)
{
	static const uint8_t ping[] = { QUIC_FRAME_TYPE_PING };
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	int ret;

	/* Without keys a send fails, in the way the callers rely on: the
	 * Initial level reports an error, the Handshake level asks to be
	 * tried again once its keys are there.
	 */
	ret = quic_send_packet(ep, QUIC_SECRET_LEVEL_INITIAL, ping, sizeof(ping));
	zassert_equal(ret, -EINVAL, "Unexpected result without Initial keys (%d)", ret);

	ret = quic_send_packet(ep, QUIC_SECRET_LEVEL_HANDSHAKE, ping, sizeof(ping));
	zassert_equal(ret, -EAGAIN, "Unexpected result without Handshake keys (%d)", ret);

	/* Once the keys of a level are discarded there is nothing to wait
	 * for and nothing wrong either: the send is dropped quietly.
	 */
	quic_endpoint_discard_keys(ep, QUIC_SECRET_LEVEL_INITIAL);
	ret = quic_send_packet(ep, QUIC_SECRET_LEVEL_INITIAL, ping, sizeof(ping));
	zassert_ok(ret, "Send at the discarded Initial level was not ignored (%d)", ret);

	quic_endpoint_discard_keys(ep, QUIC_SECRET_LEVEL_HANDSHAKE);
	ret = quic_send_packet(ep, QUIC_SECRET_LEVEL_HANDSHAKE, ping, sizeof(ping));
	zassert_ok(ret, "Send at the discarded Handshake level was not ignored (%d)", ret);

	k_work_cancel_delayable(&ep->recovery.pto_work);
}

static int packets_in_flight(struct quic_endpoint *ep)
{
	int count = 0;

	ARRAY_FOR_EACH(ep->recovery.sent_pkts, space) {
		for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
			if (ep->recovery.sent_pkts[space][i].in_flight) {
				count++;
			}
		}
	}

	return count;
}

ZTEST(net_socket_quic, test_499_recovery_state_goes_with_the_keys)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);

	/* Two Initial packets, one Handshake packet and one 1-RTT packet
	 * are in flight.
	 */
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_INITIAL, 0, 1200, true, false, 0);
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_INITIAL, 1, 1200, true, false, 0);
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_HANDSHAKE, 0, 300, true, false, 0);
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, 0, 100, true, false, 0);

	zassert_equal(ep->recovery.bytes_in_flight, 2800, "Unexpected bytes in flight %" PRIu64,
		      ep->recovery.bytes_in_flight);
	zassert_equal(packets_in_flight(ep), 4, "Unexpected packets in flight");

	/* Packets sent with discarded keys can never be acknowledged, so
	 * they must not be counted or tracked any longer.
	 */
	quic_endpoint_discard_keys(ep, QUIC_SECRET_LEVEL_INITIAL);

	zassert_true(ep->crypto.initial.discarded, "Initial keys were not discarded");
	zassert_false(ep->crypto.handshake.discarded, "Handshake keys were discarded too");
	zassert_equal(ep->recovery.bytes_in_flight, 400,
		      "Initial packets still count as in flight (%" PRIu64 ")",
		      ep->recovery.bytes_in_flight);
	zassert_equal(packets_in_flight(ep), 2, "Initial packets are still tracked");

	quic_endpoint_discard_keys(ep, QUIC_SECRET_LEVEL_HANDSHAKE);

	zassert_true(ep->crypto.handshake.discarded, "Handshake keys were not discarded");
	zassert_equal(ep->recovery.bytes_in_flight, 100,
		      "Handshake packets still count as in flight (%" PRIu64 ")",
		      ep->recovery.bytes_in_flight);
	zassert_equal(packets_in_flight(ep), 1, "Handshake packets are still tracked");

	k_work_cancel_delayable(&ep->recovery.pto_work);
}

/* Put a bare stream on the stream list of a context, as a stream that a
 * peer opened on the given endpoint.
 */
static void link_test_stream(struct quic_stream *stream, struct quic_context *ctx,
			     struct quic_endpoint *ep, uint64_t stream_id)
{
	memset(stream, 0, sizeof(*stream));

	stream->id = stream_id;
	stream->ep = ep;
	stream->conn = ctx;

	k_mutex_init(&stream->cond.data_available);
	k_condvar_init(&stream->cond.recv);
	k_poll_signal_init(&stream->recv.signal);
	k_poll_signal_init(&stream->send.signal);
	k_mutex_init(&stream->tx_lock);

	sys_slist_append(&ctx->streams, &stream->node);
}

static void unlink_test_stream(struct quic_stream *stream, struct quic_context *ctx)
{
	(void)sys_slist_find_and_remove(&ctx->streams, &stream->node);
}

/* Open a listening QUIC socket to get a context to hang test streams on */
static struct quic_context *open_test_listener(int *sock, const char *addr_str)
{
	struct net_sockaddr_storage addr;
	struct quic_context *ctx;
	int ret;

	ret = net_ipaddr_parse(addr_str, strlen(addr_str), (struct net_sockaddr *)&addr);
	zassert_true(ret, "Failed to parse address %s", addr_str);

	prepare_quic_socket(sock, NULL, (const struct net_sockaddr *)&addr);

	ctx = quic_get_context(*sock);
	zassert_not_null(ctx, "Could not get QUIC context");

	return ctx;
}

ZTEST(net_socket_quic, test_491_stream_lookup_keeps_connections_apart)
{
	static struct quic_stream stream_a;
	static struct quic_stream stream_b;
	struct quic_endpoint *ep_a = reset_test_ep(&test_ep_a);
	struct quic_endpoint *ep_b = reset_test_ep(&test_ep_b);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54350");

	/* Two peers whose connections are not accepted yet both opened
	 * stream 0, so both streams sit in the listening context.
	 */
	link_test_stream(&stream_a, ctx, ep_a, 0);
	link_test_stream(&stream_b, ctx, ep_b, 0);

	/* The lookup skips streams that are being released */
	zassert_is_null(quic_find_stream(ctx, ep_a, 0),
			"Found a stream that is being released");

	atomic_set(&stream_a.refcount, 1);
	atomic_set(&stream_b.refcount, 1);

	zassert_equal_ptr(quic_find_stream(ctx, ep_a, 0), &stream_a,
			  "Wrong stream for the first peer");
	zassert_equal_ptr(quic_find_stream(ctx, ep_b, 0), &stream_b,
			  "Wrong stream for the second peer");

	/* A peer that has no such stream must not find someone else's */
	unlink_test_stream(&stream_b, ctx);
	zassert_is_null(quic_find_stream(ctx, ep_b, 0),
			"Found the stream of another peer");

	unlink_test_stream(&stream_a, ctx);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* More streams than one payload may be answered for. Their IDs stay below
 * 64 so that each fits a one byte varint.
 */
#define STOP_SENDING_TEST_STREAMS (CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD + 4)
BUILD_ASSERT(STOP_SENDING_TEST_STREAMS <= 16, "Stream IDs need more than one byte");

ZTEST(net_socket_quic, test_492_stop_sending_replies_are_capped)
{
	static struct quic_stream test_streams[STOP_SENDING_TEST_STREAMS];
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t payload[3 * STOP_SENDING_TEST_STREAMS];
	struct quic_context *ctx;
	bool ack_only = false;
	size_t pos = 0;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54351");

	/* One STOP_SENDING frame for each of the streams */
	ARRAY_FOR_EACH(test_streams, i) {
		link_test_stream(&test_streams[i], ctx, ep, 4 * i);

		/* The lookup skips streams that are being released */
		atomic_set(&test_streams[i].refcount, 1);

		payload[pos++] = QUIC_FRAME_TYPE_STOP_SENDING;
		payload[pos++] = (uint8_t)(4 * i); /* Stream ID */
		payload[pos++] = 0x00;             /* Error code */
	}

	quic_test_reply_budget_spent = 0;

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, pos, pos, &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	/* Each of the streams has to be reset by the one payload that asked
	 * for it. The peer does not repeat a frame that was acknowledged,
	 * so none may be left for later. These first replies are bounded by
	 * the number of streams and do not use the reply budget.
	 */
	ARRAY_FOR_EACH(test_streams, i) {
		zassert_true(test_streams[i].tx_reset, "Stream %zu was not reset", i);
	}

	zassert_equal(quic_test_reply_budget_spent, 0,
		      "First replies must not use the reply budget, used %u",
		      quic_test_reply_budget_spent);

	/* A peer that repeats the frames for streams that are reset already
	 * is answered again, but only as far as the reply budget goes.
	 */
	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, pos, pos, &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	zassert_equal(quic_test_reply_budget_spent, CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD,
		      "Expected repeated replies to stop at %d, got %u",
		      CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD, quic_test_reply_budget_spent);

	ARRAY_FOR_EACH(test_streams, i) {
		unlink_test_stream(&test_streams[i], ctx);
	}

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* Hand a payload with one STOP_SENDING frame to the frame parser, with the
 * endpoint attached to a listening context so that the parser can find the
 * connection the stream would belong to.
 */
static int stop_sending_for_stream(struct quic_endpoint *ep, struct quic_context *ctx,
				   uint8_t stream_id)
{
	const uint8_t payload[] = {
		QUIC_FRAME_TYPE_STOP_SENDING,
		stream_id,
		0x00, /* Error code */
	};
	bool ack_only = false;
	int ret;

	/* The parser drops a reference when it gives up on the connection */
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, sizeof(payload), sizeof(payload),
					 &ack_only);

	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	return ret;
}

ZTEST(net_socket_quic, test_493_stop_sending_for_receive_only_stream)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54352");

	/* As a server, stream 2 is a unidirectional stream of the client:
	 * we only receive on it, so we cannot be asked to stop sending.
	 */
	ep->is_server = true;
	ret = stop_sending_for_stream(ep, ctx, 2);
	zassert_equal(ret, -EPROTO,
		      "STOP_SENDING for a receive-only stream must close the connection (%d)",
		      ret);

	/* The same for a client and a unidirectional stream of the server */
	ep = reset_test_ep(&test_ep_a);
	ep->is_server = false;
	ret = stop_sending_for_stream(ep, ctx, 3);
	zassert_equal(ret, -EPROTO,
		      "STOP_SENDING for a receive-only stream must close the connection (%d)",
		      ret);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_494_stop_sending_for_stream_never_opened)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54353");

	/* As a server, streams 1 and 3 would be the first ones of our own.
	 * None has been opened on this connection.
	 */
	ep->is_server = true;
	zassert_equal(ctx->stream_id_counter[QUIC_STREAM_ID_COUNTER_BIDI], 0,
		      "Unexpected streams on a new context");
	zassert_equal(ctx->stream_id_counter[QUIC_STREAM_ID_COUNTER_UNI], 0,
		      "Unexpected streams on a new context");

	ret = stop_sending_for_stream(ep, ctx, 1);
	zassert_equal(ret, -EPROTO,
		      "STOP_SENDING for a bidirectional stream that was never opened "
		      "must close the connection (%d)", ret);

	ep = reset_test_ep(&test_ep_a);
	ep->is_server = true;
	ret = stop_sending_for_stream(ep, ctx, 3);
	zassert_equal(ret, -EPROTO,
		      "STOP_SENDING for a unidirectional stream that was never opened "
		      "must close the connection (%d)", ret);

	/* Once a stream was opened, a frame for it is not an error even when
	 * the stream is gone again: it can be late for a stream that is
	 * closed already.
	 */
	ep = reset_test_ep(&test_ep_a);
	ep->is_server = true;
	ctx->stream_id_counter[QUIC_STREAM_ID_COUNTER_BIDI] = 1;
	ret = stop_sending_for_stream(ep, ctx, 1);
	zassert_true(ret >= 0, "STOP_SENDING for a closed stream must be ignored (%d)", ret);
	ctx->stream_id_counter[QUIC_STREAM_ID_COUNTER_BIDI] = 0;

	/* A stream of the peer that we do not know is not ours to judge
	 * here either.
	 */
	ep = reset_test_ep(&test_ep_a);
	ep->is_server = true;
	ret = stop_sending_for_stream(ep, ctx, 0);
	zassert_true(ret >= 0, "STOP_SENDING for an unknown peer stream must be ignored (%d)",
		     ret);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

#define TEST_STREAM_FIN (QUIC_FRAME_TYPE_STREAM_BASE | 0x01) /* FIN, data to the end */

/* Hand a payload with one frame for a stream to the frame parser, from a
 * fresh endpoint attached to a listening context so that the parser can find
 * the connection the stream belongs to. A frame that closes the connection
 * leaves the endpoint closing, so every frame gets a fresh one.
 */
static int frame_for_stream(struct quic_context *ctx, bool is_server, uint8_t type,
			    uint8_t stream_id)
{
	/* The field after the stream ID is the error code of RESET_STREAM
	 * and the limit of MAX_STREAM_DATA and STREAM_DATA_BLOCKED. The
	 * final size of RESET_STREAM follows it.
	 */
	const uint8_t payload[] = { type, stream_id, 0x3f, 0x00 };
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	bool ack_only = false;
	size_t len;
	int ret;

	if (type == TEST_STREAM_FIN) {
		len = 2;
	} else if (type == QUIC_FRAME_TYPE_RESET_STREAM) {
		len = 4;
	} else {
		len = 3;
	}

	ep->is_server = is_server;

	/* Room for the stream that a RESET_STREAM of the peer opens */
	ep->rx_sl.max_bidi = 1;
	ep->rx_sl.max_uni = 1;

	/* The parser drops a reference when it gives up on the connection */
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, len, len, &ack_only);

	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	return ret;
}

ZTEST(net_socket_quic, test_563_stream_frames_in_the_wrong_direction)
{
	static const uint8_t to_send_only[] = {
		TEST_STREAM_FIN,
		QUIC_FRAME_TYPE_RESET_STREAM,
		QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED,
	};
	/* The stream states are private to the stack, so the test stream
	 * starts in a state of its own. A frame that is handled moves it on.
	 */
	static const struct smf_state test_stream_state =
		SMF_CREATE_STATE(NULL, NULL, NULL, NULL, NULL);
	static struct quic_stream stream;
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54394");

	/* As a server, stream 3 is our first unidirectional stream, which is
	 * send-only for us. The peer cannot send on it, reset it or be
	 * blocked on it (RFC 9000 ch. 19.4, 19.8 and 19.13), whether the
	 * stream is open or closed already.
	 */
	ctx->stream_id_counter[1] = 1;
	link_test_stream(&stream, ctx, &test_ep_a, 3);
	smf_set_initial(SMF_CTX(&stream.state.ctx), &test_stream_state);
	atomic_set(&stream.refcount, 1);

	for (size_t i = 0; i < ARRAY_SIZE(to_send_only); i++) {
		ret = frame_for_stream(ctx, true, to_send_only[i], 3);
		zexpect_equal(ret, -EPROTO,
			      "Frame 0x%02x for an open send-only stream must close the "
			      "connection (%d)", to_send_only[i], ret);
	}

	zexpect_false(stream.rx_buf.fin_received, "A send-only stream received a FIN");
	zexpect_false(stream.read_closed, "A send-only stream was reset by the peer");
	zexpect_equal(atomic_get(&stream.refcount), 1, "Frames changed the stream references");
	unlink_test_stream(&stream, ctx);

	for (size_t i = 0; i < ARRAY_SIZE(to_send_only); i++) {
		ret = frame_for_stream(ctx, true, to_send_only[i], 3);
		zexpect_equal(ret, -EPROTO,
			      "Frame 0x%02x for a closed send-only stream must close the "
			      "connection (%d)", to_send_only[i], ret);
	}

	/* Stream 2 is a unidirectional stream of the client, receive-only
	 * for us, so the peer cannot give us credit to send on it
	 * (ch. 19.10).
	 */
	link_test_stream(&stream, ctx, &test_ep_a, 2);
	k_poll_signal_init(&stream.send.signal);
	atomic_set(&stream.refcount, 1);

	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 2);
	zexpect_equal(ret, -EPROTO,
		      "MAX_STREAM_DATA for a receive-only stream must close the connection (%d)",
		      ret);
	zexpect_equal(stream.remote_max_data, 0, "A receive-only stream got credit to send");
	zexpect_equal(atomic_get(&stream.refcount), 1, "Frames changed the stream references");
	unlink_test_stream(&stream, ctx);

	/* MAX_STREAM_DATA for a stream of our own that was never opened is an
	 * error too (ch. 19.10): streams 5 and 7 are the next bidirectional
	 * and unidirectional ones after streams 1 and 3.
	 */
	ctx->stream_id_counter[0] = 1;

	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 5);
	zexpect_equal(ret, -EPROTO,
		      "MAX_STREAM_DATA for a bidirectional stream that was never opened "
		      "must close the connection (%d)", ret);
	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 7);
	zexpect_equal(ret, -EPROTO,
		      "MAX_STREAM_DATA for a unidirectional stream that was never opened "
		      "must close the connection (%d)", ret);

	/* For streams of our own that are closed already, it is a late frame
	 * and is ignored.
	 */
	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 1);
	zexpect_true(ret >= 0, "MAX_STREAM_DATA for a closed stream must be ignored (%d)", ret);
	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 3);
	zexpect_true(ret >= 0, "MAX_STREAM_DATA for a closed stream must be ignored (%d)", ret);

	/* The peer can reset and be blocked on its own unidirectional stream
	 * and on a bidirectional stream of ours.
	 */
	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_RESET_STREAM, 2);
	zexpect_true(ret >= 0, "RESET_STREAM for a receive-only stream failed (%d)", ret);
	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, 2);
	zexpect_true(ret >= 0, "STREAM_DATA_BLOCKED for a receive-only stream failed (%d)", ret);
	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_RESET_STREAM, 1);
	zexpect_true(ret >= 0, "RESET_STREAM for a bidirectional stream failed (%d)", ret);
	ret = frame_for_stream(ctx, true, QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, 1);
	zexpect_true(ret >= 0, "STREAM_DATA_BLOCKED for a bidirectional stream failed (%d)",
		     ret);

	/* As a client, stream 2 is our own unidirectional stream and stream
	 * 3 one of the server.
	 */
	ret = frame_for_stream(ctx, false, TEST_STREAM_FIN, 2);
	zexpect_equal(ret, -EPROTO,
		      "STREAM for a send-only stream must close the connection (%d)", ret);
	ret = frame_for_stream(ctx, false, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 3);
	zexpect_equal(ret, -EPROTO,
		      "MAX_STREAM_DATA for a receive-only stream must close the connection (%d)",
		      ret);

	ctx->stream_id_counter[0] = 0;
	ctx->stream_id_counter[1] = 0;

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

#define TEST_PEER_STREAM_LIMIT 1000U

/* Hand a payload with one frame for a stream to the frame parser, as
 * frame_for_stream() does, from an endpoint that allows the peer
 * TEST_PEER_STREAM_LIMIT streams of each type. The stream ID can be of
 * any size.
 */
static int frame_for_stream_id(struct quic_context *ctx, bool is_server, uint8_t type,
			       uint64_t stream_id)
{
	/* Type, stream ID and up to two fields after it, all 0 */
	uint8_t payload[1 + 8 + 2] = { type };
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	bool ack_only = false;
	size_t len;
	int ret;

	ret = quic_put_varint(&payload[1], 8, stream_id);
	zassert_true(ret > 0, "Cannot encode stream ID %" PRIu64 " (%d)", stream_id, ret);

	/* RESET_STREAM has an error code and a final size after the stream
	 * ID, the other frames one field.
	 */
	len = 1 + ret + (type == QUIC_FRAME_TYPE_RESET_STREAM ? 2 : 1);

	ep->is_server = is_server;
	ep->rx_sl.max_bidi = TEST_PEER_STREAM_LIMIT;
	ep->rx_sl.max_uni = TEST_PEER_STREAM_LIMIT;

	/* The peer used the streams below the last one: a limit leaves no
	 * more streams unused than the endpoint can remember.
	 */
	ep->rx_sl.opened_bidi.next = TEST_PEER_STREAM_LIMIT - 1U;
	ep->rx_sl.opened_uni.next = TEST_PEER_STREAM_LIMIT - 1U;

	/* The parser drops a reference when it gives up on the connection */
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, len, len, &ack_only);

	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	return ret;
}

ZTEST(net_socket_quic, test_583_frames_beyond_the_stream_limit)
{
	/* Each frame for each type of stream of the peer that it can carry,
	 * so that the stream limit is what decides (RFC 9000 ch. 19.4, 19.5,
	 * 19.10 and 19.13).
	 */
	static const struct {
		uint8_t type;
		bool uni;
	} cases[] = {
		{ QUIC_FRAME_TYPE_RESET_STREAM, false },
		{ QUIC_FRAME_TYPE_RESET_STREAM, true },
		{ QUIC_FRAME_TYPE_STOP_SENDING, false },
		{ QUIC_FRAME_TYPE_MAX_STREAM_DATA, false },
		{ QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, false },
		{ QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, true },
	};
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54442");

	for (int role = 0; role < 2; role++) {
		bool is_server = role == 0;

		for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
			/* Bit 0 of a stream ID is set for a stream of the
			 * server and bit 1 for a unidirectional stream
			 * (ch. 2.1). As a server, stream 4000 is the client
			 * bidirectional stream with sequence number 1000.
			 */
			uint64_t bits = is_server ? 0U : 1U;
			uint64_t last;
			uint64_t beyond;

			if (cases[i].uni) {
				bits |= 2U;
			}

			last = ((uint64_t)(TEST_PEER_STREAM_LIMIT - 1U) << 2) | bits;
			beyond = ((uint64_t)TEST_PEER_STREAM_LIMIT << 2) | bits;

			/* The last stream the peer may open is not open yet,
			 * which is not an error.
			 */
			ret = frame_for_stream_id(ctx, is_server, cases[i].type, last);
			zexpect_true(ret >= 0,
				     "Frame 0x%02x for stream %" PRIu64 " within the limit "
				     "failed (%d)", cases[i].type, last, ret);

			/* RFC 9000 ch. 4.6: "An endpoint that receives a
			 * frame with a stream ID exceeding the limit it has
			 * sent MUST treat this as a connection error of type
			 * STREAM_LIMIT_ERROR".
			 */
			ret = frame_for_stream_id(ctx, is_server, cases[i].type, beyond);
			zexpect_equal(ret, -EPROTO,
				      "Frame 0x%02x for stream %" PRIu64 " beyond the limit "
				      "must close the connection (%d)", cases[i].type, beyond,
				      ret);
		}
	}

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* One STREAM frame with a length field, without offset and FIN */
static int stream_frame_for(struct quic_endpoint *ep, uint8_t stream_id,
			    const uint8_t *data, uint8_t len)
{
	uint8_t payload[8];
	bool ack_only = false;

	__ASSERT_NO_MSG(len <= sizeof(payload) - 3);

	payload[0] = QUIC_FRAME_TYPE_STREAM_BASE | 0x02; /* LEN */
	payload[1] = stream_id;
	payload[2] = len;

	if (len > 0U) {
		memcpy(&payload[3], data, len);
	}

	return handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					  payload, 3 + len, 3 + len, &ack_only);
}

/* Accept the first stream as soon as it is queued and close it, then let
 * the peer open another stream, which can take the slot of the first one.
 */
static void accept_and_close_thread(void *p1, void *p2, void *p3)
{
	struct quic_endpoint *ep = p1;
	int *sock = p2;
	int *next_fd = p3;
	int fd;

	fd = zsock_accept(*sock, NULL, NULL);
	if (fd < 0) {
		return;
	}

	(void)zsock_close(fd);

	if (stream_frame_for(ep, 4, NULL, 0) < 0) {
		return;
	}

	*next_fd = zsock_accept(*sock, NULL, NULL);
}

ZTEST(net_socket_quic, test_540_stream_closed_while_its_frame_is_delivered)
{
	static K_THREAD_STACK_DEFINE(stack, 4096);
	static struct k_thread thread;
	static const uint8_t data[] = { 'A', 'B', 'C', 'D' };
	static int sock;
	static int next_fd;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	uint8_t buf[sizeof(data)];
	atomic_val_t listen_ref;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54354");
	listen_ref = atomic_get(&ctx->refcount);
	next_fd = -1;

	ep->is_server = true;
	ep->rx_sl.max_bidi = 4;
	ep->rx_fc.max_data = 1024;
	ep->rx_fc.max_data_sent = 1024;
	atomic_set(&ep->refcount, 1);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* The application waits for streams at a higher priority, so it runs
	 * as soon as the first stream is queued, before the data of the frame
	 * that opened it is delivered.
	 */
	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack),
			accept_and_close_thread, ep, &sock, &next_fd,
			k_thread_priority_get(k_current_get()) - 1, 0, K_NO_WAIT);
	k_sleep(K_MSEC(10));

	ret = stream_frame_for(ep, 0, data, sizeof(data));
	zexpect_true(ret >= 0, "STREAM frame handling failed (%d)", ret);

	ret = k_thread_join(&thread, K_SECONDS(1));
	zassert_ok(ret, "Application thread did not finish (%d)", ret);
	zassert_true(next_fd >= 0, "Second stream not accepted (%d)", next_fd);

	/* The data was sent on the first stream, so the second one has none */
	ret = zsock_recv(next_fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zexpect_true(ret == -1 && errno == EAGAIN,
		     "Second stream received %d bytes of the first one", ret);

	ret = zsock_close(next_fd);
	zexpect_ok(ret, "Cannot close stream socket (%d)", -errno);

	/* Both streams are released, the first one after its frame */
	zexpect_equal(atomic_get(&ctx->refcount), listen_ref,
		      "A stream still holds the listening context");

	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

static struct quic_endpoint *server_test_ep(void)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);

	ep->is_server = true;

	return ep;
}

ZTEST(net_socket_quic, test_520_accept_moves_stream_references)
{
	static struct quic_stream stream;
	struct quic_context *child;
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	atomic_val_t listen_ref;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54365");

	/* A connection of the listener with a stream that arrived before the
	 * connection was accepted. The stream holds a reference to the
	 * context it is on, as quic_get_stream() takes one.
	 */
	ep = server_test_ep();
	ep->parent = ctx->listen;
	ep->handshake.completed = true;
	sys_slist_append(&ctx->endpoints, &ep->node);
	link_test_stream(&stream, ctx, ep, 0);
	atomic_inc(&ctx->refcount);
	listen_ref = atomic_get(&ctx->refcount);

	quic_connection_accept_enqueue(ep);

	child = k_fifo_get(&ctx->pending.accept_q, K_NO_WAIT);
	zassert_not_null(child, "Connection not enqueued for accept");
	zexpect_equal_ptr(stream.conn, child, "Stream not moved to the connection");

	/* The reference moves with the stream */
	zexpect_equal(atomic_get(&ctx->refcount), listen_ref - 1,
		      "Listening context keeps the reference of a moved stream");
	zexpect_equal(atomic_get(&child->refcount), 2,
		      "Connection context has no reference for its stream");

	(void)sys_slist_find_and_remove(&child->streams, &stream.node);
	(void)sys_slist_find_and_remove(&child->endpoints, &ep->node);
	k_sem_reset(&ctx->pending.accept_sem);
	quic_test_context_unref(child);
	quic_test_context_unref(child);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

static void accept_enqueue_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	quic_connection_accept_enqueue(p1);
}

ZTEST(net_socket_quic, test_534_stream_released_during_accept_hand_over)
{
	static K_THREAD_STACK_DEFINE(stack, 4096);
	static struct k_thread thread;
	static struct quic_stream stream;
	struct quic_context *child;
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	atomic_val_t listen_ref;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54384");

	/* A stream of a connection that is not accepted yet, taken by the
	 * application from the listener and closed while the connection is
	 * handed over.
	 */
	ep = server_test_ep();
	ep->parent = ctx->listen;
	ep->handshake.completed = true;
	sys_slist_append(&ctx->endpoints, &ep->node);
	link_test_stream(&stream, ctx, ep, QUIC_STREAM_ID_UNASSIGNED);
	stream.sock = -1;
	atomic_set(&stream.refcount, 1);
	atomic_inc(&ctx->refcount);
	listen_ref = atomic_get(&ctx->refcount);

	/* The stream has no ID, so its release does not look up its
	 * endpoint, which takes contexts_lock: the hand-over holds that
	 * lock while it waits.
	 */
	quic_test_streams_lock(true);

	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), accept_enqueue_thread,
			ep, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_sleep(K_MSEC(10));

	zexpect_equal_ptr(stream.conn, ctx, "Stream moved while it can be released");

	quic_test_stream_unref(&stream);
	quic_test_streams_lock(false);

	ret = k_thread_join(&thread, K_SECONDS(1));
	zassert_ok(ret, "Hand-over did not finish (%d)", ret);

	child = k_fifo_get(&ctx->pending.accept_q, K_NO_WAIT);
	zassert_not_null(child, "Connection not enqueued for accept");

	zexpect_is_null(stream.conn, "Released stream still on a context");
	zexpect_equal(atomic_get(&ctx->refcount), listen_ref - 1,
		      "Listening context reference of the stream not dropped once");
	zexpect_equal(atomic_get(&child->refcount), 1,
		      "Connection context holds a reference of the released stream");

	(void)sys_slist_find_and_remove(&child->streams, &stream.node);
	(void)sys_slist_find_and_remove(&child->endpoints, &ep->node);
	k_sem_reset(&ctx->pending.accept_sem);
	while (atomic_get(&child->refcount) > 0) {
		quic_test_context_unref(child);
	}

	ep->parent = NULL;

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_530_failed_accept_releases_moved_streams)
{
	static int fds[64];
	static struct quic_stream stream;
	struct quic_context *child;
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	size_t fd_count = 0U;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54380");

	/* A connection of the listener with a stream that arrived before the
	 * connection was accepted and waits in the incoming queue.
	 */
	ep = server_test_ep();
	ep->parent = ctx->listen;
	ep->handshake.completed = true;
	sys_slist_append(&ctx->endpoints, &ep->node);
	link_test_stream(&stream, ctx, ep, QUIC_STREAM_ID_UNASSIGNED);
	stream.sock = -1;
	atomic_set(&stream.refcount, 1);
	atomic_inc(&ctx->refcount);
	k_fifo_put(&ctx->incoming.stream_q, &stream);
	k_sem_give(&ctx->incoming.stream_sem);

	quic_connection_accept_enqueue(ep);

	child = k_fifo_peek_head(&ctx->pending.accept_q);
	zassert_not_null(child, "Connection not enqueued for accept");
	zassert_equal_ptr(stream.conn, child, "Stream not moved to the connection");

	/* Only the stream is checked, so the test endpoint stays out of the
	 * release of the connection.
	 */
	(void)sys_slist_find_and_remove(&child->endpoints, &ep->node);

	/* No descriptor left for the accepted connection */
	while (fd_count < ARRAY_SIZE(fds)) {
		ret = zvfs_reserve_fd();
		if (ret < 0) {
			break;
		}

		fds[fd_count++] = ret;
	}

	zassert_true(fd_count < ARRAY_SIZE(fds), "Descriptor table not exhausted");

	ret = zsock_accept(sock, NULL, NULL);
	zexpect_equal(ret, -1, "Accept succeeded without a descriptor");
	zexpect_equal(errno, ENOSPC, "Unexpected error %d", errno);

	for (size_t i = 0U; i < fd_count; i++) {
		zvfs_free_fd(fds[i]);
	}

	zexpect_equal(atomic_get(&stream.refcount), 0, "Moved stream not released");
	zexpect_is_null(stream.conn, "Moved stream still on the connection");
	zexpect_equal(atomic_get(&child->refcount), 0, "Connection context not released");

	if (atomic_get(&child->refcount) > 0) {
		(void)k_fifo_get(&child->incoming.stream_q, K_NO_WAIT);
		(void)sys_slist_find_and_remove(&child->streams, &stream.node);
		while (atomic_get(&child->refcount) > 0) {
			quic_test_context_unref(child);
		}
	}

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_524_listener_close_releases_connections_not_accepted)
{
	static struct quic_stream stream;
	struct quic_context *child;
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	int sock;
	int ret;

	/* A connection waits for accept when the listening socket closes */
	ctx = open_test_listener(&sock, "127.0.0.1:54368");
	ep = server_test_ep();
	ep->parent = ctx->listen;
	ep->handshake.completed = true;
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* with a stream that is moved to it and waits for accept as well */
	link_test_stream(&stream, ctx, ep, QUIC_STREAM_ID_UNASSIGNED);
	stream.sock = -1;
	atomic_set(&stream.refcount, 1);
	atomic_inc(&ctx->refcount);
	k_fifo_put(&ctx->incoming.stream_q, &stream);
	k_sem_give(&ctx->incoming.stream_sem);

	quic_connection_accept_enqueue(ep);

	child = k_fifo_peek_head(&ctx->pending.accept_q);
	zassert_not_null(child, "Connection not enqueued for accept");
	zassert_equal_ptr(stream.conn, child, "Stream not moved to the connection");

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zexpect_equal(atomic_get(&stream.refcount), 0,
		      "Stream of the connection not released with the listener");
	zexpect_equal(atomic_get(&child->refcount), 0,
		      "Connection waiting for accept not released with the listener");

	/* The listening socket is closed, but its context is still held,
	 * for example by a hand-over that has just started
	 */
	ctx = open_test_listener(&sock, "127.0.0.1:54369");
	atomic_inc(&ctx->refcount);
	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);

	ep = server_test_ep();
	ep->parent = ctx->listen;
	ep->handshake.completed = true;
	sys_slist_append(&ctx->endpoints, &ep->node);

	quic_connection_accept_enqueue(ep);

	zexpect_true(k_fifo_is_empty(&ctx->pending.accept_q),
		     "Connection handed over to a closed listening socket");
	zexpect_true(sys_slist_find(&ctx->endpoints, &ep->node, NULL),
		     "Endpoint taken from a closed listening socket");

	quic_test_context_unref(ctx);
}

ZTEST(net_socket_quic, test_526_no_stream_on_a_context_being_released)
{
	struct quic_stream *stream;
	struct quic_context *ctx;
	atomic_val_t ref;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54371");

	/* The count of the context has reached zero, its teardown has not
	 * run yet: a stream must not be added to it
	 */
	ref = atomic_get(&ctx->refcount);
	atomic_set(&ctx->refcount, 0);

	stream = quic_get_stream(ctx);
	zexpect_is_null(stream, "Stream created on a context being released");
	zexpect_equal(atomic_get(&ctx->refcount), 0, "Context brought back");

	atomic_set(&ctx->refcount, ref);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_532_no_stream_queued_after_close)
{
	struct quic_stream *stream;
	struct quic_context *ctx;
	bool queued;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54382");

	/* The receive path set up a stream the peer opened, and the socket
	 * is closed before the stream is queued for accept.
	 */
	stream = quic_get_stream(ctx);
	zassert_not_null(stream, "No stream");

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zassert_equal(atomic_get(&ctx->refcount), 1, "Only the stream holds the context");

	queued = quic_ctx_queue_incoming_stream(ctx, stream);
	zexpect_false(queued, "Stream queued on a closed socket");
	zexpect_equal(atomic_get(&stream->refcount), 0, "Stream not released");
	zexpect_equal(atomic_get(&ctx->refcount), 0, "Context not released");
}

ZTEST(net_socket_quic, test_533_no_stream_queued_on_a_released_connection)
{
	struct quic_stream *stream;
	struct quic_context *child;
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	bool queued;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54383");

	/* A connection waits for accept, and the receive path set up a
	 * stream the peer opened on it when the listening socket is closed.
	 */
	ep = server_test_ep();
	ep->parent = ctx->listen;
	ep->handshake.completed = true;
	sys_slist_append(&ctx->endpoints, &ep->node);

	quic_connection_accept_enqueue(ep);

	child = k_fifo_peek_head(&ctx->pending.accept_q);
	zassert_not_null(child, "Connection not enqueued for accept");

	stream = quic_get_stream(child);
	zassert_not_null(stream, "No stream");

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zassert_equal(atomic_get(&child->refcount), 1, "Only the stream holds the connection");

	queued = quic_ctx_queue_incoming_stream(child, stream);
	zexpect_false(queued, "Stream queued on a released connection");
	zexpect_equal(atomic_get(&stream->refcount), 0, "Stream not released");
	zexpect_equal(atomic_get(&child->refcount), 0, "Connection not released");
}

ZTEST(net_socket_quic, test_535_stream_frame_after_close_releases_the_stream)
{
	static const uint8_t data[] = { 'A', 'B', 'C', 'D' };
	struct quic_endpoint *ep = server_test_ep();
	struct quic_stream *stream;
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54383");

	/* A stream the peer opened earlier keeps the context in use after
	 * the socket is closed.
	 */
	stream = quic_get_stream(ctx);
	zassert_not_null(stream, "No stream");

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zassert_equal(atomic_get(&ctx->refcount), 1, "Only the stream holds the context");

	ep->rx_sl.max_bidi = 4;
	ep->rx_fc.max_data = 1024;
	ep->rx_fc.max_data_sent = 1024;
	atomic_set(&ep->refcount, 1);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* A STREAM frame opens a new stream on the closed socket. The stream
	 * is released at once, with the reference the receive path holds
	 * while the frame is handled. The frame is consumed so that the rest
	 * of the packet is handled and acknowledged, and the stream gives its
	 * slot of the stream limit back, also when the frame arrives again.
	 */
	for (int i = 0; i < 2; i++) {
		ret = stream_frame_for(ep, 0, data, sizeof(data));
		zexpect_true(ret >= 0, "Packet dropped (%d)", ret);
		zexpect_equal(ep->rx_sl.open_bidi, 0, "Stream slot not given back (%" PRIu64 ")",
			      ep->rx_sl.open_bidi);
		zexpect_equal(ep->rx_sl.total_bidi, 0, "Stream counted as opened (%" PRIu64 ")",
			      ep->rx_sl.total_bidi);
		zexpect_equal(atomic_get(&ctx->refcount), 1,
			      "The stream of the frame still holds the closed context");
	}

	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	quic_test_stream_unref(stream);
	zexpect_equal(atomic_get(&ctx->refcount), 0, "Context not released");
}

/* Hand one frame that refers to stream 0 to the frame parser */
static int frame_for_stream_0(struct quic_endpoint *ep, const uint8_t *frame, size_t len)
{
	bool ack_only = false;

	return handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					  frame, len, len, &ack_only);
}

ZTEST(net_socket_quic, test_541_stream_frames_keep_stream_references)
{
	static const uint8_t reset_stream[] = {
		QUIC_FRAME_TYPE_RESET_STREAM, 0x00, 0x00, 0x00,
	};
	static const uint8_t stop_sending[] = {
		QUIC_FRAME_TYPE_STOP_SENDING, 0x00, 0x00,
	};
	static const uint8_t max_stream_data[] = {
		QUIC_FRAME_TYPE_MAX_STREAM_DATA, 0x00, 0x3f,
	};
	static const uint8_t stream_data_blocked[] = {
		QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, 0x00, 0x00,
	};
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54355");

	ep->is_server = true;
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* A stream in use is changed by the frames, and the lookup gives
	 * back the reference it took.
	 */
	link_test_stream(&stream, ctx, ep, 0);
	k_poll_signal_init(&stream.send.signal);
	atomic_set(&stream.refcount, 1);

	ret = frame_for_stream_0(ep, reset_stream, sizeof(reset_stream));
	zexpect_true(ret >= 0, "RESET_STREAM handling failed (%d)", ret);
	zexpect_true(stream.read_closed, "RESET_STREAM did not close the read side");

	ret = frame_for_stream_0(ep, stop_sending, sizeof(stop_sending));
	zexpect_true(ret >= 0, "STOP_SENDING handling failed (%d)", ret);
	zexpect_true(stream.tx_reset, "STOP_SENDING did not reset the stream");

	ret = frame_for_stream_0(ep, max_stream_data, sizeof(max_stream_data));
	zexpect_true(ret >= 0, "MAX_STREAM_DATA handling failed (%d)", ret);
	zexpect_equal(stream.remote_max_data, 0x3f, "MAX_STREAM_DATA not applied");

	ret = frame_for_stream_0(ep, stream_data_blocked, sizeof(stream_data_blocked));
	zexpect_true(ret >= 0, "STREAM_DATA_BLOCKED handling failed (%d)", ret);

	zexpect_equal(atomic_get(&stream.refcount), 1, "Frames changed the stream references");

	/* A stream whose last reference is gone is still listed until its
	 * release unlinks it. The frames must not touch it.
	 */
	unlink_test_stream(&stream, ctx);
	link_test_stream(&stream, ctx, ep, 0);
	k_poll_signal_init(&stream.send.signal);

	(void)frame_for_stream_0(ep, reset_stream, sizeof(reset_stream));
	(void)frame_for_stream_0(ep, stop_sending, sizeof(stop_sending));
	(void)frame_for_stream_0(ep, max_stream_data, sizeof(max_stream_data));
	(void)frame_for_stream_0(ep, stream_data_blocked, sizeof(stream_data_blocked));

	zexpect_false(stream.read_closed, "RESET_STREAM changed a released stream");
	zexpect_false(stream.tx_reset, "STOP_SENDING changed a released stream");
	zexpect_equal(stream.remote_max_data, 0, "MAX_STREAM_DATA changed a released stream");
	zexpect_equal(atomic_get(&stream.refcount), 0, "A released stream was referenced");

	unlink_test_stream(&stream, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_542_deferred_stream_unref)
{
	static struct quic_stream stream;
	struct k_work_sync sync;
	struct quic_context *ctx;
	atomic_val_t listen_ref;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54356");
	listen_ref = atomic_get(&ctx->refcount);

	/* The stream has no ID, so its release does not look up its
	 * endpoint. It holds a reference to its context, as
	 * quic_get_stream() takes one.
	 */
	link_test_stream(&stream, ctx, NULL, QUIC_STREAM_ID_UNASSIGNED);
	stream.sock = -1;
	atomic_set(&stream.refcount, 2);
	atomic_inc(&ctx->refcount);

	/* A reference that is not the last one is dropped at once */
	quic_stream_unref_deferred(&stream);
	zexpect_equal(atomic_get(&stream.refcount), 1, "Reference not dropped");

	/* The last one is dropped later, outside the caller */
	quic_stream_unref_deferred(&stream);
	zexpect_equal(atomic_get(&stream.refcount), 1, "Stream released by the caller");
	zexpect_equal_ptr(stream.conn, ctx, "Stream released by the caller");

	(void)k_work_flush(&quic_stream_release_work, &sync);

	zexpect_equal(atomic_get(&stream.refcount), 0, "Last reference not dropped");
	zexpect_is_null(stream.conn, "Stream not released");
	zexpect_equal(atomic_get(&ctx->refcount), listen_ref,
		      "Stream reference to the context not dropped");

	unlink_test_stream(&stream, ctx);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* Record 1-RTT packet pn as sent, carrying a STREAM frame for stream 0 when
 * len is not zero.
 */
static void sent_test_packet(struct quic_endpoint *ep, uint8_t pn, uint64_t offset, uint16_t len)
{
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, pn, 100, true, false, 0);

	if (len == 0U) {
		return;
	}

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[2][i];

		if (info->in_flight && info->pkt_num == pn) {
			info->has_stream_frame = true;
			info->stream_id = 0;
			info->stream_offset = offset;
			info->stream_data_len = len;
			return;
		}
	}

	zassert_unreachable("Packet %u not recorded", pn);
}

/* Acknowledge 1-RTT packet pn only. A pn below 64 is one varint byte. */
static void ack_test_packet(struct quic_endpoint *ep, uint8_t pn)
{
	const uint8_t ack[] = {QUIC_FRAME_TYPE_ACK, pn, 0x00, 0x00, 0x00};
	bool ack_only = false;
	int ret;

	zassert_true(pn < 64U, "Packet number %u does not fit one byte", pn);

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, ack, sizeof(ack),
					 sizeof(ack), &ack_only);
	zassert_true(ret >= 0, "ACK handling failed (%d)", ret);
}

/* Send packet pn with a STREAM frame and three packets after it, and
 * acknowledge the last one, so that the frame is declared lost. Returns the
 * next free packet number.
 */
static uint8_t lose_test_stream_frame(struct quic_endpoint *ep, uint8_t pn, uint64_t offset,
				      uint16_t len)
{
	sent_test_packet(ep, pn, offset, len);
	sent_test_packet(ep, pn + 1U, 0U, 0U);
	sent_test_packet(ep, pn + 2U, 0U, 0U);
	sent_test_packet(ep, pn + 3U, 0U, 0U);
	ack_test_packet(ep, pn + 3U);

	return pn + 4U;
}

ZTEST(net_socket_quic, test_543_ack_and_loss_keep_stream_references)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	uint8_t pn = 0U;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54357");

	ep->is_server = true;
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* Stream 0 is in use and has 300 bytes sent and not acknowledged */
	link_test_stream(&stream, ctx, ep, 0);
	k_mutex_init(&stream.tx_lock);
	k_poll_signal_init(&stream.send.signal);
	stream.bytes_sent = 300U;
	stream.tx_buf.len = 300U;
	atomic_set(&stream.refcount, 1);

	/* An ACK releases the data it acknowledges and gives back the
	 * reference the lookup took.
	 */
	sent_test_packet(ep, pn, 0U, 100U);
	ack_test_packet(ep, pn);
	pn++;
	zexpect_equal(stream.tx_buf.base_offset, 100U, "ACK did not release the TX data");
	zexpect_equal(atomic_get(&stream.refcount), 1, "ACK changed the stream references");

	/* A lost frame gives back the reference whether it is copied for
	 * resending, acknowledged already, not in the TX buffer or too large
	 * to resend.
	 */
	pn = lose_test_stream_frame(ep, pn, 100U, 100U);
	zexpect_equal(atomic_get(&stream.refcount), 1,
		      "Resending a lost frame changed the stream references");

	pn = lose_test_stream_frame(ep, pn, 0U, 100U);
	zexpect_equal(atomic_get(&stream.refcount), 1,
		      "A lost frame acknowledged already changed the stream references");

	pn = lose_test_stream_frame(ep, pn, 250U, 100U);
	zexpect_equal(atomic_get(&stream.refcount), 1,
		      "A lost frame outside the TX buffer changed the stream references");

	pn = lose_test_stream_frame(ep, pn, 100U, CONFIG_QUIC_TX_BUFFER_SIZE + 1U);
	zexpect_equal(atomic_get(&stream.refcount), 1,
		      "A lost frame too large to resend changed the stream references");

	/* A stream whose last reference is gone is still listed until its
	 * release unlinks it. ACK and loss handling must not touch it.
	 */
	atomic_set(&stream.refcount, 0);

	sent_test_packet(ep, pn, 100U, 100U);
	ack_test_packet(ep, pn);
	pn++;
	zexpect_equal(stream.tx_buf.base_offset, 100U, "ACK changed a released stream");

	(void)lose_test_stream_frame(ep, pn, 100U, 100U);
	zexpect_equal(atomic_get(&stream.refcount), 0, "A released stream was referenced");

	k_work_cancel_delayable(&ep->recovery.pto_work);
	unlink_test_stream(&stream, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* Record 1-RTT packet pn as sent, carrying a RESET_STREAM for stream 0 */
static void sent_test_reset_stream(struct quic_endpoint *ep, uint8_t pn, uint64_t error_code,
				   uint64_t final_size)
{
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, pn, 100, true, false, 0);

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[2][i];

		if (info->in_flight && info->pkt_num == pn) {
			info->has_reset_stream = true;
			info->stream_id = 0;
			info->reset_error_code = error_code;
			info->reset_final_size = final_size;
			return;
		}
	}

	zassert_unreachable("Packet %u not recorded", pn);
}

ZTEST(net_socket_quic, test_578_lost_reset_stream_is_sent_again)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	uint8_t pn = 0U;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54400");

	ep->is_server = true;
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* RFC 9000 ch. 13.3: a RESET_STREAM "is sent until acknowledged",
	 * and "The content of a RESET_STREAM frame MUST NOT change when it is
	 * sent again". No stream is linked, as the application can close the
	 * stream after resetting it.
	 */
	quic_test_reset_error_code = UINT64_MAX;
	quic_test_reset_final_size = UINT64_MAX;
	sent_test_reset_stream(ep, pn, 0x101U, 10U);
	sent_test_packet(ep, pn + 1U, 0U, 0U);
	sent_test_packet(ep, pn + 2U, 0U, 0U);
	sent_test_packet(ep, pn + 3U, 0U, 0U);
	ack_test_packet(ep, pn + 3U);
	pn += 4U;

	zexpect_equal(quic_test_reset_error_code, 0x101U,
		      "Lost RESET_STREAM sent again with code 0x%" PRIx64,
		      quic_test_reset_error_code);
	zexpect_equal(quic_test_reset_final_size, 10U,
		      "Lost RESET_STREAM sent again with final size %" PRIu64,
		      quic_test_reset_final_size);

	/* Once a RESET_STREAM for the stream is acknowledged, the sending
	 * part is in Reset Recvd (ch. 3.1), and a lost copy is not sent again.
	 */
	sent_test_reset_stream(ep, pn, 0x101U, 10U);
	sent_test_reset_stream(ep, pn + 1U, 0x101U, 10U);
	ack_test_packet(ep, pn + 1U);

	quic_test_reset_error_code = UINT64_MAX;
	sent_test_packet(ep, pn + 2U, 0U, 0U);
	sent_test_packet(ep, pn + 3U, 0U, 0U);
	sent_test_packet(ep, pn + 4U, 0U, 0U);
	ack_test_packet(ep, pn + 4U);

	zexpect_equal(quic_test_reset_error_code, UINT64_MAX,
		      "RESET_STREAM sent again after one was acknowledged");

	k_work_cancel_delayable(&ep->recovery.pto_work);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_579_pto_probe_after_stream_reset)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54401");

	ep->is_server = true;
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* The oldest frame in flight is a RESET_STREAM, and the probe carries
	 * it again (RFC 9002 ch. 6.2.4).
	 */
	quic_test_reset_error_code = UINT64_MAX;
	quic_test_reset_final_size = UINT64_MAX;
	sent_test_reset_stream(ep, 0U, 0x102U, 300U);
	(void)quic_pto_probe(ep);

	zexpect_equal(quic_test_reset_error_code, 0x102U,
		      "PTO probe sent RESET_STREAM with code 0x%" PRIx64,
		      quic_test_reset_error_code);
	zexpect_equal(quic_test_reset_final_size, 300U,
		      "PTO probe sent RESET_STREAM with final size %" PRIu64,
		      quic_test_reset_final_size);

	ack_test_packet(ep, 0U);

	/* Stream 0 has 100 bytes in flight and is reset. RFC 9000 ch. 19.4:
	 * "After sending a RESET_STREAM, an endpoint ceases transmission and
	 * retransmission of STREAM frames on the identified stream". The
	 * probe is a PING instead.
	 */
	link_test_stream(&stream, ctx, ep, 0);
	stream.bytes_sent = 300U;
	stream.tx_buf.len = 300U;
	stream.tx_reset = true;
	stream.tx_final_size = 300U;
	atomic_set(&stream.refcount, 1);

	sent_test_packet(ep, 1U, 200U, 100U);

	memset(ep->crypto.tx_buffer, 0xaa, sizeof(ep->crypto.tx_buffer));
	(void)quic_pto_probe(ep);
	zexpect_equal(ep->crypto.tx_buffer[0], QUIC_FRAME_TYPE_PING,
		      "PTO probe on a reset stream built frame 0x%02x, expected PING",
		      ep->crypto.tx_buffer[0]);

	/* The same data on a stream that is not reset is sent again */
	stream.tx_reset = false;

	memset(ep->crypto.tx_buffer, 0xaa, sizeof(ep->crypto.tx_buffer));
	(void)quic_pto_probe(ep);
	zexpect_equal(ep->crypto.tx_buffer[0] & ~0x07U, QUIC_FRAME_TYPE_STREAM_BASE,
		      "PTO probe built frame 0x%02x, expected STREAM",
		      ep->crypto.tx_buffer[0]);

	zexpect_equal(atomic_get(&stream.refcount), 1, "PTO probe changed the stream references");

	k_work_cancel_delayable(&ep->recovery.pto_work);
	unlink_test_stream(&stream, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_587_lost_reset_stream_reaches_the_peer)
{
	static const uint8_t stop_sending[] = {
		QUIC_FRAME_TYPE_STOP_SENDING, 0x00, 0x00,
	};
	struct quic_stream *client;
	struct quic_stream *server;
	int dropped;
	int ret;

	multi_server_start();
	multi_client_connect(0);

	/* The server thread would read the stream the test stops */
	multi_srv.done = true;
	ret = k_thread_join(&multi_server_thread_data, K_MSEC(500));
	multi_server_thread_started = false;
	zassert_ok(ret, "Cannot join thread (%d)", ret);
	zassert_ok(multi_srv.error, "Server thread reported error (%d)", multi_srv.error);

	client = zvfs_get_fd_obj(multi_client_stream[0], NULL, 0);
	zassert_not_null(client, "No client stream");
	server = zvfs_get_fd_obj(multi_srv.stream[0], NULL, 0);
	zassert_not_null(server, "No server stream");

	/* Every packet is dropped, so the STOP_SENDING is handed to the client
	 * directly. Only the RESET_STREAM of the client is lost then, whether
	 * packets are sent by the calling thread or by a TX thread.
	 */
	dropped = loopback_get_num_dropped_packets();
	ret = loopback_set_packet_drop_ratio(1.0f);
	zassert_ok(ret, "Cannot drop packets (%d)", ret);
	ret = frame_for_stream_0(quic_test_sock_endpoint(multi_client_sock[0]), stop_sending,
				 sizeof(stop_sending));
	zassert_true(ret >= 0, "STOP_SENDING handling failed (%d)", ret);

	for (int i = 0; i < 100 && loopback_get_num_dropped_packets() == dropped; i++) {
		k_msleep(10);
	}

	zexpect_true(client->tx_reset, "STOP_SENDING did not reset the client stream");
	zexpect_true(loopback_get_num_dropped_packets() > dropped, "No packet dropped");
	zexpect_false(server->rx_buf.fin_received, "RESET_STREAM not dropped");

	ret = loopback_set_packet_drop_ratio(0.0f);
	zassert_ok(ret, "Cannot stop dropping packets (%d)", ret);

	/* RFC 9000 ch. 13.3: the RESET_STREAM "is sent until acknowledged" */
	for (int i = 0; i < 500 && !server->rx_buf.fin_received; i++) {
		k_msleep(10);
	}

	zexpect_true(server->rx_buf.fin_received, "The lost RESET_STREAM was not sent again");

	multi_server_stop(1);
}

ZTEST(net_socket_quic, test_527_reset_stream_final_size_is_fixed)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54372");
	ep->is_server = true;
	link_test_stream(&stream, ctx, ep, 0);
	/* A lookup takes a reference, so the stream needs one of its own */
	atomic_set(&stream.refcount, 1);

	/* 100 bytes are queued for sending. The send of the last 40 is
	 * under way and not counted in bytes_sent yet, but the peer can
	 * get them: the final size must cover them, and so must the
	 * connection flow control count.
	 */
	stream.tx_buf.base_offset = 0U;
	stream.tx_buf.len = 100U;
	stream.bytes_sent = 60U;
	ep->tx_fc.bytes_sent = 60U;

	quic_test_reset_final_size = UINT64_MAX;
	ret = stop_sending_for_stream(ep, ctx, 0);
	zassert_true(ret >= 0, "STOP_SENDING handling failed (%d)", ret);
	zexpect_true(stream.tx_reset, "Stream not reset");
	zexpect_equal(quic_test_reset_final_size, 100U,
		      "Final size %" PRIu64 " is not the end of the queued data",
		      quic_test_reset_final_size);
	zexpect_equal(stream.bytes_sent, 100U,
		      "Stream counts %" PRIu64 " bytes sent, not the final size",
		      stream.bytes_sent);
	zexpect_equal(ep->tx_fc.bytes_sent, 100U,
		      "Connection counts %" PRIu64 " bytes sent, not the final size",
		      ep->tx_fc.bytes_sent);

	/* The peer acknowledges part of the data. A repeated STOP_SENDING
	 * gets the same final size and counts nothing again.
	 */
	stream.tx_buf.base_offset = 60U;
	stream.tx_buf.len = 40U;

	quic_test_reset_final_size = UINT64_MAX;
	ret = stop_sending_for_stream(ep, ctx, 0);
	zassert_true(ret >= 0, "STOP_SENDING handling failed (%d)", ret);
	zexpect_equal(quic_test_reset_final_size, 100U,
		      "Final size changed to %" PRIu64 " on a repeated reset",
		      quic_test_reset_final_size);
	zexpect_equal(ep->tx_fc.bytes_sent, 100U,
		      "Repeated reset changed the connection count to %" PRIu64,
		      ep->tx_fc.bytes_sent);

	zexpect_equal(atomic_get(&stream.refcount), 1, "Stream reference not given back");
	unlink_test_stream(&stream, ctx);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_565_repeated_reset_stream_keeps_its_code)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const uint8_t first[] = {
		QUIC_FRAME_TYPE_STOP_SENDING,
		0x00,       /* Stream 0 */
		0x41, 0x01, /* Error code 0x101 */
	};
	const uint8_t second[] = {
		QUIC_FRAME_TYPE_STOP_SENDING,
		0x00,       /* Stream 0 */
		0x41, 0x02, /* Error code 0x102 */
	};
	struct quic_context *ctx;
	bool ack_only = false;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54399");
	ep->is_server = true;
	link_test_stream(&stream, ctx, ep, 0);
	/* A lookup takes a reference, so the stream needs one of its own */
	atomic_set(&stream.refcount, 1);

	stream.tx_buf.base_offset = 0U;
	stream.tx_buf.len = 10U;
	stream.bytes_sent = 10U;
	ep->tx_fc.bytes_sent = 10U;

	/* The parser drops a reference when it gives up on the connection */
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* RFC 9000 ch. 3.5: the RESET_STREAM carries the code of the
	 * STOP_SENDING
	 */
	quic_test_reset_error_code = UINT64_MAX;
	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, first,
					 sizeof(first), sizeof(first), &ack_only);
	zassert_true(ret >= 0, "STOP_SENDING handling failed (%d)", ret);
	zexpect_true(stream.tx_reset, "Stream not reset");
	zexpect_equal(quic_test_reset_error_code, 0x101U,
		      "RESET_STREAM sent with code 0x%" PRIx64 ", expected 0x101",
		      quic_test_reset_error_code);

	/* RFC 9000 ch. 13.3: "The content of a RESET_STREAM frame MUST NOT
	 * change when it is sent again", even when the repeated STOP_SENDING
	 * carries another code.
	 */
	quic_test_reset_error_code = UINT64_MAX;
	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, second,
					 sizeof(second), sizeof(second), &ack_only);
	zassert_true(ret >= 0, "STOP_SENDING handling failed (%d)", ret);
	zexpect_equal(quic_test_reset_error_code, 0x101U,
		      "Repeated RESET_STREAM sent with code 0x%" PRIx64 ", expected 0x101",
		      quic_test_reset_error_code);

	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	zexpect_equal(atomic_get(&stream.refcount), 1, "Stream reference not given back");
	unlink_test_stream(&stream, ctx);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_588_stream_reset_error_code)
{
	struct zsock_pollfd pfd;
	net_socklen_t optlen;
	uint64_t code;
	int client_stream;
	int server_stream;
	int ret;

	multi_server_start();
	multi_client_connect(0);

	/* The server thread would take the reset for an error */
	multi_srv.done = true;
	ret = k_thread_join(&multi_server_thread_data, K_MSEC(500));
	multi_server_thread_started = false;
	zassert_ok(ret, "Cannot join thread (%d)", ret);
	zassert_ok(multi_srv.error, "Server thread reported error (%d)", multi_srv.error);

	client_stream = multi_client_stream[0];
	server_stream = multi_srv.stream[0];

	/* Nothing to read before the peer reset the stream */
	optlen = sizeof(code);
	ret = zsock_getsockopt(server_stream, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_STREAM_PEER_RESET_CODE,
			       &code, &optlen);
	zexpect_equal(ret, -1, "A peer reset code before any reset");
	zexpect_equal(errno, ENODATA, "Wrong error %d", errno);

	/* The code has to fit a variable-length integer */
	code = BIT64(62);
	ret = zsock_setsockopt(client_stream, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_STREAM_RESET, &code,
			       sizeof(code));
	zexpect_equal(ret, -1, "A code too large for a varint was accepted");
	zexpect_equal(errno, EINVAL, "Wrong error %d", errno);

	ret = zsock_send(client_stream, "abc", 3, 0);
	zassert_equal(ret, 3, "Cannot send before the reset (%d)", errno);

	/* RFC 9000 ch. 3.1: the sending part goes to Reset Sent, with the
	 * end of the data sent as its final size (ch. 4.5): the byte of the
	 * echo at connect and the three bytes above.
	 */
	quic_test_reset_error_code = UINT64_MAX;
	quic_test_reset_final_size = UINT64_MAX;
	code = 0x1234U;
	ret = zsock_setsockopt(client_stream, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_STREAM_RESET, &code,
			       sizeof(code));
	zassert_ok(ret, "Cannot reset the stream (%d)", errno);
	zexpect_equal(quic_test_reset_error_code, 0x1234U, "RESET_STREAM sent with code 0x%" PRIx64,
		      quic_test_reset_error_code);
	zexpect_equal(quic_test_reset_final_size, 4U, "RESET_STREAM sent with final size %" PRIu64,
		      quic_test_reset_final_size);

	ret = zsock_send(client_stream, "x", 1, 0);
	zexpect_equal(ret, -1, "Data sent on a reset stream");
	zexpect_equal(errno, EPIPE, "Wrong error %d", errno);

	/* A second reset sends the same frame again (ch. 13.3) */
	quic_test_reset_error_code = UINT64_MAX;
	code = 0x5678U;
	ret = zsock_setsockopt(client_stream, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_STREAM_RESET, &code,
			       sizeof(code));
	zexpect_ok(ret, "A second reset failed (%d)", errno);
	zexpect_equal(quic_test_reset_error_code, 0x1234U,
		      "Repeated RESET_STREAM sent with code 0x%" PRIx64,
		      quic_test_reset_error_code);

	/* The data sent before the reset can arrive first. The reset ends
	 * the stream, which reads as the end of the data.
	 */
	for (int i = 0; i < 10; i++) {
		char buf[8];

		pfd.fd = server_stream;
		pfd.events = ZSOCK_POLLIN;
		pfd.revents = 0;
		ret = zsock_poll(&pfd, 1, 5 * POLL_TIMEOUT_MS);
		zassert_true(ret > 0, "RESET_STREAM did not wake the peer (%d)", ret);

		ret = zsock_recv(server_stream, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
		if (ret <= 0 && !(ret < 0 && errno == EAGAIN)) {
			break;
		}
	}

	/* The peer gets the code of the first reset */
	code = 0;
	optlen = sizeof(code);
	ret = zsock_getsockopt(server_stream, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_STREAM_PEER_RESET_CODE,
			       &code, &optlen);
	zexpect_ok(ret, "No peer reset code after RESET_STREAM (%d)", errno);
	zexpect_equal(code, 0x1234U, "Wrong peer reset code 0x%" PRIx64, code);

	multi_server_stop(1);
}

ZTEST(net_socket_quic, test_589_lost_stream_reset_reaches_the_peer_after_close)
{
	net_socklen_t optlen;
	uint64_t code;
	int dropped;
	int ret;

	multi_server_start();
	multi_client_connect(0);

	/* The server thread would take the reset for an error */
	multi_srv.done = true;
	ret = k_thread_join(&multi_server_thread_data, K_MSEC(500));
	multi_server_thread_started = false;
	zassert_ok(ret, "Cannot join thread (%d)", ret);
	zassert_ok(multi_srv.error, "Server thread reported error (%d)", multi_srv.error);

	/* An application cancels a stream and closes it at once, and the
	 * RESET_STREAM is lost.
	 */
	ret = loopback_set_packet_drop_ratio(1.0f);
	zassert_ok(ret, "Cannot drop packets (%d)", ret);

	dropped = loopback_get_num_dropped_packets();
	code = 0x4321U;
	ret = zsock_setsockopt(multi_client_stream[0], ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_STREAM_RESET, &code, sizeof(code));
	zassert_ok(ret, "Cannot reset the stream (%d)", errno);

	ret = quic_stream_close(multi_client_stream[0]);
	multi_client_stream[0] = -1;
	zassert_ok(ret, "Cannot close the client stream (%d)", ret);

	/* A TX thread drops the packet later */
	for (int i = 0; i < 100 && loopback_get_num_dropped_packets() == dropped; i++) {
		k_msleep(10);
	}

	zexpect_true(loopback_get_num_dropped_packets() > dropped, "RESET_STREAM not dropped");

	ret = loopback_set_packet_drop_ratio(0.0f);
	zassert_ok(ret, "Cannot stop dropping packets (%d)", ret);

	/* RFC 9000 ch. 13.3: the RESET_STREAM "is sent until acknowledged",
	 * whether the stream is still open or not.
	 */
	for (int i = 0; i < 500; i++) {
		optlen = sizeof(code);
		ret = zsock_getsockopt(multi_srv.stream[0], ZSOCK_SOL_QUIC,
				       ZSOCK_QUIC_SO_STREAM_PEER_RESET_CODE, &code, &optlen);
		if (ret == 0) {
			break;
		}

		k_msleep(10);
	}

	zexpect_ok(ret, "The lost RESET_STREAM was not sent again (%d)", errno);
	zexpect_equal(code, 0x4321U, "Wrong peer reset code 0x%" PRIx64, code);

	multi_server_cleanup();
}

ZTEST(net_socket_quic, test_591_peer_reset_keeps_the_first_code)
{
	static const uint8_t first[] = {
		QUIC_FRAME_TYPE_RESET_STREAM,
		0x00,       /* Stream 0 */
		0x41, 0x01, /* Error code 0x101 */
		0x00,       /* Final size 0 */
	};
	static const uint8_t second[] = {
		QUIC_FRAME_TYPE_RESET_STREAM,
		0x00,       /* Stream 0 */
		0x41, 0x02, /* Error code 0x102 */
		0x00,       /* Final size 0 */
	};
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54402");

	ep->is_server = true;
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	link_test_stream(&stream, ctx, ep, 0);
	atomic_set(&stream.refcount, 1);

	ret = frame_for_stream_0(ep, first, sizeof(first));
	zassert_true(ret >= 0, "RESET_STREAM handling failed (%d)", ret);
	zexpect_equal(atomic_get(&stream.peer_reset_received), 1, "Peer reset not recorded");
	zexpect_equal(stream.peer_reset_error_code, 0x101U, "Peer reset code 0x%" PRIx64,
		      stream.peer_reset_error_code);

	/* RFC 9000 ch. 13.3: a RESET_STREAM sent again carries the same
	 * content. The application reads the code of the first one, also
	 * when a repeat carries another.
	 */
	ret = frame_for_stream_0(ep, second, sizeof(second));
	zassert_true(ret >= 0, "Repeated RESET_STREAM handling failed (%d)", ret);
	zexpect_equal(stream.peer_reset_error_code, 0x101U,
		      "Repeated RESET_STREAM changed the peer reset code to 0x%" PRIx64,
		      stream.peer_reset_error_code);

	zexpect_equal(atomic_get(&stream.refcount), 1, "Stream reference not given back");

	unlink_test_stream(&stream, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

static K_THREAD_STACK_DEFINE(pollout_waiter_stack, 2048);
static struct k_thread pollout_waiter_thread;
static int pollout_waiter_ret;
static int pollout_waiter_revents;

/* Wait in poll() for POLLOUT on the stream with fd p1. The ACK of data sent
 * earlier wakes poll() up without an event, so it is called again until it
 * reports one or the time is up.
 */
static void pollout_waiter(void *p1, void *p2, void *p3)
{
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(10 * POLL_TIMEOUT_MS));
	struct zsock_pollfd pfd = {
		.fd = POINTER_TO_INT(p1),
		.events = ZSOCK_POLLOUT,
	};
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	do {
		pfd.revents = 0;
		ret = zsock_poll(&pfd, 1, 10 * POLL_TIMEOUT_MS);
	} while (ret == 0 && !sys_timepoint_expired(end));

	pollout_waiter_revents = pfd.revents;
	pollout_waiter_ret = ret;
}

ZTEST(net_socket_quic, test_577_stream_reset_wakes_a_blocked_sender)
{
	struct quic_stream *stream;
	struct quic_stream *server;
	int client_stream;
	int server_stream;
	atomic_val_t refs;
	int ret;

	multi_server_start();
	multi_client_connect(0);

	/* The server thread would read the stream the test stops */
	multi_srv.done = true;
	ret = k_thread_join(&multi_server_thread_data, K_MSEC(500));
	multi_server_thread_started = false;
	zassert_ok(ret, "Cannot join thread (%d)", ret);
	zassert_ok(multi_srv.error, "Server thread reported error (%d)", multi_srv.error);

	client_stream = multi_client_stream[0];
	server_stream = multi_srv.stream[0];

	stream = zvfs_get_fd_obj(client_stream, NULL, 0);
	zassert_not_null(stream, "No stream behind fd %d", client_stream);
	server = zvfs_get_fd_obj(server_stream, NULL, 0);
	zassert_not_null(server, "No stream behind fd %d", server_stream);

	/* Fill the stream window up to the limit of the server, which counts
	 * the byte of credit it only tells about in answer to
	 * STREAM_DATA_BLOCKED. The server reads nothing, so there is no credit
	 * beyond that and a send blocks. A peer sends no MAX_STREAM_DATA for a
	 * stream it stopped either.
	 */
	for (int i = 0; i < 200 && stream->bytes_sent < server->local_max_data; i++) {
		static const uint8_t data[512];

		ret = zsock_send(client_stream, data, sizeof(data), ZSOCK_MSG_DONTWAIT);
		if (ret < 0) {
			zassert_equal(errno, EAGAIN, "Cannot fill the stream window (%d)", errno);
		}

		/* Let the packet through before the next one, as a burst runs
		 * out of network buffers and loses packets.
		 */
		k_msleep(10);
	}

	zassert_true(stream->bytes_sent >= server->local_max_data,
		     "Stream window not filled (%" PRIu64 " of %" PRIu64 " bytes)",
		     stream->bytes_sent, server->local_max_data);

	ret = zsock_send(client_stream, "x", 1, ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "Data sent past the stream limit");
	zassert_equal(errno, EAGAIN, "Wrong error %d", errno);

	/* Once all data is acknowledged, no ACK wakes a sender up any more */
	for (int i = 0; i < 300 && stream->bytes_acked < stream->bytes_sent; i++) {
		k_msleep(10);
	}

	zassert_equal(stream->bytes_acked, stream->bytes_sent,
		      "Data not acknowledged (%" PRIu64 " of %" PRIu64 " bytes)",
		      stream->bytes_acked, stream->bytes_sent);

	pollout_waiter_ret = INT_MIN;
	pollout_waiter_revents = 0;
	(void)k_thread_create(&pollout_waiter_thread, pollout_waiter_stack,
			      K_THREAD_STACK_SIZEOF(pollout_waiter_stack), pollout_waiter,
			      INT_TO_POINTER(client_stream), NULL, NULL, K_PRIO_PREEMPT(1), 0,
			      K_NO_WAIT);

	/* The sender waits in poll() before the stream is reset */
	k_msleep(100);
	zassert_equal(pollout_waiter_ret, INT_MIN,
		      "poll() returned on a blocked stream (%d, revents 0x%x)",
		      pollout_waiter_ret, pollout_waiter_revents);

	/* The server stops reading, and the client answers the STOP_SENDING
	 * with RESET_STREAM (RFC 9000 ch. 3.5). The handler holds a reference
	 * to the stream while it does.
	 */
	refs = atomic_get(&stream->refcount);
	ret = zsock_shutdown(server_stream, ZSOCK_SHUT_RD);
	zassert_ok(ret, "Cannot shut the read half down (%d)", errno);

	ret = k_thread_join(&pollout_waiter_thread, K_MSEC(5 * POLL_TIMEOUT_MS));
	if (ret != 0) {
		k_thread_abort(&pollout_waiter_thread);
	}

	zassert_ok(ret, "The reset did not wake the sender waiting in poll()");

	/* The sender is woken before the handler is done with the stream */
	for (int i = 0; i < 100 && atomic_get(&stream->refcount) > refs; i++) {
		k_msleep(10);
	}

	zexpect_true(stream->tx_reset, "The stream was not reset");
	zexpect_equal(pollout_waiter_ret, 1, "poll() returned %d", pollout_waiter_ret);
	zexpect_true((pollout_waiter_revents & ZSOCK_POLLOUT) != 0,
		     "poll() did not report POLLOUT (revents 0x%x)", pollout_waiter_revents);

	/* RFC 9000 ch. 19.4: nothing more is sent on the stream. The send
	 * fails although flow control still blocks the stream.
	 */
	ret = zsock_send(client_stream, "x", 1, ZSOCK_MSG_DONTWAIT);
	zexpect_equal(ret, -1, "Data sent on a reset stream");
	zexpect_equal(errno, EPIPE, "Wrong error %d", errno);

	multi_server_stop(1);
}

ZTEST(net_socket_quic, test_548_reset_during_rejected_early_data_replay)
{
	static struct quic_stream stream;
	struct quic_endpoint *ep;
	struct quic_context *ctx;
	int sock;
	int ret;

	if (!IS_ENABLED(CONFIG_QUIC_0RTT)) {
		ztest_test_skip();
	}

	ep = reset_test_ep(&test_ep_a);
	ctx = open_test_listener(&sock, "127.0.0.1:54393");
	link_test_stream(&stream, ctx, ep, 0);
	/* A lookup takes a reference, so the stream needs one of its own */
	atomic_set(&stream.refcount, 1);

	/* 100 bytes and a FIN went out in rejected 0-RTT packets. The
	 * rejection rolls the sent counters back, and the data stays
	 * queued for the replay.
	 */
	stream.tx_buf.base_offset = 0U;
	stream.tx_buf.len = 100U;
	stream.bytes_sent = 100U;
	stream.replay_fin_pending = true;
	ep->tx_fc.bytes_sent = 100U;
	ep->tx_fc.max_data = 1000U;

	sys_slist_append(&ctx->endpoints, &ep->node);
	ret = quic_prepare_rejected_early_data_replay(ep);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	zassert_ok(ret, "Replay preparation failed (%d)", ret);
	zassert_equal(stream.bytes_sent, 0U, "Sent count not rolled back");

	/* STOP_SENDING arrives before the replay. The final size covers
	 * the queued data, so the connection counts all of it as sent.
	 */
	quic_test_reset_final_size = UINT64_MAX;
	ret = stop_sending_for_stream(ep, ctx, 0);
	zassert_true(ret >= 0, "STOP_SENDING handling failed (%d)", ret);
	zexpect_equal(quic_test_reset_final_size, 100U,
		      "Final size %" PRIu64 " is not the end of the queued data",
		      quic_test_reset_final_size);
	zexpect_equal(ep->tx_fc.bytes_sent, 100U,
		      "Connection counts %" PRIu64 " bytes sent, the peer counts 100",
		      ep->tx_fc.bytes_sent);

	/* The replay skips the reset stream without an error, which would
	 * stop the replay of the streams after it, and sends no FIN.
	 */
	sys_slist_append(&ctx->endpoints, &ep->node);
	ret = quic_replay_rejected_early_data(ep);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	zexpect_ok(ret, "Replay stopped at the reset stream (%d)", ret);
	zexpect_false(stream.replay_fin_pending, "FIN still pending on a reset stream");
	zexpect_equal(ep->tx_fc.bytes_sent, 100U,
		      "Replay changed the connection count to %" PRIu64,
		      ep->tx_fc.bytes_sent);

	zexpect_equal(atomic_get(&stream.refcount), 1, "Stream reference not given back");
	unlink_test_stream(&stream, ctx);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_549_stream_shutdown_failure_sets_errno)
{
	struct quic_stream *stream;
	int ret;

	multi_server_start();
	multi_client_connect(0);

	stream = zvfs_get_fd_obj(multi_client_stream[0], NULL, 0);
	zassert_not_null(stream, "No stream behind fd %d", multi_client_stream[0]);

	/* The sending half was reset, so no FIN can be sent */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	stream->tx_reset = true;
	k_mutex_unlock(&stream->tx_lock);

	/* A failed shutdown() returns -1 and sets errno, as for any socket */
	errno = 0;
	ret = zsock_shutdown(multi_client_stream[0], ZSOCK_SHUT_WR);
	zexpect_equal(ret, -1, "shutdown() returned %d", ret);
	zexpect_equal(errno, EPIPE, "shutdown() set errno to %d", errno);

	multi_server_stop(1);
}

/* Wait for a stream of the peer and accept it */
static int accept_peer_stream(int conn_sock)
{
	struct zsock_pollfd pfd = {
		.fd = conn_sock,
		.events = ZSOCK_POLLIN,
	};
	int ret;

	ret = zsock_poll(&pfd, 1, 5 * POLL_TIMEOUT_MS);
	if (ret <= 0) {
		return -1;
	}

	return zsock_accept(conn_sock, NULL, NULL);
}

/* Open a unidirectional stream on a connection and send one byte on it, so
 * that the peer sees the stream, and accept the stream on the other end.
 */
static void open_uni_stream_pair(int conn_sock, enum quic_stream_initiator initiator,
				 int peer_conn_sock, int *own, int *peer)
{
	static const uint8_t byte = 'u';
	int ret;

	*own = quic_stream_open(conn_sock, initiator, QUIC_STREAM_UNIDIRECTIONAL, 0);
	zassert_true(*own >= 0, "Cannot open a unidirectional stream (%d)", *own);

	ret = quic_test_send_all(*own, &byte, sizeof(byte));
	zassert_ok(ret, "Cannot send on a send-only stream (%d)", ret);

	*peer = accept_peer_stream(peer_conn_sock);
	zassert_true(*peer >= 0, "The unidirectional stream was not accepted (%d)", errno);
}

/* The peer checks the direction of every stream frame, so a frame sent in
 * the wrong direction closes the connection, and the echo on the
 * bidirectional stream fails after it.
 */
ZTEST(net_socket_quic, test_551_send_only_stream_sends_no_stop_sending)
{
	int client_uni;
	int server_copy;
	int ret;

	multi_server_start();
	multi_client_connect(0);

	open_uni_stream_pair(multi_client_sock[0], QUIC_STREAM_CLIENT, multi_srv.conn[0],
			     &client_uni, &server_copy);

	/* The stream is send-only for the client, so shutting down its
	 * receiving half sends no STOP_SENDING (RFC 9000 ch. 19.5).
	 */
	ret = zsock_shutdown(client_uni, ZSOCK_SHUT_RD);
	zexpect_ok(ret, "shutdown(SHUT_RD) of a send-only stream failed (%d)", errno);
	multi_client_echo(multi_client_stream[0], 0xb0);

	/* It is receive-only for the server, which sends no FIN on it when
	 * it closes it (ch. 19.8).
	 */
	ret = zsock_close(server_copy);
	zexpect_ok(ret, "Cannot close a receive-only stream (%d)", errno);
	multi_client_echo(multi_client_stream[0], 0xb1);

	ret = zsock_close(client_uni);
	zexpect_ok(ret, "Cannot close a send-only stream (%d)", errno);

	multi_server_stop(1);
}

ZTEST(net_socket_quic, test_558_receive_only_stream_sends_nothing)
{
	static const uint8_t byte = 'u';
	int server_uni;
	int client_copy;
	int ret;

	multi_server_start();
	multi_client_connect(0);

	open_uni_stream_pair(multi_srv.conn[0], QUIC_STREAM_SERVER, multi_client_sock[0],
			     &server_uni, &client_copy);

	/* The stream is receive-only for the client. Nothing can be sent on
	 * it, and neither shutdown() nor close() sends a FIN on it
	 * (RFC 9000 ch. 19.8).
	 */
	errno = 0;
	ret = zsock_send(client_copy, &byte, sizeof(byte), 0);
	zexpect_equal(ret, -1, "send() on a receive-only stream returned %d", ret);
	zexpect_equal(errno, EPIPE, "send() on a receive-only stream set errno to %d", errno);
	multi_client_echo(multi_client_stream[0], 0xb2);

	ret = zsock_shutdown(client_copy, ZSOCK_SHUT_WR);
	zexpect_ok(ret, "shutdown(SHUT_WR) of a receive-only stream failed (%d)", errno);
	multi_client_echo(multi_client_stream[0], 0xb3);

	ret = zsock_close(client_copy);
	zexpect_ok(ret, "Cannot close a receive-only stream (%d)", errno);
	multi_client_echo(multi_client_stream[0], 0xb4);

	ret = zsock_close(server_uni);
	zexpect_ok(ret, "Cannot close a send-only stream (%d)", errno);

	multi_server_stop(1);
}

static void blocking_recv_thread(void *p1, void *p2, void *p3)
{
	int *ret = p2;
	uint8_t byte;

	ARG_UNUSED(p3);

	*ret = zsock_recv(POINTER_TO_INT(p1), &byte, sizeof(byte), 0);
}

ZTEST(net_socket_quic, test_584_send_only_stream_reads_end_of_stream)
{
	static K_THREAD_STACK_DEFINE(stack, 2048);
	static struct k_thread thread;
	static int recv_ret;
	uint8_t byte;
	int client_uni;
	int server_copy;
	int ret;

	multi_server_start();
	multi_client_connect(0);

	open_uni_stream_pair(multi_client_sock[0], QUIC_STREAM_CLIENT, multi_srv.conn[0],
			     &client_uni, &server_copy);

	/* The stream is send-only for the client, nothing arrives on it.
	 * A blocking recv() returns the end of the stream at once, as after
	 * shutdown(SHUT_RD), instead of waiting until the connection closes.
	 */
	recv_ret = -2;
	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack),
			blocking_recv_thread, INT_TO_POINTER(client_uni), &recv_ret, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	ret = k_thread_join(&thread, K_SECONDS(1));
	zexpect_ok(ret, "recv() on a send-only stream blocked");

	if (ret != 0) {
		struct quic_stream *stream = zvfs_get_fd_obj(client_uni, NULL, 0);

		/* Let the blocked recv() go the way a reset of the stream does */
		zassert_not_null(stream, "No stream behind fd %d", client_uni);
		k_mutex_lock(&stream->cond.data_available, K_FOREVER);
		stream->rx_buf.fin_received = true;
		k_condvar_signal(&stream->cond.recv);
		k_mutex_unlock(&stream->cond.data_available);

		ret = k_thread_join(&thread, K_SECONDS(1));
		zassert_ok(ret, "recv() did not return after it was woken up");
	}

	zexpect_equal(recv_ret, 0, "recv() on a send-only stream returned %d", recv_ret);

	/* The missing halves are closed by definition, so shutting them down
	 * succeeds and sends nothing that would close the connection.
	 */
	ret = zsock_shutdown(client_uni, ZSOCK_SHUT_RD);
	zexpect_ok(ret, "shutdown(SHUT_RD) of a send-only stream failed (%d)", errno);

	ret = zsock_recv(client_uni, &byte, sizeof(byte), 0);
	zexpect_equal(ret, 0, "recv() after shutdown(SHUT_RD) returned %d (%d)", ret, errno);

	ret = zsock_shutdown(server_copy, ZSOCK_SHUT_WR);
	zexpect_ok(ret, "shutdown(SHUT_WR) of a receive-only stream failed (%d)", errno);
	multi_client_echo(multi_client_stream[0], 0xb5);

	ret = zsock_close(server_copy);
	zexpect_ok(ret, "Cannot close a receive-only stream (%d)", errno);
	ret = zsock_close(client_uni);
	zexpect_ok(ret, "Cannot close a send-only stream (%d)", errno);

	multi_server_stop(1);
}

ZTEST(net_socket_quic, test_552_readvertise_skips_send_only_streams)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	static struct quic_stream peer_bidi;
	static struct quic_stream own_uni;
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54398");

	ep->is_server = true;
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* As a server, stream 0 is a bidirectional stream of the client and
	 * stream 3 a unidirectional stream of our own. Both have a limit that
	 * was not advertised yet, but we receive nothing on stream 3, and
	 * the peer would take a MAX_STREAM_DATA for it as a connection error
	 * (RFC 9000 ch. 19.10).
	 */
	link_test_stream(&peer_bidi, ctx, ep, 0);
	link_test_stream(&own_uni, ctx, ep, 3);
	peer_bidi.local_max_data = 100U;
	own_uni.local_max_data = 100U;
	atomic_set(&peer_bidi.refcount, 1);
	atomic_set(&own_uni.refcount, 1);

	quic_readvertise_flow_control(ep);

	zexpect_equal(peer_bidi.local_max_data_sent, 100U,
		      "The limit of a stream we receive on was not advertised");
	zexpect_equal(own_uni.local_max_data_sent, 0U,
		      "A limit was advertised for a send-only stream");
	zexpect_equal(atomic_get(&peer_bidi.refcount), 1, "Stream reference not given back");
	zexpect_equal(atomic_get(&own_uni.refcount), 1, "Stream reference changed");

	unlink_test_stream(&own_uni, ctx);
	unlink_test_stream(&peer_bidi, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_503_close_notifies_only_its_connection)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx_a;
	struct quic_context *ctx_b;
	int sock_a;
	int sock_b;
	int ret;

	ctx_a = open_test_listener(&sock_a, "127.0.0.1:54355");
	ctx_b = open_test_listener(&sock_b, "127.0.0.1:54356");

	/* Use the contexts as connections. The endpoint belongs to the
	 * first one only.
	 */
	ctx_a->is_listening = false;
	ctx_b->is_listening = false;
	ep->handshake.completed = true;
	sys_slist_append(&ctx_a->endpoints, &ep->node);
	k_sem_reset(&ctx_a->incoming.stream_sem);
	k_sem_reset(&ctx_b->incoming.stream_sem);
	ctx_b->error_code = 0;

	quic_endpoint_notify_streams_closed(ep);

	zexpect_equal(k_sem_count_get(&ctx_a->incoming.stream_sem), 1,
		      "The connection of the endpoint was not woken");
	zexpect_equal(ctx_a->error_code, ECONNRESET, "Wrong error %d", ctx_a->error_code);
	zexpect_true(ctx_a->closed, "The connection of the endpoint was not closed");

	zexpect_equal(k_sem_count_get(&ctx_b->incoming.stream_sem), 0,
		      "Another connection was woken");
	zexpect_equal(ctx_b->error_code, 0, "Another connection got error %d", ctx_b->error_code);
	zexpect_false(ctx_b->closed, "Another connection was closed");

	(void)sys_slist_find_and_remove(&ctx_a->endpoints, &ep->node);
	ctx_a->is_listening = true;
	ctx_b->is_listening = true;

	ret = quic_connection_close(sock_a);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock_a, -errno);
	ret = quic_connection_close(sock_b);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock_b, -errno);
}

ZTEST(net_socket_quic, test_531_failed_connection_leaves_its_listener_open)
{
	static struct quic_stream waiting;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54381");

	/* A connection of the listener that is not accepted yet, with a
	 * stream the peer opened, goes away.
	 */
	ep->is_server = true;
	ep->parent = ctx->listen;
	ep->handshake.completed = true;
	sys_slist_append(&ctx->endpoints, &ep->node);
	link_test_stream(&waiting, ctx, ep, 0);
	k_sem_reset(&ctx->incoming.stream_sem);
	ctx->error_code = 0;

	quic_endpoint_notify_streams_closed(ep);

	zexpect_is_null(waiting.ep, "The stream of the connection was not notified");
	zexpect_equal(ctx->error_code, 0, "The listener got error %d", ctx->error_code);
	zexpect_false(ctx->closed, "The listener was closed");
	zexpect_equal(k_sem_count_get(&ctx->incoming.stream_sem), 0, "The listener was woken");

	/* Its own endpoint going away closes the listener */
	quic_endpoint_notify_streams_closed(ctx->listen);

	zexpect_equal(ctx->error_code, ECONNRESET, "Wrong error %d", ctx->error_code);
	zexpect_true(ctx->closed, "The listener was not closed");

	unlink_test_stream(&waiting, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	ctx->error_code = 0;
	ctx->closed = false;
	ep->parent = NULL;

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_504_closed_connection_hangs_up_with_streams_waiting)
{
	static struct quic_stream waiting;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct zsock_pollfd pfd;
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54357");

	/* Use the context as a connection whose peer opened a stream that
	 * is not accepted yet, and then closed the connection.
	 */
	ctx->is_listening = false;
	sys_slist_append(&ctx->endpoints, &ep->node);
	link_test_stream(&waiting, ctx, ep, 3);
	k_fifo_put(&ctx->incoming.stream_q, &waiting);
	ctx->closed = true;

	pfd.fd = sock;
	pfd.events = ZSOCK_POLLIN;
	pfd.revents = 0;
	ret = zsock_poll(&pfd, 1, 0);
	zexpect_equal(ret, 1, "poll() returned %d", ret);
	zexpect_true((pfd.revents & ZSOCK_POLLIN) != 0, "The waiting stream is not reported");
	zexpect_true((pfd.revents & ZSOCK_POLLHUP) != 0, "The hang-up is not reported");

	(void)k_fifo_get(&ctx->incoming.stream_q, K_NO_WAIT);
	unlink_test_stream(&waiting, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	ctx->closed = false;
	ctx->is_listening = true;

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

static void notify_streams_closed_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	quic_endpoint_notify_streams_closed(p1);
}

ZTEST(net_socket_quic, test_545_closing_endpoint_unlinks_streams_under_lock)
{
	static K_THREAD_STACK_DEFINE(stack, 4096);
	static struct k_thread thread;
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54390");
	ctx->is_listening = false;
	ep->handshake.completed = true;
	sys_slist_append(&ctx->endpoints, &ep->node);
	link_test_stream(&stream, ctx, ep, 0);
	k_sem_reset(&ctx->incoming.stream_sem);

	/* A stream that is released unlinks itself holding streams_lock only,
	 * so the close of its endpoint must not change the list meanwhile.
	 */
	quic_test_streams_lock(true);

	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack),
			notify_streams_closed_thread, ep, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_sleep(K_MSEC(10));

	zexpect_true(sys_slist_find(&ctx->streams, &stream.node, NULL),
		     "Stream unlinked while the stream list is locked");
	zexpect_equal_ptr(stream.ep, ep, "Stream closed while the stream list is locked");

	quic_test_streams_lock(false);

	ret = k_thread_join(&thread, K_SECONDS(1));
	zassert_ok(ret, "Endpoint close did not finish (%d)", ret);

	zexpect_false(sys_slist_find(&ctx->streams, &stream.node, NULL),
		      "Stream of the closed endpoint still linked");
	zexpect_is_null(stream.ep, "Stream of the closed endpoint not closed");
	zexpect_true(ctx->closed, "Connection of the endpoint not closed");

	unlink_test_stream(&stream, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	ctx->is_listening = true;

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

static struct quic_stream *find_stream_result;

static void find_stream_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	find_stream_result = quic_find_stream(p1, p2, 0);
}

ZTEST(net_socket_quic, test_546_stream_lookup_walks_the_list_under_lock)
{
	static K_THREAD_STACK_DEFINE(stack, 4096);
	static struct k_thread thread;
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54391");
	link_test_stream(&stream, ctx, ep, 0);
	atomic_set(&stream.refcount, 1);
	find_stream_result = NULL;

	/* The list is changed under streams_lock, so a lookup has to wait */
	quic_test_streams_lock(true);

	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack),
			find_stream_thread, ctx, ep, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_sleep(K_MSEC(10));

	zexpect_equal(k_thread_join(&thread, K_NO_WAIT), -EBUSY,
		      "Stream looked up while the stream list is locked");

	quic_test_streams_lock(false);

	ret = k_thread_join(&thread, K_SECONDS(1));
	zassert_ok(ret, "Stream lookup did not finish (%d)", ret);

	zexpect_equal_ptr(find_stream_result, &stream, "Stream not found");
	zexpect_equal(atomic_get(&stream.refcount), 2, "Lookup did not take a reference");
	atomic_set(&stream.refcount, 1);

	unlink_test_stream(&stream, ctx);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

static void max_data_thread(void *p1, void *p2, void *p3)
{
	const uint8_t payload[] = {
		QUIC_FRAME_TYPE_MAX_DATA,
		0x50, 0x00, /* Maximum data 4096 */
	};
	bool ack_only = false;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)handle_crypto_level_packet(p1, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, sizeof(payload), sizeof(payload),
					 &ack_only);
}

ZTEST(net_socket_quic, test_547_max_data_walks_the_stream_list_under_lock)
{
	static K_THREAD_STACK_DEFINE(stack, 4096);
	static struct k_thread thread;
	static struct quic_stream stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_context *ctx;
	unsigned int signaled;
	int result;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54392");
	ctx->is_listening = false;
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);
	link_test_stream(&stream, ctx, ep, 0);
	k_poll_signal_init(&stream.send.signal);
	ep->tx_fc.max_data = 1024U;

	/* MAX_DATA wakes the writers of every stream of the connection. The
	 * list is changed under streams_lock, so the walk has to wait.
	 */
	quic_test_streams_lock(true);

	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack),
			max_data_thread, ep, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_sleep(K_MSEC(10));

	k_poll_signal_check(&stream.send.signal, &signaled, &result);
	zexpect_equal(signaled, 0U, "Stream woken while the stream list is locked");

	quic_test_streams_lock(false);

	ret = k_thread_join(&thread, K_SECONDS(1));
	zassert_ok(ret, "MAX_DATA handling did not finish (%d)", ret);

	k_poll_signal_check(&stream.send.signal, &signaled, &result);
	zexpect_equal(signaled, 1U, "Stream not woken by MAX_DATA");
	zexpect_equal(ep->tx_fc.max_data, 4096U, "MAX_DATA not taken");

	unlink_test_stream(&stream, ctx);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	ctx->is_listening = true;

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* Feed a STREAM frame with the FIN bit and no data to the endpoint */
static int stream_fin_for_stream(struct quic_endpoint *ep, struct quic_context *ctx,
				 uint8_t stream_id)
{
	const uint8_t payload[] = {
		QUIC_FRAME_TYPE_STREAM_BASE | 0x01, /* FIN, data to the end */
		stream_id,
	};
	bool ack_only = false;
	int ret;

	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, sizeof(payload), sizeof(payload),
					 &ack_only);

	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	return ret;
}

/* Take the stream a frame just opened off the context, as if it had been
 * accepted and closed again.
 */
static struct quic_stream *take_opened_stream(struct quic_context *ctx, uint64_t stream_id)
{
	struct quic_stream *stream = k_fifo_get(&ctx->incoming.stream_q, K_NO_WAIT);

	zassert_not_null(stream, "Stream %" PRIu64 " was not opened", stream_id);
	zassert_equal(stream->id, stream_id, "Opened stream %" PRIu64 " instead of %" PRIu64,
		      stream->id, stream_id);
	zassert_true(sys_slist_find_and_remove(&ctx->streams, &stream->node),
		     "Stream %" PRIu64 " not on the context", stream_id);
	k_sem_reset(&ctx->incoming.stream_sem);

	return stream;
}

/* Put a stream back, so that closing the context releases it */
static void return_opened_stream(struct quic_context *ctx, struct quic_stream *stream)
{
	sys_slist_append(&ctx->streams, &stream->node);
	k_fifo_put(&ctx->incoming.stream_q, stream);
}

ZTEST(net_socket_quic, test_502_late_frame_does_not_reopen_a_closed_stream)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_stream *closed_4;
	struct quic_stream *closed_8;
	struct quic_stream *opened_0;
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54354");

	ep->is_server = true;
	ep->rx_sl.max_bidi = 8;
	ep->rx_sl.max_uni = 8;

	/* The peer opens streams 8 and 4, in that order as packets can be
	 * reordered. Opening 8 first must not stop 4 from being opened.
	 */
	ret = stream_fin_for_stream(ep, ctx, 8);
	zassert_true(ret >= 0, "STREAM frame for stream 8 failed (%d)", ret);
	closed_8 = take_opened_stream(ctx, 8);

	ret = stream_fin_for_stream(ep, ctx, 4);
	zassert_true(ret >= 0, "STREAM frame for stream 4 failed (%d)", ret);
	closed_4 = take_opened_stream(ctx, 4);

	/* Both are closed now. A late frame for either of them is ignored
	 * and does not open the stream again.
	 */
	ret = stream_fin_for_stream(ep, ctx, 8);
	zexpect_true(ret >= 0, "Late frame for stream 8 failed (%d)", ret);
	ret = stream_fin_for_stream(ep, ctx, 4);
	zexpect_true(ret >= 0, "Late frame for stream 4 failed (%d)", ret);
	zexpect_true(k_fifo_is_empty(&ctx->incoming.stream_q),
		     "A closed peer stream was opened again");

	/* Stream 0 was opened implicitly by stream 4 (RFC 9000 ch. 2.1) but
	 * not used yet, so it can still be opened.
	 */
	ret = stream_fin_for_stream(ep, ctx, 0);
	zassert_true(ret >= 0, "STREAM frame for stream 0 failed (%d)", ret);
	opened_0 = take_opened_stream(ctx, 0);

	/* A stream of our own that was opened and closed, stream 1 */
	ctx->stream_id_counter[QUIC_STREAM_ID_COUNTER_BIDI] = 1;
	ret = stream_fin_for_stream(ep, ctx, 1);
	zexpect_true(ret >= 0, "Late frame for our stream 1 failed (%d)", ret);
	zexpect_true(k_fifo_is_empty(&ctx->incoming.stream_q),
		     "A closed stream of our own was opened as a peer stream");

	/* Stream 5 is the next one of our own and was never opened, so a
	 * frame for it closes the connection (RFC 9000 ch. 19.8).
	 */
	ret = stream_fin_for_stream(ep, ctx, 5);
	zexpect_equal(ret, -EPROTO,
		      "A frame for a stream of our own that was never opened must "
		      "close the connection (%d)", ret);
	zexpect_true(k_fifo_is_empty(&ctx->incoming.stream_q),
		     "A stream of our own that was never opened was opened as a peer stream");
	ctx->stream_id_counter[QUIC_STREAM_ID_COUNTER_BIDI] = 0;

	return_opened_stream(ctx, opened_0);
	return_opened_stream(ctx, closed_4);
	return_opened_stream(ctx, closed_8);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_508_unused_stream_ids_stay_unopened)
{
	struct quic_stream_seq_set set = { 0 };
	uint64_t top = ARRAY_SIZE(set.gaps);

	/* The peer leaves stream 0 unused while it opens and closes more
	 * streams than any fixed window would cover. Stream 0 is opened
	 * implicitly only and can still be used later.
	 */
	for (uint64_t seq = 1; seq <= 70; seq++) {
		zassert_true(stream_seq_gaps_fit(&set, seq), "No room for stream %" PRIu64, seq);
		stream_seq_mark_opened(&set, seq);
	}

	zexpect_false(stream_seq_was_opened(&set, 0), "An unused stream was taken as opened");
	zexpect_true(stream_seq_was_opened(&set, 1), "An opened stream was not taken as opened");
	zexpect_true(stream_seq_was_opened(&set, 70), "An opened stream was not taken as opened");
	zexpect_false(stream_seq_was_opened(&set, 71),
		      "A stream not opened yet was taken as opened");

	stream_seq_mark_opened(&set, 0);
	zexpect_true(stream_seq_was_opened(&set, 0), "A late first stream was not opened");
	zexpect_equal(set.gap_count, 0, "%u unused streams left", set.gap_count);

	/* Packets reordered: the highest stream the gaps allow comes first,
	 * then each lower one. All of them can be opened.
	 */
	memset(&set, 0, sizeof(set));
	zassert_true(stream_seq_gaps_fit(&set, top), "No room for stream %" PRIu64, top);
	stream_seq_mark_opened(&set, top);

	for (uint64_t seq = 0; seq < top; seq++) {
		zexpect_false(stream_seq_was_opened(&set, seq),
			      "Stream %" PRIu64 " taken as opened before it was used", seq);
	}

	for (uint64_t seq = top; seq > 0; seq--) {
		stream_seq_mark_opened(&set, seq - 1U);
	}

	for (uint64_t seq = 0; seq <= top; seq++) {
		zexpect_true(stream_seq_was_opened(&set, seq),
			     "Stream %" PRIu64 " not opened", seq);
	}

	/* Leaving more streams unused than there is room for is more than
	 * the peer may open.
	 */
	memset(&set, 0, sizeof(set));
	zexpect_false(stream_seq_gaps_fit(&set, top + 1U),
		      "Room claimed for more unused streams than can be kept");
}

ZTEST(net_socket_quic, test_506_orphan_release_keeps_a_held_endpoint)
{
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4433),
		.sin_addr = { { { 192, 0, 2, 1 } } },
	};
	struct quic_endpoint *ep;

	/* A client endpoint that is on no connection, as left behind by a
	 * failed open
	 */
	ep = quic_test_endpoint_alloc();
	zassert_not_null(ep, "Cannot allocate an endpoint");
	ep->is_server = false;
	ep->handshake.completed = true;
	ep->sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(ep->sock >= 0, "Cannot create a socket (%d)", errno);
	memcpy(&ep->remote_addr, &remote, sizeof(remote));

	/* Someone else, such as the receive path in the middle of a packet,
	 * holds the endpoint too.
	 */
	atomic_inc(&ep->refcount);

	quic_release_orphan_client_endpoints((struct net_sockaddr *)&remote);
	zexpect_equal(atomic_get(&ep->refcount), 1,
		      "The reference of another holder was dropped");

	quic_release_orphan_client_endpoints((struct net_sockaddr *)&remote);
	zexpect_equal(atomic_get(&ep->refcount), 1, "The list reference was dropped twice");

	/* Let the other holder go as well */
	ep->list_ref_dropped = false;
	quic_release_orphan_client_endpoints((struct net_sockaddr *)&remote);
	zexpect_equal(atomic_get(&ep->refcount), 0, "The endpoint was not released");
}

ZTEST(net_socket_quic, test_523_orphan_release_leaves_a_closing_context_alone)
{
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4433),
		.sin_addr = { { { 192, 0, 2, 2 } } },
	};
	struct quic_endpoint *ep;
	struct quic_context *ctx;
	atomic_val_t ctx_ref;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54367");

	/* A client endpoint on a context, held also by the receive path */
	ep = quic_test_endpoint_alloc();
	zassert_not_null(ep, "Cannot allocate an endpoint");
	ep->is_server = false;
	ep->handshake.completed = true;
	ep->sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(ep->sock >= 0, "Cannot create a socket (%d)", errno);
	memcpy(&ep->remote_addr, &remote, sizeof(remote));
	sys_slist_append(&ctx->endpoints, &ep->node);
	atomic_inc(&ep->refcount);

	/* The context is being released: its reference count has reached
	 * zero, but its teardown has not taken the locks yet. The endpoint
	 * is still on its list and not an orphan.
	 */
	ctx_ref = atomic_get(&ctx->refcount);
	atomic_set(&ctx->refcount, 0);
	quic_release_orphan_client_endpoints((struct net_sockaddr *)&remote);
	atomic_set(&ctx->refcount, ctx_ref);

	zexpect_false(ep->list_ref_dropped, "List reference taken from a closing context");
	zexpect_equal(atomic_get(&ep->refcount), 2, "Reference dropped by the orphan cleanup");

	/* The teardown drops the list reference, once */
	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zexpect_equal(atomic_get(&ep->refcount), 1,
		      "The reference of the receive path was dropped too");

	/* Let the receive path go */
	quic_test_endpoint_unref(ep);
}

ZTEST(net_socket_quic, test_519_listener_kept_by_its_connections_is_not_taken_over)
{
	static const char addr_str[] = "127.0.0.1:54364";
	struct net_sockaddr_storage addr;
	struct quic_endpoint *listener;
	struct quic_context *ctx;
	sec_tag_t sec_tags[] = { SERVER_CERTIFICATE_TAG };
	int sock;
	int ret;

	zassert_true(net_ipaddr_parse(addr_str, strlen(addr_str), (struct net_sockaddr *)&addr),
		     "Cannot parse %s", addr_str);

	ctx = open_test_listener(&sock, addr_str);
	listener = ctx->listen;
	zassert_not_null(listener, "No listener");

	/* A live listener cannot be opened a second time */
	ret = quic_connection_open(NULL, (struct net_sockaddr *)&addr);
	zexpect_equal(ret, -EADDRINUSE, "Second listener on the same address (%d)", ret);
	if (ret >= 0) {
		(void)quic_connection_close(ret);
	}

	zexpect_equal(atomic_get(&listener->refcount), 1,
		      "The refused listener kept a reference");

	/* A connection still holds the listener as its parent when the
	 * listening socket is closed, for example when a server stops
	 */
	atomic_inc(&listener->refcount);
	held_listener = listener;

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zassert_equal(atomic_get(&listener->refcount), 1,
		      "Listener not kept by its connection alone");

	/* The address is in use until the connection lets the listener go */
	ret = quic_connection_open(NULL, (struct net_sockaddr *)&addr);
	zexpect_equal(ret, -EADDRINUSE, "Listener kept by a connection taken over (%d)", ret);
	if (ret >= 0) {
		(void)quic_connection_close(ret);
	}

	zexpect_equal(atomic_get(&listener->refcount), 1,
		      "The refused listener kept a reference");

	/* Let the connection go */
	held_listener = NULL;
	quic_test_endpoint_unref(listener);
	zexpect_equal(atomic_get(&listener->refcount), 0, "Listener not released");

	/* The address can be listened on again, with a new listener */
	ctx = open_test_listener(&sock, addr_str);
	zexpect_not_null(ctx->listen, "No listener");

	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, sec_tags,
			       sizeof(sec_tags));
	zexpect_ok(ret, "Cannot configure the new listener (%d)", -errno);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST(net_socket_quic, test_559_closed_listener_starts_no_connection)
{
	static const char addr_str[] = "127.0.0.1:54396";
	static const uint8_t version[] = { 0x00, 0x00, 0x00, 0x01 };
	static const uint8_t dcid[] = { 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x60, 0x61 };
	static const uint8_t scid[] = { 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78 };
	struct net_sockaddr_in src_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4447),
	};
	uint8_t packet[32 + CONFIG_QUIC_TOKEN_MAX_LEN];
	uint8_t token[CONFIG_QUIC_TOKEN_MAX_LEN];
	struct quic_token_validation validation;
	struct quic_long_header_info info;
	struct quic_endpoint *listener;
	struct quic_context *ctx;
	size_t token_len;
	size_t len = 0;
	int sock;
	int ret;

	ret = net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &src_addr.sin_addr);
	zassert_ok(ret, "Cannot parse %s (%d)", REMOTE_ADDR_IPV4, ret);

	/* The Initial packet that a client sends again after a Retry. Its
	 * token passes the address validation, so a listener that is open
	 * starts a connection for it.
	 */
	ret = quic_build_address_token(QUIC_TOKEN_RETRY, (struct net_sockaddr *)&src_addr,
				       dcid, sizeof(dcid), token, sizeof(token), &token_len);
	zassert_ok(ret, "Cannot build a Retry token (%d)", ret);

	packet[len++] = 0xc0; /* Long header, Initial packet */
	memcpy(&packet[len], version, sizeof(version));
	len += sizeof(version);
	packet[len++] = sizeof(dcid);
	memcpy(&packet[len], dcid, sizeof(dcid));
	len += sizeof(dcid);
	packet[len++] = sizeof(scid);
	memcpy(&packet[len], scid, sizeof(scid));
	len += sizeof(scid);
	packet[len++] = 0x40 | (token_len >> 8); /* Token length, 2 byte varint */
	packet[len++] = token_len & 0xff;
	memcpy(&packet[len], token, token_len);
	len += token_len;
	packet[len++] = 0x01; /* Length: the packet number only */
	packet[len++] = 0x00; /* Packet number */

	ret = quic_parse_long_header(&info, packet, len);
	zassert_ok(ret, "Long header parse failed (%d)", ret);

	ctx = open_test_listener(&sock, addr_str);
	listener = ctx->listen;
	zassert_not_null(listener, "No listener");

	/* A connection still holds the listener as its parent when the
	 * listening socket is closed
	 */
	atomic_inc(&listener->refcount);
	held_listener = listener;

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zassert_equal(atomic_get(&listener->refcount), 1,
		      "Listener not kept by its connection alone");

	/* The UDP socket of the listener is still open, so the packet of a
	 * new client reaches it
	 */
	ret = process_long_header(listener, (struct net_sockaddr *)&src_addr,
				  sizeof(src_addr), &info, 1200);
	zexpect_equal(ret, 1, "Initial packet on a closed listener not dropped (%d)", ret);
	zexpect_equal(atomic_get(&listener->refcount), 1,
		      "A closed listener started a connection");

	/* The token is still unused: the packet was turned away before its
	 * address validation, not by it
	 */
	ret = quic_validate_address_token((struct net_sockaddr *)&src_addr,
					  token, token_len, &validation);
	zexpect_ok(ret, "The token of the dropped packet was used (%d)", ret);

	/* Once the connection lets the listener go, the address is free */
	held_listener = NULL;
	quic_test_endpoint_unref(listener);
	zexpect_equal(atomic_get(&listener->refcount), 0, "Listener not released");

	ctx = open_test_listener(&sock, addr_str);
	zexpect_not_null(ctx->listen, "No listener");

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* Test 580: an Initial packet that arrives while the listening socket is
 * being closed starts no connection. The close lets go of the listening
 * context before it takes contexts_lock and marks the listener, so in
 * between the receive path finds the listener on no context and not yet
 * marked as closed.
 */
ZTEST(net_socket_quic, test_580_listener_being_closed_starts_no_connection)
{
	static const char addr_str[] = "127.0.0.1:54440";
	static const uint8_t version[] = { 0x00, 0x00, 0x00, 0x01 };
	static const uint8_t dcid[] = { 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x60, 0x63 };
	static const uint8_t scid[] = { 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x7a };
	static uint8_t packet[64 + CONFIG_QUIC_TOKEN_MAX_LEN + 128];
	struct net_sockaddr_in src_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4449),
	};
	struct quic_endpoint *client = reset_test_ep(&test_ep_b);
	uint8_t token[CONFIG_QUIC_TOKEN_MAX_LEN];
	sec_tag_t sec_tags[] = { SERVER_CERTIFICATE_TAG };
	struct net_sockaddr_storage addr = { 0 };
	uint8_t payload[100] = { 0x01 }; /* PING, then PADDING */
	const size_t pn_len = 2;
	const size_t tag_len = 16;
	struct quic_long_header_info info;
	struct quic_endpoint *listener;
	struct quic_context *ctx;
	atomic_val_t listener_ref;
	atomic_val_t ctx_ref;
	size_t pn_offset;
	size_t ct_len = 0;
	size_t token_len;
	size_t len = 0;
	int sock;
	int ret;

	zassert_true(net_ipaddr_parse(addr_str, strlen(addr_str), (struct net_sockaddr *)&addr),
		     "Cannot parse %s", addr_str);

	ret = net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &src_addr.sin_addr);
	zassert_ok(ret, "Cannot parse %s (%d)", REMOTE_ADDR_IPV4, ret);

	ret = quic_build_address_token(QUIC_TOKEN_RETRY, (struct net_sockaddr *)&src_addr,
				       dcid, sizeof(dcid), token, sizeof(token), &token_len);
	zassert_ok(ret, "Cannot build a Retry token (%d)", ret);

	/* The Initial packet of a client after a Retry, protected with the
	 * client Initial keys of dcid (RFC 9001 ch. 5.2). It must decrypt:
	 * the receive path frees a new connection whose first packet does
	 * not, which would hide a connection started on the closing listener.
	 */
	zassert_true(quic_conn_init_setup(client, dcid, sizeof(dcid)),
		     "Cannot set up the client Initial keys");

	packet[len++] = 0xc0 | (pn_len - 1); /* Long header, Initial packet */
	memcpy(&packet[len], version, sizeof(version));
	len += sizeof(version);
	packet[len++] = sizeof(dcid);
	memcpy(&packet[len], dcid, sizeof(dcid));
	len += sizeof(dcid);
	packet[len++] = sizeof(scid);
	memcpy(&packet[len], scid, sizeof(scid));
	len += sizeof(scid);
	packet[len++] = 0x40 | (token_len >> 8); /* Token length, 2 byte varint */
	packet[len++] = token_len & 0xff;
	memcpy(&packet[len], token, token_len);
	len += token_len;
	packet[len++] = 0x40 | ((pn_len + sizeof(payload) + tag_len) >> 8); /* Length */
	packet[len++] = (pn_len + sizeof(payload) + tag_len) & 0xff;
	pn_offset = len;
	packet[len++] = 0x00; /* Packet number 0 */
	packet[len++] = 0x00;

	ret = quic_encrypt_payload(&client->crypto.initial.tx.pp, 0, packet, len,
				   payload, sizeof(payload), &packet[len], sizeof(packet) - len,
				   &ct_len);
	zassert_ok(ret, "Cannot protect the payload (%d)", ret);
	len += ct_len;

	ret = quic_encrypt_header(packet, len, pn_offset, pn_len,
				  client->crypto.initial.tx.hp.key_id,
				  client->crypto.initial.tx.hp.cipher_algo);
	zassert_ok(ret, "Cannot protect the header (%d)", ret);

	quic_test_destroy_ciphers(&client->crypto.initial.tx);
	quic_test_destroy_ciphers(&client->crypto.initial.rx);

	ret = quic_parse_long_header(&info, packet, len);
	zassert_ok(ret, "Long header parse failed (%d)", ret);

	ctx = open_test_listener(&sock, addr_str);
	listener = ctx->listen;
	zassert_not_null(listener, "No listener");

	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, sec_tags,
			       sizeof(sec_tags));
	zassert_ok(ret, "Cannot set the server certificate (%d)", -errno);

	listener_ref = atomic_get(&listener->refcount);

	/* The close of the listening socket has dropped the last context
	 * reference but has not taken contexts_lock yet
	 */
	ctx_ref = atomic_get(&ctx->refcount);
	atomic_set(&ctx->refcount, 0);

	ret = process_long_header(listener, (struct net_sockaddr *)&src_addr,
				  sizeof(src_addr), &info, 1200);

	atomic_set(&ctx->refcount, ctx_ref);

	zexpect_equal(ret, 1, "Initial packet on a closing listener not dropped (%d)", ret);
	zexpect_equal(atomic_get(&listener->refcount), listener_ref,
		      "A closing listener started a connection");

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);

	/* Nothing holds the listener after the close, so its address is free */
	sock = quic_connection_open(NULL, (struct net_sockaddr *)&addr);
	zexpect_true(sock >= 0, "Cannot listen on %s again after the close (%d)", addr_str, sock);

	if (sock >= 0) {
		ret = quic_connection_close(sock);
		zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	}
}

ZTEST(net_socket_quic, test_536_timeout_drops_the_list_reference_once)
{
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4433),
		.sin_addr = { { { 192, 0, 2, 3 } } },
	};
	struct quic_endpoint *ep;
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54374");

	/* A client endpoint on a context, held also by the receive path */
	ep = quic_test_endpoint_alloc();
	zassert_not_null(ep, "Cannot allocate an endpoint");
	ep->is_server = false;
	ep->handshake.completed = true;
	ep->sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(ep->sock >= 0, "Cannot create a socket (%d)", errno);
	memcpy(&ep->remote_addr, &remote, sizeof(remote));
	atomic_inc(&ep->refcount);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* Nothing has been received for longer than the idle timeout, which
	 * no PTO floor extends. The sleep makes that hold also when the test
	 * runs right after boot.
	 */
	ep->idle.idle_timeout_disabled = false;
	ep->idle.negotiated_timeout_ms = 1U;
	ep->idle.pto_floor_ms = 0;
	ep->idle.last_rx_time = 1;
	k_sleep(K_MSEC(2));

	quic_test_check_idle_timeouts();
	zexpect_true(ep->list_ref_dropped, "The timeout did not mark the list reference");
	zexpect_equal(atomic_get(&ep->refcount), 1,
		      "The timeout did not drop the list reference alone");

	/* The teardown unlinks the endpoint and leaves the reference of the
	 * receive path alone
	 */
	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zexpect_equal(atomic_get(&ep->refcount), 1,
		      "The teardown dropped the list reference again");

	/* The endpoint is still expired, a later check leaves it alone too */
	quic_test_check_idle_timeouts();
	zexpect_equal(atomic_get(&ep->refcount), 1,
		      "A later timeout check dropped another reference");

	/* Let the receive path go */
	quic_test_endpoint_unref(ep);
}

ZTEST(net_socket_quic, test_501_idle_timer_restarts_on_first_send_after_receive)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	int64_t stale = k_uptime_get() - 5000;
	uint64_t pn = 0;

	/* A packet from the peer was processed a while ago */
	quic_endpoint_restart_idle_timer(ep);
	ep->idle.last_rx_time = stale;

	/* A packet that does not ask for an acknowledgment is no activity */
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, pn++, 50, false,
				     false, 0);
	zexpect_equal(ep->idle.last_rx_time, stale,
		      "Idle timer restarted by a packet that is not ack-eliciting");

	/* The first ack-eliciting packet after the receive restarts it */
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, pn++, 100, true,
				     false, 0);
	zexpect_true(ep->idle.last_rx_time > stale,
		     "Idle timer not restarted by the first ack-eliciting packet");

	/* Further ones do not, or sending alone would keep the connection
	 * from ever timing out.
	 */
	ep->idle.last_rx_time = stale;
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, pn++, 100, true,
				     false, 0);
	zexpect_equal(ep->idle.last_rx_time, stale,
		      "Idle timer restarted again without a packet from the peer");

	/* After the next packet from the peer the same applies anew */
	quic_endpoint_restart_idle_timer(ep);
	ep->idle.last_rx_time = stale;
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, pn++, 100, true,
				     false, 0);
	zexpect_true(ep->idle.last_rx_time > stale,
		     "Idle timer not restarted by the first send after a receive");

	k_work_cancel_delayable(&ep->recovery.pto_work);
}

ZTEST(net_socket_quic, test_513_idle_timeout_negotiation)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint64_t floor_ms;

	/* RFC 9000 ch. 10.1: the minimum of the two values, or the sole
	 * advertised one when only one side advertises a timeout.
	 */
	ep->idle.local_max_idle_timeout_ms = 30000;
	ep->peer_params.max_idle_timeout = 0;
	quic_endpoint_negotiate_idle_timeout(ep);
	zexpect_equal(ep->idle.negotiated_timeout_ms, 30000, "Only ours: %" PRIu64,
		      ep->idle.negotiated_timeout_ms);

	ep->idle.local_max_idle_timeout_ms = 0;
	ep->peer_params.max_idle_timeout = 20000;
	quic_endpoint_negotiate_idle_timeout(ep);
	zexpect_equal(ep->idle.negotiated_timeout_ms, 20000, "Only the peer's: %" PRIu64,
		      ep->idle.negotiated_timeout_ms);
	zexpect_false(ep->idle.idle_timeout_disabled, "Idle timeout disabled");

	ep->idle.local_max_idle_timeout_ms = 30000;
	quic_endpoint_negotiate_idle_timeout(ep);
	zexpect_equal(ep->idle.negotiated_timeout_ms, 20000, "Both: %" PRIu64,
		      ep->idle.negotiated_timeout_ms);

	ep->idle.local_max_idle_timeout_ms = 0;
	ep->peer_params.max_idle_timeout = 0;
	quic_endpoint_negotiate_idle_timeout(ep);
	zexpect_true(ep->idle.idle_timeout_disabled, "Idle timeout not disabled");

	/* At least three times the PTO period, whatever was negotiated */
	floor_ms = 3U * (ep->recovery.smoothed_rtt / 1000U +
			 MAX(4U * (ep->recovery.rtt_var / 1000U), 1U) + QUIC_MAX_ACK_DELAY_MS);
	ep->idle.negotiated_timeout_ms = 10;
	zexpect_equal(quic_endpoint_idle_timeout_ms(ep), (int64_t)floor_ms,
		      "Idle timeout %" PRId64 " ms below three PTOs (%" PRIu64 " ms)",
		      quic_endpoint_idle_timeout_ms(ep), floor_ms);

	ep->idle.negotiated_timeout_ms = floor_ms + 1000U;
	zexpect_equal(quic_endpoint_idle_timeout_ms(ep), (int64_t)(floor_ms + 1000U),
		      "A longer negotiated idle timeout was not kept");
}

ZTEST(net_socket_quic, test_522_idle_timeout_floor_follows_rtt)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_ack_range range = { .start = 0, .end = 0 };
	struct quic_sent_pkt_info *sent = NULL;
	uint64_t floor_ms;

	/* Acknowledge a packet 100 ms after it was sent. The ACK path takes no
	 * RTT sample from a packet sent at uptime 0, so let time pass first.
	 */
	k_msleep(100);
	quic_recovery_on_packet_sent(ep, QUIC_SECRET_LEVEL_APPLICATION, 0, 100, true,
				     false, 0);

	ARRAY_FOR_EACH(ep->recovery.sent_pkts[2], i) {
		if (ep->recovery.sent_pkts[2][i].in_flight) {
			sent = &ep->recovery.sent_pkts[2][i];
		}
	}

	zassert_not_null(sent, "Sent packet not recorded");

	k_msleep(100);
	quic_recovery_on_ack_received(ep, QUIC_SECRET_LEVEL_APPLICATION, &range, 1, 0);
	k_work_cancel_delayable(&ep->recovery.pto_work);

	zexpect_true(ep->recovery.rtt_initialized && ep->recovery.smoothed_rtt >= 100000U,
		     "RTT sample not taken: %" PRIu64, ep->recovery.smoothed_rtt);

	/* The idle timeout check reads the floor stored with the idle state,
	 * so the ACK path has to update it with the RTT estimate.
	 */
	floor_ms = 3U * (ep->recovery.smoothed_rtt / 1000U +
			 MAX(4U * (ep->recovery.rtt_var / 1000U), 1U) + QUIC_MAX_ACK_DELAY_MS);
	ep->idle.negotiated_timeout_ms = 10;
	zexpect_equal(quic_endpoint_idle_timeout_ms(ep), (int64_t)floor_ms,
		      "Idle timeout %" PRId64 " ms, not three PTOs after the RTT sample (%" PRIu64
		      " ms)", quic_endpoint_idle_timeout_ms(ep), floor_ms);
}

ZTEST(net_socket_quic, test_561_idle_period_starts_before_the_timeout_is_enabled)
{
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4433),
		.sin_addr = { { { 192, 0, 2, 4 } } },
	};
	struct quic_endpoint *tx_ep = reset_test_ep(&test_ep_a);
	int64_t stale = k_uptime_get() - 100000;
	struct quic_endpoint *ep;
	struct quic_context *ctx;
	int sock;
	int ret;

	/* With our own value 0 the idle timeout is disabled until the peer's
	 * transport parameters are processed. A packet sent before that
	 * starts the idle period all the same.
	 */
	tx_ep->idle.idle_timeout_disabled = true;
	quic_endpoint_restart_idle_timer(tx_ep);
	tx_ep->idle.last_rx_time = stale;
	quic_recovery_on_packet_sent(tx_ep, QUIC_SECRET_LEVEL_APPLICATION, 0, 100, true,
				     false, 0);
	k_work_cancel_delayable(&tx_ep->recovery.pto_work);
	zexpect_true(tx_ep->idle.last_rx_time > stale,
		     "Idle timer not restarted by a send while the timeout was disabled");

	ctx = open_test_listener(&sock, "127.0.0.1:54397");

	/* A client endpoint on a context, held also by the receive path */
	ep = quic_test_endpoint_alloc();
	zassert_not_null(ep, "Cannot allocate an endpoint");
	ep->is_server = false;
	ep->handshake.completed = true;
	ep->sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(ep->sock >= 0, "Cannot create a socket (%d)", errno);
	memcpy(&ep->remote_addr, &remote, sizeof(remote));
	atomic_inc(&ep->refcount);
	sys_slist_append(&ctx->endpoints, &ep->node);

	/* Our own value is 0 and the connection started long ago */
	ep->idle.local_max_idle_timeout_ms = 0;
	ep->idle.idle_timeout_disabled = true;
	ep->idle.negotiated_timeout_ms = 0;
	ep->idle.pto_floor_ms = 0;
	ep->idle.last_rx_time = stale;

	/* The packet with the peer's transport parameters restarts the idle
	 * timer before the timeout is negotiated from them.
	 */
	quic_endpoint_restart_idle_timer(ep);
	zexpect_true(ep->idle.last_rx_time > stale,
		     "Idle timer not restarted while the timeout was disabled");

	ep->peer_params.max_idle_timeout = 20000;
	quic_endpoint_negotiate_idle_timeout(ep);
	zexpect_false(ep->idle.idle_timeout_disabled, "Idle timeout still disabled");

	/* The idle period counts from that packet, not from the start */
	quic_test_check_idle_timeouts();
	zexpect_false(ep->list_ref_dropped, "The handshake was counted as idle time");

	/* The teardown unlinks the endpoint and drops the list reference */
	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
	zexpect_equal(atomic_get(&ep->refcount), 1,
		      "The teardown did not drop the list reference alone");

	/* Let the receive path go */
	quic_test_endpoint_unref(ep);
}

ZTEST(net_socket_quic, test_562_local_idle_timeout_is_the_advertised_one)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint64_t advertised_ms = CONFIG_QUIC_MAX_IDLE_TIMEOUT;

	/* The transport parameters advertise CONFIG_QUIC_MAX_IDLE_TIMEOUT, so
	 * the negotiation has to start from the same value.
	 */
	quic_endpoint_init_idle_timeout(ep);
	zexpect_equal(ep->idle.local_max_idle_timeout_ms, advertised_ms,
		      "Own idle timeout %" PRIu64 " ms, advertised %" PRIu64 " ms",
		      ep->idle.local_max_idle_timeout_ms, advertised_ms);
	zexpect_equal(ep->idle.idle_timeout_disabled, advertised_ms == 0U,
		      "Idle timeout disabled %d with %" PRIu64 " ms advertised",
		      ep->idle.idle_timeout_disabled, advertised_ms);
}

ZTEST(net_socket_quic, test_582_client_connection_idle_timeout)
{
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(54441),
		.sin_addr = { { { 192, 0, 2, 2 } } },
	};
	struct quic_endpoint *ep;
	int64_t start;
	int sock;
	int ret;

	/* A device with client connections only: no server connection has
	 * started the idle timeout check
	 */
	quic_test_stop_idle_timeout_checker();

	sock = quic_connection_open((struct net_sockaddr *)&remote,
				    (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(sock >= 0, "Failed to open QUIC connection (%d)", sock);

	/* Hold the endpoint as the receive path would, so that it can be
	 * looked at after the timeout drops the list reference
	 */
	ep = quic_test_sock_endpoint(sock);
	atomic_inc(&ep->refcount);

	/* The handshake is done and its last packet came from the peer,
	 * which then goes silent. Leave out the PTO floor to keep the
	 * negotiated 100 ms as the idle timeout.
	 */
	ep->handshake.completed = true;
	ep->idle.local_max_idle_timeout_ms = 100;
	ep->peer_params.max_idle_timeout = 200;
	ep->idle.pto_floor_ms = 0;

	/* The check skips an idle period that starts at uptime 0 */
	k_msleep(10);
	quic_endpoint_restart_idle_timer(ep);
	start = k_uptime_get();
	quic_endpoint_negotiate_idle_timeout(ep);

	k_msleep(50);
	zexpect_false(ep->list_ref_dropped, "Closed before the idle timeout");

	/* RFC 9000 ch. 10.1: closed once idle for longer than the minimum of
	 * the advertised values
	 */
	while (!ep->list_ref_dropped && k_uptime_get() - start < 1000) {
		k_msleep(10);
	}

	zexpect_true(ep->list_ref_dropped,
		     "Client connection still open %" PRId64 " ms into a 100 ms idle timeout",
		     k_uptime_get() - start);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);

	/* Let the receive path go */
	quic_test_endpoint_unref(ep);
}

ZTEST(net_socket_quic, test_586_client_without_streams_has_no_handshake_timeout)
{
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(54441),
		.sin_addr = { { { 192, 0, 2, 2 } } },
	};
	struct quic_endpoint *ep;
	int sock;
	int ret;

	sock = quic_connection_open((struct net_sockaddr *)&remote,
				    (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(sock >= 0, "Failed to open QUIC connection (%d)", sock);

	/* Hold the endpoint as the receive path would, so that it can be
	 * looked at if the check drops the list reference
	 */
	ep = quic_test_sock_endpoint(sock);
	atomic_inc(&ep->refcount);

	/* No stream has been opened, so the client has not started its
	 * handshake. Let more than a short handshake timeout pass with the
	 * check running.
	 */
	ep->handshake.timeout_ms = 50;
	quic_test_check_idle_timeouts();
	k_msleep(100);
	quic_test_check_idle_timeouts();

	zexpect_false(ep->list_ref_dropped,
		      "Handshake timeout for a client that has not started its handshake");

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);

	/* Let the receive path go */
	quic_test_endpoint_unref(ep);
}

static int client_handshake_open_ret;

static void client_handshake_open_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	client_handshake_open_ret = quic_stream_open(POINTER_TO_INT(p1), QUIC_STREAM_CLIENT,
						     QUIC_STREAM_BIDIRECTIONAL, 0);
}

ZTEST(net_socket_quic, test_585_client_handshake_starts_the_timeout_check)
{
	static K_THREAD_STACK_DEFINE(open_thread_stack, 16384);
	static struct k_thread open_thread_data;
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(54441),
		.sin_addr = { { { 192, 0, 2, 2 } } },
	};
	struct quic_endpoint *ep;
	bool pending = false;
	k_tid_t tid;
	int sock;
	int ret;

	/* A device with client connections only: no server connection has
	 * started the idle timeout check
	 */
	quic_test_stop_idle_timeout_checker();
	zassert_false(quic_test_idle_timeout_checker_is_pending(),
		      "Idle timeout check still scheduled");

	sock = quic_connection_open((struct net_sockaddr *)&remote,
				    (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(sock >= 0, "Failed to open QUIC connection (%d)", sock);
	ep = quic_test_sock_endpoint(sock);

	/* The first stream open sends the first Initial and waits for the
	 * handshake. Nothing listens at the remote address, so the peer
	 * never answers.
	 */
	client_handshake_open_ret = 0;
	tid = k_thread_create(&open_thread_data, open_thread_stack,
			      K_THREAD_STACK_SIZEOF(open_thread_stack),
			      client_handshake_open_thread, INT_TO_POINTER(sock), NULL, NULL,
			      K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	/* The handshake timeout counts from the first Initial, so the check
	 * that enforces it has to run from then on
	 */
	for (int i = 0; i < 100 && !pending; i++) {
		k_msleep(10);
		pending = quic_test_idle_timeout_checker_is_pending();
	}

	zexpect_true(pending, "No timeout check for the handshake of a client connection");

	/* Fail the handshake to let the stream open return */
	k_sem_give(&ep->handshake.sem);
	ret = k_thread_join(tid, K_MSEC(5000));
	zassert_ok(ret, "Stream open did not return (%d)", ret);
	zexpect_equal(client_handshake_open_ret, -ECONNREFUSED,
		      "Stream open returned %d", client_handshake_open_ret);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* A client handshake may take CONFIG_QUIC_CONNECT_TIMEOUT. When the value is
 * short enough to wait for, check that a handshake with a silent peer ends
 * after that time, both in quic_stream_open() and in the timeout check.
 */
ZTEST(net_socket_quic, test_598_client_handshake_timeout_is_the_configured_one)
{
	static K_THREAD_STACK_DEFINE(open_thread_stack, 16384);
	static struct k_thread open_thread_data;
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(54441),
		.sin_addr = { { { 192, 0, 2, 2 } } },
	};
	const bool wait_it_out = CONFIG_QUIC_CONNECT_TIMEOUT <= 5000;
	struct quic_endpoint *ep;
	int64_t start;
	int64_t elapsed;
	k_tid_t tid;
	int sock;
	int ret;

	sock = quic_connection_open((struct net_sockaddr *)&remote,
				    (struct net_sockaddr *)&local_addr_ipv4);
	zassert_true(sock >= 0, "Failed to open QUIC connection (%d)", sock);

	/* Hold the endpoint as the receive path would, so that it can be
	 * looked at after the timeout drops the list reference
	 */
	ep = quic_test_sock_endpoint(sock);
	atomic_inc(&ep->refcount);

	/* Nothing listens at the remote address, so the peer never answers */
	client_handshake_open_ret = 0;
	start = k_uptime_get();
	tid = k_thread_create(&open_thread_data, open_thread_stack,
			      K_THREAD_STACK_SIZEOF(open_thread_stack),
			      client_handshake_open_thread, INT_TO_POINTER(sock), NULL, NULL,
			      K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	for (int i = 0; i < 100 && !ep->handshake.started; i++) {
		k_msleep(10);
	}

	zassert_true(ep->handshake.started, "The client handshake did not start");
	zexpect_equal(ep->handshake.timeout_ms, CONFIG_QUIC_CONNECT_TIMEOUT,
		      "Handshake timeout %" PRIu64 " ms, configured %d ms",
		      (uint64_t)ep->handshake.timeout_ms, CONFIG_QUIC_CONNECT_TIMEOUT);

	if (!wait_it_out) {
		/* Fail the handshake to let the stream open return */
		k_sem_give(&ep->handshake.sem);
	}

	ret = k_thread_join(tid, K_MSEC(CONFIG_QUIC_CONNECT_TIMEOUT + 2000));
	zassert_ok(ret, "Stream open did not return (%d)", ret);
	elapsed = k_uptime_get() - start;

	if (wait_it_out) {
		zexpect_true(client_handshake_open_ret == -ETIMEDOUT ||
			     client_handshake_open_ret == -ECONNREFUSED,
			     "Stream open returned %d", client_handshake_open_ret);
		zexpect_true(elapsed >= CONFIG_QUIC_CONNECT_TIMEOUT &&
			     elapsed < CONFIG_QUIC_CONNECT_TIMEOUT + 1000,
			     "Stream open returned after %" PRId64 " ms, configured %d ms",
			     elapsed, CONFIG_QUIC_CONNECT_TIMEOUT);

		/* The timeout check closes the connection at the same time */
		for (int i = 0; i < 100 && !ep->list_ref_dropped; i++) {
			k_msleep(10);
		}

		zexpect_true(ep->list_ref_dropped,
			     "Client connection still open %" PRId64 " ms into its handshake",
			     k_uptime_get() - start);
	}

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);

	/* Let the receive path go */
	quic_test_endpoint_unref(ep);
}

ZTEST(net_socket_quic, test_488_token_replay_entry_survives_the_expiry_second)
{
	uint8_t nonce[8] = {
		0x51, 0x3a, 0x7b, 0x00, 0x21, 0x9c, 0xde, 0x5f,
	};

	/* A token is still accepted during the second it expires, so its
	 * replay entry must survive that second too. Retry with a fresh nonce
	 * if the clock ticks over between the two claims, as that expires the
	 * entry legitimately.
	 */
	for (int attempt = 0; attempt < 10; attempt++) {
		uint64_t now;
		bool replayed;

		nonce[0] = (uint8_t)attempt;
		now = quic_token_now_sec();

		zassert_true(quic_token_claim_nonce(nonce, now),
			     "First use of a live token must be accepted");
		replayed = !quic_token_claim_nonce(nonce, now);

		if (quic_token_now_sec() == now) {
			zassert_true(replayed,
				     "A token replayed in its expiry second must be rejected");
			return;
		}
	}

	zassert_unreachable("Clock ticked between the claims on every attempt");
}

ZTEST(net_socket_quic, test_489_cid_retirement_is_deferred_when_the_budget_runs_out)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t payload[2 * CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD + 28];
	uint8_t ping = QUIC_FRAME_TYPE_PING;
	bool ack_only = false;
	size_t pos = 0;
	int ret;

	/* Use the whole reply budget up with DATA_BLOCKED frames first. */
	for (int i = 0; i < CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD; i++) {
		payload[pos++] = QUIC_FRAME_TYPE_DATA_BLOCKED;
		payload[pos++] = 0x00;
	}
	ep->rx_fc.max_data = 1000;

	/* Then a NEW_CONNECTION_ID in the same payload retires the CID the
	 * pool currently holds.
	 */
	ep->peer_cid_pool[0].active = true;
	ep->peer_cid_pool[0].seq_num = 0;
	ep->peer_cid_pool[0].cid_len = 8;

	payload[pos++] = QUIC_FRAME_TYPE_NEW_CONNECTION_ID;
	payload[pos++] = 0x01; /* Sequence number 1 */
	payload[pos++] = 0x01; /* Retire prior to 1 */
	payload[pos++] = 0x08; /* CID length */
	for (int i = 0; i < 8; i++) {
		payload[pos++] = (uint8_t)i; /* CID */
	}
	for (int i = 0; i < 16; i++) {
		payload[pos++] = 0xa5; /* Stateless reset token */
	}

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, pos, pos, &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	zassert_true(ep->peer_cid_pool[0].active, "New CID was not stored");
	zassert_equal(ep->peer_cid_pool[0].seq_num, 1,
		      "Pool slot should hold the new CID");
	zassert_equal(ep->retire_backlog.count, 1,
		      "An unsent retirement must be deferred, not dropped");
	zassert_equal(ep->retire_backlog.seq[0], 0,
		      "Wrong sequence number deferred");

	/* The next payload flushes the backlog with its own budget. The send
	 * fails on this unconnected test endpoint, so the retirement must
	 * stay queued for a later attempt rather than be dropped.
	 */
	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 &ping, 1, 1, &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->retire_backlog.count, 1,
		      "A failed send must keep the retirement queued");
}

ZTEST(net_socket_quic, test_487_address_token_cannot_be_replayed)
{
	static const uint8_t orig_dcid[] = {
		0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
	};
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4446),
	};
	struct quic_token_validation validation;
	uint8_t token[CONFIG_QUIC_TOKEN_MAX_LEN];
	uint8_t second[CONFIG_QUIC_TOKEN_MAX_LEN];
	size_t token_len, second_len;
	int ret;

	ret = net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &addr.sin_addr);
	zassert_equal(ret, 0, "Failed to parse token address (%d)", ret);

	ret = quic_build_address_token(QUIC_TOKEN_NEW,
				       (struct net_sockaddr *)&addr,
				       orig_dcid, sizeof(orig_dcid),
				       token, sizeof(token), &token_len);
	zassert_ok(ret, "Failed to build NEW_TOKEN (%d)", ret);

	ret = quic_validate_address_token((struct net_sockaddr *)&addr,
					  token, token_len, &validation);
	zassert_ok(ret, "First use of the token must be accepted (%d)", ret);

	/* Tokens travel in the clear, so an observer can copy one and send it
	 * again from a spoofed address. The second use must be refused.
	 */
	ret = quic_validate_address_token((struct net_sockaddr *)&addr,
					  token, token_len, &validation);
	zassert_equal(ret, -EALREADY, "Replayed token must be refused (%d)", ret);

	/* A freshly issued token for the same address still works, so the
	 * check is on the token and not on the address.
	 */
	ret = quic_build_address_token(QUIC_TOKEN_NEW,
				       (struct net_sockaddr *)&addr,
				       orig_dcid, sizeof(orig_dcid),
				       second, sizeof(second), &second_len);
	zassert_ok(ret, "Failed to build second NEW_TOKEN (%d)", ret);

	ret = quic_validate_address_token((struct net_sockaddr *)&addr,
					  second, second_len, &validation);
	zassert_ok(ret, "A newly issued token must still be accepted (%d)", ret);
}

ZTEST(net_socket_quic, test_490_new_token_cache_round_trip)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4545),
	};
	uint8_t token[] = { 0x01, 0x23, 0x45, 0x67, 0x89 };
	uint8_t out[sizeof(token)] = { 0 };
	size_t len;
	int ret;

	ret = net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &addr.sin_addr);
	zassert_equal(ret, 0, "Failed to parse token cache address (%d)", ret);

	quic_token_cache_store((struct net_sockaddr *)&addr, token, sizeof(token));

	len = quic_token_cache_take((struct net_sockaddr *)&addr, out, sizeof(out));
	zassert_equal(len, sizeof(token), "Unexpected cached token length %zu", len);
	zassert_mem_equal(out, token, sizeof(token), "Cached token mismatch");

	len = quic_token_cache_take((struct net_sockaddr *)&addr, out, sizeof(out));
	zassert_equal(len, 0U, "Token cache entry must be consumed after reuse");
}

ZTEST(net_socket_quic, test_495_new_token_cache_replaces_oldest_entry)
{
	struct net_sockaddr_in addrs[CONFIG_QUIC_TOKEN_CACHE_SIZE + 1];
	uint8_t tokens[CONFIG_QUIC_TOKEN_CACHE_SIZE + 1][3];
	uint8_t out[3] = { 0 };
	size_t len;
	int ret;

	if (CONFIG_QUIC_TOKEN_CACHE_SIZE == 0U) {
		ztest_test_skip();
	}

	for (size_t i = 0; i < ARRAY_SIZE(addrs); i++) {
		addrs[i].sin_family = NET_AF_INET;
		addrs[i].sin_port = net_htons(4500 + i);

		ret = net_addr_pton(NET_AF_INET, REMOTE_ADDR_IPV4, &addrs[i].sin_addr);
		zassert_equal(ret, 0, "Failed to parse token cache address (%d)", ret);

		tokens[i][0] = (uint8_t)i;
		tokens[i][1] = (uint8_t)(i + 1U);
		tokens[i][2] = (uint8_t)(i + 2U);
	}

	for (size_t i = 0; i < CONFIG_QUIC_TOKEN_CACHE_SIZE; i++) {
		quic_token_cache_store((struct net_sockaddr *)&addrs[i],
				       tokens[i], sizeof(tokens[i]));
	}

	quic_token_cache_store((struct net_sockaddr *)&addrs[CONFIG_QUIC_TOKEN_CACHE_SIZE],
			       tokens[CONFIG_QUIC_TOKEN_CACHE_SIZE],
			       sizeof(tokens[CONFIG_QUIC_TOKEN_CACHE_SIZE]));

	len = quic_token_cache_take((struct net_sockaddr *)&addrs[0], out, sizeof(out));
	zassert_equal(len, 0U, "Oldest token cache entry must be replaced when cache is full");

	for (size_t i = 1; i < CONFIG_QUIC_TOKEN_CACHE_SIZE; i++) {
		memset(out, 0, sizeof(out));
		len = quic_token_cache_take((struct net_sockaddr *)&addrs[i], out, sizeof(out));
		zassert_equal(len, sizeof(tokens[i]), "Unexpected cached token length %zu", len);
		zassert_mem_equal(out, tokens[i], sizeof(tokens[i]),
				  "Cached token mismatch for peer %zu", i);
	}

	memset(out, 0, sizeof(out));
	len = quic_token_cache_take((struct net_sockaddr *)&addrs[CONFIG_QUIC_TOKEN_CACHE_SIZE],
				    out, sizeof(out));
	zassert_equal(len, sizeof(tokens[CONFIG_QUIC_TOKEN_CACHE_SIZE]),
		      "Replacement token was not stored for new peer");
	zassert_mem_equal(out, tokens[CONFIG_QUIC_TOKEN_CACHE_SIZE],
			  sizeof(tokens[CONFIG_QUIC_TOKEN_CACHE_SIZE]),
			  "Replacement token mismatch for new peer");
}

static int quic_test_count_history_pn(struct quic_endpoint *ep, uint64_t pkt_num)
{
	int count = 0;

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[2][i];

		if (info->in_flight && info->pkt_num == pkt_num) {
			count++;
		}
	}

	return count;
}

/* Test 496: the sent-packet history must not silently evict in-flight
 * stream data entries. Losing one drops the annotation that releases the
 * stream TX buffer when the packet is acknowledged, wedging the stream
 * forever. Stream sends are gated on free slots beyond a reserve, recording
 * prefers free slots, and a forced overwrite picks a victim that carries no
 * stream annotation.
 */
ZTEST(net_socket_quic, test_496_sent_packet_history_keeps_stream_entries)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const enum quic_secret_level level = QUIC_SECRET_LEVEL_APPLICATION;
	const uint64_t control_pn = 3;
	uint64_t pn;

	quic_recovery_init(ep);

	zassert_true(quic_recovery_tx_slot_available(ep, level),
		     "Empty history must have room for stream data");

	/* Fill the whole history with in-flight ack-eliciting packets */
	for (pn = 0; pn < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; pn++) {
		quic_recovery_on_packet_sent(ep, level, pn, 100, true, false, 0);
	}

	zassert_false(quic_recovery_tx_slot_available(ep, level),
		      "Full history must refuse more stream data");

	/* Annotate everything as stream data except one control packet */
	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[2][i];

		if (info->pkt_num != control_pn) {
			info->has_stream_frame = true;
			info->stream_id = 0;
			info->stream_offset = info->pkt_num * 100;
			info->stream_data_len = 100;
		}
	}

	/* A control packet that cannot back off is recorded into the full
	 * history: the victim must be the entry without a stream annotation.
	 */
	pn = CONFIG_QUIC_SENT_PKT_HISTORY_SIZE;
	quic_recovery_on_packet_sent(ep, level, pn, 50, true, false, 0);

	zassert_equal(quic_test_count_history_pn(ep, control_pn), 0,
		      "The non-stream entry must be the eviction victim");
	zassert_equal(quic_test_count_history_pn(ep, pn), 1,
		      "The new packet must be recorded");

	for (uint64_t old = 0; old < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; old++) {
		if (old == control_pn) {
			continue;
		}

		zassert_equal(quic_test_count_history_pn(ep, old), 1,
			      "Stream entry pn=%" PRIu64 " was evicted", old);
	}

	/* Freeing slots up to the reserve is not enough for stream data */
	for (int i = 0, freed = 0;
	     i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE && freed < QUIC_SENT_PKT_HISTORY_RESERVE;
	     i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[2][i];

		if (info->in_flight) {
			info->in_flight = false;
			freed++;
		}
	}

	zassert_false(quic_recovery_tx_slot_available(ep, level),
		      "The reserve slots must not be used for stream data");

	/* One more free slot opens the gate again */
	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[2][i];

		if (info->in_flight) {
			info->in_flight = false;
			break;
		}
	}

	zassert_true(quic_recovery_tx_slot_available(ep, level),
		     "A slot beyond the reserve must open the gate");

	/* Recording reuses a free slot instead of evicting in-flight state */
	pn++;
	quic_recovery_on_packet_sent(ep, level, pn, 50, true, false, 0);

	for (uint64_t old = QUIC_SENT_PKT_HISTORY_RESERVE + 1;
	     old < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; old++) {
		if (old == control_pn) {
			continue;
		}

		zassert_equal(quic_test_count_history_pn(ep, old), 1,
			      "Stream entry pn=%" PRIu64 " lost to slot reuse", old);
	}
}

/* Test 497: a lost stream entry awaiting retransmit must not be treated as a
 * free slot. Between loss detection marking it (in_flight cleared,
 * retransmit_pending set) and the retransmit queue draining it, the slot is
 * the only record of the data to re-send. Counting it free or recording over
 * it drops the retransmission and wedges the stream -- the same failure the
 * in-flight protection exists to prevent, reached via a narrower window.
 */
ZTEST(net_socket_quic, test_497_sent_packet_history_keeps_pending_retransmit)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const enum quic_secret_level level = QUIC_SECRET_LEVEL_APPLICATION;
	const uint64_t lost_pn = 0;
	struct quic_sent_pkt_info *pending = NULL;
	int freed = 0;
	uint64_t pn;

	quic_recovery_init(ep);

	/* Fill the whole history with in-flight ack-eliciting packets */
	for (pn = 0; pn < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; pn++) {
		quic_recovery_on_packet_sent(ep, level, pn, 100, true, false, 0);
	}

	/* Mark pn=lost_pn as a stream entry that loss detection has declared
	 * lost and queued for retransmission but not yet drained: out of
	 * flight, retransmit_pending, still carrying its stream annotation.
	 */
	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[2][i];

		if (info->pkt_num == lost_pn) {
			info->has_stream_frame = true;
			info->stream_id = 0;
			info->stream_offset = 0;
			info->stream_data_len = 100;
			info->in_flight = false;
			info->retransmit_pending = true;
			pending = info;
			break;
		}
	}

	zassert_not_null(pending, "Pending retransmit slot not found");

	/* Free exactly the reserve worth of additional slots. The gate must
	 * still be closed: the reserve is for control packets, and the pending
	 * slot is occupied by an unretransmitted stream frame, not free.
	 */
	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE &&
			 freed < QUIC_SENT_PKT_HISTORY_RESERVE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[2][i];

		if (info->in_flight) {
			info->in_flight = false;
			freed++;
		}
	}

	zassert_false(quic_recovery_tx_slot_available(ep, level),
		      "A pending-retransmit slot must not count as a free slot");

	/* Point the ring index at the pending slot and record a control
	 * packet that cannot back off. Recording must skip the pending slot
	 * and reuse one of the free reserve slots instead of dropping the
	 * queued retransmission.
	 */
	ep->recovery.sent_pkts_idx[2] =
		(uint16_t)(pending - &ep->recovery.sent_pkts[2][0]);

	pn = CONFIG_QUIC_SENT_PKT_HISTORY_SIZE;
	quic_recovery_on_packet_sent(ep, level, pn, 50, true, false, 0);

	zassert_true(pending->retransmit_pending,
		     "Pending retransmit slot was reused and its data dropped");
	zassert_equal(pending->pkt_num, lost_pn,
		      "Pending retransmit slot was overwritten");
	zassert_equal(quic_test_count_history_pn(ep, pn), 1,
		      "The new packet must be recorded in a free slot");
}

ZTEST(net_socket_quic, test_500_transport_params_validate_retry_ids)
{
	static const uint8_t original_dcid[] = {
		0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
	};
	static const uint8_t initial_scid[] = {
		0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
	};
	static const uint8_t retry_scid[] = {
		0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38,
	};
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	size_t pos = 0;
	int ret;

	ep->is_server = false;
	ep->crypto.tls.is_initialized = true;
	ep->token.client_initial_dcid_len = sizeof(original_dcid);
	memcpy(ep->token.client_initial_dcid, original_dcid, sizeof(original_dcid));
	ep->peer_cid_len = sizeof(initial_scid);
	memcpy(ep->peer_cid, initial_scid, sizeof(initial_scid));
	ep->token.retry_seen = true;
	ep->token.retry_source_cid_len = sizeof(retry_scid);
	memcpy(ep->token.retry_source_cid, retry_scid, sizeof(retry_scid));

	pos += append_cid_transport_param(&ep->crypto.tls.peer_tp[pos],
					  sizeof(ep->crypto.tls.peer_tp) - pos,
					  QUIC_ORIGINAL_DESTINATION_CONNECTION_ID,
					  original_dcid, sizeof(original_dcid));
	pos += append_cid_transport_param(&ep->crypto.tls.peer_tp[pos],
					  sizeof(ep->crypto.tls.peer_tp) - pos,
					  QUIC_INITIAL_SOURCE_CONNECTION_ID,
					  initial_scid, sizeof(initial_scid));
	pos += append_cid_transport_param(&ep->crypto.tls.peer_tp[pos],
					  sizeof(ep->crypto.tls.peer_tp) - pos,
					  QUIC_RETRY_SOURCE_CONNECTION_ID,
					  retry_scid, sizeof(retry_scid));
	ep->crypto.tls.peer_tp_len = pos;

	ret = parse_peer_transport_params(ep);
	zassert_ok(ret, "Expected matching retry transport parameters (%d)", ret);

	ep->peer_params.parsed = false;
	ep->crypto.tls.peer_tp[pos - 1] ^= 0x01;

	ret = parse_peer_transport_params(ep);
	zassert_equal(ret, -EINVAL,
		      "Mismatching retry transport parameters must fail (%d)", ret);
}

ZTEST(net_socket_quic, test_505_client_retry_rejects_duplicate_without_mutation)
{
	static const uint8_t initial_scid[] = {
		0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
	};
	static const uint8_t retry_scid[] = {
		0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38,
	};
	static const uint8_t initial_token[] = { 0xa1, 0xa2 };
	static const uint8_t new_retry_token[] = { 0xb1, 0xb2, 0xb3 };
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_long_header_info info;
	uint8_t packet[QUIC_AEAD_TAG_LEN];
	int ret;

	ep->is_server = false;
	ep->crypto.tls.state = QUIC_TLS_STATE_WAIT_SERVER_HELLO;
	ep->crypto.tls.client_hello_prepared = true;
	ep->crypto.initial.initialized = true;
	ep->token.retry_seen = true;
	ep->token.initial_type = QUIC_TOKEN_NEW;
	ep->token.initial_len = sizeof(initial_token);
	memcpy(ep->token.initial, initial_token, sizeof(initial_token));
	ep->peer_cid_len = sizeof(initial_scid);
	memcpy(ep->peer_cid, initial_scid, sizeof(initial_scid));

	build_test_retry_info(&info, packet, retry_scid, sizeof(retry_scid),
			      new_retry_token, sizeof(new_retry_token));

	ret = quic_client_handle_retry(ep, &info);
	zassert_equal(ret, -EPROTO,
		      "Duplicate Retry must be rejected before mutation (%d)", ret);
	zassert_true(ep->crypto.initial.initialized,
		     "Duplicate Retry must not discard Initial crypto");
	zassert_true(ep->token.retry_seen,
		     "Duplicate Retry must preserve existing retry_seen state");
	zassert_equal(ep->token.initial_len, sizeof(initial_token),
		      "Duplicate Retry must preserve existing token length");
	zassert_mem_equal(ep->token.initial, initial_token, sizeof(initial_token),
			  "Duplicate Retry must preserve existing token bytes");
	zassert_equal(ep->peer_cid_len, sizeof(initial_scid),
		      "Duplicate Retry must preserve peer CID length");
	zassert_mem_equal(ep->peer_cid, initial_scid, sizeof(initial_scid),
			  "Duplicate Retry must preserve peer CID");
}

ZTEST(net_socket_quic, test_510_client_retry_rejects_late_retry_without_mutation)
{
	static const uint8_t initial_scid[] = {
		0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
	};
	static const uint8_t new_retry_scid[] = {
		0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
	};
	static const uint8_t initial_token[] = { 0xc1, 0xc2 };
	static const uint8_t new_retry_token[] = { 0xd1, 0xd2, 0xd3 };
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	struct quic_long_header_info info;
	uint8_t packet[QUIC_AEAD_TAG_LEN];
	int ret;

	ep->is_server = false;
	ep->crypto.tls.state = QUIC_TLS_STATE_CONNECTED;
	ep->crypto.tls.client_hello_prepared = true;
	ep->crypto.initial.initialized = true;
	ep->token.initial_type = QUIC_TOKEN_NEW;
	ep->token.initial_len = sizeof(initial_token);
	memcpy(ep->token.initial, initial_token, sizeof(initial_token));
	ep->peer_cid_len = sizeof(initial_scid);
	memcpy(ep->peer_cid, initial_scid, sizeof(initial_scid));

	build_test_retry_info(&info, packet, new_retry_scid, sizeof(new_retry_scid),
			      new_retry_token, sizeof(new_retry_token));

	ret = quic_client_handle_retry(ep, &info);
	zassert_equal(ret, -EPROTO,
		      "Late Retry must be rejected before mutation (%d)", ret);
	zassert_true(ep->crypto.initial.initialized,
		     "Late Retry must not discard Initial crypto");
	zassert_false(ep->token.retry_seen,
		      "Late Retry must not mark retry_seen");
	zassert_equal(ep->token.initial_len, sizeof(initial_token),
		      "Late Retry must preserve existing token length");
	zassert_mem_equal(ep->token.initial, initial_token, sizeof(initial_token),
			  "Late Retry must preserve existing token bytes");
	zassert_equal(ep->peer_cid_len, sizeof(initial_scid),
		      "Late Retry must preserve peer CID length");
	zassert_mem_equal(ep->peer_cid, initial_scid, sizeof(initial_scid),
			  "Late Retry must preserve peer CID");
}

#define RECV_HANDLER_STACK_SIZE 4096

static void recv_handler_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	quic_test_receive_data(POINTER_TO_INT(p1), p2);
}

ZTEST(net_socket_quic, test_550_service_handler_does_not_block_without_data)
{
	static K_THREAD_STACK_DEFINE(recv_handler_stack, RECV_HANDLER_STACK_SIZE);
	static struct k_thread recv_handler_data;
	struct net_sockaddr_in local = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(54395),
		.sin_addr = { { { 127, 0, 0, 1 } } },
	};
	struct quic_endpoint *ep;
	int sock;
	int ret;

	ep = quic_test_endpoint_alloc();
	zassert_not_null(ep, "Cannot allocate an endpoint");
	ep->is_server = false;
	ep->handshake.completed = true;
	ep->remote_addr.ss_family = NET_AF_INET;

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create a socket (%d)", errno);

	/* The endpoint owns the socket and closes it when it is released */
	ep->sock = sock;

	ret = zsock_bind(sock, (struct net_sockaddr *)&local, sizeof(local));
	zassert_equal(ret, 0, "Cannot bind the socket (%d)", -errno);

	/* The socket service can call the handler for a socket that has
	 * nothing to read, when a poll result of a closed socket is delivered
	 * for a new socket with the same descriptor. The handler must return,
	 * as the service thread serves all the other sockets too.
	 */
	k_thread_create(&recv_handler_data, recv_handler_stack,
			K_THREAD_STACK_SIZEOF(recv_handler_stack),
			recv_handler_thread, INT_TO_POINTER(sock), ep, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	ret = k_thread_join(&recv_handler_data, K_MSEC(1000));
	zexpect_equal(ret, 0, "The handler blocked on a socket with nothing to read");

	if (ret != 0) {
		/* Let the blocked handler go before the socket is closed */
		static const uint8_t byte;
		int tx_sock;

		tx_sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
		zassert_true(tx_sock >= 0, "Cannot create a socket (%d)", errno);

		ret = zsock_sendto(tx_sock, &byte, sizeof(byte), 0,
				   (struct net_sockaddr *)&local, sizeof(local));
		zexpect_equal(ret, sizeof(byte), "Cannot send to the socket (%d)", -errno);

		ret = k_thread_join(&recv_handler_data, K_MSEC(1000));
		zassert_equal(ret, 0, "The handler did not return after data arrived");

		ret = zsock_close(tx_sock);
		zexpect_equal(ret, 0, "Cannot close socket %d (%d)", tx_sock, -errno);
	}

	zexpect_equal(atomic_get(&ep->refcount), 1, "The handler did not drop its reference");

	quic_test_endpoint_unref(ep);
}

/* Open the connection socket of a client, to get a connection context to
 * hang test endpoints on. No handshake runs on it.
 */
static struct quic_context *open_test_client(int *sock, const char *local, const char *remote)
{
	struct net_sockaddr_storage local_addr;
	struct net_sockaddr_storage remote_addr;
	struct quic_context *ctx;
	bool ok;

	ok = net_ipaddr_parse(local, strlen(local), (struct net_sockaddr *)&local_addr);
	zassert_true(ok, "Failed to parse address %s", local);
	ok = net_ipaddr_parse(remote, strlen(remote), (struct net_sockaddr *)&remote_addr);
	zassert_true(ok, "Failed to parse address %s", remote);

	prepare_quic_socket(sock, (const struct net_sockaddr *)&remote_addr,
			    (const struct net_sockaddr *)&local_addr);

	ctx = quic_get_context(*sock);
	zassert_not_null(ctx, "Could not get QUIC context");

	return ctx;
}

/* Hand a payload with one CONNECTION_CLOSE frame to the frame parser, with
 * the endpoint attached to the context.
 */
static int connection_close_from_peer(struct quic_endpoint *ep, struct quic_context *ctx,
				      const uint8_t *payload, size_t len)
{
	bool ack_only = false;
	int ret;

	/* The parser drops a reference when it gives up on the connection */
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);
	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, len, len, &ack_only);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	return ret;
}

ZTEST(net_socket_quic, test_553_peer_connection_close_is_kept)
{
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const uint8_t app_close[] = {
		QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
		0x41, 0x00, /* Error code 0x100 */
		0,          /* Reason phrase length */
	};
	const uint8_t transport_close[] = {
		QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT,
		0x0a,       /* Error code PROTOCOL_VIOLATION */
		0x08,       /* Frame type STREAM */
		3, 'b', 'a', 'd',
	};
	struct quic_peer_close close;
	struct quic_context *ctx;
	net_socklen_t optlen;
	int sock;
	int ret;

	ctx = open_test_client(&sock, "127.0.0.1:19958", "127.0.0.1:54358");

	/* Nothing to read before the peer closes */
	optlen = sizeof(close);
	ret = zsock_getsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_PEER_CLOSE, &close, &optlen);
	zassert_equal(ret, -1, "Peer close read before any close (%d)", ret);
	zassert_equal(errno, ENOTCONN, "Expected ENOTCONN before any close (%d)", errno);

	ret = connection_close_from_peer(ep, ctx, app_close, sizeof(app_close));
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	optlen = sizeof(close);
	ret = zsock_getsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_PEER_CLOSE, &close, &optlen);
	zassert_ok(ret, "Failed to read the peer close (%d)", -errno);
	zassert_equal(optlen, sizeof(close), "Unexpected option length %u", optlen);
	zassert_true(close.application, "Expected an application close");
	zassert_equal(close.error_code, 0x100, "Error code 0x%" PRIx64, close.error_code);
	zassert_equal(close.frame_type, 0, "Frame type 0x%" PRIx64, close.frame_type);

	/* The connection is draining after the first close, a later one
	 * does not replace it.
	 */
	ep = reset_test_ep(&test_ep_a);
	ret = connection_close_from_peer(ep, ctx, transport_close, sizeof(transport_close));
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	optlen = sizeof(close);
	ret = zsock_getsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_PEER_CLOSE, &close, &optlen);
	zassert_ok(ret, "Failed to read the peer close (%d)", -errno);
	zassert_true(close.application, "The first close was replaced");
	zassert_equal(close.error_code, 0x100, "Error code 0x%" PRIx64, close.error_code);

	/* A buffer too small for the answer is refused */
	optlen = sizeof(close) - 1;
	ret = zsock_getsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_PEER_CLOSE, &close, &optlen);
	zassert_equal(ret, -1, "Peer close read into a short buffer (%d)", ret);
	zassert_equal(errno, ENOBUFS, "Expected ENOBUFS for a short buffer (%d)", errno);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);

	/* A transport close carries the type of the frame that caused it */
	ctx = open_test_client(&sock, "127.0.0.1:19957", "127.0.0.1:54358");

	ep = reset_test_ep(&test_ep_a);
	ret = connection_close_from_peer(ep, ctx, transport_close, sizeof(transport_close));
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	optlen = sizeof(close);
	ret = zsock_getsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_PEER_CLOSE, &close, &optlen);
	zassert_ok(ret, "Failed to read the peer close (%d)", -errno);
	zassert_false(close.application, "Expected a transport close");
	zassert_equal(close.error_code, 0x0a, "Error code 0x%" PRIx64, close.error_code);
	zassert_equal(close.frame_type, 0x08, "Frame type 0x%" PRIx64, close.frame_type);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);

	/* A connection that closes before it is accepted is still on the
	 * listening context, which does not report its close.
	 */
	ctx = open_test_listener(&sock, "127.0.0.1:54358");

	ep = reset_test_ep(&test_ep_a);
	ret = connection_close_from_peer(ep, ctx, app_close, sizeof(app_close));
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);

	optlen = sizeof(close);
	ret = zsock_getsockopt(sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_PEER_CLOSE, &close, &optlen);
	zassert_equal(ret, -1, "Listening socket reports the close of a connection (%d)", ret);
	zassert_equal(errno, ENOTCONN, "Expected ENOTCONN on a listening socket (%d)", errno);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* Wait for one of the events on a socket */
static void wait_for_revents(int fd, short events, const char *what)
{
	struct zsock_pollfd pfd = {
		.fd = fd,
		.events = events,
	};
	int ret;

	ret = zsock_poll(&pfd, 1, POLL_TIMEOUT_MS);
	zassert_true(ret > 0, "Timed out waiting for %s (%d)", what, ret < 0 ? -errno : ret);
}

/* A server and a client connected over loopback, with one stream of the
 * client accepted by the server.
 */
struct reset_test_peers {
	int server_sock;
	int server_conn;
	int server_stream;
	int client_sock;
	int client_stream;
};

/* As reset_test_connect(), with the client connection bound to a network
 * interface before its first stream is opened.
 */
static void reset_test_connect_bound(struct reset_test_peers *peers, const char *server,
				     const char *client, const char *ifname)
{
	static const char * const alpn_list[] = {
		"test-quic",
		NULL
	};
	sec_tag_t server_sec_tags[] = {
		SERVER_CERTIFICATE_TAG,
	};
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	bool ok;
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0);
	zassert_ok(ret, "Failed to set loopback packet drop ratio (%d)", ret);

	ok = net_ipaddr_parse(server, strlen(server), (struct net_sockaddr *)&server_addr);
	zassert_true(ok, "Failed to parse server address %s", server);
	ok = net_ipaddr_parse(client, strlen(client), (struct net_sockaddr *)&client_addr);
	zassert_true(ok, "Failed to parse client address %s", client);

	prepare_quic_socket(&peers->server_sock, NULL,
			    (const struct net_sockaddr *)&server_addr);
	setup_quic_certs(peers->server_sock, server_sec_tags, ARRAY_SIZE(server_sec_tags));
	setup_alpn(peers->server_sock, alpn_list, ARRAY_SIZE(alpn_list));

	prepare_quic_socket(&peers->client_sock, (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);
	setup_quic_certs(peers->client_sock, client_sec_tags, ARRAY_SIZE(client_sec_tags));
	setup_alpn(peers->client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	if (ifname != NULL) {
		struct net_ifreq ifreq = { 0 };

		strncpy(ifreq.ifr_name, ifname, sizeof(ifreq.ifr_name) - 1);
		ret = zsock_setsockopt(peers->client_sock, ZSOCK_SOL_SOCKET,
				       ZSOCK_SO_BINDTODEVICE, &ifreq, sizeof(ifreq));
		zassert_ok(ret, "Failed to bind the client to %s (%d)", ifname, -errno);
	}

	peers->client_stream = quic_stream_open(peers->client_sock, QUIC_STREAM_CLIENT,
						QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(peers->client_stream >= 0, "Failed to open client stream (%d)",
		     peers->client_stream);

	wait_for_revents(peers->server_sock, ZSOCK_POLLIN, "the connection");
	peers->server_conn = zsock_accept(peers->server_sock, NULL, NULL);
	zassert_true(peers->server_conn >= 0, "Failed to accept the connection (%d)", -errno);

	/* The server learns of the stream from the first data on it */
	ret = quic_test_send_all(peers->client_stream, (const uint8_t *)"x", 1);
	zassert_ok(ret, "Failed to send on the client stream (%d)", ret);

	wait_for_revents(peers->server_conn, ZSOCK_POLLIN, "the stream");
	peers->server_stream = zsock_accept(peers->server_conn, NULL, NULL);
	zassert_true(peers->server_stream >= 0, "Failed to accept the stream (%d)", -errno);
}

static void reset_test_connect(struct reset_test_peers *peers, const char *server,
			       const char *client)
{
	reset_test_connect_bound(peers, server, client, NULL);
}

ZTEST(net_socket_quic, test_557_close_frame_before_handshake_is_transport_close)
{
	const uint8_t app_close[] = {
		QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
		0x41, 0x00, /* Error code 0x100 */
		0,          /* Reason phrase length */
	};
	const uint8_t transport_close[] = {
		QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT,
		0x0a,       /* Error code PROTOCOL_VIOLATION */
		0x08,       /* Frame type STREAM */
		3, 'b', 'a', 'd',
	};
	const uint8_t converted_close[] = {
		QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT,
		0x0c,       /* Error code APPLICATION_ERROR */
		0,          /* Frame type */
		0,          /* Reason phrase length */
	};
	const char *reason = "bad";
	const char *app_reason = "app";
	uint64_t error_code = 0x0a;
	uint64_t frame_type = 0x08;
	uint8_t type = QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT;
	uint8_t frame[32];
	int len;

	/* RFC 9000 ch. 19.19: only a transport close carries the type of the
	 * frame that caused it.
	 */
	len = quic_build_connection_close(frame, sizeof(frame),
					  QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
					  0x100, 0x08, NULL);
	zassert_equal(len, sizeof(app_close), "Application close of %d bytes", len);
	zassert_mem_equal(frame, app_close, sizeof(app_close), "Application close mismatch");

	len = quic_build_connection_close(frame, sizeof(frame), type, error_code, frame_type,
					  reason);
	zassert_equal(len, sizeof(transport_close), "Transport close of %d bytes", len);
	zassert_mem_equal(frame, transport_close, sizeof(transport_close),
			  "Transport close mismatch");

	/* A transport close is sent as it is at every level, an application
	 * close only once the application keys are in use. Before that it
	 * becomes a transport close with APPLICATION_ERROR and no reason
	 * (RFC 9000 ch. 10.2.3).
	 */
	quic_close_frame_at_level(QUIC_SECRET_LEVEL_HANDSHAKE, &type, &error_code, &frame_type,
				  &reason);
	zassert_equal(type, QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT, "Type changed to 0x%02x",
		      type);
	zassert_equal(error_code, 0x0a, "Error code changed to 0x%" PRIx64, error_code);

	type = QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION;
	error_code = 0x100;
	frame_type = 0;
	reason = app_reason;
	quic_close_frame_at_level(QUIC_SECRET_LEVEL_APPLICATION, &type, &error_code, &frame_type,
				  &reason);
	zassert_equal(type, QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
		      "Type changed to 0x%02x at the application level", type);
	zassert_equal(error_code, 0x100, "Error code changed to 0x%" PRIx64, error_code);
	zassert_equal_ptr(reason, app_reason, "Reason dropped at the application level");

	quic_close_frame_at_level(QUIC_SECRET_LEVEL_INITIAL, &type, &error_code, &frame_type,
				  &reason);
	zassert_equal(type, QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT,
		      "Application close kept before the handshake (0x%02x)", type);
	zassert_equal(error_code, 0x0c, "Expected APPLICATION_ERROR, got 0x%" PRIx64,
		      error_code);
	zassert_is_null(reason, "Reason kept before the handshake");

	len = quic_build_connection_close(frame, sizeof(frame), type, error_code, frame_type,
					  reason);
	zassert_equal(len, sizeof(converted_close), "Converted close of %d bytes", len);
	zassert_mem_equal(frame, converted_close, sizeof(converted_close),
			  "Converted close mismatch");
}

ZTEST(net_socket_quic, test_564_connection_close_levels)
{
	static const struct {
		bool initial;
		bool handshake;
		bool application;
		bool confirmed;
		size_t count;
		enum quic_secret_level levels[QUIC_CLOSE_LEVELS_MAX];
	} cases[] = {
		/* Only the Initial keys */
		{ true, false, false, false, 1, { QUIC_SECRET_LEVEL_INITIAL } },
		/* A server before confirmation, with all keys */
		{ true, true, true, false, 3,
		  { QUIC_SECRET_LEVEL_APPLICATION, QUIC_SECRET_LEVEL_HANDSHAKE,
		    QUIC_SECRET_LEVEL_INITIAL } },
		/* A client before confirmation, Initial keys discarded */
		{ false, true, true, false, 2,
		  { QUIC_SECRET_LEVEL_APPLICATION, QUIC_SECRET_LEVEL_HANDSHAKE } },
		/* Confirmed: 1-RTT only, even with lower keys still there */
		{ true, true, true, true, 1, { QUIC_SECRET_LEVEL_APPLICATION } },
		/* No keys at all */
		{ false, false, false, false, 0, { 0 } },
	};

	/* RFC 9000 ch. 10.2.3: 1-RTT only after confirmation, before it also
	 * Handshake and Initial.
	 */
	ARRAY_FOR_EACH(cases, i) {
		struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
		enum quic_secret_level levels[QUIC_CLOSE_LEVELS_MAX];
		size_t count;

		ep->crypto.initial.initialized = cases[i].initial;
		ep->crypto.handshake.initialized = cases[i].handshake;
		ep->crypto.application.initialized = cases[i].application;
		ep->handshake_confirmed = cases[i].confirmed;

		count = quic_close_levels(ep, levels);
		zexpect_equal(count, cases[i].count, "Case %zu: %zu levels, expected %zu", i,
			      count, cases[i].count);

		for (size_t j = 0; j < MIN(count, cases[i].count); j++) {
			zexpect_equal(levels[j], cases[i].levels[j],
				      "Case %zu: level %zu is %d, expected %d", i, j, levels[j],
				      cases[i].levels[j]);
		}
	}
}

ZTEST(net_socket_quic, test_576_connection_close_sent_at_each_level)
{
	static const uint8_t secret[32] = {
		0x5e, 0x21, 0x9a, 0x0c, 0x73, 0xd4, 0x18, 0xb6,
		0x2f, 0x8e, 0x45, 0xc1, 0x97, 0x3a, 0x6d, 0xf0,
		0x0b, 0x64, 0xe8, 0x52, 0xaf, 0x1d, 0x39, 0xc7,
		0x80, 0x4c, 0xd2, 0x16, 0x6b, 0xfe, 0x27, 0x93,
	};
	static const struct {
		bool is_server;
		bool initial;
		bool confirmed;
		uint32_t app_tx;
		uint32_t handshake_tx;
		uint32_t initial_tx;
	} cases[] = {
		/* A client that has sent a Handshake packet: no Initial keys */
		{ false, false, false, 1, 1, 0 },
		/* A client that has not sent a Handshake packet yet: the close
		 * at the Handshake level discards the Initial keys
		 */
		{ false, true, false, 1, 1, 0 },
		/* A server before confirmation */
		{ true, true, false, 1, 1, 1 },
		/* After confirmation, 1-RTT only */
		{ true, true, true, 1, 0, 0 },
	};
	struct net_sockaddr_in local = {
		.sin_family = NET_AF_INET,
		.sin_addr = { { { 127, 0, 0, 1 } } },
	};
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(54431),
		.sin_addr = { { { 127, 0, 0, 1 } } },
	};

	/* RFC 9000 ch. 10.2.3: before confirmation a close goes in both
	 * Handshake and 1-RTT packets, from a server also in an Initial
	 * packet; after it in a 1-RTT packet only.
	 */
	ARRAY_FOR_EACH(cases, i) {
		struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
		struct quic_crypto_context *levels[] = {
			&ep->crypto.application, &ep->crypto.handshake, &ep->crypto.initial,
		};
		int ret;

		ep->is_server = cases[i].is_server;
		ep->handshake_confirmed = cases[i].confirmed;
		memcpy(&ep->remote_addr, &remote, sizeof(remote));
		ep->sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
		zassert_true(ep->sock >= 0, "Cannot create a socket (%d)", errno);
		ret = zsock_bind(ep->sock, (struct net_sockaddr *)&local, sizeof(local));
		zassert_ok(ret, "Cannot bind the socket (%d)", -errno);

		ARRAY_FOR_EACH(levels, j) {
			if (levels[j] == &ep->crypto.initial && !cases[i].initial) {
				ep->crypto.initial.discarded = true;
				continue;
			}

			zassert_true(quic_setup_ciphers_ex(&levels[j]->tx, PSA_ALG_SHA_256,
							   QUIC_CIPHER_AES_128_GCM, secret,
							   sizeof(secret)),
				     "Case %zu: cannot set up TX ciphers", i);
			levels[j]->initialized = true;
		}

		ret = quic_endpoint_send_close(ep, QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT,
					       QUIC_ERROR_NO_ERROR, 0, NULL);
		zexpect_ok(ret, "Case %zu: close failed (%d)", i, ret);

		zexpect_equal(ep->stats.valid_tx, cases[i].app_tx,
			      "Case %zu: %u 1-RTT packets, expected %u", i, ep->stats.valid_tx,
			      cases[i].app_tx);
		zexpect_equal(ep->stats.handshake_resp_tx, cases[i].handshake_tx,
			      "Case %zu: %u Handshake packets, expected %u", i,
			      ep->stats.handshake_resp_tx, cases[i].handshake_tx);
		zexpect_equal(ep->stats.handshake_init_tx, cases[i].initial_tx,
			      "Case %zu: %u Initial packets, expected %u", i,
			      ep->stats.handshake_init_tx, cases[i].initial_tx);
		zexpect_equal(ep->stats.drop_tx, 0, "Case %zu: %u packets dropped", i,
			      ep->stats.drop_tx);

		ARRAY_FOR_EACH(levels, j) {
			quic_test_destroy_ciphers(&levels[j]->tx);
		}

		zsock_close(ep->sock);
		ep->sock = -1;
	}

	k_work_cancel_delayable(&test_ep_a.recovery.pto_work);
}

static void discard_handshake_keys_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	quic_endpoint_discard_keys(p1, QUIC_SECRET_LEVEL_HANDSHAKE);
}

ZTEST(net_socket_quic, test_581_key_discard_waits_for_a_send)
{
	static const uint8_t secret[32] = {
		0x3c, 0x91, 0x0e, 0x6a, 0xd7, 0x25, 0xb8, 0x4f,
		0x72, 0x1d, 0xe3, 0x58, 0xa6, 0x0b, 0xc4, 0x39,
		0x8d, 0x60, 0xf2, 0x17, 0x4b, 0xae, 0x05, 0xd9,
		0x26, 0x7e, 0x93, 0xc1, 0x5a, 0x0f, 0xb4, 0x68,
	};
	static const uint8_t header[] = { 0xe0, 0x00, 0x00, 0x00, 0x01 };
	static const uint8_t payload[] = { QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT, 0, 0, 0 };
	static struct k_thread discard_thread_data;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t ciphertext[sizeof(payload) + QUIC_AEAD_TAG_LEN];
	size_t ciphertext_len;
	k_tid_t tid;
	int ret;

	static K_THREAD_STACK_DEFINE(discard_thread_stack, TX_STRESS_THREAD_STACK);

	zassert_true(quic_setup_ciphers_ex(&ep->crypto.handshake.tx, PSA_ALG_SHA_256,
					   QUIC_CIPHER_AES_128_GCM, secret, sizeof(secret)),
		     "Cannot set up TX ciphers");
	ep->crypto.handshake.initialized = true;

	/* A send checks that the keys of its level are there and encrypts
	 * with them under send_lock, here from the test thread. The RX
	 * thread discarding those keys in the meantime has to wait until the
	 * send is done.
	 */
	k_mutex_lock(&ep->send_lock, K_FOREVER);
	zassert_false(ep->crypto.handshake.discarded, "Handshake keys discarded already");
	zassert_true(ep->crypto.handshake.initialized, "No Handshake keys");

	tid = k_thread_create(&discard_thread_data, discard_thread_stack,
			      K_THREAD_STACK_SIZEOF(discard_thread_stack),
			      discard_handshake_keys_thread, ep, NULL, NULL,
			      K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	/* Let the discarding thread run as far as it can */
	k_msleep(100);

	zexpect_false(ep->crypto.handshake.discarded,
		      "Handshake keys discarded while a send held send_lock");
	ret = quic_encrypt_payload(&ep->crypto.handshake.tx.pp, 0, header, sizeof(header),
				   payload, sizeof(payload), ciphertext, sizeof(ciphertext),
				   &ciphertext_len);
	zexpect_ok(ret, "Cannot encrypt with keys checked under send_lock (%d)", ret);

	k_mutex_unlock(&ep->send_lock);

	ret = k_thread_join(tid, K_MSEC(5000));
	zassert_ok(ret, "Discarding thread did not finish (%d)", ret);

	zexpect_true(ep->crypto.handshake.discarded, "Handshake keys not discarded");
	zexpect_false(ep->crypto.handshake.tx.pp.initialized, "Handshake key not destroyed");

	quic_test_destroy_ciphers(&ep->crypto.handshake.tx);
	k_work_cancel_delayable(&ep->recovery.pto_work);
}

/* Wait for a CONNECTION_CLOSE from the peer and read it */
static void wait_for_peer_close(int fd, struct quic_peer_close *close)
{
	net_socklen_t optlen;
	int ret;

	for (int i = 0; i < 100; i++) {
		optlen = sizeof(*close);
		ret = zsock_getsockopt(fd, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_PEER_CLOSE, close,
				       &optlen);
		if (ret == 0) {
			return;
		}

		zassert_equal(errno, ENOTCONN, "Failed to read the peer close (%d)", errno);
		k_msleep(10);
	}

	zassert_unreachable("Timed out waiting for the peer to close");
}

ZTEST(net_socket_quic, test_554_application_close_reaches_the_peer)
{
	struct reset_test_peers peers;
	struct quic_peer_close close;
	uint64_t code = 0x100;
	net_socklen_t optlen;
	int err;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54359", "127.0.0.1:19959");

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);

	/* A listening socket has no connection to close with a code */
	ret = zsock_setsockopt(peers.server_sock, ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_APPLICATION_CLOSE_CODE, &code, sizeof(code));
	zassert_equal(ret, -1, "Listening socket accepted a close code");
	zassert_equal(errno, EINVAL, "Expected EINVAL on a listening socket (%d)", errno);

	/* A code that does not fit a varint is refused (RFC 9000 ch. 16) */
	code = 1ULL << 62;
	ret = zsock_setsockopt(peers.client_sock, ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_APPLICATION_CLOSE_CODE, &code, sizeof(code));
	zassert_equal(ret, -1, "Accepted a close code that does not fit a varint");
	zassert_equal(errno, EINVAL, "Expected EINVAL for too large a code (%d)", errno);

	/* With the code set, closing the connection sends an application
	 * close carrying it, which the server reads from its connection
	 * socket.
	 */
	code = 0x100;
	ret = zsock_setsockopt(peers.client_sock, ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_APPLICATION_CLOSE_CODE, &code, sizeof(code));
	zassert_ok(ret, "Failed to set the application close code (%d)", -errno);

	ret = quic_connection_close(peers.client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);

	wait_for_peer_close(peers.server_conn, &close);
	zassert_true(close.application, "Expected an application close");
	zassert_equal(close.error_code, code, "Error code 0x%" PRIx64, close.error_code);

	optlen = sizeof(err);
	ret = zsock_getsockopt(peers.server_conn, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &err,
			       &optlen);
	zassert_ok(ret, "Failed to read SO_ERROR (%d)", -errno);
	zassert_equal(err, ECONNRESET, "SO_ERROR %d once the peer closed", err);

	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);
	ret = quic_connection_close(peers.server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);
	ret = quic_connection_close(peers.server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

/* The application packet number of an endpoint once it stopped sending */
static uint64_t settled_tx_pn(struct quic_endpoint *ep)
{
	uint64_t sent;

	for (int i = 0; i < 20; i++) {
		sent = ep->tx_pn.application;
		k_msleep(100);
		if (ep->tx_pn.application == sent) {
			return sent;
		}
	}

	zassert_unreachable("The endpoint keeps sending packets");

	return 0;
}

ZTEST(net_socket_quic, test_560_nothing_is_sent_after_the_peer_closed)
{
	uint8_t ping = QUIC_FRAME_TYPE_PING;
	struct reset_test_peers peers;
	struct quic_peer_close close;
	struct quic_endpoint *client_ep;
	struct quic_endpoint *server_ep;
	struct k_work_sync sync;
	uint64_t sent;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54363", "127.0.0.1:19963");

	/* Hold both endpoints: the client to read its packet number once
	 * the connection is gone, the server to send on after it closed.
	 */
	client_ep = quic_test_sock_endpoint(peers.client_sock);
	atomic_inc(&client_ep->refcount);
	server_ep = quic_test_sock_endpoint(peers.server_conn);
	atomic_inc(&server_ep->refcount);

	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);

	/* What the server sent so far is acknowledged before it closes */
	sent = settled_tx_pn(client_ep);

	ret = quic_connection_close(peers.server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);

	wait_for_peer_close(peers.client_sock, &close);

	/* RFC 9000 ch. 10.2.2: the connection of the client is draining, so
	 * the packet that closed it is not acknowledged.
	 */
	zexpect_equal(settled_tx_pn(client_ep), sent, "The close of the peer was acknowledged");
	sent = client_ep->tx_pn.application;

	/* Nor is a packet that arrives after it */
	ret = quic_send_packet(server_ep, QUIC_SECRET_LEVEL_APPLICATION, &ping, sizeof(ping));
	zassert_ok(ret, "Failed to send a packet after the close (%d)", ret);
	zexpect_equal(settled_tx_pn(client_ep), sent, "A packet after the close was acknowledged");
	sent = client_ep->tx_pn.application;

	quic_test_endpoint_unref(server_ep);

	/* A probe timeout sends no probe */
	k_work_reschedule(&client_ep->recovery.pto_work, K_NO_WAIT);
	k_work_flush_delayable(&client_ep->recovery.pto_work, &sync);
	zexpect_equal(client_ep->tx_pn.application, sent, "A probe was sent to a peer that closed");
	sent = client_ep->tx_pn.application;

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);

	/* Closing the connection sends no CONNECTION_CLOSE */
	ret = quic_connection_close(peers.client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);

	zexpect_equal(client_ep->tx_pn.application, sent, "A close was sent to a peer that closed");

	quic_test_endpoint_unref(client_ep);

	ret = quic_connection_close(peers.server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

static void log_stream_cb(struct quic_stream *stream, void *user_data)
{
	ARG_UNUSED(user_data);

	LOG_ERR("Stream %" PRIu64 " (sock %d, %s) is still there", stream->id, stream->sock,
		stream->ep != NULL && stream->ep->is_server ? "server" : "client");
}

/* Wait for closed streams to be released until count streams are left */
static void wait_for_streams(int count)
{
	struct test_config cfg;

	for (int i = 0; i < 20; i++) {
		memset(&cfg, 0, sizeof(cfg));
		quic_stream_foreach(test_stream_cb, &cfg);
		if (cfg.stream_count == count) {
			return;
		}

		k_msleep(50);
	}

	quic_stream_foreach(log_stream_cb, NULL);
	zassert_unreachable("%d streams left, expected %d", cfg.stream_count, count);
}

/* Wait for the streams of a closed connection to be released */
static void wait_for_streams_released(void)
{
	wait_for_streams(0);
}

/* The network context of the UDP socket underneath a client connection */
static struct net_context *client_udp_context(int conn_sock)
{
	struct quic_context *ctx = quic_get_context(conn_sock);
	struct quic_endpoint *ep;
	struct net_context *net_ctx;

	zassert_not_null(ctx, "No context for the client connection");
	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	zassert_not_null(ep, "No endpoint for the client connection");
	zassert_true(ep->sock >= 0, "No UDP socket for the client connection");

	net_ctx = zvfs_get_fd_obj(ep->sock, NULL, 0);
	zassert_not_null(net_ctx, "No network context for the UDP socket");

	return net_ctx;
}

ZTEST(net_socket_quic, test_556_connection_socket_binds_to_interface)
{
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	struct reset_test_peers peers;
	struct net_context *net_ctx;
	struct net_ifreq ifreq = { 0 };
	char ifname[NET_IFNAMSIZ];
	int client_sock;
	bool ok;
	int ret;

	/* Bound to the loopback interface, the handshake with a server on it
	 * goes through, and the UDP socket underneath carries the binding.
	 */
	ret = net_if_get_name(lo0, ifname, sizeof(ifname));
	zassert_true(ret > 0, "Cannot get the loopback interface name (%d)", ret);

	reset_test_connect_bound(&peers, "127.0.0.1:54361", "127.0.0.1:19961", ifname);

	net_ctx = client_udp_context(peers.client_sock);
	zassert_true(net_context_is_bound_to_iface(net_ctx), "UDP socket not bound");
	zassert_equal_ptr(net_context_get_iface(net_ctx), lo0,
			  "UDP socket bound to the wrong interface");

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);
	ret = quic_connection_close(peers.client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(peers.server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);
	wait_for_streams_released();

	/* A connection can be bound to any interface before anything is
	 * sent on it, but not to a name no interface has.
	 */
	ok = net_ipaddr_parse("127.0.0.1:54361", strlen("127.0.0.1:54361"),
			      (struct net_sockaddr *)&server_addr);
	zassert_true(ok, "Failed to parse server address");
	ok = net_ipaddr_parse("127.0.0.1:19962", strlen("127.0.0.1:19962"),
			      (struct net_sockaddr *)&client_addr);
	zassert_true(ok, "Failed to parse client address");

	prepare_quic_socket(&client_sock, (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);

	ret = net_if_get_name(eth_iface, ifname, sizeof(ifname));
	zassert_true(ret > 0, "Cannot get the Ethernet interface name (%d)", ret);

	strncpy(ifreq.ifr_name, ifname, sizeof(ifreq.ifr_name) - 1);
	ret = zsock_setsockopt(client_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
			       &ifreq, sizeof(ifreq));
	zassert_ok(ret, "Failed to bind the client to %s (%d)", ifname, -errno);

	net_ctx = client_udp_context(client_sock);
	zassert_true(net_context_is_bound_to_iface(net_ctx), "UDP socket not bound");
	zassert_equal_ptr(net_context_get_iface(net_ctx), eth_iface,
			  "UDP socket bound to the wrong interface");

	strcpy(ifreq.ifr_name, "nosuch0");
	ret = zsock_setsockopt(client_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
			       &ifreq, sizeof(ifreq));
	zassert_equal(ret, -1, "Bound the client to an interface that does not exist");
	zassert_equal(errno, ENOENT, "Expected ENOENT for an unknown interface (%d)", errno);

	ret = quic_connection_close(client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(peers.server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

static void reset_test_disconnect(struct reset_test_peers *peers)
{
	int ret;

	ret = quic_connection_close(peers->server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);
	ret = quic_connection_close(peers->client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(peers->server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

/* A server gives the handshake of a new connection
 * CONFIG_QUIC_CONNECT_TIMEOUT too.
 */
ZTEST(net_socket_quic, test_599_server_handshake_timeout_is_the_configured_one)
{
	struct reset_test_peers peers;
	struct quic_endpoint *ep;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54411", "127.0.0.1:19411");

	ep = quic_test_sock_endpoint(peers.server_conn);
	zassert_not_null(ep, "No endpoint for the server connection");
	zexpect_equal(ep->handshake.timeout_ms, CONFIG_QUIC_CONNECT_TIMEOUT,
		      "Handshake timeout %" PRIu64 " ms, configured %d ms",
		      (uint64_t)ep->handshake.timeout_ms, CONFIG_QUIC_CONNECT_TIMEOUT);

	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);
	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);

	reset_test_disconnect(&peers);
}

ZTEST(net_socket_quic, test_555_stream_open_honours_peer_stream_limit)
{
	struct reset_test_peers peers;
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	uint64_t stream_id;
	int stream;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54360", "127.0.0.1:19960");

	ctx = quic_get_context(peers.client_sock);
	zassert_not_null(ctx, "No context for the client connection");
	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	zassert_not_null(ep, "No endpoint for the client connection");

	/* The limits start out as the server's transport parameters */
	zassert_equal(ep->peer_params.max_streams_bidi, CONFIG_QUIC_INITIAL_MAX_STREAMS_BIDI,
		      "Bidi stream limit %" PRIu64, ep->peer_params.max_streams_bidi);
	zassert_equal(ep->peer_params.max_streams_uni, CONFIG_QUIC_INITIAL_MAX_STREAMS_UNI,
		      "Uni stream limit %" PRIu64, ep->peer_params.max_streams_uni);
	zassert_equal(ctx->stream_id_counter[0], 1, "Opened %" PRIu64 " bidi streams",
		      ctx->stream_id_counter[0]);

	/* The streams of each type are numbered on their own, so a stream of
	 * the other type does not count: the first unidirectional stream is
	 * stream 2, whatever was opened before (RFC 9000 ch. 2.1).
	 */
	stream = quic_stream_open(peers.client_sock, QUIC_STREAM_CLIENT,
				  QUIC_STREAM_UNIDIRECTIONAL, 0);
	zassert_true(stream >= 0, "Failed to open a unidirectional stream (%d)", stream);
	ret = quic_stream_get_id(stream, &stream_id);
	zassert_ok(ret, "Failed to get the stream id (%d)", ret);
	zassert_equal(stream_id, 2, "Unidirectional stream %" PRIu64 ", expected 2", stream_id);
	zassert_equal(ctx->stream_id_counter[0], 1, "Opened %" PRIu64 " bidi streams",
		      ctx->stream_id_counter[0]);
	ret = zsock_close(stream);
	zassert_ok(ret, "Failed to close the stream (%d)", -errno);

	/* Its FIN opens the stream at the server, which accepts and closes it */
	wait_for_revents(peers.server_conn, ZSOCK_POLLIN, "the unidirectional stream");
	stream = zsock_accept(peers.server_conn, NULL, NULL);
	zassert_true(stream >= 0, "Failed to accept the unidirectional stream (%d)", -errno);
	ret = zsock_close(stream);
	zassert_ok(ret, "Failed to close the stream (%d)", -errno);
	wait_for_streams(2);

	/* With as many streams open as the peer allows, no more is opened
	 * and the peer is told so, once per limit.
	 */
	ep->peer_params.max_streams_bidi = 1;

	stream = quic_stream_open(peers.client_sock, QUIC_STREAM_CLIENT,
				  QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_equal(stream, -EAGAIN, "Stream opened past the peer's limit (%d)", stream);
	zassert_equal(ep->tx_sl.blocked_sent_bidi, 1, "STREAMS_BLOCKED not sent for limit 1");

	/* The server closes its end of the stream, which frees a stream slot
	 * and makes it raise the limit with a MAX_STREAMS frame.
	 */
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);
	wait_for_streams(1);

	for (int i = 0; i < 100 && ep->peer_params.max_streams_bidi <= 1; i++) {
		k_msleep(10);
	}

	zassert_true(ep->peer_params.max_streams_bidi > 1,
		     "Bidi stream limit %" PRIu64 " not raised", ep->peer_params.max_streams_bidi);

	stream = quic_stream_open(peers.client_sock, QUIC_STREAM_CLIENT,
				  QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(stream >= 0, "Failed to open a stream within the limit (%d)", stream);
	zassert_equal(ctx->stream_id_counter[0], 2, "Opened %" PRIu64 " bidi streams",
		      ctx->stream_id_counter[0]);

	ret = zsock_close(stream);
	zassert_ok(ret, "Failed to close the stream (%d)", -errno);
	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);

	reset_test_disconnect(&peers);
}

static int close_later_fd = -1;

static void close_later_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)zsock_close(close_later_fd);
}

static K_WORK_DELAYABLE_DEFINE(close_later_work, close_later_handler);

static struct quic_endpoint *end_later_ep;

static void end_later_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	quic_endpoint_notify_streams_closed(end_later_ep);
}

static K_WORK_DELAYABLE_DEFINE(end_later_work, end_later_handler);

/* RFC 9000 ch. 4.6: a stream that the peer's limit does not allow is opened
 * once the peer raises the limit with a MAX_STREAMS frame. The application
 * waits for that in poll() for POLLOUT on the connection socket.
 */
ZTEST(net_socket_quic, test_605_max_streams_wakes_a_poll_for_a_stream)
{
	struct reset_test_peers peers;
	struct zsock_pollfd pfd;
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	int64_t start;
	int64_t elapsed;
	int stream;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54425", "127.0.0.1:19425");

	ctx = quic_get_context(peers.client_sock);
	zassert_not_null(ctx, "No context for the client connection");
	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	zassert_not_null(ep, "No endpoint for the client connection");

	/* A stream can be opened */
	pfd.fd = peers.client_sock;
	pfd.events = ZSOCK_POLLOUT;
	pfd.revents = 0;
	ret = zsock_poll(&pfd, 1, 0);
	zexpect_equal(ret, 1, "poll() returned %d with a stream to open", ret);
	zexpect_equal(pfd.revents, ZSOCK_POLLOUT, "revents 0x%x with a stream to open",
		      pfd.revents);

	/* As many streams are open as the peer allows */
	ep->peer_params.max_streams_bidi = 1;

	stream = quic_stream_open(peers.client_sock, QUIC_STREAM_CLIENT,
				  QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_equal(stream, -EAGAIN, "Stream opened past the peer's limit (%d)", stream);

	/* No stream can be opened, so poll() waits */
	pfd.revents = 0;
	start = k_uptime_get();
	ret = zsock_poll(&pfd, 1, 200);
	elapsed = k_uptime_get() - start;
	zexpect_equal(ret, 0, "poll() returned %d (revents 0x%x) with no stream to open", ret,
		      pfd.revents);
	zexpect_true(elapsed >= 200, "poll() returned after %lld ms, did not wait", elapsed);

	/* The server closes its stream while the client waits, which frees
	 * a stream slot and makes it raise the limit with a MAX_STREAMS frame.
	 */
	close_later_fd = peers.server_stream;
	k_work_schedule(&close_later_work, K_MSEC(100));

	pfd.revents = 0;
	start = k_uptime_get();
	ret = zsock_poll(&pfd, 1, 5000);
	elapsed = k_uptime_get() - start;
	(void)k_work_cancel_delayable_sync(&close_later_work, &(struct k_work_sync){});

	zexpect_equal(ret, 1, "poll() returned %d after %lld ms", ret, elapsed);
	zexpect_true((pfd.revents & ZSOCK_POLLOUT) != 0, "No POLLOUT (revents 0x%x)",
		     pfd.revents);
	zexpect_true(elapsed >= 100 && elapsed < 5000,
		     "poll() returned after %lld ms, not on the MAX_STREAMS", elapsed);
	zexpect_true(ep->peer_params.max_streams_bidi > 1, "Bidi stream limit %" PRIu64,
		     ep->peer_params.max_streams_bidi);

	stream = quic_stream_open(peers.client_sock, QUIC_STREAM_CLIENT,
				  QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_true(stream >= 0, "Failed to open a stream after POLLOUT (%d)", stream);

	ret = zsock_close(stream);
	zassert_ok(ret, "Failed to close the stream (%d)", -errno);
	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);

	reset_test_disconnect(&peers);
}

/* The end of the connection wakes a poll() that waits for a stream to open.
 * A CONNECTION_CLOSE from the peer, the idle timeout and too many PTOs all end
 * it through quic_endpoint_notify_streams_closed(). The server cannot close
 * the connection here without closing its stream first, and the MAX_STREAMS
 * for that stream would wake the poll() on its own.
 */
ZTEST(net_socket_quic, test_606_connection_close_wakes_a_poll_for_a_stream)
{
	struct reset_test_peers peers;
	struct zsock_pollfd pfd;
	struct quic_context *ctx;
	struct quic_endpoint *ep;
	int64_t start;
	int64_t elapsed;
	int stream;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54426", "127.0.0.1:19426");

	ctx = quic_get_context(peers.client_sock);
	zassert_not_null(ctx, "No context for the client connection");
	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	zassert_not_null(ep, "No endpoint for the client connection");

	ep->peer_params.max_streams_bidi = 1;

	stream = quic_stream_open(peers.client_sock, QUIC_STREAM_CLIENT,
				  QUIC_STREAM_BIDIRECTIONAL, 0);
	zassert_equal(stream, -EAGAIN, "Stream opened past the peer's limit (%d)", stream);

	/* The connection ends while the client waits */
	end_later_ep = ep;
	k_work_schedule(&end_later_work, K_MSEC(100));

	pfd.fd = peers.client_sock;
	pfd.events = ZSOCK_POLLOUT;
	pfd.revents = 0;
	start = k_uptime_get();
	ret = zsock_poll(&pfd, 1, 5000);
	elapsed = k_uptime_get() - start;
	(void)k_work_cancel_delayable_sync(&end_later_work, &(struct k_work_sync){});

	zexpect_equal(ret, 1, "poll() returned %d after %lld ms", ret, elapsed);
	zexpect_equal(pfd.revents, ZSOCK_POLLHUP, "revents 0x%x", pfd.revents);
	zexpect_true(elapsed >= 100 && elapsed < 5000,
		     "poll() returned after %lld ms, not on the close", elapsed);

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);

	reset_test_disconnect(&peers);
}

ZTEST(net_socket_quic, test_566_stop_sending_stops_only_the_sending_part)
{
	const uint8_t data[] = "sent after the stop";
	struct reset_test_peers peers;
	struct quic_stream *stream;
	struct zsock_pollfd pfd;
	uint8_t buf[32];
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54366", "127.0.0.1:19966");

	/* The server asks the client to stop sending */
	ret = zsock_shutdown(peers.server_stream, ZSOCK_SHUT_RD);
	zassert_ok(ret, "Failed to shut the read half down (%d)", -errno);

	stream = zvfs_get_fd_obj(peers.client_stream, NULL, 0);
	zassert_not_null(stream, "No stream behind fd %d", peers.client_stream);

	for (int i = 0; i < 100 && !stream->tx_reset; i++) {
		k_msleep(10);
	}

	zassert_true(stream->tx_reset, "The client stream was not asked to stop sending");

	/* The sending part of the client stream is done: a send fails, and
	 * poll() reports that it does not block.
	 */
	wait_for_revents(peers.client_stream, ZSOCK_POLLOUT, "the stream to be writable");
	ret = zsock_send(peers.client_stream, data, sizeof(data), 0);
	zassert_equal(ret, -1, "send() on a stopped stream returned %d", ret);
	zassert_equal(errno, EPIPE, "send() on a stopped stream set errno to %d", errno);

	/* The receiving part is not: nothing is there to read yet, and what
	 * the server sends afterwards is read (RFC 9000 ch. 3.5).
	 */
	pfd.fd = peers.client_stream;
	pfd.events = ZSOCK_POLLIN;
	pfd.revents = 0;
	ret = zsock_poll(&pfd, 1, 0);
	zassert_equal(ret, 0, "A stopped stream reads as ended (revents 0x%x)", pfd.revents);

	ret = quic_test_send_all(peers.server_stream, data, sizeof(data));
	zassert_ok(ret, "Failed to send on the server stream (%d)", ret);

	wait_for_revents(peers.client_stream, ZSOCK_POLLIN, "the data");
	ret = zsock_recv(peers.client_stream, buf, sizeof(buf), 0);
	zassert_equal(ret, sizeof(data), "Received %d bytes after the stop (%d)", ret, errno);
	zassert_mem_equal(buf, data, sizeof(data), "Wrong data after the stop");

	/* It ends when the server ends the stream */
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);

	wait_for_revents(peers.client_stream, ZSOCK_POLLIN, "the end of the stream");
	ret = zsock_recv(peers.client_stream, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Expected the end of the stream, got %d (%d)", ret, errno);

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);

	ret = quic_connection_close(peers.server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);
	ret = quic_connection_close(peers.client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(peers.server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

static const char last_words[] = "the last words";

/* Connect, and read the byte the client sent to open the stream at the
 * server.
 */
static void lost_close_connect(struct reset_test_peers *peers, const char *server,
			       const char *client)
{
	char byte;
	int ret;

	reset_test_connect(peers, server, client);

	ret = zsock_recv(peers->server_stream, &byte, sizeof(byte), 0);
	zassert_equal(ret, sizeof(byte), "Failed to read the first byte (%d)", -errno);
}

/* The client sends its last data, and the packet carrying it is lost.
 * Returns the number of packets dropped before.
 */
static int lost_close_client_send(struct reset_test_peers *peers)
{
	int dropped;
	int ret;

	ret = loopback_set_packet_drop_ratio(1.0f);
	zassert_ok(ret, "Cannot drop packets (%d)", ret);

	dropped = loopback_get_num_dropped_packets();

	ret = zsock_send(peers->client_stream, last_words, sizeof(last_words), 0);
	zassert_equal(ret, sizeof(last_words), "Cannot send the data (%d)", -errno);

	return dropped;
}

/* The client closes its stream after lost_close_client_send(), and the packet
 * carrying the FIN is lost too. Packets are still lost on return, until
 * lost_close_resume().
 */
static void lost_close_client_close(struct reset_test_peers *peers, bool quic_close,
				    int dropped)
{
	int ret;

	/* The close ends the stream with a FIN */
	if (quic_close) {
		ret = quic_stream_close(peers->client_stream);
	} else {
		ret = zsock_close(peers->client_stream) < 0 ? -errno : 0;
	}

	peers->client_stream = -1;
	zassert_ok(ret, "Cannot close the client stream (%d)", ret);

	/* A TX thread drops the two packets later */
	for (int i = 0; i < 100 && loopback_get_num_dropped_packets() < dropped + 2; i++) {
		k_msleep(10);
	}

	zassert_true(loopback_get_num_dropped_packets() >= dropped + 2,
		     "The data and the FIN were not dropped");
}

/* The client sends its last data and closes its stream, and the packets
 * carrying the data and the FIN are lost. Packets are still lost on return,
 * until lost_close_resume().
 */
static void lost_close_client_stream(struct reset_test_peers *peers, bool quic_close)
{
	int dropped = lost_close_client_send(peers);

	lost_close_client_close(peers, quic_close, dropped);
}

static void lost_close_resume(void)
{
	int ret;

	ret = loopback_set_packet_drop_ratio(0.0f);
	zassert_ok(ret, "Cannot stop dropping packets (%d)", ret);
}

/* Wait until the probes of count PTOs of the client are lost too. The PTO
 * period doubles with each, so the server acts on the closed stream well
 * before the client sends the next probe.
 */
static void lost_close_wait_for_ptos(struct reset_test_peers *peers, uint32_t count)
{
	struct quic_context *ctx;
	struct quic_endpoint *ep;

	ctx = quic_get_context(peers->client_sock);
	zassert_not_null(ctx, "No context for the client connection");
	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	zassert_not_null(ep, "No endpoint for the client connection");

	for (int i = 0; i < 500 && ep->recovery.pto_count < count; i++) {
		k_msleep(10);
	}

	zassert_true(ep->recovery.pto_count >= count, "PTO fired %u times",
		     ep->recovery.pto_count);
}

/* RFC 9000 ch. 3.1: in the Data Sent state "the endpoint only retransmits
 * stream data as necessary", until all of it is acknowledged in Data Recvd,
 * whether the application has closed the stream or not.
 */
static void lost_data_is_sent_after_close(const char *server, const char *client,
					  bool quic_close)
{
	struct reset_test_peers peers;
	char buf[sizeof(last_words) + 8];
	size_t received = 0U;
	bool fin = false;
	int ret;

	lost_close_connect(&peers, server, client);
	lost_close_client_stream(&peers, quic_close);
	lost_close_resume();

	for (int i = 0; i < 500 && !fin; i++) {
		ret = zsock_recv(peers.server_stream, &buf[received], sizeof(buf) - received,
				 ZSOCK_MSG_DONTWAIT);
		if (ret > 0) {
			received += ret;
			continue;
		}

		if (ret == 0) {
			fin = true;
			break;
		}

		zassert_equal(errno, EAGAIN, "Cannot receive on the server stream (%d)", errno);
		k_msleep(10);
	}

	zexpect_equal(received, sizeof(last_words), "%zu of %zu bytes arrived", received,
		      sizeof(last_words));
	zexpect_mem_equal(buf, last_words, MIN(received, sizeof(last_words)),
			  "Wrong data arrived");
	zassert_true(fin, "The lost FIN was not sent again");

	/* Everything is acknowledged in Data Recvd, and the stream released */
	wait_for_streams(1);

	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);
	wait_for_streams(0);

	reset_test_disconnect(&peers);
}

ZTEST(net_socket_quic, test_600_lost_stream_data_is_sent_after_close)
{
	lost_data_is_sent_after_close("127.0.0.1:54420", "127.0.0.1:19420", false);
}

ZTEST(net_socket_quic, test_601_lost_stream_data_is_sent_after_quic_stream_close)
{
	lost_data_is_sent_after_close("127.0.0.1:54421", "127.0.0.1:19421", true);
}

static int connection_count(void)
{
	struct test_config cfg = { 0 };

	quic_context_foreach(test_connection_cb, &cfg);

	return cfg.connection_count;
}

static void lost_close_client_connection(struct reset_test_peers *peers, bool quic_close)
{
	int ret;

	if (quic_close) {
		ret = quic_connection_close(peers->client_sock);
	} else {
		ret = zsock_close(peers->client_sock) < 0 ? -errno : 0;
	}

	peers->client_sock = -1;
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
}

/* RFC 9000 ch. 10.2: "A CONNECTION_CLOSE frame causes all streams to
 * immediately become closed". Closing the connection does not wait for the
 * streams that the application closed, whether it closed them before the
 * connection or after.
 */
static void connection_close_releases_closed_streams(const char *server, const char *client,
						     bool quic_close, bool stream_first)
{
	struct reset_test_peers peers;
	int dropped;
	int ret;

	lost_close_connect(&peers, server, client);

	if (stream_first) {
		lost_close_client_stream(&peers, false);

		/* The client stream waits for the ACKs, and the client
		 * connection for the stream.
		 */
		wait_for_streams(2);
		zassert_equal(connection_count(), 3, "%d connections", connection_count());

		/* No ACK can arrive while the packets are lost */
		lost_close_client_connection(&peers, quic_close);
	} else {
		dropped = lost_close_client_send(&peers);

		/* The open stream keeps the client connection */
		lost_close_client_connection(&peers, quic_close);
		zassert_equal(connection_count(), 3, "%d connections", connection_count());

		lost_close_client_close(&peers, false, dropped);
	}

	wait_for_streams(1);
	zassert_equal(connection_count(), 2, "The client connection was not released");

	lost_close_resume();

	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);
	ret = quic_connection_close(peers.server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);
	ret = quic_connection_close(peers.server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

ZTEST(net_socket_quic, test_602_connection_close_releases_closed_streams)
{
	connection_close_releases_closed_streams("127.0.0.1:54422", "127.0.0.1:19422",
						 true, true);
}

/* RFC 9000 ch. 3.5: "An endpoint that receives a STOP_SENDING frame MUST send
 * a RESET_STREAM frame if the stream is in the "Ready" or "Send" state. If
 * the stream is in the "Data Sent" state, the endpoint MAY defer sending the
 * RESET_STREAM frame until the packets containing outstanding data are
 * acknowledged or declared lost." After the reset, no STREAM frame is sent
 * (ch. 19.4), and the closed stream is not kept any longer.
 */
ZTEST(net_socket_quic, test_603_stop_sending_resets_a_closed_stream)
{
	struct reset_test_peers peers;
	uint64_t code = 0x77U;
	int ret;

	lost_close_connect(&peers, "127.0.0.1:54423", "127.0.0.1:19423");
	lost_close_client_stream(&peers, false);
	lost_close_wait_for_ptos(&peers, 2);
	lost_close_resume();

	/* The server asks the client to stop before the client resends */
	ret = zsock_setsockopt(peers.server_stream, ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_STOP_SENDING_CODE, &code, sizeof(code));
	zassert_ok(ret, "Cannot set the STOP_SENDING code (%d)", -errno);

	quic_test_reset_error_code = UINT64_MAX;

	ret = zsock_shutdown(peers.server_stream, ZSOCK_SHUT_RD);
	zassert_ok(ret, "Failed to shut the read half down (%d)", -errno);

	for (int i = 0; i < 100 && quic_test_reset_error_code != code; i++) {
		k_msleep(10);
	}

	zassert_equal(quic_test_reset_error_code, code,
		      "The closed stream sent no RESET_STREAM (code 0x%" PRIx64 ")",
		      quic_test_reset_error_code);

	wait_for_streams(1);

	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);
	wait_for_streams(0);

	reset_test_disconnect(&peers);
}

/* The streams that the application closed do not wait for ACKs that cannot
 * come any more once the peer closes the connection.
 */
ZTEST(net_socket_quic, test_604_peer_close_releases_closed_streams)
{
	struct reset_test_peers peers;
	int ret;

	lost_close_connect(&peers, "127.0.0.1:54424", "127.0.0.1:19424");
	lost_close_client_stream(&peers, false);
	lost_close_wait_for_ptos(&peers, 2);
	lost_close_resume();

	/* The server closes the connection before the client resends */
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);
	ret = quic_connection_close(peers.server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);

	wait_for_streams(0);

	ret = quic_connection_close(peers.client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(peers.server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

ZTEST(net_socket_quic, test_605_connection_zsock_close_releases_closed_streams)
{
	connection_close_releases_closed_streams("127.0.0.1:54425", "127.0.0.1:19425",
						 false, true);
}

ZTEST(net_socket_quic, test_606_stream_closed_after_connection_close_is_released)
{
	connection_close_releases_closed_streams("127.0.0.1:54426", "127.0.0.1:19426",
						 true, false);
}

ZTEST(net_socket_quic, test_607_stream_closed_after_connection_zsock_close_is_released)
{
	connection_close_releases_closed_streams("127.0.0.1:54427", "127.0.0.1:19427",
						 false, false);
}

ZTEST(net_socket_quic, test_567_handshake_payloads_that_ask_for_an_ack)
{
	static const uint8_t crypto[] = {
		QUIC_FRAME_TYPE_CRYPTO, 0x00, 0x01, 0xaa,
	};
	static const uint8_t padded_ping[] = {
		QUIC_FRAME_TYPE_PADDING, QUIC_FRAME_TYPE_PADDING, QUIC_FRAME_TYPE_PING,
	};
	static const uint8_t padding[] = {
		QUIC_FRAME_TYPE_PADDING, QUIC_FRAME_TYPE_PADDING,
	};
	static const uint8_t ack[] = {
		QUIC_FRAME_TYPE_ACK, 0x05, 0x00, 0x00, 0x00,
	};
	/* Two further ranges, each a gap and a length */
	static const uint8_t ack_then_crypto[] = {
		QUIC_FRAME_TYPE_ACK, 0x09, 0x00, 0x02, 0x00, 0x01, 0x00, 0x01, 0x00,
		QUIC_FRAME_TYPE_CRYPTO, 0x00, 0x01, 0xaa,
	};
	/* One further range and the three ECN counts, one of them two bytes */
	static const uint8_t ack_ecn_then_ping[] = {
		QUIC_FRAME_TYPE_ACK_ECN, 0x09, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x00, 0x40, 0x01, 0x00,
		QUIC_FRAME_TYPE_PING,
	};
	static const uint8_t ack_ecn[] = {
		QUIC_FRAME_TYPE_ACK_ECN, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	};
	static const uint8_t close[] = {
		QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT, 0x0a, 0x00, 0x00,
	};
	/* The range count says more than the payload holds */
	static const uint8_t short_ack[] = {
		QUIC_FRAME_TYPE_ACK, 0x05, 0x00, 0x04, 0x00, 0x01,
	};

	zexpect_true(quic_handshake_payload_is_ack_eliciting(crypto, sizeof(crypto)),
		     "CRYPTO asks for an acknowledgment");
	zexpect_true(quic_handshake_payload_is_ack_eliciting(padded_ping, sizeof(padded_ping)),
		     "PING after PADDING asks for an acknowledgment");
	zexpect_true(quic_handshake_payload_is_ack_eliciting(ack_then_crypto,
							     sizeof(ack_then_crypto)),
		     "CRYPTO after an ACK asks for an acknowledgment");
	zexpect_true(quic_handshake_payload_is_ack_eliciting(ack_ecn_then_ping,
							     sizeof(ack_ecn_then_ping)),
		     "PING after an ACK with ECN counts asks for an acknowledgment");

	zexpect_false(quic_handshake_payload_is_ack_eliciting(padding, sizeof(padding)),
		      "PADDING asks for no acknowledgment");
	zexpect_false(quic_handshake_payload_is_ack_eliciting(ack, sizeof(ack)),
		      "An ACK asks for no acknowledgment");
	zexpect_false(quic_handshake_payload_is_ack_eliciting(ack_ecn, sizeof(ack_ecn)),
		      "An ACK with ECN counts asks for no acknowledgment");
	zexpect_false(quic_handshake_payload_is_ack_eliciting(close, sizeof(close)),
		      "CONNECTION_CLOSE asks for no acknowledgment");
	zexpect_false(quic_handshake_payload_is_ack_eliciting(short_ack, sizeof(short_ack)),
		      "An ACK that is cut short asks for no acknowledgment");
	zexpect_false(quic_handshake_payload_is_ack_eliciting(crypto, 0),
		      "An empty payload asks for no acknowledgment");
}

ZTEST(net_socket_quic, test_574_handshake_ack_rides_on_a_reply)
{
	static const uint8_t ack_of_5[] = {
		QUIC_FRAME_TYPE_ACK, 0x05, 0x00, 0x00, 0x00,
	};
	/* Packet number 300 takes two bytes */
	static const uint8_t ack_of_300[] = {
		QUIC_FRAME_TYPE_ACK, 0x41, 0x2c, 0x00, 0x00, 0x00,
	};
	static const uint8_t tls_data[] = { 0x01, 0x02, 0x03, 0x04 };
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	uint8_t buf[16];
	size_t len;
	int ret;

	len = quic_take_handshake_ack(ep, QUIC_SECRET_LEVEL_INITIAL, buf, sizeof(buf));
	zassert_equal(len, 0, "An acknowledgment was written with none pending (%zu)", len);

	/* A pending acknowledgment is written once, at its own level */
	ep->handshake_ack[QUIC_SECRET_LEVEL_INITIAL].pkt_num = 5;
	ep->handshake_ack[QUIC_SECRET_LEVEL_INITIAL].pending = true;

	len = quic_take_handshake_ack(ep, QUIC_SECRET_LEVEL_HANDSHAKE, buf, sizeof(buf));
	zassert_equal(len, 0, "An acknowledgment was written at another level (%zu)", len);

	len = quic_take_handshake_ack(ep, QUIC_SECRET_LEVEL_INITIAL, buf, sizeof(buf));
	zassert_equal(len, sizeof(ack_of_5), "Unexpected ACK frame length %zu", len);
	zassert_mem_equal(buf, ack_of_5, sizeof(ack_of_5), "Unexpected ACK frame");

	len = quic_take_handshake_ack(ep, QUIC_SECRET_LEVEL_INITIAL, buf, sizeof(buf));
	zassert_equal(len, 0, "An acknowledgment was written twice (%zu)", len);

	/* One that does not fit stays pending, for a packet of its own */
	ep->handshake_ack[QUIC_SECRET_LEVEL_HANDSHAKE].pkt_num = 300;
	ep->handshake_ack[QUIC_SECRET_LEVEL_HANDSHAKE].pending = true;

	len = quic_take_handshake_ack(ep, QUIC_SECRET_LEVEL_HANDSHAKE, buf,
				      sizeof(ack_of_300) - 1);
	zassert_equal(len, 0, "An acknowledgment was written past the buffer (%zu)", len);
	zassert_true(ep->handshake_ack[QUIC_SECRET_LEVEL_HANDSHAKE].pending,
		     "An acknowledgment that did not fit was dropped");

	len = quic_take_handshake_ack(ep, QUIC_SECRET_LEVEL_HANDSHAKE, buf, sizeof(buf));
	zassert_equal(len, sizeof(ack_of_300), "Unexpected ACK frame length %zu", len);
	zassert_mem_equal(buf, ack_of_300, sizeof(ack_of_300), "Unexpected ACK frame");

	/* Packets with the 1-RTT keys are acknowledged on their own path */
	len = quic_take_handshake_ack(ep, QUIC_SECRET_LEVEL_APPLICATION, buf, sizeof(buf));
	zassert_equal(len, 0, "An acknowledgment was written at the 1-RTT level (%zu)", len);

	/* A reply that cannot be sent, here for want of keys, does not take
	 * the acknowledgment with it.
	 */
	ep->handshake_ack[QUIC_SECRET_LEVEL_INITIAL].pkt_num = 7;
	ep->handshake_ack[QUIC_SECRET_LEVEL_INITIAL].pending = true;
	ep->max_tx_payload_size = QUIC_DPLPMTUD_BASE_PLPMTU;

	ret = quic_tls_send_callback(ep, QUIC_SECRET_LEVEL_INITIAL, tls_data, sizeof(tls_data));
	zassert_true(ret < 0, "A reply without keys was sent (%d)", ret);
	zassert_true(ep->handshake_ack[QUIC_SECRET_LEVEL_INITIAL].pending,
		     "The acknowledgment was lost with a reply that was not sent");
}

ZTEST(net_socket_quic, test_568_handshake_packets_are_acknowledged)
{
	struct reset_test_peers peers;
	struct quic_endpoint *client_ep;
	struct quic_endpoint *server_ep;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54368", "127.0.0.1:19968");

	client_ep = quic_test_sock_endpoint(peers.client_sock);
	server_ep = quic_test_sock_endpoint(peers.server_conn);

	/* The handshake itself takes one Handshake packet from the client,
	 * its Finished. What it sent beyond that at this level is the
	 * acknowledgment of the Handshake packets of the server that it had
	 * nothing to answer with (RFC 9000 ch. 13.2.1).
	 */
	zexpect_true(client_ep->tx_pn.handshake >= 2,
		     "The client acknowledged no Handshake packet (%" PRIu64 " sent)",
		     client_ep->tx_pn.handshake);

	/* The server answered the Initial packet of the client with its
	 * ServerHello, which carries the acknowledgment: no packet of its
	 * own was spent on it.
	 */
	zexpect_equal(server_ep->tx_pn.initial, 1,
		      "The server sent %" PRIu64 " Initial packets", server_ep->tx_pn.initial);

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);

	ret = quic_connection_close(peers.server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);
	ret = quic_connection_close(peers.client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(peers.server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

ZTEST(net_socket_quic, test_576_crypto_data_is_split_across_packets)
{
	const enum quic_secret_level level = QUIC_SECRET_LEVEL_APPLICATION;
	/* A NewSessionTicket that one packet does not hold. An extension of
	 * a type that the receiver skips makes it this long.
	 */
	static uint8_t msg[1700];
	static uint8_t rx_buffer[sizeof(test_ep_a.crypto.rx_buffer)];
	struct reset_test_peers peers;
	struct quic_endpoint *client_ep;
	struct quic_endpoint *server_ep;
	uint32_t offset;
	uint64_t packets;
	size_t pos;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54376", "127.0.0.1:19976");

	client_ep = quic_test_sock_endpoint(peers.client_sock);
	server_ep = quic_test_sock_endpoint(peers.server_conn);

	/* What the server sent after the handshake has reached the client */
	for (int i = 0; i < 100; i++) {
		if (client_ep->crypto.stream[level].rx_offset ==
		    server_ep->crypto.stream[level].tx_offset) {
			break;
		}

		k_msleep(10);
	}

	offset = server_ep->crypto.stream[level].tx_offset;
	zassert_equal(client_ep->crypto.stream[level].rx_offset, offset,
		      "The client is at offset %u of %u",
		      client_ep->crypto.stream[level].rx_offset, offset);

	packets = server_ep->tx_pn.application;
	memcpy(rx_buffer, server_ep->crypto.rx_buffer, sizeof(rx_buffer));

	memset(msg, 0, sizeof(msg));
	msg[0] = TLS_HS_NEW_SESSION_TICKET;
	sys_put_be24(sizeof(msg) - 4U, &msg[1]);
	pos = 4U;
	sys_put_be32(3600U, &msg[pos]);		/* ticket_lifetime */
	pos += 8U;				/* and ticket_age_add */
	msg[pos++] = 1U;			/* ticket_nonce */
	msg[pos++] = 0x01;
	sys_put_be16(16U, &msg[pos]);		/* ticket */
	pos += 2U + 16U;
	sys_put_be16(sizeof(msg) - pos - 2U, &msg[pos]);	/* extensions */
	pos += 2U;
	sys_put_be16(0xfafaU, &msg[pos]);	/* RFC 8701 GREASE type */
	sys_put_be16(sizeof(msg) - pos - 4U, &msg[pos + 2U]);

	ret = quic_tls_send_callback(server_ep, level, msg, sizeof(msg));
	zassert_ok(ret, "Failed to send the message (%d)", ret);

	zexpect_equal(server_ep->crypto.stream[level].tx_offset, offset + sizeof(msg),
		      "The server is at offset %u", server_ep->crypto.stream[level].tx_offset);
	zexpect_true(server_ep->tx_pn.application - packets >= 2,
		     "The message went out in %" PRIu64 " packets",
		     server_ep->tx_pn.application - packets);
	zexpect_mem_equal(server_ep->crypto.rx_buffer, rx_buffer, sizeof(rx_buffer),
			  "The message was written past the TX buffer");

	/* The client has put the parts together again */
	for (int i = 0; i < 100; i++) {
		if (client_ep->crypto.stream[level].rx_offset == offset + sizeof(msg)) {
			break;
		}

		k_msleep(10);
	}

	zexpect_equal(client_ep->crypto.stream[level].rx_offset, offset + sizeof(msg),
		      "The client is at offset %u", client_ep->crypto.stream[level].rx_offset);
	zexpect_false(client_ep->recovery.closing, "The client closed the connection");

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);

	ret = quic_connection_close(peers.server_conn);
	zassert_ok(ret, "Failed to close the server connection (%d)", ret);
	ret = quic_connection_close(peers.client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(peers.server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

/* Open a server whose certificate an intermediate CA signed and a client
 * that trusts the CA above that one only, and open a stream of the client,
 * which runs the handshake. The server sends the certificate of the
 * intermediate CA along with its own when asked to.
 */
static int open_stream_to_chain_server(int *server_sock, int *client_sock, const char *server,
				       const char *client, bool send_intermediate)
{
	static const char * const alpn_list[] = {
		"test-quic",
		NULL
	};
	sec_tag_t server_sec_tags[] = {
		CHAIN_SERVER_CERTIFICATE_TAG,
	};
	sec_tag_t client_sec_tags[] = {
		CA_CERTIFICATE_TAG,
	};
	sec_tag_t intermediate = INTERMEDIATE_CERTIFICATE_TAG;
	struct net_sockaddr_storage server_addr;
	struct net_sockaddr_storage client_addr;
	bool ok;
	int ret;

	ok = net_ipaddr_parse(server, strlen(server), (struct net_sockaddr *)&server_addr);
	zassert_true(ok, "Failed to parse server address %s", server);
	ok = net_ipaddr_parse(client, strlen(client), (struct net_sockaddr *)&client_addr);
	zassert_true(ok, "Failed to parse client address %s", client);

	prepare_quic_socket(server_sock, NULL, (const struct net_sockaddr *)&server_addr);
	setup_quic_certs(*server_sock, server_sec_tags, ARRAY_SIZE(server_sec_tags));
	setup_alpn(*server_sock, alpn_list, ARRAY_SIZE(alpn_list));

	if (send_intermediate) {
		ret = zsock_setsockopt(*server_sock, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_CERT_CHAIN_ADD,
				       &intermediate, sizeof(intermediate));
		zassert_ok(ret, "Failed to add the intermediate certificate (%d)", -errno);
	}

	prepare_quic_socket(client_sock, (const struct net_sockaddr *)&server_addr,
			    (const struct net_sockaddr *)&client_addr);
	setup_quic_certs(*client_sock, client_sec_tags, ARRAY_SIZE(client_sec_tags));
	setup_alpn(*client_sock, alpn_list, ARRAY_SIZE(alpn_list));

	return quic_stream_open(*client_sock, QUIC_STREAM_CLIENT, QUIC_STREAM_BIDIRECTIONAL, 0);
}

ZTEST(net_socket_quic, test_569_server_certificate_chain_is_verified)
{
	int server_sock;
	int client_sock;
	int stream;
	int ret;

	/* The certificate of the intermediate CA comes with the one of the
	 * server, and leads from it to the CA that the client trusts.
	 */
	stream = open_stream_to_chain_server(&server_sock, &client_sock, "127.0.0.1:54369",
					     "127.0.0.1:19969", true);
	zassert_true(stream >= 0, "Handshake with a certificate chain failed (%d)", stream);

	ret = zsock_close(stream);
	zassert_ok(ret, "Failed to close the stream (%d)", -errno);
	ret = quic_connection_close(client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);

	/* Without it nothing leads there, and the handshake fails */
	stream = open_stream_to_chain_server(&server_sock, &client_sock, "127.0.0.1:54370",
					     "127.0.0.1:19970", false);
	zassert_true(stream < 0, "Handshake passed without the intermediate certificate");

	ret = quic_connection_close(client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

ZTEST(net_socket_quic, test_570_reconnect_after_a_failed_handshake)
{
	int bad_server;
	int good_server;
	int client_sock;
	int stream;
	int ret;

	/* The handshake with a server that sends no intermediate certificate
	 * fails. A connection opened right after it, to a server that does,
	 * is not disturbed by what is left of the first one.
	 */
	stream = open_stream_to_chain_server(&bad_server, &client_sock, "127.0.0.1:54371",
					     "127.0.0.1:19971", false);
	zassert_true(stream < 0, "Handshake passed without the intermediate certificate");

	ret = quic_connection_close(client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);

	stream = open_stream_to_chain_server(&good_server, &client_sock, "127.0.0.1:54372",
					     "127.0.0.1:19972", true);
	zassert_true(stream >= 0, "Handshake after a failed one failed (%d)", stream);

	ret = zsock_close(stream);
	zassert_ok(ret, "Failed to close the stream (%d)", -errno);
	ret = quic_connection_close(client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(good_server);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
	ret = quic_connection_close(bad_server);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

ZTEST(net_socket_quic, test_575_failed_connection_is_over_with_its_socket_open)
{
	struct zsock_pollfd pfd = {
		.events = ZSOCK_POLLIN,
	};
	struct test_config cfg;
	int server_sock;
	int client_sock;
	int stream;
	int ret;

	stream = open_stream_to_chain_server(&server_sock, &client_sock, "127.0.0.1:54375",
					     "127.0.0.1:19975", false);
	zassert_true(stream < 0, "Handshake passed without the intermediate certificate");

	/* The connection is over although the application has not closed its
	 * socket: the endpoints of both ends are released, which leaves the
	 * one of the listening socket, and the socket of the client hangs up.
	 */
	for (int i = 0; i < 100; i++) {
		memset(&cfg, 0, sizeof(cfg));
		quic_endpoint_foreach(test_endpoint_cb, &cfg);
		if (cfg.endpoint_count == 1) {
			break;
		}

		k_msleep(10);
	}

	zassert_equal(cfg.endpoint_count, 1, "%d endpoints after a failed handshake",
		      cfg.endpoint_count);

	pfd.fd = client_sock;
	ret = zsock_poll(&pfd, 1, 0);
	zassert_true(ret > 0 && (pfd.revents & ZSOCK_POLLHUP) != 0,
		     "The failed connection did not hang up (revents 0x%x)", pfd.revents);

	ret = quic_connection_close(client_sock);
	zassert_ok(ret, "Failed to close the client connection (%d)", ret);
	ret = quic_connection_close(server_sock);
	zassert_ok(ret, "Failed to close the server socket (%d)", ret);
}

ZTEST(net_socket_quic, test_590_deferred_crypto_is_sent_as_it_was)
{
#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
	static const uint8_t dcid[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 };
	static uint8_t plaintext[CONFIG_QUIC_TX_BUFFER_SIZE];
	static uint8_t packet[CONFIG_QUIC_TX_BUFFER_SIZE];
	static uint8_t msg[200];
	/* The frame type, the offset and a length of two bytes */
	const uint8_t frame_header[] = {
		QUIC_FRAME_TYPE_CRYPTO, 0x00, 0x40, sizeof(msg),
	};
	struct quic_endpoint *client_ep = reset_test_ep(&test_ep_a);
	struct quic_endpoint *server_ep = reset_test_ep(&test_ep_b);
	struct quic_decrypted_packet decrypted;
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};
	struct net_sockaddr_in server_addr = addr;
	net_socklen_t addrlen = sizeof(addr);
	struct zsock_pollfd pfd = { .events = ZSOCK_POLLIN };
	size_t pos;
	ssize_t len;
	int ret;

	memset(msg, 0xa5, sizeof(msg));

	pfd.fd = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(pfd.fd >= 0, "Cannot create a socket (%d)", -errno);
	ret = zsock_bind(pfd.fd, (struct net_sockaddr *)&addr, sizeof(addr));
	zassert_ok(ret, "Cannot bind (%d)", -errno);

	/* An endpoint of a server that has received nothing to send against */
	server_ep->sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(server_ep->sock >= 0, "Cannot create a socket (%d)", -errno);
	ret = zsock_bind(server_ep->sock, (struct net_sockaddr *)&server_addr,
			 sizeof(server_addr));
	zassert_ok(ret, "Cannot bind (%d)", -errno);

	ret = zsock_getsockname(pfd.fd, (struct net_sockaddr *)&addr, &addrlen);
	zassert_ok(ret, "Cannot get the bound address (%d)", -errno);

	memcpy(&server_ep->remote_addr, &addr, sizeof(addr));
	server_ep->is_server = true;
	server_ep->parent = client_ep;
	server_ep->peer_cid_len = sizeof(dcid);
	server_ep->my_cid_len = sizeof(dcid);
	server_ep->max_tx_payload_size = 1200;

	zassert_true(quic_conn_init_setup(client_ep, dcid, sizeof(dcid)),
		     "Failed to set up the client keys");
	zassert_true(quic_conn_init_setup(server_ep, dcid, sizeof(dcid)),
		     "Failed to set up the server keys");

	ret = quic_tls_send_callback(server_ep, QUIC_SECRET_LEVEL_INITIAL, msg, sizeof(msg));
	zexpect_ok(ret, "The message was not queued (%d)", ret);
	zexpect_equal(server_ep->anti_amplification.bytes_sent, 0,
		      "The message was sent past the budget");
	zexpect_equal(zsock_poll(&pfd, 1, 100), 0, "A datagram was sent past the budget");

	/* With something received, the message goes out */
	quic_endpoint_note_unvalidated_rx(server_ep, 1200);
	ret = quic_flush_deferred_crypto(server_ep);
	zexpect_ok(ret, "The queued message was not sent (%d)", ret);
	zexpect_true(server_ep->anti_amplification.bytes_sent > 0,
		     "The sent message was not counted");

	ret = zsock_poll(&pfd, 1, 1000);
	zassert_equal(ret, 1, "No datagram was received (%d)", ret);
	len = zsock_recv(pfd.fd, packet, sizeof(packet), ZSOCK_MSG_DONTWAIT);
	zassert_true(len > 0, "No datagram was received (%d)", -errno);

	/* The first byte, the version, both connection IDs with their
	 * lengths, the empty token and the Length field are ahead of the
	 * packet number.
	 */
	pos = 1U + 4U + 2U * (1U + sizeof(dcid)) + 1U;
	pos += 1U << (packet[pos] >> 6);

	ret = quic_decrypt_packet(client_ep, packet, len, pos, QUIC_PACKET_TYPE_INITIAL,
				  plaintext, sizeof(plaintext), &decrypted);
	zassert_ok(ret, "Failed to decrypt the packet (%d)", ret);

	zexpect_equal(decrypted.payload_len, sizeof(frame_header) + sizeof(msg),
		      "Unexpected payload length %zu", decrypted.payload_len);
	zexpect_mem_equal(decrypted.payload, frame_header, sizeof(frame_header),
			  "The packet does not start with the CRYPTO frame");
	zexpect_mem_equal(&decrypted.payload[sizeof(frame_header)], msg, sizeof(msg),
			  "The message was changed");

	k_work_cancel_delayable(&server_ep->recovery.pto_work);
	quic_crypto_context_destroy(&client_ep->crypto.initial);
	quic_crypto_context_destroy(&server_ep->crypto.initial);
	(void)zsock_close(server_ep->sock);
	server_ep->sock = -1;
	(void)zsock_close(pfd.fd);
#else
	ztest_test_skip();
#endif
}

/* Hand a payload with one RESET_STREAM frame to the frame parser */
static int reset_stream_for(struct quic_endpoint *ep, uint8_t stream_id,
			    uint8_t error_code, uint64_t final_size)
{
	uint8_t payload[3 + 8] = {
		QUIC_FRAME_TYPE_RESET_STREAM,
		stream_id,
		error_code,
	};
	bool ack_only = false;
	int len;

	len = quic_put_varint(&payload[3], sizeof(payload) - 3, final_size);
	__ASSERT_NO_MSG(len > 0);
	len += 3;

	return handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					  payload, len, len, &ack_only);
}

ZTEST(net_socket_quic, test_592_peer_reset_stream_reads_as_error)
{
	/* The stream states are private to the stack, so the test stream
	 * starts in a state of its own. A frame that is handled moves it on.
	 */
	static const struct smf_state test_stream_state =
		SMF_CREATE_STATE(NULL, NULL, NULL, NULL, NULL);
	static struct quic_stream test_stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const uint8_t data[] = { 'a', 'b', 'c' };
	uint8_t resets[4 * 15]; /* Stream IDs 5 to 61 fit a one-byte varint */
	struct quic_context *ctx;
	bool ack_only = false;
	uint8_t buf[8];
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54355");

	/* As a client, with data from the peer waiting to be read on a
	 * bidirectional stream of the server.
	 */
	ep->is_server = false;
	ep->rx_fc.max_data = 1024;
	ep->rx_sl.max_bidi = 4; /* Streams 1 to 13 of the server */
	link_test_stream(&test_stream, ctx, ep, 1);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	ret = quic_stream_receive_data(&test_stream, 0, data, sizeof(data), false);
	zassert_ok(ret, "Cannot queue received data (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, sizeof(data),
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);

	/* A RESET_STREAM for a stream of ours that was never opened is a
	 * connection error, as a STREAM or a STOP_SENDING frame for it is
	 * (RFC 9000 ch. 19.5, 19.8). The parser drops a reference when it
	 * gives up on the connection.
	 */
	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);
	ret = reset_stream_for(ep, 0, 0x3f, 0);
	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	zassert_equal(ret, -EPROTO,
		      "RESET_STREAM for a stream never opened must close the connection (%d)",
		      ret);

	/* A final size below the data received is a connection error, as is
	 * one beyond the flow control limit of the stream (RFC 9000 ch. 4.5).
	 * The parser gives back the reference it takes.
	 */
	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 1, 0x3f, sizeof(data) - 1);
	zassert_equal(ret, -EPROTO,
		      "RESET_STREAM below the received data must close the connection (%d)",
		      ret);
	zassert_equal(atomic_get(&test_stream.peer_reset_received), 0,
		      "Stream was reset by a bad RESET_STREAM");

	test_stream.local_max_data = 8;
	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 1, 0x3f, 0x3f);
	zassert_equal(ret, -EPROTO,
		      "RESET_STREAM beyond the stream limit must close the connection (%d)",
		      ret);
	zassert_equal(atomic_get(&test_stream.peer_reset_received), 0,
		      "Stream was reset by a bad RESET_STREAM");

	/* A valid one is kept, with the error code and the final size of the
	 * frame, and the bytes up to its final size that never arrived count
	 * as received and are handed back as credit at once.
	 */
	test_stream.local_max_data = 0x3f;
	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 1, 0x3f, 10);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(atomic_get(&test_stream.peer_reset_received), 1,
		      "Stream was not marked as reset");
	zassert_equal(test_stream.peer_reset_error_code, 0x3f,
		      "Error code 0x%" PRIx64 " kept", test_stream.peer_reset_error_code);
	zassert_equal(test_stream.peer_final_size, 10,
		      "Final size %" PRIu64 " kept", test_stream.peer_final_size);
	zassert_equal(test_stream.highest_offset_received, 10,
		      "Received up to %" PRIu64, test_stream.highest_offset_received);
	zassert_equal(ep->rx_fc.bytes_received, 10,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);
	zassert_equal(ep->rx_fc.max_data, 1024 + 10 - sizeof(data),
		      "Connection credit %" PRIu64, ep->rx_fc.max_data);

	/* A repeat of the frame, which the peer sends until it is
	 * acknowledged, counts nothing twice.
	 */
	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 1, 0x3f, 10);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 10,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);
	zassert_equal(ep->rx_fc.max_data, 1024 + 10 - sizeof(data),
		      "Connection credit %" PRIu64 " after a repeated reset", ep->rx_fc.max_data);

	/* The data received before the reset is still read, then the reset
	 * is reported as an error, not as the end of a complete stream.
	 */
	ret = quic_stream_recv(&test_stream, buf, sizeof(buf), 0);
	zassert_equal(ret, sizeof(data), "Expected the data before the reset (%d)", ret);
	zassert_mem_equal(buf, data, sizeof(data), "Data mismatch");

	ret = quic_stream_recv(&test_stream, buf, sizeof(buf), 0);
	zassert_equal(ret, -1, "Expected an error for a reset stream (%d)", ret);
	zassert_equal(errno, ECONNRESET, "Expected ECONNRESET for a reset stream (%d)", errno);

	ret = quic_stream_recv(&test_stream, buf, sizeof(buf), 0);
	zassert_equal(ret, -1, "The reset must be reported again (%d)", ret);
	zassert_equal(errno, ECONNRESET, "Expected ECONNRESET again (%d)", errno);

	unlink_test_stream(&test_stream, ctx);

	/* Once the final size is known, as a FIN makes it, data beyond it and
	 * a RESET_STREAM with another final size are connection errors; one
	 * with the same final size is fine (RFC 9000 ch. 4.5).
	 */
	link_test_stream(&test_stream, ctx, ep, 5);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	ret = quic_stream_receive_data(&test_stream, 0, data, sizeof(data), false);
	zassert_ok(ret, "Cannot queue received data (%d)", ret);
	test_stream.peer_final_size = sizeof(data);
	test_stream.final_size_known = true;

	ret = quic_stream_receive_data(&test_stream, sizeof(data), data, 1, false);
	zassert_equal(ret, -EPROTO, "Data beyond the final size must close the connection (%d)",
		      ret);

	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 5, 0x3f, sizeof(data) + 1);
	zassert_equal(ret, -EPROTO,
		      "RESET_STREAM changing the final size must close the connection (%d)",
		      ret);
	zassert_equal(atomic_get(&test_stream.peer_reset_received), 0,
		      "Stream was reset by a bad RESET_STREAM");

	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 5, 0x3f, sizeof(data));
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(atomic_get(&test_stream.peer_reset_received), 1,
		      "Stream was not marked as reset");

	/* Data beyond the final size is an error also once the reset closed
	 * the read half, where other data is discarded.
	 */
	ret = quic_stream_receive_data(&test_stream, sizeof(data), data, 1, false);
	zassert_equal(ret, -EPROTO, "Data beyond the final size must close the connection (%d)",
		      ret);

	unlink_test_stream(&test_stream, ctx);

	/* A FIN below the data received already is an error (RFC 9000 ch. 4.5) */
	link_test_stream(&test_stream, ctx, ep, 9);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	ret = quic_stream_receive_data(&test_stream, 0, data, sizeof(data), false);
	zassert_ok(ret, "Cannot queue received data (%d)", ret);
	ret = quic_stream_receive_data(&test_stream, 1, data, 0, true);
	zassert_equal(ret, -EPROTO, "A FIN below the data received must close the connection (%d)",
		      ret);
	unlink_test_stream(&test_stream, ctx);

	/* A FIN that changes a final size known already is an error, also when
	 * it is not below the data received (RFC 9000 ch. 4.5).
	 */
	link_test_stream(&test_stream, ctx, ep, 9);
	smf_set_initial(SMF_CTX(&test_stream.state.ctx), &test_stream_state);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	ret = quic_stream_receive_data(&test_stream, 0, data, sizeof(data), false);
	zassert_ok(ret, "Cannot queue received data (%d)", ret);
	test_stream.peer_final_size = sizeof(data) + 2;
	test_stream.final_size_known = true;
	ret = quic_stream_receive_data(&test_stream, sizeof(data), data, 1, true);
	zassert_equal(ret, -EPROTO, "A FIN changing the final size must close the connection (%d)",
		      ret);
	unlink_test_stream(&test_stream, ctx);

	/* The final size of a FIN is kept also when the read half is shut
	 * down and the data is discarded.
	 */
	link_test_stream(&test_stream, ctx, ep, 5);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	test_stream.read_closed = true;
	ret = quic_stream_receive_data(&test_stream, 0, data, sizeof(data), true);
	zassert_ok(ret, "Cannot discard received data (%d)", ret);

	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 5, 0x3f, sizeof(data) + 1);
	zassert_equal(ret, -EPROTO,
		      "RESET_STREAM changing the final size must close the connection (%d)",
		      ret);

	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 5, 0x3f, sizeof(data));
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	unlink_test_stream(&test_stream, ctx);

	/* Data held behind a gap is never read either: a reset credits back
	 * everything past the contiguous data, and charges what never came.
	 */
	ep->rx_fc.max_data = 1024;
	ep->rx_fc.bytes_received = 0;
	link_test_stream(&test_stream, ctx, ep, 13);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	ret = quic_stream_receive_data(&test_stream, 10, data, sizeof(data), false);
	zassert_equal(ret, -EAGAIN, "Data behind a gap was not held back (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 10 + sizeof(data),
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);

	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 13, 0x3f, 20);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 20,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);
	zassert_equal(ep->rx_fc.max_data, 1024 + 20,
		      "Connection credit %" PRIu64, ep->rx_fc.max_data);
	zassert_equal(test_stream.rx_buf.ooo_count, 0, "Data behind the gap was kept");
	ret = quic_stream_recv(&test_stream, buf, sizeof(buf), 0);
	zassert_equal(ret, -1, "Expected an error for a reset stream (%d)", ret);
	zassert_equal(errno, ECONNRESET, "Expected ECONNRESET for a reset stream (%d)", errno);
	unlink_test_stream(&test_stream, ctx);

	/* A reset is the first word of a stream the peer never sent data on:
	 * its final size is held to the limits of such a stream, then the
	 * stream counts as opened, with its slot free again at once, and the
	 * final size as received and read, so that a frame for it is late
	 * and the credit returns.
	 */
	ep->rx_sl.max_bidi = 8;
	ep->rx_fc.bytes_received = 0;
	ep->rx_fc.max_data = 4 * CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE;
	ret = reset_stream_for(ep, 1, 0x3f, CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE + 1);
	zassert_equal(ret, -EPROTO,
		      "RESET_STREAM beyond the stream limit must close the connection (%d)",
		      ret);
	zassert_false(stream_seq_was_opened(&ep->rx_sl.opened_bidi, 0),
		      "A bad RESET_STREAM opened the stream");

	ep->rx_fc.max_data = 1024;
	ret = reset_stream_for(ep, 1, 0x3f, 20);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_true(stream_seq_was_opened(&ep->rx_sl.opened_bidi, 0),
		     "The reset stream does not count as opened");
	zassert_equal(ep->rx_sl.max_bidi, 9, "The slot of the reset stream is not free again");
	zassert_equal(ep->rx_fc.bytes_received, 20,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);
	zassert_equal(ep->rx_fc.max_data, 1024 + 20, "Connection credit %" PRIu64,
		      ep->rx_fc.max_data);

	/* The MAX_DATA and MAX_STREAMS such a reset draws come out of the
	 * reply budget of the payload: a payload full of them opens the
	 * streams, but replies no more than the budget allows.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(resets); i += 4) {
		resets[i] = QUIC_FRAME_TYPE_RESET_STREAM;
		resets[i + 1] = 5 + i; /* Stream 5, 9, 13, ... */
		resets[i + 2] = 0x3f;
		resets[i + 3] = 1;
	}

	quic_test_reply_budget_spent = 0;
	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, resets,
					 sizeof(resets), sizeof(resets), &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_sl.max_bidi, 9 + ARRAY_SIZE(resets) / 4,
		      "Stream limit %" PRIu64 " after the resets", ep->rx_sl.max_bidi);
	zassert_equal(quic_test_reply_budget_spent, CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD,
		      "Expected replies to stop at %d, got %u",
		      CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD, quic_test_reply_budget_spent);
	zassert_true(ARRAY_SIZE(resets) / 2 > CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD,
		     "Test payload must draw more replies than the budget allows");
	zassert_false(ep->rx_sl.max_bidi_pending,
		      "The limit raised past the budget was not told after the payload");

	/* The MAX_STREAMS replies stop at the budget by themselves: resets
	 * with a final size of zero, on unidirectional streams, return no
	 * credit and draw no MAX_DATA.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(resets); i += 4) {
		resets[i + 1] = 3 + i; /* Stream 3, 7, 11, ... */
		resets[i + 3] = 0;
	}

	ep->rx_sl.max_uni = ARRAY_SIZE(resets) / 4;
	ep->rx_fc.max_data_sent = ep->rx_fc.max_data;
	quic_test_reply_budget_spent = 0;
	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, resets,
					 sizeof(resets), sizeof(resets), &ack_only);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_sl.max_uni, 2 * ARRAY_SIZE(resets) / 4,
		      "Stream limit %" PRIu64 " after the resets", ep->rx_sl.max_uni);
	zassert_equal(quic_test_reply_budget_spent, CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD,
		      "Expected MAX_STREAMS replies to stop at %d, got %u",
		      CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD, quic_test_reply_budget_spent);
	zassert_true(ARRAY_SIZE(resets) / 4 > CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD,
		     "Test payload must draw more MAX_STREAMS than the budget allows");
	zassert_false(ep->rx_sl.max_uni_pending,
		      "The limit raised past the budget was not told after the payload");

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

static const struct smf_state ooo_fin_test_state =
	SMF_CREATE_STATE(NULL, NULL, NULL, NULL, NULL);

ZTEST(net_socket_quic, test_609_held_back_fin_ends_the_stream)
{
	static struct quic_stream test_stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const uint8_t data[] = "abcdefghij";
	struct quic_context *ctx;
	uint8_t buf[16];
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54356");

	/* As a client, on a bidirectional stream of the server */
	ep->is_server = false;
	ep->rx_fc.max_data = 1024;
	link_test_stream(&test_stream, ctx, ep, 1);
	smf_set_initial(SMF_CTX(&test_stream.state.ctx), &ooo_fin_test_state);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;

	/* The end of the stream, with the FIN, arrives first and is held
	 * back. The application sees nothing yet.
	 */
	ret = quic_stream_receive_data(&test_stream, 5, &data[5], 5, true);
	zassert_equal(ret, -EAGAIN, "Out of order data was not held back (%d)", ret);
	zexpect_false(test_stream.rx_buf.fin_received, "End of stream before the data");
	ret = quic_stream_recv(&test_stream, buf, sizeof(buf), 0);
	zexpect_true(ret == -1 && errno == EAGAIN,
		     "Read %d (errno %d) before the gap is filled", ret, errno);

	/* Once the gap is filled, all of the data is read and then the end
	 * of the stream, which the FIN of the held back data gave.
	 */
	ret = quic_stream_receive_data(&test_stream, 0, data, 5, false);
	zassert_ok(ret, "Cannot queue received data (%d)", ret);
	zexpect_true(test_stream.rx_buf.fin_received, "The FIN of held back data was lost");

	ret = quic_stream_recv(&test_stream, buf, sizeof(buf), 0);
	zexpect_equal(ret, 10, "Read %d bytes", ret);
	zexpect_mem_equal(buf, data, 10, "Data read out of order");
	ret = quic_stream_recv(&test_stream, buf, sizeof(buf), 0);
	zexpect_equal(ret, 0, "End of stream not read (%d)", ret);

	unlink_test_stream(&test_stream, ctx);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

/* Read exactly len bytes from a stream */
static void recv_exactly(int fd, size_t len)
{
	uint8_t buf[32];
	size_t total = 0;
	int ret;

	while (total < len) {
		wait_for_revents(fd, ZSOCK_POLLIN, "the data");
		ret = zsock_recv(fd, buf, MIN(sizeof(buf), len - total), 0);
		zassert_true(ret > 0, "Failed to receive (%d)", -errno);
		total += ret;
	}
}

struct stream_lookup {
	uint64_t id;
	bool is_server;
	struct quic_stream *stream;
};

static void stream_lookup_cb(struct quic_stream *stream, void *user_data)
{
	struct stream_lookup *lookup = user_data;

	if (stream->id == lookup->id && stream->ep != NULL &&
	    stream->ep->is_server == lookup->is_server) {
		lookup->stream = stream;
	}
}

/* The stream with the given id at the server or the client end */
static struct quic_stream *find_stream(uint64_t id, bool is_server)
{
	struct stream_lookup lookup = {
		.id = id,
		.is_server = is_server,
	};

	quic_stream_foreach(stream_lookup_cb, &lookup);
	zassert_not_null(lookup.stream, "Stream %" PRIu64 " not found", id);

	return lookup.stream;
}

/* Streams closed unread give their share of the connection window back:
 * the client sends several windows of data on streams that the server
 * closes without a read, and never runs into the window.
 */
ZTEST(net_socket_quic, test_596_streams_closed_unread_return_credit)
{
	static const uint8_t data[1000];
	const int rounds = 5 * CONFIG_QUIC_INITIAL_MAX_DATA / sizeof(data);
	struct reset_test_peers peers;
	struct quic_endpoint *ep;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54377", "127.0.0.1:19977");

	ep = quic_test_sock_endpoint(peers.server_conn);
	zassert_not_null(ep, "No endpoint for the server connection");

	for (int round = 0; round < rounds; round++) {
		struct quic_stream *stream;
		size_t len = sizeof(data);

		if (round == 0) {
			/* The stream of the connect carries one byte already */
			len--;
		} else {
			/* A stream can be opened as the server releases one */
			wait_for_revents(peers.client_sock, ZSOCK_POLLOUT, "a stream to open");
			peers.client_stream = quic_stream_open(peers.client_sock,
							       QUIC_STREAM_CLIENT,
							       QUIC_STREAM_BIDIRECTIONAL, 0);
			zassert_true(peers.client_stream >= 0,
				     "Round %d: failed to open a client stream (%d)", round,
				     peers.client_stream);
		}

		ret = quic_test_send_all(peers.client_stream, data, len);
		zassert_ok(ret, "Round %d: failed to send on the client stream (%d)", round, ret);

		if (round > 0) {
			wait_for_revents(peers.server_conn, ZSOCK_POLLIN, "the stream");
			peers.server_stream = zsock_accept(peers.server_conn, NULL, NULL);
			zassert_true(peers.server_stream >= 0,
				     "Round %d: failed to accept the stream (%d)", round, -errno);
		}

		stream = find_stream(4 * round, true);
		for (int i = 0; i < 100 && stream->highest_offset_received < sizeof(data); i++) {
			k_msleep(10);
		}

		zassert_equal(stream->highest_offset_received, sizeof(data),
			      "Round %d: %" PRIu64 " bytes reached the server", round,
			      stream->highest_offset_received);

		/* The window announced for the streams closed so far is ahead
		 * of the client, which did not have to ask for it.
		 */
		zassert_true(ep->rx_fc.bytes_received <= ep->rx_fc.max_data_sent,
			     "Round %d: %" PRIu64 " bytes received, window announced %" PRIu64,
			     round, ep->rx_fc.bytes_received, ep->rx_fc.max_data_sent);

		ret = zsock_close(peers.server_stream);
		zassert_ok(ret, "Round %d: failed to close the server stream (%d)", round, -errno);
		ret = zsock_close(peers.client_stream);
		zassert_ok(ret, "Round %d: failed to close the client stream (%d)", round, -errno);
	}

	reset_test_disconnect(&peers);
}

ZTEST(net_socket_quic, test_571_reset_stream_carries_final_size)
{
	/* Stream 0, error code 0x3f and a final size of one byte */
	static const uint8_t short_reset[] = {
		QUIC_FRAME_TYPE_RESET_STREAM, 0x00, 0x3f, 0x01,
	};
	struct reset_test_peers peers;
	struct quic_peer_close close;
	struct quic_stream *stream;
	const uint8_t data[] = "a few more bytes";
	uint64_t code = 0x10c;
	int ret;

	reset_test_connect(&peers, "127.0.0.1:54356", "127.0.0.1:19956");

	ret = quic_test_send_all(peers.client_stream, data, sizeof(data));
	zassert_ok(ret, "Failed to send on the client stream (%d)", ret);
	recv_exactly(peers.server_stream, 1 + sizeof(data));

	/* The server asks the client to stop sending. The client answers
	 * with a RESET_STREAM that carries the code and, as the final size,
	 * the number of bytes it sent on the stream.
	 */
	ret = zsock_setsockopt(peers.server_stream, ZSOCK_SOL_QUIC,
			       ZSOCK_QUIC_SO_STOP_SENDING_CODE, &code, sizeof(code));
	zassert_ok(ret, "Failed to set the STOP_SENDING code (%d)", -errno);

	ret = zsock_shutdown(peers.server_stream, ZSOCK_SHUT_RD);
	zassert_ok(ret, "Failed to shut the read half down (%d)", -errno);

	wait_for_revents(peers.server_stream, ZSOCK_POLLIN | ZSOCK_POLLHUP, "the reset");

	stream = find_stream(0, true);
	zassert_equal(atomic_get(&stream->peer_reset_received), 1,
		      "The server stream was not reset");
	zassert_equal(stream->peer_reset_error_code, code,
		      "RESET_STREAM with error code 0x%" PRIx64, stream->peer_reset_error_code);
	zassert_equal(stream->peer_final_size, 1 + sizeof(data),
		      "RESET_STREAM with final size %" PRIu64 ", expected %zu",
		      stream->peer_final_size, 1 + sizeof(data));

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);

	reset_test_disconnect(&peers);

	/* A RESET_STREAM with a final size below the data sent before it
	 * closes the connection with FINAL_SIZE_ERROR, and not with the flow
	 * control error that a final size is held to as well (RFC 9000
	 * ch. 4.5). The client reads how the server closed.
	 */
	reset_test_connect(&peers, "127.0.0.1:54362", "127.0.0.1:19964");

	ret = quic_test_send_all(peers.client_stream, data, sizeof(data));
	zassert_ok(ret, "Failed to send on the client stream (%d)", ret);
	recv_exactly(peers.server_stream, 1 + sizeof(data));

	stream = find_stream(0, false);
	zassert_not_null(stream->ep, "The client stream has no endpoint");
	ret = quic_send_packet(stream->ep, QUIC_SECRET_LEVEL_APPLICATION, short_reset,
			       sizeof(short_reset));
	zassert_ok(ret, "Failed to send the RESET_STREAM (%d)", ret);

	wait_for_peer_close(peers.client_sock, &close);
	zassert_false(close.application, "Expected a transport close");
	zassert_equal(close.error_code, QUIC_ERROR_FINAL_SIZE_ERROR,
		      "Closed with error code 0x%" PRIx64, close.error_code);

	ret = zsock_close(peers.client_stream);
	zassert_ok(ret, "Failed to close the client stream (%d)", -errno);
	ret = zsock_close(peers.server_stream);
	zassert_ok(ret, "Failed to close the server stream (%d)", -errno);

	reset_test_disconnect(&peers);
}

/* A STREAM frame with an offset, as stream_frame_for(), for an endpoint of a
 * connection: the frame handler looks the connection up.
 */
static int stream_frame_at(struct quic_endpoint *ep, struct quic_context *ctx,
			   uint8_t stream_id, uint8_t offset, const uint8_t *data, uint8_t len,
			   bool fin)
{
	uint8_t payload[12];
	bool ack_only = false;
	int ret;

	__ASSERT_NO_MSG(len <= sizeof(payload) - 4);

	payload[0] = (uint8_t)(QUIC_FRAME_TYPE_STREAM_BASE | 0x04 | 0x02 | (fin ? 0x01 : 0x00));
	payload[1] = stream_id;
	payload[2] = offset;
	payload[3] = len;

	if (len > 0U) {
		memcpy(&payload[4], data, len);
	}

	atomic_set(&ep->refcount, 2);
	sys_slist_append(&ctx->endpoints, &ep->node);

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_APPLICATION,
					 payload, 4 + len, 4 + len, &ack_only);

	(void)sys_slist_find_and_remove(&ctx->endpoints, &ep->node);

	return ret;
}

/* Whether a closed stream is followed for the data the peer still sends */
static bool closed_stream_followed(struct quic_endpoint *ep, uint64_t stream_id)
{
	ARRAY_FOR_EACH_PTR(ep->rx_fc.closed, closed) {
		if (closed->stream_id == stream_id) {
			return true;
		}
	}

	return false;
}

ZTEST(net_socket_quic, test_572_closed_stream_returns_credit)
{
	static struct quic_stream test_stream;
	struct quic_endpoint *ep = reset_test_ep(&test_ep_a);
	const uint8_t data[] = { 'a', 'b', 'c' };
	struct quic_context *ctx;
	int sock;
	int ret;

	ctx = open_test_listener(&sock, "127.0.0.1:54359");

	/* As a client, with data of a stream of the server's in the buffer
	 * and behind a gap. Closing the stream credits all of it back, and
	 * the stream is followed for what the peer still sends on it. A
	 * stream is marked as opened when it is created from a frame.
	 */
	ep->is_server = false;
	ep->rx_fc.max_data = 1024;
	ep->rx_sl.max_bidi = 3; /* Streams 1 to 9 of the server */
	link_test_stream(&test_stream, ctx, ep, 1);
	stream_seq_mark_opened(&ep->rx_sl.opened_bidi, 1 >> 2);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	ret = quic_stream_receive_data(&test_stream, 0, data, sizeof(data), false);
	zassert_ok(ret, "Cannot queue received data (%d)", ret);
	ret = quic_stream_receive_data(&test_stream, 10, data, sizeof(data), false);
	zassert_equal(ret, -EAGAIN, "Data behind a gap was not held back (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 13,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);

	test_stream.local_max_data = 16;
	quic_rx_stream_closed(ep, &test_stream);
	quic_rx_stream_follow(ep, &test_stream);
	zassert_equal(ep->rx_fc.max_data, 1024 + 13,
		      "Connection credit %" PRIu64 " after the close", ep->rx_fc.max_data);
	zassert_true(closed_stream_followed(ep, 1), "The closed stream is not followed");
	unlink_test_stream(&test_stream, ctx);

	/* Data that arrives later is credited as the peer charged it, up to
	 * the highest offset, within the limit the stream had, and a FIN
	 * ends that.
	 */
	ret = stream_frame_at(ep, ctx, 1, 13, data, sizeof(data), false);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 16,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);
	zassert_equal(ep->rx_fc.max_data, 1024 + 16,
		      "Connection credit %" PRIu64 " after late data", ep->rx_fc.max_data);

	ret = stream_frame_at(ep, ctx, 1, 0, data, sizeof(data), false);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_fc.max_data, 1024 + 16,
		      "Connection credit %" PRIu64 " after a repeat", ep->rx_fc.max_data);

	ret = stream_frame_at(ep, ctx, 1, 16, data, sizeof(data), false);
	zassert_equal(ret, -EPROTO,
		      "Data beyond the stream limit must close the connection (%d)", ret);
	zassert_equal(ep->rx_fc.max_data, 1024 + 16,
		      "Connection credit %" PRIu64 " after data beyond the limit",
		      ep->rx_fc.max_data);

	ret = stream_frame_at(ep, ctx, 1, 16, NULL, 0, true);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_false(closed_stream_followed(ep, 1), "The ended stream is still followed");

	ret = stream_frame_at(ep, ctx, 1, 16, data, sizeof(data), false);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_fc.max_data, 1024 + 16,
		      "Connection credit %" PRIu64 " after data for an ended stream",
		      ep->rx_fc.max_data);

	/* A RESET_STREAM credits the rest up to its final size, which cannot
	 * be below the data received nor beyond the limit the stream had.
	 */
	ep->rx_fc.max_data = 1024;
	ep->rx_fc.bytes_received = 0;
	link_test_stream(&test_stream, ctx, ep, 5);
	stream_seq_mark_opened(&ep->rx_sl.opened_bidi, 5 >> 2);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	ret = quic_stream_receive_data(&test_stream, 0, data, sizeof(data), false);
	zassert_ok(ret, "Cannot queue received data (%d)", ret);
	test_stream.local_max_data = 20;
	quic_rx_stream_closed(ep, &test_stream);
	quic_rx_stream_follow(ep, &test_stream);
	unlink_test_stream(&test_stream, ctx);

	ret = reset_stream_for(ep, 5, 0x3f, 1);
	zassert_equal(ret, -EPROTO,
		      "RESET_STREAM below the received data must close the connection (%d)",
		      ret);

	ret = reset_stream_for(ep, 5, 0x3f, 21);
	zassert_equal(ret, -EPROTO,
		      "RESET_STREAM beyond the stream limit must close the connection (%d)",
		      ret);
	zassert_true(closed_stream_followed(ep, 5), "A bad RESET_STREAM ended the stream");

	ret = reset_stream_for(ep, 5, 0x3f, 20);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 20,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);
	zassert_equal(ep->rx_fc.max_data, 1024 + 20,
		      "Connection credit %" PRIu64 " after a late reset", ep->rx_fc.max_data);
	zassert_false(closed_stream_followed(ep, 5), "The reset stream is still followed");

	/* Data discarded once the read half is shut down is credited back
	 * as well, and a reset after that credits what was not already.
	 */
	ep->rx_fc.max_data = 1024;
	ep->rx_fc.bytes_received = 0;
	link_test_stream(&test_stream, ctx, ep, 9);
	stream_seq_mark_opened(&ep->rx_sl.opened_bidi, 9 >> 2);
	test_stream.rx_buf.size = sizeof(test_stream.rx_buf.data);
	test_stream.local_max_data = 1024;
	ret = quic_stream_receive_data(&test_stream, 0, data, sizeof(data), false);
	zassert_ok(ret, "Cannot queue received data (%d)", ret);
	test_stream.read_closed = true;
	ret = quic_stream_receive_data(&test_stream, sizeof(data), data, sizeof(data), false);
	zassert_ok(ret, "Discarding data failed (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 6,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);
	zassert_equal(ep->rx_fc.max_data, 1024 + 3,
		      "Connection credit %" PRIu64 " after discarded data", ep->rx_fc.max_data);

	atomic_set(&test_stream.refcount, 1);
	ret = reset_stream_for(ep, 9, 0x3f, 10);
	zassert_true(ret >= 0, "Payload handling failed (%d)", ret);
	zassert_equal(ep->rx_fc.bytes_received, 10,
		      "Connection credit used %" PRIu64, ep->rx_fc.bytes_received);
	zassert_equal(ep->rx_fc.max_data, 1024 + 7,
		      "Connection credit %" PRIu64 " after the reset", ep->rx_fc.max_data);

	quic_rx_stream_closed(ep, &test_stream);
	quic_rx_stream_follow(ep, &test_stream);
	zassert_equal(ep->rx_fc.max_data, 1024 + 10,
		      "Connection credit %" PRIu64 " after the close", ep->rx_fc.max_data);
	zassert_false(closed_stream_followed(ep, 9), "A stream of known final size is followed");
	unlink_test_stream(&test_stream, ctx);

	ret = quic_connection_close(sock);
	zassert_ok(ret, "Cannot close socket %d (%d)", sock, -errno);
}

ZTEST_SUITE(net_socket_quic, NULL, setup, before, after, NULL);
