/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree constants for the Analog Devices AD74115H.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_MFD_AD74115H_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_MFD_AD74115H_H_

/**
 * @name AD74115H channel functions
 *
 * Values of the adi,ch-func property, as in the CH_FUNC_SETUP register.
 * @{
 */
/** High impedance */
#define AD74115H_CH_FUNC_HIGH_IMPEDANCE                0
/** Voltage output */
#define AD74115H_CH_FUNC_VOLTAGE_OUTPUT                1
/** Current output */
#define AD74115H_CH_FUNC_CURRENT_OUTPUT                2
/** Voltage input */
#define AD74115H_CH_FUNC_VOLTAGE_INPUT                 3
/** Current input, externally powered */
#define AD74115H_CH_FUNC_CURRENT_INPUT_EXT_POWER       4
/** Current input, loop powered */
#define AD74115H_CH_FUNC_CURRENT_INPUT_LOOP_POWER      5
/** 2-wire resistance input */
#define AD74115H_CH_FUNC_2_WIRE_RESISTANCE_INPUT       6
/** 3-wire or 4-wire RTD input */
#define AD74115H_CH_FUNC_3_4_WIRE_RESISTANCE_INPUT     7
/** Digital input, logic */
#define AD74115H_CH_FUNC_DIGITAL_INPUT_LOGIC           8
/** Digital input, loop powered */
#define AD74115H_CH_FUNC_DIGITAL_INPUT_LOOP_POWER      9
/** Current output with HART */
#define AD74115H_CH_FUNC_CURRENT_OUTPUT_HART           10
/** Current input, externally powered, with HART */
#define AD74115H_CH_FUNC_CURRENT_INPUT_EXT_POWER_HART  11
/** Current input, loop powered, with HART */
#define AD74115H_CH_FUNC_CURRENT_INPUT_LOOP_POWER_HART 12
/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_MFD_AD74115H_H_ */
