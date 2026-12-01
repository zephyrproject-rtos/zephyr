/*
 * Copyright (c) 2023 Fabian Blatz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Backend API for emulated UART
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SERIAL_UART_EMUL_H_
#define ZEPHYR_INCLUDE_DRIVERS_SERIAL_UART_EMUL_H_

#include <zephyr/device.h>
#include <zephyr/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Define the application callback function signature for
 * uart_emul_callback_tx_data_ready_set() function.
 *
 * @param dev UART device instance
 * @param size Number of available bytes in TX buffer
 * @param user_data Arbitrary user data
 */
typedef void (*uart_emul_callback_tx_data_ready_t)(const struct device *dev, size_t size,
						   void *user_data);

/**
 * @brief Define the application callback function signature for
 * uart_emul_callback_line_ctrl_set() function.
 *
 * @param dev UART device instance
 * @param ctrl The line that changed, one of @ref uart_line_ctrl
 * @param val The new value of the line
 * @param user_data Arbitrary user data
 */
typedef void (*uart_emul_callback_line_ctrl_t)(const struct device *dev, uint32_t ctrl,
					       uint32_t val, void *user_data);

/**
 * @brief Set the TX data ready callback
 *
 * This sets up the callback that is called every time data
 * was appended to the TX buffer.
 *
 * @param dev The emulated UART device instance
 * @param cb Pointer to the callback function
 * @param user_data Data to pass to callback function
 */
void uart_emul_callback_tx_data_ready_set(const struct device *dev,
					  uart_emul_callback_tx_data_ready_t cb, void *user_data);

/**
 * @brief Write (copy) data to RX buffer
 *
 * @param dev The emulated UART device instance
 * @param data The data to append
 * @param size Number of bytes to append
 *
 * @return Number of bytes appended
 */
uint32_t uart_emul_put_rx_data(const struct device *dev, const uint8_t *data, size_t size);

/**
 * @brief Read data from TX buffer
 *
 * @param dev The emulated UART device instance
 * @param data The address of the output buffer
 * @param size Number of bytes to read
 *
 * @return Number of bytes written to the output buffer
 */
uint32_t uart_emul_get_tx_data(const struct device *dev, uint8_t *data, size_t size);

/**
 * @brief Clear RX buffer content
 *
 * @param dev The emulated UART device instance
 *
 * @return Number of cleared bytes
 */
uint32_t uart_emul_flush_rx_data(const struct device *dev);

/**
 * @brief Clear TX buffer content
 *
 * @param dev The emulated UART device instance
 *
 * @return Number of cleared bytes
 */
uint32_t uart_emul_flush_tx_data(const struct device *dev);

/**
 * @brief Sets one or more driver errors
 *
 * @param dev The emulated UART device instance
 * @param errors The @ref uart_rx_stop_reason errors to set
 */
void uart_emul_set_errors(const struct device *dev, int errors);

/**
 * @brief Set the line control callback
 *
 * The driver calls the callback when a uart_line_ctrl_set() call changes the value of a line.
 * A call that sets the value the line already has does not call it.
 *
 * The driver delivers the changes in the order that the lines changed. When the callback is
 * running, a uart_line_ctrl_set() call from another context or from the callback queues its
 * change and returns, and the running context delivers it after the callback returns. The
 * queue holds 8 changes. uart_line_ctrl_set() returns -ENOBUFS and leaves the line unchanged
 * when the queue is full.
 *
 * @param dev The emulated UART device instance
 * @param cb Pointer to the callback function, or NULL to remove it
 * @param user_data Data to pass to callback function
 */
void uart_emul_callback_line_ctrl_set(const struct device *dev, uart_emul_callback_line_ctrl_t cb,
				      void *user_data);

/**
 * @brief Read the value of a line
 *
 * The value is the last one that uart_line_ctrl_set() or uart_emul_set_line_ctrl() set.
 *
 * @param dev The emulated UART device instance
 * @param ctrl The line to read: @ref UART_LINE_CTRL_BAUD_RATE, @ref UART_LINE_CTRL_RTS,
 *             @ref UART_LINE_CTRL_DTR, @ref UART_LINE_CTRL_DCD or @ref UART_LINE_CTRL_DSR
 * @param val Pointer to the value
 *
 * @retval 0 on success
 * @retval -ENOTSUP if the driver does not emulate the line
 */
int uart_emul_get_line_ctrl(const struct device *dev, uint32_t ctrl, uint32_t *val);

/**
 * @brief Set the value of a line from the emulated peer
 *
 * uart_line_ctrl_get() then returns the value. The line control callback is not called.
 *
 * @param dev The emulated UART device instance
 * @param ctrl The line to set: @ref UART_LINE_CTRL_BAUD_RATE, @ref UART_LINE_CTRL_RTS,
 *             @ref UART_LINE_CTRL_DTR, @ref UART_LINE_CTRL_DCD or @ref UART_LINE_CTRL_DSR
 * @param val The value of the line
 *
 * @retval 0 on success
 * @retval -ENOTSUP if the driver does not emulate the line
 */
int uart_emul_set_line_ctrl(const struct device *dev, uint32_t ctrl, uint32_t val);

/**
 * @brief Configures if rx buffer should be released on timeout, even when only partially filled.
 *
 * @param dev The emulated UART device instance
 * @param release_on_timeout When true, buffer will be released on timeout
 */
void uart_emul_set_release_buffer_on_timeout(const struct device *dev, bool release_on_timeout);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_SERIAL_UART_EMUL_H_ */
