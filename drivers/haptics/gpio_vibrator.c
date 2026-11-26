/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT gpio_vibrator

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/haptics.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>

LOG_MODULE_REGISTER(gpio_vibrator, CONFIG_HAPTICS_LOG_LEVEL);

#define GPIO_VIBRATOR_ANY_VCC DT_ANY_INST_HAS_PROP_STATUS_OKAY(vcc_supply)

struct gpio_vibrator_config {
	struct gpio_dt_spec enable;
	const struct device *vcc;
};

struct gpio_vibrator_data {
	struct k_mutex lock;
	bool active;
};

static bool gpio_vibrator_has_vcc(const struct gpio_vibrator_config *config)
{
	return GPIO_VIBRATOR_ANY_VCC && (config->vcc != NULL);
}

static int gpio_vibrator_select_source(const struct device *dev,
				       const enum haptics_source src,
				       const union haptics_config *const cfg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(src);
	ARG_UNUSED(cfg);

	/* The motor only runs at the level set by its supply. */
	return -ENOTSUP;
}

static int gpio_vibrator_motor_on(const struct device *dev)
{
	const struct gpio_vibrator_config *config = dev->config;
	struct gpio_vibrator_data *data = dev->data;
	int ret;

	if (gpio_vibrator_has_vcc(config)) {
		ret = regulator_enable(config->vcc);
		if (ret < 0) {
			LOG_ERR("Failed to enable supply: %d", ret);
			return ret;
		}
	}

	ret = gpio_pin_set_dt(&config->enable, 1);
	if (ret < 0) {
		LOG_ERR("Failed to start motor: %d", ret);
		if (gpio_vibrator_has_vcc(config)) {
			(void)regulator_disable(config->vcc);
		}
		return ret;
	}

	data->active = true;

	return 0;
}

static int gpio_vibrator_motor_off(const struct device *dev)
{
	const struct gpio_vibrator_config *config = dev->config;
	struct gpio_vibrator_data *data = dev->data;
	int ret;

	ret = gpio_pin_set_dt(&config->enable, 0);
	if (ret < 0) {
		LOG_ERR("Failed to stop motor: %d", ret);
		return ret;
	}

	data->active = false;

	if (gpio_vibrator_has_vcc(config)) {
		ret = regulator_disable(config->vcc);
		if (ret < 0) {
			LOG_ERR("Failed to disable supply: %d", ret);
		}
	}

	return ret;
}

static int gpio_vibrator_start_output(const struct device *dev)
{
	struct gpio_vibrator_data *data = dev->data;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->active) {
		goto unlock;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		LOG_ERR("Failed to resume device: %d", ret);
		goto unlock;
	}

	ret = gpio_vibrator_motor_on(dev);
	if (ret < 0) {
		(void)pm_device_runtime_put(dev);
	}

unlock:
	k_mutex_unlock(&data->lock);

	return ret;
}

static int gpio_vibrator_stop_output(const struct device *dev)
{
	struct gpio_vibrator_data *data = dev->data;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (!data->active) {
		goto unlock;
	}

	ret = gpio_vibrator_motor_off(dev);
	if (!data->active) {
		(void)pm_device_runtime_put(dev);
	}

unlock:
	k_mutex_unlock(&data->lock);

	return ret;
}

static int gpio_vibrator_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct gpio_vibrator_config *config = dev->config;
	struct gpio_vibrator_data *data = dev->data;
	int ret = 0;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		/* The motor stays off on resume, the user has to restart it. */
		k_mutex_lock(&data->lock, K_FOREVER);
		if (data->active) {
			ret = gpio_vibrator_motor_off(dev);
		}
		k_mutex_unlock(&data->lock);
		break;
	case PM_DEVICE_ACTION_RESUME:
	case PM_DEVICE_ACTION_TURN_OFF:
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		ret = gpio_pin_configure_dt(&config->enable, GPIO_OUTPUT_INACTIVE);
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	return ret;
}

static int gpio_vibrator_init(const struct device *dev)
{
	const struct gpio_vibrator_config *config = dev->config;
	struct gpio_vibrator_data *data = dev->data;

	k_mutex_init(&data->lock);

	if (!gpio_is_ready_dt(&config->enable)) {
		LOG_ERR_DEVICE_NOT_READY(config->enable.port);
		return -ENODEV;
	}

	if (gpio_vibrator_has_vcc(config) && !device_is_ready(config->vcc)) {
		LOG_ERR_DEVICE_NOT_READY(config->vcc);
		return -ENODEV;
	}

	return pm_device_driver_init(dev, gpio_vibrator_pm_action);
}

static DEVICE_API(haptics, gpio_vibrator_api) = {
	.select_source = gpio_vibrator_select_source,
	.start_output = gpio_vibrator_start_output,
	.stop_output = gpio_vibrator_stop_output,
};

#define GPIO_VIBRATOR_DEFINE(inst)                                                                 \
	static const struct gpio_vibrator_config gpio_vibrator_config_##inst = {                   \
		.enable = GPIO_DT_SPEC_INST_GET(inst, enable_gpios),                               \
		.vcc = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(inst, vcc_supply)),                   \
	};                                                                                         \
                                                                                                   \
	static struct gpio_vibrator_data gpio_vibrator_data_##inst;                                \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(inst, gpio_vibrator_pm_action);                                   \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, gpio_vibrator_init, PM_DEVICE_DT_INST_GET(inst),               \
			      &gpio_vibrator_data_##inst, &gpio_vibrator_config_##inst,            \
			      POST_KERNEL, CONFIG_HAPTICS_INIT_PRIORITY, &gpio_vibrator_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_VIBRATOR_DEFINE)
