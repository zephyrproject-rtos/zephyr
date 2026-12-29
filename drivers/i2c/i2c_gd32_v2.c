/*
 * Copyright (c) 2026 GigaDevice Semiconductor Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Driver for the GD32 V2 I2C IP (TIMING/STAT/STATC/RDATA/TDATA register set).
 * The legacy GD32 I2C IP (STAT0/STAT1/CKCFG) is handled by i2c_gd32.c.
 */

#define DT_DRV_COMPAT gd_gd32_i2c_v2

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/gd32.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>

#ifdef CONFIG_I2C_GD32_DMA
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_gd32.h>
#endif

#include <gd32_i2c.h>

LOG_MODULE_REGISTER(i2c_gd32_v2, CONFIG_I2C_LOG_LEVEL);

#include "i2c-priv.h"

/*
 * HAL naming map.
 *
 * The driver body only uses I2C_V2_* / i2c_v2_*() names, mapped here onto the
 * HAL names of the V2 IP:
 * - GD32F527: I2C_ADD_* / i2c_add_*()
 * - GD32E50x: I2C2_* registers and bits, i2c2_*() for the functions that
 *   the HAL splits from the legacy IP, plain i2c_*() for the others
 * - V2-only series: plain I2C_* / i2c_*()
 * Add any newly used HAL symbol to the common list below.
 */
#if defined(CONFIG_SOC_SERIES_GD32F527)

#ifndef I2C_ADD_TIMING
#error "gd,gd32-i2c-v2 requires the V2 I2C IP (TIMING register)"
#endif

#define I2C_V2_HAL(name)    I2C_ADD_##name
#define I2C_V2_FN(name)     i2c_add_##name
#define I2C_V2_FN_ADD(name) i2c_add_##name

#elif defined(CONFIG_SOC_SERIES_GD32E50X)

#ifndef I2C2_TIMING
#error "gd,gd32-i2c-v2 requires the V2 I2C IP (TIMING register)"
#endif

/* I2C0/1 are legacy IP, I2C2 is V2 IP */
#define I2C_V2_HAL(name)    I2C2_##name
#define I2C_V2_FN(name)     i2c_##name
#define I2C_V2_FN_ADD(name) i2c2_##name

#else /* V2-only series */

#if defined(I2C_ADD_CTL0) || defined(I2C2_CTL0)
#error "Mixed-IP GD32 series needs an explicit V2 IP naming branch"
#endif

#ifndef I2C_TIMING
#error "gd,gd32-i2c-v2 requires the V2 I2C IP (TIMING register)"
#endif

#define I2C_V2_HAL(name)    I2C_##name
#define I2C_V2_FN(name)     i2c_##name
#define I2C_V2_FN_ADD(name) i2c_##name

#endif /* HAL naming map */

#define I2C_V2_CTL1(periph)  I2C_V2_HAL(CTL1)(periph)
#define I2C_V2_STAT(periph)  I2C_V2_HAL(STAT)(periph)
#define I2C_V2_RDATA(periph) I2C_V2_HAL(RDATA)(periph)
#define I2C_V2_TDATA(periph) I2C_V2_HAL(TDATA)(periph)

#define I2C_V2_CTL1_AUTOEND    I2C_V2_HAL(CTL1_AUTOEND)
#define I2C_V2_STAT_TBE        I2C_V2_HAL(STAT_TBE)
#define I2C_V2_STAT_TI         I2C_V2_HAL(STAT_TI)
#define I2C_V2_STAT_RBNE       I2C_V2_HAL(STAT_RBNE)
#define I2C_V2_STAT_ADDSEND    I2C_V2_HAL(STAT_ADDSEND)
#define I2C_V2_STAT_NACK       I2C_V2_HAL(STAT_NACK)
#define I2C_V2_STAT_STPDET     I2C_V2_HAL(STAT_STPDET)
#define I2C_V2_STAT_TC         I2C_V2_HAL(STAT_TC)
#define I2C_V2_STAT_TCR        I2C_V2_HAL(STAT_TCR)
#define I2C_V2_STAT_BERR       I2C_V2_HAL(STAT_BERR)
#define I2C_V2_STAT_LOSTARB    I2C_V2_HAL(STAT_LOSTARB)
#define I2C_V2_STAT_I2CBSY     I2C_V2_HAL(STAT_I2CBSY)
#define I2C_V2_STAT_TR         I2C_V2_HAL(STAT_TR)
#define I2C_V2_INT_ERR         I2C_V2_HAL(INT_ERR)
#define I2C_V2_INT_TC          I2C_V2_HAL(INT_TC)
#define I2C_V2_INT_STPDET      I2C_V2_HAL(INT_STPDET)
#define I2C_V2_INT_NACK        I2C_V2_HAL(INT_NACK)
#define I2C_V2_INT_ADDM        I2C_V2_HAL(INT_ADDM)
#define I2C_V2_INT_RBNE        I2C_V2_HAL(INT_RBNE)
#define I2C_V2_INT_TI          I2C_V2_HAL(INT_TI)
#define I2C_V2_FLAG_ADDSEND    I2C_V2_HAL(FLAG_ADDSEND)
#define I2C_V2_FLAG_NACK       I2C_V2_HAL(FLAG_NACK)
#define I2C_V2_FLAG_STPDET     I2C_V2_HAL(FLAG_STPDET)
#define I2C_V2_FLAG_BERR       I2C_V2_HAL(FLAG_BERR)
#define I2C_V2_FLAG_LOSTARB    I2C_V2_HAL(FLAG_LOSTARB)
#define I2C_V2_DMA_TRANSMIT    I2C_V2_HAL(DMA_TRANSMIT)
#define I2C_V2_DMA_RECEIVE     I2C_V2_HAL(DMA_RECEIVE)
#define I2C_V2_MASTER_TRANSMIT I2C_V2_HAL(MASTER_TRANSMIT)
#define I2C_V2_MASTER_RECEIVE  I2C_V2_HAL(MASTER_RECEIVE)
#define I2C_V2_ADDFORMAT_7BITS I2C_V2_HAL(ADDFORMAT_7BITS)

#define i2c_v2_interrupt_enable            I2C_V2_FN_ADD(interrupt_enable)
#define i2c_v2_interrupt_disable           I2C_V2_FN_ADD(interrupt_disable)
#define i2c_v2_flag_get                    I2C_V2_FN_ADD(flag_get)
#define i2c_v2_flag_clear                  I2C_V2_FN_ADD(flag_clear)
#define i2c_v2_dma_enable                  I2C_V2_FN_ADD(dma_enable)
#define i2c_v2_dma_disable                 I2C_V2_FN_ADD(dma_disable)
#define i2c_v2_master_addressing           I2C_V2_FN_ADD(master_addressing)
#define i2c_v2_enable                      I2C_V2_FN(enable)
#define i2c_v2_disable                     I2C_V2_FN(disable)
#define i2c_v2_start_on_bus                I2C_V2_FN(start_on_bus)
#define i2c_v2_stop_on_bus                 I2C_V2_FN(stop_on_bus)
#define i2c_v2_data_transmit               I2C_V2_FN(data_transmit)
#define i2c_v2_data_receive                I2C_V2_FN(data_receive)
#define i2c_v2_stretch_scl_low_enable      I2C_V2_FN(stretch_scl_low_enable)
#define i2c_v2_nack_enable                 I2C_V2_FN(nack_enable)
#define i2c_v2_timing_config               I2C_V2_FN(timing_config)
#define i2c_v2_master_clock_config         I2C_V2_FN(master_clock_config)
#define i2c_v2_address10_enable            I2C_V2_FN(address10_enable)
#define i2c_v2_address10_disable           I2C_V2_FN(address10_disable)
#define i2c_v2_address10_header_disable    I2C_V2_FN(address10_header_disable)
#define i2c_v2_automatic_end_enable        I2C_V2_FN(automatic_end_enable)
#define i2c_v2_automatic_end_disable       I2C_V2_FN(automatic_end_disable)
#define i2c_v2_reload_enable               I2C_V2_FN(reload_enable)
#define i2c_v2_reload_disable              I2C_V2_FN(reload_disable)
#define i2c_v2_transfer_byte_number_config I2C_V2_FN(transfer_byte_number_config)
#define i2c_v2_address_config              I2C_V2_FN(address_config)
#define i2c_v2_address_disable             I2C_V2_FN(address_disable)

/* Catch a mapping that silently resolved to a same-named legacy macro */
BUILD_ASSERT(I2C_V2_STAT_TI == BIT(1), "I2C V2 STAT.TI mapping mismatch");
BUILD_ASSERT(I2C_V2_STAT_NACK == BIT(4), "I2C V2 STAT.NACK mapping mismatch");
BUILD_ASSERT(I2C_V2_STAT_TC == BIT(6), "I2C V2 STAT.TC mapping mismatch");
BUILD_ASSERT(I2C_V2_STAT_TCR == BIT(7), "I2C V2 STAT.TCR mapping mismatch");
BUILD_ASSERT(I2C_V2_STAT_I2CBSY == BIT(15), "I2C V2 STAT.I2CBSY mapping mismatch");
BUILD_ASSERT(I2C_V2_STAT_TR == BIT(16), "I2C V2 STAT.TR mapping mismatch");
BUILD_ASSERT(I2C_V2_CTL1_AUTOEND == BIT(25), "I2C V2 CTL1.AUTOEND mapping mismatch");

/* Bus error */
#define I2C_GD32_V2_ERR_BERR    BIT(0)
/* Arbitration lost */
#define I2C_GD32_V2_ERR_LARB    BIT(1)
/* No ACK received */
#define I2C_GD32_V2_ERR_AERR    BIT(2)
/* DMA error */
#define I2C_GD32_V2_ERR_DMA     BIT(3)
/* I2C bus busy */
#define I2C_GD32_V2_ERR_BUSY    BIT(4)
/* Transfer did not complete in time */
#define I2C_GD32_V2_ERR_TIMEOUT BIT(5)

/* Maximum BYTENUM per segment; longer transfers use RELOAD */
#define I2C_GD32_V2_MAX_SEG 255U

#define I2C_GD32_V2_IDLE_TIMEOUT_US 10000U

/* Margin added to the computed bus time of a PIO transfer */
#define I2C_GD32_V2_PIO_TIMEOUT_MS 100U

#ifdef CONFIG_I2C_GD32_DMA
enum i2c_gd32_v2_dma_direction {
	RX = 0,
	TX,
	NUM_OF_DIRECTION
};

struct i2c_gd32_v2_dma_config {
	const struct device *dev;
	uint32_t channel;
	uint32_t config;
	uint32_t slot;
	uint32_t fifo_threshold;
};

struct i2c_gd32_v2_dma_data {
	struct dma_config config;
	struct dma_block_config block;
};
#endif

struct i2c_gd32_v2_config {
	uint32_t reg;
	uint32_t bitrate;
	uint16_t clkid;
	struct reset_dt_spec reset;
	const struct pinctrl_dev_config *pcfg;
	void (*irq_cfg_func)(void);
#ifdef CONFIG_I2C_GD32_DMA
	const struct i2c_gd32_v2_dma_config dma[NUM_OF_DIRECTION];
#endif
};

struct i2c_gd32_v2_data {
	struct k_sem bus_mutex;
	struct k_sem sync_sem;
	uint32_t dev_config;
	uint32_t bitrate_hz;
	/* 7-bit or 10-bit target address of the current transfer */
	uint16_t addr;
	bool addr10;
	uint32_t xfer_len;
	struct i2c_msg *current;
	/* PIO position in the current message; the caller's i2c_msg is left untouched */
	uint8_t *buf;
	uint32_t msg_len;
	uint8_t errs;
	/* The current message group ends with STOP */
	bool group_has_stop;
	/* A group ended at TC without STOP; the next group issues a repeated START */
	bool bus_held;
#ifdef CONFIG_I2C_GD32_DMA
	struct i2c_gd32_v2_dma_data dma[NUM_OF_DIRECTION];
	bool dma_enabled;
	/* The current group moves its data through DMA */
	bool dma_active;
	/* All DMA blocks of the group are done */
	bool dma_done;
	/* The I2C terminal event (STOP or TC) of the group arrived */
	bool bus_done;
	uint32_t dma_dir;
	uint32_t msg_count;
#endif
};

static inline void i2c_gd32_v2_disable_interrupts(const struct i2c_gd32_v2_config *cfg)
{
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_ERR);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_STPDET);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_TC);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_NACK);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_TI);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_RBNE);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_ADDM);
}

static inline void i2c_gd32_v2_enable_interrupts(const struct i2c_gd32_v2_config *cfg)
{
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_ERR);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_ADDM);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_STPDET);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_TC);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_NACK);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_TI);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_RBNE);
}

static bool i2c_gd32_v2_wait_idle(const struct i2c_gd32_v2_config *cfg)
{
	for (uint32_t us = 0U; us < I2C_GD32_V2_IDLE_TIMEOUT_US; us++) {
		if (!(I2C_V2_STAT(cfg->reg) & I2C_V2_STAT_I2CBSY)) {
			return true;
		}
		k_busy_wait(1);
	}

	return !(I2C_V2_STAT(cfg->reg) & I2C_V2_STAT_I2CBSY);
}

#ifdef CONFIG_I2C_GD32_DMA
static void i2c_gd32_v2_dma_callback(const struct device *dma_dev, void *arg, uint32_t channel,
				     int status);

static inline void i2c_gd32_v2_enable_dma_interrupts(const struct i2c_gd32_v2_config *cfg)
{
	/* Data moves through DMA; TC/STPDET confirm the result on the bus */
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_ERR);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_NACK);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_STPDET);
	i2c_v2_interrupt_enable(cfg->reg, I2C_V2_INT_TC);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_TI);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_RBNE);
	i2c_v2_interrupt_disable(cfg->reg, I2C_V2_INT_ADDM);
}

static bool i2c_gd32_v2_dma_enabled(const struct device *dev)
{
	const struct i2c_gd32_v2_config *cfg = dev->config;

	return (cfg->dma[TX].dev != NULL) && (cfg->dma[RX].dev != NULL);
}

static size_t i2c_gd32_v2_dma_enabled_num(const struct device *dev)
{
	return i2c_gd32_v2_dma_enabled(dev) ? 2 : 0;
}

static bool i2c_gd32_v2_use_dma(const struct device *dev)
{
	struct i2c_gd32_v2_data *data = dev->data;

	/* RELOAD needs a TCR service per segment, which the DMA path does not do */
	return data->dma_enabled && (data->xfer_len >= CONFIG_I2C_GD32_DMA_THRESHOLD) &&
	       (data->xfer_len <= I2C_GD32_V2_MAX_SEG) && i2c_gd32_v2_dma_enabled(dev);
}

static int i2c_gd32_v2_dma_setup(const struct device *dev)
{
	const struct i2c_gd32_v2_config *cfg = dev->config;
	struct i2c_gd32_v2_data *data = dev->data;
	const uint32_t dir = data->dma_dir;
	struct dma_config *dma_cfg = &data->dma[dir].config;
	struct dma_block_config *block_cfg = &data->dma[dir].block;
	const struct i2c_gd32_v2_dma_config *dma = &cfg->dma[dir];
	struct dma_status stat;
	int ret;

	ret = dma_get_status(dma->dev, dma->channel, &stat);
	if ((ret == 0) && stat.busy) {
		LOG_ERR("DMA channel %u still busy", dma->channel);
		return -EBUSY;
	}

	memset(dma_cfg, 0, sizeof(struct dma_config));
	memset(block_cfg, 0, sizeof(struct dma_block_config));

	dma_cfg->source_burst_length = 1;
	dma_cfg->dest_burst_length = 1;
	dma_cfg->user_data = (void *)dev;
	dma_cfg->dma_callback = i2c_gd32_v2_dma_callback;
	dma_cfg->block_count = 1U;
	dma_cfg->head_block = block_cfg;
	dma_cfg->dma_slot = dma->slot;
	dma_cfg->channel_priority = GD32_DMA_CONFIG_PRIORITY(dma->config);
	dma_cfg->channel_direction = GD32_DMA_CONFIG_DIRECTION(dma->config);
	dma_cfg->source_data_size = 1;
	dma_cfg->dest_data_size = 1;

	block_cfg->block_size = data->current->len;

	if (dir == TX) {
		block_cfg->dest_address = (uint32_t)&I2C_V2_TDATA(cfg->reg);
		block_cfg->dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		block_cfg->source_address = (uint32_t)data->current->buf;
		block_cfg->source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	} else {
		block_cfg->source_address = (uint32_t)&I2C_V2_RDATA(cfg->reg);
		block_cfg->source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		block_cfg->dest_address = (uint32_t)data->current->buf;
		block_cfg->dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	}

	ret = dma_config(dma->dev, dma->channel, dma_cfg);
	if (ret < 0) {
		LOG_ERR("dma_config %p failed %d", dma->dev, ret);
		return ret;
	}

	ret = dma_start(dma->dev, dma->channel);
	if (ret < 0) {
		LOG_ERR("dma_start %p failed %d", dma->dev, ret);
		return ret;
	}

	return 0;
}

static void i2c_gd32_v2_dma_stop(const struct device *dev)
{
	const struct i2c_gd32_v2_config *cfg = dev->config;

	i2c_v2_dma_disable(cfg->reg, I2C_V2_DMA_TRANSMIT);
	i2c_v2_dma_disable(cfg->reg, I2C_V2_DMA_RECEIVE);

	for (size_t i = 0; i < i2c_gd32_v2_dma_enabled_num(dev); i++) {
		dma_stop(cfg->dma[i].dev, cfg->dma[i].channel);
	}
}

/* Wake the caller only when both the DMA data and the bus result are in */
static void i2c_gd32_v2_dma_try_finish(struct i2c_gd32_v2_data *data)
{
	unsigned int key = irq_lock();

	if (data->dma_done && data->bus_done) {
		k_sem_give(&data->sync_sem);
	}

	irq_unlock(key);
}

static void i2c_gd32_v2_dma_callback(const struct device *dma_dev, void *arg, uint32_t channel,
				     int status)
{
	const struct device *dev = (const struct device *)arg;
	const struct i2c_gd32_v2_config *cfg = dev->config;
	struct i2c_gd32_v2_data *data = dev->data;
	const uint32_t dir = data->dma_dir;

	if ((dma_dev != cfg->dma[dir].dev) || (channel != cfg->dma[dir].channel)) {
		return;
	}

	if (status < 0) {
		LOG_ERR("dma:%p ch:%d callback gets error: %d", dma_dev, channel, status);
		data->errs |= I2C_GD32_V2_ERR_DMA;
		k_sem_give(&data->sync_sem);
		return;
	}

	if (data->errs != 0U) {
		return;
	}

	if (data->msg_count > 1U) {
		data->current++;
		data->msg_count--;
		if (i2c_gd32_v2_dma_setup(dev) < 0) {
			data->errs |= I2C_GD32_V2_ERR_DMA;
			k_sem_give(&data->sync_sem);
		}
		return;
	}

	data->dma_done = true;
	i2c_gd32_v2_dma_try_finish(data);
}
#endif /* CONFIG_I2C_GD32_DMA */

static int i2c_gd32_v2_bus_recovery(const struct device *dev)
{
	const struct i2c_gd32_v2_config *cfg = dev->config;
	struct i2c_gd32_v2_data *data = dev->data;

	i2c_v2_disable(cfg->reg);
	i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_NACK);
	i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_BERR);
	i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_LOSTARB);
	i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_STPDET);
	i2c_v2_enable(cfg->reg);

	data->bus_held = false;

	if (i2c_gd32_v2_wait_idle(cfg)) {
		return 0;
	}

	LOG_ERR("I2C bus recovery failed");
	data->errs |= I2C_GD32_V2_ERR_BUSY;
	return -EBUSY;
}

static inline void i2c_gd32_v2_next_msg(struct i2c_gd32_v2_data *data)
{
	if ((data->xfer_len > 0U) && (data->msg_len == 0U)) {
		data->current++;
		data->buf = data->current->buf;
		data->msg_len = data->current->len;
	}
}

static inline void i2c_gd32_v2_xfer_read(struct i2c_gd32_v2_data *data,
					 const struct i2c_gd32_v2_config *cfg)
{
	data->msg_len--;
	*data->buf++ = (uint8_t)i2c_v2_data_receive(cfg->reg);
	i2c_gd32_v2_next_msg(data);
}

static inline void i2c_gd32_v2_xfer_write(struct i2c_gd32_v2_data *data,
					  const struct i2c_gd32_v2_config *cfg)
{
	data->msg_len--;
	i2c_v2_data_transmit(cfg->reg, *data->buf++);
	i2c_gd32_v2_next_msg(data);
}

static void i2c_gd32_v2_event_isr(const struct device *dev)
{
	struct i2c_gd32_v2_data *data = dev->data;
	const struct i2c_gd32_v2_config *cfg = dev->config;
	uint32_t stat = I2C_V2_STAT(cfg->reg);

	if (stat & I2C_V2_STAT_NACK) {
		i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_NACK);
		data->errs |= I2C_GD32_V2_ERR_AERR;
		/* With AUTOEND the hardware sends STOP after the NACK itself */
		if (!(I2C_V2_CTL1(cfg->reg) & I2C_V2_CTL1_AUTOEND)) {
			i2c_v2_stop_on_bus(cfg->reg);
		}
		i2c_gd32_v2_disable_interrupts(cfg);
		k_sem_give(&data->sync_sem);
		return;
	}

#ifdef CONFIG_I2C_GD32_DMA
	if (data->dma_active) {
		if (stat & I2C_V2_STAT_STPDET) {
			i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_STPDET);
			i2c_v2_automatic_end_disable(cfg->reg);
		} else if (!(stat & I2C_V2_STAT_TC)) {
			return;
		}
		/* TC stays set until the next START/STOP, so mask it */
		i2c_gd32_v2_disable_interrupts(cfg);
		data->bus_done = true;
		i2c_gd32_v2_dma_try_finish(data);
		return;
	}
#endif

	/* Drain RDATA before STOP completes the transfer */
	if ((stat & I2C_V2_STAT_RBNE) && (data->xfer_len > 0U)) {
		data->xfer_len--;
		i2c_gd32_v2_xfer_read(data, cfg);
	}

	if ((stat & I2C_V2_STAT_TI) && (data->xfer_len > 0U)) {
		data->xfer_len--;
		i2c_gd32_v2_xfer_write(data, cfg);
	}

	if (stat & I2C_V2_STAT_STPDET) {
		i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_STPDET);
		i2c_v2_automatic_end_disable(cfg->reg);
		i2c_gd32_v2_disable_interrupts(cfg);
		k_sem_give(&data->sync_sem);
		return;
	}

	if ((stat & I2C_V2_STAT_TC) && (data->xfer_len == 0U)) {
		i2c_gd32_v2_disable_interrupts(cfg);
		k_sem_give(&data->sync_sem);
		return;
	}

	if (stat & I2C_V2_STAT_TCR) {
		uint32_t seg = MIN(data->xfer_len, I2C_GD32_V2_MAX_SEG);

		i2c_v2_transfer_byte_number_config(cfg->reg, (uint8_t)seg);

		if (data->xfer_len <= I2C_GD32_V2_MAX_SEG) {
			i2c_v2_reload_disable(cfg->reg);
			if (data->group_has_stop) {
				i2c_v2_automatic_end_enable(cfg->reg);
			}
		}
	}
}

static void i2c_gd32_v2_error_isr(const struct device *dev)
{
	struct i2c_gd32_v2_data *data = dev->data;
	const struct i2c_gd32_v2_config *cfg = dev->config;
	uint32_t stat = I2C_V2_STAT(cfg->reg);

	if (stat & I2C_V2_STAT_BERR) {
		i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_BERR);
		data->errs |= I2C_GD32_V2_ERR_BERR;
	}

	if (stat & I2C_V2_STAT_LOSTARB) {
		i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_LOSTARB);
		data->errs |= I2C_GD32_V2_ERR_LARB;
	}

	if (data->errs != 0U) {
		i2c_v2_stop_on_bus(cfg->reg);
		k_sem_give(&data->sync_sem);
	}
}

static void i2c_gd32_v2_log_err(struct i2c_gd32_v2_data *data)
{
	if (data->errs & I2C_GD32_V2_ERR_BERR) {
		LOG_ERR("Bus error");
	}

	if (data->errs & I2C_GD32_V2_ERR_LARB) {
		LOG_ERR("Arbitration lost");
	}

	if (data->errs & I2C_GD32_V2_ERR_AERR) {
		LOG_DBG("No ACK received");
	}

	if (data->errs & I2C_GD32_V2_ERR_DMA) {
		LOG_ERR("DMA transfer error");
	}

	if (data->errs & I2C_GD32_V2_ERR_BUSY) {
		LOG_ERR("I2C bus busy");
	}

	if (data->errs & I2C_GD32_V2_ERR_TIMEOUT) {
		LOG_ERR("I2C transfer timeout");
	}
}

static int i2c_gd32_v2_xfer_begin(const struct device *dev, bool use_dma)
{
	struct i2c_gd32_v2_data *data = dev->data;
	const struct i2c_gd32_v2_config *cfg = dev->config;
	bool addr10 = data->addr10;
	uint32_t total = data->xfer_len;
	uint32_t address;
	uint32_t direction;

	k_sem_reset(&data->sync_sem);
	data->errs = 0U;

	/* A held bus belongs to this controller: continue with a repeated START */
	if (!data->bus_held && !i2c_gd32_v2_wait_idle(cfg)) {
		LOG_WRN("I2C bus stuck, attempting recovery");
		if (i2c_gd32_v2_bus_recovery(dev) < 0) {
			return -EBUSY;
		}
	}

	i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_NACK);
	i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_BERR);
	i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_LOSTARB);
	i2c_v2_flag_clear(cfg->reg, I2C_V2_FLAG_STPDET);

	if (addr10) {
		i2c_v2_address10_enable(cfg->reg);
	} else {
		i2c_v2_address10_disable(cfg->reg);
	}

	if (total > I2C_GD32_V2_MAX_SEG) {
		i2c_v2_reload_enable(cfg->reg);
		i2c_v2_automatic_end_disable(cfg->reg);
	} else if (data->group_has_stop) {
		i2c_v2_automatic_end_enable(cfg->reg);
		i2c_v2_reload_disable(cfg->reg);
	} else {
		/* No STOP: the next message issues a repeated START */
		i2c_v2_automatic_end_disable(cfg->reg);
		i2c_v2_reload_disable(cfg->reg);
	}

	i2c_v2_transfer_byte_number_config(cfg->reg, (uint8_t)MIN(total, I2C_GD32_V2_MAX_SEG));

	address = addr10 ? data->addr : ((uint32_t)data->addr << 1);
	direction = (data->current->flags & I2C_MSG_READ) ? I2C_V2_MASTER_RECEIVE
							  : I2C_V2_MASTER_TRANSMIT;
	i2c_v2_master_addressing(cfg->reg, address, direction);

	/* START first: it clears a TC left over from a held bus */
	i2c_v2_start_on_bus(cfg->reg);

#ifdef CONFIG_I2C_GD32_DMA
	data->dma_active = use_dma;
	if (use_dma) {
		i2c_gd32_v2_enable_dma_interrupts(cfg);
		return 0;
	}
#else
	ARG_UNUSED(use_dma);
#endif

	i2c_gd32_v2_enable_interrupts(cfg);

	return 0;
}

static int i2c_gd32_v2_xfer_end(const struct device *dev)
{
	struct i2c_gd32_v2_data *data = dev->data;
	const struct i2c_gd32_v2_config *cfg = dev->config;

	i2c_gd32_v2_disable_interrupts(cfg);

#ifdef CONFIG_I2C_GD32_DMA
	data->dma_active = false;
#endif

	if ((data->errs == 0U) && !data->group_has_stop) {
		/* TC holds SCL low until the next group issues a repeated START */
		data->bus_held = true;
		return 0;
	}

	if (data->errs & (I2C_GD32_V2_ERR_TIMEOUT | I2C_GD32_V2_ERR_DMA)) {
		/* The transfer stalled after START: abort it, never replay it */
		i2c_v2_stop_on_bus(cfg->reg);
	}

	if (!i2c_gd32_v2_wait_idle(cfg)) {
		LOG_WRN("STOP did not complete, resetting the controller");
		data->errs |= I2C_GD32_V2_ERR_BUSY;
		(void)i2c_gd32_v2_bus_recovery(dev);
	}

	data->bus_held = false;

	i2c_v2_address10_disable(cfg->reg);
	i2c_v2_address10_header_disable(cfg->reg);

	if (data->errs & I2C_GD32_V2_ERR_TIMEOUT) {
		return -ETIMEDOUT;
	}

	return (data->errs != 0U) ? -EIO : 0;
}

static k_timeout_t i2c_gd32_v2_pio_timeout(const struct i2c_gd32_v2_data *data)
{
	/* About 9 bit times per byte, plus the address byte */
	uint64_t bus_ms =
		DIV_ROUND_UP(((uint64_t)data->xfer_len + 1U) * 9U * MSEC_PER_SEC, data->bitrate_hz);

	return K_MSEC(I2C_GD32_V2_PIO_TIMEOUT_MS + bus_ms);
}

static int i2c_gd32_v2_msg_xfer(const struct device *dev)
{
	struct i2c_gd32_v2_data *data = dev->data;
	k_timeout_t timeout = i2c_gd32_v2_pio_timeout(data);
	bool use_dma = false;
	int ret;

#ifdef CONFIG_I2C_GD32_DMA
	if (i2c_gd32_v2_use_dma(dev)) {
		const struct i2c_gd32_v2_config *cfg = dev->config;
		bool rd = (data->current->flags & I2C_MSG_READ) != 0U;
		uint32_t dma_req = rd ? I2C_V2_DMA_RECEIVE : I2C_V2_DMA_TRANSMIT;

		data->dma_dir = rd ? RX : TX;
		data->dma_done = false;
		data->bus_done = false;

		i2c_v2_dma_enable(cfg->reg, dma_req);
		if (i2c_gd32_v2_dma_setup(dev) == 0) {
			use_dma = true;
			timeout = K_MSEC(CONFIG_I2C_GD32_DMA_TIMEOUT);
		} else {
			/* Nothing is on the bus yet, so PIO can take over safely */
			LOG_WRN("DMA start failed, falling back to PIO mode");
			i2c_gd32_v2_dma_stop(dev);
		}
	}
#endif

	ret = i2c_gd32_v2_xfer_begin(dev, use_dma);
	if ((ret == 0) && (k_sem_take(&data->sync_sem, timeout) < 0)) {
		data->errs |= I2C_GD32_V2_ERR_TIMEOUT;
	}

#ifdef CONFIG_I2C_GD32_DMA
	if (use_dma) {
		i2c_gd32_v2_dma_stop(dev);
	}
#endif

	if (data->errs != 0U) {
		i2c_gd32_v2_log_err(data);
	}

	return i2c_gd32_v2_xfer_end(dev);
}

static int i2c_gd32_v2_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
				uint16_t addr)
{
	struct i2c_gd32_v2_data *data = dev->data;
	const struct i2c_gd32_v2_config *cfg = dev->config;
	uint32_t itr;
	int err = 0;

	bool addr10 = (data->dev_config & I2C_ADDR_10_BITS) != 0U;

	if (num_msgs == 0U) {
		return 0;
	}

	for (uint32_t i = 0U; i < num_msgs; i++) {
		struct i2c_msg *current = &msgs[i];

		if (current->flags & I2C_MSG_ADDR_10_BITS) {
			addr10 = true;
		}

		if (i + 1U < num_msgs) {
			struct i2c_msg *next = current + 1;

			/* A direction change needs an explicit RESTART on the second message */
			if ((current->flags & I2C_MSG_RW_MASK) != (next->flags & I2C_MSG_RW_MASK) &&
			    ((next->flags & I2C_MSG_RESTART) == 0U)) {
				return -EINVAL;
			}

			/* Only the last message may carry STOP */
			if (current->flags & I2C_MSG_STOP) {
				return -EINVAL;
			}
		}

		if (current->buf == NULL) {
			return -EINVAL;
		}

		/* Zero length is only valid as a single address-only probe */
		if ((current->len == 0U) &&
		    ((num_msgs != 1U) || ((current->flags & I2C_MSG_STOP) == 0U))) {
			return -EINVAL;
		}
	}

	/* First message flags implicitly contain I2C_MSG_RESTART flag. */
	msgs[0].flags |= I2C_MSG_RESTART;

	k_sem_take(&data->bus_mutex, K_FOREVER);

	i2c_v2_enable(cfg->reg);
	data->bus_held = false;

	data->addr10 = addr10;
	data->addr = addr & (addr10 ? BIT_MASK(10) : BIT_MASK(7));

	for (uint32_t i = 0U; i < num_msgs; i = itr) {
		data->current = &msgs[i];
		data->buf = msgs[i].buf;
		data->msg_len = msgs[i].len;
		data->xfer_len = msgs[i].len;
#ifdef CONFIG_I2C_GD32_DMA
		data->msg_count = 1;
#endif

		for (itr = i + 1U; itr < num_msgs; itr++) {
			if ((data->current->flags & I2C_MSG_RW_MASK) !=
			    (msgs[itr].flags & I2C_MSG_RW_MASK)) {
				break;
			}
			data->xfer_len += msgs[itr].len;
#ifdef CONFIG_I2C_GD32_DMA
			data->msg_count++;
#endif
		}

		/* Grouped same-direction messages end with the STOP of the last one */
		data->group_has_stop = (msgs[itr - 1U].flags & I2C_MSG_STOP) != 0U;

		err = i2c_gd32_v2_msg_xfer(dev);
		if (err < 0) {
			break;
		}
	}

	if (data->bus_held) {
		/* The last message had no STOP: release the bus anyway */
		i2c_v2_stop_on_bus(cfg->reg);
		(void)i2c_gd32_v2_wait_idle(cfg);
		data->bus_held = false;
	}

	i2c_v2_disable(cfg->reg);

	k_sem_give(&data->bus_mutex);

	return err;
}

static uint32_t i2c_gd32_v2_ns_to_cycles(uint32_t ns, uint32_t clk_hz)
{
	return (uint32_t)DIV_ROUND_UP((uint64_t)ns * clk_hz, NSEC_PER_SEC);
}

/*
 * Derive TIMING (PSC/SCLDELY/SDADELY) and SCLH/SCLL from the I2C kernel clock.
 * Timing limits follow the I2C specification (Standard/Fast mode).
 */
static int i2c_gd32_v2_configure(const struct device *dev, uint32_t dev_config)
{
	struct i2c_gd32_v2_data *data = dev->data;
	const struct i2c_gd32_v2_config *cfg = dev->config;
	uint32_t pclk;
	uint32_t bitrate_hz;
	uint32_t ip_target_hz;
	uint32_t psc;
	uint32_t ip_clk, total, sclh, scll, extra;
	uint32_t tlow_ns, thigh_ns, tr_ns, tf_ns, tsu_dat_ns, tvd_dat_ns;
	uint32_t ker_ns, sda_min_ns, sda_max_ns;
	uint32_t scl_dely, sda_dely, sda_max;
	int err = 0;

	switch (I2C_SPEED_GET(dev_config)) {
	case I2C_SPEED_STANDARD:
		bitrate_hz = I2C_BITRATE_STANDARD;
		ip_target_hz = 4000000U;
		tlow_ns = 4700U;
		thigh_ns = 4000U;
		tr_ns = 1000U;
		tf_ns = 300U;
		tsu_dat_ns = 250U;
		tvd_dat_ns = 3450U;
		break;
	case I2C_SPEED_FAST:
		bitrate_hz = I2C_BITRATE_FAST;
		ip_target_hz = 8000000U;
		tlow_ns = 1300U;
		thigh_ns = 600U;
		tr_ns = 300U;
		tf_ns = 300U;
		tsu_dat_ns = 100U;
		tvd_dat_ns = 900U;
		break;
	default:
		/* Fast-mode Plus needs per-series pad (FMP) setup that is not wired up yet */
		LOG_ERR("Unsupported I2C speed %u", I2C_SPEED_GET(dev_config));
		return -ENOTSUP;
	}

	k_sem_take(&data->bus_mutex, K_FOREVER);

	err = clock_control_get_rate(GD32_CLOCK_CONTROLLER, (clock_control_subsys_t)&cfg->clkid,
				     &pclk);
	if ((err < 0) || (pclk == 0U)) {
		err = (err < 0) ? err : -EIO;
		goto out;
	}

	ker_ns = DIV_ROUND_UP(NSEC_PER_SEC, pclk);

	/*
	 * tSDADELY = SDADELY * tPRESC, with the analog filter (50..260 ns) and
	 * DNF = 0: tf - 50 - 3 * tI2CCLK <= tSDADELY <= tVD,DAT - tr - 260 - 4 * tI2CCLK
	 */
	sda_min_ns = (tf_ns > 50U + 3U * ker_ns) ? (tf_ns - 50U - 3U * ker_ns) : 0U;
	sda_max_ns = (tvd_dat_ns > tr_ns + 260U + 4U * ker_ns)
			     ? (tvd_dat_ns - tr_ns - 260U - 4U * ker_ns)
			     : 0U;

	/* Lower PSC (finer tPRESC) until SDADELY, SCLDELY and SCLL+SCLH all fit */
	for (psc = MIN(DIV_ROUND_UP(pclk, ip_target_hz), 16U) - 1U;; psc--) {
		ip_clk = pclk / (psc + 1U);
		sda_dely = i2c_gd32_v2_ns_to_cycles(sda_min_ns, ip_clk);
		sda_max = (uint32_t)(((uint64_t)sda_max_ns * ip_clk) / NSEC_PER_SEC);
		scl_dely = i2c_gd32_v2_ns_to_cycles(tr_ns + tsu_dat_ns, ip_clk);

		if ((sda_dely <= MIN(sda_max, 15U)) && (scl_dely <= 16U) &&
		    ((ip_clk / bitrate_hz) <= 512U)) {
			break;
		}

		if (psc == 0U) {
			LOG_ERR("No valid timing for %u Hz from a %u Hz kernel clock", bitrate_hz,
				pclk);
			err = -ENOTSUP;
			goto out;
		}
	}

	scl_dely = MAX(scl_dely, 1U) - 1U;

	/* SCLL/SCLH count (SCLx + 1) prescaled ip_clk cycles */
	total = CLAMP(ip_clk / bitrate_hz, 2U, 512U);
	scll = i2c_gd32_v2_ns_to_cycles(tlow_ns, ip_clk);
	sclh = i2c_gd32_v2_ns_to_cycles(thigh_ns, ip_clk);
	if (total > scll + sclh) {
		extra = total - scll - sclh;
		scll += extra / 2U;
		sclh += extra - extra / 2U;
	}
	scll = CLAMP(scll, 1U, 256U) - 1U;
	sclh = CLAMP(sclh, 1U, 256U) - 1U;

	i2c_v2_disable(cfg->reg);
	i2c_v2_timing_config(cfg->reg, psc, scl_dely, sda_dely);
	i2c_v2_master_clock_config(cfg->reg, sclh, scll);

	i2c_v2_enable(cfg->reg);
	data->dev_config = dev_config;
	data->bitrate_hz = bitrate_hz;

out:
	k_sem_give(&data->bus_mutex);

	return err;
}

/* Resets the controller only; a target holding SDA low needs a GPIO bus clear */
static int i2c_gd32_v2_recover_bus(const struct device *dev)
{
	struct i2c_gd32_v2_data *data = dev->data;
	int ret;

	k_sem_take(&data->bus_mutex, K_FOREVER);
	ret = i2c_gd32_v2_bus_recovery(dev);
	k_sem_give(&data->bus_mutex);

	return ret;
}

static DEVICE_API(i2c, i2c_gd32_v2_driver_api) = {
	.configure = i2c_gd32_v2_configure,
	.transfer = i2c_gd32_v2_transfer,
	.recover_bus = i2c_gd32_v2_recover_bus,
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
};

static int i2c_gd32_v2_init(const struct device *dev)
{
	struct i2c_gd32_v2_data *data = dev->data;
	const struct i2c_gd32_v2_config *cfg = dev->config;
	int err;

	err = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (err < 0) {
		return err;
	}

	k_sem_init(&data->bus_mutex, 1, 1);
	k_sem_init(&data->sync_sem, 0, K_SEM_MAX_LIMIT);

	(void)clock_control_on(GD32_CLOCK_CONTROLLER, (clock_control_subsys_t)&cfg->clkid);

	(void)reset_line_toggle_dt(&cfg->reset);

	cfg->irq_cfg_func();

	err = i2c_gd32_v2_configure(dev, I2C_MODE_CONTROLLER | i2c_map_dt_bitrate(cfg->bitrate));
	if (err < 0) {
		LOG_ERR("Failed to configure I2C (%d)", err);
		return err;
	}

#ifdef CONFIG_I2C_GD32_DMA
	size_t requested = 0;

	if ((cfg->dma[RX].dev && !cfg->dma[TX].dev) || (cfg->dma[TX].dev && !cfg->dma[RX].dev)) {
		LOG_ERR("DMA must be enabled for both TX and RX channels");
		return -ENODEV;
	}

	for (size_t i = 0; i < i2c_gd32_v2_dma_enabled_num(dev); i++) {
		uint32_t ch_filter;

		if (!device_is_ready(cfg->dma[i].dev)) {
			LOG_ERR("DMA %s not ready", cfg->dma[i].dev->name);
			err = -ENODEV;
			goto release;
		}

		ch_filter = BIT(cfg->dma[i].channel);
		err = dma_request_channel(cfg->dma[i].dev, &ch_filter);
		if (err < 0) {
			LOG_ERR("dma_request_channel failed %d", err);
			goto release;
		}
		requested++;
	}

	data->dma_enabled = true;

	return 0;

release:
	for (size_t i = 0; i < requested; i++) {
		dma_release_channel(cfg->dma[i].dev, cfg->dma[i].channel);
	}

	return err;
#else
	return 0;
#endif
}

#ifdef CONFIG_I2C_GD32_DMA
/*
 * DMA cells per controller binding:
 * gd,gd32-dma: channel, config
 * gd,gd32-dma-v1: channel, slot, config, fifo_threshold
 */
#define I2C_GD32_V2_DMA_IS_V1(idx, dir)                                                            \
	DT_NODE_HAS_COMPAT(DT_INST_DMAS_CTLR_BY_NAME(idx, dir), gd_gd32_dma_v1)

#define I2C_GD32_V2_DMA_GET_SLOT(idx, dir)                                                         \
	COND_CODE_1(I2C_GD32_V2_DMA_IS_V1(idx, dir),                                              \
		    (DT_INST_DMAS_CELL_BY_NAME(idx, dir, slot)), (0))

#define I2C_GD32_V2_DMA_GET_FIFO_THRESHOLD(idx, dir)                                               \
	COND_CODE_1(I2C_GD32_V2_DMA_IS_V1(idx, dir),                                               \
		    (DT_INST_DMAS_CELL_BY_NAME(idx, dir, fifo_threshold)), (0))

#define I2C_GD32_V2_DMA_INITIALIZER(idx, dir)                                                      \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(idx, dir)),                         \
		.channel = DT_INST_DMAS_CELL_BY_NAME(idx, dir, channel),                           \
		.slot = I2C_GD32_V2_DMA_GET_SLOT(idx, dir),                                        \
		.config = DT_INST_DMAS_CELL_BY_NAME(idx, dir, config),                             \
		.fifo_threshold = I2C_GD32_V2_DMA_GET_FIFO_THRESHOLD(idx, dir),                    \
	}

#define I2C_GD32_V2_DMA_BY_NAME(idx, dir)                                                          \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(idx, dir), (I2C_GD32_V2_DMA_INITIALIZER(idx, dir)), ({0}))

#define I2C_GD32_V2_DMAS_DECL(idx)                                                                 \
	{I2C_GD32_V2_DMA_BY_NAME(idx, rx), I2C_GD32_V2_DMA_BY_NAME(idx, tx)}
#endif /* CONFIG_I2C_GD32_DMA */

#define I2C_GD32_V2_DMA_CFG(n) IF_ENABLED(CONFIG_I2C_GD32_DMA, (.dma = I2C_GD32_V2_DMAS_DECL(n),))

#define I2C_GD32_V2_INIT(inst)                                                                     \
	BUILD_ASSERT((DT_INST_PROP_OR(inst, clock_frequency, I2C_BITRATE_STANDARD) ==              \
		      I2C_BITRATE_STANDARD) ||                                                     \
			     (DT_INST_PROP_OR(inst, clock_frequency, I2C_BITRATE_STANDARD) ==      \
			      I2C_BITRATE_FAST),                                                   \
		     "gd,gd32-i2c-v2 supports clock-frequency 100000 or 400000 only");             \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
	static void i2c_gd32_v2_irq_cfg_func_##inst(void)                                          \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, event, irq),                                 \
			    DT_INST_IRQ_BY_NAME(inst, event, priority), i2c_gd32_v2_event_isr,     \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQ_BY_NAME(inst, event, irq));                                 \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, error, irq),                                 \
			    DT_INST_IRQ_BY_NAME(inst, error, priority), i2c_gd32_v2_error_isr,     \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQ_BY_NAME(inst, error, irq));                                 \
	}                                                                                          \
	static struct i2c_gd32_v2_data i2c_gd32_v2_data_##inst;                                    \
	static const struct i2c_gd32_v2_config i2c_gd32_v2_cfg_##inst = {                          \
		.reg = DT_INST_REG_ADDR(inst),                                                     \
		.bitrate = DT_INST_PROP_OR(inst, clock_frequency, I2C_BITRATE_STANDARD),           \
		.clkid = DT_INST_CLOCKS_CELL(inst, id),                                            \
		.reset = RESET_DT_SPEC_INST_GET(inst),                                             \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.irq_cfg_func = i2c_gd32_v2_irq_cfg_func_##inst,                                   \
		I2C_GD32_V2_DMA_CFG(inst)};                                                        \
	I2C_DEVICE_DT_INST_DEFINE(inst, i2c_gd32_v2_init, NULL, &i2c_gd32_v2_data_##inst,          \
				  &i2c_gd32_v2_cfg_##inst, POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,  \
				  &i2c_gd32_v2_driver_api);

DT_INST_FOREACH_STATUS_OKAY(I2C_GD32_V2_INIT)
