/*
 * Copyright (c) 2026 Gail Rojas <gailroco@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_msp432p4xx_i2c

#include <errno.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <soc.h>

#define LOG_LEVEL CONFIG_I2C_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(i2c_msp432p4xx);

#include "i2c-priv.h"

/*
 * CTLW0 base value: I2C mode (MODE=11b), controller, SMCLK source,
 * synchronous, software reset held.  SWRST must be set while writing
 * BRW; clear it after to release the module.
 */
#define CTLW0_I2C_CONTROLLER                         \
	((uint16_t)(EUSCI_B_CTLW0_SWRST            | \
		    EUSCI_B_CTLW0_MODE_3            | \
		    EUSCI_B_CTLW0_MST               | \
		    EUSCI_B_CTLW0_SSEL__SMCLK       | \
		    EUSCI_B_CTLW0_SYNC))

/* Interrupt sources kept enabled at all times (not during a transfer). */
#define IE_BASE                                      \
	((uint16_t)(EUSCI_B_IE_STPIE | EUSCI_B_IE_NACKIE))

enum i2c_msp432p4xx_state {
	I2C_MSP432P4XX_IDLE  = 0,
	I2C_MSP432P4XX_WRITE,
	I2C_MSP432P4XX_READ,
	I2C_MSP432P4XX_ERROR,
};

struct i2c_msp432p4xx_config {
	EUSCI_B_Type *base;
	uint32_t bitrate;
	uint32_t smclk_freq;
	void (*irq_cfg_func)(void);
};

struct i2c_msp432p4xx_data {
	struct k_sem lock;
	struct k_sem transfer_complete;
	volatile enum i2c_msp432p4xx_state state;
	struct i2c_msg msg;
	uint16_t target_addr;
};

static int i2c_msp432p4xx_configure(const struct device *dev,
				     uint32_t dev_config_raw)
{
	const struct i2c_msp432p4xx_config *config = dev->config;
	EUSCI_B_Type *hw = config->base;
	uint32_t bitrate;

	if (!(dev_config_raw & I2C_MODE_CONTROLLER)) {
		return -EINVAL;
	}
	if (dev_config_raw & I2C_ADDR_10_BITS) {
		return -EINVAL;
	}

	switch (I2C_SPEED_GET(dev_config_raw)) {
	case I2C_SPEED_STANDARD:
		bitrate = 100000U;
		break;
	case I2C_SPEED_FAST:
		bitrate = 400000U;
		break;
	default:
		return -EINVAL;
	}

	/*
	 * SWRST must be set when writing BRW (TRM section 24.3.1).
	 * Setting CTLW0 = CTLW0_I2C_CONTROLLER also clears UCBxIE and UCBxIFG,
	 * so both are re-initialised after clearing SWRST.
	 */
	hw->CTLW0 = CTLW0_I2C_CONTROLLER;
	hw->BRW   = (uint16_t)(config->smclk_freq / bitrate);
	hw->CTLW0 &= ~EUSCI_B_CTLW0_SWRST;

	hw->IFG = 0;
	hw->IE  = IE_BASE;

	return 0;
}

static void prime_transfer(const struct device *dev,
			    struct i2c_msg *msg, uint16_t addr)
{
	const struct i2c_msp432p4xx_config *config = dev->config;
	struct i2c_msp432p4xx_data *data = dev->data;
	EUSCI_B_Type *hw = config->base;

	data->msg         = *msg;
	data->target_addr = addr;
	hw->I2CSA         = addr;

	/*
	 * The ISR only clears the flags it handles, so TXIFG0 can still be
	 * set from the previous message.  Clear both data flags so the
	 * first interrupt of this message comes from its own START.
	 */
	hw->IFG &= ~(uint16_t)(EUSCI_B_IFG_TXIFG0 | EUSCI_B_IFG_RXIFG0);

	if ((msg->flags & I2C_MSG_RW_MASK) == I2C_MSG_WRITE) {
		data->state = I2C_MSP432P4XX_WRITE;
		/*
		 * Set TR (transmit) and TXSTT before enabling TXIE0 so the
		 * ISR cannot fire before the address phase begins.  If the
		 * previous message ended without STOP the bus is still active
		 * and TXSTT generates a repeated START instead of a new START.
		 */
		hw->CTLW0 |= EUSCI_B_CTLW0_TR | EUSCI_B_CTLW0_TXSTT;
		hw->IE    |= EUSCI_B_IE_TXIE0;
	} else {
		data->state = I2C_MSP432P4XX_READ;
		/*
		 * Clear TR (receive mode) and set TXSTT (START) atomically.
		 * For single-byte reads, TXSTP must be set before the byte
		 * is fully received so the hardware NACKs it and generates
		 * STOP (TRM section 24.3.5).
		 */
		hw->CTLW0 = (uint16_t)((hw->CTLW0 & ~EUSCI_B_CTLW0_TR) |
					EUSCI_B_CTLW0_TXSTT);
		if (msg->len == 1U) {
			hw->CTLW0 |= EUSCI_B_CTLW0_TXSTP;
		}
		hw->IE |= EUSCI_B_IE_RXIE0;
	}
}

/*
 * Reject read messages the hardware sequence cannot complete:
 * - A zero length read has no byte to NACK, so STOP is never generated
 *   and the controller keeps clocking the bus.
 * - A read without STOP would need the next START requested while its
 *   last byte is still being received, before the next message is
 *   known, so the driver only supports reads that end the transfer.
 */
static int check_msgs(const struct i2c_msg *msgs, uint8_t num_msgs)
{
	for (uint8_t i = 0U; i < num_msgs; i++) {
		if ((msgs[i].flags & I2C_MSG_RW_MASK) != I2C_MSG_READ) {
			continue;
		}
		if (msgs[i].len == 0U) {
			return -EINVAL;
		}
		if ((msgs[i].flags & I2C_MSG_STOP) == 0U) {
			return -ENOTSUP;
		}
	}

	return 0;
}

static int i2c_msp432p4xx_transfer(const struct device *dev,
				    struct i2c_msg *msgs,
				    uint8_t num_msgs,
				    uint16_t addr)
{
	struct i2c_msp432p4xx_data *data = dev->data;
	int retval;

	__ASSERT(msgs != NULL, "msgs must not be NULL");
	__ASSERT(num_msgs > 0U, "num_msgs must be greater than zero");

	retval = check_msgs(msgs, num_msgs);
	if (retval != 0) {
		return retval;
	}

	k_sem_take(&data->lock, K_FOREVER);

	for (int i = 0; i < (int)num_msgs; i++) {
		prime_transfer(dev, msgs, addr);
		k_sem_take(&data->transfer_complete, K_FOREVER);

		if (data->state == I2C_MSP432P4XX_ERROR) {
			retval = -EIO;
			break;
		}
		msgs++;
	}

	k_sem_give(&data->lock);
	return retval;
}

static void isr_handle_write(EUSCI_B_Type *hw,
			      struct i2c_msp432p4xx_data *data)
{
	if (data->msg.len == 0U) {
		/*
		 * Every byte has left TXBUF (or the message has no payload,
		 * an address probe).  This is the point where TI DriverLib
		 * sets TXSTP after the last byte.  Disable TXIE0 first:
		 * TXIFG0 stays set while TXBUF is empty, so leaving TXIE0
		 * enabled would re-enter the ISR in a tight loop.
		 */
		hw->IE &= ~(uint16_t)EUSCI_B_IE_TXIE0;
		if ((data->msg.flags & I2C_MSG_STOP) != 0U) {
			/* Release the bus; STPIFG signals completion. */
			hw->CTLW0 |= EUSCI_B_CTLW0_TXSTP;
		} else {
			/*
			 * No STOP: signal the transfer loop so it can prime
			 * the next message.  prime_transfer() sets TXSTT
			 * while the bus is still held, which generates a
			 * repeated START.
			 */
			k_sem_give(&data->transfer_complete);
		}
		return;
	}

	hw->TXBUF = *data->msg.buf;
	data->msg.buf++;
	data->msg.len--;
}

static void isr_handle_read(EUSCI_B_Type *hw,
			     struct i2c_msp432p4xx_data *data)
{
	if (data->msg.len == 0U) {
		/* Discard unexpected byte; a length underflow would corrupt state. */
		(void)hw->RXBUF;
		return;
	}

	/*
	 * Every read ends with STOP (check_msgs() rejects the others).
	 * When two bytes remain, set TXSTP before reading RXBUF, as TI
	 * DriverLib does, so the hardware NACKs the last byte and then
	 * generates STOP.
	 */
	if (data->msg.len == 2U) {
		hw->CTLW0 |= EUSCI_B_CTLW0_TXSTP;
	}

	*data->msg.buf = (uint8_t)hw->RXBUF;
	data->msg.buf++;
	data->msg.len--;
}

static void i2c_msp432p4xx_isr(const struct device *dev)
{
	const struct i2c_msp432p4xx_config *config = dev->config;
	struct i2c_msp432p4xx_data *data = dev->data;
	EUSCI_B_Type *hw = config->base;
	uint16_t ifg;

	/*
	 * Handle only enabled sources, and clear only what is handled.
	 * TXIFG0 stays set while TXBUF is empty even after TXIE0 is
	 * disabled; reading it unmasked would let it hide STPIFG.
	 */
	ifg = hw->IFG & hw->IE;
	hw->IFG &= ~ifg;

	/*
	 * Each flag is handled on its own so that flags latched together
	 * (NACKIFG with STPIFG, RXIFG0 with STPIFG) are never dropped.
	 */
	if ((ifg & EUSCI_B_IFG_NACKIFG) != 0U) {
		/* Address or data NACK: fail the transfer. */
		data->state = I2C_MSP432P4XX_ERROR;
		hw->IE      = IE_BASE;
		if ((ifg & EUSCI_B_IFG_STPIFG) == 0U) {
			/* Release the bus; STPIFG then signals completion. */
			hw->CTLW0 |= EUSCI_B_CTLW0_TXSTP;
		}
	}

	if (((ifg & EUSCI_B_IFG_TXIFG0) != 0U) &&
	    (data->state == I2C_MSP432P4XX_WRITE)) {
		isr_handle_write(hw, data);
	}

	/*
	 * On the last byte of a read, RXIFG0 and STPIFG can be latched
	 * together.  Drain RXBUF before signalling completion so the
	 * caller never receives a truncated buffer.
	 */
	if (((ifg & EUSCI_B_IFG_RXIFG0) != 0U) &&
	    (data->state == I2C_MSP432P4XX_READ)) {
		isr_handle_read(hw, data);
	}

	if ((ifg & EUSCI_B_IFG_STPIFG) != 0U) {
		/* STOP condition: transfer complete (normal or after NACK). */
		hw->IE = IE_BASE;
		k_sem_give(&data->transfer_complete);
	}
}

static int i2c_msp432p4xx_init(const struct device *dev)
{
	const struct i2c_msp432p4xx_config *config = dev->config;
	struct i2c_msp432p4xx_data *data = dev->data;
	uint32_t bitrate_cfg;
	int err;

	k_sem_init(&data->lock, 1, 1);
	k_sem_init(&data->transfer_complete, 0, 1);
	data->state = I2C_MSP432P4XX_IDLE;

	/*
	 * Configure P1.6 (UCB0SDA) and P1.7 (UCB0SCL) for eUSCI_B0 I2C.
	 * TRM Table 4-1: SEL0=1, SEL1=0 selects the secondary (I2C) function.
	 * No pinctrl driver exists for MSP432P4xx; pin assignment is done here
	 * and is only correct for instance 0 (eUSCI_B0) on the MSP-EXP432P401R
	 * LaunchPad (P1.6=SDA, P1.7=SCL).  A pinctrl driver for this SoC is
	 * required to support other boards or instances.
	 *
	 * Internal pull-ups hold both lines high when the bus is idle.
	 * The ~47 kΩ internal resistors are sufficient for a no-load address
	 * scan; replace them with external 4.7 kΩ resistors to VCC for
	 * production I2C traffic.
	 */
	P1->SEL0 |=  (uint8_t)(BIT(6) | BIT(7));
	P1->SEL1 &= ~(uint8_t)(BIT(6) | BIT(7));
	P1->REN  |=  (uint8_t)(BIT(6) | BIT(7));
	P1->OUT  |=  (uint8_t)(BIT(6) | BIT(7));

	bitrate_cfg = i2c_map_dt_bitrate(config->bitrate);
	err = i2c_msp432p4xx_configure(dev, I2C_MODE_CONTROLLER | bitrate_cfg);
	if (err != 0) {
		return err;
	}

	config->irq_cfg_func();

	return 0;
}

static DEVICE_API(i2c, i2c_msp432p4xx_driver_api) = {
	.configure  = i2c_msp432p4xx_configure,
	.transfer   = i2c_msp432p4xx_transfer,
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
};

#define I2C_MSP432P4XX_INIT(n)						\
	static void i2c_msp432p4xx_irq_cfg_##n(void)			\
	{								\
		IRQ_CONNECT(DT_INST_IRQN(n),				\
			    DT_INST_IRQ(n, priority),			\
			    i2c_msp432p4xx_isr,				\
			    DEVICE_DT_INST_GET(n), 0);			\
		irq_enable(DT_INST_IRQN(n));				\
	}								\
									\
	static const struct i2c_msp432p4xx_config			\
		i2c_msp432p4xx_config_##n = {				\
		.base         = (EUSCI_B_Type *)DT_INST_REG_ADDR(n),	\
		.bitrate      = DT_INST_PROP(n, clock_frequency),	\
		.smclk_freq   = DT_PROP(DT_INST_PHANDLE(n, clocks),	\
					clock_frequency),		\
		.irq_cfg_func = i2c_msp432p4xx_irq_cfg_##n,		\
	};								\
									\
	static struct i2c_msp432p4xx_data i2c_msp432p4xx_data_##n;	\
									\
	I2C_DEVICE_DT_INST_DEFINE(n, i2c_msp432p4xx_init, NULL,	\
				  &i2c_msp432p4xx_data_##n,		\
				  &i2c_msp432p4xx_config_##n,		\
				  POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,\
				  &i2c_msp432p4xx_driver_api);

DT_INST_FOREACH_STATUS_OKAY(I2C_MSP432P4XX_INIT)
