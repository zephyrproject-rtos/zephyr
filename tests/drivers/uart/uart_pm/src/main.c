/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/uart.h>
#include <zephyr/device.h>
#include <zephyr/devicetree/dma.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define UART_NODE DT_NODELABEL(dut)
#define DISABLED_RX DT_PROP_OR(UART_NODE, disable_rx, 0)
#define UART_PM_TIMEOUT_US (100 * USEC_PER_MSEC)
#define MCUX_ASYNC_DUT \
	(DT_NODE_HAS_COMPAT(UART_NODE, nxp_lpuart) && IS_ENABLED(CONFIG_UART_ASYNC_API))

#if MCUX_ASYNC_DUT
BUILD_ASSERT(!DT_SAME_NODE(UART_NODE, DT_CHOSEN(zephyr_console)),
	     "The UART under test must not be the console");
BUILD_ASSERT(DT_DMAS_HAS_NAME(UART_NODE, rx) && DT_DMAS_HAS_NAME(UART_NODE, tx),
	     "Async UART PM requires RX and TX DMA channels");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_DMAS_CTLR_BY_NAME(UART_NODE, rx)) &&
	     DT_NODE_HAS_STATUS_OKAY(DT_DMAS_CTLR_BY_NAME(UART_NODE, tx)),
	     "The UART DMA controllers must be enabled");
#endif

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

static void poll_out_verify(const struct device *dev, unsigned char out, bool is_async)
{
	unsigned char in;
	int err;

	uart_poll_out(dev, out);
	if (DISABLED_RX || is_async) {
		return;
	}

	zassert_true(WAIT_FOR((err = uart_poll_in(dev, &in)) != -1, 5 * USEC_PER_MSEC,
			     k_busy_wait(10)),
		     "Timed out waiting for loopback data");
	zassert_ok(err, "Unexpected err: %d", err);
	zassert_equal(in, out);
	zassert_equal(uart_poll_in(dev, &in), -1);
}

static void polling_verify(const struct device *dev, bool is_async)
{
	static const unsigned char outs[] = "abc";
	unsigned char c;

	if (!DISABLED_RX && !is_async) {
		zassert_equal(uart_poll_in(dev, &c), -1);
	}

	for (size_t i = 0; i < ARRAY_SIZE(outs); i++) {
		poll_out_verify(dev, outs[i], is_async);
	}
}

struct async_events {
	atomic_t tx_result;
	atomic_t rx_count;
	atomic_t rx_disabled;
};

static void async_callback(const struct device *dev, struct uart_event *evt, void *ctx)
{
	struct async_events *events = ctx;

	switch (evt->type) {
	case UART_TX_DONE:
		atomic_set(&events->tx_result, evt->data.tx.len);
		break;
	case UART_TX_ABORTED:
		atomic_set(&events->tx_result, -ECANCELED);
		break;
	case UART_RX_RDY:
		atomic_add(&events->rx_count, evt->data.rx.len);
		break;
	case UART_RX_DISABLED:
		atomic_set(&events->rx_disabled, 1);
		break;
	default:
		break;
	}
}

static bool async_verify(const struct device *dev, bool suspend_during_tx)
{
	static struct async_events events;
	static uint8_t txbuf[] = "test";
	static uint8_t pm_txbuf[] = "UART PM suspend during TX";
	static uint8_t rxbuf[sizeof(pm_txbuf) + 1];
	const uint8_t *tx = suspend_during_tx ? pm_txbuf : txbuf;
	size_t len = suspend_during_tx ? sizeof(pm_txbuf) : sizeof(txbuf);
	int err;

	atomic_clear(&events.tx_result);
	atomic_clear(&events.rx_count);
	atomic_clear(&events.rx_disabled);

	err = uart_callback_set(dev, async_callback, &events);
	if (err == -ENOTSUP && !MCUX_ASYNC_DUT) {
		return false;
	}

	zassert_equal(err, 0, "Unexpected err: %d", err);

	/* Wait a bit to ensure that polling transfer is already finished otherwise
	 * receiver might be enabled when there is an ongoing transfer and bytes
	 * will get corrupted.
	 */
	k_busy_wait(1000);

	if (!DISABLED_RX) {
		memset(rxbuf, 0, sizeof(rxbuf));
		err = uart_rx_enable(dev, rxbuf, sizeof(rxbuf), 1 * USEC_PER_MSEC);
		zassert_equal(err, 0, "Unexpected err: %d", err);

		if (MCUX_ASYNC_DUT && suspend_during_tx) {
			err = pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND);
			zassert_equal(err, -EBUSY, "Active RX DMA did not veto device suspend");
			state_verify(dev, PM_DEVICE_STATE_ACTIVE);
		}
	}

	zassert_ok(uart_tx(dev, tx, len, 10 * USEC_PER_MSEC));

	if (suspend_during_tx) {
		zassert_equal(atomic_get(&events.tx_result), 0, "TX ended before suspend request");
		if (try_suspend(dev)) {
			resume(dev);
		}
	}

	zassert_true(WAIT_FOR(atomic_get(&events.tx_result) != 0, UART_PM_TIMEOUT_US, k_msleep(1)),
		     "Timed out waiting for TX completion");
	zassert_equal(atomic_get(&events.tx_result), (atomic_val_t)len, "TX did not complete");

	if (!DISABLED_RX) {
		/* Any remaining RX data may be reported by uart_rx_disable(). */
		(void)WAIT_FOR(atomic_get(&events.rx_count) >= (atomic_val_t)len,
			       10 * USEC_PER_MSEC, k_msleep(1));
		err = uart_rx_disable(dev);
		zassert_true(err == 0 || err == -EFAULT, "RX disable failed: %d", err);
		zassert_true(WAIT_FOR(atomic_get(&events.rx_disabled), UART_PM_TIMEOUT_US,
				     k_msleep(1)),
			     "Timed out waiting for RX disable");
		zassert_equal(atomic_get(&events.rx_count), (atomic_val_t)len);
		zassert_mem_equal(tx, rxbuf, len);
	}

	zassert_ok(uart_callback_set(dev, NULL, NULL));
	return true;
}

static void communication_verify(const struct device *dev)
{
	bool is_async = async_verify(dev, false);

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
	is_async = async_verify(dev, false);
	polling_verify(dev, is_async);
	suspend_and_resume(dev);
	communication_verify(dev);
}

ZTEST(uart_pm, test_uart_pm_suspend_during_transfer)
{
	const struct device *dev = DEVICE_DT_GET(UART_NODE);

	zassert_true(device_is_ready(dev), "uart device is not ready");
	state_verify(dev, PM_DEVICE_STATE_ACTIVE);

	if (async_verify(dev, true)) {
		suspend_and_resume(dev);
		communication_verify(dev);
		return;
	}

	/* Pause the polling stream at a byte boundary before sending more data. */
	poll_out_verify(dev, 'a', false);
	suspend_and_resume(dev);
	poll_out_verify(dev, 'b', false);
}

void *uart_pm_setup(void)
{
	if (DISABLED_RX) {
		PRINT("RX is disabled\n");
	}

	return NULL;
}

ZTEST_SUITE(uart_pm, NULL, uart_pm_setup, NULL, NULL, NULL);
