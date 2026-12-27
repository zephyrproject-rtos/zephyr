/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests against a scripted peer on a raw socket, for the responses and the
 * connection handling the real server never produces. Each case runs on a
 * synchronous and on an asynchronous session; the request of a synchronous
 * one is sent from a thread of its own, while the test thread plays the peer.
 */

#include <errno.h>
#include <string.h>
#include <strings.h>

#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#include "common.h"

#define PEER_PORT 8081
#define PEER_HOST "example.test"
#define PEER_AUTHORITY PEER_HOST ":8081"
#define PEER_RECV_TIMEOUT_MS 2000
#define PEER_RX_SIZE 4096
#define BODY_BUF_SIZE 8192
#define SHORT_TIMEOUT_MS 300
#define UPLOAD_SIZE 1000

static struct http_client client;
static struct http_client_transport_tcp_ctx tcp_ctx;
static struct http_client_session_config cfg;
static struct test_response rsp;
static uint8_t body_buf[BODY_BUF_SIZE];
static uint8_t upload[UPLOAD_SIZE];
/* Requests must outlive the call in asynchronous mode. */
static struct http_client_request req;
static int listen_fd = -1;
static int conn = -1;
static bool session_async;
/* Connection taken over from the client after a protocol switch. */
static int switched_sock = -1;

/* What the peer has read and not consumed yet, and the request head taken
 * from it, NUL-terminated.
 */
static char peer_rx[PEER_RX_SIZE];
static size_t peer_rx_len;
static char head[PEER_RX_SIZE];

static K_THREAD_STACK_DEFINE(req_stack, 4096 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread req_thread;
static bool req_thread_running;
static int32_t req_timeout;
static int req_result;

/* Payload callback state */
static struct k_sem payload_gate;
static bool payload_gated;
static int payload_calls;

/* Peer */

static int peer_listen(void)
{
	struct net_sockaddr_in6 sa = { 0 };
	int fd, ret;

	fd = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	if (fd < 0) {
		return -errno;
	}

	ret = zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_REUSEADDR, &(int){ 1 }, sizeof(int));
	if (ret < 0) {
		ret = -errno;
		goto error;
	}

	sa.sin6_family = NET_AF_INET6;
	sa.sin6_port = net_htons(PEER_PORT);
	sa.sin6_addr = net_in6addr_loopback;

	ret = zsock_bind(fd, (struct net_sockaddr *)&sa, sizeof(sa));
	if (ret < 0) {
		ret = -errno;
		goto error;
	}

	ret = zsock_listen(fd, 2);
	if (ret < 0) {
		ret = -errno;
		goto error;
	}

	return fd;

error:
	zsock_close(fd);

	return ret;
}

static void peer_set_recv_timeout(uint32_t timeout_ms)
{
	struct zsock_timeval tv = {
		.tv_sec = timeout_ms / MSEC_PER_SEC,
		.tv_usec = (timeout_ms % MSEC_PER_SEC) * USEC_PER_MSEC,
	};
	int ret;

	ret = zsock_setsockopt(conn, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv, sizeof(tv));
	zassert_ok(ret, "setting the receive timeout failed (%d)", -errno);
}

/* Read more from the client. Returns the number of bytes read, 0 when the
 * client closed the connection, or a negative errno.
 */
static int peer_recv_more(void)
{
	int ret;

	zassert_true(peer_rx_len < sizeof(peer_rx) - 1, "peer buffer full");

	ret = zsock_recv(conn, peer_rx + peer_rx_len, sizeof(peer_rx) - 1 - peer_rx_len, 0);
	if (ret < 0) {
		return -errno;
	}

	peer_rx_len += ret;
	peer_rx[peer_rx_len] = '\0';

	return ret;
}

static void peer_consume(size_t len)
{
	peer_rx_len -= len;
	memmove(peer_rx, peer_rx + len, peer_rx_len + 1);
}

/* Read the head of the client's request into head, up to and including the
 * empty line.
 */
static void expect_head(void)
{
	char *end;
	size_t len;

	peer_rx[peer_rx_len] = '\0';

	while ((end = strstr(peer_rx, "\r\n\r\n")) == NULL) {
		int ret = peer_recv_more();

		zassert_true(ret > 0, "no request from the client (%d)", ret);
	}

	len = (end - peer_rx) + 4;
	memcpy(head, peer_rx, len);
	head[len] = '\0';
	peer_consume(len);
}

/* Read exactly len bytes that follow the request head. */
static const char *expect_bytes(size_t len)
{
	static char bytes[PEER_RX_SIZE];

	zassert_true(len < sizeof(bytes), "too much to read");

	while (peer_rx_len < len) {
		int ret = peer_recv_more();

		zassert_true(ret > 0, "no data from the client (%d)", ret);
	}

	memcpy(bytes, peer_rx, len);
	bytes[len] = '\0';
	peer_consume(len);

	return bytes;
}

static void expect_text(const char *text)
{
	size_t len = strlen(text);
	const char *got = expect_bytes(len);

	zassert_mem_equal(got, text, len, "unexpected data from the client: '%s'", got);
}

/* The client has nothing more to say within the given time. */
static void expect_silence(uint32_t timeout_ms)
{
	int ret;

	zassert_equal(peer_rx_len, 0, "unexpected data from the client: '%s'", peer_rx);

	peer_set_recv_timeout(timeout_ms);
	ret = peer_recv_more();
	peer_set_recv_timeout(PEER_RECV_TIMEOUT_MS);

	zassert_equal(ret, -EAGAIN, "unexpected data or close from the client (%d)", ret);
}

/* The client closes the connection. */
static void expect_close(void)
{
	int ret;

	zassert_equal(peer_rx_len, 0, "unexpected data from the client: '%s'", peer_rx);

	ret = peer_recv_more();
	zassert_equal(ret, 0, "connection not closed by the client (%d)", ret);
}

static bool head_starts_with(const char *line)
{
	return strncmp(head, line, strlen(line)) == 0 && head[strlen(line)] == '\r';
}

/* Whether the request head holds the given header line. */
static bool head_has(const char *line)
{
	const char *pos = head;
	size_t len = strlen(line);

	while ((pos = strstr(pos, "\r\n")) != NULL) {
		pos += 2;
		if (strncmp(pos, line, len) == 0 && pos[len] == '\r') {
			return true;
		}
	}

	return false;
}

static void peer_send(const char *data)
{
	size_t len = strlen(data);

	while (len > 0) {
		int ret = zsock_send(conn, data, len, 0);

		zassert_true(ret > 0, "peer send failed (%d)", -errno);
		data += ret;
		len -= ret;
	}
}

/* Send a few bytes at a time, with a pause for the client to take them. */
static void peer_send_sliced(const char *data, size_t slice)
{
	size_t len = strlen(data);

	while (len > 0) {
		size_t now = MIN(len, slice);
		int ret = zsock_send(conn, data, now, 0);

		zassert_equal(ret, now, "peer send failed (%d)", -errno);
		data += now;
		len -= now;
		k_msleep(2);
	}
}

static void peer_close(void)
{
	if (conn >= 0) {
		zsock_close(conn);
		conn = -1;
	}
}

/* Client */

static void session_open_host(bool async, const char *host)
{
	struct net_sockaddr_in6 *sa = (struct net_sockaddr_in6 *)&cfg.server_addr;
	int ret;

	memset(&tcp_ctx, 0, sizeof(tcp_ctx));
	ret = http_client_init_tcp(&client, HTTP_CLIENT_VERSION_1_1, &tcp_ctx);
	zassert_ok(ret, "client init failed (%d)", ret);

	memset(&cfg, 0, sizeof(cfg));
	sa->sin6_family = NET_AF_INET6;
	sa->sin6_port = net_htons(PEER_PORT);
	sa->sin6_addr = net_in6addr_loopback;
	cfg.addrlen = sizeof(*sa);
	cfg.host = host;
	cfg.async = async;

	ret = http_client_connect(&client, &cfg);
	zassert_ok(ret, "connect failed (%d)", ret);

	conn = zsock_accept(listen_fd, NULL, NULL);
	zassert_true(conn >= 0, "accept failed (%d)", -errno);

	peer_set_recv_timeout(PEER_RECV_TIMEOUT_MS);
	peer_rx_len = 0;
	session_async = async;
}

static void session_open(bool async)
{
	session_open_host(async, PEER_HOST);
}

static void req_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	req_result = http_client_send_request(&client, &req, req_timeout, &rsp);
}

/* Send the request prepared in req from the request thread. */
static void start_request_thread(int32_t timeout)
{
	req_timeout = timeout;

	k_thread_create(&req_thread, req_stack, K_THREAD_STACK_SIZEOF(req_stack), req_thread_fn,
			NULL, NULL, NULL, K_PRIO_PREEMPT(8), 0, K_NO_WAIT);
	req_thread_running = true;
}

static int join_request_thread(void)
{
	int ret = k_thread_join(&req_thread, K_SECONDS(5));

	zassert_ok(ret, "request did not return");
	req_thread_running = false;

	return req_result;
}

/* Send the request prepared in req: from this thread on an asynchronous
 * session, where the call returns once the request is out, from the request
 * thread on a synchronous one.
 */
static void start_request(int32_t timeout)
{
	test_response_init(&rsp, body_buf, sizeof(body_buf));
	req.response_cb = test_response_cb;

	if (session_async) {
		int ret = http_client_send_request(&client, &req, timeout, &rsp);

		zassert_ok(ret, "request failed (%d)", ret);
	} else {
		start_request_thread(timeout);
	}
}

static void start_method(enum http_method method, const char *url)
{
	memset(&req, 0, sizeof(req));
	req.method = method;
	req.url = url;

	start_request(TEST_REQUEST_TIMEOUT_MS);
}

/* Wait for the transaction to end, with the given result of the request on a
 * synchronous session.
 */
static void finish_request(int expected)
{
	int ret = test_response_wait(&rsp, K_SECONDS(5));

	zassert_ok(ret, "transaction did not complete");

	if (!session_async) {
		ret = join_request_thread();
		zassert_equal(ret, expected, "request returned %d", ret);
	}
}

static void assert_complete(uint16_t status, const char *body)
{
	zassert_false(rsp.aborted, "transaction aborted, err %d", rsp.error);
	zassert_equal(rsp.final_count, 1, "final reported %d times", rsp.final_count);
	zassert_equal(rsp.abort_count, 0, "abort reported");
	zassert_equal(rsp.status, status, "unexpected status %u", rsp.status);
	zassert_false(rsp.body_overflow, "body buffer too small");
	zassert_equal(rsp.body_len, strlen(body), "unexpected body length %zu", rsp.body_len);
	zassert_mem_equal(rsp.body, body, rsp.body_len, "unexpected body");
}

static void assert_aborted(int error)
{
	zassert_true(rsp.aborted, "transaction not aborted");
	zassert_equal(rsp.abort_count, 1, "abort reported %d times", rsp.abort_count);
	zassert_equal(rsp.final_count, 0, "final reported");
	zassert_equal(rsp.error, error, "unexpected error %d", rsp.error);
}

static void assert_header(const char *name, const char *value)
{
	const char *got = test_response_header(&rsp, name);

	zassert_not_null(got, "header %s missing", name);
	zassert_str_equal(got, value, "header %s is '%s'", name, got);
}

/* The session is over: a request on it is refused. */
static void assert_session_closed(void)
{
	static struct test_response closed_rsp;
	struct http_client_request closed_req = {
		.method = HTTP_GET,
		.url = "/closed",
		.response_cb = test_response_cb,
	};
	int ret;

	test_response_init(&closed_rsp, NULL, 0);

	ret = http_client_send_request(&client, &closed_req, TEST_REQUEST_TIMEOUT_MS,
				       &closed_rsp);
	zassert_equal(ret, -ENOTCONN, "request on a closed session returned %d", ret);
	zassert_true(closed_rsp.aborted, "refused request not reported");
}

/* A GET that the peer answers with the given response. */
static void get_exchange(const char *url, const char *response)
{
	start_method(HTTP_GET, url);
	expect_head();
	peer_send(response);
	finish_request(0);
}

/* Cases */

static void run_get_content_length(bool async)
{
	session_open(async);

	get_exchange("/index.html", "HTTP/1.1 200 OK\r\n"
				    "Content-Type: text/plain\r\n"
				    "Content-Encoding: identity\r\n"
				    "Content-Length: 5\r\n"
				    "X-Mixed-Case:   padded value \t\r\n"
				    "\r\n"
				    "hello");

	zassert_true(head_starts_with("GET /index.html HTTP/1.1"), "request line: %s", head);
	zassert_true(head_has("host: " PEER_AUTHORITY), "Host missing: %s", head);
	zassert_false(head_has("transfer-encoding: chunked"), "unexpected chunked: %s", head);
	zassert_false(head_has("content-length: 0"), "unexpected content-length: %s", head);

	assert_complete(200, "hello");
	zassert_true(rsp.content_len_present, "content length missing");
	zassert_equal(rsp.content_len, 5, "content length %zu", rsp.content_len);
	zassert_equal(rsp.header_blocks, 1, "%d header blocks", rsp.header_blocks);
	assert_header("content-type", "text/plain");
	assert_header("content-length", "5");
	assert_header("x-mixed-case", "padded value");
	zassert_str_equal(rsp.headers[0].name, "content-type", "name not in lowercase: %s",
			  rsp.headers[0].name);
}

static void run_keep_alive(bool async)
{
	session_open(async);

	get_exchange("/first", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\none");
	assert_complete(200, "one");

	get_exchange("/second", "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
	zassert_true(head_starts_with("GET /second HTTP/1.1"), "request line: %s", head);
	assert_complete(404, "");
	zassert_equal(rsp.header_blocks, 1, "%d header blocks", rsp.header_blocks);

	get_exchange("/third", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
			       "5\r\nthree\r\n0\r\n\r\n");
	assert_complete(200, "three");
}

static const char chunked_response[] = "HTTP/1.1 200 OK\r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Server: peer\r\n"
				       "\r\n"
				       "4\r\nWiki\r\n"
				       "6;ext=1\r\npedia \r\n"
				       "E\r\nin \r\n\r\nchunks.\r\n"
				       "0\r\n"
				       "X-Checksum: abc\r\n"
				       "X-Other: def\r\n"
				       "\r\n";

static void assert_chunked_response(void)
{
	assert_complete(200, "Wikipedia in \r\n\r\nchunks.");
	zassert_false(rsp.content_len_present, "content length present");
	assert_header("server", "peer");
	assert_header("x-checksum", "abc");
	assert_header("x-other", "def");
	zassert_equal(rsp.header_blocks, 2, "%d header blocks", rsp.header_blocks);
}

static void run_get_chunked(bool async)
{
	session_open(async);

	get_exchange("/chunked", chunked_response);
	assert_chunked_response();

	/* The connection is in step for another request. */
	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

static void run_sliced(bool async)
{
	session_open(async);

	for (size_t slice = 1; slice <= 3; slice++) {
		start_method(HTTP_GET, "/chunked");
		expect_head();
		peer_send_sliced(chunked_response, slice);
		finish_request(0);
		assert_chunked_response();
	}
}

static void run_close_delimited(bool async)
{
	session_open(async);

	start_method(HTTP_GET, "/stream");
	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nServer: peer\r\n\r\nuntil the ");
	k_msleep(20);
	peer_send("end");
	peer_close();
	finish_request(0);

	assert_complete(200, "until the end");
	assert_session_closed();
}

/* An upgrade the server offers is not taken, and the response is framed as
 * any other.
 */
static void run_upgrade_offered(bool async)
{
	session_open(async);

	start_method(HTTP_GET, "/stream");
	expect_head();
	peer_send("HTTP/1.1 200 OK\r\n"
		  "Upgrade: h2c\r\n"
		  "Connection: Upgrade, close\r\n"
		  "\r\n"
		  "until the ");
	k_msleep(20);
	peer_send("end");
	peer_close();
	finish_request(0);

	assert_complete(200, "until the end");
	assert_session_closed();

	session_open(async);

	get_exchange("/sized", "HTTP/1.1 200 OK\r\n"
			       "Upgrade: h2c\r\n"
			       "Connection: Upgrade\r\n"
			       "Content-Length: 5\r\n"
			       "\r\n"
			       "hello");
	assert_complete(200, "hello");

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

#define SWITCH_ACCEPT "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="
#define SWITCH_RESPONSE                                                                            \
	"HTTP/1.1 101 Switching Protocols\r\n"                                                     \
	"Upgrade: websocket\r\n"                                                                   \
	"Connection: Upgrade\r\n"                                                                  \
	"Sec-WebSocket-Accept: " SWITCH_ACCEPT "\r\n"                                              \
	"\r\n"

/* Ask the peer to switch the connection to another protocol. */
static void start_upgrade(void)
{
	static const struct http_client_header headers[] = {
		{ "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==" },
		{ "Sec-WebSocket-Version", "13" },
	};

	memset(&req, 0, sizeof(req));
	req.method = HTTP_GET;
	req.url = "/chat";
	req.upgrade = "websocket";
	req.header_fields = headers;
	req.headers_count = ARRAY_SIZE(headers);
	start_request(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	zassert_true(head_has("connection: upgrade"), "Connection missing: %s", head);
	zassert_true(head_has("upgrade: websocket"), "Upgrade missing: %s", head);
	zassert_true(head_has("sec-websocket-version: 13"), "header missing: %s", head);
}

/* Take the switched connection over, with the given data received on it
 * along with the response.
 */
static void take_over(const char *leftover)
{
	struct zsock_timeval tv = { .tv_sec = PEER_RECV_TIMEOUT_MS / MSEC_PER_SEC };
	const uint8_t *data = NULL;
	size_t len = SIZE_MAX;
	int ret;

	ret = http_client_detach(&client, &data, &len);
	zassert_true(ret >= 0, "connection not handed over (%d)", ret);
	switched_sock = ret;

	zassert_equal(len, strlen(leftover), "%zu bytes left over", len);
	zassert_mem_equal(data, leftover, len, "unexpected data left over");
	zassert_equal(tcp_ctx.sock, -1, "socket still with the transport");

	ret = http_client_detach(&client, &data, &len);
	zassert_equal(ret, -ENOTCONN, "connection handed over twice (%d)", ret);

	ret = zsock_setsockopt(switched_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv,
			       sizeof(tv));
	zassert_ok(ret, "setting the receive timeout failed (%d)", -errno);
}

/* The peer's data arrives on the connection taken over. */
static void expect_switched(const char *text)
{
	char buf[32];
	int ret;

	zassert_true(strlen(text) <= sizeof(buf), "too much to read");

	ret = zsock_recv(switched_sock, buf, sizeof(buf), 0);
	zassert_equal(ret, strlen(text), "unexpected read on the connection (%d)", ret);
	zassert_mem_equal(buf, text, ret, "unexpected data on the connection");
}

static void run_upgrade(bool async)
{
	int first, ret;

	session_open(async);

	start_upgrade();
	peer_send(SWITCH_RESPONSE "first frame");
	finish_request(0);

	assert_complete(101, "");
	assert_header("upgrade", "websocket");
	assert_header("sec-websocket-accept", SWITCH_ACCEPT);
	zassert_equal(client.session.state, HTTP_CLIENT_SESSION_UPGRADED, "session not switched");
	assert_session_closed();

	take_over("first frame");

	/* The connection is the application's, in both directions. */
	peer_send("second");
	expect_switched("second");

	ret = zsock_send(switched_sock, "reply", 5, 0);
	zassert_equal(ret, 5, "send on the connection failed (%d)", -errno);
	expect_text("reply");

	/* The client takes another session meanwhile. */
	first = conn;
	session_open(async);
	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
	zassert_ok(http_client_disconnect(&client), "disconnect failed");
	expect_close();

	peer_close();
	conn = first;
	peer_send("third");
	expect_switched("third");
}

/* What the peer sends once the response is complete is not read by the
 * client, and waits on the connection.
 */
static void run_upgrade_data_later(bool async)
{
	session_open(async);

	start_upgrade();
	peer_send_sliced(SWITCH_RESPONSE, 7);
	finish_request(0);
	assert_complete(101, "");

	peer_send("later");
	k_msleep(50);

	take_over("");
	expect_switched("later");
}

/* A server that does not switch answers as it would any other request. */
static void run_upgrade_declined(bool async)
{
	const uint8_t *data;
	size_t len;
	int ret;

	session_open(async);

	start_upgrade();
	peer_send("HTTP/1.1 426 Upgrade Required\r\n"
		  "Upgrade: h2c\r\n"
		  "Connection: Upgrade\r\n"
		  "Content-Length: 2\r\n"
		  "\r\n"
		  "no");
	finish_request(0);
	assert_complete(426, "no");

	ret = http_client_detach(&client, &data, &len);
	zassert_equal(ret, -ENOTCONN, "connection handed over (%d)", ret);

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

/* A switched connection that is not taken over is closed by a disconnect. */
static void run_upgrade_dropped(bool async)
{
	const uint8_t *data;
	size_t len;
	int ret;

	session_open(async);

	start_upgrade();
	peer_send(SWITCH_RESPONSE);
	finish_request(0);
	assert_complete(101, "");

	ret = http_client_disconnect(&client);
	zassert_ok(ret, "disconnect failed (%d)", ret);
	expect_close();

	ret = http_client_detach(&client, &data, &len);
	zassert_equal(ret, -ENOTCONN, "closed connection handed over (%d)", ret);
}

/* A protocol that cannot be sent in a field is refused before anything is
 * sent, and the connection stays in use.
 */
static void refused_upgrade(const char *upgrade)
{
	int ret;

	memset(&req, 0, sizeof(req));
	req.method = HTTP_GET;
	req.url = "/chat";
	req.upgrade = upgrade;
	req.response_cb = test_response_cb;
	test_response_init(&rsp, body_buf, sizeof(body_buf));

	ret = http_client_send_request(&client, &req, TEST_REQUEST_TIMEOUT_MS, &rsp);
	zassert_equal(ret, -EINVAL, "request returned %d", ret);
	assert_aborted(-EINVAL);
}

ZTEST(http1_client_peer, test_peer_upgrade_refused)
{
	session_open(false);

	refused_upgrade("");
	refused_upgrade("websocket\r\nx-injected: 1");
	expect_silence(50);

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

static void run_head(bool async)
{
	session_open(async);

	start_method(HTTP_HEAD, "/file");
	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 1234\r\n\r\n");
	finish_request(0);

	zassert_true(head_starts_with("HEAD /file HTTP/1.1"), "request line: %s", head);
	assert_complete(200, "");
	zassert_true(rsp.content_len_present, "content length missing");
	zassert_equal(rsp.content_len, 1234, "content length %zu", rsp.content_len);
	zassert_equal(rsp.header_blocks, 1, "%d header blocks", rsp.header_blocks);

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

static void run_no_content(bool async)
{
	session_open(async);

	get_exchange("/empty", "HTTP/1.1 204 No Content\r\nServer: peer\r\n\r\n");
	assert_complete(204, "");

	/* Describes the content it does not carry. */
	get_exchange("/cached", "HTTP/1.1 304 Not Modified\r\nContent-Length: 10\r\n\r\n");
	assert_complete(304, "");

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

static void run_interim(bool async)
{
	session_open(async);

	start_method(HTTP_GET, "/slow");
	expect_head();
	peer_send("HTTP/1.1 103 Early Hints\r\nLink: </style.css>\r\n\r\n");
	k_msleep(20);
	peer_send("HTTP/1.1 102 Processing\r\nX-Step: 2\r\n\r\n"
		  "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nX-Final: yes\r\n\r\ndone");
	finish_request(0);

	assert_complete(200, "done");
	zassert_equal(rsp.header_blocks, 3, "%d header blocks", rsp.header_blocks);
	zassert_equal(rsp.block_status[0], 103, "first block status %u", rsp.block_status[0]);
	zassert_equal(rsp.block_status[1], 102, "second block status %u", rsp.block_status[1]);
	zassert_equal(rsp.block_status[2], 200, "third block status %u", rsp.block_status[2]);
	assert_header("link", "</style.css>");
	assert_header("x-final", "yes");

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

static void run_response_close(bool async)
{
	session_open(async);

	get_exchange("/last", "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 3\r\n\r\n"
			      "bye");
	assert_complete(200, "bye");

	expect_close();
	assert_session_closed();
}

static void run_http10(bool async)
{
	session_open(async);

	get_exchange("/old", "HTTP/1.0 200 OK\r\nContent-Length: 3\r\n\r\nold");
	assert_complete(200, "old");

	expect_close();
	assert_session_closed();
}

static void run_http10_keep_alive(bool async)
{
	session_open(async);

	get_exchange("/old", "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\n"
			     "Content-Length: 3\r\n\r\nold");
	assert_complete(200, "old");

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

static void run_request_close(bool async)
{
	static const struct http_client_header headers[] = {
		{ "Connection", "keep-alive, Close" },
	};

	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_GET;
	req.url = "/once";
	req.header_fields = headers;
	req.headers_count = ARRAY_SIZE(headers);
	start_request(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	zassert_true(head_has("connection: keep-alive, Close"), "Connection missing: %s", head);
	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	finish_request(0);

	assert_complete(200, "ok");
	expect_close();
	assert_session_closed();
}

static void run_request_headers(bool async)
{
	static char long_value[600];
	static const struct http_client_header headers[] = {
		{ "Host", "other.test:99" },
		{ "X-Custom", "one" },
		{ "Transfer-Encoding", "gzip" },
		{ "Upgrade", "websocket" },
		{ "X-Long", long_value },
		{ "Accept", "*/*" },
	};

	memset(long_value, 'v', sizeof(long_value) - 1);

	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_GET;
	req.url = "no/slash?q=1";
	req.header_fields = headers;
	req.headers_count = ARRAY_SIZE(headers);
	start_request(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
	finish_request(0);

	zassert_true(head_starts_with("GET /no/slash?q=1 HTTP/1.1"), "request line: %s", head);
	zassert_true(head_has("host: other.test:99"), "Host missing: %s", head);
	zassert_false(head_has("host: " PEER_AUTHORITY), "second Host: %s", head);
	zassert_true(head_has("x-custom: one"), "custom header missing: %s", head);
	zassert_true(head_has("accept: */*"), "header after the long one missing: %s", head);
	zassert_is_null(strstr(head, "transfer-encoding"), "Transfer-Encoding sent: %s", head);
	zassert_is_null(strstr(head, "upgrade"), "Upgrade sent: %s", head);
	zassert_not_null(strstr(head, long_value), "long value cut: %s", head);
	assert_complete(200, "");
}

static void run_post_payload(bool async)
{
	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_POST;
	req.url = "/submit";
	req.content_type_value = "application/octet-stream";
	req.payload = upload;
	req.payload_len = sizeof(upload);
	start_request(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	zassert_true(head_starts_with("POST /submit HTTP/1.1"), "request line: %s", head);
	zassert_true(head_has("content-length: 1000"), "Content-Length missing: %s", head);
	zassert_true(head_has("content-type: application/octet-stream"),
		     "Content-Type missing: %s", head);
	zassert_false(head_has("transfer-encoding: chunked"), "unexpected chunked: %s", head);
	zassert_mem_equal(expect_bytes(sizeof(upload)), upload, sizeof(upload),
			  "payload corrupted");

	peer_send("HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n");
	finish_request(0);
	assert_complete(201, "");
	expect_silence(50);
}

static int chunked_payload_cb(size_t offset, const uint8_t **payload, size_t *len, bool *more,
			      void *user_data)
{
	static const char *const parts[] = { "first ", "second part ", "3" };
	size_t idx = payload_calls++;

	ARG_UNUSED(offset);
	ARG_UNUSED(user_data);

	if (payload_gated && idx == 1) {
		(void)k_sem_take(&payload_gate, K_SECONDS(5));
	}

	*payload = parts[idx];
	*len = strlen(parts[idx]);
	*more = (idx + 1 < ARRAY_SIZE(parts));

	return 0;
}

static void run_post_chunked(bool async)
{
	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_POST;
	req.url = "/stream";
	req.payload_cb = chunked_payload_cb;
	start_request(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	zassert_true(head_has("transfer-encoding: chunked"), "chunked missing: %s", head);
	zassert_is_null(strstr(head, "content-length"), "Content-Length sent: %s", head);
	expect_text("6\r\nfirst \r\nc\r\nsecond part \r\n1\r\n3\r\n0\r\n\r\n");

	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	finish_request(0);
	assert_complete(200, "ok");
	expect_silence(50);

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

#define LARGE_CHUNK_SIZE (CONFIG_HTTP_CLIENT_TX_BUFFER_SIZE + 44)

static int large_chunks_payload_cb(size_t offset, const uint8_t **payload, size_t *len, bool *more,
				   void *user_data)
{
	static const size_t sizes[] = { LARGE_CHUNK_SIZE, LARGE_CHUNK_SIZE, 5, LARGE_CHUNK_SIZE };
	size_t idx = payload_calls++;

	ARG_UNUSED(offset);
	ARG_UNUSED(user_data);

	*payload = upload;
	*len = sizes[idx];
	*more = (idx + 1 < ARRAY_SIZE(sizes));

	return 0;
}

static void expect_large_chunk(void)
{
	char line[16];

	snprintk(line, sizeof(line), "%x\r\n", LARGE_CHUNK_SIZE);
	expect_text(line);
	zassert_mem_equal(expect_bytes(LARGE_CHUNK_SIZE), upload, LARGE_CHUNK_SIZE);
	expect_text("\r\n");
}

/* Chunks that do not fit the TX buffer next to their framing. */
static void run_post_chunked_large(bool async)
{
	for (size_t i = 0; i < sizeof(upload); i++) {
		upload[i] = (uint8_t)('a' + i % 26);
	}

	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_POST;
	req.url = "/stream";
	req.payload_cb = large_chunks_payload_cb;
	start_request(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	expect_large_chunk();
	expect_large_chunk();
	expect_text("5\r\nabcde\r\n");
	expect_large_chunk();
	expect_text("0\r\n\r\n");

	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	finish_request(0);
	assert_complete(200, "ok");
	expect_silence(50);
}

static int sized_payload_cb(size_t offset, const uint8_t **payload, size_t *len, bool *more,
			    void *user_data)
{
	ARG_UNUSED(user_data);

	*payload = upload + offset;
	*len = MIN(sizeof(upload) - offset, 300);
	*more = (offset + *len < sizeof(upload));

	return 0;
}

/* A payload from the callback is not chunked when the application gives its
 * length.
 */
static void run_post_payload_cb_length(bool async)
{
	static const struct http_client_header headers[] = {
		{ "Content-Length", "1000" },
	};

	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_PUT;
	req.url = "/sized";
	req.payload_cb = sized_payload_cb;
	req.header_fields = headers;
	req.headers_count = ARRAY_SIZE(headers);
	start_request(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	zassert_true(head_has("content-length: 1000"), "Content-Length missing: %s", head);
	zassert_false(head_has("transfer-encoding: chunked"), "unexpected chunked: %s", head);
	zassert_mem_equal(expect_bytes(sizeof(upload)), upload, sizeof(upload),
			  "payload corrupted");

	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
	finish_request(0);
	assert_complete(200, "");
}

/* A payload that does not match the length given for it ends the session. */
static void payload_length_mismatch(const char *length)
{
	const struct http_client_header headers[] = {
		{ "Content-Length", length },
	};
	int ret;

	session_open(false);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_PUT;
	req.url = "/sized";
	req.payload_cb = sized_payload_cb;
	req.header_fields = headers;
	req.headers_count = ARRAY_SIZE(headers);
	req.response_cb = test_response_cb;
	test_response_init(&rsp, body_buf, sizeof(body_buf));

	ret = http_client_send_request(&client, &req, TEST_REQUEST_TIMEOUT_MS, &rsp);
	zassert_equal(ret, -EMSGSIZE, "request returned %d", ret);
	assert_aborted(-EMSGSIZE);
	assert_session_closed();
}

ZTEST(http1_client_peer, test_peer_payload_longer_than_length)
{
	payload_length_mismatch("500");
}

ZTEST(http1_client_peer, test_peer_payload_shorter_than_length)
{
	payload_length_mismatch("1200");
}

/* A length the request cannot keep is refused before anything is sent, and
 * the connection stays in use.
 */
static void refused_length(const char *length, const char *repeated, int error)
{
	const struct http_client_header headers[] = {
		{ "Content-Length", length },
		{ "Content-Length", repeated },
	};
	int ret;

	memset(&req, 0, sizeof(req));
	req.method = HTTP_PUT;
	req.url = "/sized";
	req.header_fields = headers;
	req.headers_count = (repeated != NULL) ? 2U : 1U;
	req.response_cb = test_response_cb;
	test_response_init(&rsp, body_buf, sizeof(body_buf));

	ret = http_client_send_request(&client, &req, TEST_REQUEST_TIMEOUT_MS, &rsp);
	zassert_equal(ret, error, "request returned %d", ret);
	assert_aborted(error);
}

ZTEST(http1_client_peer, test_peer_length_refused)
{
	session_open(false);

	refused_length("10", NULL, -EMSGSIZE);
	refused_length("-5", NULL, -EINVAL);
	refused_length("+5", NULL, -EINVAL);
	refused_length("5x", NULL, -EINVAL);
	refused_length("", NULL, -EINVAL);
	refused_length("0", "0", -EINVAL);
	refused_length("0", "10", -EINVAL);
	expect_silence(50);

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

static void run_post_empty(bool async)
{
	session_open(async);

	start_method(HTTP_POST, "/trigger");
	expect_head();
	zassert_true(head_has("content-length: 0"), "Content-Length missing: %s", head);
	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
	finish_request(0);
	assert_complete(200, "");
}

static void run_folded_header(bool async)
{
	session_open(async);

	get_exchange("/fold", "HTTP/1.1 200 OK\r\n"
			      "X-Folded: first\r\n"
			      "   second\r\n"
			      "\tthird\r\n"
			      "X-After: plain\r\n"
			      "Content-Length: 0\r\n"
			      "\r\n");

	assert_complete(200, "");
	assert_header("x-folded", "first second third");
	assert_header("x-after", "plain");
}

/* Without a session host the server address names the authority. */
static void run_no_session_host(bool async)
{
	session_open_host(async, NULL);

	get_exchange("/", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");

	zassert_true(head_has("host: [::1]:8081\r\n"), "Host missing: %s", head);
	assert_complete(200, "ok");
}

static void run_chunked_trailers(bool async)
{
	session_open(async);

	get_exchange("/trailers", "HTTP/1.1 200 OK\r\n"
				  "Transfer-Encoding: chunked\r\n"
				  "Trailer: X-Checksum\r\n"
				  "\r\n"
				  "5\r\nhello\r\n"
				  "0\r\n"
				  "X-Checksum: abc123\r\n"
				  "X-Other:  spaced \r\n"
				  "\r\n");

	assert_complete(200, "hello");
	assert_header("trailer", "X-Checksum");
	assert_header("x-checksum", "abc123");
	assert_header("x-other", "spaced");
	zassert_equal(rsp.header_blocks, 2, "%d header blocks", rsp.header_blocks);
	expect_silence(50);

	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

static void run_skip_response_headers(bool async)
{
	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_GET;
	req.url = "/quiet";
	req.skip_response_headers = true;
	start_request(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\nok");
	finish_request(0);

	assert_complete(200, "ok");
	zassert_equal(rsp.header_count, 0, "%zu headers reported", rsp.header_count);
	zassert_true(rsp.content_len_present, "content length missing");
}

/* More fields than the headers buffer holds are reported in several blocks. */
static void run_many_headers(bool async)
{
	static char response[1024];
	char name[16];
	size_t len;

	session_open(async);

	len = snprintk(response, sizeof(response), "HTTP/1.1 200 OK\r\n");
	for (int i = 0; i < 12; i++) {
		len += snprintk(response + len, sizeof(response) - len,
				"X-Field-%02d: %048d\r\n", i, i);
	}

	len += snprintk(response + len, sizeof(response) - len, "Content-Length: 0\r\n\r\n");
	zassert_true(len < sizeof(response), "response buffer too small");

	get_exchange("/many", response);

	assert_complete(200, "");
	zassert_true(rsp.header_blocks > 1, "%d header blocks", rsp.header_blocks);
	zassert_equal(rsp.header_count, 13, "%zu headers reported", rsp.header_count);

	for (int i = 0; i < 12; i++) {
		snprintk(name, sizeof(name), "x-field-%02d", i);
		zassert_not_null(test_response_header(&rsp, name), "header %s missing", name);
	}
}

/* Requests that fail end the session, as nothing else tells where the next
 * response would start.
 */
static void failed_exchange(const char *response, int error)
{
	start_method(HTTP_GET, "/broken");
	expect_head();
	peer_send(response);
	finish_request(error);

	assert_aborted(error);
	expect_close();
	assert_session_closed();
}

static void run_malformed_status_line(bool async)
{
	session_open(async);

	failed_exchange("HTTP/1.1 OK 200\r\nContent-Length: 0\r\n\r\n", -EBADMSG);
}

static void run_malformed_chunk(bool async)
{
	session_open(async);

	failed_exchange("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", -EBADMSG);
}

/* Two framings for one body are not told apart but refused (RFC 9112,
 * Section 6.3).
 */
static void run_conflicting_framing(bool async)
{
	session_open(async);

	failed_exchange("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
			"Content-Length: 2\r\n\r\n2\r\nok\r\n0\r\n\r\n", -EBADMSG);
}

static void run_protocol_switch(bool async)
{
	session_open(async);

	failed_exchange("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
			"Connection: Upgrade\r\n\r\n", -EPROTO);
}

static void run_header_too_large(bool async)
{
	static char response[CONFIG_HTTP_CLIENT_RX_BUFFER_SIZE + 128];
	size_t len;

	session_open(async);

	len = snprintk(response, sizeof(response), "HTTP/1.1 200 OK\r\nX-Large: ");
	memset(response + len, 'x', CONFIG_HTTP_CLIENT_RX_BUFFER_SIZE);
	len += CONFIG_HTTP_CLIENT_RX_BUFFER_SIZE;
	snprintk(response + len, sizeof(response) - len, "\r\n\r\n");

	failed_exchange(response, -ENOBUFS);
}

static void run_truncated_body(bool async)
{
	session_open(async);

	start_method(HTTP_GET, "/short");
	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort");
	k_msleep(20);
	peer_close();
	finish_request(-ENOTCONN);

	assert_aborted(-ENOTCONN);
	zassert_equal(rsp.body_len, 5, "body length %zu", rsp.body_len);
	assert_session_closed();
}

static void run_truncated_headers(bool async)
{
	session_open(async);

	start_method(HTTP_GET, "/short");
	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nContent-Le");
	k_msleep(20);
	peer_close();
	finish_request(-ENOTCONN);

	assert_aborted(-ENOTCONN);
	assert_session_closed();
}

static void run_no_response(bool async)
{
	session_open(async);

	start_method(HTTP_GET, "/gone");
	expect_head();
	peer_close();
	finish_request(-ENOTCONN);

	assert_aborted(-ENOTCONN);
	assert_session_closed();
}

static void run_timeout(bool async)
{
	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_GET;
	req.url = "/never";
	start_request(SHORT_TIMEOUT_MS);

	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\npart");
	finish_request(-ETIMEDOUT);

	assert_aborted(-ETIMEDOUT);
	zassert_equal(rsp.status, 200, "status %u", rsp.status);
	expect_close();
	assert_session_closed();
}

static void run_abort_from_body(bool async)
{
	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_GET;
	req.url = "/unwanted";
	start_request(TEST_REQUEST_TIMEOUT_MS);
	rsp.body_cb_ret = -ECANCELED;

	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\npart");
	finish_request(-ECANCELED);

	assert_aborted(-ECANCELED);
	expect_close();
	assert_session_closed();
}

static void run_abort_from_headers(bool async)
{
	session_open(async);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_GET;
	req.url = "/unwanted";
	start_request(TEST_REQUEST_TIMEOUT_MS);
	rsp.header_cb_ret = -EACCES;

	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nServer: peer\r\nContent-Length: 10\r\n\r\n0123456789");
	finish_request(-EACCES);

	assert_aborted(-EACCES);
	expect_close();
	assert_session_closed();
}

/* What follows a complete response belongs to no request. */
static void run_trailing_data(bool async)
{
	session_open(async);

	get_exchange("/extra", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokHTTP/1.1 200 OK\r\n");
	assert_complete(200, "ok");

	/* A synchronous session may only find the data with its next request. */
	assert_session_closed();
	expect_close();
}

/* A transfer coding the client cannot decode fails the response, unless
 * there is no content to decode.
 */
static void run_transfer_coding(bool async)
{
	session_open(async);
	failed_exchange("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"
			"2\r\nok\r\n0\r\n\r\n", -ENOTSUP);
	peer_close();

	session_open(async);
	failed_exchange("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n"
			"Transfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n", -ENOTSUP);
	peer_close();

	session_open(async);
	failed_exchange("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\nok", -ENOTSUP);
	peer_close();

	/* The parser decodes the chunked coding once only. */
	session_open(async);
	failed_exchange("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
			"Transfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n", -ENOTSUP);
	peer_close();

	/* The parser does not take a tab after the coding for whitespace. */
	session_open(async);
	failed_exchange("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\t\r\n\r\n"
			"2\r\nok\r\n0\r\n\r\n", -ENOTSUP);
	peer_close();

	session_open(async);

	start_method(HTTP_HEAD, "/file");
	expect_head();
	peer_send("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n");
	finish_request(0);
	assert_complete(200, "");

	get_exchange("/next", "HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\n"
			      "2\r\nok\r\n0\r\n\r\n");
	assert_complete(200, "ok");
}

/* An HTTP/1.0 response with a transfer coding ends the connection, whatever
 * it says about keeping it (RFC 9112, Section 6.1).
 */
static void run_http10_transfer_coding(bool async)
{
	session_open(async);

	get_exchange("/old", "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\n"
			     "Transfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n");
	assert_complete(200, "ok");

	expect_close();
	assert_session_closed();
}

#define PEER_TEST(name)                                                                            \
	ZTEST(http1_client_peer, test_peer_##name##_sync)                                          \
	{                                                                                          \
		run_##name(false);                                                                 \
	}                                                                                          \
	ZTEST(http1_client_peer, test_peer_##name##_async)                                         \
	{                                                                                          \
		run_##name(true);                                                                  \
	}

PEER_TEST(get_content_length)
PEER_TEST(keep_alive)
PEER_TEST(get_chunked)
PEER_TEST(sliced)
PEER_TEST(close_delimited)
PEER_TEST(upgrade_offered)
PEER_TEST(upgrade)
PEER_TEST(upgrade_data_later)
PEER_TEST(upgrade_declined)
PEER_TEST(upgrade_dropped)
PEER_TEST(head)
PEER_TEST(no_content)
PEER_TEST(interim)
PEER_TEST(response_close)
PEER_TEST(http10)
PEER_TEST(http10_keep_alive)
PEER_TEST(request_close)
PEER_TEST(request_headers)
PEER_TEST(post_payload)
PEER_TEST(post_chunked)
PEER_TEST(post_chunked_large)
PEER_TEST(post_payload_cb_length)
PEER_TEST(post_empty)
PEER_TEST(folded_header)
PEER_TEST(chunked_trailers)
PEER_TEST(no_session_host)
PEER_TEST(skip_response_headers)
PEER_TEST(many_headers)
PEER_TEST(malformed_status_line)
PEER_TEST(malformed_chunk)
PEER_TEST(conflicting_framing)
PEER_TEST(protocol_switch)
PEER_TEST(header_too_large)
PEER_TEST(truncated_body)
PEER_TEST(truncated_headers)
PEER_TEST(no_response)
PEER_TEST(timeout)
PEER_TEST(abort_from_body)
PEER_TEST(abort_from_headers)
PEER_TEST(trailing_data)
PEER_TEST(transfer_coding)
PEER_TEST(http10_transfer_coding)

/* Asynchronous sessions only: the receive context acts without a request. */

ZTEST(http1_client_peer, test_peer_unsolicited_data)
{
	session_open(true);

	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");

	expect_close();
	assert_session_closed();
}

ZTEST(http1_client_peer, test_peer_idle_close)
{
	session_open(true);

	get_exchange("/first", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\none");
	assert_complete(200, "one");

	peer_close();
	zassert_true(WAIT_FOR(client.session.state != HTTP_CLIENT_SESSION_OPEN, USEC_PER_SEC,
			      k_msleep(10)),
		     "close not noticed");

	assert_session_closed();
}

/* A synchronous session reads nothing between two requests, and finds what
 * the server did meanwhile when the next one is about to be sent.
 */
ZTEST(http1_client_peer, test_peer_unsolicited_data_sync)
{
	session_open(false);

	get_exchange("/first", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\none");
	assert_complete(200, "one");

	peer_send("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
	k_msleep(50);

	assert_session_closed();
	expect_close();
}

ZTEST(http1_client_peer, test_peer_idle_close_sync)
{
	session_open(false);

	get_exchange("/first", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\none");
	assert_complete(200, "one");

	peer_close();
	k_msleep(50);

	assert_session_closed();
}

/* Requests are not pipelined: a second one waits for the first to finish. */
ZTEST(http1_client_peer, test_peer_second_request_refused)
{
	static struct test_response rsp2;
	struct http_client_request req2 = {
		.method = HTTP_GET,
		.url = "/second",
		.response_cb = test_response_cb,
	};
	int ret;

	session_open(true);

	start_method(HTTP_GET, "/first");
	expect_head();

	test_response_init(&rsp2, NULL, 0);
	ret = http_client_send_request(&client, &req2, TEST_REQUEST_TIMEOUT_MS, &rsp2);
	zassert_equal(ret, -EBUSY, "second request returned %d", ret);
	zassert_true(rsp2.aborted, "refused request not reported");
	expect_silence(50);

	peer_send("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\none");
	finish_request(0);
	assert_complete(200, "one");

	/* The connection is still good. */
	get_exchange("/next", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
	assert_complete(200, "ok");
}

/* A response that is complete before the request leaves the connection out of
 * step: the rest of the request is not sent and the connection is closed.
 */
ZTEST(http1_client_peer, test_peer_early_response)
{
	int ret;

	session_open(true);

	memset(&req, 0, sizeof(req));
	req.method = HTTP_POST;
	req.url = "/too-large";
	req.payload_cb = chunked_payload_cb;
	req.response_cb = test_response_cb;
	payload_gated = true;
	test_response_init(&rsp, body_buf, sizeof(body_buf));
	start_request_thread(TEST_REQUEST_TIMEOUT_MS);

	expect_head();
	expect_text("6\r\nfirst \r\n");
	peer_send("HTTP/1.1 413 Content Too Large\r\nContent-Length: 0\r\n\r\n");

	ret = test_response_wait(&rsp, K_SECONDS(5));
	zassert_ok(ret, "transaction did not complete");
	assert_complete(413, "");

	k_sem_give(&payload_gate);
	ret = join_request_thread();
	zassert_ok(ret, "request returned %d", ret);

	expect_close();
	assert_session_closed();
}

static void *peer_setup(void)
{
	for (size_t i = 0; i < sizeof(upload); i++) {
		upload[i] = (uint8_t)(i * 5 + 2);
	}

	listen_fd = peer_listen();
	zassert_true(listen_fd >= 0, "listen failed (%d)", listen_fd);

	return NULL;
}

static void peer_teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	if (listen_fd >= 0) {
		zsock_close(listen_fd);
		listen_fd = -1;
	}
}

static void peer_before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_response_init(&rsp, body_buf, sizeof(body_buf));
	k_sem_init(&payload_gate, 0, 1);
	payload_gated = false;
	payload_calls = 0;
	conn = -1;
}

static void peer_after(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_give(&payload_gate);
	(void)http_client_disconnect(&client);

	if (req_thread_running) {
		/* The disconnect above unblocks it. */
		if (k_thread_join(&req_thread, K_SECONDS(2)) != 0) {
			k_thread_abort(&req_thread);
		}

		req_thread_running = false;
	}

	peer_close();

	if (switched_sock >= 0) {
		zsock_close(switched_sock);
		switched_sock = -1;
	}

	/* Let the stack release the connection before the next case. */
	k_msleep(10);
}

ZTEST_SUITE(http1_client_peer, NULL, peer_setup, peer_before, peer_after, peer_teardown);
