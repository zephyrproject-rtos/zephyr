/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree specifiers for the TI AM261x CONTROLSS INTXBAR
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_MUX_TI_AM261X_INT_XBAR_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_MUX_TI_AM261X_INT_XBAR_H_

#include <zephyr/dt-bindings/dt-util.h>

/**
 * @name INTXBAR source groups
 * @{
 */
#define AM261X_INTXBAR_GROUP_ADC 2 /**< ADC0 to ADC2 interrupts */
/** @} */

/**
 * @name INTXBAR group 2 sources, ADC interrupts
 * Values are the bits of the group register, to be ORed together.
 * @{
 */
#define AM261X_INTXBAR_ADC0_INT1   BIT(0)  /**< ADC0 interrupt 1 */
#define AM261X_INTXBAR_ADC0_INT2   BIT(1)  /**< ADC0 interrupt 2 */
#define AM261X_INTXBAR_ADC0_INT3   BIT(2)  /**< ADC0 interrupt 3 */
#define AM261X_INTXBAR_ADC0_INT4   BIT(3)  /**< ADC0 interrupt 4 */
#define AM261X_INTXBAR_ADC0_EVTINT BIT(4)  /**< ADC0 event interrupt */
#define AM261X_INTXBAR_ADC1_INT1   BIT(5)  /**< ADC1 interrupt 1 */
#define AM261X_INTXBAR_ADC1_INT2   BIT(6)  /**< ADC1 interrupt 2 */
#define AM261X_INTXBAR_ADC1_INT3   BIT(7)  /**< ADC1 interrupt 3 */
#define AM261X_INTXBAR_ADC1_INT4   BIT(8)  /**< ADC1 interrupt 4 */
#define AM261X_INTXBAR_ADC1_EVTINT BIT(9)  /**< ADC1 event interrupt */
#define AM261X_INTXBAR_ADC2_INT1   BIT(10) /**< ADC2 interrupt 1 */
#define AM261X_INTXBAR_ADC2_INT2   BIT(11) /**< ADC2 interrupt 2 */
#define AM261X_INTXBAR_ADC2_INT3   BIT(12) /**< ADC2 interrupt 3 */
#define AM261X_INTXBAR_ADC2_INT4   BIT(13) /**< ADC2 interrupt 4 */
#define AM261X_INTXBAR_ADC2_EVTINT BIT(14) /**< ADC2 event interrupt */
/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_MUX_TI_AM261X_INT_XBAR_H_ */
