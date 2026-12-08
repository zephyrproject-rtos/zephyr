/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/adc.h>
#include <zephyr/logging/log.h>

#include "temperature_sense_rtd.h"

LOG_MODULE_REGISTER(temperature_sense_rtd, CONFIG_SENSOR_LOG_LEVEL);

int rtd_read_raw(const struct device *dev, int32_t *raw)
{
	const struct rtd_config *config = dev->config;
	const struct adc_dt_spec *port = &config->rtd.port;
	struct adc_sequence sequence = {0};
	union {
		int16_t s16;
		int32_t s32;
	} buf;
	int ret;

	/* The ADC channel may be shared with other users, set it up every time */
	ret = adc_channel_setup_dt(port);
	if (ret != 0) {
		LOG_ERR("ADC channel setup failed: %d", ret);
		return ret;
	}

	ret = adc_sequence_init_dt(port, &sequence);
	if (ret != 0) {
		LOG_ERR("ADC sequence init failed: %d", ret);
		return ret;
	}

	sequence.buffer = &buf;
	sequence.buffer_size = sizeof(buf);

	ret = adc_read_dt(port, &sequence);
	if (ret != 0) {
		LOG_ERR("ADC read failed: %d", ret);
		return ret;
	}

	if (port->resolution > 16U) {
		*raw = buf.s32;
	} else if (port->channel_cfg.differential) {
		*raw = buf.s16;
	} else {
		*raw = (uint16_t)buf.s16;
	}

	return 0;
}

int rtd_temperature(enum temperature_sense_rtd_conversion conversion, uint32_t r_naught_ohms,
		    uint32_t alpha_ppm_per_celsius, int64_t milli_ohms, int64_t *micro_celsius)
{
#if RTD_ANY_INST_USES_CVD
	if (conversion == TEMPERATURE_SENSE_RTD_CALLENDAR_VAN_DUSEN) {
		return temperature_sense_rtd_cvd_micro_celsius(r_naught_ohms, milli_ohms,
							       micro_celsius);
	}
#else
	ARG_UNUSED(conversion);
#endif

	return temperature_sense_rtd_linear_micro_celsius(r_naught_ohms, alpha_ppm_per_celsius,
							  milli_ohms, micro_celsius);
}

static int rtd_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct rtd_data *data = dev->data;

	if ((chan != SENSOR_CHAN_ALL) && (chan != SENSOR_CHAN_AMBIENT_TEMP) &&
	    (chan != SENSOR_CHAN_RESISTANCE)) {
		return -ENOTSUP;
	}

	return rtd_read_raw(dev, &data->raw);
}

static int rtd_channel_get(const struct device *dev, enum sensor_channel chan,
			   struct sensor_value *val)
{
	const struct rtd_config *config = dev->config;
	const struct temperature_sense_rtd_dt_spec *rtd = &config->rtd;
	struct rtd_data *data = dev->data;
	int64_t milli_ohms;
	int64_t micro_celsius;
	int ret;

	if ((chan != SENSOR_CHAN_AMBIENT_TEMP) && (chan != SENSOR_CHAN_RESISTANCE)) {
		return -ENOTSUP;
	}

	ret = temperature_sense_rtd_milli_ohms(rtd, data->raw, &milli_ohms);
	if (ret != 0) {
		LOG_DBG("raw %d: no valid resistance (%d)", data->raw, ret);
		return ret;
	}

	if (chan == SENSOR_CHAN_RESISTANCE) {
		return sensor_value_from_milli(val, milli_ohms);
	}

	ret = rtd_temperature(rtd->conversion, rtd->r_naught_ohms, rtd->alpha_ppm_per_celsius,
			      milli_ohms, &micro_celsius);
	if (ret != 0) {
		return ret;
	}

	return sensor_value_from_micro(val, micro_celsius);
}

static DEVICE_API(sensor, rtd_api) = {
	.sample_fetch = rtd_sample_fetch,
	.channel_get = rtd_channel_get,
#ifdef CONFIG_SENSOR_ASYNC_API
	.submit = rtd_submit,
	.get_decoder = rtd_get_decoder,
#endif
};

static int rtd_init(const struct device *dev)
{
	const struct rtd_config *config = dev->config;
	const struct adc_dt_spec *port = &config->rtd.port;
	int ret;

	if (!adc_is_ready_dt(port)) {
		LOG_ERR_DEVICE_NOT_READY(port->dev);
		return -ENODEV;
	}

	if (!port->channel_cfg_dt_node_exists) {
		LOG_ERR("ADC channel %u has no devicetree node", port->channel_id);
		return -EINVAL;
	}

	ret = adc_channel_setup_dt(port);
	if (ret != 0) {
		LOG_ERR("ADC channel setup failed: %d", ret);
		return ret;
	}

	return 0;
}

#define RTD_INIT(inst)                                                                             \
	BUILD_ASSERT(DT_INST_NODE_HAS_PROP(inst, excitation_current_microamp) ||                   \
			     DT_INST_NODE_HAS_PROP(inst, reference_resistor_ohms),                 \
		     "temperature-sense-rtd needs excitation-current-microamp or "                 \
		     "reference-resistor-ohms");                                                   \
	BUILD_ASSERT(!DT_INST_ENUM_HAS_VALUE(inst, zephyr_conversion, callendar_van_dusen) ||      \
			     (DT_INST_PROP(inst, alpha_ppm_per_celsius) ==                         \
			      TEMPERATURE_SENSE_RTD_IEC60751_ALPHA_PPM),                           \
		     "temperature-sense-rtd: callendar-van-dusen needs "                           \
		     "alpha-ppm-per-celsius = <3850>");                                            \
                                                                                                   \
	static struct rtd_data rtd_data_##inst;                                                    \
                                                                                                   \
	static const struct rtd_config rtd_config_##inst = {                                       \
		.rtd = TEMPERATURE_SENSE_RTD_DT_SPEC_GET(DT_DRV_INST(inst)),                       \
	};                                                                                         \
                                                                                                   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, rtd_init, NULL, &rtd_data_##inst, &rtd_config_##inst,   \
				     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY, &rtd_api);

DT_INST_FOREACH_STATUS_OKAY(RTD_INIT)
