/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/pmci/mctp/mctp_uart.h>
#include <zephyr/ztest.h>
#include <libmctp.h>

#define LOCAL_EID  10
#define REMOTE_EID 20

/*
 * Fake UART whose transfers complete before uart_tx() returns. On hardware, this is what
 * happens when the transfer is short, or the caller is preempted right after uart_tx()
 * returns: UART_TX_DONE is raised before the binding starts waiting for it.
 */
static uart_callback_t fake_cb;
static void *fake_user_data;
static enum uart_event_type fake_tx_evt;

static int fake_callback_set(const struct device *dev, uart_callback_t cb, void *user_data)
{
	fake_cb = cb;
	fake_user_data = user_data;

	return 0;
}

static int fake_tx(const struct device *dev, const uint8_t *buf, size_t len, int32_t timeout)
{
	struct uart_event evt = {
		.type = fake_tx_evt,
		.data.tx = {.buf = buf, .len = (fake_tx_evt == UART_TX_DONE) ? len : 0},
	};

	fake_cb(dev, &evt, fake_user_data);

	return 0;
}

static int fake_rx_enable(const struct device *dev, uint8_t *buf, size_t len, int32_t timeout)
{
	return 0;
}

static DEVICE_API(uart, fake_uart_api) = {
	.callback_set = fake_callback_set,
	.tx = fake_tx,
	.rx_enable = fake_rx_enable,
};

DEVICE_DEFINE(fake_uart, "fake_uart", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &fake_uart_api);

MCTP_UART_DT_DEFINE(mctp_ep, DEVICE_GET(fake_uart));

static struct mctp *mctp_ctx;

K_THREAD_STACK_DEFINE(sender_stack, 4096);
static struct k_thread sender_thread;
static int sender_ret;

static void sender(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	sender_ret = mctp_message_tx(mctp_ctx, REMOTE_EID, false, 0, "hello", sizeof("hello"));
}

/*
 * Send from a separate thread so that a lost completion fails the test instead of hanging it.
 * The thread is preemptible, like most application threads.
 */
static int send_message(void)
{
	sender_ret = INT_MAX;
	k_thread_create(&sender_thread, sender_stack, K_THREAD_STACK_SIZEOF(sender_stack), sender,
			NULL, NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	if (k_thread_join(&sender_thread, K_SECONDS(1)) != 0) {
		k_thread_abort(&sender_thread);
		ztest_test_fail();
	}

	return sender_ret;
}

static void *setup(void)
{
	mctp_ctx = mctp_init();
	zassert_not_null(mctp_ctx);
	zassert_ok(mctp_register_bus(mctp_ctx, &mctp_ep.binding, LOCAL_EID));

	return NULL;
}

ZTEST(mctp_uart_tx_done, test_tx_done_before_wait)
{
	fake_tx_evt = UART_TX_DONE;
	zassert_ok(send_message());
	zassert_ok(mctp_ep.tx_res);

	/* And again, to check no stale completion is left behind */
	zassert_ok(send_message());
	zassert_ok(mctp_ep.tx_res);
}

ZTEST(mctp_uart_tx_done, test_tx_aborted_before_wait)
{
	fake_tx_evt = UART_TX_ABORTED;

	/* libmctp drops the packet on a binding error, so the error is not returned here */
	(void)send_message();
	zassert_equal(mctp_ep.tx_res, -EIO);
}

ZTEST_SUITE(mctp_uart_tx_done, NULL, setup, NULL, NULL, NULL);
