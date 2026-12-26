/*
 * Copyright (c) 2026 Sacra Systems Private Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Public definitions for the Murata SCL3300 sensor.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_SCL3300_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_SCL3300_H_

#include <zephyr/drivers/sensor.h>

/**
 * @brief SCL3300 measurement modes.
 *
 * Defines the available measurement modes supported by the
 * Murata SCL3300 sensor.
 */
enum scl3300_measurement_mode {
	/** Measurement mode 1. */
	SCL3300_MODE_1 = 1,

	/** Measurement mode 2. */
	SCL3300_MODE_2,

	/** Measurement mode 3. */
	SCL3300_MODE_3,

	/** Measurement mode 4. */
	SCL3300_MODE_4,
};

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_SCL3300_H_ */
