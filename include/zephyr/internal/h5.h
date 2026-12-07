/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_INTERNAL_H5_H_
#define ZEPHYR_INCLUDE_INTERNAL_H5_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define H5_HEADER_SIZE 4U
#define H5_CRC_SIZE 2U
#define H5_MAX_PAYLOAD_SIZE 4095U
#define H5_APP_PACKET_TYPE 0x0eU

enum h5_link_signal {
	H5_LINK_NONE,
	H5_LINK_SYNC_REQUEST,
	H5_LINK_SYNC_RESPONSE,
	H5_LINK_CONFIG_REQUEST,
	H5_LINK_CONFIG_RESPONSE,
};

struct h5_packet {
	const uint8_t *payload;
	size_t length;
	uint8_t type;
	uint8_t sequence;
	uint8_t acknowledgment;
	bool reliable;
	bool crc;
};

struct h5_decoder {
	uint8_t *buffer;
	size_t capacity;
	size_t length;
	bool started;
	bool escaped;
	bool discarded;
};

typedef int (*h5_write_byte_t)(void *context, uint8_t byte);
typedef int (*h5_receive_packet_t)(void *context, const struct h5_packet *packet);

void h5_decoder_init(struct h5_decoder *decoder, uint8_t *buffer, size_t capacity);
int h5_decoder_feed(struct h5_decoder *decoder, const uint8_t *data, size_t length,
		    h5_receive_packet_t receive, void *context);
int h5_write_packet(const struct h5_packet *packet, h5_write_byte_t write_byte, void *context);
int h5_acked_count(uint8_t next_sequence, uint8_t outstanding, uint8_t acknowledgment);
bool h5_window_ready(uint8_t outstanding, uint8_t capacity);
bool h5_sequence_is_duplicate(uint8_t expected, uint8_t sequence);
enum h5_link_signal h5_identify_link(const uint8_t *payload, size_t length);
bool h5_retry_available(uint16_t attempts, uint16_t limit, uint64_t now, uint64_t deadline);

#endif
