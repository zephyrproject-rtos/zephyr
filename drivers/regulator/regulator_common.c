/*
 * Copyright 2022 Nordic Semiconductor ASA
 * Copyright 2023 Meta Platforms
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/sys/util.h>
#include "regulator_common.h"

void regulator_delay(uint32_t delay_us)
{
	if (delay_us > 0U) {
		k_sleep(K_USEC(delay_us));
	}
}

void regulator_lock(struct regulator_common_data *reg_data)
{
#ifdef CONFIG_REGULATOR_THREAD_SAFE_REFCNT
	(void)k_mutex_lock(&reg_data->lock, K_FOREVER);
#endif
}

void regulator_unlock(struct regulator_common_data *reg_data)
{
#ifdef CONFIG_REGULATOR_THREAD_SAFE_REFCNT
	(void)k_mutex_unlock(&reg_data->lock);
#endif
}

void regulator_common_data_init(const struct device *dev)
{
	struct regulator_common_data *data = dev->data;

#ifdef CONFIG_REGULATOR_THREAD_SAFE_REFCNT
	(void)k_mutex_init(&data->lock);
#endif
	data->refcnt = 0;
#ifdef CONFIG_REGULATOR_CONSUMER
	data->opencnt = 0;
	data->exclusive = false;
	sys_slist_init(&data->consumer_list);
#endif
}

int regulator_common_init(const struct device *dev, bool is_enabled)
{
	const struct regulator_driver_api *api = dev->api;
	const struct regulator_common_config *config = dev->config;
	struct regulator_common_data *data = dev->data;
	int32_t current_uv = 0;
	int ret;

	/* invalid config */
	if ((config->flags & REGULATOR_ALWAYS_ON) && (config->flags & REGULATOR_BOOT_OFF)) {
		return -EINVAL;
	}

	if (config->initial_mode != REGULATOR_INITIAL_MODE_UNKNOWN) {
		if (!IS_REGULATOR_OP_SUPPORTED(api, set_mode)) {
			return -ENOSYS;
		}

		ret = regulator_check_mode_constraint(dev, config->initial_mode);
		if (ret < 0) {
			return ret;
		}

		ret = api->set_mode(dev, config->initial_mode);

		if (ret < 0) {
			return ret;
		}
	}

	if (REGULATOR_ACTIVE_DISCHARGE_GET_BITS(config->flags) !=
	    REGULATOR_ACTIVE_DISCHARGE_DEFAULT) {
		if (!IS_REGULATOR_OP_SUPPORTED(api, set_active_discharge)) {
			return -ENOSYS;
		}

		ret = api->set_active_discharge(
			dev, (bool)REGULATOR_ACTIVE_DISCHARGE_GET_BITS(config->flags));
		if (ret < 0) {
			return ret;
		}
	}

	/* If the regulator device supports voltage change and we have valid
	 * range values, we try to match them before enabling
	 */
	if (IS_REGULATOR_OP_SUPPORTED(api, set_voltage)) {
		int32_t init_uv = config->init_uv;

		if (init_uv > INT32_MIN) {
			/* voltage may not be allowed, even if supported */
			if ((init_uv > config->max_uv) || (init_uv < config->min_uv)) {
				return -EINVAL;
			}

			ret = api->set_voltage(dev, init_uv, init_uv);

			if (ret < 0) {
				return ret;
			}
		}

		/* get_voltage is optional; without it there is nothing to snap */
		if (((config->min_uv > INT32_MIN) || (config->max_uv < INT32_MAX)) &&
		    (IS_REGULATOR_OP_SUPPORTED(api, get_voltage))) {
			if (config->min_uv > config->max_uv) {
				return -EINVAL;
			}

			ret = api->get_voltage(dev, &current_uv);
			if (ret < 0) {
				return ret;
			}

			/* Snap to closest interval value if out of range */
			if (current_uv < config->min_uv) {
				ret = api->set_voltage(dev, config->min_uv, config->min_uv);
				if (ret < 0) {
					return ret;
				}
			} else if (current_uv > config->max_uv) {
				ret = api->set_voltage(dev, config->max_uv, config->max_uv);
				if (ret < 0) {
					return ret;
				}
			}
		}
	}

	if (config->init_ua > INT32_MIN) {
		if (!IS_REGULATOR_OP_SUPPORTED(api, set_current_limit)) {
			return -ENOSYS;
		}

		ret = regulator_check_current_limit_constraint(dev, config->init_ua,
							       config->init_ua);
		if (ret < 0) {
			return ret;
		}

		ret = api->set_current_limit(dev, config->init_ua, config->init_ua);
		if (ret < 0) {
			return ret;
		}
	}

	if (is_enabled) {
		if ((config->flags & REGULATOR_BOOT_OFF) != 0U) {
			if (!IS_REGULATOR_OP_SUPPORTED(api, disable)) {
				return -ENOSYS;
			}
			return api->disable(dev);
		}
	} else if ((config->flags & REGULATOR_INIT_ENABLED) != 0U) {
		if (!IS_REGULATOR_OP_SUPPORTED(api, enable)) {
			return -ENOSYS;
		}

		ret = api->enable(dev);
		if (ret < 0) {
			return ret;
		}

		regulator_delay(config->startup_delay_us);
		is_enabled = true;
	}

	if (((!IS_ENABLED(CONFIG_REGULATOR_CONSUMER)) && is_enabled) ||
	    (config->flags & REGULATOR_ALWAYS_ON)) {
		data->refcnt++;
	}

	return 0;
}

bool regulator_is_enabled_dev(const struct device *dev)
{
	const struct regulator_common_config *config = NULL;
	const struct regulator_driver_api *api = NULL;
	struct regulator_common_data *data = NULL;
	int ret = 0;
	bool enabled;

	if (dev == NULL) {
		return false;
	}

	config = dev->config;
	data = dev->data;
	api = (const struct regulator_driver_api *)dev->api;

	if ((config == NULL) || (data == NULL)) {
		return false;
	}

	if (api == NULL) {
		return false;
	}

	if (config->flags & REGULATOR_ALWAYS_ON) {
		return true;
	}

	regulator_lock(data);

	/* return global reference count */
	if (!IS_REGULATOR_OP_SUPPORTED(api, is_enabled)) {
		enabled = (data->refcnt > 0);
		goto exit;
	}

	ret = api->is_enabled(dev);
	enabled = (ret == 1);
exit:
	regulator_unlock(data);
	return enabled;
}

#if !defined(CONFIG_REGULATOR_CONSUMER)
int regulator_enable(const struct device *dev)
{
	const struct regulator_driver_api *api = dev->api;
	const struct regulator_common_config *config = dev->config;
	struct regulator_common_data *data = dev->data;
	int ret = 0;

	/* enable not supported (always on) */
	if (!IS_REGULATOR_OP_SUPPORTED(api, enable)) {
		return 0;
	}

	/* regulator must stay always on */
	if ((config->flags & REGULATOR_ALWAYS_ON) != 0U) {
		return 0;
	}

	regulator_lock(data);

	data->refcnt++;

	if (data->refcnt == 1) {
		ret = api->enable(dev);
		if (ret < 0) {
			data->refcnt--;
		} else {
			regulator_delay(config->off_on_delay_us);
		}
	}

	regulator_unlock(data);

	return ret;
}

bool regulator_is_enabled(const struct device *dev)
{
	return regulator_is_enabled_dev(dev);
}

int regulator_disable(const struct device *dev)
{
	const struct regulator_driver_api *api = dev->api;
	const struct regulator_common_config *config = dev->config;
	struct regulator_common_data *data = dev->data;
	int ret = 0;

	/* disable not supported (always on) */
	if (!IS_REGULATOR_OP_SUPPORTED(api, disable)) {
		return 0;
	}

	/* regulator must stay always on */
	if ((config->flags & REGULATOR_ALWAYS_ON) != 0U) {
		return 0;
	}

	regulator_lock(data);

	if (data->refcnt > 0) {
		data->refcnt--;

		if (data->refcnt == 0) {
			ret = api->disable(dev);
			if (ret < 0) {
				data->refcnt++;
			}
		}
	}

	regulator_unlock(data);

	return ret;
}

bool regulator_is_supported_voltage(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	return regulator_is_supported_voltage_dev(dev, min_uv, max_uv);
}
#endif

bool regulator_is_supported_voltage_dev(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	const struct regulator_common_config *config = dev->config;
	const struct regulator_driver_api *api = dev->api;
	unsigned int volt_cnt;

	/* voltage may not be allowed, even if supported */
	if ((min_uv > config->max_uv) || (max_uv < config->min_uv)) {
		return false;
	}

	if (IS_REGULATOR_OP_SUPPORTED(api, count_voltages) &&
	    IS_REGULATOR_OP_SUPPORTED(api, list_voltage)) {
		volt_cnt = api->count_voltages(dev);

		for (unsigned int idx = 0U; idx < volt_cnt; idx++) {
			int32_t volt_uv = 0;

			(void)api->list_voltage(dev, idx, &volt_uv);

			if ((volt_uv >= min_uv) && (volt_uv <= max_uv)) {
				return true;
			}
		}
	}

	return false;
}

int regulator_check_voltage_constraint(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	const struct regulator_common_config *config = dev->config;

	/* voltage may not be allowed, even if supported */
	if ((min_uv > config->max_uv) || (max_uv < config->min_uv)) {
		return -EINVAL;
	}

	return 0;
}

#if !defined(CONFIG_REGULATOR_CONSUMER)
int regulator_set_voltage(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	const struct regulator_driver_api *api = dev->api;
	const struct regulator_common_config *config = dev->config;
	int ret;

	if (!IS_REGULATOR_OP_SUPPORTED(api, set_voltage)) {
		return -ENOSYS;
	}

	ret = regulator_check_voltage_constraint(dev, min_uv, max_uv);
	if (ret < 0) {
		return ret;
	}

	return api->set_voltage(dev, MAX(min_uv, config->min_uv), MIN(max_uv, config->max_uv));
}
#endif

int regulator_check_current_limit_constraint(const struct device *dev, int32_t min_ua,
					     int32_t max_ua)
{
	const struct regulator_common_config *config = dev->config;

	/* current limit may not be allowed, even if supported */
	if ((min_ua > config->max_ua) || (max_ua < config->min_ua)) {
		return -EINVAL;
	}

	return 0;
}

#if !defined(CONFIG_REGULATOR_CONSUMER)
int regulator_set_current_limit(const struct device *dev, int32_t min_ua, int32_t max_ua)
{
	const struct regulator_driver_api *api = dev->api;
	const struct regulator_common_config *config = dev->config;
	int ret;

	if (!IS_REGULATOR_OP_SUPPORTED(api, set_current_limit)) {
		return -ENOSYS;
	}

	ret = regulator_check_current_limit_constraint(dev, min_ua, max_ua);
	if (ret < 0) {
		return ret;
	}

	return api->set_current_limit(dev, MAX(min_ua, config->min_ua),
				      MIN(max_ua, config->max_ua));
}
#endif

int regulator_check_mode_constraint(const struct device *dev, regulator_mode_t mode)
{
	const struct regulator_common_config *config = dev->config;
	int ret = -ENOTSUP;

	/* no mode restrictions */
	if (config->allowed_modes_cnt == 0U) {
		return 0;
	}

	/* check if mode is allowed, apply if it is */
	for (uint8_t i = 0U; i < config->allowed_modes_cnt; i++) {
		if (mode == config->allowed_modes[i]) {
			return 0;
		}
	}

	return ret;
}

#if !defined(CONFIG_REGULATOR_CONSUMER)
int regulator_set_mode(const struct device *dev, regulator_mode_t mode)
{
	const struct regulator_driver_api *api = dev->api;
	int ret;

	if (!IS_REGULATOR_OP_SUPPORTED(api, set_mode)) {
		return -ENOSYS;
	}

	ret = regulator_check_mode_constraint(dev, mode);
	if (ret < 0) {
		return ret;
	}

	return api->set_mode(dev, mode);
}
#endif
