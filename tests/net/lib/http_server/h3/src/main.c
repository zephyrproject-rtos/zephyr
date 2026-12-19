/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "server_internal.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <strings.h>

#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/kernel.h>
#include <zephyr/net/http/server.h>
#include <zephyr/net/http/service.h>
#include <zephyr/net/quic.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/ztest.h>

#include "certificate.h"

/* Error code of the last RESET_STREAM the QUIC stack built */
extern uint64_t quic_test_reset_error_code;

/* ID of the last stream the QUIC stack sent a FIN for */
extern uint64_t quic_test_fin_stream_id;

#define SERVER_IPV4_ADDR "127.0.0.1"
#define SERVER_PORT 18443
#define ALT_SVC_DISABLED_PORT 18444
#define CLIENT_PORT_BASE 19000
#define RECV_TIMEOUT_S 1
#define SHORT_POLL_TIMEOUT_MS 150
#define MAX_RESPONSE_SIZE 256
#define MAX_TRACKED_STREAMS 8

#define H3_FRAME_DATA 0x00
#define H3_FRAME_HEADERS 0x01
#define H3_FRAME_CANCEL_PUSH 0x03
#define H3_FRAME_SETTINGS 0x04
#define H3_FRAME_PUSH_PROMISE 0x05
#define H3_FRAME_GOAWAY 0x07
#define H3_FRAME_MAX_PUSH_ID 0x0d

#define H3_UNI_STREAM_CONTROL 0x00
#define H3_UNI_STREAM_PUSH 0x01
#define H3_UNI_STREAM_QPACK_ENCODER 0x02
#define H3_UNI_STREAM_QPACK_DECODER 0x03

/* HTTP/3 error codes (RFC 9114 ch. 8.1) */
#define H3_CLOSED_CRITICAL_STREAM 0x0104
#define H3_FRAME_UNEXPECTED 0x0105
#define H3_SETTINGS_ERROR 0x0109

/* For a close that tells no HTTP/3 error code */
#define H3_NO_CODE 0

#define QPACK_STATIC_PATH_SLASH 1
#define QPACK_STATIC_METHOD_GET 17
#define QPACK_STATIC_METHOD_POST 20
#define QPACK_STATIC_STATUS_200 25
#define QPACK_STATIC_STATUS_404 27
#define QPACK_STATIC_STATUS_425 70
#define QPACK_STATIC_USER_AGENT 95

#define TEST_STATIC_PAYLOAD "Hello, H3!"
#define TEST_DYNAMIC_POST_PAYLOAD "Test dynamic POST"
#define TEST_H3_0RTT_MAX_EARLY_DATA_SIZE 1024U

static const sec_tag_t server_sec_tags[] = {
	SERVER_CERTIFICATE_TAG,
};

static const sec_tag_t client_sec_tags[] = {
	CA_CERTIFICATE_TAG,
};

static const char *const alpn_list[] = {
	"h3",
	NULL,
};

static uint16_t test_http_service_port = SERVER_PORT;
static uint16_t alt_svc_disabled_service_port = ALT_SVC_DISABLED_PORT;
static uint16_t next_client_port = CLIENT_PORT_BASE;

static const struct http_service_config test_http_service_cfg = {
	.http_ver = HTTP_VERSION_1 | HTTP_VERSION_3,
	.h3 = {
		.alt_svc_policy = HTTP_H3_ALT_SVC_ENABLE,
		.enable_session_tickets = true,
		.max_early_data_size = TEST_H3_0RTT_MAX_EARLY_DATA_SIZE,
	},
};

static const struct http_service_config alt_svc_disabled_service_cfg = {
	.http_ver = HTTP_VERSION_1 | HTTP_VERSION_3,
	.h3 = {
		.alt_svc_policy = HTTP_H3_ALT_SVC_DISABLE,
	},
};

HTTPS_SERVICE_DEFINE(test_http_service, SERVER_IPV4_ADDR,
		     &test_http_service_port, 2, 1, NULL, NULL,
		     &test_http_service_cfg,
		     server_sec_tags, sizeof(server_sec_tags));

static const char static_resource_payload[] = TEST_STATIC_PAYLOAD;

static struct http_resource_detail_static static_resource_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_STATIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.static_data = static_resource_payload,
	.static_data_len = sizeof(static_resource_payload) - 1,
};

HTTPS_SERVICE_DEFINE_EMPTY(alt_svc_disabled_service, SERVER_IPV4_ADDR,
			   &alt_svc_disabled_service_port, 1, 1, NULL,
			   &static_resource_detail.common,
			   &alt_svc_disabled_service_cfg,
			   server_sec_tags, sizeof(server_sec_tags));

HTTP_RESOURCE_DEFINE(static_resource, test_http_service, "/", &static_resource_detail);

static uint8_t dynamic_payload[64];
static size_t dynamic_bytes_received;
static bool dynamic_more_seen;
static bool dynamic_final_seen;
static bool dynamic_complete;
/* Lets a test keep the server thread busy inside the dynamic callback */
static int dynamic_cb_stall_ms;
static volatile bool dynamic_cb_stalling;

static int dynamic_cb(struct http_client_ctx *client,
		      enum http_transaction_status status,
		      const struct http_request_ctx *request_ctx,
		      struct http_response_ctx *response_ctx,
		      void *user_data)
{
	ARG_UNUSED(client);
	ARG_UNUSED(user_data);

	if (status == HTTP_SERVER_TRANSACTION_ABORTED) {
		return 0;
	}

	if (status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		dynamic_complete = true;
		return 0;
	}

	if (dynamic_cb_stall_ms > 0 && status == HTTP_SERVER_REQUEST_DATA_MORE) {
		dynamic_cb_stalling = true;
		k_msleep(dynamic_cb_stall_ms);
		dynamic_cb_stalling = false;
	}

	if (request_ctx->data_len > 0) {
		zassert_true(dynamic_bytes_received + request_ctx->data_len <=
			     sizeof(dynamic_payload),
			     "Dynamic payload buffer too small");

		memcpy(dynamic_payload + dynamic_bytes_received,
		       request_ctx->data, request_ctx->data_len);
		dynamic_bytes_received += request_ctx->data_len;
	}

	if (status == HTTP_SERVER_REQUEST_DATA_MORE) {
		dynamic_more_seen = true;
		return 0;
	}

	dynamic_final_seen = true;

	response_ctx->status = 200;
	response_ctx->final_chunk = true;
	return 0;
}

static struct http_resource_detail_dynamic dynamic_resource_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
		.content_type = "text/plain",
	},
	.cb = dynamic_cb,
	.user_data = NULL,
};

HTTP_RESOURCE_DEFINE(dynamic_resource, test_http_service, "/dynamic",
		     &dynamic_resource_detail);

static const struct http_header response_header_headers[] = {
	{.name = "Test-Header", .value = "test_data"},
};

static int response_header_cb(struct http_client_ctx *client,
			      enum http_transaction_status status,
			      const struct http_request_ctx *request_ctx,
			      struct http_response_ctx *response_ctx, void *user_data)
{
	ARG_UNUSED(client);
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	if (status == HTTP_SERVER_REQUEST_DATA_FINAL) {
		response_ctx->headers = response_header_headers;
		response_ctx->header_count = ARRAY_SIZE(response_header_headers);
		response_ctx->final_chunk = true;
	}

	return 0;
}

static struct http_resource_detail_dynamic response_header_resource_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_type = "text/plain",
	},
	.cb = response_header_cb,
	.user_data = NULL,
};

HTTP_RESOURCE_DEFINE(response_header_resource, test_http_service, "/response_header",
		     &response_header_resource_detail);

static int streaming_dynamic_cb(struct http_client_ctx *client,
				enum http_transaction_status status,
				const struct http_request_ctx *request_ctx,
				struct http_response_ctx *response_ctx,
				void *user_data)
{
	ARG_UNUSED(client);
	ARG_UNUSED(user_data);

	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		return 0;
	}

	response_ctx->status = 200;
	response_ctx->body = request_ctx->data;
	response_ctx->body_len = request_ctx->data_len;
	response_ctx->final_chunk = (status == HTTP_SERVER_REQUEST_DATA_FINAL);

	return 0;
}

static struct http_resource_detail_dynamic streaming_resource_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
		.content_type = "text/plain",
	},
	.cb = streaming_dynamic_cb,
	.user_data = NULL,
};

HTTP_RESOURCE_DEFINE(streaming_resource, test_http_service, "/streaming",
		     &streaming_resource_detail);

static int connection_specific_cb(struct http_client_ctx *client,
				  enum http_transaction_status status,
				  const struct http_request_ctx *request_ctx,
				  struct http_response_ctx *response_ctx, void *user_data)
{
	static const struct http_header headers[] = {
		{.name = "Connection", .value = "1"},
		{.name = "keep-alive", .value = "1"},
		{.name = "proxy-connection", .value = "1"},
		{.name = "transfer-encoding", .value = "1"},
		{.name = "upgrade", .value = "1"},
		{.name = "test-header", .value = "test_data"},
	};

	ARG_UNUSED(client);
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	if (status == HTTP_SERVER_REQUEST_DATA_FINAL) {
		response_ctx->headers = headers;
		response_ctx->header_count = ARRAY_SIZE(headers);
		response_ctx->final_chunk = true;
	}

	return 0;
}

static struct http_resource_detail_dynamic connection_specific_resource_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_type = "text/plain",
	},
	.cb = connection_specific_cb,
	.user_data = NULL,
};

HTTP_RESOURCE_DEFINE(connection_specific_resource, test_http_service, "/connection_specific",
		     &connection_specific_resource_detail);

struct test_headers_clone {
	uint8_t buffer[CONFIG_HTTP_SERVER_CAPTURE_HEADER_BUFFER_SIZE];
	struct http_header headers[CONFIG_HTTP_SERVER_CAPTURE_HEADER_COUNT];
	size_t count;
	enum http_header_status status;
};

static struct test_headers_clone request_headers_clone;
static size_t header_capture_calls;

static int header_capture_cb(struct http_client_ctx *client,
			     enum http_transaction_status status,
			     const struct http_request_ctx *request_ctx,
			     struct http_response_ctx *response_ctx,
			     void *user_data)
{
	struct http_header *hdrs_src;
	struct http_header *hdrs_dst;
	struct test_headers_clone *clone = user_data;
	const char *src_buffer = (const char *)client->header_capture_ctx.buffer;

	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		return 0;
	}

	if (request_ctx->header_count != 0) {
		header_capture_calls++;
		memcpy(clone->buffer, client->header_capture_ctx.buffer,
		       sizeof(clone->buffer));
		clone->count = request_ctx->header_count;
		clone->status = request_ctx->headers_status;

		hdrs_src = request_ctx->headers;
		hdrs_dst = clone->headers;

		for (int i = 0; i < request_ctx->header_count; i++) {
			if (hdrs_src[i].name != NULL) {
				hdrs_dst[i].name =
					(char *)clone->buffer + (hdrs_src[i].name - src_buffer);
			}

			if (hdrs_src[i].value != NULL) {
				hdrs_dst[i].value =
					(char *)clone->buffer + (hdrs_src[i].value - src_buffer);
			}
		}
	}

	if (status == HTTP_SERVER_REQUEST_DATA_FINAL) {
		response_ctx->status = 200;
		response_ctx->final_chunk = true;
	}

	return 0;
}

static struct http_resource_detail_dynamic header_capture_resource_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_POST),
		.content_type = "text/plain",
	},
	.cb = header_capture_cb,
	.user_data = &request_headers_clone,
};

HTTP_RESOURCE_DEFINE(header_capture_resource, test_http_service, "/header_capture",
		     &header_capture_resource_detail);

HTTP_SERVER_REGISTER_HEADER_CAPTURE(h3_capture_user_agent, "User-Agent");
HTTP_SERVER_REGISTER_HEADER_CAPTURE(h3_capture_test_header, "Test-Header");

static int client_conn_fd = -1;
static int tracked_stream_fds[MAX_TRACKED_STREAMS];
static size_t tracked_stream_count;

static void track_stream_fd(int fd)
{
	zassert_true(tracked_stream_count < ARRAY_SIZE(tracked_stream_fds),
		     "Too many tracked stream fds");
	tracked_stream_fds[tracked_stream_count++] = fd;
}

static void untrack_stream_fd(int fd)
{
	for (size_t i = 0; i < tracked_stream_count; i++) {
		if (tracked_stream_fds[i] != fd) {
			continue;
		}

		tracked_stream_fds[i] = tracked_stream_fds[tracked_stream_count - 1];
		tracked_stream_fds[tracked_stream_count - 1] = -1;
		tracked_stream_count--;
		break;
	}
}

static void wait_for_socket_event(int fd, short events, int timeout_ms,
				  const char *what)
{
	struct zsock_pollfd pfd = {
		.fd = fd,
		.events = events,
	};
	int ret;

	ret = zsock_poll(&pfd, 1, timeout_ms);
	zassert_true(ret > 0, "Timed out waiting for %s", what);
	zassert_true((pfd.revents & events) != 0,
		     "Unexpected poll events 0x%x while waiting for %s",
		     pfd.revents, what);
}

static void init_ipv4_addr(struct net_sockaddr_in *addr, const char *ip, uint16_t port)
{
	int ret;

	memset(addr, 0, sizeof(*addr));
	addr->sin_family = NET_AF_INET;
	addr->sin_port = net_htons(port);

	ret = zsock_inet_pton(NET_AF_INET, ip, &addr->sin_addr);
	zassert_equal(ret, 1, "inet_pton failed for %s", ip);
}

static size_t h3_encode_varint(uint8_t *buf, uint64_t value)
{
	if (value <= 0x3fU) {
		buf[0] = (uint8_t)value;
		return 1;
	}

	if (value <= 0x3fffu) {
		buf[0] = (uint8_t)((value >> 8) | 0x40U);
		buf[1] = (uint8_t)(value & 0xffU);
		return 2;
	}

	zassert_unreachable("Unexpected varint value %llu", value);
	return 0;
}

static size_t h3_decode_varint(const uint8_t *buf, size_t len, uint64_t *value)
{
	uint8_t prefix;
	size_t encoded_len;

	zassert_true(len > 0, "Need at least one byte for varint");

	prefix = buf[0] >> 6;
	encoded_len = 1U << prefix;
	zassert_true(encoded_len <= len, "Truncated varint");

	*value = buf[0] & 0x3fU;

	for (size_t i = 1; i < encoded_len; i++) {
		*value = (*value << 8) | buf[i];
	}

	return encoded_len;
}

static size_t qpack_decode_prefixed_int(const uint8_t *buf, size_t len, uint8_t prefix_bits,
					uint64_t *value)
{
	uint8_t prefix_max = (uint8_t)((1U << prefix_bits) - 1U);
	size_t pos = 1;
	uint64_t result;
	uint32_t shift = 0U;

	zassert_true(len > 0, "Missing QPACK integer");

	result = buf[0] & prefix_max;
	if (result < prefix_max) {
		*value = result;
		return 1;
	}

	while (pos < len) {
		uint8_t byte = buf[pos++];

		result += (uint64_t)(byte & 0x7fU) << shift;
		if ((byte & 0x80U) == 0U) {
			*value = result;
			return pos;
		}

		shift += 7U;
	}

	zassert_unreachable("Truncated QPACK integer");
	return 0;
}

static enum http_status h3_decode_response_status(const uint8_t *buf, size_t len)
{
	uint64_t ignored;
	uint64_t status_index;
	size_t pos = 0;

	pos += qpack_decode_prefixed_int(buf + pos, len - pos, 8, &ignored);
	pos += qpack_decode_prefixed_int(buf + pos, len - pos, 7, &ignored);

	zassert_true(pos < len, "Missing response status field");

	if ((buf[pos] & 0xf0U) == 0x50U) {
		/* Literal field line with a static name reference, used for
		 * the status codes that have no static table entry.
		 */
		uint64_t value_len;
		unsigned int status = 0U;

		pos += qpack_decode_prefixed_int(buf + pos, len - pos, 4, &ignored);
		zassert_true(pos < len, "Missing response status value");
		zassert_equal(buf[pos] & 0x80U, 0U, "Unexpected Huffman coded status");
		pos += qpack_decode_prefixed_int(buf + pos, len - pos, 7, &value_len);
		zassert_true(value_len == 3U && pos + value_len <= len,
			     "Unexpected status value length %" PRIu64, value_len);

		for (size_t i = 0; i < value_len; i++) {
			zassert_true(buf[pos + i] >= '0' && buf[pos + i] <= '9',
				     "Unexpected status character 0x%02x", buf[pos + i]);
			status = status * 10U + (buf[pos + i] - '0');
		}

		return (enum http_status)status;
	}

	zassert_true((buf[pos] & 0xc0U) == 0xc0U,
		     "Expected indexed static status field, got 0x%02x", buf[pos]);
	pos += qpack_decode_prefixed_int(buf + pos, len - pos, 6, &status_index);

	switch (status_index) {
	case QPACK_STATIC_STATUS_200:
		return HTTP_200_OK;
	case QPACK_STATIC_STATUS_404:
		return HTTP_404_NOT_FOUND;
	case QPACK_STATIC_STATUS_425:
		return HTTP_425_TOO_EARLY;
	default:
		zassert_unreachable("Unexpected status index %" PRIu64, status_index);
		return HTTP_500_INTERNAL_SERVER_ERROR;
	}
}

/* Walk the field lines of a response field section and report whether one of
 * them carries a literal name equal to name, ignoring case. The server only
 * emits indexed static fields, literals with a static name reference and
 * literals without a name reference, none of them Huffman coded.
 */
static bool h3_field_section_has_name(const uint8_t *buf, size_t len, const char *name)
{
	uint64_t ignored;
	uint64_t name_len;
	uint64_t value_len;
	bool found = false;
	size_t pos = 0;

	pos += qpack_decode_prefixed_int(buf + pos, len - pos, 8, &ignored);
	pos += qpack_decode_prefixed_int(buf + pos, len - pos, 7, &ignored);

	while (pos < len) {
		if ((buf[pos] & 0xc0U) == 0xc0U) {
			pos += qpack_decode_prefixed_int(buf + pos, len - pos, 6, &ignored);
			continue;
		}

		if ((buf[pos] & 0xf0U) == 0x50U) {
			pos += qpack_decode_prefixed_int(buf + pos, len - pos, 4, &ignored);
		} else {
			zassert_equal(buf[pos] & 0xf8U, 0x20U, "Unexpected field line 0x%02x",
				      buf[pos]);
			pos += qpack_decode_prefixed_int(buf + pos, len - pos, 3, &name_len);
			zassert_true(name_len <= len - pos, "Field name exceeds the section");

			if (name_len == strlen(name) &&
			    strncasecmp((const char *)buf + pos, name, name_len) == 0) {
				found = true;
			}

			pos += name_len;
		}

		zassert_true(pos < len, "Missing field value");
		zassert_equal(buf[pos] & 0x80U, 0U, "Unexpected Huffman coded value");
		pos += qpack_decode_prefixed_int(buf + pos, len - pos, 7, &value_len);
		zassert_true(value_len <= len - pos, "Field value exceeds the section");
		pos += value_len;
	}

	return found;
}

static size_t build_headers_frame(uint8_t *buf,
				  enum http_method method,
				  const char *path)
{
	size_t path_len = strlen(path);
	size_t pos = 0;
	uint8_t method_index;

	switch (method) {
	case HTTP_GET:
		method_index = 0xc0U | QPACK_STATIC_METHOD_GET;
		break;
	case HTTP_POST:
		method_index = 0xc0U | QPACK_STATIC_METHOD_POST;
		break;
	default:
		zassert_unreachable("Unsupported method %d", method);
		return 0;
	}

	buf[pos++] = 0x00U;
	buf[pos++] = 0x00U;
	buf[pos++] = method_index;

	if (strcmp(path, "/") == 0) {
		buf[pos++] = 0xc0U | QPACK_STATIC_PATH_SLASH;
	} else {
		zassert_true(path_len <= 0x7fU, "Path too long");
		buf[pos++] = 0x50U | QPACK_STATIC_PATH_SLASH;
		buf[pos++] = (uint8_t)path_len;
		memcpy(buf + pos, path, path_len);
		pos += path_len;
	}

	memmove(buf + 2, buf, pos);
	buf[0] = H3_FRAME_HEADERS;
	buf[1] = (uint8_t)pos;

	return pos + 2;
}

static size_t build_header_capture_headers_frame(uint8_t *buf, size_t buflen,
						 enum http_method method,
						 const char *path,
						 const char *user_agent,
						 const char *test_header,
						 bool never_indexed)
{
	uint8_t frame_header[4];
	size_t path_len = strlen(path);
	size_t user_agent_len = strlen(user_agent);
	size_t test_header_len = strlen(test_header);
	size_t pos = 0;
	size_t frame_header_len = 0;
	uint8_t method_index;
	int ret;

	switch (method) {
	case HTTP_GET:
		method_index = 0xc0U | QPACK_STATIC_METHOD_GET;
		break;
	case HTTP_POST:
		method_index = 0xc0U | QPACK_STATIC_METHOD_POST;
		break;
	default:
		zassert_unreachable("Unsupported method %d", method);
		return 0;
	}

	buf[pos++] = 0x00U;
	buf[pos++] = 0x00U;
	buf[pos++] = method_index;

	if (strcmp(path, "/") == 0) {
		buf[pos++] = 0xc0U | QPACK_STATIC_PATH_SLASH;
	} else {
		zassert_true(path_len <= 0x7fU, "Path too long");
		buf[pos++] = 0x50U | QPACK_STATIC_PATH_SLASH;
		buf[pos++] = (uint8_t)path_len;
		memcpy(buf + pos, path, path_len);
		pos += path_len;
	}

	/* N bit: never insert into a dynamic table (RFC 9204 Sections 4.5.4
	 * and 4.5.6); 01NT for a name reference, 001NH for a literal name.
	 */
	ret = qpack_encode_int(buf + pos, buflen - pos, 4, never_indexed ? 0x70U : 0x50U,
			       QPACK_STATIC_USER_AGENT);
	zassert_true(ret > 0, "Failed to encode user-agent name index");
	pos += ret;
	ret = qpack_encode_int(buf + pos, buflen - pos, 7, 0x00U, user_agent_len);
	zassert_true(ret > 0, "Failed to encode user-agent length");
	pos += ret;
	memcpy(buf + pos, user_agent, user_agent_len);
	pos += user_agent_len;

	ret = qpack_encode_int(buf + pos, buflen - pos, 3, never_indexed ? 0x30U : 0x20U,
			       sizeof("test-header") - 1);
	zassert_true(ret > 0, "Failed to encode header name length");
	pos += ret;
	memcpy(buf + pos, "test-header", sizeof("test-header") - 1);
	pos += sizeof("test-header") - 1;
	ret = qpack_encode_int(buf + pos, buflen - pos, 7, 0x00U, test_header_len);
	zassert_true(ret > 0, "Failed to encode test-header length");
	pos += ret;
	memcpy(buf + pos, test_header, test_header_len);
	pos += test_header_len;

	frame_header_len += h3_encode_varint(frame_header + frame_header_len, H3_FRAME_HEADERS);
	frame_header_len += h3_encode_varint(frame_header + frame_header_len, pos);
	memmove(buf + frame_header_len, buf, pos);
	memcpy(buf, frame_header, frame_header_len);

	return frame_header_len + pos;
}

static size_t build_data_frame(uint8_t *buf, const uint8_t *payload, size_t payload_len)
{
	size_t pos = 0;

	pos += h3_encode_varint(buf + pos, H3_FRAME_DATA);
	pos += h3_encode_varint(buf + pos, payload_len);
	memcpy(buf + pos, payload, payload_len);
	pos += payload_len;

	return pos;
}

static size_t build_control_settings_stream(uint8_t *buf)
{
	size_t pos = 0;

	buf[pos++] = H3_UNI_STREAM_CONTROL;
	pos += h3_encode_varint(buf + pos, H3_FRAME_SETTINGS);
	pos += h3_encode_varint(buf + pos, 0);

	return pos;
}

static void setup_tls_credentials_once(void)
{
	static bool credentials_added;
	int ret;

	if (credentials_added) {
		return;
	}

	ret = tls_credential_add(CA_CERTIFICATE_TAG, TLS_CREDENTIAL_CA_CERTIFICATE,
				 ca_certificate, sizeof(ca_certificate));
	zassert_true(ret == 0 || ret == -EEXIST,
		     "Failed to add CA certificate (%d)", ret);

	ret = tls_credential_add(SERVER_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
				 server_certificate,
				 sizeof(server_certificate));
	zassert_true(ret == 0 || ret == -EEXIST,
		     "Failed to add server certificate (%d)", ret);

	ret = tls_credential_add(SERVER_CERTIFICATE_TAG, TLS_CREDENTIAL_PRIVATE_KEY,
				 server_private_key, sizeof(server_private_key));
	zassert_true(ret == 0 || ret == -EEXIST,
		     "Failed to add server key (%d)", ret);

	credentials_added = true;
}

static void connect_h3_client(const struct quic_session_state *session_state)
{
	struct net_sockaddr_in client_addr;
	struct net_sockaddr_in server_addr;
	int ret;

	init_ipv4_addr(&server_addr, SERVER_IPV4_ADDR, SERVER_PORT);
	init_ipv4_addr(&client_addr, SERVER_IPV4_ADDR, next_client_port++);

	client_conn_fd = quic_connection_open((struct net_sockaddr *)&server_addr,
					      (struct net_sockaddr *)&client_addr);
	zassert_true(client_conn_fd >= 0, "Failed to open client QUIC connection (%d)",
		     client_conn_fd);

	ret = zsock_setsockopt(client_conn_fd, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
			       client_sec_tags, sizeof(client_sec_tags));
	zassert_ok(ret, "Failed to set client sec tags (%d)", errno);

	ret = zsock_setsockopt(client_conn_fd, ZSOCK_SOL_TLS, ZSOCK_TLS_ALPN_LIST,
			       alpn_list, sizeof(alpn_list));
	zassert_ok(ret, "Failed to set client ALPN (%d)", errno);

	if (session_state != NULL) {
		struct quic_session_state imported_state;
		net_socklen_t optlen;

		ret = zsock_setsockopt(client_conn_fd, ZSOCK_SOL_QUIC,
				       ZSOCK_QUIC_SO_SESSION_STATE,
				       session_state, sizeof(*session_state));
		zassert_ok(ret, "Failed to import client session state (%d)", errno);

		memset(&imported_state, 0, sizeof(imported_state));
		optlen = sizeof(imported_state);
		ret = zsock_getsockopt(client_conn_fd, ZSOCK_SOL_QUIC,
				       ZSOCK_QUIC_SO_SESSION_STATE,
				       &imported_state, &optlen);
		zassert_ok(ret, "Failed to read imported client session state (%d)", errno);
		zassert_equal(optlen, sizeof(imported_state),
			      "Unexpected imported H3 session state size %u", optlen);
		zassert_mem_equal(session_state, &imported_state, sizeof(imported_state),
				  "Imported H3 session state mismatch");
	}
}

static int connect_https_client(uint16_t port)
{
	struct net_sockaddr_in server_addr;
	int fd;
	int ret;

	init_ipv4_addr(&server_addr, SERVER_IPV4_ADDR, port);

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
	zassert_true(fd >= 0, "Failed to open HTTPS client socket (%d)", errno);

	ret = zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
			       client_sec_tags, sizeof(client_sec_tags));
	zassert_ok(ret, "Failed to set HTTPS client sec tags (%d)", errno);

	ret = zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME,
			       "localhost", sizeof("localhost"));
	zassert_ok(ret, "Failed to set HTTPS client hostname (%d)", errno);

	ret = zsock_connect(fd, (struct net_sockaddr *)&server_addr, sizeof(server_addr));
	zassert_ok(ret, "Failed to connect HTTPS client (%d)", errno);

	return fd;
}

static int open_client_stream(uint8_t direction)
{
	int fd;

	fd = quic_stream_open(client_conn_fd, QUIC_STREAM_CLIENT, direction, 0);
	zassert_true(fd >= 0, "Failed to open client stream (%d)", fd);
	track_stream_fd(fd);

	return fd;
}

static void send_all(int fd, const uint8_t *buf, size_t len)
{
	size_t sent = 0;

	while (sent < len) {
		ssize_t ret;

		ret = zsock_send(fd, buf + sent, len - sent, 0);
		zassert_true(ret > 0, "send failed on fd %d (%d)", fd, errno);
		sent += (size_t)ret;
	}
}

static void shutdown_stream_send(int fd)
{
	int ret;

	ret = zsock_shutdown(fd, ZSOCK_SHUT_WR);
	zassert_ok(ret, "shutdown(SHUT_WR) failed on fd %d (%d)", fd, errno);
}

static size_t read_stream_to_eof(int fd, uint8_t *buf, size_t max_len)
{
	size_t total = 0;

	while (total < max_len) {
		ssize_t ret;

		wait_for_socket_event(fd, ZSOCK_POLLIN | ZSOCK_POLLHUP,
				      RECV_TIMEOUT_S * MSEC_PER_SEC,
				      "response data or stream close");
		ret = zsock_recv(fd, buf + total, max_len - total, 0);
		zassert_true(ret >= 0, "recv failed on fd %d (%d)", fd, errno);
		if (ret == 0) {
			break;
		}

		total += (size_t)ret;
	}

	return total;
}

static size_t send_https_get_and_read(uint16_t port, uint8_t *buf, size_t max_len)
{
	char request[96];
	int fd;
	int ret;
	size_t total = 0;

	ret = snprintk(request, sizeof(request),
		       "GET / HTTP/1.1\r\n"
		       "Host: localhost:%u\r\n"
		       "Connection: close\r\n"
		       "\r\n",
		       port);
	zassert_true(ret > 0 && ret < sizeof(request),
		     "Failed to build HTTPS request for port %u", port);

	fd = connect_https_client(port);
	send_all(fd, (const uint8_t *)request, (size_t)ret);

	while (total < max_len) {
		ssize_t recv_len;

		wait_for_socket_event(fd, ZSOCK_POLLIN | ZSOCK_POLLHUP,
				      RECV_TIMEOUT_S * MSEC_PER_SEC,
				      "HTTPS response data or socket close");
		recv_len = zsock_recv(fd, buf + total, max_len - total, 0);
		zassert_true(recv_len >= 0, "HTTPS recv failed (%d)", errno);
		if (recv_len == 0) {
			break;
		}

		total += (size_t)recv_len;
	}

	ret = zsock_close(fd);
	zassert_ok(ret, "Failed to close HTTPS client socket (%d)", errno);

	return total;
}

static void expect_http1_alt_svc_response(uint16_t port, bool expect_alt_svc,
					  uint16_t expected_h3_port,
					  uint16_t unexpected_h3_port)
{
	char response[512];
	char alt_svc[sizeof("Alt-Svc: h3=\":65535\"; ma=-2147483648\r\n")];
	size_t response_len;
	int ret;

	memset(response, 0, sizeof(response));
	response_len = send_https_get_and_read(port, (uint8_t *)response,
					       sizeof(response) - 1);
	zassert_true(response_len > 0, "Empty HTTPS response for port %u", port);
	zassert_not_null(strstr(response, "HTTP/1.1 200 OK\r\n"),
			 "Missing HTTP/1.1 status line for port %u", port);
	zassert_not_null(strstr(response, TEST_STATIC_PAYLOAD),
			 "Missing static payload for port %u", port);

	if (!expect_alt_svc) {
		zassert_is_null(strstr(response, "Alt-Svc: "),
				"Unexpected Alt-Svc header for port %u", port);
		return;
	}

	ret = snprintk(alt_svc, sizeof(alt_svc),
		       "Alt-Svc: h3=\":%u\"; ma=%d\r\n",
		       expected_h3_port,
		       CONFIG_HTTP_SERVER_TO_H3_UPGRADE_MAX_AGE_SECS);
	zassert_true(ret > 0 && ret < sizeof(alt_svc),
		     "Failed to build expected Alt-Svc header");
	zassert_not_null(strstr(response, alt_svc),
			 "Missing expected Alt-Svc header for port %u", port);

	if (unexpected_h3_port != 0U) {
		ret = snprintk(alt_svc, sizeof(alt_svc),
			       "Alt-Svc: h3=\":%u\"; ma=%d\r\n",
			       unexpected_h3_port,
			       CONFIG_HTTP_SERVER_TO_H3_UPGRADE_MAX_AGE_SECS);
		zassert_true(ret > 0 && ret < sizeof(alt_svc),
			     "Failed to build unexpected Alt-Svc header");
		zassert_is_null(strstr(response, alt_svc),
				"Unexpected Alt-Svc header for port %u", port);
	}
}

static void accept_server_uni_streams(bool *seen_control,
				       bool *seen_qpack_encoder,
				       bool *seen_qpack_decoder)
{
	for (int i = 0; i < 3; i++) {
		int fd;

		wait_for_socket_event(client_conn_fd, ZSOCK_POLLIN,
				      RECV_TIMEOUT_S * MSEC_PER_SEC,
				      "server uni stream");
		fd = zsock_accept(client_conn_fd, NULL, NULL);
		zassert_true(fd >= 0, "Failed to accept server uni stream (%d)", errno);
		track_stream_fd(fd);
	}

	*seen_control = true;
	*seen_qpack_encoder = true;
	*seen_qpack_decoder = true;
}

static void send_client_control_stream(bool split_control_stream)
{
	uint8_t control_buf[8];
	size_t control_len;
	int control_fd;

	control_fd = open_client_stream(QUIC_STREAM_UNIDIRECTIONAL);
	control_len = build_control_settings_stream(control_buf);

	if (split_control_stream) {
		k_msleep(50);
		send_all(control_fd, control_buf, 1);
		k_msleep(50);
		send_all(control_fd, control_buf + 1, control_len - 1);
	} else {
		send_all(control_fd, control_buf, control_len);
	}
}

static void start_h3_session(bool split_control_stream)
{
	bool seen_control = false;
	bool seen_qpack_encoder = false;
	bool seen_qpack_decoder = false;

	send_client_control_stream(split_control_stream);
	accept_server_uni_streams(&seen_control, &seen_qpack_encoder,
				    &seen_qpack_decoder);

	zassert_true(seen_control, "Did not accept server control stream");
	zassert_true(seen_qpack_encoder, "Did not accept server QPACK encoder stream");
	zassert_true(seen_qpack_decoder, "Did not accept server QPACK decoder stream");
}

static void expect_get_response(int stream_fd, const char *expected_body)
{
	uint8_t response[MAX_RESPONSE_SIZE];
	size_t offset = 0;
	size_t response_len;
	uint64_t frame_type;
	uint64_t frame_len;
	size_t consumed;

	response_len = read_stream_to_eof(stream_fd, response, sizeof(response));
	zassert_true(response_len > 0, "Empty H3 response");

	consumed = h3_decode_varint(response + offset, response_len - offset, &frame_type);
	offset += consumed;
	zassert_equal(frame_type, H3_FRAME_HEADERS, "Expected HEADERS frame");

	consumed = h3_decode_varint(response + offset, response_len - offset, &frame_len);
	offset += consumed;
	zassert_true(frame_len > 0, "Empty HEADERS payload");
	zassert_true(offset + frame_len <= response_len, "HEADERS frame exceeds buffer");
	offset += frame_len;

	consumed = h3_decode_varint(response + offset, response_len - offset, &frame_type);
	offset += consumed;
	zassert_equal(frame_type, H3_FRAME_DATA, "Expected DATA frame");

	consumed = h3_decode_varint(response + offset, response_len - offset, &frame_len);
	offset += consumed;
	zassert_equal(frame_len, strlen(expected_body), "Unexpected DATA length");
	zassert_mem_equal(response + offset, expected_body, frame_len, "Unexpected DATA payload");
}

static void expect_static_get_response(int stream_fd)
{
	expect_get_response(stream_fd, TEST_STATIC_PAYLOAD);
}

static void expect_headers_only_response(int stream_fd)
{
	uint8_t response[MAX_RESPONSE_SIZE];
	size_t offset = 0;
	size_t response_len;
	uint64_t frame_type;
	uint64_t frame_len;
	size_t consumed;

	response_len = read_stream_to_eof(stream_fd, response, sizeof(response));
	zassert_true(response_len > 0, "Empty H3 response");

	consumed = h3_decode_varint(response + offset, response_len - offset, &frame_type);
	offset += consumed;
	zassert_equal(frame_type, H3_FRAME_HEADERS, "Expected HEADERS frame");

	consumed = h3_decode_varint(response + offset, response_len - offset, &frame_len);
	offset += consumed;
	zassert_true(frame_len > 0, "Empty HEADERS payload");
	zassert_true(offset + frame_len <= response_len, "HEADERS frame exceeds buffer");
	offset += frame_len;

	zassert_equal(offset, response_len, "Unexpected extra response bytes");
}

static void expect_headers_only_status_response(int stream_fd, enum http_status expected_status)
{
	uint8_t response[MAX_RESPONSE_SIZE];
	size_t offset = 0;
	size_t response_len;
	uint64_t frame_type;
	uint64_t frame_len;
	size_t consumed;

	response_len = read_stream_to_eof(stream_fd, response, sizeof(response));
	zassert_true(response_len > 0, "Empty H3 response");

	consumed = h3_decode_varint(response + offset, response_len - offset, &frame_type);
	offset += consumed;
	zassert_equal(frame_type, H3_FRAME_HEADERS, "Expected HEADERS frame");

	consumed = h3_decode_varint(response + offset, response_len - offset, &frame_len);
	offset += consumed;
	zassert_true(frame_len > 0, "Empty HEADERS payload");
	zassert_true(offset + frame_len <= response_len, "HEADERS frame exceeds buffer");
	zassert_equal(h3_decode_response_status(response + offset, frame_len),
		      expected_status,
		      "Unexpected HTTP/3 response status");
	offset += frame_len;

	zassert_equal(offset, response_len, "Unexpected extra response bytes");
}

static void expect_streaming_response(int stream_fd, const uint8_t *expected_body,
				      size_t expected_body_len)
{
	uint8_t response[MAX_RESPONSE_SIZE];
	uint8_t body[MAX_RESPONSE_SIZE];
	size_t response_len;
	size_t body_len = 0;
	size_t offset = 0;
	int headers_frames = 0;

	response_len = read_stream_to_eof(stream_fd, response, sizeof(response));
	zassert_true(response_len > 0, "Empty H3 response");

	while (offset < response_len) {
		uint64_t frame_type;
		uint64_t frame_len;
		size_t consumed;

		consumed = h3_decode_varint(response + offset, response_len - offset,
					    &frame_type);
		offset += consumed;
		consumed = h3_decode_varint(response + offset, response_len - offset,
					    &frame_len);
		offset += consumed;

		zassert_true(offset + frame_len <= response_len,
			     "Frame exceeds response buffer");

		switch (frame_type) {
		case H3_FRAME_HEADERS:
			headers_frames++;
			break;
		case H3_FRAME_DATA:
			zassert_true(body_len + frame_len <= sizeof(body),
				     "Streaming body buffer too small");
			memcpy(body + body_len, response + offset, frame_len);
			body_len += frame_len;
			break;
		default:
			zassert_unreachable("Unexpected frame type 0x%llx", frame_type);
			break;
		}

		offset += frame_len;
	}

	zassert_equal(headers_frames, 1, "Expected exactly one HEADERS frame");
	zassert_equal(body_len, expected_body_len, "Unexpected streamed body length");
	zassert_mem_equal(body, expected_body, expected_body_len,
			  "Unexpected streamed body payload");
}

static void send_get_and_expect_static(bool split_headers_frame)
{
	uint8_t request[32];
	size_t request_len;
	int stream_fd;
	int ret;

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	request_len = build_headers_frame(request, HTTP_GET, "/");

	if (split_headers_frame) {
		struct zsock_pollfd pfd = {
			.fd = stream_fd,
			.events = ZSOCK_POLLIN | ZSOCK_POLLHUP,
		};

		send_all(stream_fd, request, 1);

		ret = zsock_poll(&pfd, 1, SHORT_POLL_TIMEOUT_MS);
		zassert_equal(ret, 0, "Unexpected response before full HEADERS frame");

		send_all(stream_fd, request + 1, request_len - 1);
	} else {
		send_all(stream_fd, request, request_len);
	}

	expect_static_get_response(stream_fd);

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close GET stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

static void *http_server_h3_setup(void)
{
	int ret;

	setup_tls_credentials_once();

	ret = http_server_start();
	zassert_ok(ret, "Failed to start HTTP server (%d)", ret);

	return NULL;
}

static void http_server_h3_before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* If a previous test failed in before(), after() is skipped. */
	if (client_conn_fd >= 0) {
		(void)quic_connection_close(client_conn_fd);
		client_conn_fd = -1;
	}

	memset(dynamic_payload, 0, sizeof(dynamic_payload));
	dynamic_bytes_received = 0;
	dynamic_more_seen = false;
	dynamic_final_seen = false;
	dynamic_complete = false;
	dynamic_cb_stall_ms = 0;
	dynamic_cb_stalling = false;
	memset(&request_headers_clone, 0, sizeof(request_headers_clone));
	header_capture_calls = 0;
	tracked_stream_count = 0;
	for (size_t i = 0; i < ARRAY_SIZE(tracked_stream_fds); i++) {
		tracked_stream_fds[i] = -1;
	}

	connect_h3_client(NULL);
}

/* The connection goes first: closing the server's control and QPACK streams
 * while it is up would ask the server to stop sending on them, which closes
 * a critical stream (RFC 9114 ch. 6.2.1).
 */
static void close_h3_client(void)
{
	if (client_conn_fd >= 0) {
		(void)quic_connection_close(client_conn_fd);
		client_conn_fd = -1;
	}

	for (size_t i = 0; i < tracked_stream_count; i++) {
		if (tracked_stream_fds[i] < 0) {
			continue;
		}

		(void)zsock_close(tracked_stream_fds[i]);
	}

	tracked_stream_count = 0;

	k_msleep(100);
}

static void wait_for_client_session_state(struct quic_session_state *session_state)
{
	net_socklen_t optlen;
	int ret = -1;

	memset(session_state, 0, sizeof(*session_state));

	for (int attempt = 0; attempt < 50; attempt++) {
		optlen = sizeof(*session_state);
		ret = zsock_getsockopt(client_conn_fd, ZSOCK_SOL_QUIC,
				       ZSOCK_QUIC_SO_SESSION_STATE,
				       session_state, &optlen);
		if (ret == 0 && session_state->ticket_len > 0U &&
		    session_state->psk_len > 0U &&
		    session_state->transport_params.valid) {
			break;
		}

		k_sleep(K_MSEC(20));
	}

	zassert_ok(ret, "Failed to export client session state (%d)", errno);
	zassert_equal(optlen, sizeof(*session_state), "Unexpected session state size %u", optlen);
	zassert_true(session_state->ticket_len > 0U, "Expected a non-empty H3 session ticket");
	zassert_true(session_state->psk_len > 0U, "Expected a non-empty H3 resumption PSK");
	zassert_true(session_state->transport_params.valid,
		     "Expected remembered transport parameters in H3 session state");
}

static void http_server_h3_after(void *fixture)
{
	ARG_UNUSED(fixture);

	close_h3_client();
}

static void http_server_h3_teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)http_server_stop();
}

ZTEST(server_h3_tests, test_h3_accepts_server_uni_streams_and_static_get)
{
	start_h3_session(false);
	send_get_and_expect_static(false);
}

ZTEST(server_h3_tests, test_h3_post_waits_for_data_without_closing_stream)
{
	static const uint8_t payload[] = TEST_DYNAMIC_POST_PAYLOAD;
	uint8_t headers[32];
	uint8_t data_frame[64];
	size_t headers_len;
	size_t data_len;
	struct zsock_pollfd pfd;
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_headers_frame(headers, HTTP_POST, "/dynamic");

	send_all(stream_fd, headers, headers_len);

	pfd.fd = stream_fd;
	pfd.events = ZSOCK_POLLIN | ZSOCK_POLLHUP;
	pfd.revents = 0;

	ret = zsock_poll(&pfd, 1, SHORT_POLL_TIMEOUT_MS);
	zassert_equal(ret, 0, "POST HEADERS-only request should stay open");
	zassert_equal(dynamic_bytes_received, 0, "Unexpected DATA before DATA frame");

	data_len = build_data_frame(data_frame, payload, sizeof(payload) - 1);
	send_all(stream_fd, data_frame, data_len);

	pfd.revents = 0;
	ret = zsock_poll(&pfd, 1, SHORT_POLL_TIMEOUT_MS);
	zassert_false(ret > 0 && (pfd.revents & ZSOCK_POLLHUP),
		      "POST DATA without FIN unexpectedly closed the stream (events 0x%x)",
		      pfd.revents);

	zassert_true(dynamic_more_seen, "Dynamic callback did not observe DATA_MORE");
	zassert_equal(dynamic_bytes_received, sizeof(payload) - 1,
		      "Dynamic callback received wrong byte count");
	zassert_mem_equal(dynamic_payload, payload, sizeof(payload) - 1,
			  "Dynamic callback received wrong payload");
	zassert_false(dynamic_final_seen, "Unexpected final callback before FIN");
	zassert_false(dynamic_complete, "Unexpected dynamic transaction completion");

	shutdown_stream_send(stream_fd);
	expect_headers_only_response(stream_fd);

	zassert_true(dynamic_final_seen, "Dynamic callback did not observe DATA_FINAL");
	zassert_true(dynamic_complete, "Dynamic callback did not observe completion");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close POST stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

ZTEST(server_h3_tests, test_h3_partial_headers_frame_waits_for_more_data)
{
	start_h3_session(false);
	send_get_and_expect_static(true);
}

ZTEST(server_h3_tests, test_h3_partial_headers_are_isolated_per_stream)
{
	uint8_t headers[32];
	size_t headers_len;
	struct zsock_pollfd pfd;
	int stream_a_fd;
	int stream_b_fd;
	int ret;

	start_h3_session(false);

	headers_len = build_headers_frame(headers, HTTP_GET, "/");

	stream_a_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	send_all(stream_a_fd, headers, 1);

	pfd.fd = stream_a_fd;
	pfd.events = ZSOCK_POLLIN | ZSOCK_POLLHUP;
	pfd.revents = 0;

	ret = zsock_poll(&pfd, 1, SHORT_POLL_TIMEOUT_MS);
	zassert_equal(ret, 0, "Partial HEADERS stream should still be waiting");

	stream_b_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	send_all(stream_b_fd, headers, headers_len);
	expect_static_get_response(stream_b_fd);

	ret = zsock_close(stream_b_fd);
	zassert_ok(ret, "Failed to close second GET stream (%d)", errno);
	untrack_stream_fd(stream_b_fd);

	send_all(stream_a_fd, headers + 1, headers_len - 1);
	expect_static_get_response(stream_a_fd);

	ret = zsock_close(stream_a_fd);
	zassert_ok(ret, "Failed to close first GET stream (%d)", errno);
	untrack_stream_fd(stream_a_fd);
}

ZTEST(server_h3_tests, test_h3_headers_only_fin_completes_dynamic_request)
{
	uint8_t headers[32];
	size_t headers_len;
	struct zsock_pollfd pfd;
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_headers_frame(headers, HTTP_POST, "/dynamic");

	send_all(stream_fd, headers, headers_len);

	pfd.fd = stream_fd;
	pfd.events = ZSOCK_POLLIN | ZSOCK_POLLHUP;
	pfd.revents = 0;

	ret = zsock_poll(&pfd, 1, SHORT_POLL_TIMEOUT_MS);
	zassert_equal(ret, 0, "POST HEADERS-only request should stay open");

	shutdown_stream_send(stream_fd);
	expect_headers_only_response(stream_fd);

	zassert_false(dynamic_more_seen, "Unexpected DATA_MORE callback");
	zassert_true(dynamic_final_seen, "Dynamic callback did not observe DATA_FINAL");
	zassert_true(dynamic_complete, "Dynamic callback did not observe completion");
	zassert_equal(dynamic_bytes_received, 0, "Unexpected DATA bytes for empty body");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close POST stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

static bool contains_bytes(const uint8_t *buf, size_t len, const char *str)
{
	size_t str_len = strlen(str);

	for (size_t i = 0; i + str_len <= len; i++) {
		if (memcmp(buf + i, str, str_len) == 0) {
			return true;
		}
	}

	return false;
}

/* An application header name goes out in lowercase (RFC 9114, Section 4.2) */
ZTEST(server_h3_tests, test_h3_response_header_name_is_lowercase)
{
	uint8_t request[32];
	uint8_t response[MAX_RESPONSE_SIZE];
	size_t request_len;
	size_t response_len;
	size_t offset = 0;
	uint64_t frame_type;
	uint64_t frame_len;
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	request_len = build_headers_frame(request, HTTP_GET, "/response_header");
	send_all(stream_fd, request, request_len);
	shutdown_stream_send(stream_fd);

	response_len = read_stream_to_eof(stream_fd, response, sizeof(response));
	zassert_true(response_len > 0, "Empty H3 response");

	offset += h3_decode_varint(response + offset, response_len - offset, &frame_type);
	zassert_equal(frame_type, H3_FRAME_HEADERS, "Expected HEADERS frame");
	offset += h3_decode_varint(response + offset, response_len - offset, &frame_len);
	zassert_true(offset + frame_len <= response_len, "HEADERS frame exceeds buffer");

	zassert_true(contains_bytes(response + offset, frame_len, "test-header"),
		     "Header name not sent in lowercase");
	zassert_false(contains_bytes(response + offset, frame_len, "Test-Header"),
		      "Header name sent as given");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close GET stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

ZTEST(server_h3_tests, test_h3_interleaved_streams_keep_request_state_separate)
{
	static const uint8_t payload[] = TEST_DYNAMIC_POST_PAYLOAD;
	uint8_t get_headers[32];
	uint8_t post_headers[32];
	uint8_t data_frame[64];
	size_t get_headers_len;
	size_t post_headers_len;
	size_t data_len;
	struct zsock_pollfd pfd;
	int post_stream_fd;
	int get_stream_fd;
	int ret;

	start_h3_session(false);

	post_stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	post_headers_len = build_headers_frame(post_headers, HTTP_POST, "/dynamic");
	send_all(post_stream_fd, post_headers, post_headers_len);

	pfd.fd = post_stream_fd;
	pfd.events = ZSOCK_POLLIN | ZSOCK_POLLHUP;
	pfd.revents = 0;

	ret = zsock_poll(&pfd, 1, SHORT_POLL_TIMEOUT_MS);
	zassert_equal(ret, 0, "POST HEADERS-only request should stay open");

	get_stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	get_headers_len = build_headers_frame(get_headers, HTTP_GET, "/");
	send_all(get_stream_fd, get_headers, get_headers_len);
	expect_static_get_response(get_stream_fd);

	ret = zsock_close(get_stream_fd);
	zassert_ok(ret, "Failed to close interleaved GET stream (%d)", errno);
	untrack_stream_fd(get_stream_fd);

	data_len = build_data_frame(data_frame, payload, sizeof(payload) - 1);
	send_all(post_stream_fd, data_frame, data_len);
	shutdown_stream_send(post_stream_fd);
	expect_headers_only_response(post_stream_fd);

	zassert_true(dynamic_more_seen, "Dynamic callback did not observe DATA_MORE");
	zassert_true(dynamic_final_seen, "Dynamic callback did not observe DATA_FINAL");
	zassert_true(dynamic_complete, "Dynamic callback did not observe completion");
	zassert_equal(dynamic_bytes_received, sizeof(payload) - 1,
		      "Dynamic callback received wrong byte count");
	zassert_mem_equal(dynamic_payload, payload, sizeof(payload) - 1,
			  "Dynamic callback received wrong payload");

	ret = zsock_close(post_stream_fd);
	zassert_ok(ret, "Failed to close interleaved POST stream (%d)", errno);
	untrack_stream_fd(post_stream_fd);
}

ZTEST(server_h3_tests, test_h3_reuses_connection_for_multiple_get_streams)
{
	start_h3_session(false);

	for (int i = 0; i < 3; i++) {
		send_get_and_expect_static(false);
	}
}

/* More rounds than the server has QUIC contexts, streams or clients, so
 * that anything left behind by a round stops a later one.
 */
/* HTTP/3 forbids connection-specific fields (RFC 9114, Section 4.2) */
ZTEST(server_h3_tests, test_h3_response_drops_connection_specific_headers)
{
	static const char *const dropped[] = {
		"connection", "keep-alive", "proxy-connection", "transfer-encoding", "upgrade",
	};
	uint8_t request[32];
	uint8_t response[MAX_RESPONSE_SIZE];
	size_t request_len;
	size_t response_len;
	size_t offset = 0;
	uint64_t frame_type;
	uint64_t frame_len;
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	request_len = build_headers_frame(request, HTTP_GET, "/connection_specific");
	send_all(stream_fd, request, request_len);
	shutdown_stream_send(stream_fd);

	response_len = read_stream_to_eof(stream_fd, response, sizeof(response));
	zassert_true(response_len > 0, "Empty H3 response");

	offset += h3_decode_varint(response + offset, response_len - offset, &frame_type);
	zassert_equal(frame_type, H3_FRAME_HEADERS, "Expected HEADERS frame");
	offset += h3_decode_varint(response + offset, response_len - offset, &frame_len);
	zassert_true(frame_len <= response_len - offset, "HEADERS frame exceeds buffer");

	ARRAY_FOR_EACH(dropped, i) {
		zexpect_false(h3_field_section_has_name(response + offset, frame_len, dropped[i]),
			      "Header '%s' sent", dropped[i]);
	}

	zexpect_true(h3_field_section_has_name(response + offset, frame_len, "test-header"),
		     "End-to-end header not sent");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close GET stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

#define REJECTED_UNI_STREAM_ROUNDS 8
#define SERVER_STALL_MS 200

/* Open a unidirectional stream and send its first bytes (or just end it
 * when there are none) while the server thread is kept busy in the dynamic
 * resource callback. The server then finds the stream and its data waiting
 * together, and has to judge the stream at the time it accepts it.
 * Returns the fd of the unidirectional stream.
 */
static int send_uni_stream_to_busy_server(const uint8_t *buf, size_t len)
{
	static const uint8_t payload[] = "x";
	uint8_t headers[32];
	uint8_t data_frame[16];
	size_t headers_len;
	size_t data_len;
	int post_fd;
	int uni_fd;
	int ret;

	dynamic_cb_stall_ms = SERVER_STALL_MS;

	post_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_headers_frame(headers, HTTP_POST, "/dynamic");
	send_all(post_fd, headers, headers_len);
	data_len = build_data_frame(data_frame, payload, sizeof(payload) - 1);
	send_all(post_fd, data_frame, data_len);

	zassert_true(WAIT_FOR(dynamic_cb_stalling, RECV_TIMEOUT_S * USEC_PER_SEC, k_msleep(1)),
		     "Server did not enter the dynamic callback");

	uni_fd = open_client_stream(QUIC_STREAM_UNIDIRECTIONAL);
	if (len > 0) {
		send_all(uni_fd, buf, len);
	} else {
		ret = zsock_shutdown(uni_fd, ZSOCK_SHUT_WR);
		zassert_ok(ret, "Failed to end the unidirectional stream (%d)", errno);
	}

	zassert_true(dynamic_cb_stalling, "Server was not busy while the stream was sent");
	dynamic_cb_stall_ms = 0;

	return uni_fd;
}

ZTEST(server_h3_tests, test_h3_duplicate_control_stream_releases_everything)
{
	uint8_t control_buf[8];
	size_t control_len;

	control_len = build_control_settings_stream(control_buf);

	for (int i = 0; i < REJECTED_UNI_STREAM_ROUNDS; i++) {
		struct zsock_pollfd pfd;
		int ret;

		if (i > 0) {
			connect_h3_client(NULL);
		}

		start_h3_session(false);

		/* A second control stream is a connection error */
		(void)send_uni_stream_to_busy_server(control_buf, control_len);

		pfd.fd = client_conn_fd;
		pfd.events = ZSOCK_POLLIN;
		pfd.revents = 0;
		ret = zsock_poll(&pfd, 1, RECV_TIMEOUT_S * MSEC_PER_SEC);
		zassert_true(ret > 0 && (pfd.revents & ZSOCK_POLLHUP) != 0,
			     "Round %d: connection not closed on duplicate control stream (0x%x)",
			     i, pfd.revents);

		close_h3_client();
	}

	/* Nothing was left behind: a new connection gets the full service */
	connect_h3_client(NULL);
	start_h3_session(false);

	for (int i = 0; i < 3; i++) {
		send_get_and_expect_static(false);
	}
}

ZTEST(server_h3_tests, test_h3_uni_stream_closed_before_type_is_tolerated)
{
	for (int i = 0; i < REJECTED_UNI_STREAM_ROUNDS; i++) {
		int uni_fd;
		int ret;

		if (i > 0) {
			connect_h3_client(NULL);
		}

		start_h3_session(false);

		/* A unidirectional stream that ends before its stream type was
		 * sent must be tolerated: the connection keeps working.
		 */
		uni_fd = send_uni_stream_to_busy_server(NULL, 0);
		k_msleep(2 * SERVER_STALL_MS);

		/* Both ends run in this process and share one fd table, so
		 * give the fd back before the next request needs two more.
		 */
		ret = zsock_close(uni_fd);
		zassert_ok(ret, "Round %d: failed to close the stream (%d)", i, errno);
		untrack_stream_fd(uni_fd);

		send_get_and_expect_static(false);

		close_h3_client();
	}

	/* Nothing was left behind: a new connection gets the full service */
	connect_h3_client(NULL);
	start_h3_session(false);

	for (int i = 0; i < 3; i++) {
		send_get_and_expect_static(false);
	}
}

ZTEST(server_h3_tests, test_h3_multiple_data_callbacks_send_headers_once)
{
	static const uint8_t payload_a[] = "chunk-a";
	static const uint8_t payload_b[] = "chunk-b";
	static const uint8_t expected_body[] = "chunk-achunk-b";
	uint8_t headers[32];
	uint8_t data_frame[64];
	size_t headers_len;
	size_t data_len;
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_headers_frame(headers, HTTP_POST, "/streaming");

	send_all(stream_fd, headers, headers_len);

	data_len = build_data_frame(data_frame, payload_a, sizeof(payload_a) - 1);
	send_all(stream_fd, data_frame, data_len);

	data_len = build_data_frame(data_frame, payload_b, sizeof(payload_b) - 1);
	send_all(stream_fd, data_frame, data_len);

	shutdown_stream_send(stream_fd);
	expect_streaming_response(stream_fd, expected_body, sizeof(expected_body) - 1);

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close streaming POST stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

/* Open the client control stream and send the given bytes after the stream
 * type. Returns the control stream.
 */
static int send_control_stream_data(const uint8_t *data, size_t len)
{
	static const uint8_t stream_type[] = { H3_UNI_STREAM_CONTROL };
	int control_fd;

	control_fd = open_client_stream(QUIC_STREAM_UNIDIRECTIONAL);
	send_all(control_fd, stream_type, sizeof(stream_type));
	send_all(control_fd, data, len);

	return control_fd;
}

/* As above, and accept the streams the server opens */
static int start_h3_session_with_control_data(const uint8_t *data, size_t len)
{
	bool seen[3];
	int control_fd;

	control_fd = send_control_stream_data(data, len);
	accept_server_uni_streams(&seen[0], &seen[1], &seen[2]);

	return control_fd;
}

/* The server gave up on the connection */
static void expect_connection_closed(void)
{
	int64_t end = k_uptime_get() + RECV_TIMEOUT_S * MSEC_PER_SEC;
	struct zsock_pollfd pfd = {
		.fd = client_conn_fd,
		.events = ZSOCK_POLLIN,
	};

	/* Streams the server opened earlier may still be waiting to be
	 * accepted and make the socket readable, so keep looking until the
	 * hang-up shows.
	 */
	do {
		pfd.revents = 0;
		(void)zsock_poll(&pfd, 1, 50);
		if ((pfd.revents & ZSOCK_POLLHUP) != 0) {
			break;
		}

		k_msleep(10);
	} while (k_uptime_get() < end);

	zassert_true((pfd.revents & ZSOCK_POLLHUP) != 0,
		     "Connection was not closed (0x%x)", pfd.revents);
}

/* The server closed the connection for a connection error of HTTP/3, which
 * it tells with the code in an application close (RFC 9114 ch. 8)
 */
static void expect_connection_error(uint64_t code)
{
	struct quic_peer_close peer_close = { 0 };
	net_socklen_t optlen = sizeof(peer_close);
	int ret;

	expect_connection_closed();

	ret = zsock_getsockopt(client_conn_fd, ZSOCK_SOL_QUIC, ZSOCK_QUIC_SO_PEER_CLOSE,
			       &peer_close, &optlen);
	zassert_ok(ret, "Failed to read the peer close (%d)", errno);
	zassert_true(peer_close.application, "Expected an application close");
	zassert_equal(peer_close.error_code, code,
		      "Error code 0x%" PRIx64 ", expected 0x%" PRIx64,
		      peer_close.error_code, code);
}

/* As above, and the server still serves a new connection */
static void expect_connection_error_and_server_alive(uint64_t code)
{
	expect_connection_error(code);

	close_h3_client();

	connect_h3_client(NULL);
	start_h3_session(false);
	send_get_and_expect_static(false);
}

/* End the sending side of a client stream, the peer sees the stream FIN */
static void end_client_stream(int fd)
{
	int ret;

	ret = zsock_shutdown(fd, ZSOCK_SHUT_WR);
	zassert_ok(ret, "Failed to end stream %d (%d)", fd, errno);
}

ZTEST(server_h3_tests, test_h3_closed_control_stream_closes_connection)
{
	static const uint8_t settings[] = { H3_FRAME_SETTINGS, 0x00 };
	int control_fd;

	control_fd = start_h3_session_with_control_data(settings, sizeof(settings));
	send_get_and_expect_static(false);

	end_client_stream(control_fd);

	expect_connection_error_and_server_alive(H3_CLOSED_CRITICAL_STREAM);
}

ZTEST(server_h3_tests, test_h3_closed_qpack_stream_closes_connection)
{
	static const uint8_t stream_type[] = { H3_UNI_STREAM_QPACK_ENCODER };
	int qpack_fd;

	start_h3_session(false);

	qpack_fd = open_client_stream(QUIC_STREAM_UNIDIRECTIONAL);
	send_all(qpack_fd, stream_type, sizeof(stream_type));
	send_get_and_expect_static(false);

	end_client_stream(qpack_fd);

	expect_connection_error_and_server_alive(H3_CLOSED_CRITICAL_STREAM);
}

ZTEST(server_h3_tests, test_h3_malformed_settings_closes_connection)
{
	/* A setting identifier without its value */
	static const uint8_t settings[] = { H3_FRAME_SETTINGS, 0x01, 0x01 };

	(void)send_control_stream_data(settings, sizeof(settings));

	expect_connection_error_and_server_alive(H3_SETTINGS_ERROR);
}

ZTEST(server_h3_tests, test_h3_server_close_leaves_critical_streams_alone)
{
	/* A setting identifier without its value */
	static const uint8_t settings[] = { H3_FRAME_SETTINGS, 0x01, 0x01 };

	/* No stream has this ID and no error code this value. A FIN for a
	 * stream of the server would replace the first, and the RESET_STREAM
	 * that the client answers a STOP_SENDING with the second.
	 */
	quic_test_fin_stream_id = UINT64_MAX;
	quic_test_reset_error_code = UINT64_MAX;

	(void)send_control_stream_data(settings, sizeof(settings));

	expect_connection_closed();

	zassert_equal(quic_test_fin_stream_id, UINT64_MAX,
		      "A FIN was sent for stream %" PRIu64, quic_test_fin_stream_id);
	zassert_equal(quic_test_reset_error_code, UINT64_MAX,
		      "Server stopped a critical stream (0x%" PRIx64 ")",
		      quic_test_reset_error_code);
}

/* A server close with a response under way: the request stream gets no FIN,
 * which would make the part sent so far look like the whole response.
 */
ZTEST(server_h3_tests, test_h3_server_close_ends_no_request_stream)
{
	/* A setting identifier without its value */
	static const uint8_t settings[] = { H3_FRAME_SETTINGS, 0x01, 0x01 };
	static const uint8_t payload[] = "chunk";
	uint8_t response[MAX_RESPONSE_SIZE];
	uint8_t data_frame[64];
	uint8_t headers[32];
	int stream_fd;
	size_t len;
	int ret;

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	len = build_headers_frame(headers, HTTP_POST, "/streaming");
	send_all(stream_fd, headers, len);
	len = build_data_frame(data_frame, payload, sizeof(payload) - 1);
	send_all(stream_fd, data_frame, len);

	/* The first part of the response, with more to come */
	wait_for_socket_event(stream_fd, ZSOCK_POLLIN, RECV_TIMEOUT_S * MSEC_PER_SEC,
			      "the start of the response");
	ret = zsock_recv(stream_fd, response, sizeof(response), 0);
	zassert_true(ret > 0, "No response on the request stream (%d)", errno);

	quic_test_fin_stream_id = UINT64_MAX;

	(void)send_control_stream_data(settings, sizeof(settings));

	expect_connection_closed();

	zassert_equal(quic_test_fin_stream_id, UINT64_MAX,
		      "A FIN was sent for stream %" PRIu64, quic_test_fin_stream_id);

	/* The streams of the closed connection are free for a new one */
	expect_connection_error_and_server_alive(H3_SETTINGS_ERROR);
}

ZTEST(server_h3_tests, test_h3_client_goaway_keeps_connection)
{
	static const uint8_t settings_and_goaway[] = {
		H3_FRAME_SETTINGS, 0x00,
		H3_FRAME_GOAWAY, 0x01, 0x00,
	};
	int control_fd;

	control_fd = start_h3_session_with_control_data(settings_and_goaway,
							sizeof(settings_and_goaway));

	/* Requests are still served */
	for (int i = 0; i < 2; i++) {
		send_get_and_expect_static(false);
	}

	/* The server still follows the control stream: it notices when the
	 * stream ends, which is a connection error.
	 */
	end_client_stream(control_fd);

	expect_connection_error_and_server_alive(H3_CLOSED_CRITICAL_STREAM);
}

ZTEST(server_h3_tests, test_h3_get_captures_request_headers)
{
	uint8_t headers[128];
	size_t headers_len;
	struct http_header *hdrs = request_headers_clone.headers;
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_header_capture_headers_frame(headers, sizeof(headers),
							 HTTP_GET,
							 "/header_capture",
							 "h3-test-agent/1.0",
							 "capture-me", false);
	send_all(stream_fd, headers, headers_len);
	expect_headers_only_response(stream_fd);

	zassert_equal(request_headers_clone.count, 2,
		      "Unexpected captured header count");
	zassert_equal(request_headers_clone.status, HTTP_HEADER_STATUS_OK,
		      "Unexpected captured header status");
	zassert_mem_equal(hdrs[0].name, "User-Agent", strlen("User-Agent"),
			  "Unexpected first captured header name");
	zassert_mem_equal(hdrs[0].value, "h3-test-agent/1.0",
			  strlen("h3-test-agent/1.0"),
			  "Unexpected first captured header value");
	zassert_mem_equal(hdrs[1].name, "Test-Header", strlen("Test-Header"),
			  "Unexpected second captured header name");
	zassert_mem_equal(hdrs[1].value, "capture-me", strlen("capture-me"),
			  "Unexpected second captured header value");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close header capture stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

ZTEST(server_h3_tests, test_h3_get_captures_never_indexed_request_headers)
{
	uint8_t headers[128];
	size_t headers_len;
	struct http_header *hdrs = request_headers_clone.headers;
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_header_capture_headers_frame(headers, sizeof(headers),
							 HTTP_GET,
							 "/header_capture",
							 "h3-never-agent/1.0",
							 "never-capture", true);
	send_all(stream_fd, headers, headers_len);
	expect_headers_only_response(stream_fd);

	zassert_equal(request_headers_clone.count, 2,
		      "Unexpected captured header count");
	zexpect_equal(request_headers_clone.status, HTTP_HEADER_STATUS_OK,
		      "Unexpected captured header status");
	zexpect_mem_equal(hdrs[0].name, "User-Agent", strlen("User-Agent"),
			  "Unexpected first captured header name");
	zexpect_mem_equal(hdrs[0].value, "h3-never-agent/1.0",
			  strlen("h3-never-agent/1.0"),
			  "Unexpected first captured header value");
	zexpect_mem_equal(hdrs[1].name, "Test-Header", strlen("Test-Header"),
			  "Unexpected second captured header name");
	zexpect_mem_equal(hdrs[1].value, "never-capture", strlen("never-capture"),
			  "Unexpected second captured header value");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close header capture stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

ZTEST(server_h3_tests, test_h3_post_captures_request_headers_on_first_data_callback)
{
	static const uint8_t payload[] = "body";
	uint8_t headers[128];
	uint8_t data_frame[32];
	size_t headers_len;
	size_t data_len;
	struct http_header *hdrs = request_headers_clone.headers;
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_header_capture_headers_frame(headers, sizeof(headers),
							 HTTP_POST,
							 "/header_capture",
							 "h3-post-agent/1.0",
							 "post-capture", false);
	send_all(stream_fd, headers, headers_len);

	data_len = build_data_frame(data_frame, payload, sizeof(payload) - 1);
	send_all(stream_fd, data_frame, data_len);
	shutdown_stream_send(stream_fd);
	expect_headers_only_response(stream_fd);

	zassert_equal(request_headers_clone.count, 2,
		      "Unexpected captured header count");
	zassert_equal(request_headers_clone.status, HTTP_HEADER_STATUS_OK,
		      "Unexpected captured header status");
	zassert_mem_equal(hdrs[0].name, "User-Agent", strlen("User-Agent"),
			  "Unexpected first captured header name");
	zassert_mem_equal(hdrs[0].value, "h3-post-agent/1.0",
			  strlen("h3-post-agent/1.0"),
			  "Unexpected first captured header value");
	zassert_mem_equal(hdrs[1].name, "Test-Header", strlen("Test-Header"),
			  "Unexpected second captured header name");
	zassert_mem_equal(hdrs[1].value, "post-capture", strlen("post-capture"),
			  "Unexpected second captured header value");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close POST header capture stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

ZTEST(server_h3_tests, test_h3_resumed_early_get_reaches_callback)
{
	struct quic_session_state session_state;
	uint8_t headers[160];
	size_t headers_len;
	int stream_fd;
	int ret;

	start_h3_session(false);
	send_get_and_expect_static(false);
	wait_for_client_session_state(&session_state);

	close_h3_client();
	connect_h3_client(&session_state);
	send_client_control_stream(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_header_capture_headers_frame(headers, sizeof(headers),
							 HTTP_GET, "/header_capture",
							 "h3-0rtt", "early-get", false);
	send_all(stream_fd, headers, headers_len);

	expect_headers_only_status_response(stream_fd, HTTP_200_OK);
	zassert_true(header_capture_calls > 0U,
		     "Expected the header-capture callback to run for accepted 0-RTT GET");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close early GET stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

ZTEST(server_h3_tests, test_h3_resumed_early_post_is_rejected_with_425)
{
	struct quic_session_state session_state;
	uint8_t headers[64];
	size_t headers_len;
	int stream_fd;
	int ret;

	start_h3_session(false);
	send_get_and_expect_static(false);
	wait_for_client_session_state(&session_state);

	close_h3_client();
	connect_h3_client(&session_state);
	send_client_control_stream(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	headers_len = build_headers_frame(headers, HTTP_POST, "/dynamic");
	send_all(stream_fd, headers, headers_len);

	expect_headers_only_status_response(stream_fd, HTTP_425_TOO_EARLY);
	zassert_equal(dynamic_bytes_received, 0U,
		      "Rejected early POST must not deliver request body data");
	zassert_false(dynamic_more_seen, "Rejected early POST must not enter DATA_MORE");
	zassert_false(dynamic_final_seen, "Rejected early POST must not enter DATA_FINAL");
	zassert_false(dynamic_complete, "Rejected early POST must not complete dynamically");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close rejected early POST stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

ZTEST(server_h3_tests, test_h3_409_closes_stream_not_connection)
{
	static const char http1_request[] =
		"POST /dynamic HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Content-Length: 8\r\n"
		"\r\n"
		"half";
	static const char http1_rest[] = "rest";
	static const uint8_t refused_body[] = "refused!";
	uint8_t request[96];
	size_t request_len;
	int https_fd;
	int stream_fd;
	int ret;

	start_h3_session(false);

	/* An HTTP/1.1 client holds the dynamic resource for as long as its
	 * request body is incomplete.
	 */
	https_fd = connect_https_client(SERVER_PORT);
	send_all(https_fd, (const uint8_t *)http1_request, sizeof(http1_request) - 1);
	zassert_true(WAIT_FOR(dynamic_more_seen, RECV_TIMEOUT_S * USEC_PER_SEC, k_msleep(10)),
		     "HTTP/1.1 client did not take the dynamic resource");

	/* The HTTP/3 request for the held resource is refused with 409. Its
	 * headers and its body arrive together, as for any small POST.
	 */
	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	request_len = build_headers_frame(request, HTTP_POST, "/dynamic");
	request_len += build_data_frame(request + request_len, refused_body,
					sizeof(refused_body) - 1);
	send_all(stream_fd, request, request_len);
	expect_headers_only_status_response(stream_fd, HTTP_409_CONFLICT);

	/* Neither the body of the refused request nor the end of its stream
	 * may reach the callback, which is serving the holder.
	 */
	shutdown_stream_send(stream_fd);
	k_msleep(100);
	zassert_equal(dynamic_bytes_received, 4U,
		      "Body of the refused request was passed to the callback (%zu bytes)",
		      dynamic_bytes_received);
	zassert_false(dynamic_final_seen, "Refused request ended the holder's request");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close refused POST stream (%d)", errno);
	untrack_stream_fd(stream_fd);

	/* Only that request stream is finished: the HTTP/3 connection keeps
	 * serving requests.
	 */
	send_get_and_expect_static(false);

	/* The holder was not disturbed and can finish its request. */
	zassert_false(dynamic_complete, "Holder transaction ended by the refused request");
	send_all(https_fd, (const uint8_t *)http1_rest, sizeof(http1_rest) - 1);
	zassert_true(WAIT_FOR(dynamic_complete, RECV_TIMEOUT_S * USEC_PER_SEC, k_msleep(10)),
		     "HTTP/1.1 client could not finish its request");
	zassert_equal(dynamic_bytes_received, 8U, "Unexpected dynamic payload length");

	ret = zsock_close(https_fd);
	zassert_ok(ret, "Failed to close HTTPS client socket (%d)", errno);
}

ZTEST(server_h3_tests, test_h3_405_does_not_pass_the_body_on)
{
	static const uint8_t refused_body[] = "refused!";
	uint8_t request[96];
	size_t request_len;
	int stream_fd;
	int ret;

	start_h3_session(false);

	/* The dynamic resource only takes POST. A GET with a body, sent in
	 * one go, is refused, and its body must not reach the callback.
	 */
	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	request_len = build_headers_frame(request, HTTP_GET, "/dynamic");
	request_len += build_data_frame(request + request_len, refused_body,
					sizeof(refused_body) - 1);
	send_all(stream_fd, request, request_len);
	expect_headers_only_status_response(stream_fd, HTTP_405_METHOD_NOT_ALLOWED);

	shutdown_stream_send(stream_fd);
	k_msleep(100);

	zassert_equal(dynamic_bytes_received, 0U,
		      "Body of the refused request was passed to the callback (%zu bytes)",
		      dynamic_bytes_received);
	zassert_false(dynamic_more_seen, "Callback was called for the refused request");
	zassert_false(dynamic_final_seen, "Callback was called for the refused request");
	zassert_false(dynamic_complete, "Callback was called for the refused request");

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close refused stream (%d)", errno);
	untrack_stream_fd(stream_fd);

	/* The connection is not affected */
	send_get_and_expect_static(false);
}

ZTEST(server_h3_function_tests, test_qpack_encode_int)
{
	uint8_t buf[4];
	static const uint8_t expected_boundary[] = { 0x3f, 0x00 };
	static const uint8_t expected_multibyte[] = { 0x3f, 0x9a, 0x0a };
	int ret;

	ret = qpack_encode_int(buf, sizeof(buf), 7, 0x00U, 10);
	zassert_equal(ret, 1, "Unexpected single-byte encoding length");
	zassert_equal(buf[0], 10, "Unexpected single-byte encoding");

	ret = qpack_encode_int(buf, sizeof(buf), 5, 0x20U, 31);
	zassert_equal(ret, sizeof(expected_boundary),
		      "Unexpected boundary encoding length");
	zassert_mem_equal(buf, expected_boundary, sizeof(expected_boundary),
			  "Unexpected boundary encoding");

	ret = qpack_encode_int(buf, sizeof(buf), 5, 0x20U, 1337);
	zassert_equal(ret, sizeof(expected_multibyte),
		      "Unexpected multibyte encoding length");
	zassert_mem_equal(buf, expected_multibyte, sizeof(expected_multibyte),
			  "Unexpected multibyte encoding");

	ret = qpack_encode_int(buf, 2, 5, 0x20U, 1337);
	zassert_equal(ret, -ENOSPC, "Expected ENOSPC for short buffer");

	ret = qpack_encode_int(buf, 0, 5, 0x20U, 1);
	zassert_equal(ret, -ENOSPC, "Expected ENOSPC for empty buffer");
}

/*
 * Regression tests for the QPACK integer / field-length bounds in the HTTP/3
 * request header parser. These feed malformed header blocks straight into the
 * parser functions and check that they are rejected rather than driving an
 * out-of-bounds read in the Huffman decoder. Run under CONFIG_ASAN for the
 * strongest signal.
 */

/* Longest integer the decoder must accept: a saturated 7-bit prefix followed
 * by nine continuation bytes (63 bits of payload, shift 0..56).
 */
static const uint8_t qpack_int_longest_valid[] = {
	0x7f, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01,
};

/* One continuation byte too many (shift would reach 63): the accumulator
 * cannot hold it, so the decoder must reject the integer instead of wrapping.
 */
static const uint8_t qpack_int_too_long[] = {
	0x7f, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01,
};

ZTEST(server_h3_function_tests, test_qpack_decode_int_boundary)
{
	uint64_t value;
	int ret;

	ret = qpack_decode_int(qpack_int_longest_valid,
			       sizeof(qpack_int_longest_valid), 7, &value);
	zassert_equal(ret, sizeof(qpack_int_longest_valid),
		      "Longest valid integer was not fully consumed (%d)", ret);
	zassert_equal(value, 0x7fULL + (0x1ULL << 56),
		      "Longest valid integer decoded to 0x%llx",
		      (unsigned long long)value);

	ret = qpack_decode_int(qpack_int_too_long, sizeof(qpack_int_too_long),
			       7, &value);
	zassert_true(ret < 0,
		     "Over-long integer accepted (ret %d), value would wrap", ret);
}

/* A well-formed block prefix (Required Insert Count 0, Delta Base 0) followed
 * by a literal field line with a static name reference whose Huffman-coded
 * value carries an over-long length integer. Without the bound the length
 * decodes to 2^64 - 1, pos + len wraps below buflen and the Huffman decoder
 * reads past the end of this block.
 */
static const uint8_t qpack_block_value_len_wrap[] = {
	0x00,                   /* Required Insert Count = 0 */
	0x00,                   /* Delta Base = 0 */
	0x50,                   /* literal, static name reference, index 0 */
	0xff,                   /* value: H = 1, 7-bit length prefix saturated */
	0x80, 0xff, 0xff, 0xff, /* ten continuation bytes: 127 + 2^64 - 128 */
	0xff, 0xff, 0xff, 0xff, /* wraps to 2^64 - 1, which passes the */
	0xff, 0x01,             /* pos + len <= buflen check */
};

ZTEST(server_h3_function_tests, test_h3_qpack_value_len_no_overread)
{
	static struct http_client_ctx client;
	int ret;

	memset(&client, 0, sizeof(client));
	client.fd = -1;

	ret = h3_parse_qpack_headers(&client, qpack_block_value_len_wrap,
				     sizeof(qpack_block_value_len_wrap));
	zassert_true(ret < 0,
		     "Parser accepted an over-long value length (ret %d)", ret);
}

/* Same block prefix, but the field line ends immediately after the name index,
 * so there is no byte left to read the value's Huffman flag from.
 */
static const uint8_t qpack_block_truncated_after_name_ref[] = {
	0x00, /* Required Insert Count = 0 */
	0x00, /* Delta Base = 0 */
	0x50, /* literal, static name reference, index 0, nothing follows */
};

ZTEST(server_h3_function_tests, test_h3_qpack_truncated_after_name_ref)
{
	static struct http_client_ctx client;
	int ret;

	memset(&client, 0, sizeof(client));
	client.fd = -1;

	ret = h3_parse_qpack_headers(&client, qpack_block_truncated_after_name_ref,
				     sizeof(qpack_block_truncated_after_name_ref));
	zassert_true(ret < 0,
		     "Parser read past a field line truncated after the name reference (ret %d)",
		     ret);
}

/* Two field lines whose value is an empty string with the Huffman flag, one
 * with a static and one with a literal name, then the path.
 */
static const uint8_t qpack_block_empty_huffman_values[] = {
	0x00,                      /* Required Insert Count = 0 */
	0x00,                      /* Delta Base = 0 */
	0x50, 0x80,                /* :authority, value: H = 1, length 0 */
	0x23, 'x', '-', 'a', 0x80, /* x-a, value: H = 1, length 0 */
	0x51, 0x02, '/', 'x',      /* :path /x */
};

ZTEST(server_h3_function_tests, test_h3_qpack_empty_huffman_value)
{
	static struct http_client_ctx client;
	int ret;

	memset(&client, 0, sizeof(client));
	client.fd = -1;

	ret = h3_parse_qpack_headers(&client, qpack_block_empty_huffman_values,
				     sizeof(qpack_block_empty_huffman_values));
	zassert_ok(ret, "Parser refused an empty Huffman-coded value (ret %d)", ret);
	zassert_str_equal((const char *)client.url_buffer, "/x",
			  "Field line after the empty values was not parsed");
}

ZTEST(server_h3_tests, test_http1_alt_svc_is_service_scoped)
{
	expect_http1_alt_svc_response(SERVER_PORT, true, SERVER_PORT,
				      ALT_SVC_DISABLED_PORT);
	expect_http1_alt_svc_response(ALT_SVC_DISABLED_PORT, false, 0U, 0U);
}

/* Send a frame that is a connection error on a request stream and check that
 * the server closes the connection and keeps running.
 */
static void expect_request_stream_frame_closes_connection(const uint8_t *frame,
							  size_t frame_len,
							  uint64_t code)
{
	struct zsock_pollfd pfd;
	uint8_t buf[8];
	int stream_fd;
	int ret;

	start_h3_session(false);

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	send_all(stream_fd, frame, frame_len);

	/* The connection error closes the stream: the fd becomes readable
	 * and recv() reports end of stream rather than response data.
	 */
	pfd.fd = stream_fd;
	pfd.events = ZSOCK_POLLIN | ZSOCK_POLLHUP;
	pfd.revents = 0;
	ret = zsock_poll(&pfd, 1, RECV_TIMEOUT_S * MSEC_PER_SEC);
	zassert_true(ret > 0, "Stream not closed after frame 0x%02x on request stream", frame[0]);

	ret = zsock_recv(stream_fd, buf, sizeof(buf), 0);
	zassert_true(ret <= 0, "Unexpected response data after frame 0x%02x (%d)", frame[0], ret);

	/* The whole connection must be closed, not only the request stream */
	if (code == H3_NO_CODE) {
		expect_connection_closed();
	} else {
		expect_connection_error(code);
	}

	/* Tear down this connection and confirm the server survived by
	 * serving a fresh connection.
	 */
	close_h3_client();
	k_msleep(100);

	connect_h3_client(NULL);
	start_h3_session(false);
	send_get_and_expect_static(false);
}

ZTEST(server_h3_tests, test_h3_goaway_on_request_stream_is_connection_error)
{
	static const uint8_t frame[] = { H3_FRAME_GOAWAY, 0x01, 0x00 };

	expect_request_stream_frame_closes_connection(frame, sizeof(frame), H3_FRAME_UNEXPECTED);
}

ZTEST(server_h3_tests, test_h3_settings_on_request_stream_is_connection_error)
{
	static const uint8_t frame[] = { H3_FRAME_SETTINGS, 0x00 };

	expect_request_stream_frame_closes_connection(frame, sizeof(frame), H3_FRAME_UNEXPECTED);
}

ZTEST(server_h3_tests, test_h3_cancel_push_on_request_stream_is_connection_error)
{
	static const uint8_t frame[] = { H3_FRAME_CANCEL_PUSH, 0x01, 0x00 };

	expect_request_stream_frame_closes_connection(frame, sizeof(frame), H3_FRAME_UNEXPECTED);
}

ZTEST(server_h3_tests, test_h3_max_push_id_on_request_stream_is_connection_error)
{
	static const uint8_t frame[] = { H3_FRAME_MAX_PUSH_ID, 0x01, 0x00 };

	expect_request_stream_frame_closes_connection(frame, sizeof(frame), H3_FRAME_UNEXPECTED);
}

ZTEST(server_h3_tests, test_h3_push_promise_on_request_stream_is_connection_error)
{
	static const uint8_t frame[] = { H3_FRAME_PUSH_PROMISE, 0x01, 0x00 };

	expect_request_stream_frame_closes_connection(frame, sizeof(frame), H3_FRAME_UNEXPECTED);
}

/* The server offers no dynamic table, so a field section must not refer to it
 * (RFC 9204 Sections 2.2.3 and 4.5.1.1).
 */
ZTEST(server_h3_tests, test_h3_dynamic_table_reference_is_connection_error)
{
	static const uint8_t frame[] = {
		H3_FRAME_HEADERS, 0x05,
		0x00,                            /* Required Insert Count = 0 */
		0x00,                            /* Delta Base = 0 */
		0xc0U | QPACK_STATIC_METHOD_GET,
		0xc0U | QPACK_STATIC_PATH_SLASH,
		0x80,                            /* indexed, dynamic table, index 0 */
	};

	expect_request_stream_frame_closes_connection(frame, sizeof(frame), H3_NO_CODE);
}

ZTEST(server_h3_tests, test_h3_required_insert_count_is_connection_error)
{
	static const uint8_t frame[] = {
		H3_FRAME_HEADERS, 0x04,
		0x01,                            /* Required Insert Count = 1 */
		0x00,                            /* Delta Base = 0 */
		0xc0U | QPACK_STATIC_METHOD_GET,
		0xc0U | QPACK_STATIC_PATH_SLASH,
	};

	expect_request_stream_frame_closes_connection(frame, sizeof(frame), H3_NO_CODE);
}

ZTEST_SUITE(server_h3_function_tests, NULL, NULL, NULL, NULL, NULL);
ZTEST_SUITE(server_h3_tests, NULL, http_server_h3_setup,
	    http_server_h3_before, http_server_h3_after, http_server_h3_teardown);

FS_LITTLEFS_DECLARE_DEFAULT_CONFIG(test_fs_storage);

#define TEST_FS_MNTP          "/lfs"
#define TEST_FS_FALLBACK_FILE "index.html"
#define TEST_FS_PAYLOAD       "<html>fallback</html>"

static struct fs_mount_t test_fs_mnt = {
	.type = FS_LITTLEFS,
	.fs_data = &test_fs_storage,
	.storage_dev = (void *)PARTITION_ID(storage_partition),
	.mnt_point = TEST_FS_MNTP,
};

static struct http_resource_detail_static_fs static_fs_fallback_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_STATIC_FS,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.fs_path = TEST_FS_MNTP,
	.fallback_file = TEST_FS_FALLBACK_FILE,
};

/* Neither path exists under TEST_FS_MNTP */
HTTP_RESOURCE_DEFINE(static_fs_route_resource, test_http_service, "/route",
		     &static_fs_fallback_detail);
HTTP_RESOURCE_DEFINE(static_fs_asset_resource, test_http_service, "/missing.js",
		     &static_fs_fallback_detail);

static void setup_fallback_file(void)
{
	struct fs_file_t file;
	ssize_t written;
	int ret;

	ret = fs_mount(&test_fs_mnt);
	zassert_true(ret == 0 || ret == -EBUSY, "Failed to mount fs (%d)", ret);

	fs_file_t_init(&file);
	ret = fs_open(&file, TEST_FS_MNTP "/" TEST_FS_FALLBACK_FILE,
		      FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
	zassert_ok(ret, "Failed to create fallback file (%d)", ret);

	written = fs_write(&file, TEST_FS_PAYLOAD, strlen(TEST_FS_PAYLOAD));
	zassert_equal(written, strlen(TEST_FS_PAYLOAD), "Failed to write fallback file");

	ret = fs_close(&file);
	zassert_ok(ret, "Failed to close fallback file (%d)", ret);
}

static int send_get(const char *path)
{
	uint8_t request[64];
	size_t request_len;
	int stream_fd;

	stream_fd = open_client_stream(QUIC_STREAM_BIDIRECTIONAL);
	request_len = build_headers_frame(request, HTTP_GET, path);
	send_all(stream_fd, request, request_len);

	return stream_fd;
}

/* Checks the status only, a 404 is followed by an empty DATA frame */
static void expect_response_status(int stream_fd, enum http_status expected_status)
{
	uint8_t response[MAX_RESPONSE_SIZE];
	size_t offset = 0;
	size_t response_len;
	uint64_t frame_type;
	uint64_t frame_len;

	response_len = read_stream_to_eof(stream_fd, response, sizeof(response));
	zassert_true(response_len > 0, "Empty H3 response");

	offset += h3_decode_varint(response + offset, response_len - offset, &frame_type);
	zassert_equal(frame_type, H3_FRAME_HEADERS, "Expected HEADERS frame");

	offset += h3_decode_varint(response + offset, response_len - offset, &frame_len);
	zassert_true(offset + frame_len <= response_len, "HEADERS frame exceeds buffer");
	zassert_equal(h3_decode_response_status(response + offset, frame_len), expected_status,
		      "Unexpected HTTP/3 response status");
}

static void close_stream(int stream_fd)
{
	int ret;

	ret = zsock_close(stream_fd);
	zassert_ok(ret, "Failed to close stream (%d)", errno);
	untrack_stream_fd(stream_fd);
}

/* A missing path without an extension gets the fallback file, a missing path with
 * an extension still gets 404.
 */
ZTEST(server_h3_tests, test_h3_static_fs_fallback_file)
{
	int stream_fd;

	setup_fallback_file();
	start_h3_session(false);

	stream_fd = send_get("/route");
	expect_get_response(stream_fd, TEST_FS_PAYLOAD);
	close_stream(stream_fd);

	stream_fd = send_get("/missing.js");
	expect_response_status(stream_fd, HTTP_404_NOT_FOUND);
	close_stream(stream_fd);
}
