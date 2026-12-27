/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RV1106_CRU_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RV1106_CRU_H_

/* Linux rockchip,rv1106-cru clock binding. */
#define PLL_CPLL       2
#define PLL_GPLL       3
#define PCLK_PERI_ROOT 49
#define PCLK_UART0     56
#define PCLK_UART1     58
#define PCLK_UART2     85
#define PCLK_UART3     87
#define PCLK_UART4     89
#define PCLK_UART5     91
#define CLK_50M_SRC    133
#define CLK_100M_SRC   134

#define CLK_UART0_SRC  161
#define CLK_UART0_FRAC 162
#define CLK_UART0      163
#define SCLK_UART0     164
#define CLK_UART1_SRC  165
#define CLK_UART1_FRAC 166
#define CLK_UART1      167
#define SCLK_UART1     168
#define CLK_UART2_SRC  169
#define CLK_UART2_FRAC 170
#define CLK_UART2      171
#define SCLK_UART2     172
#define CLK_UART3_SRC  173
#define CLK_UART3_FRAC 174
#define CLK_UART3      175
#define SCLK_UART3     176
#define CLK_UART4_SRC  177
#define CLK_UART4_FRAC 178
#define CLK_UART4      179
#define SCLK_UART4     180
#define CLK_UART5_SRC  181
#define CLK_UART5_FRAC 182
#define CLK_UART5      183
#define SCLK_UART5     184

/* MCU-only clock ID from the RV1106 HAL gate definitions. */
#define PCLK_INTMUX 0x5019

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_RV1106_CRU_H_ */
