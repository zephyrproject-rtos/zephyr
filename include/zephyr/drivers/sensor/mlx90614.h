/*
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for extended sensor API of MLX90614 sensor
 * @ingroup mlx90614_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_MLX90614_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_MLX90614_H_

#include <zephyr/drivers/sensor.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Melexis MLX90614 infrared thermometer
 *
 * Channel mapping used by the driver:
 *
 * - @c SENSOR_CHAN_DIE_TEMP: sensor die ("ambient", Ta) temperature
 * - @c SENSOR_CHAN_AMBIENT_TEMP: object temperature, zone 1 (Tobj1)
 * - @c SENSOR_CHAN_MLX90614_OBJECT_TEMP_2: object temperature, zone 2
 *   (Tobj2), dual zone parts only
 *
 * @defgroup mlx90614_interface MLX90614
 * @ingroup sensor_interface_ext_melexis
 * @{
 */

/**
 * @brief Custom sensor channels for the MLX90614
 */
enum sensor_channel_mlx90614 {
	/** Object temperature of the second zone, in degrees Celsius. */
	SENSOR_CHAN_MLX90614_OBJECT_TEMP_2 = SENSOR_CHAN_PRIV_START,
};

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_MLX90614_H_ */
