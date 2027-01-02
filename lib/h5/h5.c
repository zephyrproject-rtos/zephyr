/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/internal/h5.h>
#include <zephyr/sys/crc.h>

#define H5_DELIMITER 0xc0U
#define H5_ESCAPE 0xdbU
#define H5_ESCAPED_DELIMITER 0xdcU
#define H5_ESCAPED_ESCAPE 0xddU

enum h5_link_signal h5_identify_link(const uint8_t *payload, size_t length)
{
	if (payload == NULL || length < 2U || length > 3U) {
		return H5_LINK_NONE;
	}
	if (length == 2U && payload[0] == 0x01U && payload[1] == 0x7eU) {
		return H5_LINK_SYNC_REQUEST;
	}
	if (length == 2U && payload[0] == 0x02U && payload[1] == 0x7dU) {
		return H5_LINK_SYNC_RESPONSE;
	}
	if (payload[0] == 0x03U && payload[1] == 0xfcU) {
		return H5_LINK_CONFIG_REQUEST;
	}
	if (payload[0] == 0x04U && payload[1] == 0x7bU) {
		return H5_LINK_CONFIG_RESPONSE;
	}
	return H5_LINK_NONE;
}

bool h5_retry_available(uint16_t attempts, uint16_t limit, uint64_t now, uint64_t deadline)
{
	return attempts < limit && (attempts == 0U || now < deadline);
}

int h5_acked_count(uint8_t next_sequence, uint8_t outstanding, uint8_t acknowledgment)
{
	if (next_sequence > 7U || outstanding > 7U || acknowledgment > 7U) {
		return -EINVAL;
	}
	uint8_t oldest = (next_sequence - outstanding) & 7U;
	uint8_t count = (acknowledgment - oldest) & 7U;

	return count <= outstanding ? (int)count : -EINVAL;
}

bool h5_window_ready(uint8_t outstanding, uint8_t capacity)
{
	return capacity > 0U && capacity <= 7U && outstanding < capacity;
}

bool h5_sequence_is_duplicate(uint8_t expected, uint8_t sequence)
{
	return sequence == ((expected - 1U) & 7U);
}

static uint16_t reverse_bits(uint16_t value)
{
	uint16_t result = 0U;

	for (uint8_t i = 0U; i < 16U; i++) {
		result = (uint16_t)((result << 1U) | (value & 1U));
		value >>= 1U;
	}
	return result;
}

static int write_escaped(h5_write_byte_t write_byte, void *context, uint8_t byte)
{
	if (byte != H5_DELIMITER && byte != H5_ESCAPE) {
		return write_byte(context, byte);
	}
	int err = write_byte(context, H5_ESCAPE);

	if (err != 0) {
		return err;
	}
	return write_byte(context, byte == H5_DELIMITER ? H5_ESCAPED_DELIMITER
							  : H5_ESCAPED_ESCAPE);
}

int h5_write_packet(const struct h5_packet *packet, h5_write_byte_t write_byte, void *context)
{
	if (packet == NULL || write_byte == NULL ||
	    (packet->payload == NULL && packet->length != 0U) ||
	    packet->length > H5_MAX_PAYLOAD_SIZE || packet->type > 0x0fU ||
	    packet->sequence > 7U || packet->acknowledgment > 7U) {
		return -EINVAL;
	}
	uint8_t header[H5_HEADER_SIZE] = {
		(uint8_t)((packet->reliable ? 0x80U : 0U) |
			  (packet->crc ? 0x40U : 0U) |
			  (packet->acknowledgment << 3U) | packet->sequence),
		(uint8_t)((packet->length << 4U) | packet->type),
		(uint8_t)(packet->length >> 4U),
		0U,
	};
	uint16_t crc = 0xffffU;
	int err;

	header[3] = (uint8_t)~(header[0] + header[1] + header[2]);
	err = write_byte(context, H5_DELIMITER);
	if (err != 0) {
		return err;
	}
	for (size_t i = 0U; i < sizeof(header); i++) {
		err = write_escaped(write_byte, context, header[i]);
		if (err != 0) {
			return err;
		}
	}
	for (size_t i = 0U; i < packet->length; i++) {
		err = write_escaped(write_byte, context, packet->payload[i]);
		if (err != 0) {
			return err;
		}
	}
	if (packet->crc) {
		crc = crc16_ccitt(crc, header, sizeof(header));
		if (packet->length > 0U) {
			crc = crc16_ccitt(crc, packet->payload, packet->length);
		}
		crc = reverse_bits(crc);
		err = write_escaped(write_byte, context, (uint8_t)(crc >> 8U));
		if (err != 0) {
			return err;
		}
		err = write_escaped(write_byte, context, (uint8_t)crc);
		if (err != 0) {
			return err;
		}
	}
	return write_byte(context, H5_DELIMITER);
}

void h5_decoder_init(struct h5_decoder *decoder, uint8_t *buffer, size_t capacity)
{
	*decoder = (struct h5_decoder){
		.buffer = buffer,
		.capacity = capacity,
	};
}

static int finish_frame(struct h5_decoder *decoder, h5_receive_packet_t receive, void *context)
{
	uint8_t *frame = decoder->buffer;
	struct h5_packet packet;
	size_t expected;
	uint16_t crc;

	if (decoder->discarded || decoder->escaped || decoder->length < H5_HEADER_SIZE) {
		return -EBADMSG;
	}
	if ((uint8_t)(frame[0] + frame[1] + frame[2] + frame[3]) != 0xffU) {
		return -EBADMSG;
	}
	packet.length = (size_t)(frame[1] >> 4U) | ((size_t)frame[2] << 4U);
	packet.crc = (frame[0] & 0x40U) != 0U;
	expected = H5_HEADER_SIZE + packet.length + (packet.crc ? H5_CRC_SIZE : 0U);
	if (decoder->length != expected) {
		return -EBADMSG;
	}
	if (packet.crc) {
		crc = crc16_ccitt(0xffffU, frame, H5_HEADER_SIZE + packet.length);
		crc = reverse_bits(crc);
		if (frame[expected - 2U] != (uint8_t)(crc >> 8U) ||
		    frame[expected - 1U] != (uint8_t)crc) {
			return -EBADMSG;
		}
	}
	packet.payload = &frame[H5_HEADER_SIZE];
	packet.type = frame[1] & 0x0fU;
	packet.sequence = frame[0] & 0x07U;
	packet.acknowledgment = (frame[0] >> 3U) & 0x07U;
	packet.reliable = (frame[0] & 0x80U) != 0U;
	return receive(context, &packet);
}

int h5_decoder_feed(struct h5_decoder *decoder, const uint8_t *data, size_t length,
		    h5_receive_packet_t receive, void *context)
{
	int result = 0;

	if (decoder == NULL || decoder->buffer == NULL || receive == NULL ||
	    (data == NULL && length > 0U)) {
		return -EINVAL;
	}
	for (size_t i = 0U; i < length; i++) {
		uint8_t byte = data[i];

		if (byte == H5_DELIMITER) {
			int err = 0;

			if (decoder->started && decoder->length > 0U) {
				err = finish_frame(decoder, receive, context);
			}
			decoder->started = true;
			decoder->escaped = false;
			decoder->discarded = false;
			decoder->length = 0U;
			if (err != 0 && result == 0) {
				result = err;
			}
			continue;
		}
		if (!decoder->started || decoder->discarded) {
			continue;
		}
		if (decoder->escaped) {
			decoder->escaped = false;
			if (byte == H5_ESCAPED_DELIMITER) {
				byte = H5_DELIMITER;
			} else if (byte == H5_ESCAPED_ESCAPE) {
				byte = H5_ESCAPE;
			} else {
				decoder->discarded = true;
				continue;
			}
		} else if (byte == H5_ESCAPE) {
			decoder->escaped = true;
			continue;
		}
		if (decoder->length < decoder->capacity) {
			decoder->buffer[decoder->length++] = byte;
		} else {
			decoder->discarded = true;
		}
	}
	return result;
}
