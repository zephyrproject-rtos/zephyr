/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_RESET_QCR373_RESET_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_RESET_QCR373_RESET_H_

/* GLB SWRST_CFG0 reset lines. */
#define QCR373_RESET_WIFI     4
#define QCR373_RESET_BTDM     8
#define QCR373_RESET_ZIGBEE   9
#define QCR373_RESET_BLE2     10
#define QCR373_RESET_ZIGBEE2  11
#define QCR373_RESET_USB      19
#define QCR373_RESET_MIX2     20
#define QCR373_RESET_AUDIO    21
#define QCR373_RESET_SDH      22
#define QCR373_RESET_EMAC     23
#define QCR373_RESET_DMA2     24

/* GLB SWRST_CFG1 reset lines. */
#define QCR373_RESET_GPIP     34
#define QCR373_RESET_SEC_ENG  36
#define QCR373_RESET_DMA      44
#define QCR373_RESET_SDU      45
#define QCR373_RESET_UART0    48
#define QCR373_RESET_UART1    49
#define QCR373_RESET_SPI      50
#define QCR373_RESET_I2C0     51
#define QCR373_RESET_PWM      52
#define QCR373_RESET_TIMER    53
#define QCR373_RESET_IR       54
#define QCR373_RESET_CHECKSUM 55
#define QCR373_RESET_DBI      56
#define QCR373_RESET_I2C1     57
#define QCR373_RESET_I2S      59
#define QCR373_RESET_AUSOLO   60

/* GLB SWRST_CFG2 reset requests. */
#define QCR373_RESET_CHIP     64
#define QCR373_RESET_AP       65
#define QCR373_RESET_SYSTEM   66

/* Wireless GLB NP reset line. */
#define QCR373_RESET_NP       96

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_RESET_QCR373_RESET_H_ */
