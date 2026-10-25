/*
 * Copyright (c) 2025 TOKITA Hiroshi
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pinctrl/pinctrl_bcm2712_common.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/sys/sys_io.h>

#define PINCTRL_NODE DT_NODELABEL(pinctrl)
#define PINCTRL_D0   DT_ENUM_IDX(PINCTRL_NODE, brcm_pad_layout)
#define MUX_MASK     0xfU
#define PULL_MASK    0x3U

static mm_reg_t pinctrl_base;
static struct k_spinlock pinctrl_lock;

static int bcm2712_pinctrl_init(void)
{
	device_map(&pinctrl_base, DT_REG_ADDR(PINCTRL_NODE), DT_REG_SIZE(PINCTRL_NODE),
		   K_MEM_CACHE_NONE);

	return 0;
}

int brcm_bcm2712_pinctrl_configure_pin(const struct brcm_bcm2712_pinctrl_pinconfig *pin)
{
	/* Linux pinctrl-bcm2712.c: D0 retains these GPIOs in compact register order. */
	static const uint8_t d0_pins[] = {
		1,  2,  3,  4,  10, 11, 12, 13, 14, 15, 18, 19, 20, 21,
		22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35,
	};
	uint32_t last_gpio = PINCTRL_D0 != 0U ? 35U : 53U;
	uint32_t index = pin->pin;
	uint32_t function = pin->function;
	uint32_t value;
	uint32_t pad_index;
	uint32_t mux_reg;
	uint32_t mux_shift;
	uint32_t pad_reg;
	uint32_t pad_shift;
	k_spinlock_key_t key;

	/* The eleven following EMMC pads have no mux and are not implemented. */
	if (pin->pin > last_gpio) {
		return pin->pin <= last_gpio + 11U ? -ENOTSUP : -EINVAL;
	}

	/* C0 SD2 uses ALT3 on DAT1/DAT3 and ALT4 elsewhere; D0 uses ALT1. */
	if (function == BCM2712_FUNC_SD2 && pin->pin >= 30U && pin->pin <= 35U) {
		function = PINCTRL_D0 != 0U ? 1U : (pin->pin == 33U || pin->pin == 35U ? 3U : 4U);
	}

	if (function > 8U || pin->pull > PULL_MASK) {
		return -EINVAL;
	}

	if (PINCTRL_D0 != 0U) {
		for (index = 0U; index < ARRAY_SIZE(d0_pins); index++) {
			if (d0_pins[index] == pin->pin) {
				break;
			}
		}

		if (index == ARRAY_SIZE(d0_pins)) {
			return -ENOTSUP;
		}
	}

	/* Each mux word holds eight pins; pad words hold fifteen two-bit pulls. */
	mux_reg = (index / 8U) * 4U;
	mux_shift = (index % 8U) * 4U;
	pad_index = index + (PINCTRL_D0 != 0U ? 5U : 7U);
	pad_reg = (PINCTRL_D0 != 0U ? 0x10U : 0x1cU) + (pad_index / 15U) * 4U;
	pad_shift = (pad_index % 15U) * 2U;
	key = k_spin_lock(&pinctrl_lock);

	value = sys_read32(pinctrl_base + mux_reg);
	value = (value & ~(MUX_MASK << mux_shift)) | (function << mux_shift);
	sys_write32(value, pinctrl_base + mux_reg);

	if (pin->set_pull) {
		value = sys_read32(pinctrl_base + pad_reg);
		value = (value & ~(PULL_MASK << pad_shift)) | ((uint32_t)pin->pull << pad_shift);
		sys_write32(value, pinctrl_base + pad_reg);
	}

	k_spin_unlock(&pinctrl_lock, key);

	return 0;
}

/* Map MMIO before devices that apply pinctrl states during PRE_KERNEL_1. */
SYS_INIT(bcm2712_pinctrl_init, PRE_KERNEL_1, 0);
