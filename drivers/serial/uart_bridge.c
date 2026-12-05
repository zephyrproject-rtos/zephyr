/*
 * Copyright 2025 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/drivers/uart/uart_bridge.h>
#include <zephyr/pm/device.h>

#define DT_DRV_COMPAT zephyr_uart_bridge

LOG_MODULE_REGISTER(uart_bridge, LOG_LEVEL_INF);

#define RING_BUF_SIZE CONFIG_UART_BRIDGE_BUF_SIZE
#define RING_BUF_FULL_THRESHOLD (RING_BUF_SIZE / 3)

struct uart_bridge_config {
	const struct device *peer_dev[2];
};

struct uart_bridge_peer_data {
	uint8_t buf[RING_BUF_SIZE];
	struct ring_buf rb;
	bool paused;
};

struct uart_bridge_data {
	struct uart_bridge_peer_data peer[2];
	struct k_spinlock lock;
	struct k_sem tx_done_sem;
	uint32_t active_tx;
	bool suspended;
};

static const struct device *uart_bridge_get_peer(const struct device *dev,
						 const struct device *bridge_dev)
{
	const struct uart_bridge_config *cfg = bridge_dev->config;

	if (dev == cfg->peer_dev[0]) {
		return cfg->peer_dev[1];
	} else if (dev == cfg->peer_dev[1]) {
		return cfg->peer_dev[0];
	} else {
		return NULL;
	}
}

static void uart_bridge_line_ctrl_update(const struct device *dev,
					 const struct device *peer_dev)
{
	if (!IS_ENABLED(CONFIG_UART_LINE_CTRL)) {
		return;
	}

	static const uint32_t lines[] = {
		UART_LINE_CTRL_DTR,
		UART_LINE_CTRL_RTS,
	};

	for (uint8_t i = 0; i < ARRAY_SIZE(lines); i++) {
		int ret;
		uint32_t val;

		ret = uart_line_ctrl_get(dev, lines[i], &val);
		if (ret) {
			if (ret != -ENOSYS && ret != -ENOTSUP) {
				LOG_ERR("%s: line ctrl get failed: %d", dev->name, ret);
			}
			continue;
		}

		ret = uart_line_ctrl_set(peer_dev, lines[i], val);
		if (ret && ret != -ENOSYS && ret != -ENOTSUP) {
			LOG_ERR("%s: line ctrl set failed: %d", peer_dev->name, ret);
		}
	}
}

void uart_bridge_settings_update(const struct device *dev,
				 const struct device *bridge_dev)
{
	struct uart_config cfg;
	const struct device *peer_dev = uart_bridge_get_peer(dev, bridge_dev);
	int ret;

	if (peer_dev == NULL) {
		LOG_DBG("%s: not a bridge dev", dev->name);
		return;
	}

	LOG_DBG("update settings: dev=%s bridge=%s peer=%s", dev->name,
		bridge_dev->name, peer_dev->name);

	ret = uart_config_get(dev, &cfg);
	if (ret) {
		LOG_WRN("%s: failed to get the uart config: %d", dev->name,
			ret);
		return;
	}

	ret = uart_configure(peer_dev, &cfg);
	if (ret) {
		LOG_WRN("%s: failed to set the uart config: %d", peer_dev->name,
			ret);
		return;
	}

	uart_bridge_line_ctrl_update(dev, peer_dev);

	LOG_INF("uart settings: baudrate=%d parity=%d dev=%s",
		cfg.baudrate, cfg.parity, bridge_dev->name);
}

static uint8_t uart_bridge_get_idx(const struct device *dev,
				   const struct device *bridge_dev, bool own)
{
	const struct uart_bridge_config *cfg = bridge_dev->config;

	if (dev == cfg->peer_dev[0]) {
		return own ? 0 : 1;
	} else {
		return own ? 1 : 0;
	}
}

static void uart_bridge_handle_rx(const struct device *dev,
				  const struct device *bridge_dev)
{
	const struct uart_bridge_config *cfg = bridge_dev->config;
	struct uart_bridge_data *data = bridge_dev->data;

	const struct device *peer_dev =
		cfg->peer_dev[uart_bridge_get_idx(dev, bridge_dev, false)];
	struct uart_bridge_peer_data *own_data =
		&data->peer[uart_bridge_get_idx(dev, bridge_dev, true)];

	uint8_t *recv_buf;
	uint32_t rb_len;
	int recv_len;
	bool enable_tx = false;

	K_SPINLOCK(&data->lock) {
		if (data->suspended) {
			K_SPINLOCK_BREAK;
		}

		if (ring_buf_space_get(&own_data->rb) < RING_BUF_FULL_THRESHOLD) {
			LOG_DBG("%s: buffer full: pause", dev->name);
			uart_irq_rx_disable(dev);
			own_data->paused = true;
			enable_tx = true;
			K_SPINLOCK_BREAK;
		}

		rb_len = ring_buf_put_ptr(&own_data->rb, &recv_buf, 0);
		if (rb_len == 0) {
			LOG_WRN("%s: ring_buf full", dev->name);
			K_SPINLOCK_BREAK;
		}

		recv_len = uart_fifo_read(dev, recv_buf, rb_len);
		if (recv_len < 0) {
			LOG_ERR("%s: rx error: %d", dev->name, recv_len);
			K_SPINLOCK_BREAK;
		}

		ring_buf_commit(&own_data->rb, (uint32_t)recv_len);
		enable_tx = true;
	}

	if (enable_tx) {
		uart_irq_tx_enable(peer_dev);
	}
}

static void uart_bridge_handle_tx(const struct device *dev,
				  const struct device *bridge_dev)
{
	const struct uart_bridge_config *cfg = bridge_dev->config;
	struct uart_bridge_data *data = bridge_dev->data;

	const struct device *peer_dev =
		cfg->peer_dev[uart_bridge_get_idx(dev, bridge_dev, false)];
	struct uart_bridge_peer_data *peer_data =
		&data->peer[uart_bridge_get_idx(dev, bridge_dev, false)];

	uint8_t *send_buf = NULL;
	uint32_t rb_len = 0;
	int sent_len;
	bool resume_rx = false;
	bool signal_tx_done = false;

	K_SPINLOCK(&data->lock) {
		if (data->suspended) {
			uart_irq_tx_disable(dev);
			K_SPINLOCK_BREAK;
		}

		rb_len = ring_buf_get_ptr(&peer_data->rb, &send_buf, 0);
		if (rb_len == 0) {
			LOG_DBG("%s: buffer empty, disable tx irq", dev->name);
			uart_irq_tx_disable(dev);
			if (peer_data->paused) {
				peer_data->paused = false;
				resume_rx = true;
			}
			K_SPINLOCK_BREAK;
		}

		data->active_tx++;
	}

	if (rb_len == 0) {
		if (resume_rx) {
			uart_irq_rx_enable(peer_dev);
		}
		return;
	}

	sent_len = uart_fifo_fill(dev, send_buf, rb_len);

	K_SPINLOCK(&data->lock) {
		if (sent_len < 0) {
			LOG_ERR("%s: tx error: %d", dev->name, sent_len);
		} else if (!data->suspended) {
			ring_buf_consume(&peer_data->rb, (uint32_t)sent_len);

			if (peer_data->paused &&
			    ring_buf_space_get(&peer_data->rb) >= RING_BUF_FULL_THRESHOLD) {
				LOG_DBG("%s: buffer free: resume", dev->name);
				peer_data->paused = false;
				resume_rx = true;
			}
		}

		data->active_tx--;
		if (data->suspended && data->active_tx == 0) {
			signal_tx_done = true;
		}
	}

	if (signal_tx_done) {
		k_sem_give(&data->tx_done_sem);
	}

	if (resume_rx) {
		uart_irq_rx_enable(peer_dev);
	}
}

static void interrupt_handler(const struct device *dev, void *user_data)
{
	const struct device *bridge_dev = user_data;

	while (true) {
		uart_irq_update(dev);

		if (uart_irq_is_pending(dev) <= 0) {
			break;
		}

		if (uart_irq_rx_ready(dev)) {
			uart_bridge_handle_rx(dev, bridge_dev);
		}
		if (uart_irq_tx_ready(dev)) {
			uart_bridge_handle_tx(dev, bridge_dev);
		}
	}
}

static int uart_bridge_pm_action(const struct device *dev,
				 enum pm_device_action action)
{
	const struct uart_bridge_config *cfg = dev->config;
	struct uart_bridge_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND: {
		bool wait_tx = false;

		uart_irq_rx_disable(cfg->peer_dev[0]);
		uart_irq_rx_disable(cfg->peer_dev[1]);
		uart_irq_tx_disable(cfg->peer_dev[0]);
		uart_irq_tx_disable(cfg->peer_dev[1]);
		uart_irq_callback_user_data_set(cfg->peer_dev[0], NULL, NULL);
		uart_irq_callback_user_data_set(cfg->peer_dev[1], NULL, NULL);
		k_sem_reset(&data->tx_done_sem);
		K_SPINLOCK(&data->lock) {
			data->suspended = true;
			wait_tx = (data->active_tx > 0);
		}
		if (wait_tx) {
			k_sem_take(&data->tx_done_sem, K_FOREVER);
		}
		K_SPINLOCK(&data->lock) {
			ring_buf_reset(&data->peer[0].rb);
			ring_buf_reset(&data->peer[1].rb);
			data->peer[0].paused = false;
			data->peer[1].paused = false;
		}
		break;
	}
	case PM_DEVICE_ACTION_RESUME:
		K_SPINLOCK(&data->lock) {
			ring_buf_reset(&data->peer[0].rb);
			ring_buf_reset(&data->peer[1].rb);
			data->peer[0].paused = false;
			data->peer[1].paused = false;
			data->suspended = false;
		}
		uart_irq_callback_user_data_set(cfg->peer_dev[0], interrupt_handler,
						(void *)dev);
		uart_irq_callback_user_data_set(cfg->peer_dev[1], interrupt_handler,
						(void *)dev);
		uart_irq_rx_enable(cfg->peer_dev[0]);
		uart_irq_rx_enable(cfg->peer_dev[1]);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int uart_bridge_init(const struct device *dev)
{
	struct uart_bridge_data *data = dev->data;

	k_sem_init(&data->tx_done_sem, 0, 1);
	ring_buf_init(&data->peer[0].rb, RING_BUF_SIZE, data->peer[0].buf);
	ring_buf_init(&data->peer[1].rb, RING_BUF_SIZE, data->peer[1].buf);

	return pm_device_driver_init(dev, uart_bridge_pm_action);
}

#define UART_BRIDGE_INIT(n)							\
	static const struct uart_bridge_config uart_bridge_cfg_##n = {		\
		.peer_dev = {DT_INST_FOREACH_PROP_ELEM_SEP(			\
			n, peers, DEVICE_DT_GET_BY_IDX, (,))},			\
	};									\
										\
	static struct uart_bridge_data uart_bridge_data_##n;			\
										\
	PM_DEVICE_DT_INST_DEFINE(n, uart_bridge_pm_action);			\
										\
	DEVICE_DT_INST_DEFINE(n, uart_bridge_init, PM_DEVICE_DT_INST_GET(n),	\
			      &uart_bridge_data_##n, &uart_bridge_cfg_##n,	\
			      POST_KERNEL, CONFIG_SERIAL_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(UART_BRIDGE_INIT)
