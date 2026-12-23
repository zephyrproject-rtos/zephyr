/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree pin control helpers for TI AM261x
 * @ingroup pinctrl_ti_am261x
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_TI_AM261X_PINCTRL_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_TI_AM261X_PINCTRL_H_

/**
 * @defgroup pinctrl_ti_am261x TI AM261x pin control helpers
 * @brief Macros to build pad configuration values for the ti,k3-pinctrl driver
 * @ingroup devicetree-pinctrl
 *
 * Use AM261X_PINMUX() to encode a pad register offset in the IOMUX block.
 *
 * @{
 */

/** @cond INTERNAL_HIDDEN */

#define IE_OVERRIDE_SHIFT 4
#define OE_OVERRIDE_SHIFT 6
#define PULLUDEN_SHIFT    8
#define PULLTYPESEL_SHIFT 9
#define SLEWRATE_SHIFT    10
#define GPIO_SEL_SHIFT    16
#define QUAL_SEL_SHIFT    18
#define INP_INV_SEL_SHIFT 20

#define PULL_DISABLE (1 << PULLUDEN_SHIFT)
#define PULL_ENABLE  (0 << PULLUDEN_SHIFT)

#define PULL_UP   ((1 << PULLTYPESEL_SHIFT) | PULL_ENABLE)
#define PULL_DOWN ((0 << PULLTYPESEL_SHIFT) | PULL_ENABLE)

#define INPUT_ENABLE  (1 << IE_OVERRIDE_SHIFT)
#define INPUT_DISABLE (3 << IE_OVERRIDE_SHIFT)

#define OUTPUT_ENABLE  (1 << OE_OVERRIDE_SHIFT)
#define OUTPUT_DISABLE (3 << OE_OVERRIDE_SHIFT)

/** @endcond */

/**
 * @name Pin direction and pull
 * The output enable stays under control of the peripheral.
 * @{
 */
/** Input buffer disabled, no pull resistor. */
#define PIN_OUTPUT          (INPUT_DISABLE | PULL_DISABLE)
/** Input buffer disabled, pull-up resistor enabled. */
#define PIN_OUTPUT_PULLUP   (INPUT_DISABLE | PULL_UP)
/** Input buffer disabled, pull-down resistor enabled. */
#define PIN_OUTPUT_PULLDOWN (INPUT_DISABLE | PULL_DOWN)
/** Input buffer enabled, no pull resistor. */
#define PIN_INPUT           (INPUT_ENABLE | PULL_DISABLE)
/** Input buffer enabled, pull-up resistor enabled. */
#define PIN_INPUT_PULLUP    (INPUT_ENABLE | PULL_UP)
/** Input buffer enabled, pull-down resistor enabled. */
#define PIN_INPUT_PULLDOWN  (INPUT_ENABLE | PULL_DOWN)
/** @} */

/**
 * @name Slew rate
 * @{
 */
/** Higher output slew rate (default). */
#define SLEWRATE_HIGH (0 << SLEWRATE_SHIFT)
/** Lower output slew rate. */
#define SLEWRATE_LOW  (1 << SLEWRATE_SHIFT)
/** @} */

/**
 * @name GPIO owner
 * GPIO module that drives the pin when it is muxed as GPIO.
 * @{
 */
/** GPIO module of R5FSS0 core 0 (default). */
#define GPIO_SEL_R5FSS0_0 (0 << GPIO_SEL_SHIFT)
/** GPIO module of R5FSS0 core 1. */
#define GPIO_SEL_R5FSS0_1 (1 << GPIO_SEL_SHIFT)
/** @} */

/**
 * @name Input qualification
 * @{
 */
/** Input synchronized, no qualification (default). */
#define QUAL_SEL_SYNC    (0 << QUAL_SEL_SHIFT)
/** Input qualified with 3 samples. */
#define QUAL_SEL_3SAMPLE (1 << QUAL_SEL_SHIFT)
/** Input qualified with 6 samples. */
#define QUAL_SEL_6SAMPLE (2 << QUAL_SEL_SHIFT)
/** Asynchronous input. */
#define QUAL_SEL_ASYNC   (3 << QUAL_SEL_SHIFT)
/** @} */

/** Invert the input signal. */
#define INP_INV_SEL (1 << INP_INV_SEL_SHIFT)

/**
 * @name Function select
 * Selects one of the 16 functions of the pad, as listed in the datasheet.
 * @{
 */
#define MUX_MODE_0  0  /**< Function 0 */
#define MUX_MODE_1  1  /**< Function 1 */
#define MUX_MODE_2  2  /**< Function 2 */
#define MUX_MODE_3  3  /**< Function 3 */
#define MUX_MODE_4  4  /**< Function 4 */
#define MUX_MODE_5  5  /**< Function 5 */
#define MUX_MODE_6  6  /**< Function 6 */
#define MUX_MODE_7  7  /**< Function 7 */
#define MUX_MODE_8  8  /**< Function 8 */
#define MUX_MODE_9  9  /**< Function 9 */
#define MUX_MODE_10 10 /**< Function 10 */
#define MUX_MODE_11 11 /**< Function 11 */
#define MUX_MODE_12 12 /**< Function 12 */
#define MUX_MODE_13 13 /**< Function 13 */
#define MUX_MODE_14 14 /**< Function 14 */
#define MUX_MODE_15 15 /**< Function 15 */
/** @} */

/**
 * @brief Encode a pad configuration for the @p pinmux property.
 *
 * @param offset Offset of the pad configuration register from the IOMUX base.
 * @param value Pad settings, built from the macros in this file.
 * @param mux_mode Pad function, one of MUX_MODE_0 to MUX_MODE_15.
 */
#define AM261X_PINMUX(offset, value, mux_mode) (((offset) & 0xfff)) ((value) | (mux_mode))

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_TI_AM261X_PINCTRL_H_ */
