/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/coap.h>
#include <zephyr/net/coap_client_tcp.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#define SERVER_PORT 5683
#define TEST_PATH   "test"
#define TIMEOUT     K_SECONDS(2)
#define TIMEOUT_MS  2000

static struct coap_client_tcp client;
static int listen_fd = -1;
static int server_fd = -1;

static K_SEM_DEFINE(response_sem, 0, 10);
static int last_result_code;

static void response_cb(const struct coap_client_response_data *data, void *user_data)
{
	ARG_UNUSED(user_data);

	last_result_code = data->result_code;
	k_sem_give(&response_sem);
}

static void server_recv(uint8_t *buf, size_t len)
{
	struct zsock_pollfd pfd = { .fd = server_fd, .events = ZSOCK_POLLIN };

	while (len > 0) {
		ssize_t ret;

		zassert_equal(zsock_poll(&pfd, 1, TIMEOUT_MS), 1, "Nothing from the client");
		ret = zsock_recv(server_fd, buf, len, 0);
		zassert_true(ret > 0, "recv failed (%d)", errno);
		buf += ret;
		len -= ret;
	}
}

/* Read one message of the client, which is short enough to have its length in
 * the first byte (RFC 8323, section 3.2), and return its code and token.
 */
static uint8_t server_recv_message(uint8_t *token, uint8_t *tkl)
{
	uint8_t buf[COAP_TOKEN_MAX_LEN + 12];
	uint8_t hdr[2];
	uint8_t len;

	server_recv(hdr, sizeof(hdr));
	len = hdr[0] >> 4;
	*tkl = hdr[0] & 0x0F;
	zassert_true(len < 13U, "Extended length not expected");
	zassert_true(*tkl <= COAP_TOKEN_MAX_LEN, "Invalid token length");

	server_recv(buf, *tkl + len);
	memcpy(token, buf, *tkl);

	return hdr[1];
}

/* Send a 2.05 response, with option number opt of value "x" if opt is not 0 */
static void server_send_response(const uint8_t *token, uint8_t tkl, uint16_t opt)
{
	uint8_t buf[32];
	struct coap_packet response;

	zassert_ok(coap_tcp_packet_init(&response, buf, sizeof(buf), tkl, token,
					COAP_RESPONSE_CODE_CONTENT));
	if (opt != 0U) {
		zassert_ok(coap_packet_append_option(&response, opt, "x", 1));
	}
	zassert_ok(coap_tcp_packet_update_len(&response));

	zassert_equal(zsock_send(server_fd, response.data, response.offset, 0),
		      response.offset, "send failed (%d)", errno);
}

static void *suite_setup(void)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
		.sin_addr = { { { 127, 0, 0, 1 } } },
	};

	zassert_ok(coap_client_tcp_init(&client, NULL));

	listen_fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(listen_fd >= 0, "socket failed (%d)", errno);
	zassert_ok(zsock_bind(listen_fd, (struct net_sockaddr *)&addr, sizeof(addr)),
		   "bind failed (%d)", errno);
	zassert_ok(zsock_listen(listen_fd, 4), "listen failed (%d)", errno);

	return NULL;
}

/* Connect the client; the server takes the CSM the client starts with */
static void test_before(void *fixture)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
		.sin_addr = { { { 127, 0, 0, 1 } } },
	};
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl;
	int ret;

	ARG_UNUSED(fixture);

	k_sem_reset(&response_sem);
	last_result_code = 0;

	ret = coap_client_tcp_connect(&client, (struct net_sockaddr *)&addr, sizeof(addr),
				      NET_IPPROTO_TCP);
	zassert_ok(ret, "connect failed (%d)", ret);

	server_fd = zsock_accept(listen_fd, NULL, NULL);
	zassert_true(server_fd >= 0, "accept failed (%d)", errno);

	zassert_equal(server_recv_message(token, &tkl), COAP_SIGNAL_CODE_CSM, "CSM expected");
}

static void test_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (client.fd >= 0) {
		(void)coap_client_tcp_close(&client);
	}

	if (server_fd >= 0) {
		(void)zsock_close(server_fd);
		server_fd = -1;
	}
}

/* Send a GET and return the token the server received it with */
static void send_get(bool observe, uint8_t *token, uint8_t *tkl)
{
	struct coap_client_tcp_request req = {
		.method = COAP_METHOD_GET,
		.path = TEST_PATH,
		.cb = response_cb,
	};

	if (observe) {
		req.options[0].code = COAP_OPTION_OBSERVE;
		req.options[0].len = 0;
		req.num_options = 1;
	}

	zassert_ok(coap_client_tcp_req(&client, &req));
	zassert_equal(server_recv_message(token, tkl), COAP_METHOD_GET, "GET expected");
}

ZTEST(coap_client_tcp, test_response)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl;

	send_get(false, token, &tkl);
	server_send_response(token, tkl, 0);

	zassert_ok(k_sem_take(&response_sem, TIMEOUT), "No response");
	zassert_equal(last_result_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

/* RFC 7252, section 5.4.1: a response with an unrecognized critical option is
 * rejected, also one with an option that is only defined for requests.
 */
ZTEST(coap_client_tcp, test_critical_option_rejected)
{
	static const uint16_t options[] = {
		COAP_OPTION_IF_MATCH,
		COAP_OPTION_OSCORE,
		13, /* Unassigned */
		COAP_OPTION_PROXY_SCHEME,
	};
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl;

	ARRAY_FOR_EACH(options, i) {
		send_get(false, token, &tkl);
		server_send_response(token, tkl, options[i]);

		zassert_ok(k_sem_take(&response_sem, TIMEOUT), "No callback");
		zassert_equal(last_result_code, -EBADMSG, "Response with option %u accepted",
			      options[i]);
	}

	/* The client takes the next request */
	send_get(false, token, &tkl);
	server_send_response(token, tkl, 0);

	zassert_ok(k_sem_take(&response_sem, TIMEOUT), "No response");
	zassert_equal(last_result_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

/* An unrecognized elective option is ignored */
ZTEST(coap_client_tcp, test_elective_option_ignored)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl;

	send_get(false, token, &tkl);
	/* From the range reserved for experiments */
	server_send_response(token, tkl, 65000);

	zassert_ok(k_sem_take(&response_sem, TIMEOUT), "No response");
	zassert_equal(last_result_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected response");
}

/* There is no Reset to end the observation with at the server, so it goes on
 * after a rejected notification.
 */
ZTEST(coap_client_tcp, test_critical_option_notification_rejected)
{
	static const uint16_t options[] = {
		COAP_OPTION_OBSERVE,
		COAP_OPTION_IF_MATCH,
		COAP_OPTION_OBSERVE,
	};
	static const int results[] = {
		COAP_RESPONSE_CODE_CONTENT,
		-EBADMSG,
		COAP_RESPONSE_CODE_CONTENT,
	};
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl;

	send_get(true, token, &tkl);

	ARRAY_FOR_EACH(options, i) {
		server_send_response(token, tkl, options[i]);

		zassert_ok(k_sem_take(&response_sem, TIMEOUT), "No callback");
		zassert_equal(last_result_code, results[i], "Unexpected result %d",
			      last_result_code);
	}
}

ZTEST(coap_client_tcp, test_critical_option_registration_rejected)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl;

	send_get(true, token, &tkl);

	server_send_response(token, tkl, COAP_OPTION_IF_MATCH);
	zassert_ok(k_sem_take(&response_sem, TIMEOUT), "No callback");
	zassert_equal(last_result_code, -EBADMSG, "Unexpected result %d", last_result_code);

	/* The observation outlives the request timeout */
	zassert_equal(k_sem_take(&response_sem,
				 K_MSEC(2 * CONFIG_COAP_CLIENT_TCP_REQUEST_TIMEOUT)),
		      -EAGAIN, "Unexpected callback");

	server_send_response(token, tkl, COAP_OPTION_OBSERVE);
	zassert_ok(k_sem_take(&response_sem, TIMEOUT), "No callback");
	zassert_equal(last_result_code, COAP_RESPONSE_CODE_CONTENT, "Unexpected result %d",
		      last_result_code);
}

ZTEST_SUITE(coap_client_tcp, NULL, suite_setup, test_before, test_after, NULL);
