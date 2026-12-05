/*
 * Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_DRIVERS_UART_UART_BRIDGE_SRC_MOCK_UART_H_
#define ZEPHYR_TESTS_DRIVERS_UART_UART_BRIDGE_SRC_MOCK_UART_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>

void mock_uart_reset(const struct device *dev);
void mock_uart_pause_next_tx(const struct device *dev);
int mock_uart_wait_tx_entered(const struct device *dev, k_timeout_t timeout);
void mock_uart_release_tx(const struct device *dev);
void mock_uart_feed_rx(const struct device *dev, const uint8_t *buf, size_t len);
size_t mock_uart_get_tx_data(const struct device *dev, uint8_t *buf, size_t max_len);

#endif /* ZEPHYR_TESTS_DRIVERS_UART_UART_BRIDGE_SRC_MOCK_UART_H_ */
