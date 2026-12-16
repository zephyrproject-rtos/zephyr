/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_ads7142

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "ads7142.h"

LOG_MODULE_REGISTER(ADS7142, CONFIG_SENSOR_LOG_LEVEL);

int ads7142_reg_write(const struct device *dev, uint8_t reg_addr, uint8_t buf)
{
	const struct ads7142_config *cfg = dev->config;
	uint8_t msg[3] = {ADS7142_OP_SINGLE_REG_WRITE, reg_addr, buf};

	return i2c_write_dt(&cfg->i2c, msg, sizeof(msg));
}

int ads7142_reg_read(const struct device *dev, uint8_t reg_addr, uint8_t *buf)
{
	const struct ads7142_config *cfg = dev->config;
	uint8_t msg[2] = {ADS7142_OP_SINGLE_REG_READ, reg_addr};

	return i2c_write_read_dt(&cfg->i2c, msg, sizeof(msg), buf, 1);
}

int ads7142_block_write(const struct device *dev, uint8_t start_reg, const uint8_t *data,
			size_t len)
{
	const struct ads7142_config *cfg = dev->config;
	uint8_t msg[2 + ADS7142_BLOCK_WRITE_MAX];

	if (len > sizeof(msg) - 2) {
		return -EINVAL;
	}

	msg[0] = ADS7142_OP_BLOCK_WRITE;
	msg[1] = start_reg;
	memcpy(&msg[2], data, len);

	return i2c_write_dt(&cfg->i2c, msg, len + 2);
}

int ads7142_block_read(const struct device *dev, uint8_t start_reg, uint8_t *buf, size_t len)
{
	const struct ads7142_config *cfg = dev->config;
	uint8_t msg[2] = {ADS7142_OP_BLOCK_READ, start_reg};

	return i2c_write_read_dt(&cfg->i2c, msg, 2, buf, len);
}

/**
 * @brief Soft reset: unlock WKEY, write DEVICE_RESET, lock WKEY again.
 *
 * Ignored by the device while a sequence runs, so abort first. Does not start
 * the offset calibration.
 *
 * @param dev ADS7142 device.
 *
 * @return 0 on success, negative errno from the I2C driver otherwise.
 */
static int ads7142_soft_reset(const struct device *dev)
{
	int err = 0;

	err = ads7142_reg_write(dev, ADS7142_REG_WKEY, ADS7142_CMD_WKEY_RESET_UNLOCK);
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_DEVICE_RESET, ADS7142_CMD_DEVICE_RESET);
	}
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_WKEY, ADS7142_CMD_WKEY_LOCK);
	}

	return err;
}

/**
 * @brief Convert all channels once while the device is locked.
 *
 * Single channel: one read frame starts and returns the CH0 conversion.
 * Dual channel: SEQ_START, read both results, abort the sequence again.
 * Caller holds data->lock.
 *
 * @param dev ADS7142 device.
 *
 * @retval 0    Success, results in ch0_raw / ch1_raw.
 * @retval -EIO I2C error.
 */
static int ads7142_sample_fetch_locked(const struct device *dev)
{
	struct ads7142_data *data = dev->data;
	const struct ads7142_config *cfg = dev->config;
	uint8_t buf[4] = {0};
	int err = 0;

	if (cfg->dual_channel) {
		err = ads7142_reg_write(dev, ADS7142_REG_START_SEQUENCE, ADS7142_CMD_SEQ_START);
		if (err == 0) {
			err = i2c_read_dt(&cfg->i2c, buf, 4);
		}
		if (ads7142_abort_sequence(dev) < 0 && err == 0) {
			err = -EIO;
		}
	} else {
		err = i2c_read_dt(&cfg->i2c, buf, 2);
	}
	if (err < 0) {
		LOG_ERR("Could not read ADS7142: %d", err);
		return -EIO;
	}

	data->ch0_raw = sys_get_be16(&buf[0]) >> 4;
	data->ch1_raw = sys_get_be16(&buf[2]) >> 4;

	return 0;
}

/**
 * @brief Convert all channels once (sensor API sample_fetch, manual mode only).
 *
 * @param dev  ADS7142 device.
 * @param chan Only SENSOR_CHAN_ALL.
 *
 * @retval 0        Success, results in ch0_raw / ch1_raw.
 * @retval -ENOTSUP chan is not SENSOR_CHAN_ALL, or autonomous mode (values come
 *                  with the alerts).
 * @retval -EIO     I2C error.
 */
static int ads7142_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct ads7142_data *data = dev->data;
	int err;

	if (chan != SENSOR_CHAN_ALL || IS_ENABLED(CONFIG_ADS7142_MODE_AUTONOMOUS)) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	err = ads7142_sample_fetch_locked(dev);
	k_mutex_unlock(&data->lock);

	return err;
}

/**
 * @brief Return the last stored voltage of a channel (sensor API channel_get).
 *
 * Manual mode: result of the last sample_fetch. Autonomous mode: the value
 * that tripped the channel's last alert, 0 V before the first one.
 *
 * @param dev  ADS7142 device.
 * @param chan SENSOR_CHAN_VOLTAGE / SENSOR_CHAN_ADS7142_VOLTAGE_CH0 or _CH1.
 * @param val  Voltage in volts.
 *
 * @retval 0        Success.
 * @retval -ENOTSUP Unsupported channel, or CH1 without dual-channel.
 */
static int ads7142_channel_get(const struct device *dev, enum sensor_channel chan,
			       struct sensor_value *val)
{
	struct ads7142_data *data = dev->data;
	const struct ads7142_config *cfg = dev->config;
	int ret = -ENOTSUP;

	/* The worker or a fetch in another thread may be writing the values */
	k_mutex_lock(&data->lock, K_FOREVER);
	switch ((int)chan) {
	case SENSOR_CHAN_VOLTAGE:
	case SENSOR_CHAN_ADS7142_VOLTAGE_CH0:
		ret = sensor_value_from_micro(val, ads7142_code_to_uv(cfg, data->ch0_raw));
		break;
	case SENSOR_CHAN_ADS7142_VOLTAGE_CH1:
		if (cfg->dual_channel) {
			ret = sensor_value_from_micro(val, ads7142_code_to_uv(cfg, data->ch1_raw));
		}
		break;
	default:
		break;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static DEVICE_API(sensor, ads7142_driver_api) = {
	.sample_fetch = ads7142_sample_fetch,
	.channel_get = ads7142_channel_get,
#ifdef CONFIG_ADS7142_TRIGGER
	.attr_set = ads7142_attr_set,
	.attr_get = ads7142_attr_get,
	.trigger_set = ads7142_trigger_set,
#endif
};

/**
 * @brief Read a register and compare it with the expected value.
 *
 * @param dev      ADS7142 device.
 * @param reg      Register address.
 * @param expected Expected value.
 *
 * @retval 0    Value matches.
 * @retval -EIO Mismatch (logged).
 * @return Other negative errno from the I2C driver.
 */
static int ads7142_reg_verify(const struct device *dev, uint8_t reg, uint8_t expected)
{
	uint8_t val;
	int err;

	err = ads7142_reg_read(dev, reg, &val);
	if (err < 0) {
		return err;
	}

	LOG_DBG("reg 0x%02x = 0x%02x", reg, val);

	if (val != expected) {
		LOG_ERR("reg 0x%02x: read 0x%02x, expected 0x%02x", reg, val, expected);
		return -EIO;
	}

	return 0;
}

int ads7142_setup_channels(const struct device *dev, uint8_t opmode)
{
	const struct ads7142_config *cfg = dev->config;
	int err;

	uint8_t chan = ADS7142_CMD_AUTO_SEQ_CH0;

	if (cfg->dual_channel) {
		chan |= ADS7142_CMD_AUTO_SEQ_CH1;
	}

	err = ads7142_reg_write(dev, ADS7142_REG_CHANNEL_INPUT_CFG,
				ADS7142_CMD_CH_INPUT_CFG_2CH_SINGLE_ENDED);
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_AUTO_SEQ_CHAN, chan);
	}
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_OPMODE_SEL, opmode);
	}
	if (err == 0) {
		err = ads7142_reg_verify(dev, ADS7142_REG_OPMODE_SEL, opmode);
	}
	if (err < 0) {
		LOG_ERR("Channel/opmode config failed: %d", err);
	}

	return err;
}

int ads7142_wait_ready(const struct device *dev, uint32_t no_busy_delay_us)
{
	const struct ads7142_config *cfg = dev->config;
	k_timepoint_t deadline;

	if (cfg->busy_gpio.port == NULL) {
		k_sleep(K_USEC(no_busy_delay_us));
		return 0;
	}

	deadline = sys_timepoint_calc(K_USEC(CONFIG_ADS7142_READY_TIMEOUT_US));
	while (gpio_pin_get_dt(&cfg->busy_gpio) > 0) {
		if (sys_timepoint_expired(deadline)) {
			LOG_ERR("BUSY still high after %d us", CONFIG_ADS7142_READY_TIMEOUT_US);
			return -ETIMEDOUT;
		}
		k_sleep(K_USEC(100));
	}
	return 0;
}

int ads7142_abort_sequence(const struct device *dev)
{
	int err = ads7142_reg_write(dev, ADS7142_REG_ABORT_SEQUENCE, ADS7142_CMD_SEQ_ABORT);

	if (err == 0) {
		err = ads7142_wait_ready(dev, ADS7142_SEQ_STOP_TIME_US);
	}
	return err;
}

/**
 * @brief Bring the chip into a known state, independent of the mode.
 *
 * Configures busy-gpios, aborts a sequence that may still run from before an
 * MCU reset (a soft reset is ignored otherwise), soft resets the chip and
 * runs the offset calibration.
 *
 * @param dev ADS7142 device.
 *
 * @retval 0          Success.
 * @retval -ENODEV    I2C bus or BUSY gpio not ready.
 * @retval -ETIMEDOUT Offset calibration did not finish.
 * @return Other negative errno from the I2C or gpio driver.
 */
static int ads7142_chip_init(const struct device *dev)
{
	int err = 0;
	const struct ads7142_config *cfg = dev->config;

	if (!device_is_ready(cfg->i2c.bus)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->i2c.bus);
		return -ENODEV;
	}

	if (cfg->busy_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&cfg->busy_gpio)) {
			LOG_ERR_DEVICE_NOT_READY(cfg->busy_gpio.port);
			return -ENODEV;
		}

		err = gpio_pin_configure_dt(&cfg->busy_gpio, GPIO_INPUT);
		if (err < 0) {
			LOG_ERR("Could not configure BUSY gpio: %d", err);
			return err;
		}
	}

	err = ads7142_abort_sequence(dev);
	if (err == 0) {
		err = ads7142_soft_reset(dev);
	}
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_OFFSET_CAL, ADS7142_CMD_TRIG_OFFCAL);
	}
	if (err == 0) {
		err = ads7142_wait_ready(dev, CONFIG_ADS7142_READY_TIMEOUT_US);
	}
	if (err < 0) {
		LOG_ERR("Reset/Offset calibration failed. ERR: %d", err);
	}
	return err;
}

/**
 * @brief Device init: chip init, mode init, ALERT interrupt.
 *
 * @param dev ADS7142 device.
 *
 * @return 0 on success, negative errno otherwise (device not ready).
 */
static int ads7142_init(const struct device *dev)
{
	int err = 0;
	const struct ads7142_config *cfg = dev->config;
	struct ads7142_data *data = dev->data;

	k_mutex_init(&data->lock);

	err = ads7142_chip_init(dev);
	if (err < 0) {
		return err;
	}

	if (IS_ENABLED(CONFIG_ADS7142_MODE_AUTONOMOUS)) {
		err = ads7142_autonomous_init(dev);
	} else {
		err = ads7142_setup_channels(
			dev, cfg->dual_channel ? ADS7142_CMD_SEL_OPMODE_MANUAL_WITH_AUTO_SEQ
					       : ADS7142_CMD_SEL_OPMODE_MANUAL_CH0_ONLY);
	}
	if (err < 0) {
		LOG_ERR("Mode init failed: %d", err);
		return err;
	}

#ifdef CONFIG_ADS7142_TRIGGER
	if (cfg->alert_gpio.port != NULL) {
		err = ads7142_init_interrupt(dev);
		if (err < 0) {
			LOG_ERR("Could not initialize interrupt: %d", err);
			return err;
		}
	}
#endif

	return 0;
}

#define ADS7142_DEFINE(inst)                                                                       \
	BUILD_ASSERT(DT_INST_PROP(inst, avdd_microvolt) > 0,                                       \
		     "ADS7142 avdd-microvolt must be greater than 0");                             \
                                                                                                   \
	static struct ads7142_data ads7142_data##inst;                                             \
                                                                                                   \
	static const struct ads7142_config ads7142_config##inst = {                                \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.avdd_uv = DT_INST_PROP(inst, avdd_microvolt),                                     \
		.dual_channel = DT_INST_PROP(inst, dual_channel),                                  \
		.busy_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, busy_gpios, {0}),                      \
		IF_ENABLED(CONFIG_ADS7142_TRIGGER,						   \
			   (.alert_gpio =							   \
				GPIO_DT_SPEC_INST_GET_OR(inst, alert_gpios, { 0 }),)) };       \
                                                                                                   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, ads7142_init, NULL, &ads7142_data##inst,                \
				     &ads7142_config##inst, POST_KERNEL,                           \
				     CONFIG_SENSOR_INIT_PRIORITY, &ads7142_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ADS7142_DEFINE)
