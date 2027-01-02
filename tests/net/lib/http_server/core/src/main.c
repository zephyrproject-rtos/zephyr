/*
 * Copyright (c) 2023, Emna Rekik
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "server_internal.h"

#include <string.h>
#include <strings.h>

#include <zephyr/net/http/service.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/websocket.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/ztest.h>

#define BUFFER_SIZE                    1024
#define SERVER_IPV4_ADDR               "127.0.0.1"
#define SERVER_PORT                    8080
#define TIMEOUT_S                      1

#define UPGRADE_STREAM_ID              1
#define TEST_STREAM_ID_1               3
#define TEST_STREAM_ID_2               5

#define TEST_DYNAMIC_POST_PAYLOAD "Test dynamic POST"
#define TEST_DYNAMIC_GET_PAYLOAD "Test dynamic GET"
#define TEST_STATIC_PAYLOAD "Hello, World!"
#define TEST_STATIC_FS_PAYLOAD "Hello, World from static file!"
#define TEST_LONG_HEADER_NAME "Test-Header-With-A-Name-Longer-Than-The-Response-Format-Buffer"
#define TEST_LONG_CONTENT_TYPE "application/vnd.zephyr.example-type+json"

/* Random base64 encoded data */
#define TEST_LONG_PAYLOAD_CHUNK_1                                                                  \
	"Z3479c2x8gXgzvDpvt4YuQePsvmsur1J1U+lLKzkyGCQgtWEysRjnO63iZvN/Zaag5YlliAkcaWi"             \
	"Alb8zI4SxK+JB3kfpkcAA6c8m2PfkP6D5+Vrcy9O6ituR8gb0tm8o9CwTeUhf8H6q2kB5BO1ZZxm"             \
	"G9c3VO9BLLTC8LMG8isyzB1wT+EB8YTv4YaNc9mXJmXNt3pycZ4Thg20rPfhZsvleIeUYZZQJArx"             \
	"ufSBYR4v6mAEm/qdFqIwe9k6dtJEfR5guFoAWbR4jMrJreshyvByrZSy+aP1S93Fvob9hNn6ouSc"
#define TEST_LONG_PAYLOAD_CHUNK_2                                                                  \
	"a0UIx0JKhFKvnM23kcavlMzwD+MerSiPUDYKSjtnjhhZmW3GonTpUWMEuDGZNkbrAZ3fbuWRbHi0"             \
	"1GufXYWGw/Jk6H6GV5WWWF9a71dng6gsH21zD1dqYIo46hofi4mfJ8Spo9a4Ch04ARNFSMhuLwYv"             \
	"eOprXUybMUiBVlTansXL2mdH2BgCPu4u65kIyAxcQpiXNGSJ3EjEIGIa"

static const char long_payload[] = TEST_LONG_PAYLOAD_CHUNK_1 TEST_LONG_PAYLOAD_CHUNK_2;
BUILD_ASSERT(sizeof(long_payload) - 1 > CONFIG_HTTP_SERVER_CLIENT_BUFFER_SIZE,
	     "long_payload should be longer than client buffer to test payload being sent to "
	     "application across multiple calls to dynamic resource callback");

/* Individual HTTP2 frames, used to compose requests.
 *
 * Headers and data frames can be composed based on a "real" request by copying the frame from a
 * wireshark capture (Copy --> ...as a hex stream) and formatting into a C array initializer using
 * xxd:
 *
 *   echo "<frame_as_hex_stream>" | xxd -r -p | xxd -i
 *
 * For example:
 *   $ echo "01234567" | xxd -r -p | xxd -i
 *     0x01, 0x23, 0x45, 0x67
 */
#define TEST_HTTP2_MAGIC \
	0x50, 0x52, 0x49, 0x20, 0x2a, 0x20, 0x48, 0x54, 0x54, 0x50, 0x2f, 0x32, \
	0x2e, 0x30, 0x0d, 0x0a, 0x0d, 0x0a, 0x53, 0x4d, 0x0d, 0x0a, 0x0d, 0x0a
#define TEST_HTTP2_SETTINGS \
	0x00, 0x00, 0x0c, 0x04, 0x00, 0x00, 0x00, 0x00,	0x00, \
	0x00, 0x03, 0x00, 0x00, 0x00, 0x64, 0x00, 0x04, 0x00, 0x00, 0xff, 0xff
#define TEST_HTTP2_SETTINGS_EMPTY \
	0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_SETTINGS_ACK \
	0x00, 0x00, 0x00, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_PING_PAYLOAD \
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08
#define TEST_HTTP2_PING \
	0x00, 0x00, 0x08, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, \
	TEST_HTTP2_PING_PAYLOAD
#define TEST_HTTP2_PING_ACK \
	0x00, 0x00, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, \
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_PING_SHORT \
	0x00, 0x00, 0x04, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, \
	0x01, 0x02, 0x03, 0x04
/* Frame type 0x20 is not defined, 0xfb neither. */
#define TEST_HTTP2_UNKNOWN_FRAME_HEADER \
	0x00, 0x00, 0x05, 0x20, 0xff, 0x00, 0x00, 0x00, TEST_STREAM_ID_1
#define TEST_HTTP2_UNKNOWN_FRAME_PAYLOAD_START \
	0x01, 0x02
#define TEST_HTTP2_UNKNOWN_FRAME_PAYLOAD_END \
	0x03, 0x04, 0x05
#define TEST_HTTP2_UNKNOWN_FRAME_EMPTY \
	0x00, 0x00, 0x00, 0xfb, 0x00, 0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_PUSH_PROMISE \
	0x00, 0x00, 0x04, 0x05, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x00, 0x00, 0x00, 0x02
#define TEST_BE32(value) \
	(((value) >> 24) & 0xffU), (((value) >> 16) & 0xffU), (((value) >> 8) & 0xffU), \
	((value) & 0xffU)
/* A SETTINGS frame with one setting */
#define TEST_HTTP2_SETTING(id, value) \
	0x00, 0x00, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, (id), TEST_BE32(value)
#define TEST_HTTP2_WINDOW_UPDATE(stream_id, increment) \
	0x00, 0x00, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00, (stream_id), TEST_BE32(increment)
/* Flow-control window limits of RFC 9113, Section 6.9 */
#define TEST_HTTP2_INITIAL_WINDOW 65535U
#define TEST_HTTP2_MAX_WINDOW     0x7fffffffU
#define TEST_HTTP2_GOAWAY \
	0x00, 0x00, 0x08, 0x07, 0x00, 0x00, 0x00, 0x00, \
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1 \
	0x00, 0x00, 0x21, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x82, 0x84, 0x86, 0x41, 0x8a, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xdc, \
	0x78, 0x0f, 0x03, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a, 0xaa, \
	0x69, 0xd2, 0x9a, 0xc4, 0xc0, 0x57, 0x68, 0x0b, 0x83
#define TEST_HTTP2_HEADERS_GET_INDEX_STREAM_2 \
	0x00, 0x00, 0x21, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_2, \
	0x82, 0x85, 0x86, 0x41, 0x8a, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xdc, \
	0x78, 0x0f, 0x03, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a, 0xaa, \
	0x69, 0xd2, 0x9a, 0xc4, 0xc0, 0x57, 0x68, 0x0b, 0x83
#define TEST_HTTP2_HEADERS_GET_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x2b, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x82, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, \
	0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa
#define TEST_HTTP2_HEADERS_GET_DYNAMIC_STREAM_1_PADDED \
	0x00, 0x00, 0x3d, 0x01, 0x0d, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, 0x11,\
	0x82, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, \
	0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, \
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
	0x00, 0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_HEADERS_GET_HEADER_CAPTURE1_STREAM_1 \
	0x00, 0x00, 0x39, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x82, 0x04, 0x8b, 0x62, 0x72, 0x8e, 0x42, 0xd9, 0x11, 0x07, 0x5a, 0x6d, \
	0xb0, 0xbf, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, \
	0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xab, 0xbc, 0x15, 0xc1, 0x53, 0x03, \
	0x2a, 0x2f, 0x2a, 0x40, 0x88, 0x49, 0x50, 0x95, 0xa7, 0x28, 0xe4, 0x2d, \
	0x9f, 0x87, 0x49, 0x50, 0x98, 0xbb, 0x8e, 0x8b, 0x4b
#define TEST_HTTP2_HEADERS_GET_HEADER_CAPTURE2_STREAM_1 \
	0x00, 0x00, 0x5a, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x82, 0x04, 0x8b, 0x62, 0x72, 0x8e, 0x42, 0xd9, 0x11, 0x07, 0x5a, 0x6d, \
	0xb0, 0xbf, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, \
	0x7a, 0xa9, 0x18, 0xc6, 0x31, 0x8c, 0x63, 0x18, 0xc6, 0x31, 0x8c, 0x63, \
	0x18, 0xc6, 0x31, 0x8c, 0x63, 0x18, 0xc6, 0x31, 0x8c, 0x63, 0x18, 0xc6, \
	0x31, 0x8c, 0x63, 0x18, 0xc6, 0x31, 0x8c, 0x63, 0x18, 0xc6, 0x31, 0x8c, \
	0x63, 0x18, 0xc6, 0x31, 0x8c, 0x63, 0x1f, 0x53, 0x03, 0x2a, 0x2f, 0x2a, \
	0x40, 0x88, 0x49, 0x50, 0x95, 0xa7, 0x28, 0xe4, 0x2d, 0x9f, 0x87, 0x49, \
	0x50, 0x98, 0xbb, 0x8e, 0x8b, 0x4b
#define TEST_HTTP2_HEADERS_GET_HEADER_CAPTURE3_STREAM_1 \
	0x00, 0x00, 0x4c, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x82, 0x04, 0x8b, 0x62, 0x72, 0x8e, 0x42, 0xd9, 0x11, 0x07, 0x5a, 0x6d, \
	0xb0, 0xbf, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, \
	0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xab, 0xbc, 0x15, 0xc1, 0x53, 0x03, \
	0x2a, 0x2f, 0x2a, 0x40, 0x88, 0x49, 0x50, 0x95, 0xa7, 0x28, 0xe4, 0x2d, \
	0x9f, 0x87, 0x49, 0x50, 0x98, 0xbb, 0x8e, 0x8b, 0x4b, 0x40, 0x88, 0x49, \
	0x50, 0x95, 0xa7, 0x28, 0xe4, 0x2d, 0x82, 0x88, 0x49, 0x50, 0x98, 0xbb, \
	0x8e, 0x8b, 0x4a, 0x2f
#define TEST_HTTP2_HEADERS_POST_HEADER_CAPTURE_WITH_TESTHEADER_STREAM_1 \
	0x00, 0x00, 0x4b, 0x01, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x83, 0x04, 0x8b, 0x62, 0x72, 0x8e, 0x42, 0xd9, 0x11, 0x07, 0x5a, 0x6d, \
	0xb0, 0xbf, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, \
	0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xab, 0xbc, 0x15, 0xc1, 0x53, 0x03, \
	0x2a, 0x2f, 0x2a, 0x40, 0x88, 0x49, 0x50, 0x95, 0xa7, 0x28, 0xe4, 0x2d, \
	0x9f, 0x87, 0x49, 0x50, 0x98, 0xbb, 0x8e, 0x8b, 0x4b, 0x5f, 0x8b, 0x1d, \
	0x75, 0xd0, 0x62, 0x0d, 0x26, 0x3d, 0x4c, 0x74, 0x41, 0xea, 0x0f, 0x0d, \
	0x02, 0x31, 0x30
#define TEST_HTTP2_HEADERS_POST_HEADER_CAPTURE2_NO_TESTHEADER_STREAM_2 \
	0x00, 0x00, 0x39, 0x01, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_2, \
	0x83, 0x04, 0x8b, 0x62, 0x72, 0x8e, 0x42, 0xd9, 0x11, 0x07, 0x5a, 0x6d, \
	0xb0, 0xa2, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, \
	0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xab, 0xbc, 0x15, 0xc1, 0x53, 0x03, \
	0x2a, 0x2f, 0x2a, 0x5f, 0x8b, 0x1d, 0x75, 0xd0, 0x62, 0x0d, 0x26, 0x3d, \
	0x4c, 0x74, 0x41, 0xea, 0x0f, 0x0d, 0x02, 0x31, 0x30
#define TEST_HTTP2_HEADERS_GET_RESPONSE_HEADERS_STREAM_1 \
	0x00, 0x00, 0x28, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x82, 0x04, 0x8c, 0x62, 0xc2, 0xa2, 0xb3, 0xd4, 0x82, 0xc5, 0x39, 0x47, \
	0x21, 0x6c, 0x47, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, \
	0xff, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xab, 0xbc, 0x15, 0xc1, 0x53, \
	0x03, 0x2a, 0x2f, 0x2a
#define TEST_HTTP2_HEADERS_POST_RESPONSE_HEADERS_STREAM_1 \
	0x00, 0x00, 0x28, 0x01, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x83, 0x04, 0x8c, 0x62, 0xc2, 0xa2, 0xb3, 0xd4, 0x82, 0xc5, 0x39, 0x47, \
	0x21, 0x6c, 0x47, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, \
	0xff, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xab, 0xbc, 0x15, 0xc1, 0x53, \
	0x03, 0x2a, 0x2f, 0x2a
#define TEST_HTTP2_HEADERS_POST_RESPONSE_HEADERS_NO_BODY_STREAM_1 \
	0x00, 0x00, 0x28, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x83, 0x04, 0x8c, 0x62, 0xc2, 0xa2, 0xb3, 0xd4, 0x82, 0xc5, 0x39, 0x47, \
	0x21, 0x6c, 0x47, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, \
	0xff, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xab, 0xbc, 0x15, 0xc1, 0x53, \
	0x03, 0x2a, 0x2f, 0x2a
#define TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x30, 0x01, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x83, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, \
	0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, 0x0d, 0x02, 0x31, 0x37
#define TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_2 \
	0x00, 0x00, 0x30, 0x01, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_2, \
	0x83, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, \
	0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, 0x0d, 0x02, 0x31, 0x37
#define TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1_PRIORITY \
	0x00, 0x00, 0x35, 0x01, 0x24, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x00, 0x00, 0x00, 0x00, 0x64, \
	0x83, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, \
	0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, 0x0d, 0x02, 0x31, 0x37
#define TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1_PRIORITY_PADDED \
	0x00, 0x00, 0x40, 0x01, 0x2c, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x0a, 0x00, 0x00, 0x00, 0x00, 0xc8,\
	0x83, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, \
	0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, 0x0d, 0x02, 0x31, 0x37, \
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x20, 0x01, 0x00, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x83, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a
#define TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x10, 0x09, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, \
	0x0d, 0x02, 0x31, 0x37
/* Same header block as above, but split exactly on a header field boundary,
 * so that the continuation frame header is processed by the regular frame
 * header handler instead of being consumed by the incomplete header handling.
 */
#define TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1_ALIGNED \
	0x00, 0x00, 0x22, 0x01, 0x00, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x83, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a
#define TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1_ALIGNED \
	0x00, 0x00, 0x0e, 0x09, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, 0x0d, 0x02, \
	0x31, 0x37
/* The two CONTINUATION frames above with every flag set that the frame type
 * does not define: END_STREAM (0x01), PADDED (0x08) and PRIORITY (0x20).
 */
#define TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1_EXTRA_FLAGS \
	0x00, 0x00, 0x10, 0x09, 0x2d, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, \
	0x0d, 0x02, 0x31, 0x37
#define TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1_ALIGNED_EXTRA_FLAGS \
	0x00, 0x00, 0x0e, 0x09, 0x2d, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, 0x0d, 0x02, \
	0x31, 0x37
/* The first frame of the POST above with END_STREAM set: a request without a
 * body whose header block ends in a CONTINUATION frame.
 */
#define TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1_ALIGNED_END_STREAM \
	0x00, 0x00, 0x22, 0x01, 0x01, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x83, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a
/* GET / with END_STREAM on the HEADERS frame and the rest of the header block
 * in a CONTINUATION frame.
 */
#define TEST_HTTP2_PARTIAL_HEADERS_GET_ROOT_END_STREAM(stream_id) \
	0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0x00, 0x00, stream_id, \
	0x82, 0x84, 0x86
#define TEST_HTTP2_CONTINUATION_GET_ROOT(stream_id) \
	0x00, 0x00, 0x1e, 0x09, 0x04, 0x00, 0x00, 0x00, stream_id, \
	0x41, 0x8a, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xdc, 0x78, 0x0f, 0x03, \
	0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a, 0xaa, 0x69, 0xd2, 0x9a, \
	0xc4, 0xc0, 0x57, 0x68, 0x0b, 0x83
#define TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x11, 0x00, 0x01, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x54, 0x65, 0x73, 0x74, 0x20, 0x64, 0x79, 0x6e, 0x61, 0x6d, 0x69, 0x63, \
	0x20, 0x50, 0x4f, 0x53, 0x54
/* A body that differs from the one on stream 1 */
#define TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_2 \
	0x00, 0x00, 0x11, 0x00, 0x01, 0x00, 0x00, 0x00, TEST_STREAM_ID_2, \
	0x52, 0x65, 0x66, 0x75, 0x73, 0x65, 0x64, 0x20, 0x50, 0x4f, 0x53, 0x54, \
	0x20, 0x62, 0x6f, 0x64, 0x79
#define TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_PADDED \
	0x00, 0x00, 0x34, 0x00, 0x09, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, 0x22, \
	0x54, 0x65, 0x73, 0x74, 0x20, 0x64, 0x79, 0x6e, 0x61, 0x6d, 0x69, 0x63, \
	0x20, 0x50, 0x4f, 0x53, 0x54, \
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_HEADERS_PADDED_EMPTY_STREAM_1 \
	0x00, 0x00, 0x00, 0x01, 0x0c, 0x00, 0x00, 0x00, TEST_STREAM_ID_1
/* The GET / block preceded by a dynamic table size update of 4096, 4097 and 1. */
#define TEST_HTTP2_HEADERS_GET_ROOT_TABLE_SIZE_4096_STREAM_1 \
	0x00, 0x00, 0x24, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x3f, 0xe1, 0x1f, \
	0x82, 0x84, 0x86, 0x41, 0x8a, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xdc, \
	0x78, 0x0f, 0x03, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a, 0xaa, \
	0x69, 0xd2, 0x9a, 0xc4, 0xc0, 0x57, 0x68, 0x0b, 0x83
#define TEST_HTTP2_HEADERS_GET_ROOT_TABLE_SIZE_4097_STREAM_1 \
	0x00, 0x00, 0x24, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x3f, 0xe2, 0x1f, \
	0x82, 0x84, 0x86, 0x41, 0x8a, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xdc, \
	0x78, 0x0f, 0x03, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a, 0xaa, \
	0x69, 0xd2, 0x9a, 0xc4, 0xc0, 0x57, 0x68, 0x0b, 0x83
#define TEST_HTTP2_HEADERS_GET_ROOT_TABLE_SIZE_1_STREAM_1 \
	0x00, 0x00, 0x22, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x21, \
	0x82, 0x84, 0x86, 0x41, 0x8a, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xdc, \
	0x78, 0x0f, 0x03, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a, 0xaa, \
	0x69, 0xd2, 0x9a, 0xc4, 0xc0, 0x57, 0x68, 0x0b, 0x83
#define TEST_HTTP2_HEADERS_PRIORITY_SHORT_STREAM_1 \
	0x00, 0x00, 0x03, 0x01, 0x24, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, 0x00, 0x00, 0x00
#define TEST_HTTP2_HEADERS_GET_ROOT_NO_END_HEADERS_STREAM_1 \
	0x00, 0x00, 0x21, 0x01, 0x01, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x82, 0x84, 0x86, 0x41, 0x8a, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xdc, \
	0x78, 0x0f, 0x03, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a, 0xaa, \
	0x69, 0xd2, 0x9a, 0xc4, 0xc0, 0x57, 0x68, 0x0b, 0x83
#define TEST_HTTP2_CONTINUATION_EMPTY_STREAM_1 \
	0x00, 0x00, 0x00, 0x09, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1
#define TEST_HTTP2_DATA_EMPTY_STREAM_1 \
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, TEST_STREAM_ID_1
#define TEST_HTTP2_DATA_EMPTY_END_STREAM_STREAM_1 \
	0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, TEST_STREAM_ID_1
#define TEST_HTTP2_DATA_PADDING_ONLY_STREAM_1 \
	0x00, 0x00, 0x05, 0x00, 0x08, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, 0x04, \
	0x00, 0x00, 0x00, 0x00
#define TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_NO_END_STREAM \
	0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x54, 0x65, 0x73, 0x74, 0x20, 0x64, 0x79, 0x6e, 0x61, 0x6d, 0x69, 0x63, \
	0x20, 0x50, 0x4f, 0x53, 0x54
#define TEST_HTTP2_DATA_POST_HEADER_CAPTURE_STREAM_1                                               \
	0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x7b, 0x22, 0x74, 0x65, 0x73, 0x74, 0x22, 0x3a, 0x31, 0x7d
#define TEST_HTTP2_DATA_POST_HEADER_CAPTURE_STREAM_2                                               \
	0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x00, 0x00, TEST_STREAM_ID_2, \
	0x7b, 0x22, 0x74, 0x65,	0x73, 0x74, 0x22, 0x3a, 0x31, 0x7d
#define TEST_HTTP2_TRAILING_HEADER_STREAM_1 \
	0x00, 0x00, 0x0c, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x40, 0x84, 0x92, 0xda, 0x69, 0xf5, 0x85, 0x9c, 0xa3, 0x90, 0xb6, 0x7f
#define TEST_HTTP2_RST_STREAM_STREAM_1 \
	0x00, 0x00, 0x04, 0x03, 0x00, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0xaa, 0xaa, 0xaa, 0xaa
#define TEST_HTTP2_HEADERS_PUT_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x34, 0x01, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x42, 0x03, 0x50, 0x55, 0x54, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, \
	0x89, 0x70, 0xff, 0x04, 0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, \
	0x88, 0x25, 0xb6, 0x50, 0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, \
	0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa, 0x0f, \
	0x0d, 0x02, 0x31, 0x37
#define TEST_HTTP2_HEADERS_PATCH_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x36, 0x01, 0x04, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x42, 0x05, 0x50, 0x41, 0x54, 0x43, 0x48, 0x86, 0x41, 0x87, 0x0b, 0xe2, \
	0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, 0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, \
	0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, \
	0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, \
	0xaa, 0x0f, 0x0d, 0x02, 0x31, 0x37
#define TEST_HTTP2_DATA_PUT_DYNAMIC_STREAM_1 TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1
#define TEST_HTTP2_DATA_PATCH_DYNAMIC_STREAM_1 TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1
#define TEST_HTTP2_HEADERS_DELETE_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x32, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x42, 0x06, 0x44, 0x45, 0x4c, 0x45, 0x54, 0x45, 0x86, 0x41, 0x87, 0x0b, \
	0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, 0x86, 0x62, 0x4f, 0x55, 0x0e, \
	0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xcb, 0xbc, 0xb8, 0x3f, \
	0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, \
	0x19, 0xaa
#define TEST_HTTP2_HEADERS_HEAD_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x30, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x42, 0x04, 0x48, 0x45, 0x41, 0x44, 0x86, 0x41, 0x87, 0x0b, \
	0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, 0x86, 0x62, 0x4f, 0x55, 0x0e, \
	0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xcb, 0xbc, 0xb8, 0x3f, \
	0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, \
	0x19, 0xaa
#define TEST_HTTP2_HEADERS_HEAD_DYNAMIC_STREAM_2 \
	0x00, 0x00, 0x30, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_2, \
	0x42, 0x04, 0x48, 0x45, 0x41, 0x44, 0x86, 0x41, 0x87, 0x0b, \
	0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, 0x86, 0x62, 0x4f, 0x55, 0x0e, \
	0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xcb, 0xbc, 0xb8, 0x3f, \
	0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, \
	0x19, 0xaa
#define TEST_HTTP2_HEADERS_OPTIONS_DYNAMIC_STREAM_1 \
	0x00, 0x00, 0x33, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x42, 0x07, 0x4f, 0x50, 0x54, 0x49, 0x4f, 0x4e, 0x53, 0x86, 0x41, 0x87, 0x0b, \
	0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, 0x86, 0x62, 0x4f, 0x55, 0x0e, \
	0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xcb, 0xbc, 0xb8, 0x3f, \
	0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, \
	0x19, 0xaa
#define TEST_HTTP2_HEADERS_OPTIONS_DYNAMIC_STREAM_2 \
	0x00, 0x00, 0x33, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_2, \
	0x42, 0x07, 0x4f, 0x50, 0x54, 0x49, 0x4f, 0x4e, 0x53, 0x86, 0x41, 0x87, 0x0b, \
	0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, 0x86, 0x62, 0x4f, 0x55, 0x0e, \
	0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xcb, 0xbc, 0xb8, 0x3f, \
	0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, \
	0x19, 0xaa
/* OPTIONS /params, a resource that only supports GET */
#define TEST_HTTP2_HEADERS_OPTIONS_PARAMS_STREAM_1 \
	0x00, 0x00, 0x34, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x42, 0x07, 0x4f, 0x50, 0x54, 0x49, 0x4f, 0x4e, 0x53, 0x86, 0x41, 0x87, 0x0b, \
	0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, 0x07, 0x2f, 0x70, 0x61, 0x72, \
	0x61, 0x6d, 0x73, 0x7a, 0x88, 0x25, 0xb6, 0x50, 0xc3, 0xcb, 0xbc, 0xb8, 0x3f, \
	0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, 0x49, 0x7c, 0xa5, 0x8a, 0xe8, \
	0x19, 0xaa
#define TEST_HTTP2_HEADERS_GET_DYNAMIC_STREAM_2 \
	0x00, 0x00, 0x2b, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_2, \
	0x82, 0x86, 0x41, 0x87, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xff, 0x04, \
	0x86, 0x62, 0x4f, 0x55, 0x0e, 0x93, 0x13, 0x7a, 0x88, 0x25, 0xb6, 0x50, \
	0xc3, 0xcb, 0xbc, 0xb8, 0x3f, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x5f, 0x87, \
	0x49, 0x7c, 0xa5, 0x8a, 0xe8, 0x19, 0xaa
#define TEST_HTTP2_HEADERS_POST_ROOT_STREAM_1 \
	0x00, 0x00, 0x21, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x83, 0x84, 0x86, 0x41, 0x8a, 0x0b, 0xe2, 0x5c, 0x0b, 0x89, 0x70, 0xdc, \
	0x78, 0x0f, 0x03, 0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a, 0xaa, \
	0x69, 0xd2, 0x9a, 0xc4, 0xc0, 0x57, 0x68, 0x0b, 0x83
#define TEST_HTTP2_DATA_POST_ROOT_STREAM_1 TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1

static uint16_t test_http_service_port = SERVER_PORT;
/* Two concurrent clients, for the HPACK dynamic table pool test. */
HTTP_SERVICE_DEFINE(test_http_service, SERVER_IPV4_ADDR,
		    &test_http_service_port, 2, 10, NULL, NULL, NULL);

static const char static_resource_payload[] = TEST_STATIC_PAYLOAD;
/* Declared const on purpose: the server must not write into a resource detail,
 * which on a real target may live in read-only flash.
 */
static const struct http_resource_detail_static static_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.static_data = static_resource_payload,
	.static_data_len = sizeof(static_resource_payload) - 1,
};

HTTP_RESOURCE_DEFINE(static_resource, test_http_service, "/",
		     &static_resource_detail);

static uint8_t dynamic_payload[32];
static size_t dynamic_payload_len = sizeof(dynamic_payload);
static bool dynamic_error;
/* The error that dynamic_cb() returns when dynamic_error is set */
static int dynamic_error_ret;
static bool dynamic_complete;
static int dynamic_final_count;

static int dynamic_cb(struct http_client_ctx *client, enum http_transaction_status status,
		      const struct http_request_ctx *request_ctx,
		      struct http_response_ctx *response_ctx, void *user_data)
{
	static size_t offset;

	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		offset = 0;
		if (status == HTTP_SERVER_TRANSACTION_COMPLETE) {
			zassert_false(dynamic_complete,
				      "Transaction complete called multiple times");
			dynamic_complete = true;
		}
		return 0;
	}

	if (dynamic_error) {
		return dynamic_error_ret;
	}

	switch (client->method) {
	case HTTP_GET:
		response_ctx->body = dynamic_payload;
		response_ctx->body_len = dynamic_payload_len;
		response_ctx->final_chunk = true;
		break;
	case HTTP_DELETE:
	case HTTP_OPTIONS:
		response_ctx->body = NULL;
		response_ctx->body_len = 0;
		response_ctx->final_chunk = true;
		break;
	case HTTP_POST:
	case HTTP_PUT:
	case HTTP_PATCH:
		if (request_ctx->data_len + offset > sizeof(dynamic_payload)) {
			return -ENOMEM;
		}

		if (request_ctx->data_len > 0) {
			memcpy(dynamic_payload + offset, request_ctx->data, request_ctx->data_len);
			offset += request_ctx->data_len;
		}

		if (status == HTTP_SERVER_REQUEST_DATA_FINAL) {
			/* All data received, reset progress. */
			dynamic_final_count++;
			dynamic_payload_len = offset;
			offset = 0;
		}

		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

struct http_resource_detail_dynamic dynamic_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods =
			BIT(HTTP_GET) | BIT(HTTP_DELETE) | BIT(HTTP_POST) |
			BIT(HTTP_PUT) | BIT(HTTP_PATCH) | BIT(HTTP_HEAD) |
			BIT(HTTP_OPTIONS),
		.content_type = "text/plain",
	},
	.cb = dynamic_cb,
	.user_data = NULL,
};

HTTP_RESOURCE_DEFINE(dynamic_resource, test_http_service, "/dynamic",
		     &dynamic_detail);

static char params_received[32];

static int params_cb(struct http_client_ctx *client, enum http_transaction_status status,
		     const struct http_request_ctx *request_ctx,
		     struct http_response_ctx *response_ctx, void *user_data)
{
	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		return 0;
	}

	/* For a GET the request data is what follows the matched resource path. */
	memset(params_received, 0, sizeof(params_received));
	memcpy(params_received, request_ctx->data,
	       MIN(request_ctx->data_len, sizeof(params_received) - 1));

	response_ctx->body = NULL;
	response_ctx->body_len = 0;
	response_ctx->final_chunk = true;

	return 0;
}

static struct http_resource_detail_dynamic params_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_type = "text/plain",
	},
	.cb = params_cb,
	.user_data = NULL,
};

HTTP_RESOURCE_DEFINE(params_resource, test_http_service, "/params", &params_detail);

struct test_headers_clone {
	uint8_t buffer[CONFIG_HTTP_SERVER_CAPTURE_HEADER_BUFFER_SIZE];
	struct http_header headers[CONFIG_HTTP_SERVER_CAPTURE_HEADER_COUNT];
	size_t count;
	enum http_header_status status;
};

static int dynamic_request_headers_cb(struct http_client_ctx *client,
				      enum http_transaction_status status,
				      const struct http_request_ctx *request_ctx,
				      struct http_response_ctx *response_ctx, void *user_data)
{
	struct http_header *hdrs_src;
	struct http_header *hdrs_dst;
	struct test_headers_clone *clone = (struct test_headers_clone *)user_data;
	const char *src_buffer = (const char *)client->header_capture_ctx.buffer;

	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		return 0;
	}

	if (request_ctx->header_count != 0) {
		/* Copy the captured header info to static buffer for later assertions in testcase.
		 * Don't assume that the buffer inside client context remains valid after return
		 * from the callback. Also need to update pointers within structure with an offset
		 * to point at new buffer.
		 */
		memcpy(clone->buffer, &client->header_capture_ctx, sizeof(clone->buffer));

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

	return 0;
}

/* Define two resources for testing header capture, so that we can check concurrent streams */
static struct test_headers_clone request_headers_clone;
static struct test_headers_clone request_headers_clone2;

struct http_resource_detail_dynamic dynamic_request_headers_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_POST),
			.content_type = "text/plain",
		},
	.cb = dynamic_request_headers_cb,
	.user_data = &request_headers_clone,
};

struct http_resource_detail_dynamic dynamic_request_headers_detail2 = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_POST),
			.content_type = "text/plain",
		},
	.cb = dynamic_request_headers_cb,
	.user_data = &request_headers_clone2,
};

HTTP_RESOURCE_DEFINE(dynamic_request_headers_resource, test_http_service, "/header_capture",
		     &dynamic_request_headers_detail);

HTTP_RESOURCE_DEFINE(dynamic_request_headers_resource2, test_http_service, "/header_capture2",
		     &dynamic_request_headers_detail2);

HTTP_SERVER_REGISTER_HEADER_CAPTURE(capture_user_agent, "User-Agent");
HTTP_SERVER_REGISTER_HEADER_CAPTURE(capture_test_header, "Test-Header");
HTTP_SERVER_REGISTER_HEADER_CAPTURE(capture_test_header2, "Test-Header2");

enum dynamic_response_headers_variant {
	/* No application defined response code, headers or data */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_NONE,

	/* Send a 422 response code */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_422,

	/* Send a 204 response code with body data, which the server drops */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_204,

	/* Send a 304 response code with body data, which the server drops */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_304,

	/* Send an extra header on top of server defaults */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_EXTRA_HEADER,

	/* Override the default Content-Type header */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_OVERRIDE_HEADER,

	/* Send body data combined with header data in a single callback */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_COMBINED,

	/* Send body data in a separate callback to header data */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_SEPARATE,

	/* Long body data split across multiple callbacks */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_LONG,

	/* Send a header with a long name */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_LONG_HEADER_NAME,

	/* Headers too long for the server to assemble in a single piece */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_LONG_HEADERS,

	/* Send body data before all request data is received, nothing on final data */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_EARLY,

	/* Send connection_specific_header_name along with an end-to-end header */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_CONNECTION_SPECIFIC,

	/* Send a 204 response code before all request data is received, nothing on final data */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_204_EARLY,

	/* Send a 204 response code before all request data is received, body data on final
	 * data, which the server drops
	 */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_204_EARLY_BODY,

	/* Send a Content-Length header with body data */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_CONTENT_LENGTH,

	/* Send a 204 response code with a Content-Length header */
	DYNAMIC_RESPONSE_HEADERS_VARIANT_204_CONTENT_LENGTH,
};

static uint8_t dynamic_response_headers_variant;
static const char *connection_specific_header_name;
static bool dynamic_response_headers_complete;
static uint8_t dynamic_response_headers_buffer[sizeof(long_payload)];
static K_SEM_DEFINE(dynamic_response_headers_done, 0, 1);

static int dynamic_response_headers_cb(struct http_client_ctx *client,
				       enum http_transaction_status status,
				       const struct http_request_ctx *request_ctx,
				       struct http_response_ctx *response_ctx, void *user_data)
{
	static bool request_continuation;
	static size_t offset;

	static const struct http_header extra_headers[] = {
		{.name = "Test-Header", .value = "test_data"},
	};

	static const struct http_header override_headers[] = {
		{.name = "Content-Type", .value = "application/json"},
	};

	static const struct http_header long_name_headers[] = {
		{.name = TEST_LONG_HEADER_NAME, .value = "test_data"},
	};

	static const struct http_header long_headers[] = {
		{.name = "Test-Header", .value = "test_data"},
		{.name = "Test-Long-Header", .value = TEST_LONG_PAYLOAD_CHUNK_1},
		{.name = "Test-Header2", .value = "test_data2"},
	};

	static struct http_header connection_specific_headers[] = {
		{.name = NULL, .value = "1"},
		{.name = "test-header", .value = "test_data"},
	};

	static const struct http_header content_length_headers[] = {
		{.name = "Content-Length", .value = "16"},
	};

	static const struct http_header zero_content_length_headers[] = {
		{.name = "Content-Length", .value = "0"},
	};

	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		offset = 0;
		k_sem_give(&dynamic_response_headers_done);
		if (status == HTTP_SERVER_TRANSACTION_COMPLETE) {
			dynamic_response_headers_complete = true;
		}
		return 0;
	}

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL &&
	    dynamic_response_headers_variant != DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_LONG &&
	    dynamic_response_headers_variant != DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_EARLY &&
	    dynamic_response_headers_variant != DYNAMIC_RESPONSE_HEADERS_VARIANT_204_EARLY &&
	    dynamic_response_headers_variant != DYNAMIC_RESPONSE_HEADERS_VARIANT_204_EARLY_BODY) {
		/* Long body and early variants are the only ones which need to take some
		 * action before final data has been received from server
		 */
		return 0;
	}

	switch (dynamic_response_headers_variant) {
	case DYNAMIC_RESPONSE_HEADERS_VARIANT_NONE:
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_422:
		response_ctx->status = 422;
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_204:
		response_ctx->status = HTTP_204_NO_CONTENT;
		response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
		response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_304:
		response_ctx->status = HTTP_304_NOT_MODIFIED;
		response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
		response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_EXTRA_HEADER:
		response_ctx->headers = extra_headers;
		response_ctx->header_count = ARRAY_SIZE(extra_headers);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_OVERRIDE_HEADER:
		response_ctx->headers = override_headers;
		response_ctx->header_count = ARRAY_SIZE(extra_headers);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_LONG_HEADER_NAME:
		response_ctx->headers = long_name_headers;
		response_ctx->header_count = ARRAY_SIZE(long_name_headers);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_SEPARATE:
		if (!request_continuation) {
			/* Send headers in first callback */
			response_ctx->headers = extra_headers;
			response_ctx->header_count = ARRAY_SIZE(extra_headers);
			request_continuation = true;
		} else {
			/* Send body in subsequent callback */
			response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
			response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
			response_ctx->final_chunk = true;
			request_continuation = false;
		}
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_COMBINED:
		response_ctx->headers = extra_headers;
		response_ctx->header_count = ARRAY_SIZE(extra_headers);
		response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
		response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_LONG:
		if (client->method == HTTP_GET) {
			/* Send GET payload split across multiple callbacks */
			size_t send_len = (offset == 0) ? strlen(TEST_LONG_PAYLOAD_CHUNK_1)
							: strlen(TEST_LONG_PAYLOAD_CHUNK_2);

			response_ctx->body = (const uint8_t *)(long_payload + offset);
			response_ctx->body_len = send_len;
			offset += send_len;

			if (offset == strlen(long_payload)) {
				offset = 0;
				response_ctx->final_chunk = true;
			}
		} else if (client->method == HTTP_POST) {
			/* Copy POST payload into buffer for later comparison */
			zassert(offset + request_ctx->data_len <=
					sizeof(dynamic_response_headers_buffer),
				"POST data too long for buffer");
			memcpy(dynamic_response_headers_buffer + offset, request_ctx->data,
			       request_ctx->data_len);
			offset += request_ctx->data_len;

			if (status == HTTP_SERVER_REQUEST_DATA_FINAL) {
				offset = 0;
			}
		} else {
			zassert(false, "unexpected HTTP method");
		}
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_LONG_HEADERS:
		response_ctx->headers = long_headers;
		response_ctx->header_count = ARRAY_SIZE(long_headers);
		response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
		response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_EARLY:
		if (status == HTTP_SERVER_REQUEST_DATA_MORE) {
			response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
			response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
		}
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_CONNECTION_SPECIFIC:
		connection_specific_headers[0].name = connection_specific_header_name;
		response_ctx->headers = connection_specific_headers;
		response_ctx->header_count = ARRAY_SIZE(connection_specific_headers);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_204_EARLY:
		if (status == HTTP_SERVER_REQUEST_DATA_MORE) {
			response_ctx->status = HTTP_204_NO_CONTENT;
		}
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_204_EARLY_BODY:
		if (status == HTTP_SERVER_REQUEST_DATA_MORE) {
			response_ctx->status = HTTP_204_NO_CONTENT;
		} else {
			response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
			response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
			response_ctx->final_chunk = true;
		}
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_CONTENT_LENGTH:
		response_ctx->headers = content_length_headers;
		response_ctx->header_count = ARRAY_SIZE(content_length_headers);
		response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
		response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
		response_ctx->final_chunk = true;
		break;

	case DYNAMIC_RESPONSE_HEADERS_VARIANT_204_CONTENT_LENGTH:
		response_ctx->status = HTTP_204_NO_CONTENT;
		response_ctx->headers = zero_content_length_headers;
		response_ctx->header_count = ARRAY_SIZE(zero_content_length_headers);
		response_ctx->final_chunk = true;
		break;
	}

	return 0;
}

struct http_resource_detail_dynamic dynamic_response_headers_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_POST),
		.content_type = "text/plain",
	},
	.cb = dynamic_response_headers_cb,
	.user_data = NULL
};

HTTP_RESOURCE_DEFINE(dynamic_response_headers_resource, test_http_service, "/response_headers",
		     &dynamic_response_headers_detail);

struct http_resource_detail_dynamic dynamic_long_content_type_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_POST),
		.content_type = TEST_LONG_CONTENT_TYPE,
	},
	.cb = dynamic_response_headers_cb,
	.user_data = NULL
};

HTTP_RESOURCE_DEFINE(dynamic_long_content_type_resource, test_http_service, "/long_content_type",
		     &dynamic_long_content_type_detail);

/* Fake socket standing in for a client connection, to check how
 * http_server_sendall_iov() copes with partial writes and with sockets that
 * do not support sendmsg(), and how many calls a response is sent in.
 */
struct fake_socket_ctx {
	/* Largest number of bytes accepted by one call, 0 for no limit */
	size_t max_write;
	/* errno to fail sendmsg() with, 0 to let it succeed */
	int sendmsg_errno;
	size_t sendmsg_calls;
	size_t sendto_calls;
	bool empty_iov_seen;
	uint8_t data[128];
	size_t data_len;
};

static struct fake_socket_ctx fake_socket;

static size_t fake_socket_store(struct fake_socket_ctx *sock, const void *buf, size_t len)
{
	len = MIN(len, sizeof(sock->data) - sock->data_len);
	memcpy(&sock->data[sock->data_len], buf, len);
	sock->data_len += len;

	return len;
}

static ssize_t fake_socket_sendto(void *obj, const void *buf, size_t len, int flags,
				  const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	struct fake_socket_ctx *sock = obj;

	sock->sendto_calls++;

	if (sock->max_write > 0) {
		len = MIN(len, sock->max_write);
	}

	return fake_socket_store(sock, buf, len);
}

static ssize_t fake_socket_sendmsg(void *obj, const struct net_msghdr *msg, int flags)
{
	struct fake_socket_ctx *sock = obj;
	size_t budget = sock->max_write > 0 ? sock->max_write : SIZE_MAX;
	size_t sent = 0;

	sock->sendmsg_calls++;

	if (sock->sendmsg_errno != 0) {
		errno = sock->sendmsg_errno;
		return -1;
	}

	for (size_t i = 0; i < msg->msg_iovlen && sent < budget; i++) {
		if (msg->msg_iov[i].iov_len == 0) {
			sock->empty_iov_seen = true;
		}

		sent += fake_socket_store(sock, msg->msg_iov[i].iov_base,
					  MIN(msg->msg_iov[i].iov_len, budget - sent));
	}

	return sent;
}

static const struct socket_op_vtable fake_socket_vtable = {
	.sendto = fake_socket_sendto,
	.sendmsg = fake_socket_sendmsg,
};

static const struct socket_op_vtable fake_socket_no_sendmsg_vtable = {
	.sendto = fake_socket_sendto,
};

/* Reset the fake socket and return a file descriptor for it */
static int fake_socket_open(const struct socket_op_vtable *vtable, size_t max_write,
			    int sendmsg_errno)
{
	int fd;

	memset(&fake_socket, 0, sizeof(fake_socket));
	fake_socket.max_write = max_write;
	fake_socket.sendmsg_errno = sendmsg_errno;

	fd = zvfs_reserve_fd();
	zassert_true(fd >= 0, "Failed to reserve fd (%d)", errno);
	zvfs_finalize_typed_fd(fd, &fake_socket, &vtable->fd_vtable, ZVFS_MODE_IFSOCK);

	return fd;
}

/* Buffers passed to http_server_sendall_iov(), including empty ones */
static const char *const sendall_iov_buffers[] = {"", "Hello", ", ", "", "gathered", " world", ""};
#define SENDALL_IOV_NON_EMPTY_BUFFERS 4
#define SENDALL_IOV_DATA              "Hello, gathered world"

static int sendall_iov_fd = -1;
static int sendall_iov_ret;

static int sendall_iov_cb(struct http_client_ctx *client, enum http_transaction_status status,
			  const struct http_request_ctx *request_ctx,
			  struct http_response_ctx *response_ctx, void *user_data)
{
	struct net_iovec iov[ARRAY_SIZE(sendall_iov_buffers)];
	int real_fd = client->fd;

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	ARRAY_FOR_EACH(sendall_iov_buffers, i) {
		iov[i].iov_base = (void *)sendall_iov_buffers[i];
		iov[i].iov_len = strlen(sendall_iov_buffers[i]);
	}

	/* Send through the fake socket, then put the real one back to complete
	 * the HTTP transaction.
	 */
	client->fd = sendall_iov_fd;
	sendall_iov_ret = http_server_sendall_iov(client, iov, ARRAY_SIZE(iov));
	client->fd = real_fd;

	response_ctx->final_chunk = true;

	return 0;
}

struct http_resource_detail_dynamic sendall_iov_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_type = "text/plain",
	},
	.cb = sendall_iov_cb,
	.user_data = NULL
};

HTTP_RESOURCE_DEFINE(sendall_iov_resource, test_http_service, "/sendall_iov", &sendall_iov_detail);

static int response_writes_fd = -1;
static int response_writes_real_fd = -1;
static K_SEM_DEFINE(response_writes_done, 0, 1);

/* Respond in a single callback, with the response sent through the fake socket
 * to count the calls it is sent in.
 */
static int response_writes_cb(struct http_client_ctx *client, enum http_transaction_status status,
			      const struct http_request_ctx *request_ctx,
			      struct http_response_ctx *response_ctx, void *user_data)
{
	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		/* Put the real socket back for the rest of the connection */
		client->fd = response_writes_real_fd;
		k_sem_give(&response_writes_done);
		return 0;
	}

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	response_writes_real_fd = client->fd;
	client->fd = response_writes_fd;

	response_ctx->body = (const uint8_t *)TEST_DYNAMIC_GET_PAYLOAD;
	response_ctx->body_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
	response_ctx->final_chunk = true;

	return 0;
}

struct http_resource_detail_dynamic response_writes_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_POST),
		.content_type = "text/plain",
	},
	.cb = response_writes_cb,
	.user_data = NULL
};

HTTP_RESOURCE_DEFINE(response_writes_resource, test_http_service, "/response_writes",
		     &response_writes_detail);

/* Larger than the largest HTTP/2 frame payload a client accepts by default */
#define TEST_LARGE_BODY_FRAME_SIZE 16384
#define TEST_LARGE_BODY_SIZE       (TEST_LARGE_BODY_FRAME_SIZE + 100)

static uint8_t large_body[TEST_LARGE_BODY_SIZE];

/* Respond with the whole body in a single callback */
static int large_body_cb(struct http_client_ctx *client, enum http_transaction_status status,
			 const struct http_request_ctx *request_ctx,
			 struct http_response_ctx *response_ctx, void *user_data)
{
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	response_ctx->body = large_body;
	response_ctx->body_len = sizeof(large_body);
	response_ctx->final_chunk = true;

	return 0;
}

struct http_resource_detail_dynamic large_body_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_type = "text/plain",
	},
	.cb = large_body_cb,
	.user_data = NULL
};

HTTP_RESOURCE_DEFINE(large_body_resource, test_http_service, "/large_body", &large_body_detail);

static int client_fd = -1;
static uint8_t buf[BUFFER_SIZE];

/* This function ensures that there's at least as much data as requested in
 * the buffer.
 */
static void test_read_data(size_t *offset, size_t need)
{
	int ret;

	while (*offset < need) {
		ret = zsock_recv(client_fd, buf + *offset, sizeof(buf) - *offset, 0);
		zassert_not_equal(ret, -1, "recv() failed (%d)", errno);
		*offset += ret;
		if (ret == 0) {
			break;
		}
	};

	zassert_true(*offset >= need, "Not all requested data received");
}

/* This function moves the remaining data in the buffer to the beginning. */
static void test_consume_data(size_t *offset, size_t consume)
{
	zassert_true(*offset >= consume, "Cannot consume more data than received");
	*offset -= consume;
	memmove(buf, buf + consume, *offset);
}

static void expect_http1_switching_protocols(size_t *offset)
{
	static const char switching_protocols[] =
		"HTTP/1.1 101 Switching Protocols\r\n"
		"Connection: Upgrade\r\n"
		"Upgrade: h2c\r\n"
		"\r\n";

	test_read_data(offset, sizeof(switching_protocols) - 1);
	zassert_mem_equal(buf, switching_protocols, sizeof(switching_protocols) - 1,
			  "Received data doesn't match expected response");
	test_consume_data(offset, sizeof(switching_protocols) - 1);
}

static void test_get_frame_header(size_t *offset, struct http2_frame *frame)
{
	test_read_data(offset, HTTP2_FRAME_HEADER_SIZE);

	frame->length = sys_get_be24(&buf[HTTP2_FRAME_LENGTH_OFFSET]);
	frame->type = buf[HTTP2_FRAME_TYPE_OFFSET];
	frame->flags = buf[HTTP2_FRAME_FLAGS_OFFSET];
	frame->stream_identifier = sys_get_be32(
				&buf[HTTP2_FRAME_STREAM_ID_OFFSET]);
	frame->stream_identifier &= HTTP2_FRAME_STREAM_ID_MASK;

	test_consume_data(offset, HTTP2_FRAME_HEADER_SIZE);
}

static void expect_http2_settings_frame(size_t *offset, bool ack)
{
	struct http2_frame frame;

	test_get_frame_header(offset, &frame);

	zassert_equal(frame.type, HTTP2_SETTINGS_FRAME, "Expected settings frame");
	zassert_equal(frame.stream_identifier, 0, "Settings frame stream ID must be 0");

	if (ack) {
		zassert_equal(frame.length, 0, "Invalid settings frame length");
		zassert_equal(frame.flags, HTTP2_FLAG_SETTINGS_ACK,
			      "Expected settings ACK flag");
	} else {
		zassert_equal(frame.length % sizeof(struct http2_settings_field), 0,
			      "Invalid settings frame length");
		zassert_equal(frame.flags, 0, "Expected no settings flags");

		/* Consume settings payload */
		test_read_data(offset, frame.length);
		test_consume_data(offset, frame.length);
	}
}

static void expect_contains_header(const uint8_t *buffer, size_t len,
				   const struct http_header *header)
{
	int ret;
	bool found = false;
	struct http_hpack_header_buf header_buf;
	size_t consumed = 0;

	while (consumed < len) {
		ret = http_hpack_decode_header(buffer + consumed, len, &header_buf, NULL);
		zassert_true(ret >= 0, "Failed to decode header");
		zassert_true(consumed + ret <= len, "Frame length exceeded");

		/* HTTP/2 field names are lowercase, so the name has to match exactly */
		if (strncmp(header_buf.name, header->name, header_buf.name_len) == 0 &&
		    strncasecmp(header_buf.value, header->value, header_buf.value_len) == 0) {
			found = true;
			break;
		}

		consumed += ret;
	}

	zassert_true(found, "Header '%s: %s' not found", header->name, header->value);
}

static void expect_lacks_header(const uint8_t *buffer, size_t len, const char *name)
{
	struct http_hpack_header_buf header_buf;
	size_t consumed = 0;
	int ret;

	while (consumed < len) {
		ret = http_hpack_decode_header(buffer + consumed, len - consumed, &header_buf,
					       NULL);
		zassert_true(ret > 0, "Failed to decode header");
		zassert_true(consumed + ret <= len, "Frame length exceeded");

		zexpect_false(header_buf.name_len == strlen(name) &&
				      strncasecmp(header_buf.name, name, header_buf.name_len) == 0,
			      "Header '%s' sent", name);

		consumed += ret;
	}
}

static void expect_http2_headers_frame(size_t *offset, int stream_id, uint8_t flags,
				       const struct http_header *headers, size_t headers_count)
{
	struct http2_frame frame;

	test_get_frame_header(offset, &frame);

	zassert_equal(frame.type, HTTP2_HEADERS_FRAME, "Expected headers frame, got frame type %u",
		      frame.type);
	zassert_equal(frame.stream_identifier, stream_id,
		      "Invalid headers frame stream ID");
	zassert_equal(frame.flags, flags, "Unexpected flags received (expected %x got %x)", flags,
		      frame.flags);

	/* Consume headers payload */
	test_read_data(offset, frame.length);

	for (size_t i = 0; i < headers_count; i++) {
		expect_contains_header(buf, frame.length, &headers[i]);
	}

	test_consume_data(offset, frame.length);
}

/* "payload" may be NULL to skip data frame content validation. */
static void expect_http2_data_frame(size_t *offset, int stream_id, const char *payload,
				    size_t payload_len, uint8_t flags)
{
	struct http2_frame frame;

	test_get_frame_header(offset, &frame);

	zassert_equal(frame.type, HTTP2_DATA_FRAME, "Expected data frame");
	zassert_equal(frame.stream_identifier, stream_id,
		      "Invalid data frame stream ID");
	zassert_equal(frame.flags, flags, "Unexpected flags received");
	if (payload != NULL) {
		zassert_equal(frame.length, payload_len,
			      "Unexpected data frame length");
	}

	/* Verify data payload */
	test_read_data(offset, frame.length);
	if (payload != NULL) {
		zassert_mem_equal(buf, payload, payload_len,
				  "Unexpected data payload");
	}
	test_consume_data(offset, frame.length);
}

/* Content of the responses that do not fit the receive buffer */
static uint8_t test_pattern_byte(size_t pos)
{
	return '0' + pos % 10;
}

/* Expect a data frame of exactly "payload_len" bytes, which may be more than
 * the receive buffer holds, with the content of test_pattern_byte() from
 * "*pos" on.
 */
static void expect_http2_data_frame_pattern(size_t *offset, int stream_id, size_t payload_len,
					    uint8_t flags, size_t *pos)
{
	struct http2_frame frame;
	size_t remaining;

	test_get_frame_header(offset, &frame);

	zassert_equal(frame.type, HTTP2_DATA_FRAME, "Expected data frame");
	zassert_equal(frame.stream_identifier, stream_id, "Invalid data frame stream ID");
	zassert_equal(frame.flags, flags, "Unexpected flags received");
	zassert_equal(frame.length, payload_len, "Unexpected data frame length (%u)", frame.length);

	remaining = frame.length;
	while (remaining > 0) {
		size_t len = MIN(remaining, sizeof(buf));

		test_read_data(offset, len);
		for (size_t i = 0; i < len; i++) {
			zassert_equal(buf[i], test_pattern_byte(*pos + i),
				      "Unexpected data payload at %zu", *pos + i);
		}
		test_consume_data(offset, len);

		*pos += len;
		remaining -= len;
	}
}

static void expect_http2_window_update_frame(size_t *offset, int stream_id)
{
	struct http2_frame frame;

	test_get_frame_header(offset, &frame);

	zassert_equal(frame.type, HTTP2_WINDOW_UPDATE_FRAME,
		      "Expected window update frame");
	zassert_equal(frame.stream_identifier, stream_id,
		      "Invalid window update frame stream ID (expected %d got %d)", stream_id,
		      frame.stream_identifier);
	zassert_equal(frame.flags, 0, "Unexpected flags received");
	zassert_equal(frame.length, sizeof(uint32_t),
		      "Unexpected window update frame length");


	/* Consume window update payload */
	test_read_data(offset, frame.length);
	test_consume_data(offset, frame.length);
}

static void expect_http2_ping_ack_frame(size_t *offset, const uint8_t *payload)
{
	struct http2_frame frame;

	test_get_frame_header(offset, &frame);

	zassert_equal(frame.type, HTTP2_PING_FRAME, "Expected ping frame");
	zassert_equal(frame.stream_identifier, 0, "Ping frame stream ID must be 0");
	zassert_equal(frame.flags, HTTP2_FLAG_PING_ACK, "Expected ping ACK flag");
	zassert_equal(frame.length, HTTP2_PING_FRAME_LEN, "Invalid ping frame length");

	test_read_data(offset, frame.length);
	zassert_mem_equal(buf, payload, frame.length, "Unexpected ping payload");
	test_consume_data(offset, frame.length);
}

ZTEST(server_function_tests, test_http2_ping)
{
	/* A PING is acknowledged with its own payload, an acknowledgment is
	 * not answered, and the connection goes on with the next request.
	 */
	static const uint8_t request_ping_get[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PING,
		TEST_HTTP2_PING_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	static const uint8_t ping_payload[] = {
		TEST_HTTP2_PING_PAYLOAD,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_ping_get, sizeof(request_ping_get), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_ping_ack_frame(&offset, ping_payload);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests, test_http2_ping_invalid_length)
{
	/* A PING whose payload is not 8 bytes long is a connection error. */
	static const uint8_t request_ping_short[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PING_SHORT,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_ping_short, sizeof(request_ping_short), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	/* Nothing is answered, the connection is closed. */
	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection should've been closed (%d)", ret);
}

ZTEST(server_function_tests, test_http2_unknown_frame)
{
	/* Frames of unknown types are discarded, with a payload that arrives
	 * in two parts and without one, and the connection goes on with the
	 * next request.
	 */
	static const uint8_t request_unknown_start[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_UNKNOWN_FRAME_HEADER,
		TEST_HTTP2_UNKNOWN_FRAME_PAYLOAD_START,
	};
	static const uint8_t request_unknown_end_get[] = {
		TEST_HTTP2_UNKNOWN_FRAME_PAYLOAD_END,
		TEST_HTTP2_UNKNOWN_FRAME_EMPTY,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_unknown_start, sizeof(request_unknown_start), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	ret = zsock_send(client_fd, request_unknown_end_get, sizeof(request_unknown_end_get), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests, test_http2_push_promise)
{
	/* A PUSH_PROMISE from a client is a connection error. */
	static const uint8_t request_push_promise[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PUSH_PROMISE,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_push_promise, sizeof(request_push_promise), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	/* Nothing is answered, the connection is closed. */
	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection should've been closed (%d)", ret);
}

ZTEST(server_function_tests, test_http2_get_concurrent_streams)
{
	static const uint8_t request_get_2_streams[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
		TEST_HTTP2_HEADERS_GET_INDEX_STREAM_2,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_get_2_streams,
			 sizeof(request_get_2_streams), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	/* Settings frame is expected twice (server settings + settings ACK) */
	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD),
				HTTP2_FLAG_END_STREAM);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_2, NULL, 0,
				HTTP2_FLAG_END_STREAM);
}

#define TEST_STREAM_ID_3               7
#define TEST_STREAM_ID_4               9

/* GET / with user-agent: burst as a literal with incremental indexing (name
 * index 58), which adds it to the dynamic table.
 */
#define TEST_HTTP2_HEADERS_GET_ROOT_ADD_UA(_stream_id) \
	0x00, 0x00, 0x0a, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x84, 0x7a, 0x05, 0x62, 0x75, 0x72, 0x73, 0x74
/* GET / with user-agent taken from the dynamic table (index 62). */
#define TEST_HTTP2_HEADERS_GET_ROOT_INDEXED_UA(_stream_id) \
	0x00, 0x00, 0x04, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x84, 0xbe
/* GET / with "accept: any" as a literal with incremental indexing (name
 * index 19), which adds a second entry to the dynamic table.
 */
#define TEST_HTTP2_HEADERS_GET_ROOT_ADD_ACCEPT(_stream_id) \
	0x00, 0x00, 0x08, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x84, 0x53, 0x03, 0x2a, 0x2f, 0x2a
/* GET / with user-agent taken from the dynamic table as its second
 * newest entry (index 63).
 */
#define TEST_HTTP2_HEADERS_GET_ROOT_INDEXED_UA_63(_stream_id) \
	0x00, 0x00, 0x04, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x84, 0xbf
/* GET / starting with a dynamic table size update to 0, as a client sends
 * after acknowledging the server's SETTINGS.
 */
#define TEST_HTTP2_HEADERS_GET_ROOT_TABLE_ZERO(_stream_id) \
	0x00, 0x00, 0x04, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x20, 0x82, 0x86, 0x84

static void expect_http2_rst_stream_frame(size_t *offset, int stream_id, uint32_t error_code)
{
	struct http2_frame frame;

	test_get_frame_header(offset, &frame);

	zassert_equal(frame.type, HTTP2_RST_STREAM_FRAME, "Expected RST_STREAM frame, got %u",
		      frame.type);
	zassert_equal(frame.stream_identifier, stream_id, "Invalid RST_STREAM frame stream ID");
	zassert_equal(frame.length, HTTP2_RST_STREAM_FRAME_LEN, "Invalid RST_STREAM frame length");

	test_read_data(offset, frame.length);
	zassert_equal(sys_get_be32(buf), error_code, "Unexpected error code %u", sys_get_be32(buf));
	test_consume_data(offset, frame.length);
}

static void expect_http2_static_root_response(size_t *offset, int stream_id)
{
	expect_http2_headers_frame(offset, stream_id, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(offset, stream_id, TEST_STATIC_PAYLOAD, strlen(TEST_STATIC_PAYLOAD),
				HTTP2_FLAG_END_STREAM);
}

/* A browser sends its first requests before it has read the server's
 * SETTINGS, so they use the default dynamic table: the first adds entries,
 * the following ones refer to them. After the SETTINGS ACK the client
 * shrinks the table to 0.
 */
ZTEST(server_function_tests, test_http2_hpack_dynamic_table_burst)
{
	static const uint8_t request_burst[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_HEADERS_GET_ROOT_ADD_UA(TEST_STREAM_ID_1),
		TEST_HTTP2_HEADERS_GET_ROOT_INDEXED_UA(TEST_STREAM_ID_2),
	};
	static const uint8_t request_after_ack[] = {
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_TABLE_ZERO(TEST_STREAM_ID_3),
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_burst, sizeof(request_burst), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_static_root_response(&offset, TEST_STREAM_ID_1);
	if (CONFIG_HTTP_SERVER_HPACK_DYNAMIC_TABLE_COUNT > 0) {
		expect_http2_static_root_response(&offset, TEST_STREAM_ID_2);
	} else {
		/* Without a pool the second request is refused and retried. */
		expect_http2_rst_stream_frame(&offset, TEST_STREAM_ID_2,
					      HTTP2_ERROR_REFUSED_STREAM);
	}

	ret = zsock_send(client_fd, request_after_ack, sizeof(request_after_ack), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_static_root_response(&offset, TEST_STREAM_ID_3);
}

static int connect_second_client(void)
{
	struct net_sockaddr_in sa;
	int fd;

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(fd >= 0, "Failed to create the second client socket (%d)", errno);

	sa.sin_family = NET_AF_INET;
	sa.sin_port = net_htons(SERVER_PORT);
	zassert_equal(zsock_inet_pton(NET_AF_INET, SERVER_IPV4_ADDR, &sa.sin_addr.s_addr), 1,
		      "inet_pton() failed");
	zassert_ok(zsock_connect(fd, (struct net_sockaddr *)&sa, sizeof(sa)),
		   "Failed to connect the second client (%d)", errno);

	return fd;
}

/* With every dynamic table in use, a request that refers to one is refused
 * and the client retries it after its SETTINGS ACK, without the table. The
 * table the first client returns serves the next connection.
 */
ZTEST(server_function_tests, test_http2_hpack_dynamic_table_pool_empty)
{
	static const uint8_t request_take_table[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_HEADERS_GET_ROOT_ADD_UA(TEST_STREAM_ID_1),
	};
	static const uint8_t request_burst[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_HEADERS_GET_ROOT_ADD_UA(TEST_STREAM_ID_1),
		TEST_HTTP2_HEADERS_GET_ROOT_INDEXED_UA(TEST_STREAM_ID_2),
	};
	/* No GOAWAY here: closing the connection would release the table too. */
	static const uint8_t request_release_table[] = {
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_TABLE_ZERO(TEST_STREAM_ID_2),
	};
	static const uint8_t request_retry[] = {
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_TABLE_ZERO(TEST_STREAM_ID_3),
	};
	static const uint8_t request_burst_new_client[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_HEADERS_GET_ROOT_ADD_UA(TEST_STREAM_ID_1),
		TEST_HTTP2_HEADERS_GET_ROOT_INDEXED_UA(TEST_STREAM_ID_2),
		TEST_HTTP2_GOAWAY,
	};
	int first_fd = client_fd;
	int second_fd;
	size_t offset = 0;
	int ret;

	/* One table in the pool, taken by the first client until it acknowledges. */
	if (CONFIG_HTTP_SERVER_HPACK_DYNAMIC_TABLE_COUNT != 1) {
		ztest_test_skip();
	}

	ret = zsock_send(first_fd, request_take_table, sizeof(request_take_table), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_static_root_response(&offset, TEST_STREAM_ID_1);

	/* The second client's first request decodes without a table, the
	 * second one needs it and is refused.
	 */
	second_fd = connect_second_client();
	client_fd = second_fd;
	offset = 0;

	ret = zsock_send(second_fd, request_burst, sizeof(request_burst), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_static_root_response(&offset, TEST_STREAM_ID_1);
	expect_http2_rst_stream_frame(&offset, TEST_STREAM_ID_2, HTTP2_ERROR_REFUSED_STREAM);

	/* The first client acknowledges and the table goes back to the pool.
	 * Its next request is answered, so the ACK has been processed.
	 */
	client_fd = first_fd;
	offset = 0;

	ret = zsock_send(first_fd, request_release_table, sizeof(request_release_table), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_static_root_response(&offset, TEST_STREAM_ID_2);

	/* The second client retries after its ACK, encoded without the table. */
	client_fd = second_fd;
	offset = 0;

	ret = zsock_send(second_fd, request_retry, sizeof(request_retry), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_static_root_response(&offset, TEST_STREAM_ID_3);

	/* A new connection in place of the second client gets the freed table. */
	(void)zsock_close(second_fd);
	second_fd = connect_second_client();
	client_fd = second_fd;
	offset = 0;

	ret = zsock_send(second_fd, request_burst_new_client, sizeof(request_burst_new_client), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_static_root_response(&offset, TEST_STREAM_ID_1);
	expect_http2_static_root_response(&offset, TEST_STREAM_ID_2);

	client_fd = first_fd;
	(void)zsock_close(second_fd);
}

/* A client that added an entry while the pool was empty gets no table
 * later, not even when one is freed before its SETTINGS ACK: that table
 * would miss the entry, and a valid reference to it would be a decoding
 * error instead of a refusal.
 */
ZTEST(server_function_tests, test_http2_hpack_dynamic_table_missed)
{
	static const uint8_t request_add_ua[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_HEADERS_GET_ROOT_ADD_UA(TEST_STREAM_ID_1),
	};
	static const uint8_t request_release_table[] = {
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_TABLE_ZERO(TEST_STREAM_ID_2),
	};
	/* The second entry on a client that missed the table, then a
	 * reference to the first one.
	 */
	static const uint8_t request_refer_to_first[] = {
		TEST_HTTP2_HEADERS_GET_ROOT_ADD_ACCEPT(TEST_STREAM_ID_2),
		TEST_HTTP2_HEADERS_GET_ROOT_INDEXED_UA_63(TEST_STREAM_ID_3),
	};
	static const uint8_t request_after_ack[] = {
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_TABLE_ZERO(TEST_STREAM_ID_4),
		TEST_HTTP2_GOAWAY,
	};
	int first_fd = client_fd;
	int second_fd;
	size_t offset = 0;
	int ret;

	if (CONFIG_HTTP_SERVER_HPACK_DYNAMIC_TABLE_COUNT != 1) {
		ztest_test_skip();
	}

	/* The first client takes the only table. */
	ret = zsock_send(first_fd, request_add_ua, sizeof(request_add_ua), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_static_root_response(&offset, TEST_STREAM_ID_1);

	/* The second client adds an entry with the pool empty. */
	second_fd = connect_second_client();
	client_fd = second_fd;
	offset = 0;

	ret = zsock_send(second_fd, request_add_ua, sizeof(request_add_ua), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_static_root_response(&offset, TEST_STREAM_ID_1);

	/* The first client acknowledges and the table goes back to the pool. */
	client_fd = first_fd;
	offset = 0;

	ret = zsock_send(first_fd, request_release_table, sizeof(request_release_table), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_static_root_response(&offset, TEST_STREAM_ID_2);

	/* The second client's reference to its first entry is refused, not
	 * resolved in a table that never saw it.
	 */
	client_fd = second_fd;
	offset = 0;

	ret = zsock_send(second_fd, request_refer_to_first, sizeof(request_refer_to_first), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_static_root_response(&offset, TEST_STREAM_ID_2);
	expect_http2_rst_stream_frame(&offset, TEST_STREAM_ID_3, HTTP2_ERROR_REFUSED_STREAM);

	/* The connection is still up and serves the client after its ACK. */
	ret = zsock_send(second_fd, request_after_ack, sizeof(request_after_ack), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_static_root_response(&offset, TEST_STREAM_ID_4);

	client_fd = first_fd;
	(void)zsock_close(second_fd);
}

/* After the SETTINGS ACK the dynamic table size is 0, so a reference to
 * the table is a decoding error (RFC 7541, Section 2.3.3) and ends the
 * connection (RFC 9113, Section 4.3): a client that never shrinks its
 * table must not be left retrying refused streams.
 */
ZTEST(server_function_tests, test_http2_hpack_dynamic_table_reference_after_ack)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_HEADERS_GET_ROOT_ADD_UA(TEST_STREAM_ID_1),
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_INDEXED_UA(TEST_STREAM_ID_2),
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "500"}
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, sizeof(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_static_root_response(&offset, TEST_STREAM_ID_1);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2, HTTP2_FLAG_END_HEADERS,
				   expected_headers, 1);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_2, NULL, 0, HTTP2_FLAG_END_STREAM);

	do {
		ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
		zassert_not_equal(ret, -1, "recv() failed (%d)", errno);
	} while (ret > 0);

	zassert_equal(ret, 0, "Connection should've been closed");
}

ZTEST(server_function_tests, test_http2_static_get)
{
	static const uint8_t request_get_static_simple[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_get_static_simple,
			 sizeof(request_get_static_simple), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD),
				HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests, test_http1_static_upgrade_get)
{
	static const char http1_request[] =
		"GET / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	/* Verify HTTP1 switching protocols response. */
	expect_http1_switching_protocols(&offset);

	/* Verify HTTP2 frames. */
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, UPGRADE_STREAM_ID, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD),
				HTTP2_FLAG_END_STREAM);
}

/* Send a request whose Upgrade the server ignores, followed by a GET for the
 * static resource. The server must answer both requests over HTTP/1.1, with
 * one response each.
 */
static void test_http1_upgrade_ignored(const char *request, const char *expected_response)
{
	static const char followup_request[] = "GET / HTTP/1.1\r\n"
					       "Host: 127.0.0.1:8080\r\n"
					       "\r\n";
	static const char followup_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Type: text/html\r\n"
						"Content-Length: 13\r\n"
						"\r\n"
						TEST_STATIC_PAYLOAD;
	const size_t expected_len = strlen(expected_response);
	const size_t total_len = expected_len + sizeof(followup_response) - 1;
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, strlen(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	ret = zsock_send(client_fd, followup_request, sizeof(followup_request) - 1, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, total_len);
	zassert_mem_equal(buf, expected_response, expected_len,
			  "Received data doesn't match expected response");
	zassert_mem_equal(buf + expected_len, followup_response, sizeof(followup_response) - 1,
			  "Received data doesn't match follow-up response");

	/* Give any further response time to arrive */
	k_msleep(100);

	ret = zsock_recv(client_fd, buf + offset, sizeof(buf) - offset, ZSOCK_MSG_DONTWAIT);
	zassert_true(offset == total_len && ret < 0 && errno == EAGAIN,
		     "Unexpected data after the responses");
}

ZTEST(server_function_tests, test_http1_upgrade_unknown_get)
{
	static const char expected_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Type: text/html\r\n"
						"Content-Length: 13\r\n"
						"\r\n"
						TEST_STATIC_PAYLOAD;

	test_http1_upgrade_ignored("GET / HTTP/1.1\r\n"
				   "Host: 127.0.0.1:8080\r\n"
				   "Connection: Upgrade\r\n"
				   "Upgrade: foo/1.0\r\n"
				   "\r\n",
				   expected_response);
}

ZTEST(server_function_tests, test_http1_upgrade_websocket_disabled_get)
{
	static const char expected_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Type: text/html\r\n"
						"Content-Length: 13\r\n"
						"\r\n"
						TEST_STATIC_PAYLOAD;

	Z_TEST_SKIP_IFDEF(CONFIG_HTTP_SERVER_WEBSOCKET);

	test_http1_upgrade_ignored("GET / HTTP/1.1\r\n"
				   "Host: 127.0.0.1:8080\r\n"
				   "Connection: Upgrade\r\n"
				   "Upgrade: websocket\r\n"
				   "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
				   "Sec-WebSocket-Version: 13\r\n"
				   "\r\n",
				   expected_response);
}

ZTEST(server_function_tests, test_http1_upgrade_unknown_post)
{
	static const char expected_response[] = "HTTP/1.1 200 \r\n"
						"Transfer-Encoding: chunked\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n"
						"0\r\n\r\n";

	test_http1_upgrade_ignored("POST /dynamic HTTP/1.1\r\n"
				   "Host: 127.0.0.1:8080\r\n"
				   "Connection: Upgrade\r\n"
				   "Upgrade: foo/1.0\r\n"
				   "Content-Length: 17\r\n"
				   "\r\n"
				   TEST_DYNAMIC_POST_PAYLOAD,
				   expected_response);

	zexpect_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zexpect_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  strlen(TEST_DYNAMIC_POST_PAYLOAD), "Wrong dynamic resource data");
	zexpect_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http1_0_upgrade_ignored)
{
	static const char http1_request[] = "GET / HTTP/1.0\r\n"
					    "Host: 127.0.0.1:8080\r\n"
					    "Connection: Upgrade, HTTP2-Settings\r\n"
					    "Upgrade: h2c\r\n"
					    "HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
					    "\r\n";
	static const char expected_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Type: text/html\r\n"
						"Content-Length: 13\r\n"
						"\r\n"
						TEST_STATIC_PAYLOAD;
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	/* The server closes the connection after the response to HTTP/1.0 */
	do {
		ret = zsock_recv(client_fd, buf + offset, sizeof(buf) - 1 - offset, 0);
		zassert_true(ret >= 0, "recv() failed (%d)", errno);
		offset += (size_t)ret;
	} while (ret > 0 && offset < sizeof(buf) - 1);

	zassert_equal(offset, sizeof(expected_response) - 1, "Unexpected response length");
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

ZTEST(server_function_tests, test_http1_static_get)
{
	static const char http1_request[] =
		"GET / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: text/html\r\n"
		"Content-Length: 13\r\n"
		"\r\n"
		TEST_STATIC_PAYLOAD;
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

/* Common code to verify POST/PUT/PATCH */
static void common_verify_http2_dynamic_post_request(const uint8_t *request,
						     size_t request_len)
{
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	/* The window comes back before the response. */
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_dynamic_post)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_post_dynamic,
						 sizeof(request_post_dynamic));
}

/* Common code to verify POST/PUT/PATCH */
static void common_verify_http1_dynamic_upgrade_post(const char *method)
{
	static const char http1_request[] =
		" /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Content-Length: 17\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n"
		TEST_DYNAMIC_POST_PAYLOAD;
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, method, strlen(method), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	/* Verify HTTP1 switching protocols response. */
	expect_http1_switching_protocols(&offset);

	/* Verify HTTP2 frames. */
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_post)
{
	common_verify_http1_dynamic_upgrade_post("POST");
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_post_split_body)
{
	static const char http1_headers[] = "POST /dynamic HTTP/1.1\r\n"
					    "Host: 127.0.0.1:8080\r\n"
					    "Content-Length: 17\r\n"
					    "Connection: Upgrade, HTTP2-Settings\r\n"
					    "Upgrade: h2c\r\n"
					    "HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
					    "\r\n";
	size_t offset = 0;
	int ret;

	memset(buf, 0, sizeof(buf));

	ret = zsock_send(client_fd, http1_headers, strlen(http1_headers), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	/* Let the server process the headers before the body arrives */
	k_msleep(100);

	ret = zsock_send(client_fd, TEST_DYNAMIC_POST_PAYLOAD,
			 strlen(TEST_DYNAMIC_POST_PAYLOAD), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zexpect_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zexpect_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  strlen(TEST_DYNAMIC_POST_PAYLOAD), "Wrong dynamic resource data");
	zexpect_true(dynamic_complete, "Callback not called with transaction complete status");
}

/* An upgrade POST without a body is finished by the headers call, and only once. */
ZTEST(server_function_tests, test_http1_dynamic_upgrade_post_no_body)
{
	static const char http1_request[] =
		"POST /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Content-Length: 0\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	/* Give a frame from a second final callback time to arrive */
	k_msleep(100);

	ret = zsock_recv(client_fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zassert_true(offset == 0 && ret < 0 && errno == EAGAIN, "Unexpected trailing data");
	zassert_equal(dynamic_final_count, 1, "Final data reported %d times", dynamic_final_count);
	zassert_equal(dynamic_payload_len, 0, "Wrong dynamic resource length");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

/* A chunked upgrade POST whose last chunk arrives in its own read is finished only once. */
ZTEST(server_function_tests, test_http1_dynamic_upgrade_post_chunked_last_read)
{
	static const char http1_request[] =
		"POST /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Transfer-Encoding: chunked\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n"
		"11\r\n"
		TEST_DYNAMIC_POST_PAYLOAD "\r\n";
	static const char last_chunk[] = "0\r\n\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);

	/* Let the server process the first chunk before the last one is sent */
	k_msleep(100);

	ret = zsock_send(client_fd, last_chunk, strlen(last_chunk), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	/* Give a frame from a second final callback time to arrive */
	k_msleep(100);

	ret = zsock_recv(client_fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zassert_true(offset == 0 && ret < 0 && errno == EAGAIN, "Unexpected trailing data");
	zassert_equal(dynamic_final_count, 1, "Final data reported %d times", dynamic_final_count);
	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD, dynamic_payload_len,
			  "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

/* Common code to verify POST/PUT/PATCH */
static void common_verify_http1_dynamic_post(const char *method)
{
	static const char http1_request[] =
		" /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Content-Length: 17\r\n"
		"\r\n"
		TEST_DYNAMIC_POST_PAYLOAD;
	static const char expected_response[] = "HTTP/1.1 200 \r\n"
						"Transfer-Encoding: chunked\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n"
						"0\r\n\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, method, strlen(method), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http1_dynamic_post)
{
	common_verify_http1_dynamic_post("POST");
}

/* Send a chunked POST in the given parts and verify the application gets only the chunk data */
static void verify_http1_dynamic_post_chunked(const char *const parts[], size_t part_count)
{
	static const char expected_response[] = "HTTP/1.1 200 \r\n"
						"Transfer-Encoding: chunked\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n"
						"0\r\n\r\n";
	size_t offset = 0;
	int ret;

	for (size_t i = 0; i < part_count; i++) {
		if (i > 0) {
			/* Let the server process the previous part on its own */
			k_msleep(100);
		}

		ret = zsock_send(client_fd, parts[i], strlen(parts[i]), 0);
		zassert_not_equal(ret, -1, "send() failed (%d)", errno);
	}

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http1_dynamic_post_chunked)
{
	static const char *const parts[] = {
		"POST /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Transfer-Encoding: chunked\r\n"
		"\r\n"
		"5\r\nTest \r\n"
		"c\r\ndynamic POST\r\n"
		"0\r\n\r\n",
	};

	verify_http1_dynamic_post_chunked(parts, ARRAY_SIZE(parts));
}

ZTEST(server_function_tests, test_http1_dynamic_post_chunked_fragmented)
{
	static const char *const parts[] = {
		"POST /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Transfer-Encoding: chunked\r\n"
		"\r\n"
		"5\r\nTest \r\n"
		"c\r\ndyna",
		"mic POST\r\n"
		"0\r\n\r\n",
	};

	verify_http1_dynamic_post_chunked(parts, ARRAY_SIZE(parts));
}

ZTEST(server_function_tests, test_http1_dynamic_post_chunked_framing_only)
{
	static const char *const parts[] = {
		"POST /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Transfer-Encoding: chunked\r\n"
		"\r\n"
		"5\r\nTest ",
		"\r\nc\r\n",
		"dynamic POST",
		"\r\n0\r\n\r\n",
	};

	verify_http1_dynamic_post_chunked(parts, ARRAY_SIZE(parts));
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_post_chunked)
{
	static const char http1_request[] =
		"POST /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Transfer-Encoding: chunked\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n"
		"5\r\nTest \r\n"
		"c\r\ndynamic POST\r\n"
		"0\r\n\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

static void common_verify_http2_dynamic_get_request(const uint8_t *request,
						    size_t request_len)
{
	size_t offset = 0;
	int ret;

	dynamic_payload_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
	memcpy(dynamic_payload, TEST_DYNAMIC_GET_PAYLOAD, dynamic_payload_len);

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_DYNAMIC_GET_PAYLOAD,
				strlen(TEST_DYNAMIC_GET_PAYLOAD), HTTP2_FLAG_END_STREAM);
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

/* HPACK-encoded "GET /large_body" request */
#define TEST_HTTP2_HEADERS_GET_LARGE_BODY_STREAM_1 \
	0x00, 0x00, 0x0f, 0x01, 0x05, 0x00, 0x00, 0x00, TEST_STREAM_ID_1, \
	0x82, 0x86, 0x04, 0x0b, 0x2f, 0x6c, 0x61, 0x72, 0x67, 0x65, 0x5f, 0x62, \
	0x6f, 0x64, 0x79

/* A body larger than the largest frame the client accepts has to be sent in
 * several data frames, the last of them ending the stream.
 */
ZTEST(server_function_tests, test_http2_dynamic_get_large_body)
{
	static const uint8_t request_get_large_body[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_LARGE_BODY_STREAM_1,
	};
	size_t offset = 0;
	size_t pos = 0;
	int ret;

	for (size_t i = 0; i < sizeof(large_body); i++) {
		large_body[i] = test_pattern_byte(i);
	}

	ret = zsock_send(client_fd, request_get_large_body, sizeof(request_get_large_body), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame_pattern(&offset, TEST_STREAM_ID_1, TEST_LARGE_BODY_FRAME_SIZE, 0,
					&pos);
	expect_http2_data_frame_pattern(&offset, TEST_STREAM_ID_1,
					TEST_LARGE_BODY_SIZE - TEST_LARGE_BODY_FRAME_SIZE,
					HTTP2_FLAG_END_STREAM, &pos);
}

ZTEST(server_function_tests, test_http2_dynamic_get)
{
	static const uint8_t request_get_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_get_request(request_get_dynamic,
						sizeof(request_get_dynamic));
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_get)
{
	static const char http1_request[] =
		"GET /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n";
	size_t offset = 0;
	int ret;

	dynamic_payload_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
	memcpy(dynamic_payload, TEST_DYNAMIC_GET_PAYLOAD, dynamic_payload_len);

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	/* Verify HTTP1 switching protocols response. */
	expect_http1_switching_protocols(&offset);

	/* Verify HTTP2 frames. */
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, UPGRADE_STREAM_ID, TEST_DYNAMIC_GET_PAYLOAD,
				strlen(TEST_DYNAMIC_GET_PAYLOAD), HTTP2_FLAG_END_STREAM);
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http1_dynamic_get)
{
	static const char http1_request[] =
		"GET /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"\r\n";
	static const char expected_response[] = "HTTP/1.1 200 \r\n"
						"Transfer-Encoding: chunked\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n"
						"10\r\n" TEST_DYNAMIC_GET_PAYLOAD "\r\n"
						"0\r\n\r\n";
	size_t offset = 0;
	int ret;

	dynamic_payload_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
	memcpy(dynamic_payload, TEST_DYNAMIC_GET_PAYLOAD, dynamic_payload_len);

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_dynamic_put)
{
	static const uint8_t request_put_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_PUT_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_PUT_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_put_dynamic,
						 sizeof(request_put_dynamic));
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_put)
{
	common_verify_http1_dynamic_upgrade_post("PUT");
}

ZTEST(server_function_tests, test_http1_dynamic_put)
{
	common_verify_http1_dynamic_post("PUT");
}

ZTEST(server_function_tests, test_http2_dynamic_patch)
{
	static const uint8_t request_patch_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_PATCH_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_PATCH_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_patch_dynamic,
						 sizeof(request_patch_dynamic));
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_patch)
{
	common_verify_http1_dynamic_upgrade_post("PATCH");
}

ZTEST(server_function_tests, test_http1_dynamic_patch)
{
	common_verify_http1_dynamic_post("PATCH");
}

ZTEST(server_function_tests, test_http2_dynamic_delete)
{
	static const uint8_t request_delete_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_DELETE_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_delete_dynamic,
			 sizeof(request_delete_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   NULL, 0);
}

/* HEAD is answered with the headers of a response, without the application. */
ZTEST(server_function_tests, test_http2_dynamic_head)
{
	static const uint8_t request_head_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_HEAD_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "content-type", .value = "text/plain"},
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_head_dynamic, sizeof(request_head_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, ARRAY_SIZE(expected_headers));
	zassert_false(dynamic_complete, "Application called for HEAD");
}

/* HEAD on one stream does not release a resource the client holds for a
 * request on another stream, here a POST that still waits for its body.
 */
ZTEST(server_function_tests, test_http2_dynamic_head_keeps_holder)
{
	static const uint8_t request_post_head[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_HEADERS_HEAD_DYNAMIC_STREAM_2,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_post_head, sizeof(request_post_head), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	/* Let the server finish with the HEAD request. */
	k_msleep(10);
	zassert_not_null(dynamic_detail.holder, "HEAD released the resource of the POST");
}

/* HEAD does not need the resource, so it is answered while another client
 * holds it, and the connection stays open.
 */
ZTEST(server_function_tests, test_http2_dynamic_head_other_holder)
{
	static const uint8_t request_head_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_HEAD_DYNAMIC_STREAM_1,
	};
	static const uint8_t request_head_dynamic_2[] = {
		TEST_HTTP2_HEADERS_HEAD_DYNAMIC_STREAM_2,
	};
	static struct http_client_ctx other_client;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
	};
	size_t offset = 0;
	int ret;

	dynamic_detail.holder = &other_client;

	ret = zsock_send(client_fd, request_head_dynamic, sizeof(request_head_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, ARRAY_SIZE(expected_headers));

	ret = zsock_send(client_fd, request_head_dynamic_2, sizeof(request_head_dynamic_2), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, ARRAY_SIZE(expected_headers));
	zassert_equal(dynamic_detail.holder, &other_client, "HEAD changed the holder");
}

ZTEST(server_function_tests, test_http2_dynamic_options)
{
	static const uint8_t request_options_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_OPTIONS_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_options_dynamic, sizeof(request_options_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, ARRAY_SIZE(expected_headers));

	/* Let the server finish with the request. */
	k_msleep(10);
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

/* While a POST on one stream still waits for its body, a request for the same
 * resource on another stream of the client is refused on that stream only. It
 * neither calls the application nor releases the resource of the POST.
 */
static void common_verify_http2_dynamic_in_use(const uint8_t *request, size_t request_len)
{
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "409"},
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, ARRAY_SIZE(expected_headers));

	/* Let the server finish with the refused request. */
	k_msleep(10);
	zassert_not_null(dynamic_detail.holder, "The resource of the POST was released");
	zassert_false(dynamic_complete, "Application called for the refused request");

	/* The connection is still open, the POST can go on. */
	ret = zsock_recv(client_fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, -1, "Connection closed or unexpected data (%d)", ret);
	zassert_equal(errno, EAGAIN, "Unexpected errno (%d)", errno);
}

/* A refused POST still sends its body. The body is dropped, and the POST on
 * the first stream completes with its own data.
 */
ZTEST(server_function_tests, test_http2_dynamic_post_in_use)
{
	static const uint8_t request_post_post[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_2,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_2,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "409"},
	};
	struct http2_frame frame;
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_post_post, sizeof(request_post_post), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, ARRAY_SIZE(expected_headers));

	/* The window updates for both bodies, and the response to the first POST. */
	do {
		test_get_frame_header(&offset, &frame);
		zassert_true(frame.type == HTTP2_WINDOW_UPDATE_FRAME ||
			     frame.type == HTTP2_HEADERS_FRAME,
			     "Unexpected frame type %u", frame.type);
		test_read_data(&offset, frame.length);
		test_consume_data(&offset, frame.length);
	} while (frame.type != HTTP2_HEADERS_FRAME);

	zassert_equal(frame.stream_identifier, TEST_STREAM_ID_1, "Invalid headers frame stream ID");
	zassert_equal(frame.flags, HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
		      "Unexpected flags received (%x)", frame.flags);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD, dynamic_payload_len,
			  "Wrong dynamic resource data");
	zassert_equal(dynamic_final_count, 1, "Final data reported %d times", dynamic_final_count);
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_dynamic_options_in_use)
{
	static const uint8_t request_post_options[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_HEADERS_OPTIONS_DYNAMIC_STREAM_2,
	};

	common_verify_http2_dynamic_in_use(request_post_options, sizeof(request_post_options));
}

ZTEST(server_function_tests, test_http2_dynamic_get_in_use)
{
	static const uint8_t request_post_get[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_HEADERS_GET_DYNAMIC_STREAM_2,
	};

	common_verify_http2_dynamic_in_use(request_post_get, sizeof(request_post_get));
}

/* A method the resource does not support is refused with 405, as over HTTP/1. */
ZTEST(server_function_tests, test_http2_dynamic_options_not_allowed)
{
	static const uint8_t request_options_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_OPTIONS_PARAMS_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "405"},
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_options_dynamic, sizeof(request_options_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, ARRAY_SIZE(expected_headers));
}

ZTEST(server_function_tests, test_http1_dynamic_head)
{
	static const char http1_request[] =
		"HEAD /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"\r\n";
	static const char expected_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
	zassert_false(dynamic_complete, "Application called for HEAD");
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_delete)
{
	static const char http1_request[] =
		"DELETE /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	/* Verify HTTP1 switching protocols response. */
	expect_http1_switching_protocols(&offset);

	/* Verify HTTP2 frames. */
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   NULL, 0);
}

/* Send the headers of a request and then its body in pieces. The server
 * processes each part before the next one arrives.
 */
static void send_request_in_pieces(const char *const pieces[], size_t count)
{
	int ret;

	for (size_t i = 0; i < count; i++) {
		ret = zsock_send(client_fd, pieces[i], strlen(pieces[i]), 0);
		zassert_not_equal(ret, -1, "send() failed (%d)", errno);

		k_msleep(100);
	}
}

/* Client connection preface, sent after the response to an upgrade request */
static const uint8_t upgrade_client_preface[] = {
	TEST_HTTP2_MAGIC,
	TEST_HTTP2_SETTINGS,
};

/* The server acknowledges the client settings and sends nothing else. */
static void expect_http2_settings_ack_only(size_t *offset)
{
	int ret;

	expect_http2_settings_frame(offset, true);
	zexpect_equal(*offset, 0, "%zu bytes received after the settings ACK", *offset);

	k_msleep(100);

	ret = zsock_recv(client_fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zexpect_true(ret < 0 && errno == EAGAIN, "Unexpected data or close (%d)", ret);
}

/* After the response to the upgrade request, send the client connection
 * preface.
 */
static void expect_http2_after_upgrade_response(size_t *offset)
{
	int ret;

	ret = zsock_send(client_fd, upgrade_client_preface, sizeof(upgrade_client_preface), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_settings_ack_only(offset);
}

ZTEST(server_function_tests, test_http1_static_upgrade_get_body_in_pieces)
{
	static const char *const request[] = {
		"GET / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Content-Length: 8\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n",
		"abcd",
		"efgh",
	};
	size_t offset = 0;

	memset(buf, 0, sizeof(buf));

	send_request_in_pieces(request, ARRAY_SIZE(request));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, UPGRADE_STREAM_ID, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);
	expect_http2_after_upgrade_response(&offset);
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_get_body_in_pieces)
{
	static const char *const request[] = {
		"GET /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Content-Length: 8\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n",
		"abcd",
		"efgh",
	};
	size_t offset = 0;

	dynamic_payload_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
	memcpy(dynamic_payload, TEST_DYNAMIC_GET_PAYLOAD, dynamic_payload_len);
	memset(buf, 0, sizeof(buf));

	send_request_in_pieces(request, ARRAY_SIZE(request));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, UPGRADE_STREAM_ID, TEST_DYNAMIC_GET_PAYLOAD,
				strlen(TEST_DYNAMIC_GET_PAYLOAD), HTTP2_FLAG_END_STREAM);
	expect_http2_after_upgrade_response(&offset);
	zexpect_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http1_dynamic_upgrade_post_body_in_pieces)
{
	static const char *const request[] = {
		"POST /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Content-Length: 17\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n",
		"Test dyn",
		"amic POST",
	};
	size_t offset = 0;

	memset(buf, 0, sizeof(buf));

	send_request_in_pieces(request, ARRAY_SIZE(request));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);
	expect_http2_after_upgrade_response(&offset);

	zexpect_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zexpect_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  strlen(TEST_DYNAMIC_POST_PAYLOAD), "Wrong dynamic resource data");
	zexpect_true(dynamic_complete, "Callback not called with transaction complete status");
}

/* The client sends the connection preface as soon as it has sent the body,
 * so the last piece of the body and the preface can arrive together.
 */
ZTEST(server_function_tests, test_http1_dynamic_upgrade_post_body_with_preface)
{
	static const char *const request[] = {
		"POST /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Content-Length: 17\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n",
		"Test dyn",
	};
	static const char body_end[] = "amic POST";
	uint8_t data[sizeof(body_end) - 1 + sizeof(upgrade_client_preface)];
	size_t offset = 0;
	int ret;

	memcpy(data, body_end, sizeof(body_end) - 1);
	memcpy(data + sizeof(body_end) - 1, upgrade_client_preface,
	       sizeof(upgrade_client_preface));
	memset(buf, 0, sizeof(buf));

	send_request_in_pieces(request, ARRAY_SIZE(request));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);

	ret = zsock_send(client_fd, data, sizeof(data), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);
	expect_http2_settings_ack_only(&offset);

	zexpect_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zexpect_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  strlen(TEST_DYNAMIC_POST_PAYLOAD), "Wrong dynamic resource data");
	zexpect_true(dynamic_complete, "Callback not called with transaction complete status");
}

#if defined(CONFIG_HTTP_SERVER_WEBSOCKET)
static K_SEM_DEFINE(ws_connected, 0, 1);
static int ws_sock = -1;
static size_t ws_connect_count;

static int ws_cb(int ws_socket, struct http_request_ctx *request_ctx, void *user_data)
{
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	ws_sock = ws_socket;
	ws_connect_count++;
	k_sem_give(&ws_connected);

	return 0;
}

static uint8_t ws_buffer[64];

static struct http_resource_detail_websocket ws_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_WEBSOCKET,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.cb = ws_cb,
	.data_buffer = ws_buffer,
	.data_buffer_len = sizeof(ws_buffer),
};

HTTP_RESOURCE_DEFINE(ws_resource, test_http_service, "/ws", &ws_detail);

ZTEST(server_function_tests, test_http1_websocket_upgrade_body_in_pieces)
{
	static const char *const request[] = {
		"GET /ws HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
		"Sec-WebSocket-Version: 13\r\n"
		"Content-Length: 8\r\n"
		"\r\n",
		"abcd",
		"efgh",
	};
	static const char switching_protocols[] = "HTTP/1.1 101 Switching Protocols\r\n";
	/* Accept value for the key above, RFC 6455 section 1.3 */
	static const char accept[] = "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n";
	/* Masked text frame carrying "Hello", RFC 6455 section 5.7 */
	static const uint8_t ws_hello[] = {
		0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58,
	};
	uint8_t msg[sizeof("Hello")];
	uint32_t message_type = 0;
	uint64_t remaining = 0;
	size_t offset = 0;
	char *end;
	int ret;

	ws_sock = -1;
	ws_connect_count = 0;
	k_sem_reset(&ws_connected);
	memset(buf, 0, sizeof(buf));

	send_request_in_pieces(request, ARRAY_SIZE(request));

	do {
		ret = zsock_recv(client_fd, buf + offset, sizeof(buf) - 1 - offset, 0);
		zassert_true(ret > 0, "recv() failed (%d)", errno);
		offset += ret;
		end = strstr((char *)buf, "\r\n\r\n");
	} while (end == NULL);

	zexpect_mem_equal(buf, switching_protocols, strlen(switching_protocols),
			  "Unexpected response:\n%s", (char *)buf);
	zexpect_not_null(strstr((char *)buf, accept), "No valid Sec-WebSocket-Accept");
	zexpect_equal(offset, (size_t)(end + 4 - (char *)buf), "Data after the 101 response:\n%s",
		      (char *)buf);

	zassert_ok(k_sem_take(&ws_connected, K_SECONDS(1)), "WebSocket callback not called");

	/* The client sends WebSocket data on the switched connection */
	ret = zsock_send(client_fd, ws_hello, sizeof(ws_hello), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	ret = websocket_recv_msg(ws_sock, msg, sizeof(msg), &message_type, &remaining,
				 MSEC_PER_SEC);
	zexpect_equal(ret, strlen("Hello"), "Wrong WebSocket message length (%d)", ret);
	zexpect_mem_equal(msg, "Hello", strlen("Hello"), "Wrong WebSocket message");
	zexpect_true((message_type & WEBSOCKET_FLAG_TEXT) != 0, "Not a text message");

	k_msleep(100);

	ret = zsock_recv(client_fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zexpect_true(ret < 0 && errno == EAGAIN, "Unexpected data or close (%d)", ret);
	zexpect_equal(ws_connect_count, 1, "WebSocket callback called %zu times", ws_connect_count);

	(void)websocket_unregister(ws_sock);
}
#endif /* CONFIG_HTTP_SERVER_WEBSOCKET */

ZTEST(server_function_tests, test_http1_dynamic_delete)
{
	static const char http1_request[] =
		"DELETE /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"\r\n";
	static const char expected_response[] = "HTTP/1.1 200 \r\n"
						"Transfer-Encoding: chunked\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n"
						"0\r\n\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

struct http1_exchange {
	const char *request;
	const char *response;
};

/* Follow-up requests whose responses differ from the response under test */
static const struct http1_exchange followup_delete = {
	.request = "DELETE /dynamic HTTP/1.1\r\n"
		   "Host: 127.0.0.1:8080\r\n"
		   "\r\n",
	.response = "HTTP/1.1 200 \r\n"
		    "Transfer-Encoding: chunked\r\n"
		    "Content-Type: text/plain\r\n"
		    "\r\n"
		    "0\r\n\r\n",
};

static const struct http1_exchange followup_static_get = {
	.request = "GET / HTTP/1.1\r\n"
		   "Host: 127.0.0.1:8080\r\n"
		   "\r\n",
	.response = "HTTP/1.1 200 OK\r\n"
		    "Content-Type: text/html\r\n"
		    "Content-Length: 13\r\n"
		    "\r\n"
		    TEST_STATIC_PAYLOAD,
};

static size_t count_http1_status_lines(void)
{
	const char *pos = strstr((const char *)buf, "HTTP/1.1 ");
	size_t count = 0;

	while (pos != NULL) {
		count++;
		pos = strstr(pos + 1, "HTTP/1.1 ");
	}

	return count;
}

/* Send a request whose body arrives after the server has processed the
 * headers, then a follow-up request on the same connection. The server must
 * send exactly one response to the first request, followed by the response to
 * the follow-up request.
 */
static void test_http1_split_body(const char *headers, const char *body,
				  const char *expected_response,
				  const struct http1_exchange *followup)
{
	const size_t expected_len = strlen(expected_response);
	const size_t followup_len = strlen(followup->response);
	size_t offset = 0;
	int ret;

	memset(buf, 0, sizeof(buf));

	ret = zsock_send(client_fd, headers, strlen(headers), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	/* Let the server process the headers before the body arrives */
	k_msleep(100);

	ret = zsock_send(client_fd, body, strlen(body), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	k_msleep(100);

	test_read_data(&offset, expected_len);
	zassert_mem_equal(buf, expected_response, expected_len,
			  "Received data doesn't match expected response");

	/* The dynamic resource callback fails on a second completion */
	dynamic_complete = false;

	ret = zsock_send(client_fd, followup->request, strlen(followup->request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	while (offset < expected_len + followup_len ||
	       memcmp(buf + offset - followup_len, followup->response, followup_len) != 0) {
		zassert_true(offset < sizeof(buf) - 1, "Too much data received");
		ret = zsock_recv(client_fd, buf + offset, sizeof(buf) - 1 - offset, 0);
		zassert_true(ret > 0, "recv() failed (%d)", errno);
		offset += ret;
	}

	zexpect_equal(count_http1_status_lines(), 2,
		      "Expected one response to each of the two requests:\n%s", (char *)buf);
}

ZTEST(server_function_tests, test_http1_static_get_split_body)
{
	static const char expected_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Type: text/html\r\n"
						"Content-Length: 13\r\n"
						"\r\n"
						TEST_STATIC_PAYLOAD;

	test_http1_split_body("GET / HTTP/1.1\r\n"
			      "Host: 127.0.0.1:8080\r\n"
			      "Content-Length: 4\r\n"
			      "\r\n",
			      "abcd", expected_response, &followup_delete);
}

ZTEST(server_function_tests, test_http1_static_post_split_body)
{
	static const char expected_response[] = "HTTP/1.1 405 Method Not Allowed\r\n"
						"Content-Length: 18\r\n"
						"\r\n"
						"Method Not Allowed";

	test_http1_split_body("POST / HTTP/1.1\r\n"
			      "Host: 127.0.0.1:8080\r\n"
			      "Content-Length: 13\r\n"
			      "\r\n",
			      TEST_STATIC_PAYLOAD, expected_response, &followup_delete);
}

ZTEST(server_function_tests, test_http1_not_found_split_body)
{
	static const char expected_response[] = "HTTP/1.1 404 Not Found\r\n"
						"Content-Length: 9\r\n"
						"\r\n"
						"Not Found";

	test_http1_split_body("POST /not_found HTTP/1.1\r\n"
			      "Host: 127.0.0.1:8080\r\n"
			      "Content-Length: 4\r\n"
			      "\r\n",
			      "abcd", expected_response, &followup_delete);
}

ZTEST(server_function_tests, test_http1_dynamic_get_split_body)
{
	static const char expected_response[] = "HTTP/1.1 200 \r\n"
						"Transfer-Encoding: chunked\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n"
						"10\r\n" TEST_DYNAMIC_GET_PAYLOAD "\r\n"
						"0\r\n\r\n";

	dynamic_payload_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
	memcpy(dynamic_payload, TEST_DYNAMIC_GET_PAYLOAD, dynamic_payload_len);

	test_http1_split_body("GET /dynamic HTTP/1.1\r\n"
			      "Host: 127.0.0.1:8080\r\n"
			      "Content-Length: 4\r\n"
			      "\r\n",
			      "abcd", expected_response, &followup_static_get);
}

ZTEST(server_function_tests, test_http1_dynamic_post_split_body)
{
	static const char expected_response[] = "HTTP/1.1 200 \r\n"
						"Transfer-Encoding: chunked\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n"
						"0\r\n\r\n";

	test_http1_split_body("POST /dynamic HTTP/1.1\r\n"
			      "Host: 127.0.0.1:8080\r\n"
			      "Content-Length: 17\r\n"
			      "\r\n",
			      TEST_DYNAMIC_POST_PAYLOAD, expected_response, &followup_static_get);

	zexpect_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zexpect_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  strlen(TEST_DYNAMIC_POST_PAYLOAD), "Wrong dynamic resource data");
}

ZTEST(server_function_tests, test_http1_0_upgrade_split_body)
{
	static const char headers[] = "GET / HTTP/1.0\r\n"
				      "Host: 127.0.0.1:8080\r\n"
				      "Connection: Upgrade, HTTP2-Settings\r\n"
				      "Upgrade: h2c\r\n"
				      "HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
				      "Content-Length: 4\r\n"
				      "\r\n";
	static const char body[] = "abcd";
	static const char expected_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Type: text/html\r\n"
						"Content-Length: 13\r\n"
						"\r\n"
						TEST_STATIC_PAYLOAD;
	size_t offset = 0;
	int ret;

	memset(buf, 0, sizeof(buf));

	ret = zsock_send(client_fd, headers, strlen(headers), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	/* Let the server process the headers before the body arrives */
	k_msleep(100);

	ret = zsock_send(client_fd, body, strlen(body), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	/* The server closes the connection after the response to HTTP/1.0 */
	do {
		ret = zsock_recv(client_fd, buf + offset, sizeof(buf) - 1 - offset, 0);
		zassert_true(ret >= 0, "recv() failed (%d)", errno);
		offset += (size_t)ret;
	} while (ret > 0 && offset < sizeof(buf) - 1);

	zexpect_equal(count_http1_status_lines(), 1, "Expected one response:\n%s", (char *)buf);
	zexpect_equal(offset, sizeof(expected_response) - 1, "Unexpected response length");
	zexpect_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

ZTEST(server_function_tests, test_http1_connection_close)
{
	static const char http1_request_1[] =
		"GET / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"\r\n";
	static const char http1_request_2[] =
		"GET / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"Connection: close\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: text/html\r\n"
		"Content-Length: 13\r\n"
		"\r\n"
		TEST_STATIC_PAYLOAD;
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request_1, strlen(http1_request_1), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
	test_consume_data(&offset, sizeof(expected_response) - 1);

	/* With no connection: close, the server shall serve another request on
	 * the same connection.
	 */
	ret = zsock_send(client_fd, http1_request_2, strlen(http1_request_2), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
	test_consume_data(&offset, sizeof(expected_response) - 1);

	/* Second request included connection: close, so we should expect the
	 * connection to be closed now.
	 */
	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection should've been closed");
}

ZTEST(server_function_tests, test_http1_dynamic_get_params)
{
	static const char http1_request[] =
		"GET /params?a=1&b=two HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response[] = "HTTP/1.1 200 \r\n"
						"Transfer-Encoding: chunked\r\n"
						"Content-Type: text/plain\r\n"
						"\r\n"
						"0\r\n\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");

	/* The parameters start right after the matched resource path, so the
	 * length of that path must have been kept for this request.
	 */
	zassert_str_equal(params_received, "?a=1&b=two", "Unexpected GET parameters");
}

ZTEST(server_function_tests, test_http2_post_data_with_padding)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_PADDED,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_post_dynamic,
						 sizeof(request_post_dynamic));
}

/* A frame too short for the field its flag announces is malformed and ends
 * the connection. The frame is followed by another one, as the server only
 * handles a frame once it has some payload buffered.
 */
static void common_verify_http2_short_field(const uint8_t *request, size_t request_len)
{
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	do {
		ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
		zassert_not_equal(ret, -1, "recv() failed (%d)", errno);
	} while (ret > 0);

	zassert_equal(ret, 0, "Connection should've been closed");
}

ZTEST(server_function_tests, test_http2_header_table_size_update_before_ack)
{
	/* Until the client acknowledges the server's SETTINGS, a dynamic table
	 * size update up to the protocol default of 4096 is valid.
	 */
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_HEADERS_GET_ROOT_TABLE_SIZE_4096_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, sizeof(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);
}

/* A frame that breaks a rule of SETTINGS or of flow control is a connection
 * error and ends the connection.
 */
static void common_verify_http2_connection_error(const uint8_t *request, size_t request_len)
{
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	do {
		ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
		zassert_not_equal(ret, -1, "recv() failed (%d)", errno);
	} while (ret > 0);

	zassert_equal(ret, 0, "Connection should've been closed");
}

ZTEST(server_function_tests, test_http2_settings_on_stream)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, TEST_STREAM_ID_1,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_settings_ack_with_payload)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		0x00, 0x00, 0x06, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x03, 0x00, 0x00, 0x00, 0x64,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_settings_partial_setting)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		0x00, 0x00, 0x05, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x03, 0x00, 0x00, 0x00,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_settings_enable_push_invalid)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_ENABLE_PUSH, 2U),
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_settings_initial_window_too_large)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_INITIAL_WINDOW_SIZE, TEST_HTTP2_MAX_WINDOW + 1U),
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_settings_max_frame_size_too_small)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_MAX_FRAME_SIZE, 16383U),
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_settings_max_frame_size_too_large)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_MAX_FRAME_SIZE, 0x1000000U),
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

/* Values at the limits and unknown settings are accepted */
ZTEST(server_function_tests, test_http2_settings_valid)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		0x00, 0x00, 0x24, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, HTTP2_SETTINGS_ENABLE_PUSH, TEST_BE32(0U),
		0x00, HTTP2_SETTINGS_ENABLE_PUSH, TEST_BE32(1U),
		0x00, HTTP2_SETTINGS_INITIAL_WINDOW_SIZE, TEST_BE32(TEST_HTTP2_MAX_WINDOW),
		0x00, HTTP2_SETTINGS_MAX_FRAME_SIZE, TEST_BE32(16384U),
		0x00, HTTP2_SETTINGS_MAX_FRAME_SIZE, TEST_BE32(0xffffffU),
		0xab, 0xcd, TEST_BE32(0xffffffffU),
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, sizeof(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests, test_http2_window_update_length)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		0x00, 0x00, 0x05, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x01, 0x00,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_window_update_zero)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_WINDOW_UPDATE(0x00, 0U),
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_window_update_zero_on_stream)
{
	/* The request body is still expected on the stream */
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1, 0U),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_window_update_overflow)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_WINDOW_UPDATE(0x00, TEST_HTTP2_MAX_WINDOW - TEST_HTTP2_INITIAL_WINDOW),
		TEST_HTTP2_WINDOW_UPDATE(0x00, 1U),
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_window_update_overflow_on_stream)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1,
					 TEST_HTTP2_MAX_WINDOW - TEST_HTTP2_INITIAL_WINDOW + 1U),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

/* A larger initial window applies to the open streams, and must not take
 * them past the maximum.
 */
ZTEST(server_function_tests, test_http2_settings_initial_window_overflow)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1, 1U),
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_INITIAL_WINDOW_SIZE, TEST_HTTP2_MAX_WINDOW),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

/* Windows raised exactly to the maximum, on the connection, on a stream and
 * through the initial window, keep the connection up.
 */
ZTEST(server_function_tests, test_http2_window_update_to_max)
{
	static const uint8_t request_window_update[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_WINDOW_UPDATE(0x00, TEST_HTTP2_MAX_WINDOW - TEST_HTTP2_INITIAL_WINDOW),
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1,
					 TEST_HTTP2_MAX_WINDOW - TEST_HTTP2_INITIAL_WINDOW),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_window_update,
						 sizeof(request_window_update));
}

/* A dynamic POST with one SETTINGS frame of the client besides the first one */
static void common_verify_http2_dynamic_post_settings(const uint8_t *request, size_t request_len)
{
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_settings_frame(&offset, true);
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_settings_initial_window_to_max)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_INITIAL_WINDOW_SIZE, TEST_HTTP2_MAX_WINDOW),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_settings(request, sizeof(request));
}

/* A larger initial window raises the window of an open stream */
ZTEST(server_function_tests, test_http2_settings_initial_window_raised)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_INITIAL_WINDOW_SIZE, TEST_HTTP2_MAX_WINDOW),
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1, 1U),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
	};

	common_verify_http2_connection_error(request, sizeof(request));
}

/* A smaller initial window lowers the window of an open stream */
ZTEST(server_function_tests, test_http2_settings_initial_window_lowered)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_INITIAL_WINDOW_SIZE, 0U),
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1, TEST_HTTP2_MAX_WINDOW),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_settings(request, sizeof(request));
}

/* A stream opened after a SETTINGS_INITIAL_WINDOW_SIZE starts with that window */
ZTEST(server_function_tests, test_http2_settings_initial_window_new_stream)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_SETTING(HTTP2_SETTINGS_INITIAL_WINDOW_SIZE, 0U),
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1, TEST_HTTP2_MAX_WINDOW),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_settings(request, sizeof(request));
}

/* The data the server sent counts against the connection window: after a
 * response, the peer can raise the window by that much more without going
 * past the maximum. A WINDOW_UPDATE on the finished stream is not an error.
 */
ZTEST(server_function_tests, test_http2_window_update_after_response)
{
	static const uint8_t request_get[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_STREAM_1,
	};
	static const uint8_t request_window_update[] = {
		TEST_HTTP2_WINDOW_UPDATE(0x00, TEST_HTTP2_MAX_WINDOW - TEST_HTTP2_INITIAL_WINDOW +
					       sizeof(TEST_STATIC_PAYLOAD) - 1U),
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1, TEST_HTTP2_MAX_WINDOW),
		TEST_HTTP2_HEADERS_GET_INDEX_STREAM_2,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_get, sizeof(request_get), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);

	ret = zsock_send(client_fd, request_window_update, sizeof(request_window_update), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_2, NULL, 0, HTTP2_FLAG_END_STREAM);
}

/* The settings of an h2c upgrade come in its HTTP2-Settings header. After an
 * initial window of 0 there, a client can raise a stream window to the
 * maximum. The header is longer than the shared header buffer.
 */
ZTEST(server_function_tests, test_http1_upgrade_settings_initial_window)
{
	static const char http1_request[] =
		"GET / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		/* SETTINGS_HEADER_TABLE_SIZE 4096, SETTINGS_ENABLE_PUSH 0,
		 * SETTINGS_MAX_CONCURRENT_STREAMS 100, SETTINGS_INITIAL_WINDOW_SIZE 0,
		 * SETTINGS_MAX_FRAME_SIZE 16384, SETTINGS_MAX_HEADER_LIST_SIZE 8192
		 */
		"HTTP2-Settings: AAEAABAAAAIAAAAAAAMAAABkAAQAAAAAAAUAAEAAAAYAACAA\r\n"
		"\r\n";
	static const uint8_t http2_request[] = {
		TEST_HTTP2_MAGIC,
		/* A SETTINGS frame with no settings */
		0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1, TEST_HTTP2_MAX_WINDOW),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	BUILD_ASSERT(sizeof("AAEAABAAAAIAAAAAAAMAAABkAAQAAAAAAAUAAEAAAAYAACAA") >
		     CONFIG_HTTP_SERVER_MAX_HEADER_LEN);

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, UPGRADE_STREAM_ID, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);

	ret = zsock_send(client_fd, http2_request, sizeof(http2_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_settings_frame(&offset, true);
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

/* An h2c upgrade without exactly one valid HTTP2-Settings header is ignored,
 * and the request is served over HTTP/1.1.
 */
static void common_verify_http1_upgrade_settings_ignored(const char *settings)
{
	static const char expected_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Type: text/html\r\n"
						"Content-Length: 13\r\n"
						"\r\n"
						TEST_STATIC_PAYLOAD;
	char request[256];
	int len;

	len = snprintk(request, sizeof(request),
		       "GET / HTTP/1.1\r\n"
		       "Host: 127.0.0.1:8080\r\n"
		       "Connection: Upgrade, HTTP2-Settings\r\n"
		       "Upgrade: h2c\r\n"
		       "%s"
		       "\r\n",
		       settings);
	zassert_true(len > 0 && len < sizeof(request), "Request does not fit");

	test_http1_upgrade_ignored(request, expected_response);
}

ZTEST(server_function_tests, test_http1_upgrade_settings_missing)
{
	common_verify_http1_upgrade_settings_ignored("");
}

/* SETTINGS_MAX_CONCURRENT_STREAMS 100, base64url encoded */
#define TEST_UPGRADE_SETTING "AAMAAABk"

ZTEST(server_function_tests, test_http1_upgrade_settings_repeated)
{
	common_verify_http1_upgrade_settings_ignored(
		"HTTP2-Settings: " TEST_UPGRADE_SETTING "\r\n"
		"HTTP2-Settings: " TEST_UPGRADE_SETTING "\r\n");
}

/* SETTINGS_INITIAL_WINDOW_SIZE 2^31 */
ZTEST(server_function_tests, test_http1_upgrade_settings_invalid_value)
{
	common_verify_http1_upgrade_settings_ignored("HTTP2-Settings: AASAAAAA\r\n");
}

/* Four bytes, not a whole setting */
ZTEST(server_function_tests, test_http1_upgrade_settings_partial_setting)
{
	common_verify_http1_upgrade_settings_ignored("HTTP2-Settings: AAQAAA\r\n");
}

/* A valid setting, but in the standard base64 alphabet */
ZTEST(server_function_tests, test_http1_upgrade_settings_not_base64url)
{
	common_verify_http1_upgrade_settings_ignored("HTTP2-Settings: AAQA+///\r\n");
}

/* Nine settings, one more than the server keeps */
ZTEST(server_function_tests, test_http1_upgrade_settings_too_long)
{
	common_verify_http1_upgrade_settings_ignored(
		"HTTP2-Settings: "
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		"\r\n");
}

/* The server upgrades with the given HTTP2-Settings header and serves the
 * static resource over HTTP/2.
 */
static void common_verify_http1_upgrade_settings_applied(const char *settings)
{
	char request[256];
	size_t offset = 0;
	int len;
	int ret;

	len = snprintk(request, sizeof(request),
		       "GET / HTTP/1.1\r\n"
		       "Host: 127.0.0.1:8080\r\n"
		       "Connection: Upgrade, HTTP2-Settings\r\n"
		       "Upgrade: h2c\r\n"
		       "%s"
		       "\r\n",
		       settings);
	zassert_true(len > 0 && len < sizeof(request), "Request does not fit");

	ret = zsock_send(client_fd, request, len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http1_switching_protocols(&offset);
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, UPGRADE_STREAM_ID, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);
}

/* Whitespace around a field value is not part of it */
ZTEST(server_function_tests, test_http1_upgrade_settings_trailing_whitespace)
{
	common_verify_http1_upgrade_settings_applied(
		"HTTP2-Settings: \t " TEST_UPGRADE_SETTING " \t \r\n");
}

/* Eight settings fill the buffer, the trailing whitespace does not fit */
ZTEST(server_function_tests, test_http1_upgrade_settings_full_trailing_whitespace)
{
	common_verify_http1_upgrade_settings_applied(
		"HTTP2-Settings: "
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		"  \r\n");
}

/* Whitespace inside the value is not base64url. Two spaces keep the length
 * valid for base64url, so the value is rejected for the spaces themselves.
 */
ZTEST(server_function_tests, test_http1_upgrade_settings_inner_whitespace)
{
	common_verify_http1_upgrade_settings_ignored(
		"HTTP2-Settings: " TEST_UPGRADE_SETTING "  " TEST_UPGRADE_SETTING "\r\n");
}

/* Eight settings fill the buffer, the value continues after whitespace */
ZTEST(server_function_tests, test_http1_upgrade_settings_full_inner_whitespace)
{
	common_verify_http1_upgrade_settings_ignored(
		"HTTP2-Settings: "
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		TEST_UPGRADE_SETTING TEST_UPGRADE_SETTING
		" AA\r\n");
}

/* An h2c upgrade without "Connection: Upgrade" is ignored, and so are its
 * settings. HTTP/2 that follows on the same connection starts from the
 * default initial window, so a stream window can be raised by 1.
 */
ZTEST(server_function_tests, test_http1_upgrade_ignored_settings_not_applied)
{
	static const char http1_request[] =
		"GET / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Upgrade: h2c\r\n"
		/* SETTINGS_INITIAL_WINDOW_SIZE 2^31-1 */
		"HTTP2-Settings: AAR_____\r\n"
		"\r\n";
	static const char http1_response[] = "HTTP/1.1 200 OK\r\n"
					     "Content-Type: text/html\r\n"
					     "Content-Length: 13\r\n"
					     "\r\n"
					     TEST_STATIC_PAYLOAD;
	static const uint8_t http2_request[] = {
		TEST_HTTP2_MAGIC,
		/* A SETTINGS frame with no settings */
		0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_WINDOW_UPDATE(TEST_STREAM_ID_1, 1U),
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(http1_response) - 1);
	zexpect_mem_equal(buf, http1_response, sizeof(http1_response) - 1,
			  "Received data doesn't match expected response");

	common_verify_http2_dynamic_post_request(http2_request, sizeof(http2_request));
}

/* A header block the server refuses to decode: the stream gets a 500 and the
 * connection is closed, with no response to the request itself.
 */
static void common_verify_http2_header_block_rejected(const uint8_t *request, size_t request_len)
{
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "500"}
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS,
				   expected_headers, 1);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, NULL, 0, HTTP2_FLAG_END_STREAM);

	do {
		ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
		zassert_not_equal(ret, -1, "recv() failed (%d)", errno);
	} while (ret > 0);

	zassert_equal(ret, 0, "Connection should've been closed");
}

ZTEST(server_function_tests, test_http2_header_table_size_update_too_large)
{
	/* Above the protocol default, acknowledged or not. */
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_HEADERS_GET_ROOT_TABLE_SIZE_4097_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_header_block_rejected(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_header_table_size_update_after_ack)
{
	/* Once acknowledged, the server's table size of zero is the limit. */
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_TABLE_SIZE_1_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_header_block_rejected(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_headers_padded_empty)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_PADDED_EMPTY_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_short_field(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_headers_priority_short)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_PRIORITY_SHORT_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_short_field(request, sizeof(request));
}

ZTEST(server_function_tests, test_http2_post_data_padding_only)
{
	/* A DATA frame of nothing but padding carries no body. */
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_PADDING_ONLY_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_PADDED,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_post_dynamic, sizeof(request_post_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	/* The padding-only frame and the padded one are both acknowledged. */
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_post_data_empty)
{
	/* An empty DATA frame consumes no flow control credit, so none is
	 * granted back.
	 */
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_EMPTY_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_PADDED,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_post_dynamic, sizeof(request_post_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	/* Only the padded DATA frame is acknowledged. */
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_post_data_empty_end_stream_last)
{
	/* The request ends with an empty DATA frame that carries END_STREAM,
	 * and the client sends nothing after it. The request has to be
	 * answered without waiting for more bytes.
	 */
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_NO_END_STREAM,
		TEST_HTTP2_DATA_EMPTY_END_STREAM_STREAM_1,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_post_dynamic, sizeof(request_post_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_settings_empty_last)
{
	/* A SETTINGS frame without parameters is acknowledged although no
	 * bytes follow its header.
	 */
	static const uint8_t request_settings[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS_EMPTY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_settings, sizeof(request_settings), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
}

ZTEST(server_function_tests, test_http2_continuation_empty_last)
{
	/* The header block ends with an empty CONTINUATION frame that carries
	 * END_HEADERS, and the client sends nothing after it.
	 */
	static const uint8_t request_get[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_ROOT_NO_END_HEADERS_STREAM_1,
		TEST_HTTP2_CONTINUATION_EMPTY_STREAM_1,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_get, sizeof(request_get), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_PAYLOAD,
				strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests, test_http2_post_headers_with_priority)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1_PRIORITY,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_PADDED,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_post_dynamic,
						 sizeof(request_post_dynamic));
}

ZTEST(server_function_tests, test_http2_post_headers_with_priority_and_padding)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1_PRIORITY_PADDED,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_PADDED,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_post_dynamic,
						 sizeof(request_post_dynamic));
}

ZTEST(server_function_tests, test_http2_post_headers_with_continuation)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_post_dynamic,
						 sizeof(request_post_dynamic));
}

ZTEST(server_function_tests, test_http2_post_continuation_undefined_flags)
{
	/* Flags that a CONTINUATION frame does not define are ignored: the
	 * payload is not read as padding or priority, and the request does
	 * not end before its DATA frame.
	 */
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1_ALIGNED,
		TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1_ALIGNED_EXTRA_FLAGS,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_post_dynamic,
						 sizeof(request_post_dynamic));
}

ZTEST(server_function_tests, test_http2_post_continuation_undefined_flags_split_field)
{
	/* The same with a header field split between the two frames. */
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1_EXTRA_FLAGS,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_post_dynamic,
						 sizeof(request_post_dynamic));
}

ZTEST(server_function_tests, test_http2_get_end_stream_before_continuation)
{
	/* END_STREAM on a HEADERS frame ends the stream once the header block
	 * is complete, also when a CONTINUATION frame completes it. More such
	 * requests than the server has stream contexts are all answered.
	 */
	static const uint8_t preface[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
	};
	uint8_t request_get[] = {
		TEST_HTTP2_PARTIAL_HEADERS_GET_ROOT_END_STREAM(TEST_STREAM_ID_1),
		TEST_HTTP2_CONTINUATION_GET_ROOT(TEST_STREAM_ID_1),
	};
	const size_t headers_id_pos = HTTP2_FRAME_HEADER_SIZE - 1;
	const size_t continuation_id_pos = 2 * HTTP2_FRAME_HEADER_SIZE + 3 - 1;
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, preface, sizeof(preface), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	for (int i = 0; i <= CONFIG_HTTP_SERVER_MAX_STREAMS; i++) {
		uint8_t stream_id = TEST_STREAM_ID_1 + 2 * i;

		request_get[headers_id_pos] = stream_id;
		request_get[continuation_id_pos] = stream_id;

		ret = zsock_send(client_fd, request_get, sizeof(request_get), 0);
		zassert_not_equal(ret, -1, "send() failed (%d)", errno);

		expect_http2_headers_frame(&offset, stream_id, HTTP2_FLAG_END_HEADERS, NULL, 0);
		expect_http2_data_frame(&offset, stream_id, TEST_STATIC_PAYLOAD,
					strlen(TEST_STATIC_PAYLOAD), HTTP2_FLAG_END_STREAM);
	}
}

ZTEST(server_function_tests, test_http2_post_end_stream_before_continuation)
{
	/* A POST without a body, with END_STREAM on the HEADERS frame and the
	 * rest of the header block in a CONTINUATION frame, is completed when
	 * the header block ends.
	 */
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1_ALIGNED_END_STREAM,
		TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1_ALIGNED,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_post_dynamic, sizeof(request_post_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, 0, "Wrong dynamic resource length");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_post_missing_continuation)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	memset(buf, 0, sizeof(buf));

	ret = zsock_send(client_fd, request_post_dynamic,
			 sizeof(request_post_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	/* Expect settings, but processing headers (and lack of continuation
	 * frame) should break the stream, and trigger disconnect.
	 */
	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection should've been closed");
}

ZTEST(server_function_tests, test_http2_post_headers_with_continuation_aligned)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_PARTIAL_HEADERS_POST_DYNAMIC_STREAM_1_ALIGNED,
		TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1_ALIGNED,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_post_request(request_post_dynamic,
						 sizeof(request_post_dynamic));
}

ZTEST(server_function_tests, test_http2_unexpected_continuation)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_CONTINUATION_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	(void)memset(buf, 0, sizeof(buf));

	ret = zsock_send(client_fd, request_post_dynamic,
			 sizeof(request_post_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	/* A continuation frame which is not preceded by a headers frame is a
	 * protocol error, the connection should be closed.
	 */
	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection should've been closed");
}

ZTEST(server_function_tests, test_http2_post_trailing_headers)
{
	static const uint8_t request_post_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1_NO_END_STREAM,
		TEST_HTTP2_TRAILING_HEADER_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_post_dynamic,
			 sizeof(request_post_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	/* In this case order is reversed, data frame had not END_STREAM flag.
	 * Because of this, reply will only be sent after processing the final
	 * trailing headers frame, but this will be preceded by window update
	 * after processing the data frame.
	 */
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	zassert_equal(dynamic_payload_len, strlen(TEST_DYNAMIC_POST_PAYLOAD),
		      "Wrong dynamic resource length");
	zassert_mem_equal(dynamic_payload, TEST_DYNAMIC_POST_PAYLOAD,
			  dynamic_payload_len, "Wrong dynamic resource data");
	zassert_true(dynamic_complete, "Callback not called with transaction complete status");
}

ZTEST(server_function_tests, test_http2_get_headers_with_padding)
{
	static const uint8_t request_get_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_DYNAMIC_STREAM_1_PADDED,
		TEST_HTTP2_GOAWAY,
	};

	common_verify_http2_dynamic_get_request(request_get_dynamic,
						sizeof(request_get_dynamic));
}

ZTEST(server_function_tests, test_http2_rst_stream)
{
	static const uint8_t request_rst_stream[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_RST_STREAM_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};

	size_t offset = 0;
	int ret;

	memset(buf, 0, sizeof(buf));

	ret = zsock_send(client_fd, request_rst_stream,
			 sizeof(request_rst_stream), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	/* Expect settings, but processing RST_STREAM should close the stream,
	 * so DATA frame should trigger connection error (closed stream) and
	 * disconnect.
	 */
	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection should've been closed");
}

static const char http1_header_capture_common_response[] = "HTTP/1.1 200 \r\n"
							   "Transfer-Encoding: chunked\r\n"
							   "Content-Type: text/plain\r\n"
							   "\r\n"
							   "0\r\n\r\n";

static void test_http1_header_capture_common(const char *request)
{
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, strlen(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_read_data(&offset, sizeof(http1_header_capture_common_response) - 1);
	zassert_mem_equal(buf, http1_header_capture_common_response,
			  sizeof(http1_header_capture_common_response) - 1);
}

ZTEST(server_function_tests, test_http1_header_capture)
{
	static const char request[] = "GET /header_capture HTTP/1.1\r\n"
				      "User-Agent: curl/7.68.0\r\n"
				      "Test-Header: test_value\r\n"
				      "Accept: */*\r\n"
				      "Accept-Encoding: deflate, gzip, br\r\n"
				      "\r\n";
	struct http_header *hdrs = request_headers_clone.headers;
	int ret;

	test_http1_header_capture_common(request);

	zassert_equal(request_headers_clone.count, 2,
		      "Didn't capture the expected number of headers");
	zassert_equal(request_headers_clone.status, HTTP_HEADER_STATUS_OK,
		      "Header capture status was not OK");

	zassert_not_equal(hdrs[0].name, NULL, "First header name is NULL");
	zassert_not_equal(hdrs[0].value, NULL, "First header value is NULL");
	zassert_not_equal(hdrs[1].name, NULL, "Second header name is NULL");
	zassert_not_equal(hdrs[1].value, NULL, "Second header value is NULL");

	ret = strcmp(hdrs[0].name, "User-Agent");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[0].value, "curl/7.68.0");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].name, "Test-Header");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].value, "test_value");
	zassert_equal(0, ret, "Header strings did not match");
}

ZTEST(server_function_tests, test_http1_header_too_long)
{
	static const char request[] =
		"GET /header_capture HTTP/1.1\r\n"
		"User-Agent: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n"
		"Test-Header: test_value\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"\r\n";
	struct http_header *hdrs = request_headers_clone.headers;
	int ret;

	test_http1_header_capture_common(request);

	zassert_equal(request_headers_clone.count, 1,
		      "Didn't capture the expected number of headers");
	zassert_equal(request_headers_clone.status, HTTP_HEADER_STATUS_DROPPED,
		      "Header capture status was OK, but should not have been");

	/* First header too long should not stop second header being captured into first slot */
	zassert_not_equal(hdrs[0].name, NULL, "First header name is NULL");
	zassert_not_equal(hdrs[0].value, NULL, "First header value is NULL");

	ret = strcmp(hdrs[0].name, "Test-Header");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[0].value, "test_value");
	zassert_equal(0, ret, "Header strings did not match");
}

ZTEST(server_function_tests, test_http1_header_too_many)
{
	static const char request[] = "GET /header_capture HTTP/1.1\r\n"
				      "User-Agent: curl/7.68.0\r\n"
				      "Test-Header: test_value\r\n"
				      "Test-Header2: test_value2\r\n"
				      "Accept: */*\r\n"
				      "Accept-Encoding: deflate, gzip, br\r\n"
				      "\r\n";
	struct http_header *hdrs = request_headers_clone.headers;
	int ret;

	test_http1_header_capture_common(request);

	zassert_equal(request_headers_clone.count, 2,
		      "Didn't capture the expected number of headers");
	zassert_equal(request_headers_clone.status, HTTP_HEADER_STATUS_DROPPED,
		      "Header capture status OK, but should not have been");

	zassert_not_equal(hdrs[0].name, NULL, "First header name is NULL");
	zassert_not_equal(hdrs[0].value, NULL, "First header value is NULL");
	zassert_not_equal(hdrs[1].name, NULL, "Second header name is NULL");
	zassert_not_equal(hdrs[1].value, NULL, "Second header value is NULL");

	ret = strcmp(hdrs[0].name, "User-Agent");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[0].value, "curl/7.68.0");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].name, "Test-Header");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].value, "test_value");
	zassert_equal(0, ret, "Header strings did not match");
}

static void common_verify_http2_get_header_capture_request(const uint8_t *request,
							   size_t request_len)
{
	size_t offset = 0;
	int ret;

	dynamic_payload_len = strlen(TEST_DYNAMIC_GET_PAYLOAD);
	memcpy(dynamic_payload, TEST_DYNAMIC_GET_PAYLOAD, dynamic_payload_len);

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);
}

ZTEST(server_function_tests, test_http2_header_capture)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_HEADER_CAPTURE1_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	struct http_header *hdrs = request_headers_clone.headers;
	int ret;

	common_verify_http2_get_header_capture_request(request, sizeof(request));

	zassert_equal(request_headers_clone.count, 2,
		      "Didn't capture the expected number of headers");
	zassert_equal(request_headers_clone.status, HTTP_HEADER_STATUS_OK,
		      "Header capture status was not OK");

	zassert_not_equal(hdrs[0].name, NULL, "First header name is NULL");
	zassert_not_equal(hdrs[0].value, NULL, "First header value is NULL");
	zassert_not_equal(hdrs[1].name, NULL, "Second header name is NULL");
	zassert_not_equal(hdrs[1].value, NULL, "Second header value is NULL");

	ret = strcmp(hdrs[0].name, "User-Agent");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[0].value, "curl/7.81.0");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].name, "Test-Header");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].value, "test_value");
	zassert_equal(0, ret, "Header strings did not match");
}

ZTEST(server_function_tests, test_http2_header_too_long)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_HEADER_CAPTURE2_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	struct http_header *hdrs = request_headers_clone.headers;
	int ret;

	common_verify_http2_get_header_capture_request(request, sizeof(request));

	zassert_equal(request_headers_clone.count, 1,
		      "Didn't capture the expected number of headers");
	zassert_equal(request_headers_clone.status, HTTP_HEADER_STATUS_DROPPED,
		      "Header capture status was OK, but should not have been");

	/* First header too long should not stop second header being captured into first slot */
	zassert_not_equal(hdrs[0].name, NULL, "First header name is NULL");
	zassert_not_equal(hdrs[0].value, NULL, "First header value is NULL");

	ret = strcmp(hdrs[0].name, "Test-Header");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[0].value, "test_value");
	zassert_equal(0, ret, "Header strings did not match");
}

ZTEST(server_function_tests, test_http2_header_too_many)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_HEADER_CAPTURE3_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	struct http_header *hdrs = request_headers_clone.headers;
	int ret;

	common_verify_http2_get_header_capture_request(request, sizeof(request));

	zassert_equal(request_headers_clone.count, 2,
		      "Didn't capture the expected number of headers");
	zassert_equal(request_headers_clone.status, HTTP_HEADER_STATUS_DROPPED,
		      "Header capture status OK, but should not have been");

	zassert_not_equal(hdrs[0].name, NULL, "First header name is NULL");
	zassert_not_equal(hdrs[0].value, NULL, "First header value is NULL");
	zassert_not_equal(hdrs[1].name, NULL, "Second header name is NULL");
	zassert_not_equal(hdrs[1].value, NULL, "Second header value is NULL");

	ret = strcmp(hdrs[0].name, "User-Agent");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[0].value, "curl/7.81.0");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].name, "Test-Header");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].value, "test_value");
	zassert_equal(0, ret, "Header strings did not match");
}

ZTEST(server_function_tests, test_http2_header_concurrent)
{
	/* Two POST requests which are concurrent, ie. headers1, headers2, data1, data2 */
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_HEADER_CAPTURE_WITH_TESTHEADER_STREAM_1,
		TEST_HTTP2_HEADERS_POST_HEADER_CAPTURE2_NO_TESTHEADER_STREAM_2,
		TEST_HTTP2_DATA_POST_HEADER_CAPTURE_STREAM_1,
		TEST_HTTP2_DATA_POST_HEADER_CAPTURE_STREAM_2,
		TEST_HTTP2_GOAWAY,
	};

	struct http_header *hdrs = request_headers_clone.headers;
	struct http_header *hdrs2 = request_headers_clone2.headers;
	int ret;
	size_t offset = 0;

	ret = zsock_send(client_fd, request, sizeof(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	/* Wait for response on both resources before checking captured headers */
	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_1);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);
	expect_http2_window_update_frame(&offset, TEST_STREAM_ID_2);
	expect_http2_window_update_frame(&offset, 0);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);

	/* Headers captured on /header_capture path should have two headers including the
	 * Test-Header
	 */
	zassert_equal(request_headers_clone.count, 2,
		      "Didn't capture the expected number of headers");

	zassert_not_equal(hdrs[0].name, NULL, "First header name is NULL");
	zassert_not_equal(hdrs[0].value, NULL, "First header value is NULL");
	zassert_not_equal(hdrs[1].name, NULL, "Second header name is NULL");
	zassert_not_equal(hdrs[1].value, NULL, "Second header value is NULL");

	ret = strcmp(hdrs[0].name, "User-Agent");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[0].value, "curl/7.81.0");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].name, "Test-Header");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs[1].value, "test_value");
	zassert_equal(0, ret, "Header strings did not match");

	/* Headers captured on the /header_capture2 path should have only one header, not including
	 * the Test-Header
	 */
	zassert_equal(request_headers_clone2.count, 1,
		      "Didn't capture the expected number of headers");

	zassert_not_equal(hdrs2[0].name, NULL, "First header name is NULL");
	zassert_not_equal(hdrs2[0].value, NULL, "First header value is NULL");

	ret = strcmp(hdrs2[0].name, "User-Agent");
	zassert_equal(0, ret, "Header strings did not match");
	ret = strcmp(hdrs2[0].value, "curl/7.81.0");
	zassert_equal(0, ret, "Header strings did not match");
}

static size_t test_http1_dynamic_response_headers(const char *request,
						  const char *expected_response)
{
	int ret;
	size_t offset = 0;

	ret = zsock_send(client_fd, request, strlen(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_read_data(&offset, strlen(expected_response));
	zassert_mem_equal(buf, expected_response, strlen(expected_response));

	return offset;
}

static size_t test_http1_dynamic_response_headers_default(const char *expected_response, bool post)
{
	static const char http1_get_response_headers_request[] =
		"GET /response_headers HTTP/1.1\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char http1_post_response_headers_request[] =
		"POST /response_headers HTTP/1.1\r\n"
		"Accept: */*\r\n"
		"Content-Length: 17\r\n"
		"\r\n" TEST_DYNAMIC_POST_PAYLOAD;
	const char *request =
		post ? http1_post_response_headers_request : http1_get_response_headers_request;

	return test_http1_dynamic_response_headers(request, expected_response);
}

/* With body, the request has DATA, for which the window comes back before the
 * response.
 */
static void test_http2_dynamic_response_headers(const uint8_t *request, size_t request_len,
						const struct http_header *expected_headers,
						size_t expected_headers_count, bool body,
						bool end_stream, size_t *offset)
{
	int ret;
	const uint8_t expected_flags = end_stream ? HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM
						  : HTTP2_FLAG_END_HEADERS;

	ret = zsock_send(client_fd, request, request_len, 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_settings_frame(offset, false);
	expect_http2_settings_frame(offset, true);
	if (body) {
		expect_http2_window_update_frame(offset, TEST_STREAM_ID_1);
		expect_http2_window_update_frame(offset, 0);
	}
	expect_http2_headers_frame(offset, TEST_STREAM_ID_1, expected_flags, expected_headers,
				   expected_headers_count);
}

static void test_http2_dynamic_response_headers_default(const struct http_header *expected_headers,
							size_t expected_headers_count, bool post,
							bool end_stream, size_t *offset)
{
	const uint8_t http2_get_response_headers_request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_RESPONSE_HEADERS_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const uint8_t http2_post_response_headers_request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_RESPONSE_HEADERS_STREAM_1,
		TEST_HTTP2_DATA_POST_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const uint8_t *request =
		post ? http2_post_response_headers_request : http2_get_response_headers_request;
	size_t request_len = post ? sizeof(http2_post_response_headers_request)
				  : sizeof(http2_get_response_headers_request);

	test_http2_dynamic_response_headers(request, request_len, expected_headers,
					    expected_headers_count, post, end_stream, offset);
}

static void test_http1_dynamic_response_header_none(bool post)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_NONE;

	test_http1_dynamic_response_headers_default(response, post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_none)
{
	test_http1_dynamic_response_header_none(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_none)
{
	test_http1_dynamic_response_header_none(true);
}

static void test_http2_dynamic_response_header_none(bool post)
{
	size_t offset = 0;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "content-type", .value = "text/plain"},
	};

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_NONE;

	test_http2_dynamic_response_headers_default(expected_headers, ARRAY_SIZE(expected_headers),
						    post, true, &offset);
}

ZTEST(server_function_tests, test_http2_dynamic_get_response_header_none)
{
	test_http2_dynamic_response_header_none(false);
}

ZTEST(server_function_tests, test_http2_dynamic_post_response_header_none)
{
	test_http2_dynamic_response_header_none(true);
}

static void test_http1_dynamic_response_header_422(bool post)
{
	static const char response[] = "HTTP/1.1 422 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_422;

	test_http1_dynamic_response_headers_default(response, post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_422)
{
	test_http1_dynamic_response_header_422(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_422)
{
	test_http1_dynamic_response_header_422(true);
}

/* Wait for the transaction on /response_headers to complete, then check that the
 * response to the next request on the connection starts where the previous
 * response ended.
 */
static void test_http1_next_response_in_sync(void)
{
	static const char request[] = "GET / HTTP/1.1\r\n"
				      "Host: 127.0.0.1:8080\r\n"
				      "\r\n";
	static const char response[] = "HTTP/1.1 200 OK\r\n"
				       "Content-Type: text/html\r\n"
				       "Content-Length: 13\r\n"
				       "\r\n" TEST_STATIC_PAYLOAD;
	size_t offset = 0;
	int ret;

	ret = k_sem_take(&dynamic_response_headers_done, K_SECONDS(TIMEOUT_S));
	zassert_ok(ret, "Transaction not completed");

	ret = zsock_send(client_fd, request, strlen(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_read_data(&offset, strlen(response));
	zassert_mem_equal(buf, response, strlen(response), "Connection out of sync");
}

/* A 204 or 304 response ends with the header section, so it must be neither
 * chunked nor followed by body data or a terminating chunk, see RFC 9112,
 * section 6.3.
 */
static void test_http1_dynamic_response_header_no_body(uint8_t variant, const char *response,
						       bool post)
{
	size_t offset;

	dynamic_response_headers_variant = variant;
	k_sem_reset(&dynamic_response_headers_done);

	offset = test_http1_dynamic_response_headers_default(response, post);
	zassert_equal(offset, strlen(response), "Unexpected data after the headers");

	test_http1_next_response_in_sync();
}

static void test_http1_dynamic_response_header_204(bool post)
{
	static const char response[] = "HTTP/1.1 204 \r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n";

	test_http1_dynamic_response_header_no_body(DYNAMIC_RESPONSE_HEADERS_VARIANT_204, response,
						   post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_204)
{
	test_http1_dynamic_response_header_204(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_204)
{
	test_http1_dynamic_response_header_204(true);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_304)
{
	static const char response[] = "HTTP/1.1 304 \r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n";

	test_http1_dynamic_response_header_no_body(DYNAMIC_RESPONSE_HEADERS_VARIANT_304, response,
						   false);
}

static void test_http2_dynamic_response_header_422(bool post)
{
	size_t offset = 0;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "422"},
		{.name = "content-type", .value = "text/plain"},
	};

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_422;

	test_http2_dynamic_response_headers_default(expected_headers, ARRAY_SIZE(expected_headers),
						    post, true, &offset);
}

ZTEST(server_function_tests, test_http2_dynamic_get_response_header_422)
{
	test_http2_dynamic_response_header_422(false);
}

ZTEST(server_function_tests, test_http2_dynamic_post_response_header_422)
{
	test_http2_dynamic_response_header_422(true);
}

static void test_http1_dynamic_response_header_extra(bool post)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Test-Header: test_data\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_EXTRA_HEADER;

	test_http1_dynamic_response_headers_default(response, post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_extra)
{
	test_http1_dynamic_response_header_extra(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_extra)
{
	test_http1_dynamic_response_header_extra(true);
}

/* A chunked response carries no Content-Length (RFC 9112, section 6.2) */
ZTEST(server_function_tests, test_http1_dynamic_response_header_content_length_chunked)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "10\r\n" TEST_DYNAMIC_GET_PAYLOAD "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_CONTENT_LENGTH;

	test_http1_dynamic_response_headers_default(response, false);
}

/* Send an HTTP/1.0 request to the response headers resource and check the whole
 * response, which ends when the server closes the connection.
 */
static void test_http1_0_dynamic_response_headers(const char *expected_response)
{
	static const char request[] = "GET /response_headers HTTP/1.0\r\n"
				      "Host: 127.0.0.1:8080\r\n"
				      "\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request, strlen(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	do {
		ret = zsock_recv(client_fd, buf + offset, sizeof(buf) - 1 - offset, 0);
		zassert_true(ret >= 0, "recv() failed (%d)", errno);
		offset += (size_t)ret;
	} while (ret > 0 && offset < sizeof(buf) - 1);

	zexpect_equal(offset, strlen(expected_response), "Unexpected response length");
	zexpect_mem_equal(buf, expected_response, strlen(expected_response),
			  "Received data doesn't match expected response");
}

/* Without chunked framing the application may send Content-Length */
ZTEST(server_function_tests, test_http1_0_dynamic_response_header_content_length)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Content-Length: 16\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n" TEST_DYNAMIC_GET_PAYLOAD;

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_CONTENT_LENGTH;

	test_http1_0_dynamic_response_headers(response);
}

/* A 204 response carries no Content-Length (RFC 9110, section 8.6) */
ZTEST(server_function_tests, test_http1_0_dynamic_response_header_204_content_length)
{
	static const char response[] = "HTTP/1.1 204 \r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_204_CONTENT_LENGTH;

	test_http1_0_dynamic_response_headers(response);
}

static void test_http2_dynamic_response_header_extra(bool post)
{
	size_t offset = 0;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "content-type", .value = "text/plain"},
		{.name = "test-header", .value = "test_data"},
	};

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_EXTRA_HEADER;

	test_http2_dynamic_response_headers_default(expected_headers, ARRAY_SIZE(expected_headers),
						    post, true, &offset);
}

ZTEST(server_function_tests, test_http2_dynamic_get_response_header_extra)
{
	test_http2_dynamic_response_header_extra(false);
}

ZTEST(server_function_tests, test_http2_dynamic_post_response_header_extra)
{
	test_http2_dynamic_response_header_extra(true);
}

/* HTTP/2 forbids connection-specific header fields (RFC 9113, Section 8.2.2) */
static void test_http2_dynamic_response_header_connection_specific(const char *name)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_RESPONSE_HEADERS_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	static const struct http_header kept = {.name = "test-header", .value = "test_data"};
	struct http2_frame frame;
	size_t offset = 0;
	int ret;

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_CONNECTION_SPECIFIC;
	connection_specific_header_name = name;

	ret = zsock_send(client_fd, request, sizeof(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);

	test_get_frame_header(&offset, &frame);
	zassert_equal(frame.type, HTTP2_HEADERS_FRAME, "Expected headers frame, got frame type %u",
		      frame.type);
	test_read_data(&offset, frame.length);

	expect_lacks_header(buf, frame.length, name);
	expect_contains_header(buf, frame.length, &kept);

	test_consume_data(&offset, frame.length);
}

ZTEST(server_function_tests, test_http2_dynamic_response_header_connection)
{
	test_http2_dynamic_response_header_connection_specific("Connection");
}

ZTEST(server_function_tests, test_http2_dynamic_response_header_keep_alive)
{
	test_http2_dynamic_response_header_connection_specific("keep-alive");
}

ZTEST(server_function_tests, test_http2_dynamic_response_header_proxy_connection)
{
	test_http2_dynamic_response_header_connection_specific("proxy-connection");
}

ZTEST(server_function_tests, test_http2_dynamic_response_header_transfer_encoding)
{
	test_http2_dynamic_response_header_connection_specific("transfer-encoding");
}

ZTEST(server_function_tests, test_http2_dynamic_response_header_upgrade)
{
	test_http2_dynamic_response_header_connection_specific("upgrade");
}

static void test_http1_dynamic_response_header_override(bool post)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: application/json\r\n"
				       "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_OVERRIDE_HEADER;

	test_http1_dynamic_response_headers_default(response, post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_override)
{
	test_http1_dynamic_response_header_override(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_override)
{
	test_http1_dynamic_response_header_override(true);
}

static void test_http1_dynamic_response_header_long_name(bool post)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       TEST_LONG_HEADER_NAME ": test_data\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_LONG_HEADER_NAME;

	test_http1_dynamic_response_headers_default(response, post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_long_name)
{
	test_http1_dynamic_response_header_long_name(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_long_name)
{
	test_http1_dynamic_response_header_long_name(true);
}

static void test_http1_dynamic_response_long_content_type(bool post)
{
	static const char get_request[] = "GET /long_content_type HTTP/1.1\r\n"
					  "Accept: */*\r\n"
					  "\r\n";
	static const char post_request[] = "POST /long_content_type HTTP/1.1\r\n"
					   "Accept: */*\r\n"
					   "Content-Length: 17\r\n"
					   "\r\n" TEST_DYNAMIC_POST_PAYLOAD;
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: " TEST_LONG_CONTENT_TYPE "\r\n"
				       "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_NONE;

	test_http1_dynamic_response_headers(post ? post_request : get_request, response);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_long_content_type)
{
	test_http1_dynamic_response_long_content_type(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_long_content_type)
{
	test_http1_dynamic_response_long_content_type(true);
}

static void test_http2_dynamic_response_header_override(bool post)
{
	size_t offset = 0;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "content-type", .value = "application/json"},
	};

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_OVERRIDE_HEADER;

	test_http2_dynamic_response_headers_default(expected_headers, ARRAY_SIZE(expected_headers),
						    post, true, &offset);
}

ZTEST(server_function_tests, test_http2_dynamic_get_response_header_override)
{
	test_http2_dynamic_response_header_override(false);
}

ZTEST(server_function_tests, test_http2_dynamic_post_response_header_override)
{
	test_http2_dynamic_response_header_override(true);
}

static void test_http1_dynamic_response_header_separate(bool post)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Test-Header: test_data\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "10\r\n" TEST_DYNAMIC_GET_PAYLOAD "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_SEPARATE;

	test_http1_dynamic_response_headers_default(response, post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_separate)
{
	test_http1_dynamic_response_header_separate(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_separate)
{
	test_http1_dynamic_response_header_separate(true);
}

static void test_http2_dynamic_response_header_separate(bool post)
{
	size_t offset = 0;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "test-header", .value = "test_data"},
		{.name = "content-type", .value = "text/plain"},
	};

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_SEPARATE;

	test_http2_dynamic_response_headers_default(expected_headers, ARRAY_SIZE(expected_headers),
						    post, false, &offset);
}

ZTEST(server_function_tests, test_http2_dynamic_get_response_header_separate)
{
	test_http2_dynamic_response_header_separate(false);
}

ZTEST(server_function_tests, test_http2_dynamic_post_response_header_separate)
{
	test_http2_dynamic_response_header_separate(true);
}

static void test_http1_dynamic_response_header_combined(bool post)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Test-Header: test_data\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "10\r\n" TEST_DYNAMIC_GET_PAYLOAD "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_COMBINED;

	test_http1_dynamic_response_headers_default(response, post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_combined)
{
	test_http1_dynamic_response_header_combined(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_combined)
{
	test_http1_dynamic_response_header_combined(true);
}

static void test_http2_dynamic_response_header_combined(bool post)
{
	size_t offset = 0;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "test-header", .value = "test_data"},
		{.name = "content-type", .value = "text/plain"},
	};

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_COMBINED;

	test_http2_dynamic_response_headers_default(expected_headers, ARRAY_SIZE(expected_headers),
						    post, false, &offset);
}

ZTEST(server_function_tests, test_http2_dynamic_get_response_header_combined)
{
	test_http2_dynamic_response_header_combined(false);
}

ZTEST(server_function_tests, test_http2_dynamic_post_response_header_combined)
{
	test_http2_dynamic_response_header_combined(true);
}

/* A POST answered in full in its final callback still completes. */
ZTEST(server_function_tests, test_http2_dynamic_post_response_complete)
{
	size_t offset = 0;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "test-header", .value = "test_data"},
	};

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_COMBINED;

	test_http2_dynamic_response_headers_default(expected_headers, ARRAY_SIZE(expected_headers),
						    true, false, &offset);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_DYNAMIC_GET_PAYLOAD,
				strlen(TEST_DYNAMIC_GET_PAYLOAD), HTTP2_FLAG_END_STREAM);
	zassert_true(dynamic_response_headers_complete, "Transaction not completed");
}

/* A POST without a body ends the stream with its HEADERS frame. The application's
 * response is sent instead of a default one, and the transaction completes.
 */
ZTEST(server_function_tests, test_http2_dynamic_post_no_body_response_header_422)
{
	static const uint8_t request[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_RESPONSE_HEADERS_NO_BODY_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "422"},
	};
	size_t offset = 0;

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_422;

	test_http2_dynamic_response_headers(request, sizeof(request), expected_headers,
					    ARRAY_SIZE(expected_headers), false, true, &offset);
	zassert_true(dynamic_response_headers_complete, "Transaction not completed");
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_long)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "130\r\n" TEST_LONG_PAYLOAD_CHUNK_1 "\r\n"
				       "d0\r\n" TEST_LONG_PAYLOAD_CHUNK_2 "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_LONG;

	test_http1_dynamic_response_headers_default(response, false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_long)
{
	static const char request[] = "POST /response_headers HTTP/1.1\r\n"
				      "Accept: */*\r\n"
				      "Content-Length: 512\r\n"
				      "\r\n" TEST_LONG_PAYLOAD_CHUNK_1 TEST_LONG_PAYLOAD_CHUNK_2;
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_LONG;

	test_http1_dynamic_response_headers(request, response);
	zassert_mem_equal(dynamic_response_headers_buffer, long_payload, strlen(long_payload));
}

ZTEST(server_function_tests, test_http2_dynamic_get_response_header_long)
{
	size_t offset = 0;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "content-type", .value = "text/plain"},
	};

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_LONG;

	test_http2_dynamic_response_headers_default(expected_headers, ARRAY_SIZE(expected_headers),
						    false, false, &offset);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_LONG_PAYLOAD_CHUNK_1,
				strlen(TEST_LONG_PAYLOAD_CHUNK_1), 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_LONG_PAYLOAD_CHUNK_2,
				strlen(TEST_LONG_PAYLOAD_CHUNK_2), HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests, test_http2_dynamic_post_response_header_long)
{
	size_t offset = 0;
	size_t req_offset = 0;

	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "200"},
		{.name = "content-type", .value = "text/plain"},
	};

	const uint8_t request_part1[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_RESPONSE_HEADERS_STREAM_1,
		/* Data frame header */
		0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, TEST_STREAM_ID_1,
	};

	const uint8_t request_part3[] = {
		TEST_HTTP2_GOAWAY,
	};

	static uint8_t
		request[sizeof(request_part1) + (sizeof(long_payload) - 1) + sizeof(request_part3)];

	BUILD_ASSERT(sizeof(long_payload) - 1 == 0x200, "Length field in data frame header must "
							"match length of long_payload");

	memcpy(request + req_offset, request_part1, sizeof(request_part1));
	req_offset += sizeof(request_part1);
	memcpy(request + req_offset, long_payload, sizeof(long_payload) - 1);
	req_offset += sizeof(long_payload) - 1;
	memcpy(request + req_offset, request_part3, sizeof(request_part3));
	req_offset += sizeof(request_part3);

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_LONG;

	test_http2_dynamic_response_headers(request, req_offset, expected_headers,
					    ARRAY_SIZE(expected_headers), true, true, &offset);
	zassert_mem_equal(dynamic_response_headers_buffer, long_payload, strlen(long_payload));
}

static void test_http1_dynamic_response_header_long_headers(bool post)
{
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Test-Header: test_data\r\n"
				       "Test-Long-Header: " TEST_LONG_PAYLOAD_CHUNK_1 "\r\n"
				       "Test-Header2: test_data2\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "10\r\n" TEST_DYNAMIC_GET_PAYLOAD "\r\n"
				       "0\r\n\r\n";

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_LONG_HEADERS;

	test_http1_dynamic_response_headers_default(response, post);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_header_long_headers)
{
	test_http1_dynamic_response_header_long_headers(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_header_long_headers)
{
	test_http1_dynamic_response_header_long_headers(true);
}

static void test_sendall_iov(const struct socket_op_vtable *vtable, size_t max_write,
			     int sendmsg_errno)
{
	static const char request[] = "GET /sendall_iov HTTP/1.1\r\n"
				      "Accept: */*\r\n"
				      "\r\n";
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "0\r\n\r\n";
	size_t offset = 0;
	int ret;

	sendall_iov_fd = fake_socket_open(vtable, max_write, sendmsg_errno);

	ret = zsock_send(client_fd, request, strlen(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_read_data(&offset, strlen(response));
	zassert_mem_equal(buf, response, strlen(response));

	(void)zsock_close(sendall_iov_fd);
	sendall_iov_fd = -1;
}

static void test_sendall_iov_check_data(void)
{
	zassert_equal(sendall_iov_ret, 0, "Unexpected result (%d)", sendall_iov_ret);
	zassert_false(fake_socket.empty_iov_seen, "Empty buffer passed to sendmsg()");
	zassert_equal(fake_socket.data_len, strlen(SENDALL_IOV_DATA));
	zassert_mem_equal(fake_socket.data, SENDALL_IOV_DATA, strlen(SENDALL_IOV_DATA));
}

ZTEST(server_function_tests, test_sendall_iov_gather)
{
	test_sendall_iov(&fake_socket_vtable, 0, 0);

	test_sendall_iov_check_data();
	zassert_equal(fake_socket.sendmsg_calls, 1);
	zassert_equal(fake_socket.sendto_calls, 0);
}

ZTEST(server_function_tests, test_sendall_iov_partial_writes)
{
	const size_t max_write = 4;

	test_sendall_iov(&fake_socket_vtable, max_write, 0);

	test_sendall_iov_check_data();
	zassert_equal(fake_socket.sendmsg_calls, DIV_ROUND_UP(strlen(SENDALL_IOV_DATA), max_write));
	zassert_equal(fake_socket.sendto_calls, 0);
}

ZTEST(server_function_tests, test_sendall_iov_no_sendmsg)
{
	test_sendall_iov(&fake_socket_no_sendmsg_vtable, 0, 0);

	test_sendall_iov_check_data();
	zassert_equal(fake_socket.sendmsg_calls, 0);
	zassert_equal(fake_socket.sendto_calls, SENDALL_IOV_NON_EMPTY_BUFFERS);
}

ZTEST(server_function_tests, test_sendall_iov_sendmsg_enotsup)
{
	test_sendall_iov(&fake_socket_vtable, 0, ENOTSUP);

	test_sendall_iov_check_data();
	zassert_equal(fake_socket.sendmsg_calls, 1);
	zassert_equal(fake_socket.sendto_calls, SENDALL_IOV_NON_EMPTY_BUFFERS);
}

ZTEST(server_function_tests, test_sendall_iov_sendmsg_error)
{
	test_sendall_iov(&fake_socket_vtable, 0, EIO);

	zassert_equal(sendall_iov_ret, -EIO, "Unexpected result (%d)", sendall_iov_ret);
	zassert_equal(fake_socket.sendmsg_calls, 1);
	zassert_equal(fake_socket.sendto_calls, 0);
	zassert_equal(fake_socket.data_len, 0);
}

static void test_http1_dynamic_response_writes(bool post)
{
	static const char get_request[] = "GET /response_writes HTTP/1.1\r\n"
					  "Accept: */*\r\n"
					  "\r\n";
	static const char post_request[] = "POST /response_writes HTTP/1.1\r\n"
					   "Accept: */*\r\n"
					   "Content-Length: 17\r\n"
					   "\r\n" TEST_DYNAMIC_POST_PAYLOAD;
	static const char response[] = "HTTP/1.1 200 \r\n"
				       "Transfer-Encoding: chunked\r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n"
				       "10\r\n" TEST_DYNAMIC_GET_PAYLOAD "\r\n"
				       "0\r\n\r\n";
	const char *request = post ? post_request : get_request;
	int ret;

	BUILD_ASSERT(sizeof(response) - 1 <= sizeof(fake_socket.data));

	response_writes_fd = fake_socket_open(&fake_socket_vtable, 0, 0);
	k_sem_reset(&response_writes_done);

	ret = zsock_send(client_fd, request, strlen(request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	ret = k_sem_take(&response_writes_done, K_SECONDS(TIMEOUT_S));
	zassert_ok(ret, "Transaction not completed");

	(void)zsock_close(response_writes_fd);
	response_writes_fd = -1;

	/* Headers, body chunk and terminating chunk go out in one call */
	zassert_equal(fake_socket.data_len, strlen(response));
	zassert_mem_equal(fake_socket.data, response, strlen(response));
	zassert_equal(fake_socket.sendmsg_calls, 1);
	zassert_equal(fake_socket.sendto_calls, 0);
}

ZTEST(server_function_tests, test_http1_dynamic_get_response_single_write)
{
	test_http1_dynamic_response_writes(false);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_single_write)
{
	test_http1_dynamic_response_writes(true);
}

/* The response is started while request data is still arriving and nothing
 * is added once the request is complete, so the server has to terminate the
 * response on its own, exactly once.
 */
ZTEST(server_function_tests, test_http1_dynamic_post_response_early_body)
{
	static const char request_part1[] = "POST /response_headers HTTP/1.1\r\n"
					    "Accept: */*\r\n"
					    "Content-Length: 17\r\n"
					    "\r\n"
					    "Test dyn";
	static const char request_part2[] = "amic POST";
	static const char response_part1[] = "HTTP/1.1 200 \r\n"
					     "Transfer-Encoding: chunked\r\n"
					     "Content-Type: text/plain\r\n"
					     "\r\n"
					     "10\r\n" TEST_DYNAMIC_GET_PAYLOAD "\r\n";
	static const char response_part2[] = "0\r\n\r\n";
	size_t offset = 0;
	int ret;

	dynamic_response_headers_variant = DYNAMIC_RESPONSE_HEADERS_VARIANT_BODY_EARLY;

	ret = zsock_send(client_fd, request_part1, strlen(request_part1), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_read_data(&offset, strlen(response_part1));
	zassert_equal(offset, strlen(response_part1), "Unexpected data before request completed");
	zassert_mem_equal(buf, response_part1, strlen(response_part1));
	test_consume_data(&offset, strlen(response_part1));

	ret = zsock_send(client_fd, request_part2, strlen(request_part2), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_read_data(&offset, strlen(response_part2));
	zassert_mem_equal(buf, response_part2, strlen(response_part2));
	test_consume_data(&offset, strlen(response_part2));

	/* Give a duplicate terminating chunk time to arrive */
	k_msleep(100);

	ret = zsock_recv(client_fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	zassert_true(offset == 0 && ret < 0 && errno == EAGAIN, "Unexpected trailing data");
}

/* A 204 response is sent while request data is still arriving, so the server
 * must remember not to send body data or a terminating chunk once the request
 * is complete.
 */
static void test_http1_dynamic_post_response_early_no_body(uint8_t variant)
{
	static const char request_part1[] = "POST /response_headers HTTP/1.1\r\n"
					    "Accept: */*\r\n"
					    "Content-Length: 17\r\n"
					    "\r\n"
					    "Test dyn";
	static const char request_part2[] = "amic POST";
	static const char response[] = "HTTP/1.1 204 \r\n"
				       "Content-Type: text/plain\r\n"
				       "\r\n";
	size_t offset = 0;
	int ret;

	dynamic_response_headers_variant = variant;
	k_sem_reset(&dynamic_response_headers_done);

	ret = zsock_send(client_fd, request_part1, strlen(request_part1), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_read_data(&offset, strlen(response));
	zassert_mem_equal(buf, response, strlen(response));
	zassert_equal(offset, strlen(response), "Unexpected data after the headers");

	ret = zsock_send(client_fd, request_part2, strlen(request_part2), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_http1_next_response_in_sync();
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_early_204)
{
	test_http1_dynamic_post_response_early_no_body(DYNAMIC_RESPONSE_HEADERS_VARIANT_204_EARLY);
}

ZTEST(server_function_tests, test_http1_dynamic_post_response_early_204_body)
{
	test_http1_dynamic_post_response_early_no_body(
		DYNAMIC_RESPONSE_HEADERS_VARIANT_204_EARLY_BODY);
}

ZTEST(server_function_tests, test_http1_409_method_not_allowed)
{
	static const char http1_request[] =
		"POST / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Content-Type: text/html\r\n"
		"Content-Length: 13\r\n\r\n"
		TEST_STATIC_PAYLOAD;
	static const char expected_response[] =
		"HTTP/1.1 405 Method Not Allowed\r\n";
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

ZTEST(server_function_tests, test_http1_upgrade_409_method_not_allowed)
{
	static const char http1_request[] =
		"POST / HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Content-Type: text/html\r\n"
		"Content-Length: 13\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n\r\n"
		TEST_STATIC_PAYLOAD;
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "405"}
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	/* Verify HTTP1 switching protocols response. */
	expect_http1_switching_protocols(&offset);

	/* Verify HTTP2 frames. */
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, 1);
}

ZTEST(server_function_tests, test_http2_409_method_not_allowed)
{
	static const uint8_t request_post_static[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_POST_ROOT_STREAM_1,
		TEST_HTTP2_DATA_POST_ROOT_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "405"}
	};
	size_t offset = 0;
	int ret;

	ret = zsock_send(client_fd, request_post_static,
			 sizeof(request_post_static), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM,
				   expected_headers, 1);
}

ZTEST(server_function_tests, test_http1_500_internal_server_error)
{
	static const char http1_request[] =
		"GET /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 500 Internal Server Error\r\n";
	size_t offset = 0;
	int ret;

	dynamic_error = true;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

/* A resource callback can return -ETIMEDOUT for a reason of its own. That is
 * not a send timeout, so the client must still get the 500 response.
 */
ZTEST(server_function_tests, test_http1_500_on_callback_timeout)
{
	static const char http1_request[] =
		"GET /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 500 Internal Server Error\r\n";
	size_t offset = 0;
	int ret;

	dynamic_error = true;
	dynamic_error_ret = -ETIMEDOUT;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

ZTEST(server_function_tests, test_http1_upgrade_500_internal_server_error)
{
	static const char http1_request[] =
		"GET /dynamic HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: deflate, gzip, br\r\n"
		"Connection: Upgrade, HTTP2-Settings\r\n"
		"Upgrade: h2c\r\n"
		"HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n"
		"\r\n";
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "500"}
	};
	size_t offset = 0;
	int ret;

	dynamic_error = true;

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	/* Verify HTTP1 switching protocols response. */
	expect_http1_switching_protocols(&offset);

	/* Verify HTTP2 frames. */
	expect_http2_settings_frame(&offset, false);
	expect_http2_headers_frame(&offset, UPGRADE_STREAM_ID,
				   HTTP2_FLAG_END_HEADERS,
				   expected_headers, 1);
	/* Expect data frame with reason but don't check the content as it may
	 * depend on libc being used (i. e. string returned by strerror()).
	 */
	expect_http2_data_frame(&offset, UPGRADE_STREAM_ID, NULL, 0,
				HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests, test_http2_500_internal_server_error)
{
	static const uint8_t request_get_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "500"}
	};
	size_t offset = 0;
	int ret;

	dynamic_error = true;

	ret = zsock_send(client_fd, request_get_dynamic,
			 sizeof(request_get_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS,
				   expected_headers, 1);
	/* Expect data frame with reason but don't check the content as it may
	 * depend on libc being used (i. e. string returned by strerror()).
	 */
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, NULL, 0,
				HTTP2_FLAG_END_STREAM);
}

/* The HTTP/2 variant of test_http1_500_on_callback_timeout */
ZTEST(server_function_tests, test_http2_500_on_callback_timeout)
{
	static const uint8_t request_get_dynamic[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_DYNAMIC_STREAM_1,
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "500"}
	};
	size_t offset = 0;
	int ret;

	dynamic_error = true;
	dynamic_error_ret = -ETIMEDOUT;

	ret = zsock_send(client_fd, request_get_dynamic,
			 sizeof(request_get_dynamic), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS,
				   expected_headers, 1);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, NULL, 0,
				HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests_no_init, test_http_server_start_stop)
{
	struct net_sockaddr_in sa = { 0 };
	int ret;

	sa.sin_family = NET_AF_INET;
	sa.sin_port = net_htons(SERVER_PORT);

	ret = zsock_inet_pton(NET_AF_INET, SERVER_IPV4_ADDR, &sa.sin_addr.s_addr);
	zassert_equal(1, ret, "inet_pton() failed to convert %s", SERVER_IPV4_ADDR);

	zassert_ok(http_server_start(), "Failed to start the server");
	zassert_not_ok(http_server_start(), "Server start should report na error.");

	zassert_ok(http_server_stop(), "Failed to stop the server");
	zassert_not_ok(http_server_stop(), "Server stop should report na error.");

	zassert_ok(http_server_start(), "Failed to start the server");

	/* Server should be listening now. */
	ret = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_not_equal(ret, -1, "failed to create client socket (%d)", errno);
	client_fd = ret;

	zassert_ok(zsock_connect(client_fd, (struct net_sockaddr *)&sa, sizeof(sa)),
		   "failed to connect to the server (%d)", errno);
	zassert_ok(zsock_close(client_fd), "close() failed on the client fd (%d)", errno);
	client_fd = -1;

	/* Check if the server can be restarted again after client connected. */
	zassert_ok(http_server_stop(), "Failed to stop the server");
	zassert_ok(http_server_start(), "Failed to start the server");

	/* Let the server thread run. */
	k_msleep(CONFIG_HTTP_SERVER_RESTART_DELAY + 50);

	ret = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_not_equal(ret, -1, "failed to create client socket (%d)", errno);
	client_fd = ret;

	zassert_ok(zsock_connect(client_fd, (struct net_sockaddr *)&sa, sizeof(sa)),
		   "failed to connect to the server (%d)", errno);
	zassert_ok(zsock_close(client_fd), "close() failed on the client fd (%d)", errno);
	client_fd = -1;

	zassert_ok(http_server_stop(), "Failed to stop the server");
}

ZTEST(server_function_tests_no_init, test_get_frame_type_name)
{
	zassert_str_equal(get_frame_type_name(HTTP2_DATA_FRAME), "DATA",
			  "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_HEADERS_FRAME),
			  "HEADERS", "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_PRIORITY_FRAME),
			  "PRIORITY", "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_RST_STREAM_FRAME),
			  "RST_STREAM", "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_SETTINGS_FRAME),
			  "SETTINGS", "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_PUSH_PROMISE_FRAME),
			  "PUSH_PROMISE", "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_PING_FRAME), "PING",
			  "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_GOAWAY_FRAME),
			  "GOAWAY", "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_WINDOW_UPDATE_FRAME),
			  "WINDOW_UPDATE", "Unexpected frame type");
	zassert_str_equal(get_frame_type_name(HTTP2_CONTINUATION_FRAME),
			  "CONTINUATION", "Unexpected frame type");
}

ZTEST(server_function_tests_no_init, test_parse_http_frames)
{
	static struct http_client_ctx ctx_client1;
	static struct http_client_ctx ctx_client2;
	struct http2_frame *frame;

	unsigned char buffer1[] = {
		0x00, 0x00, 0x0c, 0x04, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x64, 0x00,
		0x04, 0x00, 0x00, 0xff, 0xff, 0x00
	};
	unsigned char buffer2[] = {
		0x00, 0x00, 0x21, 0x01, 0x05, 0x00, 0x00, 0x00,
		0x01, 0x82, 0x84, 0x86, 0x41, 0x8a, 0x0b, 0xe2,
		0x5c, 0x0b, 0x89, 0x70, 0xdc, 0x78, 0x0f, 0x03,
		0x53, 0x03, 0x2a, 0x2f, 0x2a, 0x90, 0x7a, 0x8a,
		0xaa, 0x69, 0xd2, 0x9a, 0xc4, 0xc0, 0x57, 0x68,
		0x0b, 0x83
	};

	memcpy(ctx_client1.buffer, buffer1, sizeof(buffer1));
	memcpy(ctx_client2.buffer, buffer2, sizeof(buffer2));

	ctx_client1.cursor = ctx_client1.buffer;
	ctx_client1.data_len = ARRAY_SIZE(buffer1);

	ctx_client2.cursor = ctx_client2.buffer;
	ctx_client2.data_len = ARRAY_SIZE(buffer2);

	/* Test: Buffer with the first frame */
	int parser1 = parse_http_frame_header(&ctx_client1, ctx_client1.cursor,
					      ctx_client1.data_len);

	zassert_equal(parser1, 0, "Failed to parse the first frame");

	frame = &ctx_client1.current_frame;

	/* Validate frame details for the 1st frame */
	zassert_equal(frame->length, 0x0C, "Expected length for the 1st frame doesn't match");
	zassert_equal(frame->type, 0x04, "Expected type for the 1st frame doesn't match");
	zassert_equal(frame->flags, 0x00, "Expected flags for the 1st frame doesn't match");
	zassert_equal(frame->stream_identifier, 0x00,
		      "Expected stream_identifier for the 1st frame doesn't match");

	/* Test: Buffer with the second frame */
	int parser2 = parse_http_frame_header(&ctx_client2, ctx_client2.cursor,
					      ctx_client2.data_len);

	zassert_equal(parser2, 0, "Failed to parse the second frame");

	frame = &ctx_client2.current_frame;

	/* Validate frame details for the 2nd frame */
	zassert_equal(frame->length, 0x21, "Expected length for the 2nd frame doesn't match");
	zassert_equal(frame->type, 0x01, "Expected type for the 2nd frame doesn't match");
	zassert_equal(frame->flags, 0x05, "Expected flags for the 2nd frame doesn't match");
	zassert_equal(frame->stream_identifier, 0x01,
		      "Expected stream_identifier for the 2nd frame doesn't match");
}

#if DT_HAS_COMPAT_STATUS_OKAY(zephyr_ram_disk)

#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>

FS_LITTLEFS_DECLARE_DEFAULT_CONFIG(storage);

#define TEST_PARTITION		storage_partition
#define TEST_PARTITION_ID	PARTITION_ID(TEST_PARTITION)

#define LFS_MNTP		"/littlefs"
#define TEST_FILE		"static_file.html"
#define TEST_DIR_NAME		"files"
#define TEST_DIR		"/" TEST_DIR_NAME
#define TEST_DIR_PATH		LFS_MNTP TEST_DIR

static struct http_resource_detail_static_fs static_file_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC_FS,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
			.content_type = "text/html",
		},
	.fs_path = TEST_DIR_PATH,
};

HTTP_RESOURCE_DEFINE(static_file_resource, test_http_service, "/static_file.html",
		     &static_file_resource_detail);

struct fs_mount_t littlefs_mnt = {
	.type = FS_LITTLEFS,
	.fs_data = &storage,
	.storage_dev = (void *)TEST_PARTITION_ID,
	.mnt_point = LFS_MNTP,
};

void test_clear_flash(void)
{
	int rc;
	const struct flash_area *fap;

	rc = flash_area_open(TEST_PARTITION_ID, &fap);
	zassert_equal(rc, 0, "Opening flash area for erase [%d]\n", rc);

	rc = flash_area_flatten(fap, 0, fap->fa_size);
	zassert_equal(rc, 0, "Erasing flash area [%d]\n", rc);
}

static int test_mount(void)
{
	int ret;

	ret = fs_mount(&littlefs_mnt);
	if (ret < 0) {
		TC_PRINT("Error mounting fs [%d]\n", ret);
		return TC_FAIL;
	}

	return TC_PASS;
}

static int test_unmount(void)
{
	int ret;

	ret = fs_unmount(&littlefs_mnt);
	if (ret < 0 && ret != -EINVAL) {
		TC_PRINT("Error unmounting fs [%d]\n", ret);
		return TC_FAIL;
	}

	return TC_PASS;
}

#ifndef PATH_MAX
#define PATH_MAX 64
#endif

int check_file_dir_exists(const char *fpath)
{
	int res;
	struct fs_dirent entry;

	res = fs_stat(fpath, &entry);

	return !res;
}

int test_file_write(struct fs_file_t *filep, const char *test_str)
{
	ssize_t brw;
	int res;

	TC_PRINT("\nWrite tests:\n");

	/* Verify fs_seek() */
	res = fs_seek(filep, 0, FS_SEEK_SET);
	if (res) {
		TC_PRINT("fs_seek failed [%d]\n", res);
		fs_close(filep);
		return res;
	}

	TC_PRINT("Data written:\"%s\"\n\n", test_str);

	/* Verify fs_write() */
	brw = fs_write(filep, (char *)test_str, strlen(test_str));
	if (brw < 0) {
		TC_PRINT("Failed writing to file [%zd]\n", brw);
		fs_close(filep);
		return brw;
	}

	if (brw < strlen(test_str)) {
		TC_PRINT("Unable to complete write. Volume full.\n");
		TC_PRINT("Number of bytes written: [%zd]\n", brw);
		fs_close(filep);
		return TC_FAIL;
	}

	TC_PRINT("Data successfully written!\n");

	return res;
}

int test_mkdir(const char *dir_path, const char *file)
{
	int res;
	struct fs_file_t filep;
	char file_path[PATH_MAX] = { 0 };

	fs_file_t_init(&filep);
	res = sprintf(file_path, "%s/%s", dir_path, file);
	__ASSERT_NO_MSG(res < sizeof(file_path));

	if (check_file_dir_exists(dir_path)) {
		TC_PRINT("Dir %s exists\n", dir_path);
		return TC_FAIL;
	}

	TC_PRINT("Creating new dir %s\n", dir_path);

	/* Verify fs_mkdir() */
	res = fs_mkdir(dir_path);
	if (res) {
		TC_PRINT("Error creating dir[%d]\n", res);
		return res;
	}

	res = fs_open(&filep, file_path, FS_O_CREATE | FS_O_RDWR);
	if (res) {
		TC_PRINT("Failed opening file [%d]\n", res);
		return res;
	}

	TC_PRINT("Testing write to file %s\n", file_path);
	res = test_file_write(&filep, TEST_STATIC_FS_PAYLOAD);
	if (res) {
		fs_close(&filep);
		return res;
	}

	res = fs_close(&filep);
	if (res) {
		TC_PRINT("Error closing file [%d]\n", res);
		return res;
	}

	TC_PRINT("Created dir %s!\n", dir_path);

	return res;
}

static int setup_fs(const char *file_ending)
{
	char filename_buf[sizeof(TEST_FILE)+5] = TEST_FILE;

	strcat(filename_buf, file_ending);
	test_clear_flash();

	zassert_equal(test_unmount(), TC_PASS, "Failed to unmount fs");
	zassert_equal(test_mount(), TC_PASS, "Failed to mount fs");

	return test_mkdir(TEST_DIR_PATH, filename_buf);
}

ZTEST(server_function_tests, test_http1_static_fs)
{
	static const char http1_request[] =
		"GET /static_file.html HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 30\r\n"
		"Content-Type: text/html\r\n"
		"\r\n"
		TEST_STATIC_FS_PAYLOAD;
	size_t offset = 0;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

ZTEST(server_function_tests, test_http1_static_fs_query)
{
	static const char http1_request[] =
		"GET /static_file.html?v=1 HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 30\r\n"
		"Content-Type: text/html\r\n"
		"\r\n"
		TEST_STATIC_FS_PAYLOAD;
	size_t offset = 0;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

ZTEST(server_function_tests, test_http1_static_fs_keep_alive)
{
	static const char http1_request_1[] =
		"GET /static_file.html HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char http1_request_2[] =
		"GET /static_file.html HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Connection: close\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 30\r\n"
		"Content-Type: text/html\r\n"
		"\r\n"
		TEST_STATIC_FS_PAYLOAD;
	size_t offset = 0;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, http1_request_1, strlen(http1_request_1), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
	test_consume_data(&offset, sizeof(expected_response) - 1);

	/* The body is exactly Content-Length bytes long, so the next bytes on
	 * the connection must be the status line of the second response.
	 */
	ret = zsock_send(client_fd, http1_request_2, strlen(http1_request_2), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
	test_consume_data(&offset, sizeof(expected_response) - 1);

	/* Second request included connection: close, so we should expect the
	 * connection to be closed now.
	 */
	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection should've been closed");
}

ZTEST(server_function_tests, test_http1_static_fs_split_body)
{
	static const char expected_response[] = "HTTP/1.1 200 OK\r\n"
						"Content-Length: 30\r\n"
						"Content-Type: text/html\r\n"
						"\r\n"
						TEST_STATIC_FS_PAYLOAD;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	test_http1_split_body("GET /static_file.html HTTP/1.1\r\n"
			      "Host: 127.0.0.1:8080\r\n"
			      "Content-Length: 4\r\n"
			      "\r\n",
			      "abcd", expected_response, &followup_delete);
}

/* HPACK-encoded "GET /static_file.html" request, END_STREAM | END_HEADERS set.
 * :method: GET (indexed, 0x82), :scheme: http (indexed, 0x86) and :path with an
 * indexed name (4) and a literal, non-Huffman value.
 */
#define TEST_HTTP2_HEADERS_GET_STATIC_FS(_stream_id) \
	0x00, 0x00, 0x15, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x04, 0x11, 0x2f, 0x73, 0x74, 0x61, 0x74, 0x69, 0x63, 0x5f, \
	0x66, 0x69, 0x6c, 0x65, 0x2e, 0x68, 0x74, 0x6d, 0x6c

ZTEST(server_function_tests, test_http2_static_fs)
{
	static const uint8_t request_get_static_fs[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_STATIC_FS(TEST_STREAM_ID_1),
	};
	/* Second request, sent once the first one has been served. Serving a
	 * static filesystem resource must not clobber the connection RX state,
	 * so the server has to keep processing the connection normally.
	 */
	static const uint8_t request_get_static_fs_again[] = {
		TEST_HTTP2_HEADERS_GET_STATIC_FS(TEST_STREAM_ID_2),
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, request_get_static_fs,
			 sizeof(request_get_static_fs), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_FS_PAYLOAD,
				strlen(TEST_STATIC_FS_PAYLOAD), HTTP2_FLAG_END_STREAM);

	ret = zsock_send(client_fd, request_get_static_fs_again,
			 sizeof(request_get_static_fs_again), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_2, TEST_STATIC_FS_PAYLOAD,
				strlen(TEST_STATIC_FS_PAYLOAD), HTTP2_FLAG_END_STREAM);
}

/* A response to an empty file has no content, so its HEADERS frame must end
 * the stream.
 */
ZTEST(server_function_tests, test_http2_static_fs_empty_file)
{
	static const uint8_t request_get_static_fs[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_STATIC_FS(TEST_STREAM_ID_1),
	};
	struct fs_file_t file;
	size_t offset = 0;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	/* Empty the file the setup wrote */
	fs_file_t_init(&file);
	ret = fs_open(&file, TEST_DIR_PATH "/" TEST_FILE, FS_O_WRITE | FS_O_TRUNC);
	zassert_ok(ret, "Failed to truncate the file (%d)", ret);
	ret = fs_close(&file);
	zassert_ok(ret, "Failed to close the file (%d)", ret);

	ret = zsock_send(client_fd, request_get_static_fs, sizeof(request_get_static_fs), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1,
				   HTTP2_FLAG_END_HEADERS | HTTP2_FLAG_END_STREAM, NULL, 0);
	zassert_equal(offset, 0, "Unexpected data after the headers");
}

/* HPACK-encoded "GET /static_file.html?v=1" request, encoded as above. */
#define TEST_HTTP2_HEADERS_GET_STATIC_FS_QUERY(_stream_id) \
	0x00, 0x00, 0x19, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x04, 0x15, 0x2f, 0x73, 0x74, 0x61, 0x74, 0x69, 0x63, 0x5f, \
	0x66, 0x69, 0x6c, 0x65, 0x2e, 0x68, 0x74, 0x6d, 0x6c, 0x3f, 0x76, 0x3d, \
	0x31

ZTEST(server_function_tests, test_http2_static_fs_query)
{
	static const uint8_t request_get_static_fs[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_STATIC_FS_QUERY(TEST_STREAM_ID_1),
		TEST_HTTP2_GOAWAY,
	};
	size_t offset = 0;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, request_get_static_fs,
			 sizeof(request_get_static_fs), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_FS_PAYLOAD,
				strlen(TEST_STATIC_FS_PAYLOAD), HTTP2_FLAG_END_STREAM);
}

/* A missing file gets 404, and the 404 ends the stream. */
ZTEST(server_function_tests, test_http2_static_fs_not_found)
{
	static const uint8_t request_get_static_fs[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_STATIC_FS(TEST_STREAM_ID_1),
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers[] = {
		{.name = ":status", .value = "404"},
	};
	size_t offset = 0;
	int ret;

	test_clear_flash();
	zassert_equal(test_unmount(), TC_PASS, "Failed to unmount fs");
	zassert_equal(test_mount(), TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, request_get_static_fs, sizeof(request_get_static_fs), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS,
				   expected_headers, ARRAY_SIZE(expected_headers));
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, NULL, 0, HTTP2_FLAG_END_STREAM);
}

/* Served from the mount point, so that a request for TEST_DIR names a directory */
static struct http_resource_detail_static_fs static_fs_fallback_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC_FS,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.fs_path = LFS_MNTP,
	.fallback_file = TEST_DIR_NAME "/" TEST_FILE,
};

HTTP_RESOURCE_DEFINE(static_fs_fallback_resource, test_http_service, "/spa/*",
		     &static_fs_fallback_resource_detail);
/* The file name is fs_path plus the whole URL path, so these two name the directory */
HTTP_RESOURCE_DEFINE(static_fs_dir_route_resource, test_http_service, TEST_DIR,
		     &static_fs_fallback_resource_detail);

static struct http_resource_detail_static_fs static_fs_nofallback_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC_FS,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.fs_path = LFS_MNTP,
};

HTTP_RESOURCE_DEFINE(static_fs_dir_resource, test_http_service, TEST_DIR "/",
		     &static_fs_nofallback_resource_detail);

/* A missing path without an extension gets the fallback file, so does a route named
 * like a directory, a missing path with an extension still gets 404. The query string
 * is not part of the extension check.
 */
ZTEST(server_function_tests, test_http1_static_fs_fallback_file)
{
	static const char http1_request_route[] =
		"GET /spa/settings/network HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char http1_request_dir_route[] =
		"GET " TEST_DIR " HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char http1_request_route_query[] =
		"GET /spa/settings?v=1.js HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response_route[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 30\r\n"
		"Content-Type: text/html\r\n"
		"\r\n"
		TEST_STATIC_FS_PAYLOAD;
	static const char http1_request_asset[] =
		"GET /spa/missing.js HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response_asset[] =
		"HTTP/1.1 404 Not Found\r\n"
		"Content-Length: 9\r\n"
		"\r\n"
		"Not Found";
	static const struct {
		const char *request;
		const char *response;
		size_t response_len;
	} cases[] = {
		{http1_request_route, expected_response_route,
		 sizeof(expected_response_route) - 1},
		{http1_request_route_query, expected_response_route,
		 sizeof(expected_response_route) - 1},
		{http1_request_dir_route, expected_response_route,
		 sizeof(expected_response_route) - 1},
		{http1_request_asset, expected_response_asset,
		 sizeof(expected_response_asset) - 1},
	};
	size_t offset;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ARRAY_FOR_EACH(cases, i) {
		ret = zsock_send(client_fd, cases[i].request, strlen(cases[i].request), 0);
		zassert_not_equal(ret, -1, "send() failed (%d)", errno);

		memset(buf, 0, sizeof(buf));
		offset = 0;

		test_read_data(&offset, cases[i].response_len);
		zassert_mem_equal(buf, cases[i].response, cases[i].response_len,
				  "Unexpected response to request %zu", i);
	}
}

/* A directory of the requested name is not a file to serve: 404, not a failed open. */
ZTEST(server_function_tests, test_http1_static_fs_directory)
{
	static const char http1_request[] =
		"GET " TEST_DIR "/ HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 404 Not Found\r\n"
		"Content-Length: 9\r\n"
		"\r\n"
		"Not Found";
	size_t offset = 0;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
}

/* HPACK-encoded "GET /spa/settings/network" and "GET /spa/missing.js" requests,
 * encoded as TEST_HTTP2_HEADERS_GET_STATIC_FS.
 */
#define TEST_HTTP2_HEADERS_GET_SPA_ROUTE(_stream_id) \
	0x00, 0x00, 0x19, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x04, 0x15, 0x2f, 0x73, 0x70, 0x61, 0x2f, 0x73, 0x65, 0x74, \
	0x74, 0x69, 0x6e, 0x67, 0x73, 0x2f, 0x6e, 0x65, 0x74, 0x77, 0x6f, 0x72, \
	0x6b
#define TEST_HTTP2_HEADERS_GET_SPA_ASSET(_stream_id) \
	0x00, 0x00, 0x13, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x04, 0x0f, 0x2f, 0x73, 0x70, 0x61, 0x2f, 0x6d, 0x69, 0x73, \
	0x73, 0x69, 0x6e, 0x67, 0x2e, 0x6a, 0x73

ZTEST(server_function_tests, test_http2_static_fs_fallback_file)
{
	static const uint8_t request_get_route[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_SPA_ROUTE(TEST_STREAM_ID_1),
	};
	static const uint8_t request_get_asset[] = {
		TEST_HTTP2_HEADERS_GET_SPA_ASSET(TEST_STREAM_ID_2),
		TEST_HTTP2_GOAWAY,
	};
	const struct http_header expected_headers_route[] = {
		{.name = ":status", .value = "200"},
		{.name = "content-type", .value = "text/html"},
	};
	const struct http_header expected_headers_asset[] = {
		{.name = ":status", .value = "404"},
	};
	size_t offset = 0;
	int ret;

	ret = setup_fs("");
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, request_get_route, sizeof(request_get_route), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS,
				   expected_headers_route, ARRAY_SIZE(expected_headers_route));
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, TEST_STATIC_FS_PAYLOAD,
				strlen(TEST_STATIC_FS_PAYLOAD), HTTP2_FLAG_END_STREAM);

	ret = zsock_send(client_fd, request_get_asset, sizeof(request_get_asset), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	expect_http2_headers_frame(&offset, TEST_STREAM_ID_2, HTTP2_FLAG_END_HEADERS,
				   expected_headers_asset, ARRAY_SIZE(expected_headers_asset));
	expect_http2_data_frame(&offset, TEST_STREAM_ID_2, NULL, 0, HTTP2_FLAG_END_STREAM);
}

ZTEST(server_function_tests, test_http1_static_fs_compression)
{
#define HTTP1_COMPRESSION_REQUEST                                                                  \
	"GET /static_file.html HTTP/1.1\r\n"                                                       \
	"Host: 127.0.0.1:8080\r\n"                                                                 \
	"User-Agent: curl/7.68.0\r\n"                                                              \
	"Accept: */*\r\n"                                                                          \
	"Accept-Encoding: %s\r\n"                                                                  \
	"\r\n"
#define HTTP1_COMPRESSION_RESPONSE                                                                 \
	"HTTP/1.1 200 OK\r\n"                                                                      \
	"Content-Length: 30\r\n"                                                                   \
	"Content-Type: text/html\r\n"                                                              \
	"Content-Encoding: %s\r\n"                                                                 \
	"\r\n" TEST_STATIC_FS_PAYLOAD

	static const char mixed_compression_str[] = "gzip, deflate, br";
	static char http1_request[sizeof(HTTP1_COMPRESSION_REQUEST) +
				  ARRAY_SIZE(mixed_compression_str)] = {0};
	static char expected_response[sizeof(HTTP1_COMPRESSION_RESPONSE) +
				      HTTP_COMPRESSION_MAX_STRING_LEN] = {0};
	static const char *const file_ending_map[] = {[HTTP_GZIP] = ".gz",
						      [HTTP_COMPRESS] = ".lzw",
						      [HTTP_DEFLATE] = ".zz",
						      [HTTP_BR] = ".br",
						      [HTTP_ZSTD] = ".zst"};
	size_t offset;
	int ret;
	int expected_response_size;

	for (enum http_compression i = 0; compression_value_is_valid(i); ++i) {
		offset = 0;

		if (i == HTTP_NONE) {
			continue;
		}
		TC_PRINT("Testing %s compression...\n", http_compression_text(i));
		zassert(i < ARRAY_SIZE(file_ending_map), "No file ending defined for compression");

		sprintf(http1_request, HTTP1_COMPRESSION_REQUEST, http_compression_text(i));
		expected_response_size = sprintf(expected_response, HTTP1_COMPRESSION_RESPONSE,
						 http_compression_text(i));

		ret = setup_fs(file_ending_map[i]);
		zassert_equal(ret, TC_PASS, "Failed to mount fs");

		ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
		zassert_not_equal(ret, -1, "send() failed (%d)", errno);

		memset(buf, 0, sizeof(buf));

		test_read_data(&offset, expected_response_size);
		zassert_mem_equal(buf, expected_response, expected_response_size,
				  "Received data doesn't match expected response");
	}

	offset = 0;
	TC_PRINT("Testing mixed compression...\n");
	sprintf(http1_request, HTTP1_COMPRESSION_REQUEST, mixed_compression_str);
	expected_response_size = sprintf(expected_response, HTTP1_COMPRESSION_RESPONSE,
					 http_compression_text(HTTP_BR));
	ret = setup_fs(file_ending_map[HTTP_BR]);
	zassert_equal(ret, TC_PASS, "Failed to mount fs");

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, expected_response_size);
	zassert_mem_equal(buf, expected_response, expected_response_size,
			  "Received data doesn't match expected response");
}

#define TEST_DIR_OVERLAP	LFS_MNTP "/testfs"
#define TEST_FILE_OVERLAP	"test_file"

static struct http_resource_detail_static_fs static_file_resource_detail_dir = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC_FS,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
			.content_type = "text/html",
		},
	.fs_path = LFS_MNTP,
};

HTTP_RESOURCE_DEFINE(static_fs_resource_dir, test_http_service, "/testfs",
		     &static_file_resource_detail_dir);

static const char static_overlap_resource_payload[] = TEST_STATIC_PAYLOAD;
struct http_resource_detail_static static_overlap_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		},
	.static_data = static_overlap_resource_payload,
	.static_data_len = sizeof(static_overlap_resource_payload) - 1,
};

HTTP_RESOURCE_DEFINE(static_overlap_resource, test_http_service, "/testfs/static",
		     &static_overlap_resource_detail);

static void setup_fs_with_subdir(void)
{
	test_clear_flash();

	zassert_equal(test_unmount(), TC_PASS, "Failed to unmount fs");
	zassert_equal(test_mount(), TC_PASS, "Failed to mount fs");

	zassert_equal(test_mkdir(TEST_DIR_OVERLAP, TEST_FILE_OVERLAP), TC_PASS,
		      "Failed to create dir");
}

/* Verify that if the filesystem resource overlaps with a statically defined one,
 * the latter takes preference.
 */
ZTEST(server_function_tests, test_http1_static_fs_overlap)
{
	static const char http1_request_file[] =
		"GET /testfs/test_file HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response_file[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 30\r\n"
		"Content-Type: text/html\r\n"
		"\r\n"
		TEST_STATIC_FS_PAYLOAD;
	static const char http1_request_static[] =
		"GET /testfs/static HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response_static[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: text/html\r\n"
		"Content-Length: 13\r\n"
		"\r\n"
		TEST_STATIC_PAYLOAD;
	size_t offset = 0;
	int ret;

	setup_fs_with_subdir();

	ret = zsock_send(client_fd, http1_request_static, strlen(http1_request_static), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response_static) - 1);
	zassert_mem_equal(buf, expected_response_static, sizeof(expected_response_static) - 1,
			  "Received data doesn't match expected response");

	ret = zsock_send(client_fd, http1_request_file, strlen(http1_request_file), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));
	offset = 0;

	test_read_data(&offset, sizeof(expected_response_file) - 1);
	zassert_mem_equal(buf, expected_response_file, sizeof(expected_response_file) - 1,
			  "Received data doesn't match expected response");
}

#endif /* DT_HAS_COMPAT_STATUS_OKAY(zephyr_ram_disk) */

#if defined(CONFIG_FILE_SYSTEM)

#include <zephyr/fs/fs.h>
#include <zephyr/fs/fs_sys.h>

/* A file system holding one file whose content may not match the size stat
 * reports: stat reports mock_fs_file_size, reads deliver the first
 * mock_fs_content_len bytes of MOCK_FS_CONTENT, repeated as often as needed,
 * and then return mock_fs_read_result, a negative error or 0 for end of file.
 */
#define MOCK_FS_TYPE		FS_TYPE_EXTERNAL_BASE
#define MOCK_FS_MNTP		"/mockfs"
#define MOCK_FS_FILE		"/mismatch.html"
#define MOCK_FS_FILE_SIZE	64U
#define MOCK_FS_CONTENT_10	"0123456789"
#define MOCK_FS_CONTENT		MOCK_FS_CONTENT_10 MOCK_FS_CONTENT_10 MOCK_FS_CONTENT_10 \
				MOCK_FS_CONTENT_10 MOCK_FS_CONTENT_10 MOCK_FS_CONTENT_10 \
				MOCK_FS_CONTENT_10 MOCK_FS_CONTENT_10 MOCK_FS_CONTENT_10 \
				MOCK_FS_CONTENT_10

static size_t mock_fs_file_size;
static size_t mock_fs_content_len;
static ssize_t mock_fs_read_result;
static size_t mock_fs_pos;

static int mock_fs_mount(struct fs_mount_t *mountp)
{
	ARG_UNUSED(mountp);

	return 0;
}

static int mock_fs_stat(struct fs_mount_t *mountp, const char *path, struct fs_dirent *entry)
{
	ARG_UNUSED(mountp);

	if (strcmp(path, MOCK_FS_MNTP MOCK_FS_FILE) != 0) {
		return -ENOENT;
	}

	entry->type = FS_DIR_ENTRY_FILE;
	entry->size = mock_fs_file_size;

	return 0;
}

static int mock_fs_open(struct fs_file_t *filp, const char *path, fs_mode_t flags)
{
	ARG_UNUSED(filp);
	ARG_UNUSED(flags);

	if (strcmp(path, MOCK_FS_MNTP MOCK_FS_FILE) != 0) {
		return -ENOENT;
	}

	mock_fs_pos = 0U;

	return 0;
}

static ssize_t mock_fs_read(struct fs_file_t *filp, void *dest, size_t nbytes)
{
	size_t len;

	ARG_UNUSED(filp);

	if (mock_fs_pos >= mock_fs_content_len) {
		return mock_fs_read_result;
	}

	len = MIN(nbytes, mock_fs_content_len - mock_fs_pos);
	for (size_t i = 0; i < len; i++) {
		((uint8_t *)dest)[i] = MOCK_FS_CONTENT[(mock_fs_pos + i) % strlen(MOCK_FS_CONTENT)];
	}
	mock_fs_pos += len;

	return len;
}

static int mock_fs_close(struct fs_file_t *filp)
{
	ARG_UNUSED(filp);

	return 0;
}

static const struct fs_file_system_t mock_fs = {
	.mount = mock_fs_mount,
	.stat = mock_fs_stat,
	.open = mock_fs_open,
	.read = mock_fs_read,
	.close = mock_fs_close,
};

static struct http_resource_detail_static_fs mock_fs_resource_detail = {
	.common = {
			.type = HTTP_RESOURCE_TYPE_STATIC_FS,
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),
			.content_type = "text/html",
		},
	.fs_path = MOCK_FS_MNTP,
};

HTTP_RESOURCE_DEFINE(mock_fs_resource, test_http_service, MOCK_FS_FILE,
		     &mock_fs_resource_detail);

static void setup_mock_fs_file(size_t file_size, size_t content_len, ssize_t read_result)
{
	static struct fs_mount_t mock_fs_mnt = {
		.type = MOCK_FS_TYPE,
		.mnt_point = MOCK_FS_MNTP,
	};
	static bool mounted;
	int ret;

	if (!mounted) {
		ret = fs_register(MOCK_FS_TYPE, &mock_fs);
		zassert_ok(ret, "Failed to register mock fs (%d)", ret);
		ret = fs_mount(&mock_fs_mnt);
		zassert_ok(ret, "Failed to mount mock fs (%d)", ret);
		mounted = true;
	}

	mock_fs_file_size = file_size;
	mock_fs_content_len = content_len;
	mock_fs_read_result = read_result;
}

static void setup_mock_fs(size_t content_len, ssize_t read_result)
{
	setup_mock_fs_file(MOCK_FS_FILE_SIZE, content_len, read_result);
}

static void test_http1_static_fs_short_read(ssize_t read_result)
{
	static const char http1_request[] =
		"GET " MOCK_FS_FILE " HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"\r\n";
	static const char expected_response[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 64\r\n"
		"Content-Type: text/html\r\n"
		"\r\n"
		MOCK_FS_CONTENT_10;
	size_t offset = 0;
	int ret;

	setup_mock_fs(strlen(MOCK_FS_CONTENT_10), read_result);

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, sizeof(expected_response) - 1);
	zassert_mem_equal(buf, expected_response, sizeof(expected_response) - 1,
			  "Received data doesn't match expected response");
	test_consume_data(&offset, sizeof(expected_response) - 1);
	zassert_equal(offset, 0, "Unexpected data after the partial body");

	/* The body is shorter than the announced Content-Length, so the server
	 * must close the connection rather than wait for another request.
	 */
	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection not closed after a short body (%d, errno %d)", ret,
		      errno);
}

ZTEST(server_function_tests, test_http1_static_fs_read_error)
{
	test_http1_static_fs_short_read(-EIO);
}

ZTEST(server_function_tests, test_http1_static_fs_read_eof)
{
	test_http1_static_fs_short_read(0);
}

ZTEST(server_function_tests, test_http1_static_fs_grown_file)
{
	static const char http1_request[] =
		"GET " MOCK_FS_FILE " HTTP/1.1\r\n"
		"Host: 127.0.0.1:8080\r\n"
		"User-Agent: curl/7.68.0\r\n"
		"Accept: */*\r\n"
		"Connection: close\r\n"
		"\r\n";
	static const char expected_headers[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 64\r\n"
		"Content-Type: text/html\r\n"
		"\r\n";
	const size_t headers_len = sizeof(expected_headers) - 1;
	size_t offset = 0;
	int ret;

	/* The file holds more data than the size reported by stat, as if it
	 * had grown after the server looked it up.
	 */
	setup_mock_fs(MOCK_FS_FILE_SIZE + 20U, 0);

	ret = zsock_send(client_fd, http1_request, strlen(http1_request), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	test_read_data(&offset, headers_len + MOCK_FS_FILE_SIZE);
	zassert_mem_equal(buf, expected_headers, headers_len,
			  "Received headers don't match expected response");
	zassert_mem_equal(buf + headers_len, MOCK_FS_CONTENT, MOCK_FS_FILE_SIZE,
			  "Received body doesn't match the file content");
	test_consume_data(&offset, headers_len + MOCK_FS_FILE_SIZE);

	/* Collect everything up to the close: the body must end at the
	 * announced Content-Length.
	 */
	do {
		ret = zsock_recv(client_fd, buf + offset, sizeof(buf) - offset, 0);
		zassert_not_equal(ret, -1, "recv() failed (%d)", errno);
		offset += ret;
	} while (ret > 0);

	zassert_equal(offset, 0, "%zu bytes sent past Content-Length", offset);
}

/* HPACK-encoded "GET /mismatch.html" request, encoded as
 * TEST_HTTP2_HEADERS_GET_STATIC_FS.
 */
#define TEST_HTTP2_HEADERS_GET_MOCK_FS(_stream_id) \
	0x00, 0x00, 0x12, 0x01, 0x05, 0x00, 0x00, 0x00, _stream_id, \
	0x82, 0x86, 0x04, 0x0e, 0x2f, 0x6d, 0x69, 0x73, 0x6d, 0x61, 0x74, 0x63, \
	0x68, 0x2e, 0x68, 0x74, 0x6d, 0x6c

static void test_http2_static_fs_short_read(ssize_t read_result)
{
	static const uint8_t request_get_mock_fs[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_MOCK_FS(TEST_STREAM_ID_1),
	};
	size_t offset = 0;
	int ret;

	setup_mock_fs(strlen(MOCK_FS_CONTENT_10), read_result);

	ret = zsock_send(client_fd, request_get_mock_fs, sizeof(request_get_mock_fs), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame(&offset, TEST_STREAM_ID_1, MOCK_FS_CONTENT_10,
				strlen(MOCK_FS_CONTENT_10), 0);
	zassert_equal(offset, 0, "Unexpected data after the partial body");

	/* The stream cannot be completed, so the server must close the
	 * connection rather than leave the stream open.
	 */
	ret = zsock_recv(client_fd, buf, sizeof(buf), 0);
	zassert_equal(ret, 0, "Connection not closed after a short body (%d, errno %d)", ret,
		      errno);
}

ZTEST(server_function_tests, test_http2_static_fs_read_error)
{
	test_http2_static_fs_short_read(-EIO);
}

ZTEST(server_function_tests, test_http2_static_fs_read_eof)
{
	test_http2_static_fs_short_read(0);
}

/* File data the server sends per data frame */
#define TEST_HTTP2_STATIC_FS_CHUNK_SIZE                                                            \
	COND_CODE_0(CONFIG_HTTP_SERVER_STATIC_FS_RESPONSE_SIZE, (64),                              \
		    (MIN(CONFIG_HTTP_SERVER_STATIC_FS_RESPONSE_SIZE, 16384)))

/* A file is sent in data frames of the configured chunk size, the rest of it
 * in the last one, which ends the stream.
 */
ZTEST(server_function_tests, test_http2_static_fs_frame_size)
{
	static const uint8_t request_get_mock_fs[] = {
		TEST_HTTP2_MAGIC,
		TEST_HTTP2_SETTINGS,
		TEST_HTTP2_SETTINGS_ACK,
		TEST_HTTP2_HEADERS_GET_MOCK_FS(TEST_STREAM_ID_1),
	};
	/* Less than the smallest chunk size */
	const size_t rest_len = 30;
	const size_t file_size = 2 * TEST_HTTP2_STATIC_FS_CHUNK_SIZE + rest_len;
	size_t offset = 0;
	size_t pos = 0;
	int ret;

	/* More content than the size stat reports, none of it may be sent */
	setup_mock_fs_file(file_size, file_size + 20U, 0);

	ret = zsock_send(client_fd, request_get_mock_fs, sizeof(request_get_mock_fs), 0);
	zassert_not_equal(ret, -1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	expect_http2_settings_frame(&offset, false);
	expect_http2_settings_frame(&offset, true);
	expect_http2_headers_frame(&offset, TEST_STREAM_ID_1, HTTP2_FLAG_END_HEADERS, NULL, 0);
	expect_http2_data_frame_pattern(&offset, TEST_STREAM_ID_1, TEST_HTTP2_STATIC_FS_CHUNK_SIZE,
					0, &pos);
	expect_http2_data_frame_pattern(&offset, TEST_STREAM_ID_1, TEST_HTTP2_STATIC_FS_CHUNK_SIZE,
					0, &pos);
	expect_http2_data_frame_pattern(&offset, TEST_STREAM_ID_1, rest_len, HTTP2_FLAG_END_STREAM,
					&pos);
	zassert_equal(offset, 0, "Unexpected data after the last frame");
}

#endif /* CONFIG_FILE_SYSTEM */

#define FALLBACK_SERVER_PORT (SERVER_PORT + 1)

static K_SEM_DEFINE(fallback_request_sem, 0, 1);
static K_SEM_DEFINE(fallback_aborted_sem, 0, 1);

static int fallback_cb(struct http_client_ctx *client, enum http_transaction_status status,
		       const struct http_request_ctx *request_ctx,
		       struct http_response_ctx *response_ctx, void *user_data)
{
	ARG_UNUSED(client);
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	switch (status) {
	case HTTP_SERVER_TRANSACTION_ABORTED:
		k_sem_give(&fallback_aborted_sem);
		break;
	case HTTP_SERVER_REQUEST_DATA_MORE:
		k_sem_give(&fallback_request_sem);
		break;
	case HTTP_SERVER_REQUEST_DATA_FINAL:
		response_ctx->final_chunk = true;
		break;
	default:
		break;
	}

	return 0;
}

static struct http_resource_detail_dynamic fallback_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
		.content_type = "text/plain",
	},
	.cb = fallback_cb,
	.user_data = NULL,
};

/* A service with no resources of its own, every request ends up in the fallback. */
static uint16_t fallback_service_port = FALLBACK_SERVER_PORT;
HTTP_SERVICE_DEFINE_EMPTY(fallback_http_service, SERVER_IPV4_ADDR, &fallback_service_port, 2, 10,
			  NULL, (struct http_resource_detail *)&fallback_detail, NULL);

static int fallback_connect(void)
{
	struct net_sockaddr_in sa = { 0 };
	struct timeval optval = {
		.tv_sec = TIMEOUT_S,
		.tv_usec = 0,
	};
	int fd;
	int ret;

	fd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(fd >= 0, "Failed to create client socket (%d)", errno);

	ret = zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval, sizeof(optval));
	zassert_ok(ret, "Failed to set timeout (%d)", errno);

	sa.sin_family = NET_AF_INET;
	sa.sin_port = net_htons(FALLBACK_SERVER_PORT);

	ret = zsock_inet_pton(NET_AF_INET, SERVER_IPV4_ADDR, &sa.sin_addr.s_addr);
	zassert_equal(ret, 1, "inet_pton() failed to convert %s", SERVER_IPV4_ADDR);

	ret = zsock_connect(fd, (struct net_sockaddr *)&sa, sizeof(sa));
	zassert_ok(ret, "Failed to connect (%d)", errno);

	return fd;
}

/* Send a complete request to the fallback service and check the start of the response. */
static void fallback_expect_response(const char *expected)
{
	static const char http1_request[] =
		"POST /no_such_resource HTTP/1.1\r\n"
		"Host: 127.0.0.1:8081\r\n"
		"Content-Type: text/plain\r\n"
		"Content-Length: 4\r\n\r\n"
		"test";
	size_t expected_len = strlen(expected);
	size_t offset = 0;
	int fd;
	int ret;

	fd = fallback_connect();

	ret = zsock_send(fd, http1_request, sizeof(http1_request) - 1, 0);
	zassert_equal(ret, sizeof(http1_request) - 1, "send() failed (%d)", errno);

	memset(buf, 0, sizeof(buf));

	while (offset < expected_len) {
		ret = zsock_recv(fd, buf + offset, sizeof(buf) - offset, 0);
		if (ret <= 0) {
			break;
		}

		offset += ret;
	}

	(void)zsock_close(fd);

	zassert_true(offset >= expected_len, "Response too short (%zu)", offset);
	zassert_mem_equal(buf, expected, expected_len, "Unexpected response: %s", buf);
}

ZTEST(server_function_tests, test_http1_fallback_resource_abort)
{
	/* Only part of the announced body is sent, so the transaction stays open. */
	static const char partial_request[] =
		"POST /no_such_resource HTTP/1.1\r\n"
		"Host: 127.0.0.1:8081\r\n"
		"Content-Type: text/plain\r\n"
		"Content-Length: 100\r\n\r\n"
		"test";
	int fd;
	int ret;

	k_sem_reset(&fallback_request_sem);
	k_sem_reset(&fallback_aborted_sem);

	fd = fallback_connect();

	ret = zsock_send(fd, partial_request, sizeof(partial_request) - 1, 0);
	zassert_equal(ret, sizeof(partial_request) - 1, "send() failed (%d)", errno);

	ret = k_sem_take(&fallback_request_sem, K_SECONDS(TIMEOUT_S));
	zassert_ok(ret, "Request did not reach the fallback resource");

	/* The first client holds the resource, another one is refused. */
	fallback_expect_response("HTTP/1.1 409 Conflict\r\n");

	/* Drop the connection in the middle of the transaction. */
	ret = zsock_close(fd);
	zassert_ok(ret, "close() failed (%d)", errno);

	ret = k_sem_take(&fallback_aborted_sem, K_SECONDS(TIMEOUT_S));
	zassert_ok(ret, "Fallback resource not notified about the aborted transaction");

	/* The resource must be free again. */
	fallback_expect_response("HTTP/1.1 200 \r\n");
}

static void http_server_tests_before(void *fixture)
{
	struct net_sockaddr_in sa;
	struct timeval optval = {
		.tv_sec = TIMEOUT_S,
		.tv_usec = 0,
	};
	int ret;

	ARG_UNUSED(fixture);

	memset(dynamic_payload, 0, sizeof(dynamic_payload));
	memset(dynamic_response_headers_buffer, 0, sizeof(dynamic_response_headers_buffer));
	memset(&request_headers_clone, 0, sizeof(request_headers_clone));
	memset(&request_headers_clone2, 0, sizeof(request_headers_clone2));
	dynamic_payload_len = 0;
	dynamic_error = false;
	dynamic_error_ret = -ENOMEM;
	dynamic_complete = false;
	dynamic_final_count = 0;
	dynamic_response_headers_complete = false;
	dynamic_detail.holder = NULL;

	ret = http_server_start();
	if (ret < 0) {
		printk("Failed to start the server\n");
		return;
	}

	ret = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	if (ret < 0) {
		printk("Failed to create client socket (%d)\n", errno);
		return;
	}
	client_fd = ret;

	ret = zsock_setsockopt(client_fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &optval,
			       sizeof(optval));
	if (ret < 0) {
		printk("Failed to set timeout (%d)\n", errno);
		return;
	}

	sa.sin_family = NET_AF_INET;
	sa.sin_port = net_htons(SERVER_PORT);

	ret = zsock_inet_pton(NET_AF_INET, SERVER_IPV4_ADDR, &sa.sin_addr.s_addr);
	if (ret != 1) {
		printk("inet_pton() failed to convert %s\n", SERVER_IPV4_ADDR);
		return;
	}

	ret = zsock_connect(client_fd, (struct net_sockaddr *)&sa, sizeof(sa));
	if (ret < 0) {
		printk("Failed to connect (%d)\n", errno);
	}
}

static void http_server_tests_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (client_fd >= 0) {
		(void)zsock_close(client_fd);
		client_fd = -1;
	}

	(void)http_server_stop();

	k_yield();
}

ZTEST_SUITE(server_function_tests, NULL, NULL, http_server_tests_before,
	    http_server_tests_after, NULL);
ZTEST_SUITE(server_function_tests_no_init, NULL, NULL, NULL,
	    http_server_tests_after, NULL);
