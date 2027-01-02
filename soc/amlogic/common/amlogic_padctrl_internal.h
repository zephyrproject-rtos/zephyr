/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_AMLOGIC_COMMON_AMLOGIC_PADCTRL_INTERNAL_H_
#define ZEPHYR_SOC_AMLOGIC_COMMON_AMLOGIC_PADCTRL_INTERNAL_H_

#include <stdbool.h>
#include <stdint.h>

#include <amlogic_padctrl.h>

/* Private interface between padctrl.c and padctrl_pin.c. */

/*
 * A pin group from an amlogic,pinctrl child: an amlogic,gpio bank (gpio
 * region plus optional mux region) or an amlogic,pinmux group (mux region
 * only; pull and drive-strength stay in the amlogic,gpio sibling that
 * describes the whole bank). A split-out mux group lets the mux lookup and
 * the pad lookup resolve a pin to different groups.
 */
struct aml_padctrl_bank {
	/* Bank id (AMLOGIC_GPIO_* from amlogic-pinctrl-common.h). */
	uint8_t bank_id;
	/* First bank-local pin and pin count of the group. */
	uint8_t pin_base;
	uint8_t pin_count;
	/* Drive-strength word index from amlogic,ds-word. */
	uint8_t ds_word;
	/* Size of the mux region in bytes, 0 when absent. */
	uint16_t mux_size;
	/* Base of the gpio region; valid when has_gpio is true. */
	uintptr_t gpio_base;
	/* Base of the mux region; valid when mux_size is non-zero. */
	uintptr_t mux_base;
	/* Bit offset of the first mux field in the mux region. */
	uint8_t mux_shift;
	/* True when the group has a gpio region (an amlogic,gpio bank). */
	bool has_gpio;
};

/*
 * Resolve a global pin to the group owning its mux field and return the
 * bank-local pin offset. Picks the smallest matching group with a mux
 * region, falling back to the smallest matching group without one; equal
 * sizes keep the first devicetree child. Returns -EINVAL if none matches.
 */
int aml_padctrl_mux_lookup(uint16_t pin, const struct aml_padctrl_bank **bank, uint8_t *offset);

/*
 * Resolve a global pin to the group owning its bank's gpio region and
 * return the bank-local pin offset; -EINVAL if none (e.g. an amlogic,pinmux group).
 */
int aml_padctrl_pad_lookup(uint16_t pin, const struct aml_padctrl_bank **bank, uint8_t *offset);

/* Address and bit offset of a per-pin field inside a register region. */
static inline uintptr_t aml_padctrl_field_address(uintptr_t base, uint32_t bit, uint32_t *shift)
{
	*shift = bit % 32U;

	return base + (uintptr_t)(bit / 32U) * sizeof(uint32_t);
}

/*
 * Perform two read-modify-write cycles under one lock, in argument order,
 * with the same semantics as aml_padctrl_update().
 */
void aml_padctrl_update_pair(uintptr_t address0, uint32_t mask0, uint32_t value0,
			     uintptr_t address1, uint32_t mask1, uint32_t value1);

#endif /* ZEPHYR_SOC_AMLOGIC_COMMON_AMLOGIC_PADCTRL_INTERNAL_H_ */
