/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Zifeng Su
 * SPDX-License-Identifier: Apache-2.0
 *
 * RK3568 PMUCRU and CRU reset identifiers: SOFTRST_CON register index * 16 + bit.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_RESET_RK3568_CRU_RESET_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_RESET_RK3568_CRU_RESET_H_

/* PMUCRU soft-reset identifiers (PMU_SOFTRST_CON0 at offset 0x200) */
#define SRST_P_I2C0  3
#define SRST_I2C0    4
#define SRST_P_UART0 5
#define SRST_S_UART0 6
#define SRST_P_PWM0  7
#define SRST_PWM0    8
#define SRST_P_GPIO0 9
#define SRST_GPIO0   10

/* CRU soft-reset identifiers (SOFTRST_CON0 at offset 0x400) */
#define SRST_P_GPIO1  346
#define SRST_GPIO1    347
#define SRST_P_GPIO2  348
#define SRST_GPIO2    349
#define SRST_P_GPIO3  350
#define SRST_GPIO3    351
#define SRST_P_GPIO4  352
#define SRST_GPIO4    353
#define SRST_P_I2C1   354
#define SRST_I2C1     355
#define SRST_P_I2C2   356
#define SRST_I2C2     357
#define SRST_P_I2C3   358
#define SRST_I2C3     359
#define SRST_P_I2C4   360
#define SRST_I2C4     361
#define SRST_P_I2C5   362
#define SRST_I2C5     363
#define SRST_P_SPI0   374
#define SRST_SPI0     375
#define SRST_P_SPI1   376
#define SRST_SPI1     377
#define SRST_P_SPI2   378
#define SRST_SPI2     379
#define SRST_P_SPI3   380
#define SRST_SPI3     381
#define SRST_P_PWM1   368
#define SRST_PWM1     369
#define SRST_P_PWM2   370
#define SRST_PWM2     371
#define SRST_P_PWM3   372
#define SRST_PWM3     373
#define SRST_P_UART1  394
#define SRST_S_UART1  395
#define SRST_P_UART2  400
#define SRST_S_UART2  401
#define SRST_P_UART3  402
#define SRST_S_UART3  403
#define SRST_P_UART4  404
#define SRST_S_UART4  405
#define SRST_P_UART5  406
#define SRST_S_UART5  407
#define SRST_P_UART6  408
#define SRST_S_UART6  409
#define SRST_P_UART7  410
#define SRST_S_UART7  411
#define SRST_P_UART8  412
#define SRST_S_UART8  413
#define SRST_P_UART9  414
#define SRST_S_UART9  415
#define SRST_P_SARADC 384
#define SRST_P_TSADC  385
#define SRST_TSADC    386
#define SRST_P_WDT_NS 421
#define SRST_T_WDT_NS 422
#define SRST_P_TIMER  387
#define SRST_TIMER0   388
#define SRST_TIMER1   389
#define SRST_TIMER2   390
#define SRST_TIMER3   391
#define SRST_TIMER4   392
#define SRST_TIMER5   393
#define SRST_H_SDMMC0 211
#define SRST_H_SDMMC1 213
#define SRST_H_SDMMC2 234
#define SRST_A_EMMC   117
#define SRST_H_EMMC   118
#define SRST_B_EMMC   119
#define SRST_C_EMMC   120
#define SRST_T_EMMC   121
#define SRST_A_GMAC0  215
#define SRST_A_GMAC1  236
#define SRST_P_CAN0   340
#define SRST_CAN0     341
#define SRST_P_CAN1   342
#define SRST_CAN1     343
#define SRST_P_CAN2   344
#define SRST_CAN2     345

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_RESET_RK3568_CRU_RESET_H_ */
