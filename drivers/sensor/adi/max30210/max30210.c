/*
 * Copyright (c) 2025 Analog Devices Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT adi_max30210

#include <zephyr/device.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/drivers/sensor.h>
#include "max30210.h"
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(MAX30210, CONFIG_SENSOR_LOG_LEVEL);

#define MAX30210_POWER_UP_DELAY_US 1000

/**
 * @brief Read from MAX30210 register
 *
 * @param dev Device Pointer
 * @param reg_addr Register Address
 * @param val Value Pointer
 * @param length Number of Bytes to Read
 * @return int 0 on success, negative error code on failure
 */
int max30210_reg_read(const struct device *dev, uint8_t reg_addr, uint8_t *val, uint8_t length)
{
	const struct max30210_config *config = dev->config;

	return i2c_burst_read_dt(&config->i2c, reg_addr, val, length);
}

/**
 * @brief Single byte write to MAX30210 register
 *
 * @param dev Device Pointer
 * @param reg_addr Register Address
 * @param val Value to Write
 * @param length Ignored
 * @return int
 */
int max30210_reg_write(const struct device *dev, uint8_t reg_addr, uint8_t val)
{
	const struct max30210_config *config = dev->config;

	return i2c_reg_write_byte_dt(&config->i2c, reg_addr, val);
}

/**
 * @brief Multiple byte write to MAX30210 register
 *
 * @param dev Device Pointer
 * @param reg_addr Register Address
 * @param val Value Pointer
 * @param length Number of Bytes to Write
 * @return int 0 on success, negative error code on failure
 */
int max30210_reg_write_multiple(const struct device *dev, uint8_t reg_addr, uint8_t *val,
				uint8_t length)
{
	const struct max30210_config *config = dev->config;

	if (length < 2) {
		return -EINVAL;
	}

	return i2c_burst_write_dt(&config->i2c, reg_addr, val, length);
}

/**
 * @brief Update specific bits in a MAX30210 register
 *
 * @param dev Device Pointer
 * @param reg_addr Register Address
 * @param mask Bit Mask
 * @param val Value to Set
 * @return int 0 on success, negative error code on failure
 */
int max30210_reg_update(const struct device *dev, uint8_t reg_addr, uint8_t mask, uint8_t val)
{
	uint8_t reg_val = 0;
	int ret;

	ret = max30210_reg_read(dev, reg_addr, &reg_val, 1);
	if (ret < 0) {
		return ret;
	}

	reg_val &= ~mask;
	reg_val |= FIELD_PREP(mask, val);

	return max30210_reg_write(dev, reg_addr, reg_val);
}

/**
 * @brief Convert temperature in millidegrees Celsius to MAX30210 register bytes
 *
 * @param temp_mc Temperature in millidegrees Celsius
 * @param msb Pointer to store Most Significant Byte
 * @param lsb Pointer to store Least Significant Byte
 */
static inline void max30210_temp_to_bytes(int32_t temp_mc, uint8_t *msb, uint8_t *lsb)
{
	/* Convert millidegrees Celsius to register value */
	int16_t reg_val = (int16_t)(temp_mc / 5);
	uint8_t buf[2];

	/* Split into two bytes (big-endian: MSB first, LSB second) */
	sys_put_be16(reg_val, buf);
	*msb = buf[0];
	*lsb = buf[1];
}

/**
 * @brief Set Continuous Conversion Mode for MAX30210
 *
 * @param dev Device Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_continuous_conversion_mode(const struct device *dev)
{
	const struct max30210_config *config = dev->config;
	int ret;

	if (config->external_conversion) {
		LOG_ERR("Continuous conversion is unavailable in external conversion mode");
		return -ENOTSUP;
	}

	ret = max30210_reg_write(dev, TEMP_CONVERT, 0X03);
	if (ret < 0) {
		LOG_ERR("Failed to set CONTINUOUS CONVERSION MODE: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Validate fractional parts for MAX30210 temperature thresholds
 *
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_validate_fractional_parts(const struct sensor_value *val)
{
	if (val->val2 < 0 || val->val2 > MAX30210_TEMP_FRAC_MAX_UC ||
	    val->val2 % MAX30210_TEMP_FRAC_STEP_UC != 0) {
		LOG_ERR("Invalid fractional part for THRESH\n");
		return -EINVAL;
	}
	return 0;
}

/**
 * @brief Validate a MAX30210 temperature threshold and convert it to register counts
 *
 * @param val Sensor Value Pointer
 * @param counts Pointer to store the threshold in register counts
 * @return int 0 on success, negative error code on failure
 */
static int max30210_validate_threshold(const struct sensor_value *val, int16_t *counts)
{
	int64_t thresh;

	if (val->val2 <= -MAX30210_TEMP_FRAC_MAX_UC || val->val2 >= MAX30210_TEMP_FRAC_MAX_UC ||
	    val->val2 % MAX30210_TEMP_FRAC_STEP_UC != 0) {
		LOG_ERR("Invalid fractional part for THRESH\n");
		return -EINVAL;
	}

	if ((val->val1 > 0 && val->val2 < 0) || (val->val1 < 0 && val->val2 > 0)) {
		LOG_ERR("Mismatched signs for THRESH\n");
		return -EINVAL;
	}

	thresh = (int64_t)val->val1 * MAX30210_TEMP_COUNTS_PER_C +
		 ((int64_t)val->val2 * MAX30210_TEMP_COUNTS_PER_C) / MAX30210_TEMP_FRAC_MAX_UC;
	if (thresh < INT16_MIN || thresh > INT16_MAX) {
		LOG_ERR("THRESH out of range\n");
		return -EINVAL;
	}

	*counts = (int16_t)thresh;
	return 0;
}

/**
 * @brief Set Temperature Threshold for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @param upper Boolean indicating if setting upper threshold
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_threshold(const struct device *dev, const struct sensor_value *val,
				       bool upper)
{
	int ret;
	struct max30210_data *temp_data = dev->data;
	int16_t thresh;
	uint8_t thresh_data[2];

	ret = max30210_validate_threshold(val, &thresh);
	if (ret < 0) {
		LOG_ERR("Failed to validate THRESH: %d\n", ret);
		return ret;
	}

	sys_put_be16((uint16_t)thresh, thresh_data);
	if (upper) {
		temp_data->temp_alarm_high_setup = (uint16_t)thresh;
		ret = max30210_reg_write_multiple(dev, TEMP_ALARM_HIGH_MSB, thresh_data, 2);
	} else {
		temp_data->temp_alarm_low_setup = (uint16_t)thresh;
		ret = max30210_reg_write_multiple(dev, TEMP_ALARM_LOW_MSB, thresh_data, 2);
	}
	if (ret < 0) {
		LOG_ERR("Failed to set THRESH: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Set Sampling Frequency for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_sampling_frequency(const struct device *dev,
						const struct sensor_value *val)
{
	struct max30210_data *data = dev->data;
	int ret;

	if (val->val1 < 0 || val->val1 > 8) {
		LOG_ERR("Invalid whole part for SAMPLING FREQUENCY\n");
		return -EINVAL;
	}
	uint8_t sampling_rate = 0;

	if (val->val1 == 0) {
		switch ((val->val2)) {
		case (15625):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_0_015625;
			break;

		case (31250):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_0_03125;
			break;

		case (62500):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_0_0625;
			break;

		case (125000):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_0_125;
			break;

		case (250000):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_0_25;
			break;

		case (500000):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_0_5;
			break;

		default:
			LOG_ERR("Invalid SAMPLING FREQUENCY\n");
			return -EINVAL;
		}

	} else {
		switch ((val->val1)) {
		case (1):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_1;
			break;

		case (2):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_2;
			break;

		case (4):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_4;
			break;

		case (8):
			sampling_rate = SENSOR_SAMPLING_RATE_MAX30210_8;
			break;

		default:
			LOG_ERR("Invalid SAMPLING FREQUENCY\n");
			return -EINVAL;
		}
	}

	ret = max30210_reg_update(dev, TEMP_CONFIG_2, TEMP_PERIOD_MASK, sampling_rate);
	if (ret < 0) {
		LOG_ERR("Failed to set SAMPLING FREQUENCY: %d\n", ret);
		return ret;
	}

	data->sampling_rate = sampling_rate;
	return 0;
}

/**
 * @brief Validate whole part for MAX30210 FAST THRESH
 *
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_validate_fast_thresh_whole_part(const struct sensor_value *val)
{
	if (val->val1 < 0 || val->val1 > 1) {
		LOG_ERR("Invalid whole part for INC/DEC FAST THRESH\n");
		return -EINVAL;
	}
	return 0;
}

/**
 * @brief Set Temperature Sample-to-Sample increment Threshold for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_temp_inc_fast_thresh(const struct device *dev,
						  const struct sensor_value *val)
{
	int ret;
	struct max30210_data *temp_data = dev->data;
	uint16_t whole_numbers_data;
	uint16_t fractional_data;

	/* Highest possible whole number is 1 degrees celsius */
	ret = max30210_validate_fast_thresh_whole_part(val);
	if (ret < 0) {
		LOG_ERR("Invalid whole part for INC FAST THRESH\n");
		return -EINVAL;
	}

	/* Validate value is non-negative, <= 1 degree, and a multiple of 0.005 degrees */
	ret = max30210_validate_fractional_parts(val);
	if (ret < 0) {
		LOG_ERR("Invalid fractional part for INC FAST THRESH\n");
		return -EINVAL;
	}

	whole_numbers_data = (val->val1) * MAX30210_TEMP_COUNTS_PER_C;
	fractional_data = (val->val2 * MAX30210_TEMP_COUNTS_PER_C) / MAX30210_TEMP_FRAC_MAX_UC;
	uint16_t thresh = whole_numbers_data + fractional_data;

	if (thresh > MAX30210_TEMP_SLOPE_MAX_REG_VALUE) {
		LOG_ERR("INC FAST THRESH exceeds maximum value\n");
		return -EINVAL;
	}

	uint8_t inc_fast_thresh = (uint8_t)thresh;

	temp_data->temp_inc_fast_thresh = inc_fast_thresh;

	ret = max30210_reg_write(dev, TEMP_INC_FAST_THRESH, inc_fast_thresh);
	if (ret < 0) {
		LOG_ERR("Failed to set INC FAST THRESH: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Set Temperature Sample-to-Sample decrement Threshold for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_temp_dec_fast_thresh(const struct device *dev,
						  const struct sensor_value *val)
{
	int ret;
	struct max30210_data *temp_data = dev->data;
	uint16_t whole_numbers_data;
	uint16_t fractional_data;

	/* Highest possible whole number is 1 degrees celsius */
	ret = max30210_validate_fast_thresh_whole_part(val);
	if (ret < 0) {
		LOG_ERR("Invalid whole part for DEC FAST THRESH\n");
		return -EINVAL;
	}

	/* Validate value is non-negative, <= 1 degree, and a multiple of 0.005 degrees */
	ret = max30210_validate_fractional_parts(val);
	if (ret < 0) {
		LOG_ERR("Invalid fractional part for DEC FAST THRESH\n");
		return -EINVAL;
	}

	whole_numbers_data = (val->val1) * MAX30210_TEMP_COUNTS_PER_C;
	fractional_data = (val->val2 * MAX30210_TEMP_COUNTS_PER_C) / MAX30210_TEMP_FRAC_MAX_UC;
	uint16_t thresh = whole_numbers_data + fractional_data;

	if (thresh > MAX30210_TEMP_SLOPE_MAX_REG_VALUE) {
		LOG_ERR("DEC FAST THRESH exceeds maximum value\n");
		return -EINVAL;
	}

	uint8_t dec_fast_thresh = (uint8_t)thresh;

	temp_data->temp_dec_fast_thresh = dec_fast_thresh;

	ret = max30210_reg_write(dev, TEMP_DEC_FAST_THRESH, dec_fast_thresh);
	if (ret < 0) {
		LOG_ERR("Failed to set DEC FAST THRESH: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Perform Software Reset for MAX30210
 *
 * @param dev Device Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_soft_reset(const struct device *dev)
{
	struct max30210_data *data = dev->data;
	int ret;

	ret = max30210_reg_write(dev, SYS_CONFIG, RESET_MASK);
	if (ret < 0) {
		LOG_ERR("Failed to perform software reset: %d\n", ret);
		return ret;
	}
	k_sleep(K_MSEC(10));
	data->sampling_rate = 0;
	return 0;
}

/**
 * @brief Set Rate Change Filter for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_rate_chg_filter(const struct device *dev,
					     const struct sensor_value *val)
{
	int ret;

	/*Check validity of Rate CHG Filter*/
	if (val->val1 < 0 || val->val1 > 7) {
		LOG_ERR("Invalid value for rate change filter\n");
		return -EINVAL;
	}
	ret = max30210_reg_update(dev, TEMP_CONFIG_1, RATE_CHRG_FILTER_MASK, val->val1);
	if (ret < 0) {
		LOG_ERR("Failed to set rate change filter: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Validate value for Reset or Mode settings
 *
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int validate_mode_reset_value(const struct sensor_value *val)
{
	if (val->val1 < 0 || val->val1 > 1) {
		LOG_ERR("Invalid value for Reset or Mode\n");
		return -EINVAL;
	}
	return 0;
}

/**
 * @brief Set High Non-Consecutive Mode for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_hi_non_consecutive_mode(const struct device *dev,
						     const struct sensor_value *val)
{
	int ret;

	ret = validate_mode_reset_value(val);
	if (ret < 0) {
		LOG_ERR("Invalid value for high consecutive mode\n");
		return -EINVAL;
	}

	ret = max30210_reg_update(dev, TEMP_ALARM_HIGH_SETUP, TEMP_HI_ALARM_TRIP_MASK, val->val1);
	if (ret < 0) {
		LOG_ERR("Failed to set high consecutive mode: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Set Low Non-Consecutive Mode for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_lo_non_consecutive_mode(const struct device *dev,
						     const struct sensor_value *val)
{
	int ret;

	ret = validate_mode_reset_value(val);
	if (ret < 0) {
		LOG_ERR("Invalid value for low consecutive mode\n");
		return -EINVAL;
	}

	ret = max30210_reg_update(dev, TEMP_ALARM_LOW_SETUP, TEMP_LO_ALARM_TRIP_MASK, val->val1);
	if (ret < 0) {
		LOG_ERR("Failed to set low consecutive mode: %d\n", ret);
		return ret;
	}
	return 0;
}

static int validate_trip_count_value(const struct sensor_value *val)
{
	if (val->val1 < 1 || val->val1 > 4) {
		LOG_ERR("Invalid value for trip count\n");
		return -EINVAL;
	}
	return 0;
}

/**
 * @brief Set High Trip Count for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_hi_trip_count(const struct device *dev, const struct sensor_value *val)
{
	int ret;

	ret = validate_trip_count_value(val);
	if (ret < 0) {
		LOG_ERR("Invalid value for high trip count\n");
		return -EINVAL;
	}

	ret = max30210_reg_update(dev, TEMP_ALARM_HIGH_SETUP, TEMP_HI_TRIP_COUNTER_MASK,
				  (val->val1) - 1);
	if (ret < 0) {
		LOG_ERR("Failed to set high trip count: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Set Low Trip Count for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_lo_trip_count(const struct device *dev, const struct sensor_value *val)
{
	int ret;

	ret = validate_trip_count_value(val);
	if (ret < 0) {
		LOG_ERR("Invalid value for low trip count\n");
		return -EINVAL;
	}

	ret = max30210_reg_update(dev, TEMP_ALARM_LOW_SETUP, TEMP_LO_TRIP_COUNTER_MASK,
				  (val->val1) - 1);
	if (ret < 0) {
		LOG_ERR("Failed to set low trip count: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Set High Trip Count Reset for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_hi_trip_count_reset(const struct device *dev,
						 const struct sensor_value *val)
{
	int ret;

	ret = validate_mode_reset_value(val);
	if (ret < 0) {
		LOG_ERR("Invalid value for high trip count reset\n");
		return -EINVAL;
	}

	ret = max30210_reg_update(dev, TEMP_ALARM_HIGH_SETUP, TEMP_RST_HI_COUNTER, val->val1);
	if (ret < 0) {
		LOG_ERR("Failed to set high trip count reset: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Set Low Trip Count Reset for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_lo_trip_count_reset(const struct device *dev,
						 const struct sensor_value *val)
{
	int ret;

	ret = validate_mode_reset_value(val);
	if (ret < 0) {
		LOG_ERR("Invalid value for low trip count reset\n");
		return -EINVAL;
	}

	ret = max30210_reg_update(dev, TEMP_ALARM_LOW_SETUP, TEMP_RST_LO_COUNTER, val->val1);
	if (ret < 0) {
		LOG_ERR("Failed to set low trip count reset: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Set Alert Mode for MAX30210
 *
 * @param dev Device Pointer
 * @param val Sensor Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set_alert_mode(const struct device *dev, const struct sensor_value *val)
{
	int ret;

	/*Check validity of Alert Mode*/
	ret = validate_mode_reset_value(val);
	if (ret < 0) {
		LOG_ERR("Invalid value for alert mode\n");
		return -EINVAL;
	}

	ret = max30210_reg_update(dev, TEMP_CONFIG_2, ALERT_MODE_MASK, val->val1);
	if (ret < 0) {
		LOG_ERR("Failed to set alert mode: %d\n", ret);
		return ret;
	}
	return 0;
}

/**
 * @brief Set sensor attributes for MAX30210
 *
 * @param dev Device Pointer
 * @param chan Sensor Channel
 * @param attr Sensor Attribute
 * @param val Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_attr_set(const struct device *dev, enum sensor_channel chan,
			     enum sensor_attribute attr, const struct sensor_value *val)
{
	switch ((int)attr) {
	case SENSOR_ATTR_MAX30210_CONTINUOUS_CONVERSION_MODE:
		return max30210_attr_set_continuous_conversion_mode(dev);
	case SENSOR_ATTR_LOWER_THRESH:
		return max30210_attr_set_threshold(dev, val, false);
	case SENSOR_ATTR_UPPER_THRESH:
		return max30210_attr_set_threshold(dev, val, true);
	case SENSOR_ATTR_SAMPLING_FREQUENCY:
		return max30210_attr_set_sampling_frequency(dev, val);
	case SENSOR_ATTR_MAX30210_TEMP_INC_FAST_THRESH:
		return max30210_attr_set_temp_inc_fast_thresh(dev, val);
	case SENSOR_ATTR_MAX30210_TEMP_DEC_FAST_THRESH:
		return max30210_attr_set_temp_dec_fast_thresh(dev, val);
	case SENSOR_ATTR_MAX30210_SOFTWARE_RESET:
		return max30210_attr_set_soft_reset(dev);
	case SENSOR_ATTR_MAX30210_RATE_CHG_FILTER:
		return max30210_attr_set_rate_chg_filter(dev, val);
	case SENSOR_ATTR_MAX30210_HI_NON_CONSECUTIVE_MODE:
		return max30210_attr_set_hi_non_consecutive_mode(dev, val);
	case SENSOR_ATTR_MAX30210_LO_NON_CONSECUTIVE_MODE:
		return max30210_attr_set_lo_non_consecutive_mode(dev, val);
	case SENSOR_ATTR_MAX30210_HI_TRIP_COUNT:
		return max30210_attr_set_hi_trip_count(dev, val);
	case SENSOR_ATTR_MAX30210_LO_TRIP_COUNT:
		return max30210_attr_set_lo_trip_count(dev, val);
	case SENSOR_ATTR_MAX30210_HI_TRIP_COUNT_RESET:
		return max30210_attr_set_hi_trip_count_reset(dev, val);
	case SENSOR_ATTR_MAX30210_LO_TRIP_COUNT_RESET:
		return max30210_attr_set_lo_trip_count_reset(dev, val);
	case SENSOR_ATTR_MAX30210_ALERT_MODE:
		return max30210_attr_set_alert_mode(dev, val);
	default:
		LOG_ERR("Unsupported attribute: %d", attr);
		return -ENOTSUP;
	}

	return 0;
}

/**
 * @brief Fetch sample data from MAX30210
 *
 * @param dev Device Pointer
 * @param chan Sensor Channel
 * @return int 0 on success, negative error code on failure
 */
static int max30210_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct max30210_data *data = dev->data;
	uint8_t temp_data[2];
	uint8_t convert;
	int ret;

	if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_AMBIENT_TEMP) {
		LOG_ERR("Unsupported channel: %d", chan);
		return -ENOTSUP;
	}

	ret = max30210_reg_read(dev, TEMP_CONVERT, &convert, 1);
	if (ret < 0) {
		LOG_ERR("Failed to read TEMP_CONVERT: %d", ret);
		return ret;
	}

	if (!(convert & AUTO_MODE_MASK)) {
		ret = max30210_reg_write(dev, TEMP_CONVERT, convert | CONVERT_T_MASK);
		if (ret < 0) {
			LOG_ERR("Failed to start conversion: %d", ret);
			return ret;
		}

		/* CONVERT_T self-clears once the single-shot conversion completes */
		for (int i = 0; i < MAX30210_CONVERSION_POLL_COUNT; i++) {
			k_sleep(K_MSEC(MAX30210_CONVERSION_POLL_INTERVAL_MS));

			ret = max30210_reg_read(dev, TEMP_CONVERT, &convert, 1);
			if (ret < 0) {
				LOG_ERR("Failed to read TEMP_CONVERT: %d", ret);
				return ret;
			}

			if (!(convert & CONVERT_T_MASK)) {
				break;
			}
		}

		if (convert & CONVERT_T_MASK) {
			LOG_ERR("Timed out waiting for conversion to complete");
			return -ETIMEDOUT;
		}
	}

	ret = max30210_reg_read(dev, TEMP_DATA_MSB, temp_data, 2);
	if (ret < 0) {
		LOG_ERR("Failed to read TEMP_DATA_MSB: %d", ret);
		return ret;
	}

	data->temp_data = (temp_data[0] << 8) | temp_data[1];

	return 0;
}

/**
 * @brief Get sensor channel data from MAX30210
 *
 * @param dev Device Pointer
 * @param chan Sensor Channel
 * @param val Value Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_channel_get(const struct device *dev, enum sensor_channel chan,
				struct sensor_value *val)
{
	struct max30210_data *data = dev->data;

	if (chan != SENSOR_CHAN_AMBIENT_TEMP) {
		LOG_ERR("Unsupported channel: %d", chan);
		return -ENOTSUP;
	}
	/** 0.005/LSB*/
	int32_t value = sign_extend(data->temp_data, 15) * 5000;

	return sensor_value_from_micro(val, value);
}

/**
 * @brief Probe and configure MAX30210 device
 *
 * @param dev Device Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_probe(const struct device *dev)
{
	const struct max30210_config *config = dev->config;
	int ret = 0;
	/* Set Alarm High Setup */

	uint8_t alarm_setup[2];

	max30210_temp_to_bytes(config->alarm_high_setup, &alarm_setup[0], &alarm_setup[1]);

	ret = max30210_reg_write_multiple(dev, TEMP_ALARM_HIGH_MSB, alarm_setup, 2);
	if (ret < 0) {
		LOG_ERR("Failed to set Alarm High Setup: %d\n", ret);
		return ret;
	}

	/* Set Alarm Low Setup */

	max30210_temp_to_bytes(config->alarm_low_setup, &alarm_setup[0], &alarm_setup[1]);
	ret = max30210_reg_write_multiple(dev, TEMP_ALARM_LOW_MSB, alarm_setup, 2);
	if (ret < 0) {
		LOG_ERR("Failed to set Alarm Low Setup: %d\n", ret);
		return ret;
	}

	/* Set Increment Fast Threshold */
	ret = max30210_reg_write(dev, TEMP_INC_FAST_THRESH, config->inc_fast_thresh);
	if (ret < 0) {
		return ret;
	}

	/* Set Decrement Fast Threshold */
	ret = max30210_reg_write(dev, TEMP_DEC_FAST_THRESH, config->dec_fast_thresh);
	if (ret < 0) {
		LOG_ERR("Failed to set Decrement Fast Threshold: %d\n", ret);
		return ret;
	}

	/* Set Sampling Rate */
	ret = max30210_reg_update(dev, TEMP_CONFIG_2, TEMP_PERIOD_MASK, config->sampling_rate);
	if (ret < 0) {
		LOG_ERR("Failed to set Sampling Rate: %d\n", ret);
		return ret;
	}

	/* Set High Trip Count */
	ret = max30210_reg_update(dev, TEMP_ALARM_HIGH_SETUP, TEMP_HI_TRIP_COUNTER_MASK,
				  (config->hi_trip_count) - 1);
	if (ret < 0) {
		LOG_ERR("Failed to set High Trip Count: %d\n", ret);
		return ret;
	}

	/* Set High Non-Consecutive Mode */
	ret = max30210_reg_update(dev, TEMP_ALARM_HIGH_SETUP, TEMP_HI_ALARM_TRIP_MASK,
				  config->hi_trip_non_consecutive);
	if (ret < 0) {
		LOG_ERR("Failed to set High Non-Consecutive Mode: %d\n", ret);
		return ret;
	}

	/* Set Low Trip Count */
	ret = max30210_reg_update(dev, TEMP_ALARM_LOW_SETUP, TEMP_LO_TRIP_COUNTER_MASK,
				  (config->lo_trip_count) - 1);
	if (ret < 0) {
		LOG_ERR("Failed to set Low Trip Count: %d\n", ret);
		return ret;
	}

	/* Set Low Non-Consecutive Mode */
	ret = max30210_reg_update(dev, TEMP_ALARM_LOW_SETUP, TEMP_LO_ALARM_TRIP_MASK,
				  config->lo_trip_non_consecutive);
	if (ret < 0) {
		LOG_ERR("Failed to set Low Non-Consecutive Mode: %d\n", ret);
		return ret;
	}

	ret = max30210_reg_update(dev, TEMP_CONFIG_1, CHG_DET_EN_MASK, 1);
	if (ret < 0) {
		LOG_ERR("Failed to enable Change Detection: %d\n", ret);
		return ret;
	}
	if (config->init_start) {
		return max30210_attr_set_continuous_conversion_mode(dev);
	}

	if (config->external_conversion) {
		ret = max30210_reg_update(dev, TEMP_CONVERT,
					  AUTO_MODE_MASK | CONVERT_T_MASK, 0);
		if (ret < 0) {
			LOG_ERR("Failed to select standby for external conversion: %d", ret);
			return ret;
		}

		ret = max30210_reg_update(dev, PIN_CONFIG, EXT_CVT_ICFG_MASK,
					  config->external_conversion_edge);
		if (ret < 0) {
			LOG_ERR("Failed to configure external conversion edge: %d", ret);
			return ret;
		}

		ret = max30210_reg_update(dev, PIN_CONFIG, EXT_CVT_EN_MASK, 1);
		if (ret < 0) {
			LOG_ERR("Failed to enable external conversion: %d", ret);
			return ret;
		}
	}

	return 0;
}

/**
 * @brief Initialize MAX30210 device
 *
 * @param dev Device Pointer
 * @return int 0 on success, negative error code on failure
 */
static int max30210_init(const struct device *dev)
{
	const struct max30210_config *config = dev->config;
	uint8_t part_id;
	uint8_t status;
	int ret;

	if (!i2c_is_ready_dt(&config->i2c)) {
		return -ENODEV;
	}

	if (IS_ENABLED(CONFIG_GPIO) && config->pdb_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->pdb_gpio)) {
			LOG_ERR("PDB GPIO controller is not ready");
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&config->pdb_gpio, GPIO_OUTPUT_INACTIVE);
		if (ret < 0) {
			LOG_ERR("Failed to configure PDB GPIO: %d", ret);
			return ret;
		}

		/* The sensor requires 700 us after leaving power-down before I2C access. */
		k_busy_wait(MAX30210_POWER_UP_DELAY_US);
	}
	/* Check PART_ID */
	ret = max30210_reg_read(dev, PART_ID, &part_id, 1);

	if (ret < 0) {
		LOG_ERR("Failed to read PART_ID: %d\n", ret);
		return ret;
	}

	if (part_id != MAX30210_PART_ID) {
		LOG_ERR("Invalid PART_ID: 0x%02X\n", part_id);
		return -ENODEV;
	}
	/* Perform Software Reset */
	ret = max30210_reg_write(dev, SYS_CONFIG, RESET_MASK);
	if (ret < 0) {
		LOG_ERR("Failed to perform software reset: %d\n", ret);
		return ret;
	}

	ret = max30210_reg_read(dev, STATUS, &status, 1);
	if (ret < 0) {
		LOG_ERR("Failed to read STATUS register: %d\n", ret);
		return ret;
	}

	ret = max30210_probe(dev);
	if (ret < 0) {
		LOG_ERR("Failed to probe MAX30210: %d\n", ret);
		return ret;
	}

#ifdef CONFIG_MAX30210_TRIGGER
	if (max30210_init_interrupt(dev)) {
		LOG_ERR("Failed to initialize interrupts\n");
		return -EIO;
	}
#endif

	LOG_DBG("MAX30210 device initialized successfully with Part ID: 0x%02X\n", part_id);
	return 0;
}

#ifdef CONFIG_PM_DEVICE
static int max30210_pm_action(const struct device *dev, enum pm_device_action action)
{
	struct max30210_data *data = dev->data;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		ret = max30210_reg_read(dev, TEMP_CONVERT, &data->pm_temp_convert, 1);
		if (ret < 0) {
			LOG_ERR("Failed to read conversion mode before suspend: %d", ret);
			return ret;
		}

		ret = max30210_reg_read(dev, PIN_CONFIG, &data->pm_pin_config, 1);
		if (ret < 0) {
			LOG_ERR("Failed to read pin configuration before suspend: %d", ret);
			return ret;
		}

		ret = max30210_reg_update(dev, PIN_CONFIG, EXT_CVT_EN_MASK, 0);
		if (ret < 0) {
			LOG_ERR("Failed to disable external conversion for suspend: %d", ret);
			return ret;
		}

		ret = max30210_reg_update(dev, TEMP_CONVERT,
					  AUTO_MODE_MASK | CONVERT_T_MASK, 0);
		if (ret < 0) {
			LOG_ERR("Failed to enter standby mode: %d", ret);
			int restore_ret;

			restore_ret = max30210_reg_write(dev, TEMP_CONVERT, data->pm_temp_convert);
			if (restore_ret < 0) {
				LOG_ERR("Failed to restore conversion mode after suspend "
					"failure: %d", restore_ret);
			}

			restore_ret = max30210_reg_write(dev, PIN_CONFIG, data->pm_pin_config);

			if (restore_ret < 0) {
				LOG_ERR("Failed to restore pin configuration after suspend "
					"failure: %d", restore_ret);
			}
			return ret;
		}

		return 0;

	case PM_DEVICE_ACTION_RESUME:
		ret = max30210_reg_write(dev, PIN_CONFIG, data->pm_pin_config);
		if (ret < 0) {
			LOG_ERR("Failed to restore pin configuration: %d", ret);
			return ret;
		}

		ret = max30210_reg_write(dev, TEMP_CONVERT, data->pm_temp_convert);
		if (ret < 0) {
			LOG_ERR("Failed to restore conversion mode: %d", ret);
			if (data->pm_pin_config & EXT_CVT_EN_MASK) {
				int disable_ret =
					max30210_reg_update(dev, PIN_CONFIG, EXT_CVT_EN_MASK, 0);

				if (disable_ret < 0) {
					LOG_ERR("Failed to disable external conversion after "
						"resume failure: %d", disable_ret);
				}
			}
			return ret;
		}

		return 0;

	default:
		return -ENOTSUP;
	}
}
#endif /* CONFIG_PM_DEVICE */

#define MAX30210_CONFIG(inst)                                                                \
	.pdb_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, pdb_gpios, {0}),                                \
	.external_conversion = DT_INST_PROP(inst, external_conversion),                            \
	.external_conversion_edge =                                                               \
		DT_INST_ENUM_IDX_OR(inst, external_conversion_active_edge, 0),                    \
	IF_ENABLED(CONFIG_SENSOR_MAX30210_STREAM,                                                \
		   (.fifo_watermark = DT_INST_PROP(inst, fifo_watermark),))                        \
	.sampling_rate = DT_INST_PROP_OR(inst, sampling_rate, 0),                                  \
	.hi_trip_count = DT_INST_PROP(inst, hi_trip_count),                                        \
	.lo_trip_count = DT_INST_PROP(inst, lo_trip_count),                                        \
	.hi_trip_non_consecutive = DT_INST_PROP(inst, hi_trip_non_consecutive),                    \
	.lo_trip_non_consecutive = DT_INST_PROP(inst, lo_trip_non_consecutive),                    \
	.alarm_high_setup = DT_INST_PROP_OR(inst, alarm_high_setup, INT16_MAX),                    \
	.alarm_low_setup = DT_INST_PROP_OR(inst, alarm_low_setup, INT16_MIN),                      \
	.inc_fast_thresh = DT_INST_PROP_OR(inst, inc_fast_thresh, 0),                              \
	.dec_fast_thresh = DT_INST_PROP_OR(inst, dec_fast_thresh, 0),                              \
	.init_start = DT_INST_PROP(inst, start_continuous_conversion)

static DEVICE_API(sensor, max30210_driver_api) = {
	.attr_set = max30210_attr_set,
	.sample_fetch = max30210_sample_fetch,
	.channel_get = max30210_channel_get,
#ifdef CONFIG_MAX30210_TRIGGER
	.trigger_set = max30210_trigger_set,
#endif
#ifdef CONFIG_SENSOR_MAX30210_STREAM
	.submit = max30210_submit,
	.get_decoder = max30210_get_decoder,
#endif
};

#define MAX30210_DEFINE(inst)                                                                      \
	BUILD_ASSERT(!(DT_INST_PROP(inst, external_conversion) &&                                 \
		       DT_INST_PROP(inst, start_continuous_conversion)),                          \
		     "External and continuous conversion modes are mutually exclusive");         \
	static struct max30210_data max30210_prv_data_##inst = {                                  \
		.sampling_rate = DT_INST_PROP_OR(inst, sampling_rate, 0),                          \
	};                                                                                         \
	static const struct max30210_config max30210_config_##inst = {                             \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		MAX30210_CONFIG(inst),                                                             \
		IF_ENABLED(CONFIG_MAX30210_TRIGGER,\
			    (.interrupt_gpio =			\
					GPIO_DT_SPEC_INST_GET_OR( \
					inst, interrupt_gpios, {0}),)) };        \
	PM_DEVICE_DT_INST_DEFINE(inst, max30210_pm_action);                                      \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, &max30210_init, PM_DEVICE_DT_INST_GET(inst),           \
				     &max30210_prv_data_##inst,                                  \
				     &max30210_config_##inst, POST_KERNEL,                         \
				     CONFIG_SENSOR_INIT_PRIORITY, &max30210_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MAX30210_DEFINE)
