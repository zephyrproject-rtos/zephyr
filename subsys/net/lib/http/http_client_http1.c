/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/client_multiprotocol.h>
#include <zephyr/net/http/parser.h>
#include <zephyr/net/net_log.h>
#include <zephyr/sys/util.h>

#include "headers/client_internal.h"

LOG_MODULE_DECLARE(net_http_client_mp, CONFIG_NET_HTTP_LOG_LEVEL);

#define HTTP1_VERSION_STR " HTTP/1.1"
#define HTTP1_CRLF "\r\n"
#define HTTP1_LAST_CHUNK "0\r\n\r\n"

/* Chunk size in hexadecimal and its line end. */
#define HTTP1_CHUNK_HEADER_SIZE (2 * sizeof(size_t) + sizeof(HTTP1_CRLF))

/* The request head is collected in the session TX buffer and sent whenever
 * the buffer fills up, so neither the head nor a field of it is bounded by
 * the buffer size.
 */
struct http1_tx {
	/* Client the request is sent on. */
	struct http_client *client;
	/* Bytes collected in the TX buffer and not sent yet. */
	size_t len;
	/* Value of the content-length in the request fields, if any. */
	size_t length;
	/* Part of the request is on the wire. */
	bool sent;
	/* A send failed, so the request is cut short. */
	bool send_failed;
	/* The request fields carry a content-length. */
	bool has_length;
	/* The request fields ask to close the connection. */
	bool close;
};

/* What the parser callbacks of one http_parser_execute() call share. The
 * field pointers refer to the data being parsed.
 */
struct http1_rx {
	/* Client the response arrives on. */
	struct http_client *client;
	/* Transaction the response belongs to. */
	struct http_client_stream *stream;
	/* Data being parsed, which the fields are edited in. */
	char *data;
	/* Name of the field being parsed, NULL when none. */
	char *name;
	/* Length of the name. */
	size_t name_len;
	/* Value of the field being parsed, NULL until it starts. */
	char *value;
	/* Length of the value. */
	size_t value_len;
	/* Negative errno the transaction is to be aborted with. */
	int err;
	/* The final response is complete. */
	bool complete;
	/* The connection can carry another request after the response. */
	bool keep_alive;
	/* The response switched the connection to another protocol. */
	bool upgraded;
};

static int http1_send(struct http_client *client, const uint8_t *data, size_t len)
{
	return client->transport_ops->send(client, NULL, data, len, false);
}

/* The transaction the connection carries, if any. Must be called with the
 * client lock held.
 */
static struct http_client_stream *http1_active_stream(struct http_client *client)
{
	ARRAY_FOR_EACH(client->session.streams, i) {
		struct http_client_stream *stream = &client->session.streams[i];

		if (stream->is_used && !stream->completed) {
			return stream;
		}
	}

	return NULL;
}

/* TX */

static int http1_tx_flush(struct http1_tx *tx)
{
	int ret;

	if (tx->len == 0) {
		return 0;
	}

	ret = http1_send(tx->client, tx->client->session.tx_buf, tx->len);
	if (ret < 0) {
		tx->send_failed = true;
		return ret;
	}

	tx->sent = true;
	tx->len = 0;

	return 0;
}

static int http1_tx_write(struct http1_tx *tx, const char *data, size_t len)
{
	uint8_t *buf = tx->client->session.tx_buf;
	size_t buflen = sizeof(tx->client->session.tx_buf);

	while (len > 0) {
		size_t copy = MIN(len, buflen - tx->len);

		memcpy(buf + tx->len, data, copy);
		tx->len += copy;
		data += copy;
		len -= copy;

		if (tx->len == buflen) {
			int ret = http1_tx_flush(tx);

			if (ret < 0) {
				return ret;
			}
		}
	}

	return 0;
}

static int http1_tx_field(struct http1_tx *tx, const char *name, const char *value)
{
	int ret;

	ret = http1_tx_write(tx, name, strlen(name));
	if (ret < 0) {
		return ret;
	}

	ret = http1_tx_write(tx, ": ", 2);
	if (ret < 0) {
		return ret;
	}

	ret = http1_tx_write(tx, value, strlen(value));
	if (ret < 0) {
		return ret;
	}

	return http1_tx_write(tx, HTTP1_CRLF, sizeof(HTTP1_CRLF) - 1);
}

/* Whether a comma-separated list of tokens holds the given one. */
static bool http1_list_has_token(const char *list, const char *token)
{
	size_t token_len = strlen(token);

	while (*list != '\0') {
		size_t len;

		list += strspn(list, " \t,");
		len = strcspn(list, " \t,");

		if (len == token_len && strncasecmp(list, token, len) == 0) {
			return true;
		}

		list += len;
	}

	return false;
}

static int http1_add_field(const char *name, const char *value, void *user_data)
{
	struct http1_tx *tx = user_data;

	/* The message framing is up to this layer, and a switch to another
	 * protocol is asked for through the request, not a field of it.
	 */
	if (strcmp(name, "transfer-encoding") == 0 || strcmp(name, "upgrade") == 0) {
		NET_DBG("Request header %s dropped", name);
		return 0;
	}

	if (strcmp(name, "content-length") == 0) {
		char *end;

		if (tx->has_length) {
			NET_ERR("Repeated request content-length");
			return -EINVAL;
		}

		errno = 0;
		tx->length = strtoul(value, &end, 10);
		if (value[0] < '0' || value[0] > '9' || *end != '\0' || errno != 0) {
			NET_ERR("Invalid request content-length");
			return -EINVAL;
		}

		tx->has_length = true;
	}

	if (strcmp(name, "connection") == 0 && http1_list_has_token(value, "close")) {
		tx->close = true;
	}

	return http1_tx_field(tx, name, value);
}

/* The protocols to switch to are tokens, with a version after a slash and
 * commas in between (RFC 9110, Section 7.8). Enough of that is checked to
 * keep the field in its line.
 */
static bool http1_upgrade_is_valid(const char *upgrade)
{
	if (upgrade[0] == '\0') {
		return false;
	}

	for (; *upgrade != '\0'; upgrade++) {
		unsigned char c = (unsigned char)*upgrade;

		if (c < ' ' || c > '~') {
			return false;
		}
	}

	return true;
}

/* Whether a request without content says so with a content-length of 0
 * (RFC 9110, Section 8.6).
 */
static bool http1_method_expects_content(enum http_method method)
{
	return method == HTTP_POST || method == HTTP_PUT || method == HTTP_PATCH;
}

static int http1_send_head(struct http1_tx *tx, struct http_client_stream *stream,
			   const struct http_client_request *req, bool end_stream, bool *chunked)
{
	char buf[HTTP_CLIENT_REQUEST_FIELD_MAX_LEN];
	struct http_client_request_line line;
	int ret;

	if (req->upgrade != NULL && !http1_upgrade_is_valid(req->upgrade)) {
		NET_ERR("Invalid protocol to switch to");
		return -EINVAL;
	}

	ret = http_client_request_line_get(tx->client, req, buf, sizeof(buf), &line);
	if (ret < 0) {
		return ret;
	}

	ret = http1_tx_write(tx, line.method, strlen(line.method));
	if (ret < 0) {
		return ret;
	}

	ret = http1_tx_write(tx, " ", 1);
	if (ret < 0) {
		return ret;
	}

	ret = http1_tx_write(tx, line.path, strlen(line.path));
	if (ret < 0) {
		return ret;
	}

	ret = http1_tx_write(tx, HTTP1_VERSION_STR HTTP1_CRLF,
			     sizeof(HTTP1_VERSION_STR HTTP1_CRLF) - 1);
	if (ret < 0) {
		return ret;
	}

	ret = http1_tx_field(tx, "host", line.authority);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_request_fields_foreach(tx->client, stream, false, http1_add_field, tx);
	if (ret < 0) {
		return ret;
	}

	if (end_stream && tx->has_length && tx->length != 0) {
		NET_ERR("Request content-length without a body");
		return -EMSGSIZE;
	}

	if (req->upgrade != NULL) {
		ret = http1_tx_field(tx, "connection", "upgrade");
		if (ret < 0) {
			return ret;
		}

		ret = http1_tx_field(tx, "upgrade", req->upgrade);
		if (ret < 0) {
			return ret;
		}
	}

	if (!tx->has_length && !end_stream) {
		/* A body of a length not known up front. */
		*chunked = true;

		ret = http1_tx_field(tx, "transfer-encoding", "chunked");
		if (ret < 0) {
			return ret;
		}
	}

	if (!tx->has_length && end_stream && http1_method_expects_content(req->method)) {
		ret = http1_tx_field(tx, "content-length", "0");
		if (ret < 0) {
			return ret;
		}
	}

	return http1_tx_write(tx, HTTP1_CRLF, sizeof(HTTP1_CRLF) - 1);
}

static int http1_client_stream_send_headers(struct http_client *client,
					    struct http_client_stream *stream,
					    const struct http_client_request *req, bool end_stream)
{
	struct http1_tx tx = {
		.client = client,
	};
	bool chunked = false;
	int ret;

	http_client_tx_acquire(client);
	k_mutex_lock(&client->lock, K_FOREVER);

	if (stream->completed) {
		/* Ended meanwhile, with the session. */
		ret = (stream->result < 0) ? stream->result : -ECONNABORTED;
		http_client_tx_release(client);
		return ret;
	}

	k_mutex_unlock(&client->lock);

	ret = http1_send_head(&tx, stream, req, end_stream, &chunked);
	if (ret < 0) {
		goto out;
	}

	/* Noted before the last of the head goes out, as the response may be
	 * there before the send returns.
	 */
	k_mutex_lock(&client->lock, K_FOREVER);
	stream->proto.http1.chunked = chunked;
	stream->proto.http1.has_length = tx.has_length;
	stream->proto.http1.body_left = tx.length;
	stream->proto.http1.close = tx.close;
	stream->proto.http1.upgrade = (req->upgrade != NULL);
	stream->proto.http1.request_sent = end_stream;
	k_mutex_unlock(&client->lock);

	ret = http1_tx_flush(&tx);

out:
	k_mutex_lock(&client->lock, K_FOREVER);

	if (ret < 0 && (tx.sent || tx.send_failed) &&
	    client->session.state == HTTP_CLIENT_SESSION_OPEN) {
		/* Part of the request may be on the wire, and nothing but the
		 * rest of it could follow: the connection is of no use any
		 * more.
		 */
		NET_ERR("Request cut short (%d), closing the connection", ret);
		http_client_stream_set_complete(client, stream, ret);
		http_client_session_terminate(client, -ECONNABORTED, false);
	}

	http_client_tx_release(client);

	if (ret < 0) {
		NET_ERR("Failed to send HTTP/1.1 request head, err %d", ret);
	}

	return ret;
}

/* Send a piece of the request body. With the chunked transfer coding the
 * framing is put together in the session TX buffer, along with the data if it
 * fits. Data that does not fit goes out on its own, and the line end of its
 * chunk with whatever is sent next.
 */
static int http1_send_body(struct http_client *client, struct http_client_stream *stream,
			   const uint8_t *data, size_t len, bool end_stream)
{
	struct http1_client_stream *http1 = &stream->proto.http1;
	uint8_t *buf = client->session.tx_buf;
	size_t buflen = sizeof(client->session.tx_buf);
	size_t pos = 0;
	int ret;

	BUILD_ASSERT(sizeof(client->session.tx_buf) >=
		     HTTP1_CHUNK_HEADER_SIZE + 2 * sizeof(HTTP1_CRLF) + sizeof(HTTP1_LAST_CHUNK));

	if (!http1->chunked) {
		if (http1->has_length) {
			/* Anything but the announced length would be taken
			 * for a part of the next request, or leave the server
			 * waiting.
			 */
			if (len > http1->body_left || (end_stream && len < http1->body_left)) {
				NET_ERR("Request body does not match its content-length");
				return -EMSGSIZE;
			}

			http1->body_left -= len;
		}

		return (len > 0) ? http1_send(client, data, len) : 0;
	}

	if (http1->chunk_open) {
		memcpy(buf, HTTP1_CRLF, sizeof(HTTP1_CRLF) - 1);
		pos = sizeof(HTTP1_CRLF) - 1;
		http1->chunk_open = false;
	}

	if (len > 0) {
		ret = snprintk((char *)buf + pos, buflen - pos, "%zx" HTTP1_CRLF, len);
		if (ret < 0 || ret >= buflen - pos) {
			return -ENOBUFS;
		}

		pos += ret;

		if (len + sizeof(HTTP1_CRLF HTTP1_LAST_CHUNK) - 1 <= buflen - pos) {
			memcpy(buf + pos, data, len);
			pos += len;
			memcpy(buf + pos, HTTP1_CRLF, sizeof(HTTP1_CRLF) - 1);
			pos += sizeof(HTTP1_CRLF) - 1;
		} else {
			ret = http1_send(client, buf, pos);
			if (ret < 0) {
				return ret;
			}

			ret = http1_send(client, data, len);
			if (ret < 0) {
				return ret;
			}

			if (!end_stream) {
				http1->chunk_open = true;
				return 0;
			}

			memcpy(buf, HTTP1_CRLF, sizeof(HTTP1_CRLF) - 1);
			pos = sizeof(HTTP1_CRLF) - 1;
		}
	}

	if (end_stream) {
		memcpy(buf + pos, HTTP1_LAST_CHUNK, sizeof(HTTP1_LAST_CHUNK) - 1);
		pos += sizeof(HTTP1_LAST_CHUNK) - 1;
	}

	return (pos > 0) ? http1_send(client, buf, pos) : 0;
}

static int http1_client_stream_send_data(struct http_client *client,
					 struct http_client_stream *stream, const uint8_t *data,
					 size_t len, bool end_stream)
{
	int ret;

	if (len > 0 && data == NULL) {
		return -EINVAL;
	}

	http_client_tx_acquire(client);
	k_mutex_lock(&client->lock, K_FOREVER);

	if (stream->completed) {
		/* The response is complete, which closed the connection as
		 * the request was not, or the session ended.
		 */
		ret = (stream->result < 0) ? stream->result : -EALREADY;
		http_client_tx_release(client);
		return ret;
	}

	/* Noted before the data goes out, as the response may be there before
	 * the send returns.
	 */
	stream->proto.http1.request_sent = end_stream;

	k_mutex_unlock(&client->lock);

	ret = http1_send_body(client, stream, data, len, end_stream);

	k_mutex_lock(&client->lock, K_FOREVER);

	if (ret < 0 && client->session.state == HTTP_CLIENT_SESSION_OPEN) {
		NET_ERR("Send failed (%d), closing the connection", ret);
		http_client_session_terminate(client, ret, false);
	}

	http_client_tx_release(client);

	return ret;
}

/* RX */

/* The length of the complete lines at the start of the data, up to and
 * including the empty line that ends a header or trailer section. A line
 * counts as complete once the start of the next one is there as well, which
 * tells whether that one continues it (obs-fold, RFC 9112, Section 5.2). The
 * parser thus sees a field in one piece.
 */
static size_t http1_lines_len(const uint8_t *data, size_t len)
{
	size_t lines = 0;
	size_t pos = 0;

	while (pos < len) {
		const uint8_t *lf = memchr(data + pos, '\n', len - pos);
		size_t end;

		if (lf == NULL) {
			break;
		}

		end = (lf - data) + 1;

		if (pos == lines &&
		    (end - lines == 1 || (end - lines == 2 && data[lines] == '\r'))) {
			return end;
		}

		if (end == len) {
			break;
		}

		pos = end;

		if (data[end] != ' ' && data[end] != '\t') {
			lines = end;
		}
	}

	return lines;
}

/* Hand what is ready of the response to the application as an intermediate
 * chunk. A negative result aborts the transaction.
 */
static int http1_deliver(struct http1_rx *rx)
{
	int ret;

	ret = http_client_stream_deliver(rx->client, rx->stream, false);
	if (ret < 0) {
		rx->err = ret;
		return ret;
	}

	http_client_response_fields_reset(rx->stream);

	return 0;
}

/* Note a Transfer-Encoding field of the response. The parser only knows the
 * chunked transfer coding on its own and applied once, and any other one,
 * alone or along with it, is not decoded.
 */
static void http1_transfer_encoding_field(struct http1_rx *rx, const char *value)
{
	static const char name[] = "transfer-encoding";
	static const char chunked[] = "chunked";
	struct http1_client_parser *http1 = &rx->client->session.parser.http1;

	if (rx->name_len != sizeof(name) - 1 || memcmp(rx->name, name, rx->name_len) != 0) {
		return;
	}

	if (http1->transfer_encoding || rx->value_len != sizeof(chunked) - 1 ||
	    strncasecmp(value, chunked, rx->value_len) != 0) {
		http1->coding_unsupported = true;
	}

	http1->transfer_encoding = true;
}

/* Take the field the parser has reported in full. */
static int http1_field_done(struct http1_rx *rx)
{
	struct http_client_stream *stream = rx->stream;
	const char *value = (rx->value != NULL) ? rx->value : "";
	int ret;

	if (rx->name == NULL) {
		return 0;
	}

	/* Field names are case-insensitive, and are reported in lowercase as
	 * HTTP/2 and HTTP/3 carry them.
	 */
	for (size_t i = 0; i < rx->name_len; i++) {
		if (rx->name[i] >= 'A' && rx->name[i] <= 'Z') {
			rx->name[i] += 'a' - 'A';
		}
	}

	while (rx->value_len > 0 &&
	       (value[rx->value_len - 1] == ' ' || value[rx->value_len - 1] == '\t')) {
		rx->value_len--;
	}

	if (!stream->headers_received) {
		http_client_response_content_field(stream, rx->name, rx->name_len, value,
						   rx->value_len);
		http1_transfer_encoding_field(rx, value);
	}

	ret = 0;

	if (stream->request != NULL && !stream->request->skip_response_headers) {
		ret = http_client_response_field_store(stream, rx->name, rx->name_len, value,
						       rx->value_len);
		if (ret == -ENOMEM && stream->response.header_count > 0) {
			/* Buffer full: hand the fields kept so far to the
			 * application and start over.
			 */
			ret = http1_deliver(rx);
			if (ret < 0) {
				return ret;
			}

			ret = http_client_response_field_store(stream, rx->name, rx->name_len,
							       value, rx->value_len);
		}

		if (ret == -ENOMEM) {
			NET_ERR("Response header field too large");
			rx->err = -ENOBUFS;
			ret = -ENOBUFS;
		}
	}

	rx->name = NULL;
	rx->name_len = 0;
	rx->value = NULL;
	rx->value_len = 0;

	return ret;
}

/* The parser reports positions in the data it was given, which is the
 * receive buffer of the session and can be written to.
 */
static char *http1_rx_pos(const struct http1_rx *rx, const char *at)
{
	return rx->data + (at - rx->data);
}

static int http1_on_message_begin(struct http_parser *parser)
{
	struct http1_rx *rx = parser->data;
	struct http1_client_parser *http1 = &rx->client->session.parser.http1;

	http_client_response_block_begin(rx->stream);
	http1->transfer_encoding = false;
	http1->coding_unsupported = false;

	return 0;
}

static int http1_on_header_field(struct http_parser *parser, const char *at, size_t length)
{
	struct http1_rx *rx = parser->data;

	if (rx->value != NULL) {
		int ret = http1_field_done(rx);

		if (ret < 0) {
			return ret;
		}
	}

	if (rx->name != NULL) {
		/* Never split, as the parser is fed complete lines. */
		rx->err = -EBADMSG;
		return -EBADMSG;
	}

	rx->name = http1_rx_pos(rx, at);
	rx->name_len = length;

	return 0;
}

static int http1_on_header_value(struct http_parser *parser, const char *at, size_t length)
{
	struct http1_rx *rx = parser->data;
	char *end;

	if (rx->name == NULL) {
		rx->err = -EBADMSG;
		return -EBADMSG;
	}

	if (rx->value == NULL) {
		rx->value = http1_rx_pos(rx, at);
		rx->value_len = length;
		return 0;
	}

	/* The next line of a folded value. It is joined to the value so far
	 * with a single space, over the line break in between.
	 */
	while (length > 0 && (*at == ' ' || *at == '\t')) {
		at++;
		length--;
	}

	while (rx->value_len > 0 && (rx->value[rx->value_len - 1] == ' ' ||
				     rx->value[rx->value_len - 1] == '\t')) {
		rx->value_len--;
	}

	end = rx->value + rx->value_len;
	*end = ' ';
	memmove(end + 1, at, length);
	rx->value_len += 1 + length;

	return 0;
}

static int http1_on_headers_complete(struct http_parser *parser)
{
	struct http1_rx *rx = parser->data;
	struct http_client_stream *stream = rx->stream;
	struct http_client_response *resp = &stream->response;
	struct http1_client_parser *http1 = &rx->client->session.parser.http1;
	bool no_content;
	int ret;

	ret = http1_field_done(rx);
	if (ret < 0) {
		return ret;
	}

	resp->status_code = parser->status_code;

	if (parser->status_code == HTTP_101_SWITCHING_PROTOCOLS) {
		/* The server may only switch when asked to, and once it has
		 * the whole request.
		 */
		if (!stream->proto.http1.upgrade || !stream->proto.http1.request_sent) {
			NET_ERR("Unexpected protocol switch");
			rx->err = -EPROTO;
			return -EPROTO;
		}

		/* The response ends here, and HTTP on the connection with it. */
		rx->upgraded = true;
		stream->headers_received = true;

		return 1;
	}

	/* The connection was not switched, so an upgrade the response offers
	 * does not end the message at its header section.
	 */
	parser->upgrade = 0U;

	if (parser->status_code < 200) {
		/* An interim response: the final one follows. */
		return (http1_deliver(rx) < 0) ? -ECANCELED : 0;
	}

	/* The parser decodes the chunked transfer coding when the field names
	 * nothing else, and in the form it knows.
	 */
	if ((http1->coding_unsupported ||
	     (http1->transfer_encoding && (parser->flags & F_CHUNKED) == 0U)) &&
	    !http_client_response_without_content(stream)) {
		NET_ERR("Unsupported transfer coding");
		rx->err = -ENOTSUP;
		return -ENOTSUP;
	}

	if ((parser->flags & F_CONTENTLENGTH) != 0U) {
		if (parser->content_length > SIZE_MAX) {
			NET_ERR("Invalid content-length value");
			rx->err = -EBADMSG;
			return -EBADMSG;
		}

		resp->content_len = (size_t)parser->content_length;
		resp->content_len_present = true;
	}

	no_content = http_client_response_without_content(stream) ||
		     ((parser->flags & F_CHUNKED) == 0U && resp->content_len_present &&
		      resp->content_len == 0);

	/* What follows the header section is the body, and after it trailers. */
	stream->headers_received = true;

	if (!no_content) {
		if (http1_deliver(rx) < 0) {
			return -ECANCELED;
		}

		http1->line_mode = false;
	}

	/* A response without content may still describe one, which the parser
	 * is not to wait for.
	 */
	return http_client_response_without_content(stream) ? 1 : 0;
}

static int http1_on_body(struct http_parser *parser, const char *at, size_t length)
{
	struct http1_rx *rx = parser->data;
	struct http_client_stream *stream = rx->stream;
	int ret;

	stream->rx_state.body_received += length;
	stream->response.body = (const uint8_t *)at;
	stream->response.body_len = length;

	ret = http_client_stream_deliver(rx->client, stream, false);
	if (ret < 0) {
		rx->err = ret;
	}

	return ret;
}

static int http1_on_chunk_header(struct http_parser *parser)
{
	struct http1_rx *rx = parser->data;

	if (parser->content_length == 0) {
		/* The last chunk: the trailer section follows, which is taken
		 * line by line again.
		 */
		rx->client->session.parser.http1.line_mode = true;
		http_parser_pause(parser, 1);
	}

	return 0;
}

static int http1_on_message_complete(struct http_parser *parser)
{
	struct http1_rx *rx = parser->data;
	int ret;

	if (parser->status_code < 200 && !rx->upgraded) {
		return 0;
	}

	ret = http1_field_done(rx);
	if (ret < 0) {
		return ret;
	}

	rx->complete = true;
	rx->keep_alive = (http_should_keep_alive(parser) != 0);

	/* An HTTP/1.0 message with a transfer coding may not be framed the
	 * way it says, so nothing follows it (RFC 9112, Section 6.1).
	 */
	if (rx->client->session.parser.http1.transfer_encoding && parser->http_major == 1U &&
	    parser->http_minor == 0U) {
		rx->keep_alive = false;
	}

	/* Whatever follows is not part of this response. */
	http_parser_pause(parser, 1);

	return 0;
}

static const struct http_parser_settings http1_parser_settings = {
	.on_message_begin = http1_on_message_begin,
	.on_header_field = http1_on_header_field,
	.on_header_value = http1_on_header_value,
	.on_headers_complete = http1_on_headers_complete,
	.on_body = http1_on_body,
	.on_chunk_header = http1_on_chunk_header,
	.on_message_complete = http1_on_message_complete,
};

static void http1_parser_reset(struct http1_client_parser *http1)
{
	http_parser_init(&http1->parser, HTTP_RESPONSE);
	http1->line_mode = true;
}

/* Run the parser over received data, or over the end of the connection when
 * there is none. Returns the number of bytes consumed or a negative errno to
 * end the session with; an aborted transaction ends the session here.
 */
static int http1_parse(struct http_client *client, struct http_client_stream *stream,
		       uint8_t *data, size_t len)
{
	struct http1_client_parser *http1 = &client->session.parser.http1;
	struct http_parser *parser = &http1->parser;
	struct http1_rx rx = {
		.client = client,
		.stream = stream,
		.data = (char *)data,
	};
	size_t parsed;
	bool keep;

	parser->data = &rx;
	parsed = http_parser_execute(parser, &http1_parser_settings, (const char *)data, len);
	parser->data = NULL;

	if (rx.err == 0 && parser->http_errno == HPE_OK) {
		/* The field the data ended with, complete as the lines are. */
		(void)http1_field_done(&rx);
	}

	if (rx.err < 0) {
		/* The response is left unfinished, so nothing else can be
		 * read from the connection.
		 */
		http1->closing = true;
		http_client_stream_set_complete(client, stream, rx.err);
		http_client_session_terminate(client, -ECONNABORTED, false);
		return len;
	}

	if (parser->http_errno == HPE_PAUSED) {
		http_parser_pause(parser, 0);
	} else if (parser->http_errno != HPE_OK) {
		NET_ERR("Malformed response: %s",
			http_errno_description((enum http_errno)parser->http_errno));
		return -EBADMSG;
	}

	if (!rx.complete) {
		return parsed;
	}

	if (rx.upgraded) {
		NET_DBG("Connection switched to another protocol");
		http1_parser_reset(http1);
		http_client_session_upgraded(client, data + parsed);

		/* The stream may be released in here. */
		(void)http_client_stream_deliver(client, stream, true);

		return parsed;
	}

	/* The connection takes another request when both messages say so and
	 * the request was sent completely.
	 */
	keep = rx.keep_alive && stream->proto.http1.request_sent && !stream->proto.http1.close;

	http1_parser_reset(http1);

	if (!keep) {
		http1->closing = true;
	}

	/* The stream may be released in here. */
	(void)http_client_stream_deliver(client, stream, true);

	if (!keep) {
		NET_DBG("Connection not reusable, closing");
		http_client_session_terminate(client, 0, false);
	}

	return parsed;
}

static int http1_client_process_data(struct http_client *client, void *transport_stream,
				     uint8_t *data, size_t len, bool end_stream)
{
	struct http1_client_parser *http1 = &client->session.parser.http1;
	struct http_client_stream *stream = http1_active_stream(client);

	ARG_UNUSED(transport_stream);
	ARG_UNUSED(end_stream);

	if (stream == NULL) {
		if (http1->closing) {
			/* The rest of a response that was given up on. */
			return len;
		}

		NET_ERR("Data received with no request in flight");
		return -EPROTO;
	}

	if (http1->line_mode) {
		len = http1_lines_len(data, len);
		if (len == 0) {
			return -EAGAIN;
		}
	}

	return http1_parse(client, stream, data, len);
}

static int http1_client_transport_closed(struct http_client *client)
{
	struct http_client_stream *stream = http1_active_stream(client);
	int ret;

	if (stream == NULL) {
		NET_DBG("Connection closed by the server");
		return 0;
	}

	if (client->session.rx_data_len > 0) {
		/* Closed within a line. */
		return -ENOTCONN;
	}

	/* The end of the connection may be the end of the response. */
	ret = http1_parse(client, stream, NULL, 0);
	if (ret < 0) {
		return -ENOTCONN;
	}

	return (http1_active_stream(client) == NULL) ? 0 : -ENOTCONN;
}

/* Session and streams */

static int http1_client_session_open(struct http_client *client)
{
	struct http1_client_parser *http1 = &client->session.parser.http1;

	http1_parser_reset(http1);
	http1->closing = false;

	return 0;
}

static int http1_client_stream_open(struct http_client *client,
				    struct http_client_stream *stream)
{
	struct http1_client_parser *http1 = &client->session.parser.http1;

	if (http1->closing) {
		NET_DBG("Connection is being closed, no new requests");
		return -ESHUTDOWN;
	}

	/* One request at a time: requests are not pipelined. */
	ARRAY_FOR_EACH(client->session.streams, i) {
		const struct http_client_stream *other = &client->session.streams[i];

		if (other != stream && other->is_used && !other->completed) {
			NET_ERR("A request is already in flight");
			return -EBUSY;
		}
	}

	memset(&stream->proto.http1, 0, sizeof(stream->proto.http1));

	return 0;
}

static int http1_client_stream_close(struct http_client *client,
				     struct http_client_stream *stream)
{
	struct http1_client_parser *http1 = &client->session.parser.http1;

	ARG_UNUSED(stream);

	if (http1->closing && client->session.state == HTTP_CLIENT_SESSION_OPEN) {
		http_client_session_terminate(client, -ECONNABORTED, false);
	}

	return 0;
}

/* A transaction cannot be given up on its own: what is left of its response
 * would be taken for the next one. The connection is closed instead, once the
 * stream is.
 */
static int http1_client_stream_reset(struct http_client *client,
				     struct http_client_stream *stream)
{
	ARG_UNUSED(stream);

	client->session.parser.http1.closing = true;

	return 0;
}

static const struct http_client_ops http1_client_ops = {
	.session_open = http1_client_session_open,
	.stream_open = http1_client_stream_open,
	.stream_close = http1_client_stream_close,
	.stream_reset = http1_client_stream_reset,
	.stream_send_headers = http1_client_stream_send_headers,
	.stream_send_data = http1_client_stream_send_data,
	.process_data = http1_client_process_data,
	.transport_closed = http1_client_transport_closed,
};

const struct http_client_ops *http_client_get_http1_ops(void)
{
	return &http1_client_ops;
}
