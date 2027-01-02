/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Public extended sensor API for the Infineon Supply Voltage Glitch Sensor (SVGS).
 * @ingroup infineon_svgs_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_INFINEON_SVGS_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_INFINEON_SVGS_H_

/**
 * @defgroup infineon_svgs_interface Infineon SVGS
 * @ingroup sensor_interface_ext_infineon
 * @brief Infineon Supply Voltage Glitch Sensor (SVGS)
 *
 * Comparator enables and thresholds come from boot-time OEM policy and are
 * read-only to this driver. Glitch detection stops in DeepSleep and deeper
 * low-power modes (in CPU Sleep the driver keeps SVGS unmasked); when
 * @kconfig{CONFIG_PM_DEVICE} is enabled, the driver re-enables SVGS on resume.
 *
 * Device runtime PM is not supported: SVGS must stay armed in Active mode, so
 * do not set @c zephyr,pm-device-runtime-auto on the node or enable
 * @kconfig{CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE} with this driver.
 *
 * Registered trigger callbacks run on the system workqueue, with events before
 * execution coalesced into accumulated flags. Unregistering (@c NULL handler)
 * blocks until any in-flight callback finishes (self-unregistration inside a
 * callback is safe); callers must not hold a lock needed by the callback when
 * unregistering.
 *
 * Pre-existing latched events are retained across init and reported on the
 * first fetch. If hardware recovery fails, interrupts stay masked and
 * @c sensor_sample_fetch() returns @c -EIO once retained events are read.
 * @{
 */

#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @name SVGS glitch event flags
 *
 * Bitmask of glitch events reported through @ref SENSOR_CHAN_INFINEON_SVGS_EVENTS.
 * More than one flag may be set in a single fetched sample.
 * @{
 */
#define SVGS_INFINEON_GLITCH_UVC  BIT(0) /**< Under-voltage comparison (VCCD). */
#define SVGS_INFINEON_GLITCH_OVC  BIT(1) /**< Over-voltage comparison (VCCD). */
#define SVGS_INFINEON_GLITCH_UVFC BIT(2) /**< Filtered under-voltage comparison (VCCD). */
#define SVGS_INFINEON_GLITCH_NVC  BIT(3) /**< Noise-voltage comparison (VCCD). */
#define SVGS_INFINEON_GLITCH_HVC  BIT(4) /**< HV supply (VDDD) undershoot below brownout. */
/** Bitmask of all glitch comparison event flags. */
#define SVGS_INFINEON_GLITCH_ALL                                                                   \
	(SVGS_INFINEON_GLITCH_UVC | SVGS_INFINEON_GLITCH_OVC | SVGS_INFINEON_GLITCH_UVFC |         \
	 SVGS_INFINEON_GLITCH_NVC | SVGS_INFINEON_GLITCH_HVC)
/** @} */

/** @brief Custom sensor channels for Infineon SVGS */
enum sensor_channel_infineon_svgs {
	/**
	 * Glitch events detected since the previous fetch.
	 *
	 * @c sensor_value.val1 holds a bitmask of @c SVGS_INFINEON_GLITCH_*
	 * flags and @c sensor_value.val2 is 0.
	 */
	SENSOR_CHAN_INFINEON_SVGS_EVENTS = SENSOR_CHAN_PRIV_START,
};

/** @brief Custom sensor triggers for Infineon SVGS */
enum sensor_trigger_type_infineon_svgs {
	/** Supply voltage glitch detected trigger. */
	SENSOR_TRIG_INFINEON_SVGS_GLITCH = SENSOR_TRIG_PRIV_START,
};

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_INFINEON_SVGS_H_ */
