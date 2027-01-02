/*
 * Copyright (c) 2026 Zhanfei Wang <hkdwzfy@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief GD32F30X ADC clock prescaler definitions
 *
 * Device Tree Bindings for GD32F30X ADC clock and prescaler configurations.
 * ADC clock and prescaler values are taken from the RCU_CKADC_* macros in
 * the GD32F30X RCU HAL, which encode the ADCPSC field of RCU_CFG0/RCU_CFG1.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_ADC_GD32F30X_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_ADC_GD32F30X_H_

/** @brief ADC clock divided by 2 from APB2 */
#define GD32_RCU_ADCCK_APB2_DIV2  0U
/** @brief ADC clock divided by 4 from APB2 */
#define GD32_RCU_ADCCK_APB2_DIV4  1U
/** @brief ADC clock divided by 6 from APB2 */
#define GD32_RCU_ADCCK_APB2_DIV6  2U
/** @brief ADC clock divided by 8 from APB2 */
#define GD32_RCU_ADCCK_APB2_DIV8  3U
/** @brief ADC clock divided by 12 from APB2 */
#define GD32_RCU_ADCCK_APB2_DIV12 5U
/** @brief ADC clock divided by 16 from APB2 */
#define GD32_RCU_ADCCK_APB2_DIV16 7U

/** @brief ADC clock divided by 5 from AHB */
#define GD32_RCU_ADCCK_AHB_DIV5  8U
/** @brief ADC clock divided by 6 from AHB */
#define GD32_RCU_ADCCK_AHB_DIV6  9U
/** @brief ADC clock divided by 10 from AHB */
#define GD32_RCU_ADCCK_AHB_DIV10 10U
/** @brief ADC clock divided by 20 from AHB */
#define GD32_RCU_ADCCK_AHB_DIV20 11U

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_ADC_GD32F30X_H_ */
