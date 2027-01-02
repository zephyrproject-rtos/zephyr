/*
 * SPDX-FileCopyrightText: Copyright Michael Hope <michaelh@juju.nz>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_CH32_COMMON_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_CH32_COMMON_H_

/*
 * Identifies all of the major clocks. This order is common across the family and, as at 2026-12,
 * also matches the `RCC_*PCENR` register order.
 */

/** @brief HB bus clock identifier */
#define CH32_CLOCK_HB_CLOCK_ID  0
/** @brief PB2 bus clock identifier */
#define CH32_CLOCK_PB2_CLOCK_ID 1
/** @brief PB1 bus clock identifier */
#define CH32_CLOCK_PB1_CLOCK_ID 2

/** @brief Bit number, such as 22 for I2C2EN, used to enable the peripheral */
#define CH32_CLOCK_BIT_SHIFT      0
/** @brief Mask that extracts the enable bit number */
#define CH32_CLOCK_BIT_MASK       GENMASK(4, 0)
/** @brief Clock ID, such as CH32_CLOCK_PB1_CLOCK_ID, for the peripheral */
#define CH32_CLOCK_CLOCK_ID_SHIFT 5
/** @brief Mask that extracts the clock ID */
#define CH32_CLOCK_CLOCK_ID_MASK  GENMASK(6, 5)
/** @brief Set if this clock is behind the ADC prescaler */
#define CH32_CLOCK_IS_ADC_SHIFT   7

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_CH32_COMMON_H_ */
