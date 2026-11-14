/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_DRIVERS_UART_UART_EMUL_BRIDGE_SRC_FAULTY_UART_H_
#define TESTS_DRIVERS_UART_UART_EMUL_BRIDGE_SRC_FAULTY_UART_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>

/* The next @p count calls of uart_fifo_fill() fail. */
void faulty_uart_fail(const struct device *dev, uint32_t count);

/* Number of uart_fifo_fill() calls since the last faulty_uart_fail(). */
uint32_t faulty_uart_fills(const struct device *dev);

/* Take what the UART sent; returns the number of bytes. */
size_t faulty_uart_read(const struct device *dev, uint8_t *buf, size_t len);

#endif /* TESTS_DRIVERS_UART_UART_EMUL_BRIDGE_SRC_FAULTY_UART_H_ */
