/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/net/coap_client_tcp.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#define SERVER_PORT 5683
#define CLOSE_TIMEOUT_MS 1000
#define RECV_WAIT_MS 100
#define RESPONSE_TIMEOUT_MS 1000

struct coap_client_tcp_fixture {
	struct coap_client_tcp client;
	struct net_sockaddr_in addr;
	/* Listening socket the client connects to */
	int listener;
	/* Connection of the client, as its peer has it */
	int peer;
	/* Result the request under way reported */
	int result;
};

static void response_cb(const struct coap_client_response_data *data, void *user_data)
{
	int *result = user_data;

	*result = data->result_code;
}

static void *suite_setup(void)
{
	static struct coap_client_tcp_fixture fixture = {
		.addr = {
			.sin_family = NET_AF_INET,
			.sin_port = net_htons(SERVER_PORT),
		},
	};

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &fixture.addr.sin_addr), 1);

	fixture.listener = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(fixture.listener >= 0);
	zassert_ok(zsock_bind(fixture.listener, (struct net_sockaddr *)&fixture.addr,
			      sizeof(fixture.addr)));
	zassert_ok(zsock_listen(fixture.listener, 1));

	zassert_ok(coap_client_tcp_init(&fixture.client, NULL));

	return &fixture;
}

/* Connect the client and send a request that gets no response */
static void before(void *data)
{
	struct coap_client_tcp_fixture *fixture = data;
	struct coap_client_tcp_request req = {
		.method = COAP_METHOD_GET,
		.path = "test",
		.cb = response_cb,
		.user_data = &fixture->result,
	};

	zassert_ok(coap_client_tcp_connect(&fixture->client,
					   (struct net_sockaddr *)&fixture->addr,
					   sizeof(fixture->addr), NET_IPPROTO_TCP));

	fixture->peer = zsock_accept(fixture->listener, NULL, NULL);
	zassert_true(fixture->peer >= 0);

	fixture->result = 0;
	zassert_ok(coap_client_tcp_req(&fixture->client, &req));
}

static void after(void *data)
{
	struct coap_client_tcp_fixture *fixture = data;

	(void)coap_client_tcp_close(&fixture->client);
	(void)zsock_close(fixture->peer);
}

/* Read exactly len bytes the client sent */
static void peer_recv(int peer, uint8_t *buf, size_t len)
{
	while (len > 0) {
		ssize_t ret = zsock_recv(peer, buf, len, 0);

		zassert_true(ret > 0, "connection ended");
		buf += ret;
		len -= ret;
	}
}

/* Read the next frame the client sent (RFC 8323, section 3.2) */
static void peer_recv_frame(int peer, struct coap_packet *frame, uint8_t *buf, uint16_t size)
{
	static const uint8_t ext_len_bytes[] = { 1U, 2U, 4U };
	static const uint32_t ext_len_offset[] = { 13U, 269U, 65805U };
	uint16_t hdr_len = 1U;
	uint32_t len;
	uint8_t tkl;

	peer_recv(peer, buf, 1);
	len = buf[0] >> 4;
	tkl = buf[0] & 0x0FU;

	if (len >= 13U) {
		uint8_t ext_len = ext_len_bytes[len - 13U];
		uint32_t ext = 0U;

		peer_recv(peer, &buf[1], ext_len);
		for (uint8_t i = 0U; i < ext_len; i++) {
			ext = (ext << 8) | buf[1 + i];
		}
		len = ext + ext_len_offset[len - 13U];
		hdr_len += ext_len;
	}

	zassert_true(hdr_len + 1U + tkl + len <= size, "frame too long");
	peer_recv(peer, &buf[hdr_len], 1U + tkl + len);
	zassert_ok(coap_tcp_packet_parse(frame, buf, hdr_len + 1U + tkl + len, NULL, 0));
}

/* Read the frames the client sent up to its next request, and build an empty
 * 2.05 Content response to that request
 */
static void peer_build_response(int peer, struct coap_packet *rsp, uint8_t *rsp_buf,
				uint16_t rsp_size)
{
	uint8_t buf[CONFIG_COAP_CLIENT_MESSAGE_SIZE];
	uint8_t token[COAP_TOKEN_MAX_LEN];
	struct coap_packet frame;
	uint8_t tkl;

	do {
		peer_recv_frame(peer, &frame, buf, sizeof(buf));
	} while (coap_tcp_header_get_code(&frame) != COAP_METHOD_GET);

	tkl = coap_tcp_header_get_token(&frame, token);
	zassert_ok(coap_tcp_packet_init(rsp, rsp_buf, rsp_size, tkl, token,
					COAP_RESPONSE_CODE_CONTENT));
	zassert_ok(coap_tcp_packet_update_len(rsp));
}

/* The peer sees the connection end, after what the client sent on it */
static void expect_connection_closed(int peer)
{
	struct zsock_pollfd pfd = {
		.fd = peer,
		.events = ZSOCK_POLLIN,
	};
	uint8_t buf[64];
	ssize_t len;

	do {
		zassert_equal(zsock_poll(&pfd, 1, CLOSE_TIMEOUT_MS), 1, "connection not closed");
		len = zsock_recv(peer, buf, sizeof(buf), 0);
	} while (len > 0);

	zexpect_equal(len, 0);
}

/* Closing a client with a request under way cancels the request and closes
 * the connection.
 *
 * The tests run in the order of their names, which makes this one the first.
 * Its request goes out at uptime 0, which the client is to tell from no time.
 */
ZTEST_F(coap_client_tcp, test_close_with_ongoing_request)
{
	zexpect_ok(coap_client_tcp_close(&fixture->client));
	zexpect_equal(fixture->result, -ECANCELED, "request not cancelled");

	expect_connection_closed(fixture->peer);
}

/* A frame with a reserved token length fails the request under way with
 * -EBADMSG, and the client drops the connection.
 */
ZTEST_F(coap_client_tcp, test_malformed_frame)
{
	/* Length 0, token length 15 (RFC 8323, section 3.2) */
	static const uint8_t frame[] = { 0x0F };

	zassert_equal(zsock_send(fixture->peer, frame, sizeof(frame), 0), sizeof(frame));
	k_sleep(K_MSEC(RECV_WAIT_MS));

	zexpect_equal(fixture->result, -EBADMSG, "request failed otherwise");
	expect_connection_closed(fixture->peer);
}

/* A Ping waiting for its Pong belongs to the connection, so that nothing is
 * under way after a close.
 */
ZTEST_F(coap_client_tcp, test_ping_forgotten_on_close)
{
	zassert_ok(coap_client_tcp_ping(&fixture->client));

	zexpect_ok(coap_client_tcp_close(&fixture->client));
	zexpect_false(coap_client_tcp_has_ongoing_exchange(&fixture->client),
		      "exchange under way after the close");
}

/* A connection the server ended takes the capabilities the server announced on
 * it along: the CSM of the next connection announces those of the client again.
 */
ZTEST_F(coap_client_tcp, test_reconnect_after_peer_close)
{
	uint8_t buf[CONFIG_COAP_CLIENT_MESSAGE_SIZE];
	uint8_t csm_buf[16];
	struct coap_packet frame;
	struct coap_packet csm;
	int mms;

	peer_recv_frame(fixture->peer, &frame, buf, sizeof(buf));
	zassert_equal(coap_tcp_header_get_code(&frame), COAP_SIGNAL_CODE_CSM);
	mms = coap_get_option_int(&frame, COAP_OPTION_SIGNAL_701_MMS);
	zassert_true(mms > 0, "no Max-Message-Size in the CSM");

	/* The server announces a smaller size, then ends the connection */
	zassert_ok(coap_tcp_packet_init(&csm, csm_buf, sizeof(csm_buf), 0, NULL,
					COAP_SIGNAL_CODE_CSM));
	zassert_ok(coap_append_option_int(&csm, COAP_OPTION_SIGNAL_701_MMS, mms / 2));
	zassert_ok(coap_tcp_packet_update_len(&csm));
	zassert_equal(zsock_send(fixture->peer, csm.data, csm.offset, 0), csm.offset);
	k_sleep(K_MSEC(RECV_WAIT_MS));

	zassert_ok(zsock_close(fixture->peer));
	k_sleep(K_MSEC(RECV_WAIT_MS));
	zexpect_equal(fixture->result, -ECONNRESET, "request failed otherwise");

	zassert_ok(coap_client_tcp_connect(&fixture->client,
					   (struct net_sockaddr *)&fixture->addr,
					   sizeof(fixture->addr), NET_IPPROTO_TCP));
	fixture->peer = zsock_accept(fixture->listener, NULL, NULL);
	zassert_true(fixture->peer >= 0);

	peer_recv_frame(fixture->peer, &frame, buf, sizeof(buf));
	zassert_equal(coap_tcp_header_get_code(&frame), COAP_SIGNAL_CODE_CSM);
	zexpect_equal(coap_get_option_int(&frame, COAP_OPTION_SIGNAL_701_MMS), mms,
		      "CSM announces what the earlier server did");
}

/* A Release signal reaches the server, and sending it returns 0 */
ZTEST_F(coap_client_tcp, test_release)
{
	uint8_t buf[CONFIG_COAP_CLIENT_MESSAGE_SIZE];
	struct coap_packet frame;

	zexpect_ok(coap_client_tcp_release(&fixture->client, NULL, 0));

	do {
		peer_recv_frame(fixture->peer, &frame, buf, sizeof(buf));
	} while (coap_tcp_header_get_code(&frame) != COAP_SIGNAL_CODE_RELEASE);
}

/* Resetting the requests leaves the connection as it is: a response the client
 * received part of before is completed by the rest of it, and the response
 * after it reaches the next request.
 */
ZTEST_F(coap_client_tcp, test_reset_keeps_partial_response)
{
	uint8_t first_buf[32];
	uint8_t next_buf[32];
	struct coap_packet first;
	struct coap_packet next;
	int result = 0;
	struct coap_client_tcp_request req = {
		.method = COAP_METHOD_GET,
		.path = "test",
		.cb = response_cb,
		.user_data = &result,
	};

	/* The first byte of the response to the request under way */
	peer_build_response(fixture->peer, &first, first_buf, sizeof(first_buf));
	zassert_equal(zsock_send(fixture->peer, first.data, 1, 0), 1);
	k_sleep(K_MSEC(RECV_WAIT_MS));

	coap_client_tcp_cancel_and_reset_all(&fixture->client);
	zexpect_equal(fixture->result, -ECANCELED, "request not cancelled");

	zassert_ok(coap_client_tcp_req(&fixture->client, &req));
	peer_build_response(fixture->peer, &next, next_buf, sizeof(next_buf));

	zassert_equal(zsock_send(fixture->peer, first.data + 1, first.offset - 1, 0),
		      first.offset - 1);
	zassert_equal(zsock_send(fixture->peer, next.data, next.offset, 0), next.offset);

	for (int i = 0; (i < RESPONSE_TIMEOUT_MS / RECV_WAIT_MS) && (result == 0); i++) {
		k_sleep(K_MSEC(RECV_WAIT_MS));
	}
	zexpect_equal(result, COAP_RESPONSE_CODE_CONTENT, "no response to the next request");
}

/* Resetting the requests cancels the one under way and leaves the client its
 * connection, which it still closes.
 */
ZTEST_F(coap_client_tcp, test_reset_then_close)
{
	coap_client_tcp_cancel_and_reset_all(&fixture->client);
	zexpect_equal(fixture->result, -ECANCELED, "request not cancelled");

	zexpect_ok(coap_client_tcp_close(&fixture->client));

	expect_connection_closed(fixture->peer);
}

ZTEST_SUITE(coap_client_tcp, NULL, suite_setup, before, after, NULL);
