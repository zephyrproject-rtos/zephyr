/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host side of the SX127x emulator air medium for native_sim. Built in the runner context,
 * with the host C library.
 */

#ifndef ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_AIR_NATIVE_BOTTOM_H_
#define ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_AIR_NATIVE_BOTTOM_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Note: these functions are internal to the SX127x emulator air medium */

/**
 * @brief Open the UDP socket of a node.
 *
 * Binds 127.0.0.1:(base_port + id), non-blocking. Exits the process on failure. The socket
 * is closed when the process exits.
 *
 * @param id Node identifier, below @p nodes.
 * @param nodes Number of nodes sharing the medium.
 * @param base_port UDP port of node 0, base_port + nodes - 1 at most 65535.
 */
void sx127x_air_bottom_open(uint32_t id, uint32_t nodes, uint32_t base_port);

/**
 * @brief Send a datagram to every other node.
 *
 * @param buf Datagram.
 * @param len Datagram length.
 */
void sx127x_air_bottom_send(const void *buf, size_t len);

/**
 * @brief Receive a pending datagram, without blocking.
 *
 * @param buf Buffer for the datagram.
 * @param size Size of @p buf.
 *
 * @return Datagram length, 0 if none is pending or on error.
 */
size_t sx127x_air_bottom_recv(void *buf, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_AIR_NATIVE_BOTTOM_H_ */
