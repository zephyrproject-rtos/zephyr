/*
 * Copyright (c) 2026 Analog Devices Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for extended sensor API of ADXL367 sensor
 * @ingroup adxl367_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_ADXL367_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_ADXL367_H_

/**
 * @addtogroup adxl367_interface
 * @{
 */

#include <zephyr/drivers/sensor.h>

/**
 * @brief ADXL366 pedometer channels.
 *
 * The pedometer is only present on the ADXL366. Fetching or reading the step count on an
 * ADXL367 returns -ENOTSUP.
 */
enum sensor_channel_adxl367 {
	/** Pedometer step count (0 to 65535) in val1. */
	SENSOR_CHAN_ADXL367_STEP_COUNT = SENSOR_CHAN_PRIV_START,
};

/**
 * @brief ADXL366 pedometer attributes.
 *
 * The pedometer is only present on the ADXL366. Setting these attributes on an ADXL367
 * returns -ENOTSUP.
 */
enum sensor_attribute_adxl367 {
	/** Enable (val1 != 0) or disable (val1 == 0) the pedometer. */
	SENSOR_ATTR_ADXL367_PEDOMETER_ENABLE = SENSOR_ATTR_PRIV_START,
	/** Reset the step count. val1 is ignored. */
	SENSOR_ATTR_ADXL367_PEDOMETER_RESET,
	/**
	 * Initial step detection threshold in val1, as a raw register value from 0 to 32767.
	 * The device updates the threshold dynamically while counting. Reset value: 4000.
	 */
	SENSOR_ATTR_ADXL367_PEDOMETER_THRESHOLD,
	/**
	 * Step detection sensitivity in val1, as a raw register value from 0 to 32767: the
	 * width of the zone around the dynamic threshold that a pair of peaks must exceed to
	 * count as a possible step. Reset value: 400.
	 */
	SENSOR_ATTR_ADXL367_PEDOMETER_SENSITIVITY,
};

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_ADXL367_H_ */
