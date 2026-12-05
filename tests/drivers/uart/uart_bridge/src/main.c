/*
 * Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/ztest.h>

#define BRIDGE_BUF_SIZE       CONFIG_UART_BRIDGE_BUF_SIZE
#define BRIDGE_FULL_THRESHOLD (BRIDGE_BUF_SIZE / 3)
#define EMUL_TX_FIFO_SIZE     16

static const struct device *const euart0 = DEVICE_DT_GET(DT_NODELABEL(euart0));
static const struct device *const euart1 = DEVICE_DT_GET(DT_NODELABEL(euart1));
static const struct device *const bridge_dev = DEVICE_DT_GET(DT_NODELABEL(test_uart_bridge));

static size_t read_all_tx(const struct device *dev, uint8_t *buf, size_t expected, int timeout_ms)
{
	size_t total = 0;
	int64_t deadline = k_uptime_get() + timeout_ms;

	while (total < expected && k_uptime_get() < deadline) {
		uint32_t n = uart_emul_get_tx_data(dev, buf + total, expected - total);

		if (n > 0) {
			total += n;
			/*
			 * uart_emul_get_tx_data() does not schedule TX IRQ work
			 * when space opens in tx_rb; kick TX IRQ like hardware.
			 */
			uart_irq_tx_enable(dev);
		} else {
			k_msleep(2);
		}
	}

	return total;
}

static void uart_bridge_before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_true(device_is_ready(euart0));
	zassert_true(device_is_ready(euart1));
	zassert_true(device_is_ready(bridge_dev));

	(void)pm_device_action_run(bridge_dev, PM_DEVICE_ACTION_SUSPEND);
	uart_emul_flush_rx_data(euart0);
	uart_emul_flush_tx_data(euart0);
	uart_emul_flush_rx_data(euart1);
	uart_emul_flush_tx_data(euart1);
	zassert_ok(pm_device_action_run(bridge_dev, PM_DEVICE_ACTION_RESUME));
}

/**
 * @brief Verify basic bidirectional forwarding between bridged UART peers.
 *
 * Feeds distinct payloads into each emulated UART peer and confirms the
 * bridge delivers the exact bytes to the opposite peer in both directions.
 */
ZTEST(uart_bridge, test_basic_transfer)
{
	const uint8_t msg0[] = "hello_0_to_1";
	const uint8_t msg1[] = "hello_1_to_0";
	uint8_t rx[32] = {0};
	size_t n;

	zassert_equal(uart_emul_put_rx_data(euart0, msg0, sizeof(msg0) - 1), sizeof(msg0) - 1);
	n = read_all_tx(euart1, rx, sizeof(msg0) - 1, 200);
	zassert_equal(n, sizeof(msg0) - 1);
	zassert_mem_equal(rx, msg0, sizeof(msg0) - 1);

	memset(rx, 0, sizeof(rx));
	zassert_equal(uart_emul_put_rx_data(euart1, msg1, sizeof(msg1) - 1), sizeof(msg1) - 1);
	n = read_all_tx(euart0, rx, sizeof(msg1) - 1, 200);
	zassert_equal(n, sizeof(msg1) - 1);
	zassert_mem_equal(rx, msg1, sizeof(msg1) - 1);
}

/**
 * @brief Verify backpressure pauses RX and resumes once free space reaches threshold.
 *
 * Drives the bridge ring buffer below RING_BUF_FULL_THRESHOLD to pause peer RX,
 * drains a single byte so available space equals RING_BUF_FULL_THRESHOLD, and
 * confirms RX resumes immediately and delivers all buffered bytes without loss.
 */
ZTEST(uart_bridge, test_backpressure_resume_at_threshold)
{
	/*
	 * Fill euart1's TX FIFO (16 B) plus enough bytes into the bridge ring
	 * buffer (64 - 21 + 1 = 44 B) so remaining space is 20 < 21
	 * (RING_BUF_FULL_THRESHOLD), then push one extra byte ('X') to trigger
	 * RX pause while leaving 'X' in euart0's RX FIFO.
	 */
	const size_t fill_len = EMUL_TX_FIFO_SIZE + (BRIDGE_BUF_SIZE - BRIDGE_FULL_THRESHOLD + 1);
	uint8_t fill_buf[128];
	uint8_t extra = 'X';
	uint8_t rx[128] = {0};
	size_t n;

	for (size_t i = 0; i < fill_len; i++) {
		fill_buf[i] = (uint8_t)('A' + (i % 26));
	}

	zassert_equal(uart_emul_put_rx_data(euart0, fill_buf, fill_len), fill_len);
	k_msleep(20);

	/* Trigger RX pause at space == BRIDGE_FULL_THRESHOLD - 1. */
	zassert_equal(uart_emul_put_rx_data(euart0, &extra, 1), 1);
	k_msleep(20);

	/*
	 * Drain exactly 1 byte from euart1 so the bridge ring buffer space
	 * becomes exactly BRIDGE_FULL_THRESHOLD. RX must resume at >= threshold
	 * and pull the pending 'X' byte out of euart0's RX FIFO.
	 */
	n = read_all_tx(euart1, rx, 1, 200);
	zassert_equal(n, 1);
	zassert_equal(rx[0], fill_buf[0]);
	k_msleep(20);

	zassert_equal(uart_emul_flush_rx_data(euart0), 0,
		      "RX remained paused at RING_BUF_FULL_THRESHOLD");

	/* Drain the remaining bytes and confirm full stream integrity. */
	n = read_all_tx(euart1, rx + 1, fill_len, 500);
	zassert_equal(n, fill_len);
	zassert_mem_equal(rx, fill_buf, fill_len);
	zassert_equal(rx[fill_len], extra);
}

/**
 * @brief Verify PM suspend/resume clears paused state and stale buffered bytes.
 *
 * Pushes a peer into the RX-paused state with data still queued in the bridge
 * ring buffer, runs PM_DEVICE_ACTION_SUSPEND followed by PM_DEVICE_ACTION_RESUME,
 * and confirms subsequent traffic arrives cleanly without stale pre-suspend bytes.
 */
ZTEST(uart_bridge, test_pm_suspend_resume_while_paused)
{
	const size_t fill_len = EMUL_TX_FIFO_SIZE + (BRIDGE_BUF_SIZE - BRIDGE_FULL_THRESHOLD + 2);
	const uint8_t after_pm[] = "AFTER_PM";
	uint8_t fill_buf[128];
	uint8_t rx[32] = {0};
	size_t n;

	memset(fill_buf, 'Z', fill_len);

	/* Drive peer 0 into paused state with buffered data still in flight. */
	zassert_equal(uart_emul_put_rx_data(euart0, fill_buf, fill_len), fill_len);
	k_msleep(20);

	/* Suspend and resume bridge: stale buffers and paused state must reset. */
	zassert_ok(pm_device_action_run(bridge_dev, PM_DEVICE_ACTION_SUSPEND));
	uart_emul_flush_rx_data(euart0);
	uart_emul_flush_tx_data(euart1);
	zassert_ok(pm_device_action_run(bridge_dev, PM_DEVICE_ACTION_RESUME));

	/* New traffic must arrive cleanly with no stale 'Z' bytes. */
	zassert_equal(uart_emul_put_rx_data(euart0, after_pm, sizeof(after_pm) - 1),
		      sizeof(after_pm) - 1);
	n = read_all_tx(euart1, rx, sizeof(after_pm) - 1, 200);
	zassert_equal(n, sizeof(after_pm) - 1);
	zassert_mem_equal(rx, after_pm, sizeof(after_pm) - 1);
}

ZTEST_SUITE(uart_bridge, NULL, NULL, uart_bridge_before, NULL, NULL);
