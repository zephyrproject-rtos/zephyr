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
#define COAP_SEPARATE_TIMEOUT (6000 * 2) /* Needs a safety marging, tests run faster than -rt */
#define VALID_MESSAGE_ID BIT(31)
#define TOKEN_OFFSET          4
#define TEST_PATH "test"

void coap_callback(const struct coap_client_response_data *data, void *user_data);

static int16_t last_response_code;

static uint32_t messages_needing_response[2];
static uint8_t last_token[2][COAP_TOKEN_MAX_LEN];
static const uint8_t empty_token[COAP_TOKEN_MAX_LEN] = {0};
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

/* Dummy destination addresses */
static struct net_sockaddr_storage dst_address = {
	.ss_family = NET_AF_INET,
};
static struct net_sockaddr_in mcast_address = {
	.sin_family = NET_AF_INET,
	.sin_addr = {{{224, 0, 1, 187}}},
};

static const struct net_sockaddr_in recv_src_address = {
	.sin_family = NET_AF_INET,
	.sin_port = 0x1600,
	.sin_addr = {{{192, 0, 2, 1}}},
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
	uint8_t ack_data[] = {0x68, 0x45, 0x00, 0x00, 0x00, 0x00,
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

	static uint8_t ack_data[] = {0x60, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

	last_message_id = get_next_pending_message_id();

	ack_data[2] = (uint8_t)(last_message_id >> 8);
	ack_data[3] = (uint8_t)last_message_id;

	memcpy(buf, ack_data, sizeof(ack_data));

	fill_recv_src_addr(src_addr, addrlen);

	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_response;

	return sizeof(ack_data);
}

static ssize_t z_impl_zsock_recvfrom_custom_fake_rst(int sock, void *buf, size_t max_len, int flags,
						     struct net_sockaddr *src_addr,
						     net_socklen_t *addrlen)
{
	uint16_t last_message_id = 0;

	static uint8_t rst_data[] = {0x70, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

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

	set_next_pending_message_id(get_next_pending_message_id() + 1);
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_observe;
	return ret;
}

void coap_callback(const struct coap_client_response_data *data, void *user_data)
{
	LOG_INF("CoAP response callback, %d", data->result_code);
	last_response_code = data->result_code;
	if (user_data) {
		k_sem_give((struct k_sem *) user_data);
	}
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
	net_coap_init();
	zassert_ok(coap_client_init(&client, NULL));
	zassert_ok(coap_client_init(&client2, NULL));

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
	memset(last_token, 0, sizeof(last_token));
	last_response_code = 0;
	k_sem_reset(&sem1);
	k_sem_reset(&sem2);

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

ZTEST(coap_client, test_separate_response)
{
	z_impl_zsock_recvfrom_fake.custom_fake = z_impl_zsock_recvfrom_custom_fake_empty_ack;

	zassert_ok(coap_client_req(&client, 0, net_sad(&dst_address), &short_request, NULL));

	k_sleep(K_MSEC(MORE_THAN_EXCHANGE_LIFETIME_MS));
	zassert_equal(last_response_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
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

ZTEST(coap_client, test_observe)
{
	struct coap_client_request req = {
		.method = COAP_METHOD_GET,
		.confirmable = true,
		.path = TEST_PATH,
		.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN,
		.cb = coap_callback,
		.payload = short_payload,
		.len = strlen(short_payload),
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

static uint8_t saved_observe_token[COAP_TOKEN_MAX_LEN];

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

/* Uri-Query carried by the registration test; RFC 7641 requires a re-sent observe GET to
 * repeat the options of the registration request.
 */
#define TEST_QUERY "id=1"

/* Check a re-sent observe GET: CON/NON type, Observe option value, the token of the
 * original registration and its Uri-Query option.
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

static void verify_one_echo(void *buf, size_t len)
{
	struct coap_packet pkt = {0};
	struct coap_option options[2] = {0};

	zassert_ok(coap_packet_parse(&pkt, buf, len, NULL, 0), "Failed to parse packet");
	zassert_equal(coap_find_options(&pkt, COAP_OPTION_ECHO, options, ARRAY_SIZE(options)), 1,
		      "Expected one Echo option");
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

static int sent_block1_opts[8];
static int sent_upload_cnt;

/* Record the block1 option of every sent request */
static ssize_t z_impl_zsock_sendto_custom_fake_record_blocks(int sock, void *buf, size_t len,
							     int flags,
							     const struct net_sockaddr *dest_addr,
							     net_socklen_t addrlen)
{
	struct coap_packet req = {0};

	zassert_ok(coap_packet_parse(&req, buf, len, NULL, 0));
	if (sent_upload_cnt < (int)ARRAY_SIZE(sent_block1_opts)) {
		sent_block1_opts[sent_upload_cnt] = coap_get_option_int(&req, COAP_OPTION_BLOCK1);
		sent_upload_cnt++;
	}

	return z_impl_zsock_sendto_custom_fake(sock, buf, len, flags, dest_addr, addrlen);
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
