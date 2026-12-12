/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Interrupt-driven mode: behavior that does not depend on the receive variant.
 * Transmit, line control and configuration take the same path with direct
 * receive, so these tests run on buffered instances only.
 */

#include "common.h"

#define FC_NODE     DT_NODELABEL(uart_fc)
#define CUSTOM_NODE DT_NODELABEL(uart_fc_custom)
/* Used by mode.c only, which is built with CONFIG_UART_ASYNC_API only */
#define IDLE_NODE   DT_NODELABEL(uart_fc_undecided)

/* uart_poll_out() timeouts of the two instances */
#define TIMEOUT_US        DT_PROP(FC_NODE, poll_out_timeout_us)
#define CUSTOM_TIMEOUT_US DT_PROP(CUSTOM_NODE, poll_out_timeout_us)

BUILD_ASSERT(CUSTOM_TIMEOUT_US > 0 && CUSTOM_TIMEOUT_US < TIMEOUT_US);

static const struct fc_inst instances[] = {
	FC_INST(FC_NODE),
	FC_INST(CUSTOM_NODE),
};

static const struct fc_inst *const fc = &instances[0];
static const struct fc_inst *const custom = &instances[1];
static const struct fc_inst idle = FC_INST(IDLE_NODE);

#define TX_LEN      64
#define TX_CTS_STOP 10

static uint8_t tx_data[TX_LEN];
static size_t tx_pos;

static bool cts_drop_armed;
static int tx_cb_pending;

static int err_cb_calls;
static int err_cb_errors;

static void tx_cb(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);

	if (!uart_irq_tx_ready(dev)) {
		return;
	}
	tx_cb_pending = uart_irq_is_pending(dev);

	/*
	 * Keep filling until the driver refuses, without checking
	 * uart_irq_tx_ready() again: CTS may drop between two calls, and
	 * uart_fifo_fill() itself must stop accepting data then.
	 */
	while (tx_pos < TX_LEN) {
		int n = uart_fifo_fill(dev, &tx_data[tx_pos], TX_LEN - tx_pos);

		if (n <= 0) {
			break;
		}
		tx_pos += n;
	}

	if (tx_pos == TX_LEN) {
		uart_irq_tx_disable(dev);
	}
}

/* Only checks for errors, received data stays buffered */
static void err_cb(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);
	err_cb_calls++;
	err_cb_errors |= uart_err_check(dev);
}

/* Peer side: deassert CTS once TX_CTS_STOP bytes have arrived */
static void peer_tx_ready(const struct device *dev, size_t size, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	if (cts_drop_armed && size >= TX_CTS_STOP) {
		cts_drop_armed = false;
		cts_set(fc, false);
	}
}

static void *suite_setup(void)
{
	for (size_t i = 0; i < sizeof(tx_data); i++) {
		tx_data[i] = (uint8_t)(0xa0U + i);
	}

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	ARRAY_FOR_EACH_PTR(instances, inst) {
		fc_reset(inst);
	}

	tx_pos = 0;
	cts_drop_armed = false;
	tx_cb_pending = 0;
	err_cb_calls = 0;
	err_cb_errors = 0;
}

ZTEST(uart_sw_rts_cts_shared, test_initial_state)
{
	struct uart_config cfg;
	uint32_t val;

	zassert_true(rts_asserted(fc), "RTS should be asserted with nothing received");

	zassert_ok(uart_line_ctrl_get(fc->dev, UART_LINE_CTRL_RTS, &val));
	zassert_equal(val, 1);

	zassert_ok(uart_config_get(fc->dev, &cfg));
	zassert_equal(cfg.flow_ctrl, UART_CFG_FLOW_CTRL_RTS_CTS);

	/* The parent UART itself must run without flow control */
	zassert_ok(uart_config_get(fc->parent, &cfg));
	zassert_equal(cfg.flow_ctrl, UART_CFG_FLOW_CTRL_NONE);

	if (!IS_ENABLED(CONFIG_UART_ASYNC_API)) {
		static const uint8_t data[] = {0x5a};
		unsigned char c;

		/* Interrupt-driven only: receive runs from init, before any call */
		zassert_true(rts_asserted(&idle), "RTS not asserted at init");
		peer_send(&idle, data, sizeof(data));
		zassert_ok(uart_poll_in(idle.dev, &c));
		zassert_equal(c, data[0]);
	}
}

ZTEST(uart_sw_rts_cts_shared, test_poll_out_waits_for_cts)
{
	uint8_t buf[4];
	uint32_t start;
	uint32_t first_us;
	uint32_t second_us;

	cts_set(custom, false);

	start = k_cycle_get_32();
	uart_poll_out(custom->dev, 'A');
	first_us = k_cyc_to_us_floor32(k_cycle_get_32() - start);

	start = k_cycle_get_32();
	uart_poll_out(custom->dev, 'B');
	second_us = k_cyc_to_us_floor32(k_cycle_get_32() - start);

	zassert_equal(peer_received(custom, buf, sizeof(buf)), 0, "sent while CTS was deasserted");
	/* The instance's poll-out-timeout-us, not the default, applies */
	zassert_between_inclusive(first_us, CUSTOM_TIMEOUT_US, TIMEOUT_US - 1,
				  "first character waited %u us", first_us);
	zassert_true(second_us < CUSTOM_TIMEOUT_US, "waited again after a timeout (%u us)",
		     second_us);

	cts_set(custom, true);
	uart_poll_out(custom->dev, 'C');
	zassert_equal(uart_irq_tx_complete(custom->dev), 0, "parent's TX state not reported");

	zassert_equal(peer_received(custom, buf, sizeof(buf)), 1);
	zassert_equal(buf[0], 'C');
	zassert_equal(uart_irq_tx_complete(custom->dev), 1, "parent's TX state not reported");
}

ZTEST(uart_sw_rts_cts_shared, test_irq_tx_gated_by_cts)
{
	uint8_t buf[TX_LEN];
	size_t sent;

	uart_irq_callback_set(fc->dev, tx_cb);

	/* Nothing goes out while CTS is deasserted */
	cts_set(fc, false);
	uart_irq_tx_enable(fc->dev);
	settle();
	zassert_equal(peer_received(fc, buf, sizeof(buf)), 0);
	zassert_equal(tx_pos, 0);

	/* The peer deasserts CTS again in the middle of the transfer */
	uart_emul_callback_tx_data_ready_set(fc->parent, peer_tx_ready, NULL);
	cts_drop_armed = true;
	cts_set(fc, true);
	settle();

	sent = peer_received(fc, buf, sizeof(buf));
	zassert_between_inclusive(sent, TX_CTS_STOP, TX_CTS_STOP + 1,
				  "%zu bytes sent around a CTS drop", sent);
	settle();
	zassert_equal(peer_received(fc, &buf[sent], sizeof(buf) - sent), 0, "sent while CTS low");

	cts_set(fc, true);
	settle();

	sent += peer_received(fc, &buf[sent], sizeof(buf) - sent);
	zassert_equal(sent, TX_LEN);
	zassert_mem_equal(buf, tx_data, TX_LEN);
	zassert_true(tx_cb_pending, "TX interrupt not reported pending");
	zassert_equal(uart_irq_is_pending(fc->dev), 0, "pending with all interrupts disabled");
}

ZTEST(uart_sw_rts_cts_shared, test_flow_ctrl_disabled)
{
	struct uart_config cfg;
	uint8_t buf[4];
	uint32_t val;

	zassert_equal(uart_line_ctrl_set(fc->dev, UART_LINE_CTRL_RTS, 0), -EBUSY,
		      "manual RTS allowed while flow control owns it");

	set_flow_ctrl(fc, UART_CFG_FLOW_CTRL_NONE);
	zassert_ok(uart_config_get(fc->dev, &cfg));
	zassert_equal(cfg.flow_ctrl, UART_CFG_FLOW_CTRL_NONE);

	zassert_ok(uart_line_ctrl_set(fc->dev, UART_LINE_CTRL_RTS, 0));
	zassert_false(rts_asserted(fc));
	zassert_ok(uart_line_ctrl_set(fc->dev, UART_LINE_CTRL_RTS, 1));
	zassert_true(rts_asserted(fc));

	/* CTS is ignored */
	cts_set(fc, false);
	uart_poll_out(fc->dev, 'X');
	zassert_equal(peer_received(fc, buf, sizeof(buf)), 1);
	zassert_equal(buf[0], 'X');

	cfg.flow_ctrl = UART_CFG_FLOW_CTRL_DTR_DSR;
	zassert_equal(uart_configure(fc->dev, &cfg), -ENOTSUP);

	/* Other lines belong to the parent */
	zassert_equal(uart_line_ctrl_set(fc->dev, UART_LINE_CTRL_DTR, 1),
		      uart_line_ctrl_set(fc->parent, UART_LINE_CTRL_DTR, 1));
	zassert_equal(uart_line_ctrl_get(fc->dev, UART_LINE_CTRL_DTR, &val),
		      uart_line_ctrl_get(fc->parent, UART_LINE_CTRL_DTR, &val));
}

ZTEST(uart_sw_rts_cts_shared, test_irq_err_enable)
{
	static const uint8_t data[] = {0x55};

	/*
	 * uart_emul has no error interrupt. An error is raised together with
	 * received data, whose parent interrupt calls the consumer's callback
	 * while its error interrupt is enabled.
	 */
	uart_irq_callback_set(fc->dev, err_cb);

	uart_emul_set_errors(fc->parent, UART_ERROR_PARITY);
	peer_send(fc, data, sizeof(data));
	zassert_equal(err_cb_calls, 0, "callback called with all interrupts disabled");

	uart_irq_err_enable(fc->dev);
	/* Some parents disable their interrupts when reconfigured */
	set_flow_ctrl(fc, UART_CFG_FLOW_CTRL_RTS_CTS);
	uart_emul_set_errors(fc->parent, UART_ERROR_FRAMING);
	peer_send(fc, data, sizeof(data));
	zassert_equal(err_cb_calls, 1, "callback not called with the error interrupt enabled");
	zassert_equal(err_cb_errors, UART_ERROR_PARITY | UART_ERROR_FRAMING);

	uart_irq_err_disable(fc->dev);
	peer_send(fc, data, sizeof(data));
	zassert_equal(err_cb_calls, 1, "callback called after uart_irq_err_disable()");
}

ZTEST_SUITE(uart_sw_rts_cts_shared, NULL, suite_setup, before, NULL, NULL);
