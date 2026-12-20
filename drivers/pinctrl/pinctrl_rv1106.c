/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rockchip_rv1106_pinctrl

#include <errno.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/sys_io.h>

struct rv1106_bank {
	uintptr_t base;
	uint16_t mux_offset;
	uint16_t pull_offset;
	uint32_t pins;
	uint32_t mux_only;
};

/* Each IOC has its own register layout and gaps in the bank-local pin numbers. */
static const struct rv1106_bank banks[] = {
	{DT_INST_REG_ADDR_BY_IDX(0, 0), 0x00, 0x038, GENMASK(6, 0), 0},
	{DT_INST_REG_ADDR_BY_IDX(0, 1), 0x00, 0x1c0,
	 GENMASK(4, 0) | GENMASK(11, 8) | GENMASK(27, 16), 0},
	{DT_INST_REG_ADDR_BY_IDX(0, 2), 0x20, 0x1d0, GENMASK(9, 0), 0},
	{DT_INST_REG_ADDR_BY_IDX(0, 3), 0x40, 0x1e0, GENMASK(27, 1), GENMASK(19, 8)},
	{DT_INST_REG_ADDR_BY_IDX(0, 4), 0x00, 0x070, GENMASK(9, 0) | GENMASK(17, 16),
	 GENMASK(17, 16)},
};

static int validate_pin(const pinctrl_soc_pin_t *pin)
{
	if (pin->bank >= ARRAY_SIZE(banks) || pin->pin >= 32 || pin->function > 7 ||
	    !(banks[pin->bank].pins & BIT(pin->pin))) {
		return -EINVAL;
	}

	if (pin->bias != 0) {
		if (!is_power_of_two(pin->bias)) {
			return -EINVAL;
		}
		if (banks[pin->bank].mux_only & BIT(pin->pin)) {
			return -ENOTSUP;
		}
	}

	return 0;
}

/* The upper halfword enables writes to the corresponding lower bits. */
static void write_field(uintptr_t reg, uint32_t mask, uint32_t shift, uint32_t value)
{
	sys_write32(((mask << 16) | value) << shift, reg);
}

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	ARG_UNUSED(reg);

	/* Reject an invalid state before changing any pins. */
	for (uint8_t i = 0; i < pin_cnt; i++) {
		int ret = validate_pin(&pins[i]);

		if (ret != 0) {
			return ret;
		}
	}

	for (uint8_t i = 0; i < pin_cnt; i++) {
		const struct rv1106_bank *bank = &banks[pins[i].bank];
		uint8_t pin = pins[i].pin;

		if (pins[i].bias != 0) {
			uint32_t pull = pins[i].bias >> 1;

			write_field(bank->base + bank->pull_offset + (pin / 8) * 4, 0x3,
				    (pin % 8) * 2, pull);
		}

		/* Three function bits in each four-bit slot. */
		write_field(bank->base + bank->mux_offset + (pin / 4) * 4, 0x7, (pin % 4) * 4,
			    pins[i].function);
	}

	return 0;
}
