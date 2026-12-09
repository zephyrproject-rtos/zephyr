/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/internal/h5.h>
#include <zephyr/ztest.h>

struct wire {
	uint8_t data[64];
	size_t length;
};

static int write_byte(void *context, uint8_t byte)
{
	struct wire *wire = context;

	if (wire->length >= sizeof(wire->data)) {
		return -ENOSPC;
	}
	wire->data[wire->length++] = byte;
	return 0;
}

static int receive_packet(void *context, const struct h5_packet *packet)
{
	struct h5_packet *received = context;

	*received = *packet;
	return 0;
}

ZTEST(h5_codec, test_slip_crc_and_resync)
{
	uint8_t payload[] = {0xc0U, 0xdbU, 0x42U};
	uint8_t decoded[16];
	uint8_t stream[64];
	struct wire wire = {0};
	struct h5_decoder decoder;
	struct h5_packet received = {0};
	struct h5_packet packet = {
		.payload = payload,
		.length = sizeof(payload),
		.type = H5_APP_PACKET_TYPE,
		.sequence = 7U,
		.acknowledgment = 1U,
		.reliable = true,
		.crc = true,
	};

	zassert_ok(h5_write_packet(&packet, write_byte, &wire));
	memcpy(stream, wire.data, wire.length);
	stream[wire.length - 2U] ^= 0x01U;
	memcpy(&stream[wire.length], wire.data, wire.length);
	h5_decoder_init(&decoder, decoded, sizeof(decoded));
	zassert_equal(h5_decoder_feed(&decoder, stream, 2U * wire.length,
				     receive_packet, &received), -EBADMSG);
	zassert_equal(received.sequence, 7U);
	zassert_equal(received.acknowledgment, 1U);
	zassert_mem_equal(received.payload, payload, sizeof(payload));
}

ZTEST(h5_codec, test_window_link_and_retry)
{
	uint8_t sync[] = {0x01U, 0x7eU};

	zassert_equal(h5_acked_count(1U, 2U, 0U), 1);
	zassert_equal(h5_acked_count(1U, 2U, 2U), -EINVAL);
	zassert_true(h5_window_ready(3U, 4U));
	zassert_false(h5_window_ready(4U, 4U));
	zassert_true(h5_sequence_is_duplicate(0U, 7U));
	zassert_equal(h5_identify_link(sync, sizeof(sync)), H5_LINK_SYNC_REQUEST);
	zassert_true(h5_retry_available(1U, 3U, 5U, 10U));
	zassert_false(h5_retry_available(3U, 3U, 5U, 10U));
}

ZTEST(h5_codec, test_header_and_no_crc)
{
	uint8_t decoded[16];
	uint8_t bad[8];
	struct wire wire = {0};
	struct h5_decoder decoder;
	struct h5_packet received = {0};
	struct h5_packet packet = {
		.type = 0U,
		.acknowledgment = 5U,
	};

	zassert_ok(h5_write_packet(&packet, write_byte, &wire));
	zassert_equal(wire.length, 6U);
	memcpy(bad, wire.data, wire.length);
	bad[2] ^= 0x01U;
	h5_decoder_init(&decoder, decoded, sizeof(decoded));
	zassert_equal(h5_decoder_feed(&decoder, bad, wire.length,
				     receive_packet, &received), -EBADMSG);
	zassert_ok(h5_decoder_feed(&decoder, wire.data, wire.length,
				    receive_packet, &received));
	zassert_false(received.crc);
	zassert_equal(received.acknowledgment, 5U);
	zassert_equal(received.length, 0U);
}

ZTEST_SUITE(h5_codec, NULL, NULL, NULL, NULL, NULL);
