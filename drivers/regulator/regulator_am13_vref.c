/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am13_vref

#include <zephyr/device.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/kernel.h>
#include <soc_sysctl.h>

/*
 * Reference ranges in microvolts, as seen by the ADC. In the 3.3 V range the buffer drives 1.65 V
 * onto VREFHI and the ADC halves its input, so the conversion range is 0 to 3.3 V. In the 2.5 V
 * range the buffer drives 2.5 V and the input is not scaled.
 */
#define VREF_2_5V 2500000
#define VREF_3_3V 3300000

struct regulator_am13_vref_data {
	struct regulator_common_data common;
	int32_t regulator_uv;
};

struct regulator_am13_vref_config {
	struct regulator_common_config common;
};

/* System controller holding ANAREFCTL */
static const struct device *const sysctl = DEVICE_DT_GET(DT_NODELABEL(sysctl));

static int regulator_am13_vref_enable(const struct device *dev)
{
	struct regulator_am13_vref_data *data = dev->data;
	uint32_t val = (data->regulator_uv == VREF_2_5V) ? SYSCTL_ANAREFCTL_ANAREF2P5SEL : 0U;

	/* ANAREFSEL = 0 selects the internal reference */
	return syscon_update_bits(sysctl, SYSCTL_ANAREFCTL_OFFSET,
				  SYSCTL_ANAREFCTL_ANAREFSEL | SYSCTL_ANAREFCTL_ANAREF2P5SEL, val);
}

static int regulator_am13_vref_disable(const struct device *dev)
{
	/* External full scale: 2.5 V or 3.3 V applied to VREFHI, no input scaling in the ADC */
	return syscon_update_bits(sysctl, SYSCTL_ANAREFCTL_OFFSET,
				  SYSCTL_ANAREFCTL_ANAREFSEL | SYSCTL_ANAREFCTL_ANAREF2P5SEL,
				  SYSCTL_ANAREFCTL_ANAREFSEL | SYSCTL_ANAREFCTL_ANAREF2P5SEL);
}

static int regulator_am13_vref_get_voltage(const struct device *dev, int32_t *volt_uv)
{
	struct regulator_am13_vref_data *data = dev->data;

	*volt_uv = data->regulator_uv;

	return 0;
}

static int regulator_am13_vref_set_voltage(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	struct regulator_am13_vref_data *data = dev->data;
	int32_t volt_set;

	if ((min_uv <= VREF_2_5V) && (max_uv >= VREF_2_5V)) {
		volt_set = VREF_2_5V;
	} else if ((min_uv <= VREF_3_3V) && (max_uv >= VREF_3_3V)) {
		volt_set = VREF_3_3V;
	} else {
		return -EINVAL;
	}

	if (volt_set == data->regulator_uv) {
		return 0;
	}

	/* The voltage cannot change while the reference is in use */
	if (regulator_is_enabled(dev)) {
		return -EBUSY;
	}

	data->regulator_uv = volt_set;

	return 0;
}

static int regulator_am13_vref_init(const struct device *dev)
{
	int ret;

	if (!device_is_ready(sysctl)) {
		return -ENODEV;
	}

	regulator_common_data_init(dev);

	/* Start on the external reference */
	ret = regulator_am13_vref_disable(dev);
	if (ret < 0) {
		return ret;
	}

	return regulator_common_init(dev, false);
}

static DEVICE_API(regulator, regulator_am13_vref_api) = {
	.enable = regulator_am13_vref_enable,
	.disable = regulator_am13_vref_disable,
	.set_voltage = regulator_am13_vref_set_voltage,
	.get_voltage = regulator_am13_vref_get_voltage,
};

#define REGULATOR_AM13_VREF_DEFINE(n)                                                              \
	static struct regulator_am13_vref_data data_##n = {                                        \
		.regulator_uv = DT_INST_PROP(n, regulator_uv),                                     \
	};                                                                                         \
                                                                                                   \
	static const struct regulator_am13_vref_config config_##n = {                              \
		.common = REGULATOR_DT_INST_COMMON_CONFIG_INIT(n),                                 \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, regulator_am13_vref_init, NULL, &data_##n, &config_##n,           \
			      POST_KERNEL, CONFIG_REGULATOR_AM13_VREF_INIT_PRIORITY,               \
			      &regulator_am13_vref_api);

DT_INST_FOREACH_STATUS_OKAY(REGULATOR_AM13_VREF_DEFINE)
