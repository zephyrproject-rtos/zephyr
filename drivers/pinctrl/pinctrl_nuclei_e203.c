/*
 * Copyright (c) 2026 Chingbin Li <liqb365@163.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuclei_e203_pinctrl

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/pinctrl/nuclei-e203-pinctrl.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/sys_io.h>

struct nuclei_pinctrl_config {
	uint32_t pin_num;
	uint32_t base_addr;
};

/**
 * pinctrl_nuclei_set - Configure the pinmux function of a single pin
 *
 * Updates one bit in the pinmux register using a read-modify-write
 * sequence. Each pin occupies exactly 1 bit in the register:
 *   - bit set to 1 selects IOF1 (alternate function 1);
 *   - bit cleared to 0 selects IOF0 (primary/default function).
 *
 * @param cfg  Pointer to the configuration of the bank the pin belongs to,
 *             containing the number of pins in the bank and the pinmux
 *             register base address
 * @param pin  Pin number, in the range [0, cfg->pin_num), relative to the
 *             current bank
 * @param func Function selection, either NUCLEI_E203_PINMUX_IOF0 or
 *             NUCLEI_E203_PINMUX_IOF1
 *
 * @return 0       on success
 * @return -EINVAL if @p func is invalid, or @p pin does not fit in the
 *         bank's pin count or the 32-bit register
 */
static int pinctrl_nuclei_set(struct nuclei_pinctrl_config *cfg,
				uint32_t pin, uint32_t func)
{
	uint32_t val;

	/* Validate arguments: func must be IOF0/IOF1, pin must be within the
	 * number of pins of this bank, and pin must fit in the 32-bit register
	 */
	if ((func != NUCLEI_E203_PINMUX_IOF0 && func != NUCLEI_E203_PINMUX_IOF1) ||
		pin >= cfg->pin_num ||
		pin >= sizeof(pin) * BITS_PER_BYTE) {
		return -EINVAL;
	}

	/* Set bit for IOF1, clear it for IOF0; other bits unchanged */
	val = sys_read32(cfg->base_addr);
	if (func == NUCLEI_E203_PINMUX_IOF1) {
		val |= BIT(pin);
	} else {
		val &= ~BIT(pin);
	}
	sys_write32(val, cfg->base_addr);

	return 0;
}

/**
 * pinctrl_configure_pins - Apply pinmux settings for a list of pins
 *
 * @param pins    Array of pin configurations from devicetree
 * @param pin_cnt Number of entries in @p pins
 * @param reg     Pinctrl controller base address (unused: banks A and B
 *                have separate pinctrl nodes, whose base addresses are
 *                resolved from DT_NODELABEL(pinctrla/pinctrlb) below)
 *
 * @return 0       on success
 * @return -EINVAL if a pin references an unknown bank, or if a pin
 *                 configuration is invalid (see pinctrl_nuclei_set())
 */
int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins,
				uint8_t pin_cnt, uintptr_t reg)
{
	int ret;
	struct nuclei_pinctrl_config config;

	ARG_UNUSED(reg);

	for (uint8_t i = 0; i < pin_cnt; i++) {
		if (pins[i].bank == 0) {
			config.pin_num = DT_PROP(DT_NODELABEL(gpioa), ngpios);
			config.base_addr = DT_REG_ADDR(DT_NODELABEL(pinctrla));
		} else if (pins[i].bank == 1) {
			config.pin_num = DT_PROP(DT_NODELABEL(gpiob), ngpios);
			config.base_addr = DT_REG_ADDR(DT_NODELABEL(pinctrlb));
		} else {
			return -EINVAL;
		}
		ret = pinctrl_nuclei_set(&config, pins[i].pin, pins[i].iof);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}
