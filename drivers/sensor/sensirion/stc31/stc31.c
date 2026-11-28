/*
 * Copyright (c) 2026 RAKwireless Technology Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT sensirion_stc31

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/stc31.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include "stc31.h"

LOG_MODULE_REGISTER(STC31, CONFIG_SENSOR_LOG_LEVEL);

static uint8_t stc31_crc(const uint8_t *data, size_t len)
{
	return crc8(data, len, STC31_CRC_POLY, STC31_CRC_INIT, false);
}

static int stc31_write_cmd(const struct device *dev, uint16_t cmd)
{
	const struct stc31_config *cfg = dev->config;
	uint8_t buf[2];

	sys_put_be16(cmd, buf);
	return i2c_write_dt(&cfg->bus, buf, sizeof(buf));
}

static int stc31_write_cmd_arg(const struct device *dev, uint16_t cmd, uint16_t arg)
{
	const struct stc31_config *cfg = dev->config;
	uint8_t buf[5];

	sys_put_be16(cmd, buf);
	sys_put_be16(arg, &buf[2]);
	buf[4] = stc31_crc(&buf[2], 2);

	return i2c_write_dt(&cfg->bus, buf, sizeof(buf));
}

static int stc31_read_words(const struct device *dev, uint8_t *rx_buf, size_t rx_len)
{
	const struct stc31_config *cfg = dev->config;
	int ret;

	ret = i2c_read_dt(&cfg->bus, rx_buf, rx_len);
	if (ret < 0) {
		LOG_ERR("Failed to read I2C data (%d)", ret);
		return ret;
	}

	for (size_t i = 0; i < rx_len; i += STC31_WORD_SIZE) {
		if (stc31_crc(&rx_buf[i], 2) != rx_buf[i + 2]) {
			LOG_ERR("Invalid CRC");
			return -EIO;
		}
	}

	return 0;
}

static uint16_t stc31_measure_delay_ms(uint16_t binary_gas)
{
	/* Low-cross-sensitivity modes use arguments 0x0010-0x0013 */
	if (binary_gas >= STC31_DT_BINARY_GAS_CO2_IN_N2_100) {
		return STC31_MEASURE_DURATION_LOW_XSENS_MS;
	}

	return STC31_MEASURE_DURATION_LN_MS;
}

/*
 * Datasheet section 3.5.1: vol% = (raw - 2^14) / 2^15 * 100.
 * SENSOR_CHAN_CO2 is ppm, and 1 vol% = 10000 ppm, so
 * ppm = (raw - 16384) * 15625 / 512.
 */
static void stc31_value_from_div(struct sensor_value *val, int64_t numerator, int64_t denominator)
{
	int64_t rem;

	val->val1 = (int32_t)(numerator / denominator);
	rem = numerator % denominator;
	val->val2 = (int32_t)((rem * 1000000LL) / denominator);
}

/* raw = ppm * 2^15 / 1e6 + 2^14 = ppm * 512 / 15625 + 16384 */
static uint16_t stc31_ppm_to_raw(uint32_t ppm)
{
	uint32_t raw = (uint32_t)(((uint64_t)ppm * 512U + 7812U) / 15625U) + 16384U;

	return (uint16_t)raw;
}

/* Datasheet section 3.5.3: RH[%] = raw * 100 / 65535. Clamp to 0..100 %RH. */
static uint16_t stc31_rh_to_raw(const struct sensor_value *val)
{
	int64_t micro = (int64_t)val->val1 * 1000000LL + val->val2;
	int64_t raw;

	if (micro < 0) {
		micro = 0;
	} else if (micro > 100000000LL) {
		micro = 100000000LL;
	}

	raw = (micro * 65535LL + 50000000LL) / 100000000LL;
	if (raw > UINT16_MAX) {
		raw = UINT16_MAX;
	}

	return (uint16_t)raw;
}

/*
 * Datasheet section 3.5.2: deg C = ticks / 200. Clamp to int16, which is the
 * full command encoding. A compensation sensor can report values outside it.
 */
static int16_t stc31_temp_to_raw(const struct sensor_value *val)
{
	int64_t micro = (int64_t)val->val1 * 1000000LL + val->val2;
	int64_t ticks;

	if (micro >= 0) {
		ticks = (micro + 2500) / 5000;
	} else {
		ticks = -((-micro + 2500) / 5000);
	}

	if (ticks < INT16_MIN) {
		return INT16_MIN;
	}
	if (ticks > INT16_MAX) {
		return INT16_MAX;
	}

	return (int16_t)ticks;
}

/* Datasheet section 3.3.5: compensation is valid from 600 to 1500 mbar. */
static int stc31_pressure_to_raw(const struct sensor_value *val, uint16_t *raw)
{
	int64_t micro = (int64_t)val->val1 * 1000000LL + val->val2;
	int64_t mbar;

	if (micro < 0) {
		return -EINVAL;
	}

	mbar = (micro + 500000LL) / 1000000LL;
	if (mbar < 600 || mbar > 1500) {
		return -EINVAL;
	}

	*raw = (uint16_t)mbar;
	return 0;
}

static bool stc31_binary_gas_is_low_xsens(uint16_t binary_gas)
{
	return binary_gas >= STC31_DT_BINARY_GAS_CO2_IN_N2_100;
}

static bool stc31_binary_gas_is_valid(uint16_t binary_gas)
{
	switch (binary_gas) {
	case STC31_DT_BINARY_GAS_CO2_IN_N2_100_LN:
	case STC31_DT_BINARY_GAS_CO2_IN_AIR_100_LN:
	case STC31_DT_BINARY_GAS_CO2_IN_N2_25_LN:
	case STC31_DT_BINARY_GAS_CO2_IN_AIR_25_LN:
	case STC31_DT_BINARY_GAS_CO2_IN_N2_100:
	case STC31_DT_BINARY_GAS_CO2_IN_AIR_100:
	case STC31_DT_BINARY_GAS_CO2_IN_N2_40:
	case STC31_DT_BINARY_GAS_CO2_IN_AIR_40:
		return true;
	default:
		return false;
	}
}

static bool stc31_product_is_stc31c(uint32_t product)
{
	return ((product & STC31_PRODUCT_MASK) == STC31_PRODUCT_NUMBER) &&
	       ((product & 0xFFU) >= (STC31C_PRODUCT_NUMBER & 0xFFU));
}

static int stc31_validate_binary_gas(const struct device *dev, uint16_t binary_gas)
{
	const struct stc31_data *data = dev->data;

	if (!stc31_binary_gas_is_valid(binary_gas)) {
		LOG_ERR("Unsupported binary gas 0x%04x", binary_gas);
		return -EINVAL;
	}

	if (stc31_binary_gas_is_low_xsens(binary_gas) && !data->is_stc31c) {
		LOG_ERR("Binary gas 0x%04x requires STC31-C", binary_gas);
		return -EINVAL;
	}

	return 0;
}

static uint32_t stc31_measure_min_interval_ms(uint16_t binary_gas)
{
	if (stc31_binary_gas_is_low_xsens(binary_gas)) {
		return STC31_MEASURE_MIN_INTERVAL_LOW_XSENS_MS;
	}

	return STC31_MEASURE_MIN_INTERVAL_LN_MS;
}

static int stc31_check_measure_interval(const struct stc31_data *data)
{
	int64_t elapsed;

	if (!data->has_measured) {
		return 0;
	}

	elapsed = k_uptime_get() - data->last_measure_ms;
	if (elapsed < (int64_t)stc31_measure_min_interval_ms(data->binary_gas)) {
		LOG_DBG("Measurement requested too soon (%lld ms)", elapsed);
		return -EAGAIN;
	}

	return 0;
}

static int stc31_set_binary_gas(const struct device *dev, uint16_t binary_gas)
{
	struct stc31_data *data = dev->data;
	int ret;

	ret = stc31_validate_binary_gas(dev, binary_gas);
	if (ret < 0) {
		return ret;
	}

	ret = stc31_write_cmd_arg(dev, STC31_CMD_SET_BINARY_GAS, binary_gas);
	if (ret < 0) {
		return ret;
	}

	/* Sensirion embedded driver waits 1 ms after set_binary_gas */
	k_msleep(1);
	data->binary_gas = binary_gas;
	return 0;
}

static int stc31_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct stc31_data *data = dev->data;
	uint8_t rx[6];
	int16_t temp_raw;
	uint16_t conc_raw;
	int ret;

	if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_CO2 &&
	    chan != SENSOR_CHAN_DIE_TEMP) {
		return -ENOTSUP;
	}

	ret = stc31_check_measure_interval(data);
	if (ret < 0) {
		return ret;
	}

	ret = stc31_write_cmd(dev, STC31_CMD_MEASURE_GAS_CONCENTRATION);
	if (ret < 0) {
		LOG_ERR("Measure command failed (%d)", ret);
		return ret;
	}

	data->last_measure_ms = k_uptime_get();
	data->has_measured = true;

	k_msleep(stc31_measure_delay_ms(data->binary_gas));

	/* Concentration + temperature (2 words); reserved word is optional */
	ret = stc31_read_words(dev, rx, sizeof(rx));
	if (ret < 0) {
		return ret;
	}

	conc_raw = sys_get_be16(&rx[0]);
	temp_raw = (int16_t)sys_get_be16(&rx[3]);

	data->conc_raw = conc_raw;
	data->temp_raw = temp_raw;
	data->has_sample = true;

	return 0;
}

static int stc31_channel_get(const struct device *dev, enum sensor_channel chan,
			     struct sensor_value *val)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct stc31_data *data = dev->data;

	if (!data->has_sample) {
		return -ENODATA;
	}

	switch (chan) {
	case SENSOR_CHAN_CO2:
		stc31_value_from_div(val, ((int64_t)data->conc_raw - 16384) * 15625, 512);
		return 0;
	case SENSOR_CHAN_DIE_TEMP:
		/* Datasheet section 3.5.2: deg C = raw / 200 */
		stc31_value_from_div(val, data->temp_raw, 200);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int stc31_attr_set(const struct device *dev, enum sensor_channel chan,
			  enum sensor_attribute attr, const struct sensor_value *val)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	ARG_UNUSED(chan);

	switch ((enum sensor_attribute_stc31)attr) {
	case SENSOR_ATTR_STC31_REL_HUMIDITY:
		return stc31_write_cmd_arg(dev, STC31_CMD_SET_RELATIVE_HUMIDITY,
					   stc31_rh_to_raw(val));
	case SENSOR_ATTR_STC31_TEMPERATURE:
		return stc31_write_cmd_arg(dev, STC31_CMD_SET_TEMPERATURE,
					   (uint16_t)stc31_temp_to_raw(val));
	case SENSOR_ATTR_STC31_PRESSURE: {
		uint16_t pressure;
		int ret;

		ret = stc31_pressure_to_raw(val, &pressure);
		if (ret < 0) {
			return ret;
		}

		return stc31_write_cmd_arg(dev, STC31_CMD_SET_PRESSURE, pressure);
	}
	case SENSOR_ATTR_STC31_BINARY_GAS:
		if (val->val1 < 0 || val->val1 > UINT16_MAX) {
			return -EINVAL;
		}
		return stc31_set_binary_gas(dev, (uint16_t)val->val1);
	default:
		return -ENOTSUP;
	}
}

static int stc31_attr_get(const struct device *dev, enum sensor_channel chan,
			  enum sensor_attribute attr, struct sensor_value *val)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct stc31_data *data = dev->data;

	ARG_UNUSED(chan);

	switch ((enum sensor_attribute_stc31)attr) {
	case SENSOR_ATTR_STC31_BINARY_GAS:
		val->val1 = data->binary_gas;
		val->val2 = 0;
		return 0;
	default:
		return -ENOTSUP;
	}
}

int stc31_forced_recalibration(const struct device *dev, uint32_t reference_ppm)
{
	struct stc31_data *data = dev->data;
	uint16_t raw;
	int ret;

	if (reference_ppm > STC31_FRC_PPM_MAX) {
		return -EINVAL;
	}

	/*
	 * Datasheet section 2.4: keep the same measurement rate during FRC.
	 * Section 3.3.7: FRC takes as long as a concentration measurement.
	 */
	ret = stc31_check_measure_interval(data);
	if (ret < 0) {
		return ret;
	}

	raw = stc31_ppm_to_raw(reference_ppm);

	ret = stc31_write_cmd_arg(dev, STC31_CMD_FORCED_RECALIBRATION, raw);
	if (ret < 0) {
		return ret;
	}

	data->last_measure_ms = k_uptime_get();
	data->has_measured = true;

	k_msleep(stc31_measure_delay_ms(data->binary_gas));
	return 0;
}

static int stc31_soft_reset_hw(const struct device *dev)
{
	const struct stc31_config *cfg = dev->config;
	uint8_t cmd = STC31_SOFT_RESET_CMD;
	int ret;

	ret = i2c_write(cfg->bus.bus, &cmd, sizeof(cmd), STC31_GENERAL_CALL_ADDR);
	if (ret < 0) {
		return ret;
	}

	k_msleep(STC31_SOFT_RESET_TIME_MS);
	return 0;
}

int stc31_soft_reset(const struct device *dev)
{
	struct stc31_data *data = dev->data;
	int ret;

	ret = stc31_soft_reset_hw(dev);
	if (ret < 0) {
		return ret;
	}

	/* Soft reset clears binary gas selection */
	return stc31_set_binary_gas(dev, data->binary_gas);
}

static int stc31_read_product_id(const struct device *dev, uint32_t *product)
{
	uint8_t rx[18];
	int ret;

	ret = stc31_write_cmd(dev, STC31_CMD_READ_PRODUCT_ID_1);
	if (ret < 0) {
		LOG_ERR("Product ID prepare failed (%d)", ret);
		return ret;
	}

	ret = stc31_write_cmd(dev, STC31_CMD_READ_PRODUCT_ID_2);
	if (ret < 0) {
		LOG_ERR("Product ID read cmd failed (%d)", ret);
		return ret;
	}

	/* Sensirion embedded driver waits 10 ms before reading the response */
	k_msleep(10);

	/* 6 words: 32-bit product + 64-bit serial (with CRC bytes) */
	ret = stc31_read_words(dev, rx, sizeof(rx));
	if (ret < 0) {
		LOG_ERR("Product ID data read failed (%d)", ret);
		return ret;
	}

	*product = ((uint32_t)sys_get_be16(&rx[0]) << 16) | sys_get_be16(&rx[3]);
	return 0;
}

static int stc31_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct stc31_config *cfg = dev->config;
	struct stc31_data *data = dev->data;
	uint32_t product;
	int ret;

	if (!i2c_is_ready_dt(&cfg->bus)) {
		LOG_ERR("I2C bus not ready");
		return -ENODEV;
	}

	k_msleep(STC31_POWER_UP_TIME_MS);

	ret = stc31_read_product_id(dev, &product);
	if (ret < 0) {
		LOG_ERR("Failed to read product ID (%d)", ret);
		return ret;
	}

	if ((product & STC31_PRODUCT_MASK) != STC31_PRODUCT_NUMBER) {
		LOG_ERR("Unexpected product ID 0x%08x", product);
		return -ENODEV;
	}

	LOG_DBG("Product ID: 0x%08x", product);

	data->is_stc31c = stc31_product_is_stc31c(product);

	ret = stc31_set_binary_gas(dev, cfg->binary_gas);
	if (ret < 0) {
		LOG_ERR("Failed to set binary gas 0x%04x (%d)", cfg->binary_gas, ret);
		return ret;
	}

	return 0;
}

static DEVICE_API(sensor, stc31_api) = {
	.sample_fetch = stc31_sample_fetch,
	.channel_get = stc31_channel_get,
	.attr_set = stc31_attr_set,
	.attr_get = stc31_attr_get,
};

#define STC31_INIT(inst)                                                                           \
	static struct stc31_data stc31_data_##inst;                                                \
	static const struct stc31_config stc31_config_##inst = {                                   \
		.bus = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.binary_gas = DT_INST_PROP(inst, binary_gas),                                      \
	};                                                                                         \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, stc31_init, NULL, &stc31_data_##inst,                   \
				     &stc31_config_##inst, POST_KERNEL,                            \
				     CONFIG_SENSOR_INIT_PRIORITY, &stc31_api);

DT_INST_FOREACH_STATUS_OKAY(STC31_INIT)
