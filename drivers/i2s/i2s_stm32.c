/*
 * Copyright (c) 2018 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stm32_i2s

#include <string.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/dma/dma_stm32.h>
#include <soc.h>
#include <stm32_ll_rcc.h>
#include <stm32_ll_spi.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/cache.h>

#include "i2s_stm32.h"
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>
LOG_MODULE_REGISTER(i2s_stm32, CONFIG_I2S_LOG_LEVEL);

static unsigned int div_round_closest(uint32_t dividend, uint32_t divisor)
{
	return (dividend + (divisor / 2U)) / divisor;
}

static bool queue_is_empty(struct k_msgq *q)
{
	return (k_msgq_num_used_get(q) == 0) ? true : false;
}

/*
 * Get data from the queue
 */
static int queue_get(struct k_msgq *q, void **mem_block, size_t *size, int32_t timeout)
{
	struct queue_item item;
	int result = k_msgq_get(q, &item, SYS_TIMEOUT_MS(timeout));

	if (result == 0) {
		*mem_block = item.mem_block;
		*size = item.size;
	}
	return result;
}

/*
 * Put data in the queue
 */
static int queue_put(struct k_msgq *q, void *mem_block, size_t size, int32_t timeout)
{
	struct queue_item item = {.mem_block = mem_block, .size = size};

	return k_msgq_put(q, &item, SYS_TIMEOUT_MS(timeout));
}

static void stream_queue_drop(struct i2s_stm32_stream *s)
{
	size_t size;
	void *mem_block;

	while (queue_get(s->msgq, &mem_block, &size, 0) == 0) {
		LOG_DBG("Dropping item from queue");
		k_mem_slab_free(s->cfg.mem_slab, mem_block);
	}
}

static int i2s_stm32_enable_clock(const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	const struct device *clk;
	int ret;

	clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	ret = clock_control_on(clk, (clock_control_subsys_t)&cfg->pclken[0]);
	if (ret != 0) {
		LOG_ERR("Could not enable I2S clock");
		return -EIO;
	}

	if (cfg->pclk_len > 1) {
		/* Enable I2S clock source */
		ret = clock_control_configure(clk,
					      (clock_control_subsys_t)&cfg->pclken[1],
					      NULL);
		if (ret < 0) {
			LOG_ERR("Could not configure I2S domain clock");
			return -EIO;
		}
	}

	return 0;
}

static int i2s_stm32_set_clock(const struct device *dev,
			       uint32_t bit_clk_freq)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	uint32_t freq_in = 0U;
	uint32_t i2s_div, i2s_odd;

	if (cfg->pclk_len > 1) {
		/* Handle multiple clock sources */
		if (clock_control_get_rate(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
					   (clock_control_subsys_t)&cfg->pclken[1],
					   &freq_in) < 0) {
			LOG_ERR("Failed call clock_control_get_rate(pclken[1])");
			return -EIO;
		}
	} else {
		/* Handle single clock source */
		if (clock_control_get_rate(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
					   (clock_control_subsys_t)&cfg->pclken[0],
					   &freq_in) < 0) {
			LOG_ERR("Failed call clock_control_get_rate(pclken[0])");
			return -EIO;
		}
	}

	LOG_DBG("freq_in: %d, bit_clk_freq: %d", freq_in, bit_clk_freq);

	/*
	 * The ratio between input clock (I2SxClk) and output
	 * clock on the pad (I2S_CK) is obtained using the
	 * following formula:
	 *   (i2s_div * 2) + i2s_odd
	 */
	i2s_div = div_round_closest(freq_in, bit_clk_freq);
	i2s_odd = (i2s_div & 0x1) ? 1 : 0;
	i2s_div >>= 1;

	/* i2s_div == 0 || i2s_div == 1 are forbidden, and I2SDIV is 8 bits */
	if (i2s_div < 2U || i2s_div > UINT8_MAX) {
		LOG_ERR("The linear prescaler value is unsupported");
		return -EINVAL;
	}

	LOG_DBG("i2s_div: %u - i2s_odd: %u", i2s_div, i2s_odd);

	LL_I2S_SetPrescalerLinear(cfg->i2s, i2s_div);
	LL_I2S_SetPrescalerParity(cfg->i2s, i2s_odd);

	return 0;
}

static void i2s_tx_disable(const struct device *dev, bool wait_idle);

/*
 * Parameters that both directions of a full duplex instance have to share:
 * the peripheral has a single clock, format and role.
 */
static bool i2s_stm32_shared_params_equal(const struct i2s_config *a, const struct i2s_config *b)
{
	const uint32_t mask = I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET |
			      I2S_OPT_BIT_CLK_GATED;

	return (a->frame_clk_freq == b->frame_clk_freq) && (a->word_size == b->word_size) &&
	       (a->channels == b->channels) && (a->format == b->format) &&
	       ((a->options & mask) == (b->options & mask));
}

/* Program the clock and the frame format, shared by both directions */
static int i2s_stm32_configure_hw(const struct device *dev, const struct i2s_config *i2s_cfg,
				  bool master)
{
	const struct i2s_stm32_cfg *const cfg = dev->config;
	/* For words greater than 16-bit the channel length is considered 32-bit */
	const uint32_t channel_length = i2s_cfg->word_size > 16U ? 32U : 16U;
	/*
	 * comply with the i2s_config driver remark:
	 * When I2S data format is selected parameter channels is ignored,
	 * number of words in a frame is always 2.
	 */
	const uint32_t num_channels =
		((i2s_cfg->format & I2S_FMT_DATA_FORMAT_MASK) == I2S_FMT_DATA_FORMAT_I2S)
			? 2U
			: i2s_cfg->channels;
	uint32_t bit_clk_freq;
	bool enable_mck;
	int ret;

	/* conditions to enable master clock output */
	enable_mck = master && cfg->master_clk_sel;

	/* set I2S bitclock */
	bit_clk_freq = i2s_cfg->frame_clk_freq *
		       channel_length * num_channels;

	if (enable_mck) {
		/*
		 * Compensate for the master clock dividers.
		 * MCK = N * CK, where N:
		 * 8 when the channel frame is 16-bit wide
		 * 4 when the channel frame is 32-bit wide
		 */
		bit_clk_freq *= channel_length == 16U ? 4U * 2U : 4U;
	}

	ret = i2s_stm32_set_clock(dev, bit_clk_freq);
	if (ret < 0) {
		return ret;
	}

	/* set I2S Master Clock output in the MCK pin, enabled in the DT */
	if (enable_mck) {
		LL_I2S_EnableMasterClock(cfg->i2s);
	} else {
		LL_I2S_DisableMasterClock(cfg->i2s);
	}

	/*
	 * set I2S Data Format
	 * 16-bit data extended on 32-bit channel length excluded
	 */
	if (i2s_cfg->word_size == 16U) {
		LL_I2S_SetDataFormat(cfg->i2s, STM32_I2S_DATA_FORMAT_16_BIT);
	} else if (i2s_cfg->word_size == 24U) {
		LL_I2S_SetDataFormat(cfg->i2s, STM32_I2S_DATA_FORMAT_24_BIT);
	} else if (i2s_cfg->word_size == 32U) {
		LL_I2S_SetDataFormat(cfg->i2s, STM32_I2S_DATA_FORMAT_32_BIT);
	} else {
		LOG_ERR("invalid word size");
		return -EINVAL;
	}

	/* set I2S Standard */
	switch (i2s_cfg->format & I2S_FMT_DATA_FORMAT_MASK) {
	case I2S_FMT_DATA_FORMAT_I2S:
		LL_I2S_SetStandard(cfg->i2s, LL_I2S_STANDARD_PHILIPS);
		break;

	case I2S_FMT_DATA_FORMAT_PCM_SHORT:
		LL_I2S_SetStandard(cfg->i2s, LL_I2S_STANDARD_PCM_SHORT);
		break;

	case I2S_FMT_DATA_FORMAT_PCM_LONG:
		LL_I2S_SetStandard(cfg->i2s, LL_I2S_STANDARD_PCM_LONG);
		break;

	case I2S_FMT_DATA_FORMAT_LEFT_JUSTIFIED:
		LL_I2S_SetStandard(cfg->i2s, LL_I2S_STANDARD_MSB);
		break;

	case I2S_FMT_DATA_FORMAT_RIGHT_JUSTIFIED:
		LL_I2S_SetStandard(cfg->i2s, LL_I2S_STANDARD_LSB);
		break;

	default:
		LOG_ERR("Unsupported I2S data format");
		return -EINVAL;
	}

	/* set I2S clock polarity */
	if ((i2s_cfg->format & I2S_FMT_CLK_FORMAT_MASK) == I2S_FMT_BIT_CLK_INV) {
		LL_I2S_SetClockPolarity(cfg->i2s, STM32_I2S_CLOCK_POLARITY_HIGH);
	} else {
		LL_I2S_SetClockPolarity(cfg->i2s, STM32_I2S_CLOCK_POLARITY_LOW);
	}

	return 0;
}

static int i2s_stm32_configure(const struct device *dev, enum i2s_dir dir,
			       const struct i2s_config *i2s_cfg)
{
	const struct i2s_stm32_cfg *const cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	/* For words greater than 16-bit the channel length is considered 32-bit */
	const uint32_t channel_length = i2s_cfg->word_size > 16U ? 32U : 16U;
	const uint32_t word_size_bytes = channel_length / 8;
	struct i2s_stm32_stream *stream;
	struct i2s_stm32_stream *other;
	/* The clock and format registers already hold the values of this configuration */
	bool valid_shared_regs = false;
	int ret;

	if (dir == I2S_DIR_BOTH) {
		/* Configure RX and TX one by one, with the same rate, format and role */
		return -ENOSYS;
	}

	if (dir == I2S_DIR_RX) {
		stream = &dev_data->rx;
		other = &dev_data->tx;
	} else if (dir == I2S_DIR_TX) {
		stream = &dev_data->tx;
		other = &dev_data->rx;
	} else {
		LOG_ERR("Either RX or TX direction must be selected");
		return -EINVAL;
	}

	if (stream->state != I2S_STATE_NOT_READY &&
	    stream->state != I2S_STATE_READY) {
		LOG_ERR("invalid state");
		return -EINVAL;
	}

	if (dir == I2S_DIR_TX && !dev_data->rx.hw_active) {
		/*
		 * With a continuous bit clock the peripheral is left enabled
		 * after a stop. It can only be reconfigured while disabled.
		 * A running full duplex receiver keeps it enabled.
		 */
		i2s_tx_disable(dev, true);
	}

	stream->master = true;
	if (i2s_cfg->options & I2S_OPT_FRAME_CLK_TARGET ||
	    i2s_cfg->options & I2S_OPT_BIT_CLK_TARGET) {
		stream->master = false;
	}

	if (i2s_cfg->frame_clk_freq == 0U) {
		stream_queue_drop(stream);
		memset(&stream->cfg, 0, sizeof(struct i2s_config));
		stream->state = I2S_STATE_NOT_READY;
		if (other->state == I2S_STATE_NOT_READY) {
			dev_data->fd_configured = false;
		}
		return 0;
	}

	if (cfg->full_duplex && (other->state != I2S_STATE_NOT_READY)) {
		if (i2s_stm32_shared_params_equal(&other->cfg, i2s_cfg)) {
			if (dev_data->fd_configured) {
				/* Shared parameters already programmed, the other may be running */
				valid_shared_regs = true;
			} else if (other->state == I2S_STATE_READY) {
				/* Same clock, format and role as the idle other direction */
				dev_data->fd_configured = true;
			}
		} else if (other->state == I2S_STATE_READY) {
			/* The idle other direction takes the new parameters when configured */
			if (!dev_data->fd_configured) {
				LOG_WRN("rate, format or role differ from the other direction, "
					"no full duplex");
			}
			dev_data->fd_configured = false;
		} else if (!dev_data->fd_configured) {
			LOG_WRN("rate, format or role differ from the running direction, "
				"the shared clock is reprogrammed");
		} else {
			LOG_ERR("rate, format and role must match the running direction");
			return -EINVAL;
		}
	}

	memcpy(&stream->cfg, i2s_cfg, sizeof(struct i2s_config));

	stream->dma_cfg.source_data_size = word_size_bytes;
	stream->dma_cfg.dest_data_size = word_size_bytes;
	stream->dma_cfg.source_burst_length = word_size_bytes;
	stream->dma_cfg.dest_burst_length = word_size_bytes;

	if (!valid_shared_regs) {
		if (dev_data->fd_configured && !dev_data->rx.hw_active && !dev_data->tx.hw_active &&
		    (ll_i2s_is_enabled(cfg->i2s) != 0U)) {
			/* Left enabled by a continuous clock, but writable only when disabled */
			LL_I2S_Disable(cfg->i2s);
		}

		ret = i2s_stm32_configure_hw(dev, i2s_cfg, stream->master);
		if (ret < 0) {
			return ret;
		}
	}

	stream->state = I2S_STATE_READY;
	return 0;
}

static const struct i2s_config *i2s_stm32_config_get(const struct device *dev,
						     enum i2s_dir dir)
{
	struct i2s_stm32_data *const dev_data = dev->data;
	struct i2s_stm32_stream *stream = NULL;

	if (dir == I2S_DIR_RX) {
		stream = &dev_data->rx;
	} else if (dir == I2S_DIR_TX) {
		stream = &dev_data->tx;
	}

	if (stream != NULL && stream->state != I2S_STATE_NOT_READY) {
		return &stream->cfg;
	}

	return NULL;
}

/*
 * Whether the stream still has a block in flight. In full duplex the TX
 * complete flag belongs to the whole peripheral and cannot tell the
 * directions apart.
 */
static bool stream_dma_busy(const struct device *dev, struct i2s_stm32_stream *stream)
{
	const struct i2s_stm32_cfg *const cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;

	if (dev_data->fd_active) {
		return stream->mem_block != NULL;
	}

	return ll_i2s_dma_busy(cfg->i2s) != 0U;
}

static int i2s_stm32_trigger_one(const struct device *dev, enum i2s_dir dir,
				 enum i2s_trigger_cmd cmd)
{
	struct i2s_stm32_data *const dev_data = dev->data;
	struct i2s_stm32_stream *stream;
	unsigned int key;
	int ret;

	if (dir == I2S_DIR_RX) {
		stream = &dev_data->rx;
	} else if (dir == I2S_DIR_TX) {
		stream = &dev_data->tx;
	} else {
		LOG_ERR("Either RX or TX direction must be selected");
		return -EINVAL;
	}

	switch (cmd) {
	case I2S_TRIGGER_START:
		if (stream->state != I2S_STATE_READY) {
			LOG_ERR("START trigger: invalid state %d",
				    stream->state);
			return -EIO;
		}

		__ASSERT_NO_MSG(stream->mem_block == NULL);

		ret = stream->stream_start(stream, dev);
		if (ret < 0) {
			LOG_ERR("START trigger failed %d", ret);
			return ret;
		}

		stream->state = I2S_STATE_RUNNING;
		stream->last_block = false;
		break;

	case I2S_TRIGGER_STOP:
		key = irq_lock();
		if (stream->state != I2S_STATE_RUNNING) {
			irq_unlock(key);
			LOG_ERR("STOP trigger: invalid state");
			return -EIO;
		}
do_trigger_stop:
		if (stream_dma_busy(dev, stream)) {
			stream->state = I2S_STATE_STOPPING;
			/*
			 * Indicate that the transition to I2S_STATE_STOPPING
			 * is triggered by STOP command
			 */
			stream->tx_stop_for_drain = false;
		} else {
			stream->stream_disable(stream, dev);
			stream->state = I2S_STATE_READY;
			stream->last_block = true;
		}
		irq_unlock(key);
		break;

	case I2S_TRIGGER_DRAIN:
		key = irq_lock();
		if (stream->state != I2S_STATE_RUNNING) {
			irq_unlock(key);
			LOG_ERR("DRAIN trigger: invalid state");
			return -EIO;
		}

		if (dir == I2S_DIR_TX) {
			if ((queue_is_empty(stream->msgq) == false) ||
						(stream_dma_busy(dev, stream))) {
				stream->state = I2S_STATE_STOPPING;
				/*
				 * Indicate that the transition to I2S_STATE_STOPPING
				 * is triggered by DRAIN command
				 */
				stream->tx_stop_for_drain = true;
			} else {
				stream->stream_disable(stream, dev);
				stream->state = I2S_STATE_READY;
			}
		} else if (dir == I2S_DIR_RX) {
			goto do_trigger_stop;
		} else {
			LOG_ERR("Unavailable direction");
			return -EINVAL;
		}
		irq_unlock(key);
		break;

	case I2S_TRIGGER_DROP:
		if (stream->state == I2S_STATE_NOT_READY) {
			LOG_ERR("DROP trigger: invalid state");
			return -EIO;
		}
		stream->stream_disable(stream, dev);
		stream_queue_drop(stream);
		stream->state = I2S_STATE_READY;
		break;

	case I2S_TRIGGER_PREPARE:
		if (stream->state != I2S_STATE_ERROR) {
			LOG_ERR("PREPARE trigger: invalid state");
			return -EIO;
		}
		stream->state = I2S_STATE_READY;
		stream_queue_drop(stream);
		break;

	default:
		LOG_ERR("Unsupported trigger command");
		return -EINVAL;
	}

	return 0;
}

#if I2S_STM32_HAS_FULL_DUPLEX
static uint32_t i2s_stm32_fd_users(const struct i2s_stm32_data *dev_data);
static int i2s_stm32_fd_start_both(const struct device *dev);
#endif

/*
 * I2S_DIR_BOTH runs the command on both directions of a full duplex instance.
 * They start on the same frame. DRAIN lets the transmitter send its queue and
 * stops the receiver after it, the other commands stop the transmitter first so
 * that the receiver gets its last frame.
 */
static int i2s_stm32_trigger(const struct device *dev, enum i2s_dir dir,
			     enum i2s_trigger_cmd cmd)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	int ret;
	int ret_rx;

	if (dir != I2S_DIR_BOTH) {
		return i2s_stm32_trigger_one(dev, dir, cmd);
	}

	if (!cfg->full_duplex || !dev_data->fd_configured) {
		return -ENOSYS;
	}

	if (cmd == I2S_TRIGGER_DRAIN) {
		/* The receiver keeps running until the transmitter has sent its queue */
		ret = i2s_stm32_trigger_one(dev, I2S_DIR_TX, cmd);
		dev_data->rx_drain_with_tx = (ret == 0);

		return ret;
	}

	if (cmd == I2S_TRIGGER_START) {
		dev_data->rx_drain_with_tx = false;
#if I2S_STM32_HAS_FULL_DUPLEX
		if (i2s_stm32_fd_users(dev_data) == 0U) {
			return i2s_stm32_fd_start_both(dev);
		}
#endif
		ret = i2s_stm32_trigger_one(dev, I2S_DIR_RX, cmd);
		if (ret == 0) {
			ret = i2s_stm32_trigger_one(dev, I2S_DIR_TX, cmd);
			if (ret != 0) {
				(void)i2s_stm32_trigger_one(dev, I2S_DIR_RX, I2S_TRIGGER_DROP);
			}
		}

		return ret;
	}

	ret = i2s_stm32_trigger_one(dev, I2S_DIR_TX, cmd);
	ret_rx = i2s_stm32_trigger_one(dev, I2S_DIR_RX, cmd);

	return (ret != 0) ? ret : ret_rx;
}

static int i2s_stm32_read(const struct device *dev, void **mem_block, size_t *size)
{
	struct i2s_stm32_data *const dev_data = dev->data;
	int ret;

	if (dev_data->rx.state == I2S_STATE_NOT_READY) {
		LOG_DBG("invalid state");
		return -EIO;
	}

	/* In the ERROR state only the blocks already received are returned, then -EIO */
	if (dev_data->rx.state == I2S_STATE_ERROR) {
		ret = queue_get(dev_data->rx.msgq, mem_block, size, 0);
		return (ret < 0) ? -EIO : ret;
	}

	/* Get data from the beginning of RX queue */
	ret = queue_get(dev_data->rx.msgq, mem_block, size, dev_data->rx.cfg.timeout);
	if (ret < 0) {
		LOG_ERR("queue_get() <FAILED>: ret=%d, used=%d/%d", ret,
			k_msgq_num_used_get(dev_data->rx.msgq), CONFIG_I2S_STM32_RX_BLOCK_COUNT);
	}

	return ret;
}

static int i2s_stm32_write(const struct device *dev, void *mem_block, size_t size)
{
	struct i2s_stm32_data *const dev_data = dev->data;
	int ret;

	if (dev_data->tx.state != I2S_STATE_RUNNING && dev_data->tx.state != I2S_STATE_READY) {
		LOG_DBG("invalid state");
		return -EIO;
	}

	/* Add data to the end of the TX queue */
	ret = queue_put(dev_data->tx.msgq, mem_block, size, dev_data->tx.cfg.timeout);
	if (ret < 0) {
		LOG_ERR("queue_put() <FAILED>: ret=%d, used=%d/%d", ret,
			k_msgq_num_used_get(dev_data->tx.msgq), CONFIG_I2S_STM32_TX_BLOCK_COUNT);
	}

	return ret;
}

static DEVICE_API(i2s, i2s_stm32_driver_api) = {
	.configure = i2s_stm32_configure,
	.config_get = i2s_stm32_config_get,
	.read = i2s_stm32_read,
	.write = i2s_stm32_write,
	.trigger = i2s_stm32_trigger,
};

static int reload_dma(const struct device *dev_dma, uint32_t channel,
		      struct dma_config *dcfg, void *src, void *dst,
		      uint32_t blk_size)
{
	int ret;

	ret = dma_reload(dev_dma, channel, (uint32_t)src, (uint32_t)dst, blk_size);
	if (ret < 0) {
		return ret;
	}

	ret = dma_start(dev_dma, channel);

	return ret;
}

static int start_dma(const struct device *dev_dma, uint32_t channel,
		     struct dma_config *dcfg, void *src,
		     bool src_addr_increment, void *dst,
		     bool dst_addr_increment, uint8_t fifo_threshold,
		     uint32_t blk_size)
{
	struct dma_block_config blk_cfg;
	int ret;

	memset(&blk_cfg, 0, sizeof(blk_cfg));
	blk_cfg.block_size = blk_size;
	blk_cfg.source_address = (uint32_t)src;
	blk_cfg.dest_address = (uint32_t)dst;
	if (src_addr_increment) {
		blk_cfg.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	} else {
		blk_cfg.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	}
	if (dst_addr_increment) {
		blk_cfg.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	} else {
		blk_cfg.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	}
	blk_cfg.fifo_mode_control = fifo_threshold;

	dcfg->head_block = &blk_cfg;

	ret = dma_config(dev_dma, channel, dcfg);
	if (ret < 0) {
		return ret;
	}

	ret = dma_start(dev_dma, channel);

	return ret;
}

static void rx_stream_disable(struct i2s_stm32_stream *stream, const struct device *dev);
static void tx_stream_disable(struct i2s_stm32_stream *stream, const struct device *dev);

/* This function is executed in the interrupt context */
static void dma_rx_callback(const struct device *dma_dev, void *arg,
			    uint32_t channel, int status)
{
	ARG_UNUSED(channel);
	const struct device *dev = arg;
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	struct i2s_stm32_stream *stream = &dev_data->rx;
	void *mblk_tmp;
	int ret;

	if (status < 0) {
		ret = -EIO;
		stream->state = I2S_STATE_ERROR;
		goto rx_disable;
	}

	__ASSERT_NO_MSG(stream->mem_block != NULL);

	/* Stop reception if there was an error */
	if (stream->state == I2S_STATE_ERROR) {
		goto rx_disable;
	}

	mblk_tmp = stream->mem_block;

	/* Prepare to receive the next data block */
	ret = k_mem_slab_alloc(stream->cfg.mem_slab, &stream->mem_block,
			       K_NO_WAIT);
	if (ret < 0) {
		/* The completed block is not queued, give it back */
		k_mem_slab_free(stream->cfg.mem_slab, mblk_tmp);
		stream->state = I2S_STATE_ERROR;
		goto rx_disable;
	}

	ret = reload_dma(stream->dev_dma, stream->dma_channel,
			&stream->dma_cfg,
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
			(void *)LL_SPI_DMA_GetRxRegAddr(cfg->i2s),
#else
			(void *)LL_SPI_DMA_GetRegAddr(cfg->i2s),
#endif
			stream->mem_block,
			stream->cfg.block_size);
	if (ret < 0) {
		LOG_DBG("Failed to start RX DMA transfer: %d", ret);
		k_mem_slab_free(stream->cfg.mem_slab, mblk_tmp);
		stream->state = I2S_STATE_ERROR;
		goto rx_disable;
	}

	/*
	 * Assure cache coherency after DMA write operation. This does not protect
	 * against a dirty line evicted during the transfer: on SoCs with a data
	 * cache, the RX memory slab must be in non-cacheable memory (__nocache with
	 * CONFIG_NOCACHE_MEMORY=y).
	 */
	sys_cache_data_invd_range(mblk_tmp, stream->cfg.block_size);

	/* All block data received */
	ret = queue_put(stream->msgq, mblk_tmp,
			stream->cfg.block_size, 0);
	if (ret < 0) {
		LOG_ERR("queue_put() <FAILED>: ret=%d, used=%d/%d", ret,
			k_msgq_num_used_get(stream->msgq), CONFIG_I2S_STM32_RX_BLOCK_COUNT);
		k_mem_slab_free(stream->cfg.mem_slab, mblk_tmp);
		stream->state = I2S_STATE_ERROR;
		goto rx_disable;
	}

	/* Stop reception if we were requested */
	if (stream->state == I2S_STATE_STOPPING) {
		stream->state = I2S_STATE_READY;
		goto rx_disable;
	}

	return;

rx_disable:
	rx_stream_disable(stream, dev);
}

static void dma_tx_callback(const struct device *dma_dev, void *arg,
			    uint32_t channel, int status)
{
	ARG_UNUSED(channel);
	const struct device *dev = arg;
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	struct i2s_stm32_stream *stream = &dev_data->tx;
	size_t mem_block_size = 0;
	int ret;

	if (status < 0) {
		ret = -EIO;
		stream->state = I2S_STATE_ERROR;
		goto tx_disable;
	}

	__ASSERT_NO_MSG(stream->mem_block != NULL);

	/* All block data sent */
	k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
	stream->mem_block = NULL;

	/* Stop transmission if there was an error */
	if (stream->state == I2S_STATE_ERROR) {
		LOG_ERR("TX error detected");
		goto tx_disable;
	}

	/* Check if we finished transferring one block and stopping is requested */
	if ((stream->state == I2S_STATE_STOPPING) && (status == DMA_STATUS_COMPLETE)) {
		/*
		 * Check if all tx samples have been completely handled
		 * as stated in zephyr i2s specification, in case of DRAIN command
		 * send all data in the transmit queue and stop the transmission.
		 */
		if (queue_is_empty(stream->msgq) == true) {
			stream_queue_drop(stream);
			stream->state = I2S_STATE_READY;
			goto tx_disable;
		} else if (stream->tx_stop_for_drain == false) {
			/*
			 * In case of STOP command, just stop the transmission
			 * at the current. The transmission can be resumed.
			 */
			stream->state = I2S_STATE_READY;
			goto tx_disable;
		}
		/* else: DRAIN trigger -> continue TX normally until queue is empty */
	}

	/* Stop transmission if we were requested */
	if (stream->last_block) {
		stream->state = I2S_STATE_READY;
		goto tx_disable;
	}

	/* Prepare to send the next data block */
	ret = queue_get(stream->msgq, &stream->mem_block,
			&mem_block_size, 0);
	if (ret < 0) {
		if (stream->state == I2S_STATE_STOPPING) {
			stream->state = I2S_STATE_READY;
		} else {
			stream->state = I2S_STATE_ERROR;
			LOG_ERR("queue_get() <FAILED>: ret=%d, used=%d/%d", ret,
				k_msgq_num_used_get(stream->msgq), CONFIG_I2S_STM32_TX_BLOCK_COUNT);
		}
		goto tx_disable;
	}

	/* Assure cache coherency before DMA read operation */
	sys_cache_data_flush_range(stream->mem_block, mem_block_size);

	ret = reload_dma(stream->dev_dma, stream->dma_channel,
			&stream->dma_cfg,
			stream->mem_block,
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
			(void *)LL_SPI_DMA_GetTxRegAddr(cfg->i2s),
#else
			(void *)LL_SPI_DMA_GetRegAddr(cfg->i2s),
#endif
			mem_block_size);
	if (ret < 0) {
		LOG_DBG("Failed to start TX DMA transfer: %d", ret);
		goto tx_disable;
	}

	return;

tx_disable:
	if ((stream->cfg.options & I2S_OPT_BIT_CLK_GATED) != 0 || dev_data->fd_active) {
		tx_stream_disable(stream, dev);
	} else if (stream->mem_block != NULL) {
		/* Bit clock keeps running, but do not leak the pending block */
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
	} else {
		/* Bit clock keeps running and no block is pending */
	}

	if (dev_data->rx_drain_with_tx) {
		dev_data->rx_drain_with_tx = false;
		if (dev_data->rx.state == I2S_STATE_RUNNING) {
			/* Receive the block in progress, then stop */
			dev_data->rx.state = I2S_STATE_STOPPING;
		}
	}
}

static uint32_t i2s_stm32_irq_count;
static uint32_t i2s_stm32_irq_ovr_count;
static uint32_t i2s_stm32_irq_udr_count;

static void i2s_stm32_isr(const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;

	/* OVR error must be explicitly cleared */
	if (LL_I2S_IsActiveFlag_OVR(cfg->i2s)) {
		i2s_stm32_irq_ovr_count++;
		LL_I2S_ClearFlag_OVR(cfg->i2s);
	}

	/* NOTE: UDR error must be explicitly cleared on STM32H7 */
	if (LL_I2S_IsActiveFlag_UDR(cfg->i2s)) {
		i2s_stm32_irq_udr_count++;
		LL_I2S_ClearFlag_UDR(cfg->i2s);
	}

	i2s_stm32_irq_count++;
}

static int i2s_stm32_initialize(const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	struct i2s_stm32_stream *stream = &dev_data->tx;
	int ret;

	/* Initialize the variable used to handle the TX */
	stream->tx_stop_for_drain = false;

	/* Enable I2S clock propagation */
	ret = i2s_stm32_enable_clock(dev);
	if (ret < 0) {
		LOG_ERR("%s: clock enabling failed: %d",  __func__, ret);
		return -EIO;
	}

#ifdef CONFIG_STM32_HAL2
	LL_I2S_EnableI2SMode(cfg->i2s);
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
	if (cfg->ioswp) {
		LL_I2S_EnableIOSwap(cfg->i2s);
	}
#endif

	/* Configure dt provided device signals when available */
	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("I2S pinctrl setup failed (%d)", ret);
		return ret;
	}

	cfg->irq_config(dev);

	/* Get the binding to the DMA device */
	if (!device_is_ready(dev_data->tx.dev_dma)) {
		LOG_ERR("%s device not ready", dev_data->tx.dev_dma->name);
		return -ENODEV;
	}
	if (!device_is_ready(dev_data->rx.dev_dma)) {
		LOG_ERR("%s device not ready", dev_data->rx.dev_dma->name);
		return -ENODEV;
	}

	dev_data->rx.dma_cfg.user_data = (void *)dev;
	dev_data->tx.dma_cfg.user_data = (void *)dev;

	LOG_INF("%s inited", dev->name);

	return 0;
}

#if I2S_STM32_HAS_FULL_DUPLEX
static bool i2s_stm32_use_fd(const struct device *dev);
static int i2s_stm32_fd_stream_start(struct i2s_stm32_stream *stream, const struct device *dev);
static void i2s_stm32_fd_stream_disable(struct i2s_stm32_stream *stream, const struct device *dev);
#endif

static int rx_stream_start(struct i2s_stm32_stream *stream, const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	int ret;

#if I2S_STM32_HAS_FULL_DUPLEX
	if (i2s_stm32_use_fd(dev)) {
		return i2s_stm32_fd_stream_start(stream, dev);
	}
#endif

	ret = k_mem_slab_alloc(stream->cfg.mem_slab, &stream->mem_block,
			       K_NO_WAIT);
	if (ret < 0) {
		return ret;
	}

	if (stream->master) {
		LL_I2S_SetTransferMode(cfg->i2s, LL_I2S_MODE_MASTER_RX);
	} else {
		LL_I2S_SetTransferMode(cfg->i2s, LL_I2S_MODE_SLAVE_RX);
	}

	ret = start_dma(stream->dev_dma, stream->dma_channel,
			&stream->dma_cfg,
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
			(void *)LL_SPI_DMA_GetRxRegAddr(cfg->i2s),
#else
			(void *)LL_SPI_DMA_GetRegAddr(cfg->i2s),
#endif
			stream->src_addr_increment, stream->mem_block,
			stream->dst_addr_increment, stream->fifo_threshold,
			stream->cfg.block_size);
	if (ret < 0) {
		LOG_ERR("Failed to start RX DMA transfer: %d", ret);
		return ret;
	}

	LL_I2S_EnableDMAReq_RX(cfg->i2s);

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
	LL_I2S_EnableIT_OVR(cfg->i2s);
	LL_I2S_EnableIT_UDR(cfg->i2s);
	LL_I2S_EnableIT_FRE(cfg->i2s);
	LL_I2S_Enable(cfg->i2s);
	LL_SPI_StartMasterTransfer(cfg->i2s);
#else
	LL_I2S_EnableIT_ERR(cfg->i2s);
	LL_I2S_Enable(cfg->i2s);
#endif


	return 0;
}

/*
 * Wait until the last frame is shifted out. The wait is bounded because in
 * slave mode the bit clock may be absent and the busy flag would never clear.
 */
static void i2s_tx_wait_idle(const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	/*
	 * The DMA completes when the last word is written to the FIFO, which
	 * can hold several frames, plus one frame in the shift register.
	 */
	const uint32_t frame_freq = dev_data->tx.cfg.frame_clk_freq != 0U ?
				    dev_data->tx.cfg.frame_clk_freq : 8000U;
	uint32_t timeout_us = (8U * USEC_PER_SEC) / frame_freq + 10U;

	while (ll_i2s_dma_busy(cfg->i2s) != 0U) {
		if (timeout_us == 0U) {
			LOG_DBG("TX did not become idle in time");
			break;
		}
		k_busy_wait(1);
		timeout_us--;
	}
}

static void i2s_tx_disable(const struct device *dev, bool wait_idle)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	int ret;

	if (ll_i2s_is_enabled(cfg->i2s) != 0U) {
		if (wait_idle) {
			i2s_tx_wait_idle(dev);
		}
		LL_I2S_Disable(cfg->i2s);
	}

	LL_I2S_DisableDMAReq_TX(cfg->i2s);
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
	LL_I2S_DisableIT_OVR(cfg->i2s);
	LL_I2S_DisableIT_UDR(cfg->i2s);
	LL_I2S_DisableIT_FRE(cfg->i2s);
#else
	LL_I2S_DisableIT_ERR(cfg->i2s);
#endif

	ret = dma_stop(dev_data->tx.dev_dma, dev_data->tx.dma_channel);
	if (ret < 0) {
		LOG_ERR("Failed to stop the TX DMA: %d", ret);
	}
}

#if I2S_STM32_HAS_FULL_DUPLEX

/* Number of directions currently enabled in the shared peripheral */
static uint32_t i2s_stm32_fd_users(const struct i2s_stm32_data *dev_data)
{
	return (dev_data->rx.hw_active ? 1U : 0U) + (dev_data->tx.hw_active ? 1U : 0U);
}

/*
 * Full duplex is used when both directions are configured with the same clock,
 * format and role. Otherwise the single direction behavior is kept.
 */
static bool i2s_stm32_use_fd(const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;

	return cfg->full_duplex && dev_data->fd_configured;
}

/* Words in one frame: the I2S format always has 2 channels */
static uint32_t i2s_stm32_words_per_frame(const struct i2s_config *i2s_cfg)
{
	return ((i2s_cfg->format & I2S_FMT_DATA_FORMAT_MASK) == I2S_FMT_DATA_FORMAT_I2S) ?
		2U : i2s_cfg->channels;
}

/* Words left to the end of the frame after the DMA moved part of a block of len bytes */
static uint32_t i2s_stm32_fd_words_to_frame_end(const struct i2s_stm32_stream *stream,
						 uint32_t len)
{
	const uint32_t ch = i2s_stm32_words_per_frame(&stream->cfg);
	struct dma_status st;

	if (dma_get_status(stream->dev_dma, stream->dma_channel, &st) < 0) {
		return 0U;
	}

	return (ch - ((len - st.pending_length) / stream->dma_cfg.source_data_size) % ch) % ch;
}

/*
 * The H7 I2S has no flag that tells which channel a word belongs to, so the
 * driver has to count words to know where a frame begins. While one direction
 * streams and the other is idle, the idle one keeps moving words through its
 * DMA: TX sends a zero word, RX reads into a discard word. Nothing is lost to
 * an RX overrun, and TX never underruns, which in PCM format would resume on
 * an arbitrary slot. The block is one frame long and circular: it runs for as
 * long as the direction stays idle without any interrupt, and its pending
 * length always gives the position in the current frame. The next start of
 * the direction reads it to begin on a frame boundary.
 */
static void i2s_stm32_fd_idle_dma_start(const struct device *dev,
					 struct i2s_stm32_stream *stream, bool is_tx)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	struct dma_config dcfg = stream->dma_cfg;
	struct dma_block_config blk = {
		.source_address = is_tx ? (uint32_t)&dev_data->tx_idle_word :
					  (uint32_t)LL_SPI_DMA_GetRxRegAddr(cfg->i2s),
		.dest_address = is_tx ? (uint32_t)LL_SPI_DMA_GetTxRegAddr(cfg->i2s) :
					(uint32_t)&dev_data->rx_idle_word,
		.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
		.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
		.source_reload_en = 1U,
		.dest_reload_en = 1U,
		.fifo_mode_control = stream->fifo_threshold,
	};

	if (stream->cfg.frame_clk_freq == 0U) {
		return;
	}

	blk.block_size = stream->dma_cfg.source_data_size * i2s_stm32_words_per_frame(&stream->cfg);
	dcfg.head_block = &blk;
	dcfg.dma_callback = NULL;

	if ((dma_config(stream->dev_dma, stream->dma_channel, &dcfg) < 0) ||
	    (dma_start(stream->dev_dma, stream->dma_channel) < 0)) {
		LOG_ERR("Failed to start the %s idle DMA", is_tx ? "TX" : "RX");
		return;
	}

	if (is_tx) {
		LL_I2S_EnableDMAReq_TX(cfg->i2s);
	} else {
		LL_I2S_EnableDMAReq_RX(cfg->i2s);
	}
}

static void i2s_stm32_fd_idle_dma_stop(const struct i2s_stm32_cfg *cfg,
				       const struct i2s_stm32_stream *stream, bool is_tx)
{
	if (is_tx) {
		LL_I2S_DisableDMAReq_TX(cfg->i2s);
	} else {
		LL_I2S_DisableDMAReq_RX(cfg->i2s);
	}

	dma_stop(stream->dev_dma, stream->dma_channel);
}

/*
 * Skip words without the DMA: send zeros on TX, read and discard on RX. A
 * master that runs out of transmit data repeats the last word, so zeros also
 * make a stopped transmitter silent.
 */
static void i2s_stm32_fd_skip_words(const struct i2s_stm32_cfg *cfg,
			     const struct i2s_stm32_stream *stream, bool is_tx, uint32_t words)
{
	const bool is_32bit = (stream->cfg.word_size > 16U);
	uint32_t count = 0U;
	uint32_t wait_us = 0U;

	while ((count < words) && (wait_us < 1000U)) {
		if ((is_tx ? LL_SPI_IsActiveFlag_TXP(cfg->i2s) :
			     LL_SPI_IsActiveFlag_RXP(cfg->i2s)) == 0U) {
			k_busy_wait(1);
			wait_us++;
			continue;
		}

		if (is_tx && is_32bit) {
			LL_SPI_TransmitData32(cfg->i2s, 0U);
		} else if (is_tx) {
			LL_SPI_TransmitData16(cfg->i2s, 0U);
		} else if (is_32bit) {
			(void)LL_SPI_ReceiveData32(cfg->i2s);
		} else {
			(void)LL_SPI_ReceiveData16(cfg->i2s);
		}
		count++;
	}
}

/*
 * Start one direction of a full duplex instance. The first direction to start
 * sets the mode and enables the peripheral. A direction that starts while the
 * other one runs only enables its own DMA request and interrupts.
 */
/*
 * Start one direction. With defer_enable the first direction only arms its DMA
 * and leaves the peripheral disabled, so that the other direction can be armed
 * before the clock starts (see i2s_stm32_fd_start_both()).
 */
static int i2s_stm32_fd_stream_arm(struct i2s_stm32_stream *stream, const struct device *dev,
				   bool defer_enable)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	const bool joining = dev_data->fd_arming;
	const bool is_tx = (stream == &dev_data->tx);
	struct i2s_stm32_stream *other = is_tx ? &dev_data->rx : &dev_data->tx;
	size_t mem_block_size = 0;
	unsigned int key;
	bool first;
	int ret;

	if (is_tx) {
		ret = queue_get(stream->msgq, &stream->mem_block, &mem_block_size, 0);
		if (ret < 0) {
			LOG_ERR("queue_get() <FAILED>: ret=%d, used=%d/%d", ret,
				k_msgq_num_used_get(stream->msgq), CONFIG_I2S_STM32_TX_BLOCK_COUNT);
			return ret;
		}

		/* Assure cache coherency before DMA read operation */
		sys_cache_data_flush_range(stream->mem_block, mem_block_size);
	} else {
		ret = k_mem_slab_alloc(stream->cfg.mem_slab, &stream->mem_block, K_NO_WAIT);
		if (ret < 0) {
			return ret;
		}
	}

	key = irq_lock();

	first = (i2s_stm32_fd_users(dev_data) == 0U);
	if (first) {
		/* The mode can only be changed while the peripheral is disabled */
		if (ll_i2s_is_enabled(cfg->i2s) != 0U) {
			LL_I2S_Disable(cfg->i2s);
		}

		LL_I2S_SetTransferMode(cfg->i2s, stream->master ?
				       LL_I2S_MODE_MASTER_FULL_DUPLEX :
				       LL_I2S_MODE_SLAVE_FULL_DUPLEX);
		LL_SPI_SetUDRConfiguration(cfg->i2s, LL_SPI_UDR_CONFIG_REGISTER_PATTERN);
		LL_I2S_ClearFlag_OVR(cfg->i2s);
		LL_I2S_ClearFlag_UDR(cfg->i2s);
	} else if (!joining) {
		const uint32_t frame_bytes = stream->dma_cfg.source_data_size *
					     i2s_stm32_words_per_frame(&stream->cfg);

		/* Stop the idle DMA and skip the words up to the next frame start */
		i2s_stm32_fd_idle_dma_stop(cfg, stream, is_tx);
		i2s_stm32_fd_skip_words(cfg, stream, is_tx,
					i2s_stm32_fd_words_to_frame_end(stream, frame_bytes));
		if (is_tx) {
			LL_I2S_ClearFlag_UDR(cfg->i2s);
		}
	}

	if (is_tx) {
		ret = start_dma(stream->dev_dma, stream->dma_channel, &stream->dma_cfg,
				stream->mem_block, stream->src_addr_increment,
				(void *)LL_SPI_DMA_GetTxRegAddr(cfg->i2s),
				stream->dst_addr_increment, stream->fifo_threshold,
				stream->cfg.block_size);
	} else {
		ret = start_dma(stream->dev_dma, stream->dma_channel, &stream->dma_cfg,
				(void *)LL_SPI_DMA_GetRxRegAddr(cfg->i2s),
				stream->src_addr_increment, stream->mem_block,
				stream->dst_addr_increment, stream->fifo_threshold,
				stream->cfg.block_size);
	}
	if (ret < 0) {
		irq_unlock(key);
		LOG_ERR("Failed to start %s DMA transfer: %d", is_tx ? "TX" : "RX", ret);
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
		return ret;
	}

	if (is_tx) {
		LL_I2S_EnableDMAReq_TX(cfg->i2s);
		LL_I2S_EnableIT_UDR(cfg->i2s);
	} else {
		LL_I2S_EnableDMAReq_RX(cfg->i2s);
		LL_I2S_EnableIT_OVR(cfg->i2s);
	}
	LL_I2S_EnableIT_FRE(cfg->i2s);

	stream->hw_active = true;
	dev_data->fd_active = true;

	if (first && defer_enable) {
		dev_data->fd_arming = true;
	} else if (first) {
		/*
		 * Track the frame phase of the other direction from the first
		 * word. The TX idle DMA also gives a master that only receives
		 * the transmit data it needs to start the clock.
		 */
		i2s_stm32_fd_idle_dma_start(dev, other, !is_tx);
		LL_I2S_Enable(cfg->i2s);
		LL_SPI_StartMasterTransfer(cfg->i2s);
	}

	irq_unlock(key);

	return 0;
}

static int i2s_stm32_fd_stream_start(struct i2s_stm32_stream *stream, const struct device *dev)
{
	return i2s_stm32_fd_stream_arm(stream, dev, false);
}

/*
 * Start both directions on the same frame: arm the receiver and the
 * transmitter, then enable the peripheral once, so that the receiver does not
 * collect idle frames before the first transmitted one.
 */
static int i2s_stm32_fd_start_both(const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	struct i2s_stm32_stream *rx = &dev_data->rx;
	struct i2s_stm32_stream *tx = &dev_data->tx;
	unsigned int key;
	int ret;

	if (rx->state != I2S_STATE_READY || tx->state != I2S_STATE_READY) {
		LOG_ERR("START trigger: invalid state %d/%d", rx->state, tx->state);
		return -EIO;
	}

	__ASSERT_NO_MSG(rx->mem_block == NULL && tx->mem_block == NULL);

	ret = i2s_stm32_fd_stream_arm(rx, dev, true);
	if (ret == 0) {
		ret = i2s_stm32_fd_stream_arm(tx, dev, false);
		if (ret != 0) {
			/* Undo the receiver, the peripheral was never enabled */
			i2s_stm32_fd_stream_disable(rx, dev);
			k_mem_slab_free(rx->cfg.mem_slab, rx->mem_block);
			rx->mem_block = NULL;
		}
	}

	key = irq_lock();
	dev_data->fd_arming = false;
	if (ret == 0) {
		LL_I2S_Enable(cfg->i2s);
		LL_SPI_StartMasterTransfer(cfg->i2s);
	}
	irq_unlock(key);

	if (ret != 0) {
		LOG_ERR("START trigger failed %d", ret);
		return ret;
	}

	rx->state = I2S_STATE_RUNNING;
	rx->last_block = false;
	tx->state = I2S_STATE_RUNNING;
	tx->last_block = false;

	return 0;
}

/*
 * Stop one direction of a full duplex instance. The other direction is left
 * running: the peripheral is disabled only when the last direction stops, and
 * only if the bit clock is gated.
 */
static void i2s_stm32_fd_stream_disable(struct i2s_stm32_stream *stream, const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	const bool is_tx = (stream == &dev_data->tx);
	struct i2s_stm32_stream *other = is_tx ? &dev_data->rx : &dev_data->tx;
	unsigned int key = irq_lock();

	if (stream->hw_active) {
		if (is_tx) {
			LL_I2S_DisableDMAReq_TX(cfg->i2s);
			LL_I2S_DisableIT_UDR(cfg->i2s);
		} else {
			LL_I2S_DisableDMAReq_RX(cfg->i2s);
			LL_I2S_DisableIT_OVR(cfg->i2s);
		}

		dma_stop(stream->dev_dma, stream->dma_channel);
		stream->hw_active = false;

		/* DMA stopped mid-frame: finish that frame so the next start is aligned */
		i2s_stm32_fd_skip_words(cfg, stream, is_tx,
					i2s_stm32_fd_words_to_frame_end(stream,
									stream->cfg.block_size));

		if (other->hw_active) {
			i2s_stm32_fd_idle_dma_start(dev, stream, is_tx);
		} else {
			i2s_stm32_fd_idle_dma_stop(cfg, other, !is_tx);
			LL_I2S_DisableIT_FRE(cfg->i2s);

			if ((stream->cfg.options & I2S_OPT_BIT_CLK_GATED) != 0) {
				if (is_tx) {
					i2s_tx_wait_idle(dev);
				}
				LL_I2S_Disable(cfg->i2s);
			}

			if (is_tx && (ll_i2s_is_enabled(cfg->i2s) != 0U)) {
				i2s_stm32_fd_skip_words(cfg, stream, true, 2U);
			}

			dev_data->fd_active = false;
		}
	}

	irq_unlock(key);

	if (stream->mem_block != NULL) {
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
	}
}

#endif /* I2S_STM32_HAS_FULL_DUPLEX */

static int tx_stream_start(struct i2s_stm32_stream *stream, const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	size_t mem_block_size = 0;
	int ret;

#if I2S_STM32_HAS_FULL_DUPLEX
	if (i2s_stm32_use_fd(dev)) {
		return i2s_stm32_fd_stream_start(stream, dev);
	}
#endif

	/*
	 * With a continuous bit clock the peripheral is left enabled after a
	 * stop. Mode and DMA can only be reconfigured while it is disabled.
	 */
	i2s_tx_disable(dev, true);

	ret = queue_get(stream->msgq, &stream->mem_block,
			&mem_block_size, 0);
	if (ret < 0) {
		LOG_ERR("queue_get() <FAILED>: ret=%d, used=%d/%d", ret,
			k_msgq_num_used_get(stream->msgq), CONFIG_I2S_STM32_TX_BLOCK_COUNT);
		return ret;
	}

	/* Assure cache coherency before DMA read operation */
	sys_cache_data_flush_range(stream->mem_block, mem_block_size);

	if (stream->master) {
		LL_I2S_SetTransferMode(cfg->i2s, LL_I2S_MODE_MASTER_TX);
	} else {
		LL_I2S_SetTransferMode(cfg->i2s, LL_I2S_MODE_SLAVE_TX);
	}

	ret = start_dma(stream->dev_dma, stream->dma_channel,
			&stream->dma_cfg,
			stream->mem_block, stream->src_addr_increment,
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
			(void *)LL_SPI_DMA_GetTxRegAddr(cfg->i2s),
#else
			(void *)LL_SPI_DMA_GetRegAddr(cfg->i2s),
#endif
			stream->dst_addr_increment, stream->fifo_threshold,
			stream->cfg.block_size);
	if (ret < 0) {
		LOG_ERR("Failed to start TX DMA transfer: %d", ret);
		return ret;
	}

	LL_I2S_EnableDMAReq_TX(cfg->i2s);

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
	LL_I2S_EnableIT_OVR(cfg->i2s);
	LL_I2S_EnableIT_UDR(cfg->i2s);
	LL_I2S_EnableIT_FRE(cfg->i2s);

	LL_I2S_Enable(cfg->i2s);
	LL_SPI_StartMasterTransfer(cfg->i2s);
#else
	LL_I2S_EnableIT_ERR(cfg->i2s);
	LL_I2S_Enable(cfg->i2s);
#endif

	return 0;
}

static void rx_stream_disable(struct i2s_stm32_stream *stream, const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
#if I2S_STM32_HAS_FULL_DUPLEX
	struct i2s_stm32_data *const dev_data = dev->data;

	if (dev_data->fd_active) {
		i2s_stm32_fd_stream_disable(stream, dev);
		return;
	}
#endif

	LL_I2S_Disable(cfg->i2s);

	LL_I2S_DisableDMAReq_RX(cfg->i2s);
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
	LL_I2S_DisableIT_OVR(cfg->i2s);
	LL_I2S_DisableIT_UDR(cfg->i2s);
	LL_I2S_DisableIT_FRE(cfg->i2s);
#else
	LL_I2S_DisableIT_ERR(cfg->i2s);
#endif

	dma_stop(stream->dev_dma, stream->dma_channel);
	if (stream->mem_block != NULL) {
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
	}
}

static void tx_stream_disable(struct i2s_stm32_stream *stream, const struct device *dev)
{
#if I2S_STM32_HAS_FULL_DUPLEX
	struct i2s_stm32_data *const dev_data = dev->data;

	if (dev_data->fd_active) {
		i2s_stm32_fd_stream_disable(stream, dev);
		return;
	}
#endif

	/*
	 * Only a stream that has ended regularly still has to send its last
	 * frame. A drop or an error stops at once.
	 */
	i2s_tx_disable(dev, stream->state == I2S_STATE_READY);

	if (stream->mem_block != NULL) {
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
	}
}

/* src_dev and dest_dev should be 'MEMORY' or 'PERIPHERAL'. */
#define I2S_DMA_CHANNEL_INIT(index, dir, src_dev, dest_dev)			\
	.dir = {								\
		.dev_dma = DEVICE_DT_GET(STM32_DT_INST_DMA_CTLR(index, dir)),	\
		.dma_channel = DT_INST_DMAS_CELL_BY_NAME(index, dir, channel),	\
		.dma_cfg = {							\
			.block_count = 2,					\
			.dma_slot = STM32_DT_INST_DMA_SLOT(index, dir),		\
			.channel_direction = src_dev##_TO_##dest_dev,		\
			.source_data_size = 2,  /* 16bit default */		\
			.dest_data_size = 2,    /* 16bit default */		\
			/* single transfers (burst length = data size) */	\
			.source_burst_length = 2,				\
			.dest_burst_length = 2,					\
			.channel_priority = STM32_DMA_CONFIG_PRIORITY(		\
				STM32_DT_INST_DMA_CHANNEL_CONFIG(index, dir)),	\
			.dma_callback = dma_##dir##_callback,			\
		},								\
		.src_addr_increment = STM32_DMA_CONFIG_##src_dev##_ADDR_INC(	\
			STM32_DT_INST_DMA_CHANNEL_CONFIG(index, dir)),		\
		.dst_addr_increment = STM32_DMA_CONFIG_##dest_dev##_ADDR_INC(	\
			STM32_DT_INST_DMA_CHANNEL_CONFIG(index, dir)),		\
		.fifo_threshold = STM32_DMA_FEATURES_FIFO_THRESHOLD(		\
			STM32_DT_INST_DMA_FEATURES(index, dir)),		\
		.stream_start = dir##_stream_start,				\
		.stream_disable = dir##_stream_disable,				\
		.msgq = &dir##_##index##_queue,					\
	}

#define I2S_STM32_INIT(index)							\
										\
	static void i2s_stm32_irq_config_func_##index(const struct device *dev);\
										\
	BUILD_ASSERT(!DT_INST_PROP_OR(index, st_full_duplex, 0) ||			\
		     IS_ENABLED(I2S_STM32_HAS_FULL_DUPLEX),				\
		     "st,full-duplex is not supported on this SoC");		\
	BUILD_ASSERT(!DT_INST_PROP_OR(index, st_full_duplex, 0) ||			\
		     (DT_INST_DMAS_HAS_NAME(index, rx) &&				\
		      DT_INST_DMAS_HAS_NAME(index, tx)),				\
		     "st,full-duplex needs a tx and a rx DMA");			\
										\
	PINCTRL_DT_INST_DEFINE(index);						\
										\
	static const struct stm32_pclken clk_##index[] = STM32_DT_INST_CLOCKS(index); \
										\
	static const struct i2s_stm32_cfg i2s_stm32_config_##index = {		\
		.i2s = (SPI_TypeDef *)DT_INST_REG_ADDR(index),			\
		.pclken = clk_##index,						\
		.pclk_len = DT_INST_NUM_CLOCKS(index),				\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(index),			\
		.irq_config = i2s_stm32_irq_config_func_##index,		\
		.master_clk_sel = DT_INST_PROP(index, mck_enabled),		\
		.ioswp = DT_INST_PROP(index, ioswp),				\
		.full_duplex = DT_INST_PROP_OR(index, st_full_duplex, 0),		\
	};									\
										\
	K_MSGQ_DEFINE_STATIC_TYPE(rx_##index##_queue, struct queue_item,	\
				  CONFIG_I2S_STM32_RX_BLOCK_COUNT);		\
	K_MSGQ_DEFINE_STATIC_TYPE(tx_##index##_queue, struct queue_item,	\
				  CONFIG_I2S_STM32_TX_BLOCK_COUNT);		\
										\
	static struct i2s_stm32_data i2s_stm32_data_##index = {			\
		IF_ENABLED(DT_INST_DMAS_HAS_NAME(index, rx),			\
			   (I2S_DMA_CHANNEL_INIT(index, rx, PERIPHERAL, MEMORY))),\
		IF_ENABLED(DT_INST_DMAS_HAS_NAME(index, tx),			\
			   (I2S_DMA_CHANNEL_INIT(index, tx, MEMORY, PERIPHERAL))),\
	};									\
	DEVICE_DT_INST_DEFINE(index,						\
			      &i2s_stm32_initialize, NULL,			\
			      &i2s_stm32_data_##index,				\
			      &i2s_stm32_config_##index, POST_KERNEL,		\
			      CONFIG_I2S_INIT_PRIORITY, &i2s_stm32_driver_api);	\
										\
	static void i2s_stm32_irq_config_func_##index(const struct device *dev)	\
	{									\
		IRQ_CONNECT(DT_INST_IRQN(index),				\
			    DT_INST_IRQ(index, priority),			\
			    i2s_stm32_isr, DEVICE_DT_INST_GET(index), 0);	\
		irq_enable(DT_INST_IRQN(index));				\
	}

/*
 * The I2S and the SPI nodes of a peripheral describe the same hardware, so only
 * one of them can be enabled.
 */
#define I2S_STM32_SPI_MODE_ENABLED(spi_node, i2s_addr)				\
	BUILD_ASSERT(DT_REG_ADDR(spi_node) != (i2s_addr),			\
		     "Node " DT_NODE_PATH(spi_node) " enabled both SPI and I2S mode");

#define I2S_STM32_CHECK_SPI(index)						\
	DT_FOREACH_STATUS_OKAY_VARGS(st_stm32_spi, I2S_STM32_SPI_MODE_ENABLED,	\
				     DT_INST_REG_ADDR(index))

DT_INST_FOREACH_STATUS_OKAY(I2S_STM32_CHECK_SPI)

DT_INST_FOREACH_STATUS_OKAY(I2S_STM32_INIT)
