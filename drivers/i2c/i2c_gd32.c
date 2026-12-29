/*
 * Copyright (c) 2021 BrainCo Inc.
 * Copyright (c) 2026 GigaDevice Semiconductor Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT gd_gd32_i2c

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

#include <gd32_i2c.h>

LOG_MODULE_REGISTER(i2c_gd32, CONFIG_I2C_LOG_LEVEL);

#include "i2c-priv.h"

/* Bus error */
#define I2C_GD32_ERR_BERR BIT(0)
/* Arbitration lost */
#define I2C_GD32_ERR_LARB BIT(1)
/* No ACK received */
#define I2C_GD32_ERR_AERR BIT(2)
/* I2C bus busy */
#define I2C_GD32_ERR_BUSY BIT(4)

struct i2c_gd32_config {
	uint32_t reg;
	uint32_t bitrate;
	uint16_t clkid;
	struct reset_dt_spec reset;
	const struct pinctrl_dev_config *pcfg;
	void (*irq_cfg_func)(void);
};

struct i2c_gd32_data {
	struct k_sem bus_mutex;
	struct k_sem sync_sem;
	uint32_t dev_config;
	uint16_t addr1;
	uint16_t addr2;
	uint32_t xfer_len;
	struct i2c_msg *current;
	uint8_t errs;
	bool is_restart;
	/* BTC/RBNE/TBE seen before ADDSEND still belong to the previous message */
	bool addr_done;
};

static inline void i2c_gd32_disable_interrupts(const struct i2c_gd32_config *cfg)
{
	/* Legacy IP: Disable all I2C interrupts */
	i2c_interrupt_disable(cfg->reg, I2C_INT_ERR); /* Error interrupt */
	i2c_interrupt_disable(cfg->reg, I2C_INT_EV);  /* Event interrupt */
	i2c_interrupt_disable(cfg->reg, I2C_INT_BUF); /* Buffer interrupt */
}

static inline void i2c_gd32_enable_interrupts(const struct i2c_gd32_config *cfg)
{
	i2c_interrupt_enable(cfg->reg, I2C_INT_ERR);
	i2c_interrupt_enable(cfg->reg, I2C_INT_EV);
}

static inline void i2c_gd32_xfer_read(struct i2c_gd32_data *data, const struct i2c_gd32_config *cfg)
{
	data->current->len--;
	*data->current->buf = i2c_data_receive(cfg->reg);
	data->current->buf++;
	if ((data->xfer_len > 0U) && (data->current->len == 0U)) {
		data->current++;
	}
}

static inline void i2c_gd32_xfer_write(struct i2c_gd32_data *data,
				       const struct i2c_gd32_config *cfg)
{
	data->current->len--;
	i2c_data_transmit(cfg->reg, *data->current->buf);
	data->current->buf++;

	if ((data->xfer_len > 0U) && (data->current->len == 0U)) {
		data->current++;
	}
}

static void i2c_gd32_handle_rbne(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;

	switch (data->xfer_len) {
	case 0:
		/* Unwanted data received, ignore it. */
		k_sem_give(&data->sync_sem);
		break;
	case 1:
		/* Only one byte remains: read and finish. */
		data->xfer_len--;
		i2c_gd32_xfer_read(data, cfg);
		k_sem_give(&data->sync_sem);
		break;
	case 2:
		__fallthrough;
	case 3:
		i2c_interrupt_disable(cfg->reg, I2C_INT_BUF);
		break;
	default:
		/* More than 3 bytes remaining: read immediately. */
		data->xfer_len--;
		i2c_gd32_xfer_read(data, cfg);
		break;
	}
}

static void i2c_gd32_handle_tbe(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;

	if (data->xfer_len > 0U) {
		data->xfer_len--;
		if (data->xfer_len == 0U) {
			/*
			 * This is the last data to transmit, disable the TBE interrupt.
			 * Use the BTC interrupt to indicate the write data complete state.
			 */
			i2c_interrupt_disable(cfg->reg, I2C_INT_BUF);
		}
		i2c_gd32_xfer_write(data, cfg);

	} else {
		if (data->current->flags & I2C_MSG_STOP) {
			/* Generate STOP for final single byte */
			i2c_stop_on_bus(cfg->reg);
		}
		/* BTC stays set until STOP is on the bus; a re-entry would set STOP again */
		i2c_interrupt_disable(cfg->reg, I2C_INT_EV);
		k_sem_give(&data->sync_sem);
	}
}

static void i2c_gd32_handle_btc(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;

	if (data->current->flags & I2C_MSG_READ) {
		uint32_t counter = 0U;

		switch (data->xfer_len) {
		case 2:
			/* Generate STOP before reading last two bytes (legacy HAL) */
			i2c_stop_on_bus(cfg->reg);

			for (counter = 2U; counter > 0; counter--) {
				data->xfer_len--;
				i2c_gd32_xfer_read(data, cfg);
			}

			k_sem_give(&data->sync_sem);

			break;
		case 3:
			/* Disable ACK (prepare for last two bytes) */
			i2c_ack_config(cfg->reg, I2C_ACK_DISABLE);

			data->xfer_len--;
			i2c_gd32_xfer_read(data, cfg);

			break;
		default:
			i2c_gd32_handle_rbne(dev);
			break;
		}
	} else {
		i2c_gd32_handle_tbe(dev);
	}
}

static void i2c_gd32_handle_addsend(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;

	if ((data->current->flags & I2C_MSG_READ) && (data->xfer_len <= 2U)) {
		/* Disable ACK for 1 or 2 byte reception */
		i2c_ack_config(cfg->reg, I2C_ACK_DISABLE);
	}

	/* Clear ADDSEND bit */
	i2c_flag_clear(cfg->reg, I2C_FLAG_ADDSEND);

	if (data->is_restart) {
		data->is_restart = false;
		data->current->flags &= ~I2C_MSG_RW_MASK;
		data->current->flags |= I2C_MSG_READ;
		/* Enter repeated start condition via HAL */
		i2c_start_on_bus(cfg->reg);
		return;
	}

	data->addr_done = true;

	if ((data->current->flags & I2C_MSG_READ) && (data->xfer_len == 1U)) {
		/* Generate STOP for final single byte */
		i2c_stop_on_bus(cfg->reg);
	}
}

static void i2c_gd32_event_isr(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;
	uint32_t stat;

	stat = I2C_STAT0(cfg->reg);

	if (stat & I2C_STAT0_SBSEND) {
		/* Start bit sent: send address + direction via HAL */
		if (data->current->flags & I2C_MSG_READ) {
			i2c_master_addressing(cfg->reg, (data->addr1 << 1U), I2C_RECEIVER);
			i2c_interrupt_enable(cfg->reg, I2C_INT_BUF);
		} else {
			i2c_master_addressing(cfg->reg, (data->addr1 << 1U), I2C_TRANSMITTER);
		}
	} else if (stat & I2C_STAT0_ADD10SEND) {
		/* Second part of 10-bit address */
		i2c_master_addressing(cfg->reg, data->addr2,
				      (data->current->flags & I2C_MSG_READ) ? I2C_RECEIVER
									    : I2C_TRANSMITTER);
	} else if (stat & I2C_STAT0_ADDSEND) {
		i2c_gd32_handle_addsend(dev);
	}

	/* Data transfer handling for PIO mode */
	if (!data->addr_done) {
		return;
	}

	if (stat & I2C_STAT0_BTC) {
		i2c_gd32_handle_btc(dev);
	} else if (stat & I2C_STAT0_RBNE) {
		i2c_gd32_handle_rbne(dev);
	} else if (stat & I2C_STAT0_TBE) {
		i2c_gd32_handle_tbe(dev);
	}
}

static void i2c_gd32_error_isr(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;
	uint32_t stat;

	stat = I2C_STAT0(cfg->reg);

	if (stat & I2C_STAT0_BERR) {
		/* Clear bus error flag using HAL */
		i2c_flag_clear(cfg->reg, I2C_FLAG_BERR);
		data->errs |= I2C_GD32_ERR_BERR;
	}

	if (stat & I2C_STAT0_LOSTARB) {
		i2c_flag_clear(cfg->reg, I2C_FLAG_LOSTARB);
		data->errs |= I2C_GD32_ERR_LARB;
	}

	if (stat & I2C_STAT0_AERR) {
		i2c_flag_clear(cfg->reg, I2C_FLAG_AERR);
		data->errs |= I2C_GD32_ERR_AERR;
	}

	if (data->errs != 0U) {
		/* Enter stop condition */
		i2c_stop_on_bus(cfg->reg);
		k_sem_give(&data->sync_sem);
	}
}

static void i2c_gd32_log_err(struct i2c_gd32_data *data)
{
	if (data->errs & I2C_GD32_ERR_BERR) {
		LOG_ERR("Bus error");
	}

	if (data->errs & I2C_GD32_ERR_LARB) {
		LOG_ERR("Arbitration lost");
	}

	if (data->errs & I2C_GD32_ERR_AERR) {
		LOG_DBG("No ACK received");
	}

	if (data->errs & I2C_GD32_ERR_BUSY) {
		LOG_ERR("I2C bus busy");
	}
}

static int i2c_gd32_bus_recovery(const struct device *dev)
{
	const struct i2c_gd32_config *cfg = dev->config;
	struct i2c_gd32_data *data = dev->data;

	/* Disable I2C peripheral */
	i2c_disable(cfg->reg);

	/* Software reset - set then clear SRESET bit */
	i2c_software_reset_config(cfg->reg, I2C_SRESET_SET);
	i2c_software_reset_config(cfg->reg, I2C_SRESET_RESET);

	/* Reconfigure I2C clock parameters after reset */
	switch (I2C_SPEED_GET(data->dev_config)) {
	case I2C_SPEED_STANDARD:
		i2c_clock_config(cfg->reg, I2C_BITRATE_STANDARD, I2C_DTCY_2);
		break;
	case I2C_SPEED_FAST:
		i2c_clock_config(cfg->reg, I2C_BITRATE_FAST, I2C_DTCY_16_9);
#ifdef I2C_FMPCFG
		I2C_FMPCFG(cfg->reg) &= ~I2C_FMPCFG_FMPEN;
#endif
		break;
#ifdef I2C_FMPCFG
	case I2C_SPEED_FAST_PLUS:
		i2c_clock_config(cfg->reg, I2C_BITRATE_FAST_PLUS, I2C_DTCY_16_9);
		I2C_FMPCFG(cfg->reg) |= I2C_FMPCFG_FMPEN;
		break;
#endif
	default:
		break;
	}

	/* Re-enable I2C peripheral */
	i2c_enable(cfg->reg);

	/* Check if bus is now free */

	if (!i2c_flag_get(cfg->reg, I2C_FLAG_I2CBSY)) {
		return 0;
	}

	LOG_ERR("I2C bus recovery failed");
	data->errs |= I2C_GD32_ERR_BUSY;
	return -EBUSY;
}

static void i2c_gd32_xfer_begin(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;

	k_sem_reset(&data->sync_sem);

	data->errs = 0U;
	data->is_restart = false;
	data->addr_done = false;
	/* Legacy */
	if ((data->current->flags & I2C_MSG_READ) == 0) {
		/* Wait for bus idle and check for stuck condition */
		uint32_t busy_retry = 10000;

		while (i2c_flag_get(cfg->reg, I2C_FLAG_I2CBSY) && busy_retry--) {
			/* NOP */
		}
		if (i2c_flag_get(cfg->reg, I2C_FLAG_I2CBSY)) {
			LOG_WRN("I2C bus stuck, attempting recovery");
			/* Try bus recovery */
			if (i2c_gd32_bus_recovery(dev) < 0) {
				data->errs |= I2C_GD32_ERR_BUSY;
				k_sem_give(&data->sync_sem);
				return;
			}
		}
	}

	/* Configure as I2C master mode */
	i2c_mode_addr_config(cfg->reg, I2C_I2CMODE_ENABLE, I2C_ADDFORMAT_7BITS, 0);
	i2c_enable(cfg->reg);

	i2c_ack_config(cfg->reg, I2C_ACK_ENABLE);
	if (data->current->flags & I2C_MSG_READ) {
		/* Flush any leftover RXNE/RBNE so stale data does not
		 * leak into or corrupt the next transfer.
		 * Reading DATA while BTC is set would clear BTC and release SCL.
		 */
		if (i2c_flag_get(cfg->reg, I2C_FLAG_RBNE)) {
			i2c_data_receive(cfg->reg);
		}
		if (data->xfer_len == 2U) {
			/* Configure ACK position for 2-byte read */
			i2c_ackpos_config(cfg->reg, I2C_ACKPOS_NEXT);
		}
		if (data->dev_config & I2C_ADDR_10_BITS) {
			data->is_restart = true;
			data->current->flags &= ~I2C_MSG_RW_MASK;
		}
	}
	/* START bounds the stale-BTC window that addr_done filters in the ISR */
	i2c_start_on_bus(cfg->reg);
	i2c_gd32_enable_interrupts(cfg);
	if (data->current->flags & I2C_MSG_WRITE) {
		i2c_interrupt_enable(cfg->reg, I2C_INT_BUF);
	}
}

static int i2c_gd32_xfer_end(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;

	i2c_gd32_disable_interrupts(cfg);

	if ((data->current->flags & I2C_MSG_STOP) || (data->errs != 0U)) {
		uint32_t us = 0U;

		while (i2c_flag_get(cfg->reg, I2C_FLAG_I2CBSY) && (us++ < 10000U)) {
			k_busy_wait(1);
		}
		if (i2c_flag_get(cfg->reg, I2C_FLAG_I2CBSY)) {
			LOG_WRN("I2C bus still busy after STOP");
			data->errs |= I2C_GD32_ERR_BUSY;
		}
	}
	if (data->errs) {
		return -EIO;
	}
	return 0;
}

static int i2c_gd32_msg_read(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;

	/* PIO mode transfer */
	i2c_gd32_xfer_begin(dev);

	k_sem_take(&data->sync_sem, K_FOREVER);

	return i2c_gd32_xfer_end(dev);
}

static int i2c_gd32_msg_write(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;

	/* PIO mode transfer */
	i2c_gd32_xfer_begin(dev);

	k_sem_take(&data->sync_sem, K_FOREVER);

	return i2c_gd32_xfer_end(dev);
}

static int i2c_gd32_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			     uint16_t addr)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;
	struct i2c_msg *current, *next;
	uint8_t itr;
	int err = 0;

	current = msgs;

	/* First message flags implicitly contain I2C_MSG_RESTART flag. */
	current->flags |= I2C_MSG_RESTART;

	for (uint8_t i = 1; i <= num_msgs; i++) {

		if (i < num_msgs) {
			next = current + 1;
			/*
			 * If there have a R/W transfer state change between messages,
			 * An explicit I2C_MSG_RESTART flag is needed for the second message.
			 */
			if ((current->flags & I2C_MSG_RW_MASK) != (next->flags & I2C_MSG_RW_MASK)) {
				if ((next->flags & I2C_MSG_RESTART) == 0U) {
					return -EINVAL;
				}
			}

			/* Only the last message need I2C_MSG_STOP flag to free the Bus. */
			if (current->flags & I2C_MSG_STOP) {
				return -EINVAL;
			}
		}

		if ((current->buf == NULL) || (current->len == 0U)) {
			return -EINVAL;
		}

		current++;
	}

	k_sem_take(&data->bus_mutex, K_FOREVER);

	i2c_enable(cfg->reg);

	if (data->dev_config & I2C_ADDR_10_BITS) {
		data->addr1 = 0xF0 | ((addr & BITS(8, 9)) >> 8U);
		data->addr2 = addr & BITS(0, 7);
	} else {
		data->addr1 = addr & BITS(0, 6);
	}

	for (uint8_t i = 0; i < num_msgs; i = itr) {
		data->current = &msgs[i];
		data->xfer_len = msgs[i].len;

		for (itr = i + 1; itr < num_msgs; itr++) {
			if ((data->current->flags & I2C_MSG_RW_MASK) !=
			    (msgs[itr].flags & I2C_MSG_RW_MASK)) {
				break;
			}
			data->xfer_len += msgs[itr].len;
		}

		/* If we grouped several same-direction msgs, carry STOP flag from the last one */
		if (itr - i > 1) {
			if (msgs[itr - 1].flags & I2C_MSG_STOP) {
				data->current->flags |= I2C_MSG_STOP;
			}
		}

		if (data->current->flags & I2C_MSG_READ) {
			err = i2c_gd32_msg_read(dev);
		} else {
			/* Special handling for EEPROM write operations */
			err = i2c_gd32_msg_write(dev);
		}

		if (err < 0) {

			i2c_gd32_log_err(data);
			break;
		}
	}

	i2c_disable(cfg->reg);

	k_sem_give(&data->bus_mutex);

	return err;
}

static int i2c_gd32_configure(const struct device *dev, uint32_t dev_config)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;
	uint32_t pclk1, freq;
	int err = 0;

	k_sem_take(&data->bus_mutex, K_FOREVER);

	/* Disable legacy peripheral */
	i2c_disable(cfg->reg);

	(void)clock_control_get_rate(GD32_CLOCK_CONTROLLER, (clock_control_subsys_t)&cfg->clkid,
				     &pclk1);

	/* i2c clock frequency (MHz for legacy checks) */
	freq = pclk1 / 1000000U;
	if (freq > I2CCLK_MAX) {
		LOG_ERR("I2C max clock freq %u, current is %u\n", I2CCLK_MAX, freq);
		err = -ENOTSUP;
		goto error;
	}

	switch (I2C_SPEED_GET(dev_config)) {
	case I2C_SPEED_STANDARD:
		if (freq < I2CCLK_MIN) {
			LOG_ERR("I2C standard-mode min clock freq %u, current is %u\n", I2CCLK_MIN,
				freq);
			err = -ENOTSUP;
			goto error;
		}
		/* i2c_clock_config() only ORs into CKCFG */
		I2C_CKCFG(cfg->reg) = 0U;
		i2c_clock_config(cfg->reg, I2C_BITRATE_STANDARD, I2C_DTCY_2);

		break;
	case I2C_SPEED_FAST:
		if (freq < I2CCLK_FM_MIN) {
			LOG_ERR("I2C fast-mode min clock freq %u, current is %u\n", I2CCLK_FM_MIN,
				freq);
			err = -ENOTSUP;
			goto error;
		}

		/* Use HAL function for fast mode clock configuration */
		I2C_CKCFG(cfg->reg) = 0U;
		i2c_clock_config(cfg->reg, I2C_BITRATE_FAST, I2C_DTCY_16_9);

#ifdef I2C_FMPCFG
		/* Disable transfer mode: fast-mode plus */
		I2C_FMPCFG(cfg->reg) &= ~I2C_FMPCFG_FMPEN;
#endif /* I2C_FMPCFG */

		break;
#ifdef I2C_FMPCFG
	case I2C_SPEED_FAST_PLUS:
		if (freq < I2CCLK_FM_PLUS_MIN) {
			LOG_ERR("I2C fast-mode plus min clock freq %u, current is %u\n",
				I2CCLK_FM_PLUS_MIN, freq);
			err = -ENOTSUP;
			goto error;
		}

		/* Use HAL function for fast mode plus clock configuration */
		i2c_clock_config(cfg->reg, I2C_BITRATE_FAST_PLUS, I2C_DTCY_16_9);

		/* Enable transfer mode: fast-mode plus */
		I2C_FMPCFG(cfg->reg) |= I2C_FMPCFG_FMPEN;

		break;
#endif /* I2C_FMPCFG */
	default:
		err = -EINVAL;
		goto error;
	}

	data->dev_config = dev_config;
error:
	k_sem_give(&data->bus_mutex);

	return err;
}

static int i2c_gd32_recover_bus(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	int ret;

	k_sem_take(&data->bus_mutex, K_FOREVER);
	ret = i2c_gd32_bus_recovery(dev);
	k_sem_give(&data->bus_mutex);

	return ret;
}

static DEVICE_API(i2c, i2c_gd32_driver_api) = {
	.configure = i2c_gd32_configure,
	.transfer = i2c_gd32_transfer,
	.recover_bus = i2c_gd32_recover_bus,
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
};

static int i2c_gd32_init(const struct device *dev)
{
	struct i2c_gd32_data *data = dev->data;
	const struct i2c_gd32_config *cfg = dev->config;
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

	(void)i2c_gd32_configure(dev, I2C_MODE_CONTROLLER | i2c_map_dt_bitrate(cfg->bitrate));

	return 0;
}

#define I2C_GD32_INIT(inst)                                                                        \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
	static void i2c_gd32_irq_cfg_func_##inst(void)                                             \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, event, irq),                                 \
			    DT_INST_IRQ_BY_NAME(inst, event, priority), i2c_gd32_event_isr,        \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQ_BY_NAME(inst, event, irq));                                 \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, error, irq),                                 \
			    DT_INST_IRQ_BY_NAME(inst, error, priority), i2c_gd32_error_isr,        \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQ_BY_NAME(inst, error, irq));                                 \
	}                                                                                          \
	static struct i2c_gd32_data i2c_gd32_data_##inst;                                          \
	static const struct i2c_gd32_config i2c_gd32_cfg_##inst = {                                \
		.reg = DT_INST_REG_ADDR(inst),                                                     \
		.bitrate = DT_INST_PROP(inst, clock_frequency),                                    \
		.clkid = DT_INST_CLOCKS_CELL(inst, id),                                            \
		.reset = RESET_DT_SPEC_INST_GET(inst),                                             \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.irq_cfg_func = i2c_gd32_irq_cfg_func_##inst,                                      \
	};                                                                                         \
	I2C_DEVICE_DT_INST_DEFINE(inst, i2c_gd32_init, NULL, &i2c_gd32_data_##inst,                \
				  &i2c_gd32_cfg_##inst, POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,     \
				  &i2c_gd32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(I2C_GD32_INIT)
