/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_pinctrl

#include <errno.h>
#include <stdbool.h>

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* Function of a pin, two bits each, eight pins per register and two registers per port */
#define IOX_CRAFSEL(port, pin)    (4U * (2U * (port) + ((pin) / 8U)))
#define IOX_CRAFSEL_SHIFT(pin)    (2U * ((pin) % 8U))
#define IOX_CRAFSEL_MASK(pin)     (0x3U << IOX_CRAFSEL_SHIFT(pin))

/* Output enable and pull-up, one register per port and one bit per pin */
#define IOX_GPIOOE(port)          (0x148 + 4U * (port))
#define IOX_GPIOPU(port)          (0x160 + 4U * (port))

/* Pins of ports B and C that the BIO drives instead of their function */
#define IOX_PIOSEL                0x200

#define IOX_NUM_PORTS             6U
#define IOX_PINS_PER_PORT         16U

/* The registers are those of the IOX, of which the pin controller is a part */
DEVICE_MMIO_TOPLEVEL_STATIC(iox, DT_INST_PARENT(0));

static struct k_spinlock iox_lock;
static bool iox_mapped;

static void iox_update(mm_reg_t reg, uint32_t mask, uint32_t val)
{
	sys_write32((sys_read32(reg) & ~mask) | (val & mask), reg);
}

static int iox_configure_pin(mm_reg_t base, const pinctrl_soc_pin_t *pin)
{
	uint32_t port = BAO1X_PINMUX_PORT(pin->pinmux);
	uint32_t num = BAO1X_PINMUX_PIN(pin->pinmux);
	uint32_t func = BAO1X_PINMUX_FUNC(pin->pinmux);
	bool bio = (func == BAO1X_FUNC_BIO);

	if ((port >= IOX_NUM_PORTS) || (func > BAO1X_FUNC_BIO)) {
		return -EINVAL;
	}

	if (bio && (port != BAO1X_PORT_B) && (port != BAO1X_PORT_C)) {
		return -EINVAL;
	}

	/* A pin of the BIO is on the first alternate function */
	iox_update(base + IOX_CRAFSEL(port, num), IOX_CRAFSEL_MASK(num),
		   (bio ? BAO1X_FUNC_AF1 : func) << IOX_CRAFSEL_SHIFT(num));

	if ((port == BAO1X_PORT_B) || (port == BAO1X_PORT_C)) {
		uint32_t bio_pin = num + ((port == BAO1X_PORT_C) ? IOX_PINS_PER_PORT : 0U);

		iox_update(base + IOX_PIOSEL, BIT(bio_pin), bio ? BIT(bio_pin) : 0U);
	}

	iox_update(base + IOX_GPIOPU(port), BIT(num), (pin->pull_up != 0U) ? BIT(num) : 0U);

	if (pin->output_enable != 0U) {
		iox_update(base + IOX_GPIOOE(port), BIT(num), BIT(num));
	} else if (pin->input_enable != 0U) {
		iox_update(base + IOX_GPIOOE(port), BIT(num), 0U);
	} else {
		/* The output stays as it is */
	}

	return 0;
}

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	k_spinlock_key_t key;
	int ret = 0;

	ARG_UNUSED(reg);

	key = k_spin_lock(&iox_lock);

	/* Drivers configure their pins once the MMU runs, which the registers need */
	if (!iox_mapped) {
		DEVICE_MMIO_TOPLEVEL_MAP(iox, K_MEM_CACHE_NONE);
		iox_mapped = true;
	}

	for (uint8_t i = 0; (i < pin_cnt) && (ret == 0); i++) {
		ret = iox_configure_pin(DEVICE_MMIO_TOPLEVEL_GET(iox), &pins[i]);
	}

	k_spin_unlock(&iox_lock, key);

	return ret;
}
