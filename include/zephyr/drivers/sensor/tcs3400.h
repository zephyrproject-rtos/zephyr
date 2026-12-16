/*
 * Copyright 2023 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for extended sensor API of TCS3400 sensor
 * @ingroup tcs3400_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_TCS3400_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_TCS3400_H_

/**
 * @brief AMS TCS3400 RGBC sensor
 * @defgroup tcs3400_interface TCS3400
 * @ingroup sensor_interface_ext_ams
 * @{
 */

#include <zephyr/drivers/sensor.h>

/**
 * @brief Custom sensor attributes for TCS3400
 */
enum sensor_attribute_tcs3400 {
	/**
	 * Number of RGBC Integration Cycles
	 *
	 * - sensor_value.val1 should be between 1 and 256.
	 */
	SENSOR_ATTR_TCS3400_INTEGRATION_CYCLES = SENSOR_ATTR_PRIV_START,
};

/**
 * @brief Gain settings for the TCS3400 @ref SENSOR_ATTR_GAIN attribute
 *
 * - sensor_value.val1 must be one of these enumerators. It selects the hardware gain
 *   setting and is not the numeric gain factor.
 * - sensor_value.val2 is unused.
 *
 * The gain applies to all RGBC channels, regardless of the channel argument.
 */
enum sensor_gain_tcs3400 {
	TCS3400_GAIN_1X,  /**< Gain 1x */
	TCS3400_GAIN_4X,  /**< Gain 4x */
	TCS3400_GAIN_16X, /**< Gain 16x */
	TCS3400_GAIN_64X, /**< Gain 64x */
};

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_TCS3400_H_ */
