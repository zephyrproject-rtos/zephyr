/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Public API for the Infineon Supply Voltage Glitch Sensor (SVGS).
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MISC_SVGS_INFINEON_SVGS_INFINEON_H_
#define ZEPHYR_INCLUDE_DRIVERS_MISC_SVGS_INFINEON_SVGS_INFINEON_H_

/**
 * @brief Infineon Supply Voltage Glitch Sensor (SVGS)
 *
 * Comparator enables and thresholds come from the boot-time OEM policy and are
 * read-only to this driver.
 *
 * @defgroup svgs_infineon_interface Infineon SVGS
 * @ingroup misc_interfaces
 * @{
 */

#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @name SVGS glitch event flags
 *
 * Bitmask of glitch events reported to the callback. More than one flag may be
 * set for a single notification.
 * @{
 */
#define SVGS_INFINEON_GLITCH_UVC  BIT(0) /**< Under-voltage comparison. */
#define SVGS_INFINEON_GLITCH_OVC  BIT(1) /**< Over-voltage comparison. */
#define SVGS_INFINEON_GLITCH_UVFC BIT(2) /**< Under-voltage (filtered/fast) comparison. */
#define SVGS_INFINEON_GLITCH_NVC  BIT(3) /**< Noise-voltage comparison. */
#define SVGS_INFINEON_GLITCH_HVC  BIT(4) /**< High-voltage comparison. */
/** Bitmask of all glitch comparison event flags. */
#define SVGS_INFINEON_GLITCH_ALL                                               \
	(SVGS_INFINEON_GLITCH_UVC | SVGS_INFINEON_GLITCH_OVC |                 \
	 SVGS_INFINEON_GLITCH_UVFC | SVGS_INFINEON_GLITCH_NVC |                \
	 SVGS_INFINEON_GLITCH_HVC)
/** @} */

/**
 * @brief SVGS glitch-detection callback.
 *
 * Invoked from interrupt context when one or more supply glitch events are
 * detected.
 *
 * @param dev           SVGS device instance.
 * @param glitch_events Bitmask of @c SVGS_INFINEON_GLITCH_* events detected.
 * @param user_data     Opaque pointer provided at registration.
 */
typedef void (*svgs_infineon_callback_t)(const struct device *dev, uint32_t glitch_events,
					 void *user_data);

/**
 * @brief Register a glitch-detection callback.
 *
 * Passing a @c NULL callback disables notifications.
 *
 * @param dev       SVGS device instance.
 * @param callback  Callback to invoke on glitch detection, or @c NULL to disable.
 * @param user_data Opaque pointer passed back to the callback.
 */
void svgs_infineon_set_callback(const struct device *dev, svgs_infineon_callback_t callback,
				void *user_data);

#if defined(CONFIG_SVGS_INFINEON_TEST_INJECT) || defined(__DOXYGEN__)
/**
 * @brief Raise glitch events from software, bypassing the analog comparators.
 *
 * Requires @kconfig{CONFIG_SVGS_INFINEON_TEST_INJECT}.
 *
 * @param dev           SVGS device instance.
 * @param glitch_events Bitmask of @c SVGS_INFINEON_GLITCH_* events to raise.
 */
void svgs_infineon_inject_glitch(const struct device *dev, uint32_t glitch_events);
#endif

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_MISC_SVGS_INFINEON_SVGS_INFINEON_H_ */
