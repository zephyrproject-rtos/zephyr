/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Mode selection on an instance whose parent supports both APIs. The mode is
 * selected once per boot, so this instance is used by this test only. The
 * other suites select their instance's mode in their before() function:
 * uart_irq_callback_set() (fc_reset()) or uart_callback_set() (async.c).
 */

#include "common.h"

static const struct fc_inst undecided = FC_INST(DT_NODELABEL(uart_fc_undecided));
static const struct fc_inst *const fc = &undecided;

static void async_cb(const struct device *dev, struct uart_event *evt, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(evt);
	ARG_UNUSED(user_data);
}

static int irq_cb_calls;

static void irq_cb(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);
	irq_cb_calls++;
}

ZTEST(uart_sw_rts_cts_mode, test_mode_selection)
{
	static const uint8_t data[] = {0x11, 0x22};
	struct uart_config cfg;
	uint8_t buf[4];
	unsigned char c;

	zassert_true(device_is_ready(fc->dev), "flow control device not ready");
	zassert_false(rts_asserted(fc), "RTS asserted while the mode is undecided");

	/*
	 * Calls that belong to neither API select nothing. Interrupt-driven mode
	 * would assert RTS; asynchronous mode would make uart_poll_in() fail below.
	 */
	cts_set(fc, true);
	uart_poll_out(fc->dev, 'U');
	zassert_equal(peer_received(fc, buf, sizeof(buf)), 1);
	zassert_equal(buf[0], 'U');
	zassert_equal(uart_err_check(fc->dev), 0);
	zassert_ok(uart_config_get(fc->dev, &cfg));
	zassert_equal(cfg.flow_ctrl, UART_CFG_FLOW_CTRL_RTS_CTS);
	/* Recorded, and applied when interrupt-driven mode starts */
	uart_irq_err_enable(fc->dev);
	zassert_false(rts_asserted(fc), "RTS asserted by a call that selects no mode");

	/* uart_poll_in() selects interrupt-driven mode and starts receive */
	zassert_equal(uart_poll_in(fc->dev, &c), -1);
	zassert_true(rts_asserted(fc), "receive not started by uart_poll_in()");
	/* Only the error interrupt is enabled: the callback runs, the data stays buffered */
	uart_irq_callback_set(fc->dev, irq_cb);
	peer_send(fc, data, sizeof(data));
	zassert_equal(irq_cb_calls, 1, "error interrupt enabled while undecided not applied");
	zassert_equal(read_polling(fc, buf, sizeof(buf)), sizeof(data));
	zassert_mem_equal(buf, data, sizeof(data));

	/* The asynchronous API is refused from now on */
	zassert_equal(uart_callback_set(fc->dev, async_cb, NULL), -ENOTSUP);
	zassert_equal(uart_rx_enable(fc->dev, buf, sizeof(buf), SYS_FOREVER_US), -ENOTSUP);
	zassert_equal(uart_tx(fc->dev, buf, 1, SYS_FOREVER_US), -ENOTSUP);
	zassert_equal(uart_tx_abort(fc->dev), -ENOTSUP);
	zassert_equal(uart_rx_buf_rsp(fc->dev, buf, sizeof(buf)), -ENOTSUP);
	zassert_equal(uart_rx_disable(fc->dev), -ENOTSUP);
	zassert_true(rts_asserted(fc));
}

ZTEST_SUITE(uart_sw_rts_cts_mode, NULL, NULL, NULL, NULL, NULL);
