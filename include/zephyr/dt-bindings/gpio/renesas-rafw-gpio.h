/*
 * SPDX-FileCopyrightText: 2026 Renesas Electronics Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_GPIO_RENESAS_RAFW_GPIO_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_GPIO_RENESAS_RAFW_GPIO_H_

/* Bits 8-15 are reserved for SoC-specific GPIO flags. */
#define RA6B1_GPIO_VOLTAGE_POS  8
#define RA6B1_GPIO_VOLTAGE_MASK (3U << RA6B1_GPIO_VOLTAGE_POS)
#define RA6B1_GPIO_VOLTAGE_1P8  (1U << RA6B1_GPIO_VOLTAGE_POS)
#define RA6B1_GPIO_VOLTAGE_V30  (2U << RA6B1_GPIO_VOLTAGE_POS)

#endif
