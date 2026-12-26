/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the conversions of RTD temperature sensors
 * @ingroup rtd_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_RTD_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_RTD_H_

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/dsp/types.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Conversions of resistance temperature detectors (RTD)
 * @defgroup rtd_interface RTD
 * @ingroup sensor_interface_ext
 *
 * The conversions take the ratio of the RTD resistance to its resistance R0
 * at 0 degC, so they do not depend on the nominal resistance or on how the
 * resistance is measured. Values are in Q format, a value q with the shift s
 * stands for q * 2^(s - 31).
 * @{
 */

/** Callendar-Van Dusen coefficient A of IEC 60751 in 1/degC */
#define RTD_IEC60751_A         (3.9083e-3f)
/** Callendar-Van Dusen coefficient B of IEC 60751 in 1/degC^2 */
#define RTD_IEC60751_B         (-5.775e-7f)
/** Callendar-Van Dusen coefficient C of IEC 60751 in 1/degC^4 */
#define RTD_IEC60751_C         (-4.183e-12f)
/** Mean temperature coefficient of IEC 60751 in ppm/degC */
#define RTD_IEC60751_ALPHA_PPM 3850

/**
 * @brief Shift of the ratio of the RTD resistance to R0.
 *
 * The ratio is below 4. A platinum RTD reaches 3.9 times R0 at 850 degC, the
 * upper limit of IEC 60751.
 */
#define RTD_RATIO_SHIFT 2

/** Shift of the temperature in degrees Celsius, which is within +-1024 degC */
#define RTD_TEMPERATURE_SHIFT 10

/** @brief Conversion from resistance to temperature. */
enum rtd_conversion {
	/** Linear model with the mean temperature coefficient alpha */
	RTD_CONVERSION_LINEAR,
	/** Callendar-Van Dusen equation with the IEC 60751 coefficients */
	RTD_CONVERSION_CALLENDAR_VAN_DUSEN,
};

/**
 * @brief Get the shift of the resistance of an RTD.
 *
 * This is the smallest shift that holds every resistance whose ratio to R0
 * has the shift @ref RTD_RATIO_SHIFT.
 *
 * @param r_naught_ohms RTD resistance at 0 degC in ohms (1 to 100000).
 *
 * @return Shift of the value returned by rtd_resistance().
 */
static inline int8_t rtd_resistance_shift(uint32_t r_naught_ohms)
{
	return (int8_t)(RTD_RATIO_SHIFT + LOG2CEIL(r_naught_ohms));
}

/**
 * @brief Calculate the RTD resistance from its ratio to R0.
 *
 * @param ratio Ratio of the RTD resistance to R0 with the shift
 *              @ref RTD_RATIO_SHIFT.
 * @param r_naught_ohms RTD resistance at 0 degC in ohms (1 to 100000).
 *
 * @return RTD resistance in ohms with the shift rtd_resistance_shift().
 */
static inline q31_t rtd_resistance(q31_t ratio, uint32_t r_naught_ohms)
{
	return (q31_t)(((int64_t)ratio * r_naught_ohms) >> LOG2CEIL(r_naught_ohms));
}

/**
 * @brief Convert the resistance of an RTD to temperature with the linear
 *        model.
 *
 * T = (R / R0 - 1) / alpha, calculated with integer arithmetic and rounded
 * to the nearest value.
 *
 * @param[in] ratio Ratio of the RTD resistance to R0 with the shift
 *                  @ref RTD_RATIO_SHIFT.
 * @param[in] alpha_ppm_per_celsius Mean temperature coefficient in ppm/degC.
 * @param[out] temperature Temperature in degrees Celsius with the shift
 *                         @ref RTD_TEMPERATURE_SHIFT.
 *
 * @retval 0 Success.
 * @retval -EINVAL The temperature coefficient is zero.
 * @retval -ERANGE The ratio is not above zero or the temperature is out of
 *                 range.
 */
static inline int rtd_linear_temperature(q31_t ratio, uint32_t alpha_ppm_per_celsius,
					 q31_t *temperature)
{
	int64_t num;
	int64_t den;
	int64_t t;

	if (alpha_ppm_per_celsius == 0U) {
		return -EINVAL;
	}

	if (ratio <= 0) {
		return -ERANGE;
	}

	/* Deviation from R0 in ppm, divided by alpha in ppm/degC */
	num = ((int64_t)ratio - (int64_t)BIT64(31 - RTD_RATIO_SHIFT)) * 1000000;
	den = (int64_t)alpha_ppm_per_celsius << (RTD_TEMPERATURE_SHIFT - RTD_RATIO_SHIFT);

	t = (num + ((num < 0) ? -(den / 2) : (den / 2))) / den;
	if ((t < INT32_MIN) || (t > INT32_MAX)) {
		return -ERANGE;
	}

	*temperature = (q31_t)t;

	return 0;
}

/**
 * @brief Convert the resistance of an RTD to temperature with the
 *        Callendar-Van Dusen equation.
 *
 * Inverts R / R0 = 1 + A*T + B*T^2 + C*(T - 100)*T^3 with the IEC 60751
 * coefficients, where the C term only applies below 0 degC. From 0 degC the
 * quadratic equation is solved directly. Below 0 degC that solution is the
 * start of a Newton iteration, which ends when a step changes the
 * temperature by less than 0.1 mdegC.
 *
 * The calculation uses single precision floating point arithmetic. The
 * deviation from the exact inverse is below 1 mdegC from -200 degC to
 * 850 degC, the range of IEC 60751. Resistances beyond that range are
 * extrapolated.
 *
 * @param[in] ratio Ratio of the RTD resistance to R0 with the shift
 *                  @ref RTD_RATIO_SHIFT.
 * @param[out] temperature Temperature in degrees Celsius with the shift
 *                         @ref RTD_TEMPERATURE_SHIFT.
 *
 * @retval 0 Success.
 * @retval -ERANGE The ratio is not above zero or the iteration did not
 *                 converge.
 */
static inline int rtd_cvd_temperature(q31_t ratio, q31_t *temperature)
{
	const float a = RTD_IEC60751_A;
	const float b = RTD_IEC60751_B;
	const float c = RTD_IEC60751_C;
	float d;
	float t;

	if (ratio <= 0) {
		return -ERANGE;
	}

	/* Relative deviation from R0, R / R0 - 1, subtracted without rounding */
	d = (float)(ratio - (q31_t)BIT(31 - RTD_RATIO_SHIFT)) / (float)BIT(31 - RTD_RATIO_SHIFT);

	/*
	 * Root of B*T^2 + A*T - d = 0 in the form without cancellation. The
	 * discriminant is positive for every ratio, because d is below 3.
	 */
	t = 2.0f * d / (a + sqrtf(a * a + 4.0f * b * d));

	if (t < 0.0f) {
		bool converged = false;

		/* The start is within 3 degC, two or three steps are enough */
		for (uint8_t i = 0U; (i < 8U) && !converged; i++) {
			float t2 = t * t;
			float t3 = t2 * t;
			float f = a * t + b * t2 + c * (t - 100.0f) * t3 - d;
			float df = a + 2.0f * b * t + c * (4.0f * t3 - 300.0f * t2);
			float step = f / df;

			t -= step;
			converged = fabsf(step) < 1.0e-4f;
		}

		if (!converged) {
			return -ERANGE;
		}
	}

	*temperature = (q31_t)(t * (float)BIT(31 - RTD_TEMPERATURE_SHIFT));

	return 0;
}

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_RTD_H_ */
