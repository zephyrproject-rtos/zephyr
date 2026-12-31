/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi_uart.c
 * @brief Interrupt-driven MIDI 1.0 UART transport.
 *
 * Decouples real-time serial reception from parsing via a minimal UART ISR
 * feeding a per-instance ``k_msgq``. Transmit uses a priority ring buffer for
 * System Real-Time messages (0xF8 to 0xFF) and a separate ring buffer protected
 * by a ``k_mutex`` for multi-byte channel, common, and SysEx7 messages.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-05
 */

#define DT_DRV_COMPAT zephyr_midi_uart

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/audio/midi1_ump.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/midi/midi.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/ring_buffer.h>

LOG_MODULE_REGISTER(midi_uart, CONFIG_MIDI_LOG_LEVEL);

/*
 * Each RX queue entry holds one wire byte in bits 7:0. Bit 8 is set by the ISR
 * on the first byte accepted after one or more bytes were dropped, so that the
 * parser can be reset at the exact position of the gap in the stream.
 */
#define MIDI_UART_MSGQ_ITEM_SIZE sizeof(uint16_t)
#define MIDI_UART_RX_GAP_FLAG    BIT(8)
#define MIDI_UART_RX_BYTE_MASK   GENMASK(7, 0)
#define MIDI_UART_TX_SINGLE_BYTE 1U

struct midi_uart_config {
	const struct device *uart;
	struct midi1_ump_rx_config rx_ump_cfg;
#if defined(CONFIG_MIDI_UART_RX_THREAD)
	k_thread_stack_t *rx_stack;
	size_t rx_stack_size;
#endif
};

static const struct midi1_ump_tx_config midi_uart_tx_cfg = {
	.use_running_status = IS_ENABLED(CONFIG_MIDI_UART_TX_RUNNING_STATUS),
#if defined(CONFIG_MIDI_UART_TX_RUNNING_STATUS)
	.running_status_repeat = CONFIG_MIDI_UART_TX_RUNNING_STATUS_REPEAT,
	.running_status_timeout_ms = CONFIG_MIDI_UART_TX_RUNNING_STATUS_TIMEOUT_MS,
#else
	.running_status_repeat = 0U,
	.running_status_timeout_ms = 0U,
#endif
};

struct midi_uart_data {
	struct k_mutex tx_lock;
	struct k_spinlock ops_lock;
	struct k_spinlock tx_irq_lock;
	const struct midi_ops *ops;
	void *user_data;

	struct midi1_ump_rx rx_ump;
	struct midi1_ump_tx tx_ump;
	atomic_t tx_reset_pending;

	struct k_msgq rx_msgq;
	uint16_t rx_msgq_buf[CONFIG_MIDI_UART_RX_QUEUE_SIZE];
	/* Written and read by the UART ISR only. */
	bool rx_gap;

	struct ring_buf tx_ringbuf;
	uint8_t tx_buf[CONFIG_MIDI_UART_TX_BUF_SIZE];

	struct ring_buf tx_rt_ringbuf;
	uint8_t tx_rt_buf[CONFIG_MIDI_UART_TX_RT_BUF_SIZE];

	atomic_t rx_overruns;
	atomic_t tx_overruns;
	atomic_t tx_rt_overruns;

#if defined(CONFIG_MIDI_UART_RX_THREAD)
	struct k_thread rx_thread;
#endif
};

static bool try_tx_from_ringbuf(const struct device *uart, struct ring_buf *rb)
{
	uint8_t *byte_ptr = NULL;
	uint32_t available = ring_buf_get_ptr(rb, &byte_ptr, 0U);
	int written;

	if (available == 0U) {
		return false;
	}

	written = uart_fifo_fill(uart, byte_ptr, MIDI_UART_TX_SINGLE_BYTE);
	if (written > 0) {
		ring_buf_consume(rb, (uint32_t)written);
	}

	return true;
}

static void midi_uart_isr(const struct device *uart_dev, void *user_data)
{
	const struct device *dev = (const struct device *)user_data;
	struct midi_uart_data *data = dev->data;
	uint8_t rx_byte;

	uart_irq_update(uart_dev);
	if (uart_irq_is_pending(uart_dev) <= 0) {
		return;
	}

	if (uart_irq_tx_ready(uart_dev) > 0) {
		k_spinlock_key_t key;

		key = k_spin_lock(&data->tx_irq_lock);
		if (!try_tx_from_ringbuf(uart_dev, &data->tx_rt_ringbuf)) {
			if (!try_tx_from_ringbuf(uart_dev, &data->tx_ringbuf)) {
				uart_irq_tx_disable(uart_dev);
			}
		}
		k_spin_unlock(&data->tx_irq_lock, key);
	}

	if (uart_irq_rx_ready(uart_dev) > 0) {
		while (uart_fifo_read(uart_dev, &rx_byte, 1) == 1) {
			uint16_t item = rx_byte;

			if (data->rx_gap) {
				item |= MIDI_UART_RX_GAP_FLAG;
			}

			if (k_msgq_put(&data->rx_msgq, &item, K_NO_WAIT) != 0) {
				atomic_inc(&data->rx_overruns);
				data->rx_gap = true;
			} else {
				data->rx_gap = false;
			}
		}
	}
}

static int midi_uart_set_ops(const struct device *dev, const struct midi_ops *ops, void *user_data)
{
	struct midi_uart_data *data = dev->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->ops_lock);
	data->ops = ops;
	data->user_data = user_data;
	k_spin_unlock(&data->ops_lock, key);

	return 0;
}

static int midi_uart_send_realtime(const struct device *dev, const struct midi_ump ump)
{
	const struct midi_uart_config *cfg = dev->config;
	struct midi_uart_data *data = dev->data;
	struct midi1_ump_tx rt_tmp;
	uint8_t rt_byte = 0U;
	k_spinlock_key_t key;
	int len;

	/*
	 * A throw-away encoder state is used only to validate the packet and
	 * produce its single wire byte; System Real-Time messages never alter
	 * the running status or SysEx state of data->tx_ump.
	 */
	midi1_ump_tx_init(&rt_tmp, NULL);
	len = midi1_ump_tx_encode(&rt_tmp, ump, 0U, &rt_byte, sizeof(rt_byte), NULL);
	if (len < 0) {
		return len;
	}

	key = k_spin_lock(&data->tx_irq_lock);
	if (ring_buf_space_get(&data->tx_rt_ringbuf) < (uint32_t)len) {
		atomic_inc(&data->tx_rt_overruns);
		k_spin_unlock(&data->tx_irq_lock, key);
		return -ENOBUFS;
	}

	/*
	 * Flag the TX state reset before the byte becomes visible to the ISR so
	 * that a concurrent midi_uart_send() cannot encode with stale running
	 * status after System Reset is on the wire.
	 */
	if (rt_byte == UMP_SYS_RESET) {
		atomic_set(&data->tx_reset_pending, 1);
	}

	ring_buf_put(&data->tx_rt_ringbuf, &rt_byte, (uint32_t)len);
	k_spin_unlock(&data->tx_irq_lock, key);
	uart_irq_tx_enable(cfg->uart);

	return 0;
}

static int midi_uart_send(const struct device *dev, const struct midi_ump ump)
{
	const struct midi_uart_config *cfg = dev->config;
	struct midi_uart_data *data = dev->data;
	struct midi1_ump_tx next_tx;
	uint8_t wire_buf[MIDI1_UMP_TX_MAX_BYTES];
	k_spinlock_key_t key;
	int len;

	/*
	 * System Real-Time messages bypass tx_lock and use the priority ring
	 * buffer so timing clock and transport bytes can be sent from ISRs and
	 * can interleave with multi-byte messages.
	 */
	if (UMP_MT(ump) == UMP_MT_SYS_RT_COMMON && UMP_MIDI_STATUS(ump) >= MIDI1_REALTIME_MIN) {
		return midi_uart_send_realtime(dev, ump);
	}

	k_mutex_lock(&data->tx_lock, K_FOREVER);

	if (atomic_cas(&data->tx_reset_pending, 1, 0)) {
		midi1_ump_tx_reset(&data->tx_ump);
	}

	/*
	 * Encode against a local copy and commit to data->tx_ump only after
	 * ring_buf_put() succeeds, so a -ENOBUFS drop does not leave running
	 * status or SysEx state out of sync with the bytes on the wire.
	 */
	next_tx = data->tx_ump;
	len = midi1_ump_tx_encode(&next_tx, ump, k_uptime_get_32(), wire_buf, sizeof(wire_buf),
				  NULL);
	if (len < 0) {
		k_mutex_unlock(&data->tx_lock);
		return len;
	}

	if (len == 0) {
		data->tx_ump = next_tx;
		k_mutex_unlock(&data->tx_lock);
		return 0;
	}

	key = k_spin_lock(&data->tx_irq_lock);
	if (ring_buf_space_get(&data->tx_ringbuf) < (uint32_t)len) {
		atomic_inc(&data->tx_overruns);
		k_spin_unlock(&data->tx_irq_lock, key);
		k_mutex_unlock(&data->tx_lock);
		return -ENOBUFS;
	}

	ring_buf_put(&data->tx_ringbuf, wire_buf, (uint32_t)len);
	k_spin_unlock(&data->tx_irq_lock, key);
	uart_irq_tx_enable(cfg->uart);

	/* Commit running status and SysEx state only after atomic enqueue. */
	data->tx_ump = next_tx;
	k_mutex_unlock(&data->tx_lock);

	return 0;
}

static int midi_uart_rx_process(const struct device *dev, k_timeout_t timeout)
{
	struct midi_uart_data *data = dev->data;
	struct midi_ump ump[MIDI1_UMP_RX_MAX_PACKETS];
	uint16_t item;
	int ret;
	int parsed;

	ret = k_msgq_get(&data->rx_msgq, &item, timeout);
	if (ret != 0) {
		return ret;
	}

	/* Discard any partially parsed message spanning a dropped byte. */
	if ((item & MIDI_UART_RX_GAP_FLAG) != 0U) {
		midi1_ump_rx_reset(&data->rx_ump);
	}

	parsed = midi1_ump_rx_byte(&data->rx_ump, (uint8_t)FIELD_GET(MIDI_UART_RX_BYTE_MASK, item),
				   ump);
	if (parsed < 0) {
		return parsed;
	}

	if (parsed > 0) {
		const struct midi_ops *ops;
		void *user_data;
		k_spinlock_key_t key;

		key = k_spin_lock(&data->ops_lock);
		ops = data->ops;
		user_data = data->user_data;
		k_spin_unlock(&data->ops_lock, key);

		if (ops != NULL && ops->rx_packet_cb != NULL) {
			for (int i = 0; i < parsed; i++) {
				ops->rx_packet_cb(dev, ump[i], user_data);
			}
		}
	}

	return 0;
}

static int midi_uart_process(const struct device *dev, k_timeout_t timeout)
{
	if (IS_ENABLED(CONFIG_MIDI_UART_RX_THREAD)) {
		/* The internal RX thread is the only permitted consumer. */
		return -ENOSYS;
	}

	return midi_uart_rx_process(dev, timeout);
}

static int midi_uart_get_stats(const struct device *dev, struct midi_stats *stats)
{
	struct midi_uart_data *data = dev->data;

	stats->rx_overruns = (uint32_t)atomic_get(&data->rx_overruns);
	stats->tx_overruns = (uint32_t)atomic_get(&data->tx_overruns);
	stats->tx_rt_overruns = (uint32_t)atomic_get(&data->tx_rt_overruns);

	return 0;
}

static int midi_uart_reset_stats(const struct device *dev)
{
	struct midi_uart_data *data = dev->data;

	atomic_set(&data->rx_overruns, 0);
	atomic_set(&data->tx_overruns, 0);
	atomic_set(&data->tx_rt_overruns, 0);

	return 0;
}

#if defined(CONFIG_MIDI_UART_RX_THREAD)
static void midi_uart_rx_thread_entry(void *p1, void *p2, void *p3)
{
	const struct device *dev = (const struct device *)p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		(void)midi_uart_rx_process(dev, K_FOREVER);
	}
}
#endif

static int midi_uart_init(const struct device *dev)
{
	const struct midi_uart_config *cfg = dev->config;
	struct midi_uart_data *data = dev->data;
	int ret;

	if (!device_is_ready(cfg->uart)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->uart);
		return -ENODEV;
	}

	k_mutex_init(&data->tx_lock);
	data->ops = NULL;
	data->user_data = NULL;
	atomic_set(&data->tx_reset_pending, 0);
	atomic_set(&data->rx_overruns, 0);
	atomic_set(&data->tx_overruns, 0);
	atomic_set(&data->tx_rt_overruns, 0);

	ret = midi1_ump_rx_init(&data->rx_ump, &cfg->rx_ump_cfg);
	if (ret < 0) {
		LOG_ERR("Failed to initialise RX UMP parser: %d", ret);
		return ret;
	}

	ret = midi1_ump_tx_init(&data->tx_ump, &midi_uart_tx_cfg);
	if (ret < 0) {
		LOG_ERR("Failed to initialise TX UMP encoder: %d", ret);
		return ret;
	}

	data->rx_gap = false;
	k_msgq_init(&data->rx_msgq, (char *)data->rx_msgq_buf, MIDI_UART_MSGQ_ITEM_SIZE,
		    CONFIG_MIDI_UART_RX_QUEUE_SIZE);
	ring_buf_init(&data->tx_ringbuf, sizeof(data->tx_buf), data->tx_buf);
	ring_buf_init(&data->tx_rt_ringbuf, sizeof(data->tx_rt_buf), data->tx_rt_buf);

	ret = uart_irq_callback_user_data_set(cfg->uart, midi_uart_isr, (void *)dev);
	if (ret < 0) {
		LOG_ERR("Failed to register UART ISR callback: %d", ret);
		return ret;
	}

#if defined(CONFIG_MIDI_UART_RX_THREAD)
	k_thread_create(&data->rx_thread, cfg->rx_stack, cfg->rx_stack_size,
			midi_uart_rx_thread_entry, (void *)dev, NULL, NULL,
			CONFIG_MIDI_UART_RX_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&data->rx_thread, dev->name);
#endif

	uart_irq_rx_enable(cfg->uart);

	return 0;
}

static DEVICE_API(midi, midi_uart_driver_api) = {
	.set_ops = midi_uart_set_ops,
	.send = midi_uart_send,
	.process = midi_uart_process,
	.get_stats = midi_uart_get_stats,
	.reset_stats = midi_uart_reset_stats,
};

#if defined(CONFIG_MIDI_UART_RX_THREAD)
#define MIDI_UART_RX_STACK_DEFINE(inst)                                                            \
	static K_THREAD_STACK_DEFINE(midi_uart_rx_stack_##inst,                                    \
				     CONFIG_MIDI_UART_RX_THREAD_STACK_SIZE);
#define MIDI_UART_RX_STACK_CONFIG(inst)                                                            \
	.rx_stack = midi_uart_rx_stack_##inst,                                                     \
	.rx_stack_size = K_THREAD_STACK_SIZEOF(midi_uart_rx_stack_##inst),
#else
#define MIDI_UART_RX_STACK_DEFINE(inst)
#define MIDI_UART_RX_STACK_CONFIG(inst)
#endif

#define MIDI_UART_INIT(inst)                                                                       \
	MIDI_UART_RX_STACK_DEFINE(inst)                                                            \
	static struct midi_uart_data midi_uart_data_##inst;                                        \
	static const struct midi_uart_config midi_uart_config_##inst = {                           \
		.uart = DEVICE_DT_GET(DT_INST_BUS(inst)),                                          \
		.rx_ump_cfg = {.ump_group = DT_INST_PROP(inst, ump_group)},                        \
		MIDI_UART_RX_STACK_CONFIG(inst)};                                                  \
	DEVICE_DT_INST_DEFINE(inst, midi_uart_init, NULL, &midi_uart_data_##inst,                  \
			      &midi_uart_config_##inst, POST_KERNEL, CONFIG_MIDI_INIT_PRIORITY,    \
			      &midi_uart_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MIDI_UART_INIT)
