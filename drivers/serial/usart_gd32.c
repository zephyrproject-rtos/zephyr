/*
 * Copyright (c) 2021, ATL Electronics
 * Copyright (c) 2025 Aleksandr Senin <al@meshium.net>
 * Copyright (c) 2026 Liu Changjie <liucj1228@outlook.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT gd_gd32_usart

#include <errno.h>

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/gd32.h>
#ifdef CONFIG_UART_ASYNC_API
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_gd32.h>
#endif
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>

#include <gd32_usart.h>

/* Unify GD32 HAL USART status register name to USART_STAT */
#ifndef USART_STAT
#define USART_STAT USART_STAT0
#endif
#ifndef USART_RECEIVE_DMA_ENABLE
#define USART_RECEIVE_DMA_ENABLE USART_DENR_ENABLE
#endif
#ifndef USART_RECEIVE_DMA_DISABLE
#define USART_RECEIVE_DMA_DISABLE USART_DENR_DISABLE
#endif
#ifndef USART_TRANSMIT_DMA_ENABLE
#define USART_TRANSMIT_DMA_ENABLE USART_DENT_ENABLE
#endif
#ifndef USART_TRANSMIT_DMA_DISABLE
#define USART_TRANSMIT_DMA_DISABLE USART_DENT_DISABLE
#endif

#ifdef CONFIG_UART_ASYNC_API
/* GD32E50x USART5 has its own data registers and interrupt encodings. */
#if defined(CONFIG_SOC_SERIES_GD32E50X)
#define GD32_USART_RX_ADDR(reg) ((reg) == USART5 ? &USART5_RDATA(reg) : &USART_DATA(reg))
#define GD32_USART_TX_ADDR(reg) ((reg) == USART5 ? &USART5_TDATA(reg) : &USART_DATA(reg))
#define GD32_USART_IRQ(reg, op, flag) \
	((reg) == USART5 ? usart5_interrupt_##op((reg), USART5_INT_##flag) : \
			   usart_interrupt_##op((reg), USART_INT_##flag))
#else
#define GD32_USART_IRQ(reg, op, flag) usart_interrupt_##op((reg), USART_INT_##flag)
#if defined(USART_RDATA)
#define GD32_USART_RX_ADDR(reg) (&USART_RDATA(reg))
#define GD32_USART_TX_ADDR(reg) (&USART_TDATA(reg))
#else
#define GD32_USART_RX_ADDR(reg) (&USART_DATA(reg))
#define GD32_USART_TX_ADDR(reg) (&USART_DATA(reg))
#endif
#endif

enum gd32_usart_dma_dir {
	GD32_USART_DMA_TX,
	GD32_USART_DMA_RX,
};

enum gd32_usart_rx_state {
	GD32_RX_IDLE,
	GD32_RX_ACTIVE,
	GD32_RX_STOPPING,
	GD32_RX_ERROR,
	GD32_RX_RELEASING,
};

struct gd32_usart_dma_config {
	const struct device *dev;
	uint32_t channel;
	uint32_t slot;
	uint32_t config;
};

struct gd32_usart_dma_data {
	const struct device *uart_dev;
	struct dma_config config;
	struct dma_block_config block;
	struct k_work_delayable timeout_work;
	size_t len;
	size_t offset;
	uint8_t *next_buf;
	size_t next_len;
	int32_t timeout_us;
	bool busy;
	bool requested;
	bool dma_done;
};
#endif /* CONFIG_UART_ASYNC_API */

struct gd32_usart_config {
	uint32_t reg;
	uint16_t clkid;
	struct reset_dt_spec reset;
	const struct pinctrl_dev_config *pcfg;
	uint32_t parity;
#ifdef CONFIG_UART_ASYNC_API
	const struct gd32_usart_dma_config dma_tx;
	const struct gd32_usart_dma_config dma_rx;
#endif /* CONFIG_UART_ASYNC_API */
#if defined(CONFIG_UART_INTERRUPT_DRIVEN) || defined(CONFIG_UART_ASYNC_API)
	uart_irq_config_func_t irq_config_func;
#endif /* CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API */
};

struct gd32_usart_data {
	uint32_t baud_rate;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_callback_user_data_t user_cb;
	void *user_data;
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
#ifdef CONFIG_UART_ASYNC_API
	uart_callback_t async_cb;
	void *async_user_data;
	struct gd32_usart_dma_data dma_tx;
	struct gd32_usart_dma_data dma_rx;
	const uint8_t *tx_buf;
	uint8_t *rx_buf;
	enum gd32_usart_rx_state rx_state;
	struct uart_event_rx rx_completed;
	size_t rx_ready_len;
	size_t rx_idle_len;
	bool rx_request_pending;
	bool rx_notifying;
#endif /* CONFIG_UART_ASYNC_API */
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	enum uart_config_parity parity;
	enum uart_config_stop_bits stop_bits;
	enum uart_config_data_bits data_bits;
	enum uart_config_flow_control flow_ctrl;
	bool initialized;
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */
};

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) || defined(CONFIG_UART_ASYNC_API)
#ifdef CONFIG_UART_ASYNC_API
static void usart_gd32_rx_idle_clear(uint32_t reg);
static void usart_gd32_rx_idle(const struct device *dev);
static bool usart_gd32_tx_stop(const struct device *dev, const uint8_t **buf, size_t *sent);
static void usart_gd32_tx_complete(const struct device *dev, enum uart_event_type type,
				   const uint8_t *buf, size_t len);
#endif /* CONFIG_UART_ASYNC_API */

static void usart_gd32_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct gd32_usart_data *const data = dev->data;

#ifdef CONFIG_UART_ASYNC_API
	const struct gd32_usart_config *const cfg = dev->config;

	if (GD32_USART_IRQ(cfg->reg, flag_get, FLAG_IDLE) == SET) {
		usart_gd32_rx_idle_clear(cfg->reg);
		usart_gd32_rx_idle(dev);
	}

	if (data->dma_tx.busy && data->dma_tx.dma_done &&
	    GD32_USART_IRQ(cfg->reg, flag_get, FLAG_TC) == SET) {
		const uint8_t *buf;
		size_t sent;

		if (usart_gd32_tx_stop(dev, &buf, &sent)) {
			usart_gd32_tx_complete(dev, UART_TX_DONE, buf, sent);
		}
	}
#endif /* CONFIG_UART_ASYNC_API */

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	if (data->user_cb) {
		data->user_cb(dev, data->user_data);
	}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API */

#ifdef CONFIG_UART_ASYNC_API
static void usart_gd32_async_callback(const struct device *dev, struct uart_event *evt)
{
	struct gd32_usart_data *const data = dev->data;
	unsigned int key = irq_lock();
	uart_callback_t cb = data->async_cb;
	void *user_data = data->async_user_data;

	irq_unlock(key);
	if (cb != NULL) {
		cb(dev, evt, user_data);
	}
}

static void usart_gd32_rx_idle_clear(uint32_t reg)
{
#if defined(CONFIG_SOC_SERIES_GD32E50X)
	if (reg == USART5) {
		usart5_flag_clear(reg, USART5_FLAG_IDLE);
		return;
	}
#endif
#if defined(USART_RDATA)
	usart_flag_clear(reg, USART_FLAG_IDLE);
#else
	/* On USARTs with a shared data register, reading STAT then DATA clears IDLE. */
	(void)USART_STAT(reg);
	(void)USART_DATA(reg);
#endif
}

static bool usart_gd32_async_ready(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	return device_is_ready(cfg->dma_tx.dev) && device_is_ready(cfg->dma_rx.dev);
}

static bool usart_gd32_dma_buf_valid(const uint8_t *buf, size_t len)
{
	/* Each byte consumes one count in the 16-bit DMA transfer counter. */
	return buf != NULL && len > 0U && len <= UINT16_MAX;
}

static int usart_gd32_dma_request_channel(const struct gd32_usart_dma_config *dma,
					  struct gd32_usart_dma_data *dma_data)
{
	uint32_t ch_filter;
	int ret;

	if (dma_data->requested) {
		return 0;
	}

	if (dma->channel >= NUM_BITS(ch_filter)) {
		return -EINVAL;
	}

	ch_filter = BIT(dma->channel);
	ret = dma_request_channel(dma->dev, &ch_filter);
	if (ret < 0) {
		return ret;
	}

	dma_data->requested = true;

	return 0;
}

static void usart_gd32_dma_release_channel(const struct gd32_usart_dma_config *dma,
					   struct gd32_usart_dma_data *dma_data)
{
	if (!dma_data->requested) {
		return;
	}

	dma_release_channel(dma->dev, dma->channel);
	dma_data->requested = false;
}

/*
 * Tear down an in-flight TX and take ownership of its completion. The transfer
 * can be ended by the USART TC interrupt, by a DMA error callback or by
 * uart_tx_abort() from a thread, so the teardown runs with interrupts locked
 * and only the first caller gets true. Any path that loses the race sees
 * busy == false and must not emit an event.
 */
static bool usart_gd32_tx_stop(const struct device *dev, const uint8_t **buf, size_t *sent)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	struct dma_status status = {0};
	unsigned int key;

	key = irq_lock();

	if (!data->dma_tx.busy) {
		irq_unlock(key);
		return false;
	}

	if (data->dma_tx.dma_done) {
		*sent = data->dma_tx.len;
	} else if (dma_get_status(cfg->dma_tx.dev, cfg->dma_tx.channel, &status) == 0) {
		*sent = data->dma_tx.len - MIN(data->dma_tx.len, status.pending_length);
	} else {
		*sent = 0U;
	}
	*buf = data->tx_buf;

	GD32_USART_IRQ(cfg->reg, disable, TC);
	(void)dma_stop(cfg->dma_tx.dev, cfg->dma_tx.channel);
	usart_dma_transmit_config(cfg->reg, USART_TRANSMIT_DMA_DISABLE);

	data->dma_tx.busy = false;
	data->dma_tx.dma_done = false;
	usart_gd32_dma_release_channel(&cfg->dma_tx, &data->dma_tx);

	irq_unlock(key);

	return true;
}

static void usart_gd32_tx_complete(const struct device *dev, enum uart_event_type type,
				   const uint8_t *buf, size_t len)
{
	struct uart_event evt = {
		.type = type,
		.data.tx = {
			.buf = buf,
			.len = len,
		},
	};

	usart_gd32_async_callback(dev, &evt);
}

static void usart_gd32_dma_tx_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				 int status)
{
	const struct device *dev = user_data;
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	unsigned int key;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if (status != 0) {
		const uint8_t *buf;
		size_t sent;

		if (usart_gd32_tx_stop(dev, &buf, &sent)) {
			usart_gd32_tx_complete(dev, UART_TX_ABORTED, buf, sent);
		}

		return;
	}

	/*
	 * The DMA has written the last byte to TDATA, but the shift register is
	 * still busy. Wait for the USART TC flag before reporting UART_TX_DONE.
	 */
	key = irq_lock();

	if (data->dma_tx.busy) {
		data->dma_tx.dma_done = true;
		GD32_USART_IRQ(cfg->reg, enable, TC);
	}

	irq_unlock(key);
}

static void usart_gd32_dma_rx_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				 int status);

static void usart_gd32_rx_release(const struct device *dev, uint8_t *buf)
{
	struct uart_event release_evt = {
		.type = UART_RX_BUF_RELEASED,
		.data.rx_buf = {
			.buf = buf,
		},
	};

	usart_gd32_async_callback(dev, &release_evt);
}

static void usart_gd32_rx_request(const struct device *dev)
{
	struct uart_event request_evt = {
		.type = UART_RX_BUF_REQUEST,
	};

	usart_gd32_async_callback(dev, &request_evt);
}

static void usart_gd32_rx_disabled(const struct device *dev)
{
	struct uart_event disabled_evt = {
		.type = UART_RX_DISABLED,
	};

	usart_gd32_async_callback(dev, &disabled_evt);
}

static bool usart_gd32_rx_timeout_enabled(const struct device *dev)
{
	struct gd32_usart_data *const data = dev->data;

	return data->dma_rx.timeout_us != SYS_FOREVER_US;
}

static void usart_gd32_rx_idle_enable(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	if (!usart_gd32_rx_timeout_enabled(dev)) {
		return;
	}

	usart_gd32_rx_idle_clear(cfg->reg);
	GD32_USART_IRQ(cfg->reg, enable, IDLE);
}

static size_t usart_gd32_rx_received_len(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	struct dma_status status = {0};

	if (dma_get_status(cfg->dma_rx.dev, cfg->dma_rx.channel, &status) != 0) {
		return 0U;
	}

	return data->dma_rx.len - MIN(data->dma_rx.len, status.pending_length);
}

static int usart_gd32_dma_configure(const struct device *dev, enum gd32_usart_dma_dir dir,
				    const uint8_t *buf, size_t len)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	const struct gd32_usart_dma_config *dma;
	struct gd32_usart_dma_data *dma_data;
	int ret;

	if (dir == GD32_USART_DMA_TX) {
		dma = &cfg->dma_tx;
		dma_data = &data->dma_tx;
	} else {
		dma = &cfg->dma_rx;
		dma_data = &data->dma_rx;
	}

	if (!device_is_ready(dma->dev)) {
		return -ENODEV;
	}

	ret = usart_gd32_dma_request_channel(dma, dma_data);
	if (ret < 0) {
		return ret;
	}

	memset(&dma_data->config, 0, sizeof(dma_data->config));
	memset(&dma_data->block, 0, sizeof(dma_data->block));

	dma_data->config.dma_slot = dma->slot;
	dma_data->config.channel_priority = GD32_DMA_CONFIG_PRIORITY(dma->config);
	dma_data->config.block_count = 1U;
	dma_data->config.head_block = &dma_data->block;
	dma_data->config.user_data = (void *)dev;
	dma_data->config.source_burst_length = 1U;
	dma_data->config.dest_burst_length = 1U;
	dma_data->config.source_data_size = 1U;
	dma_data->config.dest_data_size = 1U;

	dma_data->block.block_size = len;

	if (dir == GD32_USART_DMA_TX) {
		dma_data->config.channel_direction = MEMORY_TO_PERIPHERAL;
		dma_data->config.dma_callback = usart_gd32_dma_tx_cb;
		dma_data->block.source_address = (uint32_t)(uintptr_t)buf;
		dma_data->block.dest_address = (uint32_t)(uintptr_t)GD32_USART_TX_ADDR(cfg->reg);
		dma_data->block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		dma_data->block.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	} else {
		dma_data->config.channel_direction = PERIPHERAL_TO_MEMORY;
		dma_data->config.dma_callback = usart_gd32_dma_rx_cb;
		dma_data->block.source_address = (uint32_t)(uintptr_t)GD32_USART_RX_ADDR(cfg->reg);
		dma_data->block.dest_address = (uint32_t)(uintptr_t)buf;
		dma_data->block.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		dma_data->block.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	}

	ret = dma_config(dma->dev, dma->channel, &dma_data->config);
	if (ret < 0) {
		usart_gd32_dma_release_channel(dma, dma_data);
	}

	return ret;
}

static int usart_gd32_rx_start(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	int ret;

	ret = usart_gd32_dma_configure(dev, GD32_USART_DMA_RX, buf, len);
	if (ret < 0) {
		return ret;
	}

	ret = dma_start(cfg->dma_rx.dev, cfg->dma_rx.channel);
	if (ret < 0) {
		usart_gd32_dma_release_channel(&cfg->dma_rx, &data->dma_rx);
		return ret;
	}

	data->rx_buf = buf;
	data->dma_rx.len = len;
	data->dma_rx.offset = 0U;
	data->rx_state = GD32_RX_ACTIVE;
	data->rx_ready_len = 0U;
	data->rx_idle_len = 0U;
	data->rx_request_pending = true;

	return 0;
}

static void usart_gd32_rx_stop(const struct device *dev)
{
	const struct gd32_usart_config *cfg = dev->config;

	usart_dma_receive_config(cfg->reg, USART_RECEIVE_DMA_DISABLE);
	GD32_USART_IRQ(cfg->reg, disable, IDLE);
	(void)dma_stop(cfg->dma_rx.dev, cfg->dma_rx.channel);
}

static struct uart_event_rx usart_gd32_rx_range(const struct gd32_usart_data *data)
{
	return (struct uart_event_rx){
		.buf = data->rx_buf,
		.offset = data->dma_rx.offset,
		.len = data->rx_ready_len - MIN(data->rx_ready_len, data->dma_rx.offset),
	};
}

static void usart_gd32_rx_release_ready(const struct device *dev, struct uart_event *rdy)
{
	uint8_t *buf = rdy->data.rx.buf;

	if (rdy->data.rx.len > 0U) {
		usart_gd32_async_callback(dev, rdy);
	}
	usart_gd32_rx_release(dev, buf);
}

static void usart_gd32_rx_finish(const struct device *dev, unsigned int key, struct uart_event *rdy)
{
	const struct gd32_usart_config *cfg = dev->config;
	struct gd32_usart_data *data = dev->data;
	enum gd32_usart_rx_state state = data->rx_state;
	uint8_t *next = data->dma_rx.next_buf;

	data->dma_rx.next_buf = NULL;
	data->rx_buf = NULL;
	data->rx_state = GD32_RX_RELEASING;
	data->rx_request_pending = false;
	usart_gd32_dma_release_channel(&cfg->dma_rx, &data->dma_rx);
	irq_unlock(key);

	if (state == GD32_RX_ERROR) {
		struct uart_event stopped = {
			.type = UART_RX_STOPPED,
			.data.rx_stop.reason = UART_ERROR_OVERRUN,
			.data.rx_stop.data = rdy->data.rx,
		};

		usart_gd32_async_callback(dev, &stopped);
	}
	usart_gd32_rx_release_ready(dev, rdy);
	if (next != NULL) {
		usart_gd32_rx_release(dev, next);
	}
}

/* Enter with IRQs locked. One caller delivers RX events, including reentrant requests. */
static void usart_gd32_rx_notify(const struct device *dev, unsigned int key)
{
	struct gd32_usart_data *data = dev->data;

	if (data->rx_notifying) {
		irq_unlock(key);
		return;
	}

	data->rx_notifying = true;
	for (;;) {
		struct uart_event rdy = {
			.type = UART_RX_RDY,
			.data.rx = usart_gd32_rx_range(data),
		};

		if (data->rx_completed.buf != NULL) {
			rdy.data.rx = data->rx_completed;
			data->rx_completed.buf = NULL;
			irq_unlock(key);
			usart_gd32_rx_release_ready(dev, &rdy);
		} else if (data->rx_state == GD32_RX_RELEASING) {
			data->rx_state = GD32_RX_IDLE;
			irq_unlock(key);
			usart_gd32_rx_disabled(dev);
		} else if (data->rx_state == GD32_RX_STOPPING || data->rx_state == GD32_RX_ERROR) {
			usart_gd32_rx_finish(dev, key, &rdy);
		} else if (data->rx_request_pending) {
			data->rx_request_pending = false;
			irq_unlock(key);
			usart_gd32_rx_request(dev);
		} else if (data->rx_state == GD32_RX_ACTIVE && rdy.data.rx.len > 0U) {
			data->dma_rx.offset = data->rx_ready_len;
			irq_unlock(key);
			usart_gd32_async_callback(dev, &rdy);
		} else {
			data->rx_notifying = false;
			irq_unlock(key);
			return;
		}
		key = irq_lock();
	}
}

static void usart_gd32_dma_rx_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				 int status)
{
	const struct device *dev = user_data;
	struct gd32_usart_data *data = dev->data;
	unsigned int key = irq_lock();

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if (data->rx_state != GD32_RX_ACTIVE) {
		irq_unlock(key);
		return;
	}

	if (status != 0) {
		usart_gd32_rx_stop(dev);
		data->rx_ready_len = usart_gd32_rx_received_len(dev);
		data->rx_state = GD32_RX_ERROR;
	} else {
		data->rx_ready_len = data->dma_rx.len;
		data->rx_state = GD32_RX_STOPPING;
		if (data->dma_rx.next_buf != NULL) {
			struct uart_event_rx completed = usart_gd32_rx_range(data);
			bool idle_at_end = data->rx_idle_len == data->dma_rx.len;

			/* Keep DMA running even if a timeout callback is using the old buffer. */
			if (usart_gd32_rx_start(dev, data->dma_rx.next_buf,
						data->dma_rx.next_len) == 0) {
				data->rx_completed = completed;
				data->dma_rx.next_buf = NULL;
				/* IDLE may have fired while the completed buffer was still full. */
				if (idle_at_end) {
					usart_gd32_rx_idle(dev);
				}
			}
		}
		if (data->rx_state == GD32_RX_STOPPING) {
			usart_gd32_rx_stop(dev);
		}
	}
	usart_gd32_rx_notify(dev, key);
}

static void usart_gd32_rx_idle(const struct device *dev)
{
	struct gd32_usart_data *const data = dev->data;
	size_t len;

	if (data->rx_state != GD32_RX_ACTIVE || !usart_gd32_rx_timeout_enabled(dev)) {
		return;
	}

	len = usart_gd32_rx_received_len(dev);
	if (len <= data->dma_rx.offset) {
		return;
	}

	data->rx_idle_len = len;
	(void)k_work_reschedule(&data->dma_rx.timeout_work, K_USEC(data->dma_rx.timeout_us));
}

static void usart_gd32_rx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct gd32_usart_dma_data *dma_rx =
		CONTAINER_OF(dwork, struct gd32_usart_dma_data, timeout_work);
	const struct device *dev = dma_rx->uart_dev;
	struct gd32_usart_data *data = dev->data;
	unsigned int key;

	key = irq_lock();

	/* A queued timeout can outlive its buffer or a more recent IDLE interrupt. */
	if (data->rx_state != GD32_RX_ACTIVE || data->rx_idle_len <= dma_rx->offset ||
	    k_work_delayable_remaining_get(dwork) > 0 ||
	    data->rx_idle_len != usart_gd32_rx_received_len(dev)) {
		irq_unlock(key);
		return;
	}

	data->rx_ready_len = data->rx_idle_len;
	usart_gd32_rx_notify(dev, key);
}

static int usart_gd32_callback_set(const struct device *dev, uart_callback_t callback,
				   void *user_data)
{
	struct gd32_usart_data *const data = dev->data;
	unsigned int key;

	if (!usart_gd32_async_ready(dev)) {
		return -ENOSYS;
	}

	key = irq_lock();

	data->async_cb = callback;
	data->async_user_data = user_data;

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->user_cb = NULL;
	data->user_data = NULL;
#endif

	irq_unlock(key);

	return 0;
}

static int usart_gd32_tx(const struct device *dev, const uint8_t *buf, size_t len, int32_t timeout)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	unsigned int key;
	int ret;

	ARG_UNUSED(timeout);

	if (!usart_gd32_dma_buf_valid(buf, len)) {
		return -EINVAL;
	}

	key = irq_lock();
	if (data->dma_tx.busy) {
		ret = -EBUSY;
		goto unlock;
	}

	ret = usart_gd32_dma_configure(dev, GD32_USART_DMA_TX, buf, len);
	if (ret < 0) {
		goto unlock;
	}

	data->tx_buf = buf;
	data->dma_tx.len = len;
	data->dma_tx.busy = true;
	data->dma_tx.dma_done = false;
	GD32_USART_IRQ(cfg->reg, disable, TC);
	GD32_USART_IRQ(cfg->reg, flag_clear, FLAG_TC);
	usart_dma_transmit_config(cfg->reg, USART_TRANSMIT_DMA_ENABLE);

	ret = dma_start(cfg->dma_tx.dev, cfg->dma_tx.channel);
	if (ret < 0) {
		usart_dma_transmit_config(cfg->reg, USART_TRANSMIT_DMA_DISABLE);
		data->dma_tx.busy = false;
		usart_gd32_dma_release_channel(&cfg->dma_tx, &data->dma_tx);
	}

unlock:
	irq_unlock(key);
	return ret;
}

static int usart_gd32_tx_abort(const struct device *dev)
{
	const uint8_t *buf;
	size_t sent;

	if (!usart_gd32_tx_stop(dev, &buf, &sent)) {
		return -EFAULT;
	}

	usart_gd32_tx_complete(dev, UART_TX_ABORTED, buf, sent);

	return 0;
}

static int usart_gd32_rx_enable(const struct device *dev, uint8_t *buf, size_t len, int32_t timeout)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	unsigned int key;
	int ret;

	if (!usart_gd32_dma_buf_valid(buf, len)) {
		return -EINVAL;
	}

	if (timeout < 0 && timeout != SYS_FOREVER_US) {
		return -EINVAL;
	}

	key = irq_lock();
	if (data->rx_state != GD32_RX_IDLE) {
		irq_unlock(key);
		return -EBUSY;
	}

	data->dma_rx.timeout_us = timeout;
	ret = usart_gd32_rx_start(dev, buf, len);
	if (ret < 0) {
		irq_unlock(key);
		return ret;
	}

	/* Toggling the RX DMA request at a buffer boundary can lose a pending byte. */
	GD32_USART_IRQ(cfg->reg, disable, RBNE);
	usart_gd32_rx_idle_enable(dev);
	usart_dma_receive_config(cfg->reg, USART_RECEIVE_DMA_ENABLE);
	usart_gd32_rx_notify(dev, key);
	return 0;
}

static int usart_gd32_rx_disable(const struct device *dev)
{
	struct gd32_usart_data *data = dev->data;
	unsigned int key = irq_lock();

	if (data->rx_state != GD32_RX_ACTIVE) {
		irq_unlock(key);
		return -EFAULT;
	}

	usart_gd32_rx_stop(dev);
	data->rx_ready_len = usart_gd32_rx_received_len(dev);
	data->rx_state = GD32_RX_STOPPING;
	usart_gd32_rx_notify(dev, key);
	return 0;
}

static int usart_gd32_rx_buf_rsp(const struct device *dev, uint8_t *buf, size_t len)
{
	struct gd32_usart_data *const data = dev->data;
	unsigned int key;
	int ret = 0;

	if (!usart_gd32_dma_buf_valid(buf, len)) {
		return -EINVAL;
	}

	key = irq_lock();
	if (data->rx_state != GD32_RX_ACTIVE) {
		ret = -EACCES;
		goto unlock;
	}

	if (data->dma_rx.next_buf != NULL || data->rx_completed.buf != NULL) {
		ret = -EBUSY;
		goto unlock;
	}

	data->dma_rx.next_buf = buf;
	data->dma_rx.next_len = len;

unlock:
	irq_unlock(key);
	return ret;
}
#endif /* CONFIG_UART_ASYNC_API */

static int usart_gd32_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	uint32_t word_length;
	uint32_t parity;
	int ret;

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	/**
	 * In order to keep the transfer data size to 8 bits(1 byte),
	 * append word length to 9BIT if parity bit enabled.
	 */
	switch (cfg->parity) {
	case UART_CFG_PARITY_NONE:
		parity = USART_PM_NONE;
		word_length = USART_WL_8BIT;
		break;
	case UART_CFG_PARITY_ODD:
		parity = USART_PM_ODD;
		word_length = USART_WL_9BIT;
		break;
	case UART_CFG_PARITY_EVEN:
		parity = USART_PM_EVEN;
		word_length = USART_WL_9BIT;
		break;
	default:
		return -ENOTSUP;
	}

	(void)clock_control_on(GD32_CLOCK_CONTROLLER,
			       (clock_control_subsys_t)&cfg->clkid);

	(void)reset_line_toggle_dt(&cfg->reset);

	usart_baudrate_set(cfg->reg, data->baud_rate);
	usart_parity_config(cfg->reg, parity);
	usart_word_length_set(cfg->reg, word_length);
	/* Default to 1 stop bit */
	usart_stop_bit_set(cfg->reg, USART_STB_1BIT);
	usart_receive_config(cfg->reg, USART_RECEIVE_ENABLE);
	usart_transmit_config(cfg->reg, USART_TRANSMIT_ENABLE);
	usart_enable(cfg->reg);

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) || defined(CONFIG_UART_ASYNC_API)
	cfg->irq_config_func(dev);
#endif /* CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API */
#ifdef CONFIG_UART_ASYNC_API
	data->dma_tx.uart_dev = dev;
	data->dma_rx.uart_dev = dev;
	data->dma_rx.timeout_us = SYS_FOREVER_US;
	k_work_init_delayable(&data->dma_rx.timeout_work, usart_gd32_rx_timeout);
#endif /* CONFIG_UART_ASYNC_API */
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	/* Initialize runtime configuration from Devicetree defaults */
	data->parity = cfg->parity;
	data->data_bits = UART_CFG_DATA_BITS_8;
	data->stop_bits = UART_CFG_STOP_BITS_1;
	data->flow_ctrl = UART_CFG_FLOW_CTRL_NONE;
	data->initialized = true;
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */
	return 0;
}

static int usart_gd32_poll_in(const struct device *dev, unsigned char *c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;
	uint32_t status;

	status = usart_flag_get(cfg->reg, USART_FLAG_RBNE);

	if (!status) {
		return -EPERM;
	}

	*c = usart_data_receive(cfg->reg);

	return 0;
}

static void usart_gd32_poll_out(const struct device *dev, unsigned char c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	usart_data_transmit(cfg->reg, c);

	while (usart_flag_get(cfg->reg, USART_FLAG_TBE) == RESET) {
		;
	}
}

static int usart_gd32_err_check(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;
	uint32_t status = USART_STAT(cfg->reg);
	int errors = 0;

	if (status & USART_FLAG_ORERR) {
		usart_flag_clear(cfg->reg, USART_FLAG_ORERR);

		errors |= UART_ERROR_OVERRUN;
	}

	if (status & USART_FLAG_PERR) {
		usart_flag_clear(cfg->reg, USART_FLAG_PERR);

		errors |= UART_ERROR_PARITY;
	}

	if (status & USART_FLAG_FERR) {
		usart_flag_clear(cfg->reg, USART_FLAG_FERR);

		errors |= UART_ERROR_FRAMING;
	}

	usart_flag_clear(cfg->reg, USART_FLAG_NERR);

	return errors;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
static int usart_gd32_configure(const struct device *dev, const struct uart_config *cfg_new)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	uint32_t parity_bits;
	uint32_t word_length;
	uint32_t stop_bits_hw;

	if (cfg_new == NULL) {
		return -EINVAL;
	}

	if (cfg_new->baudrate == 0U) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_SOC_SERIES_GD32F4XX)) {
		uint16_t clkid = cfg->clkid;
		uint32_t rate;
		int ret;

		ret = clock_control_get_rate(GD32_CLOCK_CONTROLLER, &clkid, &rate);
		if (ret != 0) {
			return ret;
		}
		/* In 16x oversampling mode the 16-bit divider must be at least 16. */
		if (cfg_new->baudrate > rate / 16U ||
		    DIV_ROUND_CLOSEST(rate, cfg_new->baudrate) > (uint32_t)UINT16_MAX) {
			return -ENOTSUP;
		}
	}

	if (cfg_new->flow_ctrl != UART_CFG_FLOW_CTRL_NONE) {
		return -ENOTSUP;
	}

	switch (cfg_new->parity) {
	case UART_CFG_PARITY_NONE:
		parity_bits = USART_PM_NONE;
		break;
	case UART_CFG_PARITY_ODD:
		parity_bits = USART_PM_ODD;
		break;
	case UART_CFG_PARITY_EVEN:
		parity_bits = USART_PM_EVEN;
		break;
	default:
		return -EINVAL;
	}

	switch (cfg_new->data_bits) {
	case UART_CFG_DATA_BITS_8:
	case UART_CFG_DATA_BITS_7:
		break;
	case UART_CFG_DATA_BITS_5:
	case UART_CFG_DATA_BITS_6:
	case UART_CFG_DATA_BITS_9:
		return -ENOTSUP;
	default:
		return -EINVAL;
	}

	if (cfg_new->data_bits == UART_CFG_DATA_BITS_7 && cfg_new->parity == UART_CFG_PARITY_NONE) {
		return -ENOTSUP;
	}

	/* Map word length depending on requested data bits and parity */
	if (cfg_new->parity == UART_CFG_PARITY_NONE) {
		/* 8N* uses 8-bit word length */
		word_length = USART_WL_8BIT;
	} else {
		/* With parity: 8 data bits -> 9-bit word length, 7 data bits -> 8-bit */
		word_length = (cfg_new->data_bits == UART_CFG_DATA_BITS_8) ? USART_WL_9BIT
									   : USART_WL_8BIT;
	}

	switch (cfg_new->stop_bits) {
	case UART_CFG_STOP_BITS_1:
		stop_bits_hw = USART_STB_1BIT;
		break;
	case UART_CFG_STOP_BITS_2:
		stop_bits_hw = USART_STB_2BIT;
		break;
	default:
		return -EINVAL;
	}

	if (data->baud_rate == cfg_new->baudrate && data->parity == cfg_new->parity &&
	    data->data_bits == cfg_new->data_bits && data->stop_bits == cfg_new->stop_bits &&
	    data->flow_ctrl == cfg_new->flow_ctrl) {
		return 0;
	}

	unsigned int key = irq_lock();

	usart_disable(cfg->reg);

	usart_parity_config(cfg->reg, parity_bits);
	usart_word_length_set(cfg->reg, word_length);
	usart_stop_bit_set(cfg->reg, stop_bits_hw);
	usart_baudrate_set(cfg->reg, cfg_new->baudrate);

	usart_receive_config(cfg->reg, USART_RECEIVE_ENABLE);
	usart_transmit_config(cfg->reg, USART_TRANSMIT_ENABLE);
	usart_enable(cfg->reg);

	irq_unlock(key);

	data->baud_rate = cfg_new->baudrate;
	data->parity = cfg_new->parity;
	data->data_bits = cfg_new->data_bits;
	data->stop_bits = cfg_new->stop_bits;
	data->flow_ctrl = cfg_new->flow_ctrl;

	return 0;
}

static int usart_gd32_config_get(const struct device *dev, struct uart_config *cfg_out)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct gd32_usart_data *const data = dev->data;

	if (cfg_out == NULL) {
		return -EINVAL;
	}

	if (!data->initialized) {
		return -ENODEV;
	}

	cfg_out->baudrate = data->baud_rate;
	cfg_out->parity = data->parity;
	cfg_out->stop_bits = data->stop_bits;
	cfg_out->data_bits = data->data_bits;
	cfg_out->flow_ctrl = data->flow_ctrl;

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
int usart_gd32_fifo_fill(const struct device *dev, const uint8_t *tx_data,
			 int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;
	int num_tx = 0U;

	while ((len - num_tx > 0) &&
	       usart_flag_get(cfg->reg, USART_FLAG_TBE)) {
		usart_data_transmit(cfg->reg, tx_data[num_tx++]);
	}

	return num_tx;
}

int usart_gd32_fifo_read(const struct device *dev, uint8_t *rx_data,
			 const int size)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;
	int num_rx = 0U;

	while ((size - num_rx > 0) &&
	       usart_flag_get(cfg->reg, USART_FLAG_RBNE)) {
		rx_data[num_rx++] = usart_data_receive(cfg->reg);
	}

	return num_rx;
}

void usart_gd32_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_enable(cfg->reg, USART_INT_TC);
}

void usart_gd32_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_disable(cfg->reg, USART_INT_TC);
}

int usart_gd32_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	return usart_flag_get(cfg->reg, USART_FLAG_TBE) &&
	       usart_interrupt_flag_get(cfg->reg, USART_INT_FLAG_TC);
}

int usart_gd32_irq_tx_complete(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	return usart_flag_get(cfg->reg, USART_FLAG_TC);
}

void usart_gd32_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_enable(cfg->reg, USART_INT_RBNE);
}

void usart_gd32_irq_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_disable(cfg->reg, USART_INT_RBNE);
}

int usart_gd32_irq_rx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	return usart_flag_get(cfg->reg, USART_FLAG_RBNE);
}

void usart_gd32_irq_err_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_enable(cfg->reg, USART_INT_ERR);
	usart_interrupt_enable(cfg->reg, USART_INT_PERR);
}

void usart_gd32_irq_err_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_disable(cfg->reg, USART_INT_ERR);
	usart_interrupt_disable(cfg->reg, USART_INT_PERR);
}

int usart_gd32_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct gd32_usart_config *const cfg = dev->config;

	return ((usart_flag_get(cfg->reg, USART_FLAG_RBNE) &&
		 usart_interrupt_flag_get(cfg->reg, USART_INT_FLAG_RBNE)) ||
		(usart_flag_get(cfg->reg, USART_FLAG_TC) &&
		 usart_interrupt_flag_get(cfg->reg, USART_INT_FLAG_TC)));
}

void usart_gd32_irq_callback_set(const struct device *dev,
				 uart_irq_callback_user_data_t cb,
				 void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct gd32_usart_data *const data = dev->data;
	unsigned int key = irq_lock();

	data->user_cb = cb;
	data->user_data = user_data;

#if defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->async_cb = NULL;
	data->async_user_data = NULL;
#endif

	irq_unlock(key);
}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

static DEVICE_API(uart, usart_gd32_driver_api) = {
	.poll_in = usart_gd32_poll_in,
	.poll_out = usart_gd32_poll_out,
	.err_check = usart_gd32_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = usart_gd32_configure,
	.config_get = usart_gd32_config_get,
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */
#ifdef CONFIG_UART_ASYNC_API
	.callback_set = usart_gd32_callback_set,
	.tx = usart_gd32_tx,
	.tx_abort = usart_gd32_tx_abort,
	.rx_enable = usart_gd32_rx_enable,
	.rx_disable = usart_gd32_rx_disable,
	.rx_buf_rsp = usart_gd32_rx_buf_rsp,
#endif /* CONFIG_UART_ASYNC_API */
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = usart_gd32_fifo_fill,
	.fifo_read = usart_gd32_fifo_read,
	.irq_tx_enable = usart_gd32_irq_tx_enable,
	.irq_tx_disable = usart_gd32_irq_tx_disable,
	.irq_tx_ready = usart_gd32_irq_tx_ready,
	.irq_tx_complete = usart_gd32_irq_tx_complete,
	.irq_rx_enable = usart_gd32_irq_rx_enable,
	.irq_rx_disable = usart_gd32_irq_rx_disable,
	.irq_rx_ready = usart_gd32_irq_rx_ready,
	.irq_err_enable = usart_gd32_irq_err_enable,
	.irq_err_disable = usart_gd32_irq_err_disable,
	.irq_is_pending = usart_gd32_irq_is_pending,
	.irq_callback_set = usart_gd32_irq_callback_set,
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
};

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) || defined(CONFIG_UART_ASYNC_API)
#define GD32_USART_IRQ_HANDLER(n)						\
	static void usart_gd32_config_func_##n(const struct device *dev)	\
	{									\
		IRQ_CONNECT(DT_INST_IRQN(n),					\
			    DT_INST_IRQ(n, priority),				\
			    usart_gd32_isr,					\
			    DEVICE_DT_INST_GET(n),				\
			    0);							\
		irq_enable(DT_INST_IRQN(n));					\
	}
#define GD32_USART_IRQ_HANDLER_FUNC_INIT(n)					\
	.irq_config_func = usart_gd32_config_func_##n
#else /* CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API */
#define GD32_USART_IRQ_HANDLER(n)
#define GD32_USART_IRQ_HANDLER_FUNC_INIT(n)
#endif /* CONFIG_UART_INTERRUPT_DRIVEN || CONFIG_UART_ASYNC_API */

#ifdef CONFIG_UART_ASYNC_API
#define GD32_USART_DMA_INITIALIZER(idx, dir)					\
	{									\
		.dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(idx, dir)),	\
		.channel = DT_INST_DMAS_CELL_BY_NAME(idx, dir, channel),		\
		.slot = DT_DMAS_CELL_BY_NAME_OR(DT_DRV_INST(idx), dir, slot, 0),	\
		.config = DT_INST_DMAS_CELL_BY_NAME(idx, dir, config),		\
		}

#define GD32_USART_DMA_INIT(idx, dir)						\
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(idx, dir),				\
		    (GD32_USART_DMA_INITIALIZER(idx, dir)), ({0}))

#define GD32_USART_DMA_CONFIG_INIT(n)						\
	.dma_tx = GD32_USART_DMA_INIT(n, tx),					\
	.dma_rx = GD32_USART_DMA_INIT(n, rx),
#else
#define GD32_USART_DMA_CONFIG_INIT(n)
#endif /* CONFIG_UART_ASYNC_API */

#define GD32_USART_INIT(n)							\
	PINCTRL_DT_INST_DEFINE(n);						\
	GD32_USART_IRQ_HANDLER(n)						\
	static struct gd32_usart_data usart_gd32_data_##n = {			\
		.baud_rate = DT_INST_PROP(n, current_speed),			\
	};									\
	static const struct gd32_usart_config usart_gd32_config_##n = {		\
		.reg = DT_INST_REG_ADDR(n),					\
		.clkid = DT_INST_CLOCKS_CELL(n, id),				\
		.reset = RESET_DT_SPEC_INST_GET(n),				\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),			\
		.parity = DT_INST_ENUM_IDX(n, parity),				\
		GD32_USART_DMA_CONFIG_INIT(n)					\
		 GD32_USART_IRQ_HANDLER_FUNC_INIT(n)				\
	};									\
	DEVICE_DT_INST_DEFINE(n, usart_gd32_init,				\
			      NULL,						\
			      &usart_gd32_data_##n,				\
			      &usart_gd32_config_##n, PRE_KERNEL_1,		\
			      CONFIG_SERIAL_INIT_PRIORITY,			\
			      &usart_gd32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(GD32_USART_INIT)
