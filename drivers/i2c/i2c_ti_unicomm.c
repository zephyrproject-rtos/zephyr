/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_unicomm_i2c

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(i2c_ti_unicomm, CONFIG_I2C_LOG_LEVEL);

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>

#include "i2c_ti_unicomm.h"

#define I2CC_CLKDIV CLKDIV_DIVIDE_BY_1

/* Timer period applied at init, overwritten by i2c_ti_unicomm_configure() */
#define I2CC_DEFAULT_TPR 99U

/* FSM stays busy after TX/RXDONE until the STOP condition has been generated */
#define I2CC_BUSY_TIMEOUT_US 10000U

#if defined(CONFIG_I2C_TARGET)
#define I2CT_TXCLR_TIMEOUT_US 100U
#endif

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
/* Events that end a controller frame, a DMA driven frame needs both */
#define I2CC_FRAME_I2C_DONE BIT(0)
#define I2CC_FRAME_DMA_DONE BIT(1)
#define I2CC_FRAME_ALL      (I2CC_FRAME_I2C_DONE | I2CC_FRAME_DMA_DONE)
#endif

#define UPDATE_REG(reg_offset, value, mask)                                                        \
	{                                                                                          \
		uint32_t tmp = sys_read32(reg_offset);                                             \
		tmp = tmp & ~(mask);                                                               \
		sys_write32(tmp | ((value) & (mask)), reg_offset);                                 \
	}

/*
 * Config and Data structs
 */
#if defined(CONFIG_I2C_TARGET)
enum i2c_ti_unicomm_state {
	I2C_IDLE,
	I2C_TARGET_STARTED,
	I2C_TARGET_ACTIVE,
	I2C_ERROR,
};
#endif

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
struct i2c_ti_unicomm_dma {
	const struct device *dev;
	uint32_t channel;
	uint32_t slot;
};
#endif

struct i2c_ti_unicomm_config {
	const struct pinctrl_dev_config *pcfg;

	uint32_t unicomm_base;
	uint32_t unicomm_i2cc_base;
	uint32_t unicomm_i2ct_base;

	bool unicomm_is_advanced;

	const struct mspm0_sys_clock *clock_subsys;

	uint32_t fifo_depth;

	uint32_t bitrate; /* Clock frequency from DT (Hz) */

	void (*irq_config_func)(const struct device *dev);

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
	struct i2c_ti_unicomm_dma dma_tx;
	struct i2c_ti_unicomm_dma dma_rx;
#endif
};

struct i2c_ti_unicomm_data {
	struct k_sem lock;

	/* Controller transfer in flight, msgs is NULL when idle */
	struct i2c_msg *msgs;
	uint8_t num_msgs;
	uint8_t idx;
	uint16_t addr;
	uint32_t pos; /* Bytes of msgs[idx] queued (TX) or received (RX) */
	i2c_callback_t cb;
	void *userdata;

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
	/* outstanding events */
	atomic_t frame_evt;
	/* active DMA channel (pointer to rx or tx) */
	const struct i2c_ti_unicomm_dma *dma_active;
#endif

	/* Signalled when the blocking transfer in flight completes */
	struct k_sem sync_done;
	int sync_result;

#if defined(CONFIG_I2C_TARGET)
	volatile enum i2c_ti_unicomm_state state;
	/* Non-NULL while a target is registered */
	struct i2c_target_config *target_cfg;
	uint32_t dev_config;
#endif
};

static inline bool i2cc_is_busy(uint32_t base)
{
	return (sys_read32(base + UNICOMM_I2CC_STATUS) & I2CC_STATUS_BUSY_BIT);
}

static inline bool i2cc_is_tx_fifo_full(uint32_t base)
{
	return (sys_read32(base + UNICOMM_I2CC_STATUS) & I2CC_STATUS_TXFIFOFULL_BIT) != 0U;
}

static inline bool i2cc_is_rx_fifo_empty(uint32_t base)
{
	return (sys_read32(base + UNICOMM_I2CC_STATUS) & I2CC_STATUS_RXFIFOEMPTY_BIT) != 0U;
}

static uint32_t i2cc_fill_tx_fifo(uint32_t base, const uint8_t *buf, uint32_t len)
{
	uint32_t n = 0;

	while (n < len && !i2cc_is_tx_fifo_full(base)) {
		sys_write32(buf[n++], base + UNICOMM_I2CC_TXDATA);
	}

	return n;
}

static void i2cc_set_flags(const struct device *dev, uint32_t flags)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;

	UPDATE_REG(cfg->unicomm_i2cc_base + UNICOMM_I2CC_CONTROL, flags,
		   I2CC_CONTROL_START_MASK | I2CC_CONTROL_STOP_MASK | I2CC_CONTROL_ACK_MASK |
			   I2CC_CONTROL_FRAME_START_MASK);
}

static inline void i2cc_set_target_address(uint32_t base, uint16_t addr, bool addr_10bit)
{
	sys_write32(
		FIELD_PREP(I2CC_TARGET_ADDRESS_ADDR_MASK | I2CC_TARGET_ADDRESS_MODE_MASK, addr) |
			(addr_10bit ? I2CC_TARGET_ADDRESS_MODE_10BIT
				    : I2CC_TARGET_ADDRESS_MODE_7BIT),
		base + UNICOMM_I2CC_TARGET_ADDRESS);
}

static inline void i2cc_set_direction_write(uint32_t base)
{
	UPDATE_REG(base + UNICOMM_I2CC_TARGET_ADDRESS, I2C_DIRECTION_WRITE,
		   I2CC_TARGET_ADDRESS_DIR_MASK);
}

static inline void i2cc_set_direction_read(uint32_t base)
{
	UPDATE_REG(base + UNICOMM_I2CC_TARGET_ADDRESS, I2C_DIRECTION_READ,
		   I2CC_TARGET_ADDRESS_DIR_MASK);
}

static inline void i2cc_send_frame(uint32_t base)
{
	UPDATE_REG(base + UNICOMM_I2CC_CONTROL, I2CC_CONTROL_START_FRAME,
		   I2CC_CONTROL_FRAME_START_MASK);
}

static inline void i2cc_advanced_set_blen(uint32_t base, uint32_t len)
{
	UPDATE_REG(base + UNICOMM_I2CC_CONTROL, FIELD_PREP(I2CC_CONTROL_BLEN_MASK, len),
		   I2CC_CONTROL_BLEN_MASK);
}

static inline bool i2cc_msg_restarts(const struct i2c_msg *prev, const struct i2c_msg *msg)
{
	return ((msg->flags & I2C_MSG_RESTART) != 0U) ||
	       (((prev->flags ^ msg->flags) & I2C_MSG_READ) != 0U);
}

static inline bool i2cc_msg_after_stop(const struct i2c_ti_unicomm_data *data)
{
	return (data->idx == 0U) || ((data->msgs[data->idx - 1U].flags & I2C_MSG_STOP) != 0U);
}

static inline bool i2cc_msg_starts(const struct i2c_ti_unicomm_data *data)
{
	const struct i2c_msg *msg = &data->msgs[data->idx];

	return i2cc_msg_after_stop(data) || i2cc_msg_restarts(msg - 1, msg);
}

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
static void i2cc_complete(const struct device *dev, int result);
static void i2cc_frame_event(const struct device *dev, uint32_t evt);

static void i2cc_dma_callback(const struct device *dma_dev, void *user_data, uint32_t channel,
			      int status)
{
	const struct device *dev = user_data;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if (status < 0) {
		i2cc_complete(dev, -EIO);
	} else if (status == DMA_STATUS_COMPLETE) {
		i2cc_frame_event(dev, I2CC_FRAME_DMA_DONE);
	}
}

static const struct i2c_ti_unicomm_dma *i2cc_dma_get(const struct i2c_ti_unicomm_config *cfg,
						     bool rx)
{
	const struct i2c_ti_unicomm_dma *dma = rx ? &cfg->dma_rx : &cfg->dma_tx;

	return (cfg->unicomm_is_advanced && dma->dev != NULL) ? dma : NULL;
}

static inline bool i2cc_dma_active(const struct i2c_ti_unicomm_data *data)
{
	return data->dma_active != NULL;
}

static int i2cc_dma_arm(const struct device *dev, const struct i2c_ti_unicomm_dma *dma, bool rx,
			uint8_t *buf, uint32_t len)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;
	uint32_t base = cfg->unicomm_i2cc_base;
	struct dma_block_config blk = {
		.source_address = rx ? base + UNICOMM_I2CC_RXDATA : (uintptr_t)buf,
		.dest_address = rx ? (uintptr_t)buf : base + UNICOMM_I2CC_TXDATA,
		.block_size = len,
		.source_addr_adj = rx ? DMA_ADDR_ADJ_NO_CHANGE : DMA_ADDR_ADJ_INCREMENT,
		.dest_addr_adj = rx ? DMA_ADDR_ADJ_INCREMENT : DMA_ADDR_ADJ_NO_CHANGE,
	};
	struct dma_config dma_cfg = {
		.channel_direction = rx ? PERIPHERAL_TO_MEMORY : MEMORY_TO_PERIPHERAL,
		.source_data_size = 1,
		.dest_data_size = 1,
		.block_count = 1,
		.head_block = &blk,
		.dma_slot = dma->slot,
		.dma_callback = i2cc_dma_callback,
		.user_data = (void *)dev,
	};
	int ret;

	ret = dma_config(dma->dev, dma->channel, &dma_cfg);
	if (ret < 0) {
		return ret;
	}

	ret = dma_start(dma->dev, dma->channel);
	if (ret < 0) {
		(void)dma_stop(dma->dev, dma->channel);
		return ret;
	}

	data->dma_active = dma;
	sys_write32(rx ? I2CC_DMA_TRIG_RXTRG : I2CC_DMA_TRIG_TXTRG,
		    base + (rx ? UNICOMM_I2CC_DMA_TRIG1_IMASK : UNICOMM_I2CC_DMA_TRIG0_IMASK));

	return 0;
}

static void i2cc_dma_stop(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;
	const struct i2c_ti_unicomm_dma *dma = data->dma_active;

	if (dma == NULL) {
		return;
	}

	sys_write32(0U, cfg->unicomm_i2cc_base + UNICOMM_I2CC_DMA_TRIG0_IMASK);
	sys_write32(0U, cfg->unicomm_i2cc_base + UNICOMM_I2CC_DMA_TRIG1_IMASK);
	(void)dma_stop(dma->dev, dma->channel);
	data->dma_active = NULL;
}

/* DMA moves one byte per trigger */
static void i2cc_dma_fifo_levels(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	uint32_t base = cfg->unicomm_i2cc_base;

	if (i2cc_dma_get(cfg, false) != NULL) {
		UPDATE_REG(base + UNICOMM_I2CC_IFLS, I2CC_IFLS_TXIFLSEL_NOT_FULL,
			   I2CC_IFLS_TXIFLSEL_MASK);
	}
	if (i2cc_dma_get(cfg, true) != NULL) {
		UPDATE_REG(base + UNICOMM_I2CC_IFLS, I2CC_IFLS_RXIFLSEL_NOT_EMPTY,
			   I2CC_IFLS_RXIFLSEL_MASK);
	}
}

static int i2cc_dma_init(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	bool rx;

	for (rx = false;; rx = true) {
		const struct i2c_ti_unicomm_dma *dma = i2cc_dma_get(cfg, rx);
		uint32_t channel;

		if (dma != NULL) {
			if (!device_is_ready(dma->dev)) {
				return -ENODEV;
			}
			channel = dma->channel;
			if (dma_request_channel(dma->dev, &channel) < 0) {
				return -EBUSY;
			}
		}

		if (rx) {
			break;
		}
	}

	return 0;
}
#endif /* CONFIG_I2C_TI_UNICOMM_DMA */

/*
 * Queue the next frame of msgs[idx] at pos: up to BLEN_MAX bytes through DMA, up to FIFO
 * depth bytes in advanced mode (BLEN), one byte otherwise.
 */
static int i2cc_start_frame(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;
	struct i2c_msg *msg = &data->msgs[data->idx];
	uint32_t base = cfg->unicomm_i2cc_base;
	bool adv = cfg->unicomm_is_advanced;
	bool rx = (msg->flags & I2C_MSG_READ) != 0U;
	bool stop = (msg->flags & I2C_MSG_STOP) != 0U;
	uint32_t room = adv ? cfg->fifo_depth : 1U;
	uint32_t chunk;
	bool first;
	bool last;
	bool nack;
#ifdef CONFIG_I2C_TI_UNICOMM_DMA
	const struct i2c_ti_unicomm_dma *dma = i2cc_dma_get(cfg, rx);
	int ret;

	if (dma != NULL) {
		room = I2CC_CONTROL_BLEN_MAX;
	}
#endif

	chunk = MIN(room, msg->len - data->pos);
	first = data->pos == 0U;
	last = data->pos + chunk >= msg->len;
	nack = stop || (data->idx + 1U == data->num_msgs) || i2cc_msg_restarts(msg, msg + 1);

	i2cc_set_flags(dev, ((first && i2cc_msg_starts(data)) ? I2CC_CONTROL_START_ENABLE
							      : I2CC_CONTROL_START_DISABLE) |
				    ((last && stop) ? I2CC_CONTROL_STOP_ENABLE
						    : I2CC_CONTROL_STOP_DISABLE) |
				    ((rx && last && nack) ? I2CC_CONTROL_ACK_DISABLE
							  : I2CC_CONTROL_ACK_ENABLE));
	if (adv) {
		i2cc_advanced_set_blen(base, chunk);
	}

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
	if (dma != NULL) {
		atomic_set(&data->frame_evt, 0);
		ret = i2cc_dma_arm(dev, dma, rx, &msg->buf[data->pos], chunk);
		if (ret < 0) {
			return ret;
		}
		data->pos += chunk;
		i2cc_send_frame(base);

		return 0;
	}
	atomic_set(&data->frame_evt, I2CC_FRAME_DMA_DONE);
#endif
	if (!rx) {
		data->pos += i2cc_fill_tx_fifo(base, &msg->buf[data->pos], chunk);
	}
	i2cc_send_frame(base);

	return 0;
}

static int i2cc_start_msg(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;
	struct i2c_msg *msg = &data->msgs[data->idx];
	uint32_t base = cfg->unicomm_i2cc_base;

	if (i2cc_msg_after_stop(data) &&
	    !WAIT_FOR(!i2cc_is_busy(base), I2CC_BUSY_TIMEOUT_US, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	if (i2cc_msg_starts(data)) {
		i2cc_set_target_address(base, data->addr,
					(msg->flags & I2C_MSG_ADDR_10_BITS) != 0U);
		if (msg->flags & I2C_MSG_READ) {
			i2cc_set_direction_read(base);
		} else {
			i2cc_set_direction_write(base);
		}
	}

	data->pos = 0U;

	return i2cc_start_frame(dev);
}

/* Stop servicing the transfer in flight. Returns false if it had already ended. */
static bool i2cc_end(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;
	bool active = data->msgs != NULL;

	sys_write32(0U, cfg->unicomm_i2cc_base + UNICOMM_I2CC_CPU_INT_IMASK);
	data->msgs = NULL;
#ifdef CONFIG_I2C_TI_UNICOMM_DMA
	i2cc_dma_stop(dev);
#endif

	return active;
}

static void i2cc_complete(const struct device *dev, int result)
{
	struct i2c_ti_unicomm_data *data = dev->data;
	i2c_callback_t cb = data->cb;
	void *userdata = data->userdata;

	if (!i2cc_end(dev)) {
		return;
	}

	/* Released before the callback so that it can start the next transfer */
	k_sem_give(&data->lock);
	cb(dev, result, userdata);
}

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
/* Move on once every event of the frame in flight has arrived */
static void i2cc_frame_event(const struct device *dev, uint32_t evt)
{
	struct i2c_ti_unicomm_data *data = dev->data;
	int ret;

	if (atomic_or(&data->frame_evt, evt) != (I2CC_FRAME_ALL & ~evt) || data->msgs == NULL) {
		return;
	}

	i2cc_dma_stop(dev);

	if (data->pos < data->msgs[data->idx].len) {
		ret = i2cc_start_frame(dev);
	} else if (data->idx + 1U < data->num_msgs) {
		data->idx++;
		ret = i2cc_start_msg(dev);
	} else {
		ret = 0;
		i2cc_complete(dev, 0);
	}

	if (ret < 0) {
		i2cc_complete(dev, ret);
	}
}
#endif

static void i2c_ti_unicomm_controller_isr(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;
	uint32_t base = cfg->unicomm_i2cc_base;
	uint32_t iidx;
#ifndef CONFIG_I2C_TI_UNICOMM_DMA
	int ret;
#endif

	while ((iidx = sys_read32(base + UNICOMM_I2CC_CPU_INT_IIDX) & I2CC_IIDX_STAT_MASK) !=
	       I2CC_IIDX_NO_INTR) {
		/* Ignore events arriving after completion or timeout */
		if (data->msgs == NULL) {
			continue;
		}

		struct i2c_msg *msg = &data->msgs[data->idx];

		switch (iidx) {
		case I2CC_IIDX_RX_DONE:
#ifdef CONFIG_I2C_TI_UNICOMM_DMA
			/* DMA drains the FIFO of a DMA driven frame */
			if (!i2cc_dma_active(data))
#endif
			{
				while (data->pos < msg->len && !i2cc_is_rx_fifo_empty(base)) {
					msg->buf[data->pos++] =
						sys_read32(base + UNICOMM_I2CC_RXDATA);
				}
			}
			__fallthrough;

		case I2CC_IIDX_TX_DONE:
#ifdef CONFIG_I2C_TI_UNICOMM_DMA
			i2cc_frame_event(dev, I2CC_FRAME_I2C_DONE);
#else
			if (data->pos < msg->len) {
				ret = i2cc_start_frame(dev);
				if (ret < 0) {
					i2cc_complete(dev, ret);
				}
			} else if (data->idx + 1U < data->num_msgs) {
				data->idx++;
				ret = i2cc_start_msg(dev);
				if (ret < 0) {
					i2cc_complete(dev, ret);
				}
			} else {
				i2cc_complete(dev, 0);
			}
#endif
			break;

		case I2CC_IIDX_NACK:
		case I2CC_IIDX_ARBLOST:
			i2cc_complete(dev, -EIO);
			break;

		default:
			break;
		}
	}
}

static inline void i2cc_enable(uint32_t base)
{
	UPDATE_REG(base + UNICOMM_I2CC_CONFIG, I2CC_CONFIG_ENABLE, I2CC_CONFIG_ENABLE);
}

static inline void i2cc_disable(uint32_t base)
{
	UPDATE_REG(base + UNICOMM_I2CC_CONFIG, 0U, I2CC_CONFIG_ENABLE);
}

#if defined(CONFIG_I2C_TARGET)
static inline bool i2ct_is_rx_fifo_empty(uint32_t base)
{
	return (sys_read32(base + UNICOMM_I2CT_STATUS) & I2CT_STATUS_RXFIFOEMPTY_BIT) != 0U;
}

static inline void i2ct_clear_tx_fifo(uint32_t base)
{
	sys_write32(sys_read32(base + UNICOMM_I2CT_IFLS) | I2CT_IFLS_TXCLR_MASK,
		    base + UNICOMM_I2CT_IFLS);
	if (!WAIT_FOR((sys_read32(base + UNICOMM_I2CT_STATUS) & I2CT_STATUS_TXFE_BIT) != 0U,
		      I2CT_TXCLR_TIMEOUT_US, k_busy_wait(1))) {
		LOG_ERR("I2CT TX FIFO clear timed out");
	}
	sys_write32(sys_read32(base + UNICOMM_I2CT_IFLS) & ~I2CT_IFLS_TXCLR_MASK,
		    base + UNICOMM_I2CT_IFLS);
}

static inline void i2ct_send_nack(uint32_t base)
{
	UPDATE_REG(base + UNICOMM_I2CT_ACKCTL, I2CT_ACKCTL_ACKOEN_ENABLE | I2CT_ACKCTL_ACKOVAL_NACK,
		   I2CT_ACKCTL_ACKOEN_MASK | I2CT_ACKCTL_ACKOVAL_MASK);
}

static inline void i2ct_send_ack(uint32_t base)
{
	UPDATE_REG(base + UNICOMM_I2CT_ACKCTL, I2CT_ACKCTL_ACKOEN_ENABLE | I2CT_ACKCTL_ACKOVAL_ACK,
		   I2CT_ACKCTL_ACKOEN_MASK | I2CT_ACKCTL_ACKOVAL_MASK);
}
#endif /* CONFIG_I2C_TARGET */

static int i2c_ti_unicomm_init(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	int err;

	/* Reset Peripheral */
	sys_write32(0, cfg->unicomm_i2cc_base + UNICOMM_I2CC_CONTROL);

	/* Configure clock divide ratio and select BUSCLK as clock source */
	sys_write32(I2CC_CLKDIV, cfg->unicomm_i2cc_base + UNICOMM_I2CC_CLKDIV);
	sys_write32(I2CC_CLKSEL_BUSCLK_ENABLE, cfg->unicomm_i2cc_base + UNICOMM_I2CC_CLKSEL);

	/* Apply pinctrl config */
	err = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (err < 0) {
		return err;
	}

	/* Set timer period */
	sys_write32(I2CC_DEFAULT_TPR, cfg->unicomm_i2cc_base + UNICOMM_I2CC_TPR);

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
	i2cc_dma_fifo_levels(dev);
#endif

	/* Enable module with clock stretching */
	sys_write32(sys_read32(cfg->unicomm_i2cc_base + UNICOMM_I2CC_CONFIG) | I2CC_CONFIG_ENABLE |
			    I2CC_CONFIG_CLKSTRETCH_ENABLE,
		    cfg->unicomm_i2cc_base + UNICOMM_I2CC_CONFIG);

	LOG_INF("I2C Controller init done for 0x%08x", cfg->unicomm_i2cc_base);

	return 0;
}

static int i2c_ti_unicomm_configure(const struct device *dev, uint32_t dev_config)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
#if defined(CONFIG_I2C_TARGET)
	struct i2c_ti_unicomm_data *data = dev->data;
#endif
	uint32_t speed_hz;
	uint32_t busclk_hz;
	uint32_t functional_clk_hz;
	uint32_t tpr;
	int ret;

	switch (I2C_SPEED_GET(dev_config)) {
	case I2C_SPEED_DT:
		speed_hz = cfg->bitrate;
		break;
	case I2C_SPEED_STANDARD:
		speed_hz = 100000U;
		break;
	case I2C_SPEED_FAST:
		speed_hz = 400000U;
		break;
	case I2C_SPEED_FAST_PLUS:
		speed_hz = 1000000U;
		break;
	default:
		return -ENOTSUP;
	}

	if ((dev_config & I2C_MODE_CONTROLLER) == 0U) {
		return -ENOTSUP;
	}

#if defined(CONFIG_I2C_TARGET)
	/* Changing controller/target mode at runtime is not supported */
	if (data->target_cfg != NULL) {
		return -ENOTSUP;
	}
#endif

	ret = i2c_ti_unicomm_init(dev);
	if (ret < 0) {
		return ret;
	}

	/* Retrieve the input clock frequency via clock control */
	ret = clock_control_get_rate(DEVICE_DT_GET(DT_NODELABEL(ckm)),
				     (clock_control_subsys_t)cfg->clock_subsys, &busclk_hz);
	if (ret < 0) {
		return ret;
	}

	/* Functional clock = BUSCLK / (clkdiv_reg_value + 1) */
	functional_clk_hz = busclk_hz / (I2CC_CLKDIV + 1U);

	/*
	 * TPR = functional_clk_hz / (SCL_LP_HP * speed_hz) - 1, valid range 1..127,
	 * rounded up so SCL never exceeds the requested rate
	 */
	tpr = DIV_ROUND_UP(functional_clk_hz, I2CC_SCL_LP_HP * speed_hz);
	if (tpr < 2U || tpr > 128U) {
		return -EINVAL;
	}
	tpr -= 1U;

	/* Disable module, update TPR, re-enable */
	i2cc_disable(cfg->unicomm_i2cc_base);

	sys_write32(tpr, cfg->unicomm_i2cc_base + UNICOMM_I2CC_TPR);

	i2cc_enable(cfg->unicomm_i2cc_base);

#if defined(CONFIG_I2C_TARGET)
	data->dev_config = dev_config;
#endif

	return 0;
}

/* Start a controller transfer, called with data->lock held */
static int i2cc_begin(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
		      uint16_t addr, i2c_callback_t cb, void *userdata)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;
	uint32_t base = cfg->unicomm_i2cc_base;
	int ret;

#if defined(CONFIG_I2C_TARGET)
	/* Controller and target cannot operate simultaneously */
	if (data->target_cfg != NULL) {
		return -ENOTSUP;
	}
#endif

	data->msgs = msgs;
	data->num_msgs = num_msgs;
	data->idx = 0U;
	data->addr = addr;
	data->cb = cb;
	data->userdata = userdata;
	sys_write32(IMASK_ALL, base + UNICOMM_I2CC_CPU_INT_ICLR);

	/* Unmask only after the first frame is queued */
	ret = i2cc_start_msg(dev);
	if (ret < 0) {
		data->msgs = NULL;
		return ret;
	}
	sys_write32(IMASK_I2CC_RXDONE | IMASK_I2CC_TXDONE | IMASK_I2CC_NACK | IMASK_I2CC_ARBLOST,
		    base + UNICOMM_I2CC_CPU_INT_IMASK);

	return 0;
}

#if defined(CONFIG_I2C_CALLBACK)
static int i2c_ti_unicomm_transfer_cb(const struct device *dev, struct i2c_msg *msgs,
				      uint8_t num_msgs, uint16_t addr, i2c_callback_t cb,
				      void *userdata)
{
	struct i2c_ti_unicomm_data *data = dev->data;
	int ret;

	if (k_sem_take(&data->lock, K_NO_WAIT) != 0) {
		return -EWOULDBLOCK;
	}

	ret = i2cc_begin(dev, msgs, num_msgs, addr, cb, userdata);
	if (ret < 0) {
		k_sem_give(&data->lock);
	}

	return ret;
}
#endif /* CONFIG_I2C_CALLBACK */

static void i2c_controller_sync_cb(const struct device *dev, int result, void *userdata)
{
	struct i2c_ti_unicomm_data *data = dev->data;

	ARG_UNUSED(userdata);

	data->sync_result = result;
	k_sem_give(&data->sync_done);
}

static int i2c_ti_unicomm_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
				   uint16_t addr)
{
	struct i2c_ti_unicomm_data *data = dev->data;
	int ret;

	k_sem_take(&data->lock, K_FOREVER);

	ret = i2cc_begin(dev, msgs, num_msgs, addr, i2c_controller_sync_cb, NULL);
	if (ret < 0) {
		k_sem_give(&data->lock);
		return ret;
	}

	if (k_sem_take(&data->sync_done, I2C_TRANSFER_TIMEOUT) != 0) {
		if (i2cc_end(dev)) {
			k_sem_give(&data->lock);
			return -ETIMEDOUT;
		}
		/* Completed while timing out, the callback is giving done */
		k_sem_take(&data->sync_done, K_FOREVER);
	}

	return data->sync_result;
}

#if defined(CONFIG_I2C_TARGET)
static int i2c_ti_unicomm_target_register(const struct device *dev,
						 struct i2c_target_config *target_cfg)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;

	/* Waits out any controller transfer before switching IPMODE */
	k_sem_take(&data->lock, K_FOREVER);
	if (data->target_cfg != NULL) {
		k_sem_give(&data->lock);
		return -EBUSY;
	}

	/* Set Target IPMODE */
	sys_write32(UNICOMM_IPMODE_I2CT, cfg->unicomm_base + UNICOMM_IPMODE);

	/* Clock config */
	sys_write32(I2CC_CLKDIV, cfg->unicomm_i2ct_base + UNICOMM_I2CT_CLKDIV);
	sys_write32(I2CC_CLKSEL_BUSCLK_ENABLE, cfg->unicomm_i2ct_base + UNICOMM_I2CT_CLKSEL);

	/* Set and enable the target address */
	uint32_t oar = target_cfg->address | I2CT_OAR_ENABLE;

	if ((target_cfg->flags & I2C_TARGET_FLAGS_ADDR_10_BITS) != 0U) {
		oar |= I2CT_OAR_MODE_10BIT;
	}

	sys_write32(oar, cfg->unicomm_i2ct_base + UNICOMM_I2CT_OAR);

	/* Enabled interrupts */
	uint32_t triggers_mask = IMASK_I2CT_RXDONE | IMASK_I2CT_TXDONE | IMASK_I2CT_TXEMPTY |
				 IMASK_I2CT_TXUNFL | IMASK_I2CT_RXOVFL | IMASK_I2CT_START |
				 IMASK_I2CT_STOP | IMASK_I2CT_RXTRG;

	/* Interrupt on every received byte */
	UPDATE_REG(cfg->unicomm_i2ct_base + UNICOMM_I2CT_IFLS, I2CT_RX_FIFO_LEVEL_NOT_EMPTY,
		   I2CT_IFLS_RXIFLSEL_MASK);

	/* Stretch SCL so the FIFO can be drained or filled */
	sys_write32(sys_read32(cfg->unicomm_i2ct_base + UNICOMM_I2CT_CONTROL) |
			    I2CT_CONTROL_CLKSTRETCH_MASK | I2CT_CONTROL_TXEMPTY_ON_TREQ |
			    I2CT_CONTROL_TXWAIT_STALE_TXFIFO,
		    cfg->unicomm_i2ct_base + UNICOMM_I2CT_CONTROL);

	/* Enable module */
	sys_write32(sys_read32(cfg->unicomm_i2ct_base + UNICOMM_I2CT_CONTROL) | I2CT_CONTROL_ENABLE,
		    cfg->unicomm_i2ct_base + UNICOMM_I2CT_CONTROL);

	/* Enable I2CT Interrupts */
	sys_write32(IMASK_ALL, cfg->unicomm_i2ct_base + UNICOMM_I2CT_CPU_INT_ICLR);
	sys_write32(triggers_mask, cfg->unicomm_i2ct_base + UNICOMM_I2CT_CPU_INT_IMASK);

	data->state = I2C_IDLE;
	data->target_cfg = target_cfg;
	k_sem_give(&data->lock);

	LOG_INF("I2C Target init done for 0x%08x", cfg->unicomm_i2ct_base);

	return 0;
}

static int i2c_ti_unicomm_target_unregister(const struct device *dev,
						   struct i2c_target_config *target_cfg)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;
	int ret;

	k_sem_take(&data->lock, K_FOREVER);
	if (data->target_cfg != target_cfg || target_cfg == NULL) {
		k_sem_give(&data->lock);
		return -EINVAL;
	}

	/* Disable I2CT interrupts */
	sys_write32(0, cfg->unicomm_i2ct_base + UNICOMM_I2CT_CPU_INT_IMASK);

	/* Disable module */
	sys_write32(sys_read32(cfg->unicomm_i2ct_base + UNICOMM_I2CT_CONTROL) &
			    ~I2CT_CONTROL_ENABLE,
		    cfg->unicomm_i2ct_base + UNICOMM_I2CT_CONTROL);

	/* Restore the controller mode set by the parent UNICOMM driver */
	sys_write32(UNICOMM_IPMODE_I2CC, cfg->unicomm_base + UNICOMM_IPMODE);

	data->state = I2C_IDLE;
	data->target_cfg = NULL;

	ret = i2c_ti_unicomm_configure(dev, data->dev_config);
	k_sem_give(&data->lock);

	return ret;
}

static void i2c_ti_unicomm_target_isr(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;

	uint32_t pending_interrupt;

	int ret;

	do {
		pending_interrupt = sys_read32(cfg->unicomm_i2ct_base + UNICOMM_I2CT_CPU_INT_IIDX);

		switch (pending_interrupt) {
		case I2CT_IIDX_TARGET_START:
			data->state = I2C_TARGET_STARTED;
			i2ct_clear_tx_fifo(cfg->unicomm_i2ct_base);
			break;

		case I2CT_IIDX_TARGET_TXFIFO_EMPTY: {
			/* 0xFF is sent when no read callback is set */
			uint8_t byte = 0xFFU;

			ret = 0;
			if (data->state == I2C_TARGET_STARTED) {
				/* First byte of a read transaction */
				if (data->target_cfg->callbacks->read_requested != NULL) {
					ret = data->target_cfg->callbacks->read_requested(
						data->target_cfg, &byte);
				}
			} else if (data->state == I2C_TARGET_ACTIVE) {
				/* Subsequent bytes */
				if (data->target_cfg->callbacks->read_processed != NULL) {
					ret = data->target_cfg->callbacks->read_processed(
						data->target_cfg, &byte);
				}
			} else {
				break;
			}

			if (ret < 0) {
				/* Ignore bus operations until a new START */
				data->state = I2C_ERROR;
				break;
			}

			data->state = I2C_TARGET_ACTIVE;
			sys_write32(byte, cfg->unicomm_i2ct_base + UNICOMM_I2CT_TXDATA);
			break;
		}

		case I2CT_IIDX_TARGET_RX_DONE:
		case I2CT_IIDX_TARGET_RXFIFO_TRIGGER: {
			uint8_t byte;

			if (i2ct_is_rx_fifo_empty(cfg->unicomm_i2ct_base)) {
				break;
			}
			byte = sys_read32(cfg->unicomm_i2ct_base + UNICOMM_I2CT_RXDATA);

			ret = 0;
			if (data->state == I2C_TARGET_STARTED) {
				if (data->target_cfg->callbacks->write_requested != NULL) {
					ret = data->target_cfg->callbacks->write_requested(
						data->target_cfg);
				}
				data->state = (ret < 0) ? I2C_ERROR : I2C_TARGET_ACTIVE;
			}

			/* NACK when no callback consumes the byte */
			if (data->state != I2C_TARGET_ACTIVE ||
			    data->target_cfg->callbacks->write_received == NULL) {
				ret = -EIO;
			} else {
				ret = data->target_cfg->callbacks->write_received(data->target_cfg,
										  byte);
			}

			if (ret < 0) {
				i2ct_send_nack(cfg->unicomm_i2ct_base);
			} else {
				i2ct_send_ack(cfg->unicomm_i2ct_base);
			}
			break;
		}

		case I2CT_IIDX_TARGET_STOP:
			sys_write32(I2CT_ACKCTL_ACKOEN_DISABLE,
				    cfg->unicomm_i2ct_base + UNICOMM_I2CT_ACKCTL);
			data->state = I2C_IDLE;
			if (data->target_cfg->callbacks->stop != NULL) {
				data->target_cfg->callbacks->stop(data->target_cfg);
			}
			break;

		case I2CT_IIDX_NO_INTR:
		case I2CT_IIDX_TARGET_TX_DONE:
		case I2CT_IIDX_TARGET_TXFIFO_UNDERFLOW:
			break;

		default:
			LOG_DBG("TARGET ISR: unhandled IIDX 0x%08x", pending_interrupt);
			break;
		}
	} while (pending_interrupt != I2CT_IIDX_NO_INTR);
}
#endif /* CONFIG_I2C_TARGET */

static void i2c_ti_unicomm_isr(const struct device *dev)
{
#if defined(CONFIG_I2C_TARGET)
	struct i2c_ti_unicomm_data *data = dev->data;

	if (data->target_cfg != NULL) {
		i2c_ti_unicomm_target_isr(dev);
		return;
	}
#endif

	i2c_ti_unicomm_controller_isr(dev);
}

static int i2c_ti_unicomm_dev_init(const struct device *dev)
{
	const struct i2c_ti_unicomm_config *cfg = dev->config;
	struct i2c_ti_unicomm_data *data = dev->data;

	k_sem_init(&data->lock, 1, 1);
	k_sem_init(&data->sync_done, 0, 1);
	cfg->irq_config_func(dev);

#ifdef CONFIG_I2C_TI_UNICOMM_DMA
	int ret = i2cc_dma_init(dev);

	if (ret < 0) {
		return ret;
	}
#endif

	return i2c_ti_unicomm_configure(dev, I2C_MODE_CONTROLLER | I2C_SPEED_SET(I2C_SPEED_DT));
}

static DEVICE_API(i2c, i2c_ti_unicomm_api) = {
	.configure = i2c_ti_unicomm_configure,
	.transfer = i2c_ti_unicomm_transfer,
#if defined(CONFIG_I2C_CALLBACK)
	.transfer_cb = i2c_ti_unicomm_transfer_cb,
#endif
#if defined(CONFIG_I2C_TARGET)
	.target_register = i2c_ti_unicomm_target_register,
	.target_unregister = i2c_ti_unicomm_target_unregister,
#endif
};

#define I2C_TI_UNICOMM_DMA(index, dir)                                                             \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, dir),                                             \
		    ({                                                                             \
			    .dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(index, dir)),           \
			    .channel = DT_INST_DMAS_CELL_BY_NAME(index, dir, channel),             \
			    .slot = DT_INST_DMAS_CELL_BY_NAME(index, dir, trigger),                \
		    }),                                                                            \
		    ({0}))

#define I2C_TI_UNICOMM_INIT(index)                                                                 \
	PINCTRL_DT_INST_DEFINE(index);                                                             \
                                                                                                   \
	static void i2c_ti_unicomm_irq_config_func_##index(const struct device *dev)               \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(index), DT_INST_IRQ(index, priority), i2c_ti_unicomm_isr, \
			    DEVICE_DT_INST_GET(index), 0);                                         \
		irq_enable(DT_INST_IRQN(index));                                                   \
	}                                                                                          \
                                                                                                   \
	static const struct mspm0_sys_clock i2c_ti_unicomm_clock_subsys_##index =                  \
		MSPM0_CLOCK_SUBSYS_FN(index);                                                      \
                                                                                                   \
	static const struct i2c_ti_unicomm_config i2c_config_##index = {                           \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(index),                                     \
		.unicomm_base = DT_REG_ADDR(DT_INST_PARENT(index)),                                \
		.unicomm_i2cc_base = DT_INST_REG_ADDR_BY_NAME(index, controller),                  \
		.unicomm_i2ct_base = DT_INST_REG_ADDR_BY_NAME(index, target),                      \
		.unicomm_is_advanced = DT_INST_NODE_HAS_COMPAT(index, ti_unicomm_advanced_i2c),    \
		.clock_subsys = &i2c_ti_unicomm_clock_subsys_##index,                              \
		.irq_config_func = i2c_ti_unicomm_irq_config_func_##index,                         \
		.fifo_depth = DT_INST_PROP(index, fifo_depth),                                     \
		.bitrate = DT_INST_PROP_OR(index, clock_frequency, 100000U),                       \
		IF_ENABLED(CONFIG_I2C_TI_UNICOMM_DMA,                                              \
			   (.dma_tx = I2C_TI_UNICOMM_DMA(index, tx),                               \
			    .dma_rx = I2C_TI_UNICOMM_DMA(index, rx),))                             \
	};                                                                                         \
                                                                                                   \
	static struct i2c_ti_unicomm_data i2c_data_##index;                                        \
                                                                                                   \
	I2C_DEVICE_DT_INST_DEFINE(index, i2c_ti_unicomm_dev_init, NULL, &i2c_data_##index,         \
				  &i2c_config_##index, POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,      \
				  &i2c_ti_unicomm_api);

DT_INST_FOREACH_STATUS_OKAY(I2C_TI_UNICOMM_INIT)
