/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/init.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#define MESON_AOBUS_NODE   DT_COMPAT_GET_ANY_STATUS_OKAY(MESON_PINCTRL_AOBUS_COMPAT)
#define MESON_PERIPHS_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(MESON_PINCTRL_PERIPHS_COMPAT)

#define MESON_PINCTRL_BANK_COUNT (MESON_G12A_BANK_X + 1U)

struct meson_pinctrl_regs {
	mm_reg_t mux;
	mm_reg_t pull;
	mm_reg_t pull_enable;
	mm_reg_t ds;
};

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(MESON_PINCTRL_AOBUS_COMPAT) <= 1,
	     "Only one Meson always-on pin controller is supported");
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(MESON_PINCTRL_PERIPHS_COMPAT) <= 1,
	     "Only one Meson peripheral pin controller is supported");

static struct meson_pinctrl_regs aobus;
static struct meson_pinctrl_regs periphs;

#define MESON_ASSERT_PIN(group, prop, idx)                                                         \
	BUILD_ASSERT(Z_MESON_PINCTRL_PIN_VALID(DT_PROP_BY_IDX(group, prop, idx)),                  \
		     DT_NODE_PATH(group) ": invalid pinmux encoding or pin outside bank");         \
	BUILD_ASSERT(!Z_MESON_PINCTRL_PIN_VALID(DT_PROP_BY_IDX(group, prop, idx)) ||               \
			     Z_MESON_PINCTRL_DT_CONTROLLER_MATCH(                                  \
				     group, DT_PROP_BY_IDX(group, prop, idx)),                     \
		     DT_NODE_PATH(group) ": pin belongs to another controller");

#define MESON_DT_BIAS_COUNT(group)                                                                 \
	(DT_PROP(group, bias_pull_up) + DT_PROP(group, bias_pull_down) +                           \
	 DT_PROP(group, bias_disable))

#define MESON_ASSERT_GROUP(group)                                                                  \
	BUILD_ASSERT(MESON_DT_BIAS_COUNT(group) <= 1,                                              \
		     DT_NODE_PATH(group) ": specify at most one bias property");                   \
	DT_FOREACH_PROP_ELEM(group, pinmux, MESON_ASSERT_PIN)

#define MESON_ASSERT_STATE(state, unused) DT_FOREACH_CHILD_STATUS_OKAY(state, MESON_ASSERT_GROUP)
#define MESON_ASSERT_CONTROLLER(node)                                                              \
	DT_FOREACH_CHILD_STATUS_OKAY_VARGS(node, MESON_ASSERT_STATE, 0)

DT_FOREACH_STATUS_OKAY(MESON_PINCTRL_AOBUS_COMPAT, MESON_ASSERT_CONTROLLER)
DT_FOREACH_STATUS_OKAY(MESON_PINCTRL_PERIPHS_COMPAT, MESON_ASSERT_CONTROLLER)

/* Only direct children of a Meson pin controller are pin states. */
#define MESON_IS_PIN_STATE(state)                                                                  \
	(DT_NODE_HAS_COMPAT_STATUS(DT_PARENT(state), MESON_PINCTRL_AOBUS_COMPAT, okay) ||          \
	 DT_NODE_HAS_COMPAT_STATUS(DT_PARENT(state), MESON_PINCTRL_PERIPHS_COMPAT, okay))

#define MESON_ASSERT_PHANDLE(node, prop, idx)                                                      \
	BUILD_ASSERT(MESON_IS_PIN_STATE(DT_PHANDLE_BY_IDX(node, prop, idx)),                       \
		     DT_NODE_PATH(node) ": " #prop " must reference a pin state under an enabled " \
					"Meson pin controller");

#define MESON_ASSERT_PROPERTY(idx, node)                                                           \
	DT_FOREACH_PROP_ELEM(node, pinctrl_##idx, MESON_ASSERT_PHANDLE)
#define MESON_ASSERT_CONSUMER(node)                                                                \
	LISTIFY(DT_NUM_PINCTRL_STATES(node), MESON_ASSERT_PROPERTY, (), node)

DT_FOREACH_STATUS_OKAY_NODE(MESON_ASSERT_CONSUMER)

struct meson_pinctrl_bank {
	const uint8_t *functions; /* One function mask byte per pin. */
	uint8_t pin_count;
	uint16_t mux;
	uint16_t pull;
	uint16_t drive;
};

/* Bank E shares the always-on register blocks with bank AO. */
#define MESON_E_MUX_BIT   (32U + 16U)
#define MESON_E_PULL_BIT  16U
#define MESON_E_DRIVE_BIT 32U

#define MESON_BANK(funcs, mux_bit, pull_bit, drive_bit)                                            \
	{                                                                                          \
		.functions = (funcs),                                                              \
		.pin_count = (uint8_t)sizeof(funcs),                                               \
		.mux = (mux_bit),                                                                  \
		.pull = (pull_bit),                                                                \
		.drive = (drive_bit),                                                              \
	}
#define MESON_PERIPHS_BANK(funcs, mux_reg, pull_reg, drive_reg)                                    \
	MESON_BANK(funcs, 32U * (mux_reg), 32U * (pull_reg), 32U * (drive_reg))

static const struct meson_pinctrl_regs *meson_pinctrl_get_regs(uint32_t pinmux)
{
	return Z_MESON_PINCTRL_IS_AOBUS(pinmux) ? &aobus : &periphs;
}

static void meson_pinctrl_update(mm_reg_t base, uint32_t bit, uint32_t mask, uint32_t value)
{
	uint32_t offset = (bit / 32U) * 4U;
	mm_reg_t addr = base + (mm_reg_t)offset;
	uint32_t shift = bit % 32U;
	uint32_t val = sys_read32(addr);

	val = (val & ~(mask << shift)) | ((value & mask) << shift);
	sys_write32(val, addr);
}

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	/* Bit n allows function n on the pin at this index. */
	static const uint8_t functions_ao[] = {
		0x03U, 0x03U, 0x0fU, 0x0fU, 0x7bU, 0x0bU, 0x7bU, 0x73U, 0x7bU, 0x3bU, 0x7fU, 0x0dU,
	};
	static const uint8_t functions_e[] = {0x1fU, 0x1fU, 0x09U};
	static const uint8_t functions_z[] = {
		0x3fU, 0x3fU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU,
		0x9fU, 0x0fU, 0x0fU, 0x0fU, 0x2bU, 0x2bU, 0x0bU, 0x0bU,
	};
	static const uint8_t functions_h[] = {
		0x07U, 0x07U, 0x07U, 0x35U, 0x0fU, 0x7fU, 0x1fU, 0x3fU, 0x01U,
	};
	static const uint8_t functions_boot[] = {
		0x03U, 0x03U, 0x03U, 0x0bU, 0x0bU, 0x0bU, 0x0bU, 0x0bU,
		0x07U, 0x05U, 0x07U, 0x05U, 0x05U, 0x03U, 0x0dU, 0x05U,
	};
	static const uint8_t functions_c[] = {
		0x37U, 0x37U, 0x37U, 0x37U, 0x37U, 0x2fU, 0x29U, 0x03U,
	};
	static const uint8_t functions_a[] = {
		0x03U, 0x07U, 0x07U, 0x07U, 0x0fU, 0x0fU, 0x0fU, 0x0fU,
		0x0fU, 0x0fU, 0x0fU, 0x0fU, 0x0fU, 0x0fU, 0x05U, 0x05U,
	};
	static const uint8_t functions_x[] = {
		0x0fU, 0x0fU, 0x0fU, 0x1fU, 0x07U, 0x17U, 0x17U, 0x17U, 0x7fU, 0x5fU,
		0x3fU, 0x3fU, 0x03U, 0x03U, 0x03U, 0x03U, 0x03U, 0x03U, 0x03U, 0x03U,
	};
	static const struct meson_pinctrl_bank meson_banks[MESON_PINCTRL_BANK_COUNT] = {
		[MESON_G12A_BANK_AO] = MESON_BANK(functions_ao, 0U, 0U, 0U),
		[MESON_G12A_BANK_E] = MESON_BANK(functions_e, MESON_E_MUX_BIT, MESON_E_PULL_BIT,
						 MESON_E_DRIVE_BIT),
		[MESON_G12A_BANK_Z] = MESON_PERIPHS_BANK(functions_z, 6U, 4U, 5U),
		[MESON_G12A_BANK_H] = MESON_PERIPHS_BANK(functions_h, 11U, 3U, 4U),
		[MESON_G12A_BANK_BOOT] = MESON_PERIPHS_BANK(functions_boot, 0U, 0U, 0U),
		[MESON_G12A_BANK_C] = MESON_PERIPHS_BANK(functions_c, 9U, 1U, 1U),
		[MESON_G12A_BANK_A] = MESON_PERIPHS_BANK(functions_a, 13U, 5U, 6U),
		[MESON_G12A_BANK_X] = MESON_PERIPHS_BANK(functions_x, 3U, 2U, 2U),
	};
	static struct k_spinlock lock;

	ARG_UNUSED(reg);

	if ((pins == NULL) && (pin_cnt > 0U)) {
		return -EINVAL;
	}

	/* Validate the whole state before changing any pins. */
	for (uint8_t i = 0U; i < pin_cnt; i++) {
		const pinctrl_soc_pin_t *cfg = &pins[i];
		const struct meson_pinctrl_bank *bank;
		uint32_t pin;

		if ((cfg->pinmux > MESON_G12A_PINMUX_MAX) ||
		    (cfg->bias > MESON_PINCTRL_BIAS_PULL_UP) ||
		    (cfg->drive > MESON_PINCTRL_DRIVE_UNCHANGED)) {
			return -EINVAL;
		}

		bank = &meson_banks[MESON_G12A_PINMUX_BANK(cfg->pinmux)];
		pin = MESON_G12A_PINMUX_PIN(cfg->pinmux);
		if ((pin >= bank->pin_count) ||
		    ((bank->functions[pin] & BIT(MESON_G12A_PINMUX_FUNC(cfg->pinmux))) == 0U)) {
			return -EINVAL;
		}

		if (meson_pinctrl_get_regs(cfg->pinmux)->mux == 0U) {
			return -ENODEV;
		}
	}

	for (uint8_t i = 0U; i < pin_cnt; i++) {
		const pinctrl_soc_pin_t *cfg = &pins[i];
		const struct meson_pinctrl_bank *bank =
			&meson_banks[MESON_G12A_PINMUX_BANK(cfg->pinmux)];
		uint32_t pin = MESON_G12A_PINMUX_PIN(cfg->pinmux);
		const struct meson_pinctrl_regs *regs = meson_pinctrl_get_regs(cfg->pinmux);

		k_spinlock_key_t key = k_spin_lock(&lock);

		if (cfg->bias == MESON_PINCTRL_BIAS_DISABLE) {
			meson_pinctrl_update(regs->pull_enable, bank->pull + pin, 0x1U, 0U);
		} else if (cfg->bias != MESON_PINCTRL_BIAS_UNCHANGED) {
			meson_pinctrl_update(regs->pull, bank->pull + pin, 0x1U,
					     (cfg->bias == MESON_PINCTRL_BIAS_PULL_UP) ? 1U : 0U);
			meson_pinctrl_update(regs->pull_enable, bank->pull + pin, 0x1U, 1U);
		} else {
			/* Preserve the current bias. */
		}

		if (cfg->drive != MESON_PINCTRL_DRIVE_UNCHANGED) {
			meson_pinctrl_update(regs->ds, bank->drive + (2U * pin), 0x3U, cfg->drive);
		}

		meson_pinctrl_update(regs->mux, bank->mux + (4U * pin), MESON_G12A_PINMUX_FUNC_MASK,
				     MESON_G12A_PINMUX_FUNC(cfg->pinmux));
		k_spin_unlock(&lock, key);
	}

	return 0;
}

#define MESON_CHECK_REG(node, name, min_size)                                                      \
	BUILD_ASSERT(DT_REG_SIZE_BY_NAME(node, name) >= (min_size),                                \
		     DT_NODE_PATH(node) ": " #name " register block is too small")

#define MESON_REG_END(node, name)                                                                  \
	(DT_REG_ADDR_BY_NAME(node, name) + DT_REG_SIZE_BY_NAME(node, name))

/* Map the span of the four named blocks once, regardless of reg order. */
#define MESON_MAP_REGS(regs, node)                                                                 \
	do {                                                                                       \
		const uintptr_t start =                                                            \
			MIN(MIN(DT_REG_ADDR_BY_NAME(node, mux), DT_REG_ADDR_BY_NAME(node, ds)),    \
			    MIN(DT_REG_ADDR_BY_NAME(node, pull),                                   \
				DT_REG_ADDR_BY_NAME(node, pull_enable)));                          \
		const uintptr_t end =                                                              \
			MAX(MAX(MESON_REG_END(node, mux), MESON_REG_END(node, ds)),                \
			    MAX(MESON_REG_END(node, pull), MESON_REG_END(node, pull_enable)));     \
		mm_reg_t base;                                                                     \
                                                                                                   \
		device_map(&base, start, end - start, K_MEM_CACHE_NONE);                           \
		(regs).mux = base + (DT_REG_ADDR_BY_NAME(node, mux) - start);                      \
		(regs).ds = base + (DT_REG_ADDR_BY_NAME(node, ds) - start);                        \
		(regs).pull = base + (DT_REG_ADDR_BY_NAME(node, pull) - start);                    \
		(regs).pull_enable = base + (DT_REG_ADDR_BY_NAME(node, pull_enable) - start);      \
	} while (false)

static int meson_pinctrl_init(void)
{
#if DT_HAS_COMPAT_STATUS_OKAY(MESON_PINCTRL_AOBUS_COMPAT)
	MESON_CHECK_REG(MESON_AOBUS_NODE, mux, 0x8U);
	MESON_CHECK_REG(MESON_AOBUS_NODE, ds, 0x8U);
	MESON_CHECK_REG(MESON_AOBUS_NODE, pull, 0x4U);
	MESON_CHECK_REG(MESON_AOBUS_NODE, pull_enable, 0x4U);
	MESON_MAP_REGS(aobus, MESON_AOBUS_NODE);
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(MESON_PINCTRL_PERIPHS_COMPAT)
	MESON_CHECK_REG(MESON_PERIPHS_NODE, pull, 0x18U);
	MESON_CHECK_REG(MESON_PERIPHS_NODE, pull_enable, 0x18U);
	MESON_CHECK_REG(MESON_PERIPHS_NODE, mux, 0x40U);
	MESON_CHECK_REG(MESON_PERIPHS_NODE, ds, 0x1cU);
	MESON_MAP_REGS(periphs, MESON_PERIPHS_NODE);
#endif
	return 0;
}

/* PRE_KERNEL_1 consumers must use a higher priority number to run after MMIO mapping. */
SYS_INIT(meson_pinctrl_init, PRE_KERNEL_1, 0);
