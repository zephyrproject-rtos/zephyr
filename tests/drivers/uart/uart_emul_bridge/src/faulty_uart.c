/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT vnd_faulty_uart

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/ring_buffer.h>

#include "faulty_uart.h"

struct faulty_uart_data {
	struct ring_buf sent;
	uint8_t buf[1024];
	uart_irq_callback_user_data_t cb;
	void *cb_data;
	uint32_t fail;
	uint32_t fills;
	bool tx_en;
};

void faulty_uart_fail(const struct device *dev, uint32_t count)
{
	struct faulty_uart_data *data = dev->data;

	data->fail = count;
	data->fills = 0U;
}

uint32_t faulty_uart_fills(const struct device *dev)
{
	struct faulty_uart_data *data = dev->data;

	return data->fills;
}

size_t faulty_uart_read(const struct device *dev, uint8_t *buf, size_t len)
{
	struct faulty_uart_data *data = dev->data;

	return ring_buf_get(&data->sent, buf, len);
}

static int faulty_uart_poll_in(const struct device *dev, unsigned char *c)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(c);

	return -1;
}

static void faulty_uart_poll_out(const struct device *dev, unsigned char c)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(c);
}

static int faulty_uart_fifo_fill(const struct device *dev, const uint8_t *tx_data, int size)
{
	struct faulty_uart_data *data = dev->data;

	data->fills++;
	if (data->fail > 0U) {
		data->fail--;
		return -EIO;
	}

	return (int)ring_buf_put(&data->sent, tx_data, (uint32_t)size);
}

static bool faulty_uart_tx_pending(const struct device *dev)
{
	struct faulty_uart_data *data = dev->data;

	return data->tx_en && (ring_buf_space_get(&data->sent) > 0U);
}

/* The interrupt is raised for as long as it is enabled and the UART has room */
static void faulty_uart_irq_tx_enable(const struct device *dev)
{
	struct faulty_uart_data *data = dev->data;

	data->tx_en = true;
	while (faulty_uart_tx_pending(dev) && (data->cb != NULL)) {
		data->cb(dev, data->cb_data);
	}
}

static void faulty_uart_irq_tx_disable(const struct device *dev)
{
	struct faulty_uart_data *data = dev->data;

	data->tx_en = false;
}

static int faulty_uart_irq_tx_ready(const struct device *dev)
{
	return faulty_uart_tx_pending(dev) ? 1 : 0;
}

static void faulty_uart_irq_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
					 void *user_data)
{
	struct faulty_uart_data *data = dev->data;

	data->cb = cb;
	data->cb_data = user_data;
}

static int faulty_uart_init(const struct device *dev)
{
	struct faulty_uart_data *data = dev->data;

	ring_buf_init(&data->sent, sizeof(data->buf), data->buf);

	return 0;
}

static DEVICE_API(uart, faulty_uart_api) = {
	.poll_in = faulty_uart_poll_in,
	.poll_out = faulty_uart_poll_out,
	.fifo_fill = faulty_uart_fifo_fill,
	.irq_tx_enable = faulty_uart_irq_tx_enable,
	.irq_tx_disable = faulty_uart_irq_tx_disable,
	.irq_tx_ready = faulty_uart_irq_tx_ready,
	.irq_callback_set = faulty_uart_irq_callback_set,
};

#define FAULTY_UART_DEFINE(inst)                                                                   \
	static struct faulty_uart_data faulty_uart_data_##inst;                                    \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, faulty_uart_init, NULL, &faulty_uart_data_##inst, NULL,        \
			      PRE_KERNEL_1, CONFIG_SERIAL_INIT_PRIORITY, &faulty_uart_api);

DT_INST_FOREACH_STATUS_OKAY(FAULTY_UART_DEFINE)
