/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief DAC driver for the Analog Devices AD74115H software configurable I/O.
 *
 * The DAC is exposed as DAC channel 0 with 14-bit resolution. With the voltage
 * output channel function it sets 0 V to 12 V, or -12 V to 12 V in the bipolar
 * range, with the current output channel function 0 mA to 25 mA. With the loop
 * powered current input and digital input channel functions it sets the current
 * limit, 0 mA to 25 mA.
 */

#define DT_DRV_COMPAT adi_ad74115h_dac

#include <errno.h>

#include <zephyr/drivers/dac.h>
#include <zephyr/drivers/mfd/ad74115h.h>
#include <zephyr/dt-bindings/mfd/ad74115h.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(dac_ad74115h, CONFIG_DAC_LOG_LEVEL);

#define AD74115H_DAC_RESOLUTION 14U

struct dac_ad74115h_config {
	const struct device *mfd_dev;
	bool current_limit_low;
};

static int dac_ad74115h_channel_setup(const struct device *dev,
				      const struct dac_channel_cfg *channel_cfg)
{
	if (channel_cfg->channel_id != 0U) {
		LOG_ERR("unsupported channel id %u", channel_cfg->channel_id);
		return -EINVAL;
	}

	if (channel_cfg->resolution != AD74115H_DAC_RESOLUTION) {
		LOG_ERR("unsupported resolution %u", channel_cfg->resolution);
		return -ENOTSUP;
	}

	if (channel_cfg->internal) {
		LOG_ERR("internal output path is not supported");
		return -ENOTSUP;
	}

	return 0;
}

static int dac_ad74115h_write_value(const struct device *dev, uint8_t channel, uint32_t value)
{
	const struct dac_ad74115h_config *config = dev->config;

	if (channel != 0U) {
		LOG_ERR("unsupported channel %u", channel);
		return -EINVAL;
	}

	if (value > AD74115H_DAC_CODE_MASK) {
		LOG_ERR("value %u out of range", value);
		return -EINVAL;
	}

	return mfd_ad74115h_reg_write(config->mfd_dev, AD74115H_REG_DAC_CODE, (uint16_t)value);
}

static int dac_ad74115h_init(const struct device *dev)
{
	const struct dac_ad74115h_config *config = dev->config;
	uint16_t output_config = 0U;
	uint8_t ch_func;
	int ret;

	if (!device_is_ready(config->mfd_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->mfd_dev);
		return -ENODEV;
	}

	ch_func = mfd_ad74115h_ch_func(config->mfd_dev);
	if ((ch_func != AD74115H_CH_FUNC_VOLTAGE_OUTPUT) &&
	    (ch_func != AD74115H_CH_FUNC_CURRENT_OUTPUT) &&
	    (ch_func != AD74115H_CH_FUNC_CURRENT_INPUT_LOOP_POWER) &&
	    (ch_func != AD74115H_CH_FUNC_DIGITAL_INPUT_LOOP_POWER)) {
		LOG_ERR("unsupported channel function %u", ch_func);
		return -ENOTSUP;
	}

	if (config->current_limit_low) {
		output_config = AD74115H_OUTPUT_CONFIG_CURRENT_LIMIT_LOW;
	}

	ret = mfd_ad74115h_reg_update(config->mfd_dev, AD74115H_REG_OUTPUT_CONFIG,
				      AD74115H_OUTPUT_CONFIG_CURRENT_LIMIT_LOW, output_config);
	if (ret != 0) {
		LOG_ERR("output configuration failed (%d)", ret);
		return ret;
	}

	return 0;
}

static DEVICE_API(dac, dac_ad74115h_api) = {
	.channel_setup = dac_ad74115h_channel_setup,
	.write_value = dac_ad74115h_write_value,
};

#define DAC_AD74115H_DEFINE(inst)                                                                  \
	static const struct dac_ad74115h_config dac_ad74115h_config_##inst = {                     \
		.mfd_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                    \
		.current_limit_low = DT_INST_PROP(inst, adi_dac_current_limit_low),                \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, dac_ad74115h_init, NULL, NULL, &dac_ad74115h_config_##inst,    \
			      POST_KERNEL, CONFIG_MFD_INIT_PRIORITY, &dac_ad74115h_api);

DT_INST_FOREACH_STATUS_OKAY(DAC_AD74115H_DEFINE)
