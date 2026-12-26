/*
 * Copyright (c) 2023, Emna Rekik
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* Required for strnlen() */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/service.h>
#include <zephyr/net/http/server.h>

LOG_MODULE_DECLARE(net_http_server, CONFIG_NET_HTTP_SERVER_LOG_LEVEL);

#include "headers/server_internal.h"

#define TEMP_BUF_LEN 64

static const char not_found_response[] = "HTTP/1.1 404 Not Found\r\n"
					 "Content-Length: 9\r\n\r\n"
					 "Not Found";
static const char not_allowed_response[] = "HTTP/1.1 405 Method Not Allowed\r\n"
					   "Content-Length: 18\r\n\r\n"
					   "Method Not Allowed";
static const char conflict_response[] = "HTTP/1.1 409 Conflict\r\n\r\n";

static const char final_chunk[] = "0\r\n\r\n";
static const char *crlf = &final_chunk[3];

#define ALT_SVC_HEADER_TEMPLATE "Alt-Svc: h3=\":%u\"; ma=%d\r\n"
#define ALT_SVC_HEADER_FINAL_TEMPLATE ALT_SVC_HEADER_TEMPLATE "\r\n"
#define ALT_SVC_HEADER_BUFFER_SIZE \
	sizeof("Alt-Svc: h3=\":65535\"; ma=-2147483648\r\n\r\n")

#if defined(CONFIG_HTTP_SERVER_TO_H3_UPGRADE_MAX_AGE_SECS)
#define HTTP_SERVER_TO_H3_UPGRADE_MAX_AGE_SECS CONFIG_HTTP_SERVER_TO_H3_UPGRADE_MAX_AGE_SECS
#else
#define HTTP_SERVER_TO_H3_UPGRADE_MAX_AGE_SECS 0
#endif

static bool http1_should_send_alt_svc(const struct http_client_ctx *client)
{
	enum http_h3_alt_svc_policy policy;
	const struct http_service_desc *svc = client->service;

	if (!IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
		return false;
	}

	if (svc == NULL || svc->port == NULL || svc->fd_h3 == NULL || *svc->fd_h3 < 0) {
		return false;
	}

	policy = svc->config == NULL ? HTTP_H3_ALT_SVC_DEFAULT :
				       svc->config->h3.alt_svc_policy;

	switch (policy) {
	case HTTP_H3_ALT_SVC_ENABLE:
		return true;
	case HTTP_H3_ALT_SVC_DISABLE:
		return false;
	case HTTP_H3_ALT_SVC_DEFAULT:
	default:
		return IS_ENABLED(CONFIG_HTTP_SERVER_TO_H3_UPGRADE);
	}
}

/* Returns the length of the Alt-Svc header written to buf, 0 if none is to be
 * sent, or a negative error code.
 */
static int http1_format_alt_svc_header(struct http_client_ctx *client, char *buf, size_t size,
				       bool end_headers)
{
	int len;

	if (!http1_should_send_alt_svc(client)) {
		return 0;
	}

	len = snprintk(buf, size,
		       end_headers ? ALT_SVC_HEADER_FINAL_TEMPLATE : ALT_SVC_HEADER_TEMPLATE,
		       *client->service->port, HTTP_SERVER_TO_H3_UPGRADE_MAX_AGE_SECS);
	if (len < 0 || len >= size) {
		LOG_ERR("Failed to format Alt-Svc header");
		return -ENOMEM;
	}

	return len;
}

static int http1_send_alt_svc_header(struct http_client_ctx *client, bool end_headers)
{
	char alt_svc[ALT_SVC_HEADER_BUFFER_SIZE];
	int len;

	len = http1_format_alt_svc_header(client, alt_svc, sizeof(alt_svc), end_headers);
	if (len <= 0) {
		return len;
	}

	return http_server_sendall(client, alt_svc, len);
}

static int http1_send_response_with_alt_svc(struct http_client_ctx *client,
					    const char *response, size_t len)
{
	int ret;

	if (!http1_should_send_alt_svc(client)) {
		return http_server_sendall(client, response, len);
	}

	if (len < 2U) {
		return -EINVAL;
	}

	ret = http_server_sendall(client, response, len - 2U);
	if (ret < 0) {
		return ret;
	}

	return http1_send_alt_svc_header(client, true);
}

static bool is_client_http10(const struct http_client_ctx *client)
{
	return ((client->parser.http_major == 1) && (client->parser.http_minor == 0));
}

static int send_http1_error_common(struct http_client_ctx *client,
				   const char *response, size_t len)
{
	int ret;

	ret = http_server_sendall(client, response, len);
	if (ret < 0) {
		LOG_DBG("Cannot write to socket (%d)", ret);
		return ret;
	}

	client->http1_headers_sent = true;

	return 0;
}

static int send_http1_404(struct http_client_ctx *client)
{
	return send_http1_error_common(client, not_found_response,
				       sizeof(not_found_response) - 1);
}

static int send_http1_405(struct http_client_ctx *client)
{
	return send_http1_error_common(client, not_allowed_response,
				       sizeof(not_allowed_response) - 1);
}

static int send_http1_409(struct http_client_ctx *client)
{
	return send_http1_error_common(client, conflict_response,
				       sizeof(conflict_response) - 1);
}

static void send_http1_500(struct http_client_ctx *client, int error_code)
{
#define HTTP_500_RESPONSE_TEMPLATE			\
	"HTTP/1.1 500 Internal Server Error\r\n"	\
	"Content-Type: text/plain\r\n"			\
	"Content-Length: %d\r\n\r\n"			\
	"Internal Server Error%s%s\r\n"
#define MAX_ERROR_DESC_LEN 32

	/* Placeholder for the error description. */
	char error_str[] = "xxx";
	char http_response[sizeof(HTTP_500_RESPONSE_TEMPLATE) +
			   sizeof("xx") + /* Content-Length */
			   MAX_ERROR_DESC_LEN + 1]; /* For the error description */
	const char *error_desc;
	const char *desc_separator;
	int desc_len;

	if (IS_ENABLED(CONFIG_HTTP_SERVER_REPORT_FAILURE_REASON)) {
		/* Try to fetch error description, fallback to error number if
		 * not available
		 */
		error_desc = strerror(error_code);
		if (strlen(error_desc) == 0) {
			/* Cast error value to uint8_t to avoid truncation warnings. */
			(void)snprintk(error_str, sizeof(error_str), "%u",
				       (uint8_t)error_code);
			error_desc = error_str;
		}
		desc_separator = ": ";
		desc_len = MIN(MAX_ERROR_DESC_LEN, strlen(error_desc));
		desc_len += 2; /* For ": " */
	} else {
		error_desc = "";
		desc_separator = "";
		desc_len = 0;
	}

	(void)snprintk(http_response, sizeof(http_response),
		       HTTP_500_RESPONSE_TEMPLATE,
		       (int)sizeof("Internal Server Error\r\n") - 1 + desc_len,
		       desc_separator, error_desc);
	(void)http_server_sendall(client, http_response, strlen(http_response));
}

static int handle_http1_static_resource(
	struct http_resource_detail_static *static_detail,
	struct http_client_ctx *client)
{
#define RESPONSE_TEMPLATE			\
	"HTTP/1.1 200 OK\r\n"			\
	"%s%s\r\n"				\
	"Content-Length: %d\r\n"

	/* Add couple of bytes to total response */
	char http_response[sizeof(RESPONSE_TEMPLATE) +
			   sizeof("Content-Encoding: 01234567890123456789\r\n") +
			   sizeof("Content-Type: \r\n") + HTTP_SERVER_MAX_CONTENT_TYPE_LEN +
			   sizeof("xxxx") +
			   sizeof("\r\n")];
	const char *data;
	int len;
	int ret;

	if (client->method != HTTP_GET) {
		return send_http1_405(client);
	}

	data = static_detail->static_data;
	len = static_detail->static_data_len;

	if (static_detail->common.content_encoding != NULL &&
	    static_detail->common.content_encoding[0] != '\0') {
		snprintk(http_response, sizeof(http_response),
			 RESPONSE_TEMPLATE "Content-Encoding: %s\r\n\r\n",
			 "Content-Type: ",
			 static_detail->common.content_type == NULL ?
			 "text/html" : static_detail->common.content_type,
			 len, static_detail->common.content_encoding);
	} else {
		snprintk(http_response, sizeof(http_response),
			 RESPONSE_TEMPLATE "\r\n",
			 "Content-Type: ",
			 static_detail->common.content_type == NULL ?
			 "text/html" : static_detail->common.content_type,
			 len);
	}

	ret = http1_send_response_with_alt_svc(client, http_response, strlen(http_response));
	if (ret < 0) {
		return ret;
	}

	client->http1_headers_sent = true;

	ret = http_server_sendall(client, data, len);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

#define RESPONSE_TEMPLATE_DYNAMIC			\
	"HTTP/1.1 200 OK\r\n"				\
	"%s%s\r\n\r\n"

#define SEND_RESPONSE(_template, _content_type)	({			\
	char http_response[sizeof(_template) +				\
			   sizeof("Content-Type: \r\n") +		\
			   HTTP_SERVER_MAX_CONTENT_TYPE_LEN +		\
			   sizeof("xxxx") +				\
			   sizeof("\r\n")];				\
	snprintk(http_response, sizeof(http_response),			\
		 _template,						\
		 "Content-Type: ",					\
		 _content_type == NULL ?				\
		 "text/html" : _content_type);				\
	ret = http_server_sendall(client, http_response,		\
				  strnlen(http_response,		\
					  sizeof(http_response) - 1));	\
	ret; })

#define RESPONSE_TEMPLATE_DYNAMIC_PART1                                                            \
	"HTTP/1.1 %d %s\r\n"                                                                       \
	"Transfer-Encoding: chunked\r\n"
#define RESPONSE_TEMPLATE_DYNAMIC_HTTP_10_COMPATIBLE "HTTP/1.1 %d %s\r\n"

static const char *http_status_str(enum http_status status)
{
#if defined(CONFIG_HTTP_SERVER_COMPLETE_STATUS_PHRASES)
	switch (status) {
	case HTTP_200_OK:
		return "OK";
	case HTTP_201_CREATED:
		return "Created";
	case HTTP_204_NO_CONTENT:
		return "No Content";
	case HTTP_400_BAD_REQUEST:
		return "Bad Request";
	case HTTP_401_UNAUTHORIZED:
		return "Unauthorized";
	case HTTP_403_FORBIDDEN:
		return "Forbidden";
	case HTTP_404_NOT_FOUND:
		return "Not Found";
	case HTTP_405_METHOD_NOT_ALLOWED:
		return "Method Not Allowed";
	case HTTP_500_INTERNAL_SERVER_ERROR:
		return "Internal Server Error";
	default:
		return "";
	}
#endif
	return "";
}

#if defined(CONFIG_HTTP_SERVER_COMPLETE_STATUS_PHRASES)
#define REASON_PHRASE_MAX_LENGTH sizeof("Internal Server Error")
#else
#define REASON_PHRASE_MAX_LENGTH 0
#endif

#define RESPONSE_TEMPLATE_SIZE_HTTP10                                                              \
	(sizeof(RESPONSE_TEMPLATE_DYNAMIC_HTTP_10_COMPATIBLE) + REASON_PHRASE_MAX_LENGTH)
#define RESPONSE_TEMPLATE_SIZE_DYNAMIC                                                             \
	(sizeof(RESPONSE_TEMPLATE_DYNAMIC_PART1) + sizeof("xxx") + REASON_PHRASE_MAX_LENGTH)

#define MAX_RESPONSE_TEMPLATE_SIZE                                                                 \
	MAX(RESPONSE_TEMPLATE_SIZE_HTTP10, RESPONSE_TEMPLATE_SIZE_DYNAMIC)

/* Size of the buffer a response header block is assembled in. A header block
 * that does not fit is sent in several parts.
 */
#define HTTP1_HEADER_BUF_SIZE 128

BUILD_ASSERT(HTTP1_HEADER_BUF_SIZE >= MAX_RESPONSE_TEMPLATE_SIZE,
	     "Header buffer must hold the response status line");

struct http1_header_buf {
	char data[HTTP1_HEADER_BUF_SIZE];
	size_t len;
};

static int http1_header_flush(struct http_client_ctx *client, struct http1_header_buf *buf)
{
	int ret = 0;

	if (buf->len > 0) {
		ret = http_server_sendall(client, buf->data, buf->len);
		buf->len = 0;
	}

	return ret;
}

/* Append a string to the header block. If it does not fit in the space left,
 * the block assembled so far is sent first, and a string longer than the whole
 * buffer is sent on its own.
 */
static int http1_header_append(struct http_client_ctx *client, struct http1_header_buf *buf,
			       const char *str, size_t len)
{
	int ret;

	if (len > sizeof(buf->data) - buf->len) {
		ret = http1_header_flush(client, buf);
		if (ret < 0) {
			return ret;
		}

		if (len > sizeof(buf->data)) {
			return http_server_sendall(client, str, len);
		}
	}

	memcpy(&buf->data[buf->len], str, len);
	buf->len += len;

	return 0;
}

/* Append a "name: value" header line to the header block */
static int http1_header_append_field(struct http_client_ctx *client, struct http1_header_buf *buf,
				     const char *name, const char *value)
{
	const char *const parts[] = {name, ": ", value, crlf};
	int ret;

	ARRAY_FOR_EACH(parts, i) {
		ret = http1_header_append(client, buf, parts[i], strlen(parts[i]));
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/* Assemble the response header block in buf. It is normally left there for the
 * caller to send together with the first chunk of the body.
 */
static int http1_add_headers(struct http_client_ctx *client, struct http1_header_buf *buf,
			     enum http_status status, const struct http_header *headers,
			     size_t header_count,
			     struct http_resource_detail_dynamic *dynamic_detail)
{
	int ret;
	bool content_type_sent = false;
	bool content_length_allowed;
	bool chunked;
	char alt_svc[ALT_SVC_HEADER_BUFFER_SIZE];
	const char *header_template;

	if (status < HTTP_100_CONTINUE || status > HTTP_511_NETWORK_AUTHENTICATION_REQUIRED) {
		LOG_DBG("Invalid HTTP status code: %d", status);
		return -EINVAL;
	}

	if (headers == NULL && header_count > 0) {
		LOG_DBG("NULL headers, but count is > 0");
		return -EINVAL;
	}

	chunked = !is_client_http10(client) && !client->http1_no_body;
	header_template = chunked ? RESPONSE_TEMPLATE_DYNAMIC_PART1
				  : RESPONSE_TEMPLATE_DYNAMIC_HTTP_10_COMPATIBLE;

	/* Content-Length is not allowed with Transfer-Encoding (RFC 9112, section 6.2),
	 * nor in a 1xx or 204 response (RFC 9110, section 8.6).
	 */
	content_length_allowed = !chunked && status >= HTTP_200_OK && status != HTTP_204_NO_CONTENT;

	/* Response code and transfer encoding, the buffer is still empty here. The
	 * status line keeps the space after the code when the reason phrase is empty,
	 * see RFC 9112, section 4.
	 */
	snprintk(buf->data, sizeof(buf->data), header_template, status, http_status_str(status));
	buf->len = strnlen(buf->data, sizeof(buf->data) - 1);

	ret = http1_format_alt_svc_header(client, alt_svc, sizeof(alt_svc), false);
	if (ret > 0) {
		ret = http1_header_append(client, buf, alt_svc, ret);
	}

	if (ret < 0) {
		return ret;
	}

	/* User-defined headers */
	for (size_t i = 0; i < header_count; i++) {
		const struct http_header *hdr = &headers[i];

		if (strcasecmp(hdr->name, "Transfer-Encoding") == 0) {
			LOG_DBG("Application is not permitted to change Transfer-Encoding header");
			return -EACCES;
		}

		if (!content_length_allowed && strcasecmp(hdr->name, "Content-Length") == 0) {
			LOG_WRN("Content-Length not allowed in this response, dropping it");
			continue;
		}

		if (strcasecmp(hdr->name, "Content-Type") == 0) {
			content_type_sent = true;
		}

		ret = http1_header_append_field(client, buf, hdr->name, hdr->value);
		if (ret < 0) {
			LOG_DBG("Failed to send HTTP header");
			return ret;
		}
	}

	/* Content-Type header, unless the application already provided it */
	if (!content_type_sent) {
		const char *content_type = NULL;

		if (dynamic_detail != NULL) {
			content_type = dynamic_detail->common.content_type;
		}

		ret = http1_header_append_field(client, buf, "Content-Type",
						content_type == NULL ? "text/html" : content_type);
		if (ret < 0) {
			LOG_DBG("Failed to send Content-Type");
			return ret;
		}
	}

	/* End of headers */
	return http1_header_append(client, buf, crlf, 2);
}

/* Send the response headers if not sent yet, the chunk of body data in rsp, and
 * the terminating chunk once the response is final.
 */
static int http1_dynamic_response(struct http_client_ctx *client, struct http_response_ctx *rsp,
				  enum http_transaction_status status,
				  struct http_resource_detail_dynamic *dynamic_detail)
{
	struct http1_header_buf header_buf = {.len = 0};
	struct net_iovec iov[5];
	size_t iovlen = 0;
	char tmp[TEMP_BUF_LEN];
	int ret;

	if (client->http1_headers_sent && (rsp->header_count > 0 || rsp->status != 0)) {
		LOG_WRN("Already sent headers, dropping new headers and/or response code");
	}

	/* Build headers and response code if not already sent */
	if (!client->http1_headers_sent) {
		/* Use '200 OK' status if not specified by application */
		if (rsp->status == 0) {
			rsp->status = 200;
		}

		/* These responses end with the header section, see RFC 9112, section 6.3 */
		client->http1_no_body = rsp->status == HTTP_204_NO_CONTENT ||
					rsp->status == HTTP_304_NOT_MODIFIED;

		ret = http1_add_headers(client, &header_buf, rsp->status, rsp->headers,
					rsp->header_count, dynamic_detail);
		if (ret < 0) {
			return ret;
		}

		client->http1_headers_sent = true;
	}

	/* Pass the header block, the chunk of body data and the terminating chunk
	 * to the socket in one call, so that a socket able to gather them can send
	 * them together.
	 */
	if (header_buf.len > 0) {
		iov[iovlen++] =
			(struct net_iovec){.iov_base = header_buf.data, .iov_len = header_buf.len};
	}

	if (client->http1_no_body && rsp->body != NULL && rsp->body_len > 0) {
		LOG_WRN("Response status does not allow a body, dropping body data");
	}

	/* Send body data if provided */
	if (rsp->body != NULL && rsp->body_len > 0 && !client->http1_no_body) {

		/* Check if the client expects HTTP/1.0 compatible response */
		if (!is_client_http10(client)) {
			/* Use Transfer-Encoding: chunked */
			ret = snprintk(tmp, sizeof(tmp), "%zx\r\n", rsp->body_len);
			iov[iovlen++] = (struct net_iovec){.iov_base = tmp, .iov_len = ret};
		}

		iov[iovlen++] =
			(struct net_iovec){.iov_base = (void *)rsp->body, .iov_len = rsp->body_len};

		if (!is_client_http10(client)) {
			/* Use Transfer-Encoding: chunked */
			iov[iovlen++] = (struct net_iovec){.iov_base = (void *)crlf, .iov_len = 2};
		}
	}

	/* HTTP/1.0 client and a response without body do not expect the terminating chunk */
	if (http_response_is_final(rsp, status) && !is_client_http10(client) &&
	    !client->http1_no_body) {
		iov[iovlen++] = (struct net_iovec){.iov_base = (void *)final_chunk,
						   .iov_len = sizeof(final_chunk) - 1};
	}

	if (iovlen == 0) {
		return 0;
	}

	return http_server_sendall_iov(client, iov, iovlen);
}

static int dynamic_get_del_opts_req(struct http_resource_detail_dynamic *dynamic_detail,
				    struct http_client_ctx *client)
{
	int ret, len;
	char *ptr;
	enum http_transaction_status status;
	struct http_request_ctx request_ctx;
	struct http_response_ctx response_ctx;

	/* Start of GET params */
	ptr = &client->url_buffer[http_server_path_len_without_query(client->url_buffer)];
	len = strlen(ptr);
	status = HTTP_SERVER_REQUEST_DATA_FINAL;

	do {
		memset(&response_ctx, 0, sizeof(response_ctx));
		populate_request_ctx(&request_ctx, ptr, len, &client->header_capture_ctx);

		ret = dynamic_detail->cb(client, status, &request_ctx, &response_ctx,
					 dynamic_detail->user_data);
		if (ret < 0) {
			return ret;
		}

		ret = http1_dynamic_response(client, &response_ctx, status, dynamic_detail);
		if (ret < 0) {
			return ret;
		}

		/* URL params are passed in the first cb only */
		len = 0;
	} while (!http_response_is_final(&response_ctx, status));

	ret = dynamic_detail->cb(client, HTTP_SERVER_TRANSACTION_COMPLETE, &request_ctx,
				 &response_ctx, dynamic_detail->user_data);
	if (ret < 0) {
		return ret;
	}

	dynamic_detail->holder = NULL;

	return 0;
}

static int dynamic_post_put_req(struct http_resource_detail_dynamic *dynamic_detail,
				struct http_client_ctx *client)
{
	int ret;
	char *ptr = client->cursor;
	enum http_transaction_status status;
	struct http_request_ctx request_ctx;
	struct http_response_ctx response_ctx;
	bool response_provided;

	if (ptr == NULL) {
		return -ENOENT;
	}

	if (client->parser_state == HTTP1_MESSAGE_COMPLETE_STATE) {
		status = HTTP_SERVER_REQUEST_DATA_FINAL;
	} else {
		status = HTTP_SERVER_REQUEST_DATA_MORE;
	}

	memset(&response_ctx, 0, sizeof(response_ctx));
	populate_request_ctx(&request_ctx, ptr, client->data_len, &client->header_capture_ctx);

	ret = dynamic_detail->cb(client, status, &request_ctx, &response_ctx,
				 dynamic_detail->user_data);
	if (ret < 0) {
		return ret;
	}

	/* Only send request headers in first callback to application. This is not strictly
	 * necessary for http1, but is done for consistency with the http2 behaviour.
	 */
	client->header_capture_ctx.status = HTTP_HEADER_STATUS_NONE;

	/* For POST the application might not send a response until all data has been received.
	 * Don't send a default response until the application has had a chance to respond.
	 */
	response_provided = http_response_is_provided(&response_ctx);
	if (response_provided) {
		ret = http1_dynamic_response(client, &response_ctx, status, dynamic_detail);
		if (ret < 0) {
			return ret;
		}
	}

	/* Once all data is transferred to application, repeat cb until response is complete */
	while (!http_response_is_final(&response_ctx, status) &&
	       status == HTTP_SERVER_REQUEST_DATA_FINAL) {
		memset(&response_ctx, 0, sizeof(response_ctx));
		populate_request_ctx(&request_ctx, ptr, 0, &client->header_capture_ctx);

		ret = dynamic_detail->cb(client, status, &request_ctx, &response_ctx,
					 dynamic_detail->user_data);
		if (ret < 0) {
			return ret;
		}

		ret = http1_dynamic_response(client, &response_ctx, status, dynamic_detail);
		if (ret < 0) {
			return ret;
		}
	}

	/* At end of message, ensure response is sent and terminated. A response
	 * provided above is already terminated, as the loop only ends on a final
	 * response.
	 */
	if (client->parser_state == HTTP1_MESSAGE_COMPLETE_STATE) {
		if (!response_provided) {
			/* Default response if no headers were sent yet, otherwise
			 * only the terminating chunk.
			 */
			memset(&response_ctx, 0, sizeof(response_ctx));
			response_ctx.final_chunk = true;
			ret = http1_dynamic_response(client, &response_ctx, status, dynamic_detail);
			if (ret < 0) {
				return ret;
			}
		}

		ret = dynamic_detail->cb(client, HTTP_SERVER_TRANSACTION_COMPLETE, &request_ctx,
					 &response_ctx, dynamic_detail->user_data);
		if (ret < 0) {
			return ret;
		}

		dynamic_detail->holder = NULL;
	}

	return 0;
}

#if defined(CONFIG_FILE_SYSTEM)

int handle_http1_static_fs_resource(struct http_resource_detail_static_fs *static_fs_detail,
				    struct http_client_ctx *client)
{
#define RESPONSE_TEMPLATE_STATIC_FS                                                                \
	"HTTP/1.1 200 OK\r\n"                                                                      \
	"Content-Length: %zd\r\n"                                                                  \
	"Content-Type: %s%s%s\r\n\r\n"
#define CONTENT_ENCODING_HEADER "\r\nContent-Encoding: "
/* Add couple of bytes to response template size to have space
 * for the content type and encoding
 */
#define STATIC_FS_RESPONSE_BASE_SIZE                                                               \
	sizeof(RESPONSE_TEMPLATE_STATIC_FS) + HTTP_SERVER_MAX_CONTENT_TYPE_LEN +                   \
		sizeof("Content-Length: 01234567890123456789\r\n")
#define CONTENT_ENCODING_HEADER_SIZE                                                               \
	sizeof(CONTENT_ENCODING_HEADER) + HTTP_COMPRESSION_MAX_STRING_LEN + sizeof("\r\n")
/* Calculate the minimum size required for the headers */
#define STATIC_FS_RESPONSE_SIZE                                                                    \
	COND_CODE_1(                                                                               \
		IS_ENABLED(CONFIG_HTTP_SERVER_COMPRESSION),                                        \
		(STATIC_FS_RESPONSE_BASE_SIZE + CONTENT_ENCODING_HEADER_SIZE),                     \
		(STATIC_FS_RESPONSE_BASE_SIZE))
#if CONFIG_HTTP_SERVER_STATIC_FS_RESPONSE_SIZE > 0
BUILD_ASSERT(CONFIG_HTTP_SERVER_STATIC_FS_RESPONSE_SIZE >= STATIC_FS_RESPONSE_SIZE,
			"CONFIG_HTTP_SERVER_STATIC_FS_RESPONSE_SIZE must be at least "
			"large enough to hold HTTP headers");
#undef STATIC_FS_RESPONSE_SIZE
#define STATIC_FS_RESPONSE_SIZE CONFIG_HTTP_SERVER_STATIC_FS_RESPONSE_SIZE
#endif

	enum http_compression chosen_compression = 0;
	int len;
	int remaining;
	int ret;
	size_t file_size;
	struct fs_file_t file;
	char fname[HTTP_SERVER_MAX_URL_LENGTH];
	char content_type[HTTP_SERVER_MAX_CONTENT_TYPE_LEN] = "text/html";
	char http_response[STATIC_FS_RESPONSE_SIZE];

	if (client->method != HTTP_GET) {
		return send_http1_405(client);
	}

	/* get filename and content-type from url */
#ifdef CONFIG_HTTP_SERVER_COMPRESSION
	ret = http_server_find_static_fs_file(static_fs_detail, client->url_buffer, fname,
					      sizeof(fname), content_type, sizeof(content_type),
					      &file_size, client->supported_compression,
					      &chosen_compression);
#else
	ret = http_server_find_static_fs_file(static_fs_detail, client->url_buffer, fname,
					      sizeof(fname), content_type, sizeof(content_type),
					      &file_size, 0, NULL);
#endif /* CONFIG_HTTP_SERVER_COMPRESSION */
	if (ret < 0) {
		LOG_ERR("fs_stat %s: %d", fname, ret);
		return send_http1_404(client);
	}
	fs_file_t_init(&file);
	ret = fs_open(&file, fname, FS_O_READ);
	if (ret < 0) {
		LOG_ERR("fs_open %s: %d", fname, ret);
		if (ret < 0) {
			return ret;
		}
	}

	LOG_DBG("found %s, file size: %zu", fname, file_size);

	/* send HTTP header */
	if (IS_ENABLED(CONFIG_HTTP_SERVER_COMPRESSION) &&
	    http_compression_text(chosen_compression)[0] != 0) {
		len = snprintk(http_response, sizeof(http_response), RESPONSE_TEMPLATE_STATIC_FS,
			       file_size, content_type, CONTENT_ENCODING_HEADER,
			       http_compression_text(chosen_compression));
	} else {
		len = snprintk(http_response, sizeof(http_response), RESPONSE_TEMPLATE_STATIC_FS,
			       file_size, content_type, "", "");
	}

	ret = http1_send_response_with_alt_svc(client, http_response, len);
	if (ret < 0) {
		goto close;
	}

	client->http1_headers_sent = true;

	/* read and send file */
	remaining = file_size;
	while (remaining > 0) {
		/* Never send more than the announced Content-Length, even if
		 * the file has grown since fs_stat().
		 */
		len = fs_read(&file, http_response,
			      MIN((size_t)remaining, sizeof(http_response)));
		if (len < 0) {
			LOG_ERR("Filesystem read error (%d)", len);
			ret = len;
			goto close;
		}

		if (len == 0) {
			LOG_ERR("File shorter than announced size (%d bytes left)", remaining);
			ret = -EIO;
			goto close;
		}

		ret = http_server_sendall(client, http_response, len);
		if (ret < 0) {
			goto close;
		}
		remaining -= len;
	}

close:
	/* close file */
	fs_close(&file);

	return ret;
}
#endif

static int handle_http1_dynamic_resource(
	struct http_resource_detail_dynamic *dynamic_detail,
	struct http_client_ctx *client)
{
	uint32_t user_method;
	int ret;

	if (dynamic_detail->cb == NULL) {
		return -ESRCH;
	}

	user_method = dynamic_detail->common.bitmask_of_supported_http_methods;

	if (!(BIT(client->method) & user_method)) {
		return send_http1_405(client);
	}

	if (dynamic_detail->holder != NULL && dynamic_detail->holder != client) {
		ret = send_http1_409(client);
		if (ret < 0) {
			return ret;
		}

		return enter_http_done_state(client);
	}

	dynamic_detail->holder = client;

	switch (client->method) {
	case HTTP_HEAD:
		if (user_method & BIT(HTTP_HEAD)) {
			ret = SEND_RESPONSE(RESPONSE_TEMPLATE_DYNAMIC,
					    dynamic_detail->common.content_type);
			if (ret < 0) {
				return ret;
			}

			client->http1_headers_sent = true;
			dynamic_detail->holder = NULL;

			return 0;
		}

	case HTTP_GET:
	case HTTP_DELETE:
	case HTTP_OPTIONS:
		/* For GET/DELETE/OPTIONS request, we do not pass any data to the app
		 * but let the app send data to the peer.
		 */
		if (user_method & BIT(client->method)) {
			return dynamic_get_del_opts_req(dynamic_detail, client);
		}

		goto not_supported;

	case HTTP_POST:
	case HTTP_PUT:
	case HTTP_PATCH:
		if (user_method & BIT(client->method)) {
			return dynamic_post_put_req(dynamic_detail, client);
		}

		goto not_supported;

not_supported:
	default:
		LOG_DBG("HTTP method %s (%d) not supported.",
			http_method_str(client->method),
			client->method);

		return -ENOTSUP;
	}

	return 0;
}

static void check_user_request_headers(struct http_header_capture_ctx *ctx, const char *buf)
{
	size_t header_len;
	char *dest = &ctx->buffer[ctx->cursor];
	size_t remaining = sizeof(ctx->buffer) - ctx->cursor;

	ctx->store_next_value = false;

	STRUCT_SECTION_FOREACH(http_header_name, header) {
		header_len = strlen(header->name);

		if (strcasecmp(buf, header->name) == 0) {
			if (ctx->count == ARRAY_SIZE(ctx->headers)) {
				LOG_DBG("Header '%s' dropped: not enough slots", header->name);
				ctx->status = HTTP_HEADER_STATUS_DROPPED;
				break;
			}

			if (remaining < header_len + 1) {
				LOG_DBG("Header '%s' dropped: buffer too small for name",
					header->name);
				ctx->status = HTTP_HEADER_STATUS_DROPPED;
				break;
			}

			memcpy(dest, header->name, header_len + 1);

			ctx->headers[ctx->count].name = dest;
			ctx->cursor += (header_len + 1);
			ctx->store_next_value = true;
			break;
		}
	}
}

static int on_header_field(struct http_parser *parser, const char *at,
			   size_t length)
{
	struct http_client_ctx *ctx = CONTAINER_OF(parser,
						   struct http_client_ctx,
						   parser);
	size_t offset = strnlen(ctx->header_buffer, sizeof(ctx->header_buffer));

	/* A header field ends the value of the previous header */
	ctx->http2_settings_next = false;

	if (offset + length > sizeof(ctx->header_buffer) - 1U) {
		LOG_DBG("Header %s too long (by %zu bytes)", "field",
			offset + length - sizeof(ctx->header_buffer) - 1U);
		ctx->header_buffer[0] = '\0';
	} else {
		memcpy(ctx->header_buffer + offset, at, length);
		offset += length;
		ctx->header_buffer[offset] = '\0';

		if (parser->state == s_header_value_discard_ws) {
			/* This means that the header field is fully parsed,
			 * and we can use it directly.
			 */
			if (IS_ENABLED(CONFIG_HTTP_SERVER_CAPTURE_HEADERS)) {
				check_user_request_headers(&ctx->header_capture_ctx,
							   ctx->header_buffer);
			}

			if (strcasecmp(ctx->header_buffer, "Upgrade") == 0) {
				ctx->has_upgrade_header = true;
			} else if (strcasecmp(ctx->header_buffer, "Sec-WebSocket-Key") == 0) {
				ctx->websocket_sec_key_next = true;
			} else if (strcasecmp(ctx->header_buffer,
					     "Sec-WebSocket-Protocol") == 0) {
				ctx->websocket_sec_protocol_next = true;
			} else if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) &&
				   strcasecmp(ctx->header_buffer, "HTTP2-Settings") == 0) {
				if (ctx->http2_settings_present) {
					ctx->http2_settings_invalid = true;
				}

				ctx->http2_settings_present = true;
				ctx->http2_settings_next = true;
			}
#ifdef CONFIG_HTTP_SERVER_COMPRESSION
			else if (strcasecmp(ctx->header_buffer, "Accept-Encoding") == 0) {
				ctx->accept_encoding_next = true;
			}
#endif /* CONFIG_HTTP_SERVER_COMPRESSION */

			ctx->header_buffer[0] = '\0';
		}
	}

	ctx->parser_state = HTTP1_RECEIVING_HEADER_STATE;

	return 0;
}

static void populate_user_request_header(struct http_header_capture_ctx *ctx, const char *buf)
{
	char *dest;
	size_t value_len;
	size_t remaining;

	if (ctx->store_next_value == false) {
		return;
	}

	ctx->store_next_value = false;
	value_len = strlen(buf);
	remaining = sizeof(ctx->buffer) - ctx->cursor;

	if (value_len + 1 >= remaining) {
		LOG_DBG("Header '%s' dropped: buffer too small for value",
			ctx->headers[ctx->count].name);
		ctx->status = HTTP_HEADER_STATUS_DROPPED;
		return;
	}

	dest = &ctx->buffer[ctx->cursor];
	memcpy(dest, buf, value_len + 1);
	ctx->cursor += (value_len + 1);

	ctx->headers[ctx->count].value = dest;
	ctx->count++;
}

#if defined(CONFIG_HTTP_SERVER_VERSION_2)
static bool is_ows(char c)
{
	return c == ' ' || c == '\t';
}
#endif

/* The HTTP2-Settings value is kept apart from header_buffer, which can be too
 * short for the settings a client sends. The value can arrive in pieces, and
 * the parser keeps its trailing whitespace. When the buffer is full, whitespace
 * that does not fit is dropped. Any value that follows it cannot fit either,
 * so the header is still rejected.
 */
static void store_http2_settings(struct http_client_ctx *ctx, const char *at, size_t length)
{
#if defined(CONFIG_HTTP_SERVER_VERSION_2)
	size_t room = sizeof(ctx->http2_settings) - ctx->http2_settings_len;
	size_t copy = MIN(length, room);

	for (size_t i = copy; i < length; i++) {
		if (!is_ows(at[i])) {
			LOG_DBG("HTTP2-Settings too long");
			ctx->http2_settings_invalid = true;
			return;
		}
	}

	memcpy(ctx->http2_settings + ctx->http2_settings_len, at, copy);
	ctx->http2_settings_len += (uint8_t)copy;
#else
	ARG_UNUSED(ctx);
	ARG_UNUSED(at);
	ARG_UNUSED(length);
#endif
}

/* A server must not upgrade to HTTP/2 unless the request has exactly one
 * HTTP2-Settings header (RFC 7540, Section 3.2.1). A request without a valid
 * one is served over HTTP/1.1, as a server may ignore an Upgrade.
 */
static void check_http2_upgrade_settings(struct http_client_ctx *ctx)
{
#if defined(CONFIG_HTTP_SERVER_VERSION_2)
	size_t len = ctx->http2_settings_len;
	int ret;

	if (!ctx->http2_settings_present || ctx->http2_settings_invalid) {
		LOG_DBG("No valid HTTP2-Settings, %s", "HTTP/2 upgrade ignored");
		ctx->http2_upgrade = false;
		return;
	}

	/* A field value excludes trailing whitespace (RFC 9110, Section 5.5) */
	while (len > 0U && is_ows(ctx->http2_settings[len - 1U])) {
		len--;
	}

	ret = http2_apply_upgrade_settings(ctx, ctx->http2_settings, len);
	if (ret < 0) {
		LOG_DBG("Invalid HTTP2-Settings, %s", "HTTP/2 upgrade ignored");
		ctx->http2_upgrade = false;
	}
#else
	ARG_UNUSED(ctx);
#endif
}

static int on_header_value(struct http_parser *parser,
			   const char *at, size_t length)
{
	struct http_client_ctx *ctx = CONTAINER_OF(parser,
						   struct http_client_ctx,
						   parser);
	size_t offset = strnlen(ctx->header_buffer, sizeof(ctx->header_buffer));

	if (ctx->http2_settings_next && !ctx->http2_settings_invalid) {
		store_http2_settings(ctx, at, length);
	}

	if (offset + length > sizeof(ctx->header_buffer) - 1U) {
		LOG_DBG("Header %s too long (by %zu bytes)", "value",
			offset + length - sizeof(ctx->header_buffer) - 1U);
		ctx->header_buffer[0] = '\0';

		if (IS_ENABLED(CONFIG_HTTP_SERVER_CAPTURE_HEADERS) &&
		    ctx->header_capture_ctx.store_next_value) {
			ctx->header_capture_ctx.store_next_value = false;
			ctx->header_capture_ctx.status = HTTP_HEADER_STATUS_DROPPED;
		}
	} else {
		memcpy(ctx->header_buffer + offset, at, length);
		offset += length;
		ctx->header_buffer[offset] = '\0';

		if (parser->state == s_header_almost_done) {
			if (IS_ENABLED(CONFIG_HTTP_SERVER_CAPTURE_HEADERS)) {
				populate_user_request_header(&ctx->header_capture_ctx,
							     ctx->header_buffer);
			}

			if (ctx->has_upgrade_header) {
				if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) &&
				    strcasecmp(ctx->header_buffer, "h2c") == 0) {
					ctx->http2_upgrade = true;
				} else if (strcasecmp(ctx->header_buffer, "websocket") == 0) {
					ctx->websocket_upgrade = true;
				}

				ctx->has_upgrade_header = false;
			}

			if (ctx->websocket_sec_key_next) {
#if defined(CONFIG_WEBSOCKET)
				if (offset >= sizeof(ctx->ws_sec_key)) {
					LOG_ERR("Sec-WebSocket-Key too long");
					return -EBADMSG;
				}
				memcpy(ctx->ws_sec_key, ctx->header_buffer, offset);
				ctx->ws_sec_key[offset] = '\0';
#endif
				ctx->websocket_sec_key_next = false;
			}

			if (ctx->websocket_sec_protocol_next) {
#if defined(CONFIG_WEBSOCKET)
				/* Select the first subprotocol in the
				 * client's comma-separated list. Per RFC
				 * 6455 the server picks one of the listed
				 * subprotocols and echoes it back; if the
				 * client list overflows our buffer, drop
				 * the header rather than truncate to a
				 * partial token.
				 */
				const char *comma = memchr(ctx->header_buffer,
							   ',', offset);
				size_t token_len = comma ?
					(size_t)(comma - (char *)ctx->header_buffer) :
					offset;

				while (token_len > 0 &&
				       (ctx->header_buffer[token_len - 1] == ' ' ||
					ctx->header_buffer[token_len - 1] == '\t')) {
					token_len--;
				}

				if (token_len >= sizeof(ctx->ws_sec_protocol)) {
					LOG_WRN("Sec-WebSocket-Protocol token too long, ignoring");
					ctx->ws_sec_protocol[0] = '\0';
				} else {
					memcpy(ctx->ws_sec_protocol,
					       ctx->header_buffer, token_len);
					ctx->ws_sec_protocol[token_len] = '\0';
				}
#endif
				ctx->websocket_sec_protocol_next = false;
			}
#ifdef CONFIG_HTTP_SERVER_COMPRESSION
			if (ctx->accept_encoding_next) {
				http_compression_parse_accept_encoding(ctx->header_buffer, offset,
								       &ctx->supported_compression);
				ctx->accept_encoding_next = false;
			}
#endif /* CONFIG_HTTP_SERVER_COMPRESSION */

			ctx->header_buffer[0] = '\0';
		}
	}

	return 0;
}

static int on_headers_complete(struct http_parser *parser)
{
	struct http_client_ctx *ctx = CONTAINER_OF(parser,
						   struct http_client_ctx,
						   parser);

	http_server_remove_dot_segments(ctx->url_buffer);
	ctx->parser_state = HTTP1_RECEIVED_HEADER_STATE;
	ctx->http2_settings_next = false;

	/* The settings apply only to an upgrade that is taken. Without
	 * "Connection: Upgrade", or in an HTTP/1.0 request, the request is
	 * served over HTTP/1 and its HTTP2-Settings are not applied.
	 */
	if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) && ctx->http2_upgrade &&
	    parser->upgrade != 0U && !is_client_http10(ctx)) {
		check_http2_upgrade_settings(ctx);
	}

	return 0;
}

static int on_url(struct http_parser *parser, const char *at, size_t length)
{
	struct http_client_ctx *ctx = CONTAINER_OF(parser,
						   struct http_client_ctx,
						   parser);
	size_t offset = strlen(ctx->url_buffer);

	ctx->parser_state = HTTP1_WAITING_HEADER_STATE;

	if (offset + length > sizeof(ctx->url_buffer) - 1) {
		LOG_DBG("URL too long to handle");
		return -EMSGSIZE;
	}

	memcpy(ctx->url_buffer + offset, at, length);
	offset += length;
	ctx->url_buffer[offset] = '\0';

	return 0;
}

static int on_body(struct http_parser *parser, const char *at, size_t length)
{
	struct http_client_ctx *ctx = CONTAINER_OF(parser,
						   struct http_client_ctx,
						   parser);
	size_t offset = (const unsigned char *)at - ctx->cursor;

	ctx->parser_state = HTTP1_RECEIVING_DATA_STATE;

	/* Chunked encoding puts framing between the chunks; gather their data in
	 * one block. The bytes overwritten have already been parsed.
	 */
	if (ctx->http1_frag_data_len == 0) {
		ctx->http1_frag_data_offset = offset;
	} else {
		memmove(ctx->cursor + ctx->http1_frag_data_offset + ctx->http1_frag_data_len,
			ctx->cursor + offset, length);
	}

	ctx->http1_frag_data_len += length;

	return 0;
}

static int on_message_complete(struct http_parser *parser)
{
	struct http_client_ctx *ctx = CONTAINER_OF(parser,
						   struct http_client_ctx,
						   parser);

	ctx->parser_state = HTTP1_MESSAGE_COMPLETE_STATE;

	return 0;
}

int enter_http1_request(struct http_client_ctx *client)
{
	client->server_state = HTTP_SERVER_REQUEST_STATE;

	http_parser_init(&client->parser, HTTP_REQUEST);
	http_parser_settings_init(&client->parser_settings);

	client->parser_settings.on_header_field = on_header_field;
	client->parser_settings.on_header_value = on_header_value;
	client->parser_settings.on_headers_complete = on_headers_complete;
	client->parser_settings.on_url = on_url;
	client->parser_settings.on_body = on_body;
	client->parser_settings.on_message_complete = on_message_complete;
	client->parser_state = HTTP1_INIT_HEADER_STATE;
	client->http1_headers_sent = false;
	client->http1_no_body = false;
	client->http2_settings_next = false;
	client->http2_settings_present = false;
	client->http2_settings_invalid = false;
	client->http2_settings_len = 0;

	if (IS_ENABLED(CONFIG_HTTP_SERVER_CAPTURE_HEADERS)) {
		client->header_capture_ctx.store_next_value = false;
	}

	memset(client->header_buffer, 0, sizeof(client->header_buffer));
	memset(client->url_buffer, 0, sizeof(client->url_buffer));

	return 0;
}

/* An accepted protocol upgrade receives every piece of the request body. */
static bool http1_upgrade_accepted(const struct http_client_ctx *client)
{
	int path_len;

	if (!client->has_upgrade_header || is_client_http10(client)) {
		return false;
	}

	if (IS_ENABLED(CONFIG_HTTP_SERVER_WEBSOCKET) && client->websocket_upgrade) {
		return get_resource_detail(client->service, client->url_buffer, &path_len,
					   true) != NULL;
	}

	return IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) && client->http2_upgrade;
}

int handle_http1_request(struct http_client_ctx *client)
{
	int ret, path_len = 0;
	struct http_resource_detail *detail;
	bool skip_headers = (client->parser_state < HTTP1_RECEIVING_DATA_STATE);
	size_t frag_skip_len;
	bool upgrade_accepted;
	size_t parsed;

	LOG_DBG("HTTP_SERVER_REQUEST");

	client->http1_frag_data_len = 0;

	parsed = http_parser_execute(&client->parser, &client->parser_settings,
				     client->cursor, client->data_len);

	if (parsed > client->data_len) {
		LOG_ERR("HTTP/1 parser error, too much data consumed");
		ret = -EBADMSG;
		goto error;
	}

	if (client->parser.http_errno != HPE_OK) {
		LOG_ERR("HTTP/1 parsing error, %d", client->parser.http_errno);
		ret = -EBADMSG;
		goto error;
	}

	if (client->parser_state < HTTP1_RECEIVED_HEADER_STATE) {
		client->cursor += parsed;
		client->data_len -= parsed;

		return 0;
	}

	client->method = client->parser.method;
	client->has_upgrade_header = client->parser.upgrade;

	if (skip_headers) {
		LOG_DBG("Requested URL: %s", client->url_buffer);
	}

	if (parsed < client->http1_frag_data_len) {
		ret = -EBADMSG;
		goto error;
	}

	/* Move the payload to the end of the parsed bytes and skip what precedes
	 * it: headers, chunk framing, or both.
	 */
	if (client->http1_frag_data_len > 0) {
		memmove(client->cursor + parsed - client->http1_frag_data_len,
			client->cursor + client->http1_frag_data_offset,
			client->http1_frag_data_len);
	}

	frag_skip_len = parsed - client->http1_frag_data_len;
	parsed -= frag_skip_len;

	client->cursor += frag_skip_len;
	client->data_len -= frag_skip_len;

	upgrade_accepted = http1_upgrade_accepted(client);

	/* The request body can arrive over several calls. Once a response has
	 * been sent, only an accepted protocol upgrade or a dynamic resource
	 * still receiving the body gets the rest of it. For any other resource
	 * the response is complete, and the rest of the body is discarded.
	 */
	if (client->http1_headers_sent && !upgrade_accepted) {
		detail = get_resource_detail(client->service, client->url_buffer, &path_len, false);
		if (detail == NULL || detail->type != HTTP_RESOURCE_TYPE_DYNAMIC ||
		    ((struct http_resource_detail_dynamic *)detail)->holder != client) {
			goto consume;
		}
	}

	/* An upgrade to a protocol that is not supported, and any Upgrade in an
	 * HTTP/1.0 request, is ignored, and the request is served over HTTP/1.
	 */
	if (client->has_upgrade_header && !is_client_http10(client)) {
		if (client->websocket_upgrade) {
			if (IS_ENABLED(CONFIG_HTTP_SERVER_WEBSOCKET)) {
				detail = get_resource_detail(client->service, client->url_buffer,
							     &path_len, true);
				if (detail == NULL) {
					goto not_found;
				}

				client->current_detail = detail;

				ret = handle_http1_to_websocket_upgrade(client);
				if (ret < 0) {
					goto error;
				}

				return 0;
			}
		}

		if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) && client->http2_upgrade) {
			ret = handle_http1_to_http2_upgrade(client);
			if (ret < 0) {
				goto error;
			}

			return 0;
		}
	}

	detail = get_resource_detail(client->service, client->url_buffer, &path_len, false);
	if (detail != NULL) {
		if (detail->type == HTTP_RESOURCE_TYPE_STATIC) {
			ret = handle_http1_static_resource(
				(struct http_resource_detail_static *)detail,
				client);
			if (ret < 0) {
				goto error;
			}
#if defined(CONFIG_FILE_SYSTEM)
		} else if (detail->type == HTTP_RESOURCE_TYPE_STATIC_FS) {
			ret = handle_http1_static_fs_resource(
				(struct http_resource_detail_static_fs *)detail, client);
			if (ret < 0) {
				goto error;
			}
#endif
		} else if (detail->type == HTTP_RESOURCE_TYPE_DYNAMIC) {
			ret = handle_http1_dynamic_resource(
				(struct http_resource_detail_dynamic *)detail,
				client);
			if (ret < 0) {
				goto error;
			}
		}
	} else {
not_found: ; /* Add extra semicolon to make clang to compile when using label */
		ret = send_http1_404(client);
		if (ret < 0) {
			goto error;
		}

		client->http1_headers_sent = true;
	}

consume:
	client->cursor += parsed;
	client->data_len -= parsed;

	if (client->parser_state == HTTP1_MESSAGE_COMPLETE_STATE) {
		/* FORCE CLOSE for HTTP/1.0 clients so they know the data is done */
		if (is_client_http10(client)) {
			LOG_DBG("HTTP/1.0 request complete, closing connection");
			enter_http_done_state(client);
		} else if ((client->parser.flags & F_CONNECTION_CLOSE) == 0) {
			/* Standard HTTP/1.1 Keep-Alive logic */
			LOG_DBG("Waiting for another request, client %p", client);
			client->server_state = HTTP_SERVER_PREFACE_STATE;
		} else {
			LOG_DBG("Connection closed, client %p", client);
			enter_http_done_state(client);
		}
	}

	return 0;

error:
	/* Best effort try to send HTTP 500 Internal Server Error response in
	 * case of errors. This can only be done however if we haven't sent
	 * response header elsewhere (i. e. can't send another reply if the
	 * error occurred amid resource processing), and if the client takes
	 * data (no send timeout).
	 */
	if (ret != -EAGAIN && !client->send_timed_out && !client->http1_headers_sent) {
		send_http1_500(client, -ret);
	}

	return ret;
}
