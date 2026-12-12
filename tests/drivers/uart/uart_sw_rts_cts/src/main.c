/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Buffered receive: rx-buf-size > 0 */

#include <zephyr/sys/util.h>

#include "common.h"

#define FC_NODE     DT_NODELABEL(uart_fc)
#define CUSTOM_NODE DT_NODELABEL(uart_fc_custom)

#define RX_BUF_SIZE DT_PROP(FC_NODE, rx_buf_size)

/* A buffered instance and its byte thresholds */
struct buffered {
	struct fc_inst fc;
	size_t size;
	size_t high;
	size_t low;
};

#define BUFFERED(node)                                                                             \
	{                                                                                          \
		.fc = FC_INST(node),                                                               \
		.size = DT_PROP(node, rx_buf_size),                                                \
		.high = FC_RX_HIGH(node),                                                          \
		.low = FC_RX_LOW(node),                                                            \
	}

/* Default properties, and all of them changed, to check that they reach the driver */
static const struct buffered instances[] = {
	BUFFERED(FC_NODE),
	BUFFERED(CUSTOM_NODE),
};

BUILD_ASSERT(DT_PROP(CUSTOM_NODE, rx_buf_size) < RX_BUF_SIZE);

static const struct fc_inst *const fc = &instances[0].fc;

static uint8_t pattern[3 * RX_BUF_SIZE];

static uint8_t rx_data[3 * RX_BUF_SIZE];
static size_t rx_len;
static int rx_read_max;
static int rx_cb_pending;

static void rx_cb(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);
	rx_cb_pending = uart_irq_is_pending(dev);

	while (uart_irq_rx_ready(dev) && rx_len < sizeof(rx_data)) {
		int max = MIN(rx_read_max, (int)(sizeof(rx_data) - rx_len));
		int n = uart_fifo_read(dev, &rx_data[rx_len], max);

		if (n <= 0) {
			break;
		}
		rx_len += n;

		if (rx_read_max == 1) {
			/* Return after one byte; the driver must call back for the rest */
			break;
		}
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

	ARRAY_FOR_EACH_PTR(instances, inst) {
		fc_reset(&inst->fc);
	}

	rx_len = 0;
	rx_read_max = INT_MAX;
	rx_cb_pending = 0;
}

ZTEST(uart_sw_rts_cts, test_rts_follows_watermarks)
{
	uint8_t buf[RX_BUF_SIZE];

	ARRAY_FOR_EACH_PTR(instances, inst) {
		const struct fc_inst *f = &inst->fc;
		size_t high = inst->high;
		size_t low = inst->low;

		peer_send(f, pattern, high - 1);
		zassert_true(rts_asserted(f), "%s: RTS dropped below the high watermark",
			     f->dev->name);

		peer_send(f, &pattern[high - 1], 1);
		zassert_false(rts_asserted(f), "%s: RTS still asserted at the high watermark",
			      f->dev->name);

		/* Hysteresis: stays deasserted until the low watermark is reached */
		zassert_equal(read_polling(f, buf, high - low - 1), high - low - 1);
		zassert_false(rts_asserted(f), "%s: RTS reasserted above the low watermark",
			      f->dev->name);

		zassert_equal(read_polling(f, &buf[high - low - 1], 1), 1);
		zassert_true(rts_asserted(f), "%s: RTS not reasserted at the low watermark",
			     f->dev->name);

		zassert_equal(read_polling(f, &buf[high - low], low), low);
		zassert_mem_equal(buf, pattern, high);
		zassert_equal(uart_err_check(f->dev), 0);
	}
}

ZTEST(uart_sw_rts_cts, test_overrun_when_peer_ignores_rts)
{
	uint8_t buf[RX_BUF_SIZE + 10];

	ARRAY_FOR_EACH_PTR(instances, inst) {
		const struct fc_inst *f = &inst->fc;

		peer_send(f, pattern, inst->size + 10);

		zassert_false(rts_asserted(f));
		zassert_true((uart_err_check(f->dev) & UART_ERROR_OVERRUN) != 0,
			     "%s: overrun not reported", f->dev->name);

		zassert_equal(read_polling(f, buf, sizeof(buf)), inst->size, "%s", f->dev->name);
		zassert_mem_equal(buf, pattern, inst->size);
		zassert_true(rts_asserted(f));
	}
}

ZTEST(uart_sw_rts_cts, test_irq_rx_enable_delivers_buffered_data)
{
	peer_send(fc, pattern, 5);

	uart_irq_callback_set(fc->dev, rx_cb);
	uart_irq_rx_enable(fc->dev);
	settle();

	zassert_equal(rx_len, 5);
	zassert_mem_equal(rx_data, pattern, 5);
	zassert_true(rx_cb_pending, "buffered data not reported pending");
	zassert_equal(uart_irq_is_pending(fc->dev), 0, "pending with nothing buffered");
}

ZTEST(uart_sw_rts_cts, test_irq_rx_stream)
{
	const size_t chunk = RX_BUF_SIZE / 2;

	uart_irq_callback_set(fc->dev, rx_cb);
	uart_irq_rx_enable(fc->dev);

	for (size_t off = 0; off < sizeof(pattern); off += chunk) {
		peer_send(fc, &pattern[off], MIN(chunk, sizeof(pattern) - off));
		zassert_true(rts_asserted(fc), "RTS dropped while the consumer keeps up");
	}

	zassert_equal(rx_len, sizeof(pattern));
	zassert_mem_equal(rx_data, pattern, sizeof(pattern));
	zassert_equal(uart_err_check(fc->dev), 0);
}

ZTEST(uart_sw_rts_cts, test_irq_rx_partial_reads)
{
	/* A consumer that reads one byte per callback must still get everything */
	rx_read_max = 1;
	uart_irq_callback_set(fc->dev, rx_cb);
	uart_irq_rx_enable(fc->dev);

	peer_send(fc, pattern, 20);

	zassert_equal(rx_len, 20);
	zassert_mem_equal(rx_data, pattern, 20);
}

ZTEST_SUITE(uart_sw_rts_cts, NULL, suite_setup, before, NULL, NULL);
