/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/uart.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define UART_NODE DT_NODELABEL(dut)
#define DISABLED_RX DT_PROP_OR(UART_NODE, disable_rx, 0)
#define UART_PM_TIMEOUT_US (100 * USEC_PER_MSEC)

#define state_verify(dev, exp_state) do {\
	enum pm_device_state power_state; \
	int error = pm_device_state_get(dev, &power_state); \
	zassert_equal(error, 0, "Unexpected err: %d", error); \
	zassert_equal(power_state, exp_state); \
} while (0)

static bool try_suspend(const struct device *dev)
{
	int err = pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND);

	if (err == -EBUSY || err == -EAGAIN) {
		state_verify(dev, PM_DEVICE_STATE_ACTIVE);
		return false;
	}

	zassert_ok(err, "Suspend failed: %d", err);
	state_verify(dev, PM_DEVICE_STATE_SUSPENDED);
	return true;
}

static void resume(const struct device *dev)
{
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME));
	state_verify(dev, PM_DEVICE_STATE_ACTIVE);
}

static void suspend_and_resume(const struct device *dev)
{
	zassert_true(WAIT_FOR(try_suspend(dev), UART_PM_TIMEOUT_US, k_msleep(1)),
		     "UART remained busy");
	resume(dev);
}

static void polling_verify(const struct device *dev, bool is_async)
{
	char c;
	char outs[] = "abc";
	int err;

	if (DISABLED_RX || is_async) {
		/* If no RX pin just run few poll outs to check that it does
		 * not hang.
		 */
		for (int i = 0; i < ARRAY_SIZE(outs); i++) {
			uart_poll_out(dev, outs[i]);
		}

		return;
	}

	err = uart_poll_in(dev, &c);
	zassert_equal(err, -1);

	for (int i = 0; i < ARRAY_SIZE(outs); i++) {
		uart_poll_out(dev, outs[i]);
		/* We need to wait until receiver gets the data. Receiver may have
		 * RX timeout so data is not received instantly.
		 */
		k_busy_wait(5000);

		err = uart_poll_in(dev, &c);
		zassert_equal(err, 0, "Unexpected err: %d", err);
		zassert_equal(c, outs[i]);

		err = uart_poll_in(dev, &c);
		zassert_equal(err, -1);
	}
}

static void async_callback(const struct device *dev, struct uart_event *evt, void *ctx)
{
	bool *done = ctx;

	switch (evt->type) {
	case UART_TX_DONE:
		*done = true;
		break;
	default:
		break;
	}
}

static bool async_verify(const struct device *dev)
{
	char txbuf[] = "test";
	uint8_t rxbuf[32] = { 0 };
	volatile bool tx_done = false;
	int err;

	err = uart_callback_set(dev, async_callback, (void *)&tx_done);
	if (err == -ENOTSUP) {
		return false;
	}

	zassert_equal(err, 0, "Unexpected err: %d", err);

	/* Wait a bit to ensure that polling transfer is already finished otherwise
	 * receiver might be enabled when there is an ongoing transfer and bytes
	 * will get corrupted.
	 */
	k_busy_wait(1000);

	if (!DISABLED_RX) {
		err = uart_rx_enable(dev, rxbuf, sizeof(rxbuf), 1 * USEC_PER_MSEC);
		zassert_equal(err, 0, "Unexpected err: %d", err);
	}

	err = uart_tx(dev, txbuf, sizeof(txbuf), 10 * USEC_PER_MSEC);
	zassert_equal(err, 0, "Unexpected err: %d", err);

	k_busy_wait(10000);

	if (!DISABLED_RX) {
		err = uart_rx_disable(dev);
		zassert_true((err == 0) || (err == -EFAULT));

		k_busy_wait(10000);

		err = memcmp(txbuf, rxbuf, sizeof(txbuf));
		zassert_equal(err, 0, "Unexpected err: %d", err);
	}

	zassert_true(tx_done);

	return true;
}

static void communication_verify(const struct device *dev)
{
	bool is_async = async_verify(dev);

	polling_verify(dev, is_async);
}

ZTEST(uart_pm, test_uart_pm_in_idle)
{
	const struct device *dev;

	dev = DEVICE_DT_GET(UART_NODE);
	zassert_true(device_is_ready(dev), "uart device is not ready");

	state_verify(dev, PM_DEVICE_STATE_ACTIVE);
	suspend_and_resume(dev);
	communication_verify(dev);
	suspend_and_resume(dev);
	communication_verify(dev);

	/* Let's give enough time for the last byte to be transmitted out */
	k_busy_wait(500);
}

ZTEST(uart_pm, test_uart_pm_poll_tx)
{
	const struct device *dev = DEVICE_DT_GET(UART_NODE);
	bool is_async;

	zassert_true(device_is_ready(dev), "uart device is not ready");

	state_verify(dev, PM_DEVICE_STATE_ACTIVE);
	is_async = async_verify(dev);
	polling_verify(dev, is_async);
	suspend_and_resume(dev);
	communication_verify(dev);
}

static void work_handler(struct k_work *work)
{
	const struct device *dev = DEVICE_DT_GET(UART_NODE);

	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND));
	state_verify(dev, PM_DEVICE_STATE_SUSPENDED);
}

/* Test going into low power state after interrupting poll out. Use various
 * delays to test interruption at multiple places.
 */
ZTEST(uart_pm, test_uart_pm_poll_tx_interrupted)
{
	static struct k_work_delayable dwork;
	static struct k_work_sync sync;
	const struct device *dev;
	char str[] = "test";

	dev = DEVICE_DT_GET(UART_NODE);
	zassert_true(device_is_ready(dev), "uart device is not ready");

	k_work_init_delayable(&dwork, work_handler);

	for (int i = 1; i < 100; i++) {
		k_work_schedule(&dwork, K_USEC(i * 10));

		for (int j = 0; j < sizeof(str); j++) {
			uart_poll_out(dev, str[j]);
		}

		k_work_flush_delayable(&dwork, &sync);

		zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME));
		state_verify(dev, PM_DEVICE_STATE_ACTIVE);

		communication_verify(dev);
	}
}

void *uart_pm_setup(void)
{
	if (DISABLED_RX) {
		PRINT("RX is disabled\n");
	}

	return NULL;
}

ZTEST_SUITE(uart_pm, NULL, uart_pm_setup, NULL, NULL, NULL);
