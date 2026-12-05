/*
 * Copyright (c) 2016 Firmwave
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_tmp112

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/logging/log.h>
#include "tmp112.h"

LOG_MODULE_REGISTER(TMP112, CONFIG_SENSOR_LOG_LEVEL);

static int tmp112_reg_read(const struct tmp112_config *cfg, uint8_t reg, uint16_t *val)
{
	if (i2c_burst_read_dt(&cfg->bus, reg, (uint8_t *)val, sizeof(*val)) < 0) {
		return -EIO;
	}

	*val = sys_be16_to_cpu(*val);

	return 0;
}

static int tmp112_reg_write(const struct tmp112_config *cfg, uint8_t reg, uint16_t val)
{
	uint8_t buf[3];

	buf[0] = reg;
	sys_put_be16(val, &buf[1]);

	return i2c_write_dt(&cfg->bus, buf, sizeof(buf));
}

static uint16_t set_config_flags(struct tmp112_data *data, uint16_t mask, uint16_t value)
{
	return (data->config_reg & ~mask) | (value & mask);
}

static int tmp112_update_config(const struct device *dev, uint16_t mask, uint16_t val)
{
	int rc;
	struct tmp112_data *data = dev->data;
	const uint16_t new_val = set_config_flags(data, mask, val);

	rc = tmp112_reg_write(dev->config, TMP112_REG_CONFIG, new_val);
	if (rc == 0) {
		data->config_reg = new_val;
	}

	return rc;
}

static int tmp112_set_threshold(const struct device *dev, uint8_t reg, int64_t micro_c)
{
	struct tmp112_data *drv_data = dev->data;
	int64_t v;
	uint16_t reg_value;

	v = DIV_ROUND_CLOSEST(micro_c, TMP112_TEMP_SCALE);

	if (drv_data->config_reg & TMP112_CONFIG_EM) {
		if (!IN_RANGE(v, TMP112_TEMP_MIN_EM, TMP112_TEMP_MAX_EM)) {
			return -EINVAL;
		}
		reg_value = (uint16_t)v << TMP112_DATA_EXTENDED_SHIFT;
	} else {
		if (!IN_RANGE(v, TMP112_TEMP_MIN, TMP112_TEMP_MAX)) {
			return -EINVAL;
		}
		reg_value = (uint16_t)v << TMP112_DATA_NORMAL_SHIFT;
	}

	return tmp112_reg_write(dev->config, reg, reg_value);
}

/*
 * Trigger a one-shot conversion and block until the chip reports completion.
 *
 * The chip stays in SHUTDOWN; we write OS=1 on top of the cached config (which
 * already has SD=1), wait the typical conversion time, then poll the OS bit
 * which reads back as 1 once the conversion finishes.
 */
static int tmp112_one_shot_convert(const struct device *dev)
{
	const struct tmp112_config *cfg = dev->config;
	struct tmp112_data *drv_data = dev->data;
	uint16_t cfg_val;
	int64_t deadline;
	int rc;

	rc = tmp112_reg_write(cfg, TMP112_REG_CONFIG, drv_data->config_reg | TMP112_ONE_SHOT);
	if (rc < 0) {
		return rc;
	}

	k_msleep(TMP112_ONE_SHOT_INITIAL_WAIT_MS);

	deadline = k_uptime_get() + TMP112_ONE_SHOT_TIMEOUT_MS;
	for (;;) {
		rc = tmp112_reg_read(cfg, TMP112_REG_CONFIG, &cfg_val);
		if (rc < 0) {
			return rc;
		}
		if (cfg_val & TMP112_ONE_SHOT) {
			return 0;
		}
		if (k_uptime_get() >= deadline) {
			LOG_ERR("One-shot conversion timed out");
			return -ETIMEDOUT;
		}
		k_msleep(1);
	}
}

static int tmp112_attr_set(const struct device *dev, enum sensor_channel chan,
			   enum sensor_attribute attr, const struct sensor_value *val)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct tmp112_data *drv_data = dev->data;
	uint16_t value;
	uint16_t cr;

	if (chan != SENSOR_CHAN_AMBIENT_TEMP) {
		return -ENOTSUP;
	}

	switch (attr) {
#if CONFIG_TMP112_FULL_SCALE_RUNTIME
	case SENSOR_ATTR_FULL_SCALE:
		/* the sensor supports two ranges -55 to 128 and -55 to 150 */
		/* the value contains the upper limit */
		if (val->val1 == 128) {
			value = 0x0000;
		} else if (val->val1 == 150) {
			value = TMP112_CONFIG_EM;
		} else {
			return -ENOTSUP;
		}

		if (tmp112_update_config(dev, TMP112_CONFIG_EM, value) < 0) {
			LOG_DBG("Failed to set attribute!");
			return -EIO;
		}
		break;
#endif

#if CONFIG_TMP112_SAMPLING_FREQUENCY_RUNTIME
	case SENSOR_ATTR_SAMPLING_FREQUENCY:
		/* conversion rate in mHz */
		cr = val->val1 * 1000 + val->val2 / 1000;

		/* the sensor supports 0 (shutdown/one-shot), 0.25, 1, 4 and 8 Hz */
		switch (cr) {
		case 0:
			value = TMP112_CONFIG_SD;
			break;

		case 250:
			value = TMP112_CONV_RATE(TMP112_CONV_RATE_025);
			break;

		case 1000:
			value = TMP112_CONV_RATE(TMP112_CONV_RATE_1000);
			break;

		case 4000:
			value = TMP112_CONV_RATE(TMP112_CONV_RATE_4);
			break;

		case 8000:
			value = TMP112_CONV_RATE(TMP112_CONV_RATE_8);
			break;

		default:
			return -ENOTSUP;
		}

		if (tmp112_update_config(dev, TMP112_CONFIG_SD | TMP112_CONV_RATE_MASK, value) <
		    0) {
			LOG_DBG("Failed to set attribute!");
			return -EIO;
		}

		drv_data->one_shot = (cr == 0);
		break;
#endif

	case SENSOR_ATTR_LOWER_THRESH:
		return tmp112_set_threshold(dev, TMP112_REG_TLOW, sensor_value_to_micro(val));

	case SENSOR_ATTR_UPPER_THRESH:
		return tmp112_set_threshold(dev, TMP112_REG_THIGH, sensor_value_to_micro(val));

	default:
		return -ENOTSUP;
	}

	return 0;
}

static int tmp112_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct tmp112_data *drv_data = dev->data;
	const struct tmp112_config *cfg = dev->config;
	uint16_t val;

	__ASSERT_NO_MSG(chan == SENSOR_CHAN_ALL || chan == SENSOR_CHAN_AMBIENT_TEMP);

	if (drv_data->one_shot) {
		int rc = tmp112_one_shot_convert(dev);

		if (rc < 0) {
			return rc;
		}
	}

	if (tmp112_reg_read(cfg, TMP112_REG_TEMPERATURE, &val) < 0) {
		return -EIO;
	}

	if (val & TMP112_DATA_EXTENDED) {
		drv_data->sample = arithmetic_shift_right((int16_t)val, TMP112_DATA_EXTENDED_SHIFT);
	} else {
		drv_data->sample = arithmetic_shift_right((int16_t)val, TMP112_DATA_NORMAL_SHIFT);
	}

	return 0;
}

static int tmp112_channel_get(const struct device *dev, enum sensor_channel chan,
			      struct sensor_value *val)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct tmp112_data *drv_data = dev->data;

	if (chan != SENSOR_CHAN_AMBIENT_TEMP) {
		return -ENOTSUP;
	}

	return sensor_value_from_micro(val, (int32_t)drv_data->sample * TMP112_TEMP_SCALE);
}

static DEVICE_API(sensor, tmp112_driver_api) = {
	.attr_set = tmp112_attr_set,
	.sample_fetch = tmp112_sample_fetch,
	.channel_get = tmp112_channel_get,
};

static int tmp112_setup(const struct device *dev)
{
	const struct tmp112_config *cfg = dev->config;
	struct tmp112_data *data = dev->data;
	int ret;

	data->one_shot = (cfg->cr == 0);

	/* Initialize in shutdown; the PM handler will put the device into
	 * the correct state based on the preconditions and configuration.
	 */
	data->config_reg = TMP112_CONV_RATE(data->one_shot ? 0 : cfg->cr - 1) |
			   TMP112_CONV_RES_MASK | (cfg->extended_mode ? TMP112_CONFIG_EM : 0) |
			   TMP112_CONFIG_SD;

	ret = tmp112_update_config(dev, 0, 0);
	if (ret) {
		LOG_ERR("Failed to set configuration (%d)", ret);
		return ret;
	}

	ret = tmp112_set_threshold(dev, TMP112_REG_TLOW, cfg->t_low_micro_c);
	if (ret) {
		LOG_ERR("Failed to set tLow threshold (%d)", ret);
		return ret;
	}

	ret = tmp112_set_threshold(dev, TMP112_REG_THIGH, cfg->t_high_micro_c);
	if (ret) {
		LOG_ERR("Failed to set tHigh threshold (%d)", ret);
		return ret;
	}

	return 0;
}

static int tmp112_pm_action(const struct device *dev, enum pm_device_action action)
{
	struct tmp112_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_TURN_ON:
		return tmp112_setup(dev);
	case PM_DEVICE_ACTION_RESUME:
		/* One-shot mode keeps the sensor shut down between fetches. */
		if (data->one_shot) {
			return 0;
		}
		return tmp112_update_config(dev, TMP112_CONFIG_SD, 0);
	case PM_DEVICE_ACTION_SUSPEND:
		return tmp112_update_config(dev, TMP112_CONFIG_SD, TMP112_CONFIG_SD);
	case PM_DEVICE_ACTION_TURN_OFF:
		return 0;
	default:
		return -ENOTSUP;
	}
}

int tmp112_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct tmp112_config *cfg = dev->config;

	if (!device_is_ready(cfg->bus.bus)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->bus.bus);
		return -EINVAL;
	}

	return pm_device_driver_init(dev, tmp112_pm_action);
}

#define TMP112_INST(inst)                                                                          \
	static struct tmp112_data tmp112_data_##inst;                                              \
	static const struct tmp112_config tmp112_config_##inst = {                                 \
		.bus = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.cr = DT_INST_ENUM_IDX(inst, conversion_rate),                                     \
		.t_low_micro_c = DT_INST_PROP(inst, t_low_micro_c),                                \
		.t_high_micro_c = DT_INST_PROP(inst, t_high_micro_c),                              \
		.extended_mode = DT_INST_PROP(inst, extended_mode),                                \
	};                                                                                         \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(inst, tmp112_pm_action);                                          \
                                                                                                   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, tmp112_init, PM_DEVICE_DT_INST_GET(inst),               \
				     &tmp112_data_##inst, &tmp112_config_##inst, POST_KERNEL,      \
				     CONFIG_SENSOR_INIT_PRIORITY, &tmp112_driver_api);

DT_INST_FOREACH_STATUS_OKAY(TMP112_INST)
