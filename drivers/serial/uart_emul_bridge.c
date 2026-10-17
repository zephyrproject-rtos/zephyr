/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_uart_emul_bridge

#include <zephyr/device.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/ring_buffer.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(uart_emul_bridge, CONFIG_UART_LOG_LEVEL);

/* Delay before a failed uart_fifo_fill() is tried again. */
#define UART_EMUL_BRIDGE_RETRY_DELAY K_MSEC(100)

/* Index of the direction property enum. */
enum uart_emul_bridge_direction {
	UART_EMUL_BRIDGE_BOTH,
	UART_EMUL_BRIDGE_FORWARD,
	UART_EMUL_BRIDGE_BACKWARD,
};

struct uart_emul_bridge_config {
	const struct device *uart;
	const struct device *emul;
	enum uart_emul_bridge_direction direction;
};

struct uart_emul_bridge_data {
	/* Data from the emulated UART waiting for the UART to transmit it. */
	struct ring_buf rb;
	uint8_t buf[CONFIG_UART_EMUL_BRIDGE_BUF_SIZE];
	struct k_spinlock lock;
	/* The last uart_fifo_fill() failed: logged once, tried again by retry_work. */
	bool tx_failed;
	struct k_work_delayable retry_work;
	const struct device *uart;
};

/*
 * Data received on the UART goes to the receive side of the emulated UART.
 * Returns true if any was read.
 */
static bool uart_emul_bridge_rx(const struct device *dev, const struct device *bridge_dev)
{
	const struct uart_emul_bridge_config *cfg = bridge_dev->config;
	bool progress = false;
	uint8_t buf[16];
	int n;

	/* uart_irq_rx_ready() may be edge-triggered: read until the FIFO is empty */
	do {
		n = uart_fifo_read(dev, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}

		progress = true;
		if (uart_emul_put_rx_data(cfg->emul, buf, n) < (uint32_t)n) {
			LOG_WRN("%s: rx fifo full, data dropped", cfg->emul->name);
		}
	} while (n == (int)sizeof(buf));

	return progress;
}

/*
 * Take what fits from the emulated UART. The rest waits in its TX FIFO, which
 * holds an interrupt-driven writer back. Called with the lock held.
 */
static void uart_emul_bridge_pull(const struct device *bridge_dev)
{
	const struct uart_emul_bridge_config *cfg = bridge_dev->config;
	struct uart_emul_bridge_data *data = bridge_dev->data;
	uint8_t *buf;
	uint32_t len;
	uint32_t n;

	for (;;) {
		len = ring_buf_put_ptr(&data->rb, &buf, 0);
		if (len == 0U) {
			break;
		}

		n = uart_emul_get_tx_data(cfg->emul, buf, len);
		ring_buf_commit(&data->rb, n);
		if (n < len) {
			break;
		}
	}
}

/* The UART transmits what the emulated UART wrote. Returns true if it sent any. */
static bool uart_emul_bridge_tx(const struct device *dev, const struct device *bridge_dev)
{
	struct uart_emul_bridge_data *data = bridge_dev->data;
	k_spinlock_key_t key;
	bool report = false;
	uint8_t *buf;
	uint32_t len;
	int err = 0;
	int n = 0;

	/*
	 * Under the lock, so that a producer cannot enqueue and enable TX between the
	 * two, and a concurrent call cannot send the same bytes.
	 */
	key = k_spin_lock(&data->lock);
	len = ring_buf_get_ptr(&data->rb, &buf, 0);
	if (len == 0U) {
		uart_irq_tx_disable(dev);
	} else {
		n = uart_fifo_fill(dev, buf, len);
		if (n < 0) {
			/* The data stays queued until the retry. */
			err = n;
			n = 0;
			report = !data->tx_failed;
			data->tx_failed = true;
			uart_irq_tx_disable(dev);
		} else {
			data->tx_failed = false;
			ring_buf_consume(&data->rb, (uint32_t)n);
			uart_emul_bridge_pull(bridge_dev);
		}
	}
	k_spin_unlock(&data->lock, key);

	if (err < 0) {
		(void)k_work_schedule(&data->retry_work, UART_EMUL_BRIDGE_RETRY_DELAY);
	}

	/* Outside the lock: a log backend on the emulated UART re-enters tx_data_ready. */
	if (report) {
		LOG_ERR("%s: tx error %d", dev->name, err);
	}

	return n > 0;
}

static void uart_emul_bridge_isr(const struct device *dev, void *user_data)
{
	const struct device *bridge_dev = user_data;
	const struct uart_emul_bridge_config *cfg = bridge_dev->config;

	bool progress;

	/*
	 * A UART may report one cause per uart_irq_update() and raise no new interrupt
	 * for the others, so repeat until neither direction moves data.
	 */
	do {
		progress = false;
		uart_irq_update(dev);

		/* Some UARTs report ready data with the interrupt masked: check the direction. */
		if (cfg->direction != UART_EMUL_BRIDGE_BACKWARD && uart_irq_rx_ready(dev) > 0) {
			progress = uart_emul_bridge_rx(dev, bridge_dev);
		}

		if (cfg->direction != UART_EMUL_BRIDGE_FORWARD && uart_irq_tx_ready(dev) > 0) {
			progress = uart_emul_bridge_tx(dev, bridge_dev) || progress;
		}
	} while (progress);
}

static void uart_emul_bridge_retry(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct uart_emul_bridge_data *data =
		CONTAINER_OF(dwork, struct uart_emul_bridge_data, retry_work);

	uart_irq_tx_enable(data->uart);
}

/* Called by the emulated UART, from any context, when it has data to transmit. */
static void uart_emul_bridge_tx_data_ready(const struct device *emul, size_t size, void *user_data)
{
	const struct device *bridge_dev = user_data;
	const struct uart_emul_bridge_config *cfg = bridge_dev->config;
	struct uart_emul_bridge_data *data = bridge_dev->data;
	k_spinlock_key_t key;
	bool failed;

	ARG_UNUSED(emul);
	ARG_UNUSED(size);

	key = k_spin_lock(&data->lock);
	uart_emul_bridge_pull(bridge_dev);
	failed = data->tx_failed;
	k_spin_unlock(&data->lock, key);

	/* A failed UART is left to the retry, so that a writer cannot make it spin. */
	if (!failed) {
		uart_irq_tx_enable(cfg->uart);
	}
}

static int uart_emul_bridge_init(const struct device *dev)
{
	const struct uart_emul_bridge_config *cfg = dev->config;
	struct uart_emul_bridge_data *data = dev->data;
	int err;

	if (!device_is_ready(cfg->uart)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->uart);
		return -ENODEV;
	}

	if (!device_is_ready(cfg->emul)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->emul);
		return -ENODEV;
	}

	ring_buf_init(&data->rb, sizeof(data->buf), data->buf);
	k_work_init_delayable(&data->retry_work, uart_emul_bridge_retry);
	data->uart = cfg->uart;
	err = uart_irq_callback_user_data_set(cfg->uart, uart_emul_bridge_isr, (void *)dev);
	if (err != 0) {
		LOG_ERR("%s: no interrupt-driven API (%d)", cfg->uart->name, err);
		return err;
	}

	if (cfg->direction != UART_EMUL_BRIDGE_BACKWARD) {
		uart_irq_rx_enable(cfg->uart);
	}

	if (cfg->direction != UART_EMUL_BRIDGE_FORWARD) {
		uart_emul_callback_tx_data_ready_set(cfg->emul, uart_emul_bridge_tx_data_ready,
						     (void *)dev);
		/* Forward what was written to the emulated UART before this. */
		uart_emul_bridge_tx_data_ready(cfg->emul, 0, (void *)dev);
	}

	return 0;
}

#define UART_EMUL_BRIDGE_DEFINE(inst)                                                              \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_INST_PHANDLE(inst, emul), zephyr_uart_emul),            \
		     "The emul peer must be a zephyr,uart-emul node");                             \
                                                                                                   \
	static const struct uart_emul_bridge_config uart_emul_bridge_config_##inst = {             \
		.uart = DEVICE_DT_GET(DT_INST_PHANDLE(inst, uart)),                                \
		.emul = DEVICE_DT_GET(DT_INST_PHANDLE(inst, emul)),                                \
		.direction = DT_INST_ENUM_IDX(inst, direction),                                    \
	};                                                                                         \
                                                                                                   \
	static struct uart_emul_bridge_data uart_emul_bridge_data_##inst;                          \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, uart_emul_bridge_init, NULL, &uart_emul_bridge_data_##inst,    \
			      &uart_emul_bridge_config_##inst, POST_KERNEL,                        \
			      CONFIG_SERIAL_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(UART_EMUL_BRIDGE_DEFINE)
