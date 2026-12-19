/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 *
 * RK3588 CRU reset identifiers: SOFTRST_CON register index * 16 + bit. The index counts
 * 32-bit registers from the CRU SOFTRST_CON0, so the PMU1CRU ones, 0x30000 above it,
 * start at index 0xc000.
 *
 * These identifiers encode the register and bit the driver writes. They are not
 * sequential enumeration values, so the numbering of another CRU reset binding
 * cannot be reused for this one.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_RESET_RK3588_CRU_RESET_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_RESET_RK3588_CRU_RESET_H_

#define SRST_P_I2C1 168 /* SOFTRST_CON10 bit 8 */
#define SRST_P_I2C2 169
#define SRST_P_I2C3 170
#define SRST_P_I2C4 171
#define SRST_P_I2C5 172
#define SRST_P_I2C6 173
#define SRST_P_I2C7 174
#define SRST_P_I2C8 175
#define SRST_I2C1   176 /* SOFTRST_CON11 bit 0 */
#define SRST_I2C2   177
#define SRST_I2C3   178
#define SRST_I2C4   179
#define SRST_I2C5   180
#define SRST_I2C6   181
#define SRST_I2C7   182
#define SRST_I2C8   183

#define SRST_P_SARADC 190 /* SOFTRST_CON11 bit 14 */

#define SRST_P_UART1 194 /* SOFTRST_CON12 bit 2 */
#define SRST_P_UART2 195
#define SRST_P_UART3 196
#define SRST_P_UART4 197
#define SRST_P_UART5 198
#define SRST_P_UART6 199
#define SRST_P_UART7 200
#define SRST_P_UART8 201
#define SRST_P_UART9 202
#define SRST_S_UART1 205 /* SOFTRST_CON12 bit 13 */
#define SRST_S_UART2 208 /* SOFTRST_CON13 bit 0 */
#define SRST_S_UART3 211
#define SRST_S_UART4 214
#define SRST_S_UART5 217
#define SRST_S_UART6 220
#define SRST_S_UART7 223
#define SRST_S_UART8 226 /* SOFTRST_CON14 bit 2 */
#define SRST_S_UART9 229

#define SRST_P_SPI0  230
#define SRST_P_SPI1  231
#define SRST_P_SPI2  232
#define SRST_P_SPI3  233
#define SRST_P_SPI4  234
#define SRST_SPI0    235
#define SRST_SPI1    236
#define SRST_SPI2    237
#define SRST_SPI3    238
#define SRST_SPI4    239

#define SRST_P_WDT0 240 /* SOFTRST_CON15 bit 0 */
#define SRST_T_WDT0 241

#define SRST_P_PWM1 243 /* SOFTRST_CON15 bit 3 */
#define SRST_PWM1   244
#define SRST_P_PWM2 246
#define SRST_PWM2   247
#define SRST_P_PWM3 249
#define SRST_PWM3   250

#define SRST_P_BUSTIMER0 252 /* SOFTRST_CON15 bit 12 */
#define SRST_P_BUSTIMER1 253
#define SRST_BUSTIMER0   255 /* SOFTRST_CON15 bit 15 */
#define SRST_BUSTIMER1   256 /* SOFTRST_CON16 bit 0 */
#define SRST_BUSTIMER2   257
#define SRST_BUSTIMER3   258
#define SRST_BUSTIMER4   259
#define SRST_BUSTIMER5   260
#define SRST_BUSTIMER6   261
#define SRST_BUSTIMER7   262
#define SRST_BUSTIMER8   263
#define SRST_BUSTIMER9   264
#define SRST_BUSTIMER10  265
#define SRST_BUSTIMER11  266

#define SRST_H_EMMC  500
#define SRST_A_EMMC  501
#define SRST_C_EMMC  502
#define SRST_B_EMMC  503
#define SRST_T_EMMC  504
#define SRST_A_GMAC0 522
#define SRST_A_GMAC1 523

/* USB 3.0 OTG0 controller and its USB 2.0 PHY */
#define SRST_A_USB3OTG0          676
#define SRST_P_USB2PHY_U3_0_GRF0 1160
#define SRST_OTGPHY_U3_0         786503 /* PMU1CRU SOFTRST_CON04 bit 7 */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_RESET_RK3588_CRU_RESET_H_ */
