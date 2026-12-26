/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_TI_AM26X_AM261X_CONTROLSS_CTRL_H_
#define ZEPHYR_SOC_TI_AM26X_AM261X_CONTROLSS_CTRL_H_

#include <zephyr/sys/util.h>

/* CONTROLSS_CTRL register offsets from the CONTROLSS_CTRL base */
#define AM26X_CONTROLSS_CTRL_ADC0_CLK_GATE 0x0540U
#define AM26X_CONTROLSS_CTRL_ADC1_CLK_GATE 0x0544U
#define AM26X_CONTROLSS_CTRL_ADC2_CLK_GATE 0x0548U
#define AM26X_CONTROLSS_CTRL_ADC0_RST      0x0B40U
#define AM26X_CONTROLSS_CTRL_ADC1_RST      0x0B44U
#define AM26X_CONTROLSS_CTRL_ADC2_RST      0x0B48U

/* ADCSOCxCLK_GATE: clock gate mask, writing 0 ungates the clock */
#define AM26X_CONTROLSS_CTRL_CLK_GATE_GATED   GENMASK(2, 0)
#define AM26X_CONTROLSS_CTRL_CLK_GATE_RUNNING 0U

/* ADCx_RST: reset mask, write the mask to assert reset and 0 to release it */
#define AM26X_CONTROLSS_CTRL_RST_ASSERT  GENMASK(2, 0)
#define AM26X_CONTROLSS_CTRL_RST_RELEASE 0U

/* Offset of the register of an ADC instance from the ADC0 register */
#define AM26X_CONTROLSS_CTRL_ADC_STEP 0x4U

#endif /* ZEPHYR_SOC_TI_AM26X_AM261X_CONTROLSS_CTRL_H_ */
