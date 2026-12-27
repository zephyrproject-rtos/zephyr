/*
 * Copyright (c) 2023, Emna Rekik
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "server_internal.h"
#include <zephyr/logging/log.h>
#include <zephyr/net/http/service.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

LOG_MODULE_REGISTER(net_test, CONFIG_NET_SOCKETS_LOG_LEVEL);

/** @brief Stack size for the server thread */
#define STACK_SIZE 8192

#define MY_IPV4_ADDR "127.0.0.1"

/** @brief arbitrary timeout value in ms */
#define TIMEOUT 1000

#define BUFFER_SIZE 256
#define SERVER_PORT 8000
#define PLAIN_SERVER_PORT 8001

enum tls_tag {
	/** The Certificate Authority public key */
	CA_CERTIFICATE_TAG,
	/** Used for both the public and private server keys */
	SERVER_CERTIFICATE_TAG,
	/** Used for both the public and private client keys */
	CLIENT_CERTIFICATE_TAG,
};

static const sec_tag_t server_tag_list_verify[] = {
	CA_CERTIFICATE_TAG,
	SERVER_CERTIFICATE_TAG,
};

static uint16_t test_http_service_port = SERVER_PORT;
HTTPS_SERVICE_DEFINE(test_http_service, MY_IPV4_ADDR, &test_http_service_port, 2, 10, NULL, NULL,
		     NULL, server_tag_list_verify, sizeof(server_tag_list_verify));

/* A service without TLS, for the send timeout of a TCP socket */
static uint16_t test_plain_service_port = PLAIN_SERVER_PORT;
HTTP_SERVICE_DEFINE(test_plain_service, MY_IPV4_ADDR, &test_plain_service_port, 1, 10, NULL, NULL,
		    NULL);

static const unsigned char ca[] = {
#include "ca.inc"
};

/**
 * @brief The Server Certificate
 *
 * This is the public key of the server.
 */
static const unsigned char server[] = {
#include "server.inc"
};

/**
 * @brief The Server Private Key
 *
 * This is the private key of the server.
 */
static const unsigned char server_privkey[] = {
#include "server_privkey.inc"
};

/**
 * @brief The Client Certificate
 *
 * This is the public key of the client.
 */
static const unsigned char client[] = {
#include "client.inc"
};

/**
 * @brief The Client Private Key
 *
 * This is the private key of the client.
 */
static const unsigned char client_privkey[] = {
#include "client_privkey.inc"
};

static const unsigned char index_html_gz[] = {
#include "index.html.gz.inc"
};

static const unsigned char compressed_inc_file[] = {
	0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 0xff, 0x35, 0x8e, 0xc1, 0x0a, 0xc2, 0x30,
	0x0c, 0x86, 0xef, 0x7d, 0x8a, 0xec, 0x05, 0x2c,
	0xbb, 0x87, 0x5c, 0x54, 0xf0, 0xe0, 0x50, 0x58,
	0x41, 0x3c, 0x4e, 0x17, 0x69, 0x21, 0xa5, 0x65,
	0x2d, 0x42, 0xdf, 0xde, 0xba, 0x6e, 0x21, 0x10,
	0xf8, 0xf9, 0xbe, 0x9f, 0x60, 0x77, 0xba, 0x1d,
	0xcd, 0xf3, 0x7e, 0x06, 0x9b, 0xbd, 0x90, 0xc2,
	0xfd, 0xf0, 0x34, 0x93, 0x82, 0x3a, 0x98, 0x5d,
	0x16, 0xa6, 0xa1, 0xc0, 0xe8, 0x7c, 0x14, 0x86,
	0x91, 0x97, 0x2f, 0x2f, 0xa8, 0x5b, 0xae, 0x50,
	0x37, 0x16, 0x5f, 0x61, 0x2e, 0x9b, 0x62, 0x7b,
	0x7a, 0xb0, 0xbc, 0x83, 0x67, 0xc8, 0x01, 0x7c,
	0x81, 0xd4, 0xd4, 0xb4, 0xaa, 0x5d, 0x55, 0xfa,
	0x8d, 0x8c, 0x64, 0xac, 0x4b, 0x50, 0x77, 0xda,
	0xa1, 0x8b, 0x19, 0xae, 0xf0, 0x71, 0xc2, 0x07,
	0xd4, 0xf1, 0xdf, 0xdf, 0x8a, 0xab, 0xb4, 0xbe,
	0xf6, 0x03, 0xea, 0x2d, 0x11, 0x5c, 0xb2, 0x00,
	0x00, 0x00,
};

struct http_resource_detail_static index_html_gz_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.static_data = index_html_gz,
	.static_data_len = sizeof(index_html_gz),
};

HTTP_RESOURCE_DEFINE(index_html_gz_resource, test_http_service, "/",
		     &index_html_gz_resource_detail);

/* Larger than the receive window of the client and the send window of the
 * server together, so that the server send cannot end while the client does
 * not read.
 */
static const uint8_t large_body[16384];

struct http_resource_detail_static large_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.static_data = large_body,
	.static_data_len = sizeof(large_body),
};

HTTP_RESOURCE_DEFINE(large_resource, test_http_service, "/large", &large_resource_detail);
HTTP_RESOURCE_DEFINE(large_plain_resource, test_plain_service, "/large", &large_resource_detail);

/* Open a TLS connection to the server and complete the handshake */
static int tls_client_connect(void)
{
	static const sec_tag_t sec_tag_list_verify_none[] = {
		CA_CERTIFICATE_TAG,
	};
	struct net_sockaddr_in sa = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
	};
	int fd;
	int ret;

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
	zassert_not_equal(fd, -1, "failed to create client socket (%d)", errno);

	ret = zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, sec_tag_list_verify_none,
			       sizeof(sec_tag_list_verify_none));
	zassert_not_equal(ret, -1, "failed to set TLS_SEC_TAG_LIST (%d)", errno);

	ret = zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME, "zephyr.local",
			       sizeof("zephyr.local"));
	zassert_not_equal(ret, -1, "failed to set TLS_HOSTNAME (%d)", errno);

	ret = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &sa.sin_addr.s_addr);
	zassert_equal(ret, 1, "inet_pton() failed to convert %s", MY_IPV4_ADDR);

	ret = zsock_connect(fd, (struct net_sockaddr *)&sa, sizeof(sa));
	zassert_not_equal(ret, -1, "failed to connect (%d)", errno);

	return fd;
}

static void https_get_index(void)
{
	int ret, recv_len;
	int client_fd;
	int proto = NET_IPPROTO_TCP;
	size_t len;
	char *ptr;
	const char *data;
	struct net_sockaddr_in sa;
	static unsigned char buf[512];
	char http1_request[] =
		"GET / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"\r\n";

	/* set the common protocol for both client and server */
	if (IS_ENABLED(CONFIG_NET_SOCKETS_SOCKOPT_TLS)) {
		proto = NET_IPPROTO_TLS_1_2;
	}

	ret = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, proto);
	zassert_not_equal(ret, -1, "failed to create client socket (%d)", errno);
	client_fd = ret;

	if (IS_ENABLED(CONFIG_TLS_CREDENTIALS) &&
	    IS_ENABLED(CONFIG_NET_SOCKETS_SOCKOPT_TLS)) {
		static const sec_tag_t sec_tag_list_verify_none[] = {
			CA_CERTIFICATE_TAG,
		};
		const sec_tag_t *sec_tag_list;
		size_t sec_tag_list_size;

		sec_tag_list_size = sizeof(sec_tag_list_verify_none);
		sec_tag_list = sec_tag_list_verify_none;

		ret = zsock_setsockopt(client_fd, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
				       sec_tag_list, sec_tag_list_size);
		zassert_not_equal(ret, -1, "failed to set TLS_SEC_TAG_LIST (%d)", errno);

		ret = zsock_setsockopt(client_fd, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME, "zephyr.local",
				       sizeof("zephyr.local"));
		zassert_not_equal(ret, -1, "failed to set TLS_HOSTNAME (%d)", errno);
	}

	sa.sin_family = NET_AF_INET;
	sa.sin_port = net_htons(SERVER_PORT);

	ret = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &sa.sin_addr.s_addr);
	zassert_not_equal(-1, ret, "inet_pton() failed (%d)", errno);
	zassert_not_equal(ret, 0, "%s is not a valid IPv4 address", MY_IPV4_ADDR);
	zassert_equal(ret, 1, "inet_pton() failed to convert %s", MY_IPV4_ADDR);

	memset(buf, '\0', sizeof(buf));
	ptr = (char *)zsock_inet_ntop(NET_AF_INET, &sa.sin_addr, buf, sizeof(buf));
	zassert_not_equal(ptr, NULL, "inet_ntop() failed (%d)", errno);

	ret = zsock_connect(client_fd, (struct net_sockaddr *)&sa, sizeof(sa));
	zassert_not_equal(ret, -1, "failed to connect (%d)", errno);

	ret = zsock_send(client_fd, http1_request, sizeof(http1_request) - 1, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);
	zassert_equal(ret, sizeof(http1_request) - 1, "expected: %zu actual: %d",
		      sizeof(http1_request) - 1, ret);

	memset(buf, 0, sizeof(buf));
	recv_len = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_not_equal(recv_len, -1, "recv() failed (%d)", errno);

	len = sizeof(index_html_gz);

	while (recv_len < len) {
		ret = zsock_recv(client_fd, buf + recv_len, sizeof(buf) - recv_len, 0);
		zassert_not_equal(ret, -1, "recv() failed (%d)", errno);

		recv_len += ret;
	}

	data = strstr(buf, "\r\n\r\n");
	zassert_not_null(data, "Header not found");

	data += 4;

	zassert_equal(len, sizeof(compressed_inc_file), "Invalid compressed file size");

	ret = memcmp(data, compressed_inc_file, len);
	zassert_equal(ret, 0,
		      "inc_file and compressed_inc_file contents are not identical (%d)", ret);

	ret = zsock_close(client_fd);
	zassert_not_equal(ret, -1, "close() failed on the client fd (%d)", errno);
}

ZTEST(framework_tests_tls, test_tls)
{
	zassert_ok(http_server_start(), "Failed to start the server");

	https_get_index();

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

ZTEST(framework_tests_tls, test_tls_silent_client)
{
	struct net_sockaddr_in sa = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
	};
	int64_t start;
	int silent_fd;
	int ret;

	zassert_ok(http_server_start(), "Failed to start the server");

	ret = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &sa.sin_addr.s_addr);
	zassert_equal(ret, 1, "inet_pton() failed to convert %s", MY_IPV4_ADDR);

	/* A client that opens a TCP connection and never sends a ClientHello. */
	silent_fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_not_equal(silent_fd, -1, "failed to create silent socket (%d)", errno);

	ret = zsock_connect(silent_fd, (struct net_sockaddr *)&sa, sizeof(sa));
	zassert_not_equal(ret, -1, "failed to connect (%d)", errno);

	/* Let the server accept it before the next client connects. */
	k_msleep(100);

	start = k_uptime_get();
	https_get_index();
	zassert_true(k_uptime_get() - start < CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT / 2,
		     "The silent client held up the server");

	ret = zsock_close(silent_fd);
	zassert_not_equal(ret, -1, "close() failed on the silent fd (%d)", errno);

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

struct connection_count {
	uint16_t port;
	int count;
};

static void count_server_connection(struct net_context *ctx, void *user_data)
{
	struct connection_count *connections = user_data;

	if ((net_context_get_type(ctx) == NET_SOCK_STREAM) &&
	    (net_context_get_state(ctx) != NET_CONTEXT_LISTENING) &&
	    (net_sin(&ctx->local)->sin_port == net_htons(connections->port))) {
		connections->count++;
	}
}

/* Server side TCP connections on a port, the listener excluded */
static int server_connections(uint16_t port)
{
	struct connection_count connections = {
		.port = port,
	};

	net_context_foreach(count_server_connection, &connections);

	return connections.count;
}

/* Wait until no server side TCP connection is left on port. The TCP work
 * queue releases the server context after the reset went out, so the count
 * can need some time.
 */
static int wait_for_no_connections(uint16_t port)
{
	k_timepoint_t end = sys_timepoint_calc(K_SECONDS(1));
	int count = server_connections(port);

	while ((count != 0) && !sys_timepoint_expired(end)) {
		k_msleep(10);
		count = server_connections(port);
	}

	return count;
}

/* Wait until the connection of fd is reset, for at most timeout */
static int wait_for_reset(int fd, k_timeout_t timeout)
{
	k_timepoint_t end = sys_timepoint_calc(timeout);
	net_socklen_t optlen;
	int sock_err = 0;
	int ret;

	while ((sock_err != ECONNRESET) && !sys_timepoint_expired(end)) {
		k_msleep(100);
		optlen = sizeof(sock_err);
		ret = zsock_getsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &sock_err, &optlen);
		zassert_ok(ret, "getsockopt(SO_ERROR) failed (%d)", errno);
	}

	return sock_err;
}

/* A client asks for a response larger than its receive window and then does
 * not read. The server send to it must time out, so that the server resets
 * the connection and accepts the next client.
 */
ZTEST(framework_tests_tls, test_tls_client_not_reading)
{
	static const char request_large[] = "GET /large HTTP/1.1\r\n"
					    "Host: 127.0.0.1:8080\r\n"
					    "\r\n";
	static const char request_root[] = "GET / HTTP/1.1\r\n"
					   "Host: 127.0.0.1:8080\r\n"
					   "\r\n";
	static const char response_start[] = "HTTP/1.1 200";
	struct zsock_timeval tv = {
		.tv_sec = 2,
	};
	char buf[sizeof(response_start) - 1];
	int sock_err;
	int stalled_fd;
	int second_fd;
	int ret;

	zassert_ok(http_server_start(), "Failed to start the server");

	stalled_fd = tls_client_connect();
	ret = zsock_send(stalled_fd, request_large, sizeof(request_large) - 1, 0);
	zassert_equal(ret, sizeof(request_large) - 1, "send() failed (%d)", errno);

	/* stalled_fd does not read: its receive window fills, and the server
	 * waits in its send until the send timeout. Then the server resets the
	 * connection; a graceful close would keep it while data is queued, and
	 * send no reset.
	 */
	sock_err = wait_for_reset(stalled_fd,
				  K_SECONDS(CONFIG_HTTP_SERVER_CLIENT_INACTIVITY_TIMEOUT + 3));
	zassert_equal(sock_err, ECONNRESET, "the stalled connection was not reset (%d)", sock_err);
	zassert_equal(wait_for_no_connections(SERVER_PORT), 0,
		      "the stalled connection is still open");

	second_fd = tls_client_connect();
	ret = zsock_setsockopt(second_fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv, sizeof(tv));
	zassert_ok(ret, "failed to set the timeout (%d)", errno);

	ret = zsock_send(second_fd, request_root, sizeof(request_root) - 1, 0);
	zassert_equal(ret, sizeof(request_root) - 1, "send() failed (%d)", errno);

	ret = zsock_recv(second_fd, buf, sizeof(buf), ZSOCK_MSG_WAITALL);
	zassert_equal(ret, sizeof(buf), "no answer to the second client (%d, errno %d)", ret,
		      errno);
	zassert_mem_equal(buf, response_start, sizeof(buf), "unexpected response");

	ret = zsock_close(second_fd);
	zassert_not_equal(ret, -1, "close() failed on the second fd (%d)", errno);

	ret = zsock_close(stalled_fd);
	zassert_not_equal(ret, -1, "close() failed on the stalled fd (%d)", errno);

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

/* The same as test_tls_client_not_reading, on a TCP socket without TLS. The
 * test configuration has no CONFIG_NET_CONTEXT_SNDTIMEO, so the send does not
 * use SO_SNDTIMEO: it fails with ENOBUFS after CONFIG_NET_SOCKET_MAX_SEND_WAIT,
 * which the server also takes as a send timeout.
 */
ZTEST(framework_tests_tls, test_tcp_client_not_reading)
{
	static const char request_large[] = "GET /large HTTP/1.1\r\n"
					    "Host: 127.0.0.1:8081\r\n"
					    "\r\n";
	struct net_sockaddr_in sa = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(PLAIN_SERVER_PORT),
	};
	int send_wait_ms = MAX(CONFIG_HTTP_SERVER_CLIENT_INACTIVITY_TIMEOUT * MSEC_PER_SEC,
			       CONFIG_NET_SOCKET_MAX_SEND_WAIT);
	int sock_err;
	int fd;
	int ret;

	zassert_ok(http_server_start(), "Failed to start the server");

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_not_equal(fd, -1, "failed to create client socket (%d)", errno);

	ret = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &sa.sin_addr.s_addr);
	zassert_equal(ret, 1, "inet_pton() failed to convert %s", MY_IPV4_ADDR);

	ret = zsock_connect(fd, (struct net_sockaddr *)&sa, sizeof(sa));
	zassert_not_equal(ret, -1, "failed to connect (%d)", errno);

	ret = zsock_send(fd, request_large, sizeof(request_large) - 1, 0);
	zassert_equal(ret, sizeof(request_large) - 1, "send() failed (%d)", errno);

	/* fd does not read, so the server send must time out and reset */
	sock_err = wait_for_reset(fd, K_MSEC(send_wait_ms + 3 * MSEC_PER_SEC));
	zassert_equal(sock_err, ECONNRESET, "the stalled connection was not reset (%d)", sock_err);
	zassert_equal(wait_for_no_connections(PLAIN_SERVER_PORT), 0,
		      "the stalled connection is still open");

	ret = zsock_close(fd);
	zassert_not_equal(ret, -1, "close() failed (%d)", errno);

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

/* Much larger than the TCP windows, so that a client that reads slowly needs a
 * long time to take it.
 */
static const uint8_t huge_body[65536];

struct http_resource_detail_static huge_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.static_data = huge_body,
	.static_data_len = sizeof(huge_body),
};

HTTP_RESOURCE_DEFINE(huge_resource, test_http_service, "/huge", &huge_resource_detail);
HTTP_RESOURCE_DEFINE(huge_plain_resource, test_plain_service, "/huge", &huge_resource_detail);

/* Give the whole huge body in one chunk. The server sends a dynamic response
 * with http_server_sendall_iov().
 */
static int huge_dynamic_cb(struct http_client_ctx *client, enum http_transaction_status status,
			   const struct http_request_ctx *request_ctx,
			   struct http_response_ctx *response_ctx, void *user_data)
{
	if (status == HTTP_SERVER_REQUEST_DATA_FINAL) {
		response_ctx->body = huge_body;
		response_ctx->body_len = sizeof(huge_body);
		response_ctx->final_chunk = true;
	}

	return 0;
}

struct http_resource_detail_dynamic huge_dynamic_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.cb = huge_dynamic_cb,
};

HTTP_RESOURCE_DEFINE(huge_dynamic_resource, test_http_service, "/huge_dynamic",
		     &huge_dynamic_resource_detail);

/* A dynamic resource records the client that uses it, so each service gets a
 * resource detail of its own.
 */
struct http_resource_detail_dynamic huge_dynamic_plain_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.cb = huge_dynamic_cb,
};

HTTP_RESOURCE_DEFINE(huge_dynamic_plain_resource, test_plain_service, "/huge_dynamic",
		     &huge_dynamic_plain_resource_detail);

/* The slow client takes SLOW_READ_SIZE bytes every SLOW_READ_INTERVAL_MS. Each
 * read lets a send of the server go on well before the send timeout, but the
 * huge body takes more than a minute.
 */
#define SLOW_READ_SIZE        1024
#define SLOW_READ_INTERVAL_MS 1000

/* The longest time that one send of the server can wait */
#define INACTIVITY_TIMEOUT_MS (CONFIG_HTTP_SERVER_CLIENT_INACTIVITY_TIMEOUT * MSEC_PER_SEC)
#define SEND_WAIT_MAX_MS      MAX(INACTIVITY_TIMEOUT_MS, CONFIG_NET_SOCKET_MAX_SEND_WAIT)

/* The server must drop the slow client in this time */
#define SLOW_CLIENT_DROP_MS                                                                        \
	(CONFIG_HTTP_SERVER_RESPONSE_SEND_TIMEOUT * MSEC_PER_SEC + SEND_WAIT_MAX_MS +              \
	 2 * SLOW_READ_INTERVAL_MS)

/* Open a TCP connection to the service without TLS */
static int plain_client_connect(void)
{
	struct net_sockaddr_in sa = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(PLAIN_SERVER_PORT),
	};
	int fd;
	int ret;

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_not_equal(fd, -1, "failed to create client socket (%d)", errno);

	ret = zsock_inet_pton(NET_AF_INET, MY_IPV4_ADDR, &sa.sin_addr.s_addr);
	zassert_equal(ret, 1, "inet_pton() failed to convert %s", MY_IPV4_ADDR);

	ret = zsock_connect(fd, (struct net_sockaddr *)&sa, sizeof(sa));
	zassert_not_equal(ret, -1, "failed to connect (%d)", errno);

	return fd;
}

/* Client sockets of the tests of a client that reads slowly. A failed
 * assertion can leave them open, so after() closes them.
 */
static int slow_client_fd = -1;
static int other_client_fd = -1;

/* Close the socket in *fd if it is open */
static void close_client_fd(int *fd)
{
	if (*fd >= 0) {
		(void)zsock_close(*fd);
		*fd = -1;
	}
}

/* The start of the answer to the other client */
static const char other_answer[] = "HTTP/1.1 404";

struct slow_read_result {
	/* Error of the slow client socket, ECONNRESET after a reset */
	int slow_err;
	/* The other client got the start of the expected answer */
	bool other_answered;
};

/* Read slowly from slow_fd until its connection fails, and wait for the answer
 * on other_fd, for at most timeout.
 */
static void read_slowly(int slow_fd, int other_fd, k_timeout_t timeout,
			struct slow_read_result *result)
{
	static uint8_t buf[SLOW_READ_SIZE];
	char answer[sizeof(other_answer) - 1];
	k_timepoint_t end = sys_timepoint_calc(timeout);
	size_t answer_len = 0;
	net_socklen_t optlen;
	int ret;

	memset(result, 0, sizeof(*result));

	while (!sys_timepoint_expired(end)) {
		k_msleep(SLOW_READ_INTERVAL_MS);

		/* The start of the answer can come in more than one part */
		if (answer_len < sizeof(answer)) {
			ret = zsock_recv(other_fd, &answer[answer_len], sizeof(answer) - answer_len,
					 ZSOCK_MSG_DONTWAIT);
			if (ret > 0) {
				answer_len += ret;
			}

			result->other_answered =
				(answer_len == sizeof(answer)) &&
				(memcmp(answer, other_answer, sizeof(answer)) == 0);
		}

		if (result->slow_err == 0) {
			optlen = sizeof(result->slow_err);
			ret = zsock_getsockopt(slow_fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR,
					       &result->slow_err, &optlen);
			zassert_ok(ret, "getsockopt(SO_ERROR) failed (%d)", errno);
		}

		if (result->slow_err == 0) {
			ret = zsock_recv(slow_fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
			if ((ret < 0) && (errno != EAGAIN)) {
				result->slow_err = errno;
			}
		}

		if ((result->slow_err != 0) && result->other_answered) {
			break;
		}
	}
}

/* A client asks for a large response and then takes a little data before each
 * send timeout. The server must drop it after
 * CONFIG_HTTP_SERVER_RESPONSE_SEND_TIMEOUT, and answer another client.
 * Without the limit, the slow client keeps the server for the whole response.
 */
static void check_client_reading_slowly(uint16_t port, const char *path)
{
	static const char request_missing[] = "GET /missing HTTP/1.1\r\n"
					      "Host: 127.0.0.1:8001\r\n"
					      "\r\n";
	struct slow_read_result result;
	char request[64];
	int ret;

	ret = snprintk(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n",
		       path);
	zassert_true((ret > 0) && (ret < sizeof(request)), "request too long");

	ret = zsock_send(slow_client_fd, request, strlen(request), 0);
	zassert_equal(ret, strlen(request), "send() failed (%d)", errno);

	/* The service without TLS answers this client when the server thread is
	 * free again. That service takes one client at a time, so in the tests
	 * without TLS the server accepts this client only after it drops the
	 * slow client.
	 */
	other_client_fd = plain_client_connect();
	ret = zsock_send(other_client_fd, request_missing, sizeof(request_missing) - 1, 0);
	zassert_equal(ret, sizeof(request_missing) - 1, "send() failed (%d)", errno);

	read_slowly(slow_client_fd, other_client_fd, K_MSEC(SLOW_CLIENT_DROP_MS), &result);

	ret = zsock_close(other_client_fd);
	other_client_fd = -1;
	zassert_not_equal(ret, -1, "close() failed on the other fd (%d)", errno);

	ret = zsock_close(slow_client_fd);
	slow_client_fd = -1;
	zassert_not_equal(ret, -1, "close() failed on the slow fd (%d)", errno);

	zassert_equal(result.slow_err, ECONNRESET, "the slow client was not reset (%d)",
		      result.slow_err);
	zassert_true(result.other_answered, "no answer to the other client");
	zassert_equal(wait_for_no_connections(port), 0, "the slow connection is still open");
}

ZTEST(framework_tests_tls, test_tls_client_reading_slowly)
{
	zassert_ok(http_server_start(), "Failed to start the server");

	slow_client_fd = tls_client_connect();
	check_client_reading_slowly(SERVER_PORT, "/huge");

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

/* The same as test_tls_client_reading_slowly, for a dynamic response, which
 * the server sends with sendmsg(). Over TLS one such call writes many records,
 * so this also needs one send timeout for the whole call.
 */
ZTEST(framework_tests_tls, test_tls_client_reading_slowly_dynamic)
{
	zassert_ok(http_server_start(), "Failed to start the server");

	slow_client_fd = tls_client_connect();
	check_client_reading_slowly(SERVER_PORT, "/huge_dynamic");

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

/* The same as test_tls_client_reading_slowly, on a TCP socket without TLS */
ZTEST(framework_tests_tls, test_tcp_client_reading_slowly)
{
	zassert_ok(http_server_start(), "Failed to start the server");

	slow_client_fd = plain_client_connect();
	check_client_reading_slowly(PLAIN_SERVER_PORT, "/huge");

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

/* The same as test_tls_client_reading_slowly_dynamic, on a TCP socket without
 * TLS
 */
ZTEST(framework_tests_tls, test_tcp_client_reading_slowly_dynamic)
{
	zassert_ok(http_server_start(), "Failed to start the server");

	slow_client_fd = plain_client_connect();
	check_client_reading_slowly(PLAIN_SERVER_PORT, "/huge_dynamic");

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

static void *setup(void)
{
	int ret;

	if (IS_ENABLED(CONFIG_TLS_CREDENTIALS)) {
		NET_DBG("Loading credentials");
		ret = tls_credential_add(CA_CERTIFICATE_TAG,
					 TLS_CREDENTIAL_CA_CERTIFICATE,
					 ca, sizeof(ca));
		zassert_equal(ret, 0, "failed to add CA Certificate (%d)", ret);

		ret = tls_credential_add(SERVER_CERTIFICATE_TAG,
					 TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
					 server, sizeof(server));
		zassert_equal(ret, 0, "failed to add Server Certificate (%d)", ret);

		ret = tls_credential_add(SERVER_CERTIFICATE_TAG,
					 TLS_CREDENTIAL_PRIVATE_KEY,
					 server_privkey, sizeof(server_privkey));
		zassert_equal(ret, 0, "failed to add Server Private Key (%d)", ret);

		ret = tls_credential_add(CLIENT_CERTIFICATE_TAG,
					 TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
					 client, sizeof(client));
		zassert_equal(ret, 0, "failed to add Client Certificate (%d)", ret);

		ret = tls_credential_add(CLIENT_CERTIFICATE_TAG,
					 TLS_CREDENTIAL_PRIVATE_KEY,
					 client_privkey, sizeof(client_privkey));
		zassert_equal(ret, 0, "failed to add Client Private Key (%d)", ret);
	}

	return NULL;
}

/* Stop the server also after a failed test, so that the next test can start
 * it again. Also close the client sockets that a failed test left open.
 */
static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	close_client_fd(&slow_client_fd);
	close_client_fd(&other_client_fd);
	(void)http_server_stop();
}

ZTEST_SUITE(framework_tests_tls, NULL, setup, NULL, after, NULL);
