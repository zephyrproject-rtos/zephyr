/*
 * Copyright (c) 2026 DinhNam <nam.dinh@intins.vn>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/dac.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(dac_ltc26x6, CONFIG_DAC_LOG_LEVEL);

#define LTC26X6_DATA_WORD_BITS 16U

#define LTC26X6_CMD_MASK             GENMASK(7, 4)
#define LTC26X6_CMD_WRITE_INPUT      0
#define LTC26X6_CMD_UPDATE_DAC       BIT(0)
#define LTC26X6_CMD_WRITE_AND_UPDATE (BIT(0) | BIT(1))
#define LTC26X6_CMD_POWER_DOWN       BIT(2)

#define LTC26X6_INPUT_WORD_SIZE 3U

struct ltc26x6_config {
	struct i2c_dt_spec bus;
	uint8_t resolution;
};

static int ltc26x6_channel_setup(const struct device *dev,
				 const struct dac_channel_cfg *channel_cfg)
{
	const struct ltc26x6_config *config = dev->config;

	if (channel_cfg->channel_id != 0) {
		LOG_ERR("invalid channel %u", channel_cfg->channel_id);
		return -EINVAL;
	}

	if (channel_cfg->resolution != config->resolution) {
		LOG_ERR("invalid resolution %u", channel_cfg->resolution);
		return -EINVAL;
	}

	if (channel_cfg->internal) {
		LOG_ERR("internal channels not supported");
		return -ENOTSUP;
	}

	return 0;
}

static int ltc26x6_write_value(const struct device *dev, uint8_t channel, uint32_t value)
{
	const struct ltc26x6_config *config = dev->config;
	uint8_t input_word[LTC26X6_INPUT_WORD_SIZE];

	if (channel != 0) {
		LOG_ERR("invalid channel %u", channel);
		return -EINVAL;
	}

	if (value > BIT_MASK(config->resolution)) {
		LOG_ERR("invalid value %u", value);
		return -EINVAL;
	}

	value <<= LTC26X6_DATA_WORD_BITS - config->resolution;

	input_word[0] = FIELD_PREP(LTC26X6_CMD_MASK, LTC26X6_CMD_WRITE_AND_UPDATE);
	sys_put_be16(value, &input_word[1]);

	return i2c_write_dt(&config->bus, input_word, sizeof(input_word));
}

static int ltc26x6_init(const struct device *dev)
{
	const struct ltc26x6_config *config = dev->config;

	if (!i2c_is_ready_dt(&config->bus)) {
		LOG_ERR("bus %s not ready", config->bus.bus->name);
		return -ENODEV;
	}

	return 0;
}

static DEVICE_API(dac, ltc26x6_driver_api) = {
	.channel_setup = ltc26x6_channel_setup,
	.write_value = ltc26x6_write_value,
};

#define LTC26X6_DEFINE(inst, name, res)                                                            \
	static const struct ltc26x6_config ltc26x6_config_##name##_##inst = {                      \
		.bus = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.resolution = res,                                                                 \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, ltc26x6_init, NULL, NULL, &ltc26x6_config_##name##_##inst,     \
			      POST_KERNEL, CONFIG_DAC_LTC26X6_INIT_PRIORITY, &ltc26x6_driver_api);

#define DT_DRV_COMPAT lltc_ltc2606
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
#define LTC2606_RESOLUTION 16
DT_INST_FOREACH_STATUS_OKAY_VARGS(LTC26X6_DEFINE, DT_DRV_COMPAT, LTC2606_RESOLUTION)
#endif
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT lltc_ltc2616
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
#define LTC2616_RESOLUTION 14
DT_INST_FOREACH_STATUS_OKAY_VARGS(LTC26X6_DEFINE, DT_DRV_COMPAT, LTC2616_RESOLUTION)
#endif
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT lltc_ltc2626
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
#define LTC2626_RESOLUTION 12
DT_INST_FOREACH_STATUS_OKAY_VARGS(LTC26X6_DEFINE, DT_DRV_COMPAT, LTC2626_RESOLUTION)
#endif
#undef DT_DRV_COMPAT
