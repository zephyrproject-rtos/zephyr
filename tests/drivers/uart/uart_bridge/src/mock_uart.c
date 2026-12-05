/*
 * Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>

#include "mock_uart.h"

#define DT_DRV_COMPAT vnd_mock_uart

struct mock_uart_data {
	uart_irq_callback_user_data_t cb;
	void *cb_user_data;
	uint8_t rx_buf[64];
	size_t rx_len;
	size_t rx_pos;
	uint8_t tx_buf[128];
	size_t tx_len;
	bool rx_irq_en;
	bool tx_irq_en;
	bool pause_on_tx;
	struct k_sem tx_entered_sem;
	struct k_sem tx_continue_sem;
	struct k_work tx_work;
	const struct device *dev;
};

static int mock_uart_fifo_fill(const struct device *dev, const uint8_t *tx_data, int size)
{
	struct mock_uart_data *data = dev->data;
	size_t copy_len;

	if (data->pause_on_tx) {
		data->pause_on_tx = false;
		k_sem_give(&data->tx_entered_sem);
		k_sem_take(&data->tx_continue_sem, K_MSEC(500));
	}

	copy_len = MIN((size_t)size, sizeof(data->tx_buf) - data->tx_len);
	memcpy(&data->tx_buf[data->tx_len], tx_data, copy_len);
	data->tx_len += copy_len;

	return (int)copy_len;
}

static int mock_uart_fifo_read(const struct device *dev, uint8_t *rx_data, const int size)
{
	struct mock_uart_data *data = dev->data;
	size_t avail = data->rx_len - data->rx_pos;
	size_t copy_len = MIN((size_t)size, avail);

	memcpy(rx_data, &data->rx_buf[data->rx_pos], copy_len);
	data->rx_pos += copy_len;

	return (int)copy_len;
}

static void mock_uart_tx_work_handler(struct k_work *work)
{
	struct mock_uart_data *data = CONTAINER_OF(work, struct mock_uart_data, tx_work);

	if (data->cb != NULL && data->tx_irq_en) {
		data->cb(data->dev, data->cb_user_data);
	}
}

static void mock_uart_irq_tx_enable(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	data->tx_irq_en = true;
	k_work_submit(&data->tx_work);
}

static void mock_uart_irq_tx_disable(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	data->tx_irq_en = false;
}

static int mock_uart_irq_tx_ready(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	return data->tx_irq_en ? 1 : 0;
}

static void mock_uart_irq_rx_enable(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	data->rx_irq_en = true;
}

static void mock_uart_irq_rx_disable(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	data->rx_irq_en = false;
}

static int mock_uart_irq_rx_ready(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	return (data->rx_irq_en && data->rx_pos < data->rx_len) ? 1 : 0;
}

static int mock_uart_irq_is_pending(const struct device *dev)
{
	return (mock_uart_irq_rx_ready(dev) || mock_uart_irq_tx_ready(dev)) ? 1 : 0;
}

static void mock_uart_irq_update(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static void mock_uart_irq_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
				       void *user_data)
{
	struct mock_uart_data *data = dev->data;

	data->cb = cb;
	data->cb_user_data = user_data;
}

static DEVICE_API(uart, mock_uart_api) = {
	.fifo_fill = mock_uart_fifo_fill,
	.fifo_read = mock_uart_fifo_read,
	.irq_tx_enable = mock_uart_irq_tx_enable,
	.irq_tx_disable = mock_uart_irq_tx_disable,
	.irq_tx_ready = mock_uart_irq_tx_ready,
	.irq_rx_enable = mock_uart_irq_rx_enable,
	.irq_rx_disable = mock_uart_irq_rx_disable,
	.irq_rx_ready = mock_uart_irq_rx_ready,
	.irq_is_pending = mock_uart_irq_is_pending,
	.irq_update = mock_uart_irq_update,
	.irq_callback_set = mock_uart_irq_callback_set,
};

void mock_uart_reset(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	data->rx_len = 0;
	data->rx_pos = 0;
	data->tx_len = 0;
	data->pause_on_tx = false;
	memset(data->tx_buf, 0, sizeof(data->tx_buf));
	k_sem_reset(&data->tx_entered_sem);
	k_sem_reset(&data->tx_continue_sem);
}

void mock_uart_pause_next_tx(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	data->pause_on_tx = true;
}

int mock_uart_wait_tx_entered(const struct device *dev, k_timeout_t timeout)
{
	struct mock_uart_data *data = dev->data;

	return k_sem_take(&data->tx_entered_sem, timeout);
}

void mock_uart_release_tx(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	k_sem_give(&data->tx_continue_sem);
}

void mock_uart_feed_rx(const struct device *dev, const uint8_t *buf, size_t len)
{
	struct mock_uart_data *data = dev->data;

	memcpy(data->rx_buf, buf, len);
	data->rx_len = len;
	data->rx_pos = 0;

	if (data->cb != NULL && data->rx_irq_en) {
		data->cb(dev, data->cb_user_data);
	}
}

size_t mock_uart_get_tx_data(const struct device *dev, uint8_t *buf, size_t max_len)
{
	struct mock_uart_data *data = dev->data;
	size_t copy_len = MIN(data->tx_len, max_len);

	memcpy(buf, data->tx_buf, copy_len);
	return copy_len;
}

static int mock_uart_init(const struct device *dev)
{
	struct mock_uart_data *data = dev->data;

	data->dev = dev;
	k_sem_init(&data->tx_entered_sem, 0, 1);
	k_sem_init(&data->tx_continue_sem, 0, 1);
	k_work_init(&data->tx_work, mock_uart_tx_work_handler);
	return 0;
}

#define MOCK_UART_INIT(n)                                                                          \
	static struct mock_uart_data mock_uart_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, mock_uart_init, NULL, &mock_uart_data_##n, NULL, PRE_KERNEL_1,    \
			      CONFIG_SERIAL_INIT_PRIORITY, &mock_uart_api);

DT_INST_FOREACH_STATUS_OKAY(MOCK_UART_INIT)
