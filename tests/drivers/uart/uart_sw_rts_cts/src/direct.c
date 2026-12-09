/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Direct receive: rx-buf-size = <0> */

#include <zephyr/sys/util.h>

#include "common.h"

#define FC_NODE DT_NODELABEL(uart_fc_direct)

BUILD_ASSERT(DT_PROP(FC_NODE, rx_buf_size) == 0, "direct receive tests need no buffer");

static const struct fc_inst direct = FC_INST(FC_NODE);
static const struct fc_inst *const fc = &direct;

/* rx-fifo-size of the parent in the overlays */
#define PARENT_RX_FIFO DT_PROP(DT_PARENT(FC_NODE), rx_fifo_size)

#define STREAM_LEN 600
#define CHUNK      100

static uint8_t pattern[PARENT_RX_FIFO + 100];

static uint8_t rx_data[STREAM_LEN];
static size_t rx_len;
static int rx_read_max;

static void rx_cb(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);

	while (uart_irq_rx_ready(dev) && rx_len < sizeof(rx_data)) {
		int max = MIN(rx_read_max, (int)(sizeof(rx_data) - rx_len));
		int n = uart_fifo_read(dev, &rx_data[rx_len], max);

		if (n <= 0) {
			break;
		}
		rx_len += n;

		if (rx_read_max == 1) {
			/* Return after one byte; the parent interrupts again for the rest */
			break;
		}
	}
}

/* Checks uart_irq_rx_ready() once, then reads once: its last answer is stale */
static void rx_once_cb(const struct device *dev, void *user_data)
{
	int n;

	ARG_UNUSED(user_data);

	uart_irq_update(dev);

	if (!uart_irq_rx_ready(dev)) {
		return;
	}

	n = uart_fifo_read(dev, &rx_data[rx_len], sizeof(rx_data) - rx_len);
	if (n > 0) {
		rx_len += n;
	}
}

/* Stops taking data, from its callback, once rx_read_max bytes arrived */
static void rx_limit_cb(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);

	while (rx_len < (size_t)rx_read_max && uart_irq_rx_ready(dev)) {
		int n = uart_fifo_read(dev, &rx_data[rx_len], rx_read_max - rx_len);

		if (n <= 0) {
			break;
		}
		rx_len += n;
	}

	if (rx_len >= (size_t)rx_read_max) {
		uart_irq_rx_disable(dev);
	}
}

static void *suite_setup(void)
{
	pattern_fill(pattern, sizeof(pattern));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	fc_reset(fc);

	rx_len = 0;
	rx_read_max = INT_MAX;
}

ZTEST(uart_sw_rts_cts_direct, test_poll_in_order)
{
	unsigned char c;

	peer_send(fc, pattern, 10);
	zassert_false(rts_asserted(fc), "RTS still asserted with data waiting");

	/* The driver did not take the data: it is still in the parent's FIFO */
	zassert_ok(uart_poll_in(fc->parent, &c));
	zassert_equal(c, pattern[0]);

	for (size_t i = 1; i < 10; i++) {
		zassert_ok(uart_poll_in(fc->dev, &c));
		zassert_equal(c, pattern[i], "byte %zu", i);
		zassert_false(rts_asserted(fc), "RTS asserted after byte %zu was returned", i);
	}

	zassert_equal(uart_poll_in(fc->dev, &c), -1);
	zassert_true(rts_asserted(fc));

	/* The next arrival is noticed again */
	peer_send(fc, pattern, 1);
	zassert_false(rts_asserted(fc), "RTS still asserted after new data arrived");
	zassert_ok(uart_poll_in(fc->dev, &c));
	zassert_equal(c, pattern[0]);
	zassert_equal(uart_poll_in(fc->dev, &c), -1);
	zassert_true(rts_asserted(fc));
}

ZTEST(uart_sw_rts_cts_direct, test_irq_rx_stream)
{
	uart_irq_callback_set(fc->dev, rx_cb);
	uart_irq_rx_enable(fc->dev);

	for (size_t off = 0; off < STREAM_LEN; off += CHUNK) {
		peer_send(fc, &pattern[off % (sizeof(pattern) - CHUNK)], CHUNK);
		zassert_true(rts_asserted(fc), "RTS dropped while the consumer keeps up");
	}

	zassert_equal(rx_len, STREAM_LEN);
	for (size_t off = 0; off < STREAM_LEN; off += CHUNK) {
		zassert_mem_equal(&rx_data[off], &pattern[off % (sizeof(pattern) - CHUNK)], CHUNK);
	}
	zassert_equal(uart_err_check(fc->dev), 0);
}

ZTEST(uart_sw_rts_cts_direct, test_irq_rx_partial_reads)
{
	/* A consumer that reads one byte per callback must still get everything */
	rx_read_max = 1;
	uart_irq_callback_set(fc->dev, rx_cb);
	uart_irq_rx_enable(fc->dev);

	peer_send(fc, pattern, 20);

	zassert_equal(rx_len, 20);
	zassert_mem_equal(rx_data, pattern, 20);
	zassert_true(rts_asserted(fc));
}

ZTEST(uart_sw_rts_cts_direct, test_irq_rx_enable_delivers_waiting_data)
{
	uart_irq_callback_set(fc->dev, rx_cb);

	/* RX interrupt disabled: the data waits in the parent's FIFO */
	peer_send(fc, pattern, 5);
	zassert_false(rts_asserted(fc), "RTS still asserted with data waiting");
	zassert_equal(rx_len, 0, "delivered with the RX interrupt disabled");

	uart_irq_rx_enable(fc->dev);
	settle();

	zassert_equal(rx_len, 5);
	zassert_mem_equal(rx_data, pattern, 5);
	zassert_true(rts_asserted(fc), "RTS not reasserted after the FIFO was drained");

	/* Disabled again: the next arrival deasserts RTS */
	uart_irq_rx_disable(fc->dev);
	peer_send(fc, pattern, 2);
	zassert_false(rts_asserted(fc));
	zassert_equal(rx_len, 5);
}

ZTEST(uart_sw_rts_cts_direct, test_irq_rx_single_read)
{
	/*
	 * The consumer's last uart_irq_rx_ready() answer predates its read, so it
	 * must not be taken as data still waiting: RTS would stay deasserted with
	 * the FIFO empty and nothing left to interrupt.
	 */
	uart_irq_callback_set(fc->dev, rx_once_cb);
	uart_irq_rx_enable(fc->dev);

	peer_send(fc, pattern, 10);
	zassert_equal(rx_len, 10);
	zassert_true(rts_asserted(fc), "RTS deasserted with the FIFO drained");

	peer_send(fc, &pattern[10], 10);
	zassert_equal(rx_len, 20);
	zassert_mem_equal(rx_data, pattern, 20);
	zassert_true(rts_asserted(fc));
}

ZTEST(uart_sw_rts_cts_direct, test_irq_rx_disabled_from_callback)
{
	unsigned char c;

	/* The consumer takes 8 bytes and then disables its RX interrupt */
	rx_read_max = 8;
	uart_irq_callback_set(fc->dev, rx_limit_cb);
	uart_irq_rx_enable(fc->dev);

	peer_send(fc, pattern, 12);
	zassert_equal(rx_len, 8);
	zassert_false(rts_asserted(fc), "RTS asserted with data left in the FIFO");

	/* The rest waits in the parent's FIFO until the consumer takes it */
	rx_read_max = 12;
	uart_irq_rx_enable(fc->dev);
	settle();
	zassert_equal(rx_len, 12);
	zassert_mem_equal(rx_data, pattern, 12);

	/*
	 * The consumer disabled its RX interrupt again after its last read, so RTS
	 * may stay deasserted; finding the FIFO empty asserts it.
	 */
	zassert_equal(uart_poll_in(fc->dev, &c), -1);
	zassert_true(rts_asserted(fc), "RTS not reasserted with the FIFO empty");
}

ZTEST(uart_sw_rts_cts_direct, test_parent_overrun_reported)
{
	unsigned char c;
	size_t n = 0;

	/* The peer ignores RTS and overflows the parent's FIFO */
	zassert_equal(uart_emul_put_rx_data(fc->parent, pattern, sizeof(pattern)), PARENT_RX_FIFO);
	settle();

	zassert_false(rts_asserted(fc));
	zassert_true((uart_err_check(fc->dev) & UART_ERROR_OVERRUN) != 0, "overrun not reported");

	while (uart_poll_in(fc->dev, &c) == 0) {
		zassert_equal(c, pattern[n], "byte %zu", n);
		n++;
	}
	zassert_equal(n, PARENT_RX_FIFO);
	zassert_true(rts_asserted(fc));
}

ZTEST(uart_sw_rts_cts_direct, test_flow_ctrl_disabled)
{
	unsigned char c;

	set_flow_ctrl(fc, UART_CFG_FLOW_CTRL_NONE);

	/* RTS belongs to uart_line_ctrl_set(), received data does not move it */
	zassert_ok(uart_line_ctrl_set(fc->dev, UART_LINE_CTRL_RTS, 1));
	peer_send(fc, pattern, 2);
	zassert_true(rts_asserted(fc), "RTS moved with flow control disabled");

	zassert_ok(uart_line_ctrl_set(fc->dev, UART_LINE_CTRL_RTS, 0));
	zassert_false(rts_asserted(fc));

	zassert_ok(uart_poll_in(fc->dev, &c));
	zassert_equal(c, pattern[0]);
	zassert_ok(uart_poll_in(fc->dev, &c));
	zassert_equal(c, pattern[1]);
	zassert_equal(uart_poll_in(fc->dev, &c), -1);
	zassert_false(rts_asserted(fc), "RTS moved with flow control disabled");

	/* Flow control takes RTS back, with the FIFO empty */
	set_flow_ctrl(fc, UART_CFG_FLOW_CTRL_RTS_CTS);
	zassert_true(rts_asserted(fc));
}

ZTEST_SUITE(uart_sw_rts_cts_direct, NULL, suite_setup, before, NULL, NULL);
