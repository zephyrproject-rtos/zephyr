/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Helpers for instances used through the interrupt-driven API */

#ifndef UART_SW_RTS_CTS_TEST_COMMON_H_
#define UART_SW_RTS_CTS_TEST_COMMON_H_

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

/* A flow control instance, its emulated parent UART and its RTS and CTS pins */
struct fc_inst {
	const struct device *dev;
	const struct device *parent;
	struct gpio_dt_spec rts;
	struct gpio_dt_spec cts;
};

#define FC_INST(node)                                                                              \
	{                                                                                          \
		.dev = DEVICE_DT_GET(node),                                                        \
		.parent = DEVICE_DT_GET(DT_PARENT(node)),                                          \
		.rts = GPIO_DT_SPEC_GET(node, rts_gpios),                                          \
		.cts = GPIO_DT_SPEC_GET(node, cts_gpios),                                          \
	}

/* Fill levels in bytes at which RTS changes, as the driver computes them */
#define FC_RX_HIGH(node)                                                                           \
	MAX(1, (DT_PROP(node, rx_buf_size) * DT_PROP(node, rx_high_watermark)) / 100)
#define FC_RX_LOW(node) ((DT_PROP(node, rx_buf_size) * DT_PROP(node, rx_low_watermark)) / 100)

/* Let the emulated UART's work queue and our handlers run */
static inline void settle(void)
{
	k_sleep(K_MSEC(5));
}

static inline bool rts_asserted(const struct fc_inst *fc)
{
	/* Active low: physical 0 means asserted */
	return gpio_emul_output_get_dt(&fc->rts) == 0;
}

static inline void cts_set(const struct fc_inst *fc, bool asserted)
{
	zassert_ok(gpio_emul_input_set_dt(&fc->cts, asserted ? 0 : 1));
}

static inline void peer_send(const struct fc_inst *fc, const uint8_t *buf, size_t len)
{
	zassert_equal(uart_emul_put_rx_data(fc->parent, buf, len), len);
	settle();
}

static inline size_t peer_received(const struct fc_inst *fc, uint8_t *buf, size_t size)
{
	return uart_emul_get_tx_data(fc->parent, buf, size);
}

static inline void set_flow_ctrl(const struct fc_inst *fc, enum uart_config_flow_control flow)
{
	struct uart_config cfg;

	zassert_ok(uart_config_get(fc->dev, &cfg));
	cfg.flow_ctrl = flow;
	zassert_ok(uart_configure(fc->dev, &cfg));
}

static inline size_t read_polling(const struct fc_inst *fc, uint8_t *buf, size_t len)
{
	size_t n = 0;

	while (n < len && uart_poll_in(fc->dev, &buf[n]) == 0) {
		n++;
	}

	return n;
}

static inline void pattern_fill(uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(i * 7U + 3U);
	}
}

/*
 * Interrupts, the error interrupt included, and callbacks off, flow control
 * on, CTS asserted, nothing received. uart_irq_callback_set() puts an
 * undecided instance in interrupt-driven mode.
 */
static inline void fc_reset(const struct fc_inst *fc)
{
	unsigned char c;

	zassert_true(device_is_ready(fc->dev), "flow control device not ready");

	uart_irq_rx_disable(fc->dev);
	uart_irq_tx_disable(fc->dev);
	uart_irq_err_disable(fc->dev);
	uart_irq_callback_set(fc->dev, NULL);
	uart_emul_callback_tx_data_ready_set(fc->parent, NULL, NULL);

	set_flow_ctrl(fc, UART_CFG_FLOW_CTRL_RTS_CTS);
	cts_set(fc, true);
	settle();

	uart_emul_flush_rx_data(fc->parent);
	uart_emul_flush_tx_data(fc->parent);
	/* Empties the receive buffer, or lets direct receive see the parent's FIFO empty */
	while (uart_poll_in(fc->dev, &c) == 0) {
	}
	settle();
	(void)uart_err_check(fc->dev);
}

#endif /* UART_SW_RTS_CTS_TEST_COMMON_H_ */
