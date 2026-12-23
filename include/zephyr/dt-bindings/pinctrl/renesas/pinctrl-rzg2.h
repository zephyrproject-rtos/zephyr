/*
 * Copyright (c) 2025 Renesas Electronics Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Renesas RZ/G2L, RZ/G2LC and RZ/G2UL pin and function definitions
 * @ingroup pinctrl_rzg
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZG2_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZG2_H_

#include <zephyr/dt-bindings/pinctrl/renesas/pinctrl-rzg-common.h>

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
#define PORT_19 0x1300 /* IO port 19 */
#define PORT_20 0x1400 /* IO port 20 */
#define PORT_21 0x1500 /* IO port 21 */
#define PORT_22 0x1600 /* IO port 22 */
#define PORT_23 0x1700 /* IO port 23 */
#define PORT_24 0x1800 /* IO port 24 */
#define PORT_25 0x1900 /* IO port 25 */
#define PORT_26 0x1A00 /* IO port 26 */
#define PORT_27 0x1B00 /* IO port 27 */
#define PORT_28 0x1C00 /* IO port 28 */
#define PORT_29 0x1D00 /* IO port 29 */
#define PORT_30 0x1E00 /* IO port 30 */
#define PORT_31 0x1F00 /* IO port 31 */
#define PORT_32 0x2000 /* IO port 32 */
#define PORT_33 0x2100 /* IO port 33 */
#define PORT_34 0x2200 /* IO port 34 */
#define PORT_35 0x2300 /* IO port 35 */
#define PORT_36 0x2400 /* IO port 36 */
#define PORT_37 0x2500 /* IO port 37 */
#define PORT_38 0x2600 /* IO port 38 */
#define PORT_39 0x2700 /* IO port 39 */
#define PORT_40 0x2800 /* IO port 40 */
#define PORT_41 0x2900 /* IO port 41 */
#define PORT_42 0x2A00 /* IO port 42 */
#define PORT_43 0x2B00 /* IO port 43 */
#define PORT_44 0x2C00 /* IO port 44 */
#define PORT_45 0x2D00 /* IO port 45 */
#define PORT_46 0x2E00 /* IO port 46 */
#define PORT_47 0x2F00 /* IO port 47 */
#define PORT_48 0x3000 /* IO port 48 */

/* Special purpose port */
#define BSP_IO_NMI 0xFFFF0100U /* NMI */

#define BSP_IO_TMS_SWDIO 0xFFFF0200U /* TMS_SWDIO */
#define BSP_IO_TDO       0xFFFF0300U /* TDO */

#define BSP_IO_AUDIO_CLK1 0xFFFF0400U /* AUDIO_CLK1 */
#define BSP_IO_AUDIO_CLK2 0xFFFF0401U /* AUDIO_CLK2 */

#define BSP_IO_SD0_CLK   0xFFFF0600U /* SD0_CLK */
#define BSP_IO_SD0_CMD   0xFFFF0601U /* SD0_CMD */
#define BSP_IO_SD0_RST_N 0xFFFF0602U /* SD0_RST_N */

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

#define BSP_IO_QSPI1_SPCLK 0xFFFF0B00U /* QSPI1_SPCLK */
#define BSP_IO_QSPI1_IO0   0xFFFF0B01U /* QSPI1_IO0 */
#define BSP_IO_QSPI1_IO1   0xFFFF0B02U /* QSPI1_IO1 */
#define BSP_IO_QSPI1_IO2   0xFFFF0B03U /* QSPI1_IO2 */
#define BSP_IO_QSPI1_IO3   0xFFFF0B04U /* QSPI1_IO3 */
#define BSP_IO_QSPI1_SSL   0xFFFF0B05U /* QSPI1_SSL */

#define BSP_IO_QSPI_RESET_N 0xFFFF0C00U /* QSPI_RESET_N */
#define BSP_IO_QSPI_WP_N    0xFFFF0C01U /* QSPI_WP_N */
#define BSP_IO_QSPI_INT_N   0xFFFF0C02U /* QSPI_INT_N */

#define BSP_IO_WDTOVF_PERROUT_N 0xFFFF0D00U /* WDTOVF_PERROUT_N */

#define BSP_IO_RIIC0_SDA 0xFFFF0E00U /* RIIC0_SDA */
#define BSP_IO_RIIC0_SCL 0xFFFF0E01U /* RIIC0_SCL */
#define BSP_IO_RIIC1_SDA 0xFFFF0E02U /* RIIC1_SDA */
#define BSP_IO_RIIC1_SCL 0xFFFF0E03U /* RIIC1_SCL */

/* Digital noise filter sampling clock divider (FILCLKSEL) */
#define RZG_FILCLKSEL_NOT_DIV   0 /* FILCLKSEL: no division */
#define RZG_FILCLKSEL_DIV_9000  1 /* FILCLKSEL: divided by 9000 */
#define RZG_FILCLKSEL_DIV_18000 2 /* FILCLKSEL: divided by 18000 */
#define RZG_FILCLKSEL_DIV_36000 3 /* FILCLKSEL: divided by 36000 */

/** @endcond */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_RENESAS_PINCTRL_RZG2_H_ */
