/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/mc/comm.h>
#include <zephyr/internal/h5.h>
#include <zephyr/sys/byteorder.h>

#define MC_LENGTH_SIZE 4U
#define MC_DEFAULT_RETRIES 3U
#define MC_RETRY_INTERVAL_US 10000U
#define MC_LINK_INTERVAL_US 100000U
#define MC_POLL_INTERVAL_US 1000U
#define MC_H5_ACK_TYPE 0U
#define MC_H5_LINK_TYPE 15U

static const uint8_t sync_request[] = {0x01U, 0x7eU};
static const uint8_t sync_response[] = {0x02U, 0x7dU};
static const uint8_t config_request[] = {0x03U, 0xfcU, 0x11U};
static const uint8_t config_response[] = {0x04U, 0x7bU, 0x11U};

struct mc_comm {
	struct mc_comm_cfg config;
	struct h5_decoder decoder;
	uint8_t *tx_payload;
	uint8_t *tx_wire;
	uint8_t *message;
	size_t tx_wire_capacity;
	size_t tx_wire_length;
	size_t tx_length;
	size_t message_length;
	uint64_t next_link_us;
	uint8_t tx_sequence;
	uint8_t rx_sequence;
	bool link_active;
	bool link_configured;
	bool waiting_ack;
	bool acknowledged;
	bool message_pending;
};

static size_t align_up(size_t value)
{
	return (value + (sizeof(uint64_t) - 1U)) & ~(sizeof(uint64_t) - 1U);
}

static uint64_t now_us(void)
{
	return k_cyc_to_us_floor64(k_cycle_get_64());
}

static bool valid_config(const struct mc_comm_cfg *config)
{
	return config != NULL && config->io.receive != NULL && config->io.transmit != NULL &&
	       config->send.size >= MC_LENGTH_SIZE && config->send.size <= H5_MAX_PAYLOAD_SIZE &&
	       config->recv.size >= MC_LENGTH_SIZE && config->recv.size <= H5_MAX_PAYLOAD_SIZE &&
	       config->send.capacity <= 1U && config->recv.capacity <= 1U &&
	       config->receive_capacity > 0U &&
	       config->receive_capacity <= config->recv.size - MC_LENGTH_SIZE;
}

size_t mc_comm_req_size(const struct mc_comm_cfg *config)
{
	if (!valid_config(config)) {
		return 0U;
	}
	return align_up(sizeof(struct mc_comm)) + align_up(config->send.size) +
	       align_up((config->send.size + H5_HEADER_SIZE + H5_CRC_SIZE) * 2U + 2U) +
	       align_up(config->recv.size + H5_HEADER_SIZE + H5_CRC_SIZE) +
	       align_up(config->receive_capacity);
}

int mc_comm_init(struct mc_comm **instance, void *storage, size_t storage_size,
		 const struct mc_comm_cfg *config)
{
	if (instance == NULL || storage == NULL || !valid_config(config)) {
		return -EINVAL;
	}
	if (((uintptr_t)storage % sizeof(uint64_t)) != 0U ||
	    storage_size < mc_comm_req_size(config)) {
		return -ENOMEM;
	}
	struct mc_comm *comm = storage;
	uint8_t *cursor = (uint8_t *)storage + align_up(sizeof(*comm));

	memset(comm, 0, sizeof(*comm));
	comm->config = *config;
	comm->tx_payload = cursor;
	cursor += align_up(config->send.size);
	comm->tx_wire = cursor;
	comm->tx_wire_capacity = (config->send.size + H5_HEADER_SIZE + H5_CRC_SIZE) * 2U + 2U;
	cursor += align_up(comm->tx_wire_capacity);
	h5_decoder_init(&comm->decoder, cursor,
			config->recv.size + H5_HEADER_SIZE + H5_CRC_SIZE);
	cursor += align_up(comm->decoder.capacity);
	comm->message = cursor;
	*instance = comm;
	return 0;
}

static int append_byte(void *context, uint8_t byte)
{
	struct mc_comm *comm = context;

	if (comm->tx_wire_length >= comm->tx_wire_capacity) {
		return -ENOSPC;
	}
	comm->tx_wire[comm->tx_wire_length++] = byte;
	return 0;
}

static int send_packet(struct mc_comm *comm, const struct h5_packet *packet)
{
	comm->tx_wire_length = 0U;
	int err = h5_write_packet(packet, append_byte, comm);

	if (err != 0) {
		return err;
	}
	int sent = comm->config.io.transmit(comm->config.io.context, comm->tx_wire,
					    comm->tx_wire_length);

	if (sent < 0) {
		return sent;
	}
	return (size_t)sent == comm->tx_wire_length ? 0 : -EIO;
}

static int send_control(struct mc_comm *comm, uint8_t type, const uint8_t *data, size_t length)
{
	struct h5_packet packet = {
		.payload = data,
		.length = length,
		.type = type,
		.acknowledgment = comm->rx_sequence,
		.crc = type != MC_H5_ACK_TYPE,
	};

	return send_packet(comm, &packet);
}

static int process_link(struct mc_comm *comm, const struct h5_packet *packet)
{
	enum h5_link_signal signal = h5_identify_link(packet->payload, packet->length);

	if (!packet->crc || packet->reliable) {
		return -EBADMSG;
	}
	if (signal == H5_LINK_SYNC_REQUEST) {
		if (comm->link_active) {
			comm->link_active = false;
			comm->link_configured = false;
			comm->tx_sequence = 0U;
			comm->rx_sequence = 0U;
			comm->acknowledged = false;
		}
		return send_control(comm, MC_H5_LINK_TYPE, sync_response, sizeof(sync_response));
	}
	if (signal == H5_LINK_SYNC_RESPONSE) {
		return send_control(comm, MC_H5_LINK_TYPE, config_request, sizeof(config_request));
	}
	if (signal == H5_LINK_CONFIG_REQUEST &&
	    packet->length == sizeof(config_request) &&
	    memcmp(packet->payload, config_request, sizeof(config_request)) == 0) {
		comm->link_configured = true;
		return send_control(comm, MC_H5_LINK_TYPE, config_response,
				    sizeof(config_response));
	}
	if (signal == H5_LINK_CONFIG_RESPONSE &&
	    packet->length == sizeof(config_response) &&
	    memcmp(packet->payload, config_response, sizeof(config_response)) == 0) {
		comm->link_active = true;
		return 0;
	}
	return -EBADMSG;
}

static int receive_packet(void *context, const struct h5_packet *packet)
{
	struct mc_comm *comm = context;

	if (packet->type == MC_H5_LINK_TYPE) {
		return process_link(comm, packet);
	}
	if (!comm->link_active) {
		if (comm->link_configured && packet->type == H5_APP_PACKET_TYPE) {
			comm->link_active = true;
		} else {
			return 0;
		}
	}
	if (comm->waiting_ack &&
	    h5_acked_count((comm->tx_sequence + 1U) & 7U, 1U,
			   packet->acknowledgment) == 1) {
		comm->acknowledged = true;
	}
	if (packet->type == MC_H5_ACK_TYPE) {
		return packet->length == 0U ? 0 : -EBADMSG;
	}
	if (packet->type != H5_APP_PACKET_TYPE || !packet->reliable || !packet->crc ||
	    packet->length < MC_LENGTH_SIZE) {
		return -EBADMSG;
	}
	if (h5_sequence_is_duplicate(comm->rx_sequence, packet->sequence)) {
		return send_control(comm, MC_H5_ACK_TYPE, NULL, 0U);
	}
	if (packet->sequence != comm->rx_sequence || comm->message_pending) {
		return 0;
	}
	if (sys_get_be32(packet->payload) != packet->length - MC_LENGTH_SIZE ||
	    packet->length - MC_LENGTH_SIZE > comm->config.receive_capacity) {
		return -EBADMSG;
	}
	comm->message_length = packet->length - MC_LENGTH_SIZE;
	memcpy(comm->message, &packet->payload[MC_LENGTH_SIZE], comm->message_length);
	comm->message_pending = true;
	comm->rx_sequence = (comm->rx_sequence + 1U) & 7U;
	return send_control(comm, MC_H5_ACK_TYPE, NULL, 0U);
}

int mc_comm_update(struct mc_comm *instance)
{
	uint8_t bytes[64];

	if (instance == NULL) {
		return -EINVAL;
	}
	if (!instance->link_active && now_us() >= instance->next_link_us) {
		instance->next_link_us = now_us() + MC_LINK_INTERVAL_US;
		int err = send_control(instance, MC_H5_LINK_TYPE, sync_request,
				       sizeof(sync_request));

		if (err != 0 && err != -EAGAIN) {
			return err;
		}
	}
	int received = instance->config.io.receive(instance->config.io.context, bytes,
						 sizeof(bytes));

	if (received == -EAGAIN || received == 0) {
		return 0;
	}
	if (received < 0) {
		return received;
	}
	if ((size_t)received > sizeof(bytes)) {
		return -EMSGSIZE;
	}
	return h5_decoder_feed(&instance->decoder, bytes, (size_t)received,
			       receive_packet, instance);
}

int mc_comm_send(struct mc_comm *instance, const void *data, size_t length, uint32_t timeout_us)
{
	if (instance == NULL || (data == NULL && length > 0U)) {
		return -EINVAL;
	}
	if (length > instance->config.send.size - MC_LENGTH_SIZE) {
		return -EMSGSIZE;
	}
	if (instance->waiting_ack) {
		if (instance->tx_length != length ||
		    (length > 0U &&
		     memcmp(&instance->tx_payload[MC_LENGTH_SIZE], data, length) != 0)) {
			return -EBUSY;
		}
	} else {
		sys_put_be32((uint32_t)length, instance->tx_payload);
		if (length > 0U) {
			memcpy(&instance->tx_payload[MC_LENGTH_SIZE], data, length);
		}
		instance->tx_length = length;
		instance->waiting_ack = true;
		instance->acknowledged = false;
	}
	uint64_t deadline = now_us() + timeout_us;
	uint64_t next_transmit = 0U;
	uint16_t attempts = 0U;
	uint16_t attempt_limit =
		(instance->config.retry_limit == 0U ? MC_DEFAULT_RETRIES
						    : instance->config.retry_limit) + 1U;

	for (;;) {
		if (instance->acknowledged) {
			instance->waiting_ack = false;
			instance->tx_sequence = (instance->tx_sequence + 1U) & 7U;
			return 0;
		}
		uint64_t now = now_us();

		if (instance->link_active && (next_transmit == 0U || now >= next_transmit)) {
			if (!h5_retry_available(attempts, attempt_limit, now, deadline)) {
				return -ETIMEDOUT;
			}
			struct h5_packet packet = {
				.payload = instance->tx_payload,
				.length = MC_LENGTH_SIZE + length,
				.type = H5_APP_PACKET_TYPE,
				.sequence = instance->tx_sequence,
				.acknowledgment = instance->rx_sequence,
				.reliable = true,
				.crc = true,
			};
			int err = send_packet(instance, &packet);

			if (err != 0 && err != -EAGAIN) {
				return err;
			}
			if (err == 0) {
				attempts++;
			}
			next_transmit = now_us() + MC_RETRY_INTERVAL_US;
		}
		int err = mc_comm_update(instance);

		if (err != 0 && err != -EBADMSG && err != -EAGAIN) {
			return err;
		}
		if (now_us() >= deadline && !instance->acknowledged) {
			return -ETIMEDOUT;
		}
		k_usleep(MC_POLL_INTERVAL_US);
	}
}

int mc_comm_recv(struct mc_comm *instance, void *data, size_t capacity, size_t *length,
		 uint32_t timeout_us)
{
	if (instance == NULL || data == NULL || length == NULL) {
		return -EINVAL;
	}
	uint64_t deadline = now_us() + timeout_us;

	while (!instance->message_pending) {
		int err = mc_comm_update(instance);

		if (err != 0 && err != -EBADMSG && err != -EAGAIN) {
			return err;
		}
		if (!instance->message_pending && now_us() >= deadline) {
			return -ETIMEDOUT;
		}
		k_usleep(MC_POLL_INTERVAL_US);
	}
	if (capacity < instance->message_length) {
		return -ENOSPC;
	}
	memcpy(data, instance->message, instance->message_length);
	*length = instance->message_length;
	instance->message_pending = false;
	instance->message_length = 0U;
	return 0;
}
