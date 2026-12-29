/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_AMLOGIC_COMMON_AMLOGIC_PADCTRL_H_
#define ZEPHYR_SOC_AMLOGIC_COMMON_AMLOGIC_PADCTRL_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/dt-bindings/pinctrl/amlogic-pinctrl-common.h>

/*
 * Shared Amlogic PADCTRL access: padctrl.c holds the bank layout and raw
 * register access, padctrl_pin.c the pinmux/bias/drive primitives.
 */

/* Bias request, independent of the GPIO and pinctrl API encodings. */
enum aml_padctrl_bias {
	AMLOGIC_PADCTRL_BIAS_DISABLE = 0,
	AMLOGIC_PADCTRL_BIAS_PULL_UP,
	AMLOGIC_PADCTRL_BIAS_PULL_DOWN,
};

/*
 * Per-pin register word offsets in the "gpio" region, one bit per pin:
 * input, output, output enable (active low), pull enable, pull direction
 * (1 = pull up). Drive strength uses 2 bits per pin at amlogic,ds-word.
 */
#define AMLOGIC_GPIO_REG_IN_WORD     0U
#define AMLOGIC_GPIO_REG_OUT_WORD    1U
#define AMLOGIC_GPIO_REG_OEN_WORD    2U
#define AMLOGIC_GPIO_REG_PULLEN_WORD 3U
#define AMLOGIC_GPIO_REG_PULL_WORD   4U

/* Byte offsets of the same registers. */
#define AMLOGIC_GPIO_REG_IN_OFFSET  (AMLOGIC_GPIO_REG_IN_WORD * 4U)
#define AMLOGIC_GPIO_REG_OUT_OFFSET (AMLOGIC_GPIO_REG_OUT_WORD * 4U)
#define AMLOGIC_GPIO_REG_OEN_OFFSET (AMLOGIC_GPIO_REG_OEN_WORD * 4U)

/*
 * Raw register access. Pull enable and pull direction must only be changed
 * through aml_padctrl_pin_bias_set(), which writes the direction first.
 */
uint32_t aml_padctrl_read(uintptr_t address);
void aml_padctrl_update(uintptr_t address, uint32_t mask, uint32_t value);
void aml_padctrl_update_xor(uintptr_t address, uint32_t mask);

/* Pin-addressed helpers built on the bank layout. */
int aml_padctrl_pinmux_set(uint16_t pin, uint8_t func);
int aml_padctrl_pinmux_gpio(uint16_t pin);

/*
 * Check that a pin/function can be resolved without writing registers; when
 * need_pad is true, also require a group with a gpio region.
 */
int aml_padctrl_pin_validate(uint16_t pin, uint8_t func, bool need_pad);
int aml_padctrl_pin_bias_set(uint16_t pin, enum aml_padctrl_bias bias);
int aml_padctrl_pin_drive_set(uint16_t pin, uint8_t strength);

static inline uint16_t aml_padctrl_global_pin(uint8_t bank_id, uint8_t pin)
{
	return (uint16_t)AMLOGIC_PIN(bank_id, pin);
}

#endif /* ZEPHYR_SOC_AMLOGIC_COMMON_AMLOGIC_PADCTRL_H_ */
