/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_QCR373_CLOCK_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_QCR373_CLOCK_H_

#include <zephyr/dt-bindings/clock/bflb_clock_common.h>

#define QCR373_CLK_ADC     (BFLB_CLKID_CLK_PRIVATE + 0)
#define QCR373_CLK_IR      (BFLB_CLKID_CLK_PRIVATE + 1)
#define QCR373_CLK_CPUPLL  (BFLB_CLKID_CLK_PRIVATE + 3)
#define QCR373_CLK_WIFIPLL (BFLB_CLKID_CLK_PRIVATE + 4)
#define QCR373_CLK_UART    (BFLB_CLKID_CLK_PRIVATE + 6)
#define QCR373_CLK_160M    (BFLB_CLKID_CLK_PRIVATE + 7)

/* GLB peripheral bus clock gates. UART0–2 gates are separate from QCR373_CLK_UART. */
#define QCR373_CLK_DMA0      15
#define QCR373_CLK_DMA2      16
#define QCR373_CLK_UART0     17
#define QCR373_CLK_UART1     18
#define QCR373_CLK_UART2     19
#define QCR373_CLK_SPI       20
#define QCR373_CLK_I2C0      21
#define QCR373_CLK_I2C1      22
#define QCR373_CLK_PWM       23
#define QCR373_CLK_TIMER     24 /* Shared with the watchdog. */
#define QCR373_CLK_CHECKSUM  25
#define QCR373_CLK_DBI       26
#define QCR373_CLK_USB       27
#define QCR373_CLK_SDH       28
#define QCR373_CLK_EMAC      29
#define QCR373_CLK_AUDIO     30
#define QCR373_CLK_WIFI      31
/* 32 to 34 are the BFLB_FORCE_ROOT_* commands. */
#define QCR373_CLK_BLE2      35
#define QCR373_CLK_M1542     36
#define QCR373_CLK_PSRAM0    37
#define QCR373_CLK_PSRAM1    38
#define QCR373_CLK_EMI       39
#define QCR373_CLK_FLASH     40
#define QCR373_CLK_MIX2      41
#define QCR373_CLK_SDU_MASTER 42
#define QCR373_CLK_SEC       43

/* Functional clock outputs in GLB I2S_CFG0. */
#define QCR373_CLK_I2S_REF  44
#define QCR373_CLK_I2S_MCLK 45

/* The shared peripheral bus uses BFLB_CLKID_CLK_BCLK. */
#define QCR373_CLK_NP_BCLK 46

/** Nominal PLL top frequencies in Hz. */
#define QCR373_WIFIPLL_TOP_FREQ  960000000
#define QCR373_CPUPLL_TOP_FREQ   638976000

/** PLL top frequency as a clock controller input. */
#define QCR373_PLL_SEL_TOP 0

/** AP PLL selectors for the root clock. */
#define QCR373_AP_PLL_SEL_CPUPLL        0
#define QCR373_AP_PLL_SEL_CPUPLL_DIV3   1
#define QCR373_AP_PLL_SEL_WIFIPLL_DIV2  2
#define QCR373_AP_PLL_SEL_WIFIPLL_DIV3  3

/** NP PLL selectors for the root clock. */
#define QCR373_NP_PLL_SEL_WIFIPLL_DIV2  0
#define QCR373_NP_PLL_SEL_CPUPLL_DIV2   1
#define QCR373_NP_PLL_SEL_CPUPLL_DIV3   2

#define QCR373_PSRAM_CLK_SRC_BCLK 0
#define QCR373_PSRAM_CLK_SRC_480M 1
#define QCR373_PSRAM_CLK_SRC_320M 2

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_QCR373_CLOCK_H_ */
