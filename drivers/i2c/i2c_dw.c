/* i2c_dw.c - I2C file for Design Ware */

/*
 * Copyright (c) 2015 Intel Corporation
 * Copyright (c) 2022 Andrei-Edward Popa
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <zephyr/types.h>
#include <stdlib.h>
#include <stdbool.h>

#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/policy.h>
#include <zephyr/irq.h>
#include <string.h>

#if defined(CONFIG_PINCTRL)
#include <zephyr/drivers/pinctrl.h>
#endif
#if defined(CONFIG_RESET)
#include <zephyr/drivers/reset.h>
#endif

#include <errno.h>
#include <zephyr/sys/sys_io.h>

#include <zephyr/sys/util.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/i2c/i2c_dw.h>

#if defined(CONFIG_I2C_DW_LPSS_DMA)
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_intel_lpss.h>
#endif

#ifdef CONFIG_IOAPIC
#include <zephyr/drivers/interrupt_controller/ioapic.h>
#endif

#include "i2c_dw.h"
#include "i2c_dw_registers.h"
#define LOG_LEVEL CONFIG_I2C_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(i2c_dw);

#include "i2c-priv.h"

/*
 * @param dev: DW I2C device instance
 * @param wrapper_dev: Callers device instance
 */
void i2c_dw_register_recover_bus_cb(const struct device *dev, i2c_api_recover_bus_t recover_bus_cb,
				    const struct device *wrapper_dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;

	dw->recover_bus_cb = recover_bus_cb;
	dw->recover_bus_dev = (struct device *)wrapper_dev;
}

void i2c_dw_register_check_bus_cb(const struct device *dev, i2c_api_check_bus_t check_bus_cb,
				  const struct device *wrapper_dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;

	dw->check_bus_cb = check_bus_cb;
	dw->check_bus_dev = wrapper_dev;
}

/* it might call from i2c_transfer api and have already
 * lock the bus, no need to lock bus again here
 */
static int i2c_recovery_bus(const struct device *dev)
{
	int ret = 0;
	struct i2c_dw_dev_config *const dw = dev->data;

	if (dw->recover_bus_cb) {
		/* callback customize recovery function */
		ret = dw->recover_bus_cb(dw->recover_bus_dev);
		if (ret == 0) {
			/* recovery success */
			dw->state = I2C_DW_STATE_READY;
		}
	}
	return ret;
}

static int i2c_check_bus(const struct device *dev)
{
	int ret = 0;
	struct i2c_dw_dev_config *const dw = dev->data;

#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
	if (!dw->need_setup) {
		return 0;
	}
#endif

	if (dw->check_bus_cb) {
		/* callback customize check function */
		ret = dw->check_bus_cb(dw->check_bus_dev);
		if (ret == 0) {
			/* check success */
			dw->state = I2C_DW_STATE_READY;
		}
	}
	return ret;
}

int i2c_dw_recovery_bus(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int ret = 0;
	struct i2c_dw_dev_config *const dw = dev->data;

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	/* lock bus */
	ret = k_sem_take(&dw->bus_sem, K_FOREVER);
	if (ret != 0) {
		pm_device_runtime_put(dev);
		return ret;
	}
	/* do bus recovery */
	ret = i2c_recovery_bus(dev);
	/* unlock bus */
	k_sem_give(&dw->bus_sem);

	pm_device_runtime_put(dev);

	return ret;
}

static int i2c_dw_error_chk(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);
	union ic_interrupt_register intr_stat;
	union ic_txabrt_register ic_txabrt_src;
	/* Cache ic_intr_stat and txabrt_src for processing,
	 * so there is no need to read the register multiple times.
	 */
	intr_stat.raw = read_intr_stat(reg_base);
	ic_txabrt_src.raw = read_txabrt_src(reg_base);
	/* NACK and SDA_STUCK are below TX_Abort */
	if (intr_stat.bits.tx_abrt) {
		/* check 7bit NACK Tx Abort */
		if (ic_txabrt_src.bits.ADDR7BNACK) {
			dw->state |= I2C_DW_NACK;
			LOG_ERR_RATELIMIT("NACK on %s", dev->name);
		}
		/* check SDA stuck low Tx abort, need to do bus recover */
		if (ic_txabrt_src.bits.SDASTUCKLOW) {
			dw->state |= I2C_DW_SDA_STUCK;
			LOG_ERR("SDA Stuck Low on %s", dev->name);
		}
		/* check if user abort the transmit */
		if (ic_txabrt_src.bits.USRABRT) {
			dw->state |= I2C_DW_USER_ABRT;
			LOG_ERR("User Abort on %s", dev->name);
		}
		/* check if user abort the transmit */
		if (ic_txabrt_src.bits.ARBLOST) {
			dw->state |= I2C_DW_USER_ABRT;
			LOG_ERR("ARB lost on %s", dev->name);
		}
		/* TX abrt because STOP */
		if (intr_stat.bits.stop_det) {
			dw->state |= I2C_DW_USER_ABRT;
			LOG_ERR_RATELIMIT("ABR and STOP on %s", dev->name);
		}
	}

	/* check SCL stuck low */
	if (intr_stat.bits.scl_stuck_low) {
		dw->state |= I2C_DW_SCL_STUCK;
		LOG_ERR("SCL Stuck Low on %s", dev->name);
	}
	if (dw->state & I2C_DW_ERR_MASK) {
#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
		dw->need_setup = true;
#endif
		LOG_ERR_RATELIMIT("IO Fail on %s", dev->name);
		return -EIO;
	}
	return 0;
}

#ifdef CONFIG_I2C_DW_LPSS_DMA
void i2c_dw_enable_idma(const struct device *dev, bool enable)
{
	uint32_t reg;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	if (enable) {
		write_dma_cr(DW_IC_DMA_ENABLE, reg_base);
		reg = sys_read32(reg_base + DW_IC_REG_DMA_CR);
	} else {
		reg = read_dma_cr(reg_base);
		reg &= ~DW_IC_DMA_ENABLE;
		write_dma_cr(reg, reg_base);
		reg = sys_read32(reg_base + DW_IC_REG_DMA_CR);
	}
}

void cb_i2c_idma_transfer(const struct device *dma, void *user_data, uint32_t channel, int status)
{
	const struct device *dev = (const struct device *)user_data;
	const struct i2c_dw_rom_config *const rom = dev->config;
	struct i2c_dw_dev_config *const dw = dev->data;

	dma_stop(rom->dma_dev, channel);
	i2c_dw_enable_idma(dev, false);

	if (status) {
		dw->xfr_status = true;
	} else {
		dw->xfr_status = false;
	}
}

void i2c_dw_set_fifo_th(const struct device *dev, uint8_t fifo_depth)
{
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	write_tdlr(fifo_depth, reg_base);
	write_rdlr(fifo_depth - 1, reg_base);
}

inline void *i2c_dw_dr_phy_addr(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;

	return (void *)(dw->phy_addr + DW_IC_REG_DATA_CMD);
}

int32_t i2c_dw_idma_rx_transfer(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	const struct i2c_dw_rom_config *const rom = dev->config;

	struct dma_config dma_cfg = {0};
	struct dma_block_config dma_block_cfg = {0};

	if (!device_is_ready(rom->dma_dev)) {
		LOG_DBG("DMA device is not ready");
		return -ENODEV;
	}

	dma_cfg.dma_slot = 1U;
	dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	dma_cfg.source_data_size = 1U;
	dma_cfg.dest_data_size = 1U;
	dma_cfg.source_burst_length = 1U;
	dma_cfg.dest_burst_length = 1U;
	dma_cfg.dma_callback = cb_i2c_idma_transfer;
	dma_cfg.user_data = (void *)dev;
	dma_cfg.complete_callback_en = 0U;
	dma_cfg.error_callback_dis = 0U;
	dma_cfg.block_count = 1U;
	dma_cfg.head_block = &dma_block_cfg;

	dma_block_cfg.block_size = dw->xfr_len;
	dma_block_cfg.dest_address = (uint64_t)&dw->xfr_buf[0];
	dma_block_cfg.source_address = (uint64_t)i2c_dw_dr_phy_addr(dev);
	dw->xfr_status = false;

	if (dma_config(rom->dma_dev, DMA_INTEL_LPSS_RX_CHAN, &dma_cfg)) {
		LOG_DBG("Error transfer");
		return -EIO;
	}

	if (dma_start(rom->dma_dev, DMA_INTEL_LPSS_RX_CHAN)) {
		LOG_DBG("Error transfer");
		return -EIO;
	}

	i2c_dw_enable_idma(dev, true);
	i2c_dw_set_fifo_th(dev, 1);

	return 0;
}

int32_t i2c_dw_idma_tx_transfer(const struct device *dev, uint64_t data)
{
	const struct i2c_dw_rom_config *const rom = dev->config;
	struct i2c_dw_dev_config *const dw = dev->data;

	struct dma_config dma_cfg = {0};
	struct dma_block_config dma_block_cfg = {0};

	if (!device_is_ready(rom->dma_dev)) {
		LOG_DBG("DMA device is not ready");
		return -ENODEV;
	}

	dma_cfg.dma_slot = 0U;
	dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
	dma_cfg.source_data_size = 1U;
	dma_cfg.dest_data_size = 1U;
	dma_cfg.source_burst_length = 1U;
	dma_cfg.dest_burst_length = 1U;
	dma_cfg.dma_callback = cb_i2c_idma_transfer;
	dma_cfg.user_data = (void *)dev;
	dma_cfg.complete_callback_en = 0U;
	dma_cfg.error_callback_dis = 0U;
	dma_cfg.block_count = 1U;
	dma_cfg.head_block = &dma_block_cfg;

	dma_block_cfg.block_size = 1;
	dma_block_cfg.source_address = (uint64_t)&data;
	dma_block_cfg.dest_address = (uint64_t)i2c_dw_dr_phy_addr(dev);
	dw->xfr_status = false;

	if (dma_config(rom->dma_dev, DMA_INTEL_LPSS_TX_CHAN, &dma_cfg)) {
		LOG_DBG("Error transfer");
		return -EIO;
	}

	if (dma_start(rom->dma_dev, DMA_INTEL_LPSS_TX_CHAN)) {
		LOG_DBG("Error transfer");
		return -EIO;
	}
	i2c_dw_enable_idma(dev, true);
	i2c_dw_set_fifo_th(dev, 1);

	return 0;
}
#endif

static inline void i2c_dw_data_ask(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	uint32_t data;
	int tx_empty;
	int rx_empty;
	int cnt;
	int rx_buffer_depth, tx_buffer_depth;
	union ic_comp_param_1_register ic_comp_param_1;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	/* No more bytes to request, so command queue is no longer needed */
	if (dw->request_bytes == 0U) {
		clear_bit_intr_mask_tx_empty(reg_base);
		return;
	}

	/* Get the FIFO depth that could be from 2 to 256 from HW spec */
	ic_comp_param_1.raw = read_comp_param_1(reg_base);
	rx_buffer_depth = ic_comp_param_1.bits.rx_buffer_depth + 1;
	tx_buffer_depth = ic_comp_param_1.bits.tx_buffer_depth + 1;

	/* How many bytes we can actually ask */
	rx_empty = (rx_buffer_depth - read_rxflr(reg_base)) - dw->rx_pending;

	if (rx_empty < 0) {
		/* RX FIFO expected to be full.
		 * So don't request any bytes, yet.
		 */
		return;
	}

	/* How many empty slots in TX FIFO (as command queue) */
	tx_empty = tx_buffer_depth - read_txflr(reg_base);

	/* Figure out how many bytes we can request */
	cnt = MIN(rx_buffer_depth, dw->request_bytes);
	cnt = min3(tx_empty, rx_empty, cnt);

	while (cnt > 0) {
		/* Tell controller to get another byte */
		data = IC_DATA_CMD_CMD;

		/* Send RESTART if needed */
		if (dw->xfr_flags & I2C_MSG_RESTART) {
			data |= IC_DATA_CMD_RESTART;
			dw->xfr_flags &= ~(I2C_MSG_RESTART);
		}

		/* After receiving the last byte, send STOP if needed */
		if ((dw->xfr_flags & I2C_MSG_STOP) && (dw->request_bytes == 1U)) {
			data |= IC_DATA_CMD_STOP;
		}

#ifdef CONFIG_I2C_TARGET
		clear_bit_intr_mask_tx_empty(reg_base);
#endif /* CONFIG_I2C_TARGET */

		write_cmd_data(data, reg_base);

		if (i2c_dw_error_chk(dev)) {
			return;
		}

		dw->rx_pending++;
		dw->request_bytes--;
		cnt--;
	}
}

static void i2c_dw_data_read(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

#ifdef CONFIG_I2C_DW_LPSS_DMA
	if (test_bit_status_rfne(reg_base) && (dw->xfr_len > 0)) {
		i2c_dw_idma_rx_transfer(dev);
		dw->xfr_len = 0;
		dw->rx_pending = 0;
	}
#else
	while (test_bit_status_rfne(reg_base) && (dw->xfr_len > 0)) {
		dw->xfr_buf[0] = (uint8_t)read_cmd_data(reg_base);

		dw->xfr_buf++;
		dw->xfr_len--;
		dw->rx_pending--;

		if (dw->xfr_len == 0U) {
			break;
		}

		if (i2c_dw_error_chk(dev)) {
			return;
		}
	}
#endif
	/* Nothing to receive anymore */
	if (dw->xfr_len == 0U) {
		dw->state &= ~I2C_DW_CMD_RECV;
		return;
	}
}

static int i2c_dw_data_send(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	uint32_t data = 0U;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	/* Nothing to send anymore, mask the interrupt */
	if (dw->xfr_len == 0U) {
		clear_bit_intr_mask_tx_empty(reg_base);

		dw->state &= ~I2C_DW_CMD_SEND;

		return 0;
	}

	while (test_bit_status_tfnt(reg_base) && (dw->xfr_len > 0)) {
		/* We have something to transmit to a specific host */
		data = dw->xfr_buf[0];

		/* Send RESTART if needed */
		if (dw->xfr_flags & I2C_MSG_RESTART) {
			data |= IC_DATA_CMD_RESTART;
			dw->xfr_flags &= ~(I2C_MSG_RESTART);
		}

		/* Send STOP if needed */
		if ((dw->xfr_len == 1U) && (dw->xfr_flags & I2C_MSG_STOP)) {
			data |= IC_DATA_CMD_STOP;
		}

#ifdef CONFIG_I2C_DW_LPSS_DMA
		i2c_dw_idma_tx_transfer(dev, data);
#else
		write_cmd_data(data, reg_base);
#endif
		dw->xfr_len--;
		dw->xfr_buf++;

		if (test_bit_intr_stat_tx_abrt(reg_base)) {
			return -EIO;
		}

		if (i2c_dw_error_chk(dev)) {
			return -EIO;
		}
	}

	return 0;
}

static inline void i2c_dw_transfer_complete(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	uint32_t value;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	write_intr_mask(DW_DISABLE_ALL_I2C_INT, reg_base);
	value = read_clr_intr(reg_base);
#ifdef CONFIG_I2C_RTS5912
	const struct i2c_dw_rom_config *const rom = dev->config;
	/*
	 * The RTS5912 keeps the NVIC line asserted after the IP-level interrupt
	 * source has been cleared, so the pending bit has to be dropped by hand.
	 * This is a quirk of that SoC, not of the DesignWare IP.
	 */
	k_irq_clear_pending(rom->irqnumber);
#endif
	k_sem_give(&dw->device_sync_sem);
}

#ifdef CONFIG_I2C_TARGET
static inline int i2c_dw_read_byte_non_blocking(const struct device *dev, uint8_t *data);
static inline void i2c_dw_write_byte_non_blocking(const struct device *dev, uint8_t data);
static void i2c_dw_target_read_clear_intr_bits(const struct device *dev,
					       union ic_interrupt_register intr_stat);
#endif

static void i2c_dw_isr(const struct device *port)
{
	DEVICE_DT_INST_ASSUME_ANY(port);

	struct i2c_dw_dev_config *const dw = port->data;
	union ic_interrupt_register intr_stat;
	uint32_t value;
	int ret = 0;
	mm_reg_t reg_base = DEVICE_MMIO_GET(port);

	/* Cache I2C Interrupt Status Register(ic_intr_stat) for processing,
	 * so there is no need to read the register multiple times.
	 */
	intr_stat.raw = read_intr_stat(reg_base);

	/*
	 * Causes of an interrupt:
	 *   - STOP condition is detected
	 *   - Transfer is aborted
	 *   - Transmit FIFO is empty
	 *   - Transmit FIFO has overflowed
	 *   - Receive FIFO is full
	 *   - Receive FIFO has overflowed
	 *   - Received FIFO has underrun
	 *   - Transmit data is required (tx_req)
	 *   - Receive data is available (rx_avail)
	 */

	LOG_DBG("I2C: interrupt received");

	/* Check if we are configured as a controller device */
	if (test_bit_con_master_mode(reg_base)) {
#ifdef CONFIG_I2C_DW_LPSS_DMA
		uint32_t stat = sys_read32(reg_base + IDMA_REG_INTR_STS);

		if (stat & IDMA_TX_RX_CHAN_MASK) {
			const struct i2c_dw_rom_config *const rom = port->config;
			/* Handle the DMA interrupt */
			dma_intel_lpss_isr(rom->dma_dev);
		}
#endif

		/* Bail early if there is any error. */
		if ((DW_INTR_STAT_TX_ABRT | DW_INTR_STAT_TX_OVER | DW_INTR_STAT_RX_OVER |
		     DW_INTR_STAT_RX_UNDER | DW_INTR_STAT_SCL_STUCK_LOW) &
		    intr_stat.raw) {
			dw->state = I2C_DW_CMD_ERROR;
			i2c_dw_error_chk(port);
			value = read_clr_tx_abrt(reg_base);
#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
			dw->need_setup = true;
#endif
			goto done;
		}

		/* Check if the RX FIFO reached threshold */
		if (intr_stat.bits.rx_full) {
			i2c_dw_data_read(port);
		}

#ifdef CONFIG_I2C_TARGET
		/* Check if the TX FIFO is ready for commands.
		 * TX FIFO also serves as command queue where read requests
		 * are written to TX FIFO.
		 */
		if ((dw->xfr_flags & I2C_MSG_RW_MASK) == I2C_MSG_READ) {
			set_bit_intr_mask_tx_empty(reg_base);
		}
#endif /* CONFIG_I2C_TARGET */

		if (intr_stat.bits.tx_empty) {
			if ((dw->xfr_flags & I2C_MSG_RW_MASK) == I2C_MSG_WRITE) {
				ret = i2c_dw_data_send(port);
			} else {
				i2c_dw_data_ask(port);
			}

			/* If STOP is not expected, finish processing this
			 * message if there is nothing left to do anymore.
			 */
			if (((dw->xfr_len == 0U) && !(dw->xfr_flags & I2C_MSG_STOP)) ||
			    (ret != 0)) {
				goto done;
			}
		}

		/* STOP detected: finish processing this message */
		if (intr_stat.bits.stop_det) {
			value = read_clr_stop_det(reg_base);
#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
			dw->need_setup = true;
#endif
			goto done;
		}

	} else {
#ifdef CONFIG_I2C_TARGET
		const struct i2c_target_callbacks *target_cb = dw->target_cfg->callbacks;
		uint32_t target_activity = test_bit_status_activity(reg_base);
		uint8_t data;

		i2c_dw_target_read_clear_intr_bits(port, intr_stat);

		if (intr_stat.bits.rx_full) {
			if (dw->state != I2C_DW_CMD_SEND) {
				dw->state = I2C_DW_CMD_SEND;
				dw->read_in_progress = false;
				if (target_cb->write_requested) {
					target_cb->write_requested(dw->target_cfg);
				}
			}
			/* FIFO needs to be drained here so we don't miss the next interrupt */
			do {
				if (i2c_dw_read_byte_non_blocking(port, &data) != 0) {
					break;
				}

				if (target_cb->write_received) {
					target_cb->write_received(dw->target_cfg, data);
				}
			} while (test_bit_status_rfne(reg_base));
		}

		if (intr_stat.bits.rd_req) {
			if (target_activity) {
				read_clr_rd_req(reg_base);
				dw->state = I2C_DW_CMD_RECV;

				if (!dw->read_in_progress) {
					if (target_cb->read_requested) {
						target_cb->read_requested(dw->target_cfg, &data);
						i2c_dw_write_byte_non_blocking(port, data);
					}
					dw->read_in_progress = true;
				} else {
					if (target_cb->read_processed) {
						target_cb->read_processed(dw->target_cfg, &data);
						i2c_dw_write_byte_non_blocking(port, data);
					}
				}
			}
		}

		if (intr_stat.bits.stop_det) {
			read_clr_stop_det(reg_base);
			if (target_cb->stop) {
				target_cb->stop(dw->target_cfg);
			}
			dw->state = I2C_DW_STATE_READY;
			dw->read_in_progress = false;
		}
#endif
	}

	return;

done:
	i2c_dw_transfer_complete(port);
}

static int i2c_dw_setup(const struct device *dev, uint16_t target_address)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	uint32_t value;
	union ic_con_register ic_con;
	union ic_tar_register ic_tar;
	union ic_comp_param_1_register ic_comp_param_1;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
	if (!dw->need_setup) {
		/* If target address changed setup is still needed */
		ic_tar.raw = read_tar(reg_base);
		if (ic_tar.bits.ic_tar == target_address) {
			return 0;
		}
	}
#endif

	ic_con.raw = 0U;

	/* Disable the device controller to be able set TAR */
	clear_bit_enable_en(reg_base);

	/* enable bus clear feature */
	ic_con.bits.bus_clear = 1U;
	/* enable tx empty control to fix timing issue */
	ic_con.bits.tx_empty_ctl = 1U;

	/* Disable interrupts */
	write_intr_mask(0, reg_base);

	/* Clear interrupts */
	value = read_clr_intr(reg_base);

	/* Set controller or target mode - (initialization = target) */
	if (I2C_MODE_CONTROLLER & dw->app_config) {
		/*
		 * Make sure to set both the master_mode and slave_disable_bit
		 * to both 0 or both 1
		 */
		LOG_DBG("I2C: host configured as Controller Device");
		ic_con.bits.master_mode = 1U;
		ic_con.bits.slave_disable = 1U;
	} else {
		return -EINVAL;
	}

	ic_con.bits.restart_en = 1U;

	/* Set addressing mode - (initialization = 7 bit) */
	if (I2C_MSG_ADDR_10_BITS & dw->app_config) {
		LOG_DBG("I2C: using 10-bit address");
		ic_con.bits.addr_master_10bit = 1U;
	} else {
		LOG_DBG("I2C: using 7-bit address");
		ic_con.bits.addr_master_10bit = 0U;
	}

	/* Setup the clock frequency and speed mode */
	switch (I2C_SPEED_GET(dw->app_config)) {
	case I2C_SPEED_STANDARD:
		LOG_DBG("I2C: speed set to STANDARD");
		write_ss_scl_lcnt(dw->lcnt, reg_base);
		write_ss_scl_hcnt(dw->hcnt, reg_base);
		ic_con.bits.speed = I2C_DW_SPEED_STANDARD;

		break;
	case I2C_SPEED_FAST:
		__fallthrough;
	case I2C_SPEED_FAST_PLUS:
		LOG_DBG("I2C: speed set to FAST or FAST_PLUS");
		write_fs_scl_lcnt(dw->lcnt, reg_base);
		write_fs_scl_hcnt(dw->hcnt, reg_base);
		ic_con.bits.speed = I2C_DW_SPEED_FAST;

		break;
	case I2C_SPEED_HIGH:
		if (!dw->support_hs_mode) {
			return -EINVAL;
		}

		LOG_DBG("I2C: speed set to HIGH");
		write_hs_scl_lcnt(dw->lcnt, reg_base);
		write_hs_scl_hcnt(dw->hcnt, reg_base);
		ic_con.bits.speed = I2C_DW_SPEED_HIGH;

		break;
	default:
		LOG_DBG("I2C: invalid speed requested");
		return -EINVAL;
	}

	LOG_DBG("I2C: lcnt = %d", dw->lcnt);
	LOG_DBG("I2C: hcnt = %d", dw->hcnt);

	/* Set the IC_CON register */
	write_con(ic_con.raw, reg_base);

	/* Set RX fifo threshold level.
	 * Setting it to zero automatically triggers interrupt
	 * RX_FULL whenever there is data received.
	 *
	 * TODO: extend the threshold for multi-byte RX.
	 */
	write_rx_tl(0, reg_base);

	if (IS_ENABLED(CONFIG_I2C_DW_EMPTYFIFO_HOLD_MASTER_EN)) {
		/* Set TX fifo threshold level.
		 * TX_EMPTY interrupt is triggered only when the
		 * TX FIFO is truly empty. So that we can let
		 * the controller do the transfers for longer period
		 * before we need to fill the FIFO again. This may
		 * cause some pauses during transfers, but this keeps
		 * the device from interrupting often.
		 */
		write_tx_tl(0, reg_base);
	} else {
		ic_comp_param_1.raw = read_comp_param_1(reg_base);
		value = ic_comp_param_1.bits.tx_buffer_depth + 1;
		/* If the DW instance does not support holding SCL low
		 * we must fill the TX FIFO before it becomes empty to avoid
		 * generating a STOP condition during transfers. Set threshold
		 * to 1/4 of the TX FIFO depth.
		 */
		write_tx_tl(value / 4, reg_base);
	}

	ic_tar.raw = read_tar(reg_base);

	if (test_bit_con_master_mode(reg_base)) {
		/* Set address of target */
		ic_tar.bits.ic_tar = target_address;
	} else {
		/* Set target address for device */
		write_sar(target_address, reg_base);
	}

	/* If I2C_DYNAMIC_TAR_UPDATE configuration parameter is set to Yes (1),
	 * the ic_10bitaddr_master bit in ic_tar register would control whether
	 * the DW_apb_i2c starts its transfers in 7-bit or 10-bit addressing mode.
	 */
	if (I2C_MSG_ADDR_10_BITS & dw->app_config) {
		ic_tar.bits.ic_10bitaddr_master = 1U;
	} else {
		ic_tar.bits.ic_10bitaddr_master = 0U;
	}
	write_tar(ic_tar.raw, reg_base);

#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
	dw->need_setup = false;
#endif
	return 0;
}

bool i2c_dw_is_busy(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
	/* The application explicitly started a transaction without
	 * a STOP.  Allow the application to continue sending transactions.
	 */
	if (!dw->need_setup) {
		return false;
	}
#endif
	if (test_bit_status_activity(reg_base) || (dw->state & I2C_DW_BUSY)) {
		return true;
	}

	return false;
}

static void i2c_dw_prep_msg(struct i2c_dw_dev_config *dw, struct i2c_msg *cur_msg)
{
	uint8_t pflags;

	/* Workaround for I2C scanner as DW HW does not support 0 byte transfers.*/
	if ((cur_msg->len == 0) && (cur_msg->buf != NULL)) {
		cur_msg->len = 1;
	}

	pflags = dw->xfr_flags;

	dw->xfr_buf = cur_msg->buf;
	dw->xfr_len = cur_msg->len;
	dw->xfr_flags = cur_msg->flags;
	dw->rx_pending = 0U;

	/* Need to RESTART if changing transfer direction */
	if ((pflags & I2C_MSG_RW_MASK) != (dw->xfr_flags & I2C_MSG_RW_MASK)) {
		dw->xfr_flags |= I2C_MSG_RESTART;
	}

	dw->state &= ~(I2C_DW_CMD_SEND | I2C_DW_CMD_RECV);

	if ((dw->xfr_flags & I2C_MSG_RW_MASK) == I2C_MSG_WRITE) {
		dw->state |= I2C_DW_CMD_SEND;
		dw->request_bytes = 0U;
	} else {
		dw->state |= I2C_DW_CMD_RECV;
		dw->request_bytes = dw->xfr_len;
	}
}

static int i2c_dw_run_xfer(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_dw_rom_config *const rom = dev->config;
	struct i2c_dw_dev_config *const dw = dev->data;
	int ret;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);
	uint32_t value = 0;

	/* Enable interrupts to trigger ISR */
	if (test_bit_con_master_mode(reg_base)) {
		/* Enable necessary interrupts */
		write_intr_mask((DW_ENABLE_TX_INT_I2C_CONTROLLER |
				 DW_ENABLE_RX_INT_I2C_CONTROLLER),
				reg_base);
	} else {
		/* Enable necessary interrupts */
		write_intr_mask(DW_ENABLE_TX_INT_I2C_TARGET, reg_base);
	}

	/* Wait for transfer to be done */
	ret = k_sem_take(&dw->device_sync_sem, rom->transfer_timeout);
	if (ret != 0) {
		if (test_bit_con_master_mode(reg_base)) {
			/* Trigger abort and wait for it to complete. */
			set_bit_enable_abort(reg_base);
			(void)k_sem_take(&dw->device_sync_sem, K_MSEC(1));
		}
		write_intr_mask(DW_DISABLE_ALL_I2C_INT, reg_base);
		value = read_clr_intr(reg_base);
		ret = -ETIMEDOUT;
		k_sem_reset(&dw->device_sync_sem);
		return ret;
	}

	if (dw->state & I2C_DW_CMD_ERROR) {
		return -EIO;
	}

	/* Something wrong if there is something left to do */
	if (dw->xfr_len > 0) {
		ret = -EIO;
		return ret;
	}

	if (dw->state & I2C_DW_ERR_MASK) {
		if (dw->state & (I2C_DW_SDA_STUCK | I2C_DW_SCL_STUCK)) {
			ret = -ETIME;
		} else if (dw->state & (I2C_DW_NACK | I2C_DW_CMD_ERROR)) {
			ret = -EIO;
		}
		return ret;
	}

	return 0;
}

static int i2c_dw_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			   uint16_t target_address)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	struct i2c_msg *cur_msg = msgs;
	uint8_t msg_left = num_msgs;
	int ret;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);
	union ic_interrupt_register intr_stat;

	__ASSERT_NO_MSG(msgs);

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	/* semaphore to support I2C_CALLBACK */
	ret = k_sem_take(&dw->bus_sem, K_FOREVER);
	if (ret != 0) {
		pm_device_runtime_put(dev);
		return ret;
	}

	/* check if the state is sda/scl stuck at low state */
	if (dw->state & I2C_DW_STUCK_ERR_MASK) {
		/* try to recovery */
		if (i2c_recovery_bus(dev)) {
			ret = -ETIME;
			goto error;
		}
		/* reset state */
		dw->state = I2C_DW_STATE_READY;
	}

	if (i2c_check_bus(dev)) {
		ret = -ETIME;
		goto error;
	}

	/* First step, check if there is current activity
	 * Skip if last read did not stop
	 */
	if (i2c_dw_is_busy(dev)) {
		ret = -EBUSY;
		goto error;
	}

	dw->state |= I2C_DW_BUSY;

	ret = i2c_dw_setup(dev, target_address);
	if (ret) {
		goto error;
	}

	/* Enable controller */
	set_bit_enable_en(reg_base);

	if (IS_ENABLED(CONFIG_I2C_DW_PM_POLICY_STATE_LOCK)) {
		/*
		 * Prevent the system from suspending during an I2C transaction.
		 * This differs from the pm_device_busy_set() which only prevents
		 * the power management from suspending the I2C driver instance.
		 */
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	}

	/*
	 * While waiting at device_sync_sem, kernel can switch to idle
	 * task which in turn can call pm_system_suspend() hook of Power
	 * Management App (PMA).
	 * pm_device_busy_set() call here, would indicate to PMA that it should
	 * not execute PM policies that would turn off this ip block, causing an
	 * ongoing hw transaction to be left in an inconsistent state.
	 * Note : This is just a sample to show a possible use of the API, it is
	 * up to the driver expert to see, if he actually needs it here, or
	 * somewhere else, or not needed as the driver's suspend()/resume()
	 * can handle everything
	 */
	pm_device_busy_set(dev);

	if (!IS_ENABLED(CONFIG_I2C_DW_EMPTYFIFO_HOLD_MASTER_EN)) {
		/* Prefill the TX FIFO to avoid generating a stop condition
		 * for short transfers.
		 */
		i2c_dw_prep_msg(dw, cur_msg);
		intr_stat.raw = read_rawintr_stat(reg_base);
		while (intr_stat.bits.tx_empty && msg_left > 0) {
			if (dw->xfr_len == 0) {
				i2c_dw_prep_msg(dw, cur_msg);
			}
			if ((dw->xfr_flags & I2C_MSG_RW_MASK) == I2C_MSG_WRITE) {
				ret = i2c_dw_data_send(dev);
				if (ret < 0) {
					goto error;
				}
			} else {
				i2c_dw_data_ask(dev);
			}

			if (intr_stat.bits.rx_full) {
				i2c_dw_data_read(dev);
			}

			if (dw->xfr_len == 0) {
				/* Load next message */
				cur_msg++;
				msg_left--;
			}
			intr_stat.raw = read_rawintr_stat(reg_base);
		}

		if (msg_left == 0) {
			/* Wait for transfer to complete */
			ret = i2c_dw_run_xfer(dev);
		}
	} else {
		/* Reset xfr_len so first message is loaded */
		dw->xfr_len = 0;
	}

	/* Process remaining messages */
	while (msg_left > 0) {
		if (dw->xfr_len == 0) {
			i2c_dw_prep_msg(dw, cur_msg);
		}

		ret = i2c_dw_run_xfer(dev);
		if (ret < 0) {
			break;
		}
		cur_msg++;
		msg_left--;
	}

	pm_device_busy_clear(dev);

	if (IS_ENABLED(CONFIG_I2C_DW_PM_POLICY_STATE_LOCK)) {
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	}
error:
	/* keep error mask for bus recovery */
	dw->state &= I2C_DW_STUCK_ERR_MASK;
	if (dw->i2c_stat_not_ready == I2C_DW_MAGIC_KEY) {
		dw->not_ready_cnt++;
		if (dw->not_ready_cnt >= 3) {
			dw->i2c_stat_not_ready = 0;
			dw->not_ready_cnt = 0;
		}
	} else {
		dw->i2c_stat_not_ready = 0;
		dw->not_ready_cnt = 0;
	}
	k_sem_give(&dw->bus_sem);

	pm_device_runtime_put(dev);
#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
	if (ret != 0) {
		/* Failed/aborted transaction is no longer active, require setup */
		dw->need_setup = true;
	}
#endif

	return ret;
}

static int i2c_dw_configure(const struct device *dev, uint32_t config)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	const struct i2c_dw_rom_config *const rom = dev->config;
	uint32_t lcnt_val = 0U;
	uint32_t hcnt_val = 0U;
	uint32_t value = 0U;
	uint32_t rc = 0U;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	/* Make sure we have a supported speed for the DesignWare model */
	/* and have setup the clock frequency and speed mode */
	switch (I2C_SPEED_GET(config)) {
	case I2C_SPEED_STANDARD:
		lcnt_val = I2C_STD_LCNT + rom->lcnt_offset;
		hcnt_val = I2C_STD_HCNT + rom->hcnt_offset;
		break;
	case I2C_SPEED_FAST:
		lcnt_val = I2C_FS_LCNT + rom->lcnt_offset;
		hcnt_val = I2C_FS_HCNT + rom->hcnt_offset;
		break;
	case I2C_SPEED_FAST_PLUS:
		lcnt_val = I2C_FSP_LCNT + rom->lcnt_offset;
		hcnt_val = I2C_FSP_HCNT + rom->hcnt_offset;
		break;
	case I2C_SPEED_HIGH:
		if (dw->support_hs_mode) {
			lcnt_val = I2C_HS_LCNT + rom->lcnt_offset;
			hcnt_val = I2C_HS_HCNT + rom->hcnt_offset;
		} else {
			rc = -EINVAL;
		}
		break;
	default:
		/* TODO change */
		rc = -EINVAL;
	}

	if (I2C_SPEED_GET(config) == I2C_SPEED_HIGH) {
		/* Ensure minimum HCNT and LCNT register values for High Speed */
		lcnt_val = I2C_ENSURE_MIN_SCL_LCNT(lcnt_val, rom->hs_spk_len);
		hcnt_val = I2C_ENSURE_MIN_SCL_HCNT(hcnt_val, rom->hs_spk_len);
	} else {
		/* Ensure minimum HCNT and LCNT register values for:
		 * Standard, Fast and Fast Plus Speed modes
		 */
		lcnt_val = I2C_ENSURE_MIN_SCL_LCNT(lcnt_val, rom->fs_spk_len);
		hcnt_val = I2C_ENSURE_MIN_SCL_HCNT(hcnt_val, rom->fs_spk_len);
	}
	dw->lcnt = lcnt_val;
	dw->hcnt = hcnt_val;

	if (rc == 0) {
		dw->app_config = config;
	}

	/*
	 * Clear any interrupts currently waiting in the controller
	 */
	value = read_clr_intr(reg_base);

	/*
	 * TEMPORARY HACK - The I2C does not work in any mode other than
	 * Controller currently.  This "hack" forces us to always be configured
	 * for controller mode, until we can verify that Target mode works
	 * correctly.
	 */
	dw->app_config |= I2C_MODE_CONTROLLER;

	return rc;
}

static int i2c_dw_runtime_configure(const struct device *dev, uint32_t config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int ret;

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = i2c_dw_configure(dev, config);

	pm_device_runtime_put(dev);

	return 0;
}

#ifdef CONFIG_I2C_TARGET
static inline int i2c_dw_read_byte_non_blocking(const struct device *dev, uint8_t *data)
{
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	if (!test_bit_status_rfne(reg_base)) { /* Rx FIFO must not be empty */
		LOG_ERR("Rx FIFO is empty");
		return -EIO;
	}

	*data = (uint8_t)read_cmd_data(reg_base);

	return 0;
}

static inline void i2c_dw_write_byte_non_blocking(const struct device *dev, uint8_t data)
{
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	if (!test_bit_status_tfnt(reg_base)) { /* Tx FIFO must not be full */
		LOG_ERR("Tx FIFO is full");
		return;
	}

	write_cmd_data(data, reg_base);
}

static int i2c_dw_set_controller_mode(const struct device *dev)
{
	union ic_comp_param_1_register ic_comp_param_1;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);
	union ic_con_register ic_con;

	clear_bit_enable_en(reg_base);

	ic_con.raw = 0U;
	ic_con.bits.master_mode = 1U;
	ic_con.bits.slave_disable = 1U;
	ic_con.bits.rx_fifo_full = 0U;
	write_con(ic_con.raw, reg_base);

	set_bit_enable_en(reg_base);

	ic_comp_param_1.raw = read_comp_param_1(reg_base);

	write_tx_tl(ic_comp_param_1.bits.tx_buffer_depth + 1, reg_base);
	write_rx_tl(ic_comp_param_1.bits.rx_buffer_depth + 1, reg_base);

	LOG_DBG("I2C: Host registered as Master Device");

	return 0;
}

static int i2c_dw_set_target_mode(const struct device *dev, struct i2c_target_config *cfg)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);
	union ic_con_register ic_con;

	clear_bit_enable_en(reg_base);

	ic_con.raw = read_con(reg_base);

	ic_con.bits.master_mode = 0U;
	ic_con.bits.slave_disable = 0U;

	if (cfg->flags & I2C_TARGET_FLAGS_ADDR_10_BITS) {
		ic_con.bits.addr_slave_10bit = 1;
	} else {
		ic_con.bits.addr_slave_10bit = 0;
	}
	ic_con.bits.rx_fifo_full = 1U;
	ic_con.bits.restart_en = 1U;
	ic_con.bits.stop_det = 1U;
	/* Controller mode clears IC_CON */
	ic_con.bits.smbus_arp_en = dw->smbus_arp ? 1U : 0U;
	ic_con.bits.smbus_persistent_slv_addr_en = dw->smbus_arp_persistent ? 1U : 0U;

	write_con(ic_con.raw, reg_base);
	/* IC_SAR is owned by the ARP engine */
	if (!dw->smbus_arp) {
		write_sar(cfg->address, reg_base);
	}
	write_intr_mask(~DW_INTR_MASK_RESET, reg_base);

	set_bit_enable_en(reg_base);

	write_tx_tl(0, reg_base);
	write_rx_tl(0, reg_base);

	LOG_DBG("I2C: Host registered as Target Device");

	return 0;
}

static int i2c_dw_target_register(const struct device *dev, struct i2c_target_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_dw_dev_config *const dw = dev->data;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);
	int ret;

	if (dw->smbus_arp && (cfg->flags & I2C_TARGET_FLAGS_ADDR_10_BITS)) {
		/* SMBus addresses are 7-bit */
		return -EINVAL;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	dw->read_in_progress = false;
	dw->target_cfg = cfg;
	ret = i2c_dw_set_target_mode(dev, cfg);
	write_intr_mask(DW_INTR_MASK_RX_FULL | DW_INTR_MASK_RD_REQ |
			DW_INTR_MASK_TX_ABRT | DW_INTR_MASK_STOP_DET |
			DW_INTR_MASK_START_DET,
			reg_base);

	return ret;
}

static int i2c_dw_target_unregister(const struct device *dev, struct i2c_target_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_dw_dev_config *const dw = dev->data;
	int ret;

	dw->state = I2C_DW_STATE_READY;
	ret = i2c_dw_set_controller_mode(dev);
	dw->target_cfg = NULL;

	pm_device_runtime_put(dev);

	return ret;
}

/* Call while disabled. SMBUS_ARP_EN reads back 0 without the ARP engine; IC_CON is restored. */
static bool i2c_dw_smbus_arp_supported(mm_reg_t reg_base)
{
	uint32_t saved_con = read_con(reg_base);
	union ic_con_register ic_con;

	ic_con.raw = saved_con;
	ic_con.bits.smbus_arp_en = 1U;
	write_con(ic_con.raw, reg_base);
	ic_con.raw = read_con(reg_base);
	write_con(saved_con, reg_base);

	return ic_con.bits.smbus_arp_en == 1U;
}

int i2c_dw_smbus_arp_enable(const struct device *dev, const struct i2c_dw_smbus_arp_config *cfg)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);
	bool supported;
	bool enabled;

	if ((cfg == NULL) || (cfg->persistent && (cfg->addr > DW_IC_SAR_7BIT_MASK))) {
		return -EINVAL;
	}

	if (dw->target_cfg != NULL) {
		return -EBUSY;
	}

	/* Writable only while disabled */
	enabled = test_bit_enable_sts(reg_base);
	clear_bit_enable_en(reg_base);

	supported = i2c_dw_smbus_arp_supported(reg_base);
	if (supported) {
		/* WORD3 holds UDID bytes 15..12 */
		write_smbus_udid_word3(sys_get_be32(&cfg->udid[0]), reg_base);
		write_smbus_udid_word2(sys_get_be32(&cfg->udid[4]), reg_base);
		write_smbus_udid_word1(sys_get_be32(&cfg->udid[8]), reg_base);
		write_smbus_udid_word0(sys_get_be32(&cfg->udid[12]), reg_base);

		if (cfg->persistent) {
			write_sar(cfg->addr, reg_base);
		}

		/* The ISR does not service SMBus interrupts */
		write_smbus_intr_mask(0U, reg_base);
		write_clr_smbus_intr(DW_IC_SMBUS_INTR_ALL, reg_base);
	}

	if (enabled) {
		set_bit_enable_en(reg_base);
	}

	if (!supported) {
		return -ENOTSUP;
	}

	dw->smbus_arp = true;
	dw->smbus_arp_persistent = cfg->persistent;

	return 0;
}

int i2c_dw_smbus_arp_disable(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;

	if (dw->target_cfg != NULL) {
		return -EBUSY;
	}

	dw->smbus_arp = false;
	dw->smbus_arp_persistent = false;

	return 0;
}

int i2c_dw_smbus_arp_get_addr(const struct device *dev, uint8_t *addr7)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	if (!dw->smbus_arp) {
		return -ENOTSUP;
	}

	if (!test_bit_status_smbus_slave_addr_valid(reg_base)) {
		return -EADDRNOTAVAIL;
	}

	*addr7 = (uint8_t)(read_sar(reg_base) & DW_IC_SAR_7BIT_MASK);

	return 0;
}

static void i2c_dw_target_read_clear_intr_bits(const struct device *dev,
					       union ic_interrupt_register intr_stat)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	/* Use caller's cached intr_stat; do NOT re-read here to
	 * avoid race where new bits set between reads lead to
	 * inconsistent decisions between this function and the ISR.
	 */
	if (intr_stat.bits.tx_abrt) {
		read_clr_tx_abrt(reg_base);
		dw->state = I2C_DW_STATE_READY;
		dw->read_in_progress = false;
	}

	if (intr_stat.bits.rx_under) {
		read_clr_rx_under(reg_base);
		dw->state = I2C_DW_STATE_READY;
		dw->read_in_progress = false;
	}

	if (intr_stat.bits.rx_over) {
		read_clr_rx_over(reg_base);
		dw->state = I2C_DW_STATE_READY;
		dw->read_in_progress = false;
	}

	if (intr_stat.bits.tx_over) {
		read_clr_tx_over(reg_base);
		dw->state = I2C_DW_STATE_READY;
		dw->read_in_progress = false;
	}

	if (intr_stat.bits.rx_done) {
		read_clr_rx_done(reg_base);
		dw->state = I2C_DW_STATE_READY;
		dw->read_in_progress = false;
	}

	if (intr_stat.bits.activity) {
		read_clr_activity(reg_base);
	}

	if (intr_stat.bits.start_det) {
		read_clr_start_det(reg_base);
		dw->state = I2C_DW_STATE_READY;
		dw->read_in_progress = false;
	}

	if (intr_stat.bits.gen_call) {
		read_clr_gen_call(reg_base);
		dw->state = I2C_DW_STATE_READY;
		dw->read_in_progress = false;
	}
}
#endif /* CONFIG_I2C_TARGET */

static int i2c_dw_init_config(const struct device *dev)
{
	const struct i2c_dw_rom_config *const rom = dev->config;
	struct i2c_dw_dev_config *const dw = dev->data;
	union ic_sdahold_register sda_hold;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);
#ifdef CONFIG_I2C_DW_EXTENDED_SUPPORT
	uint32_t sda_timeout = rom->sda_timeout_value * CONFIG_I2C_DW_CLOCK_SPEED * 1000;
	uint32_t scl_timeout = rom->scl_timeout_value * CONFIG_I2C_DW_CLOCK_SPEED * 1000;
#endif

	clear_bit_enable_en(reg_base);

	/* Set up SDAHOLD timing register */
	sda_hold.raw = read_sdahold(reg_base);
	if (rom->sda_hold_tx != SDA_HOLD_INVALID) {
		sda_hold.bits.sdahold_tx = rom->sda_hold_tx;
	}
	if (rom->sda_hold_rx != SDA_HOLD_INVALID) {
		sda_hold.bits.sdahold_rx = rom->sda_hold_rx;
	}
	write_sdahold(sda_hold.raw, reg_base);

	/*
	 * depending on the IP configuration, we may have to disable block mode in
	 * controller mode
	 */
	clear_bit_enable_block(reg_base);

	/* Set spike length */
	write_fs_spklen(rom->fs_spk_len, reg_base);
	write_hs_spklen(rom->hs_spk_len, reg_base);

	dw->app_config = I2C_MODE_CONTROLLER | i2c_map_dt_bitrate(rom->bitrate);

	if (i2c_dw_configure(dev, dw->app_config) != 0) {
		return -EIO;
	}

	dw->state = I2C_DW_STATE_READY;
#if CONFIG_I2C_ALLOW_NO_STOP_TRANSACTIONS
	dw->need_setup = true;
#endif
#ifdef CONFIG_I2C_DW_EXTENDED_SUPPORT
	write_sdatimeout(sda_timeout, reg_base);
	write_scltimeout(scl_timeout, reg_base);
#endif

	return 0;
}

static int i2c_dw_prepare(const struct device *dev)
{
	__maybe_unused const struct i2c_dw_rom_config *const rom = dev->config;
	__maybe_unused int ret;

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
	if (rom->clk_dev != NULL) {
		ret = clock_control_on(rom->clk_dev, rom->clk_id);
		if (ret < 0 && ret != -EALREADY && ret != -ENOSYS) {
			LOG_ERR("Failed to enable the clock");
			return ret;
		}
	}
#endif

#if defined(CONFIG_RESET)
	if (rom->reset.dev) {
		ret = reset_line_toggle_dt(&rom->reset);
		if (ret) {
			return ret;
		}
	}
#endif

#if I2C_DW_PINCTRL_ENABLED
	if (rom->pcfg != NULL) {
		ret = pinctrl_apply_state(rom->pcfg, PINCTRL_STATE_DEFAULT);
		if (ret < 0) {
			return ret;
		}
	}
#endif

	return 0;
}

static int i2c_dw_probe_hw(const struct device *dev)
{
	struct i2c_dw_dev_config *const dw = dev->data;
	union ic_con_register ic_con;
	mm_reg_t reg_base = DEVICE_MMIO_GET(dev);

	if (read_comp_type(reg_base) != I2C_DW_MAGIC_KEY) {
		LOG_DBG("I2C: DesignWare magic key not found, check base "
			"address. Stopping initialization");
		return -EIO;
	}

	/*
	 * Grab the default value on initialization. This should be set to the
	 * IC_MAX_SPEED_MODE in the hardware. If it does support high speed we
	 * can provide support for it.
	 */
	ic_con.raw = read_con(reg_base);
	if (ic_con.bits.speed == I2C_DW_SPEED_HIGH) {
		LOG_DBG("I2C: high speed supported");
		dw->support_hs_mode = true;
	} else {
		LOG_DBG("I2C: high speed NOT supported");
		dw->support_hs_mode = false;
	}

	return 0;
}
static int i2c_dw_turn_on(const struct device *dev)
{
	const struct i2c_dw_rom_config *const rom = dev->config;
	int ret;

	/* Configure clock, optional reset, and pinctrl */
	ret = i2c_dw_prepare(dev);
	if (ret < 0) {
		return ret;
	}

	/* Check if the hardware is supported and set the support_hs_mode flag */
	ret = i2c_dw_probe_hw(dev);
	if (ret < 0) {
		return ret;
	}

	/* Initialize the controller registers */
	ret = i2c_dw_init_config(dev);
	if (ret < 0) {
		return ret;
	}

	/* Configure IRQ*/
	rom->config_func(dev);

	return 0;
}

static int i2c_dw_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	__maybe_unused const struct i2c_dw_rom_config *const rom = dev->config;
	__maybe_unused int ret;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		return i2c_dw_turn_on(dev);
	case PM_DEVICE_ACTION_TURN_OFF:
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
		if (rom->clk_dev != NULL) {
			ret = clock_control_off(rom->clk_dev, rom->clk_id);
			if (ret < 0 && ret != -EALREADY && ret != -ENOSYS) {
				return ret;
			}
		}
#endif
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static DEVICE_API(i2c, funcs) = {
	.configure = i2c_dw_runtime_configure,
	.transfer = i2c_dw_transfer,
#ifdef CONFIG_I2C_TARGET
	.target_register = i2c_dw_target_register,
	.target_unregister = i2c_dw_target_unregister,
#endif /* CONFIG_I2C_TARGET */
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
	.recover_bus = i2c_dw_recovery_bus,
};

static int i2c_dw_initialize(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	__maybe_unused const struct i2c_dw_rom_config *const rom = dev->config;
	struct i2c_dw_dev_config *const dw = dev->data;

#if DT_ANY_INST_ON_BUS_STATUS_OKAY(pcie)
	if (rom->pcie) {
		struct pcie_bar mbar;

		if (rom->pcie->bdf == PCIE_BDF_NONE) {
			return -EINVAL;
		}

		pcie_probe_mbar(rom->pcie->bdf, 0, &mbar);
		pcie_set_cmd(rom->pcie->bdf, PCIE_CONF_CMDSTAT_MEM, true);

		device_map(DEVICE_MMIO_RAM_PTR(dev), mbar.phys_addr, mbar.size, K_MEM_CACHE_NONE);

		pcie_set_cmd(rom->pcie->bdf, PCIE_CONF_CMDSTAT_MASTER, true);

#ifdef CONFIG_I2C_DW_LPSS_DMA
		uintptr_t base;

		base = DEVICE_MMIO_GET(dev) + DMA_INTEL_LPSS_OFFSET;
		dma_intel_lpss_set_base(rom->dma_dev, base);
		dma_intel_lpss_setup(rom->dma_dev);

		/* Assign physical & virtual address to dma instance */
		dw->phy_addr = mbar.phys_addr;
		dw->base_addr = (uintptr_t)(DEVICE_MMIO_GET(dev) + DMA_INTEL_LPSS_OFFSET);
		sys_write32((uint32_t)dw->phy_addr,
			    DEVICE_MMIO_GET(dev) + DMA_INTEL_LPSS_REMAP_LOW);
		sys_write32((uint32_t)(dw->phy_addr >> DMA_INTEL_LPSS_ADDR_RIGHT_SHIFT),
			    DEVICE_MMIO_GET(dev) + DMA_INTEL_LPSS_REMAP_HI);
		LOG_DBG("i2c instance physical addr: [0x%lx], virtual addr: [0x%lx]", dw->phy_addr,
			dw->base_addr);
#endif
	} else
#endif
	{
		DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	}

	k_sem_init(&dw->device_sync_sem, 0, K_SEM_MAX_LIMIT);
	k_sem_init(&dw->bus_sem, 1, 1);

	LOG_DBG("initialize done");

	return pm_device_driver_init(dev, i2c_dw_pm_action);
}

#if I2C_DW_PINCTRL_ENABLED
#define PINCTRL_DW_DEFINE(n)							\
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(n, default),			\
		    (PINCTRL_DT_INST_DEFINE(n)))
#define PINCTRL_DW_CONFIG(n)							\
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(n, default),			\
		    (.pcfg = (void *)PINCTRL_DT_INST_DEV_CONFIG_GET(n),))
#else
#define PINCTRL_DW_DEFINE(n)
#define PINCTRL_DW_CONFIG(n)
#endif

#if defined(CONFIG_RESET)
#define RESET_DW_CONFIG(n)                                                                         \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, resets),                          \
		   (.reset = RESET_DT_SPEC_INST_GET(n),))
#else
#define RESET_DW_CONFIG(n)
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(raspberrypi_pico_i2c)
#define I2C_DW_CLK_ID	clk_id
#else
#define I2C_DW_CLK_ID	clkid
#endif

#define CLOCK_DW_CONFIG(n)                                                                         \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, clocks),                                               \
			(.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                         \
			 .clk_id = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, I2C_DW_CLK_ID),))

#define I2C_DW_INIT_PCIE0(n)
#define I2C_DW_INIT_PCIE1(n) DEVICE_PCIE_INST_INIT(n, pcie),
#define I2C_DW_INIT_PCIE(n)  _CONCAT(I2C_DW_INIT_PCIE, DT_INST_ON_BUS(n, pcie))(n)

#define I2C_DEFINE_PCIE0(n)
#define I2C_DEFINE_PCIE1(n) DEVICE_PCIE_INST_DECLARE(n)
#define I2C_PCIE_DEFINE(n)  _CONCAT(I2C_DEFINE_PCIE, DT_INST_ON_BUS(n, pcie))(n)

#define I2C_DW_IRQ_FLAGS0(n) 0
#define I2C_DW_IRQ_FLAGS1(n) DT_INST_IRQ(n, flags)
#define I2C_DW_IRQ_FLAGS(n)  _CONCAT(I2C_DW_IRQ_FLAGS, DT_INST_IRQ_HAS_CELL(n, flags))(n)

/* not PCI(e) */
#define I2C_DW_IRQ_CONFIG_PCIE0(n)                                                                 \
	static void i2c_config_##n(const struct device *port)                                      \
	{                                                                                          \
		ARG_UNUSED(port);                                                                  \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), i2c_dw_isr,                 \
			    DEVICE_DT_INST_GET(n), I2C_DW_IRQ_FLAGS(n));                           \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}

/* PCI(e) with auto IRQ detection */
#define I2C_DW_IRQ_CONFIG_PCIE1(n)                                                                 \
	static void i2c_config_##n(const struct device *port)                                      \
	{                                                                                          \
		BUILD_ASSERT(DT_INST_IRQN(n) == PCIE_IRQ_DETECT,                                   \
			     "Only runtime IRQ configuration is supported");                       \
		const struct i2c_dw_rom_config *const dev_cfg = port->config;                      \
		unsigned int irq = pcie_alloc_irq(dev_cfg->pcie->bdf);                             \
		if (irq == PCIE_CONF_INTR_IRQ_NONE) {                                              \
			return;                                                                    \
		}                                                                                  \
		pcie_connect_dynamic_irq(dev_cfg->pcie->bdf, irq, DT_INST_IRQ(n, priority),        \
					 (void (*)(const void *))i2c_dw_isr,                       \
					 DEVICE_DT_INST_GET(n), I2C_DW_IRQ_FLAGS(n));              \
		pcie_irq_enable(dev_cfg->pcie->bdf, irq);                                          \
	}

#define I2C_DW_IRQ_CONFIG(n) _CONCAT(I2C_DW_IRQ_CONFIG_PCIE, DT_INST_ON_BUS(n, pcie))(n)

#define I2C_CONFIG_REG_INIT_PCIE0(n) DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),
#define I2C_CONFIG_REG_INIT_PCIE1(n)
#define I2C_CONFIG_REG_INIT(n) _CONCAT(I2C_CONFIG_REG_INIT_PCIE, DT_INST_ON_BUS(n, pcie))(n)

#define I2C_CONFIG_DMA_INIT(n)                                                                     \
	COND_CODE_1(CONFIG_I2C_DW_LPSS_DMA,				\
	(COND_CODE_1(DT_INST_NODE_HAS_PROP(n, dmas),			\
	(.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_IDX(n, 0)),),	\
	())), ())

#ifdef CONFIG_I2C_DW_EXTENDED_SUPPORT
#define TIMEOUT_DW_CONFIG(n)                                                                       \
	.sda_timeout_value = DT_INST_PROP_OR(n, sda_timeout_value, __UINT32_MAX__),                \
	.scl_timeout_value = DT_INST_PROP_OR(n, scl_timeout_value, __UINT32_MAX__),
#else
#define TIMEOUT_DW_CONFIG(n)
#endif

#ifdef CONFIG_I2C_RTS5912
#define IRQN_DW_CONFIG(n) .irqnumber = DT_INST_IRQN(n),
#else
#define IRQN_DW_CONFIG(n)
#endif

/* clang-format off */
#define I2C_DEVICE_INIT_DW(n)                                                                      \
	PINCTRL_DW_DEFINE(n);                                                                      \
	I2C_PCIE_DEFINE(n);                                                                        \
	static void i2c_config_##n(const struct device *port);                                     \
	static const struct i2c_dw_rom_config i2c_config_dw_##n = {                                \
		I2C_CONFIG_REG_INIT(n).config_func = i2c_config_##n,                               \
		.bitrate = DT_INST_PROP(n, clock_frequency),                                       \
		.sda_hold_tx = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, i2c_sda_hold_time_ns),         \
				 (HOLD_TIME_TO_TICKS(DT_INST_PROP(n, i2c_sda_hold_time_ns))),      \
				 (DT_INST_PROP_OR(n, sda_hold_tx, SDA_HOLD_INVALID))),             \
		.sda_hold_rx = DT_INST_PROP_OR(n, sda_hold_rx, SDA_HOLD_INVALID),                  \
		IRQN_DW_CONFIG(n)                                                                  \
		.lcnt_offset = (int16_t)DT_INST_PROP_OR(n, lcnt_offset, 0),                        \
		.hcnt_offset = (int16_t)DT_INST_PROP_OR(n, hcnt_offset, 0),                        \
		.fs_spk_len = MAX((uint8_t)DT_INST_PROP_OR(n, fs_spike_len, 0), DW_IC_SPKLEN_MIN), \
		.hs_spk_len = MAX((uint8_t)DT_INST_PROP_OR(n, hs_spike_len, 0), DW_IC_SPKLEN_MIN), \
		.transfer_timeout = I2C_DT_INST_TRANSFER_TIMEOUT(inst),                            \
		TIMEOUT_DW_CONFIG(n) RESET_DW_CONFIG(n) PINCTRL_DW_CONFIG(n) I2C_DW_INIT_PCIE(n)   \
			I2C_CONFIG_DMA_INIT(n) CLOCK_DW_CONFIG(n)};                                \
	BUILD_ASSERT(DT_INST_PROP_OR(n, sda_hold_tx, 0) <= 0xffff, "Invalid SDA_HOLD_TX value");   \
	BUILD_ASSERT(DT_INST_PROP_OR(n, sda_hold_rx, 0) <= 0xff, "Invalid SDA_HOLD_RX value");     \
	static struct i2c_dw_dev_config i2c_##n##_runtime;                                         \
	PM_DEVICE_DT_INST_DEFINE(n, i2c_dw_pm_action);                                             \
	I2C_DEVICE_DT_INST_DEFINE(n, i2c_dw_initialize, PM_DEVICE_DT_INST_GET(n),                  \
				  &i2c_##n##_runtime, &i2c_config_dw_##n, POST_KERNEL,             \
				  CONFIG_I2C_INIT_PRIORITY, &funcs);                               \
	I2C_DW_IRQ_CONFIG(n)
/* clang-format on */

DT_INST_FOREACH_STATUS_OKAY(I2C_DEVICE_INIT_DW)
