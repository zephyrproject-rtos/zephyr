/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Two emulated UARTs joined by an emulated link. One supports the interrupt-driven API only and
 * the other the asynchronous API only, so that what one sends with its API is what the other
 * receives with its own.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define LINK_TIMEOUT K_SECONDS(1)

static const struct device *const irq_dev = DEVICE_DT_GET(DT_NODELABEL(euart_link_irq));
static const struct device *const async_dev = DEVICE_DT_GET(DT_NODELABEL(euart_link_async));

struct uart_emul_link_fixture {
	struct k_sem rx_done;
	uint8_t rx[16];
	size_t rx_len;
	size_t rx_expected;
};

static void *uart_emul_link_setup(void)
{
	static struct uart_emul_link_fixture fixture;

	k_sem_init(&fixture.rx_done, 0, 1);

	return &fixture;
}

static void uart_emul_link_before(void *f)
{
	struct uart_emul_link_fixture *fixture = f;

	k_sem_reset(&fixture->rx_done);
	fixture->rx_len = 0;
	fixture->rx_expected = 0;
}

static void uart_emul_link_after(void *f)
{
	unsigned char c;

	ARG_UNUSED(f);

	/* Neither side keeps receiving, nor what it did not read */
	uart_irq_rx_disable(irq_dev);
	(void)uart_rx_disable(async_dev);

	while (uart_poll_in(irq_dev, &c) == 0) {
	}

	while (uart_poll_in(async_dev, &c) == 0) {
	}
}

static void irq_cb(const struct device *dev, void *user_data)
{
	struct uart_emul_link_fixture *fixture = user_data;

	uart_irq_update(dev);

	while (uart_irq_rx_ready(dev) > 0 && fixture->rx_len < sizeof(fixture->rx)) {
		int len = uart_fifo_read(dev, &fixture->rx[fixture->rx_len],
					 sizeof(fixture->rx) - fixture->rx_len);

		if (len <= 0) {
			break;
		}

		fixture->rx_len += len;
	}

	if (fixture->rx_len >= fixture->rx_expected) {
		k_sem_give(&fixture->rx_done);
	}
}

static void async_cb(const struct device *dev, struct uart_event *evt, void *user_data)
{
	struct uart_emul_link_fixture *fixture = user_data;

	ARG_UNUSED(dev);

	if (evt->type != UART_RX_RDY) {
		return;
	}

	/* Received into the buffer of the fixture */
	fixture->rx_len = evt->data.rx.offset + evt->data.rx.len;
	if (fixture->rx_len >= fixture->rx_expected) {
		k_sem_give(&fixture->rx_done);
	}
}

ZTEST_F(uart_emul_link, test_polling)
{
	const struct device *const devs[] = {irq_dev, async_dev};

	ARG_UNUSED(fixture);

	/* Every emulated UART supports polling, whatever else it supports */
	for (size_t i = 0; i < ARRAY_SIZE(devs); i++) {
		const struct device *sender = devs[i];
		const struct device *receiver = devs[1 - i];
		unsigned char c = 0U;

		zassert_equal(uart_poll_in(receiver, &c), -1);

		uart_poll_out(sender, 'a' + i);
		zassert_ok(uart_poll_in(receiver, &c));
		zexpect_equal(c, 'a' + i);

		/* One byte, and none comes back */
		zexpect_equal(uart_poll_in(receiver, &c), -1);
		zexpect_equal(uart_poll_in(sender, &c), -1);
	}
}

ZTEST_F(uart_emul_link, test_interrupt_driven_to_async)
{
	static const uint8_t msg[] = "to async";
	size_t sent = 0;

	Z_TEST_SKIP_IFNDEF(CONFIG_UART_INTERRUPT_DRIVEN);
	Z_TEST_SKIP_IFNDEF(CONFIG_UART_ASYNC_API);

	fixture->rx_expected = sizeof(msg);
	zassert_ok(uart_callback_set(async_dev, async_cb, fixture));
	zassert_ok(uart_rx_enable(async_dev, fixture->rx, sizeof(fixture->rx), USEC_PER_MSEC));

	/* The FIFO takes what the latch buffer holds at a time */
	while (sent < sizeof(msg)) {
		int len = uart_fifo_fill(irq_dev, &msg[sent], sizeof(msg) - sent);

		zassert_true(len > 0, "FIFO fill returned %d", len);
		sent += len;
	}

	zassert_ok(k_sem_take(&fixture->rx_done, LINK_TIMEOUT));
	zexpect_equal(fixture->rx_len, sizeof(msg));
	zexpect_mem_equal(fixture->rx, msg, sizeof(msg));
}

ZTEST_F(uart_emul_link, test_async_to_interrupt_driven)
{
	static const uint8_t msg[] = "to interrupts";

	Z_TEST_SKIP_IFNDEF(CONFIG_UART_INTERRUPT_DRIVEN);
	Z_TEST_SKIP_IFNDEF(CONFIG_UART_ASYNC_API);

	fixture->rx_expected = sizeof(msg);
	zassert_ok(uart_irq_callback_user_data_set(irq_dev, irq_cb, fixture));
	uart_irq_rx_enable(irq_dev);

	zassert_ok(uart_callback_set(async_dev, async_cb, fixture));
	zassert_ok(uart_tx(async_dev, msg, sizeof(msg), SYS_FOREVER_US));

	zassert_ok(k_sem_take(&fixture->rx_done, LINK_TIMEOUT));
	zexpect_equal(fixture->rx_len, sizeof(msg));
	zexpect_mem_equal(fixture->rx, msg, sizeof(msg));
}

ZTEST_SUITE(uart_emul_link, NULL, uart_emul_link_setup, uart_emul_link_before, uart_emul_link_after,
	    NULL);
