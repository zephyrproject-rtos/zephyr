/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief MSPI controller helpers for peripheral drivers.
 * @ingroup mspi_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_HELPER_H_
#define ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_HELPER_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/mspi.h>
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

/**
 * @brief Acquire an MSPI bus for a peripheral device.
 *
 * Selects the configuration mask the controller needs and calls
 * @ref mspi_dev_config. With software multiperipheral switching the controller
 * cannot be trusted to hold this device's settings, so the complete
 * configuration is supplied. Otherwise the controller may reuse what it still
 * holds.
 *
 * A caller must not retry the result. -EBUSY is transient but needs the
 * controller to become free, and the remaining errors are configuration
 * failures that retrying cannot fix.
 *
 * The caller owns the device lock and must call mspi_get_channel_status()
 * when the operation is complete.
 *
 * @param bus MSPI controller to acquire.
 * @param dev_id Device ID of the peripheral requesting the bus.
 * @param sw_multi_periph Whether the controller uses software switching.
 * @param cfg Complete device configuration, used when switching in software.
 *
 * @retval 0 The bus is ready for this device.
 * @retval -EBUSY The controller is in use by another device.
 * @retval -ESTALE @p dev_id is not the device the controller has configured.
 *         The caller did not hold the bus, or is not using the same ID object
 *         the controller was configured with.
 * @retval -EINVAL The controller rejected the configuration.
 * @retval -ENOTSUP The controller cannot support this device's settings.
 * @retval -ENODEV The device is not present on this controller.
 * @retval -EIO The controller failed to apply the configuration.
 */
static inline int mspi_device_acquire(const struct device *bus,
				      const struct mspi_dev_id *dev_id,
				      bool sw_multi_periph,
				      const struct mspi_dev_cfg *cfg)
{
	if (sw_multi_periph) {
		return mspi_dev_config(bus, dev_id, MSPI_DEVICE_CONFIG_ALL, cfg);
	}

	return mspi_dev_config(bus, dev_id, MSPI_DEVICE_CONFIG_NONE, NULL);
}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_HELPER_H_ */
