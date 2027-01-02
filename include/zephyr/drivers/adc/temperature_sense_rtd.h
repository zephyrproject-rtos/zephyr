/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for extended ADC API of RTD temperature sensors
 * @ingroup adc_temperature_sense_rtd_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ADC_TEMPERATURE_SENSE_RTD_H_
#define ZEPHYR_INCLUDE_DRIVERS_ADC_TEMPERATURE_SENSE_RTD_H_

#include <errno.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/sensor/rtd.h>
#include <zephyr/dsp/types.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief RTD temperature sensor
 * @defgroup adc_temperature_sense_rtd_interface RTD temperature sensor
 * @ingroup adc_interface_ext
 * @{
 */

/**
 * @brief RTD temperature sensor DT struct.
 *
 * This stores information about an RTD temperature sensor obtained from
 * devicetree.
 *
 * @see TEMPERATURE_SENSE_RTD_DT_SPEC_GET
 */
struct temperature_sense_rtd_dt_spec {
	/** ADC channel info */
	struct adc_dt_spec port;
	/** RTD resistance at 0 degC in ohms */
	uint32_t r_naught_ohms;
	/** Mean temperature coefficient in ppm/degC */
	uint32_t alpha_ppm_per_celsius;
	/** Excitation current in microamperes (absolute measurement) */
	uint32_t excitation_current_microamp;
	/** Reference resistor in ohms, 0 for absolute measurement */
	uint32_t reference_resistor_ohms;
	/** Conversion from resistance to temperature */
	enum rtd_conversion conversion;
};

/**
 * @brief Get RTD temperature sensor information from devicetree.
 *
 * This returns a static initializer for a @p temperature_sense_rtd_dt_spec
 * structure given a devicetree node.
 *
 * @param node_id Devicetree node identifier.
 *
 * @return Static initializer for a temperature_sense_rtd_dt_spec structure.
 */
#define TEMPERATURE_SENSE_RTD_DT_SPEC_GET(node_id)                                                 \
	{                                                                                          \
		.port = ADC_DT_SPEC_GET(node_id),                                                  \
		.r_naught_ohms = DT_PROP(node_id, r_naught_ohms),                                  \
		.alpha_ppm_per_celsius = DT_PROP(node_id, alpha_ppm_per_celsius),                  \
		.excitation_current_microamp =                                                     \
			DT_PROP_OR(node_id, excitation_current_microamp, 0),                       \
		.reference_resistor_ohms = DT_PROP_OR(node_id, reference_resistor_ohms, 0),        \
		.conversion = DT_ENUM_IDX(node_id, zephyr_conversion),                             \
	}

/**
 * @brief Calculate the ratio of the RTD resistance to R0 from a raw ADC sample.
 *
 * For ratiometric measurement the resistance is the fraction of the ADC range
 * times the reference resistor, corrected by the channel gain. For absolute
 * measurement the fraction of the ADC range times the reference voltage is
 * divided by the excitation current. The result keeps the resolution of the
 * ADC and is the input of the conversions in @ref rtd_interface.
 *
 * @param[in] spec RTD specification from devicetree.
 * @param[in] raw Raw ADC sample, sign extended for differential channels.
 * @param[out] ratio Ratio of the RTD resistance to R0 with the shift
 *                   @ref RTD_RATIO_SHIFT.
 *
 * @retval 0 Success.
 * @retval -ERANGE The sample is not above zero or at full scale, which points
 *                 to a shorted or open RTD, or the ratio is out of range.
 * @retval -ENOTSUP The ADC channel has no devicetree node or no reference
 *                  voltage.
 * @retval -EINVAL The ADC channel gain is invalid.
 */
static inline int temperature_sense_rtd_ratio(const struct temperature_sense_rtd_dt_spec *spec,
					      int32_t raw, q31_t *ratio)
{
	const struct adc_dt_spec *port = &spec->port;
	const uint8_t frac_bits = 31 - RTD_RATIO_SHIFT;
	uint8_t resolution = port->resolution;
	int64_t num;
	int64_t den;
	int ret;

	if (!port->channel_cfg_dt_node_exists) {
		return -ENOTSUP;
	}

	/* One bit of a differential sample is the sign */
	if (port->channel_cfg.differential) {
		resolution -= 1U;
	}

	if ((raw <= 0) || ((int64_t)raw >= (int64_t)BIT64_MASK(resolution))) {
		return -ERANGE;
	}

	if (spec->reference_resistor_ohms != 0U) {
		/* R = raw / 2^resolution * Rref */
		num = (int64_t)raw * spec->reference_resistor_ohms;
		den = spec->r_naught_ohms;
	} else {
		uint16_t vref_mv_u16;
		int32_t vref_mv;

		if (adc_ref_get(port->dev, port->channel_cfg.reference, &vref_mv_u16) == 0) {
			vref_mv = (int32_t)vref_mv_u16;
		} else {
			vref_mv = port->vref_mv;
		}

		if (vref_mv <= 0) {
			return -ENOTSUP;
		}

		/* R = V / I, V = raw / 2^resolution * Vref in microvolts */
		num = (int64_t)raw * vref_mv * 1000;
		den = (int64_t)spec->excitation_current_microamp * spec->r_naught_ohms;
	}

	/* Leave room for the fractional bits and for the gain correction */
	if ((num >> resolution) >= (int64_t)BIT64(26)) {
		return -ERANGE;
	}

	if (resolution > frac_bits) {
		num >>= resolution - frac_bits;
	} else {
		num <<= frac_bits - resolution;
	}

	ret = adc_gain_invert_64(port->channel_cfg.gain, &num);
	if (ret != 0) {
		return ret;
	}

	num /= den;
	if ((num <= 0) || (num > INT32_MAX)) {
		return -ERANGE;
	}

	*ratio = (q31_t)num;

	return 0;
}

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_ADC_TEMPERATURE_SENSE_RTD_H_ */
