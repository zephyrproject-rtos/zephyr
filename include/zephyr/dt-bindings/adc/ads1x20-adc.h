/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree constants of the TI ADS1120 and ADS1220 ADCs.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_ADC_ADS1X20_ADC_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_ADC_ADS1X20_ADC_H_

#include <zephyr/dt-bindings/adc/adc.h>

/**
 * @name Inputs (zephyr,input-positive and zephyr,input-negative)
 *
 * The monitors and the shorted inputs are single ended, the device bypasses the PGA for them.
 * @{
 */
#define ADS1X20_AIN0           0 /**< AIN0/REFP1 */
#define ADS1X20_AIN1           1 /**< AIN1 */
#define ADS1X20_AIN2           2 /**< AIN2 */
#define ADS1X20_AIN3           3 /**< AIN3/REFN1 */
#define ADS1X20_REF_MONITOR    4 /**< (V(REFPx) - V(REFNx)) / 4 of the selected reference */
#define ADS1X20_SUPPLY_MONITOR 5 /**< (AVDD - AVSS) / 4 */
#define ADS1X20_INPUTS_SHORTED 6 /**< Both inputs shorted to (AVDD + AVSS) / 2 */
/** @} */

/**
 * @name IDAC routing (zephyr,current-source-pin, idac1-routing and idac2-routing)
 * @{
 */
#define ADS1X20_IDAC_OFF   0 /**< IDAC disabled */
#define ADS1X20_IDAC_AIN0  1 /**< AIN0/REFP1 */
#define ADS1X20_IDAC_AIN1  2 /**< AIN1 */
#define ADS1X20_IDAC_AIN2  3 /**< AIN2 */
#define ADS1X20_IDAC_AIN3  4 /**< AIN3/REFN1 */
#define ADS1X20_IDAC_REFP0 5 /**< REFP0 */
#define ADS1X20_IDAC_REFN0 6 /**< REFN0 */
/** @} */

/**
 * @name Data rates (data-rate), in samples per second in normal mode
 *
 * The duty-cycle mode has a quarter, the turbo mode twice the data rate.
 * @{
 */
#define ADS1X20_DR_20   0 /**< 20 SPS */
#define ADS1X20_DR_45   1 /**< 45 SPS */
#define ADS1X20_DR_90   2 /**< 90 SPS */
#define ADS1X20_DR_175  3 /**< 175 SPS */
#define ADS1X20_DR_330  4 /**< 330 SPS */
#define ADS1X20_DR_600  5 /**< 600 SPS */
#define ADS1X20_DR_1000 6 /**< 1000 SPS */
/** @} */

/**
 * @name Operating modes (operating-mode)
 * @{
 */
#define ADS1X20_MODE_NORMAL     0 /**< Normal mode */
#define ADS1X20_MODE_DUTY_CYCLE 1 /**< Duty-cycle mode */
#define ADS1X20_MODE_TURBO      2 /**< Turbo mode */
/** @} */

/**
 * @brief Acquisition time of a channel with its own data rate and operating mode.
 *
 * Channels with ADC_ACQ_TIME_DEFAULT use data-rate and operating-mode of the device node.
 *
 * @param dr   Data rate, ADS1X20_DR_*.
 * @param mode Operating mode, ADS1X20_MODE_*.
 */
#define ADS1X20_ACQ_TIME(dr, mode) ADC_ACQ_TIME(ADC_ACQ_TIME_TICKS, ((mode) << 3) | (dr))

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_ADC_ADS1X20_ADC_H_ */
