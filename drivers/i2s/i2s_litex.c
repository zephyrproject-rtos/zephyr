/*
 * Copyright (c) 2020 Antmicro <www.antmicro.com>
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT litex_i2s

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/sys/ringq.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>

LOG_MODULE_REGISTER(i2s_litex, CONFIG_I2S_LOG_LEVEL);

/* i2s configuration register fields */
#define I2S_CONF_FORMAT       GENMASK(1, 0)
#define I2S_CONF_SAMPLE_WIDTH GENMASK(7, 2)
#define I2S_CONF_LRCK_FREQ    GENMASK(31, 8)

/* i2s control register options */
#define I2S_ENABLE     BIT(0)
#define I2S_FIFO_RESET BIT(1)

/* i2s event types */
#define I2S_EV_READY BIT(0)
#define I2S_EV_ERROR BIT(1)

/* i2s status register: channels concatenated flag */
#define I2S_RX_STAT_CHANNEL_CONCATENATED BIT(31)
#define I2S_TX_STAT_CHANNEL_CONCATENATED BIT(24)

enum litex_i2s_fmt {
	LITEX_I2S_STANDARD = 1,
	LITEX_I2S_LEFT_JUSTIFIED = 2,
};

struct queue_item {
	void *mem_block;
	size_t size;
};

struct stream {
	int32_t state;
	struct k_sem sem;
	struct i2s_config cfg;
	struct sys_ringq mem_block_queue;
};

/* Device run time data */
struct i2s_litex_data {
	struct stream rx;
	struct stream tx;
};

/* Device const configuration */
struct i2s_litex_cfg {
	mem_addr_t ev_pending;
	mem_addr_t ev_enable;
	mem_addr_t ctl;
	mem_addr_t stat;
	mem_addr_t conf;
	mem_addr_t fifo_base;
	uint16_t fifo_depth;
	void (*irq_config)(const struct device *dev);
};

/**
 * @brief Enable i2s device
 *
 * @param cfg device configuration
 */
static void i2s_enable(const struct i2s_litex_cfg *cfg)
{
	uint8_t reg_data = sys_read8(cfg->ctl);

	sys_write8(reg_data | I2S_ENABLE, cfg->ctl);
}

/**
 * @brief Disable i2s device
 *
 * @param cfg device configuration
 */
static void i2s_disable(const struct i2s_litex_cfg *cfg)
{
	uint8_t reg_data = sys_read8(cfg->ctl);

	sys_write8(reg_data & ~(I2S_ENABLE), cfg->ctl);
}

/**
 * @brief Reset i2s fifo
 *
 * @param cfg device configuration
 */
static void i2s_reset_fifo(const struct i2s_litex_cfg *cfg)
{
	uint8_t reg_data = sys_read8(cfg->ctl);

	sys_write8(reg_data | I2S_FIFO_RESET, cfg->ctl);
}

/**
 * @brief Get i2s format handled by device
 *
 * @param cfg device configuration
 *
 * @return currently supported format or error
 *			when format can't be handled
 */
static i2s_fmt_t i2s_get_format(const struct i2s_litex_cfg *cfg)
{
	uint8_t reg_data = FIELD_GET(I2S_CONF_FORMAT, sys_read32(cfg->conf));

	if (reg_data == LITEX_I2S_STANDARD) {
		return I2S_FMT_DATA_FORMAT_I2S;
	} else if (reg_data == LITEX_I2S_LEFT_JUSTIFIED) {
		return I2S_FMT_DATA_FORMAT_LEFT_JUSTIFIED;
	}
	return -EINVAL;
}

/**
 * @brief Get i2s sample width handled by device
 *
 * @param cfg device configuration
 *
 * @return i2s sample width in bits
 */
static uint32_t i2s_get_sample_width(const struct i2s_litex_cfg *cfg)
{
	return FIELD_GET(I2S_CONF_SAMPLE_WIDTH, sys_read32(cfg->conf));
}

/**
 * @brief Get i2s audio sampling rate handled by device
 *
 * @param cfg device configuration
 *
 * @return audio sampling rate in Hz
 */
static uint32_t i2s_get_audio_freq(const struct i2s_litex_cfg *cfg)
{
	return FIELD_GET(I2S_CONF_LRCK_FREQ, sys_read32(cfg->conf));
}

/**
 * @brief Enable i2s interrupt in event register
 *
 * @param cfg device configuration
 * @param irq_type irq type to be enabled one of I2S_EV_READY or I2S_EV_ERROR
 */
static void i2s_irq_enable(const struct i2s_litex_cfg *cfg, int irq_type)
{
	__ASSERT_NO_MSG(irq_type == I2S_EV_READY || irq_type == I2S_EV_ERROR);

	uint8_t reg_data = sys_read8(cfg->ev_enable);

	sys_write8(reg_data | irq_type, cfg->ev_enable);
}

/**
 * @brief Disable i2s interrupt in event register
 *
 * @param cfg device configuration
 * @param irq_type irq type to be disabled one of I2S_EV_READY or I2S_EV_ERROR
 */
static void i2s_irq_disable(const struct i2s_litex_cfg *cfg, int irq_type)
{
	__ASSERT_NO_MSG(irq_type == I2S_EV_READY || irq_type == I2S_EV_ERROR);

	uint8_t reg_data = sys_read8(cfg->ev_enable);

	sys_write8(reg_data & ~(irq_type), cfg->ev_enable);
}

/**
 * @brief Clear all pending irqs
 *
 * @param cfg device configuration
 */
static void i2s_clear_pending_irq(const struct i2s_litex_cfg *cfg)
{
	uint8_t reg_data = sys_read8(cfg->ev_pending);

	sys_write8(reg_data, cfg->ev_pending);
}

/**
 * @brief Fast data copy function
 *
 * Each operation copies 32 bit data chunks
 * This function copies data from fifo into user buffer
 *
 * @param fifo address of the RX fifo
 * @param dst memory destination where fifo data will be copied to
 * @param size amount of data to be copied
 * @param sample_width width of single sample in bits
 * @param channels number of received channels
 */
static void i2s_copy_from_fifo(mem_addr_t fifo, uint8_t *dst, size_t size, int sample_width,
			       int channels)
{
	uint32_t data;
	int chan_size = sample_width / 8;
#if CONFIG_I2S_LITEX_CHANNELS_CONCATENATED
	if (channels == 2) {
		for (size_t i = 0; i < size / chan_size; i += 4) {
			/* using sys_read function, as fifo is not a csr,
			 * but a contiguous memory space
			 */
			*(dst + i) = sys_read32(fifo);
		}
	} else {
		for (size_t i = 0; i < size / chan_size; i += 2) {
			data = sys_read32(fifo);
			*((uint16_t *)(dst + i)) = data & 0xffff;
		}
	}
#else
	int max_off = chan_size - 1;

	for (size_t i = 0; i < size / chan_size; ++i) {
		data = sys_read32(fifo);
		for (int off = max_off; off >= 0; off--) {
#if CONFIG_I2S_LITEX_DATA_BIG_ENDIAN
			*(dst + i * chan_size + (max_off - off)) =
				data >> 8 * off;
#else
			*(dst + i * chan_size + off) = data >> 8 * off;
#endif
		}
		/* if mono, copy every left channel
		 * right channel is discarded
		 */
		if (channels == 1) {
			sys_read32(fifo);
		}
	}
#endif
}

/**
 * @brief Fast data copy function
 *
 * Each operation copies 32 bit data chunks
 * This function copies data from user buffer into fifo
 *
 * @param fifo address of the TX fifo
 * @param src memory from which data will be copied to fifo
 * @param size amount of data to be copied in bytes
 * @param sample_width width of single sample in bits
 * @param channels number of received channels
 */
static void i2s_copy_to_fifo(mem_addr_t fifo, uint8_t *src, size_t size, int sample_width,
			     int channels)
{
	int chan_size = sample_width / 8;
#if CONFIG_I2S_LITEX_CHANNELS_CONCATENATED
	if (channels == 2) {
		for (size_t i = 0; i < size / chan_size; i += 4) {
			/* using sys_write function, as fifo is not a csr,
			 * but a contignous memory space
			 */
			sys_write32(*(src + i), fifo);
		}
	} else {
		for (size_t i = 0; i < size / chan_size; i += 2) {
			sys_write32(*((uint16_t *)(src + i)), fifo);
		}
	}
#else
	int max_off = chan_size - 1;
	uint32_t data;
	uint8_t *d_ptr = (uint8_t *)&data;

	for (size_t i = 0; i < size / chan_size; ++i) {
		for (int off = max_off; off >= 0; off--) {
#if CONFIG_I2S_LITEX_DATA_BIG_ENDIAN
			*(d_ptr + off) =
				*(src + i * chan_size + (max_off - off));
#else
			*(d_ptr + off) = *(src + i * chan_size + off);
#endif
		}
		sys_write32(data, fifo);
		/* if mono send every left channel
		 * right channel will be same as left
		 */
		if (channels == 1) {
			sys_write32(data, fifo);
		}
	}
#endif
}

/*
 * Get data from the queue
 */
static int queue_get(struct sys_ringq *f, void **mem_block, size_t *size)
{
	int rc;
	unsigned int key;
	struct queue_item item;

	key = irq_lock();
	rc = sys_ringq_get(f, &item);

	*mem_block = item.mem_block;
	*size = item.size;
	irq_unlock(key);
	return rc;
}

/*
 * Put data in the queue
 */
static int queue_put(struct sys_ringq *f, void *mem_block, size_t size)
{
	int rc;
	unsigned int key;
	struct queue_item item = {
		.mem_block = mem_block,
		.size = size,
	};

	key = irq_lock();
	rc = sys_ringq_put(f, &item);

	irq_unlock(key);
	return rc;
}

static int i2s_litex_initialize(const struct device *dev)
{
	const struct i2s_litex_cfg *cfg = dev->config;
	struct i2s_litex_data *const dev_data = dev->data;

	k_sem_init(&dev_data->rx.sem, 0, CONFIG_I2S_LITEX_RX_BLOCK_COUNT);
	k_sem_init(&dev_data->tx.sem, CONFIG_I2S_LITEX_TX_BLOCK_COUNT - 1,
		   CONFIG_I2S_LITEX_TX_BLOCK_COUNT);

	cfg->irq_config(dev);
	return 0;
}

static int i2s_litex_configure(const struct device *dev, enum i2s_dir dir,
			       const struct i2s_config *i2s_cfg)
{
	struct i2s_litex_data *const dev_data = dev->data;
	const struct i2s_litex_cfg *const cfg = dev->config;
	struct stream *stream;
	uint32_t channels_concatenated = sys_read32(cfg->stat);
	uint32_t dev_audio_freq = i2s_get_audio_freq(cfg);
	int channel_div;

	if (dir == I2S_DIR_RX) {
		stream = &dev_data->rx;
		channels_concatenated &= I2S_RX_STAT_CHANNEL_CONCATENATED;
	} else if (dir == I2S_DIR_TX) {
		stream = &dev_data->tx;
		channels_concatenated &= I2S_TX_STAT_CHANNEL_CONCATENATED;
	} else if (dir == I2S_DIR_BOTH) {
		return -ENOSYS;
	} else {
		LOG_ERR("either RX or TX direction must be selected");
		return -EINVAL;
	}

	if (stream->state != I2S_STATE_NOT_READY &&
	    stream->state != I2S_STATE_READY) {
		LOG_ERR("invalid state");
		return -EINVAL;
	}

	if (i2s_cfg->options & I2S_OPT_BIT_CLK_GATED) {
		LOG_ERR("invalid operating mode");
		return -EINVAL;
	}

	if (i2s_cfg->frame_clk_freq != dev_audio_freq) {
		LOG_WRN("invalid audio frequency sampling rate");
	}

	if (i2s_cfg->channels == 1) {
		channel_div = 2;
	} else if (i2s_cfg->channels == 2) {
		channel_div = 1;
	} else {
		LOG_ERR("invalid channels number");
		return -EINVAL;
	}

	if (i2s_cfg->tdm.channel_disable_mask != 0U) {
		LOG_ERR("TDM channel masking is not supported");
		return -EINVAL;
	}

	int req_buf_s =
		(cfg->fifo_depth * (i2s_cfg->word_size / 8)) / channel_div;

	if (i2s_cfg->block_size < req_buf_s) {
		LOG_ERR("not enough space to allocate single buffer");
		LOG_ERR("fifo requires at least %i bytes", req_buf_s);
		return -EINVAL;
	} else if (i2s_cfg->block_size != req_buf_s) {
		LOG_WRN("the buffer is greater than required,"
			"only %"
			"i bytes of data are valid ",
			req_buf_s);
		/* The block_size field will be corrected to req_buf_s in the
		 * structure copied as stream configuration (see below).
		 */
	}

	uint32_t dev_sample_width = i2s_get_sample_width(cfg);

	if (i2s_cfg->word_size != 8U && i2s_cfg->word_size != 16U &&
	    i2s_cfg->word_size != 24U && i2s_cfg->word_size != 32U &&
	    i2s_cfg->word_size != dev_sample_width) {
		LOG_ERR("invalid word size");
		return -EINVAL;
	}

	i2s_fmt_t dev_format = i2s_get_format(cfg);

	if (dev_format != i2s_cfg->format) {
		LOG_ERR("unsupported I2S data format");
		return -EINVAL;
	}

#if CONFIG_I2S_LITEX_CHANNELS_CONCATENATED
#if CONFIG_I2S_LITEX_DATA_BIG_ENDIAN
	LOG_ERR("Big endian is not supported "
			"when channels are concatenated");
	return -EINVAL;
#endif
	if (channels_concatenated == 0) {
		LOG_ERR("invalid state. "
				"Your device is configured to send "
				"channels with padding. "
				"Please reconfigure driver");
		return -EINVAL;
	}

	if (i2s_cfg->word_size != 16) {
		LOG_ERR("invalid word size");
		return -EINVAL;
	}

#endif

	memcpy(&stream->cfg, i2s_cfg, sizeof(struct i2s_config));
	stream->cfg.block_size = req_buf_s;

	stream->state = I2S_STATE_READY;
	return 0;
}

static int i2s_litex_read(const struct device *dev, void **mem_block,
			  size_t *size)
{
	struct i2s_litex_data *const dev_data = dev->data;
	int ret;

	if (dev_data->rx.state == I2S_STATE_NOT_READY) {
		LOG_DBG("invalid state");
		return -ENOMEM;
	}
	/* just to implement timeout*/
	ret = k_sem_take(&dev_data->rx.sem,
			 SYS_TIMEOUT_MS(dev_data->rx.cfg.timeout));
	if (ret < 0) {
		return ret;
	}
	/* Get data from the beginning of RX queue */
	return queue_get(&dev_data->rx.mem_block_queue, mem_block, size);
}

static int i2s_litex_write(const struct device *dev, void *mem_block,
			   size_t size)
{
	struct i2s_litex_data *const dev_data = dev->data;
	const struct i2s_litex_cfg *cfg = dev->config;
	int ret;

	if (dev_data->tx.state != I2S_STATE_RUNNING &&
	    dev_data->tx.state != I2S_STATE_READY) {
		LOG_DBG("invalid state");
		return -EIO;
	}
	/* just to implement timeout */
	ret = k_sem_take(&dev_data->tx.sem,
			 SYS_TIMEOUT_MS(dev_data->tx.cfg.timeout));
	if (ret < 0) {
		return ret;
	}
	/* Add data to the end of the TX queue */
	ret = queue_put(&dev_data->tx.mem_block_queue, mem_block, size);
	if (ret < 0) {
		return ret;
	}

	if (dev_data->tx.state == I2S_STATE_READY) {
		i2s_irq_enable(cfg, I2S_EV_READY);
		dev_data->tx.state = I2S_STATE_RUNNING;
	}
	return ret;
}

static int i2s_litex_trigger(const struct device *dev, enum i2s_dir dir,
			     enum i2s_trigger_cmd cmd)
{
	struct i2s_litex_data *const dev_data = dev->data;
	const struct i2s_litex_cfg *const cfg = dev->config;
	struct stream *stream;

	if (dir == I2S_DIR_RX) {
		stream = &dev_data->rx;
	} else if (dir == I2S_DIR_TX) {
		stream = &dev_data->tx;
	} else if (dir == I2S_DIR_BOTH) {
		return -ENOSYS;
	} else {
		LOG_ERR("either RX or TX direction must be selected");
		return -EINVAL;
	}

	switch (cmd) {
	case I2S_TRIGGER_START:
		if (stream->state != I2S_STATE_READY) {
			LOG_ERR("START trigger: invalid state %d",
				stream->state);
			return -EIO;
		}
		i2s_reset_fifo(cfg);
		i2s_enable(cfg);
		i2s_irq_enable(cfg, I2S_EV_READY);
		stream->state = I2S_STATE_RUNNING;
		break;

	case I2S_TRIGGER_STOP:
		if (stream->state != I2S_STATE_RUNNING &&
		    stream->state != I2S_STATE_READY) {
			LOG_ERR("STOP trigger: invalid state");
			return -EIO;
		}
		i2s_disable(cfg);
		i2s_irq_disable(cfg, I2S_EV_READY);
		stream->state = I2S_STATE_READY;
		break;

	default:
		LOG_ERR("unsupported trigger command");
		return -EINVAL;
	}
	return 0;
}

static inline void clear_rx_fifo(const struct i2s_litex_cfg *cfg)
{
	for (int i = 0; i < cfg->fifo_depth; i++) {
		sys_read32(cfg->fifo_base);
	}
	i2s_clear_pending_irq(cfg);
}

static void i2s_litex_isr_rx(void *arg)
{
	const struct device *dev = (const struct device *)arg;
	const struct i2s_litex_cfg *cfg = dev->config;
	struct i2s_litex_data *data = dev->data;
	struct stream *stream = &data->rx;
	void *mem_block;
	int ret;

	/* Prepare to receive the next data block */
	ret = k_mem_slab_alloc(stream->cfg.mem_slab, &mem_block, K_NO_WAIT);
	if (ret < 0) {
		clear_rx_fifo(cfg);
		return;
	}
	i2s_copy_from_fifo(cfg->fifo_base, (uint8_t *)mem_block, stream->cfg.block_size,
			   stream->cfg.word_size, stream->cfg.channels);
	i2s_clear_pending_irq(cfg);

	ret = queue_put(&stream->mem_block_queue, mem_block, stream->cfg.block_size);
	if (ret < 0) {
		LOG_WRN("Couldn't copy data "
				"from RX fifo to the ring "
				"buffer (no space left) - "
				"dropping a frame");
		return;
	}

	k_sem_give(&stream->sem);
}

static void i2s_litex_isr_tx(void *arg)
{
	const struct device *dev = (const struct device *)arg;
	const struct i2s_litex_cfg *cfg = dev->config;
	struct i2s_litex_data *data = dev->data;
	size_t mem_block_size;
	struct stream *stream = &data->tx;
	void *mem_block;
	int ret;

	ret = queue_get(&stream->mem_block_queue, &mem_block, &mem_block_size);
	if (ret < 0) {
		i2s_irq_disable(cfg, I2S_EV_READY);
		stream->state = I2S_STATE_READY;
		return;
	}
	k_sem_give(&stream->sem);
	i2s_copy_to_fifo(cfg->fifo_base, (uint8_t *)mem_block, mem_block_size,
			 stream->cfg.word_size, stream->cfg.channels);
	i2s_clear_pending_irq(cfg);

	k_mem_slab_free(stream->cfg.mem_slab, mem_block);
}

static const struct i2s_config *i2s_litex_config_get(const struct device *dev,
						    enum i2s_dir dir)
{
	struct i2s_litex_data *const dev_data = dev->data;
	struct stream *stream_data;

	if (dir == I2S_DIR_RX) {
		stream_data = &dev_data->rx;
	} else if (dir == I2S_DIR_TX) {
		stream_data = &dev_data->tx;
	} else {
		LOG_ERR("either RX or TX direction must be selected");
		return NULL;
	}

	if (stream_data->state == I2S_STATE_NOT_READY) {
		return NULL;
	}

	return &stream_data->cfg;
}

static DEVICE_API(i2s, i2s_litex_driver_api) = {
	.configure = i2s_litex_configure,
	.config_get = i2s_litex_config_get,
	.read = i2s_litex_read,
	.write = i2s_litex_write,
	.trigger = i2s_litex_trigger,
};

/* An instance is RX when it has the rx_* registers, TX otherwise */
#define I2S_LITEX_IS_RX(n) DT_INST_REG_HAS_NAME(n, rx_ctl)
#define I2S_LITEX_DIR(n)   COND_CODE_1(I2S_LITEX_IS_RX(n), (rx), (tx))
#define I2S_LITEX_ISR(n)   COND_CODE_1(I2S_LITEX_IS_RX(n), (i2s_litex_isr_rx), (i2s_litex_isr_tx))
/* rx_ctl, tx_ctl, ... depending on the direction of the instance */
#define I2S_LITEX_REG(n, name)                                                                     \
	DT_INST_REG_ADDR_BY_NAME(n, COND_CODE_1(I2S_LITEX_IS_RX(n), (rx_##name), (tx_##name)))
#define I2S_LITEX_ITEMS(n)                                                                         \
	COND_CODE_1(I2S_LITEX_IS_RX(n), (CONFIG_I2S_LITEX_RX_BLOCK_COUNT),                         \
		    (CONFIG_I2S_LITEX_TX_BLOCK_COUNT))

#define I2S_INIT(n)                                                                                \
	static uint8_t i2s_litex_buffer_##n[I2S_LITEX_ITEMS(n) * sizeof(struct queue_item)];       \
	static struct i2s_litex_data i2s_litex_data_##n = {                                        \
		.I2S_LITEX_DIR(n).mem_block_queue = SYS_RINGQ_INIT(                                \
			i2s_litex_buffer_##n, sizeof(struct queue_item), I2S_LITEX_ITEMS(n)),      \
	};                                                                                         \
                                                                                                   \
	static void i2s_litex_irq_config_func_##n(const struct device *dev);                       \
                                                                                                   \
	static struct i2s_litex_cfg i2s_litex_cfg_##n = {                                          \
		.ev_pending = DT_INST_REG_ADDR_BY_NAME(n, ev_pending),                             \
		.ev_enable = DT_INST_REG_ADDR_BY_NAME(n, ev_enable),                               \
		.ctl = I2S_LITEX_REG(n, ctl),                                                      \
		.stat = I2S_LITEX_REG(n, stat),                                                    \
		.conf = I2S_LITEX_REG(n, conf),                                                    \
		.fifo_base = DT_INST_REG_ADDR_BY_NAME(n, fifo),                                    \
		.fifo_depth = DT_INST_PROP(n, fifo_depth),                                         \
		.irq_config = i2s_litex_irq_config_func_##n,                                       \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, i2s_litex_initialize, NULL, &i2s_litex_data_##n,                  \
			      &i2s_litex_cfg_##n, POST_KERNEL, CONFIG_I2S_INIT_PRIORITY,           \
			      &i2s_litex_driver_api);                                              \
                                                                                                   \
	static void i2s_litex_irq_config_func_##n(const struct device *dev)                        \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), I2S_LITEX_ISR(n),           \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}

DT_INST_FOREACH_STATUS_OKAY(I2S_INIT)
