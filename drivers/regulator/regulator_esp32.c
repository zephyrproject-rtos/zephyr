/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_regulator

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/logging/log.h>
#include <hal/ldo_ll.h>

LOG_MODULE_REGISTER(regulator_esp32, CONFIG_REGULATOR_LOG_LEVEL);

struct regulator_esp32_config {
	struct regulator_common_config common;
	int ldo_unit;
};

struct regulator_esp32_data {
	struct regulator_common_data common;
};

static bool regulator_esp32_is_psram_ldo(int ldo_unit)
{
#if DT_NODE_HAS_PROP(DT_NODELABEL(psram0), vin_supply)
	if (IS_ENABLED(CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM) &&
	    ldo_unit == LDO_ID2UNIT(DT_REG_ADDR(DT_PHANDLE(DT_NODELABEL(psram0), vin_supply)))) {
		return true;
	}
#else
	ARG_UNUSED(ldo_unit);
#endif

	return false;
}

static int regulator_esp32_enable(const struct device *dev)
{
	const struct regulator_esp32_config *config = dev->config;

	ldo_ll_enable_current_limit(config->ldo_unit, true);
	ldo_ll_set_owner(config->ldo_unit, LDO_LL_UNIT_OWNER_SW);
	ldo_ll_enable_ripple_suppression(config->ldo_unit, true);
	ldo_ll_enable(config->ldo_unit, true);
	ldo_ll_enable_current_limit(config->ldo_unit, false);

	return 0;
}

static int regulator_esp32_disable(const struct device *dev)
{
	const struct regulator_esp32_config *config = dev->config;

	if (regulator_esp32_is_psram_ldo(config->ldo_unit)) {
		return -EPERM;
	}

	ldo_ll_enable_ripple_suppression(config->ldo_unit, false);
	ldo_ll_enable(config->ldo_unit, false);

	return 0;
}

static int regulator_esp32_set_voltage(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	const struct regulator_esp32_config *config = dev->config;
	int voltage_mv = min_uv / 1000;
	uint8_t dref = 0U;
	uint8_t mul = 0U;
	bool use_rail = false;

	if (voltage_mv < LDO_LL_RECOMMEND_MIN_VOLTAGE_MV || voltage_mv > LDO_LL_RAIL_VOLTAGE_MV ||
	    min_uv > max_uv) {
		return -EINVAL;
	}

	ldo_ll_voltage_to_dref_mul(config->ldo_unit, voltage_mv, &dref, &mul, &use_rail);
	ldo_ll_adjust_voltage(config->ldo_unit, dref, mul, use_rail);

	return 0;
}

static int regulator_esp32_get_voltage(const struct device *dev, int32_t *volt_uv)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(volt_uv);

	return -ENOSYS;
}

static DEVICE_API(regulator, regulator_esp32_api) = {
	.enable = regulator_esp32_enable,
	.disable = regulator_esp32_disable,
	.set_voltage = regulator_esp32_set_voltage,
	.get_voltage = regulator_esp32_get_voltage,
};

static int regulator_esp32_init(const struct device *dev)
{
	const struct regulator_esp32_config *config = dev->config;
	bool is_enabled = regulator_esp32_is_psram_ldo(config->ldo_unit);

	regulator_common_data_init(dev);

	return regulator_common_init(dev, is_enabled);
}

#define REGULATOR_ESP32_DEFINE(node)                                                               \
	static struct regulator_esp32_data data_##node;                                            \
                                                                                                   \
	static const struct regulator_esp32_config config_##node = {                               \
		.common = REGULATOR_DT_COMMON_CONFIG_INIT(node),                                   \
		.ldo_unit = LDO_ID2UNIT(DT_REG_ADDR(node)),                                        \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_DEFINE(node, regulator_esp32_init, NULL, &data_##node, &config_##node,           \
			 PRE_KERNEL_1, CONFIG_REGULATOR_ESP32_INIT_PRIORITY,                       \
			 &regulator_esp32_api);

#define REGULATOR_ESP32_DEFINE_ALL(inst)                                                           \
	DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, REGULATOR_ESP32_DEFINE)

DT_INST_FOREACH_STATUS_OKAY(REGULATOR_ESP32_DEFINE_ALL)
