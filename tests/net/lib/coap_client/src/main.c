/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/fff.h>
#include <zephyr/logging/log.h>
#include <zephyr/misc/lorem_ipsum.h>
#include <zephyr/ztest.h>
#if defined(CONFIG_NATIVE_SIM_SLOWDOWN_TO_REAL_TIME)
#include "nsi_timer_model.h"
#endif
#include "stubs.h"

LOG_MODULE_REGISTER(coap_client_test, LOG_LEVEL_DBG);

DEFINE_FFF_GLOBALS;
#define FFF_FAKES_LIST(FAKE)

#define LONG_ACK_TIMEOUT_MS                 (2 * CONFIG_COAP_INIT_ACK_TIMEOUT_MS)
#define MORE_THAN_EXCHANGE_LIFETIME_MS      4 * CONFIG_COAP_INIT_ACK_TIMEOUT_MS
#define MORE_THAN_LONG_EXCHANGE_LIFETIME_MS 4 * LONG_ACK_TIMEOUT_MS
#define MORE_THAN_ACK_TIMEOUT_MS                                                                   \
	(CONFIG_COAP_INIT_ACK_TIMEOUT_MS + CONFIG_COAP_INIT_ACK_TIMEOUT_MS / 2)
#define COAP_SEPARATE_TIMEOUT (6000 * 2) /* Needs a safety margin, tests run faster than -rt */
#define VALID_MESSAGE_ID BIT(31)
#define TOKEN_OFFSET          4
#define TEST_PATH "test"

void coap_callback(const struct coap_client_response_data *data, void *user_data);

static int16_t last_response_code;

static uint32_t messages_needing_response[2];
static uint8_t last_token[2][COAP_TOKEN_MAX_LEN];
static const uint8_t empty_token[COAP_TOKEN_MAX_LEN] = {0};
static uint8_t saved_observe_token[COAP_TOKEN_MAX_LEN];
K_SEM_DEFINE(sem1, 0, 1);
K_SEM_DEFINE(sem2, 0, 1);

static struct coap_client client;
static struct coap_client client2 = {
	.fd = 1,
};

static const char short_payload[] = "testing";
static const char long_payload[] = LOREM_IPSUM_SHORT;
static struct coap_client_request short_request = {
	.method = COAP_METHOD_GET,
	.confirmable = true,
	.path = TEST_PATH,
	.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
	.cb = coap_callback,
	.payload = short_payload,
	.len = sizeof(short_payload) - 1,
	.user_data = &sem1,
};
static struct coap_client_request long_request = {
	.method = COAP_METHOD_GET,
	.confirmable = true,
	.path = TEST_PATH,
	.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
	.cb = coap_callback,
	.payload = long_payload,
	.len = sizeof(long_payload) - 1,
	.user_data = &sem2,
};

/* Destination of the requests; the response fakes fill the same address as
 * the response source (see recv_src_address), matching the RFC 7252,
 * section 5.3.2, source endpoint check.
 */
static struct net_sockaddr_storage dst_address;
static struct net_sockaddr_in mcast_address = {
	.sin_family = NET_AF_INET,
	.sin_addr = {{{224, 0, 1, 187}}},
};

static const struct net_sockaddr_in recv_src_address = {
	.sin_family = NET_AF_INET,
	.sin_port = 0x1600,
	.sin_addr = {{{192, 0, 2, 1}}},
};

/* A source address the requests were never sent to */
static const struct net_sockaddr_in recv_wrong_src_address = {
	.sin_family = NET_AF_INET,
	.sin_port = 0x1600,
	.sin_addr = {{{192, 0, 2, 99}}},
};

static void fill_recv_src_addr(struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	zassert_not_null(src_addr, "Unexpected NULL source address");
	zassert_not_null(addrlen, "Unexpected NULL source address length");
	zassert_true(*addrlen >= sizeof(recv_src_address), "Source address buffer too small");

	memcpy(src_addr, &recv_src_address, sizeof(recv_src_address));
	*addrlen = sizeof(recv_src_address);
}

static uint16_t get_next_pending_message_id(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(messages_needing_response); i++) {
		if (messages_needing_response[i] & VALID_MESSAGE_ID) {
			messages_needing_response[i] &= ~VALID_MESSAGE_ID;
			return messages_needing_response[i];
		}
	}

	return UINT16_MAX;
}

static void set_next_pending_message_id(uint16_t id)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(messages_needing_response); i++) {
		if (!(messages_needing_response[i] & VALID_MESSAGE_ID)) {
			messages_needing_response[i] = id;
			messages_needing_response[i] |= VALID_MESSAGE_ID;
			return;
		}
	}
}

static void store_token(uint8_t *buf)
{
	for (int i = 0; i < ARRAY_SIZE(last_token); i++) {
		if (memcmp(last_token[i], empty_token, 8) == 0) {
			memcpy(last_token[i], buf + TOKEN_OFFSET, COAP_TOKEN_MAX_LEN);
			return;
		}
	}
}

static void restore_token(uint8_t *buf)
{
	for (int i = 0; i < ARRAY_SIZE(last_token); i++) {
		if (memcmp(last_token[i], empty_token, 8) != 0) {
			memcpy(buf + TOKEN_OFFSET, last_token[i], COAP_TOKEN_MAX_LEN);
			memset(last_token[i], 0, COAP_TOKEN_MAX_LEN);
			return;
		}
	}
}

static ssize_t z_impl_zsock_recvfrom_custom_fake(int sock, void *buf, size_t max_len, int flags,
						 struct net_sockaddr *src_addr,
						 net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	LOG_INF("Recvfrom");
	/* Piggybacked 2.05 with Observe option 1, which only observe requests look at */
	uint8_t ack_data[] = {0x68, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00,
			      0x00, 0x00, 0x00, 0x00, 0x00, 0x61, 0x01};

	last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;
	restore_token(ack_data);

	memcpy(buf, ack_data, sizeof(ack_data));

	fill_recv_src_addr(src_addr, addrlen);

	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(ack_data);
}

/* Valid piggybacked response, but reported from an address the request was
 * not sent to.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_wrong_source(int sock, void *buf, size_t max_len,
							      int flags,
							      struct net_sockaddr *src_addr,
							      net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake(sock, buf, max_len, flags, src_addr,
							addrlen);

	memcpy(src_addr, &recv_wrong_src_address, sizeof(recv_wrong_src_address));
	*addrlen = sizeof(recv_wrong_src_address);

	return ret;
}

/* A datagram shorter than a CoAP header, then a valid response */
static ssize_t z_impl_zsock_recvfrom_custom_fake_runt(int sock, void *buf, size_t max_len,
						      int flags,
						      struct net_sockaddr *src_addr,
						      net_socklen_t *addrlen)
{
	((uint8_t *)buf)[0] = 0x60;
	((uint8_t *)buf)[1] = 0x45;

	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;

	return 2;
}

/* A malformed packet (reserved token length 15), then a runt datagram */
static ssize_t z_impl_zsock_recvfrom_custom_fake_malformed(int sock, void *buf, size_t max_len,
							   int flags,
							   struct net_sockaddr *src_addr,
							   net_socklen_t *addrlen)
{
	((uint8_t *)buf)[0] = 0x6F;
	((uint8_t *)buf)[1] = 0x45;
	((uint8_t *)buf)[2] = 0x00;
	((uint8_t *)buf)[3] = 0x00;

	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_runt;

	return 4;
}

/* Piggybacked response with the right token but a corrupted message ID */
static ssize_t z_impl_zsock_recvfrom_custom_fake_wrong_mid(int sock, void *buf, size_t max_len,
							   int flags,
							   struct net_sockaddr *src_addr,
							   net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake(sock, buf, max_len, flags, src_addr,
							addrlen);

	((uint8_t *)buf)[3] ^= 0xFF;

	return ret;
}

static ssize_t z_impl_zsock_sendto_custom_fake(int sock, void *buf, size_t len, int flags,
					       const struct net_sockaddr *dest_addr,
					       net_socklen_t addrlen)
{
	uint16_t last_message_id = 0;
	uint8_t type;

	last_message_id |= ((uint8_t *)buf)[2] << 8;
	last_message_id |= ((uint8_t *)buf)[3];
	type = (((uint8_t *)buf)[0] & 0x30) >> 4;
	store_token(buf);

	set_next_pending_message_id(last_message_id);
	LOG_INF("Latest message ID: %d", last_message_id);

	if (type == 0) {
		set_socket_events(sock, ZSOCK_POLLIN);
	}

	return 1;
}

static ssize_t z_impl_zsock_sendto_custom_fake_no_reply(int sock, void *buf, size_t len, int flags,
							const struct net_sockaddr *dest_addr,
							net_socklen_t addrlen)
{
	uint16_t last_message_id = 0;

	last_message_id |= ((uint8_t *)buf)[2] << 8;
	last_message_id |= ((uint8_t *)buf)[3];
	store_token(buf);

	set_next_pending_message_id(last_message_id);
	LOG_INF("Latest message ID: %d", last_message_id);

	return 1;
}

/* Token of the request the server last challenged with an Echo option */
static uint8_t echo_challenged_token[COAP_TOKEN_MAX_LEN];

static ssize_t z_impl_zsock_sendto_custom_fake_echo(int sock, void *buf, size_t len, int flags,
						    const struct net_sockaddr *dest_addr,
						    net_socklen_t addrlen)
{
	uint16_t last_message_id = 0;
	struct coap_packet response = {0};
	struct coap_option option = {0};

	last_message_id |= ((uint8_t *)buf)[2] << 8;
	last_message_id |= ((uint8_t *)buf)[3];
	zassert_true(memcmp((uint8_t *)buf + TOKEN_OFFSET, echo_challenged_token,
			    COAP_TOKEN_MAX_LEN) != 0,
		     "Echo retry of a plain request must use a new token");
	store_token(buf);

	set_next_pending_message_id(last_message_id);
	LOG_INF("Latest message ID: %d", last_message_id);

	int ret = coap_packet_parse(&response, buf, len, NULL, 0);
	if (ret < 0) {
		LOG_ERR("Invalid data received");
	}

	ret = coap_find_options(&response, COAP_OPTION_ECHO, &option, 1);

	zassert_equal(ret, 1, "Coap echo option not found, %d", ret);
	zassert_mem_equal(option.value, "echo_value", option.len, "Incorrect echo data");

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;

	set_socket_events(sock, ZSOCK_POLLIN);

	return 1;
}

static ssize_t z_impl_zsock_sendto_custom_fake_echo_next_req(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	uint16_t last_message_id = 0;
	struct coap_packet response = {0};
	struct coap_option option = {0};

	last_message_id |= ((uint8_t *)buf)[2] << 8;
	last_message_id |= ((uint8_t *)buf)[3];
	store_token(buf);

	set_next_pending_message_id(last_message_id);
	LOG_INF("Latest message ID: %d", last_message_id);

	int ret = coap_packet_parse(&response, buf, len, NULL, 0);
	if (ret < 0) {
		LOG_ERR("Invalid data received");
	}

	ret = coap_header_get_code(&response);
	zassert_equal(ret, COAP_METHOD_POST, "Incorrect method, %d", ret);

	uint16_t payload_len;

	const uint8_t *payload = coap_packet_get_payload(&response, &payload_len);

	zassert_mem_equal(payload, "echo testing", payload_len, "Incorrect payload");

	ret = coap_find_options(&response, COAP_OPTION_ECHO, &option, 1);
	zassert_equal(ret, 1, "Coap echo option not found, %d", ret);
	zassert_mem_equal(option.value, "echo_value", option.len, "Incorrect echo data");

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;

	set_socket_events(sock, ZSOCK_POLLIN);

	return 1;
}

static ssize_t z_impl_zsock_sendto_custom_fake_block(int sock, void *buf, size_t len, int flags,
						     const struct net_sockaddr *dest_addr,
						     net_socklen_t addrlen)
{
	errno = EAGAIN;
	return -1;
}

static ssize_t z_impl_zsock_sendto_custom_fake_err(int sock, void *buf, size_t len, int flags,
						   const struct net_sockaddr *dest_addr,
						   net_socklen_t addrlen)
{
	errno = ENETDOWN;
	return -1;
}

static ssize_t z_impl_zsock_sendto_custom_fake_connected(int sock, void *buf, size_t len,
							 int flags,
							 const struct net_sockaddr *dest_addr,
							 net_socklen_t addrlen)
{
	/* The request was issued without a destination address (connected
	 * transport). Every send, including ACK/RST replies, must reuse the
	 * connected send path rather than a source address that recvfrom() did
	 * not populate.
	 */
	zassert_equal(addrlen, 0, "Connected socket send must not carry an address");
	zassert_is_null(dest_addr, "Connected socket send must not carry an address");

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t z_impl_zsock_sendto_custom_fake_check_reply_addr(
	int sock, void *buf, size_t len, int flags,
	const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	uint8_t type = (((uint8_t *)buf)[0] & 0x30) >> 4;

	/* ACK/RST replies must be addressed to the source of the received
	 * packet when the transport reported one.
	 */
	if (type == COAP_TYPE_ACK || type == COAP_TYPE_RESET) {
		zassert_equal(addrlen, sizeof(recv_src_address),
			      "Reply not addressed to received source");
		zassert_mem_equal(dest_addr, &recv_src_address, sizeof(recv_src_address),
				  "Reply not addressed to received source");
	}

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t z_impl_zsock_sendto_custom_fake_check_req_addr(
	int sock, void *buf, size_t len, int flags,
	const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	uint8_t type = (((uint8_t *)buf)[0] & 0x30) >> 4;

	/* recvfrom() reported no source, so an ACK/RST reply must fall back to
	 * the address the request was sent to, not a zeroed one.
	 */
	if (type == COAP_TYPE_ACK || type == COAP_TYPE_RESET) {
		zassert_equal(addrlen, sizeof(struct net_sockaddr_in),
			      "Reply not addressed to request address");
		zassert_mem_equal(dest_addr, &dst_address, sizeof(struct net_sockaddr_in),
				  "Reply not addressed to request address");
	}

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_response(int sock, void *buf, size_t max_len,
							  int flags, struct net_sockaddr *src_addr,
							  net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	static uint8_t ack_data[] = {0x48, 0x45, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

	last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;
	restore_token(ack_data);

	memcpy(buf, ack_data, sizeof(ack_data));

	fill_recv_src_addr(src_addr, addrlen);

	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(ack_data);
}

/* CON response like z_impl_zsock_recvfrom_custom_fake_response, but modelling a
 * connected transport that does not report a per-packet source address.
 * src_addr/addrlen are deliberately left untouched.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_connected(int sock, void *buf, size_t max_len,
							   int flags, struct net_sockaddr *src_addr,
							   net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	static uint8_t ack_data[] = {0x48, 0x45, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

	last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;
	restore_token(ack_data);

	memcpy(buf, ack_data, sizeof(ack_data));

	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(ack_data);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_empty_ack(int sock, void *buf, size_t max_len,
							   int flags, struct net_sockaddr *src_addr,
							   net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	/* RFC 7252, section 4.1: an Empty message is exactly four bytes */
	static uint8_t ack_data[] = {0x60, 0x00, 0x00, 0x00};

	last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;

	memcpy(buf, ack_data, sizeof(ack_data));

	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_response;

	return sizeof(ack_data);
}

#define BLOCK2_NUM_BLOCKS     3
#define BLOCK2_BLOCK_SIZE     64
#define BLOCK2_LAST_BLOCK_LEN 10

static int block2_serve_cnt;
static int block2_start_num;
static const uint8_t *block2_etags[BLOCK2_NUM_BLOCKS];
static uint8_t block2_etag_lens[BLOCK2_NUM_BLOCKS];
static bool block2_got_last_block;
static size_t block2_bytes_received;
static size_t block2_offsets[BLOCK2_NUM_BLOCKS];
static int block2_callback_count;

/* Serve a block-wise GET response, one 64-byte block per call, with a
 * test-controlled ETag option per block (NULL/0 omits the option).
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_block2(int sock, void *buf, size_t max_len,
							int flags, struct net_sockaddr *src_addr,
							net_socklen_t *addrlen)
{
	struct coap_packet response;
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	uint8_t payload[BLOCK2_BLOCK_SIZE];
	bool more = block2_serve_cnt < (BLOCK2_NUM_BLOCKS - 1);
	uint16_t payload_len = more ? BLOCK2_BLOCK_SIZE : BLOCK2_LAST_BLOCK_LEN;
	uint16_t message_id = get_next_pending_message_id();

	zassert_true(block2_serve_cnt < BLOCK2_NUM_BLOCKS, "Too many block requests");

	memset(payload, 'A' + block2_serve_cnt, sizeof(payload));

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_ACK,
				    COAP_TOKEN_MAX_LEN, token, COAP_RESPONSE_CODE_CONTENT,
				    message_id));

	if (block2_etag_lens[block2_serve_cnt] > 0) {
		zassert_ok(coap_packet_append_option(&response, COAP_OPTION_ETAG,
						     block2_etags[block2_serve_cnt],
						     block2_etag_lens[block2_serve_cnt]));
	}

	zassert_ok(coap_append_option_int(&response, COAP_OPTION_BLOCK2,
					  ((block2_start_num + block2_serve_cnt) << 4) |
						  (more ? BIT(3) : 0) |
						  COAP_BLOCK_64));
	zassert_ok(coap_packet_append_payload_marker(&response));
	zassert_ok(coap_packet_append_payload(&response, payload, payload_len));

	restore_token(buf);
	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	block2_serve_cnt++;

	return response.offset;
}

/* Piggybacked block2 response with the more bit set but a payload shorter
 * than the block size.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_block2_short(int sock, void *buf, size_t max_len,
							      int flags,
							      struct net_sockaddr *src_addr,
							      net_socklen_t *addrlen)
{
	struct coap_packet response;
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	uint8_t payload[10];
	uint16_t message_id = get_next_pending_message_id();

	memset(payload, 'A', sizeof(payload));

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_ACK,
				    COAP_TOKEN_MAX_LEN, token, COAP_RESPONSE_CODE_CONTENT,
				    message_id));
	zassert_ok(coap_append_option_int(&response, COAP_OPTION_BLOCK2,
					  BIT(3) | COAP_BLOCK_256));
	zassert_ok(coap_packet_append_payload_marker(&response));
	zassert_ok(coap_packet_append_payload(&response, payload, sizeof(payload)));

	restore_token(buf);
	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return response.offset;
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_rst(int sock, void *buf, size_t max_len, int flags,
						     struct net_sockaddr *src_addr,
						     net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	/* RFC 7252, section 4.1: an Empty message is exactly four bytes */
	static uint8_t rst_data[] = {0x70, 0x00, 0x00, 0x00};

	last_message_id = get_next_pending_message_id();

	rst_data[2] = (uint8_t)(last_message_id >> 8);
	rst_data[3] = (uint8_t)last_message_id;

	memcpy(buf, rst_data, sizeof(rst_data));

	fill_recv_src_addr(src_addr, addrlen);

	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(rst_data);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_only_ack(int sock, void *buf, size_t max_len,
							  int flags,
							  struct net_sockaddr *src_addr,
							  net_socklen_t *addrlen)
{
	int ret;

	ret = z_impl_zsock_recvfrom_custom_fake_empty_ack(sock, buf, max_len, flags, src_addr,
							  addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);
	return ret;
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_unmatching(int sock, void *buf, size_t max_len,
							    int flags,
							    struct net_sockaddr *src_addr,
							    net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	static uint8_t ack_data[] = {0x68, 0x45, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x01};

	last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;

	memcpy(buf, ack_data, sizeof(ack_data));

	fill_recv_src_addr(src_addr, addrlen);

	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(ack_data);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_echo(int sock, void *buf, size_t max_len,
						      int flags, struct net_sockaddr *src_addr,
						      net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	LOG_INF("Recvfrom");
	uint8_t ack_data[] = {0x68, 0x81, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			      0x00, 0x00, 0x00, 0x00, 0xda, 0xef, 'e',  'c',
			      'h',  'o',  '_',  'v',  'a',  'l',  'u',  'e'};

	last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;
	restore_token(ack_data);
	memcpy(echo_challenged_token, ack_data + TOKEN_OFFSET, COAP_TOKEN_MAX_LEN);

	memcpy(buf, ack_data, sizeof(ack_data));

	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_response;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_echo;

	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(ack_data);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_echo_next_req(int sock, void *buf, size_t max_len,
							       int flags,
							       struct net_sockaddr *src_addr,
							       net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	LOG_INF("Recvfrom");
	uint8_t ack_data[] = {0x68, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			      0x00, 0x00, 0x00, 0x00, 0xda, 0xef, 'e',  'c',
			      'h',  'o',  '_',  'v',  'a',  'l',  'u',  'e'};

	last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;
	restore_token(ack_data);

	memcpy(buf, ack_data, sizeof(ack_data));

	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_response;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_echo_next_req;

	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(ack_data);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_duplicate_response(int sock, void *buf,
								    size_t max_len, int flags,
								    struct net_sockaddr *src_addr,
								    net_socklen_t *addrlen)
{
	uint8_t token[TOKEN_OFFSET + COAP_TOKEN_MAX_LEN];

	uint16_t last_message_id = get_next_pending_message_id();

	restore_token(token);

	set_next_pending_message_id(last_message_id);
	set_next_pending_message_id(last_message_id);
	store_token(token);
	store_token(token);

	int ret = z_impl_zsock_recvfrom_custom_fake(sock, buf, max_len, flags, src_addr, addrlen);

	set_socket_events(sock, ZSOCK_POLLIN);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;

	return ret;
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_observe(int sock, void *buf, size_t max_len,
							 int flags, struct net_sockaddr *src_addr,
							 net_socklen_t *addrlen)
{
	int ret = z_impl_zsock_recvfrom_custom_fake_duplicate_response(sock, buf, max_len, flags,
								       src_addr, addrlen);

	/* Notifications are Non-confirmable messages with a fresh message ID;
	 * an Acknowledgment type would have to echo a request's message ID
	 * (RFC 7252, section 4.4).
	 */
	((uint8_t *)buf)[0] = (COAP_VERSION_1 << 6) | (COAP_TYPE_NON_CON << 4) |
			      COAP_TOKEN_MAX_LEN;

	set_next_pending_message_id(get_next_pending_message_id() + 1);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe;
	return ret;
}

/* Token of the observe registration, captured from the first block-0 notification and reused
 * when the server pushes the next notification.
 */
static uint8_t observe_reg_token[COAP_TOKEN_MAX_LEN];
static int observe_block_step;

/* Shared scratch for the interleaved-notification and mid-transfer deregister tests.
 * ox_reg_token is the observe registration token; ox_last_token/ox_last_id track the most
 * recently sent GET so the next block can echo it.
 */
static uint8_t ox_reg_token[COAP_TOKEN_MAX_LEN];
static uint8_t ox_last_token[COAP_TOKEN_MAX_LEN];
static uint16_t ox_last_id;
static int ox_step;
static int ox_dereg_count;
static int ox_interleave_cb_idx;
static int ox_blockwise_cb_count;
static struct k_work ox_dereg_work;

static void ox_dereg_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)coap_client_deregister_observe(&client, &(struct coap_client_request){0});
}

/* Block size of the responses built by build_block2_response() */
static enum coap_block_size observe_block_szx = COAP_BLOCK_256;
/* Number and size of the last block, which answers the continuation request */
static int observe_cont_num = 1;
static enum coap_block_size observe_cont_szx = COAP_BLOCK_256;

static size_t build_block2_response(uint8_t *buf, size_t buf_len, uint8_t type,
				    const uint8_t *token, uint16_t id, int observe_seq,
				    int block_num, bool more)
{
	static uint8_t block_payload[1024];
	struct coap_packet pkt;
	uint16_t plen = more ? coap_block_size_to_bytes(observe_block_szx) : 100U;
	int block2 = (block_num << 4) | (more ? 0x08 : 0) | observe_block_szx;

	zassert_ok(coap_packet_init(&pkt, buf, buf_len, 1, type, COAP_TOKEN_MAX_LEN, token,
				    COAP_RESPONSE_CODE_CONTENT, id));
	if (observe_seq >= 0) {
		zassert_ok(coap_append_option_int(&pkt, COAP_OPTION_OBSERVE, observe_seq));
	}
	zassert_ok(coap_append_option_int(&pkt, COAP_OPTION_BLOCK2, block2));
	zassert_ok(coap_packet_append_payload_marker(&pkt));
	zassert_true(coap_packet_append_payload(&pkt, block_payload, plen) >= 0);

	return pkt.offset;
}

/* Minimal piggybacked 2.05 ACK (no payload), used for CON deregister responses. */
static size_t build_content_ack(uint8_t *buf, size_t buf_len, const uint8_t *token, uint16_t id)
{
	struct coap_packet pkt;

	zassert_ok(coap_packet_init(&pkt, buf, buf_len, 1, COAP_TYPE_ACK, COAP_TOKEN_MAX_LEN, token,
				    COAP_RESPONSE_CODE_CONTENT, id));

	return pkt.offset;
}

static size_t build_observe_block_last(uint8_t *buf, size_t buf_len, const uint8_t *token,
				       uint16_t id)
{
	enum coap_block_size szx = observe_block_szx;
	size_t len;

	observe_block_szx = observe_cont_szx;
	len = build_block2_response(buf, buf_len, COAP_TYPE_ACK, token, id, -1, observe_cont_num,
				    false);
	observe_block_szx = szx;

	return len;
}

/* Deliver a resource that is transferred blockwise (two blocks) both for the initial
 * notification and for a subsequent server-pushed notification.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_block(int sock, void *buf, size_t max_len,
							       int flags,
							       struct net_sockaddr *src_addr,
							       net_socklen_t *addrlen)
{
	uint8_t tokbuf[TOKEN_OFFSET + COAP_TOKEN_MAX_LEN] = {0};
	size_t resp_len;
	uint16_t id;

	switch (observe_block_step) {
	case 0: /* notification #1, block 0: carries Observe and the registration token */
		id = get_next_pending_message_id();
		restore_token(tokbuf);
		memcpy(observe_reg_token, tokbuf + TOKEN_OFFSET, COAP_TOKEN_MAX_LEN);
		resp_len = build_block2_response(buf, max_len, COAP_TYPE_ACK, observe_reg_token,
						 id, 1, 0, true);
		clear_socket_events(sock, ZSOCK_POLLIN);
		break;
	case 1: /* notification #1, block 1: answers the continuation GET (token T1) */
		id = get_next_pending_message_id();
		restore_token(tokbuf);
		resp_len = build_observe_block_last(buf, max_len, tokbuf + TOKEN_OFFSET, id);
		set_socket_events(sock, ZSOCK_POLLIN); /* push the next notification */
		break;
	case 2: /* notification #2, block 0: server push reusing the registration token */
		resp_len = build_block2_response(buf, max_len, COAP_TYPE_NON_CON,
						 observe_reg_token, 0xA000, 2, 0, true);
		clear_socket_events(sock, ZSOCK_POLLIN);
		break;
	case 3: /* notification #2, block 1: answers the continuation GET (token T2) */
		id = get_next_pending_message_id();
		restore_token(tokbuf);
		resp_len = build_observe_block_last(buf, max_len, tokbuf + TOKEN_OFFSET, id);
		clear_socket_events(sock, ZSOCK_POLLIN);
		break;
	default:
		clear_socket_events(sock, ZSOCK_POLLIN);
		return 0;
	}

	observe_block_step++;
	return resp_len;
}

/* Same as observe_block, but only the first two blocks (one notification). */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_block_one(
	int sock, void *buf, size_t max_len, int flags,
	struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	ssize_t ret;

	if (observe_block_step >= 2) {
		clear_socket_events(sock, ZSOCK_POLLIN);
		return 0;
	}

	ret = z_impl_zsock_recvfrom_custom_fake_observe_block(sock, buf, max_len, flags,
							       src_addr, addrlen);
	if (observe_block_step >= 2) {
		clear_socket_events(sock, ZSOCK_POLLIN);
	}

	return ret;
}

static ssize_t z_impl_zsock_sendto_custom_fake_observe_block(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	struct coap_packet req = {0};
	struct coap_option opt = {0};
	uint16_t id = (((uint8_t *)buf)[2] << 8) | ((uint8_t *)buf)[3];
	uint8_t type = (((uint8_t *)buf)[0] & 0x30) >> 4;

	store_token(buf);
	set_next_pending_message_id(id);

	zassert_ok(coap_packet_parse(&req, buf, len, NULL, 0));

	if (coap_get_option_int(&req, COAP_OPTION_OBSERVE) == 1) {
		uint8_t token[COAP_TOKEN_MAX_LEN];

		coap_header_get_token(&req, token);
		zassert_mem_equal(token, observe_reg_token, COAP_TOKEN_MAX_LEN,
				  "Deregister must use the observe registration token");
		ox_dereg_count++;
		return 1;
	}

	/* RFC 7959 Section 3.4: Block2 continuation GETs must not carry the Observe option. */
	if (coap_get_option_int(&req, COAP_OPTION_BLOCK2) > 0) {
		zassert_equal(coap_find_options(&req, COAP_OPTION_OBSERVE, &opt, 1), 0,
			      "Observe must be absent on block retrievals");
	}

	if (type == 0) {
		set_socket_events(sock, ZSOCK_POLLIN);
	}

	return 1;
}

/* Non-confirmable observation: notification #1 as two NON blocks, the second answering the
 * NON continuation GET.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_block_non(int sock, void *buf,
								   size_t max_len, int flags,
								   struct net_sockaddr *src_addr,
								   net_socklen_t *addrlen)
{
	uint8_t tokbuf[TOKEN_OFFSET + COAP_TOKEN_MAX_LEN] = {0};
	size_t resp_len;

	switch (observe_block_step) {
	case 0: /* block 0: NON, carries Observe and the registration token */
		restore_token(tokbuf);
		memcpy(observe_reg_token, tokbuf + TOKEN_OFFSET, COAP_TOKEN_MAX_LEN);
		resp_len = build_block2_response(buf, max_len, COAP_TYPE_NON_CON, observe_reg_token,
						 0xB000, 1, 0, true);
		break;
	case 1: /* block 1: NON, answers the continuation GET (token T1) */
		restore_token(tokbuf);
		resp_len = build_block2_response(buf, max_len, COAP_TYPE_NON_CON,
						 tokbuf + TOKEN_OFFSET, 0xB001, -1, 1, false);
		break;
	default:
		clear_socket_events(sock, ZSOCK_POLLIN);
		return 0;
	}

	observe_block_step++;
	clear_socket_events(sock, ZSOCK_POLLIN);
	return resp_len;
}

/* NON requests do not raise POLLIN in the default fake; here every request is answered. */
static ssize_t
z_impl_zsock_sendto_custom_fake_observe_block_non(int sock, void *buf, size_t len, int flags,
						  const struct net_sockaddr *dest_addr,
						  net_socklen_t addrlen)
{
	store_token(buf);
	set_socket_events(sock, ZSOCK_POLLIN);

	return 1;
}

/* Serve notification #1 block 0, then push notification #2 (block 0) WHILE the block-1
 * retrieval of notification #1 is still outstanding. The pushed notification reuses the
 * registration token, which must match via observe_token while request_token holds the
 * block-retrieval token.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_interleave(
	int sock, void *buf, size_t max_len, int flags,
	struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	size_t resp_len;

	switch (ox_step) {
	case 0: /* notification #1, block 0: Observe + registration token, more to come */
		memcpy(ox_reg_token, ox_last_token, COAP_TOKEN_MAX_LEN);
		resp_len = build_block2_response(buf, max_len, COAP_TYPE_ACK, ox_reg_token,
						 ox_last_id, 1, 0, true);
		clear_socket_events(sock, ZSOCK_POLLIN);
		break;
	case 1: /* notification #2, block 0: async push reusing the registration token,
		 * arriving before the block-1 continuation GET is answered
		 */
		resp_len = build_block2_response(buf, max_len, COAP_TYPE_NON_CON, ox_reg_token,
						 0xB000, 2, 0, true);
		clear_socket_events(sock, ZSOCK_POLLIN);
		break;
	case 2: /* notification #2, block 1: answer the latest continuation GET, last block */
		resp_len = build_block2_response(buf, max_len, COAP_TYPE_ACK, ox_last_token,
						 ox_last_id, -1, 1, false);
		clear_socket_events(sock, ZSOCK_POLLIN);
		break;
	default:
		clear_socket_events(sock, ZSOCK_POLLIN);
		return 0;
	}

	ox_step++;
	return resp_len;
}

static ssize_t z_impl_zsock_sendto_custom_fake_observe_interleave(
	int sock, void *buf, size_t len, int flags,
	const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	struct coap_packet req = {0};
	struct coap_option opt = {0};
	uint8_t type = (((uint8_t *)buf)[0] & 0x30) >> 4;

	zassert_ok(coap_packet_parse(&req, buf, len, NULL, 0));

	/* The async notification must stay matchable: the client must never RST it. */
	zassert_not_equal(type, COAP_TYPE_RESET,
			  "Registration token unmatchable: client sent an RST");

	if (coap_get_option_int(&req, COAP_OPTION_BLOCK2) > 0) {
		zassert_equal(coap_find_options(&req, COAP_OPTION_OBSERVE, &opt, 1), 0,
			      "Observe must be absent on block retrievals");
	}

	ox_last_id = (((uint8_t *)buf)[2] << 8) | ((uint8_t *)buf)[3];
	memcpy(ox_last_token, (uint8_t *)buf + TOKEN_OFFSET, COAP_TOKEN_MAX_LEN);

	if (type == COAP_TYPE_CON || type == COAP_TYPE_NON_CON) {
		set_socket_events(sock, ZSOCK_POLLIN);
	}

	return 1;
}

/* Serve block 0 of a notification (more to come) so the client issues a block-1
 * continuation GET, then deliver the CON deregister 2.05. Block 1 is never sent.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_dereg(
	int sock, void *buf, size_t max_len, int flags,
	struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	size_t resp_len;

	switch (ox_step) {
	case 0: /* notification block 0: Observe + registration token, more to come */
		memcpy(ox_reg_token, ox_last_token, COAP_TOKEN_MAX_LEN);
		resp_len = build_block2_response(buf, max_len, COAP_TYPE_ACK, ox_reg_token,
						 ox_last_id, 1, 0, true);
		clear_socket_events(sock, ZSOCK_POLLIN);
		break;
	case 1: /* CON deregister response: 2.05 with the registration token */
		resp_len = build_content_ack(buf, max_len, ox_reg_token, ox_last_id);
		clear_socket_events(sock, ZSOCK_POLLIN);
		break;
	default:
		clear_socket_events(sock, ZSOCK_POLLIN);
		return 0;
	}

	ox_step++;
	fill_recv_src_addr(src_addr, addrlen);
	return resp_len;
}

static ssize_t z_impl_zsock_sendto_custom_fake_observe_dereg(
	int sock, void *buf, size_t len, int flags,
	const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	struct coap_packet req = {0};
	struct coap_option opt = {0};
	uint8_t type = (((uint8_t *)buf)[0] & 0x30) >> 4;
	uint8_t tkl = ((uint8_t *)buf)[0] & 0x0f;

	zassert_ok(coap_packet_parse(&req, buf, len, NULL, 0));

	ox_last_id = (((uint8_t *)buf)[2] << 8) | ((uint8_t *)buf)[3];
	memcpy(ox_last_token, (uint8_t *)buf + TOKEN_OFFSET, COAP_TOKEN_MAX_LEN);

	if (coap_get_option_int(&req, COAP_OPTION_OBSERVE) == 1) {
		/* Deregister GET: must reuse the registration token, even though request_token
		 * currently holds the outstanding block-retrieval (continuation) token.
		 */
		zassert_equal(tkl, COAP_TOKEN_MAX_LEN, "Unexpected deregister token length");
		zassert_mem_equal((uint8_t *)buf + TOKEN_OFFSET, ox_reg_token, COAP_TOKEN_MAX_LEN,
				  "Deregister must use the observe registration token");
		ox_dereg_count++;
		if (type == COAP_TYPE_CON) {
			set_socket_events(sock, ZSOCK_POLLIN);
		}
		return 1;
	}

	if (coap_get_option_int(&req, COAP_OPTION_BLOCK2) > 0) {
		zassert_equal(coap_find_options(&req, COAP_OPTION_OBSERVE, &opt, 1), 0,
			      "Observe must be absent on block retrievals");
		/* Continuation GET is out, so request_token now holds the continuation token. */
		k_sem_give(&sem2);
		return 1;
	}

	/* Registration GET. */
	set_socket_events(sock, ZSOCK_POLLIN);
	return 1;
}

static int sent_block2_opts[4];
static int sent_block2_cnt;

static int sent_block1_opts[8];
static int sent_upload_block2_opts[8];
static int sent_upload_cnt;

/* Record the block1 and block2 options of every sent request */
static ssize_t z_impl_zsock_sendto_custom_fake_record_blocks(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	struct coap_packet req = {0};

	zassert_ok(coap_packet_parse(&req, buf, len, NULL, 0));
	if (sent_upload_cnt < (int)ARRAY_SIZE(sent_block1_opts)) {
		sent_block1_opts[sent_upload_cnt] = coap_get_option_int(&req, COAP_OPTION_BLOCK1);
		sent_upload_block2_opts[sent_upload_cnt] =
			coap_get_option_int(&req, COAP_OPTION_BLOCK2);
		sent_upload_cnt++;
	}

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* Record the block2 option of every sent request */
static ssize_t z_impl_zsock_sendto_custom_fake_record_block2(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	struct coap_packet req = {0};

	zassert_ok(coap_packet_parse(&req, buf, len, NULL, 0));
	if (sent_block2_cnt < (int)ARRAY_SIZE(sent_block2_opts)) {
		sent_block2_opts[sent_block2_cnt++] =
			coap_get_option_int(&req, COAP_OPTION_BLOCK2);
	}

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t serve_block2(int sock, void *buf, size_t max_len, struct net_sockaddr *src_addr,
			    net_socklen_t *addrlen, int block_num, bool more)
{
	struct coap_packet response;
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	uint8_t payload[CONFIG_COAP_CLIENT_BLOCK_SIZE];
	uint16_t payload_len = more ? sizeof(payload) : 10U;
	uint16_t message_id = get_next_pending_message_id();

	memset(payload, 'A' + block_num, sizeof(payload));

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_ACK,
				    COAP_TOKEN_MAX_LEN, token, COAP_RESPONSE_CODE_CONTENT,
				    message_id));
	zassert_ok(coap_append_option_int(&response, COAP_OPTION_BLOCK2,
					  (block_num << 4) | (more ? BIT(3) : 0) |
						  COAP_BLOCK_256));
	zassert_ok(coap_packet_append_payload_marker(&response));
	zassert_ok(coap_packet_append_payload(&response, payload, payload_len));

	restore_token(buf);
	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return response.offset;
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_block2_last(int sock, void *buf, size_t max_len,
							     int flags,
							     struct net_sockaddr *src_addr,
							     net_socklen_t *addrlen)
{
	return serve_block2(sock, buf, max_len, src_addr, addrlen, 1, false);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_block2_first(int sock, void *buf, size_t max_len,
							      int flags,
							      struct net_sockaddr *src_addr,
							      net_socklen_t *addrlen)
{
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2_last;

	return serve_block2(sock, buf, max_len, src_addr, addrlen, 0, true);
}

/* A valid plain response whose reported length exceeds the buffer: the
 * datagram was truncated. Follow up with a block-wise transfer.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_truncated(int sock, void *buf, size_t max_len,
							   int flags,
							   struct net_sockaddr *src_addr,
							   net_socklen_t *addrlen)
{
	struct coap_packet response;
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	uint8_t payload[64];
	uint16_t message_id = get_next_pending_message_id();

	memset(payload, 'T', sizeof(payload));

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_ACK,
				    COAP_TOKEN_MAX_LEN, token, COAP_RESPONSE_CODE_CONTENT,
				    message_id));
	zassert_ok(coap_packet_append_payload_marker(&response));
	zassert_ok(coap_packet_append_payload(&response, payload, sizeof(payload)));

	restore_token(buf);
	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2_first;

	return max_len + 1;
}

/* Piggybacked block2 response with the reserved SZX value 7 (BERT) */
static ssize_t z_impl_zsock_recvfrom_custom_fake_block2_bert(int sock, void *buf, size_t max_len,
							     int flags,
							     struct net_sockaddr *src_addr,
							     net_socklen_t *addrlen)
{
	struct coap_packet response;
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	uint8_t payload[16];
	uint16_t message_id = get_next_pending_message_id();

	memset(payload, 'B', sizeof(payload));

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_ACK,
				    COAP_TOKEN_MAX_LEN, token, COAP_RESPONSE_CODE_CONTENT,
				    message_id));
	zassert_ok(coap_append_option_int(&response, COAP_OPTION_BLOCK2,
					  BIT(3) | COAP_BLOCK_BERT));
	zassert_ok(coap_packet_append_payload_marker(&response));
	zassert_ok(coap_packet_append_payload(&response, payload, sizeof(payload)));

	restore_token(buf);
	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return response.offset;
}

void coap_callback(const struct coap_client_response_data *data, void *user_data)
{
	LOG_INF("CoAP response callback, %d", data->result_code);
	last_response_code = data->result_code;
	if (user_data) {
		k_sem_give((struct k_sem *) user_data);
	}
}

/* The test callbacks give their semaphore before returning. A refresh issued while the recv
 * thread is still inside the callback is refused with -EBUSY, so wait for it to return first.
 */
static void wait_callbacks_done(void)
{
	for (int i = 0; i < ARRAY_SIZE(client.requests); i++) {
		while (atomic_get(&client.requests[i].in_callback) != 0) {
			k_sleep(K_MSEC(1));
		}
	}
}

/* Refreshes the observation from inside its own callback, which must be refused. */
static int reregister_in_callback_ret;

static void coap_callback_reregister_in_callback(const struct coap_client_response_data *data,
						 void *user_data)
{
	if (data->result_code == COAP_RESPONSE_CODE_CONTENT) {
		reregister_in_callback_ret =
			coap_client_reregister_observe(&client, &(struct coap_client_request){0});
	}
	coap_callback(data, user_data);
}

static void coap_callback_interleave_observe(const struct coap_client_response_data *data,
					     void *user_data)
{
	static const int expected_observe_seq[] = {1, 2};
	int observe;

	coap_callback(data, user_data);

	if (data->packet == NULL || data->result_code != COAP_RESPONSE_CODE_CONTENT) {
		return;
	}

	observe = coap_get_option_int(data->packet, COAP_OPTION_OBSERVE);
	if (data->offset == 0 && !data->last_block) {
		zassert_true(observe >= 0, "Observe missing on block-0 notification");
		zassert_equal(observe, expected_observe_seq[ox_interleave_cb_idx],
			      "Unexpected Observe sequence on interleaved notification");
		ox_interleave_cb_idx++;
	} else if (data->last_block) {
		zassert_equal(observe, -ENOENT, "Observe must be absent on final block");
	}
}

static void coap_callback_deregister_on_last_block(const struct coap_client_response_data *data,
						 void *user_data)
{
	coap_callback(data, user_data);

	if (data->result_code != COAP_RESPONSE_CODE_CONTENT) {
		return;
	}

	ox_blockwise_cb_count++;
	if (ox_blockwise_cb_count == 2) {
		/* coap_client_deregister_observe() must not run synchronously from the
		 * response callback: the recv path still holds the slot in_callback.
		 * Post to the workqueue and run once the callback has returned.
		 */
		k_work_submit(&ox_dereg_work);
	}
}

static void coap_block2_callback(const struct coap_client_response_data *data, void *user_data)
{
	LOG_INF("CoAP block2 response callback, %d", data->result_code);
	last_response_code = data->result_code;

	if (data->result_code >= 0) {
		if (block2_callback_count < ARRAY_SIZE(block2_offsets)) {
			block2_offsets[block2_callback_count] = data->offset;
			block2_callback_count++;
		}
		block2_bytes_received += data->payload_len;
	}
	if (data->last_block) {
		block2_got_last_block = (data->result_code >= 0);
		k_sem_give((struct k_sem *)user_data);
	}
}

static struct coap_client_request block2_request = {
	.method = COAP_METHOD_GET,
	.confirmable = true,
	.path = TEST_PATH,
	.cb = coap_block2_callback,
	.user_data = &sem1,
};

static void block2_test_start(const uint8_t *const etags[BLOCK2_NUM_BLOCKS],
			      const uint8_t etag_lens[BLOCK2_NUM_BLOCKS])
{
	block2_serve_cnt = 0;
	block2_start_num = 0;
	block2_bytes_received = 0;
	block2_got_last_block = false;

	for (int i = 0; i < BLOCK2_NUM_BLOCKS; i++) {
		block2_etags[i] = etags[i];
		block2_etag_lens[i] = etag_lens[i];
	}

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &block2_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)),
		   "No final block2 callback");
}

extern void net_coap_init(void);

static void *suite_setup(void)
{
#if defined(CONFIG_NATIVE_SIM_SLOWDOWN_TO_REAL_TIME)
	/* It is enough that some slow-down is happening on sleeps, it does not have to be
	 * real time
	 */
	hwtimer_set_rt_ratio(100.0);
	k_sleep(K_MSEC(1));
#endif
	/* Requests go to the same address the response fakes report as the
	 * response source, so the source endpoint check matches.
	 */
	memcpy(&dst_address, &recv_src_address, sizeof(recv_src_address));

	net_coap_init();
	zassert_ok(coap_client_init(&client, NULL));
	zassert_ok(coap_client_init(&client2, NULL));
	k_work_init(&ox_dereg_work, ox_dereg_work_handler);

	return NULL;
}

static void test_setup(void *data)
{
	int i;

	k_mutex_lock(&client.lock, K_FOREVER);

	/* Register resets */
	DO_FOREACH_FAKE(RESET_FAKE);
	/* reset common FFF internal structures */
	FFF_RESET_HISTORY();

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;
	clear_socket_events(0, ZSOCK_POLLIN | ZSOCK_POLLOUT | ZSOCK_POLLERR);
	clear_socket_events(1, ZSOCK_POLLIN | ZSOCK_POLLOUT | ZSOCK_POLLERR);

	for (i = 0; i < ARRAY_SIZE(messages_needing_response); i++) {
		messages_needing_response[i] = 0;
	}

	memset(&client.requests, 0, sizeof(client.requests));
	/* The fakes use the same message IDs in every test */
	memset(&client.dedup_cache, 0, sizeof(client.dedup_cache));
	memset(&client2.dedup_cache, 0, sizeof(client2.dedup_cache));
	memset(last_token, 0, sizeof(last_token));
	last_response_code = 0;
	block2_start_num = 0;
	block2_callback_count = 0;
	k_sem_reset(&sem1);
	k_sem_reset(&sem2);

	observe_block_step = 0;
	observe_block_szx = COAP_BLOCK_256;
	observe_cont_szx = COAP_BLOCK_256;
	observe_cont_num = 1;
	memset(observe_reg_token, 0, sizeof(observe_reg_token));
	ox_step = 0;
	ox_dereg_count = 0;
	ox_interleave_cb_idx = 0;
	reregister_in_callback_ret = 0;
	ox_blockwise_cb_count = 0;
	memset(ox_reg_token, 0, sizeof(ox_reg_token));
	memset(ox_last_token, 0, sizeof(ox_last_token));
	ox_last_id = 0;

	k_mutex_unlock(&client.lock);
}

static void test_after(void *data)
{
	coap_client_cancel_requests(&client);
	coap_client_cancel_requests(&client2);
}

ZTEST_SUITE(coap_client, NULL, suite_setup, test_setup, test_after, NULL);

ZTEST(coap_client, test_get_request)
{
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

ZTEST(coap_client, test_request_block)
{
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_block;

	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL),
		      -EAGAIN, "");
}
ZTEST(coap_client, test_truncated_response_retries_blockwise)
{
	sent_block2_cnt = 0;
	memset(sent_block2_opts, 0, sizeof(sent_block2_opts));

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_block2;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_truncated;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	/* The retry after the truncated response must carry a block2 option
	 * requesting block 0, so the server switches to a block-wise response
	 * instead of repeating the truncated one, and the transfer completes.
	 */
	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Transfer did not complete");
	zassert_equal(sent_block2_cnt, 3, "Unexpected number of requests");
	zassert_equal(sent_block2_opts[0], -ENOENT, "Initial request must not carry block2");
	zassert_equal(sent_block2_opts[1], COAP_BLOCK_256,
		      "Retry after truncation must request block 0");
	zassert_equal(sent_block2_opts[2], (1 << 4) | COAP_BLOCK_256,
		      "Transfer must continue with block 1");
}

ZTEST(coap_client, test_block2_size_request)
{
	static const uint8_t etag[] = {0x01, 0x02};
	struct coap_client_request req = block2_request;

	req.block2_size = 128;
	block2_serve_cnt = 0;
	block2_bytes_received = 0;
	block2_got_last_block = false;
	sent_block2_cnt = 0;
	for (int i = 0; i < BLOCK2_NUM_BLOCKS; i++) {
		block2_etags[i] = etag;
		block2_etag_lens[i] = sizeof(etag);
	}
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_block2;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_true(block2_got_last_block);
	zassert_equal(sent_block2_cnt, 3);
	zassert_equal(sent_block2_opts[0], COAP_BLOCK_128);
	zassert_equal(sent_block2_opts[1], (1 << 4) | COAP_BLOCK_64);
	zassert_equal(sent_block2_opts[2], (2 << 4) | COAP_BLOCK_64);
}

/* A Block2 response of the requested size, truncated by the receive buffer, then the block that
 * a server returns for the retry.
 */
static int block2_truncated_step;

static ssize_t z_impl_zsock_recvfrom_custom_fake_block2_truncated_large(
	int sock, void *buf, size_t max_len, int flags, struct net_sockaddr *src_addr,
	net_socklen_t *addrlen)
{
	struct coap_packet response;
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	uint8_t payload[512];
	uint16_t message_id = get_next_pending_message_id();
	bool first = (block2_truncated_step == 0);
	size_t payload_len = first ? 0 : BLOCK2_LAST_BLOCK_LEN;

	memset(payload, 'A' + block2_truncated_step, sizeof(payload));

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_ACK,
				    COAP_TOKEN_MAX_LEN, token, COAP_RESPONSE_CODE_CONTENT,
				    message_id));
	zassert_ok(coap_append_option_int(&response, COAP_OPTION_BLOCK2,
					  first ? (BIT(3) | COAP_BLOCK_1024)
						: ((1 << 4) | COAP_BLOCK_256)));
	zassert_ok(coap_packet_append_payload_marker(&response));
	if (first) {
		/* Fill the buffer */
		payload_len = MIN(max_len - response.offset, sizeof(payload));
	}
	zassert_true(coap_packet_append_payload(&response, payload, payload_len) >= 0);

	restore_token(buf);
	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	block2_truncated_step++;

	return first ? max_len + 1 : response.offset;
}

ZTEST(coap_client, test_block2_size_truncated_response)
{
	struct coap_client_request req = block2_request;

	req.block2_size = 1024;
	block2_truncated_step = 0;
	block2_got_last_block = false;
	sent_block2_cnt = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_block2;
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_block2_truncated_large;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_true(block2_got_last_block);
	zassert_equal(sent_block2_cnt, 2);
	zassert_equal(sent_block2_opts[0], COAP_BLOCK_1024);
	/* The retry continues after the data that was delivered, in blocks of the default size */
	zassert_equal(sent_block2_opts[1], (1 << 4) | COAP_BLOCK_256);
	zassert_equal(block2_callback_count, 2);
	zassert_equal(block2_offsets[0], 0);
	zassert_equal(block2_offsets[1], CONFIG_COAP_CLIENT_BLOCK_SIZE);
}

ZTEST(coap_client, test_block2_size_rejects_larger_block)
{
	static const uint8_t etag[] = {0x01, 0x02};
	struct coap_client_request req = block2_request;

	req.block2_size = 32;
	block2_serve_cnt = 0;
	for (int i = 0; i < BLOCK2_NUM_BLOCKS; i++) {
		block2_etags[i] = etag;
		block2_etag_lens[i] = sizeof(etag);
	}
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -EBADMSG);
	zassert_equal(block2_serve_cnt, 1);
}

ZTEST(coap_client, test_block2_size_validation)
{
	struct coap_client_request req = block2_request;

	req.block2_size = 8;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
	req.block2_size = 2048;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
	req.block2_size = 63;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
	req.block2_size = 64;
	req.options[0] = (struct coap_client_option){
		.code = COAP_OPTION_BLOCK2,
		.len = 1,
		.value = {COAP_BLOCK_128},
	};
	req.num_options = 1;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
}

ZTEST(coap_client, test_block2_resume_with_smaller_server_blocks)
{
	static const uint8_t etag[] = {0x01, 0x02};
	struct coap_client_request req = block2_request;

	req.block2_start_offset = 128;
	req.block2_size = 128;
	block2_start_num = 2;
	block2_serve_cnt = 0;
	block2_bytes_received = 0;
	block2_got_last_block = false;
	sent_block2_cnt = 0;
	for (int i = 0; i < BLOCK2_NUM_BLOCKS; i++) {
		block2_etags[i] = etag;
		block2_etag_lens[i] = sizeof(etag);
	}
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_block2;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_true(block2_got_last_block);
	zassert_equal(block2_callback_count, 3);
	zassert_equal(block2_offsets[0], 128);
	zassert_equal(block2_offsets[1], 192);
	zassert_equal(block2_offsets[2], 256);
	zassert_equal(sent_block2_cnt, 3);
	zassert_equal(sent_block2_opts[0], (1 << 4) | COAP_BLOCK_128);
	zassert_equal(sent_block2_opts[1], (3 << 4) | COAP_BLOCK_64);
	zassert_equal(sent_block2_opts[2], (4 << 4) | COAP_BLOCK_64);
}

ZTEST(coap_client, test_block2_request_validation)
{
	struct coap_client_request req = block2_request;

	req.block2_start_offset = 65;
	req.block2_size = 64;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
	req.block2_start_offset = 128;
	req.block2_size = 63;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
	req.block2_size = 64;
	req.options[0] = (struct coap_client_option){
		.code = COAP_OPTION_BLOCK2,
		.len = 1,
		.value = {(1 << 4) | COAP_BLOCK_64},
	};
	req.num_options = 1;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);

	/* Block number above 20 bits */
	req = block2_request;
	req.block2_start_offset = 0x100000U * 16U;
	req.block2_size = 16;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);

	/* More than one Block2 option */
	req = block2_request;
	req.options[0] = (struct coap_client_option){
		.code = COAP_OPTION_BLOCK2,
		.len = 1,
		.value = {COAP_BLOCK_64},
	};
	req.options[1] = req.options[0];
	req.num_options = 2;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);

	/* SZX 7 is only valid over reliable transports */
	req = block2_request;
	req.options[0] = (struct coap_client_option){
		.code = COAP_OPTION_BLOCK2,
		.len = 1,
		.value = {COAP_BLOCK_BERT},
	};
	req.num_options = 1;
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
}

ZTEST(coap_client, test_block2_start_offset_rejects_payload)
{
	static const uint8_t payload[] = {0x01};
	struct coap_client_request req = block2_request;

	req.block2_start_offset = 128;
	req.block2_size = 64;
	req.payload = payload;
	req.len = sizeof(payload);
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
}

ZTEST(coap_client, test_block2_option_offset_rejects_payload)
{
	static const uint8_t payload[] = {0x01};
	struct coap_client_request req = block2_request;

	req.options[0] = (struct coap_client_option){
		.code = COAP_OPTION_BLOCK2,
		.len = 1,
		.value = {(2 << 4) | COAP_BLOCK_64},
	};
	req.num_options = 1;
	req.payload = payload;
	req.len = sizeof(payload);
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL);
}

ZTEST(coap_client, test_block2_resume_from_option)
{
	static const uint8_t etag[] = {0x42};
	struct coap_client_request req = block2_request;

	req.options[0] = (struct coap_client_option){
		.code = COAP_OPTION_BLOCK2,
		.len = 1,
		.value = {(2 << 4) | COAP_BLOCK_64},
	};
	req.num_options = 1;
	block2_start_num = 2;
	block2_serve_cnt = 0;
	block2_got_last_block = false;
	sent_block2_cnt = 0;
	for (int i = 0; i < BLOCK2_NUM_BLOCKS; i++) {
		block2_etags[i] = etag;
		block2_etag_lens[i] = sizeof(etag);
	}
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_block2;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_true(block2_got_last_block);
	zassert_equal(block2_callback_count, 3);
	zassert_equal(block2_offsets[0], 128);
	zassert_equal(block2_offsets[1], 192);
	zassert_equal(block2_offsets[2], 256);
	zassert_equal(sent_block2_cnt, 3);
	zassert_equal(sent_block2_opts[0], (2 << 4) | COAP_BLOCK_64);
	zassert_equal(sent_block2_opts[1], (3 << 4) | COAP_BLOCK_64);
	zassert_equal(sent_block2_opts[2], (4 << 4) | COAP_BLOCK_64);
}

ZTEST(coap_client, test_block2_resume_rejects_changed_etag)
{
	static const uint8_t first_etag[] = {0x01};
	static const uint8_t next_etag[] = {0x02};
	struct coap_client_request req = block2_request;

	req.block2_start_offset = 128;
	req.block2_size = 64;
	block2_start_num = 2;
	block2_serve_cnt = 0;
	block2_etags[0] = first_etag;
	block2_etags[1] = next_etag;
	block2_etag_lens[0] = sizeof(first_etag);
	block2_etag_lens[1] = sizeof(next_etag);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -EBADMSG);
	zassert_equal(block2_callback_count, 1);
	zassert_equal(block2_offsets[0], 128);
}


#if CONFIG_COAP_CLIENT_MESSAGE_SIZE >= 512
static int large_block_serve_cnt;

/* A 512-byte first block for a client configured with 256-byte blocks,
 * then a last block at the client's block size.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_large_block(int sock, void *buf, size_t max_len,
							     int flags,
							     struct net_sockaddr *src_addr,
							     net_socklen_t *addrlen)
{
	static uint8_t payload[512];
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	bool first = large_block_serve_cnt == 0;
	struct coap_packet pkt;

	zassert_ok(coap_packet_init(&pkt, buf, max_len, 1, COAP_TYPE_ACK, COAP_TOKEN_MAX_LEN,
				    token, COAP_RESPONSE_CODE_CONTENT,
				    get_next_pending_message_id()));
	zassert_ok(coap_append_option_int(&pkt, COAP_OPTION_BLOCK2,
					  first ? BIT(3) | COAP_BLOCK_512
						: (2 << 4) | COAP_BLOCK_256));
	zassert_ok(coap_packet_append_payload_marker(&pkt));
	zassert_ok(coap_packet_append_payload(&pkt, payload, first ? sizeof(payload) : 10));
	restore_token(buf);

	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);
	large_block_serve_cnt++;

	return pkt.offset;
}

/* RFC 7959, section 2.4: the first block may be larger than the client's
 * block size when the request carried no Block2 option.
 */
ZTEST(coap_client, test_blockwise_recv_larger_first_block)
{
	large_block_serve_cnt = 0;
	sent_block2_cnt = 0;
	block2_bytes_received = 0;
	block2_got_last_block = false;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_block2;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_large_block;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &block2_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	zassert_true(block2_got_last_block, "Transfer did not complete (%d)",
		     last_response_code);
	zassert_equal(block2_bytes_received, 512 + 10, "Unexpected payload length");
	zassert_equal(sent_block2_opts[1], (2 << 4) | COAP_BLOCK_256,
		      "Transfer must continue at offset 512");
}
#endif

ZTEST(coap_client, test_blockwise_recv_etag_consistent)
{
	static const uint8_t etag[] = {0xde, 0xad, 0xbe, 0xef};
	const uint8_t *const etags[BLOCK2_NUM_BLOCKS] = {etag, etag, etag};
	const uint8_t etag_lens[BLOCK2_NUM_BLOCKS] = {sizeof(etag), sizeof(etag), sizeof(etag)};

	block2_test_start(etags, etag_lens);

	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_true(block2_got_last_block, "Transfer did not complete");
	zassert_equal(block2_serve_cnt, BLOCK2_NUM_BLOCKS, "Unexpected number of blocks");
	zassert_equal(block2_bytes_received,
		      (BLOCK2_NUM_BLOCKS - 1) * BLOCK2_BLOCK_SIZE + BLOCK2_LAST_BLOCK_LEN,
		      "Unexpected payload length");
}

ZTEST(coap_client, test_blockwise_recv_no_etag)
{
	const uint8_t *const etags[BLOCK2_NUM_BLOCKS] = {NULL, NULL, NULL};
	const uint8_t etag_lens[BLOCK2_NUM_BLOCKS] = {0, 0, 0};

	block2_test_start(etags, etag_lens);

	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_true(block2_got_last_block, "Transfer did not complete");
	zassert_equal(block2_serve_cnt, BLOCK2_NUM_BLOCKS, "Unexpected number of blocks");
}

ZTEST(coap_client, test_blockwise_recv_etag_changed)
{
	static const uint8_t etag_old[] = {0x01, 0x02};
	static const uint8_t etag_new[] = {0x03, 0x04};
	const uint8_t *const etags[BLOCK2_NUM_BLOCKS] = {etag_old, etag_new, etag_new};
	const uint8_t etag_lens[BLOCK2_NUM_BLOCKS] = {sizeof(etag_old), sizeof(etag_new),
						      sizeof(etag_new)};

	block2_test_start(etags, etag_lens);

	zassert_equal(last_response_code, -EBADMSG, "Transfer should fail on ETag change");
	zassert_false(block2_got_last_block, "Transfer should not complete");
	zassert_equal(block2_serve_cnt, 2, "No further blocks should be requested");
}

ZTEST(coap_client, test_blockwise_recv_etag_malformed_ignored)
{
	/* RFC 7252, sections 5.4.1 and 5.4.3: an ETag exceeding 8 bytes is
	 * treated like an unrecognized elective option and silently ignored,
	 * so the transfer completes as if no ETag was sent. This path only
	 * runs for ETags that fit the coap_option value buffer (12 bytes
	 * here, CONFIG_COAP_EXTENDED_OPTIONS_LEN_VALUE with extended options
	 * enabled): parse_option() rejects longer values, making the block2
	 * lookup fail first, and such a response is treated as non-block-wise.
	 */
	static const uint8_t etag[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09};
	const uint8_t *const etags[BLOCK2_NUM_BLOCKS] = {etag, etag, etag};
	const uint8_t etag_lens[BLOCK2_NUM_BLOCKS] = {sizeof(etag), sizeof(etag), sizeof(etag)};

	block2_test_start(etags, etag_lens);

	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_true(block2_got_last_block, "Transfer did not complete");
	zassert_equal(block2_serve_cnt, BLOCK2_NUM_BLOCKS, "Unexpected number of blocks");
}

ZTEST(coap_client, test_blockwise_recv_etag_lost)
{
	static const uint8_t etag[] = {0x01, 0x02};
	const uint8_t *const etags[BLOCK2_NUM_BLOCKS] = {etag, NULL, NULL};
	const uint8_t etag_lens[BLOCK2_NUM_BLOCKS] = {sizeof(etag), 0, 0};

	block2_test_start(etags, etag_lens);

	zassert_equal(last_response_code, -EBADMSG, "Transfer should fail on ETag change");
	zassert_false(block2_got_last_block, "Transfer should not complete");
	zassert_equal(block2_serve_cnt, 2, "No further blocks should be requested");
}

ZTEST(coap_client, test_blockwise_bert_response_fails)
{
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2_bert;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	/* RFC 7959, section 2.2: SZX value 7 is reserved over UDP; the
	 * exchange fails instead of the payload reaching the application.
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -EINVAL, "Unexpected response");
}

ZTEST(coap_client, test_resend_request)
{
	ssize_t (*sendto_fakes[])(int, void *, size_t, int, const struct net_sockaddr *,
				  net_socklen_t) = {
		z_impl_zsock_sendto_custom_fake_no_reply,
		z_impl_zsock_sendto_custom_fake_block,
		z_impl_zsock_sendto_custom_fake,
	};

	SET_CUSTOM_FAKE_SEQ(z_impl_zsock_sendto, sendto_fakes, ARRAY_SIZE(sendto_fakes));
	set_socket_events(client.fd, ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	k_sleep(K_MSEC(MORE_THAN_ACK_TIMEOUT_MS));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 3);
}

ZTEST(coap_client, test_echo_option)
{
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

/* A request without payload is retried like one with a payload: as it was
 * sent, yet under a new token, since only an observation is bound to its token.
 */
ZTEST(coap_client, test_echo_option_no_payload)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

/* 4.01 with an Echo option as long as RFC 9175 allows: 40 bytes */
static ssize_t z_impl_zsock_recvfrom_custom_fake_echo_long(int sock, void *buf, size_t max_len,
							   int flags,
							   struct net_sockaddr *src_addr,
							   net_socklen_t *addrlen)
{
	static const uint8_t echo_value[40];
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	struct coap_packet response;

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_ACK,
				    sizeof(token), token, COAP_RESPONSE_CODE_UNAUTHORIZED,
				    get_next_pending_message_id()));
	zassert_ok(coap_packet_append_option(&response, COAP_OPTION_ECHO, echo_value,
					     sizeof(echo_value)));
	restore_token(buf);

	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	clear_socket_events(sock, ZSOCK_POLLIN);

	return response.offset;
}

/* An Echo option the client cannot hold is not answered with whatever value
 * it held before: the 4.01 goes to the application.
 */
ZTEST(coap_client, test_echo_option_too_long)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.user_data = &sem1,
	};

	if (sizeof(((struct coap_option *)NULL)->value) >= 40) {
		ztest_test_skip();
	}

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo_long;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_UNAUTHORIZED, "Unexpected response");
	zexpect_equal(z_impl_zsock_sendto_fake.call_count, 1, "The request must not be retried");
}

ZTEST(coap_client, test_echo_option_next_req)
{
	struct coap_client_request req = short_request;

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo_next_req;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	char *payload = "echo testing";

	req.method = COAP_METHOD_POST;
	req.payload = payload;
	req.len = strlen(payload);

	LOG_INF("Send next request");
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

/* Echo option of the last request sent: its length, negative without one,
 * and its value
 */
static int echo_sent_len;
static uint8_t echo_sent_value[sizeof("echo_value")];

/* Note the Echo option of a request and have it answered */
static ssize_t z_impl_zsock_sendto_custom_fake_note_echo(int sock, void *buf, size_t len,
							 int flags,
							 const struct net_sockaddr *dest_addr,
							 net_socklen_t addrlen)
{
	uint8_t type = (((uint8_t *)buf)[0] & 0x30) >> 4;

	if (type == COAP_TYPE_CON || type == COAP_TYPE_NON_CON) {
		struct coap_packet request = {0};
		struct coap_option option = {0};

		zassert_ok(coap_packet_parse(&request, buf, len, NULL, 0),
			   "Failed to parse packet");

		if (coap_find_options(&request, COAP_OPTION_ECHO, &option, 1) == 1) {
			zassert_true(option.len <= sizeof(echo_sent_value), "Echo option too long");
			echo_sent_len = option.len;
			memcpy(echo_sent_value, option.value, option.len);
		} else {
			echo_sent_len = -1;
		}
	}

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* A response of the server: its type and code, the value of its Echo option
 * if it has one, and whether it comes from recv_wrong_src_address. Each has an
 * Observe option, which only observe requests look at.
 */
struct echo_response {
	uint8_t type;
	uint8_t code;
	const char *echo;
	bool other_source;
};

static const struct echo_response *echo_responses;
static int echo_response_idx;

/* The next response of echo_responses. An Acknowledgment is a piggybacked
 * response to the last request, any other message a notification on its token.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_echo_responses(int sock, void *buf,
								size_t max_len, int flags,
								struct net_sockaddr *src_addr,
								net_socklen_t *addrlen)
{
	static uint8_t token[COAP_TOKEN_MAX_LEN];
	const struct echo_response *rsp = &echo_responses[echo_response_idx];
	uint16_t id = (uint16_t)(0x4242 + echo_response_idx);
	struct coap_packet response;

	echo_response_idx++;

	if (rsp->type == COAP_TYPE_ACK) {
		uint8_t request[TOKEN_OFFSET + COAP_TOKEN_MAX_LEN];

		restore_token(request);
		memcpy(token, request + TOKEN_OFFSET, sizeof(token));
		id = get_next_pending_message_id();
	}

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, rsp->type,
				    sizeof(token), token, rsp->code, id));
	zassert_ok(coap_append_option_int(&response, COAP_OPTION_OBSERVE, echo_response_idx));
	if (rsp->echo != NULL) {
		zassert_ok(coap_packet_append_option(&response, COAP_OPTION_ECHO, rsp->echo,
						     strlen(rsp->echo)));
	}

	if (rsp->other_source) {
		memcpy(src_addr, &recv_wrong_src_address, sizeof(recv_wrong_src_address));
		*addrlen = sizeof(recv_wrong_src_address);
	} else {
		fill_recv_src_addr(src_addr, addrlen);
	}

	clear_socket_events(sock, ZSOCK_POLLIN);

	return response.offset;
}

/* A response without Echo option leaves the value of an earlier one for the
 * next request.
 */
ZTEST(coap_client, test_echo_option_kept_over_response)
{
	static const struct echo_response responses[] = {
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, "echo_value", false},
		{COAP_TYPE_NON_CON, COAP_RESPONSE_CODE_CONTENT, NULL, false},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, false},
	};
	struct coap_client_request observe_req = short_request;

	observe_req.options[0] = (struct coap_client_option){
		.code = COAP_OPTION_OBSERVE,
		.len = 1,
	};
	observe_req.num_options = 1;

	echo_responses = responses;
	echo_response_idx = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_note_echo;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo_responses;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &observe_req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	wait_callbacks_done();

	/* A notification */
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	wait_callbacks_done();

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zexpect_equal(echo_sent_len, strlen("echo_value"), "Echo option value not sent");
	zexpect_mem_equal(echo_sent_value, "echo_value", strlen("echo_value"),
			  "Incorrect echo data");
}

/* Send short_request to an endpoint and wait for its response */
static void echo_request(const struct net_sockaddr *addr)
{
	zassert_ok(coap_client_req(&client, 0, addr, &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	wait_callbacks_done();
}

/* The Echo option value of a response is for the endpoint it came from
 * (RFC 9175 section 2.3): a request to another one does not carry it, the
 * next request to that endpoint does.
 */
ZTEST(coap_client, test_echo_option_next_req_other_endpoint)
{
	static const struct echo_response responses[] = {
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, "echo_value", false},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, true},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, false},
	};

	echo_responses = responses;
	echo_response_idx = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_note_echo;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo_responses;

	echo_request(net_sad(&dst_address));

	echo_request((const struct net_sockaddr *)&recv_wrong_src_address);
	zexpect_true(echo_sent_len < 0, "Echo option sent to another endpoint");

	echo_request(net_sad(&dst_address));
	zexpect_equal(echo_sent_len, strlen("echo_value"), "Echo option not sent to its endpoint");
	zexpect_mem_equal(echo_sent_value, "echo_value", strlen("echo_value"),
			  "Incorrect echo data");
}

/* On a connected socket a request without address goes to the peer, and a
 * value that came in on such a request is for the next one alike. A request
 * with an address in between is not taken for that endpoint.
 */
ZTEST(coap_client, test_echo_option_next_req_connected)
{
	static const struct echo_response responses[] = {
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, "echo_value", false},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, false},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, false},
	};

	echo_responses = responses;
	echo_response_idx = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_note_echo;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo_responses;

	echo_request(NULL);

	echo_request(net_sad(&dst_address));
	zexpect_true(echo_sent_len < 0, "Echo option sent to a request with an address");

	echo_request(NULL);
	zexpect_equal(echo_sent_len, strlen("echo_value"), "Echo option not sent to the peer");
	zexpect_mem_equal(echo_sent_value, "echo_value", strlen("echo_value"),
			  "Incorrect echo data");
}

/* An application that cancels its requests may close its socket, and a new
 * one connected to another server may get the same descriptor: the value kept
 * for the old peer does not go out on it.
 */
ZTEST(coap_client, test_echo_option_dropped_on_cancel)
{
	static const struct echo_response responses[] = {
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, "echo_value", false},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, false},
	};

	echo_responses = responses;
	echo_response_idx = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_note_echo;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo_responses;

	echo_request(NULL);

	coap_client_cancel_requests(&client);

	echo_request(NULL);
	zexpect_true(echo_sent_len < 0, "Echo option sent after the requests were cancelled");
}

/* A socket that failed is of no more use either, and the value kept for its
 * peer does not go out on one that takes its place.
 */
ZTEST(coap_client, test_echo_option_dropped_on_socket_error)
{
	static const struct echo_response responses[] = {
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, "echo_value", false},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, false},
	};
	uint8_t unanswered[TOKEN_OFFSET + COAP_TOKEN_MAX_LEN];

	echo_responses = responses;
	echo_response_idx = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_note_echo;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo_responses;

	echo_request(NULL);

	/* A request to an address, which the value is not for, keeps the
	 * socket polled until it fails.
	 */
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	set_socket_events(client.fd, ZSOCK_POLLERR);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	clear_socket_events(client.fd, ZSOCK_POLLERR);
	zexpect_equal(last_response_code, -EIO, "Unexpected response");
	wait_callbacks_done();

	/* Forget the request that got no response */
	(void)get_next_pending_message_id();
	restore_token(unanswered);

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_note_echo;
	echo_request(NULL);
	zexpect_true(echo_sent_len < 0, "Echo option sent after a socket failure");
}

/* The value another endpoint challenges a request with goes to that endpoint
 * in the retry, and does not take the place of the one kept for the first.
 */
ZTEST(coap_client, test_echo_option_challenge_other_endpoint)
{
	static const struct echo_response responses[] = {
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, "echo_value", false},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_UNAUTHORIZED, "other", true},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, true},
		{COAP_TYPE_ACK, COAP_RESPONSE_CODE_CONTENT, NULL, false},
	};

	echo_responses = responses;
	echo_response_idx = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_note_echo;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_echo_responses;

	echo_request(net_sad(&dst_address));

	echo_request((const struct net_sockaddr *)&recv_wrong_src_address);
	zexpect_equal(echo_sent_len, strlen("other"), "Challenge not answered");
	zexpect_mem_equal(echo_sent_value, "other", strlen("other"), "Incorrect echo data");

	echo_request(net_sad(&dst_address));
	zexpect_equal(echo_sent_len, strlen("echo_value"), "Echo option not sent to its endpoint");
	zexpect_mem_equal(echo_sent_value, "echo_value", strlen("echo_value"),
			  "Incorrect echo data");
}

ZTEST(coap_client, test_get_no_path)
{
	struct coap_client_request req = short_request;

	req.path[0] = '\0';
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EINVAL, "");
}

ZTEST(coap_client, test_send_large_data)
{
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &long_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

ZTEST(coap_client, test_blockwise_upload_no_stray_block2)
{
	/* Needs a payload larger than one message */
	if (sizeof(long_payload) - 1 <= CONFIG_COAP_CLIENT_MESSAGE_SIZE) {
		ztest_test_skip();
	}

	sent_upload_cnt = 0;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_blocks;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &long_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_true(sent_upload_cnt > 1, "Payload must span several block1 requests");

	/* The client did not ask for a block-wise response, so no request of a
	 * block-wise upload carries a block2 option.
	 */
	for (int i = 0; i < sent_upload_cnt; i++) {
		zassert_true(sent_block1_opts[i] >= 0, "Request %d must carry block1", i);
		zassert_equal(sent_upload_block2_opts[i], -ENOENT,
			      "Request %d must not carry block2", i);
	}
}

static int combined_block1;

static ssize_t z_impl_zsock_sendto_custom_fake_record_block1(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	struct coap_packet req = {0};

	zassert_ok(coap_packet_parse(&req, buf, len, NULL, 0));
	combined_block1 = coap_get_option_int(&req, COAP_OPTION_BLOCK1);

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* Answer the last block of an upload with a 2.04 carrying both the Block1
 * option and a Block2 option for a single-block response.
 */
/* With combined_more, a full first Block2 block of a longer response */
static bool combined_more;

static ssize_t z_impl_zsock_recvfrom_custom_fake_combined(int sock, void *buf, size_t max_len,
							  int flags, struct net_sockaddr *src_addr,
							  net_socklen_t *addrlen)
{
	static uint8_t payload[256] = "done";
	int block2 = combined_more ? BIT(3) | COAP_BLOCK_256 : COAP_BLOCK_256;
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	struct coap_packet pkt;

	if (GET_MORE(combined_block1)) {
		return z_impl_zsock_recvfrom_custom_fake(sock, buf, max_len, flags, src_addr,
							 addrlen);
	}

	zassert_ok(coap_packet_init(&pkt, buf, max_len, 1, COAP_TYPE_ACK, COAP_TOKEN_MAX_LEN,
				    token, COAP_RESPONSE_CODE_CHANGED,
				    get_next_pending_message_id()));
	zassert_ok(coap_append_option_int(&pkt, COAP_OPTION_BLOCK2, block2));
	zassert_ok(coap_append_option_int(&pkt, COAP_OPTION_BLOCK1, combined_block1));
	zassert_ok(coap_packet_append_payload_marker(&pkt));
	zassert_ok(coap_packet_append_payload(&pkt, payload,
					      combined_more ? sizeof(payload) : 4));
	restore_token(buf);

	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return pkt.offset;
}

ZTEST(coap_client, test_blockwise_upload_combined_block2)
{
	/* Needs a payload larger than one message */
	if (sizeof(long_payload) - 1 <= CONFIG_COAP_CLIENT_MESSAGE_SIZE) {
		ztest_test_skip();
	}

	combined_more = false;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_block1;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_combined;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &long_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_true(GET_BLOCK_NUM(combined_block1) > 0, "Payload must span several blocks");
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CHANGED, "Unexpected response (%d)",
		      last_response_code);
}

/* RFC 7959, section 3.3: retrieving the rest of a block-wise response to a
 * block-wise upload is not supported yet; the first block is not reported as
 * the whole response.
 */
ZTEST(coap_client, test_blockwise_upload_combined_block2_more)
{
	/* Needs a payload larger than one message */
	if (sizeof(long_payload) - 1 <= CONFIG_COAP_CLIENT_MESSAGE_SIZE) {
		ztest_test_skip();
	}

	combined_more = true;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_block1;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_combined;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &long_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, -ENOTSUP, "Unexpected response (%d)",
		      last_response_code);
}

ZTEST(coap_client, test_no_response)
{
	struct coap_transmission_parameters params = {
		.ack_timeout = LONG_ACK_TIMEOUT_MS,
		.coap_backoff_percent = 200,
		.max_retransmission = 0
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	set_socket_events(client.fd, ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, &params));

	k_sleep(K_MSEC(MORE_THAN_LONG_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, -ETIMEDOUT, "Unexpected response");
}

ZTEST(coap_client, test_response_from_wrong_source_ignored)
{
	struct coap_transmission_parameters params = {
		.ack_timeout = LONG_ACK_TIMEOUT_MS,
		.coap_backoff_percent = 200,
		.max_retransmission = 0
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_wrong_source;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, &params));

	/* The response comes from an address the request was not sent to and
	 * must not be matched to it; the request times out instead.
	 */
	k_sleep(K_MSEC(MORE_THAN_LONG_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, -ETIMEDOUT, "Unexpected response");
}

ZTEST(coap_client, test_piggybacked_response_wrong_mid_ignored)
{
	struct coap_transmission_parameters params = {
		.ack_timeout = LONG_ACK_TIMEOUT_MS,
		.coap_backoff_percent = 200,
		.max_retransmission = 0
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_wrong_mid;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, &params));

	/* An Acknowledgment whose message ID does not match the request must
	 * not be accepted on the token alone; the request times out instead.
	 */
	k_sleep(K_MSEC(MORE_THAN_LONG_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, -ETIMEDOUT, "Unexpected response");
}

ZTEST(coap_client, test_blockwise_short_block_fails)
{
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_block2_short;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	/* RFC 7959, section 2.3: a block with the more bit set whose payload
	 * does not match the block size fails the transfer.
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -EBADMSG, "Unexpected response");
}

ZTEST(coap_client, test_malformed_packet_ignored)
{
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_malformed;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	/* The malformed packet and the runt datagram are dropped without
	 * cancelling the exchange, and the valid response that follows
	 * completes it.
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

static int rst_sent_cnt;
static uint16_t rst_sent_id;

static ssize_t z_impl_zsock_sendto_custom_fake_record_rst(int sock, void *buf, size_t len,
							  int flags,
							  const struct net_sockaddr *dest_addr,
							  net_socklen_t addrlen)
{
	const uint8_t *data = buf;

	if (((data[0] >> 4) & 0x3) == COAP_TYPE_RESET) {
		zassert_equal(len, COAP_FIXED_HEADER_SIZE, "Reset must be Empty");
		rst_sent_id = ((uint16_t)data[2] << 8) | data[3];
		rst_sent_cnt++;
		return len;
	}

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* A zero-length datagram, then a valid response */
static ssize_t z_impl_zsock_recvfrom_custom_fake_empty(int sock, void *buf, size_t max_len,
						       int flags, struct net_sockaddr *src_addr,
						       net_socklen_t *addrlen)
{
	fill_recv_src_addr(src_addr, addrlen);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;

	return 0;
}

/* Malformed NON (reserved token length 15), then a zero-length datagram */
static ssize_t z_impl_zsock_recvfrom_custom_fake_malformed_non(int sock, void *buf,
							       size_t max_len, int flags,
							       struct net_sockaddr *src_addr,
							       net_socklen_t *addrlen)
{
	static const uint8_t pkt[] = {0x5F, 0x45, 0x56, 0x78};

	memcpy(buf, pkt, sizeof(pkt));
	fill_recv_src_addr(src_addr, addrlen);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_empty;

	return sizeof(pkt);
}

/* Malformed CON (reserved token length 15), then a malformed NON */
static ssize_t z_impl_zsock_recvfrom_custom_fake_malformed_con(int sock, void *buf,
							       size_t max_len, int flags,
							       struct net_sockaddr *src_addr,
							       net_socklen_t *addrlen)
{
	static const uint8_t pkt[] = {0x4F, 0x45, 0x12, 0x34};

	memcpy(buf, pkt, sizeof(pkt));
	fill_recv_src_addr(src_addr, addrlen);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_malformed_non;

	return sizeof(pkt);
}

/* RFC 7252, sections 4.2 and 4.3: a malformed CON is rejected with a Reset, a
 * malformed NON is silently ignored, and neither ends the exchange.
 */
ZTEST(coap_client, test_malformed_con_rejected)
{
	rst_sent_cnt = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_rst;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_malformed_con;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_equal(rst_sent_cnt, 1, "Expected one Reset");
	zassert_equal(rst_sent_id, 0x1234, "Reset must echo the message ID");
}

/* A truncated datagram that does not parse, then a valid response */
static ssize_t z_impl_zsock_recvfrom_custom_fake_truncated_con(int sock, void *buf,
							       size_t max_len, int flags,
							       struct net_sockaddr *src_addr,
							       net_socklen_t *addrlen)
{
	static const uint8_t pkt[] = {0x4F, 0x45, 0x12, 0x34};

	memcpy(buf, pkt, sizeof(pkt));
	fill_recv_src_addr(src_addr, addrlen);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;

	return max_len + 1;
}

/* A CON that does not parse because the receive buffer truncated it is not
 * rejected: it may be well-formed.
 */
ZTEST(coap_client, test_truncated_con_not_rejected)
{
	rst_sent_cnt = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_rst;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_truncated_con;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_equal(rst_sent_cnt, 0, "Truncated message must not be rejected");
}

#define RESP_OPT_MESSAGE_ID 0x4321

/* Message type and option of the response the fake below serves */
static uint8_t resp_opt_type;
static uint16_t resp_opt_code;

/* 2.05 response with one option of value "x". A piggybacked one carries the
 * message ID of the request, a separate one its own.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_option(int sock, void *buf, size_t max_len,
							int flags, struct net_sockaddr *src_addr,
							net_socklen_t *addrlen)
{
	static const uint8_t token[COAP_TOKEN_MAX_LEN];
	uint16_t message_id = get_next_pending_message_id();
	struct coap_packet response;

	if (resp_opt_type != COAP_TYPE_ACK) {
		message_id = RESP_OPT_MESSAGE_ID;
	}

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, resp_opt_type,
				    COAP_TOKEN_MAX_LEN, token, COAP_RESPONSE_CODE_CONTENT,
				    message_id));
	zassert_ok(coap_packet_append_option(&response, resp_opt_code, "x", 1));

	restore_token(buf);
	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return response.offset;
}

/* RFC 7252, section 5.4.1: a piggybacked response with an unrecognized
 * critical option is rejected, which for an Acknowledgment means silently.
 * Options that are only defined for requests count as unrecognized
 * (section 5.4), so does the OSCORE option for a client without OSCORE.
 */
ZTEST(coap_client, test_critical_option_piggybacked_rejected)
{
	static const uint16_t options[] = {
		COAP_OPTION_IF_MATCH,
		COAP_OPTION_URI_HOST,
		COAP_OPTION_IF_NONE_MATCH,
		COAP_OPTION_OSCORE,
		13, /* Unassigned */
		COAP_OPTION_ACCEPT,
		COAP_OPTION_PROXY_URI,
		COAP_OPTION_PROXY_SCHEME,
	};

	rst_sent_cnt = 0;
	resp_opt_type = COAP_TYPE_ACK;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_rst;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_option;

	ARRAY_FOR_EACH(options, i) {
		resp_opt_code = options[i];
		last_response_code = 0;

		zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request,
					   NULL));
		zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
		zassert_equal(last_response_code, -EBADMSG, "Response with option %u accepted",
			      options[i]);
		wait_callbacks_done();
	}

	zassert_equal(rst_sent_cnt, 0, "An Acknowledgment must not be answered");
	zassert_equal(z_impl_zsock_sendto_fake.call_count, ARRAY_SIZE(options),
		      "The requests must not be sent again");
}

/* A Confirmable response with an unrecognized critical option is rejected
 * with a Reset instead of being acknowledged (RFC 7252, section 4.2).
 */
ZTEST(coap_client, test_critical_option_con_rejected)
{
	rst_sent_cnt = 0;
	resp_opt_type = COAP_TYPE_CON;
	resp_opt_code = COAP_OPTION_IF_MATCH;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_rst;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_option;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -EBADMSG, "Unexpected response");
	zassert_equal(rst_sent_cnt, 1, "Expected one Reset");
	zassert_equal(rst_sent_id, RESP_OPT_MESSAGE_ID, "Reset must echo the message ID");
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 2,
		      "Only the request and the Reset must be sent");
}

/* The same goes for a Non-confirmable response (RFC 7252, section 4.3) */
ZTEST(coap_client, test_critical_option_non_rejected)
{
	struct coap_client_request req = short_request;

	req.confirmable = false;

	rst_sent_cnt = 0;
	resp_opt_type = COAP_TYPE_NON_CON;
	resp_opt_code = COAP_OPTION_IF_MATCH;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_rst;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_option;
	set_socket_events(client.fd, ZSOCK_POLLIN);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -EBADMSG, "Unexpected response");
	zassert_equal(rst_sent_cnt, 1, "Expected one Reset");
	zassert_equal(rst_sent_id, RESP_OPT_MESSAGE_ID, "Reset must echo the message ID");
}

/* An unrecognized elective option is ignored (RFC 7252, section 5.4.1) */
ZTEST(coap_client, test_elective_option_ignored)
{
	resp_opt_type = COAP_TYPE_ACK;
	/* From the range reserved for experiments */
	resp_opt_code = 65000;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_option;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

/* The registration is answered, then comes a notification with an option */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_option(int sock, void *buf,
								size_t max_len, int flags,
								struct net_sockaddr *src_addr,
								net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake(sock, buf, max_len, flags, src_addr,
							addrlen);

	/* The notification comes on the token of the registration */
	store_token(buf);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_option;
	set_socket_events(sock, ZSOCK_POLLIN);

	return ret;
}

/* The Reset that rejects a notification ends the observation at the server
 * (RFC 7641, section 3.6), so it ends at the client as well.
 */
ZTEST(coap_client, test_critical_option_notification_rejected)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.cb = coap_callback,
		.options = {{ .code = COAP_OPTION_OBSERVE, .value[0] = 0, .len = 1 }},
		.num_options = 1,
		.user_data = &sem1,
	};

	rst_sent_cnt = 0;
	resp_opt_type = COAP_TYPE_CON;
	resp_opt_code = COAP_OPTION_IF_MATCH;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_rst;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_option;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* The response to the registration, then the error */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -EBADMSG, "Unexpected response");
	zassert_equal(rst_sent_cnt, 1, "Expected one Reset");
	zassert_equal(rst_sent_id, RESP_OPT_MESSAGE_ID, "Reset must echo the message ID");
	wait_callbacks_done();

	zassert_equal(coap_client_reregister_observe(&client, &req), -ENOENT,
		      "Observation still ongoing");
}

static int deregister_on_error_ret;

static void coap_callback_deregister_on_error(const struct coap_client_response_data *data,
					      void *user_data);

static struct coap_client_request deregister_on_error_req = {
	.method = COAP_METHOD_GET,
	.confirmable = true,
	.path = TEST_PATH,
	.cb = coap_callback_deregister_on_error,
	.options = {{ .code = COAP_OPTION_OBSERVE, .value[0] = 0, .len = 1 }},
	.num_options = 1,
	.user_data = &sem1,
};

/* Deregisters the observation when it fails; the server answers with 2.05 */
static void coap_callback_deregister_on_error(const struct coap_client_response_data *data,
					      void *user_data)
{
	if (data->result_code == -EBADMSG) {
		z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
		deregister_on_error_ret =
			coap_client_deregister_observe(&client, &deregister_on_error_req);
	}

	coap_callback(data, user_data);
}

/* A deregister sent from the callback of the rejected notification owns the
 * request slot: it is not released under it, and its response is delivered.
 */
ZTEST(coap_client, test_critical_option_notification_deregister_in_callback)
{
	rst_sent_cnt = 0;
	deregister_on_error_ret = -1;
	resp_opt_type = COAP_TYPE_CON;
	resp_opt_code = COAP_OPTION_IF_MATCH;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_rst;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_option;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &deregister_on_error_req,
				   NULL));

	/* The response to the registration, the error, the response to the deregister */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)),
		   "Deregister not completed");
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_ok(deregister_on_error_ret, "Deregister refused");
	zassert_equal(rst_sent_cnt, 1, "Expected one Reset");
}

ZTEST(coap_client, test_separate_response)
{
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_empty_ack;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

/* A request answered by a separate response is held, but a new request takes
 * it when no request is free.
 */
ZTEST(coap_client, test_separate_response_frees_request)
{
	struct coap_client_request req = short_request;

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_empty_ack;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	k_sleep(K_MSEC(10));

	req.user_data = NULL;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		zexpect_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL),
			   "Request %d found no free slot", i);
	}
}

ZTEST(coap_client, test_separate_response_lost)
{
	struct coap_client_request req = short_request;

	req.user_data = &sem1;

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_only_ack;
	set_socket_events(client.fd, ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(COAP_SEPARATE_TIMEOUT)));
	zassert_equal(last_response_code, -ETIMEDOUT, "");
}

ZTEST(coap_client, test_separate_response_ack_fail)
{
	struct coap_client_request req = short_request;

	req.user_data = &sem1;

	ssize_t (*sendto_fakes[])(int, void *, size_t, int, const struct net_sockaddr *,
				  net_socklen_t) = {
		z_impl_zsock_sendto_custom_fake,
		z_impl_zsock_sendto_custom_fake_err,
	};

	SET_CUSTOM_FAKE_SEQ(z_impl_zsock_sendto, sendto_fakes, ARRAY_SIZE(sendto_fakes));
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_empty_ack;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(COAP_SEPARATE_TIMEOUT)));
	zassert_equal(last_response_code, -ENETDOWN, "");
}

ZTEST(coap_client, test_separate_response_connected)
{
	struct coap_client_request req = short_request;

	req.user_data = &sem1;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_connected;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_connected;

	/* addr == NULL models a connected transport that does not report a
	 * per-packet source address on recvfrom(). The empty ACK sent for the
	 * CON response must therefore be sent on the connected socket, which
	 * z_impl_zsock_sendto_custom_fake_connected asserts.
	 */
	zassert_ok(coap_client_req(&client, 0, NULL, &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

ZTEST(coap_client, test_separate_response_reply_to_source)
{
	struct coap_client_request req = short_request;

	req.user_data = &sem1;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_check_reply_addr;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_response;

	/* Connectionless transport: recvfrom() reports the source, so the empty
	 * ACK for the CON response must be addressed to that source.
	 */
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

ZTEST(coap_client, test_separate_response_req_addr_no_src)
{
	struct coap_client_request req = short_request;

	req.user_data = &sem1;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_check_req_addr;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_connected;

	/* The request provides a destination address, but recvfrom() reports no
	 * source (connected socket used with an explicit peer). The ACK must
	 * fall back to the request's address rather than a bogus one.
	 */
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

ZTEST(coap_client, test_multiple_requests)
{
	struct coap_client_request req1 = short_request;
	struct coap_client_request req2 = short_request;

	req1.user_data = &sem1;
	req2.user_data = &sem2;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req1, NULL));
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req2, NULL));

	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	last_response_code = 0;
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

ZTEST(coap_client, test_unmatching_tokens)
{
	struct coap_transmission_parameters params = {
		.ack_timeout = LONG_ACK_TIMEOUT_MS,
		.coap_backoff_percent = 200,
		.max_retransmission = 0
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_unmatching;
	set_socket_events(client.fd, ZSOCK_POLLIN | ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, &params));

	k_sleep(K_MSEC(MORE_THAN_LONG_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, -ETIMEDOUT, "Unexpected response");
}

ZTEST(coap_client, test_multiple_clients)
{
	struct coap_client_request req1 = short_request;
	struct coap_client_request req2 = long_request;

	req1.user_data = &sem1;
	req2.user_data = &sem2;

	zassert_ok(coap_client_req(&client, client.fd, net_sad(&dst_address), &req1, NULL));
	zassert_ok(coap_client_req(&client2, client2.fd, net_sad(&dst_address), &req2, NULL));

	/* ensure we got both responses */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}


ZTEST(coap_client, test_poll_err)
{
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	set_socket_events(client.fd, ZSOCK_POLLERR);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, -EIO, "Unexpected response");
}

ZTEST(coap_client, test_poll_err_after_response)
{
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	set_socket_events(client.fd, ZSOCK_POLLIN);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	set_socket_events(client.fd, ZSOCK_POLLERR);
	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
}

ZTEST(coap_client, test_poll_err_on_another_sock)
{
	struct coap_client_request req1 = short_request;
	struct coap_client_request req2 = short_request;

	req1.user_data = &sem1;
	req2.user_data = &sem2;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	set_socket_events(client.fd, ZSOCK_POLLERR);

	zassert_ok(coap_client_req(&client2, client2.fd, net_sad(&dst_address), &req2, NULL));
	zassert_ok(coap_client_req(&client, client.fd, net_sad(&dst_address), &req1, NULL));

	set_socket_events(client2.fd, ZSOCK_POLLIN);

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -EIO, "");
	zassert_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "");
}

ZTEST(coap_client, test_duplicate_response)
{
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_duplicate_response;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	zassert_equal(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)), -EAGAIN, "");
}

static uint8_t same_mid_token[COAP_TOKEN_MAX_LEN];

static ssize_t z_impl_zsock_sendto_custom_fake_same_mid(int sock, void *buf, size_t len, int flags,
							const struct net_sockaddr *dest_addr,
							net_socklen_t addrlen)
{
	uint8_t *buf_u8 = buf;

	/* A request, not the Acknowledgment of its response */
	if ((buf_u8[0] & 0x30) == 0) {
		memcpy(same_mid_token, buf_u8 + TOKEN_OFFSET, sizeof(same_mid_token));
		set_socket_events(sock, ZSOCK_POLLIN);
	}

	return 1;
}

/* Separate Confirmable 2.05, under the same message ID for every request */
static ssize_t z_impl_zsock_recvfrom_custom_fake_same_mid(int sock, void *buf, size_t max_len,
							  int flags, struct net_sockaddr *src_addr,
							  net_socklen_t *addrlen)
{
	uint8_t data[] = {0x48, 0x45, 0x73, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

	memcpy(data + TOKEN_OFFSET, same_mid_token, sizeof(same_mid_token));
	memcpy(buf, data, sizeof(data));

	fill_recv_src_addr(src_addr, addrlen);

	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(data);
}

/* A socket is an endpoint of its own: a response on another socket is no
 * duplicate of one with the same source and message ID on the first.
 */
ZTEST(coap_client, test_duplicate_response_other_socket)
{
	static const int socks[] = {0, 1, 0};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;

	ARRAY_FOR_EACH(socks, i) {
		last_response_code = 0;

		zassert_ok(coap_client_req(&client, socks[i], net_sad(&dst_address),
					   &short_request, NULL));

		zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
		zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT,
			      "Unexpected response on socket %d", socks[i]);

		/* The request is held for its exchange lifetime; with none
		 * left the client may change sockets.
		 */
		k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	}

	zassert_equal(z_impl_zsock_recvfrom_fake.call_count, ARRAY_SIZE(socks));
}

/* A socket closed after the requests are cancelled is replaced by another one,
 * which may get the same descriptor: a response on it is no duplicate of one
 * received before.
 */
ZTEST(coap_client, test_duplicate_response_after_cancel)
{
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	/* The request is over once its callback has returned */
	wait_callbacks_done();
	coap_client_cancel_requests(&client);

	last_response_code = 0;
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	zexpect_equal(z_impl_zsock_recvfrom_fake.call_count, 2);
}

/* A socket that failed is replaced by another one, which may get the same
 * descriptor: a response on it is no duplicate of one received before.
 */
ZTEST(coap_client, test_duplicate_response_after_socket_error)
{
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	/* The socket is still polled, for the exchange lifetime of the request */
	set_socket_events(client.fd, ZSOCK_POLLERR);
	k_sleep(K_MSEC(MORE_THAN_ACK_TIMEOUT_MS));
	clear_socket_events(client.fd, ZSOCK_POLLERR);

	last_response_code = 0;
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	zassert_equal(z_impl_zsock_recvfrom_fake.call_count, 2);
}

static int same_mid_req_cnt;
static int same_mid_ack_cnt;

/* As the fake above for the first request only, counting the replies */
static ssize_t z_impl_zsock_sendto_custom_fake_same_mid_once(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	uint8_t type = (((uint8_t *)buf)[0] >> 4) & 0x3;

	if (type == COAP_TYPE_ACK) {
		same_mid_ack_cnt++;
	} else if (type == COAP_TYPE_RESET) {
		rst_sent_cnt++;
	} else if (same_mid_req_cnt == 0) {
		same_mid_req_cnt++;
		return z_impl_zsock_sendto_custom_fake_same_mid(sock, buf, len, flags, dest_addr,
								addrlen);
	} else {
		/* A later request gets no answer */
	}

	return 1;
}

/* A server that missed the Acknowledgment repeats its response for longer
 * than the request is held. The late copy is acknowledged again, not rejected.
 */
ZTEST(coap_client, test_duplicate_response_after_exchange)
{
	same_mid_req_cnt = 0;
	same_mid_ack_cnt = 0;
	rst_sent_cnt = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid_once;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
	zassert_equal(same_mid_ack_cnt, 1);

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));

	/* The socket is polled for another request, which gets no answer */
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &long_request, NULL));
	set_socket_events(0, ZSOCK_POLLIN);

	zassert_equal(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)), -EAGAIN,
		      "Duplicate delivered");
	zassert_equal(z_impl_zsock_recvfrom_fake.call_count, 2);
	zassert_equal(same_mid_ack_cnt, 2);
	zassert_equal(rst_sent_cnt, 0, "Duplicate rejected");
}

/* A server that missed the Acknowledgment repeats its separate response after
 * newer responses pushed it out of the duplicate cache. The request is still
 * held, so the late copy is acknowledged again, not rejected.
 */
ZTEST(coap_client, test_duplicate_response_after_cache_overwrite)
{
	struct net_sockaddr *dst = net_sad(&dst_address);

	same_mid_req_cnt = 0;
	same_mid_ack_cnt = 0;
	rst_sent_cnt = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid_once;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;

	zassert_ok(coap_client_req(&client, 0, dst, &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	wait_callbacks_done();
	zassert_equal(same_mid_ack_cnt, 1);

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	for (int i = 0; i < CONFIG_COAP_CLIENT_DEDUP_CACHE_SIZE; i++) {
		zassert_ok(coap_client_req(&client, 0, dst, &short_request, NULL));
		zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
		wait_callbacks_done();
	}

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid_once;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;
	set_socket_events(client.fd, ZSOCK_POLLIN);

	zassert_equal(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)), -EAGAIN,
		      "Duplicate delivered");
	zexpect_equal(same_mid_ack_cnt, 2, "Duplicate not acknowledged");
	zexpect_equal(rst_sent_cnt, 0, "Duplicate rejected");
}

/* A request on another socket is refused while a request is ongoing. The refusal must
 * not take the request that is held for the late copy of a response, as no request is made.
 */
ZTEST(coap_client, test_held_request_kept_on_socket_conflict)
{
	struct net_sockaddr *dst = net_sad(&dst_address);

	same_mid_req_cnt = 0;
	same_mid_ack_cnt = 0;
	rst_sent_cnt = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid_once;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;

	zassert_ok(coap_client_req(&client, 0, dst, &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	wait_callbacks_done();
	zassert_equal(same_mid_ack_cnt, 1);

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	for (int i = 0; i < CONFIG_COAP_CLIENT_DEDUP_CACHE_SIZE; i++) {
		zassert_ok(coap_client_req(&client, 0, dst, &short_request, NULL));
		zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
		wait_callbacks_done();
	}

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	zassert_ok(coap_client_req(&client, 0, dst, &short_request, NULL));

	zassert_equal(coap_client_req(&client, 1, dst, &short_request, NULL), -EALREADY);

	same_mid_req_cnt = 1;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid_once;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;
	set_socket_events(client.fd, ZSOCK_POLLIN);

	zassert_equal(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)), -EAGAIN,
		      "Duplicate delivered");
	zexpect_equal(same_mid_ack_cnt, 2, "Duplicate not acknowledged");
	zexpect_equal(rst_sent_cnt, 0, "Duplicate rejected");
}

/* A response is remembered for a time only, after which its message ID may
 * come again.
 */
ZTEST(coap_client, test_duplicate_response_after_lifetime)
{
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_same_mid;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_same_mid;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	k_sleep(K_SECONDS(CONFIG_COAP_CLIENT_DEDUP_LIFETIME + 1));

	last_response_code = 0;
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");

	zassert_equal(z_impl_zsock_recvfrom_fake.call_count, 2);
}

ZTEST(coap_client, test_observe)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.payload = short_payload,
		.len = sizeof(short_payload) - 1,
		.options = { {
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		} },
		.num_options = 1,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED, "");

	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
}

/* Captures the token from the first outgoing packet (subscribe), then falls through to the
 * normal sendto fake.
 */
static ssize_t
z_impl_zsock_sendto_custom_fake_observe_subscribe(int sock, void *buf, size_t len, int flags,
						  const struct net_sockaddr *dest_addr,
						  net_socklen_t addrlen)
{
	memcpy(saved_observe_token, (uint8_t *)buf + TOKEN_OFFSET, COAP_TOKEN_MAX_LEN);
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* Uri-Query carried by the deregister and re-registration tests; RFC 7641 requires a re-sent
 * observe GET to repeat the options of the registration request.
 */
#define TEST_QUERY "id=1"

/* Check a re-sent observe GET: CON/NON type, Observe option value (1 for deregister, 0 for
 * re-registration), the token of the original registration and its Uri-Query option.
 */
static void verify_observe_resend_packet(void *buf, size_t len, uint8_t expected_type,
					 int expected_observe)
{
	struct coap_packet pkt = {0};
	struct coap_option obs_opt = {0};
	struct coap_option query_opt = {0};
	uint8_t token[COAP_TOKEN_MAX_LEN];
	int ret;

	ret = coap_packet_parse(&pkt, buf, len, NULL, 0);
	zassert_ok(ret, "Failed to parse observe packet");

	zassert_equal(coap_header_get_type(&pkt), expected_type, "Unexpected CON/NON type");

	ret = coap_find_options(&pkt, COAP_OPTION_OBSERVE, &obs_opt, 1);
	zassert_equal(ret, 1, "Observe option missing");
	zassert_equal(coap_option_value_to_int(&obs_opt), expected_observe,
		      "Unexpected Observe option value");

	coap_header_get_token(&pkt, token);
	zassert_mem_equal(token, saved_observe_token, COAP_TOKEN_MAX_LEN,
			  "Token must match original observe token");

	ret = coap_find_options(&pkt, COAP_OPTION_URI_QUERY, &query_opt, 1);
	zassert_equal(ret, 1, "Uri-Query option missing");
	zassert_equal(query_opt.len, strlen(TEST_QUERY), "Unexpected Uri-Query length");
	zassert_mem_equal(query_opt.value, TEST_QUERY, query_opt.len, "Unexpected Uri-Query value");
}

static ssize_t z_impl_zsock_sendto_custom_fake_deregister_con(int sock, void *buf, size_t len,
							      int flags,
							      const struct net_sockaddr *dest_addr,
							      net_socklen_t addrlen)
{
	verify_observe_resend_packet(buf, len, COAP_TYPE_CON, 1);
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t z_impl_zsock_sendto_custom_fake_deregister_non(int sock, void *buf, size_t len,
							      int flags,
							      const struct net_sockaddr *dest_addr,
							      net_socklen_t addrlen)
{
	verify_observe_resend_packet(buf, len, COAP_TYPE_NON_CON, 1);
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t z_impl_zsock_sendto_custom_fake_reregister_con(int sock, void *buf, size_t len,
							      int flags,
							      const struct net_sockaddr *dest_addr,
							      net_socklen_t addrlen)
{
	verify_observe_resend_packet(buf, len, COAP_TYPE_CON, 0);
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* Deliver one NON notification on the registration token, then fall back to the default
 * recvfrom fake.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_notification(int sock, void *buf,
								      size_t max_len, int flags,
								      struct net_sockaddr *src_addr,
								      net_socklen_t *addrlen)
{
	static const uint8_t payload[] = "notification";
	struct coap_packet pkt;

	zassert_ok(coap_packet_init(&pkt, buf, max_len, 1, COAP_TYPE_NON_CON, COAP_TOKEN_MAX_LEN,
				    saved_observe_token, COAP_RESPONSE_CODE_CONTENT, 0x7000));
	zassert_ok(coap_append_option_int(&pkt, COAP_OPTION_OBSERVE, 7));
	zassert_ok(coap_packet_append_payload_marker(&pkt));
	zassert_ok(coap_packet_append_payload(&pkt, payload, sizeof(payload) - 1));

	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;

	return pkt.offset;
}

/* Same as reregister_con, but without signalling POLLIN: the response is delivered by the
 * test with set_socket_events() once it has checked the slot is busy.
 */
static ssize_t
z_impl_zsock_sendto_custom_fake_reregister_con_hold(int sock, void *buf, size_t len, int flags,
						    const struct net_sockaddr *dest_addr,
						    net_socklen_t addrlen)
{
	uint16_t mid = (((uint8_t *)buf)[2] << 8) | ((uint8_t *)buf)[3];

	verify_observe_resend_packet(buf, len, COAP_TYPE_CON, 0);
	store_token(buf);
	set_next_pending_message_id(mid);

	return 1;
}

static ssize_t z_impl_zsock_sendto_custom_fake_reregister_non(int sock, void *buf, size_t len,
							      int flags,
							      const struct net_sockaddr *dest_addr,
							      net_socklen_t addrlen)
{
	verify_observe_resend_packet(buf, len, COAP_TYPE_NON_CON, 0);
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* How many times in a row the server challenges an observe refresh */
static int reregister_echo_challenges = 1;

/* The retry of an observe refresh the server challenged with an Echo option: the
 * refresh as it was sent, on the registration token, plus one Echo option.
 */
static ssize_t z_impl_zsock_sendto_custom_fake_reregister_echo(int sock, void *buf, size_t len,
							       int flags,
							       const struct net_sockaddr *dest_addr,
							       net_socklen_t addrlen)
{
	struct coap_packet pkt = {0};
	struct coap_option options[2] = {0};

	verify_observe_resend_packet(buf, len, COAP_TYPE_CON, 0);
	zassert_ok(coap_packet_parse(&pkt, buf, len, NULL, 0), "Failed to parse observe packet");
	zassert_equal(coap_find_options(&pkt, COAP_OPTION_ECHO, options, ARRAY_SIZE(options)), 1,
		      "Expected one Echo option");
	zassert_mem_equal(options[0].value, "echo_value", options[0].len, "Incorrect echo data");

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* The retry of a Non-confirmable refresh, which the server answers in turn */
static ssize_t z_impl_zsock_sendto_custom_fake_reregister_non_echo(
	int sock, void *buf, size_t len, int flags, const struct net_sockaddr *dest_addr,
	net_socklen_t addrlen)
{
	struct coap_packet pkt = {0};
	struct coap_option options[2] = {0};

	verify_observe_resend_packet(buf, len, COAP_TYPE_NON_CON, 0);
	zassert_ok(coap_packet_parse(&pkt, buf, len, NULL, 0), "Failed to parse observe packet");
	zassert_equal(coap_find_options(&pkt, COAP_OPTION_ECHO, options, ARRAY_SIZE(options)), 1,
		      "Expected one Echo option");
	zassert_mem_equal(options[0].value, "echo_value", options[0].len, "Incorrect echo data");

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;
	set_socket_events(sock, ZSOCK_POLLIN);

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

/* Non-confirmable 4.01 with an Echo option, under a message ID of the server */
static ssize_t z_impl_zsock_recvfrom_custom_fake_reregister_non_echo(
	int sock, void *buf, size_t max_len, int flags, struct net_sockaddr *src_addr,
	net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake_echo(sock, buf, max_len, flags, src_addr,
							     addrlen);
	uint8_t *data = buf;

	data[0] = (data[0] & 0xcf) | (COAP_TYPE_NON_CON << 4);
	data[2] = 0x77;
	data[3] = 0x11;

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_non_echo;

	return ret;
}

/* Answer 4.01 with an Echo option, then expect the refresh to be retried; the
 * retry is challenged again while reregister_echo_challenges says so.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_reregister_echo(int sock, void *buf,
								 size_t max_len, int flags,
								 struct net_sockaddr *src_addr,
								 net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake_echo(sock, buf, max_len, flags, src_addr,
							     addrlen);

	if (reregister_echo_challenges > 1) {
		reregister_echo_challenges--;
		z_impl_zsock_recvfrom_fake.custom_fake =
			z_impl_zsock_recvfrom_custom_fake_reregister_echo;
	} else {
		z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	}
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_echo;

	return ret;
}

/* The ETag a refresh validates with (RFC 7641 section 3.3.1 lets it differ from
 * the registration's options), and whether the last observe GET sent carried it.
 */
static const uint8_t test_etag[] = {0x12, 0x34, 0x56};
static bool sent_observe_etag;

static void verify_observe_etag(void *buf, size_t len)
{
	struct coap_packet pkt = {0};
	struct coap_option etag_opts[2] = {0};
	int ret;

	zassert_ok(coap_packet_parse(&pkt, buf, len, NULL, 0), "Failed to parse observe packet");
	ret = coap_find_options(&pkt, COAP_OPTION_ETAG, etag_opts, ARRAY_SIZE(etag_opts));
	sent_observe_etag = ret == 1;
	if (ret > 0) {
		zassert_equal(ret, 1, "Only the refresh's ETag is expected");
		zassert_equal(etag_opts[0].len, sizeof(test_etag), "Unexpected ETag length");
		zassert_mem_equal(etag_opts[0].value, test_etag, sizeof(test_etag),
				  "Unexpected ETag value");
	}
}

static ssize_t
z_impl_zsock_sendto_custom_fake_observe_subscribe_etag(int sock, void *buf, size_t len, int flags,
						       const struct net_sockaddr *dest_addr,
						       net_socklen_t addrlen)
{
	verify_observe_etag(buf, len);
	return z_impl_zsock_sendto_custom_fake_observe_subscribe(sock, buf, len, flags, dest_addr,
								 addrlen);
}

static ssize_t
z_impl_zsock_sendto_custom_fake_reregister_con_etag(int sock, void *buf, size_t len, int flags,
						    const struct net_sockaddr *dest_addr,
						    net_socklen_t addrlen)
{
	verify_observe_etag(buf, len);
	verify_observe_resend_packet(buf, len, COAP_TYPE_CON, 0);
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t
z_impl_zsock_sendto_custom_fake_deregister_con_etag(int sock, void *buf, size_t len, int flags,
						    const struct net_sockaddr *dest_addr,
						    net_socklen_t addrlen)
{
	verify_observe_etag(buf, len);
	verify_observe_resend_packet(buf, len, COAP_TYPE_CON, 1);
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t
z_impl_zsock_sendto_custom_fake_reregister_echo_etag(int sock, void *buf, size_t len, int flags,
						     const struct net_sockaddr *dest_addr,
						     net_socklen_t addrlen)
{
	verify_observe_etag(buf, len);
	return z_impl_zsock_sendto_custom_fake_reregister_echo(sock, buf, len, flags, dest_addr,
							       addrlen);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_reregister_echo_etag(
	int sock, void *buf, size_t max_len, int flags, struct net_sockaddr *src_addr,
	net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake_reregister_echo(sock, buf, max_len, flags,
									src_addr, addrlen);

	z_impl_zsock_sendto_fake.custom_fake =
		z_impl_zsock_sendto_custom_fake_reregister_echo_etag;

	return ret;
}

static int observe_seq_idx;
static const int observe_seq_values[] = {2, 5, 3, 6};
static int observe_notifications_delivered;

/* Serve one notification per receive, with Observe option values taken from
 * observe_seq_values: an initial piggybacked response followed by
 * Non-confirmable notifications with fresh message IDs.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_reorder(int sock, void *buf,
								 size_t max_len, int flags,
								 struct net_sockaddr *src_addr,
								 net_socklen_t *addrlen)
{
	struct coap_packet response;
	static uint16_t message_id;
	bool first = observe_seq_idx == 0;
	bool last = observe_seq_idx == (ARRAY_SIZE(observe_seq_values) - 1);

	zassert_true(observe_seq_idx < ARRAY_SIZE(observe_seq_values), "Too many receives");

	if (first) {
		message_id = get_next_pending_message_id();
	} else {
		message_id++;
	}

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1,
				    first ? COAP_TYPE_ACK : COAP_TYPE_NON_CON,
				    COAP_TOKEN_MAX_LEN, saved_observe_token,
				    COAP_RESPONSE_CODE_CONTENT, message_id));
	zassert_ok(coap_append_option_int(&response, COAP_OPTION_OBSERVE,
					  observe_seq_values[observe_seq_idx]));
	zassert_ok(coap_packet_append_payload_marker(&response));
	zassert_ok(coap_packet_append_payload(&response, (const uint8_t *)"n", 1));

	fill_recv_src_addr(src_addr, addrlen);

	observe_seq_idx++;
	if (last) {
		clear_socket_events(sock, ZSOCK_POLLIN);
	} else {
		set_socket_events(sock, ZSOCK_POLLIN);
	}

	return response.offset;
}

static void observe_count_cb(const struct coap_client_response_data *data, void *user_data)
{
	if (data->result_code >= 0) {
		observe_notifications_delivered++;
	}
	last_response_code = data->result_code;
}

static int observe_oneshot_seq;

/* Serve a single notification with the Observe value from observe_oneshot_seq;
 * the test re-arms POLLIN for each further notification.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_oneshot(int sock, void *buf,
								 size_t max_len, int flags,
								 struct net_sockaddr *src_addr,
								 net_socklen_t *addrlen)
{
	struct coap_packet response;
	static uint16_t message_id;
	uint16_t pending = get_next_pending_message_id();
	bool first = pending != UINT16_MAX;

	message_id = first ? pending : (uint16_t)(message_id + 1U);

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1,
				    first ? COAP_TYPE_ACK : COAP_TYPE_NON_CON,
				    COAP_TOKEN_MAX_LEN, saved_observe_token,
				    COAP_RESPONSE_CODE_CONTENT, message_id));
	zassert_ok(coap_append_option_int(&response, COAP_OPTION_OBSERVE, observe_oneshot_seq));
	zassert_ok(coap_packet_append_payload_marker(&response));
	zassert_ok(coap_packet_append_payload(&response, (const uint8_t *)"n", 1));

	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return response.offset;
}

ZTEST(coap_client, test_observe_freshness_timeout)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.cb = observe_count_cb,
		.options = { {
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		} },
		.num_options = 1,
	};

	observe_notifications_delivered = 0;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_oneshot;

	observe_oneshot_seq = 5;
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	k_sleep(K_MSEC(1000));
	zassert_equal(observe_notifications_delivered, 1, "Initial notification not delivered");

	/* A stale value within 128 seconds is dropped */
	observe_oneshot_seq = 3;
	set_socket_events(client.fd, ZSOCK_POLLIN);
	k_sleep(K_MSEC(1000));
	zassert_equal(observe_notifications_delivered, 1, "Stale notification not dropped");

	/* RFC 7641, section 3.4: after 128 seconds any value is fresh again */
	k_sleep(K_SECONDS(129));
	observe_oneshot_seq = 2;
	set_socket_events(client.fd, ZSOCK_POLLIN);
	k_sleep(K_MSEC(1000));
	zassert_equal(observe_notifications_delivered, 2,
		      "Notification after the freshness timeout dropped");
}

ZTEST(coap_client, test_observe_reordered_notification_dropped)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.cb = observe_count_cb,
		.options = { {
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		} },
		.num_options = 1,
	};

	observe_seq_idx = 0;
	observe_notifications_delivered = 0;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_reorder;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* The notifications carry Observe values 2, 5, 3 and 6; the one with
	 * value 3 arrives after 5 and is stale (RFC 7641, section 3.4), so
	 * only three notifications reach the application.
	 */
	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(observe_seq_idx, ARRAY_SIZE(observe_seq_values),
		      "All notifications must be served");
	zassert_equal(observe_notifications_delivered, 3,
		      "Reordered notification must be dropped");
}

/* Piggybacked response to the registration with code obs_end_code and no Observe option */
static uint8_t obs_end_code;

static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_end(int sock, void *buf, size_t max_len,
							     int flags,
							     struct net_sockaddr *src_addr,
							     net_socklen_t *addrlen)
{
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	struct coap_packet pkt;

	zassert_ok(coap_packet_init(&pkt, buf, max_len, 1, COAP_TYPE_ACK, COAP_TOKEN_MAX_LEN,
				    token, obs_end_code, get_next_pending_message_id()));
	restore_token(buf);

	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return pkt.offset;
}

/* RFC 7641, sections 3.2 and 4.1: a 2.xx response without Observe option or a
 * non-2.xx response ends the observation.
 */
ZTEST(coap_client, test_observe_ended_by_server)
{
	static const uint8_t codes[] = {COAP_RESPONSE_CODE_CONTENT, COAP_RESPONSE_CODE_NOT_FOUND};
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.cb = coap_callback,
		.options = {{ .code = COAP_OPTION_OBSERVE, .value[0] = 0, .len = 1 }},
		.num_options = 1,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_end;

	for (int i = 0; i < ARRAY_SIZE(codes); i++) {
		obs_end_code = codes[i];
		zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
		zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
		zassert_equal(last_response_code, codes[i]);
		wait_callbacks_done();

		zassert_equal(coap_client_reregister_observe(&client, &req), -ENOENT,
			      "Observation ended by 0x%02x still ongoing", codes[i]);
	}
}

ZTEST(coap_client, test_observe_deregister_con)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* Wait for subscription confirmation */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* Deregister: CON packet with Observe=1 and same token; server ACKs with 2.05 */
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_deregister_con;
	zassert_ok(coap_client_deregister_observe(&client, &req));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
}

ZTEST(coap_client, test_observe_deregister_non)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* NON: sendto does not trigger POLLIN; manually deliver a subscription notification */
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* Deregister: NON packet with Observe=1 and same token; released immediately */
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_deregister_non;
	zassert_ok(coap_client_deregister_observe(&client, &req));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);

	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
}

static struct coap_client_request dereg_ending_req;
static int dereg_ending_cb_cnt;
static int dereg_ending_codes[3];
static K_SEM_DEFINE(dereg_ending_done, 0, 1);

static void dereg_ending_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_deregister_con;
	zassert_ok(coap_client_deregister_observe(&client, &dereg_ending_req));
	k_sem_give(&dereg_ending_done);
}

static K_WORK_DEFINE(dereg_ending_work, dereg_ending_work_handler);

/* Deregister from another thread while the response ending the observation is delivered */
static void dereg_ending_callback(const struct coap_client_response_data *data, void *user_data)
{
	if (dereg_ending_cb_cnt < ARRAY_SIZE(dereg_ending_codes)) {
		dereg_ending_codes[dereg_ending_cb_cnt] = data->result_code;
	}
	dereg_ending_cb_cnt++;

	if (data->result_code == COAP_RESPONSE_CODE_NOT_FOUND) {
		k_work_submit(&dereg_ending_work);
		zassert_ok(k_sem_take(&dereg_ending_done, K_SECONDS(1)));
	}

	k_sem_give((struct k_sem *)user_data);
}

static struct coap_client_request dereg_ending_req = {
	.method = COAP_METHOD_GET,
	.confirmable = true,
	.path = TEST_PATH,
	.cb = dereg_ending_callback,
	.options = {
		{ .code = COAP_OPTION_OBSERVE, .value[0] = 0, .len = 1 },
		{ .code = COAP_OPTION_URI_QUERY, .value = TEST_QUERY,
		  .len = sizeof(TEST_QUERY) - 1 },
	},
	.num_options = 2,
	.user_data = &sem1,
};

/* NON 4.04 notification on the registration token */
static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_not_found(int sock, void *buf,
								   size_t max_len, int flags,
								   struct net_sockaddr *src_addr,
								   net_socklen_t *addrlen)
{
	struct coap_packet pkt;

	zassert_ok(coap_packet_init(&pkt, buf, max_len, 1, COAP_TYPE_NON_CON, COAP_TOKEN_MAX_LEN,
				    saved_observe_token, COAP_RESPONSE_CODE_NOT_FOUND, 0x7100));

	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return pkt.offset;
}

/* A deregister sent while the server's 4.04 is delivered still completes */
ZTEST(coap_client, test_observe_deregister_while_ending)
{
	dereg_ending_cb_cnt = 0;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &dereg_ending_req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	wait_callbacks_done();

	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_not_found;
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	/* The deregister is acknowledged */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)),
		   "Deregister did not complete");
	zassert_equal(dereg_ending_cb_cnt, 3);
	zassert_equal(dereg_ending_codes[0], COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(dereg_ending_codes[1], COAP_RESPONSE_CODE_NOT_FOUND);
	zassert_equal(dereg_ending_codes[2], COAP_RESPONSE_CODE_CONTENT);
}

ZTEST(coap_client, test_observe_reregister_con)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* Wait for subscription confirmation */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* Re-register: CON packet with Observe=0, the same token and the original Uri-Query */
	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_hold;
	zassert_ok(coap_client_reregister_observe(&client, &req));

	/* A second refresh while the first awaits its ACK is refused and sends nothing */
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con;
	zassert_equal(coap_client_reregister_observe(&client, &req), -EBUSY);
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 2, "Refused refresh must not send");

	/* Server ACKs the refresh with 2.05 */
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* The slot is free again: a further refresh goes out and is answered */
	wait_callbacks_done();
	zassert_ok(coap_client_reregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* The observation is still ongoing: cancelling it reports -ECANCELED */
	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);

	/* Refreshing the ended observation matches nothing */
	zassert_equal(coap_client_reregister_observe(&client, &req), -ENOENT);

	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
}

/* A refresh the server challenges with an Echo option is retried as it was sent,
 * on the registration token, so it stays a re-registration, also when the retry
 * is challenged in turn.
 */
ZTEST(coap_client, test_observe_reregister_echo)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	wait_callbacks_done();
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_reregister_echo;
	zassert_ok(coap_client_reregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 3, "Refresh must be retried once");

	wait_callbacks_done();
	reregister_echo_challenges = 2;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_reregister_echo;
	zassert_ok(coap_client_reregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 6, "Refresh must be retried twice");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

static void verify_one_echo(void *buf, size_t len)
{
	struct coap_packet pkt = {0};
	struct coap_option options[2] = {0};

	zassert_ok(coap_packet_parse(&pkt, buf, len, NULL, 0), "Failed to parse packet");
	zassert_equal(coap_find_options(&pkt, COAP_OPTION_ECHO, options, ARRAY_SIZE(options)), 1,
		      "Expected one Echo option");
}

/* The retry of a deregister the server challenged with an Echo option: still a
 * deregister on the registration token.
 */
static ssize_t z_impl_zsock_sendto_custom_fake_deregister_echo(int sock, void *buf, size_t len,
							       int flags,
							       const struct net_sockaddr *dest_addr,
							       net_socklen_t addrlen)
{
	verify_observe_resend_packet(buf, len, COAP_TYPE_CON, 1);
	verify_one_echo(buf, len);

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_deregister_echo(int sock, void *buf,
								 size_t max_len, int flags,
								 struct net_sockaddr *src_addr,
								 net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake_echo(sock, buf, max_len, flags, src_addr,
							     addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_deregister_echo;

	return ret;
}

/* A deregister the server challenges with an Echo option is retried as a
 * deregister, and ends the observation.
 */
/* A Non-confirmable refresh arms no timeout, and is retried on a challenge all
 * the same.
 */
ZTEST(coap_client, test_observe_reregister_non_echo)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_non;
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_reregister_non_echo;
	last_response_code = 0;
	zassert_ok(coap_client_reregister_observe(&client, &req));
	set_socket_events(client.fd, ZSOCK_POLLIN);

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Challenge passed on");
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 3, "Refresh must be retried once");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

ZTEST(coap_client, test_observe_deregister_echo)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_deregister_con;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_deregister_echo;
	zassert_ok(coap_client_deregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 3, "Deregister must be retried once");

	/* The observation is gone: a refresh finds nothing */
	wait_callbacks_done();
	zassert_equal(coap_client_reregister_observe(&client, &req), -ENOENT);
}

/* The retry of a registration the server challenged with an Echo option: the
 * registration again, on the token it was challenged on.
 */
static ssize_t z_impl_zsock_sendto_custom_fake_register_echo(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	verify_observe_resend_packet(buf, len, COAP_TYPE_CON, 0);
	verify_one_echo(buf, len);

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake;
	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_register_echo(int sock, void *buf, size_t max_len,
							       int flags,
							       struct net_sockaddr *src_addr,
							       net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake_echo(sock, buf, max_len, flags, src_addr,
							     addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_register_echo;

	return ret;
}

/* A registration the server challenges with an Echo option is retried on the
 * token of the challenged request, like every other request of an observation.
 */
ZTEST(coap_client, test_observe_register_echo)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_register_echo;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 2, "Registration must be retried once");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

#define SEPARATE_ECHO_MID 0x7200
/* Message ID of a second, different challenge */
#define SEPARATE_ECHO_MID_2 0x7202

static int separate_echo_gets;
static int separate_echo_acks;
static int separate_echo_step;
static int separate_echo_response_step;
static uint8_t separate_echo_response_type;
static uint16_t separate_echo_request_mid;

/* Count the requests and the Acknowledgments of the challenge */
static ssize_t z_impl_zsock_sendto_custom_fake_separate_echo(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	struct coap_packet pkt = {0};

	zassert_ok(coap_packet_parse(&pkt, buf, len, NULL, 0), "Failed to parse packet");

	if (coap_header_get_code(&pkt) == COAP_METHOD_GET) {
		separate_echo_gets++;
		separate_echo_request_mid = coap_header_get_id(&pkt);
		memcpy(saved_observe_token, (uint8_t *)buf + TOKEN_OFFSET, COAP_TOKEN_MAX_LEN);
		set_socket_events(sock, ZSOCK_POLLIN);
	} else {
		zassert_equal(coap_header_get_type(&pkt), COAP_TYPE_ACK, "Unexpected message");
		zassert_true(coap_header_get_id(&pkt) == SEPARATE_ECHO_MID ||
			     coap_header_get_id(&pkt) == SEPARATE_ECHO_MID_2,
			     "Unexpected ACK");
		separate_echo_acks++;
	}

	return 1;
}

/* Three messages: the challenge as a separate Confirmable response, twice as
 * the server does not get the Acknowledgment, and at separate_echo_response_step
 * the response to the last request: piggybacked on the Acknowledgment for an
 * observation, or else of its own type.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_separate_echo(int sock, void *buf, size_t max_len,
							       int flags,
							       struct net_sockaddr *src_addr,
							       net_socklen_t *addrlen)
{
	static const char echo_value[] = "echo_value";
	struct coap_packet response;

	if (separate_echo_step != separate_echo_response_step) {
		zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_CON,
					    COAP_TOKEN_MAX_LEN, saved_observe_token,
					    COAP_RESPONSE_CODE_UNAUTHORIZED, SEPARATE_ECHO_MID));
		zassert_ok(coap_packet_append_option(&response, COAP_OPTION_ECHO, echo_value,
						     sizeof(echo_value) - 1));
	} else {
		bool piggybacked = separate_echo_response_type == COAP_TYPE_ACK;

		zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1,
					    separate_echo_response_type, COAP_TOKEN_MAX_LEN,
					    saved_observe_token, COAP_RESPONSE_CODE_CONTENT,
					    piggybacked ? separate_echo_request_mid
							: SEPARATE_ECHO_MID + 1));
		if (piggybacked) {
			zassert_ok(coap_append_option_int(&response, COAP_OPTION_OBSERVE, 1));
		}
	}

	if (separate_echo_step == 2) {
		clear_socket_events(sock, ZSOCK_POLLIN);
	}

	separate_echo_step++;
	fill_recv_src_addr(src_addr, addrlen);

	return response.offset;
}

/* As above, with the challenge forgotten by the time the server sends it again */
static ssize_t z_impl_zsock_recvfrom_custom_fake_separate_echo_forgotten(
	int sock, void *buf, size_t max_len, int flags, struct net_sockaddr *src_addr,
	net_socklen_t *addrlen)
{
	if (separate_echo_step == 2) {
		memset(&client.dedup_cache, 0, sizeof(client.dedup_cache));
	}

	return z_impl_zsock_recvfrom_custom_fake_separate_echo(sock, buf, max_len, flags, src_addr,
							       addrlen);
}

/* Two different challenges, the first of which the server sends again after
 * the second, then the piggybacked response to the last request.
 */
static ssize_t z_impl_zsock_recvfrom_custom_fake_two_challenges(int sock, void *buf,
								size_t max_len, int flags,
								struct net_sockaddr *src_addr,
								net_socklen_t *addrlen)
{
	static const char echo_value[] = "echo_value";
	struct coap_packet response;

	if (separate_echo_step < 3) {
		zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_CON,
					    COAP_TOKEN_MAX_LEN, saved_observe_token,
					    COAP_RESPONSE_CODE_UNAUTHORIZED,
					    separate_echo_step == 1 ? SEPARATE_ECHO_MID_2
								    : SEPARATE_ECHO_MID));
		zassert_ok(coap_packet_append_option(&response, COAP_OPTION_ECHO, echo_value,
						     sizeof(echo_value) - 1));
	} else {
		zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_ACK,
					    COAP_TOKEN_MAX_LEN, saved_observe_token,
					    COAP_RESPONSE_CODE_CONTENT, separate_echo_request_mid));
		zassert_ok(coap_append_option_int(&response, COAP_OPTION_OBSERVE, 1));
		clear_socket_events(sock, ZSOCK_POLLIN);
	}

	separate_echo_step++;
	fill_recv_src_addr(src_addr, addrlen);

	return response.offset;
}

static void separate_echo_start(int response_step, uint8_t response_type)
{
	separate_echo_gets = 0;
	separate_echo_acks = 0;
	separate_echo_step = 0;
	separate_echo_response_step = response_step;
	separate_echo_response_type = response_type;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_separate_echo;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_separate_echo;
}

/* A challenge that comes as a separate Confirmable response is acknowledged,
 * and its retransmission is acknowledged as well but does not have the request
 * retried again, although the retry of an observation keeps the token the
 * retransmission matches.
 */
ZTEST(coap_client, test_observe_register_echo_separate_retransmitted)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
		},
		.num_options = 1,
		.user_data = &sem1,
	};

	separate_echo_start(2, COAP_TYPE_ACK);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(separate_echo_gets, 2, "Registration must be retried once, sent %d",
		      separate_echo_gets);
	zassert_equal(separate_echo_acks, 2, "Both copies of the challenge must be acknowledged");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

/* A registration challenged twice is retried twice. The first challenge sent
 * again after the second is still recognized: it is acknowledged, and not
 * answered with a third retry.
 */
ZTEST(coap_client, test_observe_register_echo_older_challenge_retransmitted)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
		},
		.num_options = 1,
		.user_data = &sem1,
	};

	separate_echo_start(3, COAP_TYPE_ACK);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_two_challenges;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(separate_echo_gets, 3, "Registration must be retried twice, sent %d",
		      separate_echo_gets);
	zassert_equal(separate_echo_acks, 3, "Every challenge must be acknowledged");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

/* The same when the retransmission comes after the response to the retry: the
 * observation neither registers once more nor ends on the 4.01.
 */
ZTEST(coap_client, test_observe_register_echo_separate_retransmitted_late)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
		},
		.num_options = 1,
		.user_data = &sem1,
	};

	separate_echo_start(1, COAP_TYPE_ACK);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	zassert_equal(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)), -EAGAIN,
		      "The retransmitted challenge must not reach the application");
	zassert_equal(separate_echo_step, 3, "The retransmitted challenge was not received");
	zassert_equal(separate_echo_gets, 2, "Registration must be retried once, sent %d",
		      separate_echo_gets);
	zassert_equal(separate_echo_acks, 2, "Both copies of the challenge must be acknowledged");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

/* The same when newer responses have taken the place of the challenge in the
 * deduplication cache by then.
 */
ZTEST(coap_client, test_observe_register_echo_separate_retransmitted_forgotten)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
		},
		.num_options = 1,
		.user_data = &sem1,
	};

	separate_echo_start(1, COAP_TYPE_ACK);
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_separate_echo_forgotten;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	zassert_equal(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)), -EAGAIN,
		      "The retransmitted challenge must not reach the application");
	zassert_equal(separate_echo_step, 3, "The retransmitted challenge was not received");
	zassert_equal(separate_echo_gets, 2, "Registration must be retried once, sent %d",
		      separate_echo_gets);
	zassert_equal(separate_echo_acks, 2, "Both copies of the challenge must be acknowledged");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

/* A challenged deregister whose challenge is retransmitted after the separate
 * response to the retry is not sent again from the request it has released.
 */
ZTEST(coap_client, test_observe_deregister_echo_separate_retransmitted_late)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
		},
		.num_options = 1,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	wait_callbacks_done();
	separate_echo_start(1, COAP_TYPE_NON_CON);
	zassert_ok(coap_client_deregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	zassert_equal(k_sem_take(&sem1, K_MSEC(MORE_THAN_ACK_TIMEOUT_MS)), -EAGAIN,
		      "The retransmitted challenge must not reach the application");
	zassert_equal(separate_echo_step, 3, "The retransmitted challenge was not received");
	zassert_equal(separate_echo_gets, 2, "Deregister must be retried once, sent %d",
		      separate_echo_gets);
	zassert_equal(separate_echo_acks, 2, "Both copies of the challenge must be acknowledged");
}

/* The retry of a Block1 request the server challenged with an Echo option */
static ssize_t z_impl_zsock_sendto_custom_fake_upload_echo(int sock, void *buf, size_t len,
							   int flags,
							   const struct net_sockaddr *dest_addr,
							   net_socklen_t addrlen)
{
	verify_one_echo(buf, len);

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_record_blocks;
	return z_impl_zsock_sendto_custom_fake_record_blocks(sock, buf, len, flags, dest_addr,
							      addrlen);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_upload_echo(int sock, void *buf, size_t max_len,
							     int flags,
							     struct net_sockaddr *src_addr,
							     net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake_echo(sock, buf, max_len, flags, src_addr,
							     addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_upload_echo;

	return ret;
}

/* A Block1 upload challenged with an Echo option on its first block resends
 * that block, with the Echo option, before it goes on to the next.
 */
ZTEST(coap_client, test_echo_option_block1_first_block)
{
	if (sizeof(long_payload) - 1 <= CONFIG_COAP_CLIENT_MESSAGE_SIZE) {
		ztest_test_skip();
	}

	sent_upload_cnt = 0;
	memset(sent_block1_opts, 0xff, sizeof(sent_block1_opts));
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_upload_echo;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &long_request, NULL));
	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));

	zassert_true(sent_upload_cnt > 1, "Payload must span several block1 requests");
	zassert_equal(GET_BLOCK_NUM(sent_block1_opts[0]), 0,
		      "The retry must resend the challenged block");
	zassert_true(GET_MORE(sent_block1_opts[0]), "The retried block is not the last");
	zassert_equal(GET_BLOCK_NUM(sent_block1_opts[1]), 1, "The upload must go on");
}

/* A refresh may validate with an ETag (RFC 7641 section 3.3.1): the ETag
 * refresh carries it with the registration's other options, for that refresh
 * only. A plain refresh and the deregister do not repeat it.
 */
ZTEST(coap_client, test_observe_reregister_etag)
{
	static const uint8_t long_etag[COAP_ETAG_MAX_LEN + 1];
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake =
		z_impl_zsock_sendto_custom_fake_observe_subscribe_etag;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_false(sent_observe_etag, "Registration must not carry an ETag");

	/* An ETag longer than allowed is refused and sends nothing */
	wait_callbacks_done();
	zassert_equal(coap_client_reregister_observe_etag(&client, &req, long_etag,
							  sizeof(long_etag)),
		      -EINVAL);
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 1, "Refused refresh must not send");

	/* The ETag refresh carries it, with the registration's other options */
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_etag;
	zassert_ok(coap_client_reregister_observe_etag(&client, &req, test_etag,
						       sizeof(test_etag)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_true(sent_observe_etag, "Refresh must carry the ETag");

	/* Its retry after an Echo challenge carries the ETag too */
	wait_callbacks_done();
	sent_observe_etag = false;
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_reregister_echo_etag;
	zassert_ok(coap_client_reregister_observe_etag(&client, &req, test_etag,
						       sizeof(test_etag)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_true(sent_observe_etag, "Echo retry must carry the ETag");

	/* A plain refresh does not repeat it */
	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_etag;
	zassert_ok(coap_client_reregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_false(sent_observe_etag, "Plain refresh must not carry the ETag");

	/* Neither does the deregister after another ETag refresh */
	wait_callbacks_done();
	zassert_ok(coap_client_reregister_observe_etag(&client, &req, test_etag,
						       sizeof(test_etag)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_true(sent_observe_etag, "Refresh must carry the ETag");
	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_deregister_con_etag;
	zassert_ok(coap_client_deregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_false(sent_observe_etag, "Deregister must not carry the ETag");
}

/* Piggybacked 2.03 (Valid) naming test_etag, with Observe option 1 and no payload */
static ssize_t z_impl_zsock_recvfrom_custom_fake_valid(int sock, void *buf, size_t max_len,
						       int flags, struct net_sockaddr *src_addr,
						       net_socklen_t *addrlen)
{
	uint8_t ack_data[] = {0x68, 0x43, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			      0x00, 0x00, 0x43, 0x12, 0x34, 0x56, 0x21, 0x01};
	uint16_t last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;
	restore_token(ack_data);

	memcpy(buf, ack_data, sizeof(ack_data));
	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	clear_socket_events(sock, ZSOCK_POLLIN);

	return sizeof(ack_data);
}

static void coap_callback_valid(const struct coap_client_response_data *data, void *user_data)
{
	if (data->result_code == COAP_RESPONSE_CODE_VALID) {
		struct coap_option etag = {0};

		zassert_equal(data->payload_len, 0, "2.03 must not carry a payload");
		zassert_equal(coap_find_options(data->packet, COAP_OPTION_ETAG, &etag, 1), 1);
		zassert_equal(etag.len, sizeof(test_etag));
		zassert_mem_equal(etag.value, test_etag, sizeof(test_etag));
	}

	coap_callback(data, user_data);
}

/* The server answers an ETag refresh with 2.03 (Valid) when the application
 * holds the current representation (RFC 7641 section 3.2): the application
 * gets it, with the ETag and without payload, and the observation goes on.
 */
ZTEST(coap_client, test_observe_reregister_etag_valid)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback_valid,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake =
		z_impl_zsock_sendto_custom_fake_observe_subscribe_etag;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_etag;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_valid;
	zassert_ok(coap_client_reregister_observe_etag(&client, &req, test_etag,
						       sizeof(test_etag)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_VALID);

	/* The observation is still there to refresh */
	wait_callbacks_done();
	zassert_ok(coap_client_reregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
}

/* The ETag of a refresh replaces the ETag the observation was registered with,
 * for that refresh; a refresh without one drops the registered ETag as well.
 */
ZTEST(coap_client, test_observe_reregister_etag_replaces_registered)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
			{
				.code = COAP_OPTION_ETAG,
				.value = {0xaa, 0xbb},
				.len = 2,
			},
		},
		.num_options = 3,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* Only the refresh's ETag is sent, not the registered one next to it */
	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_etag;
	zassert_ok(coap_client_reregister_observe_etag(&client, &req, test_etag,
						       sizeof(test_etag)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_true(sent_observe_etag, "Refresh must carry its ETag");

	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_etag;
	zassert_ok(coap_client_reregister_observe_etag(&client, &req, NULL, 0));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_false(sent_observe_etag, "Refresh without an ETag must carry none");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

ZTEST(coap_client, test_observe_reregister_non)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* NON: sendto does not trigger POLLIN; manually deliver a subscription notification */
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* Re-register: NON packet with Observe=0, the same token and the original Uri-Query;
	 * unlike a NON deregister the slot is kept and the server's response is delivered on
	 * it.
	 */
	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_non;
	zassert_ok(coap_client_reregister_observe(&client, &req));

	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* The observation is still ongoing: cancelling it reports -ECANCELED */
	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);

	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
}

/* Piggybacked 2.05 ACK with Observe obs_ack_seq for the pending message ID */
static int obs_ack_seq;

static ssize_t z_impl_zsock_recvfrom_custom_fake_observe_ack(int sock, void *buf,
							     size_t max_len, int flags,
							     struct net_sockaddr *src_addr,
							     net_socklen_t *addrlen)
{
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	struct coap_packet pkt;

	zassert_ok(coap_packet_init(&pkt, buf, max_len, 1, COAP_TYPE_ACK, COAP_TOKEN_MAX_LEN,
				    token, COAP_RESPONSE_CODE_CONTENT,
				    get_next_pending_message_id()));
	zassert_ok(coap_append_option_int(&pkt, COAP_OPTION_OBSERVE, obs_ack_seq));
	restore_token(buf);

	fill_recv_src_addr(src_addr, addrlen);
	clear_socket_events(sock, ZSOCK_POLLIN);

	return pkt.offset;
}

ZTEST(coap_client, test_observe_reregister_notification_before_ack)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* Send the refresh but hold its ACK back */
	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_hold;
	zassert_ok(coap_client_reregister_observe(&client, &req));
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 2);

	/* A notification the server sent before seeing the refresh arrives first. It is
	 * delivered as usual but must not count as the refresh's answer.
	 */
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_notification;
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* The unanswered refresh is retransmitted; the server then ACKs it */
	obs_ack_seq = 8;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_ack;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con;
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 3, "Refresh must be retransmitted");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

static struct coap_client_request observe_ack_req = {
	.method = COAP_METHOD_GET,
	.confirmable = true,
	.path = TEST_PATH,
	.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
	.cb = coap_callback,
	.options = {
		{ .code = COAP_OPTION_OBSERVE, .value[0] = 0, .len = 1 },
		{ .code = COAP_OPTION_URI_QUERY, .value = TEST_QUERY,
		  .len = sizeof(TEST_QUERY) - 1 },
	},
	.num_options = 2,
	.user_data = &sem1,
};

/* Register, answered with Observe 5 */
static void observe_ack_register(void)
{
	obs_ack_seq = 5;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_ack;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &observe_ack_req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	wait_callbacks_done();
}

/* Outlast the retransmissions of a refresh, then check the observation is still ongoing */
static void observe_ack_check_alive(void)
{
	zassert_not_ok(k_sem_take(&sem1, K_SECONDS(35)), "Unexpected callback");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

/* A re-registration answered with the Observe value of the last notification,
 * as Zephyr's coap_server sample does, is accepted although RFC 7641,
 * section 4.4, requires a greater value.
 */
ZTEST(coap_client, test_observe_reregister_con_same_seq)
{
	observe_ack_register();

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con;
	zassert_ok(coap_client_reregister_observe(&client, &observe_ack_req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	observe_ack_check_alive();
}

/* A refresh answer overtaken by a newer notification is dropped but acknowledges the refresh */
ZTEST(coap_client, test_observe_reregister_con_stale_ack)
{
	observe_ack_register();

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_hold;
	zassert_ok(coap_client_reregister_observe(&client, &observe_ack_req));

	/* Notification with Observe 7 */
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_notification;
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	wait_callbacks_done();

	/* Refresh answer with Observe 6 */
	obs_ack_seq = 6;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_ack;
	set_socket_events(client.fd, ZSOCK_POLLIN);

	observe_ack_check_alive();
}

/* Same, after a block-wise notification moved the request token to a block retrieval */
ZTEST(coap_client, test_observe_reregister_con_stale_ack_after_blockwise)
{
	struct coap_client_request req = observe_ack_req;

	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_block_one;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_block;

	/* Notification with Observe 1, transferred as two blocks */
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	wait_callbacks_done();
	memcpy(saved_observe_token, observe_reg_token, COAP_TOKEN_MAX_LEN);

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con_hold;
	zassert_ok(coap_client_reregister_observe(&client, &req));

	/* Notification with Observe 7 */
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_notification;
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	wait_callbacks_done();

	/* Refresh answer with Observe 6 */
	obs_ack_seq = 6;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_ack;
	set_socket_events(client.fd, ZSOCK_POLLIN);

	observe_ack_check_alive();
}

ZTEST(coap_client, test_observe_reregister_send_fail)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {
			{
				.code = COAP_OPTION_OBSERVE,
				.value[0] = 0,
				.len = 1,
			},
			{
				.code = COAP_OPTION_URI_QUERY,
				.value = TEST_QUERY,
				.len = sizeof(TEST_QUERY) - 1,
			},
		},
		.num_options = 2,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_subscribe;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	/* The refresh cannot be sent: the error is returned, the observation stays intact and
	 * the failed refresh is neither retransmitted nor reported to the callback.
	 */
	wait_callbacks_done();
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_err;
	zassert_equal(coap_client_reregister_observe(&client, &req), -ENETDOWN);
	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	/* A later refresh succeeds */
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_reregister_con;
	zassert_ok(coap_client_reregister_observe(&client, &req));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

ZTEST(coap_client, test_observe_reregister_in_callback)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback_reregister_in_callback,
		.options = {{
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		}},
		.num_options = 1,
		.user_data = &sem1,
	};

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* The subscription callback tries to refresh the observation it is running for */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zassert_equal(reregister_in_callback_ret, -EBUSY, "Refresh from callback must be refused");
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 1, "Refused refresh must not send");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}

ZTEST(coap_client, test_observe_blockwise)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.payload = short_payload,
		.len = sizeof(short_payload) - 1,
		.options = { {
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		} },
		.num_options = 1,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_block;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_block;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* Notification #1, transferred as two blocks. */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	/* Notification #2 must still be delivered: observe_token keeps the registration
	 * token matchable while block retrievals use fresh tokens in request_token.
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED, "");
}

#if CONFIG_COAP_CLIENT_MESSAGE_SIZE >= 512
/* The registration carries no Block2 option, so notifications may use blocks larger than the
 * default size, also after the first notification was received in blocks.
 */
ZTEST(coap_client, test_observe_blockwise_larger_than_default)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = { {
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		} },
		.num_options = 1,
		.user_data = &sem1,
	};

	/* The server starts with 512-byte blocks and follows the 256 bytes of the continuations */
	observe_block_szx = COAP_BLOCK_512;
	observe_cont_num = 2;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe_block;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_block;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* Two notifications, each transferred as two blocks. */
	for (int i = 0; i < 4; i++) {
		zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
		zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	}

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED);
}
#endif

ZTEST(coap_client, test_observe_blockwise_non)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.options = {{
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		}},
		.num_options = 1,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_block_non;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_block_non;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* Notification #1, transferred as two NON blocks */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "");

	/* The NON block-1 response must have settled the continuation GET: the slot neither
	 * times out nor reports anything while the exchange lifetime passes...
	 */
	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	/* ...and the observation is still ongoing afterwards */
	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED, "");
}

ZTEST(coap_client, test_observe_blockwise_async_notification)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback_interleave_observe,
		.payload = short_payload,
		.len = sizeof(short_payload) - 1,
		.options = { {
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		} },
		.num_options = 1,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_interleave;
	z_impl_zsock_sendto_fake.custom_fake =
		z_impl_zsock_sendto_custom_fake_observe_interleave;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* Block 0 of notification #1, then notification #2 pushed mid-retrieval, then its
	 * final block. All three deliveries must reach the callback and none must be RST'd
	 * (asserted in the sendto fake).
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(ox_interleave_cb_idx, 2, "Expected two block-0 Observe notifications");
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED, "");
}

ZTEST(coap_client, test_observe_deregister_blockwise)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.payload = short_payload,
		.len = sizeof(short_payload) - 1,
		.options = { {
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		} },
		.num_options = 1,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_dereg;
	z_impl_zsock_sendto_fake.custom_fake =
		z_impl_zsock_sendto_custom_fake_observe_dereg;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* Block 0 is delivered and the client issues the block-1 continuation GET, so
	 * request_token now holds the continuation token, not the registration token.
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	/* Deregister mid-transfer: outgoing GET must use the registration token (sendto
	 * fake) and the CON 2.05 response must match after request_token is synced.
	 */
	zassert_ok(coap_client_deregister_observe(&client, &req));
	zassert_equal(ox_dereg_count, 1, "Deregister GET was not sent");

	/* Server 2.05 for the CON deregister. */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT,
		      "Deregister CON response was not handled");

	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
}

ZTEST(coap_client, test_observe_deregister_blockwise_in_callback)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback_deregister_on_last_block,
		.payload = short_payload,
		.len = sizeof(short_payload) - 1,
		.options = { {
			.code = COAP_OPTION_OBSERVE,
			.value[0] = 0,
			.len = 1,
		} },
		.num_options = 1,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_observe_block_one;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_observe_block;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));

	/* Deregister posted from the last-block callback while request_token still holds
	 * the continuation token; only verifies the deregister GET is sent.
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	/* Wait for the deregister work posted from the last-block callback. */
	k_sleep(K_MSEC(10));
	zassert_equal(ox_dereg_count, 1, "Deregister GET was not sent");

	coap_client_cancel_requests(&client);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED, "");
}

ZTEST(coap_client, test_request_rst)
{
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_rst;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECONNRESET, "");
}

ZTEST(coap_client, test_cancel)
{
	struct coap_client_request req1 = short_request;
	struct coap_client_request req2 = short_request;

	req1.user_data = &sem1;
	req2.user_data = &sem2;

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req1, NULL));
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req2, NULL));

	k_sleep(K_SECONDS(1));

	coap_client_cancel_request(&client, &req1);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_not_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED, "");

	set_socket_events(client.fd, ZSOCK_POLLIN); /* First response is the cancelled one */
	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "");
}

ZTEST(coap_client, test_cancel_match)
{
	struct coap_client_request req1 = short_request;
	struct coap_client_request req2 = short_request;

	req1.user_data = &sem1;
	req2.user_data = &sem2;
	strcpy(req2.path, "another");

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req1, NULL));
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req2, NULL));

	k_sleep(K_SECONDS(1));

	/* match only one */
	coap_client_cancel_request(&client, &(struct coap_client_request) {
		.path = TEST_PATH
	});
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_not_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, -ECANCELED, "");

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req1, NULL));

	/* should not match */
	coap_client_cancel_request(&client, &(struct coap_client_request) {
		.path = TEST_PATH,
		.user_data = &sem2,
	});
	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_not_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	/* match both (all GET queries) */
	coap_client_cancel_request(&client, &(struct coap_client_request) {
		.method = COAP_METHOD_GET,
	});
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req1, NULL));
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req2, NULL));

	/* match both (wildcard)*/
	coap_client_cancel_request(&client, &(struct coap_client_request) {0});
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem2, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

}

static K_SEM_DEFINE(callback_entered, 0, 1);
static K_SEM_DEFINE(callback_release, 0, 1);

static void blocking_coap_callback(const struct coap_client_response_data *data,
				   void *user_data)
{
	last_response_code = data->result_code;
	k_sem_give(&callback_entered);
	k_sem_take(&callback_release, K_FOREVER);
}

ZTEST(coap_client, test_cancel_during_timeout_callback)
{
	struct coap_transmission_parameters params = {
		.ack_timeout = CONFIG_COAP_INIT_ACK_TIMEOUT_MS,
		.coap_backoff_percent = 200,
		.max_retransmission = 0
	};
	struct coap_client_request req = short_request;
	int ret;

	req.cb = blocking_coap_callback;
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	set_socket_events(client.fd, ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, &params));
	ret = k_sem_take(&callback_entered, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));

	/* Cancel from another thread while the callback runs, as an application
	 * does before closing the socket. Release the callback before asserting,
	 * so that a failure does not leave the recv thread blocked in it.
	 */
	coap_client_cancel_requests(&client);
	k_sem_give(&callback_release);

	zassert_ok(ret);
	zassert_equal(last_response_code, -ETIMEDOUT, "");

	/* The socket is no longer polled, so data on it is not read */
	set_socket_events(client.fd, ZSOCK_POLLIN);
	k_sleep(K_MSEC(100));

	zassert_equal(z_impl_zsock_recvfrom_fake.call_count, 0, "Socket still polled");
	zassert_false(coap_client_has_ongoing_exchange(&client), "");
}

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
#define MULTICAST_TIMEOUT_MS 1000
/* 192.168.1.1, 192.168.1.2, ... */
#define MULTICAST_SERVER_START_IP 0xC0A80101U
#define MULTICAST_SERVER_PORT 5683

static int multicast_response_count;
static bool multicast_completed;
static int multicast_recv_index;
static uint16_t multicast_message_id;

static void multicast_coap_callback(const struct coap_client_response_data *data, void *user_data)
{
	LOG_INF("Multicast callback, code=%d source=%p", data->result_code, data->source);

	if (data->source == NULL) {
		multicast_completed = true;
	} else {
		const struct net_sockaddr_in *addr4;

		/* Verify each response carries a distinct source address matching the simulated
		 * servers: 192.168.1.1 for the first response, 192.168.1.2 for the second, etc.
		 */
		zassert_not_null(data->source,
				 "Expected non-NULL src_addr for multicast response %d",
				 multicast_response_count);

		zassert_equal(data->source->sa_family, NET_AF_INET,
			      "Expected IPv4 source for response %d", multicast_response_count);
		zassert_equal(data->source_len, sizeof(*addr4),
			      "Expected IPv4 source length for response %d",
			      multicast_response_count);

		addr4 = net_sin(data->source);

		zassert_equal(addr4->sin_port, net_htons(MULTICAST_SERVER_PORT),
			      "Wrong source port for response %d", multicast_response_count);
		zassert_equal(addr4->sin_addr.s_addr,
			      net_htonl(MULTICAST_SERVER_START_IP + multicast_response_count),
			      "Wrong source address for response %d", multicast_response_count);
		multicast_response_count++;
	}
	k_sem_give((struct k_sem *)user_data);
}

static ssize_t z_impl_zsock_sendto_custom_fake_multicast(int sock, void *buf, size_t len, int flags,
							 const struct net_sockaddr *dest_addr,
							 net_socklen_t addrlen)
{
	uint8_t *buf_u8 = buf;

	multicast_message_id = sys_get_be16(buf_u8 + 2);
	store_token(buf_u8);

	LOG_INF("Multicast message ID: %d", multicast_message_id);
	set_next_pending_message_id(multicast_message_id);

	return 1;
}

static ssize_t zsock_recvfrom_custom_fake_multicast(int sock, void *buf, size_t max_len, int flags,
						    struct net_sockaddr *src_addr,
						    net_socklen_t *addrlen, bool confirmable)
{
	/* NON response: VV=01, TT=01(NON), TKL=8, Code=2.05 Content. */
	uint8_t resp_data[] = {0x58, 0x45, 0x00, 0x00, 0x00, 0x00,
			       0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
	struct net_sockaddr_in *addr4;

	if (confirmable) {
		/* Turn the response into a confirmable one */
		resp_data[0] = 0x48;
	}

	sys_put_be16(multicast_message_id, resp_data + 2);

	restore_token(resp_data);
	store_token(resp_data); /* Keep token available for subsequent calls */

	zassert_not_null(src_addr, "Unexpected NULL source address");
	zassert_not_null(addrlen, "Unexpected NULL source address length");

	/* Simulate a different IPv4 source for each responding server */
	addr4 = (struct net_sockaddr_in *)src_addr;

	memset(addr4, 0, sizeof(*addr4));
	addr4->sin_family = NET_AF_INET;
	addr4->sin_port = net_htons(MULTICAST_SERVER_PORT);
	addr4->sin_addr.s_addr =
		net_htonl(MULTICAST_SERVER_START_IP + multicast_recv_index);
	*addrlen = sizeof(*addr4);

	multicast_recv_index++;
	memcpy(buf, resp_data, sizeof(resp_data));

	/* Keep triggering POLLIN until all simulated responses are delivered */
	if (multicast_recv_index < 2) {
		set_socket_events(sock, ZSOCK_POLLIN);
	} else {
		clear_socket_events(sock, ZSOCK_POLLIN);
	}

	return sizeof(resp_data);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_multicast(int sock, void *buf, size_t max_len,
							   int flags,
							   struct net_sockaddr *src_addr,
							   net_socklen_t *addrlen)
{
	return zsock_recvfrom_custom_fake_multicast(sock, buf, max_len, flags, src_addr, addrlen,
						    false);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_multicast_con(int sock, void *buf, size_t max_len,
							       int flags,
							       struct net_sockaddr *src_addr,
							       net_socklen_t *addrlen)
{
	return zsock_recvfrom_custom_fake_multicast(sock, buf, max_len, flags, src_addr, addrlen,
						    true);
}

/* Two servers answer, then the first one's response arrives once more */
static ssize_t z_impl_zsock_recvfrom_custom_fake_multicast_again(int sock, void *buf,
								 size_t max_len, int flags,
								 struct net_sockaddr *src_addr,
								 net_socklen_t *addrlen)
{
	int index = multicast_recv_index;
	ssize_t ret = zsock_recvfrom_custom_fake_multicast(sock, buf, max_len, flags, src_addr,
							   addrlen, false);

	if (index == 1) {
		set_socket_events(sock, ZSOCK_POLLIN);
	} else if (index == 2) {
		net_sin(src_addr)->sin_addr.s_addr = net_htonl(MULTICAST_SERVER_START_IP);
	} else {
		/* The other responses come as they are */
	}

	return ret;
}

ZTEST(coap_client, test_multicast_confirmable_rejected)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.multicast_timeout_ms = MULTICAST_TIMEOUT_MS,
		.user_data = &sem1,
	};

	zassert_equal(coap_client_req(&client, 0, (const struct net_sockaddr *)&mcast_address, &req,
				      NULL),
		      -EINVAL);
}

ZTEST(coap_client, test_multicast_get_timeout)
{
	multicast_response_count = 0;
	multicast_completed = false;

	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = multicast_coap_callback,
		.multicast_timeout_ms = MULTICAST_TIMEOUT_MS,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_multicast;
	/* POLLOUT in my_events enables the resend handler to fire once has_timeout_expired */
	set_socket_events(client.fd, ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, (const struct net_sockaddr *)&mcast_address, &req,
				   NULL));

	/* Wait for the completion-only callback (no responses arrive before timeout) */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(multicast_response_count, 0, "No responses expected before timeout");
	zassert_true(multicast_completed, "Expected completion callback after timeout");
}

ZTEST(coap_client, test_multicast_get_responses)
{
	multicast_response_count = 0;
	multicast_completed = false;
	multicast_recv_index = 0;

	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = multicast_coap_callback,
		.multicast_timeout_ms = MULTICAST_TIMEOUT_MS,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_multicast;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_multicast;
	/* POLLIN delivers the simulated responses; POLLOUT enables timeout detection */
	set_socket_events(client.fd, ZSOCK_POLLIN | ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, (const struct net_sockaddr *)&mcast_address, &req,
				   NULL));

	/* Collect two response callbacks */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	/* Then wait for the completion callback after multicast timeout */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	zassert_equal(multicast_response_count, 2, "Expected 2 streamed responses");
	zassert_true(multicast_completed, "Expected completion callback after timeout");
}

ZTEST(coap_client, test_multicast_response_duplicated)
{
	multicast_response_count = 0;
	multicast_completed = false;
	multicast_recv_index = 0;

	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = multicast_coap_callback,
		.multicast_timeout_ms = MULTICAST_TIMEOUT_MS,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_multicast;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_multicast_again;
	set_socket_events(client.fd, ZSOCK_POLLIN | ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, (const struct net_sockaddr *)&mcast_address, &req,
				   NULL));

	/* One callback per server, then the completion callback after the
	 * multicast timeout: the copy is dropped although another server's
	 * response came in between.
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	zassert_equal(z_impl_zsock_recvfrom_fake.call_count, 3, "Expected 3 messages");
	zassert_equal(multicast_response_count, 2, "Expected 2 streamed responses");
	zassert_true(multicast_completed, "Expected completion callback after timeout");
}

ZTEST(coap_client, test_multicast_con_response_rejected)
{
	multicast_response_count = 0;
	multicast_completed = false;
	multicast_recv_index = 0;

	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = multicast_coap_callback,
		.multicast_timeout_ms = MULTICAST_TIMEOUT_MS,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_multicast;
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_multicast_con;
	/* POLLIN delivers CON responses; POLLOUT enables timeout detection */
	set_socket_events(client.fd, ZSOCK_POLLIN | ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, (const struct net_sockaddr *)&mcast_address, &req,
				   NULL));

	/* Only the completion callback is expected; CON responses must be silently dropped
	 * per RFC 7252 Section 8.2 (responses to multicast MUST NOT be Confirmable).
	 */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	zassert_equal(multicast_response_count, 0,
		      "CON responses must be rejected in multicast mode");
	zassert_true(multicast_completed, "Expected completion callback after timeout");
}

/* Two servers answer, the second one with an If-Match option */
static ssize_t z_impl_zsock_recvfrom_custom_fake_multicast_option(int sock, void *buf,
								  size_t max_len, int flags,
								  struct net_sockaddr *src_addr,
								  net_socklen_t *addrlen)
{
	static const uint8_t if_match[] = {0x11, 0x78};
	int index = multicast_recv_index;
	ssize_t ret = zsock_recvfrom_custom_fake_multicast(sock, buf, max_len, flags, src_addr,
							   addrlen, false);

	if (index == 1) {
		memcpy((uint8_t *)buf + ret, if_match, sizeof(if_match));
		ret += sizeof(if_match);
	}

	return ret;
}

/* A response with an unrecognized critical option is dropped without ending
 * the request the other servers of the group answer.
 */
ZTEST(coap_client, test_multicast_critical_option_response_dropped)
{
	multicast_response_count = 0;
	multicast_completed = false;
	multicast_recv_index = 0;

	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = multicast_coap_callback,
		.multicast_timeout_ms = MULTICAST_TIMEOUT_MS,
		.user_data = &sem1,
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_multicast;
	z_impl_zsock_recvfrom_fake.custom_fake =
		z_impl_zsock_recvfrom_custom_fake_multicast_option;
	set_socket_events(client.fd, ZSOCK_POLLIN | ZSOCK_POLLOUT);

	zassert_ok(coap_client_req(&client, 0, (const struct net_sockaddr *)&mcast_address, &req,
				   NULL));

	/* The response of the first server, then the completion callback */
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_false(multicast_completed, "Request ended by the rejected response");
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));

	zassert_equal(z_impl_zsock_recvfrom_fake.call_count, 2, "Expected 2 messages");
	zassert_equal(multicast_response_count, 1, "Expected 1 streamed response");
	zassert_true(multicast_completed, "Expected completion callback after timeout");
	zassert_equal(z_impl_zsock_sendto_fake.call_count, 1,
		      "A response to a multicast request must not be answered");
}
#else /* CONFIG_COAP_CLIENT_MULTICAST */
/* NON response from a group member's unicast address */
static ssize_t z_impl_zsock_recvfrom_custom_fake_mcast_member(int sock, void *buf,
							      size_t max_len, int flags,
							      struct net_sockaddr *src_addr,
							      net_socklen_t *addrlen)
{
	ssize_t ret = z_impl_zsock_recvfrom_custom_fake(sock, buf, max_len, flags, src_addr,
							addrlen);
	struct net_sockaddr_in *addr4 = (struct net_sockaddr_in *)src_addr;

	((uint8_t *)buf)[0] = (COAP_VERSION_1 << 6) | (COAP_TYPE_NON_CON << 4) |
			      COAP_TOKEN_MAX_LEN;
	addr4->sin_addr.s_addr = net_htonl(0xC0A80101U);

	return ret;
}

/* RFC 7252, section 8.2: the source of a response to a multicast request is
 * not checked, also without multicast support.
 */
ZTEST(coap_client, test_mcast_response_from_member)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_mcast_member;

	zassert_ok(coap_client_req(&client, 0, (const struct net_sockaddr *)&mcast_address, &req,
				   NULL));
	set_socket_events(client.fd, ZSOCK_POLLIN);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
}
#endif /* CONFIG_COAP_CLIENT_MULTICAST */

/* NON 4.01 with an Echo option from a group member's unicast address */
static ssize_t z_impl_zsock_recvfrom_custom_fake_mcast_echo(int sock, void *buf, size_t max_len,
							    int flags,
							    struct net_sockaddr *src_addr,
							    net_socklen_t *addrlen)
{
	static const char echo_value[] = "echo_value";
	uint8_t token[COAP_TOKEN_MAX_LEN] = {0};
	struct coap_packet response;

	zassert_ok(coap_packet_init(&response, buf, max_len, COAP_VERSION_1, COAP_TYPE_NON_CON,
				    sizeof(token), token, COAP_RESPONSE_CODE_UNAUTHORIZED,
				    get_next_pending_message_id()));
	zassert_ok(coap_packet_append_option(&response, COAP_OPTION_ECHO, echo_value,
					     sizeof(echo_value) - 1));
	restore_token(buf);

	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake;
	clear_socket_events(sock, ZSOCK_POLLIN);

	return response.offset;
}

/* A server may challenge a multicast request with an Echo option (RFC 9175
 * section 2.4). Its value is for that server, so the request is not sent to
 * the group again: the application gets the 4.01, and the next unicast request
 * to the server carries the value.
 */
ZTEST(coap_client, test_mcast_echo_challenge)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		IF_ENABLED(CONFIG_COAP_CLIENT_MULTICAST,
			   (.multicast_timeout_ms = MULTICAST_TIMEOUT_MS,))
		.user_data = &sem1,
	};

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_mcast_echo;

	zassert_ok(coap_client_req(&client, 0, (const struct net_sockaddr *)&mcast_address, &req,
				   NULL));
	/* POLLIN delivers the response; POLLOUT enables timeout detection */
	set_socket_events(client.fd, ZSOCK_POLLIN | ZSOCK_POLLOUT);
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_UNAUTHORIZED);
	zexpect_equal(z_impl_zsock_sendto_fake.call_count, 1,
		      "The request must not be sent to the group again");

	if (IS_ENABLED(CONFIG_COAP_CLIENT_MULTICAST)) {
		/* The request ends when its time for responses is over */
		zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	}

	wait_callbacks_done();
	clear_socket_events(client.fd, ZSOCK_POLLOUT);
	req.confirmable = true;
	IF_ENABLED(CONFIG_COAP_CLIENT_MULTICAST, (req.multicast_timeout_ms = 0;))
	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_note_echo;
	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	zassert_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
	zexpect_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT);
	zexpect_equal(echo_sent_len, strlen("echo_value"),
		      "Echo option not sent to the server that challenged");
	zexpect_mem_equal(echo_sent_value, "echo_value", strlen("echo_value"),
			  "Incorrect echo data");
}

ZTEST(coap_client, test_non_confirmable)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = false,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.payload = short_payload,
		.len = strlen(short_payload),
		.user_data = &sem1
	};

	z_impl_zsock_sendto_fake.custom_fake = z_impl_zsock_sendto_custom_fake_no_reply;
	set_socket_events(client.fd, ZSOCK_POLLOUT);

	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	}
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EAGAIN, "");

	k_sleep(K_MSEC(MORE_THAN_LONG_EXCHANGE_LIFETIME_MS));

	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL));
	}
	zassert_equal(coap_client_req(&client, 0, net_sad(&dst_address), &req, NULL), -EAGAIN, "");

	/* No callbacks from non-confirmable */
	zassert_not_ok(k_sem_take(&sem1, K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS)));
}
