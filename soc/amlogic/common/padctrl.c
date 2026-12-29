/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Shared Amlogic PADCTRL bank table, pin lookup and raw register access.
 * Pin field programming is in padctrl_pin.c.
 */

#define DT_DRV_COMPAT amlogic_pinctrl

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <amlogic_padctrl_internal.h>

LOG_MODULE_REGISTER(aml_padctrl, CONFIG_AMLOGIC_PADCTRL_LOG_LEVEL);

/* amlogic,ds-word of a pin controller node. */
#define AMLOGIC_PADCTRL_DS_WORD(node_id) DT_PROP(node_id, amlogic_ds_word)

/* amlogic,mux-shift of a bank/group node; 0 when absent. */
#define AMLOGIC_PADCTRL_MUX_SHIFT(node_id) DT_PROP_OR(node_id, amlogic_mux_shift, 0)

/*
 * Bank table entries. An amlogic,gpio entry covers the whole bank from
 * bank-local pin 0; its bank id is encoded in the gpio-ranges pinctrl-base
 * cell as bank id << 8. An amlogic,pinmux entry provides the mux region for
 * a subset of a bank's pins; pull and drive-strength stay in the amlogic,gpio
 * bank entry. DT_FOREACH_CHILD() emits no separators, so each entry ends
 * with a comma.
 */
#define AMLOGIC_PADCTRL_GPIO_BANK_ENTRY(node_id)                                                   \
	{                                                                                          \
		.bank_id =                                                                         \
			(uint8_t)FIELD_GET(AMLOGIC_PIN_BANK_MASK,                                  \
					   DT_PHA_BY_IDX(node_id, gpio_ranges, 0, pinctrl_base)),  \
		.pin_base = 0U,                                                                    \
		.pin_count = (uint8_t)DT_PHA_BY_IDX(node_id, gpio_ranges, 0, count),               \
		.ds_word = (uint8_t)AMLOGIC_PADCTRL_DS_WORD(DT_PARENT(node_id)),                   \
		.mux_size = (uint16_t)DT_REG_SIZE_BY_NAME_OR(node_id, mux, 0U),                    \
		.gpio_base = DT_REG_ADDR_BY_NAME(node_id, gpio),                                   \
		.mux_base = DT_REG_ADDR_BY_NAME_OR(node_id, mux, 0),                               \
		.mux_shift = AMLOGIC_PADCTRL_MUX_SHIFT(node_id),                                   \
		.has_gpio = true,                                                                  \
	},

#define AMLOGIC_PADCTRL_MUX_BANK_ENTRY(node_id)                                                    \
	{                                                                                          \
		.bank_id = (uint8_t)DT_PROP(node_id, amlogic_bank_id),                             \
		.pin_base = (uint8_t)DT_PROP(node_id, amlogic_pin_base),                           \
		.pin_count = (uint8_t)DT_PROP(node_id, amlogic_pin_count),                         \
		.ds_word = (uint8_t)AMLOGIC_PADCTRL_DS_WORD(DT_PARENT(node_id)),                   \
		.mux_size = (uint16_t)DT_REG_SIZE_BY_NAME(node_id, mux),                           \
		.gpio_base = 0,                                                                    \
		.mux_base = DT_REG_ADDR_BY_NAME(node_id, mux),                                     \
		.mux_shift = AMLOGIC_PADCTRL_MUX_SHIFT(node_id),                                   \
		.has_gpio = false,                                                                 \
	},

#define AMLOGIC_PADCTRL_BANK_OR_NOTHING(node_id)                                                   \
	COND_CODE_1(DT_NODE_HAS_COMPAT(node_id, amlogic_gpio), \
		    (AMLOGIC_PADCTRL_GPIO_BANK_ENTRY(node_id)), \
		    (COND_CODE_1( \
			     DT_NODE_HAS_COMPAT(node_id, amlogic_pinmux), \
			     (AMLOGIC_PADCTRL_MUX_BANK_ENTRY(node_id)), ())))

#define AMLOGIC_PADCTRL_INST_BANKS(inst)                                                           \
	DT_FOREACH_CHILD(DT_DRV_INST(inst), AMLOGIC_PADCTRL_BANK_OR_NOTHING)

static const struct aml_padctrl_bank aml_padctrl_banks[] = {
	DT_INST_FOREACH_STATUS_OKAY(AMLOGIC_PADCTRL_INST_BANKS)};

BUILD_ASSERT(ARRAY_SIZE(aml_padctrl_banks) > 0,
	     "The pin controller needs at least one PADCTRL bank child");

/*
 * Build-time checks:
 * - amlogic,gpio: one gpio-ranges entry, count == ngpios, pinctrl-base ==
 *   bank id << 8, gpio-base == 0; gpio region covers the fixed per-pin
 *   words and drive-strength fields; mux region optional but must be named
 *   "mux" when present.
 * - amlogic,pinmux: explicit bank id, pin base and pin count; mux
 *   region required and covers the split-out mux fields.
 * - amlogic,mux-shift must be 4-bit aligned inside the first mux word.
 * The amlogic,gpio mux window is only checked for a minimum size here;
 * padctrl_pin.c bounds-checks the mux bit offset at run time.
 */

/*
 * Input, output, output-enable, pull-enable and pull-direction words use
 * one bit per pin, so a bank has at most 32 pins. Drive strength uses
 * 2 bits per pin and spans up to two words.
 */
#define AMLOGIC_PADCTRL_BANK_MAX_PINS            32U
/* "gpio" words covering the fixed per-pin fields (words 0..4). */
#define AMLOGIC_PADCTRL_PER_PIN_WORDS            (AMLOGIC_GPIO_REG_PULL_WORD + 1U)
/* "gpio" words up to the end of the drive-strength fields. */
#define AMLOGIC_PADCTRL_DS_WORDS(ds_word, count) ((ds_word) + (((count) * 2U + 31U) / 32U))

/*
 * Mux fields are 4 bits wide with a 4-bit pin stride, so a 4-bit aligned
 * shift stays within one 32-bit word. Keep mux-shift inside the first word.
 */
#define AMLOGIC_PADCTRL_MUX_SHIFT_CHECKS(node_id)                                                  \
	BUILD_ASSERT(AMLOGIC_PADCTRL_MUX_SHIFT(node_id) >= 0 &&                                    \
			     AMLOGIC_PADCTRL_MUX_SHIFT(node_id) < 32 &&                            \
			     (AMLOGIC_PADCTRL_MUX_SHIFT(node_id) % 4) == 0,                        \
		     "mux shift must be 4-bit aligned within the first mux word")

#define AMLOGIC_PADCTRL_GPIO_BANK_CHECKS(node_id)                                                  \
	BUILD_ASSERT(DT_PROP_LEN(node_id, gpio_ranges) == 1U,                                      \
		     "gpio-ranges must contain a single entry");                                   \
	BUILD_ASSERT(DT_PHA_BY_IDX(node_id, gpio_ranges, 0, count) > 0U,                           \
		     "bank pin count out of range");                                               \
	BUILD_ASSERT(DT_PROP(node_id, ngpios) == DT_PHA_BY_IDX(node_id, gpio_ranges, 0, count),    \
		     "ngpios must match the gpio-ranges pin count");                               \
	BUILD_ASSERT((DT_PHA_BY_IDX(node_id, gpio_ranges, 0, pinctrl_base) & ~BIT_MASK(16)) == 0U, \
		     "bank id out of range");                                                      \
	BUILD_ASSERT((DT_PHA_BY_IDX(node_id, gpio_ranges, 0, pinctrl_base) &                       \
		      AMLOGIC_PIN_OFFSET_MASK) == 0U,                                              \
		     "pinctrl-base must be bank id << 8");                                         \
	BUILD_ASSERT(DT_PHA_BY_IDX(node_id, gpio_ranges, 0, gpio_base) == 0U,                      \
		     "gpio-ranges gpio-base must be 0");                                           \
	BUILD_ASSERT(DT_PHA_BY_IDX(node_id, gpio_ranges, 0, count) <=                              \
			     AMLOGIC_PADCTRL_BANK_MAX_PINS,                                        \
		     "bank pin count too large");                                                  \
	BUILD_ASSERT(DT_REG_HAS_NAME(node_id, gpio), "GPIO bank is missing the gpio reg region");  \
	BUILD_ASSERT(DT_NUM_REGS(node_id) == 1U || DT_REG_HAS_NAME(node_id, mux),                  \
		     "reg-names must contain mux for the second reg entry");                       \
	BUILD_ASSERT(DT_REG_SIZE_BY_NAME(node_id, gpio) >=                                         \
			     MAX(AMLOGIC_PADCTRL_DS_WORDS(                                         \
					 AMLOGIC_PADCTRL_DS_WORD(DT_PARENT(node_id)),              \
					 DT_PHA_BY_IDX(node_id, gpio_ranges, 0, count)),           \
				 AMLOGIC_PADCTRL_PER_PIN_WORDS) *                                  \
				     4U,                                                           \
		     "gpio window does not cover the pull and drive-strength registers");          \
	BUILD_ASSERT(DT_REG_SIZE_BY_NAME_OR(node_id, mux, 0U) == 0U ||                             \
			     DT_REG_SIZE_BY_NAME_OR(node_id, mux, 0U) >= 4U,                       \
		     "mux window is empty");                                                       \
	AMLOGIC_PADCTRL_MUX_SHIFT_CHECKS(node_id)

#define AMLOGIC_PADCTRL_MUX_BANK_CHECKS(node_id)                                                   \
	BUILD_ASSERT(DT_PROP(node_id, amlogic_pin_count) > 0U, "bank pin count out of range");     \
	BUILD_ASSERT(DT_PROP(node_id, amlogic_pin_count) <= AMLOGIC_PADCTRL_BANK_MAX_PINS,         \
		     "bank pin count too large");                                                  \
	BUILD_ASSERT(DT_PROP(node_id, amlogic_bank_id) <= 0xffU, "bank id out of range");          \
	BUILD_ASSERT(DT_PROP(node_id, amlogic_pin_base) >= 0 &&                                    \
			     DT_PROP(node_id, amlogic_pin_base) +                                  \
					     DT_PROP(node_id, amlogic_pin_count) <=                \
				     AMLOGIC_PADCTRL_BANK_MAX_PINS,                                \
		     "pin group is out of its bank");                                              \
	BUILD_ASSERT(DT_REG_HAS_NAME(node_id, mux),                                                \
		     "amlogic,pinmux group is missing the mux reg region");                        \
	BUILD_ASSERT(DT_REG_SIZE_BY_NAME(node_id, mux) >= 4U, "mux window is empty");              \
	BUILD_ASSERT(DT_REG_SIZE_BY_NAME(node_id, mux) * 8U >=                                     \
			     AMLOGIC_PADCTRL_MUX_SHIFT(node_id) +                                  \
				     DT_PROP(node_id, amlogic_pin_count) * 4U,                     \
		     "mux window does not cover the pin group");                                   \
	AMLOGIC_PADCTRL_MUX_SHIFT_CHECKS(node_id)

/* Apply the checks only to amlogic,gpio and amlogic,pinmux children. */
#define AMLOGIC_PADCTRL_BANK_ASSERT(node_id)                                                       \
	COND_CODE_1(DT_NODE_HAS_COMPAT(node_id, amlogic_gpio), \
		    (AMLOGIC_PADCTRL_GPIO_BANK_CHECKS(node_id);), \
		    (COND_CODE_1(DT_NODE_HAS_COMPAT(node_id, amlogic_pinmux), \
				 (AMLOGIC_PADCTRL_MUX_BANK_CHECKS(node_id);), ())))

#define AMLOGIC_PADCTRL_INST_ASSERTS(inst)                                                         \
	BUILD_ASSERT(AMLOGIC_PADCTRL_DS_WORD(DT_DRV_INST(inst)) > AMLOGIC_GPIO_REG_PULL_WORD,      \
		     "drive-strength word overlaps the per-pin words");                            \
	BUILD_ASSERT(AMLOGIC_PADCTRL_DS_WORD(DT_DRV_INST(inst)) <= 0xffU,                          \
		     "drive-strength word index out of range");                                    \
	DT_FOREACH_CHILD(DT_DRV_INST(inst), AMLOGIC_PADCTRL_BANK_ASSERT)

DT_INST_FOREACH_STATUS_OKAY(AMLOGIC_PADCTRL_INST_ASSERTS)

static struct k_spinlock aml_padctrl_lock;

uint32_t aml_padctrl_read(uintptr_t address)
{
	return sys_read32(address);
}

void aml_padctrl_update(uintptr_t address, uint32_t mask, uint32_t value)
{
	uint32_t reg;
	uint32_t new_value;
	k_spinlock_key_t key;

	key = k_spin_lock(&aml_padctrl_lock);
	reg = sys_read32(address);
	new_value = (reg & ~mask) | (value & mask);
	sys_write32(new_value, address);
	k_spin_unlock(&aml_padctrl_lock, key);

	/* Log after unlock to keep the spinlocked section short. */
	LOG_DBG("write 0x%08lx: 0x%08x & ~0x%08x | 0x%08x -> 0x%08x", (unsigned long)address,
		(unsigned int)reg, (unsigned int)mask, (unsigned int)value,
		(unsigned int)new_value);
}

void aml_padctrl_update_pair(uintptr_t address0, uint32_t mask0, uint32_t value0,
			     uintptr_t address1, uint32_t mask1, uint32_t value1)
{
	uint32_t reg0;
	uint32_t new0;
	uint32_t reg1;
	uint32_t new1;
	k_spinlock_key_t key;

	key = k_spin_lock(&aml_padctrl_lock);
	reg0 = sys_read32(address0);
	new0 = (reg0 & ~mask0) | (value0 & mask0);
	sys_write32(new0, address0);
	reg1 = sys_read32(address1);
	new1 = (reg1 & ~mask1) | (value1 & mask1);
	sys_write32(new1, address1);
	k_spin_unlock(&aml_padctrl_lock, key);

	LOG_DBG("write 0x%08lx: 0x%08x & ~0x%08x | 0x%08x -> 0x%08x", (unsigned long)address0,
		(unsigned int)reg0, (unsigned int)mask0, (unsigned int)value0, (unsigned int)new0);
	LOG_DBG("write 0x%08lx: 0x%08x & ~0x%08x | 0x%08x -> 0x%08x", (unsigned long)address1,
		(unsigned int)reg1, (unsigned int)mask1, (unsigned int)value1, (unsigned int)new1);
}

void aml_padctrl_update_xor(uintptr_t address, uint32_t mask)
{
	uint32_t reg;
	uint32_t new_value;
	k_spinlock_key_t key;

	key = k_spin_lock(&aml_padctrl_lock);
	reg = sys_read32(address);
	new_value = reg ^ mask;
	sys_write32(new_value, address);
	k_spin_unlock(&aml_padctrl_lock, key);

	LOG_DBG("xor 0x%08lx: 0x%08x ^ 0x%08x -> 0x%08x", (unsigned long)address, (unsigned int)reg,
		(unsigned int)mask, (unsigned int)new_value);
}

/*
 * Resolve a pin to its bank group. A group matches when the bank id is
 * equal and the pin offset is in [pin_base, pin_base + pin_count). The
 * smallest matching group wins; equal sizes keep the first bank table
 * entry. A mux lookup prefers a group with a mux region and falls back to
 * one without a region, where function 0 is a no-op. A pad lookup only
 * matches a group with a gpio region (the amlogic,gpio bank), so pull and
 * drive strength resolve to the bank even when the mux comes from an
 * amlogic,pinmux group. Both return the bank-local pin offset.
 */
static int aml_padctrl_group_lookup(uint16_t pin, bool want_mux,
				    const struct aml_padctrl_bank **bank, uint8_t *offset)
{
	uint8_t bank_id = (uint8_t)FIELD_GET(AMLOGIC_PIN_BANK_MASK, pin);
	uint8_t pin_offset = (uint8_t)FIELD_GET(AMLOGIC_PIN_OFFSET_MASK, pin);
	const struct aml_padctrl_bank *match = NULL;
	const struct aml_padctrl_bank *fallback = NULL;

	for (size_t index = 0U; index < ARRAY_SIZE(aml_padctrl_banks); ++index) {
		const struct aml_padctrl_bank *candidate = &aml_padctrl_banks[index];

		if (candidate->bank_id != bank_id || pin_offset < candidate->pin_base ||
		    (pin_offset - candidate->pin_base) >= candidate->pin_count) {
			continue;
		}

		if (!want_mux && !candidate->has_gpio) {
			continue;
		}

		if (want_mux && candidate->mux_size == 0U) {
			if (fallback == NULL) {
				fallback = candidate;
			} else if (candidate->pin_count < fallback->pin_count) {
				fallback = candidate;
			} else if (candidate->pin_count == fallback->pin_count) {
				LOG_WRN_ONCE("pin 0x%04x covered by fallback groups of equal size "
					     "(bank %u); devicetree child order decides",
					     (unsigned int)pin, (unsigned int)bank_id);
			}
			continue;
		}

		if (match == NULL) {
			match = candidate;
		} else if (candidate->pin_count < match->pin_count) {
			match = candidate;
		} else if (candidate->pin_count == match->pin_count) {
			LOG_WRN_ONCE("pin 0x%04x covered by groups of equal size "
				     "(bank %u); devicetree child order decides",
				     (unsigned int)pin, (unsigned int)bank_id);
		}
	}

	if (match == NULL) {
		match = fallback;
	}

	if (match == NULL) {
		return -EINVAL;
	}

	*bank = match;
	*offset = pin_offset;

	return 0;
}

int aml_padctrl_mux_lookup(uint16_t pin, const struct aml_padctrl_bank **bank, uint8_t *offset)
{
	return aml_padctrl_group_lookup(pin, true, bank, offset);
}

int aml_padctrl_pad_lookup(uint16_t pin, const struct aml_padctrl_bank **bank, uint8_t *offset)
{
	return aml_padctrl_group_lookup(pin, false, bank, offset);
}
