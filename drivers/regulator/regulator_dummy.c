/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/regulator.h>

#define DT_DRV_COMPAT zephyr_regulator_dummy

struct regulator_dummy_params {
	int32_t uV;
	regulator_mode_t mode;
	bool en;
};

struct regulator_dummy_config {
	struct regulator_common_config config;
};

struct regulator_dummy_data {
	struct regulator_common_data data;
	struct regulator_dummy_params params;
};

static int regulator_dummy_enable(const struct device *dev)
{
	struct regulator_dummy_data *data = (struct regulator_dummy_data *)dev->data;

	data->params.en = true;

	return 0;
}

static int regulator_dummy_disable(const struct device *dev)
{
	struct regulator_dummy_data *data = (struct regulator_dummy_data *)dev->data;

	data->params.en = false;

	return 0;
}

static int regulator_dummy_is_enabled(const struct device *dev)
{
	struct regulator_dummy_data *data = (struct regulator_dummy_data *)dev->data;

	return ((data->params.en == true) ? 1 : 0);
}

static int regulator_dummy_set_voltage(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	struct regulator_dummy_data *data = (struct regulator_dummy_data *)dev->data;

	data->params.uV = min_uv;

	return 0;
}

static int regulator_dummy_get_voltage(const struct device *dev, int32_t *volt_uv)
{
	struct regulator_dummy_data *data = (struct regulator_dummy_data *)dev->data;

	if (volt_uv == NULL) {
		return -EINVAL;
	}

	*volt_uv = data->params.uV;

	return 0;
}

static int regulator_dummy_set_mode(const struct device *dev, regulator_mode_t mode)
{
	struct regulator_dummy_data *data = (struct regulator_dummy_data *)dev->data;

	data->params.mode = mode;

	return 0;
}

static int regulator_dummy_get_mode(const struct device *dev, regulator_mode_t *mode)
{
	struct regulator_dummy_data *data = (struct regulator_dummy_data *)dev->data;

	if (mode == NULL) {
		return -EINVAL;
	}

	*mode = data->params.mode;

	return 0;
}

static DEVICE_API(regulator, dummy_reg_api) = {
	.enable = regulator_dummy_enable,
	.disable = regulator_dummy_disable,
	.set_voltage = regulator_dummy_set_voltage,
	.get_voltage = regulator_dummy_get_voltage,
	.set_mode = regulator_dummy_set_mode,
	.get_mode = regulator_dummy_get_mode,
	.is_enabled = regulator_dummy_is_enabled,
};

static int regulator_dummy_init(const struct device *dev)
{
	regulator_common_data_init(dev);

	return 0;
}

#define DEFINE_DUMMY_REG_CONFIG(inst)                                                              \
	static struct regulator_dummy_config dummy_reg_config_##inst = {                           \
		.config = REGULATOR_DT_INST_COMMON_CONFIG_INIT(inst),                              \
	};

#define DEFINE_DUMMY_REG_DATA(inst)                                                                \
	static struct regulator_dummy_data dummy_reg_data_##inst = {                               \
		.data = {},                                                                        \
	};

#define DUMMY_REG_DEVICE_INIT(inst)                                                                \
	DEFINE_DUMMY_REG_CONFIG(inst)                                                              \
	DEFINE_DUMMY_REG_DATA(inst)                                                                \
	DEVICE_DT_INST_DEFINE(inst, regulator_dummy_init, NULL, &dummy_reg_data_##inst,            \
			      &dummy_reg_config_##inst, POST_KERNEL,                               \
			      CONFIG_REGULATOR_DUMMY_INIT_PRIORITY, &dummy_reg_api);

DT_INST_FOREACH_STATUS_OKAY(DUMMY_REG_DEVICE_INIT)
