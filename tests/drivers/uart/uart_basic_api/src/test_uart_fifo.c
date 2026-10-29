/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * @addtogroup t_uart_basic
 * @{
 * @defgroup t_uart_fifo test_uart_fifo
 * @brief TestPurpose: verify UART works well in fifo mode
 * @details
 * - Test Steps
 *   - FIFO Output:
 *      -# Set UART IRQ callback using uart_irq_callback_set().
 *      -# Enable UART TX IRQ using uart_irq_tx_enable().
 *      -# Output the prepared data using uart_fifo_fill().
 *      -# Disable UART TX IRQ using uart_irq_tx_disable().
 *      -# Compare the number of characters sent out with the
 *         original data size.
 *   - FIFO Input:
 *      -# Set UART IRQ callback using uart_irq_callback_set().
 *      -# Enable UART RX IRQ using uart_irq_rx_enable().
 *      -# Wait for data sent to UART console and trigger RX IRQ.
 *      -# Read data from UART console using uart_fifo_read().
 *      -# Disable UART RX IRQ using uart_irq_rx_disable().
 *   - FIFO loopback input:
 *      -# Queue two characters on a dedicated UART before enabling RX IRQs.
 *      -# Check the counts, data and unused bytes for bounded and empty reads.
 * - Expected Results
 *   -# When test UART FIFO output, the number of characters actually
 *      sent out will be equal to the original length of the characters.
 *   -# Console input ends on a newline. In loopback mode, reads must preserve
 *      pending bytes beyond the requested capacity.
 * @}
 */

#include "test_uart.h"

#ifdef CONFIG_UART_FIFO_LOOPBACK_TEST
#include <string.h>

#define CANARY 0xa5U
#define BULK_CAPACITY 4

static const uint8_t payload[] = {0x3c, 0xc3};
static K_SEM_DEFINE(rx_done, 0, 1);

/* The callback owns these buffers until it signals rx_done. */
static struct {
	uint8_t first[BULK_CAPACITY + 2];
	uint8_t rest[sizeof(payload) + 2];
	uint8_t empty;
	int capacity;
	int first_len;
	int rest_len;
	int empty_len;
} rx;

static void fifo_loopback_callback(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);
	if (uart_irq_rx_ready(dev) <= 0) {
		return;
	}

	/* Separate buffers keep a later read from hiding an earlier overrun. */
	rx.first_len = uart_fifo_read(dev, &rx.first[1], rx.capacity);
	rx.rest_len = uart_fifo_read(dev, &rx.rest[1], sizeof(payload));
	rx.empty_len = uart_fifo_read(dev, &rx.empty, 1);
	uart_irq_rx_disable(dev);
	k_sem_give(&rx_done);
}

static void check_fifo_read(int capacity)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(dut));
	const size_t expected = MIN((size_t)capacity, sizeof(payload));
	uint8_t first[sizeof(rx.first)];
	uint8_t rest[sizeof(rx.rest)];
	int err;

	zassert_true(device_is_ready(dev));
	uart_irq_rx_disable(dev);
	uart_irq_tx_disable(dev);
	zassert_ok(uart_irq_callback_user_data_set(dev, fifo_loopback_callback, NULL));

	memset(rx.first, CANARY, sizeof(rx.first));
	memset(rx.rest, CANARY, sizeof(rx.rest));
	rx.empty = CANARY;
	rx.capacity = capacity;
	k_sem_reset(&rx_done);

	/* Queue both characters before the callback can drain the FIFO. */
	for (size_t i = 0; i < sizeof(payload); i++) {
		uart_poll_out(dev, payload[i]);
	}
	/* Allow both 8N1 characters to finish at 115200 baud. */
	k_sleep(K_MSEC(2));
	uart_irq_rx_enable(dev);
	err = k_sem_take(&rx_done, K_SECONDS(1));
	uart_irq_rx_disable(dev);
	zassert_ok(err, "No loopback RX interrupt");

	/* Check the entire destination, including unused space and guard bytes. */
	memset(first, CANARY, sizeof(first));
	memset(rest, CANARY, sizeof(rest));
	memcpy(&first[1], payload, expected);
	memcpy(&rest[1], payload + expected, sizeof(payload) - expected);
	zassert_equal(rx.first_len, expected, "Capacity %d returned %d", capacity, rx.first_len);
	zassert_equal(rx.rest_len, sizeof(payload) - expected);
	zassert_mem_equal(rx.first, first, sizeof(first));
	zassert_mem_equal(rx.rest, rest, sizeof(rest));
	zassert_equal(rx.empty_len, 0);
	zassert_equal(rx.empty, CANARY);
}

ZTEST(uart_basic_api, test_uart_fifo_read_exact_capacity)
{
	check_fifo_read(sizeof(payload));
}

ZTEST(uart_basic_api, test_uart_fifo_read_capacity_limit)
{
	check_fifo_read(1);
}

ZTEST(uart_basic_api, test_uart_fifo_read_zero_capacity)
{
	check_fifo_read(0);
}

#else /* Interactive console tests */

static volatile bool data_transmitted;
static volatile bool data_received;
static int char_sent;
static const char fifo_data[] = "This is a FIFO test.\r\n";

#define DATA_SIZE	(sizeof(fifo_data) - 1)

static void uart_fifo_callback(const struct device *dev, void *user_data)
{
	uint8_t recvData;
	static int tx_data_idx;
	int ret;

	ARG_UNUSED(user_data);

	/* Verify uart_irq_update() */
	uart_irq_update(dev);

	/* Verify uart_irq_tx_ready() */
	/* Note that TX IRQ may be disabled, but uart_irq_tx_ready() may
	 * still return true when ISR is called for another UART interrupt,
	 * hence additional check for i < DATA_SIZE.
	 */
	if (uart_irq_tx_ready(dev) && tx_data_idx < DATA_SIZE) {
		/* We arrive here by "tx ready" interrupt, so should always
		 * be able to put at least one byte into a FIFO. If not,
		 * well, we'll fail test.
		 */
		ret = uart_fifo_fill(dev, (uint8_t *)&fifo_data[tx_data_idx],
				     DATA_SIZE - char_sent);
		if (ret > 0) {
			data_transmitted = true;
			char_sent += ret;
			tx_data_idx += ret;
		} else {
			uart_irq_tx_disable(dev);
			return;
		}

		if (tx_data_idx == DATA_SIZE) {
			/* If we transmitted everything, stop IRQ stream,
			 * otherwise main app might never run.
			 */
			uart_irq_tx_disable(dev);
		}
	}

	/* Verify uart_irq_rx_ready() */
	if (uart_irq_rx_ready(dev)) {
		/* Verify uart_fifo_read() */
		if (uart_fifo_read(dev, &recvData, 1) != 1) {
			return;
		}
		TC_PRINT("%c", recvData);

		if ((recvData == '\n') || (recvData == '\r')) {
			data_received = true;
		}
	}
}

static int test_fifo_read(void)
{
	const struct device *const uart_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

	if (!device_is_ready(uart_dev)) {
		TC_PRINT("UART device not ready\n");
		return TC_FAIL;
	}

	/* Verify uart_irq_callback_set() */
	uart_irq_callback_set(uart_dev, uart_fifo_callback);

	/* Enable Tx/Rx interrupt before using fifo */
	/* Verify uart_irq_rx_enable() */
	data_received = false;
	uart_irq_rx_enable(uart_dev);

	TC_PRINT("Please send characters to serial console\n");

	while (data_received == false) {
		/* Allow other thread/workqueue to work. */
		k_yield();
	}

	/* Verify uart_irq_rx_disable() */
	uart_irq_rx_disable(uart_dev);

	return TC_PASS;
}

static int test_fifo_fill(void)
{
	const struct device *const uart_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

	if (!device_is_ready(uart_dev)) {
		TC_PRINT("UART device not ready\n");
		return TC_FAIL;
	}

	char_sent = 0;

	/* Verify uart_irq_callback_set() */
	uart_irq_callback_set(uart_dev, uart_fifo_callback);

	/* Enable Tx/Rx interrupt before using fifo */
	/* Verify uart_irq_tx_enable() */
	uart_irq_tx_enable(uart_dev);

	k_sleep(K_MSEC(500));

	/* Verify uart_irq_tx_disable() */
	uart_irq_tx_disable(uart_dev);

	if (!data_transmitted) {
		return TC_FAIL;
	}

	if (char_sent == DATA_SIZE) {
		return TC_PASS;
	} else {
		return TC_FAIL;
	}

}

#if CONFIG_SHELL
void test_uart_fifo_fill(void)
#else
ZTEST(uart_basic_api, test_uart_fifo_fill)
#endif
{
#ifndef CONFIG_UART_INTERRUPT_DRIVEN
	ztest_test_skip();
#endif
	zassert_true(test_fifo_fill() == TC_PASS);
}

#endif /* CONFIG_UART_FIFO_LOOPBACK_TEST */

#if CONFIG_SHELL
void test_uart_fifo_read(void)
#else
ZTEST(uart_basic_api, test_uart_fifo_read)
#endif
{
#ifdef CONFIG_UART_FIFO_LOOPBACK_TEST
	/* A short read must drain both characters already available. */
	check_fifo_read(BULK_CAPACITY);
#else
	zassert_true(test_fifo_read() == TC_PASS);
#endif
}
