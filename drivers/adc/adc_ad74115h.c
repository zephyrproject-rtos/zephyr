/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ADC driver for the Analog Devices AD74115H software configurable I/O.
 *
 * The primary ADC conversion (CONV1) is exposed as ADC channel 0 with 16-bit
 * resolution. The channel function selects what it measures:
 * - voltage input: 0 V to 12 V across the screw terminals,
 * - current input: 0 V to 2.5 V across the 100 ohm sense resistor (0 mA to 25 mA),
 * - resistance and RTD input: a code relative to the 2100 ohm reference resistor.
 * Conversions are started in single conversion mode. The driver waits for the
 * ADC_RDY pin when it is wired, and polls the status register otherwise.
 */

#define DT_DRV_COMPAT adi_ad74115h_adc

#include <errno.h>

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mfd/ad74115h.h>
#include <zephyr/dt-bindings/mfd/ad74115h.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(adc_ad74115h, CONFIG_ADC_LOG_LEVEL);

/* 20 SPS conversion rate */
#define AD74115H_CONV1_RATE_20SPS    1U
/* SENSE_EXT2 to SENSE_EXT1 input, used for 4-wire RTDs */
#define AD74115H_CONV1_MUX_EXT2_EXT1 2U

/* Full scale of the default CONV1 ranges of the channel functions */
#define AD74115H_VOLTAGE_INPUT_FULL_SCALE_MV 12000U
#define AD74115H_CURRENT_INPUT_FULL_SCALE_MV 2500U

#define AD74115H_CONV_SEQ_STANDBY 0U
#define AD74115H_CONV_SEQ_SINGLE  1U

#define AD74115H_RESOLUTION      16U
/* Five conversion periods at 20 SPS */
#define AD74115H_CONV_TIMEOUT_MS 250U
#define AD74115H_CONV_POLL_MS    5U

struct adc_ad74115h_config {
	const struct device *mfd_dev;
	struct gpio_dt_spec rdy_gpio;
	bool rtd_4_wire;
	uint8_t rtd_current;
};

struct adc_ad74115h_data {
	struct k_mutex lock;
	struct k_sem rdy_sem;
	struct gpio_callback rdy_cb;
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

static void adc_ad74115h_rdy_handler(const struct device *port, struct gpio_callback *cb,
				     uint32_t pins)
{
	struct adc_ad74115h_data *data = CONTAINER_OF(cb, struct adc_ad74115h_data, rdy_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	k_sem_give(&data->rdy_sem);
}

static int adc_ad74115h_wait_ready(const struct device *dev)
{
	const struct adc_ad74115h_config *config = dev->config;
	struct adc_ad74115h_data *data = dev->data;
	int64_t timeout = k_uptime_get() + AD74115H_CONV_TIMEOUT_MS;
	uint16_t status;
	int ret;

	if (config->rdy_gpio.port != NULL) {
		if (k_sem_take(&data->rdy_sem, K_MSEC(AD74115H_CONV_TIMEOUT_MS)) != 0) {
			LOG_ERR("conversion timed out");
			return -ETIMEDOUT;
		}

		return 0;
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

	return 0;
}

static int adc_ad74115h_convert(const struct device *dev, uint16_t *result)
{
	const struct adc_ad74115h_config *config = dev->config;
	struct adc_ad74115h_data *data = dev->data;
	int ret;

	/*
	 * ADC_DATA_RDY is write-1-to-clear and not cleared by a new conversion.
	 * Clearing it also releases the ADC_RDY pin.
	 */
	ret = mfd_ad74115h_reg_write(config->mfd_dev, AD74115H_REG_LIVE_STATUS,
				     AD74115H_ADC_DATA_RDY);
	if (ret != 0) {
		return ret;
	}

	k_sem_reset(&data->rdy_sem);

	ret = mfd_ad74115h_reg_write(
		config->mfd_dev, AD74115H_REG_ADC_CONV_CTRL,
		FIELD_PREP(AD74115H_ADC_CONV_SEQ_MASK, AD74115H_CONV_SEQ_SINGLE) |
			AD74115H_ADC_CONV1_EN);
	if (ret != 0) {
		return ret;
	}

	ret = adc_ad74115h_wait_ready(dev);
	if (ret != 0) {
		return ret;
	}

	ret = mfd_ad74115h_reg_read(config->mfd_dev, AD74115H_REG_ADC_RESULT1, result);
	if (ret != 0) {
		return ret;
	}

	LOG_DBG("ADC_RESULT1 0x%04x", *result);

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

static int adc_ad74115h_ref_get(const struct device *dev, enum adc_reference ref, uint16_t *vref_mv)
{
	const struct adc_ad74115h_config *config = dev->config;

	if (ref != ADC_REF_INTERNAL) {
		return -ENOTSUP;
	}

	switch (mfd_ad74115h_ch_func(config->mfd_dev)) {
	case AD74115H_CH_FUNC_VOLTAGE_INPUT:
		*vref_mv = AD74115H_VOLTAGE_INPUT_FULL_SCALE_MV;
		return 0;
	case AD74115H_CH_FUNC_CURRENT_INPUT_EXT_POWER:
	case AD74115H_CH_FUNC_CURRENT_INPUT_LOOP_POWER:
		*vref_mv = AD74115H_CURRENT_INPUT_FULL_SCALE_MV;
		return 0;
	default:
		/* Resistance results are relative to the reference resistor */
		return -ENOTSUP;
	}
}

static int adc_ad74115h_rtd_setup(const struct device *dev)
{
	const struct adc_ad74115h_config *config = dev->config;
	uint16_t rtd_config;
	int ret;

	rtd_config = FIELD_PREP(AD74115H_RTD3W4W_CONFIG_CURRENT_MASK, config->rtd_current);
	if (config->rtd_4_wire) {
		rtd_config |= AD74115H_RTD3W4W_CONFIG_4_WIRE;
	}

	ret = mfd_ad74115h_reg_update(
		config->mfd_dev, AD74115H_REG_RTD3W4W_CONFIG,
		AD74115H_RTD3W4W_CONFIG_4_WIRE | AD74115H_RTD3W4W_CONFIG_CURRENT_MASK, rtd_config);
	if ((ret != 0) || !config->rtd_4_wire) {
		return ret;
	}

	/* The channel function selects the 3-wire input, SENSELF to SENSE_EXT1 */
	return mfd_ad74115h_reg_update(
		config->mfd_dev, AD74115H_REG_ADC_CONFIG, AD74115H_ADC_CONFIG_CONV1_MUX_MASK,
		FIELD_PREP(AD74115H_ADC_CONFIG_CONV1_MUX_MASK, AD74115H_CONV1_MUX_EXT2_EXT1));
}

static int adc_ad74115h_rdy_setup(const struct device *dev)
{
	const struct adc_ad74115h_config *config = dev->config;
	struct adc_ad74115h_data *data = dev->data;
	int ret;

	if (!gpio_is_ready_dt(&config->rdy_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(config->rdy_gpio.port);
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->rdy_gpio, GPIO_INPUT);
	if (ret != 0) {
		return ret;
	}

	gpio_init_callback(&data->rdy_cb, adc_ad74115h_rdy_handler, BIT(config->rdy_gpio.pin));

	ret = gpio_add_callback_dt(&config->rdy_gpio, &data->rdy_cb);
	if (ret != 0) {
		return ret;
	}

	return gpio_pin_interrupt_configure_dt(&config->rdy_gpio, GPIO_INT_EDGE_TO_ACTIVE);
}

static int adc_ad74115h_init(const struct device *dev)
{
	const struct adc_ad74115h_config *config = dev->config;
	struct adc_ad74115h_data *data = dev->data;
	uint8_t ch_func;
	int ret;

	k_mutex_init(&data->lock);
	k_sem_init(&data->rdy_sem, 0, 1);

	if (!device_is_ready(config->mfd_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->mfd_dev);
		return -ENODEV;
	}

	ch_func = mfd_ad74115h_ch_func(config->mfd_dev);
	switch (ch_func) {
	case AD74115H_CH_FUNC_VOLTAGE_INPUT:
	case AD74115H_CH_FUNC_CURRENT_INPUT_EXT_POWER:
	case AD74115H_CH_FUNC_CURRENT_INPUT_LOOP_POWER:
	case AD74115H_CH_FUNC_2_WIRE_RESISTANCE_INPUT:
	case AD74115H_CH_FUNC_3_4_WIRE_RESISTANCE_INPUT:
		break;
	default:
		LOG_ERR("unsupported channel function %u", ch_func);
		return -ENOTSUP;
	}

	/* The channel function sets the CONV1 range and input */
	ret = mfd_ad74115h_reg_update(
		config->mfd_dev, AD74115H_REG_ADC_CONFIG, AD74115H_ADC_CONFIG_CONV1_RATE_MASK,
		FIELD_PREP(AD74115H_ADC_CONFIG_CONV1_RATE_MASK, AD74115H_CONV1_RATE_20SPS));
	if (ret != 0) {
		LOG_ERR("ADC configuration failed (%d)", ret);
		return ret;
	}

	if (ch_func == AD74115H_CH_FUNC_3_4_WIRE_RESISTANCE_INPUT) {
		ret = adc_ad74115h_rtd_setup(dev);
		if (ret != 0) {
			LOG_ERR("RTD configuration failed (%d)", ret);
			return ret;
		}
	}

	if (config->rdy_gpio.port != NULL) {
		ret = adc_ad74115h_rdy_setup(dev);
		if (ret != 0) {
			LOG_ERR("ADC_RDY GPIO configuration failed (%d)", ret);
			return ret;
		}
	}

	return 0;
}

static DEVICE_API(adc, adc_ad74115h_api) = {
	.channel_setup = adc_ad74115h_channel_setup,
	.read = adc_ad74115h_read,
	.ref_get = adc_ad74115h_ref_get,
};

#define ADC_AD74115H_DEFINE(inst)                                                                  \
	static const struct adc_ad74115h_config adc_ad74115h_config_##inst = {                     \
		.mfd_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                    \
		.rdy_gpio = GPIO_DT_SPEC_GET_OR(DT_INST_PARENT(inst), adc_rdy_gpios, {0}),         \
		.rtd_4_wire = DT_INST_PROP(inst, adi_4_wire_rtd),                                  \
		.rtd_current = DT_INST_ENUM_IDX(inst, adi_rtd_excitation_current_microamp),        \
	};                                                                                         \
                                                                                                   \
	static struct adc_ad74115h_data adc_ad74115h_data_##inst;                                  \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, adc_ad74115h_init, NULL, &adc_ad74115h_data_##inst,            \
			      &adc_ad74115h_config_##inst, POST_KERNEL, CONFIG_MFD_INIT_PRIORITY,  \
			      &adc_ad74115h_api);

DT_INST_FOREACH_STATUS_OKAY(ADC_AD74115H_DEFINE)
