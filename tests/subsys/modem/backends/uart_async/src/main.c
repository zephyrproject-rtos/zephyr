/*
 * Copyright (c) 2026 Chengzhi Zhou
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/modem/backend/uart.h>
#include <zephyr/sys/atomic.h>

struct fake_uart_data {
	uart_callback_t cb;
	void *user_data;
	uint8_t *rx_bufs[2];
	size_t rx_buf_count;
	bool rx_enabled;
	bool tx_active;
};

static struct fake_uart_data fake_uart_ctx;

static int fake_uart_callback_set(const struct device *dev,
				  uart_callback_t callback, void *user_data)
{
	struct fake_uart_data *data = dev->data;

	data->cb = callback;
	data->user_data = user_data;
	return 0;
}

static int fake_uart_tx(const struct device *dev, const uint8_t *buf,
			size_t len, int32_t timeout)
{
	struct fake_uart_data *data = dev->data;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);
	ARG_UNUSED(timeout);

	if (data->tx_active) {
		return -EBUSY;
	}

	data->tx_active = true;
	return 0;
}

static int fake_uart_tx_abort(const struct device *dev)
{
	struct fake_uart_data *data = dev->data;
	struct uart_event evt = {
		.type = UART_TX_ABORTED,
	};

	if (!data->tx_active) {
		return -EFAULT;
	}

	data->tx_active = false;
	if (data->cb != NULL) {
		data->cb(dev, &evt, data->user_data);
	}

	return 0;
}

static int fake_uart_rx_enable(const struct device *dev, uint8_t *buf,
			       size_t len, int32_t timeout)
{
	struct fake_uart_data *data = dev->data;
	struct uart_event req_evt = {
		.type = UART_RX_BUF_REQUEST,
	};

	ARG_UNUSED(len);
	ARG_UNUSED(timeout);

	if (data->rx_enabled) {
		return -EBUSY;
	}

	data->rx_enabled = true;
	data->rx_bufs[0] = buf;
	data->rx_bufs[1] = NULL;
	data->rx_buf_count = 1;

	if (data->cb != NULL) {
		data->cb(dev, &req_evt, data->user_data);
	}

	return 0;
}

static int fake_uart_rx_buf_rsp(const struct device *dev, uint8_t *buf,
				size_t len)
{
	struct fake_uart_data *data = dev->data;

	ARG_UNUSED(len);

	if (!data->rx_enabled || data->rx_buf_count >= 2) {
		return -EACCES;
	}

	data->rx_bufs[data->rx_buf_count++] = buf;
	return 0;
}

static void fake_uart_release_rx_and_disable(const struct device *dev)
{
	struct fake_uart_data *data = dev->data;

	data->rx_enabled = false;

	for (size_t i = 0; i < data->rx_buf_count; i++) {
		struct uart_event rel_evt = {
			.type = UART_RX_BUF_RELEASED,
			.data.rx_buf.buf = data->rx_bufs[i],
		};

		data->rx_bufs[i] = NULL;
		if (data->cb != NULL) {
			data->cb(dev, &rel_evt, data->user_data);
		}
	}
	data->rx_buf_count = 0;

	if (data->cb != NULL) {
		struct uart_event dis_evt = {
			.type = UART_RX_DISABLED,
		};

		data->cb(dev, &dis_evt, data->user_data);
	}
}

static int fake_uart_rx_disable(const struct device *dev)
{
	struct fake_uart_data *data = dev->data;

	if (!data->rx_enabled) {
		return -EFAULT;
	}

	fake_uart_release_rx_and_disable(dev);
	return 0;
}

static void fake_uart_trigger_rx_error(const struct device *dev)
{
	struct fake_uart_data *data = dev->data;
	struct uart_event stop_evt = {
		.type = UART_RX_STOPPED,
		.data.rx_stop.reason = UART_ERROR_FRAMING,
	};

	zassert_true(data->rx_enabled, "RX must be enabled before error");

	if (data->cb != NULL) {
		data->cb(dev, &stop_evt, data->user_data);
	}

	fake_uart_release_rx_and_disable(dev);
}

static int fake_uart_pm_action(const struct device *dev,
			       enum pm_device_action action)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(action);
	return 0;
}

static DEVICE_API(uart, fake_uart_api) = {
	.callback_set = fake_uart_callback_set,
	.tx = fake_uart_tx,
	.tx_abort = fake_uart_tx_abort,
	.rx_enable = fake_uart_rx_enable,
	.rx_buf_rsp = fake_uart_rx_buf_rsp,
	.rx_disable = fake_uart_rx_disable,
};

PM_DEVICE_DEFINE(fake_async_uart, fake_uart_pm_action);

DEVICE_DEFINE(fake_async_uart, "fake_async_uart", NULL,
	      PM_DEVICE_GET(fake_async_uart), &fake_uart_ctx, NULL,
	      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &fake_uart_api);

struct fake_gpio_data {
	struct gpio_driver_data common;
	gpio_port_value_t state;
};

static const struct gpio_driver_config fake_gpio_cfg = {
	.port_pin_mask = BIT(0),
};

static struct fake_gpio_data fake_gpio_ctx;

static int fake_gpio_port_set_bits_raw(const struct device *port,
				       gpio_port_pins_t pins)
{
	struct fake_gpio_data *data = port->data;

	data->state |= pins;
	return 0;
}

static int fake_gpio_port_clear_bits_raw(const struct device *port,
					 gpio_port_pins_t pins)
{
	struct fake_gpio_data *data = port->data;

	data->state &= ~pins;
	return 0;
}

static DEVICE_API(gpio, fake_gpio_api) = {
	.port_set_bits_raw = fake_gpio_port_set_bits_raw,
	.port_clear_bits_raw = fake_gpio_port_clear_bits_raw,
};

DEVICE_DEFINE(fake_dtr_gpio, "fake_dtr_gpio", NULL, NULL,
	      &fake_gpio_ctx, &fake_gpio_cfg, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &fake_gpio_api);

static const struct gpio_dt_spec fake_dtr_spec = {
	.port = DEVICE_GET(fake_dtr_gpio),
	.pin = 0,
	.dt_flags = GPIO_ACTIVE_HIGH,
};

static bool fake_dtr_is_asserted(void)
{
	return (fake_gpio_ctx.state & BIT(0)) != 0;
}

static const struct device *const fake_uart_dev = DEVICE_GET(fake_async_uart);
static struct modem_backend_uart uart_backend;
static struct modem_pipe *pipe;
static uint8_t rx_buf[128];
static uint8_t tx_buf[64];

static K_SEM_DEFINE(closed_sem, 0, 10);
static atomic_t closed_event_count;

static void pipe_cb(struct modem_pipe *p, enum modem_pipe_event event,
		    void *user_data)
{
	ARG_UNUSED(p);
	ARG_UNUSED(user_data);

	if (event == MODEM_PIPE_EVENT_CLOSED) {
		atomic_inc(&closed_event_count);
		k_sem_give(&closed_sem);
	}
}

static void *test_setup(void)
{
	const struct modem_backend_uart_config cfg = {
		.uart = fake_uart_dev,
		.dtr_gpio = &fake_dtr_spec,
		.receive_buf = rx_buf,
		.receive_buf_size = sizeof(rx_buf),
		.transmit_buf = tx_buf,
		.transmit_buf_size = sizeof(tx_buf),
	};

	zassert_ok(pm_device_runtime_enable(fake_uart_dev),
		   "Failed to enable runtime PM");

	pipe = modem_backend_uart_init(&uart_backend, &cfg);
	zassert_not_null(pipe, "Failed to init modem_backend_uart");

	return NULL;
}

static void test_before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_reset(&closed_sem);
	atomic_set(&closed_event_count, 0);
	modem_pipe_attach(pipe, pipe_cb, NULL);
}

static void test_after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)modem_pipe_close(pipe, K_SECONDS(1));
	modem_pipe_release(pipe);
}

ZTEST(modem_backend_uart_async, test_rx_error_releases_pm_and_reopen)
{
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 0,
		      "Initial PM usage should be 0");

	zassert_ok(modem_pipe_open(pipe, K_SECONDS(1)), "Initial open failed");
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 1,
		      "PM usage should be 1 after open");
	zassert_true(fake_dtr_is_asserted(), "DTR should be asserted after open");

	/* Simulate a line error that stops UART RX */
	fake_uart_trigger_rx_error(fake_uart_dev);

	zassert_ok(k_sem_take(&closed_sem, K_SECONDS(1)),
		   "Did not receive CLOSED event after RX error");

	/* PM reference and DTR must be released when backend reports closed */
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 0,
		      "PM usage leaked after RX error stop (got %d)",
		      pm_device_runtime_usage(fake_uart_dev));
	zassert_false(fake_dtr_is_asserted(),
		      "DTR should be deasserted after RX error stop");

	zassert_ok(modem_pipe_close(pipe, K_SECONDS(1)),
		   "close() after RX error failed");
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 0,
		      "PM usage should remain 0 after close()");

	/* Reopen must take a single PM reference, not leak to 2 */
	zassert_ok(modem_pipe_open(pipe, K_SECONDS(1)), "Reopen failed");
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 1,
		      "PM usage should be 1 after reopen (got %d)",
		      pm_device_runtime_usage(fake_uart_dev));
	zassert_true(fake_dtr_is_asserted(), "DTR should be asserted after reopen");

	zassert_ok(modem_pipe_close(pipe, K_SECONDS(1)), "Final close failed");
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 0,
		      "PM usage should be 0 after final close");
	zassert_false(fake_dtr_is_asserted(),
		      "DTR should be deasserted after final close");
}

ZTEST(modem_backend_uart_async, test_rx_error_during_tx_then_close)
{
	const uint8_t payload[] = "AT\r\n";
	int ret;

	zassert_ok(modem_pipe_open(pipe, K_SECONDS(1)), "Open failed");
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 1,
		      "PM usage should be 1 after open");

	ret = modem_pipe_transmit(pipe, payload, sizeof(payload) - 1);
	zassert_equal(ret, sizeof(payload) - 1, "Transmit failed (%d)", ret);

	/* RX stops due to error while TX is still active */
	fake_uart_trigger_rx_error(fake_uart_dev);

	/* Explicit close aborts TX while RX is already disabled (-EFAULT) */
	zassert_ok(modem_pipe_close(pipe, K_SECONDS(1)),
		   "close() timed out or failed when RX was already stopped");
	zassert_ok(k_sem_take(&closed_sem, K_SECONDS(1)),
		   "Did not receive CLOSED event");
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 0,
		      "PM usage should be 0 after close");
}

ZTEST(modem_backend_uart_async, test_normal_open_close_notifies_once)
{
	zassert_ok(modem_pipe_open(pipe, K_SECONDS(1)), "Open failed");
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 1,
		      "PM usage should be 1 after open");

	zassert_ok(modem_pipe_close(pipe, K_SECONDS(1)), "Close failed");
	zassert_ok(k_sem_take(&closed_sem, K_SECONDS(1)),
		   "Did not receive CLOSED event");

	/* Allow workqueue to settle and verify no duplicate CLOSED events */
	k_sleep(K_MSEC(20));
	zassert_equal(atomic_get(&closed_event_count), 1,
		      "Expected exactly one CLOSED notification, got %ld",
		      atomic_get(&closed_event_count));
	zassert_equal(pm_device_runtime_usage(fake_uart_dev), 0,
		      "PM usage should be 0 after close");
}

ZTEST_SUITE(modem_backend_uart_async, NULL, test_setup, test_before,
	    test_after, NULL);
