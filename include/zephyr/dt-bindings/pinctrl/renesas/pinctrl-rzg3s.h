/*
 * Copyright (c) 2024 Renesas Electronics Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Renesas RZ/G3S pin and function definitions
 * @ingroup pinctrl_rzg
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZG3S_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZG3S_H_

#include <zephyr/dt-bindings/pinctrl/renesas/pinctrl-rzg-common.h>

/**
 * @addtogroup pinctrl_rzg
 * @{
 */

/** @cond INTERNAL_HIDDEN */

/* Superset list of all possible IO ports. */
#define PORT_00 0x0000 /* IO port 0 */
#define PORT_01 0x1000 /* IO port 1 */
#define PORT_02 0x1100 /* IO port 2 */
#define PORT_03 0x1200 /* IO port 3 */
#define PORT_04 0x1300 /* IO port 4 */
#define PORT_05 0x0100 /* IO port 5 */
#define PORT_06 0x0200 /* IO port 6 */
#define PORT_07 0x1400 /* IO port 7 */
#define PORT_08 0x1500 /* IO port 8 */
#define PORT_09 0x1600 /* IO port 9 */
#define PORT_10 0x1700 /* IO port 10 */
#define PORT_11 0x0300 /* IO port 11 */
#define PORT_12 0x0400 /* IO port 12 */
#define PORT_13 0x0500 /* IO port 13 */
#define PORT_14 0x0600 /* IO port 14 */
#define PORT_15 0x0700 /* IO port 15 */
#define PORT_16 0x0800 /* IO port 16 */
#define PORT_17 0x0900 /* IO port 17 */
#define PORT_18 0x0A00 /* IO port 18 */

/** @endcond */

/** @cond INTERNAL_HIDDEN */

/* Special purpose port */
#define BSP_IO_NMI 0xFFFF0000U /* NMI */

#define BSP_IO_TMS_SWDIO 0xFFFF0100U /* TMS_SWDIO */
#define BSP_IO_TDO       0xFFFF0101U /* TDO */

#define BSP_IO_AUDIO_CLK1 0xFFFF0200U /* AUDIO_CLK1 */
#define BSP_IO_AUDIO_CLK2 0xFFFF0201U /* AUDIO_CLK2 */

#define BSP_IO_XSPI_SPCLK   0xFFFF0400U /* XSPI_SPCLK */
#define BSP_IO_XSPI_RESET_N 0xFFFF0401U /* XSPI_RESET_N */
#define BSP_IO_XSPI_WP_N    0xFFFF0402U /* XSPI_WP_N */
#define BSP_IO_XSPI_DS      0xFFFF0403U /* XSPI_DS */
#define BSP_IO_XSPI_CS0_N   0xFFFF0404U /* XSPI_CS0_N */
#define BSP_IO_XSPI_CS1_N   0xFFFF0405U /* XSPI_CS1_N */

#define BSP_IO_XSPI_IO0 0xFFFF0500U /* XSPI_IO0 */
#define BSP_IO_XSPI_IO1 0xFFFF0501U /* XSPI_IO1 */
#define BSP_IO_XSPI_IO2 0xFFFF0502U /* XSPI_IO2 */
#define BSP_IO_XSPI_IO3 0xFFFF0503U /* XSPI_IO3 */
#define BSP_IO_XSPI_IO4 0xFFFF0504U /* XSPI_IO4 */
#define BSP_IO_XSPI_IO5 0xFFFF0505U /* XSPI_IO5 */
#define BSP_IO_XSPI_IO6 0xFFFF0506U /* XSPI_IO6 */
#define BSP_IO_XSPI_IO7 0xFFFF0507U /* XSPI_IO7 */

#define BSP_IO_WDTOVF_PERROUT 0xFFFF0600U /* WDTOVF_PERROUT */

#define BSP_IO_I3C_SDA 0xFFFF0900U /* I3C_SDA */
#define BSP_IO_I3C_SCL 0xFFFF0901U /* I3C_SCL */

#define BSP_IO_SD0_CLK   0xFFFF1000U /* CD0_CLK */
#define BSP_IO_SD0_CMD   0xFFFF1001U /* CD0_CMD */
#define BSP_IO_SD0_RST_N 0xFFFF1002U /* CD0_RST_N */

#define BSP_IO_SD0_DATA0 0xFFFF1100U /* SD0_DATA0 */
#define BSP_IO_SD0_DATA1 0xFFFF1101U /* SD0_DATA1 */
#define BSP_IO_SD0_DATA2 0xFFFF1102U /* SD0_DATA2 */
#define BSP_IO_SD0_DATA3 0xFFFF1103U /* SD0_DATA3 */
#define BSP_IO_SD0_DATA4 0xFFFF1104U /* SD0_DATA4 */
#define BSP_IO_SD0_DATA5 0xFFFF1105U /* SD0_DATA5 */
#define BSP_IO_SD0_DATA6 0xFFFF1106U /* SD0_DATA6 */
#define BSP_IO_SD0_DATA7 0xFFFF1107U /* SD0_DATA7 */

#define BSP_IO_SD1_CLK 0xFFFF1200U /* SD1_CLK */
#define BSP_IO_SD1_CMD 0xFFFF1201U /* SD1_CMD */

#define BSP_IO_SD1_DATA0 0xFFFF1300U /* SD1_DATA0 */
#define BSP_IO_SD1_DATA1 0xFFFF1301U /* SD1_DATA1 */
#define BSP_IO_SD1_DATA2 0xFFFF1302U /* SD1_DATA2 */
#define BSP_IO_SD1_DATA3 0xFFFF1303U /* SD1_DATA3 */

/** @endcond */

/**
 * @name Renesas RZ/G3S digital noise filter clock options
 *
 * Set the sampling clock divider (FILCLKSEL).
 * @{
 */

#define RZG_FILCLKSEL_NOT_DIV   0 /**< FILCLKSEL: no division */
#define RZG_FILCLKSEL_DIV_9000  1 /**< FILCLKSEL: divided by 9000 */
#define RZG_FILCLKSEL_DIV_18000 2 /**< FILCLKSEL: divided by 18000 */
#define RZG_FILCLKSEL_DIV_36000 3 /**< FILCLKSEL: divided by 36000 */

/** @} */

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZG3S_H_ */
