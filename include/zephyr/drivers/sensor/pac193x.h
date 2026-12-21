/*
 * Copyright (c) 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for extended sensor API of PAC193x power monitor
 * @ingroup pac193x_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_PAC193X_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_PAC193X_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <zephyr/drivers/sensor.h>

/**
 * @addtogroup pac193x_interface
 * @{
 */

/** Additional attributes supported by the PAC193x family */
enum pac193x_sensor_attribute {
	/** Sampling frequency in raw CTRL[7:6] register format (0..3). */
	PAC193X_SENSOR_ATTR_SAMPLING_FREQUENCY_RAW = SENSOR_ATTR_PRIV_START,
	/** Enable or disable a specific measurement channel. */
	PAC193X_SENSOR_ATTR_CHANNEL_ENABLED,
	/** PAC refresh mode. */
	PAC193X_SENSOR_ATTR_REFRESH_MODE,
	/** Command: force refresh PAC measurement and accumulator registers. */
	PAC193X_SENSOR_ATTR_FORCE_REFRESH_CMD,
};

/**
 * Refresh modes for PAC193x.
 *
 * Automatic refresh modes (AUTO_NOWAIT and AUTO_WAIT) apply only when
 * fetching @ref SENSOR_CHAN_ALL. Single-channel fetches read the already
 * latched registers directly without issuing a REFRESH command.
 */
enum pac193x_sensor_attr_refresh_mode {
	/**
	 * sample_fetch(SENSOR_CHAN_ALL) is non-blocking. Refresh is called
	 * after samples are read from latched registers so data is ready on
	 * the next fetch.
	 */
	PAC193X_SENSOR_ATTR_REFRESH_MODE_AUTO_NOWAIT = 0,
	/**
	 * sample_fetch(SENSOR_CHAN_ALL) is blocking. Refresh is called before
	 * samples are read and waits for the refresh cycle to complete.
	 */
	PAC193X_SENSOR_ATTR_REFRESH_MODE_AUTO_WAIT,
	/**
	 * sample_fetch is non-blocking and refresh is not called automatically.
	 * The caller is responsible for issuing a refresh command.
	 */
	PAC193X_SENSOR_ATTR_REFRESH_MODE_MANUAL,
};

/** Refresh commands for PAC193x */
enum pac193x_sensor_attr_force_refresh_cmd {
	/** Refresh only a single PAC193x device. */
	PAC193X_SENSOR_ATTR_FORCE_REFRESH_CMD_SINGLE = 0,
	/**
	 * Refresh all PAC193x devices on the I2C bus using General Call (0x00).
	 *
	 * @note On silicon revisions 2 and 3 (errata DS80000836A), the driver
	 *       can only rewrite NEG_PWR for the target device; use single-device
	 *       refresh when multiple affected revisions share a bus.
	 */
	PAC193X_SENSOR_ATTR_FORCE_REFRESH_CMD_ALL,
};

/** Additional channels supported by the PAC193x family */
enum pac193x_sensor_channel {
	/** Channel 1: bus voltage sensor */
	PAC193X_CHAN_VBUS1 = SENSOR_CHAN_PRIV_START,
	/** Channel 2: bus voltage sensor */
	PAC193X_CHAN_VBUS2,
	/** Channel 3: bus voltage sensor */
	PAC193X_CHAN_VBUS3,
	/** Channel 4: bus voltage sensor */
	PAC193X_CHAN_VBUS4,
	/** Channel 1: current sensor */
	PAC193X_CHAN_CURR1,
	/** Channel 2: current sensor */
	PAC193X_CHAN_CURR2,
	/** Channel 3: current sensor */
	PAC193X_CHAN_CURR3,
	/** Channel 4: current sensor */
	PAC193X_CHAN_CURR4,
	/** Channel 1: raw accumulated power */
	PAC193X_CHAN_ACC1,
	/** Channel 2: raw accumulated power */
	PAC193X_CHAN_ACC2,
	/** Channel 3: raw accumulated power */
	PAC193X_CHAN_ACC3,
	/** Channel 4: raw accumulated power */
	PAC193X_CHAN_ACC4,
	/** Channel 1: average accumulated power over ACC_COUNT */
	PAC193X_CHAN_ACC1_AVG,
	/** Channel 2: average accumulated power over ACC_COUNT */
	PAC193X_CHAN_ACC2_AVG,
	/** Channel 3: average accumulated power over ACC_COUNT */
	PAC193X_CHAN_ACC3_AVG,
	/** Channel 4: average accumulated power over ACC_COUNT */
	PAC193X_CHAN_ACC4_AVG,
	/** Accumulator sample count since last REFRESH */
	PAC193X_CHAN_ACC_COUNT,
};

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_PAC193X_H_ */
