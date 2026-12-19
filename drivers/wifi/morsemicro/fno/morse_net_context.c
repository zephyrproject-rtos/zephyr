/*
 * Copyright 2025-2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>

#include "morse_net_context.h"

LOG_MODULE_DECLARE(wifi_morsemicro_fno, CONFIG_WIFI_LOG_LEVEL);

static struct morse_socket *stream_sockets[MORSEMICRO_MAX_STREAMS];
static struct k_spinlock stream_sockets_lock;

static sys_slist_t release_list;
static struct k_spinlock release_lock;

static void morse_socket_release_work(struct k_work *work);
static K_WORK_DEFINE(release_work, morse_socket_release_work);

void morse_stream_sockets_add(struct morse_socket *socket)
{
	uint8_t id = socket->connection->stream_id;
	k_spinlock_key_t key;

	if (id >= MORSEMICRO_MAX_STREAMS) {
		return;
	}

	key = k_spin_lock(&stream_sockets_lock);

	stream_sockets[id] = socket;
	k_spin_unlock(&stream_sockets_lock, key);
}

void morse_net_context_unregister(struct morse_socket *socket)
{
	uint8_t id = socket->connection->stream_id;
	k_spinlock_key_t key;

	if (id >= MORSEMICRO_MAX_STREAMS) {
		return;
	}

	key = k_spin_lock(&stream_sockets_lock);

	if (stream_sockets[id] == socket) {
		stream_sockets[id] = NULL;
	}

	k_spin_unlock(&stream_sockets_lock, key);
}

void morse_socket_drop_tx(struct morse_connection *connection)
{
	struct net_pkt *pkt;

	while ((pkt = k_fifo_get(&connection->tx_fifo, K_NO_WAIT)) != NULL) {
		net_pkt_unref(pkt);
	}

	atomic_clear(&connection->tx_queued);
}

void morse_socket_free(struct morse_socket *socket)
{
	if (socket != NULL) {
		if (socket->connection != NULL) {
			k_free(socket->connection);
		}

		k_free(socket);
	}
}

static struct morse_socket *morse_socket_release_next(void)
{
	k_spinlock_key_t key = k_spin_lock(&release_lock);
	sys_snode_t *node = sys_slist_get(&release_list);

	k_spin_unlock(&release_lock, key);
	return node == NULL ? NULL : CONTAINER_OF(node, struct morse_socket, release_node);
}

static void morse_socket_release_work(struct k_work *work)
{
	struct morse_socket *socket;

	ARG_UNUSED(work);

	while ((socket = morse_socket_release_next()) != NULL) {
		k_work_cancel(&socket->connection->recv_work);
		k_work_cancel_delayable(&socket->connection->recv_retry_work);
		k_work_cancel_delayable(&socket->connection->send_work);
		k_work_cancel_delayable(&socket->connection->accept_work);
		morse_socket_drop_tx(socket->connection);
		morse_socket_free(socket);
	}
}

void morse_socket_release(struct morse_socket *socket)
{
	struct morse_data *data = morse_get_data();
	k_spinlock_key_t key = k_spin_lock(&release_lock);

	sys_slist_append(&release_list, &socket->release_node);
	k_spin_unlock(&release_lock, key);
	k_work_submit_to_queue(&data->workq, &release_work);
}

struct morse_socket *morse_socket_create(struct net_context *context,
					 const struct morse_socket_ops *ops)
{
	struct morse_socket *socket;

	socket = k_malloc(sizeof(struct morse_socket));
	if (socket == NULL) {
		LOG_ERR("Unable to allocate socket");
		return NULL;
	}

	socket->connection = k_malloc(sizeof(struct morse_connection));
	if (socket->connection == NULL) {
		LOG_ERR("Unable to allocate connection object for socket");
		goto free_socket;
	}

	memset(socket->connection, 0, sizeof(struct morse_connection));

	k_work_init(&socket->connection->recv_work, morse_socket_offload_recv_work);
	k_work_init_delayable(&socket->connection->recv_retry_work, morse_socket_recv_retry_work);
	k_work_init_delayable(&socket->connection->accept_work, morse_socket_offload_accept_work);
	k_sem_init(&socket->connection->recv_done, 0, 1);
	k_sem_init(&socket->connection->accept_done, 0, 1);
	k_fifo_init(&socket->connection->tx_fifo);
	k_work_init_delayable(&socket->connection->send_work, morse_socket_send_work);

	socket->state = ATOMIC_INIT(0);
	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_OPEN);
	socket->context = context;
	context->offload_context = socket;
	socket->connection->socket = socket;
	socket->ops = ops;

	return socket;

free_socket:
	morse_socket_free(socket);
	return NULL;
}

void morse_connection_init(struct morse_connection *connection,
			   const struct morse_sockaddr_in *addr, uint8_t id)
{
	memcpy(&connection->addr, addr, sizeof(*addr));
	connection->stream_id = id;
	k_work_init(&connection->recv_work, morse_socket_offload_recv_work);
	k_work_init_delayable(&connection->accept_work, morse_socket_offload_accept_work);
}

void morse_socket_enable_rx_events(struct morse_socket *socket)
{
	socket->connection->rx_evt_enabled =
		morse_stream_enable_rx_events(socket->connection->stream_id);

	morse_stream_sockets_add(socket);
}

void morse_net_context_abort_all(void)
{
	k_spinlock_key_t key = k_spin_lock(&stream_sockets_lock);

	for (int i = 0; i < MORSEMICRO_MAX_STREAMS; i++) {
		struct morse_data *data = morse_get_data();
		struct morse_socket *socket = stream_sockets[i];

		stream_sockets[i] = NULL;
		if (socket == NULL) {
			continue;
		}

		/* A listener must still report the loss to a pending accept() */
		if (!atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_LISTENING)) {
			atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_CLOSING);
		}
		atomic_clear_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED);
		atomic_clear_bit(&socket->state, MORSEMICRO_SOCKET_IS_LISTENING);
		atomic_clear_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND);
		atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_AGENT_LOST);
		k_work_submit_to_queue(&data->workq, &socket->connection->recv_work);
	}

	k_spin_unlock(&stream_sockets_lock, key);
}

void morse_net_context_rx_ready(uint8_t stream_id)
{
	k_spinlock_key_t key;
	struct morse_socket *socket;

	if (stream_id >= MORSEMICRO_MAX_STREAMS) {
		return;
	}

	key = k_spin_lock(&stream_sockets_lock);
	socket = stream_sockets[stream_id];
	if (socket != NULL) {
		struct morse_data *data = morse_get_data();

		k_work_submit_to_queue(&data->workq, &socket->connection->recv_work);
	}

	k_spin_unlock(&stream_sockets_lock, key);
}
