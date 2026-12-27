/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree clock specifiers for the TI AM261x RCM
 * @ingroup clock_ti_am261x
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_TI_AM261X_CLOCK_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_TI_AM261X_CLOCK_H_

/**
 * @defgroup clock_ti_am261x TI AM261x clock specifiers
 * @brief Peripheral clock specifiers of the ti,am261x-rcm controller
 * @ingroup devicetree
 *
 * A clock specifier built with AM261X_CLK() selects a peripheral clock, its
 * source clock and the divider applied to the source clock. The controller
 * programs them when the clock is turned on. A source that the peripheral
 * clock cannot select is a devicetree build error.
 *
 * @code{.dts}
 * &uart0 {
 *	clocks = <&rcm AM261X_CLK(UART0, PER_CLKOUT2, 1)>;
 * };
 * @endcode
 *
 * @{
 */

/**
 * @brief Encode a peripheral clock specifier
 *
 * @param periph Peripheral clock, the suffix of an AM261X_CLK_ identifier
 * @param src Source clock, the suffix of an AM261X_SRC_ identifier
 * @param div Divider, 1 to 16
 */
#define AM261X_CLK(periph, src, div)                                                               \
	(AM261X_CLK_##periph |                                                                     \
	 (AM261X_CLK_SEL(AM261X_MUX_##periph, src) << AM261X_CLK_SEL_SHIFT) |                      \
	 (AM261X_SRC_##src << AM261X_CLK_SRC_SHIFT) | (((div) - 1) << AM261X_CLK_DIV_SHIFT))

/** @cond INTERNAL_HIDDEN */
#define AM261X_CLK_SEL(mux, src)  AM261X_CLK_SEL_(mux, src)
#define AM261X_CLK_SEL_(mux, src) AM261X_SEL_##mux##_##src

/* Specifier fields */
#define AM261X_CLK_ID_MASK   0xff
#define AM261X_CLK_SEL_SHIFT 8
#define AM261X_CLK_SEL_MASK  0x7
#define AM261X_CLK_SRC_SHIFT 11
#define AM261X_CLK_SRC_MASK  0x1f
#define AM261X_CLK_DIV_SHIFT 16
#define AM261X_CLK_DIV_MASK  0xf
/** @endcond */

/**
 * @name Source clocks
 * @{
 */
#define AM261X_SRC_WUCPUCLK     0  /**< Wake-up CPU clock, XTALCLK */
#define AM261X_SRC_XTALCLK      1  /**< Crystal oscillator clock */
#define AM261X_SRC_EXT_REFCLK   2  /**< EXT_REFCLK pad */
#define AM261X_SRC_RCCLK10M     3  /**< 10 MHz RC oscillator */
#define AM261X_SRC_RCCLK32K     4  /**< 32 kHz RC oscillator */
#define AM261X_SRC_SYS_CLK      5  /**< SYS_CLK */
#define AM261X_SRC_CORE_CLKOUT0 6  /**< DPLL_CORE_HSDIV0_CLKOUT0 */
#define AM261X_SRC_CORE_CLKOUT1 7  /**< DPLL_CORE_HSDIV0_CLKOUT1 */
#define AM261X_SRC_CORE_CLKOUT2 8  /**< DPLL_CORE_HSDIV0_CLKOUT2 */
#define AM261X_SRC_CORE_CLKOUT3 9  /**< DPLL_CORE_HSDIV0_CLKOUT3 */
#define AM261X_SRC_PER_CLKOUT0  10 /**< DPLL_PER_HSDIV0_CLKOUT0 */
#define AM261X_SRC_PER_CLKOUT1  11 /**< DPLL_PER_HSDIV0_CLKOUT1 */
#define AM261X_SRC_PER_CLKOUT2  12 /**< DPLL_PER_HSDIV0_CLKOUT2 */
#define AM261X_SRC_PER_CLKOUT3  13 /**< DPLL_PER_HSDIV0_CLKOUT3 */
#define AM261X_SRC_ETH_CLKOUT0  14 /**< DPLL_ETH_HSDIV0_CLKOUT0 */
#define AM261X_SRC_ETH_CLKOUT2  15 /**< DPLL_ETH_HSDIV0_CLKOUT2 */
#define AM261X_SRC_CPTS_GENF0   16 /**< CPSW CPTS GENF0 output */
/** @} */

/**
 * @name Peripheral clocks
 * Peripheral clocks that share a source select register share their source
 * clock and divider.
 * @{
 */
#define AM261X_CLK_MCAN0         0  /**< MCAN0 functional clock */
#define AM261X_CLK_MCAN1         1  /**< MCAN1 functional clock */
#define AM261X_CLK_RTI0          2  /**< RTI0 functional clock */
#define AM261X_CLK_RTI1          3  /**< RTI1 functional clock */
#define AM261X_CLK_RTI2          4  /**< RTI2 functional clock */
#define AM261X_CLK_RTI3          5  /**< RTI3 functional clock */
#define AM261X_CLK_MCSPI0        6  /**< MCSPI0 functional clock */
#define AM261X_CLK_MCSPI1        7  /**< MCSPI1 functional clock */
#define AM261X_CLK_MCSPI2        8  /**< MCSPI2 functional clock */
#define AM261X_CLK_MCSPI3        9  /**< MCSPI3 functional clock */
#define AM261X_CLK_WDT0          10 /**< WDT0 functional clock */
#define AM261X_CLK_WDT1          11 /**< WDT1 functional clock */
#define AM261X_CLK_OSPI0         12 /**< OSPI0 functional clock */
#define AM261X_CLK_OSPI1         13 /**< OSPI1 functional clock */
#define AM261X_CLK_GPMC          14 /**< GPMC functional clock */
#define AM261X_CLK_MMC0          15 /**< MMC0 functional clock */
#define AM261X_CLK_I2C0          16 /**< I2C0 functional clock, source shared with I2C1 and I2C2 */
#define AM261X_CLK_I2C1          17 /**< I2C1 functional clock, source shared with I2C0 and I2C2 */
#define AM261X_CLK_I2C2          18 /**< I2C2 functional clock, source shared with I2C0 and I2C1 */
#define AM261X_CLK_LIN0          19 /**< LIN0 functional clock, source shared with UART0 */
#define AM261X_CLK_LIN1          20 /**< LIN1 functional clock, source shared with UART1 */
#define AM261X_CLK_LIN2          21 /**< LIN2 functional clock, source shared with UART2 */
#define AM261X_CLK_UART0         22 /**< UART0 functional clock, source shared with LIN0 */
#define AM261X_CLK_UART1         23 /**< UART1 functional clock, source shared with LIN1 */
#define AM261X_CLK_UART2         24 /**< UART2 functional clock, source shared with LIN2 */
#define AM261X_CLK_UART3         25 /**< UART3 functional clock */
#define AM261X_CLK_UART4         26 /**< UART4 functional clock */
#define AM261X_CLK_UART5         27 /**< UART5 functional clock */
#define AM261X_CLK_CONTROLSS_PLL 28 /**< CONTROLSS PLL clock */
#define AM261X_CLK_CPTS          29 /**< CPSW CPTS clock */
#define AM261X_CLK_ICSSM0_CORE   30 /**< PRU-ICSS0 core clock */
#define AM261X_CLK_ICSSM1_CORE   31 /**< PRU-ICSS1 core clock */
#define AM261X_CLK_ICSSM0_UART   32 /**< PRU-ICSS0 UART clock */
#define AM261X_CLK_ICSSM1_UART   33 /**< PRU-ICSS1 UART clock */
/** @} */

/** @cond INTERNAL_HIDDEN */
/* Source select layout of each peripheral clock */
#define AM261X_MUX_MCAN0         GENERIC
#define AM261X_MUX_MCAN1         GENERIC
#define AM261X_MUX_RTI0          RTI
#define AM261X_MUX_RTI1          RTI
#define AM261X_MUX_RTI2          RTI
#define AM261X_MUX_RTI3          RTI
#define AM261X_MUX_MCSPI0        GENERIC
#define AM261X_MUX_MCSPI1        GENERIC
#define AM261X_MUX_MCSPI2        GENERIC
#define AM261X_MUX_MCSPI3        GENERIC
#define AM261X_MUX_WDT0          WDT
#define AM261X_MUX_WDT1          WDT
#define AM261X_MUX_OSPI0         OSPI
#define AM261X_MUX_OSPI1         OSPI
#define AM261X_MUX_GPMC          GENERIC
#define AM261X_MUX_MMC0          GENERIC
#define AM261X_MUX_I2C0          GENERIC
#define AM261X_MUX_I2C1          GENERIC
#define AM261X_MUX_I2C2          GENERIC
#define AM261X_MUX_LIN0          UART
#define AM261X_MUX_LIN1          UART
#define AM261X_MUX_LIN2          UART
#define AM261X_MUX_UART0         UART
#define AM261X_MUX_UART1         UART
#define AM261X_MUX_UART2         UART
#define AM261X_MUX_UART3         UART
#define AM261X_MUX_UART4         UART
#define AM261X_MUX_UART5         UART
#define AM261X_MUX_CONTROLSS_PLL CONTROLSS
#define AM261X_MUX_CPTS          CPTS
#define AM261X_MUX_ICSSM0_CORE   ICSSM_CORE
#define AM261X_MUX_ICSSM1_CORE   ICSSM_CORE
#define AM261X_MUX_ICSSM0_UART   UART
#define AM261X_MUX_ICSSM1_UART   UART
/** @endcond */

/**
 * @cond INTERNAL_HIDDEN
 * Source select values of each layout (TRM SPRUJB6 table 6-30, SPRUJ94B).
 * SPRUJ94B lists DPLL_PER_HSDIV0_CLKOUT1 as value 3 of MCAN0/1_CLK_SRC_SEL, the
 * TRM and the MCU+ SDK list DPLL_PER_HSDIV0_CLKOUT0 as for the other clocks.
 */
#define AM261X_SEL_GENERIC_WUCPUCLK     0
#define AM261X_SEL_GENERIC_EXT_REFCLK   1
#define AM261X_SEL_GENERIC_SYS_CLK      2
#define AM261X_SEL_GENERIC_PER_CLKOUT0  3
#define AM261X_SEL_GENERIC_CORE_CLKOUT0 4
#define AM261X_SEL_GENERIC_RCCLK10M     5
#define AM261X_SEL_GENERIC_XTALCLK      6

#define AM261X_SEL_RTI_WUCPUCLK     0
#define AM261X_SEL_RTI_EXT_REFCLK   1
#define AM261X_SEL_RTI_SYS_CLK      2
#define AM261X_SEL_RTI_PER_CLKOUT0  3
#define AM261X_SEL_RTI_CORE_CLKOUT1 4
#define AM261X_SEL_RTI_RCCLK10M     5
#define AM261X_SEL_RTI_ETH_CLKOUT0  6
#define AM261X_SEL_RTI_CPTS_GENF0   7

#define AM261X_SEL_WDT_WUCPUCLK     0
#define AM261X_SEL_WDT_RCCLK10M     1
#define AM261X_SEL_WDT_SYS_CLK      2
#define AM261X_SEL_WDT_PER_CLKOUT0  3
#define AM261X_SEL_WDT_CORE_CLKOUT1 4
#define AM261X_SEL_WDT_XTALCLK      6
#define AM261X_SEL_WDT_RCCLK32K     7

#define AM261X_SEL_OSPI_WUCPUCLK     0
#define AM261X_SEL_OSPI_EXT_REFCLK   1
#define AM261X_SEL_OSPI_SYS_CLK      2
#define AM261X_SEL_OSPI_PER_CLKOUT0  3
#define AM261X_SEL_OSPI_ETH_CLKOUT2  4
#define AM261X_SEL_OSPI_RCCLK10M     5
#define AM261X_SEL_OSPI_CORE_CLKOUT3 6
#define AM261X_SEL_OSPI_PER_CLKOUT3  7

#define AM261X_SEL_UART_WUCPUCLK     0
#define AM261X_SEL_UART_EXT_REFCLK   1
#define AM261X_SEL_UART_SYS_CLK      2
#define AM261X_SEL_UART_PER_CLKOUT0  3
#define AM261X_SEL_UART_CORE_CLKOUT0 4
#define AM261X_SEL_UART_RCCLK10M     5
#define AM261X_SEL_UART_XTALCLK      6
#define AM261X_SEL_UART_PER_CLKOUT2  7

#define AM261X_SEL_CONTROLSS_WUCPUCLK     0
#define AM261X_SEL_CONTROLSS_EXT_REFCLK   1
#define AM261X_SEL_CONTROLSS_CORE_CLKOUT2 2
#define AM261X_SEL_CONTROLSS_PER_CLKOUT0  3
#define AM261X_SEL_CONTROLSS_CORE_CLKOUT0 4
#define AM261X_SEL_CONTROLSS_RCCLK10M     5
#define AM261X_SEL_CONTROLSS_XTALCLK      6

#define AM261X_SEL_CPTS_WUCPUCLK     0
#define AM261X_SEL_CPTS_EXT_REFCLK   1
#define AM261X_SEL_CPTS_SYS_CLK      2
#define AM261X_SEL_CPTS_CORE_CLKOUT1 3
#define AM261X_SEL_CPTS_ETH_CLKOUT0  4
#define AM261X_SEL_CPTS_RCCLK10M     5
#define AM261X_SEL_CPTS_XTALCLK      6
#define AM261X_SEL_CPTS_PER_CLKOUT1  7

#define AM261X_SEL_ICSSM_CORE_WUCPUCLK     0
#define AM261X_SEL_ICSSM_CORE_EXT_REFCLK   1
#define AM261X_SEL_ICSSM_CORE_SYS_CLK      2
#define AM261X_SEL_ICSSM_CORE_ETH_CLKOUT0  3
#define AM261X_SEL_ICSSM_CORE_CORE_CLKOUT1 4
#define AM261X_SEL_ICSSM_CORE_RCCLK10M     5
#define AM261X_SEL_ICSSM_CORE_XTALCLK      6
#define AM261X_SEL_ICSSM_CORE_PER_CLKOUT1  7
/** @endcond */

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_TI_AM261X_CLOCK_H_ */
