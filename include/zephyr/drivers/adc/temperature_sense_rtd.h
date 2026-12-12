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
#include <math.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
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

/** Callendar-Van Dusen coefficient A of IEC 60751 in 1/degC */
#define TEMPERATURE_SENSE_RTD_IEC60751_A         (3.9083e-3f)
/** Callendar-Van Dusen coefficient B of IEC 60751 in 1/degC^2 */
#define TEMPERATURE_SENSE_RTD_IEC60751_B         (-5.775e-7f)
/** Callendar-Van Dusen coefficient C of IEC 60751 in 1/degC^4 */
#define TEMPERATURE_SENSE_RTD_IEC60751_C         (-4.183e-12f)
/** Mean temperature coefficient of IEC 60751 in ppm/degC */
#define TEMPERATURE_SENSE_RTD_IEC60751_ALPHA_PPM 3850

/**
 * @brief Highest supported ratio of RTD resistance to R0.
 *
 * A platinum RTD reaches about 3.9 times R0 at 850 degC. Larger values are
 * reported as out of range.
 */
#define TEMPERATURE_SENSE_RTD_MAX_RATIO 16

/** @brief Conversion from resistance to temperature. */
enum temperature_sense_rtd_conversion {
	/** Linear model with the mean temperature coefficient alpha */
	TEMPERATURE_SENSE_RTD_LINEAR,
	/** Callendar-Van Dusen equation with the IEC 60751 coefficients */
	TEMPERATURE_SENSE_RTD_CALLENDAR_VAN_DUSEN,
};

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
	enum temperature_sense_rtd_conversion conversion;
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
 * @brief Calculate the RTD resistance from a raw ADC sample.
 *
 * For ratiometric measurement the resistance is the fraction of the ADC range
 * times the reference resistor, corrected by the channel gain. For absolute
 * measurement the sample is converted to a voltage and divided by the
 * excitation current.
 *
 * @param[in] spec RTD specification from devicetree.
 * @param[in] raw Raw ADC sample, sign extended for differential channels.
 * @param[out] milli_ohms RTD resistance in milliohms.
 *
 * @retval 0 on success.
 * @retval -ERANGE if the sample is not above zero or at full scale, which
 *         points to a shorted or open RTD.
 * @retval -ENOTSUP if the ADC channel has no devicetree node.
 * @retval -EINVAL if the ADC channel gain is invalid.
 */
static inline int temperature_sense_rtd_milli_ohms(const struct temperature_sense_rtd_dt_spec *spec,
						   int32_t raw, int64_t *milli_ohms)
{
	uint8_t resolution = spec->port.resolution;
	int64_t r;
	int ret;

	if (!spec->port.channel_cfg_dt_node_exists) {
		return -ENOTSUP;
	}

	/* One bit of a differential sample is the sign */
	if (spec->port.channel_cfg.differential) {
		resolution -= 1U;
	}

	if ((raw <= 0) || ((int64_t)raw >= (int64_t)BIT64_MASK(resolution))) {
		return -ERANGE;
	}

	if (spec->reference_resistor_ohms != 0U) {
		/*
		 * R = raw / 2^resolution * Rref, in milliohms. The integer and
		 * fractional parts of the quotient are scaled separately to
		 * avoid an overflow of the 64 bit intermediate value.
		 */
		int64_t num = (int64_t)raw * spec->reference_resistor_ohms;

		r = (num >> resolution) * 1000 +
		    (((num & (int64_t)BIT64_MASK(resolution)) * 1000) >> resolution);

		ret = adc_gain_invert_64(spec->port.channel_cfg.gain, &r);
		if (ret != 0) {
			return ret;
		}
	} else {
		int32_t microvolts = raw;

		ret = adc_raw_to_microvolts_dt(&spec->port, &microvolts);
		if (ret != 0) {
			return ret;
		}

		/* R = V / I, microvolts / microamperes = ohms */
		r = (int64_t)microvolts * 1000 / spec->excitation_current_microamp;
	}

	*milli_ohms = r;

	return 0;
}

/**
 * @brief Convert the RTD resistance to temperature with the linear model.
 *
 * T = (R / R0 - 1) / alpha, calculated with integer arithmetic. This is the
 * model of the Linux temperature-sense-rtd driver.
 *
 * @param[in] r_naught_ohms RTD resistance at 0 degC in ohms (1 to 100000).
 * @param[in] alpha_ppm_per_celsius Mean temperature coefficient in ppm/degC.
 * @param[in] milli_ohms RTD resistance in milliohms.
 * @param[out] micro_celsius Temperature in micro degrees Celsius.
 *
 * @retval 0 on success.
 * @retval -ERANGE if the resistance is out of the supported range.
 */
static inline int temperature_sense_rtd_linear_micro_celsius(uint32_t r_naught_ohms,
							     uint32_t alpha_ppm_per_celsius,
							     int64_t milli_ohms,
							     int64_t *micro_celsius)
{
	int64_t r0_milli_ohms = (int64_t)r_naught_ohms * 1000;
	int64_t ppb;

	if ((milli_ohms <= 0) || (milli_ohms > TEMPERATURE_SENSE_RTD_MAX_RATIO * r0_milli_ohms)) {
		return -ERANGE;
	}

	/* Deviation from R0 in parts per billion: mOhm * 1e6 / Ohm */
	ppb = (milli_ohms - r0_milli_ohms) * 1000000 / r_naught_ohms;

	*micro_celsius = ppb * 1000 / alpha_ppm_per_celsius;

	return 0;
}

/**
 * @brief Convert the RTD resistance to temperature with the Callendar-Van
 *        Dusen equation.
 *
 * Inverts R = R0 * (1 + A*T + B*T^2 + C*(T - 100)*T^3) with the IEC 60751
 * coefficients, where the C term only applies below 0 degC. Above 0 degC the
 * quadratic equation is solved directly, below 0 degC two Newton steps refine
 * the result. The deviation from the exact inverse is below 1 mdegC from
 * -200 degC to 850 degC. Uses single precision floating point arithmetic.
 *
 * @param[in] r_naught_ohms RTD resistance at 0 degC in ohms (1 to 100000).
 * @param[in] milli_ohms RTD resistance in milliohms.
 * @param[out] micro_celsius Temperature in micro degrees Celsius.
 *
 * @retval 0 on success.
 * @retval -ERANGE if the resistance is out of the supported range.
 */
static inline int temperature_sense_rtd_cvd_micro_celsius(uint32_t r_naught_ohms,
							  int64_t milli_ohms,
							  int64_t *micro_celsius)
{
	const float a = TEMPERATURE_SENSE_RTD_IEC60751_A;
	const float b = TEMPERATURE_SENSE_RTD_IEC60751_B;
	const float c = TEMPERATURE_SENSE_RTD_IEC60751_C;
	int64_t r0_milli_ohms = (int64_t)r_naught_ohms * 1000;
	float d;
	float disc;
	float t;

	if ((milli_ohms <= 0) || (milli_ohms > TEMPERATURE_SENSE_RTD_MAX_RATIO * r0_milli_ohms)) {
		return -ERANGE;
	}

	/* Relative deviation from R0, R / R0 - 1 */
	d = (float)(milli_ohms - r0_milli_ohms) / (float)r0_milli_ohms;

	/* B*T^2 + A*T - d = 0 has no solution far above the IEC 60751 range */
	disc = a * a + 4.0f * b * d;
	if (disc <= 0.0f) {
		return -ERANGE;
	}

	/* T >= 0 degC: solution of the quadratic equation without cancellation */
	t = 2.0f * d / (a + sqrtf(disc));

	if (t < 0.0f) {
		/* T < 0 degC: add the C term with two Newton steps */
		for (int i = 0; i < 2; i++) {
			float t2 = t * t;
			float t3 = t2 * t;
			float f = a * t + b * t2 + c * (t - 100.0f) * t3 - d;
			float df = a + 2.0f * b * t + c * (4.0f * t3 - 300.0f * t2);

			t -= f / df;
		}
	}

	*micro_celsius = (int64_t)(t * 1000000.0f + ((t < 0.0f) ? -0.5f : 0.5f));

	return 0;
}

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_ADC_TEMPERATURE_SENSE_RTD_H_ */
