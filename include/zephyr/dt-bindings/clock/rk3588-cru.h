/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief RK3588 clock identifiers
 * @ingroup rk3588_clock
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RK3588_CRU_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RK3588_CRU_H_

/**
 * @defgroup rk3588_clock RK3588 clock identifiers
 * @brief Indices of the RK3588 CRU clock controller and of the TF-A SCMI
 *        clock protocol.
 *
 * Two independent namespaces share this file: the CRU identifiers are looked
 * up through "rockchip,rk3588-cru-clk", the SCMI ones through "arm,scmi-clock".
 * Their values overlap, so pass an identifier only to the controller it
 * belongs to.
 *
 * @ingroup devicetree-clocks
 * @{
 */

/** @name CRU clock identifiers, consumed through "rockchip,rk3588-cru-clk" */
/**@{*/

/* PLLs that the peripheral clocks select as their source */
#define PLL_CPLL 5
#define PLL_GPLL 6
#define PLL_PPLL 8

/* PWM controllers */
#define PCLK_PWM1        75
#define CLK_PWM1         76
#define CLK_PWM1_CAPTURE 77
#define PCLK_PWM2        78
#define CLK_PWM2         79
#define CLK_PWM2_CAPTURE 80
#define PCLK_PWM3        81
#define CLK_PWM3         82
#define CLK_PWM3_CAPTURE 83

/* Bus timers */
#define PCLK_BUSTIMER0     84
#define PCLK_BUSTIMER1     85
#define CLK_BUS_TIMER_ROOT 86
#define CLK_BUSTIMER0      87
#define CLK_BUSTIMER1      88
#define CLK_BUSTIMER2      89
#define CLK_BUSTIMER3      90
#define CLK_BUSTIMER4      91
#define CLK_BUSTIMER5      92
#define CLK_BUSTIMER6      93
#define CLK_BUSTIMER7      94
#define CLK_BUSTIMER8      95
#define CLK_BUSTIMER9      96
#define CLK_BUSTIMER10     97
#define CLK_BUSTIMER11     98

/* Watchdog timer, bus clock only: the timer clock is an SCMI clock */
#define PCLK_WDT0 99

/* GPIO banks, except GPIO0 at the end of the numbering */
#define PCLK_GPIO1  115
#define DBCLK_GPIO1 116
#define PCLK_GPIO2  117
#define DBCLK_GPIO2 118
#define PCLK_GPIO3  119
#define DBCLK_GPIO3 120
#define PCLK_GPIO4  121
#define DBCLK_GPIO4 122

/* I2C controllers */
#define PCLK_I2C1 123
#define PCLK_I2C2 124
#define PCLK_I2C3 125
#define PCLK_I2C4 126
#define PCLK_I2C5 127
#define PCLK_I2C6 128
#define PCLK_I2C7 129
#define PCLK_I2C8 130
#define CLK_I2C1  131
#define CLK_I2C2  132
#define CLK_I2C3  133
#define CLK_I2C4  134
#define CLK_I2C5  135
#define CLK_I2C6  136
#define CLK_I2C7  137
#define CLK_I2C8  138

/* SARADC controller */
#define PCLK_SARADC 144
#define CLK_SARADC  145

/* SPI controllers */
#define PCLK_SPI0 146
#define PCLK_SPI1 147
#define PCLK_SPI2 148
#define PCLK_SPI3 149
#define PCLK_SPI4 150
#define CLK_SPI0  151
#define CLK_SPI1  152
#define CLK_SPI2  153
#define CLK_SPI3  154
#define CLK_SPI4  155

/* UART controllers: source mux/divider, fractional divider and SCLK mux */
#define PCLK_UART1     159
#define PCLK_UART2     160
#define PCLK_UART3     161
#define PCLK_UART4     162
#define PCLK_UART5     163
#define PCLK_UART6     164
#define PCLK_UART7     165
#define PCLK_UART8     166
#define PCLK_UART9     167
#define CLK_UART1_SRC  168
#define CLK_UART1_FRAC 169
#define CLK_UART1      170
#define SCLK_UART1     171
#define CLK_UART2_SRC  172
#define CLK_UART2_FRAC 173
#define CLK_UART2      174
#define SCLK_UART2     175
#define CLK_UART3_SRC  176
#define CLK_UART3_FRAC 177
#define CLK_UART3      178
#define SCLK_UART3     179
#define CLK_UART4_SRC  180
#define CLK_UART4_FRAC 181
#define CLK_UART4      182
#define SCLK_UART4     183
#define CLK_UART5_SRC  184
#define CLK_UART5_FRAC 185
#define CLK_UART5      186
#define SCLK_UART5     187
#define CLK_UART6_SRC  188
#define CLK_UART6_FRAC 189
#define CLK_UART6      190
#define SCLK_UART6     191
#define CLK_UART7_SRC  192
#define CLK_UART7_FRAC 193
#define CLK_UART7      194
#define SCLK_UART7     195
#define CLK_UART8_SRC  196
#define CLK_UART8_FRAC 197
#define CLK_UART8      198
#define SCLK_UART8     199
#define CLK_UART9_SRC  200
#define CLK_UART9_FRAC 201
#define CLK_UART9      202
#define SCLK_UART9     203

/* Rate sources of the peripheral clocks */
#define CLK_50M_SRC  222
#define CLK_100M_SRC 223
#define CLK_150M_SRC 224
#define CLK_200M_SRC 225
#define CLK_400M_SRC 229

/* GMAC 0 transmit clock output mux */
#define MCLK_GMAC0_OUT 248

/* eMMC controller */
#define HCLK_EMMC  298
#define ACLK_EMMC  299
#define CCLK_EMMC  300
#define BCLK_EMMC  301
#define TMCLK_EMMC 302

/* Ethernet controllers */
#define CLK_GMAC0_PTP_REF 308
#define CLK_GMAC1_PTP_REF 309
#define CLK_GMAC_125M     310
#define CLK_GMAC_50M      311
#define PCLK_GMAC0        344
#define PCLK_GMAC1        345
#define ACLK_GMAC0        349
#define ACLK_GMAC1        350

/* USB 3.0 OTG0 controller */
#define ACLK_USB3OTG0        402
#define SUSPEND_CLK_USB3OTG0 403
#define REF_CLK_USB3OTG0     404

#define PCLK_GPIO0  625
#define DBCLK_GPIO0 626

/*
 * PMU1 CRU, the always-on domain of the PMU. Its 400M source is fed from the
 * main CRU, the 100M and 50M taps divide it further, and the PMU1 PWM that
 * drives the ROCK 5B fan selects between them.
 */
#define CLK_PMU1_50M_SRC    639
#define CLK_PMU1_100M_SRC   640
#define CLK_PMU1_400M_SRC   643
#define PCLK_PMU1PWM        657
#define CLK_PMU1PWM         658
#define CLK_PMU1PWM_CAPTURE 659

/* USB 2.0 PHY of the USB 3.0 OTG0 controller */
#define CLK_USB2PHY_HDPTXRXPHY_REF 672

/*
 * SD card drive and sample phase clocks, phase shifters in the CRU SDMMC_CON
 * registers; the CRU clock driver does not support them.
 */
#define SCLK_SDMMC_DRV    685
#define SCLK_SDMMC_SAMPLE 686

/**@}*/

/**
 * @name Internal CRU parent clock identifiers
 *
 * Internal oscillator and external input identifiers for the @c parent_id
 * argument of clock_control_configure() and rockchip,assigned-clock-parents.
 * They are not valid clock identifiers for the rockchip,rk3588-cru-clk clock
 * specifier.
 */
/**@{*/

/** 24 MHz oscillator. */
#define RK3588_CRU_CLK_XIN24M          0xFFFFU
/** 32 kHz oscillator. */
#define RK3588_CRU_CLK_XIN32K          0xFFFEU
/** External GMAC0 PTP reference input. */
#define RK3588_CRU_CLK_GMAC0_PTPREF_IO 0xFFFDU
/** External GMAC1 PTP reference input. */
#define RK3588_CRU_CLK_GMAC1_PTPREF_IO 0xFFFCU

/**@}*/

/** @name SCMI clock identifiers, consumed through "arm,scmi-clock" */
/**@{*/

/** Cortex-A55 cluster clock. */
#define SCMI_CLK_CPUL       0
/** DSU clock. */
#define SCMI_CLK_DSU        1
/** Cortex-A76 cluster 0 and 1 clock. */
#define SCMI_CLK_CPUB01     2
/** Cortex-A76 cluster 2 and 3 clock. */
#define SCMI_CLK_CPUB23     3
/** DDR clock. */
#define SCMI_CLK_DDR        4
/** GPU clock. */
#define SCMI_CLK_GPU        5
/** NPU clock. */
#define SCMI_CLK_NPU        6
/** System bus clock. */
#define SCMI_CLK_SBUS       7
/** System bus peripheral clock. */
#define SCMI_PCLK_SBUS      8
/** SD card controller clock. */
#define SCMI_CCLK_SD        9
/** SD card clock. */
#define SCMI_DCLK_SD        10
/** Non-secure ACLK of the secure subsystem. */
#define SCMI_ACLK_SECURE_NS 11
/** Non-secure HCLK of the secure subsystem. */
#define SCMI_HCLK_SECURE_NS 12
/** Watchdog timer clock. */
#define SCMI_TCLK_WDT       13
/** Keyladder core clock. */
#define SCMI_KEYLADDER_CORE 14
/** Keyladder RNG clock. */
#define SCMI_KEYLADDER_RNG  15
/** Secure ACLK of the secure subsystem. */
#define SCMI_ACLK_SECURE_S  16
/** Secure HCLK of the secure subsystem. */
#define SCMI_HCLK_SECURE_S  17
/** Secure PCLK of the secure subsystem. */
#define SCMI_PCLK_SECURE_S  18
/** Crypto RNG clock. */
#define SCMI_CRYPTO_RNG     19
/** Crypto core clock. */
#define SCMI_CRYPTO_CORE    20
/** Crypto PKA clock. */
#define SCMI_CRYPTO_PKA     21
/** Secure PLL. */
#define SCMI_SPLL           22
/** SD card AHB clock. */
#define SCMI_HCLK_SD        23

/**@}*/

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RK3588_CRU_H_ */
