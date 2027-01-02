/*
 * Copyright (c) 2018 Linaro Limited
 * Copyright (c) 2022 Arm Limited (or its affiliates). All rights reserved.
 * Copyright (c) 2023 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT arm_pl011
#define SBSA_COMPAT arm_sbsa_uart

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/init.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/irq.h>
#if defined(CONFIG_PINCTRL)
#include <zephyr/drivers/pinctrl.h>
#endif
#if defined(CONFIG_RESET)
#include <zephyr/drivers/reset.h>
#endif
#if defined(CONFIG_CLOCK_CONTROL)
#include <zephyr/drivers/clock_control.h>
#endif

#ifdef CONFIG_UART_ASYNC_API
#include <zephyr/cache.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/sys/minmax.h>
#endif

#ifdef CONFIG_CPU_CORTEX_M
#include <cmsis_compiler.h>
#endif

#include "uart_pl011_registers.h"

#define PL011_USE_IRQ                                                                              \
	(CONFIG_UART_INTERRUPT_DRIVEN &&                                                           \
	 (DT_ANY_COMPAT_HAS_PROP_STATUS_OKAY(arm_pl011, interrupts) ||                             \
	  DT_ANY_COMPAT_HAS_PROP_STATUS_OKAY(arm_sbsa_uart, interrupts)))

#ifdef CONFIG_UART_ASYNC_API
/* Characters per transmit DMA transfer */
#define PL011_ASYNC_TX_WORDS 64U
/* Characters per receive DMA transfer */
#define PL011_ASYNC_RX_WORDS 32U
/* A received word never has the reserved upper bits set */
#define PL011_ASYNC_RX_EMPTY UINT32_MAX
#define PL011_ASYNC_RX_ERROR_MASK GENMASK(11, 8)
#define PL011_ASYNC_RX_POLL_US 10000
#define PL011_ASYNC_RX_POLLS_PER_TIMEOUT 16

struct pl011_dma_stream {
	const struct device *dev;
	uint32_t slot;
};

struct pl011_async_config {
	struct pl011_dma_stream tx;
	struct pl011_dma_stream rx;
	/* Data register address as the DMA controller sees it */
	uintptr_t dr_addr;
	uint32_t *tx_words;
	/* One word per DMA buffer alignment unit */
	uint8_t *rx_ring;
	size_t rx_stride;
	struct dma_block_config *rx_blocks;
};

struct pl011_async_data {
	const struct device *dev;
	uart_callback_t callback;
	void *user_data;

	int32_t tx_channel;
	const uint8_t *tx_buf;
	size_t tx_len;
	size_t tx_sent;
	size_t tx_chunk;
	bool tx_dma_done;
	k_timepoint_t tx_deadline;
	struct k_work_delayable tx_work;

	int32_t rx_channel;
	bool rx_enabled;
	bool rx_activity;
	bool rx_draining;
	bool rx_disable_pending;
	bool rx_first_word;
	uint32_t rx_shutdowns;
	uint8_t *rx_buf;
	size_t rx_len;
	size_t rx_offset;
	size_t rx_pos;
	uint8_t *rx_next_buf;
	size_t rx_next_len;
	int32_t rx_timeout;
	k_timepoint_t rx_idle_deadline;
	uint32_t rx_ring_idx;
	struct k_work_delayable rx_work;
};
#endif /* CONFIG_UART_ASYNC_API */

struct pl011_config {
	DEVICE_MMIO_ROM;
#if defined(CONFIG_PINCTRL)
	const struct pinctrl_dev_config *pincfg;
#endif
#if defined(CONFIG_RESET)
	const struct reset_dt_spec reset;
#endif
#if defined(CONFIG_CLOCK_CONTROL)
	const struct device *clock_dev;
	clock_control_subsys_t clock_id;
#endif
#if PL011_USE_IRQ
	uart_irq_config_func_t irq_config_func;
#endif
#ifdef CONFIG_UART_ASYNC_API
	struct pl011_async_config async;
#endif
	bool fifo_disable;
	int (*clk_enable_func)(const struct device *dev, uint32_t clk);
	int (*pwr_on_func)(const struct device *dev);
};

/* Device data structure */
struct pl011_data {
	DEVICE_MMIO_RAM;
	struct uart_config uart_cfg;
	bool sbsa;		/* SBSA mode */
	uint32_t clk_freq;
#if PL011_USE_IRQ
	volatile bool sw_call_txdrdy;
	uart_irq_callback_user_data_t irq_cb;
	struct k_spinlock irq_cb_lock;
	void *irq_cb_data;
#endif
#ifdef CONFIG_UART_ASYNC_API
	struct pl011_async_data async;
#endif
};

/*
 * Include headers based on the presence of each specific compatible.
 */
#if DT_HAS_COMPAT_STATUS_OKAY(raspberrypi_pico_uart)
#include "uart_pl011_raspberrypi_pico.h"
#endif

/*
 * Define generic helper functions only if the generic "arm,pl011"
 * compatible is found.
 */
#if DT_HAS_COMPAT_STATUS_OKAY(arm_pl011)
static inline int pwr_on_arm_pl011(const struct device *dev)
{
	return 0;
}

static inline int clk_enable_arm_pl011(const struct device *dev, uint32_t clk)
{
	return 0;
}
#endif

/*
 * Conditionally define power management (PM) macros.
 */
/* No PM support in this driver */
#define PM_INST_DEFINE(n)
#define PM_INST_GET(n) NULL

static void pl011_enable(const struct device *dev)
{
	get_uart(dev)->cr |=  PL011_CR_UARTEN;
}

static void pl011_disable(const struct device *dev)
{
	get_uart(dev)->cr &= ~PL011_CR_UARTEN;
}

static void pl011_enable_fifo(const struct device *dev)
{
	get_uart(dev)->lcr_h |= PL011_LCRH_FEN;
}

static void pl011_disable_fifo(const struct device *dev)
{
	get_uart(dev)->lcr_h &= ~PL011_LCRH_FEN;
}

static void pl011_set_flow_control(const struct device *dev, bool rts, bool cts)
{
	volatile struct pl011_regs *uart = get_uart(dev);
	uint32_t cr = uart->cr;

	if (rts) {
		cr |= PL011_CR_RTSEn;
	} else {
		cr &= ~PL011_CR_RTSEn;
	}

	if (cts) {
		cr |= PL011_CR_CTSEn;
	} else {
		cr &= ~PL011_CR_CTSEn;
	}

	uart->cr = cr;
}

static int pl011_set_baudrate(const struct device *dev,
			      uint32_t clk, uint32_t baudrate)
{
	/* Avoiding float calculations, bauddiv is left shifted by 6 */
	uint64_t bauddiv = (((uint64_t)clk) << PL011_FBRD_WIDTH)
				/ (baudrate * 16U);
	volatile struct pl011_regs *uart = get_uart(dev);

	/* Valid bauddiv value
	 * uart_clk (min) >= 16 x baud_rate (max)
	 * uart_clk (max) <= 16 x 65535 x baud_rate (min)
	 */
	if ((bauddiv < (1u << PL011_FBRD_WIDTH))
		|| (bauddiv > (65535u << PL011_FBRD_WIDTH))) {
		return -ENOTSUP;
	}

	uart->ibrd = bauddiv >> PL011_FBRD_WIDTH;
	uart->fbrd = bauddiv & ((1u << PL011_FBRD_WIDTH) - 1u);

	barrier_dmem_fence_full();

	/* In order to internally update the contents of ibrd or fbrd, a
	 * lcr_h write must always be performed at the end
	 * ARM DDI 0183F, Pg 3-13
	 */
	uart->lcr_h = uart->lcr_h;

	return 0;
}

static bool pl011_is_readable(const struct device *dev)
{
	struct pl011_data *data = dev->data;
	volatile struct pl011_regs *uart = get_uart(dev);
	uint32_t cr = uart->cr;

	if (!data->sbsa &&
	    (!(cr & PL011_CR_UARTEN) || !(cr & PL011_CR_RXE))) {
		return false;
	}

	return (uart->fr & PL011_FR_RXFE) == 0U;
}

static int pl011_poll_in(const struct device *dev, unsigned char *c)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	volatile struct pl011_regs *uart = get_uart(dev);

	if (!pl011_is_readable(dev)) {
		return -1;
	}

	/* got a character */
	*c = (unsigned char)uart->dr;

	return 0;
}

static void pl011_poll_out(const struct device *dev,
					     unsigned char c)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	volatile struct pl011_regs *uart = get_uart(dev);

	/* Wait for space in FIFO */
	while (uart->fr & PL011_FR_TXFF) {
		; /* Wait */
	}

	/* Send a character */
	uart->dr = (uint32_t)c;
}

static int pl011_err_check(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	int errors = 0;
	uint32_t rsr;

	/* Clear the latched error status first, then re-read.
	 * RSR latches errors from the most recent DR read.
	 * Writing any value to ECR (same address, write side) clears
	 * all error flags.  We clear first so that after this call
	 * returns, RSR is clean and ready to latch errors from the
	 * next DR read.
	 */
	rsr = get_uart(dev)->rsr;
	get_uart(dev)->rsr = 0;

	if (rsr & PL011_RSR_ECR_OE) {
		errors |= UART_ERROR_OVERRUN;
	}

	if (rsr & PL011_RSR_ECR_BE) {
		errors |= UART_BREAK;
	}

	if (rsr & PL011_RSR_ECR_PE) {
		errors |= UART_ERROR_PARITY;
	}

	if (rsr & PL011_RSR_ECR_FE) {
		errors |= UART_ERROR_FRAMING;
	}

	return errors;
}

static int pl011_runtime_configure_internal(const struct device *dev,
					const struct uart_config *cfg,
					bool disable)
{
	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	volatile struct pl011_regs *uart = get_uart(dev);
	uint32_t lcrh;
	int ret = -ENOTSUP;

	if (data->sbsa) {
		goto out;
	}

	if (disable) {
		pl011_disable(dev);
		pl011_disable_fifo(dev);
	}

	lcrh = uart->lcr_h & ~(PL011_LCRH_FORMAT_MASK | PL011_LCRH_STP2);

	switch (cfg->parity) {
	case UART_CFG_PARITY_NONE:
		lcrh &= ~(BIT(1) | BIT(2));
		break;
	case UART_CFG_PARITY_ODD:
		lcrh |= PL011_LCRH_PARITY_ODD;
		break;
	case UART_CFG_PARITY_EVEN:
		lcrh |= PL011_LCRH_PARTIY_EVEN;
		break;
	default:
		goto enable;
	}

	switch (cfg->stop_bits) {
	case UART_CFG_STOP_BITS_1:
		lcrh &= ~(PL011_LCRH_STP2);
		break;
	case UART_CFG_STOP_BITS_2:
		lcrh |= PL011_LCRH_STP2;
		break;
	default:
		goto enable;
	}

	switch (cfg->data_bits) {
	case UART_CFG_DATA_BITS_5:
		lcrh |= PL011_LCRH_WLEN_SIZE(5) << PL011_LCRH_WLEN_SHIFT;
		break;
	case UART_CFG_DATA_BITS_6:
		lcrh |= PL011_LCRH_WLEN_SIZE(6) << PL011_LCRH_WLEN_SHIFT;
		break;
	case UART_CFG_DATA_BITS_7:
		lcrh |= PL011_LCRH_WLEN_SIZE(7) << PL011_LCRH_WLEN_SHIFT;
		break;
	case UART_CFG_DATA_BITS_8:
		lcrh |= PL011_LCRH_WLEN_SIZE(8) << PL011_LCRH_WLEN_SHIFT;
		break;
	default:
		goto enable;
	}

	switch (cfg->flow_ctrl) {
	case UART_CFG_FLOW_CTRL_NONE:
		pl011_set_flow_control(dev, false, false);
		break;
	case UART_CFG_FLOW_CTRL_RTS_CTS:
		pl011_set_flow_control(dev, true, true);
		break;
	default:
		goto enable;
	}

	/* Set baud rate */
	ret = pl011_set_baudrate(dev, data->clk_freq, cfg->baudrate);
	if (ret != 0) {
		goto enable;
	}

	/* Update settings */
	uart->lcr_h = lcrh;

	memcpy(&data->uart_cfg, cfg, sizeof(data->uart_cfg));

enable:
	if (disable) {
		if (!config->fifo_disable) {
			pl011_enable_fifo(dev);
		}
		pl011_enable(dev);
	}

out:
	return ret;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE

static int pl011_runtime_configure(const struct device *dev,
				const struct uart_config *cfg)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	return pl011_runtime_configure_internal(dev, cfg, true);
}

static int pl011_runtime_config_get(const struct device *dev,
				struct uart_config *cfg)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	struct pl011_data *data = dev->data;

	*cfg = data->uart_cfg;
	return 0;
}

#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

#if PL011_USE_IRQ
static int pl011_fifo_fill(const struct device *dev,
				    const uint8_t *tx_data, int len)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	volatile struct pl011_regs *uart = get_uart(dev);
	int num_tx = 0U;

	while (!(uart->fr & PL011_FR_TXFF) && (len - num_tx > 0)) {
		uart->dr = tx_data[num_tx++];
	}
	return num_tx;
}

static int pl011_fifo_read(const struct device *dev,
				    uint8_t *rx_data, const int len)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	volatile struct pl011_regs *uart = get_uart(dev);
	int num_rx = 0U;

	while ((len - num_rx > 0) && !(uart->fr & PL011_FR_RXFE)) {
		rx_data[num_rx++] = uart->dr;
	}

	return num_rx;
}

static void pl011_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	struct pl011_data *data = dev->data;
	volatile struct pl011_regs *uart = get_uart(dev);

	uart->imsc |= PL011_IMSC_TXIM;
	if (!data->sw_call_txdrdy) {
		return;
	}
	data->sw_call_txdrdy = false;

	/*
	 * Verify if the callback has been registered. Due to HW limitation, the
	 * first TX interrupt should be triggered by the software.
	 *
	 * PL011 TX interrupt is based on a transition through a level, rather
	 * than on the level itself[1]. So that, enable TX interrupt can not
	 * trigger TX interrupt if no data was filled to TX FIFO at the
	 * beginning.
	 *
	 * [1]: PrimeCell UART (PL011) Technical Reference Manual
	 *      functional-overview/interrupts
	 */
	if (!data->irq_cb) {
		return;
	}

	/*
	 * Execute callback while TX interrupt remains enabled. If
	 * uart_fifo_fill() is called with small amounts of data, the 1/8 TX
	 * FIFO threshold may never be reached, and the hardware TX interrupt
	 * will never trigger.
	 *
	 * Exit loop if CTS flow control is enabled and CTS is blocking
	 * transmission. CTS bit low means remote is not ready.
	 */
	while (uart->imsc & PL011_IMSC_TXIM) {
		/* If CTS flow control is enabled and CTS is blocking, exit loop */
		if ((uart->cr & PL011_CR_CTSEn) && !(uart->fr & PL011_FR_CTS)) {
			/* clear software flag to allow TX enable to be called again */
			data->sw_call_txdrdy = true;
			/* Enable CTS interrupt to resume when CTS clears */
			uart->imsc |= PL011_IMSC_CTSMIM;
			break;
		}
		K_SPINLOCK(&data->irq_cb_lock) {
			data->irq_cb(dev, data->irq_cb_data);
		}
	}
}

static void pl011_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	struct pl011_data *data = dev->data;
	volatile struct pl011_regs *uart = get_uart(dev);

	data->sw_call_txdrdy = true;
	/* Clear TX and CTS interrupts */
	uart->imsc &= ~(PL011_IMSC_TXIM | PL011_IMSC_CTSMIM);
}

static int pl011_irq_tx_complete(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	/* Check for UART is busy transmitting data. */
	return ((get_uart(dev)->fr & PL011_FR_BUSY) == 0);
}

static int pl011_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	struct pl011_data *data = dev->data;
	volatile struct pl011_regs *uart = get_uart(dev);

	if (!data->sbsa && !(uart->cr & PL011_CR_TXE)) {
		return false;
	}

	return ((uart->imsc & PL011_IMSC_TXIM) &&
		/* Check for TX interrupt status is set or TX FIFO is empty. */
		(uart->ris & PL011_RIS_TXRIS || uart->fr & PL011_FR_TXFE));
}

static void pl011_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	get_uart(dev)->imsc |= PL011_IMSC_RXIM | PL011_IMSC_RTIM;
}

static void pl011_irq_rx_disable(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	get_uart(dev)->imsc &= ~(PL011_IMSC_RXIM | PL011_IMSC_RTIM);
}

static int pl011_irq_rx_ready(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	volatile struct pl011_regs *uart = get_uart(dev);
	struct pl011_data *data = dev->data;

	if (!data->sbsa && !(uart->cr & PL011_CR_RXE)) {
		return false;
	}

	return ((uart->imsc & PL011_IMSC_RXIM) &&
		(!(uart->fr & PL011_FR_RXFE)));
}

static void pl011_irq_err_enable(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	/* enable framing, parity, break, and overrun */
	get_uart(dev)->imsc |= PL011_IMSC_ERROR_MASK;
}

static void pl011_irq_err_disable(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	get_uart(dev)->imsc &= ~PL011_IMSC_ERROR_MASK;
}

static int pl011_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	volatile struct pl011_regs *uart = get_uart(dev);

	return pl011_irq_rx_ready(dev) || pl011_irq_tx_ready(dev) ||
	       (uart->mis & PL011_IMSC_ERROR_MASK);
}

static void pl011_irq_callback_set(const struct device *dev,
					    uart_irq_callback_user_data_t cb,
					    void *cb_data)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	struct pl011_data *data = dev->data;
	uint32_t key = irq_lock();

	data->irq_cb = cb;
	data->irq_cb_data = cb_data;

#if defined(CONFIG_UART_ASYNC_API) && defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->async.callback = NULL;
	data->async.user_data = NULL;
#endif

	irq_unlock(key);
}
#endif /* PL011_USE_IRQ */

#ifdef CONFIG_UART_ASYNC_API
static void pl011_async_event(const struct device *dev, struct uart_event *evt)
{
	struct pl011_data *data = dev->data;

	if (data->async.callback != NULL) {
		data->async.callback(dev, evt, data->async.user_data);
	}
}

/* The DMA controller may be initialized after the UART */
/* Returns a negative value for a stream that cannot be used */
static int32_t pl011_async_channel_request(const struct pl011_dma_stream *stream)
{
	if ((stream->dev == NULL) || !device_is_ready(stream->dev)) {
		return -ENODEV;
	}

	return dma_request_channel(stream->dev, NULL);
}

/* Called with interrupts locked */
static void pl011_async_tx_finish(const struct device *dev, enum uart_event_type type)
{
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	struct uart_event evt = {
		.type = type,
		.data.tx.buf = async->tx_buf,
		.data.tx.len = async->tx_sent,
	};

	(void)k_work_cancel_delayable(&async->tx_work);
	get_uart(dev)->dmacr &= ~PL011_DMACR_TXDMAE;
	async->tx_buf = NULL;
	pl011_async_event(dev, &evt);
}

static int pl011_async_tx_chunk_start(const struct device *dev, dma_callback_t dma_callback)
{
	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	uint32_t *words = config->async.tx_words;
	size_t remaining = async->tx_len - async->tx_sent;
	size_t chunk = min(remaining, (size_t)PL011_ASYNC_TX_WORDS);
	size_t chunk_bytes = chunk * sizeof(uint32_t);
	struct dma_block_config block = {
		.source_address = (uintptr_t)words,
		.dest_address = config->async.dr_addr,
		.block_size = chunk_bytes,
		.source_addr_adj = DMA_ADDR_ADJ_INCREMENT,
		.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
	};
	struct dma_config dma_cfg = {
		.channel_direction = MEMORY_TO_PERIPHERAL,
		.dma_slot = config->async.tx.slot,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.block_count = 1,
		.head_block = &block,
		.dma_callback = dma_callback,
		.user_data = (void *)dev,
	};
	int ret;

	for (size_t i = 0; i < chunk; i++) {
		words[i] = async->tx_buf[async->tx_sent + i];
	}
	(void)sys_cache_data_flush_range(words, chunk_bytes);

	ret = dma_config(config->async.tx.dev, async->tx_channel, &dma_cfg);
	if (ret != 0) {
		return ret;
	}

	async->tx_chunk = chunk;

	return dma_start(config->async.tx.dev, async->tx_channel);
}

/*
 * The DMA transfer is over once the last character is in the FIFO. The
 * UART has no interrupt for the end of the transmission, so the busy flag
 * is polled once per character time. Called with interrupts locked.
 */
static void pl011_async_tx_wait_idle(const struct device *dev)
{
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	uint32_t baudrate = max(data->uart_cfg.baudrate, 1U);
	uint32_t char_time_us = (10U * USEC_PER_SEC) / baudrate;

	if ((get_uart(dev)->fr & PL011_FR_BUSY) == 0U) {
		pl011_async_tx_finish(dev, UART_TX_DONE);
		return;
	}

	(void)k_work_reschedule(&async->tx_work, K_USEC(char_time_us));
}

static void pl011_async_tx_dma_callback(const struct device *dma_dev, void *user_data,
					uint32_t channel, int status)
{
	const struct device *dev = user_data;
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	uint32_t key = irq_lock();

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if ((async->tx_buf == NULL) || async->tx_dma_done) {
		irq_unlock(key);
		return;
	}

	if (status < 0) {
		pl011_async_tx_finish(dev, UART_TX_ABORTED);
		irq_unlock(key);
		return;
	}

	async->tx_sent += async->tx_chunk;
	if (async->tx_sent == async->tx_len) {
		async->tx_dma_done = true;
		pl011_async_tx_wait_idle(dev);
	} else if (pl011_async_tx_chunk_start(dev, pl011_async_tx_dma_callback) != 0) {
		pl011_async_tx_finish(dev, UART_TX_ABORTED);
	} else {
		/* The next chunk is on its way */
	}

	irq_unlock(key);
}

static int pl011_async_tx(const struct device *dev, const uint8_t *buf, size_t len,
			  int32_t timeout)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	uint32_t key;
	int ret;

	if ((buf == NULL) || (len == 0)) {
		return -EINVAL;
	}

	key = irq_lock();

	if (async->tx_buf != NULL) {
		irq_unlock(key);
		return -EBUSY;
	}

	if (async->tx_channel < 0) {
		irq_unlock(key);
		return -ENOTSUP;
	}

	async->tx_buf = buf;
	async->tx_len = len;
	async->tx_sent = 0;
	async->tx_dma_done = false;
	get_uart(dev)->dmacr |= PL011_DMACR_TXDMAE;

	ret = pl011_async_tx_chunk_start(dev, pl011_async_tx_dma_callback);
	if (ret != 0) {
		get_uart(dev)->dmacr &= ~PL011_DMACR_TXDMAE;
		async->tx_buf = NULL;
		irq_unlock(key);
		return ret;
	}

	/* Without flow control nothing can hold the transfer back */
	async->tx_deadline = sys_timepoint_calc(K_FOREVER);
	if ((timeout != SYS_FOREVER_US) &&
	    (data->uart_cfg.flow_ctrl == UART_CFG_FLOW_CTRL_RTS_CTS)) {
		async->tx_deadline = sys_timepoint_calc(K_USEC(timeout));
		(void)k_work_reschedule(&async->tx_work, K_USEC(timeout));
	}

	irq_unlock(key);

	return 0;
}

static int pl011_async_tx_abort(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	struct dma_status status = {0};
	uint32_t key = irq_lock();
	size_t pending_words;

	if (async->tx_buf == NULL) {
		irq_unlock(key);
		return -EFAULT;
	}

	if (!async->tx_dma_done) {
		/* A paused controller moves no more words, which makes the count final */
		(void)dma_suspend(config->async.tx.dev, async->tx_channel);
		if (dma_get_status(config->async.tx.dev, async->tx_channel, &status) == 0) {
			pending_words = DIV_ROUND_UP(status.pending_length, sizeof(uint32_t));
			if (pending_words < async->tx_chunk) {
				async->tx_sent += async->tx_chunk - pending_words;
			}
		}
		(void)dma_stop(config->async.tx.dev, async->tx_channel);
	}

	pl011_async_tx_finish(dev, UART_TX_ABORTED);

	irq_unlock(key);

	return 0;
}

/* Runs at the transmit deadline and, once the DMA transfer is over, once per character */
static void pl011_async_tx_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct pl011_async_data *async = CONTAINER_OF(dwork, struct pl011_async_data, tx_work);
	uint32_t key = irq_lock();
	k_timeout_t remaining = sys_timepoint_timeout(async->tx_deadline);

	if (async->tx_buf == NULL) {
		/* The transfer ended before the work item ran */
	} else if (sys_timepoint_expired(async->tx_deadline)) {
		(void)pl011_async_tx_abort(async->dev);
	} else if (async->tx_dma_done) {
		pl011_async_tx_wait_idle(async->dev);
	} else if (!K_TIMEOUT_EQ(remaining, K_FOREVER)) {
		/* Armed for an earlier transfer */
		(void)k_work_reschedule(&async->tx_work, remaining);
	} else {
		/* No deadline to wait for */
	}

	irq_unlock(key);
}

static uint32_t *pl011_async_rx_word(const struct device *dev, uint32_t idx)
{
	const struct pl011_config *config = dev->config;

	return (uint32_t *)(config->async.rx_ring + (idx * config->async.rx_stride));
}

/* Called with interrupts locked */
static void pl011_async_rx_report(const struct device *dev)
{
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	struct uart_event evt = {
		.type = UART_RX_RDY,
		.data.rx.buf = async->rx_buf,
		.data.rx.offset = async->rx_offset,
		.data.rx.len = async->rx_pos - async->rx_offset,
	};

	if (evt.data.rx.len == 0) {
		return;
	}

	async->rx_offset = async->rx_pos;
	pl011_async_event(dev, &evt);
}

/* Called with interrupts locked */
static void pl011_async_rx_release(const struct device *dev, uint8_t **buf)
{
	struct uart_event evt = {
		.type = UART_RX_BUF_RELEASED,
		.data.rx_buf.buf = *buf,
	};

	if (*buf == NULL) {
		return;
	}

	*buf = NULL;
	pl011_async_event(dev, &evt);
}

/* Called with interrupts locked */
static void pl011_async_rx_shutdown(const struct device *dev)
{
	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	struct uart_event evt = {
		.type = UART_RX_DISABLED,
	};

	get_uart(dev)->dmacr &= ~PL011_DMACR_RXDMAE;
	(void)dma_stop(config->async.rx.dev, async->rx_channel);
	(void)k_work_cancel_delayable(&async->rx_work);
	async->rx_enabled = false;
	async->rx_disable_pending = false;
	async->rx_shutdowns++;

	pl011_async_rx_report(dev);
	pl011_async_rx_release(dev, &async->rx_buf);
	pl011_async_rx_release(dev, &async->rx_next_buf);
	pl011_async_event(dev, &evt);
}

/* Called with interrupts locked */
static void pl011_async_rx_buf_full(const struct device *dev)
{
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	uint8_t *full_buf = async->rx_buf;
	struct uart_event evt = {
		.type = UART_RX_BUF_REQUEST,
	};

	pl011_async_rx_report(dev);

	async->rx_buf = async->rx_next_buf;
	async->rx_len = async->rx_next_len;
	async->rx_next_buf = NULL;
	async->rx_offset = 0;
	async->rx_pos = 0;

	pl011_async_rx_release(dev, &full_buf);

	if (async->rx_buf == NULL) {
		pl011_async_rx_shutdown(dev);
		return;
	}

	pl011_async_event(dev, &evt);
}

/* Called with interrupts locked */
static void pl011_async_rx_error(const struct device *dev, uint32_t word)
{
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	struct uart_event evt = {
		.type = UART_RX_STOPPED,
		.data.rx_stop.data.buf = async->rx_buf,
		.data.rx_stop.data.offset = async->rx_offset,
		.data.rx_stop.data.len = async->rx_pos - async->rx_offset,
	};

	if ((word & PL011_DR_OE) != 0) {
		evt.data.rx_stop.reason = UART_ERROR_OVERRUN;
	} else if ((word & PL011_DR_BE) != 0) {
		evt.data.rx_stop.reason = UART_BREAK;
	} else if ((word & PL011_DR_PE) != 0) {
		evt.data.rx_stop.reason = UART_ERROR_PARITY;
	} else {
		evt.data.rx_stop.reason = UART_ERROR_FRAMING;
	}

	/* The shutdown reports the data received before the error */
	pl011_async_event(dev, &evt);
	pl011_async_rx_shutdown(dev);
}

/*
 * Move the words the DMA controller has written into the receive buffer.
 * A word is marked empty again once it is taken, which is how the next
 * call finds where the new ones start. A callback may ask to disable the
 * receiver, which is done once the drain is over. Called with interrupts
 * locked.
 */
static void pl011_async_rx_drain(const struct device *dev)
{
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;

	async->rx_draining = true;

	while (async->rx_enabled && !async->rx_disable_pending) {
		uint32_t *slot = pl011_async_rx_word(dev, async->rx_ring_idx);
		uint32_t word;

		(void)sys_cache_data_invd_range(slot, sizeof(*slot));
		word = *slot;
		if (word == PL011_ASYNC_RX_EMPTY) {
			break;
		}

		*slot = PL011_ASYNC_RX_EMPTY;
		(void)sys_cache_data_flush_range(slot, sizeof(*slot));
		async->rx_ring_idx = (async->rx_ring_idx + 1U) % PL011_ASYNC_RX_WORDS;

		if (async->rx_first_word) {
			/* The first character carries an overrun from before the enable */
			word &= ~PL011_DR_OE;
			async->rx_first_word = false;
		}

		if ((word & PL011_ASYNC_RX_ERROR_MASK) != 0) {
			pl011_async_rx_error(dev, word);
			break;
		}

		async->rx_buf[async->rx_pos] = (uint8_t)word;
		async->rx_pos++;
		async->rx_activity = true;

		if (async->rx_pos == async->rx_len) {
			pl011_async_rx_buf_full(dev);
		}
	}

	async->rx_draining = false;

	if (async->rx_enabled && async->rx_disable_pending) {
		pl011_async_rx_shutdown(dev);
	}
}

static void pl011_async_rx_dma_callback(const struct device *dma_dev, void *user_data,
					uint32_t channel, int status)
{
	const struct device *dev = user_data;
	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	uint32_t key = irq_lock();
	uint32_t shutdowns = async->rx_shutdowns;
	int ret = status;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	/* The words written before an error are taken as well */
	pl011_async_rx_drain(dev);

	if (async->rx_shutdowns != shutdowns) {
		/* The drain ended the reception, and a callback may have started another */
		irq_unlock(key);
		return;
	}

	/*
	 * The transfer stops when every word is written, and the FIFO of the
	 * UART holds what arrives until the words are taken and it is started
	 * again.
	 */
	if (async->rx_enabled && (ret >= 0)) {
		ret = dma_start(config->async.rx.dev, async->rx_channel);
	}

	if (async->rx_enabled && (ret < 0)) {
		pl011_async_rx_shutdown(dev);
	}

	irq_unlock(key);
}

/*
 * Report the received data once the line has been idle for the receive
 * timeout, and return how long the next poll can wait. Called with
 * interrupts locked.
 */
static k_timeout_t pl011_async_rx_idle_check(const struct device *dev, k_timeout_t period)
{
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	k_timepoint_t next_poll = sys_timepoint_calc(period);

	if (async->rx_activity) {
		async->rx_activity = false;
		async->rx_idle_deadline = sys_timepoint_calc(K_USEC(async->rx_timeout));
		return period;
	}

	if (async->rx_pos == async->rx_offset) {
		return period;
	}

	if (sys_timepoint_expired(async->rx_idle_deadline)) {
		pl011_async_rx_report(dev);
		return period;
	}

	/* The report may be due before the next poll */
	if (sys_timepoint_cmp(async->rx_idle_deadline, next_poll) < 0) {
		return sys_timepoint_timeout(async->rx_idle_deadline);
	}

	return period;
}

/*
 * The transfer gives no interrupt for a single character, so it is polled.
 * A character is noticed at most a sixteenth of the receive timeout late,
 * which is how late the idle report can be.
 */
static void pl011_async_rx_poll(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct pl011_async_data *async = CONTAINER_OF(dwork, struct pl011_async_data, rx_work);
	bool has_timeout = async->rx_timeout != SYS_FOREVER_US;
	int32_t period_us = PL011_ASYNC_RX_POLL_US;
	k_timeout_t delay;
	uint32_t key = irq_lock();

	if (!async->rx_enabled) {
		irq_unlock(key);
		return;
	}

	if (has_timeout) {
		period_us = max(async->rx_timeout / PL011_ASYNC_RX_POLLS_PER_TIMEOUT, 1);
	}

	delay = K_USEC(period_us);

	pl011_async_rx_drain(async->dev);

	if (async->rx_enabled && has_timeout) {
		delay = pl011_async_rx_idle_check(async->dev, delay);
	}

	if (async->rx_enabled) {
		(void)k_work_reschedule(&async->rx_work, delay);
	}

	irq_unlock(key);
}

static int pl011_async_rx_enable(const struct device *dev, uint8_t *buf, size_t len,
				 int32_t timeout)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	struct dma_block_config *blocks = config->async.rx_blocks;
	struct dma_config dma_cfg = {
		.channel_direction = PERIPHERAL_TO_MEMORY,
		.dma_slot = config->async.rx.slot,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.block_count = PL011_ASYNC_RX_WORDS,
		.head_block = blocks,
		.dma_callback = pl011_async_rx_dma_callback,
		.user_data = (void *)dev,
	};
	struct uart_event evt = {
		.type = UART_RX_BUF_REQUEST,
	};
	size_t ring_size = PL011_ASYNC_RX_WORDS * config->async.rx_stride;
	uint32_t *slot;
	uint32_t key;
	int ret;

	if ((buf == NULL) || (len == 0)) {
		return -EINVAL;
	}

	key = irq_lock();

	if (async->rx_enabled) {
		irq_unlock(key);
		return -EBUSY;
	}

	if (async->rx_channel < 0) {
		irq_unlock(key);
		return -ENOTSUP;
	}

	/* One word per block: the controller may hold back a partly filled block */
	for (uint32_t i = 0; i < PL011_ASYNC_RX_WORDS; i++) {
		slot = pl011_async_rx_word(dev, i);

		*slot = PL011_ASYNC_RX_EMPTY;
		blocks[i] = (struct dma_block_config){
			.source_address = config->async.dr_addr,
			.dest_address = (uintptr_t)slot,
			.block_size = sizeof(uint32_t),
			.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
			.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT,
		};

		if (i > 0U) {
			blocks[i - 1U].next_block = &blocks[i];
		}
	}
	(void)sys_cache_data_flush_and_invd_range(config->async.rx_ring, ring_size);

	ret = dma_config(config->async.rx.dev, async->rx_channel, &dma_cfg);
	if (ret != 0) {
		irq_unlock(key);
		return ret;
	}

	async->rx_buf = buf;
	async->rx_len = len;
	async->rx_offset = 0;
	async->rx_pos = 0;
	async->rx_next_buf = NULL;
	async->rx_timeout = timeout;
	async->rx_idle_deadline = sys_timepoint_calc(K_FOREVER);
	async->rx_activity = false;
	async->rx_disable_pending = false;
	async->rx_first_word = true;
	async->rx_ring_idx = 0;

	/* What was received while the receiver was disabled is stale */
	while ((get_uart(dev)->fr & PL011_FR_RXFE) == 0U) {
		(void)get_uart(dev)->dr;
	}

	get_uart(dev)->dmacr |= PL011_DMACR_RXDMAE;

	ret = dma_start(config->async.rx.dev, async->rx_channel);
	if (ret != 0) {
		get_uart(dev)->dmacr &= ~PL011_DMACR_RXDMAE;
		async->rx_buf = NULL;
		async->rx_len = 0;
		irq_unlock(key);
		return ret;
	}

	async->rx_enabled = true;
	pl011_async_event(dev, &evt);
	(void)k_work_reschedule(&async->rx_work, K_NO_WAIT);

	irq_unlock(key);

	return 0;
}

static int pl011_async_rx_buf_rsp(const struct device *dev, uint8_t *buf, size_t len)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	uint32_t key = irq_lock();
	int ret = 0;

	if ((buf == NULL) || (len == 0)) {
		ret = -EINVAL;
	} else if (!async->rx_enabled) {
		ret = -EACCES;
	} else if (async->rx_next_buf != NULL) {
		ret = -EBUSY;
	} else {
		async->rx_next_buf = buf;
		async->rx_next_len = len;
	}

	irq_unlock(key);

	return ret;
}

static int pl011_async_rx_disable(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	struct pl011_async_data *async = &data->async;
	uint32_t key = irq_lock();
	uint32_t shutdowns = async->rx_shutdowns;

	if (!async->rx_enabled) {
		irq_unlock(key);
		return -EFAULT;
	}

	if (async->rx_draining) {
		/* Called from a callback of the drain, which finishes the job */
		async->rx_disable_pending = true;
		irq_unlock(key);
		return 0;
	}

	/* Stop the controller first so that the drain takes every word received */
	get_uart(dev)->dmacr &= ~PL011_DMACR_RXDMAE;
	(void)dma_stop(config->async.rx.dev, async->rx_channel);

	/*
	 * Filling the last buffer shuts the receiver down as well, and the
	 * callback may have enabled it again by the time the drain returns.
	 */
	pl011_async_rx_drain(dev);
	if (async->rx_shutdowns == shutdowns) {
		pl011_async_rx_shutdown(dev);
	}

	irq_unlock(key);

	return 0;
}

static int pl011_async_callback_set(const struct device *dev, uart_callback_t callback,
				    void *user_data)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	uint32_t key;

	if ((config->async.tx.dev == NULL) && (config->async.rx.dev == NULL)) {
		return -ENOSYS;
	}

	key = irq_lock();

	data->async.callback = callback;
	data->async.user_data = user_data;

#if PL011_USE_IRQ && defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->irq_cb = NULL;
	data->irq_cb_data = NULL;
#endif

	irq_unlock(key);

	return 0;
}

#define PL011_ASYNC_API                                                                            \
	.callback_set = pl011_async_callback_set,                                                  \
	.tx = pl011_async_tx,                                                                      \
	.tx_abort = pl011_async_tx_abort,                                                          \
	.rx_enable = pl011_async_rx_enable,                                                        \
	.rx_buf_rsp = pl011_async_rx_buf_rsp,                                                      \
	.rx_disable = pl011_async_rx_disable,
#else
#define PL011_ASYNC_API
#endif /* CONFIG_UART_ASYNC_API */

static __maybe_unused DEVICE_API(uart, pl011_driver_api_noirq) = {
	.poll_in = pl011_poll_in,
	.poll_out = pl011_poll_out,
	.err_check = pl011_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = pl011_runtime_configure,
	.config_get = pl011_runtime_config_get,
#endif
	PL011_ASYNC_API
};

#if PL011_USE_IRQ
static DEVICE_API(uart, pl011_driver_api) = {
	.poll_in = pl011_poll_in,
	.poll_out = pl011_poll_out,
	.err_check = pl011_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = pl011_runtime_configure,
	.config_get = pl011_runtime_config_get,
#endif
	.fifo_fill = pl011_fifo_fill,
	.fifo_read = pl011_fifo_read,
	.irq_tx_enable = pl011_irq_tx_enable,
	.irq_tx_disable = pl011_irq_tx_disable,
	.irq_tx_ready = pl011_irq_tx_ready,
	.irq_rx_enable = pl011_irq_rx_enable,
	.irq_rx_disable = pl011_irq_rx_disable,
	.irq_tx_complete = pl011_irq_tx_complete,
	.irq_rx_ready = pl011_irq_rx_ready,
	.irq_err_enable = pl011_irq_err_enable,
	.irq_err_disable = pl011_irq_err_disable,
	.irq_is_pending = pl011_irq_is_pending,
	.irq_callback_set = pl011_irq_callback_set,
	PL011_ASYNC_API
};
#endif /* PL011_USE_IRQ */

static int pl011_init(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, arm_pl011, arm_sbsa_uart);

	const struct pl011_config *config = dev->config;
	struct pl011_data *data = dev->data;
	volatile struct pl011_regs *uart;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	/* Must be placed after DEVICE_MMIO_MAP */
	uart = get_uart(dev);

#if defined(CONFIG_RESET)
	if (config->reset.dev) {
		ret = reset_line_toggle_dt(&config->reset);
		if (ret) {
			return ret;
		}
	}
#endif

#if defined(CONFIG_CLOCK_CONTROL)
	if (config->clock_dev) {
		clock_control_on(config->clock_dev, config->clock_id);
		clock_control_get_rate(config->clock_dev, config->clock_id, &data->clk_freq);
	}
#endif

	/*
	 * If working in SBSA mode, we assume that UART is already configured,
	 * or does not require configuration at all (if UART is emulated by
	 * virtualization software).
	 */
	if (!data->sbsa) {
#if defined(CONFIG_PINCTRL)
		ret = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
		if (ret) {
			return ret;
		}
#endif
		/* Call vendor-specific function to power on the peripheral */
		if (config->pwr_on_func != NULL) {
			ret = config->pwr_on_func(dev);
		}

		/* disable the uart */
		pl011_disable(dev);
		pl011_disable_fifo(dev);

		/* Call vendor-specific function to enable clock for the peripheral */
		if (config->clk_enable_func != NULL) {
			ret = config->clk_enable_func(dev, data->clk_freq);
			if (ret) {
				return ret;
			}
		}

		pl011_runtime_configure_internal(dev, &data->uart_cfg, false);

		/* Setting transmit and receive interrupt FIFO level */
		uart->ifls = FIELD_PREP(PL011_IFLS_TXIFLSEL_M, TXIFLSEL_1_8_FULL)
			| FIELD_PREP(PL011_IFLS_RXIFLSEL_M, RXIFLSEL_1_2_FULL);

		/* Enabling the FIFOs */
		if (!config->fifo_disable) {
			pl011_enable_fifo(dev);
		}
	}
	/* initialize all IRQs as masked */
	uart->imsc = 0U;
	uart->icr = PL011_IMSC_MASK_ALL;

	if (!data->sbsa) {
		uart->dmacr = 0U;
		barrier_isync_fence_full();
		uart->cr &= ~PL011_CR_SIREN;
		uart->cr |= PL011_CR_RXE | PL011_CR_TXE;
		barrier_isync_fence_full();
	}

#if PL011_USE_IRQ
	if (config->irq_config_func) {
		config->irq_config_func(dev);
		data->sw_call_txdrdy = true;
	}
#endif

#ifdef CONFIG_UART_ASYNC_API
	data->async.dev = dev;
	data->async.tx_channel = pl011_async_channel_request(&config->async.tx);
	data->async.rx_channel = pl011_async_channel_request(&config->async.rx);
	k_work_init_delayable(&data->async.tx_work, pl011_async_tx_work_handler);
	k_work_init_delayable(&data->async.rx_work, pl011_async_rx_poll);
#endif

	if (!data->sbsa) {
		pl011_enable(dev);
	}

	return 0;
}

#define COMPAT_SPECIFIC_FUNC_NAME(prefix, name) _CONCAT(prefix, name)

/*
 * The first element of compatible is used to determine the type.
 * E.g. if compatible is "vendor,soc-uart", "arm,pl011", then this expands
 * to pwr_on_vendor_soc_uart.
 */
#define COMPAT_SPECIFIC_PWR_ON_FUNC(n)                                                             \
		COMPAT_SPECIFIC_FUNC_NAME(pwr_on_, DT_INST_STRING_TOKEN_BY_IDX(n, compatible, 0))

/*
 * The first element of compatible is used to determine the type.
 * E.g. if compatible is "vendor,soc-uart", "arm,pl011", then this expands
 * to clk_enable_vendor_soc_uart.
 */
#define COMPAT_SPECIFIC_CLK_ENABLE_FUNC(n)                                                         \
	COMPAT_SPECIFIC_FUNC_NAME(clk_enable_, DT_INST_STRING_TOKEN_BY_IDX(n, compatible, 0))

#define COMPAT_SPECIFIC_CLOCK_CTLR_SUBSYS_CELL(n)                                                  \
	_CONCAT(DT_INST_STRING_UPPER_TOKEN_BY_IDX(n, compatible, 0), _CLOCK_CTLR_SUBSYS_CELL)

#if defined(CONFIG_PINCTRL)
#define PINCTRL_DEFINE(n) PINCTRL_DT_INST_DEFINE(n);
#define PINCTRL_INIT(n) .pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),
#else
#define PINCTRL_DEFINE(n)
#define PINCTRL_INIT(n)
#endif /* CONFIG_PINCTRL */

#if defined(CONFIG_RESET)
#define RESET_INIT(n)                                                                              \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(0, resets), (.reset = RESET_DT_SPEC_INST_GET(n),))
#else
#define RESET_INIT(n)
#endif

#define CLOCK_INIT(n)                                                                              \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_INST_CLOCKS_CTLR(n), fixed_clock), (),                   \
		    (.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                           \
		     .clock_id = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n,                    \
				  COMPAT_SPECIFIC_CLOCK_CTLR_SUBSYS_CELL(n)),))

#define IRQ_CONFIG_FUNC_INIT(n)                                                                    \
	IF_ENABLED(PL011_NODE_USE_IRQ(n), (.irq_config_func = pl011_irq_config_func_##n,))

#if PL011_USE_IRQ
void pl011_isr(const struct device *dev)
{
	struct pl011_data *data = dev->data;
	volatile struct pl011_regs *uart = get_uart(dev);

	/* Clear CTS modem status interrupt and disable it */
	if (uart->mis & PL011_IMSC_CTSMIM) {
		uart->icr = PL011_IMSC_CTSMIM;
		uart->imsc &= ~PL011_IMSC_CTSMIM;
	}

	/* Clear error interrupts (OE, BE, PE, FE) so they don't
	 * re-fire endlessly.  The error status is still available
	 * via uart_err_check() which reads RSR.
	 */
	if (uart->mis & PL011_IMSC_ERROR_MASK) {
		uart->icr = uart->mis & PL011_IMSC_ERROR_MASK;
	}

	/* Verify if the callback has been registered */
	if (data->irq_cb) {
		K_SPINLOCK(&data->irq_cb_lock) {
			data->irq_cb(dev, data->irq_cb_data);
		}
	}
}
#endif /* PL011_USE_IRQ */

/* clang-format off */
#define PL011_IRQ_CONFIG_FUNC_BODY(n, prop, i)                                                     \
	{                                                                                          \
		IRQ_CONNECT(DT_IRQ_BY_IDX(n, i, irq), DT_IRQ_BY_IDX(n, i, priority), pl011_isr,    \
			    DEVICE_DT_GET(n), 0);                                                  \
		irq_enable(DT_IRQ_BY_IDX(n, i, irq));                                              \
	}

#define PL011_NODE_USE_IRQ(n)                                                                      \
	COND_CODE_1(CONFIG_UART_INTERRUPT_DRIVEN, (DT_INST_NODE_HAS_PROP(n, interrupts)), (0))

#define PL011_DEVICE_API(n)                                                                        \
	COND_CODE_1(CONFIG_UART_INTERRUPT_DRIVEN,                                                  \
		    (COND_CODE_1(DT_INST_NODE_HAS_PROP(n, interrupts),                             \
				 (&pl011_driver_api), (&pl011_driver_api_noirq))),                 \
		    (&pl011_driver_api_noirq))

#ifdef CONFIG_UART_ASYNC_API
#define PL011_DMA_HAS(n, name)                                                                     \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(n, name),                                                \
		    (DT_NODE_HAS_STATUS_OKAY(DT_INST_DMAS_CTLR_BY_NAME(n, name))), (0))

/* Controllers name the request cell either "slot" or "dreq" */
#define PL011_DMA_SLOT(n, name)                                                                    \
	DT_INST_PHA_BY_NAME_OR(n, dmas, name, slot, DT_INST_PHA_BY_NAME_OR(n, dmas, name, dreq, 0))

#define PL011_DMA_STREAM(n, name)                                                                  \
	COND_CODE_1(PL011_DMA_HAS(n, name),                                                        \
		    ({                                                                             \
			    .dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(n, name)),              \
			    .slot = PL011_DMA_SLOT(n, name),                                       \
		    }),                                                                            \
		    ({0}))

#define PL011_DMA_ALIGN(n, name)                                                                   \
	MAX(DT_PROP_OR(DT_INST_DMAS_CTLR_BY_NAME(n, name), dma_buf_addr_alignment, 4), 4)

#define PL011_ASYNC_TX_DEFINE(n)                                                                   \
	static uint32_t pl011_tx_words_##n[PL011_ASYNC_TX_WORDS] __aligned(PL011_DMA_ALIGN(n, tx));

#define PL011_ASYNC_RX_DEFINE(n)                                                                   \
	static uint8_t pl011_rx_ring_##n[PL011_ASYNC_RX_WORDS * PL011_DMA_ALIGN(n, rx)]            \
		__aligned(PL011_DMA_ALIGN(n, rx));                                                 \
	static struct dma_block_config pl011_rx_blocks_##n[PL011_ASYNC_RX_WORDS];

#define PL011_ASYNC_DEFINE(n)                                                                      \
	IF_ENABLED(PL011_DMA_HAS(n, tx), (PL011_ASYNC_TX_DEFINE(n)))                               \
	IF_ENABLED(PL011_DMA_HAS(n, rx), (PL011_ASYNC_RX_DEFINE(n)))

#define PL011_ASYNC_INIT(n)                                                                        \
	.async = {                                                                                 \
		.tx = PL011_DMA_STREAM(n, tx),                                                     \
		.rx = PL011_DMA_STREAM(n, rx),                                                     \
		.dr_addr = DT_INST_REG_ADDR(n),                                                    \
		IF_ENABLED(PL011_DMA_HAS(n, tx), (.tx_words = pl011_tx_words_##n,))                \
		IF_ENABLED(PL011_DMA_HAS(n, rx),                                                   \
			   (.rx_ring = pl011_rx_ring_##n,                                          \
			    .rx_stride = PL011_DMA_ALIGN(n, rx),                                   \
			    .rx_blocks = pl011_rx_blocks_##n,))                                    \
	},
#else
#define PL011_ASYNC_DEFINE(n)
#define PL011_ASYNC_INIT(n)
#endif /* CONFIG_UART_ASYNC_API */

#define PL011_CONFIG_PORT(n)                                                                       \
	IF_ENABLED(PL011_NODE_USE_IRQ(n), (                                                        \
		static void pl011_irq_config_func_##n(const struct device *dev)                    \
		{                                                                                  \
			DT_INST_FOREACH_PROP_ELEM(n, interrupt_names,                              \
						  PL011_IRQ_CONFIG_FUNC_BODY)                      \
		};                                                                                 \
	))                                                                                         \
                                                                                                   \
	static const struct pl011_config pl011_cfg_port_##n = {                                    \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		CLOCK_INIT(n)                                                                      \
		PINCTRL_INIT(n)                                                                    \
		IRQ_CONFIG_FUNC_INIT(n)                                                            \
		PL011_ASYNC_INIT(n)                                                                \
		.fifo_disable = DT_INST_PROP(n, fifo_disable),                                     \
		.clk_enable_func = COMPAT_SPECIFIC_CLK_ENABLE_FUNC(n),                             \
		.pwr_on_func = COMPAT_SPECIFIC_PWR_ON_FUNC(n),                                     \
	};

#define PL011_INIT(n)                                                                              \
	PINCTRL_DEFINE(n)                                                                          \
	PL011_ASYNC_DEFINE(n)                                                                      \
	PL011_CONFIG_PORT(n)                                                                       \
	PM_INST_DEFINE(n)                                                                          \
                                                                                                   \
	static struct pl011_data pl011_data_port_##n = {                                           \
		.uart_cfg =                                                                        \
			{                                                                          \
				.baudrate = DT_INST_PROP(n, current_speed),                        \
				.parity = UART_CFG_PARITY_NONE,                                    \
				.stop_bits = UART_CFG_STOP_BITS_1,                                 \
				.data_bits = UART_CFG_DATA_BITS_8,                                 \
				.flow_ctrl = DT_INST_PROP(n, hw_flow_control)                      \
						     ? UART_CFG_FLOW_CTRL_RTS_CTS                  \
						     : UART_CFG_FLOW_CTRL_NONE,                    \
			},                                                                         \
		.clk_freq =                                                                        \
			COND_CODE_1(DT_NODE_HAS_COMPAT(DT_INST_CLOCKS_CTLR(n), fixed_clock),       \
				    (DT_INST_PROP_BY_PHANDLE(n, clocks, clock_frequency)), (0)),   \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, pl011_init, PM_INST_GET(n), &pl011_data_port_##n,                 \
			      &pl011_cfg_port_##n, PRE_KERNEL_1, CONFIG_SERIAL_INIT_PRIORITY,      \
			      PL011_DEVICE_API(n));

DT_INST_FOREACH_STATUS_OKAY(PL011_INIT)

#ifdef CONFIG_UART_PL011_SBSA

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT SBSA_COMPAT

#define PL011_SBSA_CONFIG_PORT(n)                                                                  \
	IF_ENABLED(PL011_NODE_USE_IRQ(n), (                                                        \
		static void pl011_irq_config_func_sbsa_##n(const struct device *dev)               \
		{                                                                                  \
			DT_INST_FOREACH_PROP_ELEM(n, interrupt_names, PL011_IRQ_CONFIG_FUNC_BODY)  \
		};                                                                                 \
	))                                                                                         \
                                                                                                   \
	static const struct pl011_config pl011_cfg_sbsa_##n = {                                    \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		IF_ENABLED(PL011_NODE_USE_IRQ(n),                                                  \
			   (.irq_config_func = pl011_irq_config_func_sbsa_##n,))                   \
	};

#define PL011_SBSA_INIT(n)                                                                         \
	PL011_SBSA_CONFIG_PORT(n)                                                                  \
                                                                                                   \
	static struct pl011_data pl011_data_sbsa_##n = {                                           \
		.sbsa = true,                                                                      \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, pl011_init, NULL, &pl011_data_sbsa_##n, &pl011_cfg_sbsa_##n,      \
			      PRE_KERNEL_1, CONFIG_SERIAL_INIT_PRIORITY, PL011_DEVICE_API(n));

DT_INST_FOREACH_STATUS_OKAY(PL011_SBSA_INIT)

#endif /* CONFIG_UART_PL011_SBSA */
/* clang-format on */
