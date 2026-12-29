/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Shared Amlogic PADCTRL pin field primitives: mux, bias and drive.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

#include <amlogic_padctrl_internal.h>

/* Validate the mux field of a pin and write func when write is true. */
static int aml_padctrl_mux_apply(uint16_t pin, uint8_t func, bool write)
{
	const struct aml_padctrl_bank *bank;
	uintptr_t address;
	uint32_t bit;
	uint32_t shift;
	uint32_t mask;
	uint8_t offset;
	int ret;

	if (func > 0xfU) {
		return -EINVAL;
	}

	ret = aml_padctrl_mux_lookup(pin, &bank, &offset);
	if (ret != 0) {
		return ret;
	}

	if (bank->mux_size == 0U) {
		/* No mux register: function 0 is a no-op, others unsupported. */
		return (func == 0U) ? 0 : -ENOTSUP;
	}

	/*
	 * 4-bit field per pin, relative to the group pin base. Bounds-check
	 * against the mux region so an inconsistent devicetree cannot write
	 * past it.
	 */
	bit = (uint32_t)bank->mux_shift + (uint32_t)(offset - bank->pin_base) * 4U;
	if (bit + 4U > (uint32_t)bank->mux_size * 8U) {
		return -EINVAL;
	}

	if (!write) {
		return 0;
	}

	address = aml_padctrl_field_address(bank->mux_base, bit, &shift);
	mask = (uint32_t)GENMASK(shift + 3U, shift);
	aml_padctrl_update(address, mask, (uint32_t)FIELD_PREP(mask, func));

	return 0;
}

int aml_padctrl_pinmux_set(uint16_t pin, uint8_t func)
{
	return aml_padctrl_mux_apply(pin, func, true);
}

int aml_padctrl_pinmux_gpio(uint16_t pin)
{
	return aml_padctrl_pinmux_set(pin, 0U);
}

int aml_padctrl_pin_validate(uint16_t pin, uint8_t func, bool need_pad)
{
	const struct aml_padctrl_bank *bank;
	uint8_t offset;
	int ret;

	ret = aml_padctrl_mux_apply(pin, func, false);
	if (ret != 0) {
		return ret;
	}

	if (!need_pad) {
		return 0;
	}

	return aml_padctrl_pad_lookup(pin, &bank, &offset);
}

int aml_padctrl_pin_bias_set(uint16_t pin, enum aml_padctrl_bias bias)
{
	const struct aml_padctrl_bank *bank;
	uintptr_t dir_address;
	uintptr_t enable_address;
	uint32_t dir_shift;
	uint32_t enable_shift;
	uint8_t offset;
	int ret;

	ret = aml_padctrl_pad_lookup(pin, &bank, &offset);
	if (ret != 0) {
		return ret;
	}

	/* Pull fields are indexed by the bank-local pin of the whole bank. */
	enable_address = aml_padctrl_field_address(
		bank->gpio_base, AMLOGIC_GPIO_REG_PULLEN_WORD * 32U + (uint32_t)offset,
		&enable_shift);

	switch (bias) {
	case AMLOGIC_PADCTRL_BIAS_DISABLE:
		/* Keep the direction bit; it is rewritten before pull enable. */
		aml_padctrl_update(enable_address, BIT(enable_shift), 0U);
		return 0;
	case AMLOGIC_PADCTRL_BIAS_PULL_UP:
	case AMLOGIC_PADCTRL_BIAS_PULL_DOWN:
		break;
	default:
		return -EINVAL;
	}

	/*
	 * Write direction first (1 = pull-up), then enable pull; both writes
	 * share one lock to avoid a partial configuration from another context.
	 */
	dir_address = aml_padctrl_field_address(
		bank->gpio_base, AMLOGIC_GPIO_REG_PULL_WORD * 32U + (uint32_t)offset, &dir_shift);
	aml_padctrl_update_pair(dir_address, BIT(dir_shift),
				bias == AMLOGIC_PADCTRL_BIAS_PULL_DOWN ? 0U : BIT(dir_shift),
				enable_address, BIT(enable_shift), BIT(enable_shift));

	return 0;
}

int aml_padctrl_pin_drive_set(uint16_t pin, uint8_t strength)
{
	const struct aml_padctrl_bank *bank;
	uintptr_t address;
	uint32_t shift;
	uint32_t mask;
	uint8_t offset;
	int ret;

	if (strength > AMLOGIC_DRV_LEVEL_MAX) {
		return -EINVAL;
	}

	ret = aml_padctrl_pad_lookup(pin, &bank, &offset);
	if (ret != 0) {
		return ret;
	}

	/*
	 * 2-bit field per pin at amlogic,ds-word; even bit offset means it
	 * never crosses a word boundary.
	 */
	address = aml_padctrl_field_address(bank->gpio_base,
					    bank->ds_word * 32U + (uint32_t)offset * 2U, &shift);
	mask = (uint32_t)GENMASK(shift + 1U, shift);
	aml_padctrl_update(address, mask, (uint32_t)FIELD_PREP(mask, strength));

	return 0;
}
