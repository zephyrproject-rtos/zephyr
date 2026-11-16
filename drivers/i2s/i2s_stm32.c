/*
 * Copyright (c) 2018 STMicroelectronics
 * Copyright (c) 2026 Mario Paja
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
static bool i2s_stm32_shared_params_equal(const struct i2s_config *cfg0,
					  const struct i2s_config *cfg1)
{
	const uint32_t shared_opts = I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET |
				     I2S_OPT_BIT_CLK_GATED;

	return (cfg0->frame_clk_freq == cfg1->frame_clk_freq) &&
	       (cfg0->word_size == cfg1->word_size) && (cfg0->channels == cfg1->channels) &&
	       (cfg0->format == cfg1->format) &&
	       ((cfg0->options & shared_opts) == (cfg1->options & shared_opts));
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
	bool keep_shared_regs = false;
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

	if ((dev_data->rx.fd_dropped_block != NULL) || (dev_data->tx.fd_dropped_block != NULL)) {
		/* A dropped block is still in transfer, see i2s_stm32_fd_drop_in_flight() */
		return -EBUSY;
	}

	if (dir == I2S_DIR_TX && !dev_data->rx.fd_in_use) {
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
		dev_data->fd_configured = false;
		return 0;
	}

	if (cfg->full_duplex && (other->state != I2S_STATE_NOT_READY)) {
		if (i2s_stm32_shared_params_equal(&other->cfg, i2s_cfg)) {
			if (dev_data->fd_configured) {
				/* Shared parameters already programmed, the other may be running */
				keep_shared_regs = true;
			} else if (other->state == I2S_STATE_READY) {
				/* Same clock, format and role as the idle other direction */
				dev_data->fd_configured = true;
			} else {
				/* Same parameters as the running other direction, keep its clock */
				keep_shared_regs = true;
				/* Join it if it streams in full duplex */
				dev_data->fd_configured = dev_data->fd_active;
			}
		} else if (other->state == I2S_STATE_READY) {
			/* The idle other direction takes the new parameters when configured */
			if (!dev_data->fd_configured) {
				LOG_WRN("rate, format or role differ from the other direction, "
					"no full duplex");
			}
			dev_data->fd_configured = false;
		} else if (!dev_data->fd_active) {
			LOG_WRN("rate, format or role differ from the running direction, "
				"the shared clock is reprogrammed");
			dev_data->fd_configured = false;
		} else {
			LOG_ERR("rate, format and role must match the running direction");
			return -EINVAL;
		}
	} else {
		/* The other direction is not configured, nothing runs */
		dev_data->fd_configured = false;
	}

	memcpy(&stream->cfg, i2s_cfg, sizeof(struct i2s_config));

	stream->dma_cfg.source_data_size = word_size_bytes;
	stream->dma_cfg.dest_data_size = word_size_bytes;
	stream->dma_cfg.source_burst_length = word_size_bytes;
	stream->dma_cfg.dest_burst_length = word_size_bytes;

	if (!keep_shared_regs) {
		if (cfg->full_duplex && !dev_data->rx.fd_in_use && !dev_data->tx.fd_in_use &&
		    (other->state == I2S_STATE_NOT_READY || other->state == I2S_STATE_READY) &&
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

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
static uint32_t i2s_stm32_fd_users(const struct i2s_stm32_data *dev_data);
static int i2s_stm32_fd_start_both(const struct device *dev);
static bool i2s_stm32_fd_drop_in_flight(struct i2s_stm32_stream *stream, const struct device *dev);
static bool i2s_stm32_fd_data_xfer_done(struct i2s_stm32_stream *stream, const struct device *dev,
				   bool is_tx);
#endif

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
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
		if (i2s_stm32_fd_drop_in_flight(stream, dev)) {
			stream_queue_drop(stream);
			stream->state = I2S_STATE_READY;
			break;
		}
#endif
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
		unsigned int key;
		bool stop_rx;

		/*
		 * The receiver keeps running until the transmitter has sent its queue. Request
		 * it before the drain, as the TX DMA callback can run as soon as the drain starts.
		 */
		dev_data->rx_stop_after_tx_drain = true;
		ret = i2s_stm32_trigger_one(dev, I2S_DIR_TX, cmd);

		key = irq_lock();
		/* Nothing was left to send: the TX callback will not stop the receiver */
		stop_rx = dev_data->rx_stop_after_tx_drain &&
			  (dev_data->tx.state != I2S_STATE_STOPPING) &&
			  (dev_data->rx.state == I2S_STATE_RUNNING);
		if ((ret != 0) || stop_rx) {
			dev_data->rx_stop_after_tx_drain = false;
		}
		irq_unlock(key);

		if ((ret == 0) && stop_rx) {
			ret = i2s_stm32_trigger_one(dev, I2S_DIR_RX, I2S_TRIGGER_STOP);
		}

		return ret;
	}

	if (cmd == I2S_TRIGGER_START) {
		dev_data->rx_stop_after_tx_drain = false;
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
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

	dev_data->fd_drop_both = (cmd == I2S_TRIGGER_DROP);
	ret = i2s_stm32_trigger_one(dev, I2S_DIR_TX, cmd);
	ret_rx = i2s_stm32_trigger_one(dev, I2S_DIR_RX, cmd);
	dev_data->fd_drop_both = false;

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

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
	if (i2s_stm32_fd_data_xfer_done(stream, dev, false)) {
		return;
	}
#endif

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

	stream->fd_xfer_bytes = stream->cfg.block_size;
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

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
	if (i2s_stm32_fd_data_xfer_done(stream, dev, true)) {
		return;
	}
#endif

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

	stream->fd_xfer_bytes = mem_block_size;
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

	if (dev_data->rx_stop_after_tx_drain) {
		dev_data->rx_stop_after_tx_drain = false;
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

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
static bool i2s_stm32_use_fd(const struct device *dev);
static int i2s_stm32_fd_stream_start(struct i2s_stm32_stream *stream, const struct device *dev);
static void i2s_stm32_fd_stream_disable(struct i2s_stm32_stream *stream, const struct device *dev);
#endif

static int rx_stream_start(struct i2s_stm32_stream *stream, const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	int ret;

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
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

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)

/* Number of directions that use the shared peripheral */
static uint32_t i2s_stm32_fd_users(const struct i2s_stm32_data *dev_data)
{
	return (dev_data->rx.fd_in_use ? 1U : 0U) + (dev_data->tx.fd_in_use ? 1U : 0U);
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

static void i2s_stm32_fd_idle_rx_callback(const struct device *dma_dev, void *arg,
					  uint32_t channel, int status);
static void i2s_stm32_fd_idle_tx_callback(const struct device *dma_dev, void *arg,
					  uint32_t channel, int status);

/*
 * The H7 I2S has no flag that tells which channel a word belongs to, and its
 * DMA requests cannot be disabled while it runs. A direction that is idle
 * while the other one streams keeps moving words through its DMA: TX sends a
 * zero word, RX reads into a discard word. Nothing is lost to an RX overrun,
 * and TX never underruns, which would shift the following words by a slot.
 * Each idle transfer ends on a frame boundary, and a direction only switches
 * between idle and data transfers when a transfer completes: the words are
 * then counted exactly, and every switch keeps the frame alignment.
 */
static int i2s_stm32_fd_idle_dma_start(const struct device *dev,
				       struct i2s_stm32_stream *stream, bool is_tx)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	struct dma_config idle_cfg = stream->dma_cfg;
	/* Ends on a frame boundary, the phase is less than one frame */
	const uint32_t len = dev_data->fd_idle_bytes - stream->fd_frame_offset;
	struct dma_block_config idle_blk = {
		.block_size = len,
		.source_address = is_tx ? (uint32_t)&dev_data->tx_idle_word :
					  (uint32_t)LL_SPI_DMA_GetRxRegAddr(cfg->i2s),
		.dest_address = is_tx ? (uint32_t)LL_SPI_DMA_GetTxRegAddr(cfg->i2s) :
					(uint32_t)&dev_data->rx_idle_word,
		.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
		.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
		.fifo_mode_control = stream->fifo_threshold,
	};
	int ret;

	idle_cfg.head_block = &idle_blk;
	idle_cfg.dma_callback = is_tx ? i2s_stm32_fd_idle_tx_callback :
					i2s_stm32_fd_idle_rx_callback;
	stream->fd_xfer_bytes = len;

	ret = dma_config(stream->dev_dma, stream->dma_channel, &idle_cfg);
	if (ret == 0) {
		ret = dma_start(stream->dev_dma, stream->dma_channel);
	}
	if (ret < 0) {
		LOG_ERR("Failed to start the %s idle DMA: %d", is_tx ? "TX" : "RX", ret);
		return ret;
	}

	if (is_tx) {
		LL_I2S_EnableDMAReq_TX(cfg->i2s);
	} else {
		LL_I2S_EnableDMAReq_RX(cfg->i2s);
	}

	return 0;
}

/*
 * An idle transfer failed or could not be started: its words are no longer
 * counted, so the frame alignment is lost. Each direction that streams stops
 * with an error at the end of its current transfer.
 */
static void i2s_stm32_fd_alignment_lost(struct i2s_stm32_data *dev_data)
{
	if (dev_data->rx.fd_in_use) {
		dev_data->rx.state = I2S_STATE_ERROR;
	}
	if (dev_data->tx.fd_in_use) {
		dev_data->tx.state = I2S_STATE_ERROR;
	}
}

/*
 * Send zero words without the DMA. A master that runs out of transmit data
 * repeats the last word, so zeros make a stopped transmitter silent.
 */
static void i2s_stm32_fd_send_zeros(const struct i2s_stm32_cfg *cfg,
				    const struct i2s_stm32_stream *stream, uint32_t words)
{
	const bool is_32bit = (stream->cfg.word_size > 16U);
	uint32_t count = 0U;
	uint32_t wait_us = 0U;

	while ((count < words) && (wait_us < 1000U)) {
		if (LL_SPI_IsActiveFlag_TXP(cfg->i2s) == 0U) {
			k_busy_wait(1);
			wait_us++;
			continue;
		}

		if (is_32bit) {
			LL_SPI_TransmitData32(cfg->i2s, 0U);
		} else {
			LL_SPI_TransmitData16(cfg->i2s, 0U);
		}
		count++;
	}
}

/* Start the data transfer of a direction on a frame boundary: its channel is free */
static int i2s_stm32_fd_data_dma_start(struct i2s_stm32_stream *stream, const struct device *dev,
				       bool is_tx)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	size_t len = stream->cfg.block_size;
	int ret;

	if (is_tx) {
		ret = queue_get(stream->msgq, &stream->mem_block, &len, 0);
		if (ret < 0) {
			LOG_ERR("queue_get() <FAILED>: ret=%d, used=%d/%d", ret,
				k_msgq_num_used_get(stream->msgq), CONFIG_I2S_STM32_TX_BLOCK_COUNT);
			return ret;
		}

		/* Assure cache coherency before DMA read operation */
		sys_cache_data_flush_range(stream->mem_block, len);

		stream->fd_xfer_bytes = len;
		ret = start_dma(stream->dev_dma, stream->dma_channel, &stream->dma_cfg,
				stream->mem_block, stream->src_addr_increment,
				(void *)LL_SPI_DMA_GetTxRegAddr(cfg->i2s),
				stream->dst_addr_increment, stream->fifo_threshold, len);
	} else {
		ret = k_mem_slab_alloc(stream->cfg.mem_slab, &stream->mem_block, K_NO_WAIT);
		if (ret < 0) {
			return ret;
		}

		stream->fd_xfer_bytes = len;
		ret = start_dma(stream->dev_dma, stream->dma_channel, &stream->dma_cfg,
				(void *)LL_SPI_DMA_GetRxRegAddr(cfg->i2s),
				stream->src_addr_increment, stream->mem_block,
				stream->dst_addr_increment, stream->fifo_threshold, len);
	}
	if (ret < 0) {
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

	return 0;
}

/* The last direction stops: stop the idle transfer of the other one, and the peripheral */
static void i2s_stm32_fd_stop_all(struct i2s_stm32_stream *stream, const struct device *dev,
				   bool is_tx)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;

	LL_I2S_DisableDMAReq_TX(cfg->i2s);
	LL_I2S_DisableDMAReq_RX(cfg->i2s);
	dma_stop(dev_data->rx.dev_dma, dev_data->rx.dma_channel);
	dma_stop(dev_data->tx.dev_dma, dev_data->tx.dma_channel);
	LL_I2S_DisableIT_FRE(cfg->i2s);

	if ((stream->cfg.options & I2S_OPT_BIT_CLK_GATED) != 0) {
		if (is_tx) {
			i2s_tx_wait_idle(dev);
		}
		LL_I2S_Disable(cfg->i2s);
	}

	if (is_tx && (ll_i2s_is_enabled(cfg->i2s) != 0U)) {
		i2s_stm32_fd_send_zeros(cfg, stream, 2U);
	}

	dev_data->fd_active = false;
}

/*
 * The transfer on the channel of a direction has completed, and the direction
 * has no data transfer to continue with. Start its data if a start waits,
 * else keep it idle while the other direction runs.
 */
static void i2s_stm32_fd_next_xfer(struct i2s_stm32_stream *stream, const struct device *dev,
				      bool is_tx)
{
	struct i2s_stm32_data *const dev_data = dev->data;
	struct i2s_stm32_stream *other = is_tx ? &dev_data->rx : &dev_data->tx;

	if (stream->fd_start_pending) {
		stream->fd_start_pending = false;
		if (i2s_stm32_fd_data_dma_start(stream, dev, is_tx) == 0) {
			return;
		}
		stream->state = I2S_STATE_ERROR;
	}

	stream->fd_in_use = false;
	if (other->fd_in_use) {
		if (i2s_stm32_fd_idle_dma_start(dev, stream, is_tx) < 0) {
			i2s_stm32_fd_alignment_lost(dev_data);
		}
	} else {
		i2s_stm32_fd_stop_all(stream, dev, is_tx);
	}
}

/* An idle transfer has completed, on a frame boundary. Runs in the DMA interrupt */
static void i2s_stm32_fd_idle_xfer_done(const struct device *dev, bool is_tx, int status)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	struct i2s_stm32_stream *stream = is_tx ? &dev_data->tx : &dev_data->rx;
	struct i2s_stm32_stream *other = is_tx ? &dev_data->rx : &dev_data->tx;
	int ret;

	if (status < 0) {
		LOG_ERR("%s idle DMA error %d", is_tx ? "TX" : "RX", status);
		i2s_stm32_fd_alignment_lost(dev_data);
	}

	stream->fd_frame_offset = 0U;

	if (stream->fd_start_pending) {
		i2s_stm32_fd_next_xfer(stream, dev, is_tx);
	} else if (other->fd_in_use) {
		/* Keep idle, with the configuration of the transfer that completed */
		stream->fd_xfer_bytes = dev_data->fd_idle_bytes;
		ret = reload_dma(stream->dev_dma, stream->dma_channel, &stream->dma_cfg,
				 is_tx ? (void *)&dev_data->tx_idle_word :
					 (void *)LL_SPI_DMA_GetRxRegAddr(cfg->i2s),
				 is_tx ? (void *)LL_SPI_DMA_GetTxRegAddr(cfg->i2s) :
					 (void *)&dev_data->rx_idle_word,
				 dev_data->fd_idle_bytes);
		if (ret < 0) {
			LOG_ERR("Failed to restart the %s idle DMA: %d", is_tx ? "TX" : "RX", ret);
			i2s_stm32_fd_alignment_lost(dev_data);
		}
	} else {
		/* Nothing runs any more, the last stop has stopped the channels */
	}
}

static void i2s_stm32_fd_idle_rx_callback(const struct device *dma_dev, void *arg,
					  uint32_t channel, int status)
{
	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	i2s_stm32_fd_idle_xfer_done(arg, false, status);
}

static void i2s_stm32_fd_idle_tx_callback(const struct device *dma_dev, void *arg,
					  uint32_t channel, int status)
{
	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	i2s_stm32_fd_idle_xfer_done(arg, true, status);
}

/*
 * A data transfer has completed. Count its bytes, and finish a dropped block.
 * Returns true when the completion is handled. Runs in the DMA interrupt.
 */
static bool i2s_stm32_fd_data_xfer_done(struct i2s_stm32_stream *stream, const struct device *dev,
				   bool is_tx)
{
	struct i2s_stm32_data *const dev_data = dev->data;

	if (!dev_data->fd_active) {
		return false;
	}

	stream->fd_frame_offset = (stream->fd_frame_offset + stream->fd_xfer_bytes) %
				  dev_data->fd_frame_bytes;

	if (stream->fd_dropped_block == NULL) {
		return false;
	}

	k_mem_slab_free(stream->fd_dropped_slab, stream->fd_dropped_block);
	stream->fd_dropped_block = NULL;
	i2s_stm32_fd_next_xfer(stream, dev, is_tx);

	return true;
}

/*
 * Drop the block in flight of a direction while the other one keeps running.
 * Stopping its DMA in the middle of the transfer would lose the frame
 * alignment, so the transfer runs to its end: the rest of a TX block is
 * replaced by zeros, and the block is freed when the transfer completes.
 * Returns false when the direction can be stopped at once.
 */
static bool i2s_stm32_fd_drop_in_flight(struct i2s_stm32_stream *stream, const struct device *dev)
{
	struct i2s_stm32_data *const dev_data = dev->data;
	const bool is_tx = (stream == &dev_data->tx);
	struct i2s_stm32_stream *other = is_tx ? &dev_data->rx : &dev_data->tx;
	unsigned int key = irq_lock();
	const bool in_flight = dev_data->fd_active && !dev_data->fd_drop_both &&
			       stream->fd_in_use && (stream->mem_block != NULL) &&
			       other->fd_in_use;

	if (in_flight) {
		if (is_tx) {
			memset(stream->mem_block, 0, stream->fd_xfer_bytes);
			sys_cache_data_flush_range(stream->mem_block, stream->fd_xfer_bytes);
		}
		stream->fd_dropped_block = stream->mem_block;
		stream->fd_dropped_slab = stream->cfg.mem_slab;
		stream->mem_block = NULL;
	}

	irq_unlock(key);

	return in_flight;
}

/*
 * Start one direction of a full duplex instance. The first direction to start
 * sets the mode and enables the peripheral. A direction that starts while the
 * other one runs waits for its idle transfer to complete, see
 * i2s_stm32_fd_idle_xfer_done(). With defer_enable the first direction only arms
 * its DMA and leaves the peripheral disabled, so that the other direction can
 * be armed before the clock starts (see i2s_stm32_fd_start_both()).
 */
static int i2s_stm32_fd_stream_arm(struct i2s_stm32_stream *stream, const struct device *dev,
				   bool defer_enable)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	const bool joint_start = dev_data->fd_joint_start;
	const bool is_tx = (stream == &dev_data->tx);
	struct i2s_stm32_stream *other = is_tx ? &dev_data->rx : &dev_data->tx;
	unsigned int key;
	bool starts_peripheral;
	int ret;

	key = irq_lock();

	starts_peripheral = (i2s_stm32_fd_users(dev_data) == 0U);
	if (!starts_peripheral && !joint_start) {
		if (other->state == I2S_STATE_ERROR) {
			/* The frame alignment is lost, see i2s_stm32_fd_alignment_lost() */
			irq_unlock(key);
			LOG_ERR("START trigger: the other direction is in error");
			return -EIO;
		}

		/* Fail now on what the data transfer will need */
		if (is_tx ? queue_is_empty(stream->msgq) :
			    (k_mem_slab_num_free_get(stream->cfg.mem_slab) == 0U)) {
			irq_unlock(key);
			LOG_ERR("No %s block to start with", is_tx ? "TX" : "RX");
			return is_tx ? -ENOMSG : -ENOMEM;
		}

		stream->fd_start_pending = true;
		stream->fd_in_use = true;
		irq_unlock(key);
		return 0;
	}

	if (starts_peripheral) {
		/* The mode can only be changed while the peripheral is disabled */
		if (ll_i2s_is_enabled(cfg->i2s) != 0U) {
			LL_I2S_Disable(cfg->i2s);
		}

		LL_I2S_SetTransferMode(cfg->i2s, stream->master ?
				       LL_I2S_MODE_MASTER_FULL_DUPLEX :
				       LL_I2S_MODE_SLAVE_FULL_DUPLEX);
		LL_SPI_SetUDRConfiguration(cfg->i2s, STM32_SPI_UDR_REGISTER_PATTERN);
		LL_I2S_ClearFlag_OVR(cfg->i2s);
		LL_I2S_ClearFlag_UDR(cfg->i2s);

		/* Both directions share the format, and start on the first frame */
		dev_data->fd_frame_bytes = stream->dma_cfg.source_data_size *
					   i2s_stm32_words_per_frame(&stream->cfg);
		dev_data->fd_idle_bytes = dev_data->fd_frame_bytes *
					MAX(1U, stream->cfg.block_size / dev_data->fd_frame_bytes);
		dev_data->rx.fd_frame_offset = 0U;
		dev_data->tx.fd_frame_offset = 0U;
	}

	ret = i2s_stm32_fd_data_dma_start(stream, dev, is_tx);
	if (ret < 0) {
		irq_unlock(key);
		return ret;
	}

	stream->fd_in_use = true;
	dev_data->fd_active = true;

	if (starts_peripheral && defer_enable) {
		dev_data->fd_joint_start = true;
	} else if (starts_peripheral) {
		/* The TX idle DMA also gives a receiving master the data it needs to clock */
		ret = i2s_stm32_fd_idle_dma_start(dev, other, !is_tx);
		if (ret < 0) {
			/* The peripheral was never enabled, undo this direction */
			i2s_stm32_fd_stream_disable(stream, dev);
			irq_unlock(key);
			return ret;
		}

		LL_I2S_Enable(cfg->i2s);
		LL_SPI_StartMasterTransfer(cfg->i2s);
	} else {
		/* Second direction of a joint start: the peripheral is enabled next */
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
		}
	}

	key = irq_lock();
	dev_data->fd_joint_start = false;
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
 * Stop one direction of a full duplex instance. While the other direction
 * runs, this one continues with idle transfers: its data transfer has then
 * completed, or never started. A drop of a running transfer waits for its
 * end, see i2s_stm32_fd_drop_in_flight(). Only a drop of both directions, or
 * a DMA error, stops a transfer in its middle. The peripheral is disabled
 * only when the last direction stops, and only if the bit clock is gated.
 */
static void i2s_stm32_fd_stream_disable(struct i2s_stm32_stream *stream, const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	struct i2s_stm32_data *const dev_data = dev->data;
	const bool is_tx = (stream == &dev_data->tx);
	struct i2s_stm32_stream *other = is_tx ? &dev_data->rx : &dev_data->tx;
	/*
	 * The lock keeps a start from a thread, or the other direction's DMA callback, from
	 * reconfiguring the shared peripheral while this stop decides whether it is the last
	 * direction. It is held across the wait for the last TX frame of a gated clock.
	 */
	unsigned int key = irq_lock();

	if (stream->fd_in_use) {
		stream->fd_in_use = false;

		if (stream->fd_start_pending) {
			/* The data transfer never started, the idle transfer keeps running */
			stream->fd_start_pending = false;
		} else {
			if (is_tx) {
				LL_I2S_DisableIT_UDR(cfg->i2s);
			} else {
				LL_I2S_DisableIT_OVR(cfg->i2s);
			}

			dma_stop(stream->dev_dma, stream->dma_channel);

			if (other->fd_in_use) {
				if (i2s_stm32_fd_idle_dma_start(dev, stream, is_tx) < 0) {
					i2s_stm32_fd_alignment_lost(dev_data);
				}
			}
		}

		if (!other->fd_in_use) {
			i2s_stm32_fd_stop_all(stream, dev, is_tx);
		}
	}

	irq_unlock(key);

	if (stream->mem_block != NULL) {
		k_mem_slab_free(stream->cfg.mem_slab, stream->mem_block);
		stream->mem_block = NULL;
	}

	if (stream->fd_dropped_block != NULL) {
		k_mem_slab_free(stream->fd_dropped_slab, stream->fd_dropped_block);
		stream->fd_dropped_block = NULL;
	}
}

#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s) */

static int tx_stream_start(struct i2s_stm32_stream *stream, const struct device *dev)
{
	const struct i2s_stm32_cfg *cfg = dev->config;
	size_t mem_block_size = 0;
	int ret;

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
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
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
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
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_i2s)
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
		.src_addr_increment = STM32_DMA_ADDR_INC_##src_dev,		\
		.dst_addr_increment = STM32_DMA_ADDR_INC_##dest_dev,		\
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
		.full_duplex = DT_INST_NODE_HAS_COMPAT(index, st_stm32h7_i2s) &&	\
			       DT_INST_DMAS_HAS_NAME(index, rx) &&			\
			       DT_INST_DMAS_HAS_NAME(index, tx),			\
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
