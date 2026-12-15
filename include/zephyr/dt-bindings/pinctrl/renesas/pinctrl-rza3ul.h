/*
 * Copyright (c) 2025 Renesas Electronics Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Renesas RZ/A3UL pin and function definitions
 * @ingroup pinctrl_rza
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZA3UL_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZA3UL_H_

#include <zephyr/dt-bindings/pinctrl/renesas/pinctrl-rza-common.h>

/**
 * @addtogroup pinctrl_rza
 * @{
 */

/** @cond INTERNAL_HIDDEN */

/* Superset list of all possible IO ports. */
#define PORT_00 0x0000 /* IO port 0 */
#define PORT_01 0x0100 /* IO port 1 */
#define PORT_02 0x0200 /* IO port 2 */
#define PORT_03 0x0300 /* IO port 3 */
#define PORT_04 0x0400 /* IO port 4 */
#define PORT_05 0x0500 /* IO port 5 */
#define PORT_06 0x0600 /* IO port 6 */
#define PORT_07 0x0700 /* IO port 7 */
#define PORT_08 0x0800 /* IO port 8 */
#define PORT_09 0x0900 /* IO port 9 */
#define PORT_10 0x0A00 /* IO port 10 */
#define PORT_11 0x0B00 /* IO port 11 */
#define PORT_12 0x0C00 /* IO port 12 */
#define PORT_13 0x0D00 /* IO port 13 */
#define PORT_14 0x0E00 /* IO port 14 */
#define PORT_15 0x0F00 /* IO port 15 */
#define PORT_16 0x1000 /* IO port 16 */
#define PORT_17 0x1100 /* IO port 17 */
#define PORT_18 0x1200 /* IO port 18 */

/** @endcond */

/**
 * @brief Create an encoded value containing port/pin/function information.
 *
 * @param port Port identifier (PORT_00..PORT_18).
 * @param pin Pin number within the port.
 * @param func Pin function selector.
 *
 * @return Encoded pinmux value.
 */
#define RZA_PINMUX(port, pin, func) ((port) | (pin) | ((func) << 4))

/** @cond INTERNAL_HIDDEN */

/* Special purpose port */
#define BSP_IO_NMI 0xFFFF0100U /* NMI */

#define BSP_IO_TMS_SWDIO 0xFFFF0200U /* TMS_SWDIO */

#define BSP_IO_TDO 0xFFFF0300U /* TDO */

#define BSP_IO_AUDIO_CLK1 0xFFFF0400U /* AUDIO_CLK1 */
#define BSP_IO_AUDIO_CLK2 0xFFFF0401U /* AUDIO_CLK2 */

#define BSP_IO_SD0_CLK   0xFFFF0600U /* CD0_CLK */
#define BSP_IO_SD0_CMD   0xFFFF0601U /* CD0_CMD */
#define BSP_IO_SD0_RST_N 0xFFFF0602U /* CD0_RST_N */

#define BSP_IO_SD0_DATA0 0xFFFF0700U /* SD0_DATA0 */
#define BSP_IO_SD0_DATA1 0xFFFF0701U /* SD0_DATA1 */
#define BSP_IO_SD0_DATA2 0xFFFF0702U /* SD0_DATA2 */
#define BSP_IO_SD0_DATA3 0xFFFF0703U /* SD0_DATA3 */
#define BSP_IO_SD0_DATA4 0xFFFF0704U /* SD0_DATA4 */
#define BSP_IO_SD0_DATA5 0xFFFF0705U /* SD0_DATA5 */
#define BSP_IO_SD0_DATA6 0xFFFF0706U /* SD0_DATA6 */
#define BSP_IO_SD0_DATA7 0xFFFF0707U /* SD0_DATA7 */

#define BSP_IO_SD1_CLK 0xFFFF0800U /* SD1_CLK */
#define BSP_IO_SD1_CMD 0xFFFF0801U /* SD1_CMD */

#define BSP_IO_SD1_DATA0 0xFFFF0900U /* SD1_DATA0 */
#define BSP_IO_SD1_DATA1 0xFFFF0901U /* SD1_DATA1 */
#define BSP_IO_SD1_DATA2 0xFFFF0902U /* SD1_DATA2 */
#define BSP_IO_SD1_DATA3 0xFFFF0903U /* SD1_DATA3 */

#define BSP_IO_QSPI0_SPCLK 0xFFFF0A00U /* QSPI0_SPCLK */
#define BSP_IO_QSPI0_IO0   0xFFFF0A01U /* QSPI0_IO0 */
#define BSP_IO_QSPI0_IO1   0xFFFF0A02U /* QSPI0_IO1 */
#define BSP_IO_QSPI0_IO2   0xFFFF0A03U /* QSPI0_IO2 */
#define BSP_IO_QSPI0_IO3   0xFFFF0A04U /* QSPI0_IO3 */
#define BSP_IO_QSPI0_SSL   0xFFFF0A05U /* QSPI0_SSL */

#define BSP_IO_OM_CS1_N 0xFFFF0B00U /* OM_CS1_N */
#define BSP_IO_OM_DQS   0xFFFF0B01U /* OM_DQS */
#define BSP_IO_OM_SIO4  0xFFFF0B02U /* OM_SIO4 */
#define BSP_IO_OM_SIO5  0xFFFF0B03U /* OM_SIO5 */
#define BSP_IO_OM_SIO6  0xFFFF0B04U /* OM_SIO6 */
#define BSP_IO_OM_SIO7  0xFFFF0B05U /* OM_SIO7 */

#define BSP_IO_QSPI_RESET_N 0xFFFF0C00U /* QSPI_RESET_N */
#define BSP_IO_QSPI_WP_N    0xFFFF0C01U /* QSPI_WP_N */

#define BSP_IO_WDTOVF_PERROUT_N 0xFFFF0D00U /* WDTOVF_PERROUT_N */

#define BSP_IO_RIIC0_SDA 0xFFFF0E00U /* RIIC0_SDA */
#define BSP_IO_RIIC0_SCL 0xFFFF0E01U /* RIIC0_SCL */
#define BSP_IO_RIIC1_SDA 0xFFFF0E02U /* RIIC1_SDA */
#define BSP_IO_RIIC1_SCL 0xFFFF0E03U /* RIIC1_SCL */

/** @endcond */

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZA3UL_H_ */
