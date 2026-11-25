/*
 * Copyright 2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_WIFI_MORSEMICRO_FNO_MORSE_NET_CONTEXT_H_
#define ZEPHYR_DRIVERS_WIFI_MORSEMICRO_FNO_MORSE_NET_CONTEXT_H_

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_context.h>

#include "morsemicro.h"

struct morse_socket *morse_socket_create(struct net_context *context,
					 const struct morse_socket_ops *ops);

void morse_socket_free(struct morse_socket *socket);

void morse_socket_drop_tx(struct morse_connection *connection);

void morse_socket_release(struct morse_socket *socket);

void morse_connection_init(struct morse_connection *connection,
			   const struct morse_sockaddr_in *addr, uint8_t id);

void morse_socket_enable_rx_events(struct morse_socket *socket);

void morse_stream_sockets_add(struct morse_socket *socket);

/* Stops routing the stream's rx_ready events to the socket */
void morse_net_context_unregister(struct morse_socket *socket);

void morse_net_context_rx_ready(uint8_t stream_id);

void morse_net_context_abort_all(void);

void morse_socket_offload_recv_work(struct k_work *work);

void morse_socket_recv_retry_work(struct k_work *work);

void morse_socket_offload_accept_work(struct k_work *work);

void morse_socket_send_work(struct k_work *work);

#endif /* ZEPHYR_DRIVERS_WIFI_MORSEMICRO_FNO_MORSE_NET_CONTEXT_H_ */
