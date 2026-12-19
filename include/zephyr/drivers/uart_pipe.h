/** @file
 *  @brief Pipe UART driver header file.
 *
 *  A pipe UART driver that allows applications to handle all aspects of
 *  received protocol data.
 */

/*
 * Copyright (c) 2015 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_UART_PIPE_H_
#define ZEPHYR_INCLUDE_DRIVERS_UART_PIPE_H_

#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Received data callback.
 *
 *  This function is called when new data is received on UART. The off parameter
 *  can be used to alter offset at which received data is stored. Typically,
 *  when the complete data is received and a new buffer is provided off should
 *  be set to 0.
 *
 *  @param buf Buffer with received data.
 *  @param off Data offset on next received and accumulated data length.
 *
 *  @return Buffer to be used on next receive.
 */
typedef uint8_t *(*uart_pipe_recv_cb)(uint8_t *buf, size_t *off);

/** @brief Register UART application.
 *
 *  This function is used to register new UART application.
 *
 *  @param buf Initial buffer for received data.
 *  @param len Size of buffer.
 *  @param cb Callback to be called on data reception.
 */
void uart_pipe_register(uint8_t *buf, size_t len, uart_pipe_recv_cb cb);

/** @brief Send data over UART.
 *
 *  This function is used to send data over UART.
 *
 *  @param data Buffer with data to be send.
 *  @param len Size of data.
 *
 *  @return 0 on success or negative error
 *  @retval -EBUSY if the pipe is paused (see uart_pipe_pause()).
 */
int uart_pipe_send(const uint8_t *data, int len);

/** @brief Pause the pipe, to use its UART directly.
 *
 *  Disables the UART interrupts of the pipe, so that the UART can be used
 *  directly for a while, for example with its own interrupt callback to talk
 *  to the boot loader of the device at the other end of the line. Data
 *  received while paused does not reach the callback given to
 *  uart_pipe_register(), and uart_pipe_send() returns -EBUSY without sending
 *  anything.
 *
 *  To use the UART with interrupts while paused, install a callback with
 *  uart_irq_callback_set() before enabling them: the callback of the pipe
 *  stays installed, and if it is called while paused it disables the RX
 *  interrupt and leaves the data in the UART. uart_pipe_resume() installs
 *  the callback of the pipe again.
 *
 *  @retval 0 on success.
 *  @retval -ENODEV if the UART device is not ready.
 */
int uart_pipe_pause(void);

/** @brief Resume the pipe after uart_pipe_pause().
 *
 *  Discards the data pending in the UART, installs the interrupt callback of
 *  the pipe again and enables reception, with the buffer and callback given
 *  to uart_pipe_register(). The received data has a gap where the pipe was
 *  paused, possibly in the middle of a frame of the application protocol,
 *  which must be able to resynchronize.
 *
 *  @retval 0 on success.
 *  @retval -ENODEV if the UART device is not ready.
 *  @retval -EINVAL if uart_pipe_register() was never called.
 */
int uart_pipe_resume(void);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_UART_PIPE_H_ */
