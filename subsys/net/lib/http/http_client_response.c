/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <strings.h>

#include <zephyr/logging/log.h>
#include <zephyr/net/net_log.h>

#include "headers/client_internal.h"

LOG_MODULE_DECLARE(net_http_client_mp, CONFIG_NET_HTTP_LOG_LEVEL);

static bool name_is(const char *name, size_t name_len, const char *other)
{
	size_t len = strlen(other);

	return name_len == len && strncasecmp(name, other, len) == 0;
}

static void copy_value(char *dst, size_t dst_size, const char *value, size_t value_len)
{
	size_t copy = MIN(value_len, dst_size - 1);

	memcpy(dst, value, copy);
	dst[copy] = '\0';
}

static bool all_digits(const char *value, size_t value_len)
{
	for (size_t i = 0; i < value_len; i++) {
		if (value[i] < '0' || value[i] > '9') {
			return false;
		}
	}

	return true;
}

/* Parse an unsigned decimal number. Returns false on a non-digit or when the
 * value does not fit a size_t.
 */
static bool parse_decimal(const char *value, size_t value_len, size_t *result)
{
	size_t acc = 0;

	for (size_t i = 0; i < value_len; i++) {
		size_t digit;

		if (value[i] < '0' || value[i] > '9') {
			return false;
		}

		digit = (size_t)(value[i] - '0');
		if (acc > (SIZE_MAX - digit) / 10U) {
			return false;
		}

		acc = acc * 10U + digit;
	}

	*result = acc;

	return true;
}

/* A field as HTTP/2 and HTTP/3 allow it on the wire (RFC 9113,
 * Section 8.2.1, RFC 9114, Section 4.2): the name has no control characters,
 * space, uppercase or non-ASCII bytes and a colon only as the leading one of
 * a pseudo-header; the value has no NUL, CR or LF and neither starts nor
 * ends with a space or tab. Anything else is passed on to the application as
 * it is.
 */
static bool field_is_valid(const char *name, size_t name_len, const char *value,
			   size_t value_len)
{
	for (size_t i = 0; i < name_len; i++) {
		unsigned char c = (unsigned char)name[i];

		if (c <= 0x20U || c >= 0x7fU || (c >= 'A' && c <= 'Z') || (c == ':' && i > 0)) {
			return false;
		}
	}

	if (value_len > 0) {
		unsigned char first = (unsigned char)value[0];
		unsigned char last = (unsigned char)value[value_len - 1];

		if (first == ' ' || first == '\t' || last == ' ' || last == '\t') {
			return false;
		}
	}

	for (size_t i = 0; i < value_len; i++) {
		unsigned char c = (unsigned char)value[i];

		if (c == 0x00U || c == '\n' || c == '\r') {
			return false;
		}
	}

	return true;
}

void http_client_response_fields_reset(struct http_client_stream *stream)
{
	stream->response.headers = NULL;
	stream->response.header_count = 0;
	stream->rx_state.headers_str_top = sizeof(stream->headers_buf);
}

void http_client_response_block_begin(struct http_client_stream *stream)
{
	struct http_client_response *resp = &stream->response;

	http_client_response_fields_reset(stream);
	stream->rx_state.status_seen = false;
	stream->rx_state.regular_field_seen = false;

	if (!stream->headers_received) {
		/* Nothing of an interim response carries over into the next
		 * one.
		 */
		resp->status_code = 0;
		resp->content_type[0] = '\0';
		resp->content_encoding[0] = '\0';
		resp->content_len = 0;
		resp->content_len_present = false;
	}
}

void http_client_response_content_field(struct http_client_stream *stream, const char *name,
					size_t name_len, const char *value, size_t value_len)
{
	struct http_client_response *resp = &stream->response;

	if (name_is(name, name_len, "content-type")) {
		copy_value(resp->content_type, sizeof(resp->content_type), value, value_len);
	} else if (name_is(name, name_len, "content-encoding")) {
		copy_value(resp->content_encoding, sizeof(resp->content_encoding), value,
			   value_len);
	}
}

int http_client_response_field(struct http_client_stream *stream, const char *name,
			       size_t name_len, const char *value, size_t value_len)
{
	struct http_client_response *resp = &stream->response;
	struct http_client_response_state *state = &stream->rx_state;
	size_t status;

	if (name_len == 0) {
		NET_ERR("Empty header field name");
		return -EBADMSG;
	}

	if (!field_is_valid(name, name_len, value, value_len)) {
		NET_ERR("Malformed header field");
		return -EBADMSG;
	}

	if (name[0] == ':') {
		/* The only valid response pseudo-header is :status, once and
		 * ahead of the regular fields (RFC 9113, Sections 8.3 and
		 * 8.3.2, RFC 9114, Sections 4.3 and 4.3.2), and trailers
		 * carry none.
		 */
		if (stream->headers_received) {
			NET_ERR("Pseudo-header in trailers");
			return -EBADMSG;
		}

		if (state->regular_field_seen) {
			NET_ERR("Pseudo-header after a regular field");
			return -EBADMSG;
		}

		if (name_is(name, name_len, ":status")) {
			if (state->status_seen) {
				NET_ERR("Duplicate :status");
				return -EBADMSG;
			}

			/* Always three digits. */
			if (value_len != 3 || !all_digits(value, 3)) {
				NET_ERR("Invalid :status value");
				return -EBADMSG;
			}

			(void)parse_decimal(value, value_len, &status);
			resp->status_code = (uint16_t)status;
			state->status_seen = true;
			return 0;
		}

		NET_ERR("Unexpected response pseudo-header");
		return -EBADMSG;
	}

	state->regular_field_seen = true;

	/* Connection-specific fields have no place here (RFC 9113,
	 * Section 8.2.2, RFC 9114, Section 4.2).
	 */
	if (http_client_field_is_connection_specific(name, name_len) ||
	    name_is(name, name_len, "te")) {
		NET_ERR("Connection-specific header field");
		return -EBADMSG;
	}

	http_client_response_content_field(stream, name, name_len, value, value_len);

	if (name_is(name, name_len, "content-length")) {
		size_t content_len;

		/* A framing field has no place in trailers (RFC 9110, Section 6.5.1). */
		if (stream->headers_received) {
			NET_ERR("content-length in trailers");
			return -EBADMSG;
		}

		if (value_len == 0 || !parse_decimal(value, value_len, &content_len)) {
			NET_ERR("Invalid content-length value");
			return -EBADMSG;
		}

		/* A repeat may only say the same (RFC 9110, Section 8.6). */
		if (resp->content_len_present && content_len != resp->content_len) {
			NET_ERR("Conflicting content-length values");
			return -EBADMSG;
		}

		resp->content_len = content_len;
		resp->content_len_present = true;
	}

	return 0;
}

int http_client_response_field_store(struct http_client_stream *stream, const char *name,
				     size_t name_len, const char *value, size_t value_len)
{
	struct http_client_response *resp = &stream->response;
	struct http_client_response_state *state = &stream->rx_state;
	struct http_client_header *entries = (struct http_client_header *)stream->headers_buf;
	char *buf = (char *)stream->headers_buf;
	size_t array_bytes;
	size_t str_bytes;
	size_t name_off;
	size_t value_off;

	if (name_len == 0 || name[0] == ':') {
		/* Not a regular header field. */
		return 0;
	}

	array_bytes = (resp->header_count + 1) * sizeof(struct http_client_header);
	str_bytes = name_len + 1 + value_len + 1;

	if (state->headers_str_top < str_bytes ||
	    state->headers_str_top - str_bytes < array_bytes) {
		return -ENOMEM;
	}

	value_off = state->headers_str_top - (value_len + 1);
	name_off = value_off - (name_len + 1);
	state->headers_str_top = name_off;

	memcpy(buf + name_off, name, name_len);
	buf[name_off + name_len] = '\0';
	memcpy(buf + value_off, value, value_len);
	buf[value_off + value_len] = '\0';

	entries[resp->header_count].name = buf + name_off;
	entries[resp->header_count].value = buf + value_off;
	resp->header_count++;
	resp->headers = entries;

	return 0;
}

bool http_client_response_without_content(const struct http_client_stream *stream)
{
	return (stream->request != NULL && stream->request->method == HTTP_HEAD) ||
	       stream->response.status_code == 204 || stream->response.status_code == 304;
}

bool http_client_response_body_length_ok(const struct http_client_stream *stream, bool final)
{
	const struct http_client_response *resp = &stream->response;
	size_t received = stream->rx_state.body_received;

	if (!resp->content_len_present || http_client_response_without_content(stream)) {
		return true;
	}

	return final ? (received == resp->content_len) : (received <= resp->content_len);
}
