/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree definitions for MSPI chip enable.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_MSPI_MSPI_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_MSPI_MSPI_H_

#include <zephyr/dt-bindings/gpio/gpio.h>

/** Hardware CE is active low. */
#define MSPI_CE_LOW  GPIO_ACTIVE_LOW
/** Hardware CE is active high. */
#define MSPI_CE_HIGH GPIO_ACTIVE_HIGH

/**
 * @brief Encode mspi-ce-timing when a minimum delay exceeds 32 bits.
 *
 * The first four cells retain the compact layout. The three trailing
 * cells supply the high words of the minimum delays in the same order.
 *
 * @param setup_ps Minimum setup time in picoseconds.
 * @param hold_ps Minimum hold time in picoseconds.
 * @param inactive_ps Minimum inactive time in picoseconds.
 * @param active_us Maximum active time in microseconds.
 */
#define MSPI_CE_TIMING_64(setup_ps, hold_ps, inactive_ps, active_us)                              \
	((setup_ps) & 0xffffffffU) ((hold_ps) & 0xffffffffU) ((inactive_ps) & 0xffffffffU)        \
	(active_us) ((setup_ps) >> 32) ((hold_ps) >> 32) ((inactive_ps) >> 32)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_MSPI_MSPI_H_ */
