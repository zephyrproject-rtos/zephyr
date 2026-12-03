/*
 * Copyright (c) 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree binding constants for the Microchip PAC193x power monitor.
 * @ingroup pac193x_interface
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_SENSOR_PAC193X_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_SENSOR_PAC193X_H_

/**
 * @defgroup pac193x_interface PAC193X
 * @ingroup sensor_interface_ext_microchip
 * @brief Microchip PAC193x power monitor
 * @{
 */

/**
 * @name Full-scale range mode
 *
 * Values for the `microchip,vbus-mode` and `microchip,vsense-mode` devicetree properties.
 * @{
 */
#define PAC193X_UNIPOLAR_FSR	0 /**< Unipolar full-scale range (0 to FSR) */
#define PAC193X_BIPOLAR_FSR	1 /**< Bipolar full-scale range (-FSR to +FSR) */
/** @} */

/**
 * @name Refresh mode
 *
 * Values for the `microchip,refresh-mode` devicetree property.
 * @{
 */
#define PAC193X_REFRESH_MANUAL		0 /**< Manual refresh */
#define PAC193X_REFRESH_AUTO_WAIT	1 /**< Automatic refresh, wait for valid data */
#define PAC193X_REFRESH_AUTO_NOWAIT	2 /**< Automatic refresh, do not wait */
/** @} */

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_SENSOR_PAC193X_H_ */
