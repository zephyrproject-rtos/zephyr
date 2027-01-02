/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file mchp_pic32cm_jh_ptc.h
 * @brief PTC peripheral definitions for PIC32CM_JH devices.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_MCHP_PIC32CM_JH_PTC_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_MCHP_PIC32CM_JH_PTC_H_

/**
 * QT7 XPlained Pro add-on board Touch Pinout mask
 *
 * The following macros are touch pin mask for the
 * Microchip PTC peripheral, which is required to interface
 * the PIC32CM JH01 Curiosity Pro Evaluation Kit with the
 * QT7 Xplained Pro Extension Kit through the Extension 1 header.
 *
 * Note.
 *  QT7_PINx
 *    x refers to the QT7 XPlained Pro pin number, not the EVK board header pin.
 *
 *  `#define QT7_PINx y`
 *    y refers to the PTC node number
 */

/* Extension Header EXT1 */
/**
 * @brief MCU pin assigned to the Y-Line 5
 * function of QT7 Driven Shield, as listed in Table 4-2
 * of the QT7 Xplained Pro User’s Guide.
 */
#define QT7_PIN3 19

/**
 * @brief MCU pin assigned to the Y-Line 1
 * function of QT7 Button 1, as listed in Table 4-2
 * of the QT7 Xplained Pro User’s Guide.
 */
#define QT7_PIN4 14

/**
 * @brief MCU pin assigned to the Y-Line 2
 * function of QT7 Slider, as listed in Table 4-2
 * of the QT7 Xplained Pro User’s Guide.
 */
#define QT7_PIN7 28

/**
 * @brief MCU pin assigned to the Y-Line 3
 * function of QT7 Slider, as listed in Table 4-2
 * of the QT7 Xplained Pro User’s Guide.
 */
#define QT7_PIN8 29

/**
 * @brief MCU pin assigned to the Y-Line 4
 * function of QT7 Slider, as listed in Table 4-2
 * of the QT7 Xplained Pro User’s Guide.
 */
#define QT7_PIN9 25

/**
 * @brief MCU pin assigned to the Y-Line 0
 * function of QT7 Button 2, as listed in Table 4-2
 * of the QT7 Xplained Pro User’s Guide.
 */
#define QT7_PIN10 13

/**
 * @brief GPIO mapping for the QT7 Xplained Pro.
 *
 * This mapping is supported only through EXT1; EXT2 and EXT3 are not
 * supported.
 *
 * The following macros contain the values described below:
 * - ext1_header: Extension Header 1 node defined in the DTS.
 * - pin number: Pin number on the extension header.
 * - gpio flag: GPIO configuration flag.
 *
 * @note Separate each value with a space.
 */

/**
 * @brief GPIO specifier for the QT7 Button 1 status LED-6.
 *
 * References GPIO line 3 of the `ext1_header` node, defined in the
 * `pi32cm_jh01_*.dts` board layer. This signal is routed to pin 6 of the
 * QT7 extension header (LED6), as listed in Table 4-2 of the QT7 Xplained
 * Pro User's Guide. The LED is active-low.
 */
#define QT7_LED_BUTTON1 &ext1_header 3 GPIO_ACTIVE_LOW

/**
 * @brief GPIO specifier for the QT7 Button 2 status LED-7.
 *
 * References GPIO line 8 of the `ext1_header` node, defined in the
 * `pi32cm_jh01_*.dts` board layer. This signal is routed to pin 11 of the
 * QT7 extension header (LED7), as listed in Table 4-2 of the QT7 Xplained
 * Pro User's Guide. The LED is active-low.
 */
#define QT7_LED_BUTTON2 &ext1_header 8 GPIO_ACTIVE_LOW

/**
 * @brief GPIO specifier for the QT7 slider status LED 5.
 *
 * References GPIO line 15 of the `ext1_header` node, defined in the
 * `pi32cm_jh01_*.dts` board layer. This signal is routed to pin 18 of the
 * QT7 extension header (LED5), as listed in Table 4-2 of the QT7 Xplained
 * Pro User's Guide. The LED is active-low.
 */
#define QT7_LED0_SCROLLER &ext1_header 15 GPIO_ACTIVE_LOW

/**
 * @brief GPIO specifier for the QT7 slider status LED 4.
 *
 * References GPIO line 14 of the `ext1_header` node, defined in the
 * `pi32cm_jh01_*.dts` board layer. This signal is routed to pin 17 of the
 * QT7 extension header (LED4), as listed in Table 4-2 of the QT7 Xplained
 * Pro User's Guide. The LED is active-low.
 */
#define QT7_LED1_SCROLLER &ext1_header 14 GPIO_ACTIVE_LOW

/**
 * @brief GPIO specifier for the QT7 slider status LED 3.
 *
 * References GPIO line 13 of the `ext1_header` node, defined in the
 * `pi32cm_jh01_*.dts` board layer. This signal is routed to pin 16 of the
 * QT7 extension header (LED3), as listed in Table 4-2 of the QT7 Xplained
 * Pro User's Guide. The LED is active-low.
 */
#define QT7_LED2_SCROLLER &ext1_header 13 GPIO_ACTIVE_LOW

/**
 * @brief GPIO specifier for the QT7 slider status LED 2.
 *
 * References GPIO line 12 of the `ext1_header` node, defined in the
 * `pi32cm_jh01_*.dts` board layer. This signal is routed to pin 15 of the
 * QT7 extension header (LED2), as listed in Table 4-2 of the QT7 Xplained
 * Pro User's Guide. The LED is active-low.
 */
#define QT7_LED3_SCROLLER &ext1_header 12 GPIO_ACTIVE_LOW

/**
 * @brief GPIO specifier for the QT7 slider status LED 1.
 *
 * References GPIO line 9 of the `ext1_header` node, defined in the
 * `pi32cm_jh01_*.dts` board layer. This signal is routed to pin 12 of the
 * QT7 extension header (LED1), as listed in Table 4-2 of the QT7 Xplained
 * Pro User's Guide. The LED is active-low.
 */
#define QT7_LED4_SCROLLER &ext1_header 9 GPIO_ACTIVE_LOW

/**
 * @brief GPIO specifier for the QT7 slider status LED 0.
 *
 * References GPIO line 2 of the `ext1_header` node, defined in the
 * `pi32cm_jh01_*.dts` board layer. This signal is routed to pin 5 of the
 * QT7 extension header (LED0), as listed in Table 4-2 of the QT7 Xplained
 * Pro User's Guide. The LED is active-low.
 */
#define QT7_LED5_SCROLLER &ext1_header 2 GPIO_ACTIVE_LOW

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_MCHP_PIC32CM_JH_PTC_H_ */
