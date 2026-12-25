/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief MSPI controller timing helpers.
 * @ingroup mspi_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_HELPER_H_
#define ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_HELPER_H_

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/math_extras.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @addtogroup mspi_interface
 * @{
 */

/** Picoseconds per second. */
#define MSPI_PSEC_PER_SEC 1000000000000ULL

/**
 * @brief Convert a minimum delay to reference clock cycles, rounding up.
 *
 * The caller must check the result against the counter range and account for
 * fixed delays and register encoding.
 *
 * @param ref_hz Frequency of the timing counter in Hz.
 * @param duration Duration in the specified unit.
 * @param units_per_sec Input units per second. Use MSPI_PSEC_PER_SEC for picoseconds
 *                      or a 32-bit rate such as NSEC_PER_SEC, USEC_PER_SEC, MSEC_PER_SEC
 *                      or 1 for seconds.
 * @param[out] cycles Converted cycle count, unchanged on error.
 *
 * @retval 0 Success.
 * @retval -EINVAL Invalid rate or output pointer.
 * @retval -ERANGE The cycle count exceeds UINT64_MAX.
 */
static inline int mspi_time_to_cycles(uint32_t ref_hz, uint64_t duration, uint64_t units_per_sec,
				      uint64_t *cycles)
{
	uint64_t sub_ns = 0U;
	uint64_t whole;
	uint64_t fraction;
	uint64_t result;

	if (ref_hz == 0U || units_per_sec == 0U || cycles == NULL) {
		return -EINVAL;
	}

	/* Keep the sub-nanosecond remainder so we round only once. */
	if (units_per_sec == MSPI_PSEC_PER_SEC) {
		sub_ns = (duration % 1000U) * ref_hz;
		duration /= 1000U;
		units_per_sec = NSEC_PER_SEC;
	} else if (units_per_sec > UINT32_MAX) {
		return -EINVAL;
	}

	/* Split off whole seconds before multiplying to avoid intermediate overflow. */
	if (u64_mul_overflow(duration / units_per_sec, ref_hz, &whole)) {
		return -ERANGE;
	}

	fraction = (duration % units_per_sec) * ref_hz + sub_ns / 1000U;
	result = fraction / units_per_sec;
	if (fraction % units_per_sec != 0U || sub_ns % 1000U != 0U) {
		result++;
	}

	if (u64_add_overflow(whole, result, &result)) {
		return -ERANGE;
	}
	*cycles = result;

	return 0;
}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_HELPER_H_ */
