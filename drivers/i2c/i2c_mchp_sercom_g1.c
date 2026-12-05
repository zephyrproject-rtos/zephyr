/*
 * Copyright (c) 2025-2026 Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT microchip_sercom_g1_i2c

#include <soc.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/i2c.h>
#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
#include <zephyr/drivers/dma.h>
#include <mchp_dt_helper.h>
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/mchp_clock_control.h>
#if defined(CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY)
#include <zephyr/drivers/gpio.h>
#include "i2c_bitbang.h"
#endif /* CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY */

LOG_MODULE_REGISTER(i2c_mchp_sercom_g1, CONFIG_I2C_LOG_LEVEL);

#include "i2c-priv.h"

#define I2C_BAUD_MAX          0xFFU

/*
 * Maximum Rise Time (tRISE) with CLOAD = 30 pF for I2C pins
 */
#define I2C_TRISE_BACKUP_MODE_NS    4000U /* Backup pins in backup mode: 4 μs */
#define I2C_TRISE_NORMAL_DRVSTR0_NS 40U   /* Normal mode with DRVSTR=0: 40 ns */
#define I2C_TRISE_NORMAL_DRVSTR1_NS 10U   /* Normal mode with DRVSTR=1: 10 ns */
#define I2C_TRISE_DEFAULT_NS        I2C_TRISE_NORMAL_DRVSTR0_NS

#if CONFIG_I2C_MCHP_TRANSFER_TIMEOUT > 0
#define I2C_TRANSFER_TIMEOUT_MSEC K_MSEC(CONFIG_I2C_MCHP_TRANSFER_TIMEOUT)
#else
#define I2C_TRANSFER_TIMEOUT_MSEC K_FOREVER
#endif /* CONFIG_I2C_MCHP_TRANSFER_TIMEOUT > 0 */
#define I2C_TIMEOUT_US                   1000U
#define I2C_POLL_DELAY_US                2U
#define I2C_CMD_STOP                     0x3U
#define I2C_BUS_STATE_IDLE               0x1U
#define SERCOM_I2CS_SPEED_FAST_MODE_PLUS 0x1U

#define DEV_CFG(dev)  ((const struct i2c_mchp_dev_config *)(dev)->config)
#define DEV_DATA(dev) ((struct i2c_mchp_dev_data *)(dev)->data)
#define DEV_REGS(dev) (DEV_CFG(dev)->regs)
#define I2CM(dev)     (DEV_REGS(dev)->I2CM)
#define I2CS(dev)     (DEV_REGS(dev)->I2CS)

#define MSG_HAS_RESTART(msg)    ((msg)->flags & I2C_MSG_RESTART)
#define I2C_CURR_MSG(data)      (&(data)->msgs[(data)->msg_idx])
#define I2C_CURR_BYTE_PTR(data) (&I2C_CURR_MSG(data)->buf[(data)->byte_idx])

#define I2C_WAIT_SYNC_M(dev, mask)                                                                 \
	WAIT_FOR(!(I2CM(dev).SERCOM_SYNCBUSY & (mask)), I2C_TIMEOUT_US,                            \
		 k_busy_wait(I2C_POLL_DELAY_US))
#define I2C_WAIT_SYNC_S(dev, mask)                                                                 \
	WAIT_FOR(!(I2CS(dev).SERCOM_SYNCBUSY & (mask)), I2C_TIMEOUT_US,                            \
		 k_busy_wait(I2C_POLL_DELAY_US))

enum i2c_target_cmd {
	I2C_TARGET_CMD_ACK,
	I2C_TARGET_CMD_NACK,
	I2C_TARGET_RECEIVE_ACK_NAK,
	I2C_TARGET_CMD_WAIT_START,
};

struct i2c_mchp_clock {
	clock_control_subsys_t mclk_sys;
	clock_control_subsys_t gclk_sys;
};

#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
struct i2c_mchp_dma {
	const struct device *dma_dev;
	uint8_t tx_dma_request;
	uint8_t tx_dma_channel;
	uint8_t rx_dma_request;
	uint8_t rx_dma_channel;
};
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/

struct i2c_mchp_dev_config {
	sercom_registers_t *regs;
	struct i2c_mchp_clock clk;
	const struct pinctrl_dev_config *pcfg;
	void (*irq_config_func)(const struct device *dev);
#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
	struct i2c_mchp_dma dma;
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/
	uint32_t bitrate;
	uint8_t run_in_standby;
#if defined(CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY)
	struct gpio_dt_spec scl;
	struct gpio_dt_spec sda;
	bool recover_bus_on_init;
#endif /* CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY */
};

struct i2c_mchp_dev_data {
	const struct device *dev;
	struct i2c_msg *msgs;
#if defined(CONFIG_I2C_CALLBACK)
	i2c_callback_t async_cb;
	void *user_data;
#endif /*CONFIG_I2C_CALLBACK*/
#if defined(CONFIG_I2C_TARGET)
	struct i2c_target_config *tgt_cfg;
#endif /*CONFIG_I2C_TARGET*/
	struct k_sem lock;
	struct k_sem sync_sem;
	struct k_spinlock xfer_lock; /* serializes timeout handling with the ISRs */
	int xfer_status;
	uint32_t dev_config;
	uint32_t byte_idx; /* Current byte index within current message */
	/* segment: consecutive messages with same direction (all reads or all writes) */
	uint32_t seg_byte_cnt; /* Bytes pending in current segment */
	uint16_t target_addr;
	uint8_t msg_idx;      /* Current message index being processed */
	uint8_t num_msgs;     /* Total number of messages */
	uint8_t next_seg_idx; /* Index of first message in next segment */
	bool target_mode;
#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
	bool dma_active;
	bool dma_addr_pending; /* TX DMA waits for the target to ACK its address */
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/
#if defined(CONFIG_I2C_TARGET)
	bool first_read;
	uint8_t tgt_xfer_data;

#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
	uint8_t rx_buf_internal[CONFIG_I2C_MCHP_TARGET_BUFF_SIZE];
	uint32_t rx_len;
	uint8_t *tx_buf_ptr;
	uint32_t tx_pos;
	uint32_t tx_len;
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/
#endif /*CONFIG_I2C_TARGET*/
};

#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
static int i2c_dma_setup(const struct device *dev, bool is_read);
static int i2c_dma_start_segment(const struct device *dev, uint16_t hw_addr, bool is_read);
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/

/* Resets I2C peripheral registers to initial state */
static void i2c_reset(const struct device *dev)
{
	I2CM(dev).SERCOM_CTRLA = SERCOM_I2CM_CTRLA_SWRST(1);

	if (!I2C_WAIT_SYNC_M(dev, SERCOM_I2CM_SYNCBUSY_SWRST_Msk)) {
		LOG_ERR("SWRST sync timeout");
	}
}

/* Enables or disables I2C peripheral */
static void i2c_enable(const struct device *dev, bool enable)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	uint32_t ctrla;
	bool sync_ok;

	if (data->target_mode) {
		ctrla = I2CS(dev).SERCOM_CTRLA;
		ctrla = (ctrla & ~SERCOM_I2CS_CTRLA_ENABLE_Msk) | SERCOM_I2CS_CTRLA_ENABLE(enable);
		I2CS(dev).SERCOM_CTRLA = ctrla;
		sync_ok = I2C_WAIT_SYNC_S(dev, SERCOM_I2CS_SYNCBUSY_ENABLE_Msk);
	} else {
		ctrla = I2CM(dev).SERCOM_CTRLA;
		ctrla = (ctrla & ~SERCOM_I2CM_CTRLA_ENABLE_Msk) | SERCOM_I2CM_CTRLA_ENABLE(enable);
		I2CM(dev).SERCOM_CTRLA = ctrla;
		sync_ok = I2C_WAIT_SYNC_M(dev, SERCOM_I2CM_SYNCBUSY_ENABLE_Msk);
	}

	if (!sync_ok) {
		LOG_ERR("ENABLE sync timeout");
	}
}

/* Configures run-in-standby mode */
static void i2c_set_runstandby(const struct device *dev)
{
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	uint32_t ctrla;

	if (data->target_mode) {
		ctrla = I2CS(dev).SERCOM_CTRLA;
		ctrla = (ctrla & ~SERCOM_I2CS_CTRLA_RUNSTDBY_Msk) |
			SERCOM_I2CS_CTRLA_RUNSTDBY(cfg->run_in_standby);
		I2CS(dev).SERCOM_CTRLA = ctrla;
	} else {
		ctrla = I2CM(dev).SERCOM_CTRLA;
		ctrla = (ctrla & ~SERCOM_I2CM_CTRLA_RUNSTDBY_Msk) |
			SERCOM_I2CM_CTRLA_RUNSTDBY(cfg->run_in_standby);
		I2CM(dev).SERCOM_CTRLA = ctrla;
	}
}

/* Sets I2C bus to idle state */
static void i2c_set_bus_idle(const struct device *dev)
{
	I2CM(dev).SERCOM_STATUS = (I2CM(dev).SERCOM_STATUS & ~SERCOM_I2CM_STATUS_BUSSTATE_Msk) |
				  SERCOM_I2CM_STATUS_BUSSTATE(I2C_BUS_STATE_IDLE);

	if (!I2C_WAIT_SYNC_M(dev, SERCOM_I2CM_SYNCBUSY_SYSOP_Msk)) {
		LOG_ERR("Bus idle sync timeout");
	}
}

/* Sends I2C STOP condition on the bus */
static void i2c_send_stop(const struct device *dev)
{
	I2CM(dev).SERCOM_CTRLB = (I2CM(dev).SERCOM_CTRLB & ~SERCOM_I2CM_CTRLB_CMD_Msk) |
				 SERCOM_I2CM_CTRLB_CMD(I2C_CMD_STOP);

	if (!I2C_WAIT_SYNC_M(dev, SERCOM_I2CM_SYNCBUSY_SYSOP_Msk)) {
		LOG_ERR("STOP sync timeout");
	}
}

/* Sets ACK/NACK control for I2C target response */
static inline void i2c_set_ack(const struct device *dev, bool ack)
{
	if (ack) {
		I2CM(dev).SERCOM_CTRLB &= ~SERCOM_I2CM_CTRLB_ACKACT_Msk;
	} else {
		I2CM(dev).SERCOM_CTRLB |= SERCOM_I2CM_CTRLB_ACKACT_Msk;
	}
}

/* Checks if NACK was received from I2C target */
static inline bool i2c_got_nack(const struct device *dev)
{
	return (I2CM(dev).SERCOM_STATUS & SERCOM_I2CM_STATUS_RXNACK_Msk) != 0;
}

/* Writes I2C address */
static void i2c_write_addr(const struct device *dev, uint16_t addr, bool is_read)
{
	if (is_read) {
		addr |= BIT(0);
		i2c_set_ack(dev, true);
	}

	I2CM(dev).SERCOM_ADDR =
		(I2CM(dev).SERCOM_ADDR & ~SERCOM_I2CM_ADDR_ADDR_Msk) | SERCOM_I2CM_ADDR_ADDR(addr);

	if (!I2C_WAIT_SYNC_M(dev, SERCOM_I2CM_SYNCBUSY_SYSOP_Msk)) {
		LOG_ERR("ADDR write sync timeout");
	}
}

/* Calculates baud rate register values for requested I2C bitrate */
static bool i2c_baudrate_calc(uint32_t bitrate, uint32_t sys_clock_rate, uint32_t *baud_val)
{
	uint32_t baud_offset;
	uint32_t baud_min;
	uint32_t baud_max;
	uint32_t baud_value;

	/* Reference clock frequency must be at least two times the baud rate */
	if (sys_clock_rate < (2U * bitrate)) {
		LOG_ERR("Invalid I2C clock configuration: sys_clk=%u Hz, bitrate=%u Hz",
			sys_clock_rate, bitrate);
		return false;
	}

	if (bitrate > I2C_BITRATE_FAST_PLUS) {
		/* HS mode baud calculation: BAUD = (f_ref / f_scl) - 2 */
		baud_offset = 2U;
	} else {
		/* Standard, FM and FM+ baud calculation:
		 * BAUD = (f_ref / f_scl) - ((f_ref * T_RISE_ns) / 1,000,000,000) - 10
		 */
		baud_offset = ((sys_clock_rate * I2C_TRISE_DEFAULT_NS) / 1000000000U) + 10U;
	}

	if (bitrate <= I2C_BITRATE_STANDARD) {
		/* In Standard mode, the value of BAUD<7:0> determines both SCL_L
		 * and SCL_H with SCL_L = SCL_H
		 */
		baud_min = 2U;
	} else {
		/* BAUDLOW<15:8> determines SCL_L and BAUD<7:0> SCL_H: both non-zero */
		baud_min = 4U;
	}
	/* Both halves are 8-bit fields */
	baud_max = I2C_BAUD_MAX * 2U;

	/* Tested before the subtraction below, which would otherwise wrap */
	if ((sys_clock_rate / bitrate) < (baud_offset + baud_min)) {
		LOG_ERR("Reference clock %u Hz is too slow for I2C bitrate %u Hz", sys_clock_rate,
			bitrate);
		return false;
	}

	baud_value = (sys_clock_rate / bitrate) - baud_offset;

	if (baud_value > baud_max) {
		LOG_ERR("Reference clock %u Hz is too fast for I2C bitrate %u Hz", sys_clock_rate,
			bitrate);
		return false;
	}

	if (bitrate <= I2C_BITRATE_STANDARD) {
		*baud_val = baud_value / 2U;
	} else {
		/*
		 * Fm, Fm+ and Hs: SCL_L:SCL_H = 2:1. A 1:1 ratio at 400 kHz gives
		 * SCL_L of about 1.23 us, below the 1.3 us minimum of Fast mode.
		 * As in i2c_sam0.c, the rounding remainder goes to SCL_L. With a
		 * very fast reference clock, SCL_L is capped at the 8-bit field and
		 * the ratio is lower.
		 */
		uint32_t baud_high = baud_value / 3U;
		uint32_t baud_low = baud_value - baud_high;

		if (baud_low > I2C_BAUD_MAX) {
			baud_low = I2C_BAUD_MAX;
			baud_high = baud_value - baud_low;
		}

		*baud_val = (baud_low << 8U) | baud_high;
	}

	return true;
}

/* Set calculated baud rate to I2C registers */
static bool i2c_set_baudrate(const struct device *dev, uint32_t bitrate, uint32_t sys_clock_rate)
{
	uint32_t i2c_speed_mode = 0;
	uint32_t baud_value;
	uint32_t hsbaud_value;
	uint32_t sda_hold_time = 0;
	bool is_success = false;
	sercom_registers_t *i2c_regs = ((const struct i2c_mchp_dev_config *)(dev)->config)->regs;

	if (bitrate == I2C_BITRATE_HIGH) {

		/* HS mode requires baud values for both FS and HS frequency. First
		 * calculate baud for FS
		 */
		if (i2c_baudrate_calc(I2C_BITRATE_FAST, sys_clock_rate, &baud_value) &&
		    i2c_baudrate_calc(bitrate, sys_clock_rate, &hsbaud_value)) {
			is_success = true;
			baud_value |= (hsbaud_value << 16U);
			i2c_speed_mode = 2U;
			sda_hold_time = 2U;
		}

	} else {
		if (i2c_baudrate_calc(bitrate, sys_clock_rate, &baud_value)) {
			if (bitrate == I2C_BITRATE_FAST_PLUS) {
				i2c_speed_mode = 1U;
				sda_hold_time = 1U;
			}
			is_success = true;
		}
	}

	if (is_success) {

		i2c_regs->I2CM.SERCOM_BAUD = baud_value;

		i2c_regs->I2CM.SERCOM_CTRLA =
			((i2c_regs->I2CM.SERCOM_CTRLA &
			  ~(SERCOM_I2CM_CTRLA_SPEED_Msk | SERCOM_I2CM_CTRLA_SDAHOLD_Msk)) |
			 (SERCOM_I2CM_CTRLA_SPEED(i2c_speed_mode) |
			  SERCOM_I2CM_CTRLA_SDAHOLD(sda_hold_time)));
	}

	return is_success;
}

/* Applies I2C speed configuration and sets baud rate */
static int i2c_apply_speed(const struct device *dev, uint32_t config)
{
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	uint32_t f_scl;
	uint32_t f_ref = 0;

	switch (I2C_SPEED_GET(config)) {
	case I2C_SPEED_STANDARD:
		f_scl = I2C_BITRATE_STANDARD;
		break;
	case I2C_SPEED_FAST:
		f_scl = I2C_BITRATE_FAST;
		break;
	case I2C_SPEED_FAST_PLUS:
		f_scl = I2C_BITRATE_FAST_PLUS;
		break;
	case I2C_SPEED_HIGH:
		f_scl = I2C_BITRATE_HIGH;
		break;
	default:
		LOG_ERR("Unsupported speed: %d", I2C_SPEED_GET(config));
		return -ENOTSUP;
	}

	clock_control_get_rate(DEVICE_DT_GET(DT_NODELABEL(clock)), cfg->clk.gclk_sys, &f_ref);
	if (f_ref == 0) {
		LOG_ERR("Failed to get clock rate");
		return -EIO;
	}

	if (!i2c_set_baudrate(dev, f_scl, f_ref)) {
		LOG_ERR("Failed to set baudrate");
		return -EINVAL;
	}

	return 0;
}

/* Initializes I2C controller mode */
static void i2c_setup_controller_mode(const struct device *dev)
{
	I2CM(dev).SERCOM_CTRLB =
		(I2CM(dev).SERCOM_CTRLB & ~SERCOM_I2CM_CTRLB_SMEN_Msk) | SERCOM_I2CM_CTRLB_SMEN(1);

	uint32_t ctrla = I2CM(dev).SERCOM_CTRLA;

	ctrla &= ~(SERCOM_I2CM_CTRLA_MODE_Msk | SERCOM_I2CM_CTRLA_INACTOUT_Msk |
		   SERCOM_I2CM_CTRLA_LOWTOUTEN_Msk);
	ctrla |= SERCOM_I2CM_CTRLA_MODE(SERCOM_I2CM_CTRLA_MODE_I2C_MASTER_Val) |
		 SERCOM_I2CM_CTRLA_LOWTOUTEN(1) |
		 SERCOM_I2CM_CTRLA_INACTOUT(SERCOM_I2CM_CTRLA_INACTOUT_205US_Val);
	I2CM(dev).SERCOM_CTRLA = ctrla;
}

/* Calculates length of consecutive I2C messages with same direction (read/write) */
static uint32_t i2c_segment_len(struct i2c_msg *msgs, uint8_t num_msgs, uint8_t start_idx,
				uint8_t *next_idx)
{
	uint32_t total;
	uint8_t dir;
	uint8_t i;

	if (start_idx >= num_msgs) {
		*next_idx = num_msgs;
		return 0;
	}

	total = msgs[start_idx].len;
	dir = msgs[start_idx].flags & I2C_MSG_RW_MASK;

	for (i = start_idx + 1; i < num_msgs; i++) {
		if ((msgs[i].flags & I2C_MSG_RW_MASK) != dir) {
			break;
		}
		total += msgs[i].len;
	}

	*next_idx = i;
	return total;
}

/* Initializes segment tracking for I2C transfer message handling */
static void i2c_init_segment(struct i2c_mchp_dev_data *data)
{
	data->msg_idx = data->next_seg_idx;
	data->byte_idx = 0;
	data->seg_byte_cnt = i2c_segment_len(data->msgs, data->num_msgs, data->next_seg_idx,
					     &data->next_seg_idx);
}

/*
 * Completes I2C transfer: signals callback (async) or semaphore (sync).
 *
 * For a synchronous transfer the waiting thread releases the lock once it has
 * read xfer_status, so that another transfer cannot overwrite the status first.
 */
static void i2c_xfer_complete(const struct device *dev, int status)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);

	/* No controller interrupt is expected until the next transfer starts */
	I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_Msk;

#if defined(CONFIG_I2C_CALLBACK)
	i2c_callback_t cb = data->async_cb;

	if (cb != NULL) {
		void *user_data = data->user_data;

		data->async_cb = NULL;
		/* Release the bus first so that the callback can start a new transfer */
		k_sem_give(&data->lock);
		cb(dev, status, user_data);
		return;
	}
#endif /*CONFIG_I2C_CALLBACK*/

	data->xfer_status = status;
	k_sem_give(&data->sync_sem);
}

/* Ends the transfer early: stops DMA and interrupts, sends STOP and completes */
static void i2c_abort_xfer(const struct device *dev, int status)
{
#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	struct i2c_msg *msg = I2C_CURR_MSG(data);
	uint32_t ch = i2c_is_read_op(msg) ? cfg->dma.rx_dma_channel : cfg->dma.tx_dma_channel;

	unsigned int key = irq_lock();

	if (data->dma_active) {
		dma_stop(cfg->dma.dma_dev, ch);
		data->dma_active = false;
	}
	data->dma_addr_pending = false;

	irq_unlock(key);
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/

	I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_Msk;
	i2c_send_stop(dev);
	i2c_xfer_complete(dev, status);
}

/* Handles I2C errors: clears the error flags and aborts the transfer */
static void i2c_handle_error(const struct device *dev, int error_status)
{
	uint16_t hw_status = I2CM(dev).SERCOM_STATUS;

	LOG_ERR("I2C error: status=0x%04X", hw_status);

	I2CM(dev).SERCOM_INTFLAG = SERCOM_I2CM_INTFLAG_ERROR_Msk;

	I2CM(dev).SERCOM_STATUS =
		hw_status & (SERCOM_I2CM_STATUS_LENERR_Msk | SERCOM_I2CM_STATUS_SEXTTOUT_Msk |
			     SERCOM_I2CM_STATUS_MEXTTOUT_Msk | SERCOM_I2CM_STATUS_LOWTOUT_Msk |
			     SERCOM_I2CM_STATUS_BUSERR_Msk);

	i2c_abort_xfer(dev, error_status);
}

/* Validates I2C message array and sets RESTART flags */
static int i2c_validate_msgs(struct i2c_msg *msgs, uint8_t num_msgs)
{
	if (msgs == NULL) {
		return -EINVAL;
	}

	for (uint8_t i = 0; i < num_msgs; i++) {

		if ((msgs[i].len == 0) && i2c_is_read_op(&msgs[i])) {
			LOG_WRN("Zero-length read not supported");
			return -EINVAL;
		}

		if ((msgs[i].len > 0) && (msgs[i].buf == NULL)) {
			return -EINVAL;
		}

		if ((i < num_msgs - 1) && (i2c_is_stop_op(&msgs[i]))) {
			return -EINVAL;
		}
	}

	msgs[0].flags |= I2C_MSG_RESTART;

	for (uint8_t i = 1; i < num_msgs; i++) {
		uint8_t prev_dir = msgs[i - 1].flags & I2C_MSG_RW_MASK;
		uint8_t curr_dir = msgs[i].flags & I2C_MSG_RW_MASK;

		if (prev_dir != curr_dir) {
			msgs[i].flags |= I2C_MSG_RESTART;
		}
	}

	return 0;
}

/* Advances to next byte in I2C transfer, returns true when segment complete */
static bool i2c_advance_byte(struct i2c_mchp_dev_data *data)
{
	struct i2c_msg *msg = I2C_CURR_MSG(data);

	data->byte_idx++;
	data->seg_byte_cnt--;

	if (data->byte_idx >= msg->len) {
		if (data->seg_byte_cnt > 0) {
			data->msg_idx++;
		}

		data->byte_idx = 0;
	}

	return (data->seg_byte_cnt == 0);
}

/* Writes a single byte to I2C data register */
static void i2c_write_byte(const struct device *dev, uint8_t byte)
{
	I2CM(dev).SERCOM_DATA = byte;
	if (!I2C_WAIT_SYNC_M(dev, SERCOM_I2CM_SYNCBUSY_SYSOP_Msk)) {
		LOG_ERR("DATA write sync timeout");
	}
}

/* Starts I2C transfer via interrupt mode */
static void i2c_int_start_xfer(const struct device *dev, uint16_t addr, bool is_read)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	struct i2c_msg *msg = I2C_CURR_MSG(data);

	/*
	 * Always enable MB interrupt: for writes it signals byte completion,
	 * for reads it signals address phase completion and error conditions.
	 * Additionally enable SB for reads to handle received data bytes.
	 */
	I2CM(dev).SERCOM_INTENSET = SERCOM_I2CM_INTENSET_MB_Msk;
	if (is_read) {
		I2CM(dev).SERCOM_INTENSET = SERCOM_I2CM_INTENSET_SB_Msk;
	}

	if (MSG_HAS_RESTART(msg) != 0) {
		i2c_write_addr(dev, addr, is_read);
	}
}

/* Starts next I2C segment using DMA or interrupt mode as appropriate */
static void i2c_start_next_segment(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);

	i2c_init_segment(data);

	struct i2c_msg *msg = I2C_CURR_MSG(data);
	bool is_read = i2c_is_read_op(msg);
	uint16_t hw_addr = data->target_addr << 1;

#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
	if ((DEV_CFG(dev)->dma.dma_dev != NULL) && (msg->len > 1)) {
		if (i2c_dma_start_segment(dev, hw_addr, is_read) != 0) {
			i2c_abort_xfer(dev, -EIO);
		}
		return;
	}
#endif /* CONFIG_I2C_MCHP_DMA_DRIVEN */

	i2c_int_start_xfer(dev, hw_addr, is_read);
}

/* Handles interrupt-driven I2C byte read operation */
static void i2c_int_read_byte(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	struct i2c_msg *msg = I2C_CURR_MSG(data);

	/* Last byte of read segment */
	if (data->seg_byte_cnt == 1) {

		/* always NACK (for both STOP and RESTART) */
		i2c_set_ack(dev, false);

		if (i2c_is_stop_op(msg)) {
			i2c_send_stop(dev);
		} else {
			if (data->next_seg_idx < data->num_msgs) {
				/*
				 * RESTART: Reading DATA triggers NACK which releases bus to IDLE.
				 * Write ADDR first so bus stays in OWNER state and then read DATA.
				 */
				I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_SB_Msk;
				i2c_start_next_segment(dev);
				msg->buf[msg->len - 1] = I2CM(dev).SERCOM_DATA;
				return;
			}
		}
	}

	*I2C_CURR_BYTE_PTR(data) = I2CM(dev).SERCOM_DATA;
	bool seg_done = i2c_advance_byte(data);

	if (seg_done) {
		I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_SB_Msk;

		if (data->next_seg_idx < data->num_msgs) {
			i2c_start_next_segment(dev);
		} else {
			i2c_xfer_complete(dev, 0);
		}
	}
}

/* Handles interrupt-driven I2C byte write operation; the ISR has checked the ACK */
static void i2c_int_write_byte(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	struct i2c_msg *msg = I2C_CURR_MSG(data);

	if (data->seg_byte_cnt == 0) {
		I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_MB_Msk;

		if (i2c_is_stop_op(msg)) {
			i2c_send_stop(dev);
		}

		if (data->next_seg_idx < data->num_msgs) {
			i2c_start_next_segment(dev);
		} else {
			i2c_xfer_complete(dev, 0);
		}
		return;
	}

	i2c_write_byte(dev, *I2C_CURR_BYTE_PTR(data));
	i2c_advance_byte(data);
}

/* starts I2C transfer with DMA/interrupt, waits if sync, returns immediately if async */
static int i2c_transfer_internal(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
				 uint16_t addr, i2c_callback_t cb, void *userdata)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	int ret;

	ret = i2c_validate_msgs(msgs, num_msgs);
	if (ret != 0) {
		LOG_ERR("Message validation failed: %d", ret);
		return ret;
	}

	if (cb != NULL) {
		/* i2c_transfer_cb() may be called from an ISR: never block on a busy bus */
		if (k_sem_take(&data->lock, K_NO_WAIT) != 0) {
			return -EWOULDBLOCK;
		}
	} else {
		k_sem_take(&data->lock, K_FOREVER);
	}

	data->msgs = msgs;
	data->num_msgs = num_msgs;
	data->target_addr = addr;
#if defined(CONFIG_I2C_CALLBACK)
	data->async_cb = cb;
	data->user_data = userdata;
#endif /*CONFIG_I2C_CALLBACK*/
	data->dev = dev;
	data->next_seg_idx = 0;
	data->xfer_status = 0;

	/* Drop a completion or error left over by an earlier transfer */
	k_sem_reset(&data->sync_sem);
	I2CM(dev).SERCOM_INTFLAG = SERCOM_I2CM_INTFLAG_ERROR_Msk;
	I2CM(dev).SERCOM_STATUS = SERCOM_I2CM_STATUS_LENERR_Msk | SERCOM_I2CM_STATUS_SEXTTOUT_Msk |
				  SERCOM_I2CM_STATUS_MEXTTOUT_Msk | SERCOM_I2CM_STATUS_LOWTOUT_Msk;

	i2c_init_segment(data);

	bool is_read = i2c_is_read_op(I2C_CURR_MSG(data));
	uint16_t hw_addr = addr << 1;

	I2CM(dev).SERCOM_INTENSET = SERCOM_I2CM_INTENSET_ERROR_Msk;

#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
	struct i2c_msg *msg = I2C_CURR_MSG(data);

	data->dma_active = false;
	data->dma_addr_pending = false;

	if ((DEV_CFG(dev)->dma.dma_dev != NULL) && (msg->len > 1)) {
		if (i2c_dma_start_segment(dev, hw_addr, is_read) != 0) {
			I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_Msk;
			k_sem_give(&data->lock);
			return -EIO;
		}
	} else {
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/
		i2c_int_start_xfer(dev, hw_addr, is_read);
#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
	}
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/

	if (cb == NULL) {
		ret = k_sem_take(&data->sync_sem, I2C_TRANSFER_TIMEOUT_MSEC);
		if (ret != 0) {
			/*
			 * The ISR may have completed the transfer after the wait ended.
			 * The spinlock masks interrupts on these single-core SoCs, so the
			 * SERCOM and DMA ISRs cannot complete it while it is aborted.
			 */
			k_spinlock_key_t key = k_spin_lock(&data->xfer_lock);
			uint16_t hw_status = I2CM(dev).SERCOM_STATUS;
			bool timed_out = (k_sem_take(&data->sync_sem, K_NO_WAIT) != 0);

			if (timed_out) {
				i2c_abort_xfer(dev, -ETIMEDOUT);
				k_sem_reset(&data->sync_sem);
			}

			k_spin_unlock(&data->xfer_lock, key);

			if (timed_out) {
				LOG_ERR("Transfer timeout: status=0x%04X", hw_status);
			}
		}

		ret = data->xfer_status;
		k_sem_give(&data->lock);

		return ret;
	}

	return 0;
}

#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
/*
 * Starts DMA or interrupt transfer for the current message.
 * For multi-byte: sets up DMA and starts transfer.
 * For single-byte: falls back to interrupt mode.
 */
static void i2c_dma_start_msg(const struct device *dev, bool is_read)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	struct i2c_msg *msg = I2C_CURR_MSG(data);

	if (msg->len > 1) {
		if (i2c_dma_setup(dev, is_read) != 0) {
			data->dma_active = false;
			i2c_xfer_complete(dev, -EIO);
			return;
		}
		uint32_t ch = is_read ? cfg->dma.rx_dma_channel : cfg->dma.tx_dma_channel;

		/* MB is still set from the previous byte: DMA clears it by writing DATA */
		I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_MB_Msk;
		dma_start(cfg->dma.dma_dev, ch);
		data->dma_active = true;
		return;
	}

	data->dma_active = false;
	i2c_int_start_xfer(dev, data->target_addr << 1, is_read);
}

/*
 * Starts a segment whose first message is moved by DMA.
 *
 * MB is enabled for the address phase so that a NACK is seen: on a read the
 * target never raises an RX request after a NACK, and on a write the TX DMA is
 * only started from the MB interrupt once the target has ACKed its address.
 */
static int i2c_dma_start_segment(const struct device *dev, uint16_t hw_addr, bool is_read)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	int ret;

	ret = i2c_dma_setup(dev, is_read);
	if (ret != 0) {
		return ret;
	}

	if (is_read) {
		dma_start(cfg->dma.dma_dev, cfg->dma.rx_dma_channel);
		data->dma_active = true;
	} else {
		data->dma_addr_pending = true;
	}

	I2CM(dev).SERCOM_INTENSET = SERCOM_I2CM_INTENSET_MB_Msk;
	i2c_write_addr(dev, hw_addr, is_read);

	return 0;
}

/* Address ACKed by the target: let the DMA write the data */
static void i2c_dma_tx_addr_acked(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);

	data->dma_addr_pending = false;
	I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_MB_Msk;
	dma_start(cfg->dma.dma_dev, cfg->dma.tx_dma_channel);
	data->dma_active = true;
}

/* DMA completion callback - hands the end of the message over to the I2C interrupt */
static void i2c_dma_callback(const struct device *dma_dev, void *arg, uint32_t channel, int status)
{
	struct i2c_mchp_dev_data *data = arg;
	const struct device *dev = data->dev;
	bool is_read = i2c_is_read_op(I2C_CURR_MSG(data));

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if (status < 0) {
		data->dma_active = false;
		i2c_handle_error(dev, status);
		return;
	}

	/*
	 * For reads: DMA transfers len-1 bytes; the last byte must be read via SB
	 * interrupt to allow issuing STOP or RESTART command before reading DATA.
	 * For writes: the DMA is done once the last byte is in DATA. Wait for MB,
	 * set when that byte has been sent, to check its ACK before going on.
	 */
	if (is_read) {
		I2CM(dev).SERCOM_INTENSET = SERCOM_I2CM_INTENSET_SB_Msk;
	} else {
		I2CM(dev).SERCOM_INTENSET = SERCOM_I2CM_INTENSET_MB_Msk;
	}
}

/* Configures DMA channel for I2C read/write transfer */
static int i2c_dma_setup(const struct device *dev, bool is_read)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	struct i2c_msg *msg = I2C_CURR_MSG(data);
	struct dma_config dma_cfg = {0};
	struct dma_block_config blk = {0};
	uint32_t ch;
	int ret;

	dma_cfg.channel_direction = (is_read) ? PERIPHERAL_TO_MEMORY : MEMORY_TO_PERIPHERAL;
	dma_cfg.source_data_size = 1;
	dma_cfg.dest_data_size = 1;
	dma_cfg.user_data = data;
	dma_cfg.dma_callback = i2c_dma_callback;
	dma_cfg.block_count = 1;
	dma_cfg.head_block = &blk;

	if (is_read) {
		/*
		 * Hardware's Host DMA mode (ADDR.LENEN=1) is NOT used because it
		 * auto-generates NACK and STOP after LEN bytes with no RESTART option,
		 * breaking Zephyr's write-restart-read pattern (i2c_write_read).
		 *
		 * Instead, DMA transfers len-1 bytes; final byte handled via SB interrupt.
		 * Commands (STOP/RESTART) require SB=1 or MB=1. Reading DATA clears SB.
		 * - Read: SB clears when DATA read. If DMA reads last byte, cannot issue CMD.
		 * - Write: MB stays set after TX. DMA can send all bytes, MB available for CMD.
		 *
		 * Single-byte reads fall back to interrupt mode.
		 */
		blk.block_size = msg->len - 1;
		blk.source_address = (uint32_t)&cfg->regs->I2CM.SERCOM_DATA;
		blk.dest_address = (uint32_t)msg->buf;
		blk.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		blk.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		dma_cfg.dma_slot = cfg->dma.rx_dma_request;
		ch = cfg->dma.rx_dma_channel;
	} else {
		blk.block_size = msg->len;
		blk.source_address = (uint32_t)msg->buf;
		blk.dest_address = (uint32_t)&cfg->regs->I2CM.SERCOM_DATA;
		blk.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		blk.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		dma_cfg.dma_slot = cfg->dma.tx_dma_request;
		ch = cfg->dma.tx_dma_channel;
	}

	ret = dma_config(cfg->dma.dma_dev, ch, &dma_cfg);

	if (ret != 0) {
		LOG_ERR("DMA config failed: %d", ret);
	}
	return ret;
}

/* Handles DMA transmission completion: the last byte has been sent and ACKed */
static void i2c_dma_tx_complete(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	struct i2c_msg *msg = I2C_CURR_MSG(data);
	bool new_segment = (data->msg_idx + 1 >= data->next_seg_idx);

	data->dma_active = false;

	if (i2c_is_stop_op(msg)) {
		I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_MB_Msk;
		i2c_send_stop(dev);
		i2c_xfer_complete(dev, 0);
		return;
	}

	if (new_segment) {
		I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_MB_Msk;

		if (data->next_seg_idx < data->num_msgs) {
			i2c_start_next_segment(dev);
		} else {
			i2c_xfer_complete(dev, 0);
		}
		return;
	}

	/* Same segment (write-write): continue with the next message, no new address */
	data->seg_byte_cnt -= msg->len;
	data->msg_idx++;
	data->byte_idx = 0;

	i2c_dma_start_msg(dev, false);
}

/* Handles DMA reception completion */
static void i2c_dma_rx_complete(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	struct i2c_msg *msg = I2C_CURR_MSG(data);
	uint32_t prev_msg_len = msg->len;
	bool is_stop = i2c_is_stop_op(msg);
	bool new_segment = (data->msg_idx + 1 >= data->next_seg_idx);
	bool has_more_segments = new_segment && (data->next_seg_idx < data->num_msgs);

	I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_SB_Msk;

	if (is_stop || new_segment) {
		data->dma_active = false;
		i2c_set_ack(dev, false);

		if (is_stop) {
			i2c_send_stop(dev);
		} else {
			if (has_more_segments) {
				/* Writing ADDR issues NACK and RESTART, keeps bus OWNER */
				i2c_start_next_segment(dev);
			}
		}

		msg->buf[msg->len - 1] = I2CM(dev).SERCOM_DATA;

		if (is_stop) {
			i2c_xfer_complete(dev, 0);
		}

		return;
	}

	/* Same segment (read-read): ACK and continue to next message */
	i2c_set_ack(dev, true);
	msg->buf[msg->len - 1] = I2CM(dev).SERCOM_DATA;

	data->msg_idx++;
	data->byte_idx = 0;
	data->seg_byte_cnt -= prev_msg_len;

	i2c_dma_start_msg(dev, true);
}
#endif /* CONFIG_I2C_MCHP_DMA_DRIVEN */

#if defined(CONFIG_I2C_TARGET)

/* Clears I2C target interrupt flags */
static inline void i2c_target_clear_intflags(const struct device *dev, uint8_t mask)
{
	I2CS(dev).SERCOM_INTFLAG = mask & SERCOM_I2CS_INTFLAG_Msk;
}

/* Clears I2C target status bits */
static inline void i2c_target_clear_status(const struct device *dev, uint16_t mask)
{
	const uint16_t clearable = SERCOM_I2CS_STATUS_BUSERR_Msk | SERCOM_I2CS_STATUS_COLL_Msk |
				   SERCOM_I2CS_STATUS_LOWTOUT_Msk | SERCOM_I2CS_STATUS_SEXTTOUT_Msk;

	I2CS(dev).SERCOM_STATUS = mask & clearable;
}

/* Sends I2C target mode command */
static void i2c_target_send_cmd(const struct device *dev, enum i2c_target_cmd cmd)
{
	uint32_t ctrlb = I2CS(dev).SERCOM_CTRLB;

	ctrlb &= ~(SERCOM_I2CS_CTRLB_CMD_Msk);

	switch (cmd) {
	case I2C_TARGET_CMD_ACK:
		ctrlb = (ctrlb | SERCOM_I2CS_CTRLB_CMD(0x3)) & (~SERCOM_I2CS_CTRLB_ACKACT_Msk);
		break;

	case I2C_TARGET_CMD_NACK:
		ctrlb |= SERCOM_I2CS_CTRLB_CMD(0x3) | SERCOM_I2CS_CTRLB_ACKACT_Msk;
		break;

	case I2C_TARGET_RECEIVE_ACK_NAK:
		ctrlb |= SERCOM_I2CS_CTRLB_CMD(0x3);
		break;

	case I2C_TARGET_CMD_WAIT_START:
		ctrlb = (ctrlb & ~SERCOM_I2CS_CTRLB_CMD_Msk) | SERCOM_I2CS_CTRLB_CMD(0x2);
		break;

	default:
		return;
	}

	I2CS(dev).SERCOM_CTRLB = ctrlb;
}

/* Initializes I2C target mode */
static void i2c_setup_target_mode(const struct device *dev)
{
	I2CS(dev).SERCOM_CTRLB =
		(I2CS(dev).SERCOM_CTRLB & ~SERCOM_I2CS_CTRLB_SMEN_Msk) | SERCOM_I2CS_CTRLB_SMEN(1);

	uint32_t ctrla = I2CS(dev).SERCOM_CTRLA;

	ctrla &= ~SERCOM_I2CS_CTRLA_MODE_Msk;
	ctrla |= SERCOM_I2CS_CTRLA_MODE(SERCOM_I2CS_CTRLA_MODE_I2C_SLAVE_Val) |
		 SERCOM_I2CS_CTRLA_SDAHOLD(SERCOM_I2CS_CTRLA_SDAHOLD_75NS) |
		 SERCOM_I2CS_CTRLA_SPEED(SERCOM_I2CS_SPEED_FAST_MODE_PLUS);
	I2CS(dev).SERCOM_CTRLA = ctrla;
}

/* Sets I2C target address */
static void i2c_target_set_addr(const struct device *dev, uint16_t addr)
{
	I2CS(dev).SERCOM_ADDR =
		(I2CS(dev).SERCOM_ADDR & ~SERCOM_I2CS_ADDR_ADDR_Msk) | SERCOM_I2CS_ADDR_ADDR(addr);
}

/* Handles I2C target address match interrupt event */
static void i2c_target_on_addr_match(const struct device *dev, uint16_t status)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_target_callbacks *cb = data->tgt_cfg->callbacks;

	if ((status & SERCOM_I2CS_STATUS_DIR_Msk) != 0) {
		/* Controller is reading from target */

#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
		/* Flush accumulated write data before read (repeated START pattern) */
		if ((data->rx_len > 0U) && (cb->buf_write_received != NULL)) {
			cb->buf_write_received(data->tgt_cfg, data->rx_buf_internal, data->rx_len);
			data->rx_len = 0;
		}
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/

#ifndef CONFIG_I2C_TARGET_BUFFER_MODE
		/* Get first byte to send */
		if (cb->read_requested != NULL) {
			if (cb->read_requested(data->tgt_cfg, &data->tgt_xfer_data) < 0) {
				/* Error - wait for next START */
				i2c_target_send_cmd(dev, I2C_TARGET_CMD_WAIT_START);
				return;
			}
		}
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/
		data->first_read = true;
	} else {
		/* Controller is writing */
#ifndef CONFIG_I2C_TARGET_BUFFER_MODE
		if (cb->write_requested != NULL) {
			if (cb->write_requested(data->tgt_cfg) < 0) {
				/* Error - NACK the address */
				i2c_target_send_cmd(dev, I2C_TARGET_CMD_NACK);
				return;
			}
		}
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/
	}
}

/* Handles I2C target data ready interrupt event */
static void i2c_target_on_data_ready(const struct device *dev, uint16_t status)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_target_callbacks *cb = data->tgt_cfg->callbacks;

	if ((status & SERCOM_I2CS_STATUS_DIR_Msk) != 0) {
		/* Controller is reading from target */

		if (data->first_read) {
			/* First DRDY: load first byte prepared in AMATCH */
			data->first_read = false;
		} else {

			/* Subsequent DRDY: check if controller NACKed the previous byte */
			if ((status & SERCOM_I2CS_STATUS_RXNACK_Msk) != 0) {

				/* wait for next START */
				i2c_target_send_cmd(dev, I2C_TARGET_CMD_WAIT_START);
				return;
			}

#ifndef CONFIG_I2C_TARGET_BUFFER_MODE
			/* Get next byte */
			if (cb->read_processed != NULL) {
				if (cb->read_processed(data->tgt_cfg, &data->tgt_xfer_data) < 0) {
					i2c_target_send_cmd(dev, I2C_TARGET_CMD_WAIT_START);
					return;
				}
			}
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/
		}

		/* Load data to send - writing DATA clears DRDY */
#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
		if (data->tx_len == 0U) {
			/* Request a new buffer of data to send */
			if (cb->buf_read_requested == NULL) {
				i2c_target_send_cmd(dev, I2C_TARGET_CMD_NACK);
				return;
			}

			int ret = cb->buf_read_requested(data->tgt_cfg, &data->tx_buf_ptr,
							 &data->tx_len);
			if (ret != 0) {
				LOG_ERR("Target callback failed to provide data (error code=%d), "
					"sending NACK",
					ret);
				i2c_target_send_cmd(dev, I2C_TARGET_CMD_NACK);
				return;
			}
			data->tx_pos = 0;
			if ((data->tx_len == 0U) || (data->tx_buf_ptr == NULL)) {
				i2c_target_send_cmd(dev, I2C_TARGET_CMD_NACK);
				return;
			}
		}

		/* Send next byte from the buffer */
		I2CS(dev).SERCOM_DATA = data->tx_buf_ptr[data->tx_pos];
		data->tx_len--;
		data->tx_pos++;
#else
		I2CS(dev).SERCOM_DATA = data->tgt_xfer_data;
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/
	} else {

#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
		/* Store to the internal buffer */
		if (data->rx_len < CONFIG_I2C_MCHP_TARGET_BUFF_SIZE) {
			data->rx_buf_internal[data->rx_len] = I2CS(dev).SERCOM_DATA;
			data->rx_len++;
		} else {
			LOG_WRN("Buffer overflow: rx_len=%u >= MAX=%u", data->rx_len,
				CONFIG_I2C_MCHP_TARGET_BUFF_SIZE);
			data->rx_len = 0;
			i2c_target_send_cmd(dev, I2C_TARGET_CMD_NACK);
		}
#else
		data->tgt_xfer_data = I2CS(dev).SERCOM_DATA;

		if (cb->write_received != NULL) {
			if (cb->write_received(data->tgt_cfg, data->tgt_xfer_data) < 0) {
				/* Error - NACK next byte as smart mode enabled */
				i2c_target_send_cmd(dev, I2C_TARGET_CMD_NACK);
				return;
			}
		}
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/
	}
}

/* Handles I2C target STOP condition interrupt event */
static void i2c_target_on_stop(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_target_callbacks *cb = data->tgt_cfg->callbacks;

#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
	if ((data->rx_len > 0U) && (cb->buf_write_received != NULL)) {
		cb->buf_write_received(data->tgt_cfg, data->rx_buf_internal, data->rx_len);
	}
	data->rx_len = 0;
	data->tx_len = 0;
	data->tx_pos = 0;
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/

	if (cb->stop != NULL) {
		cb->stop(data->tgt_cfg);
	}
}

/* I2C target mode ISR */
static void i2c_target_isr(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	uint8_t intflags = I2CS(dev).SERCOM_INTFLAG & SERCOM_I2CS_INTFLAG_Msk;
	uint16_t status = I2CS(dev).SERCOM_STATUS & SERCOM_I2CS_STATUS_Msk;

	if ((intflags & SERCOM_I2CS_INTFLAG_AMATCH_Msk) != 0) {
		i2c_target_clear_intflags(dev, SERCOM_I2CS_INTFLAG_AMATCH_Msk);
		i2c_target_on_addr_match(dev, status);
	}

	if ((intflags & SERCOM_I2CS_INTFLAG_DRDY_Msk) != 0) {
		i2c_target_on_data_ready(dev, status);
	}

	if ((intflags & SERCOM_I2CS_INTFLAG_PREC_Msk) != 0) {
		i2c_target_clear_intflags(dev, SERCOM_I2CS_INTFLAG_PREC_Msk);
		i2c_target_on_stop(dev);
	}

	if ((intflags & SERCOM_I2CS_INTFLAG_ERROR_Msk) != 0) {
		i2c_target_clear_intflags(dev, SERCOM_I2CS_INTFLAG_ERROR_Msk);
		LOG_ERR("Target error: status=0x%04X", status);
		if (data->tgt_cfg->callbacks->stop != NULL) {
			data->tgt_cfg->callbacks->stop(data->tgt_cfg);
		}
	}

	i2c_target_clear_status(dev, status);
}
#endif /* CONFIG_I2C_TARGET */

/* I2C interrupt handler - routes to target ISR or handles controller mode interrupts */
static void i2c_mchp_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_mchp_dev_data *data = DEV_DATA(dev);

#if defined(CONFIG_I2C_TARGET)
	if (data->target_mode) {
		i2c_target_isr(dev);
		return;
	}
#endif /*CONFIG_I2C_TARGET*/

	/* Flags such as SB are also set while DMA moves the data: only handle enabled ones */
	uint8_t intflags = I2CM(dev).SERCOM_INTFLAG & I2CM(dev).SERCOM_INTENSET;

	if ((intflags & SERCOM_I2CM_INTFLAG_ERROR_Msk) != 0) {
		i2c_handle_error(dev, -EIO);
		return;
	}

	if ((intflags & SERCOM_I2CM_INTFLAG_MB_Msk) != 0) {
		struct i2c_msg *msg = I2C_CURR_MSG(data);
		bool is_read = i2c_is_read_op(msg);

		/* Address or data byte not acknowledged by the target */
		if (i2c_got_nack(dev)) {
			i2c_abort_xfer(dev, -EIO);
			return;
		}

		if (is_read) {
			/*
			 * MB during read without NACK: nothing to do here.
			 * Disable MB - SB will handle data reception.
			 */
			I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_MB_Msk;
			return;
		}

#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
		if (data->dma_addr_pending) {
			i2c_dma_tx_addr_acked(dev);
		} else if (data->dma_active) {
			i2c_dma_tx_complete(dev);
		} else {
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/
			i2c_int_write_byte(dev);
#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
		}
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/

		/*
		 * Return so that a transfer started from the completion callback is
		 * not served with the flags read on entry. Any flag still pending
		 * enters the ISR again.
		 */
		return;
	}

	if ((intflags & SERCOM_I2CM_INTFLAG_SB_Msk) != 0) {
#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
		if (data->dma_active) {
			i2c_dma_rx_complete(dev);
		} else {
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/
			i2c_int_read_byte(dev);
#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
		}
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/
	}
}

/* Synchronous blocking I2C transfer (waits for completion) */
static int i2c_mchp_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			     uint16_t addr)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return i2c_transfer_internal(dev, msgs, num_msgs, addr, NULL, NULL);
}

#if defined(CONFIG_I2C_CALLBACK)

/* Asynchronous I2C transfer with callback (returns immediately) */
static int i2c_mchp_transfer_cb(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
				uint16_t addr, i2c_callback_t cb, void *userdata)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (cb == NULL) {
		return -EINVAL;
	}

	return i2c_transfer_internal(dev, msgs, num_msgs, addr, cb, userdata);
}
#endif /* CONFIG_I2C_CALLBACK */

/* Configures controller mode and speed; called with the lock held */
static int i2c_configure_locked(const struct device *dev, uint32_t config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	int ret;

	i2c_enable(dev, false);

	if ((config & I2C_MODE_CONTROLLER) != 0) {
		i2c_setup_controller_mode(dev);
	}

	ret = i2c_apply_speed(dev, config);
	if (ret != 0) {
		return ret;
	}

	data->dev_config = config;
	i2c_enable(dev, true);
	i2c_set_bus_idle(dev);

	return 0;
}

#if defined(CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY)
/*
 * The PORT has no open-drain mode: drive the line low, or release it to its
 * external pull-up by making it an input.
 */
static void i2c_gpio_set_line(const struct gpio_dt_spec *line, int state)
{
	gpio_flags_t flags = (state != 0) ? GPIO_INPUT : GPIO_OUTPUT_LOW;

	(void)gpio_pin_configure(line->port, line->pin, flags);
}

static void i2c_gpio_set_scl(void *io_context, int state)
{
	const struct i2c_mchp_dev_config *cfg = io_context;

	i2c_gpio_set_line(&cfg->scl, state);
}

static void i2c_gpio_set_sda(void *io_context, int state)
{
	const struct i2c_mchp_dev_config *cfg = io_context;

	i2c_gpio_set_line(&cfg->sda, state);
}

static int i2c_gpio_get_sda(void *io_context)
{
	const struct i2c_mchp_dev_config *cfg = io_context;

	return (gpio_pin_get_raw(cfg->sda.port, cfg->sda.pin) > 0) ? 1 : 0;
}

/* Clocks SCL from GPIO until a target that holds SDA low releases it */
static int i2c_gpio_recover(const struct device *dev)
{
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	static const struct i2c_bitbang_io io = {
		.set_scl = i2c_gpio_set_scl,
		.set_sda = i2c_gpio_set_sda,
		.get_sda = i2c_gpio_get_sda,
	};
	struct i2c_bitbang bitbang;
	int ret;

	if ((cfg->scl.port == NULL) || (cfg->sda.port == NULL)) {
		return 0;
	}

	if (!gpio_is_ready_dt(&cfg->scl) || !gpio_is_ready_dt(&cfg->sda)) {
		LOG_ERR("SCL/SDA GPIO not ready");
		return -EIO;
	}

	i2c_gpio_set_line(&cfg->scl, 1);
	i2c_gpio_set_line(&cfg->sda, 1);

	i2c_bitbang_init(&bitbang, &io, (void *)cfg);
	ret = i2c_bitbang_recover_bus(&bitbang);
	if (ret != 0) {
		LOG_ERR("SDA still held low after bus recovery");
	}

	return ret;
}
#endif /* CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY */

/*
 * Performs I2C bus recovery: resets the peripheral, clocks SCL from GPIO when
 * scl-gpios and sda-gpios are set, then restores the controller configuration.
 */
static int i2c_mchp_recover(const struct device *dev)
{
	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	int recover_ret = 0;
	int ret;

	if (data->target_mode) {
		return -EBUSY;
	}

	k_sem_take(&data->lock, K_FOREVER);

	/* A protocol violation can hang the host state machine: only SWRST clears it */
	I2CM(dev).SERCOM_INTENCLR = SERCOM_I2CM_INTENCLR_Msk;
	i2c_reset(dev);

#if defined(CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY)
	recover_ret = i2c_gpio_recover(dev);
#endif /* CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY */

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("Failed to apply pinctrl: %d", ret);
		k_sem_give(&data->lock);
		return ret;
	}

	k_sem_reset(&data->sync_sem);

	i2c_set_runstandby(dev);
	ret = i2c_configure_locked(dev, data->dev_config);

	k_sem_give(&data->lock);

	return (ret != 0) ? ret : recover_ret;
}

/* Gets current I2C device configuration */
static int i2c_mchp_get_config(const struct device *dev, uint32_t *config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_mchp_dev_data *data = DEV_DATA(dev);

	if (config == NULL) {
		LOG_ERR("NULL config pointer");
		return -EINVAL;
	}

	if (I2C_SPEED_GET(data->dev_config) == 0) {
		LOG_ERR("Device not configured");
		return -ENODATA;
	}

	*config = data->dev_config;
	return 0;
}

/* Configures I2C controller mode and speed settings */
static int i2c_mchp_configure(const struct device *dev, uint32_t config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	int ret;

	if (data->target_mode) {
		LOG_ERR("Cannot configure in target mode");
		return -EBUSY;
	}

	k_sem_take(&data->lock, K_FOREVER);
	ret = i2c_configure_locked(dev, config);
	k_sem_give(&data->lock);

	return ret;
}

#if defined(CONFIG_I2C_TARGET)

/* Registers I2C as target device */
static int i2c_mchp_target_register(const struct device *dev, struct i2c_target_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_mchp_dev_data *data = DEV_DATA(dev);

	if (data->target_mode) {
		LOG_ERR("Already in target mode");
		return -EBUSY;
	}
	if ((cfg == NULL) || (cfg->callbacks == NULL)) {
		LOG_ERR("Invalid config");
		return -EINVAL;
	}
	if (cfg->address == 0) {
		LOG_ERR("Invalid address 0x00");
		return -EINVAL;
	}

	k_sem_take(&data->lock, K_FOREVER);

	/* Store pointer to original config - callbacks use CONTAINER_OF on this */
	data->tgt_cfg = cfg;
	data->first_read = false;
#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
	data->rx_len = 0;
	data->tx_len = 0;
	data->tx_pos = 0;
	data->tx_buf_ptr = NULL;
#endif /*CONFIG_I2C_TARGET_BUFFER_MODE*/

	i2c_enable(dev, false);
	i2c_setup_target_mode(dev);
	i2c_target_set_addr(dev, cfg->address);
	I2CS(dev).SERCOM_INTENSET = SERCOM_I2CS_INTENSET_Msk;

	data->target_mode = true;
	i2c_set_runstandby(dev);
	i2c_enable(dev, true);

	k_sem_give(&data->lock);
	return 0;
}

/* Unregisters I2C from target mode, returns to controller mode */
static int i2c_mchp_target_unregister(const struct device *dev, struct i2c_target_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_mchp_dev_data *data = DEV_DATA(dev);

	if (cfg == NULL) {
		LOG_ERR("NULL config");
		return -EINVAL;
	}
	if (!data->target_mode) {
		LOG_ERR("Not in target mode");
		return -EBUSY;
	}
	if (data->tgt_cfg != cfg) {
		LOG_ERR("Config mismatch");
		return -EINVAL;
	}

	k_sem_take(&data->lock, K_FOREVER);

	i2c_enable(dev, false);

	data->target_mode = false;
	data->tgt_cfg = NULL;

	i2c_setup_controller_mode(dev);
	i2c_set_runstandby(dev);
	i2c_enable(dev, true);
	i2c_set_bus_idle(dev);

	k_sem_give(&data->lock);
	return 0;
}
#endif /* CONFIG_I2C_TARGET */

/* Initializes I2C peripheral */
static int i2c_mchp_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_mchp_dev_data *data = DEV_DATA(dev);
	const struct i2c_mchp_dev_config *cfg = DEV_CFG(dev);
	int ret;

	ret = clock_control_on(DEVICE_DT_GET(DT_NODELABEL(clock)), cfg->clk.gclk_sys);
	if ((ret != 0) && (ret != -EALREADY)) {
		LOG_ERR("Failed to enable GCLK: %d", ret);
		return ret;
	}

	ret = clock_control_on(DEVICE_DT_GET(DT_NODELABEL(clock)), cfg->clk.mclk_sys);
	if ((ret != 0) && (ret != -EALREADY)) {
		LOG_ERR("Failed to enable MCLK: %d", ret);
		return ret;
	}

	i2c_reset(dev);
	k_sem_init(&data->lock, 1, 1);
	k_sem_init(&data->sync_sem, 0, 1);
	data->target_mode = false;

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("Failed to apply pinctrl: %d", ret);
		return ret;
	}

	ret = i2c_configure(dev, I2C_MODE_CONTROLLER | i2c_map_dt_bitrate(cfg->bitrate));
	if (ret != 0) {
		LOG_ERR("Failed to configure: %d", ret);
		return ret;
	}

#if defined(CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY)
	/* A target reset in the middle of a read can still hold SDA low */
	if (cfg->recover_bus_on_init) {
		ret = i2c_mchp_recover(dev);
		if (ret != 0) {
			LOG_WRN("Bus recovery failed: %d", ret);
		}
	}
#endif /* CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY */

#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
	data->dev = dev;

	if (cfg->dma.dma_dev != NULL) {
		if (cfg->dma.tx_dma_channel == 0xFF || cfg->dma.rx_dma_channel == 0xFF) {
			LOG_ERR("Invalid DMA channel configuration");
			return -EINVAL;
		}

		if (!device_is_ready(cfg->dma.dma_dev)) {
			LOG_ERR("DMA device not ready");
			return -ENODEV;
		}

		int ch = cfg->dma.tx_dma_channel;

		ret = dma_request_channel(cfg->dma.dma_dev, &ch);
		if (ret < 0) {
			LOG_ERR("TX DMA channel %d request failed: %d", ch, ret);
			return ret;
		}

		ch = cfg->dma.rx_dma_channel;
		ret = dma_request_channel(cfg->dma.dma_dev, &ch);
		if (ret < 0) {
			LOG_ERR("RX DMA channel %d request failed: %d", ch, ret);
			return ret;
		}
	}
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/

	i2c_enable(dev, false);
	cfg->irq_config_func(dev);
	i2c_set_runstandby(dev);
	i2c_enable(dev, true);
	i2c_set_bus_idle(dev);

	return 0;
}

static DEVICE_API(i2c, i2c_mchp_api) = {
	.configure = i2c_mchp_configure,
	.get_config = i2c_mchp_get_config,
	.transfer = i2c_mchp_transfer,
#if defined(CONFIG_I2C_TARGET)
	.target_register = i2c_mchp_target_register,
	.target_unregister = i2c_mchp_target_unregister,
#endif /*CONFIG_I2C_TARGET*/
#if defined(CONFIG_I2C_CALLBACK)
	.transfer_cb = i2c_mchp_transfer_cb,
#endif /*CONFIG_I2C_CALLBACK*/
	.recover_bus = i2c_mchp_recover,
};

#define I2C_MCHP_IRQ_CONNECT(idx, inst)                                                            \
	IRQ_CONNECT(DT_INST_IRQ_BY_IDX(inst, idx, irq), DT_INST_IRQ_BY_IDX(inst, idx, priority),   \
		    i2c_mchp_isr, DEVICE_DT_INST_GET(inst), 0);                                    \
	irq_enable(DT_INST_IRQ_BY_IDX(inst, idx, irq))

#define I2C_MCHP_IRQ_HANDLER(n)                                                                    \
	static void i2c_mchp_irq_config_##n(const struct device *dev)                              \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		LISTIFY(DT_INST_NUM_IRQS(n),                                                       \
			I2C_MCHP_IRQ_CONNECT,                                                      \
			(;),                                                                       \
			n);                           \
	}

#define I2C_MCHP_CLOCK_INIT(n)                                                                     \
	.clk.mclk_sys = (void *)(DT_INST_CLOCKS_CELL_BY_NAME(n, mclk, subsystem)),                 \
	.clk.gclk_sys = (void *)(DT_INST_CLOCKS_CELL_BY_NAME(n, gclk, subsystem)),

#if defined(CONFIG_I2C_MCHP_DMA_DRIVEN)
#define I2C_MCHP_DMA_INIT(n)                                                                       \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, dmas),                                                \
		(                                                                                  \
			.dma.dma_dev = DEVICE_DT_GET(MCHP_DT_INST_DMA_CTLR(n, tx)),                \
			.dma.tx_dma_request = MCHP_DT_INST_DMA_TRIGSRC(n, tx),                     \
			.dma.tx_dma_channel = MCHP_DT_INST_DMA_CHANNEL(n, tx),                     \
			.dma.rx_dma_request = MCHP_DT_INST_DMA_TRIGSRC(n, rx),                     \
			.dma.rx_dma_channel = MCHP_DT_INST_DMA_CHANNEL(n, rx),                     \
		),                                                                                 \
		(                                                                                  \
			.dma.dma_dev = NULL,                                                       \
		)                                                                                  \
	)
#else
#define I2C_MCHP_DMA_INIT(n)
#endif /*CONFIG_I2C_MCHP_DMA_DRIVEN*/

#if defined(CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY)
#define I2C_MCHP_RECOVERY_INIT(n)                                                                  \
	.scl = GPIO_DT_SPEC_INST_GET_OR(n, scl_gpios, {0}),                                        \
	.sda = GPIO_DT_SPEC_INST_GET_OR(n, sda_gpios, {0}),                                        \
	.recover_bus_on_init = DT_INST_PROP(n, recover_bus_on_init),
#else
#define I2C_MCHP_RECOVERY_INIT(n)
#endif /* CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY */

#define I2C_MCHP_RECOVERY_CHECK(n)                                                                 \
	BUILD_ASSERT(!DT_INST_PROP(n, recover_bus_on_init) ||                                      \
			     (DT_INST_NODE_HAS_PROP(n, scl_gpios) &&                               \
			      DT_INST_NODE_HAS_PROP(n, sda_gpios)),                                \
		     "I2C node " DT_NODE_FULL_NAME(DT_DRV_INST(n))                                 \
		     " has recover-bus-on-init but is missing scl-gpios or sda-gpios");          \
	BUILD_ASSERT(!DT_INST_PROP(n, recover_bus_on_init) ||                                      \
			     IS_ENABLED(CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY),                   \
		     "I2C node " DT_NODE_FULL_NAME(DT_DRV_INST(n))                                 \
		     " has recover-bus-on-init but CONFIG_I2C_MCHP_SERCOM_G1_BUS_RECOVERY is off")

#define I2C_MCHP_CONFIG_INIT(n)                                                                    \
	static const struct i2c_mchp_dev_config i2c_mchp_cfg_##n = {                               \
		.regs = (sercom_registers_t *)DT_INST_REG_ADDR(n),                                 \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.bitrate = DT_INST_PROP(n, clock_frequency),                                       \
		.irq_config_func = i2c_mchp_irq_config_##n,                                        \
		.run_in_standby = DT_INST_PROP(n, run_in_standby_en),                              \
		I2C_MCHP_CLOCK_INIT(n) I2C_MCHP_DMA_INIT(n) I2C_MCHP_RECOVERY_INIT(n)}

#define I2C_MCHP_DEVICE_INIT(n)                                                                    \
	I2C_MCHP_RECOVERY_CHECK(n);                                                                \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static void i2c_mchp_irq_config_##n(const struct device *dev);                             \
	I2C_MCHP_CONFIG_INIT(n);                                                                   \
	static struct i2c_mchp_dev_data i2c_mchp_data_##n;                                         \
	I2C_DEVICE_DT_INST_DEFINE(n, i2c_mchp_init, NULL, &i2c_mchp_data_##n, &i2c_mchp_cfg_##n,   \
				  POST_KERNEL, CONFIG_I2C_INIT_PRIORITY, &i2c_mchp_api);           \
	I2C_MCHP_IRQ_HANDLER(n)

DT_INST_FOREACH_STATUS_OKAY(I2C_MCHP_DEVICE_INIT)
