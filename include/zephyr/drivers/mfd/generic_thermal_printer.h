/*
 * SPDX-FileCopyrightText: Copyright 2026 MASSDRIVER EI (massdriver.space)
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup mfd_generic_thermal_printer_interface
 * @brief Header file for the Generic Thermal Printer MFD driver.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MFD_GENERIC_THERMAL_PRINTER_H_
#define ZEPHYR_INCLUDE_DRIVERS_MFD_GENERIC_THERMAL_PRINTER_H_

#include <zephyr/kernel.h>
#include <zephyr/kernel/dedicated_workq.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup mfd_generic_thermal_printer_interface MFD Generic Thermal Printer Interface
 * @ingroup mfd_interfaces
 * @brief Generic Thermal Printer Interface.
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief Queue a write
 *
 * @param dev MFD device.
 * @param data data.
 * @param len length of data.
 * @param command this is a command, do not check for data writing.
 * @retval 0 if the data write has been processed.
 * @retval <0 negative if the data write failed to be enqueued.
 */
int mfd_generic_thermal_printer_queue(const struct device *dev,
				      const uint8_t *const data,
				      const size_t len,
				      const bool command);

/**
 * @brief Queue a write without allocating a buffer and copying the data.
 *
 * @param dev MFD device.
 * @param data data, which must have been allocated with k_malloc.
 * @param len length of data.
 * @param command this is a command, do not check for data writing.
 * @retval 0 if the data write has been processed.
 * @retval <0 negative if the data write failed to be enqueued.
 */
int mfd_generic_thermal_printer_queue_noalloc(const struct device *dev,
					      uint8_t *data,
					      const size_t len,
					      const bool command);

/**
 * @brief Set print timings
 *
 * @param dev MFD device.
 * @param dots maximum count of dots used at once.
 * @param time_ time to apply heat for in microseconds.
 * @param interval time between heat application in microseconds.
 * @retval 0 if the command has been processed.
 * @retval <0 negative if the command failed to be enqueued.
 */
int mfd_generic_thermal_printer_timings(const struct device *dev,
					const uint32_t dots,
					const uint32_t time_,
					const uint32_t interval);

/**
 * @brief Recover printer in a bad state.
 *
 * Functionally, this fetches the paper status, checking both ability to print and
 * connectivity with the printer.
 *
 * @param dev MFD device.
 * @retval 0 if the printer is ready to continue.
 * @retval <0 negative if the printer isn't ready.
 */
int mfd_generic_thermal_printer_retry(const struct device *dev);

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_MFD_GENERIC_THERMAL_PRINTER_H_ */
