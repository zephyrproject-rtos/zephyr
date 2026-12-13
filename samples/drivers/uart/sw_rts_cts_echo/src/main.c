/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/printk.h>

#include <string.h>

#define UART_NODE DT_NODELABEL(sw_rts_cts_uart)

#if !DT_NODE_HAS_STATUS_OKAY(UART_NODE) || !DT_NODE_HAS_COMPAT(UART_NODE, zephyr_uart_sw_rts_cts)
#error "Needs an enabled zephyr,uart-sw-rts-cts node labeled sw_rts_cts_uart, see README.rst"
#endif

#define MSG_SIZE 32

/*
 * Time the main thread spends on each line after echoing it, standing in for
 * an application that is busy with other work. It makes the queue below fill
 * up when the peer sends faster than the application processes.
 */
#define PROCESS_DELAY_MS 100

/* Received lines waiting for the main thread; kept short on purpose */
K_MSGQ_DEFINE(uart_msgq, MSG_SIZE, 4, 4);

static const struct device *const uart_dev = DEVICE_DT_GET(UART_NODE);

/*
 * Receive state, shared by the UART callback and the main thread and
 * protected by rx_lock. While rx_paused is set, rx_buf holds a complete line
 * that did not fit in uart_msgq and the RX interrupt is disabled.
 */
static struct k_spinlock rx_lock;
static char rx_buf[MSG_SIZE];
static size_t rx_buf_pos;
static bool rx_paused;

/*
 * Read characters from the UART until a line end is detected, then push the
 * line to the message queue. When the queue is full, keep the line, stop
 * reading and disable the RX interrupt instead of dropping data: the flow
 * control driver then deasserts RTS and the peer stops sending.
 */
static void serial_cb(const struct device *dev, void *user_data)
{
	k_spinlock_key_t key;
	uint8_t c;

	ARG_UNUSED(user_data);

	uart_irq_update(dev);

	if (uart_irq_rx_ready(dev) <= 0) {
		return;
	}

	key = k_spin_lock(&rx_lock);

	/*
	 * Read until the FIFO is empty. In direct receive mode
	 * (rx-buf-size = <0>) this reads the parent UART's hardware FIFO,
	 * which must be emptied before returning unless the RX interrupt is
	 * disabled.
	 */
	while (!rx_paused && (uart_fifo_read(dev, &c, 1) == 1)) {
		if ((c == '\n') || (c == '\r')) {
			if (rx_buf_pos == 0U) {
				continue;
			}

			rx_buf[rx_buf_pos] = '\0';

			if (k_msgq_put(&uart_msgq, rx_buf, K_NO_WAIT) == 0) {
				rx_buf_pos = 0U;
			} else {
				/* Keep the line in rx_buf and leave the rest to the peer */
				uart_irq_rx_disable(dev);
				rx_paused = true;
			}
		} else if (rx_buf_pos < (sizeof(rx_buf) - 1U)) {
			rx_buf[rx_buf_pos++] = (char)c;
		} else {
			/* Characters beyond the buffer size are dropped */
		}
	}

	k_spin_unlock(&rx_lock, key);
}

/*
 * Called by the main thread after taking a line from the queue: queue the
 * line held back by the callback, if any, and enable reception again, which
 * lets the flow control driver assert RTS.
 */
static void rx_resume(void)
{
	k_spinlock_key_t key = k_spin_lock(&rx_lock);

	if (rx_paused && (k_msgq_put(&uart_msgq, rx_buf, K_NO_WAIT) == 0)) {
		rx_buf_pos = 0U;
		rx_paused = false;
		uart_irq_rx_enable(uart_dev);
	}

	k_spin_unlock(&rx_lock, key);
}

/*
 * Print a null-terminated string character by character to the UART. The
 * flow control driver waits for CTS before each character.
 */
static void print_uart(const char *buf)
{
	size_t msg_len = strlen(buf);

	for (size_t i = 0; i < msg_len; i++) {
		uart_poll_out(uart_dev, buf[i]);
	}
}

int main(void)
{
	char tx_buf[MSG_SIZE];
	int ret;

	if (!device_is_ready(uart_dev)) {
		printk("UART device %s not ready\n", uart_dev->name);
		return 0;
	}

	ret = uart_irq_callback_user_data_set(uart_dev, serial_cb, NULL);
	if (ret < 0) {
		printk("Error setting UART callback: %d\n", ret);
		return 0;
	}
	uart_irq_rx_enable(uart_dev);

	printk("Echo bot with RTS/CTS flow control on %s\n", uart_dev->name);

	print_uart("Hello! I'm your echo bot with RTS/CTS flow control.\r\n");
	print_uart("Tell me something and press enter:\r\n");

	while (k_msgq_get(&uart_msgq, tx_buf, K_FOREVER) == 0) {
		rx_resume();

		print_uart("Echo: ");
		print_uart(tx_buf);
		print_uart("\r\n");

		k_msleep(PROCESS_DELAY_MS);
	}

	return 0;
}
