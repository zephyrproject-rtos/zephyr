/*
 * Copyright (C) 2025 Alif Semiconductor.
 * Copyright (c) 2026 Analog Devices Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT snps_designware_i2s

#include <string.h>

#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_I2S_DW_USE_DMA
#include <zephyr/drivers/dma.h>
#endif

#include "i2s_dw.h"

LOG_MODULE_REGISTER(i2s_dw, CONFIG_I2S_LOG_LEVEL);

/* WSS cycles lookup table indexed by enum i2s_dw_wss */
static const uint32_t wss_cycles[] = {16, 24, 32};

/* Clock role options; see i2s_dw_check_rx_target() */
#define I2S_DW_OPT_TARGET (I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET)

/* Options the controller does not support */
#define I2S_DW_OPT_UNSUPPORTED (I2S_OPT_BIT_CLK_GATED | I2S_OPT_LOOPBACK | I2S_OPT_PINGPONG)

/* Register access helpers */
static inline uint32_t i2s_reg_read(const struct device *dev, uint32_t reg)
{
	return sys_read32(DEVICE_MMIO_GET(dev) + reg);
}

static inline void i2s_reg_write(const struct device *dev, uint32_t reg,
				 uint32_t val)
{
	sys_write32(val, DEVICE_MMIO_GET(dev) + reg);
}

static inline void i2s_reg_update(const struct device *dev, uint32_t reg,
				  uint32_t mask, uint32_t val)
{
	uint32_t tmp = i2s_reg_read(dev, reg);

	tmp = (tmp & ~mask) | (val & mask);
	i2s_reg_write(dev, reg, tmp);
}

/* Convert word_size (bits) to WLEN register value */
static inline enum i2s_dw_wlen i2s_dw_word_size_to_wlen(uint32_t word_size)
{
	switch (word_size) {
	case 12: return I2S_DW_WLEN_12BIT;
	case 16: return I2S_DW_WLEN_16BIT;
	case 20: return I2S_DW_WLEN_20BIT;
	case 24: return I2S_DW_WLEN_24BIT;
	case 32: return I2S_DW_WLEN_32BIT;
	default: return I2S_DW_WLEN_IGNORE;
	}
}

/* Message queue helpers (replaces custom ring buffer) */
static int queue_get(struct k_msgq *msgq, void **mem_block, size_t *size)
{
	struct i2s_dw_queue_item item;
	int ret;

	ret = k_msgq_get(msgq, &item, K_NO_WAIT);
	if (ret == 0) {
		*mem_block = item.mem_block;
		*size = item.size;
	}
	return ret;
}

static int queue_put(struct k_msgq *msgq, void *mem_block, size_t size)
{
	struct i2s_dw_queue_item item = {
		.mem_block = mem_block,
		.size = size,
	};

	return k_msgq_put(msgq, &item, K_NO_WAIT);
}

/* Clock configuration */
static int i2s_dw_set_clock_rate(const struct i2s_dw_cfg *cfg,
				 uint32_t sample_rate)
{
	uint32_t sclk;
	int ret;

	if (!sample_rate) {
		return -EINVAL;
	}

	/* sclk = 2 * WSS_cycles * sample_rate */
	sclk = 2 * wss_cycles[cfg->wss_len] * sample_rate;

	ret = clock_control_set_rate(cfg->clk_dev, cfg->clkid,
				     (clock_control_subsys_rate_t)sclk);

	/* -EALREADY: the clock already runs at this rate */
	return (ret == -EALREADY) ? 0 : ret;
}

static void i2s_dw_enable_controller(const struct device *dev)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	const struct i2s_dw_data *data = dev->data;

	/* Global enable */
	i2s_reg_write(dev, I2S_DW_IER, I2S_DW_IER_IEN);

	/* Configure WSS and SCLKG */
	i2s_reg_write(dev, I2S_DW_CCR,
		      (cfg->sclkg & I2S_DW_CCR_SCLKG_MASK) |
		      ((cfg->wss_len << I2S_DW_CCR_WSS_SHIFT) &
		       I2S_DW_CCR_WSS_MASK));

	/* Enable clock */
	if (!data->hold_clock) {
		i2s_reg_write(dev, I2S_DW_CER, I2S_DW_CER_CLKEN);
	}
}

/* Interrupt mask helpers */
static void i2s_dw_disable_tx_irq(const struct device *dev)
{
	i2s_reg_update(dev, I2S_DW_IMR,
		       I2S_DW_IMR_TXFEM | I2S_DW_IMR_TXFOM,
		       I2S_DW_IMR_TXFEM | I2S_DW_IMR_TXFOM);
}

static void i2s_dw_enable_tx_irq(const struct device *dev)
{
	i2s_reg_update(dev, I2S_DW_IMR,
		       I2S_DW_IMR_TXFEM | I2S_DW_IMR_TXFOM, 0);
}

static void i2s_dw_disable_rx_irq(const struct device *dev)
{
	i2s_reg_update(dev, I2S_DW_IMR,
		       I2S_DW_IMR_RXDAM | I2S_DW_IMR_RXFOM,
		       I2S_DW_IMR_RXDAM | I2S_DW_IMR_RXFOM);
}

static void i2s_dw_enable_rx_irq(const struct device *dev)
{
	i2s_reg_update(dev, I2S_DW_IMR,
		       I2S_DW_IMR_RXDAM | I2S_DW_IMR_RXFOM, 0);
}

static void i2s_dw_disable_rx_ovf_irq(const struct device *dev)
{
	i2s_reg_update(dev, I2S_DW_IMR, I2S_DW_IMR_RXFOM, I2S_DW_IMR_RXFOM);
}

static void i2s_dw_disable_tx_ovf_irq(const struct device *dev)
{
	i2s_reg_update(dev, I2S_DW_IMR, I2S_DW_IMR_TXFOM, I2S_DW_IMR_TXFOM);
}

static bool i2s_dw_stream_active(const struct i2s_dw_stream *stream)
{
	return stream->state == I2S_STATE_RUNNING ||
	       stream->state == I2S_STATE_STOPPING;
}

static bool i2s_dw_any_stream_active(const struct i2s_dw_data *data)
{
	return i2s_dw_stream_active(&data->tx) ||
	       i2s_dw_stream_active(&data->rx);
}

/* A TX stream that has ended keeps the controller busy until it is drained */
static bool i2s_dw_hw_busy(const struct i2s_dw_data *data)
{
	return i2s_dw_any_stream_active(data) || data->tx.drain_laps > 0U;
}

static void i2s_dw_update_pm_state(const struct device *dev)
{
	const struct i2s_dw_data *data = dev->data;

	if (i2s_dw_hw_busy(data)) {
		pm_device_busy_set(dev);
	} else {
		pm_device_busy_clear(dev);
	}
}

static void i2s_dw_disable_controller_if_idle(const struct device *dev)
{
	const struct i2s_dw_data *data = dev->data;

	if (!i2s_dw_hw_busy(data)) {
		i2s_reg_write(dev, I2S_DW_CER, 0);
	}
}

/* RX ends with this block: STOP, DRAIN, or one block per TX block in a BOTH DRAIN */
static bool i2s_dw_rx_done(const struct i2s_dw_stream *stream)
{
	return stream->last_block ||
	       (stream->stop_after != 0U && stream->blocks >= stream->stop_after);
}

/* Stream start / disable / queue drop */
static void rx_stream_disable(const struct device *dev,
			      struct i2s_dw_stream *stream)
{
#ifdef CONFIG_I2S_DW_USE_DMA
	const struct i2s_dw_cfg *cfg = dev->config;

	if (cfg->dma_rx.enabled) {
		dma_stop(cfg->dma_dev, cfg->dma_rx.ch);
		i2s_reg_update(dev, I2S_DW_DMACR, I2S_DW_DMACR_RXEN, 0);
	}
#endif
	if (stream->mem_block != NULL) {
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
	}

	i2s_reg_write(dev, I2S_DW_RER, 0);
	i2s_reg_write(dev, I2S_DW_IRER, 0);
	i2s_dw_disable_rx_irq(dev);
	i2s_dw_disable_controller_if_idle(dev);
	i2s_dw_update_pm_state(dev);
}

static void tx_stream_disable(const struct device *dev,
			      struct i2s_dw_stream *stream)
{
	stream->drain_laps = 0U;

#ifdef CONFIG_I2S_DW_USE_DMA
	const struct i2s_dw_cfg *cfg = dev->config;

	if (cfg->dma_tx.enabled) {
		dma_stop(cfg->dma_dev, cfg->dma_tx.ch);
		i2s_reg_update(dev, I2S_DW_DMACR, I2S_DW_DMACR_TXEN, 0);
	}
#endif
	if (stream->mem_block != NULL) {
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
	}

	i2s_reg_write(dev, I2S_DW_TER, 0);
	i2s_reg_write(dev, I2S_DW_ITER, 0);
	i2s_dw_disable_tx_irq(dev);
	i2s_dw_disable_controller_if_idle(dev);
	i2s_dw_update_pm_state(dev);
}

static void rx_queue_drop(const struct device *dev,
			  struct i2s_dw_stream *stream)
{
	struct i2s_dw_queue_item item;

	while (k_msgq_get(&stream->msgq, &item, K_NO_WAIT) == 0) {
		k_mem_slab_free(stream->cfg.mem_slab, item.mem_block);
	}
	k_sem_reset(&stream->sem);
}

static void tx_queue_drop(const struct device *dev,
			  struct i2s_dw_stream *stream)
{
	struct i2s_dw_queue_item item;
	unsigned int n = 0U;

	while (k_msgq_get(&stream->msgq, &item, K_NO_WAIT) == 0) {
		k_mem_slab_free(stream->cfg.mem_slab, item.mem_block);
		n++;
	}
	for (; n > 0; n--) {
		k_sem_give(&stream->sem);
	}
}

#ifdef CONFIG_I2S_DW_USE_DMA
/* DMA support functions */

static int i2s_dw_dma_start_tx(const struct device *dev);
static int i2s_dw_dma_start_rx(const struct device *dev);

static void i2s_dw_dma_tx_callback(const struct device *dma_dev, void *user_data,
				   uint32_t channel, int status)
{
	const struct device *dev = (const struct device *)user_data;
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream = &data->tx;
	int ret;

	if (status < 0) {
		LOG_ERR("I2S TX DMA error: %d", status);
		stream->state = I2S_STATE_ERROR;
		tx_stream_disable(dev, stream);
		return;
	}

	/* Free the completed block */
	if (stream->mem_block != NULL) {
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
	}

	if (stream->last_block) {
		stream->state = I2S_STATE_READY;
		tx_stream_disable(dev, stream);
		return;
	}

	/* Get next block from queue */
	ret = queue_get(&stream->msgq, &stream->mem_block,
			&stream->mem_block_size);
	if (ret < 0) {
		if (stream->state == I2S_STATE_STOPPING) {
			stream->state = I2S_STATE_READY;
		} else {
			stream->state = I2S_STATE_ERROR;
		}
		tx_stream_disable(dev, stream);
		return;
	}
	k_sem_give(&stream->sem);
	stream->blocks++;

	/* Start DMA for next block */
	ret = i2s_dw_dma_start_tx(dev);
	if (ret < 0) {
		stream->state = I2S_STATE_ERROR;
		tx_stream_disable(dev, stream);
	}
}

static void i2s_dw_dma_rx_callback(const struct device *dma_dev, void *user_data,
				   uint32_t channel, int status)
{
	const struct device *dev = (const struct device *)user_data;
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream = &data->rx;
	void *mblk_tmp;
	int ret;

	if (status < 0) {
		LOG_ERR("I2S RX DMA error: %d", status);
		stream->state = I2S_STATE_ERROR;
		rx_stream_disable(dev, stream);
		return;
	}

	/* Put completed block into output queue. Drop the driver
	 * reference first so a later disable cannot double-free it.
	 */
	mblk_tmp = stream->mem_block;
	stream->mem_block = NULL;
	ret = queue_put(&stream->msgq, mblk_tmp, stream->cfg.block_size);
	if (ret < 0) {
		stream->mem_block = mblk_tmp;
		stream->state = I2S_STATE_ERROR;
		rx_stream_disable(dev, stream);
		return;
	}
	k_sem_give(&stream->sem);
	stream->blocks++;

	if (i2s_dw_rx_done(stream)) {
		stream->state = I2S_STATE_READY;
		rx_stream_disable(dev, stream);
		return;
	}

	/* Allocate new block */
	ret = k_mem_slab_alloc(stream->cfg.mem_slab, &stream->mem_block,
			       K_NO_WAIT);
	if (ret < 0) {
		stream->state = I2S_STATE_ERROR;
		rx_stream_disable(dev, stream);
		return;
	}

	/* Start DMA for next block */
	ret = i2s_dw_dma_start_rx(dev);
	if (ret < 0) {
		stream->state = I2S_STATE_ERROR;
		rx_stream_disable(dev, stream);
	}
}

static int i2s_dw_dma_start_tx(const struct device *dev)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream = &data->tx;
	struct dma_config dma_cfg = {0};
	struct dma_block_config dma_block = {0};
	uint8_t dma_data_size;
	int ret;

	dma_data_size = (stream->cfg.word_size <= 16) ? 2 : 4;

	dma_cfg.block_count = 1U;
	dma_cfg.dma_callback = i2s_dw_dma_tx_callback;
	dma_cfg.user_data = (void *)dev;
	dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
	dma_cfg.dma_slot = cfg->dma_tx.periph;
	dma_cfg.source_data_size = dma_data_size;
	dma_cfg.dest_data_size = dma_data_size;
	dma_cfg.source_burst_length = cfg->tx_fifo_trg_lvl;
	dma_cfg.dest_burst_length = cfg->tx_fifo_trg_lvl;
	dma_cfg.head_block = &dma_block;

	dma_block.source_address = (uintptr_t)stream->mem_block;
	dma_block.dest_address = (uintptr_t)(DEVICE_MMIO_GET(dev) + I2S_DW_TXDMA);
	dma_block.block_size = stream->mem_block_size;
	dma_block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	dma_block.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;

	ret = dma_config(cfg->dma_dev, cfg->dma_tx.ch, &dma_cfg);
	if (ret < 0) {
		LOG_ERR("I2S TX DMA config failed: %d", ret);
		return ret;
	}

	ret = dma_start(cfg->dma_dev, cfg->dma_tx.ch);
	if (ret < 0) {
		LOG_ERR("I2S TX DMA start failed: %d", ret);
		return ret;
	}

	return 0;
}

static int i2s_dw_dma_start_rx(const struct device *dev)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream = &data->rx;
	struct dma_config dma_cfg = {0};
	struct dma_block_config dma_block = {0};
	uint8_t dma_data_size;
	int ret;

	dma_data_size = (stream->cfg.word_size <= 16) ? 2 : 4;

	dma_cfg.block_count = 1U;
	dma_cfg.dma_callback = i2s_dw_dma_rx_callback;
	dma_cfg.user_data = (void *)dev;
	dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	dma_cfg.dma_slot = cfg->dma_rx.periph;
	dma_cfg.source_data_size = dma_data_size;
	dma_cfg.dest_data_size = dma_data_size;
	dma_cfg.source_burst_length = cfg->rx_fifo_trg_lvl;
	dma_cfg.dest_burst_length = cfg->rx_fifo_trg_lvl;
	dma_cfg.head_block = &dma_block;

	dma_block.source_address = (uintptr_t)(DEVICE_MMIO_GET(dev) + I2S_DW_RXDMA);
	dma_block.dest_address = (uintptr_t)stream->mem_block;
	dma_block.block_size = stream->cfg.block_size;
	dma_block.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	dma_block.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;

	ret = dma_config(cfg->dma_dev, cfg->dma_rx.ch, &dma_cfg);
	if (ret < 0) {
		LOG_ERR("I2S RX DMA config failed: %d", ret);
		return ret;
	}

	ret = dma_start(cfg->dma_dev, cfg->dma_rx.ch);
	if (ret < 0) {
		LOG_ERR("I2S RX DMA start failed: %d", ret);
		return ret;
	}

	return 0;
}
#endif /* CONFIG_I2S_DW_USE_DMA */

static int rx_stream_start(const struct device *dev,
			   struct i2s_dw_stream *stream)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	const struct i2s_dw_data *data = dev->data;
	bool is_first_active_stream;
	int ret;

	/* Check if this is the first stream to start. */
	is_first_active_stream = !i2s_dw_any_stream_active(data);

	ret = k_mem_slab_alloc(stream->cfg.mem_slab, &stream->mem_block,
			       K_NO_WAIT);
	if (ret < 0) {
		return ret;
	}
	stream->mem_block_offset = 0;
	stream->blocks = 0U;

	if (is_first_active_stream) {
		/* Set clock rate */
		ret = i2s_dw_set_clock_rate(cfg, stream->cfg.frame_clk_freq);
		if (ret) {
			LOG_ERR("Failed to set clock rate: %d", ret);
			k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
			stream->mem_block = NULL;
			return ret;
		}
	}

	/* Reset Rx FIFO */
	i2s_reg_write(dev, I2S_DW_RFF, I2S_DW_FIFO_RST);

	/* Set word length */
	i2s_reg_write(dev, I2S_DW_RCR,
		      i2s_dw_word_size_to_wlen(stream->cfg.word_size));

	if (is_first_active_stream) {
		/* Configure clock */
		i2s_dw_enable_controller(dev);
	}

	/* Clear overrun */
	(void)i2s_reg_read(dev, I2S_DW_ROR);

	/* Enable Rx channel and block */
	i2s_reg_write(dev, I2S_DW_RER, I2S_DW_RER_RXCHEN);

#ifdef CONFIG_I2S_DW_USE_DMA
	if (cfg->dma_rx.enabled) {
		/* Enable DMA handshake and start DMA */
		i2s_reg_update(dev, I2S_DW_DMACR, I2S_DW_DMACR_RXEN,
			       I2S_DW_DMACR_RXEN);
		ret = i2s_dw_dma_start_rx(dev);
		if (ret < 0) {
			rx_stream_disable(dev, stream);
			return ret;
		}
		/* Mask FIFO interrupts since DMA handles data */
		i2s_dw_disable_rx_irq(dev);
	} else {
		i2s_dw_enable_rx_irq(dev);
	}
#else
	i2s_dw_enable_rx_irq(dev);
#endif

	i2s_reg_write(dev, I2S_DW_IRER, I2S_DW_IRER_RXEN);

	return 0;
}

static int tx_stream_start(const struct device *dev,
			   struct i2s_dw_stream *stream)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	const struct i2s_dw_data *data = dev->data;
	bool is_first_active_stream;
	int ret;

	/* Check if this is the first stream to start. */
	is_first_active_stream = !i2s_dw_any_stream_active(data);

	ret = queue_get(&stream->msgq, &stream->mem_block,
			&stream->mem_block_size);
	if (ret < 0) {
		LOG_ERR("No TX block queued");
		return -EIO;
	}
	k_sem_give(&stream->sem);
	stream->mem_block_offset = 0;
	stream->blocks = 1U;

	if (is_first_active_stream) {
		/* Set clock rate */
		ret = i2s_dw_set_clock_rate(cfg, stream->cfg.frame_clk_freq);
		if (ret) {
			LOG_ERR("Failed to set clock rate: %d", ret);
			k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
			stream->mem_block = NULL;
			stream->mem_block_size = 0;
			return ret;
		}
	}

	/* The previous stream may still be draining its last block */
	if (stream->drain_laps > 0U) {
		stream->drain_laps = 0U;
		i2s_reg_write(dev, I2S_DW_TER, 0);
		i2s_reg_write(dev, I2S_DW_ITER, 0);
	}

	/* Reset Tx FIFO */
	i2s_reg_write(dev, I2S_DW_TFF, I2S_DW_FIFO_RST);

	/* Set word length */
	i2s_reg_write(dev, I2S_DW_TCR,
		      i2s_dw_word_size_to_wlen(stream->cfg.word_size));

	if (is_first_active_stream) {
		/* Configure clock */
		i2s_dw_enable_controller(dev);
	}

	/* Clear overrun */
	(void)i2s_reg_read(dev, I2S_DW_TOR);

	/* Enable Tx channel and block */
	i2s_reg_write(dev, I2S_DW_TER, I2S_DW_TER_TXCHEN);

#ifdef CONFIG_I2S_DW_USE_DMA
	if (cfg->dma_tx.enabled) {
		/* Enable DMA handshake and start DMA */
		i2s_reg_update(dev, I2S_DW_DMACR, I2S_DW_DMACR_TXEN,
			       I2S_DW_DMACR_TXEN);
		ret = i2s_dw_dma_start_tx(dev);
		if (ret < 0) {
			tx_stream_disable(dev, stream);
			return ret;
		}
		/* Mask FIFO interrupts since DMA handles data */
		i2s_dw_disable_tx_irq(dev);
	} else {
		i2s_dw_enable_tx_irq(dev);
	}
#else
	i2s_dw_enable_tx_irq(dev);
#endif

	i2s_reg_write(dev, I2S_DW_ITER, I2S_DW_ITER_TXEN);

	return 0;
}

/*
 * End a TX stream whose last block has just been written to the FIFO. The
 * stream takes its final state now, so that it can be configured and started
 * again at once. Each later FIFO request (a lap) adds silence; TX is disabled
 * once the frames left at the trigger level and the one being shifted out are
 * all silence. A START in the meantime cancels the drain.
 */
static void i2s_dw_tx_end(const struct device *dev, struct i2s_dw_stream *stream,
			  enum i2s_state state)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	uint32_t level = cfg->tx_fifo_trg_lvl & I2S_DW_FIFO_TRG_MASK;

	stream->state = state;
	/* Laps of silence for level + 1 frames, then the lap that disables TX */
	stream->drain_laps = 1U + DIV_ROUND_UP(level + 1U, I2S_DW_FIFO_DEPTH - level);
	i2s_dw_update_pm_state(dev);
}

/* IRQ handlers */
static void i2s_dw_tx_isr(const struct device *dev)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream = &data->tx;
	const uint32_t num_ch = (stream->cfg.format & I2S_FMT_DATA_FORMAT_MASK)
				? 2U : stream->cfg.channels;
	uint32_t tx_avail = I2S_DW_FIFO_DEPTH - (cfg->tx_fifo_trg_lvl &
						I2S_DW_FIFO_TRG_MASK);
	const uint8_t *buf = stream->mem_block;
	uint32_t offset = stream->mem_block_offset;
	uint32_t size = stream->mem_block_size;
	uint8_t bytes, frames, cnt;
	bool last_lap = false;
	int ret;

	if (stream->drain_laps > 0U) {
		stream->drain_laps--;
		if (stream->drain_laps == 0U) {
			goto tx_disable;
		}
		for (cnt = 0; cnt < tx_avail; cnt++) {
			i2s_reg_write(dev, I2S_DW_LRBR, 0);
			i2s_reg_write(dev, I2S_DW_RRBR, 0);
		}
		return;
	}

	if (stream->state == I2S_STATE_ERROR) {
		goto tx_disable;
	}

	bytes = (stream->cfg.word_size <= 16) ? I2S_DW_16BIT_SAMPLE_BYTES
					      : I2S_DW_32BIT_SAMPLE_BYTES;

	if ((offset + (2 * tx_avail * bytes)) > size) {
		frames = (size - offset) / (2 * bytes);
		last_lap = true;
	} else {
		frames = tx_avail;
	}

	for (cnt = 0; cnt < frames; cnt++) {
		if (bytes == I2S_DW_16BIT_SAMPLE_BYTES) {
			i2s_reg_write(dev, I2S_DW_LRBR,
				      (uint32_t)(*(uint16_t *)(buf + offset)));
			if (num_ch == 1) {
				i2s_reg_write(dev, I2S_DW_RRBR, 0);
				offset += I2S_DW_16BIT_SAMPLE_BYTES;
			} else {
				i2s_reg_write(dev, I2S_DW_RRBR,
					(uint32_t)(*(uint16_t *)(buf + offset +
					I2S_DW_16BIT_SAMPLE_BYTES)));
				offset += 2 * I2S_DW_16BIT_SAMPLE_BYTES;
			}
		} else {
			i2s_reg_write(dev, I2S_DW_LRBR,
				      *(uint32_t *)(buf + offset));
			if (num_ch == 1) {
				i2s_reg_write(dev, I2S_DW_RRBR, 0);
				offset += I2S_DW_32BIT_SAMPLE_BYTES;
			} else {
				i2s_reg_write(dev, I2S_DW_RRBR,
					*(uint32_t *)(buf + offset +
					I2S_DW_32BIT_SAMPLE_BYTES));
				offset += 2 * I2S_DW_32BIT_SAMPLE_BYTES;
			}
		}
	}

	if (last_lap && (offset < size)) {
		if (bytes == I2S_DW_16BIT_SAMPLE_BYTES) {
			i2s_reg_write(dev, I2S_DW_LRBR,
				      (uint32_t)(*(uint16_t *)(buf + offset)));
			offset += I2S_DW_16BIT_SAMPLE_BYTES;
		} else {
			i2s_reg_write(dev, I2S_DW_LRBR,
				      *(uint32_t *)(buf + offset));
			offset += I2S_DW_32BIT_SAMPLE_BYTES;
		}
		i2s_reg_write(dev, I2S_DW_RRBR, 0);
	}

	stream->mem_block_offset = offset;

	if (offset >= size) {
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
		stream->mem_block_offset = 0;

		/* STOP keeps the queued blocks for the next START */
		if (stream->last_block) {
			i2s_dw_tx_end(dev, stream, I2S_STATE_READY);
			return;
		}

		ret = queue_get(&stream->msgq, &stream->mem_block,
				&stream->mem_block_size);
		if (ret < 0) {
			/* Drained, or an underrun */
			i2s_dw_tx_end(dev, stream,
				      stream->state == I2S_STATE_STOPPING ? I2S_STATE_READY
									 : I2S_STATE_ERROR);
			return;
		}
		k_sem_give(&stream->sem);
		stream->blocks++;
	}
	return;

tx_disable:
	tx_stream_disable(dev, stream);
}

static void i2s_dw_rx_isr(const struct device *dev)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream = &data->rx;
	const uint32_t num_ch = (stream->cfg.format & I2S_FMT_DATA_FORMAT_MASK)
				? 2U : stream->cfg.channels;
	uint32_t rx_avail = cfg->rx_fifo_trg_lvl & I2S_DW_FIFO_TRG_MASK;
	uint8_t *buf = stream->mem_block;
	uint32_t offset = stream->mem_block_offset;
	uint32_t size = stream->cfg.block_size;
	uint8_t bytes, frames, cnt;
	bool last_lap = false;
	void *mblk_tmp;
	int ret;

	if (stream->state == I2S_STATE_ERROR) {
		goto rx_disable;
	}

	bytes = (stream->cfg.word_size <= 16) ? I2S_DW_16BIT_SAMPLE_BYTES
					      : I2S_DW_32BIT_SAMPLE_BYTES;

	if ((offset + (2 * rx_avail * bytes)) > size) {
		frames = (size - offset) / (2 * bytes);
		last_lap = true;
	} else {
		frames = rx_avail;
	}

	for (cnt = 0; cnt < frames; cnt++) {
		if (bytes == I2S_DW_16BIT_SAMPLE_BYTES) {
			*(uint16_t *)(buf + offset) =
				(uint16_t)i2s_reg_read(dev, I2S_DW_LRBR);
			if (num_ch == 1) {
				(void)i2s_reg_read(dev, I2S_DW_RRBR);
				offset += I2S_DW_16BIT_SAMPLE_BYTES;
			} else {
				*(uint16_t *)(buf + offset +
					I2S_DW_16BIT_SAMPLE_BYTES) =
					(uint16_t)i2s_reg_read(dev,
							       I2S_DW_RRBR);
				offset += 2 * I2S_DW_16BIT_SAMPLE_BYTES;
			}
		} else {
			*(uint32_t *)(buf + offset) =
				i2s_reg_read(dev, I2S_DW_LRBR);
			if (num_ch == 1) {
				(void)i2s_reg_read(dev, I2S_DW_RRBR);
				offset += I2S_DW_32BIT_SAMPLE_BYTES;
			} else {
				*(uint32_t *)(buf + offset +
					I2S_DW_32BIT_SAMPLE_BYTES) =
					i2s_reg_read(dev, I2S_DW_RRBR);
				offset += 2 * I2S_DW_32BIT_SAMPLE_BYTES;
			}
		}
	}

	if (last_lap && (offset < size)) {
		if (bytes == I2S_DW_16BIT_SAMPLE_BYTES) {
			*(uint16_t *)(buf + offset) =
				(uint16_t)i2s_reg_read(dev, I2S_DW_LRBR);
			offset += I2S_DW_16BIT_SAMPLE_BYTES;
		} else {
			*(uint32_t *)(buf + offset) =
				i2s_reg_read(dev, I2S_DW_LRBR);
			offset += I2S_DW_32BIT_SAMPLE_BYTES;
		}
		(void)i2s_reg_read(dev, I2S_DW_RRBR);
		frames++;
	}

	stream->mem_block_offset = offset;

	if (offset >= size) {
		mblk_tmp = stream->mem_block;
		stream->mem_block = NULL;
		stream->mem_block_offset = 0;

		ret = queue_put(&stream->msgq, mblk_tmp,
				stream->cfg.block_size);
		if (ret < 0) {
			k_mem_slab_free(stream->cfg.mem_slab, mblk_tmp);
			stream->state = I2S_STATE_ERROR;
			goto rx_disable;
		}
		k_sem_give(&stream->sem);
		stream->blocks++;

		/* STOP and DRAIN take effect at the end of the block */
		if (i2s_dw_rx_done(stream)) {
			stream->state = I2S_STATE_READY;
			goto rx_disable;
		}

		/* Overrun when every block is queued and none is read */
		ret = k_mem_slab_alloc(stream->cfg.mem_slab,
				       &stream->mem_block, K_NO_WAIT);
		if (ret < 0) {
			stream->state = I2S_STATE_ERROR;
			goto rx_disable;
		}
	}
	return;

rx_disable:
	rx_stream_disable(dev, stream);
}

static void i2s_dw_isr(const struct device *dev)
{
	struct i2s_dw_data *data = dev->data;
	uint32_t isr = i2s_reg_read(dev, I2S_DW_ISR) & ~i2s_reg_read(dev, I2S_DW_IMR);

	/* The FIFO requests are level-triggered: mask one that no stream serves */
	if ((isr & I2S_DW_ISR_TXFE) != 0U) {
		if (i2s_dw_stream_active(&data->tx) || data->tx.drain_laps > 0U) {
			i2s_dw_tx_isr(dev);
		} else {
			i2s_dw_disable_tx_irq(dev);
		}
	}

	if ((isr & I2S_DW_ISR_RXDA) != 0U) {
		if (i2s_dw_stream_active(&data->rx)) {
			i2s_dw_rx_isr(dev);
		} else {
			i2s_dw_disable_rx_irq(dev);
		}
	}

	/* Overflows lose data silently; report the first one of each stream start */
	if (isr & I2S_DW_ISR_TXFO) {
		(void)i2s_reg_read(dev, I2S_DW_TOR);
		i2s_dw_disable_tx_ovf_irq(dev);
		LOG_WRN("TX FIFO overflow");
	}

	if (isr & I2S_DW_ISR_RXFO) {
		(void)i2s_reg_read(dev, I2S_DW_ROR);
		i2s_dw_disable_rx_ovf_irq(dev);
		LOG_WRN("RX FIFO overflow: received frames lost");
	}
}

/* Zephyr I2S API */
static bool i2s_dw_hw_cfg_matches(const struct i2s_config *lhs,
				  const struct i2s_config *rhs)
{
	return lhs->word_size == rhs->word_size &&
	       lhs->channels == rhs->channels &&
	       lhs->format == rhs->format &&
	       (lhs->options & ~I2S_DW_OPT_TARGET) == (rhs->options & ~I2S_DW_OPT_TARGET) &&
	       lhs->frame_clk_freq == rhs->frame_clk_freq;
}

/*
 * The controller has one clock generator for both directions and cannot take
 * its clocks from outside. A receiver configured as target is clocked by that
 * generator, which the transmitter of the same instance drives as controller,
 * so it can only start when that transmitter is configured for the same
 * stream.
 */
static int i2s_dw_check_rx_target(const struct i2s_dw_data *data)
{
	if ((data->rx.cfg.options & I2S_DW_OPT_TARGET) == 0U) {
		return 0;
	}

	if (data->tx.state == I2S_STATE_NOT_READY) {
		LOG_ERR("RX target needs TX configured as controller");
		return -EIO;
	}

	if (!i2s_dw_hw_cfg_matches(&data->rx.cfg, &data->tx.cfg)) {
		LOG_ERR("RX target and TX configurations must match");
		return -EINVAL;
	}

	return 0;
}

static const struct i2s_config *i2s_dw_config_get(const struct device *dev,
					  enum i2s_dir dir)
{
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream;

	if (dir == I2S_DIR_TX) {
		stream = &data->tx;
	} else if (dir == I2S_DIR_RX) {
		stream = &data->rx;
	} else {
		return NULL;
	}

	return stream->state == I2S_STATE_NOT_READY ? NULL : &stream->cfg;
}

static enum i2s_state i2s_dw_get_state(const struct device *dev, enum i2s_dir dir)
{
	struct i2s_dw_data *data = dev->data;

	if (dir == I2S_DIR_TX) {
		return (enum i2s_state)data->tx.state;
	}

	if (dir == I2S_DIR_RX) {
		return (enum i2s_state)data->rx.state;
	}

	return I2S_STATE_UNKNOWN;
}

static int i2s_dw_configure(const struct device *dev, enum i2s_dir dir,
			    const struct i2s_config *i2s_cfg)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream;

	switch (dir) {
	case I2S_DIR_RX:
		stream = &data->rx;
		break;
	case I2S_DIR_TX:
		stream = &data->tx;
		break;
	case I2S_DIR_BOTH:
		return -ENOSYS;
	default:
		LOG_ERR("Either RX or TX direction must be selected");
		return -EINVAL;
	}

	if (stream->state != I2S_STATE_NOT_READY &&
	    stream->state != I2S_STATE_READY) {
		LOG_ERR("invalid state");
		return -EINVAL;
	}

	if (i2s_cfg->frame_clk_freq == 0U) {
		if (dir == I2S_DIR_TX) {
			tx_queue_drop(dev, stream);
		} else {
			rx_queue_drop(dev, stream);
		}
		memset(&stream->cfg, 0, sizeof(struct i2s_config));
		stream->state = I2S_STATE_NOT_READY;
		return 0;
	}

	if (i2s_dw_word_size_to_wlen(i2s_cfg->word_size) == I2S_DW_WLEN_IGNORE) {
		LOG_ERR("Unsupported word size %u", i2s_cfg->word_size);
		return -EINVAL;
	}

	if (i2s_cfg->channels != 1U && i2s_cfg->channels != 2U) {
		LOG_ERR("Unsupported number of channels %u", i2s_cfg->channels);
		return -EINVAL;
	}

	/* I2S format, MSB first, clocks not inverted */
	if (i2s_cfg->format != I2S_FMT_DATA_FORMAT_I2S) {
		LOG_ERR("Unsupported format 0x%x", i2s_cfg->format);
		return -EINVAL;
	}

	if ((i2s_cfg->options & I2S_DW_OPT_UNSUPPORTED) != 0U) {
		LOG_ERR("Unsupported options 0x%x", i2s_cfg->options);
		return -EINVAL;
	}

	if ((i2s_cfg->options & I2S_DW_OPT_TARGET) != 0U &&
	    (dir == I2S_DIR_TX || (i2s_cfg->options & I2S_DW_OPT_TARGET) != I2S_DW_OPT_TARGET)) {
		LOG_ERR("Target mode is only supported for RX, with both clocks");
		return -EINVAL;
	}

	if (i2s_cfg->mem_slab == NULL || i2s_cfg->block_size == 0U) {
		LOG_ERR("No memory slab or block size");
		return -EINVAL;
	}

#ifdef CONFIG_I2S_DW_USE_DMA
	/*
	 * TXDMA/RXDMA is stereo-cyclic: each access feeds left then right.
	 * A mono buffer would be split across L/R instead of matching the
	 * IRQ path (sample on left, silence on right).
	 */
	if (i2s_cfg->channels == 1U) {
		bool dma_en = (dir == I2S_DIR_TX) ? cfg->dma_tx.enabled
						  : cfg->dma_rx.enabled;

		if (dma_en) {
			LOG_ERR("DMA path does not support mono (channels=1)");
			return -EINVAL;
		}
	}
#endif

	memcpy(&stream->cfg, i2s_cfg, sizeof(struct i2s_config));

	/* Set FIFO trigger level */
	if (dir == I2S_DIR_TX) {
		i2s_reg_write(dev, I2S_DW_TFCR,
			      cfg->tx_fifo_trg_lvl & I2S_DW_FIFO_TRG_MASK);
	} else {
		i2s_reg_write(dev, I2S_DW_RFCR,
			      cfg->rx_fifo_trg_lvl & I2S_DW_FIFO_TRG_MASK);
	}

	stream->state = I2S_STATE_READY;
	return 0;
}

static int i2s_dw_trigger(const struct device *dev, enum i2s_dir dir,
			  enum i2s_trigger_cmd cmd);

/* Whether a BOTH trigger is valid in both streams' current states */
static bool i2s_dw_both_state_ok(const struct i2s_dw_data *data, enum i2s_trigger_cmd cmd)
{
	switch (cmd) {
	case I2S_TRIGGER_STOP:
		return data->tx.state == I2S_STATE_RUNNING && data->rx.state == I2S_STATE_RUNNING;
	case I2S_TRIGGER_DROP:
		return data->tx.state != I2S_STATE_NOT_READY &&
		       data->rx.state != I2S_STATE_NOT_READY;
	case I2S_TRIGGER_PREPARE:
		return data->tx.state == I2S_STATE_ERROR && data->rx.state == I2S_STATE_ERROR;
	default:
		return true;
	}
}

static int i2s_dw_trigger_both(const struct device *dev, enum i2s_trigger_cmd cmd)
{
	struct i2s_dw_data *data = dev->data;
	unsigned int key;
	int ret;

	switch (cmd) {
	case I2S_TRIGGER_START:
		if (data->tx.state != I2S_STATE_READY ||
		    data->rx.state != I2S_STATE_READY) {
			LOG_ERR("START trigger: invalid TX or RX state");
			return -EIO;
		}

		if (!i2s_dw_hw_cfg_matches(&data->tx.cfg, &data->rx.cfg)) {
			LOG_ERR("TX and RX configurations must match for full duplex");
			return -EINVAL;
		}

		/*
		 * Enable both streams with the bit clock stopped, then start
		 * it: both begin on the same frame, so RX receives the first
		 * TX frame whatever the time between the two enables. The
		 * TX interrupt prefills the FIFO in between. Stopping the
		 * clock only cuts the silence of a TX drain, which START
		 * ends anyway.
		 */
		i2s_reg_write(dev, I2S_DW_CER, 0);
		data->hold_clock = true;
		ret = i2s_dw_trigger(dev, I2S_DIR_RX, cmd);
		if (ret == 0) {
			ret = i2s_dw_trigger(dev, I2S_DIR_TX, cmd);
			if (ret < 0) {
				(void)i2s_dw_trigger(dev, I2S_DIR_RX, I2S_TRIGGER_DROP);
			}
		}
		data->hold_clock = false;
		if (ret == 0) {
			i2s_reg_write(dev, I2S_DW_CER, I2S_DW_CER_CLKEN);
		}
		return ret;

	case I2S_TRIGGER_DRAIN:
		key = irq_lock();
		if (data->tx.state != I2S_STATE_RUNNING ||
		    data->rx.state != I2S_STATE_RUNNING) {
			irq_unlock(key);
			LOG_ERR("DRAIN trigger: invalid TX or RX state");
			return -EIO;
		}
		data->tx.state = I2S_STATE_STOPPING;
		/* RX stops after one block per TX block, taken or still queued */
		data->rx.stop_after = data->tx.blocks + k_msgq_num_used_get(&data->tx.msgq);
		if (data->rx.blocks >= data->rx.stop_after) {
			data->rx.state = I2S_STATE_READY;
			rx_stream_disable(dev, &data->rx);
		} else {
			data->rx.state = I2S_STATE_STOPPING;
		}
		irq_unlock(key);
		return 0;

	default:
		/* Applied to both streams or to neither */
		key = irq_lock();
		if (!i2s_dw_both_state_ok(data, cmd)) {
			irq_unlock(key);
			LOG_ERR("Trigger %d: invalid TX or RX state", cmd);
			return -EIO;
		}
		ret = i2s_dw_trigger(dev, I2S_DIR_TX, cmd);
		if (ret == 0) {
			ret = i2s_dw_trigger(dev, I2S_DIR_RX, cmd);
		}
		irq_unlock(key);
		return ret;
	}
}

static int i2s_dw_trigger(const struct device *dev, enum i2s_dir dir,
			  enum i2s_trigger_cmd cmd)
{
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream;
	unsigned int key;
	int ret;

	if (dir == I2S_DIR_BOTH) {
		return i2s_dw_trigger_both(dev, cmd);
	}

	switch (dir) {
	case I2S_DIR_RX:
		stream = &data->rx;
		break;
	case I2S_DIR_TX:
		stream = &data->tx;
		break;
	default:
		LOG_ERR("Either RX or TX direction must be selected");
		return -EINVAL;
	}

	switch (cmd) {
	case I2S_TRIGGER_START: {
		const struct i2s_dw_stream *other =
			dir == I2S_DIR_TX ? &data->rx : &data->tx;

		if (stream->state != I2S_STATE_READY) {
			LOG_ERR("START trigger: invalid state %d",
				stream->state);
			return -EIO;
		}

		if (i2s_dw_stream_active(other) &&
		    !i2s_dw_hw_cfg_matches(&stream->cfg, &other->cfg)) {
			LOG_ERR("TX and RX configurations must match for full duplex");
			return -EINVAL;
		}

		if (dir == I2S_DIR_RX) {
			ret = i2s_dw_check_rx_target(data);
			if (ret < 0) {
				return ret;
			}
		}
		__ASSERT_NO_MSG(stream->mem_block == NULL);

		/*
		 * The FIFO request is raised as soon as the stream is enabled,
		 * so the stream must be RUNNING before the ISR sees it.
		 */
		key = irq_lock();
		if (dir == I2S_DIR_TX) {
			ret = tx_stream_start(dev, stream);
		} else {
			ret = rx_stream_start(dev, stream);
		}
		if (ret == 0) {
			stream->state = I2S_STATE_RUNNING;
			stream->last_block = false;
			stream->stop_after = 0U;
		}
		irq_unlock(key);
		if (ret < 0) {
			LOG_ERR("START trigger failed %d", ret);
			return ret;
		}
		break;
	}

	case I2S_TRIGGER_STOP:
		key = irq_lock();
		if (stream->state != I2S_STATE_RUNNING) {
			irq_unlock(key);
			LOG_ERR("STOP trigger: invalid state");
			return -EIO;
		}
		stream->state = I2S_STATE_STOPPING;
		stream->last_block = true;
		irq_unlock(key);
		break;

	case I2S_TRIGGER_DRAIN:
		key = irq_lock();
		if (stream->state != I2S_STATE_RUNNING) {
			irq_unlock(key);
			LOG_ERR("DRAIN trigger: invalid state");
			return -EIO;
		}
		stream->state = I2S_STATE_STOPPING;
		if (dir == I2S_DIR_RX) {
			stream->last_block = true;
		}
		irq_unlock(key);
		break;

	case I2S_TRIGGER_DROP:
		key = irq_lock();
		if (stream->state == I2S_STATE_NOT_READY) {
			irq_unlock(key);
			LOG_ERR("DROP trigger: invalid state");
			return -EIO;
		}
		stream->state = I2S_STATE_READY;
		if (dir == I2S_DIR_TX) {
			tx_stream_disable(dev, stream);
			tx_queue_drop(dev, stream);
		} else {
			rx_stream_disable(dev, stream);
			rx_queue_drop(dev, stream);
		}
		irq_unlock(key);
		break;

	case I2S_TRIGGER_PREPARE:
		if (stream->state != I2S_STATE_ERROR) {
			LOG_ERR("PREPARE trigger: invalid state");
			return -EIO;
		}
		stream->state = I2S_STATE_READY;
		if (dir == I2S_DIR_TX) {
			tx_queue_drop(dev, stream);
		} else {
			rx_queue_drop(dev, stream);
		}
		break;

	default:
		LOG_ERR("Unsupported trigger command");
		return -EINVAL;
	}

	i2s_dw_update_pm_state(dev);
	return 0;
}

static int i2s_dw_read(const struct device *dev, void **mem_block,
		       size_t *size)
{
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream = &data->rx;
	int ret;

	if (stream->state == I2S_STATE_NOT_READY) {
		LOG_DBG("invalid state");
		return -EIO;
	}

	if (stream->state != I2S_STATE_ERROR) {
		ret = k_sem_take(&stream->sem,
				 SYS_TIMEOUT_MS(stream->cfg.timeout));
		if (ret < 0) {
			return ret;
		}
	}

	/* In the ERROR state the queued blocks can be read without waiting */
	ret = queue_get(&stream->msgq, mem_block, size);
	if (ret < 0) {
		return -EIO;
	}

	return 0;
}

static int i2s_dw_write(const struct device *dev, void *mem_block,
			size_t size)
{
	struct i2s_dw_data *data = dev->data;
	struct i2s_dw_stream *stream = &data->tx;
	int ret;

	if (stream->state != I2S_STATE_RUNNING &&
	    stream->state != I2S_STATE_READY) {
		LOG_DBG("invalid state");
		return -EIO;
	}

	ret = k_sem_take(&stream->sem,
			 SYS_TIMEOUT_MS(stream->cfg.timeout));
	if (ret < 0) {
		return ret;
	}

	return queue_put(&stream->msgq, mem_block, size);
}

static DEVICE_API(i2s, i2s_dw_driver_api) = {
	.configure = i2s_dw_configure,
	.config_get = i2s_dw_config_get,
	.get_state = i2s_dw_get_state,
	.read = i2s_dw_read,
	.write = i2s_dw_write,
	.trigger = i2s_dw_trigger,
};

/* Initialization */
static int i2s_dw_init(const struct device *dev)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	struct i2s_dw_data *data = dev->data;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

#if defined(CONFIG_PINCTRL)
	if (cfg->pincfg != NULL) {
		ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
		if (ret < 0) {
			LOG_ERR("I2S pinctrl setup failed (%d)", ret);
			return ret;
		}
	}
#endif

	if (!device_is_ready(cfg->clk_dev)) {
		LOG_ERR("clock controller device not ready");
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clk_dev, cfg->clkid);
	if (ret != 0) {
		LOG_ERR("Unable to turn on clock: err:%d", ret);
		return ret;
	}

	/* The clock generator starts with the first stream */
	i2s_reg_write(dev, I2S_DW_IER, I2S_DW_IER_IEN);

	cfg->irq_config(dev);

	k_sem_init(&data->rx.sem, 0, CONFIG_I2S_DW_RX_BLOCK_COUNT);
	k_sem_init(&data->tx.sem, CONFIG_I2S_DW_TX_BLOCK_COUNT,
		   CONFIG_I2S_DW_TX_BLOCK_COUNT);

	/* Mask all interrupts */
	i2s_dw_disable_tx_irq(dev);
	i2s_dw_disable_rx_irq(dev);

#ifdef CONFIG_I2S_DW_USE_DMA
	if (cfg->dma_tx.enabled || cfg->dma_rx.enabled) {
		if (!device_is_ready(cfg->dma_dev)) {
			LOG_ERR("I2S DMA device %s not ready",
				cfg->dma_dev->name);
			return -ENODEV;
		}
	}
#endif

	LOG_DBG("%s initialized", dev->name);

	return 0;
}

/* Power Management */
#if defined(CONFIG_PM_DEVICE)
static void i2s_dw_disable_controller(const struct device *dev)
{
	i2s_reg_write(dev, I2S_DW_CER, 0);
	i2s_reg_write(dev, I2S_DW_IER, 0);
}

static int i2s_dw_pm_action(const struct device *dev,
			    enum pm_device_action action)
{
	const struct i2s_dw_cfg *cfg = dev->config;
	struct i2s_dw_data *data = dev->data;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		/* The clock stops on suspend, which would freeze a running stream */
		if (i2s_dw_hw_busy(data)) {
			return -EBUSY;
		}

		data->imr_cache = i2s_reg_read(dev, I2S_DW_IMR);
		i2s_dw_disable_tx_irq(dev);
		i2s_dw_disable_rx_irq(dev);
		i2s_dw_disable_controller(dev);

		ret = clock_control_off(cfg->clk_dev, cfg->clkid);
		if (ret != 0 && ret != -EALREADY) {
			LOG_ERR("Unable to turn off clock: err:%d", ret);
			return ret;
		}

#if defined(CONFIG_PINCTRL)
		if (cfg->pincfg != NULL) {
			ret = pinctrl_apply_state(cfg->pincfg,
						  PINCTRL_STATE_SLEEP);
			if (ret < 0 && ret != -ENOENT) {
				return ret;
			}
		}
#endif
		return 0;

	case PM_DEVICE_ACTION_RESUME:
#if defined(CONFIG_PINCTRL)
		if (cfg->pincfg != NULL) {
			ret = pinctrl_apply_state(cfg->pincfg,
						  PINCTRL_STATE_DEFAULT);
			if (ret < 0) {
				LOG_ERR("pinctrl setup failed (%d)", ret);
				return ret;
			}
		}
#endif
		ret = clock_control_on(cfg->clk_dev, cfg->clkid);
		if (ret != 0 && ret != -EALREADY) {
			LOG_ERR("Unable to turn on clock: err:%d", ret);
			return ret;
		}

		i2s_reg_write(dev, I2S_DW_IER, I2S_DW_IER_IEN);
		i2s_reg_write(dev, I2S_DW_IMR, data->imr_cache);
		return 0;

	case PM_DEVICE_ACTION_TURN_OFF:
	case PM_DEVICE_ACTION_TURN_ON:
		return 0;

	default:
		return -ENOTSUP;
	}
}
#endif /* CONFIG_PM_DEVICE */

/* Device instantiation */

#ifdef CONFIG_I2S_DW_USE_DMA
#define I2S_DW_INST_DMA_IS_ENABLED(inst)				\
	UTIL_OR(DT_INST_DMAS_HAS_NAME(inst, tx),			\
		DT_INST_DMAS_HAS_NAME(inst, rx))

#define I2S_DW_DMA_INIT(inst)						\
	IF_ENABLED(DT_INST_DMAS_HAS_NAME(inst, tx),			\
		(.dma_tx.enabled = 1,					\
		 .dma_tx.ch = DT_INST_DMAS_CELL_BY_NAME(inst, tx,	\
							 channel),	\
		 .dma_tx.periph = DT_INST_DMAS_CELL_BY_NAME(inst, tx,	\
							     periph),))	\
	IF_ENABLED(DT_INST_DMAS_HAS_NAME(inst, rx),			\
		(.dma_rx.enabled = 1,					\
		 .dma_rx.ch = DT_INST_DMAS_CELL_BY_NAME(inst, rx,	\
							 channel),	\
		 .dma_rx.periph = DT_INST_DMAS_CELL_BY_NAME(inst, rx,	\
							     periph),))	\
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(inst, tx),			\
		(.dma_dev = DEVICE_DT_GET(				\
			DT_INST_DMAS_CTLR_BY_NAME(inst, tx)),),		\
		(.dma_dev = DEVICE_DT_GET(				\
			DT_INST_DMAS_CTLR_BY_NAME(inst, rx)),))
#else
#define I2S_DW_INST_DMA_IS_ENABLED(inst) 0
#define I2S_DW_DMA_INIT(inst)
#endif /* CONFIG_I2S_DW_USE_DMA */

#define I2S_DW_INIT(index)						\
									\
static void i2s_dw_irq_config_##index(const struct device *dev);	\
									\
IF_ENABLED(DT_INST_NODE_HAS_PROP(index, pinctrl_0),			\
	(PINCTRL_DT_INST_DEFINE(index)));				\
									\
static struct i2s_dw_queue_item						\
	i2s_dw_rx_queue_##index[CONFIG_I2S_DW_RX_BLOCK_COUNT];		\
static struct i2s_dw_queue_item						\
	i2s_dw_tx_queue_##index[CONFIG_I2S_DW_TX_BLOCK_COUNT];		\
									\
static const struct i2s_dw_cfg i2s_dw_cfg_##index = {			\
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(index)),			\
	.wss_len = I2S_DW_WSS_32_CYCLES,				\
	.sclkg = I2S_DW_SCLKG_NONE,					\
	.tx_fifo_trg_lvl = DT_INST_PROP(index, tx_fifo_watermark),	\
	.rx_fifo_trg_lvl = DT_INST_PROP(index, rx_fifo_watermark),	\
	.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(index)),		\
	.clkid = (clock_control_subsys_t)				\
		DT_INST_CLOCKS_CELL_BY_IDX(index, 0, clkid),		\
	.irq_config = i2s_dw_irq_config_##index,			\
	IF_ENABLED(DT_INST_NODE_HAS_PROP(index, pinctrl_0),		\
		(.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(index),))	\
	IF_ENABLED(CONFIG_I2S_DW_USE_DMA,				\
		(COND_CODE_1(I2S_DW_INST_DMA_IS_ENABLED(index),	\
		(I2S_DW_DMA_INIT(index)), ())))				\
};									\
									\
static struct i2s_dw_data i2s_dw_data_##index;				\
									\
PM_DEVICE_DT_INST_DEFINE(index, i2s_dw_pm_action);			\
									\
static int i2s_dw_inst_init_##index(const struct device *dev)		\
{									\
	struct i2s_dw_data *data = dev->data;				\
									\
	k_msgq_init(&data->rx.msgq,					\
		    (char *)i2s_dw_rx_queue_##index,			\
		    sizeof(struct i2s_dw_queue_item),			\
		    CONFIG_I2S_DW_RX_BLOCK_COUNT);			\
	k_msgq_init(&data->tx.msgq,					\
		    (char *)i2s_dw_tx_queue_##index,			\
		    sizeof(struct i2s_dw_queue_item),			\
		    CONFIG_I2S_DW_TX_BLOCK_COUNT);			\
									\
	return i2s_dw_init(dev);					\
}									\
									\
DEVICE_DT_INST_DEFINE(index,						\
		      i2s_dw_inst_init_##index,				\
		      PM_DEVICE_DT_INST_GET(index),			\
		      &i2s_dw_data_##index,				\
		      &i2s_dw_cfg_##index,				\
		      POST_KERNEL,					\
		      CONFIG_I2S_INIT_PRIORITY,				\
		      &i2s_dw_driver_api);				\
									\
static void i2s_dw_irq_config_##index(const struct device *dev)		\
{									\
	IRQ_CONNECT(DT_INST_IRQN(index),				\
		    DT_INST_IRQ(index, priority),			\
		    i2s_dw_isr,						\
		    DEVICE_DT_INST_GET(index), 0);			\
	irq_enable(DT_INST_IRQN(index));				\
}

DT_INST_FOREACH_STATUS_OKAY(I2S_DW_INIT)
