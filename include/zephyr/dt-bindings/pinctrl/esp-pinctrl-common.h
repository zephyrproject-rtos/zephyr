/*
 * Copyright (c) 2022-2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_ESP_PINCTRL_COMMON_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_ESP_PINCTRL_COMMON_H_

#include <zephyr/dt-bindings/dt-util.h>

/** @brief GPIO pin number field */
#define ESP32_PIN_NUM_SHIFT 0U
#define ESP32_PIN_NUM_MASK  0x3FU

/**
 * @brief Definitions used to extract I/O signal indexes.
 *
 * These fields encode the GPIO matrix signal routing mechanism,
 * allowing internal peripheral signals to be connected to GPIO pins.
 */
#define ESP32_PIN_SIGI_MASK  0x1FFU
#define ESP32_PIN_SIGI_SHIFT 6U
#define ESP32_PIN_SIGO_MASK  0x1FFU
#define ESP32_PIN_SIGO_SHIFT 15U
#define ESP_SIG_INVAL        ESP32_PIN_SIGI_MASK

/**
 * @brief Construct ESP32 pinmux value from pin number and GPIO matrix signals
 *
 * @param pin    GPIO pin number
 * @param sig_i  Input signal index
 * @param sig_o  Output signal index
 */
#define ESP32_PINMUX(pin, sig_i, sig_o)                                                            \
	(((pin & ESP32_PIN_NUM_MASK) << ESP32_PIN_NUM_SHIFT) |                                     \
	 ((sig_i & ESP32_PIN_SIGI_MASK) << ESP32_PIN_SIGI_SHIFT) |                                 \
	 ((sig_o & ESP32_PIN_SIGO_MASK) << ESP32_PIN_SIGO_SHIFT))

/**
 * @brief Ethernet RMII pin encoding.
 *
 * RMII pads use dedicated EMAC IOMUX functions instead of the GPIO
 * matrix, so they cannot use the ESP32_PINMUX() encoding. An RMII cell
 * carries only the signal slot and GPIO number; the Ethernet driver
 * resolves the IOMUX function and applies it. The ESP32_RMII_MARKER bit
 * distinguishes these cells from ESP32_PINMUX() cells.
 */
#define ESP32_RMII_SLOT_SHIFT 24U     /**< RMII signal slot field shift */
#define ESP32_RMII_SLOT_MASK  0xFU    /**< RMII signal slot field mask */
#define ESP32_RMII_MARKER     BIT(30) /**< Marks a cell as an RMII pinmux */

/**
 * @name Ethernet RMII signal slots
 * @{
 */
#define ESP_RMII_CLK        0 /**< RMII reference clock */
#define ESP_RMII_TX_EN      1 /**< RMII transmit enable */
#define ESP_RMII_TXD0       2 /**< RMII transmit data 0 */
#define ESP_RMII_TXD1       3 /**< RMII transmit data 1 */
#define ESP_RMII_CRS_DV     4 /**< RMII carrier sense / data valid */
#define ESP_RMII_RXD0       5 /**< RMII receive data 0 */
#define ESP_RMII_RXD1       6 /**< RMII receive data 1 */
#define ESP_RMII_SLOT_COUNT 7 /**< Number of ESP_RMII_* signal slots above */
/** @} */

/**
 * @brief Construct an Ethernet RMII pinmux value
 *
 * @param pin   GPIO pin number
 * @param slot  RMII signal slot (ESP_RMII_*)
 */
#define ESP32_RMII_PINMUX(pin, slot)                                                               \
	(ESP32_RMII_MARKER | (((slot) & ESP32_RMII_SLOT_MASK) << ESP32_RMII_SLOT_SHIFT) |          \
	 (((pin) & ESP32_PIN_NUM_MASK) << ESP32_PIN_NUM_SHIFT))

/**
 * @name Ethernet RGMII signal slots
 * @{
 */
#define ESP_RGMII_TX_CLK     0  /**< RGMII transmit clock */
#define ESP_RGMII_TX_CTL     1  /**< RGMII transmit control */
#define ESP_RGMII_TXD0       2  /**< RGMII transmit data 0 */
#define ESP_RGMII_TXD1       3  /**< RGMII transmit data 1 */
#define ESP_RGMII_TXD2       4  /**< RGMII transmit data 2 */
#define ESP_RGMII_TXD3       5  /**< RGMII transmit data 3 */
#define ESP_RGMII_RX_CLK     6  /**< RGMII receive clock */
#define ESP_RGMII_RX_CTL     7  /**< RGMII receive control */
#define ESP_RGMII_RXD0       8  /**< RGMII receive data 0 */
#define ESP_RGMII_RXD1       9  /**< RGMII receive data 1 */
#define ESP_RGMII_RXD2       10 /**< RGMII receive data 2 */
#define ESP_RGMII_RXD3       11 /**< RGMII receive data 3 */
#define ESP_RGMII_SLOT_COUNT 12 /**< Number of ESP_RGMII_* signal slots above */
/** @} */

/**
 * @brief Construct an Ethernet RGMII pinmux value
 *
 * RGMII cells share the RMII cell layout. The Ethernet driver interprets
 * the slot according to the configured PHY connection type.
 *
 * @param pin   GPIO pin number
 * @param slot  RGMII signal slot (ESP_RGMII_*)
 */
#define ESP32_RGMII_PINMUX(pin, slot) ESP32_RMII_PINMUX(pin, slot)

/**
 * @brief ESP32 pin configuration bit field.
 *
 * This field encodes pin configuration options used by the ESP32
 * pinctrl driver.
 *
 * Fields:
 *
 * - bias         [ 0 : 1 ]
 * - drive        [ 2 : 3 ]
 * - output level [ 4 : 5 ]
 * - input/output enable override [ 6 : 7 ]
 * - sleep hold   [ 8 ]
 * - output invert [ 9 ]
 * - drive strength [ 10 : 12 ]
 *
 * These values are combined into a single integer and later
 * translated into GPIO configuration flags by the driver.
 */

/**
 * @name ESP32 pin configuration bit field layout
 * @{
 */
#define ESP32_PIN_BIAS_SHIFT       0U
#define ESP32_PIN_BIAS_MASK        0x3U
#define ESP32_PIN_DRV_SHIFT        2U
#define ESP32_PIN_DRV_MASK         0x3U
#define ESP32_PIN_OUT_SHIFT        4U
#define ESP32_PIN_OUT_MASK         0x3U
#define ESP32_PIN_EN_DIR_SHIFT     6U
#define ESP32_PIN_EN_DIR_MASK      0x3U
#define ESP32_PIN_SLEEP_HOLD_SHIFT 8U   /**< Sleep hold bit */
#define ESP32_PIN_SLEEP_HOLD_MASK  0x1U /**< Sleep hold mask */
#define ESP32_PIN_OUT_INV_SHIFT    9U   /**< Output invert bit */
#define ESP32_PIN_OUT_INV_MASK     0x1U /**< Output invert mask */
#define ESP32_PIN_DRIVE_STRENGTH_SHIFT 10U  /**< Drive strength field shift */
#define ESP32_PIN_DRIVE_STRENGTH_MASK  0x7U /**< Drive strength field mask */
/** @} */

/**
 * @name ESP32 pin bias configuration values
 * @{
 */
#define ESP32_NO_PULL   0x1
#define ESP32_PULL_UP   0x2
#define ESP32_PULL_DOWN 0x3
/** @} */

/**
 * @name ESP32 pin drive configuration values
 * @{
 */
#define ESP32_PUSH_PULL  0x1
#define ESP32_OPEN_DRAIN 0x2
/** @} */

/**
 * @name ESP32 pin output level values
 * @{
 */
#define ESP32_PIN_OUT_HIGH 0x1
#define ESP32_PIN_OUT_LOW  0x2
/** @} */

/**
 * @name ESP32 input/output enable override values
 * @{
 */
#define ESP32_PIN_OUT_EN 0x1
#define ESP32_PIN_IN_EN  0x2
/** @} */

/**
 * @name ESP32 sleep hold configuration
 * @{
 */
#define ESP32_PIN_SLEEP_HOLD_EN 0x1 /**< Sleep hold enable */
/** @} */

/**
 * @name ESP32 output invert configuration
 * @{
 */
#define ESP32_PIN_OUT_INV_EN 0x1 /**< Invert the output signal */
/** @} */

/**
 * @brief Internal flags used by the ESP32 pinctrl driver.
 *
 * These flags are derived from the pin configuration bit field
 * and control the GPIO driver behavior.
 *
 * @name ESP32 pinctrl internal flags
 * @{
 */
#define ESP32_NO_PULL_FLAG      BIT(0)
#define ESP32_PULL_UP_FLAG      BIT(1)
#define ESP32_PULL_DOWN_FLAG    BIT(2)
#define ESP32_PUSH_PULL_FLAG    BIT(3)
#define ESP32_OPEN_DRAIN_FLAG   BIT(4)
#define ESP32_DIR_INP_FLAG      BIT(5)
#define ESP32_DIR_OUT_FLAG      BIT(6)
#define ESP32_PIN_OUT_HIGH_FLAG BIT(7)
#define ESP32_PIN_OUT_LOW_FLAG  BIT(8)
#define ESP32_PIN_OUT_EN_FLAG   BIT(9)
#define ESP32_PIN_IN_EN_FLAG    BIT(10)
#define ESP32_SLEEP_HOLD_FLAG   BIT(11) /**< Sleep hold enable bit */
#define ESP32_OUT_INV_FLAG      BIT(12) /**< Output invert bit */
/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_ESP_PINCTRL_COMMON_H_ */
