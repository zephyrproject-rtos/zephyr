/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_AMLOGIC_PINCTRL_COMMON_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_AMLOGIC_PINCTRL_COMMON_H_

#include <zephyr/dt-bindings/dt-util.h>

/*
 * Shared Amlogic pinctrl dt-bindings: bank ids, global pin encoding and
 * pin configuration layout.
 */

/* Global bank ids; each SoC devicetree uses a subset of this namespace. */

/* Normal PIN bank */
#define AMLOGIC_GPIO_A 0U
#define AMLOGIC_GPIO_B 1U
#define AMLOGIC_GPIO_C 2U
#define AMLOGIC_GPIO_D 3U
#define AMLOGIC_GPIO_E 4U
#define AMLOGIC_GPIO_F 5U
#define AMLOGIC_GPIO_G 6U
#define AMLOGIC_GPIO_H 7U
#define AMLOGIC_GPIO_I 8U
#define AMLOGIC_GPIO_J 9U
#define AMLOGIC_GPIO_K 10U
#define AMLOGIC_GPIO_L 11U
#define AMLOGIC_GPIO_M 12U
#define AMLOGIC_GPIO_N 13U
#define AMLOGIC_GPIO_O 14U
#define AMLOGIC_GPIO_P 15U
#define AMLOGIC_GPIO_Q 16U
#define AMLOGIC_GPIO_R 17U
#define AMLOGIC_GPIO_S 18U
#define AMLOGIC_GPIO_T 19U
#define AMLOGIC_GPIO_U 20U
#define AMLOGIC_GPIO_V 21U
#define AMLOGIC_GPIO_W 22U
#define AMLOGIC_GPIO_X 23U
#define AMLOGIC_GPIO_Y 24U
#define AMLOGIC_GPIO_Z 25U

/* Special PIN bank */
#define AMLOGIC_GPIO_DV     26U
#define AMLOGIC_GPIO_AO     27U
#define AMLOGIC_GPIO_CC     28U
#define AMLOGIC_GPIO_TEST_N 29U
#define AMLOGIC_GPIO_ANALOG 30U

/* Amlogic-specific banks, above the global range. */
#define AMLOGIC_GPIO_MCLK 31U
#define AMLOGIC_GPIO_ADC  32U
#define AMLOGIC_GPIO_DSI  33U

/* Global pin number: bank id in bits [15:8], pin offset in bits [7:0]. */
#define AMLOGIC_PIN_BANK_MASK   GENMASK(15, 8)
#define AMLOGIC_PIN_OFFSET_MASK GENMASK(7, 0)
#define AMLOGIC_PIN(bank, pin)                                                                     \
	(FIELD_PREP(AMLOGIC_PIN_BANK_MASK, (bank)) | FIELD_PREP(AMLOGIC_PIN_OFFSET_MASK, (pin)))

/*
 * Encoded pinctrl configuration consumed by the generic driver:
 *   [15:0]  global pin number
 *   [19:16] alternate function
 *   [22:20] bias request
 *   [25:23] drive strength level + 1 (0 encodes "keep current setting")
 *   [31:26] reserved, must be zero
 */
#define AMLOGIC_PIN_CFG_PIN_MASK   GENMASK(15, 0)
#define AMLOGIC_PIN_CFG_FUNC_MASK  GENMASK(19, 16)
#define AMLOGIC_PIN_CFG_BIAS_SHIFT 20U
#define AMLOGIC_PIN_CFG_BIAS_MASK  GENMASK(22, 20)
#define AMLOGIC_PIN_CFG_DRV_MASK   GENMASK(25, 23)

/* Produced by AML_PINMUX() for out-of-range arguments; rejected by the decoder. */
#define AMLOGIC_PIN_CFG_INVALID 0xFFFFFFFFU

/* Mask of the defined fields; bits above bit 25 are reserved. */
#define AMLOGIC_PIN_CFG_VALID_MASK GENMASK(25, 0)

/*
 * Pack bank, offset and mode into the configuration layout. Out-of-range
 * arguments (including negative values) encode AMLOGIC_PIN_CFG_INVALID,
 * which pinctrl_configure_pins() rejects with -EINVAL.
 */
#define AML_PINMUX(bank, offset, mode)                                                             \
	((((bank) > 0xFFU) || ((offset) > 0xFFU) || ((mode) > 0xFU))                               \
		 ? AMLOGIC_PIN_CFG_INVALID                                                         \
		 : (FIELD_PREP(AMLOGIC_PIN_CFG_PIN_MASK, AMLOGIC_PIN(bank, offset)) |              \
		    FIELD_PREP(AMLOGIC_PIN_CFG_FUNC_MASK, mode)))

/*
 * Encoded bias bits; shifting right by AMLOGIC_PIN_CFG_BIAS_SHIFT gives the
 * decoder flags.
 */
#define AMLOGIC_PIN_CFG_BIAS_DISABLE   BIT(AMLOGIC_PIN_CFG_BIAS_SHIFT)
#define AMLOGIC_PIN_CFG_BIAS_PULL_UP   BIT(AMLOGIC_PIN_CFG_BIAS_SHIFT + 1U)
#define AMLOGIC_PIN_CFG_BIAS_PULL_DOWN BIT(AMLOGIC_PIN_CFG_BIAS_SHIFT + 2U)

/*
 * Drive strength level from a drive-strength-microamp request: level 0 =
 * 500 uA, 1 = 2500 uA, 2 = 3000 uA, 3 = 4000 uA. Requests <= 500 select
 * level 0, otherwise round up; > 4000 clamps to level 3. A 0 uA request
 * therefore selects level 0 (500 uA); a drv field of 0 in the encoded
 * configuration means "keep current" instead.
 */
#define AMLOGIC_DRV_LEVEL_FROM_UA(ua)                                                              \
	(((ua) <= 500U) ? 0U : ((ua) <= 2500U) ? 1U : ((ua) <= 3000U) ? 2U : 3U)

/*
 * Valid levels are 0..3 (encoded 1..4). A level above 3 encodes 7, which the
 * decoder rejects with -EINVAL instead of wrapping to 0 ("keep current").
 */
#define AMLOGIC_DRV_LEVEL_MAX               3U
#define AMLOGIC_PIN_CFG_DRV_ENCODED_MAX     (AMLOGIC_DRV_LEVEL_MAX + 1U)
#define AMLOGIC_PIN_CFG_DRV_ENCODED_INVALID BIT_MASK(3)
#define AMLOGIC_PIN_CFG_DRV(level)                                                                 \
	FIELD_PREP(AMLOGIC_PIN_CFG_DRV_MASK,                                                       \
		   (((level) <= AMLOGIC_DRV_LEVEL_MAX) ? ((level) + 1U)                            \
						       : AMLOGIC_PIN_CFG_DRV_ENCODED_INVALID))

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_AMLOGIC_PINCTRL_COMMON_H_ */
