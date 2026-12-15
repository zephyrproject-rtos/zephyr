/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ADC driver for the Analog Devices AD74115H software configurable I/O.
 *
 * The primary ADC conversion (CONV1) is exposed as ADC channel 0. With the
 * voltage input channel function it measures 0 V to 12 V with 16-bit
 * resolution. Conversions are started in single conversion mode and polled.
 */

#define DT_DRV_COMPAT adi_ad74115h_adc

#include <errno.h>

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/mfd/ad74115h.h>
#include <zephyr/dt-bindings/mfd/ad74115h.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(adc_ad74115h, CONFIG_ADC_LOG_LEVEL);

/* 20 SPS conversion rate */
#define AD74115H_CONV1_RATE_20SPS  1U
/* 0 V to 12 V input range */
#define AD74115H_CONV1_RANGE_0_12V 0U

#define AD74115H_CONV_SEQ_STANDBY 0U
#define AD74115H_CONV_SEQ_SINGLE  1U

#define AD74115H_RESOLUTION      16U
/* Five conversion periods at 20 SPS */
#define AD74115H_CONV_TIMEOUT_MS 250U
#define AD74115H_CONV_POLL_MS    5U

struct adc_ad74115h_config {
	const struct device *mfd_dev;
};

struct adc_ad74115h_data {
	struct k_mutex lock;
};

static int adc_ad74115h_channel_setup(const struct device *dev,
				      const struct adc_channel_cfg *channel_cfg)
{
	if (channel_cfg->channel_id != 0U) {
		LOG_ERR("unsupported channel id %u", channel_cfg->channel_id);
		return -EINVAL;
	}

	if (channel_cfg->gain != ADC_GAIN_1) {
		LOG_ERR("unsupported gain %d", channel_cfg->gain);
		return -EINVAL;
	}

	if (channel_cfg->reference != ADC_REF_INTERNAL) {
		LOG_ERR("unsupported reference %d", channel_cfg->reference);
		return -EINVAL;
	}

	if (channel_cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		LOG_ERR("unsupported acquisition time %u", channel_cfg->acquisition_time);
		return -EINVAL;
	}

	if (channel_cfg->differential) {
		LOG_ERR("differential input is not supported");
		return -EINVAL;
	}

	return 0;
}

static int adc_ad74115h_convert(const struct device *dev, uint16_t *result)
{
	const struct adc_ad74115h_config *config = dev->config;
	int64_t timeout = k_uptime_get() + AD74115H_CONV_TIMEOUT_MS;
	uint16_t status;
	int ret;

	/* ADC_DATA_RDY is write-1-to-clear and not cleared by a new conversion */
	ret = mfd_ad74115h_reg_write(config->mfd_dev, AD74115H_REG_LIVE_STATUS,
				     AD74115H_ADC_DATA_RDY);
	if (ret != 0) {
		return ret;
	}

	ret = mfd_ad74115h_reg_write(
		config->mfd_dev, AD74115H_REG_ADC_CONV_CTRL,
		FIELD_PREP(AD74115H_ADC_CONV_SEQ_MASK, AD74115H_CONV_SEQ_SINGLE) |
			AD74115H_ADC_CONV1_EN);
	if (ret != 0) {
		return ret;
	}

	do {
		k_msleep(AD74115H_CONV_POLL_MS);

		ret = mfd_ad74115h_reg_read(config->mfd_dev, AD74115H_REG_LIVE_STATUS, &status);
		if (ret != 0) {
			return ret;
		}
	} while (((status & AD74115H_ADC_DATA_RDY) == 0U) && (k_uptime_get() < timeout));

	if ((status & AD74115H_ADC_DATA_RDY) == 0U) {
		LOG_ERR("conversion timed out (LIVE_STATUS 0x%04x)", status);
		return -ETIMEDOUT;
	}

	ret = mfd_ad74115h_reg_read(config->mfd_dev, AD74115H_REG_ADC_RESULT1, result);
	if (ret != 0) {
		return ret;
	}

	LOG_DBG("LIVE_STATUS 0x%04x ADC_RESULT1 0x%04x", status, *result);

	return mfd_ad74115h_reg_write(
		config->mfd_dev, AD74115H_REG_ADC_CONV_CTRL,
		FIELD_PREP(AD74115H_ADC_CONV_SEQ_MASK, AD74115H_CONV_SEQ_STANDBY));
}

static int adc_ad74115h_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct adc_ad74115h_data *data = dev->data;
	int ret;

	if (sequence->options != NULL) {
		LOG_ERR("sequence options are not supported");
		return -ENOTSUP;
	}

	if (sequence->channels != BIT(0)) {
		LOG_ERR("unsupported channels mask 0x%08x", sequence->channels);
		return -EINVAL;
	}

	if (sequence->resolution != AD74115H_RESOLUTION) {
		LOG_ERR("unsupported resolution %u", sequence->resolution);
		return -EINVAL;
	}

	if (sequence->oversampling != 0U) {
		LOG_ERR("oversampling is not supported");
		return -EINVAL;
	}

	if (sequence->buffer_size < sizeof(uint16_t)) {
		LOG_ERR("buffer size %zu is too small", sequence->buffer_size);
		return -ENOMEM;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = adc_ad74115h_convert(dev, sequence->buffer);
	k_mutex_unlock(&data->lock);

	return ret;
}

static int adc_ad74115h_init(const struct device *dev)
{
	const struct adc_ad74115h_config *config = dev->config;
	struct adc_ad74115h_data *data = dev->data;
	int ret;

	k_mutex_init(&data->lock);

	if (!device_is_ready(config->mfd_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->mfd_dev);
		return -ENODEV;
	}

	if (mfd_ad74115h_ch_func(config->mfd_dev) != AD74115H_CH_FUNC_VOLTAGE_INPUT) {
		LOG_ERR("unsupported channel function %u", mfd_ad74115h_ch_func(config->mfd_dev));
		return -ENOTSUP;
	}

	ret = mfd_ad74115h_reg_update(
		config->mfd_dev, AD74115H_REG_ADC_CONFIG,
		AD74115H_ADC_CONFIG_CONV1_RATE_MASK | AD74115H_ADC_CONFIG_CONV1_RANGE_MASK,
		FIELD_PREP(AD74115H_ADC_CONFIG_CONV1_RATE_MASK, AD74115H_CONV1_RATE_20SPS) |
			FIELD_PREP(AD74115H_ADC_CONFIG_CONV1_RANGE_MASK,
				   AD74115H_CONV1_RANGE_0_12V));
	if (ret != 0) {
		LOG_ERR("ADC configuration failed (%d)", ret);
		return ret;
	}

	return 0;
}

static DEVICE_API(adc, adc_ad74115h_api) = {
	.channel_setup = adc_ad74115h_channel_setup,
	.read = adc_ad74115h_read,
	.ref_internal = 12000U,
};

#define ADC_AD74115H_DEFINE(inst)                                                                  \
	static const struct adc_ad74115h_config adc_ad74115h_config_##inst = {                     \
		.mfd_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                    \
	};                                                                                         \
                                                                                                   \
	static struct adc_ad74115h_data adc_ad74115h_data_##inst;                                  \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, adc_ad74115h_init, NULL, &adc_ad74115h_data_##inst,            \
			      &adc_ad74115h_config_##inst, POST_KERNEL, CONFIG_MFD_INIT_PRIORITY,  \
			      &adc_ad74115h_api);

DT_INST_FOREACH_STATUS_OKAY(ADC_AD74115H_DEFINE)
