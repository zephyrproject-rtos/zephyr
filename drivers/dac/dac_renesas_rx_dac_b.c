/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT renesas_rx_dac_b

#include <zephyr/drivers/dac.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/logging/log.h>
#include "r_dac_api.h"
#include "r_dac_b.h"

LOG_MODULE_REGISTER(dac_renesas_rx, CONFIG_DAC_LOG_LEVEL);

struct dac_renesas_rx_config {
	const struct pinctrl_dev_config *pcfg;
	bool has_output_amplifier;
	bool has_internal_output;
};

struct dac_renesas_rx_data {
	dac_b_instance_ctrl_t dac;
	struct st_dac_cfg f_config;
};

#ifdef CONFIG_DAC_RENESAS_RX_DAC_B_VREFH_LOW
#define DAC_RENESAS_RX_BUFFERED_MIN 0x1F8U
#define DAC_RENESAS_RX_BUFFERED_MAX 0xE07U
#else
#define DAC_RENESAS_RX_BUFFERED_MIN 0x0E0U
#define DAC_RENESAS_RX_BUFFERED_MAX 0xF1FU
#endif

static int dac_renesas_rx_write_value(const struct device *dev, uint8_t channel, uint32_t value)
{
	struct dac_renesas_rx_data *data = dev->data;
	dac_b_extended_cfg_t *config_extend = (dac_b_extended_cfg_t *)data->f_config.p_extend;
	fsp_err_t fsp_err;

	if (channel != 0) {
		LOG_ERR("wrong channel id '%hhu'", channel);
		return -ENOTSUP;
	}

	if (value >= 4096U) {
		LOG_ERR("value %u out of 12-bit range", value);
		return -EINVAL;
	}

	if (data->dac.channel_opened == 0U) {
		return -EINVAL;
	}

	if (config_extend->output_amplifier_enabled) {
		if (value < DAC_RENESAS_RX_BUFFERED_MIN) {
			value = DAC_RENESAS_RX_BUFFERED_MIN;
		} else if (value > DAC_RENESAS_RX_BUFFERED_MAX) {
			value = DAC_RENESAS_RX_BUFFERED_MAX;
		}
	}

	fsp_err = R_DAC_B_Write(&data->dac, value);
	if (FSP_SUCCESS != fsp_err) {
		return -EIO;
	}

	return 0;
}

static int dac_renesas_rx_channel_setup(const struct device *dev,
					const struct dac_channel_cfg *channel_cfg)
{
	const struct dac_renesas_rx_config *config = dev->config;
	struct dac_renesas_rx_data *data = dev->data;
	dac_b_extended_cfg_t *config_extend = (dac_b_extended_cfg_t *)data->f_config.p_extend;
	dac_b_output_t output_mode;
	fsp_err_t fsp_err;

	if (channel_cfg->channel_id != 0) {
		LOG_ERR("wrong channel id '%hhu'", channel_cfg->channel_id);
		return -ENOTSUP;
	}

	if (channel_cfg->resolution != 12) {
		LOG_ERR("Resolution not supported");
		return -ENOTSUP;
	}

	if (channel_cfg->buffered && channel_cfg->internal) {
		LOG_ERR("The output amplifier is only supported in external output mode");
		return -ENOTSUP;
	}

	if (!config->has_output_amplifier && channel_cfg->buffered) {
		LOG_ERR("The MCU doesn't support the buffer feature");
		return -ENOTSUP;
	}

	if (!config->has_internal_output && channel_cfg->internal) {
		LOG_ERR("The MCU doesn't support the internal output feature");
		return -ENOTSUP;
	}

	if (data->dac.channel_opened != 0) {
		fsp_err = R_DAC_B_Close(&data->dac);
		if (FSP_SUCCESS != fsp_err) {
			return -EIO;
		}
	}

	if (channel_cfg->internal) {
		/* Enable both outputs when internal output is enabled.
		 * According to the hardware manual, no restriction was found that
		 * requires disabling the external output path.
		 */
		output_mode = DAC_B_OUTPUT_BOTH;
	} else {
		output_mode = DAC_B_OUTPUT_EXTERNAL;
	}

	if (config->has_output_amplifier) {
		config_extend->output_amplifier_enabled = channel_cfg->buffered;
	}

	if (config->has_internal_output) {
		config_extend->internal_output_enabled = output_mode;
	}

	fsp_err = R_DAC_B_Open(&data->dac, &data->f_config);
	if (FSP_SUCCESS != fsp_err) {
		return -EIO;
	}

	fsp_err = R_DAC_B_Start(&data->dac);
	if (FSP_SUCCESS != fsp_err) {
		return -EIO;
	}

	return 0;
}

static int dac_renesas_rx_init(const struct device *dev)
{
	const struct dac_renesas_rx_config *config = dev->config;
	int ret;

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static DEVICE_API(dac, dac_renesas_rx_api) = {
	.channel_setup = dac_renesas_rx_channel_setup,
	.write_value = dac_renesas_rx_write_value,
};

#ifdef CONFIG_DAC_RENESAS_RX_DAC_B_VREFH_NORMAL
#define DAC_RENESAS_RX_VREF DAC_B_VREFH_NORMAL
#elif defined(CONFIG_DAC_RENESAS_RX_DAC_B_VREFH_LOW)
#define DAC_RENESAS_RX_VREF DAC_B_VREFH_LOW
#endif

#define DAC_RENESAS_RX_INIT(idx)                                                                   \
	PINCTRL_DT_INST_DEFINE(idx);                                                               \
	static dac_b_extended_cfg_t g_dac_cfg_extend_##idx = {                                     \
		.data_format = DAC_DATA_FORMAT_FLUSH_RIGHT,                                        \
		.output_amplifier_enabled = false,                                                 \
		.internal_output_enabled = DAC_B_OUTPUT_EXTERNAL,                                  \
		.vrefh = DAC_RENESAS_RX_VREF,                                                      \
	};                                                                                         \
	static const struct dac_renesas_rx_config dac_renesas_rx_config_##idx = {                  \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(idx),                                       \
		.has_output_amplifier = DT_INST_PROP_OR(idx, has_output_amplifier, false),         \
		.has_internal_output = DT_INST_PROP_OR(idx, has_internal_output, false),           \
	};                                                                                         \
	static struct dac_renesas_rx_data dac_renesas_rx_data_##idx = {                            \
		.f_config =                                                                        \
			{                                                                          \
				.channel = DT_INST_PROP(idx, channel),                             \
				.p_extend = &g_dac_cfg_extend_##idx,                               \
			},                                                                         \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(idx, dac_renesas_rx_init, NULL, &dac_renesas_rx_data_##idx,          \
			      &dac_renesas_rx_config_##idx, POST_KERNEL, CONFIG_DAC_INIT_PRIORITY, \
			      &dac_renesas_rx_api)

DT_INST_FOREACH_STATUS_OKAY(DAC_RENESAS_RX_INIT);
