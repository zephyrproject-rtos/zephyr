/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Zifeng Su
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief RK3568 clock identifiers
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RK3568_CRU_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RK3568_CRU_H_

/* PMUCRU PLLs */
#define PLL_PPLL 1
#define PLL_HPLL 2

/* PMUCRU clocks */
#define CLK_PDPMU      49
#define PCLK_PDPMU     42
#define PCLK_PMU       43
#define PCLK_I2C0      45
#define CLK_I2C0       7
#define CLK_UART0_DIV  9
#define CLK_UART0_FRAC 10
#define PCLK_UART0     44
#define SCLK_UART0     11
#define PCLK_PWM0      48
#define CLK_PWM0       13
#define PCLK_GPIO0     46
#define DBCLK_GPIO0    12

/* CRU PLLs */
#define PLL_APLL 1
#define PLL_DPLL 2
#define PLL_CPLL 3
#define PLL_GPLL 4
#define PLL_NPLL 6
#define PLL_VPLL 5

/* CRU CPLL fixed dividers and bus roots */
#define CPLL_500M         411
#define CPLL_333M         9
#define USB480M           11
#define USB480M_PHY       12
#define CPLL_250M         412
#define CPLL_125M         413
#define CPLL_100M         417
#define CPLL_62P5M        414
#define CPLL_50M          415
#define CPLL_25M          416
#define ACLK_BUS          269
#define PCLK_BUS          270
#define ACLK_TOP_HIGH     371
#define ACLK_TOP_LOW      372
#define HCLK_TOP          373
#define PCLK_TOP          374
#define ACLK_PERIMID      201
#define HCLK_PERIMID      202
#define ACLK_PHP          173
#define HCLK_PHP          174
#define PCLK_PHP          175
#define ACLK_USB          186
#define HCLK_USB          187
#define PCLK_USB          188
#define ACLK_SECURE_FLASH 104
#define HCLK_SECURE_FLASH 105
#define CLK_I2C           326
#define DBCLK_GPIO        354

/* GPIO banks (GPIO1-GPIO4) */
#define PCLK_GPIO1  355
#define DBCLK_GPIO1 356
#define PCLK_GPIO2  357
#define DBCLK_GPIO2 358
#define PCLK_GPIO3  359
#define DBCLK_GPIO3 360
#define PCLK_GPIO4  361
#define DBCLK_GPIO4 362

/* I2C controllers (I2C1-I2C5) */
#define PCLK_I2C1 327
#define CLK_I2C1  328
#define PCLK_I2C2 329
#define CLK_I2C2  330
#define PCLK_I2C3 331
#define CLK_I2C3  332
#define PCLK_I2C4 333
#define CLK_I2C4  334
#define PCLK_I2C5 335
#define CLK_I2C5  336

/* SPI controllers (SPI0-SPI3) */
#define PCLK_SPI0 337
#define CLK_SPI0  338
#define PCLK_SPI1 339
#define CLK_SPI1  340
#define PCLK_SPI2 341
#define CLK_SPI2  342
#define PCLK_SPI3 343
#define CLK_SPI3  344

/* PWM controllers (PWM1-PWM3) */
#define PCLK_PWM1        345
#define CLK_PWM1         346
#define CLK_PWM1_CAPTURE 347
#define PCLK_PWM2        348
#define CLK_PWM2         349
#define CLK_PWM2_CAPTURE 350
#define PCLK_PWM3        351
#define CLK_PWM3         352
#define CLK_PWM3_CAPTURE 353

/* UART controllers (UART1-UART9) */
#define PCLK_UART1    284
#define CLK_UART1_SRC 285
#define SCLK_UART1    287
#define PCLK_UART2    288
#define CLK_UART2_SRC 289
#define SCLK_UART2    291
#define PCLK_UART3    292
#define CLK_UART3_SRC 293
#define SCLK_UART3    295
#define PCLK_UART4    296
#define CLK_UART4_SRC 297
#define SCLK_UART4    299
#define PCLK_UART5    300
#define CLK_UART5_SRC 301
#define SCLK_UART5    303
#define PCLK_UART6    304
#define CLK_UART6_SRC 305
#define SCLK_UART6    307
#define PCLK_UART7    308
#define CLK_UART7_SRC 309
#define SCLK_UART7    311
#define PCLK_UART8    312
#define CLK_UART8_SRC 313
#define SCLK_UART8    315
#define PCLK_UART9    316
#define CLK_UART9_SRC 317
#define SCLK_UART9    319

/* SARADC, TSADC, Watchdog, and Timers */
#define PCLK_SARADC    274
#define CLK_SARADC     275
#define PCLK_TSADC     271
#define CLK_TSADC_TSEN 272
#define CLK_TSADC      273
#define PCLK_WDT_NS    277
#define TCLK_WDT_NS    278
#define PCLK_TIMER     364
#define CLK_TIMER0     365
#define CLK_TIMER1     366
#define CLK_TIMER2     367
#define CLK_TIMER3     368
#define CLK_TIMER4     369
#define CLK_TIMER5     370

/* SDMMC, eMMC, GMAC, and CAN controllers */
#define HCLK_SDMMC0 176
#define CLK_SDMMC0  177
#define HCLK_SDMMC1 178
#define CLK_SDMMC1  179
#define HCLK_SDMMC2 193
#define CLK_SDMMC2  194
#define ACLK_EMMC   121
#define HCLK_EMMC   122
#define BCLK_EMMC   123
#define CCLK_EMMC   124
#define TCLK_EMMC   125
#define ACLK_GMAC0  180
#define PCLK_GMAC0  181
#define ACLK_GMAC1  195
#define PCLK_GMAC1  196
#define PCLK_CAN0   320
#define CLK_CAN0    321
#define PCLK_CAN1   322
#define CLK_CAN1    323
#define PCLK_CAN2   324
#define CLK_CAN2    325

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RK3568_CRU_H_ */
