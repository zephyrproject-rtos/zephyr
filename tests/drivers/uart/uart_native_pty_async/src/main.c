/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define TX_TIMEOUT K_MSEC(100)

static const struct device *const uart_dev = DEVICE_DT_GET(DT_NODELABEL(uart1));

static const uint8_t tx_buf[] = "native_pty";

static K_SEM_DEFINE(tx_evt_sem, 0, 1);
static K_SEM_DEFINE(rx_disabled_sem, 0, 1);
static struct uart_event last_evt;

/* Set to have the TX_DONE callback start reception, as half-duplex protocols do */
static uint8_t *rx_on_tx_done_buf;
static int rx_on_tx_done_ret;

static void uart_cb(const struct device *dev, struct uart_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);

	if ((evt->type == UART_TX_DONE) && (rx_on_tx_done_buf != NULL)) {
		rx_on_tx_done_ret = uart_rx_enable(dev, rx_on_tx_done_buf, 16, SYS_FOREVER_US);
	}

	if ((evt->type == UART_TX_DONE) || (evt->type == UART_TX_ABORTED)) {
		last_evt = *evt;
		k_sem_give(&tx_evt_sem);
	} else if (evt->type == UART_RX_DISABLED) {
		k_sem_give(&rx_disabled_sem);
	}
}

static void *setup(void)
{
	zassert_true(device_is_ready(uart_dev), "UART device not ready");
	zassert_ok(uart_callback_set(uart_dev, uart_cb, NULL));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_reset(&tx_evt_sem);
	k_sem_reset(&rx_disabled_sem);
	memset(&last_evt, 0, sizeof(last_evt));
	rx_on_tx_done_buf = NULL;
}

ZTEST(uart_native_pty_async, test_tx_done)
{
	zassert_ok(uart_tx(uart_dev, tx_buf, sizeof(tx_buf), SYS_FOREVER_US));
	zassert_ok(k_sem_take(&tx_evt_sem, TX_TIMEOUT), "No TX event");

	zassert_equal(last_evt.type, UART_TX_DONE);
	zassert_equal_ptr(last_evt.data.tx.buf, tx_buf);
	zassert_equal(last_evt.data.tx.len, sizeof(tx_buf));
}

ZTEST(uart_native_pty_async, test_tx_busy)
{
	zassert_ok(uart_tx(uart_dev, tx_buf, sizeof(tx_buf), SYS_FOREVER_US));
	zassert_equal(uart_tx(uart_dev, tx_buf, sizeof(tx_buf), SYS_FOREVER_US), -EBUSY);
	zassert_ok(k_sem_take(&tx_evt_sem, TX_TIMEOUT), "No TX event");

	/* The driver accepts a new transfer once the previous one is done */
	zassert_ok(uart_tx(uart_dev, tx_buf, sizeof(tx_buf), SYS_FOREVER_US));
	zassert_ok(k_sem_take(&tx_evt_sem, TX_TIMEOUT), "No TX event");
}

ZTEST(uart_native_pty_async, test_tx_abort)
{
	zassert_ok(uart_tx(uart_dev, tx_buf, sizeof(tx_buf), SYS_FOREVER_US));
	zassert_ok(uart_tx_abort(uart_dev));
	zassert_ok(k_sem_take(&tx_evt_sem, TX_TIMEOUT), "No TX event");
	zassert_equal(last_evt.type, UART_TX_ABORTED);
	zassert_equal_ptr(last_evt.data.tx.buf, tx_buf);
	zassert_equal(last_evt.data.tx.len, 0);

	/* Nothing in flight */
	zassert_equal(uart_tx_abort(uart_dev), -EFAULT);

	/* The aborted transfer must not complete later */
	zassert_equal(k_sem_take(&tx_evt_sem, TX_TIMEOUT), -EAGAIN);
}

/* TX completes in interrupt context, where the callback may start reception */
ZTEST(uart_native_pty_async, test_rx_enable_from_tx_done)
{
	static uint8_t rx_buf[16];

	rx_on_tx_done_buf = rx_buf;
	rx_on_tx_done_ret = -EINVAL;
	zassert_ok(uart_tx(uart_dev, tx_buf, sizeof(tx_buf), SYS_FOREVER_US));
	zassert_ok(k_sem_take(&tx_evt_sem, TX_TIMEOUT), "No TX event");
	zassert_ok(rx_on_tx_done_ret, "uart_rx_enable() from TX_DONE failed");
	zassert_equal(uart_rx_enable(uart_dev, rx_buf, sizeof(rx_buf), SYS_FOREVER_US), -EBUSY);

	zassert_ok(uart_rx_disable(uart_dev));
	zassert_ok(k_sem_take(&rx_disabled_sem, TX_TIMEOUT), "No RX_DISABLED event");

	/* Reception can start again once disabled */
	zassert_ok(uart_rx_enable(uart_dev, rx_buf, sizeof(rx_buf), SYS_FOREVER_US));
	zassert_ok(uart_rx_disable(uart_dev));
	zassert_ok(k_sem_take(&rx_disabled_sem, TX_TIMEOUT), "No RX_DISABLED event");
}

/*
 * A common pattern is to start a transfer and block until its completion
 * event. Doing so from the system work queue must not prevent the driver from
 * completing the transfer.
 */
static K_SEM_DEFINE(work_done_sem, 0, 1);
static int work_tx_ret;
static int work_wait_ret;

static void tx_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	work_tx_ret = uart_tx(uart_dev, tx_buf, sizeof(tx_buf), SYS_FOREVER_US);
	if (work_tx_ret == 0) {
		work_wait_ret = k_sem_take(&tx_evt_sem, TX_TIMEOUT);
	}
	k_sem_give(&work_done_sem);
}

static K_WORK_DEFINE(tx_work, tx_work_handler);

ZTEST(uart_native_pty_async, test_tx_wait_in_system_workq)
{
	k_sem_reset(&work_done_sem);
	zassert_true(k_work_submit(&tx_work) >= 0);
	zassert_ok(k_sem_take(&work_done_sem, K_SECONDS(1)), "Work item did not finish");

	zassert_ok(work_tx_ret);
	zassert_ok(work_wait_ret, "TX completion blocked by the system work queue");
	zassert_equal(last_evt.type, UART_TX_DONE);
}

ZTEST_SUITE(uart_native_pty_async, NULL, setup, before, NULL, NULL);
