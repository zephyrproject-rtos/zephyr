/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

static const struct device *const irq_dev = DEVICE_DT_GET(DT_NODELABEL(euart_irq));
static const struct device *const async_dev = DEVICE_DT_GET(DT_NODELABEL(euart_async));
static const struct device *const poll_dev = DEVICE_DT_GET(DT_NODELABEL(euart_poll));

static void irq_cb(const struct device *dev, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
}

static K_SEM_DEFINE(async_disabled_sem, 0, 1);

static void async_cb(const struct device *dev, struct uart_event *evt, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	if (evt->type == UART_RX_DISABLED) {
		k_sem_give(&async_disabled_sem);
	}
}

ZTEST(uart_emul_modes, test_polling)
{
	const struct device *const devs[] = {irq_dev, async_dev, poll_dev};

	for (size_t i = 0; i < ARRAY_SIZE(devs); i++) {
		uint8_t c = 0U;

		uart_poll_out(devs[i], 'z');
		zassert_equal(uart_emul_get_tx_data(devs[i], &c, 1), 1);
		zassert_equal(c, 'z');
	}
}

ZTEST(uart_emul_modes, test_interrupt_driven)
{
	uint8_t c = 'z';

	Z_TEST_SKIP_IFNDEF(CONFIG_UART_INTERRUPT_DRIVEN);

	zassert_ok(uart_irq_callback_user_data_set(irq_dev, irq_cb, NULL));
	zassert_equal(uart_irq_callback_user_data_set(async_dev, irq_cb, NULL), -ENOSYS);
	zassert_equal(uart_irq_callback_user_data_set(poll_dev, irq_cb, NULL), -ENOSYS);
	zassert_equal(uart_fifo_fill(async_dev, &c, 1), -ENOSYS);
	zassert_equal(uart_fifo_fill(poll_dev, &c, 1), -ENOSYS);
}

ZTEST(uart_emul_modes, test_async)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_UART_ASYNC_API);

	zassert_ok(uart_callback_set(async_dev, async_cb, NULL));
	zassert_equal(uart_callback_set(irq_dev, async_cb, NULL), -ENOSYS);
	zassert_equal(uart_callback_set(poll_dev, async_cb, NULL), -ENOSYS);
}

ZTEST(uart_emul_modes, test_async_rapid_reenable_disable)
{
	static uint8_t rx_buf[16];

	Z_TEST_SKIP_IFNDEF(CONFIG_UART_ASYNC_API);

	k_sem_reset(&async_disabled_sem);
	zassert_ok(uart_callback_set(async_dev, async_cb, NULL));

	for (int i = 0; i < 3; i++) {
		zassert_ok(uart_rx_enable(async_dev, rx_buf, sizeof(rx_buf), SYS_FOREVER_US));
		zassert_ok(uart_rx_disable(async_dev));
		zassert_ok(k_sem_take(&async_disabled_sem, K_SECONDS(1)));
	}
}

ZTEST(uart_emul_modes, test_async_disable_busy_and_duplicate)
{
	static uint8_t rx_buf[16];
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_UART_ASYNC_API);

	k_sem_reset(&async_disabled_sem);
	zassert_ok(uart_callback_set(async_dev, async_cb, NULL));

	zassert_ok(uart_rx_enable(async_dev, rx_buf, sizeof(rx_buf), SYS_FOREVER_US));
	zassert_ok(uart_rx_disable(async_dev));

	/* Disabling again or re-enabling while stopping is in flight must not
	 * re-queue rx_disable_work or start a new session until UART_RX_DISABLED.
	 */
	zassert_equal(uart_rx_disable(async_dev), -EFAULT);

	ret = uart_rx_enable(async_dev, rx_buf, sizeof(rx_buf), SYS_FOREVER_US);
	if (ret == -EBUSY) {
		zassert_ok(k_sem_take(&async_disabled_sem, K_SECONDS(1)));
		zassert_ok(uart_rx_enable(async_dev, rx_buf, sizeof(rx_buf), SYS_FOREVER_US));
	} else {
		zassert_ok(ret);
		zassert_ok(k_sem_take(&async_disabled_sem, K_SECONDS(1)));
	}

	zassert_ok(uart_rx_disable(async_dev));
	zassert_ok(k_sem_take(&async_disabled_sem, K_SECONDS(1)));
}

ZTEST_SUITE(uart_emul_modes, NULL, NULL, NULL, NULL, NULL);
