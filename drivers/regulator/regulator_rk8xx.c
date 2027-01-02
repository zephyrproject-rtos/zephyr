/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rockchip_rk806_regulator

#include <errno.h>
#include <zephyr/drivers/mfd/rk8xx.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/linear_range.h>
#include <zephyr/sys/minmax.h>

LOG_MODULE_REGISTER(regulator_rk8xx, CONFIG_REGULATOR_LOG_LEVEL);

struct rk806_regulator_config {
	struct regulator_common_config common;
	const struct device *mfd;
	const struct linear_range *ranges;
	size_t num_ranges;
	uint8_t enable_reg;
	uint8_t enable_mask;
	uint8_t vsel_reg;
};

/*
 * Both voltage tables saturate at 3.4 V. Keep the entire selector space
 * decodable, including values left by the boot firmware.
 */
static const struct linear_range __maybe_unused buck_ranges[] = {
	LINEAR_RANGE_INIT(500000, 6250, 0, 159),
	LINEAR_RANGE_INIT(1500000, 25000, 160, 235),
	LINEAR_RANGE_INIT(3400000, 0, 236, 255),
};

static const struct linear_range __maybe_unused ldo_ranges[] = {
	LINEAR_RANGE_INIT(500000, 12500, 0, 231),
	LINEAR_RANGE_INIT(3400000, 0, 232, 255),
};

static int rk806_set_enabled(const struct device *dev, bool enabled)
{
	const struct rk806_regulator_config *cfg = dev->config;
	uint8_t value = cfg->enable_mask << 4;

	/* Bits 7:4 enable writes to the corresponding bits in 3:0. */
	if (enabled) {
		value |= cfg->enable_mask;
	}

	return mfd_rk8xx_reg_write(cfg->mfd, cfg->enable_reg, value);
}

static int rk806_enable(const struct device *dev)
{
	return rk806_set_enabled(dev, true);
}

static int rk806_disable(const struct device *dev)
{
	return rk806_set_enabled(dev, false);
}

static unsigned int rk806_count_voltages(const struct device *dev)
{
	const struct rk806_regulator_config *cfg = dev->config;

	return linear_range_group_values_count(cfg->ranges, cfg->num_ranges);
}

static int rk806_list_voltage(const struct device *dev, unsigned int idx, int32_t *uv)
{
	const struct rk806_regulator_config *cfg = dev->config;

	if (idx > UINT8_MAX) {
		return -EINVAL;
	}

	return linear_range_group_get_value(cfg->ranges, cfg->num_ranges, idx, uv);
}

static int rk806_get_voltage(const struct device *dev, int32_t *uv)
{
	const struct rk806_regulator_config *cfg = dev->config;
	uint8_t selector;
	int ret;

	ret = mfd_rk8xx_reg_read(cfg->mfd, cfg->vsel_reg, &selector);
	if (ret != 0) {
		return ret;
	}

	return rk806_list_voltage(dev, selector, uv);
}

static int rk806_set_voltage(const struct device *dev, int32_t min_uv, int32_t max_uv)
{
	const struct rk806_regulator_config *cfg = dev->config;

	/*
	 * Intersect the window with each segment so a request spanning two
	 * segments selects the lowest supported voltage in the window.
	 */
	for (size_t i = 0; i < cfg->num_ranges; i++) {
		const struct linear_range *range = &cfg->ranges[i];
		int32_t low = max(min_uv, range->min);
		int32_t high = min(max_uv, linear_range_get_max_value(range));
		uint16_t selector;

		if (low <= high && linear_range_get_win_index(range, low, high, &selector) == 0) {
			return mfd_rk8xx_reg_write(cfg->mfd, cfg->vsel_reg, (uint8_t)selector);
		}
	}

	return -EINVAL;
}

static DEVICE_API(regulator, rk806_api) = {
	.enable = rk806_enable,
	.disable = rk806_disable,
	.count_voltages = rk806_count_voltages,
	.list_voltage = rk806_list_voltage,
	.get_voltage = rk806_get_voltage,
	.set_voltage = rk806_set_voltage,
};

/* A board may disable all rails while keeping the regulator parent enabled. */
static int __maybe_unused rk806_regulator_init(const struct device *dev)
{
	const struct rk806_regulator_config *cfg = dev->config;
	uint8_t value;
	int ret;

	regulator_common_data_init(dev);
	if (!device_is_ready(cfg->mfd)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->mfd);
		return -ENODEV;
	}

	ret = mfd_rk8xx_reg_read(cfg->mfd, cfg->enable_reg, &value);
	if (ret != 0) {
		return ret;
	}

	return regulator_common_init(dev, (value & cfg->enable_mask) != 0U);
}

#define RK806_DEFINE(node, table, en, bit, vsel)                                                   \
	static struct regulator_common_data UTIL_CAT(rk806_data_, node);                           \
	static const struct rk806_regulator_config UTIL_CAT(rk806_cfg_, node) = {                  \
		.common = REGULATOR_DT_COMMON_CONFIG_INIT(node),                                   \
		.mfd = DEVICE_DT_GET(DT_GPARENT(node)),                                            \
		.ranges = table,                                                                   \
		.num_ranges = ARRAY_SIZE(table),                                                   \
		.enable_reg = en,                                                                  \
		.enable_mask = BIT(bit),                                                           \
		.vsel_reg = vsel,                                                                  \
	};                                                                                         \
	DEVICE_DT_DEFINE(node, rk806_regulator_init, NULL, &UTIL_CAT(rk806_data_, node),           \
			 &UTIL_CAT(rk806_cfg_, node), POST_KERNEL,                                 \
			 CONFIG_REGULATOR_RK8XX_INIT_PRIORITY, &rk806_api);

#define RK806_RAIL(inst, child, type, en, bit, vsel)                                               \
	COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(DT_INST_CHILD(inst, child)), \
		    (RK806_DEFINE(DT_INST_CHILD(inst, child), type##_ranges, en, bit, vsel)), ())

/* Output name, voltage table, POWER_EN register, enable bit, ON_VSEL register. */
#define RK806_REGULATORS(inst)                                                                     \
	RK806_RAIL(inst, dcdc_reg1, buck, 0x00, 0, 0x1a)                                           \
	RK806_RAIL(inst, dcdc_reg2, buck, 0x00, 1, 0x1b)                                           \
	RK806_RAIL(inst, dcdc_reg3, buck, 0x00, 2, 0x1c)                                           \
	RK806_RAIL(inst, dcdc_reg4, buck, 0x00, 3, 0x1d)                                           \
	RK806_RAIL(inst, dcdc_reg5, buck, 0x01, 0, 0x1e)                                           \
	RK806_RAIL(inst, dcdc_reg6, buck, 0x01, 1, 0x1f)                                           \
	RK806_RAIL(inst, dcdc_reg7, buck, 0x01, 2, 0x20)                                           \
	RK806_RAIL(inst, dcdc_reg8, buck, 0x01, 3, 0x21)                                           \
	RK806_RAIL(inst, dcdc_reg9, buck, 0x02, 0, 0x22)                                           \
	RK806_RAIL(inst, dcdc_reg10, buck, 0x02, 1, 0x23)                                          \
	RK806_RAIL(inst, nldo_reg1, ldo, 0x03, 0, 0x43)                                            \
	RK806_RAIL(inst, nldo_reg2, ldo, 0x03, 1, 0x44)                                            \
	RK806_RAIL(inst, nldo_reg3, ldo, 0x03, 2, 0x45)                                            \
	RK806_RAIL(inst, nldo_reg4, ldo, 0x03, 3, 0x46)                                            \
	RK806_RAIL(inst, nldo_reg5, ldo, 0x05, 2, 0x47)                                            \
	RK806_RAIL(inst, pldo_reg1, ldo, 0x04, 1, 0x4e)                                            \
	RK806_RAIL(inst, pldo_reg2, ldo, 0x04, 2, 0x4f)                                            \
	RK806_RAIL(inst, pldo_reg3, ldo, 0x04, 3, 0x50)                                            \
	RK806_RAIL(inst, pldo_reg4, ldo, 0x05, 0, 0x51)                                            \
	RK806_RAIL(inst, pldo_reg5, ldo, 0x05, 1, 0x52)                                            \
	RK806_RAIL(inst, pldo_reg6, ldo, 0x04, 0, 0x53)

DT_INST_FOREACH_STATUS_OKAY(RK806_REGULATORS)
