/*
 * Copyright (c) 2025 Alif Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_ALIF_ENSEMBLE_CLOCKS_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_ALIF_ENSEMBLE_CLOCKS_H_

/**
 * @file
 * @brief Clock IDs for Alif Ensemble SoC family
 *
 * Defines peripheral clock identifiers for the Alif Ensemble family.
 * Each clock ID is encoded using ALIF_CLK_CFG() macro from alif-clocks-common.h.
 */

#include "alif-clocks-common.h"

/**
 * @name Parent clock source identifiers
 *
 * Identifiers 0-31 correspond to bits in the CGU CLK_ENA register
 * that gates the parent clock. Parent clocks without a CLK_ENA gate use
 * identifiers 32-63
 * @{
 */

/** System AXI clock (SYST_ACLK), gated by CLK_ENA[SYSPLL] */
#define ALIF_PARENT_CLK_SYST_ACLK   0U
/** APSS clock (APSS_CLK), gated by CLK_ENA[CPUPLL] */
#define ALIF_PARENT_CLK_APSS        4U
/** 25 MHz clock (25M_CLK), sourced from 100M_CLK/4, gated by CLK_ENA[CLK25M] */
#define ALIF_PARENT_CLK_25M         5U
/** 50 MHz RMII reference clock from the internal PLL output, gated by CLK_ENA[CLK50M] */
#define ALIF_PARENT_CLK_50M         6U
/** 100 MHz clock (100M_CLK), PLL_CLK1 divided by eight, gated by CLK_ENA[CLK100M] */
#define ALIF_PARENT_CLK_100M        7U
/** RTSS-HP clock (RTSS_HP_CLK), gated by CLK_ENA[ES0] */
#define ALIF_PARENT_CLK_RTSS_HP     12U
/** RTSS-HE clock (RTSS_HE_CLK), gated by CLK_ENA[ES1] */
#define ALIF_PARENT_CLK_RTSS_HE     13U
/** 400 MHz clock (400M_CLK), PLL_CLK1 divided by two, gated by CLK_ENA[CLK400M] */
#define ALIF_PARENT_CLK_400M        15U
/** Peripheral clock (PERIPH_CLK), gated by CLK_ENA[CLK160M] */
#define ALIF_PARENT_CLK_PERIPH      20U
/** 266 MHz clock (266M_CLK), PLL_CLK1 divided by three, gated by CLK_ENA[CLK266M] */
#define ALIF_PARENT_CLK_266M        21U
/** 20 MHz USB clock (USB_CLK), PLL_CLK1 divided by 40, gated by CLK_ENA[CLK20M] */
#define ALIF_PARENT_CLK_USB         22U
/** HFOSC clock (HFOSC_CLK), gated by CLK_ENA[CLK38P4M] */
#define ALIF_PARENT_CLK_HFOSC       23U
/** 76.8 MHz clock (76M8_CLK), the HFXO output doubled, gated by CLK_ENA[CLK76P8M] */
#define ALIF_PARENT_CLK_76M8        24U
/** System APB clock (SYST_PCLK), gated by CLK_ENA[PCLK] */
#define ALIF_PARENT_CLK_SYST_PCLK   25U
/** System AHB clock (SYST_HCLK), gated by CLK_ENA[HCLK] */
#define ALIF_PARENT_CLK_SYST_HCLK   26U

/** Always-on 32 kHz clock (S32K_CLK), sourced from the LFXO or LFRC oscillator */
#define ALIF_PARENT_CLK_S32K        32U
/** Always-on 128 kHz clock (128K_CLK), derived from the LFRC oscillator */
#define ALIF_PARENT_CLK_128K        33U
/** Gate only clock. Doesn't support parent query */
#define ALIF_PARENT_GATE_ONLY       34U
/** System reference clock (SYST_REFCLK), selected by PLL_CLK_SEL[SYSREF] */
#define ALIF_PARENT_CLK_SYST_REFCLK 35U
/** PLL_CLK1 output */
#define ALIF_PARENT_CLK_PLL_CLK1    36U
/** PLL_CLK2 output, not present on Ensemble */
#define ALIF_PARENT_CLK_PLL_CLK2    37U
/**
 * 10 MHz clock (10M_CLK), PLL_CLK1 divided by 80, gated together with USB_CLK
 * by CLK_ENA[CLK20M]
 */
#define ALIF_PARENT_CLK_10M         38U
/** Audio PLL clock (AUDIO_PLL_CLK) */
#define ALIF_PARENT_CLK_AUDIO_PLL   39U
/** Ethernet reference clock, sourced from external RMII clock */
#define ALIF_PARENT_CLK_ETH_REFCLK  40U

/** @} */

/**
 * @name Register offsets
 * @{
 */

/** Clock enable register offset in CGU */
#define ALIF_CLK_ENA_REG		0x14U

/** CDC200 clock control register offset in CLKCTL_PER_MST */
#define ALIF_CDC200_PIXCLK_CTRL_REG	0x04U
/** Peripheral clock enable register offset in CLKCTL_PER_MST */
#define ALIF_PERIPH_CLK_ENA_REG		0x0CU
/** MIPI-DPHY clock enable register offset in CLKCTL_PER_MST */
#define ALIF_MIPI_CKEN_REG		0x40U
/** Ethernet control register offset in CLKCTL_PER_MST */
#define ALIF_ETH_CTRL0_REG		0x80U

/** UART control register offset in CLKCTL_PER_SLV */
#define ALIF_UART_CTRL_REG		0x08U

/** I2S0 control register offset in CLKCTL_PER_SLV */
#define ALIF_I2S0_CTRL_REG		0x10U
/** I2S1 control register offset in CLKCTL_PER_SLV */
#define ALIF_I2S1_CTRL_REG		0x14U
/** I2S2 control register offset in CLKCTL_PER_SLV */
#define ALIF_I2S2_CTRL_REG		0x18U
/** I2S3 control register offset in CLKCTL_PER_SLV */
#define ALIF_I2S3_CTRL_REG		0x1CU
/** I3C control register offset in CLKCTL_PER_SLV */
#define ALIF_I3C_CTRL_REG		0x24U
/** OSPI control register offset in CLKCTL_PER_SLV */
#define ALIF_OSPI_CTRL_REG		0x3CU
/** I2C0 control register offset in CLKCTL_PER_SLV */
#define ALIF_I2C0_CTRL_REG		0x50U
/** I2C1 control register offset in CLKCTL_PER_SLV */
#define ALIF_I2C1_CTRL_REG		0x54U
/** I2C2 control register offset in CLKCTL_PER_SLV */
#define ALIF_I2C2_CTRL_REG		0x58U
/** I2C3 control register offset in CLKCTL_PER_SLV */
#define ALIF_I2C3_CTRL_REG		0x5CU

/** LPTIMER clock select register offset in VBAT */
#define ALIF_TIMER_CLKSEL_REG		0x04U

/** HE_CLK_ENA register offset in M55HE_CFG */
#define ALIF_HE_CLK_ENA_REG		0x10U
/** LPI2S control register offset in M55HE_CFG */
#define ALIF_HE_I2S_CTRL_REG		0x14U

/** @} */

/**
 * @name UART peripheral clocks
 * @{
 */

/** UART0 clock sourced from system PCLK */
#define ALIF_UART0_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, UART_CTRL, 0U, 1U, 1U, 1U, 8U, ALIF_PARENT_CLK_SYST_PCLK)
/** UART1 clock sourced from system PCLK */
#define ALIF_UART1_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, UART_CTRL, 1U, 1U, 1U, 1U, 9U, ALIF_PARENT_CLK_SYST_PCLK)
/** UART2 clock sourced from system PCLK */
#define ALIF_UART2_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, UART_CTRL, 2U, 1U, 1U, 1U, 10U, ALIF_PARENT_CLK_SYST_PCLK)
/** UART3 clock sourced from system PCLK */
#define ALIF_UART3_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, UART_CTRL, 3U, 1U, 1U, 1U, 11U, ALIF_PARENT_CLK_SYST_PCLK)
/** UART4 clock sourced from system PCLK */
#define ALIF_UART4_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, UART_CTRL, 4U, 1U, 1U, 1U, 12U, ALIF_PARENT_CLK_SYST_PCLK)
/** UART5 clock sourced from system PCLK */
#define ALIF_UART5_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, UART_CTRL, 5U, 1U, 1U, 1U, 13U, ALIF_PARENT_CLK_SYST_PCLK)
/** UART6 clock sourced from system PCLK */
#define ALIF_UART6_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, UART_CTRL, 6U, 1U, 1U, 1U, 14U, ALIF_PARENT_CLK_SYST_PCLK)
/** UART7 clock sourced from system PCLK */
#define ALIF_UART7_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, UART_CTRL, 7U, 1U, 1U, 1U, 15U, ALIF_PARENT_CLK_SYST_PCLK)

/** @} */

/**
 * @name I2C peripheral clocks
 * @{
 */

/** I2C0 clock sourced from system PCLK */
#define ALIF_I2C0_SYST_PCLK         \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I2C0_CTRL, 0U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_PCLK)
/** I2C1 clock sourced from system PCLK */
#define ALIF_I2C1_SYST_PCLK         \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I2C1_CTRL, 0U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_PCLK)
/** I2C2 clock sourced from system PCLK */
#define ALIF_I2C2_SYST_PCLK         \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I2C2_CTRL, 0U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_PCLK)
/** I2C3 clock sourced from system PCLK */
#define ALIF_I2C3_SYST_PCLK         \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I2C3_CTRL, 0U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_PCLK)

/** @} */

/**
 * @name SPI peripheral clocks
 * @{
 */

/** SPI0 to SPI3 clock sourced from system HCLK */
#define ALIF_SPI_SYST_HCLK          ALIF_CLK_CFG_FIXED(ALIF_PARENT_CLK_SYST_HCLK)

/** @} */

/**
 * @name CRC peripheral clocks
 *
 * The CRC accelerator has no clock-enable bit. It runs from the system HCLK.
 * @{
 */

/** CRC clock sourced from system HCLK */
#define ALIF_CRC_SYST_HCLK          ALIF_CLK_CFG_FIXED(ALIF_PARENT_CLK_SYST_HCLK)

/** @} */

/**
 * @name OSPI peripheral clocks
 *
 * The CGU MISC_CLK_CTRL register selects the OSPI clock source, which is
 * SYST_ACLK out of reset. That source is assumed here.
 *
 * @{
 */

/** OSPI0 clock sourced from system ACLK */
#define ALIF_OSPI0_SYST_ACLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, OSPI_CTRL, 0U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_ACLK)
/** OSPI1 clock sourced from system ACLK */
#define ALIF_OSPI1_SYST_ACLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, OSPI_CTRL, 1U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_ACLK)

/** @} */

/**
 * @name LPTIMER peripheral clocks
 *
 * The channels have no clock enable bit; only the source selection is
 * programmed.
 *
 * @{
 */

/** LPTIMER0 clock sourced from S32K_CLK */
#define ALIF_LPTIMER0_S32K_CLK      \
	ALIF_CLK_CFG(VBAT, TIMER_CLKSEL, 0U, 0U, 0U, 2U, 0U, ALIF_PARENT_CLK_S32K)
/** LPTIMER0 clock sourced from 128K_CLK */
#define ALIF_LPTIMER0_128K_CLK      \
	ALIF_CLK_CFG(VBAT, TIMER_CLKSEL, 0U, 0U, 1U, 2U, 0U, ALIF_PARENT_CLK_128K)
/** LPTIMER1 clock sourced from S32K_CLK */
#define ALIF_LPTIMER1_S32K_CLK      \
	ALIF_CLK_CFG(VBAT, TIMER_CLKSEL, 0U, 0U, 0U, 2U, 4U, ALIF_PARENT_CLK_S32K)
/** LPTIMER1 clock sourced from 128K_CLK */
#define ALIF_LPTIMER1_128K_CLK      \
	ALIF_CLK_CFG(VBAT, TIMER_CLKSEL, 0U, 0U, 1U, 2U, 4U, ALIF_PARENT_CLK_128K)
/** LPTIMER2 clock sourced from S32K_CLK */
#define ALIF_LPTIMER2_S32K_CLK      \
	ALIF_CLK_CFG(VBAT, TIMER_CLKSEL, 0U, 0U, 0U, 2U, 8U, ALIF_PARENT_CLK_S32K)
/** LPTIMER2 clock sourced from 128K_CLK */
#define ALIF_LPTIMER2_128K_CLK      \
	ALIF_CLK_CFG(VBAT, TIMER_CLKSEL, 0U, 0U, 1U, 2U, 8U, ALIF_PARENT_CLK_128K)
/** LPTIMER3 clock sourced from S32K_CLK */
#define ALIF_LPTIMER3_S32K_CLK      \
	ALIF_CLK_CFG(VBAT, TIMER_CLKSEL, 0U, 0U, 0U, 2U, 12U, ALIF_PARENT_CLK_S32K)
/** LPTIMER3 clock sourced from 128K_CLK */
#define ALIF_LPTIMER3_128K_CLK      \
	ALIF_CLK_CFG(VBAT, TIMER_CLKSEL, 0U, 0U, 1U, 2U, 12U, ALIF_PARENT_CLK_128K)

/** @} */

/**
 * @name I3C peripheral clock
 * @{
 */

/** I3C0 clock sourced from system PCLK (E4/E6/E8) */
#define ALIF_I3C0_SYST_PCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I3C_CTRL, 0U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_PCLK)

/** I3C0 clock sourced from system ACLK (E1C) */
#define ALIF_I3C0_SYST_ACLK        \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I3C_CTRL, 0U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_ACLK)

/** LPI3C0 clock enable in M55HE_CFG HE_CLK_ENA bit 14 */
#define ALIF_LPI3C0_RTSS_HE_CLK    \
	ALIF_CLK_CFG(M55HE_CFG, HE_CLK_ENA, 14U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_RTSS_HE)

/** @} */

/**
 * @name Ethernet clocks
 *
 * The 50 MHz RMII clock, from which the MAC derives its transmit and
 * receive clocks, is gated in PERIPH_CLK_ENA and selected in
 * ETH_CTRL0[RMII_CLKSEL] from either the ETH_REFCLK pin or the internal
 * 50 MHz PLL output. The source selection has no enable bit; only the
 * source is programmed.
 *
 * The CSR clock, which clocks the register interface of the MAC and from
 * which the MDIO clock is divided, is SYST_HCLK. It has neither a gate nor a
 * source selection, so its identifier names no register and only reports the
 * rate.
 *
 * The PTP reference clock, which drives the timestamp counter of the MAC, is
 * 100M_CLK. Its gate in the CGU clock enable register also gates 100M_CLK for
 * the other peripherals it feeds.
 *
 * @{
 */

/** Ethernet RMII clock gate */
#define ALIF_ETH_RMII_CLK           \
	ALIF_CLK_CFG(CLKCTL_PER_MST, PERIPH_CLK_ENA, 12U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_50M)
/** Ethernet RMII clock sourced from the ETH_REFCLK pin */
#define ALIF_ETH_RMII_REFCLK        \
	ALIF_CLK_CFG(CLKCTL_PER_MST, ETH_CTRL0, 0U, 0U, 0U, 1U, 4U, ALIF_PARENT_CLK_50M)
/** Ethernet RMII clock sourced from the internal 50 MHz PLL output */
#define ALIF_ETH_RMII_PLL_50M       \
	ALIF_CLK_CFG(CLKCTL_PER_MST, ETH_CTRL0, 0U, 0U, 1U, 1U, 4U, ALIF_PARENT_CLK_50M)
/** Ethernet CSR clock sourced from system HCLK */
#define ALIF_ETH_SYST_HCLK          ALIF_CLK_CFG_FIXED(ALIF_PARENT_CLK_SYST_HCLK)
/** Ethernet PTP reference clock sourced from 100M_CLK */
#define ALIF_ETH_PTP_100M_CLK       \
	ALIF_CLK_CFG(CGU, CLK_ENA, 7U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_100M)

/** @} */


/**
 * @name Display subsystem clocks
 *
 * The CDC200 Pixel clock, which is sourced from either the ACLK or 400M fixed
 * clock, drives the pixel processing pipeline of the CDC200 and MIPI DSI.
 *
 * The DPI clock drives the CDC200 register logic.
 * The DSI clock drives the MIPI DSI register logic.
 * The TX-DPHY clock is used as the configure clock for the MIPI TX D-PHY
 * The RX-DPHY clock is used as the configure clock for the MIPI RX D-PHY
 * The PLL reference clock provides the reference for the MIPI PLL.
 * The bypass clock is used to bypass the MIPI PLL.
 * @{
 */
/** Pixel clock, sourced through ACLK */
#define ALIF_CDC200_PIX_SYST_ACLK  \
	ALIF_CLK_CFG(CLKCTL_PER_MST, CDC200_PIXCLK_CTRL, 0U, 1U, 0U, 1U, 4U, \
		     ALIF_PARENT_CLK_SYST_ACLK)
/** Pixel clock, sourced through 400M fixed clock */
#define ALIF_CDC200_PIX_CLK_400M \
	ALIF_CLK_CFG(CLKCTL_PER_MST, CDC200_PIXCLK_CTRL, 0U, 1U, 1U, 1U, 4U, ALIF_PARENT_CLK_400M)

/** DPI clock */
#define ALIF_CDC200_DPI_SYST_PCLK                \
	ALIF_CLK_CFG(CLKCTL_PER_MST, PERIPH_CLK_ENA, 1U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_PCLK)

/** DSI clock */
#define ALIF_MIPI_DSI_PCLK_SYST_PCLK     \
	ALIF_CLK_CFG(CLKCTL_PER_MST, PERIPH_CLK_ENA, 28U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_SYST_PCLK)

/** MIPI TX D-PHY clock */
#define ALIF_MIPI_DSI_TXDPHY_CLK_25M    \
	ALIF_CLK_CFG(CLKCTL_PER_MST, MIPI_CKEN, 0U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_25M)
/** MIPI RX D-PHY clock */
#define ALIF_MIPI_DSI_RXDPHY_CLK_25M     \
	ALIF_CLK_CFG(CLKCTL_PER_MST, MIPI_CKEN, 4U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_25M)
/** MIPI PLL reference clock */
#define ALIF_MIPI_DSI_PLLREF_CLK_HFOSC    \
	ALIF_CLK_CFG(CLKCTL_PER_MST, MIPI_CKEN, 8U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_HFOSC)
/** MIPI bypass clock (800MHz) */
#define ALIF_MIPI_BYPASS_CLK_PLL1        \
	ALIF_CLK_CFG(CLKCTL_PER_MST, MIPI_CKEN, 12U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_PLL_CLK1)

/** @} */

/**
 * @name SDMMC clocks
 *
 * SDMMC clocks have no selector or divider, clock division is handled
 * internally by the SDMMC driver.
 *
 * @{
 */

/** SDMMC block clock, used to drive card clock. Sourced from CLK100M. */
#define ALIF_SDMMC_BCLK_CLK_100M      \
	ALIF_CLK_CFG_FIXED(ALIF_PARENT_CLK_100M)

/** SDMMC Timeout clock, used for card timeout detection.
 * needs USB clk (CLK20M) and CLK10M enabled, so set CLK10M as the gate bit
 */
#define ALIF_SDMMC_TMCLK_USB \
	ALIF_CLK_CFG(CGU, CLK_ENA, 9U, 1U, 0U, 0U, 0U, ALIF_PARENT_CLK_USB)

/** SDMMC AXI master and AHB slave clock (shared) */
#define ALIF_SDMMC_AXI_HCLK_CLK       \
	ALIF_CLK_CFG(CLKCTL_PER_MST, PERIPH_CLK_ENA, 16U, 1U, 0U, 0U, 0U, \
		     ALIF_PARENT_CLK_SYST_HCLK)

/** @} */

/**
 * @name I2S peripheral clocks
 *
 * The control register of each instance holds the clock enable bit, the
 * source selection between 76M8_CLK and the audio clock, and a divider of
 * the selected source that sets the bit clock rate. The clock driver
 * programs the divider through clock_control_set_rate().
 *
 * 76M8_CLK has its own gate in the CGU clock enable register, shared by
 * every peripheral fed from it. The clock driver enables that gate when one
 * of these clocks is turned on.
 *
 * @{
 */

/** I2S0 clock sourced from 76M8_CLK */
#define ALIF_I2S0_76M8_CLK          \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I2S0_CTRL, 12U, 1U, 0U, 1U, 16U, ALIF_PARENT_CLK_76M8)
/** I2S1 clock sourced from 76M8_CLK */
#define ALIF_I2S1_76M8_CLK          \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I2S1_CTRL, 12U, 1U, 0U, 1U, 16U, ALIF_PARENT_CLK_76M8)
/** I2S2 clock sourced from 76M8_CLK */
#define ALIF_I2S2_76M8_CLK          \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I2S2_CTRL, 12U, 1U, 0U, 1U, 16U, ALIF_PARENT_CLK_76M8)
/** I2S3 clock sourced from 76M8_CLK */
#define ALIF_I2S3_76M8_CLK          \
	ALIF_CLK_CFG(CLKCTL_PER_SLV, I2S3_CTRL, 12U, 1U, 0U, 1U, 16U, ALIF_PARENT_CLK_76M8)
/** LPI2S clock sourced from 76M8_CLK */
#define ALIF_LPI2S_76M8_CLK         \
	ALIF_CLK_CFG(M55HE_CFG, HE_I2S_CTRL, 12U, 1U, 0U, 1U, 16U, ALIF_PARENT_CLK_76M8)

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_ALIF_ENSEMBLE_CLOCKS_H_ */
