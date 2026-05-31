/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "regulator_common.h"

#include <stdlib.h>
#include <zephyr/drivers/regulator/regulator_consumer.h>

static int regulator_get_common(struct regulator *regulator, enum regulator_get_type rtype)
{
	const struct device *reg_dev = NULL;
	const struct regulator_common_config *reg_config = NULL;
	struct regulator_common_data *reg_data = NULL;
	int ret = 0;

	reg_dev = regulator->rdev;
	reg_config = reg_dev->config;
	reg_data = reg_dev->data;

	if ((reg_config == NULL) || (reg_data == NULL)) {
		return -ENODEV;
	}

	if (!device_is_ready(reg_dev)) {
		return -ENODEV;
	}

	regulator_lock(reg_data);

	/*
	 * As regulator descriptor is statically defined, avoid double
	 * get().
	 */
	if (true == (sys_slist_find(&reg_data->consumer_list, &regulator->node, NULL))) {
		ret = -EINVAL;
		goto error_unlock;
	}

	/* Check if regulator device is exclusive */
	if (reg_data->exclusive) {
		ret = -EPERM;
		goto error_unlock;
	}

	ret = (int)regulator_is_enabled_dev(reg_dev);

	if (rtype == REGULATOR_EXCLUSIVE) {
		/* Check if regulator in process of being acquired */
		if (reg_data->opencnt) {
			ret = -EINVAL;
			goto error_unlock;
		}

		reg_data->exclusive = true;

		if (ret == 1 && (reg_config->flags & REGULATOR_ALWAYS_ON)) {
			reg_data->refcnt = 1;
			regulator->enable_count = 1;
		} else {
			reg_data->refcnt = 0;
			regulator->enable_count = 0;
		}
	}

	if (ret >= 0) {
		if (reg_config->flags & REGULATOR_ALWAYS_ON) {
			regulator->always_on = true;
		}

		reg_data->opencnt++;
		sys_slist_append(&reg_data->consumer_list, &regulator->node);
		ret = 0;
	}
error_unlock:
	regulator_unlock(reg_data);
	return ret;
}

int regulator_get_type(struct regulator *regulator, enum regulator_get_type rtype)
{
	if (regulator == NULL || regulator->rdev == NULL) {
		return -EINVAL;
	}

	if (rtype >= MAX_REGULATOR_TYPE) {
		return -EINVAL;
	}

	return regulator_get_common(regulator, rtype);
}

int regulator_get(struct regulator *regulator)
{
	return regulator_get_type(regulator, REGULATOR_NORMAL);
}

int regulator_enable(struct regulator *regulator)
{
	const struct device *reg_dev = NULL;
	const struct regulator_common_config *reg_config = NULL;
	const struct regulator_driver_api *api = NULL;
	struct regulator_common_data *reg_data = NULL;
	int ret = 0;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	reg_config = reg_dev->config;
	reg_data = reg_dev->data;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (api == NULL) {
		return -ENOSYS;
	}

	if ((reg_config == NULL) || (reg_data == NULL)) {
		return -ENODEV;
	}

	if (regulator->always_on || !IS_REGULATOR_OP_SUPPORTED(api, enable)) {
		return 0;
	}

	regulator_lock(reg_data);
	regulator->enable_count++;

	if (regulator->enable_count == 1) {
		if (reg_data->refcnt == 0) {
			ret = api->enable(reg_dev);

			if (ret < 0) {
				regulator->enable_count--;
				goto ret_unlock;
			}

			regulator_delay(reg_config->off_on_delay_us);
		}

		/* increment global enable count for regulator device */
		reg_data->refcnt++;
	}
ret_unlock:
	regulator_unlock(reg_data);

	return ret;
}

int regulator_disable(struct regulator *regulator)
{
	const struct device *reg_dev = NULL;
	const struct regulator_common_config *reg_config = NULL;
	const struct regulator_driver_api *api = NULL;
	struct regulator_common_data *reg_data = NULL;
	int ret = 0;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	reg_config = reg_dev->config;
	reg_data = reg_dev->data;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (api == NULL) {
		return -ENOSYS;
	}

	if ((reg_config == NULL) || (reg_data == NULL)) {
		return -ENODEV;
	}

	/*
	 * check if request is for Always-On regulator; technically we should return EPERM here but
	 * framework returns '0' so do the same.
	 */
	if (regulator->always_on) {
		return 0;
	}

	regulator_lock(reg_data);

	/* enable-count is unbalanced */
	if (regulator->enable_count == 0) {
		ret = -EINVAL;
		goto error_unlock;
	}

	if (regulator->enable_count == 1) {
		/* check global use-count */
		if (reg_data->refcnt == 1) {
			if (IS_REGULATOR_OP_SUPPORTED(api, disable)) {
				ret = api->disable(reg_dev);
				if (ret < 0) {
					goto error_unlock;
				}
			}
		}
		reg_data->refcnt--;
	}

	/* balance the consumer enable-count */
	if (ret == 0) {
		regulator->enable_count--;
	}

error_unlock:
	regulator_unlock(reg_data);

	return ret;
}

static int regulator_consumer_voltage_constraint(struct regulator *regulator, int32_t min_uV,
						 int32_t max_uV)
{
	/* short circuit if same as previous voltage request */
	if (regulator->regulator_params.min_uV == min_uV &&
	    regulator->regulator_params.max_uV == max_uV) {
		return 1;
	}

	return 0;
}

static int regulator_sync_voltage(const struct device *reg_dev, int32_t *min_uV, int32_t *max_uV)
{
	struct regulator_common_data *reg_data = reg_dev->data;
	struct regulator *consumer = NULL, *safe_node = NULL;

	if (min_uV == NULL || max_uV == NULL) {
		return -EINVAL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&reg_data->consumer_list, consumer, safe_node, node) {
		/* this consumer has not set voltage yet and is okay with current values */
		if (!consumer->regulator_params.min_uV && !consumer->regulator_params.max_uV) {
			continue;
		}

		if (consumer->regulator_params.min_uV > *min_uV) {
			*min_uV = consumer->regulator_params.min_uV;
		}

		if (consumer->regulator_params.max_uV < *max_uV) {
			*max_uV = consumer->regulator_params.max_uV;
		}
	}

	if (*min_uV > *max_uV) {
		return -EINVAL;
	}

	return 0;
}

int regulator_set_voltage(struct regulator *regulator, int32_t min_uV, int32_t max_uV)
{
	const struct device *reg_dev = NULL;
	const struct regulator_common_config *reg_config = NULL;
	const struct regulator_driver_api *api = NULL;
	struct regulator_common_data *reg_data = NULL;
	int ret = 0;
	int32_t curr_min_uV = 0, curr_max_uV = 0, current_uV = 0;
	int32_t req_min_uV = INT32_MIN, req_max_uV = INT32_MAX;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	reg_config = reg_dev->config;
	reg_data = reg_dev->data;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (api == NULL || !IS_REGULATOR_OP_SUPPORTED(api, set_voltage)) {
		return -ENOSYS;
	}

	if ((reg_config == NULL) || (reg_data == NULL)) {
		return -ENODEV;
	}

	regulator_lock(reg_data);

	/* device constrains */
	ret = regulator_check_voltage_constraint(reg_dev, min_uV, max_uV);
	if (ret < 0) {
		goto unlock;
	}

	ret = regulator_consumer_voltage_constraint(regulator, min_uV, max_uV);
	if (ret < 0) {
		goto unlock;
	}

	/* return immediately if short-ckt req. or voltage change is not
	 * supported.
	 */
	if (ret == 1) {
		ret = 0;
		goto unlock;
	}

	curr_min_uV = regulator->regulator_params.min_uV;
	curr_max_uV = regulator->regulator_params.max_uV;

	regulator->regulator_params.min_uV = min_uV;
	regulator->regulator_params.max_uV = max_uV;

	if (reg_config->min_uv != INT32_MIN) {
		req_min_uV = reg_config->min_uv;
	}

	if (reg_config->max_uv != INT32_MAX) {
		req_max_uV = reg_config->max_uv;
	}

	ret = regulator_sync_voltage(reg_dev, &req_min_uV, &req_max_uV);
	if (ret < 0) {
		goto error_unlock;
	}

	ret = regulator_check_voltage_constraint(reg_dev, req_min_uV, req_max_uV);
	if (ret < 0) {
		goto error_unlock;
	}

	/* check current vs desired */
	if (!IS_REGULATOR_OP_SUPPORTED(api, get_voltage)) {
		ret = -EINVAL;
		goto error_unlock;
	}

	ret = api->get_voltage(reg_dev, &current_uV);
	if (ret < 0) {
		goto error_unlock;
	}

	if (req_min_uV != current_uV) {
		ret = api->set_voltage(reg_dev, req_min_uV, req_max_uV);
	}

error_unlock:
	if (ret < 0) {
		regulator->regulator_params.min_uV = curr_min_uV;
		regulator->regulator_params.max_uV = curr_max_uV;
	}
unlock:
	regulator_unlock(reg_data);
	return ret;
}

int regulator_set_mode(struct regulator *regulator, regulator_mode_t mode)
{
	const struct device *reg_dev = NULL;
	const struct regulator_common_config *reg_config = NULL;
	struct regulator_common_data *reg_data = NULL;
	const struct regulator_driver_api *api = NULL;
	int ret = 0;
	regulator_mode_t current_mode = 0, req_mode = 0;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	reg_config = reg_dev->config;
	reg_data = reg_dev->data;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (api == NULL || !IS_REGULATOR_OP_SUPPORTED(api, set_mode)) {
		return -ENOSYS;
	}

	if ((reg_config == NULL) || (reg_data == NULL)) {
		return -ENODEV;
	}

	regulator_lock(reg_data);

	current_mode = regulator->regulator_params.mode;
	ret = regulator_check_mode_constraint(reg_dev, mode);

	if (ret < 0) {
		goto error_unlock;
	}

	/* short circuit if same mode is requested */
	if (IS_REGULATOR_OP_SUPPORTED(api, get_mode)) {
		ret = api->get_mode(reg_dev, &req_mode);

		if ((ret == 0) && (mode == req_mode)) {
			regulator->regulator_params.mode = mode;
			goto error_unlock;
		}
	}

	regulator->regulator_params.mode = mode;
	ret = api->set_mode(reg_dev, mode);

	if (ret < 0) {
		regulator->regulator_params.mode = current_mode;
	}
error_unlock:
	regulator_unlock(reg_data);
	return ret;
}

int regulator_set_current_limit(const struct regulator *regulator, int32_t min_ua, int32_t max_ua)
{
	const struct device *reg_dev = NULL;
	const struct regulator_common_config *reg_config = NULL;
	struct regulator_common_data *reg_data = NULL;
	const struct regulator_driver_api *api = NULL;
	int ret = 0;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	reg_config = reg_dev->config;
	reg_data = reg_dev->data;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (api == NULL || !IS_REGULATOR_OP_SUPPORTED(api, set_current_limit)) {
		return -ENOSYS;
	}

	if ((reg_config == NULL) || (reg_data == NULL)) {
		return -ENODEV;
	}

	regulator_lock(reg_data);

	ret = regulator_check_current_limit_constraint(reg_dev, min_ua, max_ua);

	if (ret < 0) {
		goto error_unlock;
	}

	ret = api->set_current_limit(reg_dev, MAX(min_ua, reg_config->min_ua),
				     MIN(max_ua, reg_config->max_ua));
error_unlock:
	regulator_unlock(reg_data);
	return ret;
}

bool regulator_is_enabled(struct regulator *regulator)
{
	if (regulator == NULL) {
		return false;
	}

	if (regulator->always_on) {
		return true;
	}

	if (regulator->rdev == NULL) {
		return false;
	}

	return regulator_is_enabled_dev(regulator->rdev);
}

unsigned int regulator_count_voltages(struct regulator *regulator)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api = NULL;

	if (regulator == NULL) {
		return 0U;
	}

	if (regulator->rdev == NULL) {
		return 0U;
	}

	reg_dev = regulator->rdev;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (!IS_REGULATOR_OP_SUPPORTED(api, count_voltages)) {
		return 0U;
	}

	return api->count_voltages(reg_dev);
}

int regulator_list_voltage(struct regulator *regulator, unsigned int idx, int32_t *volt_uv)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api = NULL;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (!IS_REGULATOR_OP_SUPPORTED(api, list_voltage)) {
		return -EINVAL;
	}

	return api->list_voltage(reg_dev, idx, volt_uv);
}

int regulator_get_voltage(const struct regulator *regulator, int32_t *volt_uv)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api = NULL;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (!IS_REGULATOR_OP_SUPPORTED(api, get_voltage)) {
		return -ENOSYS;
	}

	return api->get_voltage(reg_dev, volt_uv);
}

unsigned int regulator_count_current_limits(const struct regulator *regulator)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api = NULL;

	if (regulator == NULL) {
		return 0U;
	}

	if (regulator->rdev == NULL) {
		return 0U;
	}

	reg_dev = regulator->rdev;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (!IS_REGULATOR_OP_SUPPORTED(api, count_current_limits)) {
		return 0U;
	}

	return api->count_current_limits(reg_dev);
}

int regulator_list_current_limit(const struct regulator *regulator, unsigned int idx,
				 int32_t *current_ua)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api = NULL;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (!IS_REGULATOR_OP_SUPPORTED(api, list_current_limit)) {
		return -EINVAL;
	}

	return api->list_current_limit(reg_dev, idx, current_ua);
}

int regulator_get_mode(const struct regulator *regulator, regulator_mode_t *mode)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api = NULL;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (!IS_REGULATOR_OP_SUPPORTED(api, get_mode)) {
		return -ENOSYS;
	}

	return api->get_mode(reg_dev, mode);
}

int regulator_get_current_limit(const struct regulator *regulator, int32_t *curr_ua)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api = NULL;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	api = (const struct regulator_driver_api *)reg_dev->api;

	if (!IS_REGULATOR_OP_SUPPORTED(api, get_current_limit)) {
		return -ENOSYS;
	}

	return api->get_current_limit(reg_dev, curr_ua);
}

bool regulator_is_supported_voltage(struct regulator *regulator, int32_t min_uv, int32_t max_uv)
{
	if (regulator == NULL) {
		return false;
	}

	if (regulator->rdev == NULL) {
		return false;
	}

	return regulator_is_supported_voltage_dev(regulator->rdev, min_uv, max_uv);
}

int regulator_set_active_discharge(struct regulator *regulator, bool active_discharge)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	api = DEVICE_API_GET(regulator, reg_dev);

	if (!IS_REGULATOR_OP_SUPPORTED(api, set_active_discharge)) {
		return -ENOSYS;
	}

	return api->set_active_discharge(reg_dev, active_discharge);
}

int regulator_get_active_discharge(struct regulator *regulator, bool *active_discharge)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	api = DEVICE_API_GET(regulator, reg_dev);

	if (!IS_REGULATOR_OP_SUPPORTED(api, get_active_discharge)) {
		return -ENOSYS;
	}

	return api->get_active_discharge(reg_dev, active_discharge);
}

int regulator_get_error_flags(const struct regulator *regulator, regulator_error_flags_t *flags)
{
	const struct device *reg_dev = NULL;
	const struct regulator_driver_api *api = NULL;

	if (regulator == NULL) {
		return -EINVAL;
	}

	if (regulator->rdev == NULL) {
		return -ENODEV;
	}

	reg_dev = regulator->rdev;
	api = DEVICE_API_GET(regulator, reg_dev);

	if (!IS_REGULATOR_OP_SUPPORTED(api, get_error_flags)) {
		return -ENOSYS;
	}

	return api->get_error_flags(reg_dev, flags);
}
