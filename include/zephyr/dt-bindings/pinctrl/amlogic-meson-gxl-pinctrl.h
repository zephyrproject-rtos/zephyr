/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_AMLOGIC_MESON_GXL_PINCTRL_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_AMLOGIC_MESON_GXL_PINCTRL_H_

#define MESON_GXL_BANK_AO   0U
#define MESON_GXL_BANK_X    1U
#define MESON_GXL_BANK_DV   2U
#define MESON_GXL_BANK_H    3U
#define MESON_GXL_BANK_Z    4U
#define MESON_GXL_BANK_CARD 5U
#define MESON_GXL_BANK_BOOT 6U
#define MESON_GXL_BANK_CLK  7U

/**
 * @brief Get the size of a GPIO bank.
 *
 * @param bank Constant MESON_GXL_BANK_* identifier.
 * @return Number of pins, or zero for an unknown bank.
 */
#define MESON_GXL_BANK_SIZE(bank)                                                                  \
	(((bank) == MESON_GXL_BANK_AO)     ? 11U                                                   \
	 : ((bank) == MESON_GXL_BANK_X)    ? 19U                                                   \
	 : ((bank) == MESON_GXL_BANK_DV)   ? 30U                                                   \
	 : ((bank) == MESON_GXL_BANK_H)    ? 10U                                                   \
	 : ((bank) == MESON_GXL_BANK_Z)    ? 16U                                                   \
	 : ((bank) == MESON_GXL_BANK_CARD) ? 7U                                                    \
	 : ((bank) == MESON_GXL_BANK_BOOT) ? 16U                                                   \
	 : ((bank) == MESON_GXL_BANK_CLK)  ? 2U                                                    \
					   : 0U)

/* Bits 11:9 contain the bank, 8:4 the bank-local pin, and 3:0 the function. */
#define MESON_GXL_PINMUX_BANK_SHIFT 9U
#define MESON_GXL_PINMUX_BANK_MASK  0x7U
#define MESON_GXL_PINMUX_PIN_SHIFT  4U
#define MESON_GXL_PINMUX_PIN_MASK   0x1fU
#define MESON_GXL_PINMUX_FUNC_MASK  0xfU
#define MESON_GXL_PINMUX_MAX        0xfffU

/* Tag out-of-range arguments with a reserved bit. */
#define Z_MESON_GXL_PINMUX(bank, pin, func)                                                        \
	((((pin) > MESON_GXL_PINMUX_PIN_MASK) || ((func) > MESON_GXL_PINMUX_FUNC_MASK))            \
		 ? (MESON_GXL_PINMUX_MAX + 1U)                                                     \
		 : (((bank) << MESON_GXL_PINMUX_BANK_SHIFT) |                                      \
		    ((pin) << MESON_GXL_PINMUX_PIN_SHIFT) | (func)))

/* Use constant pin and function numbers. */
#define MESON_GXL_PINMUX(bank, pin, func) Z_MESON_GXL_PINMUX(MESON_GXL_BANK_##bank, pin, func)

#define MESON_GXL_PINMUX_BANK(value)                                                               \
	(((value) >> MESON_GXL_PINMUX_BANK_SHIFT) & MESON_GXL_PINMUX_BANK_MASK)
#define MESON_GXL_PINMUX_PIN(value)                                                                \
	(((value) >> MESON_GXL_PINMUX_PIN_SHIFT) & MESON_GXL_PINMUX_PIN_MASK)
#define MESON_GXL_PINMUX_FUNC(value) ((value) & MESON_GXL_PINMUX_FUNC_MASK)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_AMLOGIC_MESON_GXL_PINCTRL_H_ */
