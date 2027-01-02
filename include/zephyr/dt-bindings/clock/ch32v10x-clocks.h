/*
 * Copyright (c) 2026 Lucy Wong
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_CH32V10X_CLOCKS_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_CH32V10X_CLOCKS_H_

/**
 * @file
 * @brief CH32V10x peripheral clock identifiers for devicetree bindings
 */

#include "ch32-common.h"

#define CH32V10X_CLOCK_CONFIG(bus, bit) \
	(((CH32_CLOCK_##bus##_CLOCK_ID) << CH32_CLOCK_CLOCK_ID_SHIFT) | \
	 ((bit) << CH32_CLOCK_BIT_SHIFT))

/** @brief DMA1 clock (HB) */
#define CH32V10X_CLOCK_DMA1  CH32V10X_CLOCK_CONFIG(HB, 0)
/** @brief SRAM clock (HB) */
#define CH32V10X_CLOCK_SRAM  CH32V10X_CLOCK_CONFIG(HB, 2)
/** @brief Flash interface clock (HB) */
#define CH32V10X_CLOCK_FLITF CH32V10X_CLOCK_CONFIG(HB, 4)
/** @brief CRC clock (HB) */
#define CH32V10X_CLOCK_CRC   CH32V10X_CLOCK_CONFIG(HB, 6)
/** @brief FSMC clock (HB) */
#define CH32V10X_CLOCK_FSMC  CH32V10X_CLOCK_CONFIG(HB, 8)
/** @brief USB HD clock (HB) */
#define CH32V10X_CLOCK_USBHD CH32V10X_CLOCK_CONFIG(HB, 12)

/** @brief AFIO clock (PB2) */
#define CH32V10X_CLOCK_AFIO   CH32V10X_CLOCK_CONFIG(PB2, 0)
/** @brief GPIO port A clock (PB2) */
#define CH32V10X_CLOCK_IOPA   CH32V10X_CLOCK_CONFIG(PB2, 2)
/** @brief GPIO port B clock (PB2) */
#define CH32V10X_CLOCK_IOPB   CH32V10X_CLOCK_CONFIG(PB2, 3)
/** @brief GPIO port C clock (PB2) */
#define CH32V10X_CLOCK_IOPC   CH32V10X_CLOCK_CONFIG(PB2, 4)
/** @brief GPIO port D clock (PB2) */
#define CH32V10X_CLOCK_IOPD   CH32V10X_CLOCK_CONFIG(PB2, 5)
/** @brief ADC1 clock (PB2) */
#define CH32V10X_CLOCK_ADC1   CH32V10X_CLOCK_CONFIG(PB2, 9)
/** @brief TIM1 clock (PB2) */
#define CH32V10X_CLOCK_TIM1   CH32V10X_CLOCK_CONFIG(PB2, 11)
/** @brief SPI1 clock (PB2) */
#define CH32V10X_CLOCK_SPI1   CH32V10X_CLOCK_CONFIG(PB2, 12)
/** @brief USART1 clock (PB2) */
#define CH32V10X_CLOCK_USART1 CH32V10X_CLOCK_CONFIG(PB2, 14)

/** @brief TIM2 clock (PB1) */
#define CH32V10X_CLOCK_TIM2   CH32V10X_CLOCK_CONFIG(PB1, 0)
/** @brief TIM3 clock (PB1) */
#define CH32V10X_CLOCK_TIM3   CH32V10X_CLOCK_CONFIG(PB1, 1)
/** @brief TIM4 clock (PB1) */
#define CH32V10X_CLOCK_TIM4   CH32V10X_CLOCK_CONFIG(PB1, 2)
/** @brief WWDG clock (PB1) */
#define CH32V10X_CLOCK_WWDG   CH32V10X_CLOCK_CONFIG(PB1, 11)
/** @brief SPI2 clock (PB1) */
#define CH32V10X_CLOCK_SPI2   CH32V10X_CLOCK_CONFIG(PB1, 14)
/** @brief USART2 clock (PB1) */
#define CH32V10X_CLOCK_USART2 CH32V10X_CLOCK_CONFIG(PB1, 17)
/** @brief USART3 clock (PB1) */
#define CH32V10X_CLOCK_USART3 CH32V10X_CLOCK_CONFIG(PB1, 18)
/** @brief I2C1 clock (PB1) */
#define CH32V10X_CLOCK_I2C1   CH32V10X_CLOCK_CONFIG(PB1, 21)
/** @brief I2C2 clock (PB1) */
#define CH32V10X_CLOCK_I2C2   CH32V10X_CLOCK_CONFIG(PB1, 22)
/** @brief USB device clock (PB1) */
#define CH32V10X_CLOCK_USBD   CH32V10X_CLOCK_CONFIG(PB1, 23)
/** @brief CAN1 clock (PB1) */
#define CH32V10X_CLOCK_CAN1   CH32V10X_CLOCK_CONFIG(PB1, 25)
/** @brief Backup domain clock (PB1) */
#define CH32V10X_CLOCK_BKP    CH32V10X_CLOCK_CONFIG(PB1, 27)
/** @brief Power interface clock (PB1) */
#define CH32V10X_CLOCK_PWR    CH32V10X_CLOCK_CONFIG(PB1, 28)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_CH32V10X_CLOCKS_H_ */
