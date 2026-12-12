/*
 * Copyright (c) 2017 Linaro Limited
 * Copyright (c) 2026 Witekio
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_STM32MP1_CLOCK_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_STM32MP1_CLOCK_H_

#include <zephyr/dt-bindings/clock/stm32_common_clocks.h>
#include <zephyr/dt-bindings/dt-util.h>

/** @cond INTERNAL_HIDDEN */

/* Fixed clocks */
#define STM32_SRC_HSE		(STM32_SRC_LSI + 1)
#define STM32_SRC_HSI		(STM32_SRC_HSE + 1)
#define STM32_SRC_CSI		(STM32_SRC_HSI + 1)
/* PLL outputs */
#define STM32_SRC_PLL4_P	(STM32_SRC_CSI + 1)
/* Subsystem clocks */
#define STM32_SRC_MPU		(STM32_SRC_PLL4_P + 1)
#define STM32_SRC_AXI		(STM32_SRC_MPU + 1)
#define STM32_SRC_MCU		(STM32_SRC_AXI + 1)

/* clock bus references */
#define STM32_CLOCK_BUS_AHB1    0
#define STM32_CLOCK_BUS_AHB2    1
#define STM32_CLOCK_BUS_APB1    2
#define STM32_CLOCK_BUS_APB2    3
#define STM32_CLOCK_BUS_IOP     4
#define STM32_CLOCK_BUS_AHB3    5
#define STM32_CLOCK_BUS_AHB4    6
#define STM32_CLOCK_BUS_AHB5    7
#define STM32_CLOCK_BUS_AHB6    8
#define STM32_CLOCK_BUS_APB3    9
#define STM32_CLOCK_BUS_APB4    10
#define STM32_CLOCK_BUS_APB5    11
#define STM32_CLOCK_BUS_AXI     12
#define STM32_CLOCK_BUS_MLAHB   13

/* RCC_MCOxCFGR register offsets */
#define MCO1CFGR_REG		0x800
#define MCO2CFGR_REG		0x804

/* MCOxCFGR devices */
#define MCO1_SEL(val)		STM32_DT_CLOCK_SELECT((val), 2, 0, MCO1CFGR_REG)
#define MCO1_PRE(val)		STM32_DT_CLOCK_SELECT((val), 7, 4, MCO1CFGR_REG)
#define MCO2_SEL(val)		STM32_DT_CLOCK_SELECT((val), 2, 0, MCO2CFGR_REG)
#define MCO2_PRE(val)		STM32_DT_CLOCK_SELECT((val), 7, 4, MCO2CFGR_REG)

#define MCOX_ON			BIT(12)

/* MCO1 source */
#define MCO1_SEL_HSI		0
#define MCO1_SEL_HSE		1
#define MCO1_SEL_CSI		2
#define MCO1_SEL_LSI		3
#define MCO1_SEL_LSE		4

/* MCO2 source */
#define MCO2_SEL_MPU		0
#define MCO2_SEL_AXI		1
#define MCO2_SEL_MCU		2
#define MCO2_SEL_PLL4		3
#define MCO2_SEL_HSE		4
#define MCO2_SEL_HSI		5

/* MCO prescaler: division factor */
#define MCO_PRE_DIV_1		0
#define MCO_PRE_DIV_2		1
#define MCO_PRE_DIV_3		2
#define MCO_PRE_DIV_4		3
#define MCO_PRE_DIV_5		4
#define MCO_PRE_DIV_6		5
#define MCO_PRE_DIV_7		6
#define MCO_PRE_DIV_8		7
#define MCO_PRE_DIV_9		8
#define MCO_PRE_DIV_10		9
#define MCO_PRE_DIV_11		10
#define MCO_PRE_DIV_12		11
#define MCO_PRE_DIV_13		12
#define MCO_PRE_DIV_14		13
#define MCO_PRE_DIV_15		14
#define MCO_PRE_DIV_16		15

/** @endcond */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_STM32MP1_CLOCK_H_ */
