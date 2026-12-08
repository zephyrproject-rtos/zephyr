/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_mpl3115a2

#include <zephyr/logging/log.h>

#include "mpl3115a2.h"

LOG_MODULE_REGISTER(mpl3115a2, CONFIG_SENSOR_LOG_LEVEL);

/* Maximum turn-on time in high-resolution mode */
#define MPL3115A2_CTRL_REG1_TIMEOUT_MS 1000U
#define MPL3115A2_POLL_INTERVAL_MS     2U

static int mpl3115a2_wait_ctrl_reg1_cleared(const struct device *dev, uint8_t mask)
{
	const struct mpl3115a2_config *config = dev->config;
	k_timepoint_t timeout = sys_timepoint_calc(K_MSEC(MPL3115A2_CTRL_REG1_TIMEOUT_MS));
	uint8_t ctrl_reg1;
	int ret;

	do {
		ret = i2c_reg_read_byte_dt(&config->bus, MPL3115A2_REG_CTRL_REG1, &ctrl_reg1);
		if ((ret == 0) && ((ctrl_reg1 & mask) == 0U)) {
			return 0;
		}
		k_msleep(MPL3115A2_POLL_INTERVAL_MS);
	} while (!sys_timepoint_expired(timeout));

	return (ret != 0) ? ret : -ETIMEDOUT;
}

static int mpl3115a2_measure(const struct device *dev, bool altimeter_mode,
			     uint8_t block[MPL3115A2_BLOCK_LEN])
{
	const struct mpl3115a2_config *config = dev->config;
	struct mpl3115a2_data *data = dev->data;
	int ret;

	ret = i2c_reg_write_byte_dt(
		&config->bus, MPL3115A2_REG_CTRL_REG1,
		mpl3115a2_one_shot_ctrl_reg1(data->oversampling_exponent, altimeter_mode));
	if (ret != 0) {
		LOG_ERR("Failed to start measurement: %d", ret);
		return ret;
	}

	k_sleep(mpl3115a2_conversion_time(data->oversampling_exponent));

	ret = mpl3115a2_wait_ctrl_reg1_cleared(dev, MPL3115A2_CTRL_REG1_OST);
	if (ret != 0) {
		LOG_ERR("Measurement did not complete: %d", ret);
		return ret;
	}

	ret = i2c_burst_read_dt(&config->bus, MPL3115A2_REG_STATUS, block, MPL3115A2_BLOCK_LEN);
	if (ret != 0) {
		LOG_ERR("Failed to read measurement: %d", ret);
		return ret;
	}

	if (!mpl3115a2_block_is_ready(block)) {
		LOG_ERR("Measurement data not ready");
		return -EIO;
	}

	return 0;
}

static int mpl3115a2_fetch(const struct device *dev, bool altimeter_mode)
{
	struct mpl3115a2_data *data = dev->data;
	uint8_t block[MPL3115A2_BLOCK_LEN];
	int ret;

	ret = mpl3115a2_measure(dev, altimeter_mode, block);
	if (ret != 0) {
		return ret;
	}

	if (altimeter_mode) {
		data->altitude_q16_4 = mpl3115a2_block_altitude(block);
	} else {
		data->pressure_q18_2 = mpl3115a2_block_out_p(block);
	}
	data->temperature_q8_4 = mpl3115a2_block_temperature(block);

	return 0;
}

static int mpl3115a2_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	int ret;

	switch (chan) {
	case SENSOR_CHAN_ALL:
		ret = mpl3115a2_fetch(dev, false);
		if (ret != 0) {
			return ret;
		}
		return mpl3115a2_fetch(dev, true);
	case SENSOR_CHAN_PRESS:
	case SENSOR_CHAN_AMBIENT_TEMP:
		return mpl3115a2_fetch(dev, false);
	case SENSOR_CHAN_ALTITUDE:
		return mpl3115a2_fetch(dev, true);
	default:
		return -ENOTSUP;
	}
}

static int mpl3115a2_value_from_raw(struct sensor_value *val, int32_t raw, int32_t lsb_per_unit)
{
	return sensor_value_from_micro(val, (int64_t)raw * 1000000 / lsb_per_unit);
}

static int mpl3115a2_channel_get(const struct device *dev, enum sensor_channel chan,
				 struct sensor_value *val)
{
	const struct mpl3115a2_data *data = dev->data;

	switch (chan) {
	case SENSOR_CHAN_PRESS:
		return mpl3115a2_value_from_raw(val, data->pressure_q18_2,
						MPL3115A2_PRESSURE_LSB_PER_KPA);
	case SENSOR_CHAN_ALTITUDE:
		return mpl3115a2_value_from_raw(val, data->altitude_q16_4,
						MPL3115A2_ALTITUDE_LSB_PER_M);
	case SENSOR_CHAN_AMBIENT_TEMP:
		return mpl3115a2_value_from_raw(val, data->temperature_q8_4,
						MPL3115A2_TEMP_LSB_PER_CELSIUS);
	default:
		return -ENOTSUP;
	}
}

static int mpl3115a2_attr_set(const struct device *dev, enum sensor_channel chan,
			      enum sensor_attribute attr, const struct sensor_value *val)
{
	struct mpl3115a2_data *data = dev->data;

	if ((chan != SENSOR_CHAN_ALL) || (attr != SENSOR_ATTR_OVERSAMPLING)) {
		return -ENOTSUP;
	}

	if ((val->val1 <= 0) || (val->val1 > MPL3115A2_OVERSAMPLING_MAX) ||
	    !IS_POWER_OF_TWO(val->val1) || (val->val2 != 0)) {
		return -EINVAL;
	}

	data->oversampling_exponent = LOG2(val->val1);

	return 0;
}

static int mpl3115a2_init(const struct device *dev)
{
	const struct mpl3115a2_config *config = dev->config;
	uint8_t who_am_i;
	int ret;

	if (!i2c_is_ready_dt(&config->bus)) {
		LOG_ERR_DEVICE_NOT_READY(config->bus.bus);
		return -ENODEV;
	}

	ret = i2c_reg_read_byte_dt(&config->bus, MPL3115A2_REG_WHO_AM_I, &who_am_i);
	if (ret != 0) {
		LOG_ERR("Failed to read WHO_AM_I: %d", ret);
		return ret;
	}

	if (who_am_i != MPL3115A2_WHO_AM_I_VALUE) {
		LOG_ERR("Unexpected WHO_AM_I 0x%02x", who_am_i);
		return -ENODEV;
	}

	/* The device resets its I2C interface before acknowledging the write */
	(void)i2c_reg_write_byte_dt(&config->bus, MPL3115A2_REG_CTRL_REG1, MPL3115A2_CTRL_REG1_RST);

	ret = mpl3115a2_wait_ctrl_reg1_cleared(dev, MPL3115A2_CTRL_REG1_RST);
	if (ret != 0) {
		LOG_ERR("Software reset did not complete: %d", ret);
		return ret;
	}

	ret = i2c_reg_write_byte_dt(&config->bus, MPL3115A2_REG_PT_DATA_CFG,
				    MPL3115A2_PT_DATA_CFG_PDEFE | MPL3115A2_PT_DATA_CFG_TDEFE);
	if (ret != 0) {
		LOG_ERR("Failed to enable data ready flags: %d", ret);
	}

	return ret;
}

static DEVICE_API(sensor, mpl3115a2_driver_api) = {
	.sample_fetch = mpl3115a2_sample_fetch,
	.channel_get = mpl3115a2_channel_get,
	.attr_set = mpl3115a2_attr_set,
#ifdef CONFIG_SENSOR_ASYNC_API
	.submit = mpl3115a2_submit,
	.get_decoder = mpl3115a2_get_decoder,
#endif
};

#ifdef CONFIG_SENSOR_ASYNC_API
/*
 * Two conversions of write, delay, register address and read, plus the completion callback.
 * The callback starts the next request while its own SQE is still allocated.
 */
#define MPL3115A2_RTIO_SQE_COUNT 10
#define MPL3115A2_RTIO_CQE_COUNT 8

#define MPL3115A2_RTIO_DEFINE(inst)                                                                \
	I2C_DT_IODEV_DEFINE(mpl3115a2_iodev_##inst, DT_DRV_INST(inst));                            \
	RTIO_DEFINE(mpl3115a2_rtio_##inst, MPL3115A2_RTIO_SQE_COUNT, MPL3115A2_RTIO_CQE_COUNT);
#define MPL3115A2_RTIO_CONFIG(inst)                                                                \
	.rtio_ctx = &mpl3115a2_rtio_##inst, .iodev = &mpl3115a2_iodev_##inst,
#define MPL3115A2_RTIO_DATA(inst) .io_q = MPSC_INIT(mpl3115a2_data_##inst.io_q),
#else
#define MPL3115A2_RTIO_DEFINE(inst)
#define MPL3115A2_RTIO_CONFIG(inst)
#define MPL3115A2_RTIO_DATA(inst)
#endif

#define MPL3115A2_DEFINE(inst)                                                                     \
	MPL3115A2_RTIO_DEFINE(inst)                                                                \
	static struct mpl3115a2_data mpl3115a2_data_##inst = {                                     \
		.oversampling_exponent = LOG2(DT_INST_PROP(inst, oversampling)),                   \
		MPL3115A2_RTIO_DATA(inst)};                                                        \
	static const struct mpl3115a2_config mpl3115a2_config_##inst = {                           \
		.bus = I2C_DT_SPEC_INST_GET(inst), MPL3115A2_RTIO_CONFIG(inst)};                   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, mpl3115a2_init, NULL, &mpl3115a2_data_##inst,           \
				     &mpl3115a2_config_##inst, POST_KERNEL,                        \
				     CONFIG_SENSOR_INIT_PRIORITY, &mpl3115a2_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MPL3115A2_DEFINE)
