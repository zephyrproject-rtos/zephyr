/*
 * Copyright (c) 2026 Dotcom IoT LLP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for extended sensor API of SGP41 sensor.
 * @ingroup sgp41_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_SGP41_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_SGP41_H_

#include <zephyr/drivers/sensor.h>

/**
 * @defgroup sgp41_interface SGP41
 * @ingroup sensor_interface_ext_sensirion
 * @brief Sensirion SGP41 VOC and NOx gas sensor
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Custom sensor channels for SGP41
 */
enum sensor_channel_sgp41 {
	/** Raw VOC signal SRAW_VOC, in ticks. */
	SENSOR_CHAN_SGP41_VOC_RAW = SENSOR_CHAN_PRIV_START,
	/** Raw NOx signal SRAW_NOX, in ticks. Not valid during conditioning. */
	SENSOR_CHAN_SGP41_NOX_RAW,
};

/** @brief Custom sensor attributes for SGP41. */
enum sensor_attribute_sgp41 {
	/** Ambient temperature in degC (-45 to 130). */
	SENSOR_ATTR_SGP41_TEMPERATURE = SENSOR_ATTR_PRIV_START,
	/** Relative humidity in % (0 to 100). */
	SENSOR_ATTR_SGP41_HUMIDITY,
};

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_SGP41_H_ */
