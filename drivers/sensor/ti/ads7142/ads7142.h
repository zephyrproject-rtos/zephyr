/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_TI_ADS7142_ADS7142_H_
#define ZEPHYR_DRIVERS_SENSOR_TI_ADS7142_ADS7142_H_

#include <zephyr/device.h>
#include <zephyr/sys/util.h>
#include <zephyr/types.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/sensor/ads7142.h>

/* Registers and OP codes */
/* OP codes*/
#define ADS7142_OP_SINGLE_REG_READ          0x10
#define ADS7142_OP_SINGLE_REG_WRITE         0x08
#define ADS7142_OP_SET_BIT                  0x18
#define ADS7142_OP_CLEAR_BIT                0x20
#define ADS7142_OP_BLOCK_READ               0x30
#define ADS7142_OP_BLOCK_WRITE              0x28
/* Reset registers */
#define ADS7142_REG_WKEY                    0x17
#define ADS7142_REG_DEVICE_RESET            0x14
/* Functional mode selection registers*/
#define ADS7142_REG_OFFSET_CAL              0x15
#define ADS7142_REG_OPMODE_SEL              0x1C
#define ADS7142_REG_OPMODE_I2CMODE_STATUS   0x00
/* Input Config register*/
#define ADS7142_REG_CHANNEL_INPUT_CFG       0x24
/* Analog mux and sequence registers*/
#define ADS7142_REG_AUTO_SEQ_CHAN           0x20
#define ADS7142_REG_START_SEQUENCE          0x1E
#define ADS7142_REG_ABORT_SEQUENCE          0x1F
#define ADS7142_REG_SEQUENCE_STATUS         0x04
/* Oscillator and clock registers */
#define ADS7142_REG_OSC_SEL                 0x18
#define ADS7142_REG_NCLK_SEL                0x19
/* Data buffer control register */
#define ADS7142_REG_DATA_BUFFER_OPMODE      0x2C
#define ADS7142_REG_DOUT_FORMAT_CFG         0x28
#define ADS7142_REG_DATA_BUFFER_STATUS      0x01
/* Accumulator control registers */
#define ADS7142_REG_ACC_EN                  0x30
#define ADS7142_REG_ACC_CH0_LSB             0x08
#define ADS7142_REG_ACC_CH0_MSB             0x09
#define ADS7142_REG_ACC_CH1_LSB             0x0A
#define ADS7142_REG_ACC_CH1_MSB             0x0B
#define ADS7142_REG_ACC_STATUS              0x02
/* Digital window comparator control registers */
#define ADS7142_REG_ALERT_DWC_EN            0x37
#define ADS7142_REG_ALERT_CHEN              0x34
#define ADS7142_REG_DWC_HTH_CH0_LSB         0x38
#define ADS7142_REG_DWC_HTH_CH0_MSB         0x39
#define ADS7142_REG_DWC_LTH_CH0_LSB         0x3A
#define ADS7142_REG_DWC_LTH_CH0_MSB         0x3B
#define ADS7142_REG_DWC_HYS_CH0             0x40
#define ADS7142_REG_DWC_HTH_CH1_MSB         0x3D
#define ADS7142_REG_DWC_HTH_CH1_LSB         0x3C
#define ADS7142_REG_DWC_LTH_CH1_MSB         0x3F
#define ADS7142_REG_DWC_LTH_CH1_LSB         0x3E
#define ADS7142_REG_DWC_HYS_CH1             0x41
#define ADS7142_REG_PRE_ALT_MAX_EVENT_COUNT 0x36
#define ADS7142_REG_ALERT_TRIG_CHID         0x03
#define ADS7142_REG_ALERT_LOW_FLAGS         0x0C
#define ADS7142_REG_ALERT_HIGH_FLAGS        0x0E

/* Command Values*/
#define ADS7142_CMD_SEQ_START                     BIT(0)
#define ADS7142_CMD_SEQ_ABORT                     BIT(0)
#define ADS7142_CMD_TRIG_OFFCAL                   BIT(0)
#define ADS7142_CMD_CH_INPUT_CFG_2CH_SINGLE_ENDED (BIT(1) | BIT(0))

#define ADS7142_CMD_SEL_OPMODE_MANUAL_CH0_ONLY       0x00
#define ADS7142_CMD_SEL_OPMODE_MANUAL_WITH_AUTO_SEQ  BIT(2)
#define ADS7142_CMD_SEL_OPMODE_AUTO_MONITOR_AUTO_SEQ (BIT(2) | BIT(1))
#define ADS7142_CMD_SEL_OPMODE_HIGH_PRECISION        (BIT(2) | BIT(1) | BIT(0))

#define ADS7142_CMD_AUTO_SEQ_CH0 BIT(0)
#define ADS7142_CMD_AUTO_SEQ_CH1 BIT(1)

#define ADS7142_CMD_OSC_HIGH_SPEED   0x00
#define ADS7142_CMD_OSC_LOW_POWER    BIT(0)
#define ADS7142_CMD_OSC_NCLK_LP_FAST 18

#define ADS7142_CMD_BUFFER_PRE_ALERT  BIT(2)
#define ADS7142_CMD_BUFFER_POST_ALERT (BIT(2) | BIT(1))

#define ADS7142_CMD_RESET_CH0_FLAG BIT(0)
#define ADS7142_CMD_RESET_CH1_FLAG BIT(1)

#define ADS7142_CMD_ALERT_EN_CH0 BIT(0)
#define ADS7142_CMD_ALERT_EN_CH1 BIT(1)

#define ADS7142_CMD_DOUT_FORMAT_CH_ID_VALID BIT(1)

#define ADS7142_CMD_WKEY_RESET_UNLOCK 0x0A
#define ADS7142_CMD_WKEY_LOCK         0x00
#define ADS7142_CMD_DEVICE_RESET      BIT(0)
#define ADS7142_CMD_ALERT_DWC_EN      BIT(0)

#define ADS7142_BUF_WORDCOUNT_MASK GENMASK(4, 0)
#define ADS7142_BUF_ENTRY_VALID    BIT(0)
#define ADS7142_BUF_ENTRY_CH_ID    GENMASK(3, 1)
#define ADS7142_BUF_MAX_ENTRIES    16

/* 12-bit codes, full scale = AVDD */
#define ADS7142_FULL_SCALE      4096
#define ADS7142_CODE_MAX        0xFFF
#define ADS7142_THRESH_MSB_MASK GENMASK(3, 0)
#define ADS7142_HYS_MAX         0x3F

#define ADS7142_BLOCK_WRITE_MAX 8

/* Worst case until a running sequence has stopped after ABORT:
 * one LPO cycle, 18 x tLPO max (300 us). Used without busy-gpios.
 */
#define ADS7142_SEQ_STOP_TIME_US 5400

struct ads7142_data {
	uint16_t ch0_raw;
	uint16_t ch1_raw;
	struct k_mutex lock;

#ifdef CONFIG_ADS7142_TRIGGER
	const struct device *dev;

	struct gpio_callback alert_cb;
	uint8_t alert_low_flags;
	uint8_t alert_high_flags;
	uint8_t alert_retries;

	const struct sensor_trigger *alert_trigger;
	sensor_trigger_handler_t alert_handler;

#if defined(CONFIG_ADS7142_TRIGGER_OWN_THREAD)
	K_KERNEL_STACK_MEMBER(thread_stack, CONFIG_ADS7142_THREAD_STACK_SIZE);
	struct k_thread thread;
	struct k_sem gpio_sem;
#elif defined(CONFIG_ADS7142_TRIGGER_GLOBAL_THREAD)
	struct k_work work;
#endif
#endif /* CONFIG_ADS7142_TRIGGER */
};

struct ads7142_config {
	struct i2c_dt_spec i2c;
	uint32_t avdd_uv;
	bool dual_channel;
	struct gpio_dt_spec busy_gpio;
#ifdef CONFIG_ADS7142_TRIGGER
	struct gpio_dt_spec alert_gpio;
#endif
};

static inline int64_t ads7142_code_to_uv(const struct ads7142_config *cfg, uint16_t code)
{
	return ((int64_t)code * cfg->avdd_uv) / ADS7142_FULL_SCALE;
}

static inline int64_t ads7142_uv_to_code(const struct ads7142_config *cfg, int64_t uv)
{
	return (uv * ADS7142_FULL_SCALE) / cfg->avdd_uv;
}

/**
 * @brief ALERT_CHEN value with the comparators of all configured channels enabled.
 * @return Bit mask for ADS7142_REG_ALERT_CHEN.
 */
static inline uint8_t ads7142_alert_chan_all(const struct ads7142_config *cfg)
{
	return ADS7142_CMD_ALERT_EN_CH0 | (cfg->dual_channel ? ADS7142_CMD_ALERT_EN_CH1 : 0);
}

#ifdef CONFIG_ADS7142_TRIGGER
/**
 * @brief Start or stop threshold monitoring (sensor API trigger_set).
 *
 * Always stops first: ALERT interrupt off, sequence aborted, chip flags
 * cleared. With a handler, all channels are re-armed (ALERT_CHEN = all,
 * stored alert flags reset) and the sequence is started. With NULL,
 * monitoring stays stopped and ALERT_SOURCE keeps its value.
 *
 * @param dev     ADS7142 device.
 * @param trig    Trigger, only SENSOR_TRIG_THRESHOLD is supported.
 * @param handler Called from the worker on each alert, NULL to stop.
 *
 * @retval 0        Success.
 * @retval -ENOTSUP No alert-gpios, other trigger type or not in autonomous mode.
 * @retval -EIO     I2C error.
 */
int ads7142_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			sensor_trigger_handler_t handler);

/**
 * @brief Set a window comparator attribute (sensor API attr_set).
 *
 * While a handler is set the sequence is aborted before the write and restarted
 * afterwards, as long as a channel is left to monitor.
 *
 * @param dev  ADS7142 device.
 * @param chan SENSOR_CHAN_VOLTAGE, SENSOR_CHAN_ADS7142_VOLTAGE_CH0 or _CH1.
 * @param attr SENSOR_ATTR_UPPER_THRESH, SENSOR_ATTR_LOWER_THRESH or
 * SENSOR_ATTR_HYSTERESIS in volts
 * @param val  Value in volts.
 *
 * @retval 0        Success.
 * @retval -ENOTSUP Unsupported channel or attribute, or not in autonomous mode.
 * @retval -EINVAL  Value negative or out of the register range.
 * @retval -EIO     I2C error.
 */
int ads7142_attr_set(const struct device *dev, enum sensor_channel chan, enum sensor_attribute attr,
		     const struct sensor_value *val);

/**
 * @brief Read back an attribute (sensor API attr_get).
 *
 * @param dev  ADS7142 device.
 * @param chan SENSOR_CHAN_VOLTAGE, SENSOR_CHAN_ADS7142_VOLTAGE_CH0 or _CH1.
 * @param attr SENSOR_ATTR_UPPER_THRESH, SENSOR_ATTR_LOWER_THRESH,
 * SENSOR_ATTR_HYSTERESIS or SENSOR_ATTR_ADS7142_ALERT_SOURCE
 * @param val  Result in volts, or +1/-1/0 for ALERT_SOURCE.
 *
 * @retval 0        Success.
 * @retval -ENOTSUP Unsupported channel or attribute, or not in autonomous mode.
 * @retval -EIO     I2C error.
 */
int ads7142_attr_get(const struct device *dev, enum sensor_channel chan, enum sensor_attribute attr,
		     struct sensor_value *val);

/**
 * @brief Configure the ALERT gpio, its callback and the worker.
 *
 * Creates the driver thread or initialises the work item, depending on the
 * trigger mode, and enables the ALERT interrupt.
 *
 * @param dev ADS7142 device with alert-gpios.
 *
 * @retval 0       Success.
 * @retval -ENODEV ALERT gpio not ready.
 * @retval -EIO    Callback could not be added.
 * @return Other negative errno from gpio_pin_configure_dt().
 */
int ads7142_init_interrupt(const struct device *dev);
#endif

/**
 * @brief Write one register (single register write opcode).
 *
 * @param dev      ADS7142 device.
 * @param reg_addr Register address.
 * @param buf      Value to write.
 *
 * @return 0 on success, negative errno from the I2C driver otherwise.
 */
int ads7142_reg_write(const struct device *dev, uint8_t reg_addr, uint8_t buf);

/**
 * @brief Read one register (single register read opcode).
 *
 * @param dev      ADS7142 device.
 * @param reg_addr Register address.
 * @param buf      Read value.
 *
 * @return 0 on success, negative errno from the I2C driver otherwise.
 */
int ads7142_reg_read(const struct device *dev, uint8_t reg_addr, uint8_t *buf);

/**
 * @brief Configure the inputs, the channel sequence and the operating mode.
 *
 * Both inputs single ended, CH1 added to the sequence with dual-channel.
 * The written operating mode is read back and verified.
 *
 * @param dev    ADS7142 device.
 * @param opmode Value for OPMODE_SEL (ADS7142_CMD_SEL_OPMODE_*).
 *
 * @retval 0    Success.
 * @retval -EIO Read back mismatch.
 * @return Other negative errno from the I2C driver.
 */
int ads7142_setup_channels(const struct device *dev, uint8_t opmode);

/**
 * @brief Write consecutive registers in one I2C transfer (block write opcode).
 *
 * @param dev       ADS7142 device.
 * @param start_reg First register address.
 * @param data      Values to write.
 * @param len       Number of registers, at most ADS7142_BLOCK_WRITE_MAX.
 *
 * @retval 0       Success.
 * @retval -EINVAL len too large.
 * @return Other negative errno from the I2C driver.
 */
int ads7142_block_write(const struct device *dev, uint8_t start_reg, const uint8_t *data,
			size_t len);

/**
 * @brief Read consecutive registers (block read opcode).
 *
 * @param dev       ADS7142 device.
 * @param start_reg First register address.
 * @param buf       Read values.
 * @param len       Number of registers.
 *
 * @return 0 on success, negative errno from the I2C driver otherwise.
 */
int ads7142_block_read(const struct device *dev, uint8_t start_reg, uint8_t *buf, size_t len);

/**
 * @brief Wait until BUSY/RDY is low.
 *
 * Polls busy-gpios every 100 us, at most CONFIG_ADS7142_READY_TIMEOUT_US.
 * Without busy-gpios it sleeps for no_busy_delay_us instead.
 *
 * @param dev              ADS7142 device.
 * @param no_busy_delay_us Fixed delay used without busy-gpios.
 *
 * @retval 0          Device ready (or delay elapsed).
 * @retval -ETIMEDOUT BUSY still high after the timeout.
 */
int ads7142_wait_ready(const struct device *dev, uint32_t no_busy_delay_us);

/**
 * @brief Abort the sequence and wait until the device has actually stopped.
 *
 * A SEQ_START sent before BUSY is low again (about 2 ms) is ignored by the
 * device, so this waits for BUSY low (or ADS7142_SEQ_STOP_TIME_US without
 * busy-gpios). Harmless if no sequence is running.
 *
 * @param dev ADS7142 device.
 *
 * @return 0 on success, negative errno from ads7142_reg_write() or
 *         ads7142_wait_ready() otherwise.
 */
int ads7142_abort_sequence(const struct device *dev);

/**
 * @brief Configure autonomous monitoring mode.
 *
 * Auto-sequence opmode, low power oscillator, pre-alert buffer with channel
 * id and valid bit, wide open windows, flags cleared, comparators of all
 * channels enabled. The sequence is not started (see ads7142_trigger_set()).
 *
 * @param dev ADS7142 device.
 *
 * @retval 0       Success.
 * @retval -EINVAL No alert-gpios in the devicetree.
 * @return Other negative errno from the I2C driver.
 */
int ads7142_autonomous_init(const struct device *dev);

#endif /* ZEPHYR_DRIVERS_SENSOR_TI_ADS7142_ADS7142_H_ */
