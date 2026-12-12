/*
 * Copyright (c) 2025 TOKITA Hiroshi
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree pin control helpers for Broadcom BCM2712.
 */

#ifndef ZEPHYR_DT_BINDINGS_PINCTRL_BCM2712_PINCTRL_H_
#define ZEPHYR_DT_BINDINGS_PINCTRL_BCM2712_PINCTRL_H_

#define BCM2712_PIN_TYPE_GPIO  0U
#define BCM2712_PIN_TYPE_SGPIO 1U
#define BCM2712_PIN_TYPE_EMMC  2U

#define Z_BCM2712_PINMUX_INVALID       0xffffffffU
#define Z_BCM2712_IN_RANGE(value, max) ((((value) & 0xff) == (value)) && ((value) <= (max)))
#define Z_BCM2712_PINMUX(type, pin, max_pin, function)                                             \
	((Z_BCM2712_IN_RANGE(pin, max_pin) && Z_BCM2712_IN_RANGE(function, 8))                     \
		 ? (((type) << 16) | ((pin) << 4) | (function))                                    \
		 : Z_BCM2712_PINMUX_INVALID)

/** @brief Encode a GPIO number and hardware mux selector (0 through 8). */
#define BCM2712_PINMUX(pin, function) Z_BCM2712_PINMUX(BCM2712_PIN_TYPE_GPIO, pin, 53, function)

/** @brief Encode distinct hardware mux selectors for C0 and D0. */
#define BCM2712_PINMUX_LAYOUT(pin, c0, d0)                                                         \
	(Z_BCM2712_IN_RANGE(d0, 8) ? (BCM2712_PINMUX(pin, c0) | (((d0) + 1U) << 12))               \
				   : Z_BCM2712_PINMUX_INVALID)

/* Hardware mux selector values. */
#define BCM2712_FUNC_GPIO 0U
#define BCM2712_FUNC_ALT1 1U
#define BCM2712_FUNC_ALT2 2U
#define BCM2712_FUNC_ALT3 3U
#define BCM2712_FUNC_ALT4 4U
#define BCM2712_FUNC_ALT5 5U
#define BCM2712_FUNC_ALT6 6U
#define BCM2712_FUNC_ALT7 7U
#define BCM2712_FUNC_ALT8 8U

/** @brief Encode an AON SGPIO number and hardware mux selector. */
#define BCM2712_SGPIO_PINMUX(pin, function)                                                        \
	Z_BCM2712_PINMUX(BCM2712_PIN_TYPE_SGPIO, pin, 5, function)

/* Dedicated eMMC pad indices. */
#define BCM2712_EMMC_PAD_CMD  0U
#define BCM2712_EMMC_PAD_DS   1U
#define BCM2712_EMMC_PAD_CLK  2U
#define BCM2712_EMMC_PAD_DAT0 3U
#define BCM2712_EMMC_PAD_DAT1 4U
#define BCM2712_EMMC_PAD_DAT2 5U
#define BCM2712_EMMC_PAD_DAT3 6U
#define BCM2712_EMMC_PAD_DAT4 7U
#define BCM2712_EMMC_PAD_DAT5 8U
#define BCM2712_EMMC_PAD_DAT6 9U
#define BCM2712_EMMC_PAD_DAT7 10U

/** @brief Encode a dedicated eMMC pad for pull configuration. */
#define BCM2712_EMMC_PAD(pad) Z_BCM2712_PINMUX(BCM2712_PIN_TYPE_EMMC, pad, BCM2712_EMMC_PAD_DAT7, 0)

/* SDIO2 mux selections on GPIO30 through GPIO35. */
#define BCM2712_SD2_CLK_P30  BCM2712_PINMUX_LAYOUT(30, BCM2712_FUNC_ALT4, BCM2712_FUNC_ALT1)
#define BCM2712_SD2_CMD_P31  BCM2712_PINMUX_LAYOUT(31, BCM2712_FUNC_ALT4, BCM2712_FUNC_ALT1)
#define BCM2712_SD2_DAT0_P32 BCM2712_PINMUX_LAYOUT(32, BCM2712_FUNC_ALT4, BCM2712_FUNC_ALT1)
#define BCM2712_SD2_DAT1_P33 BCM2712_PINMUX_LAYOUT(33, BCM2712_FUNC_ALT3, BCM2712_FUNC_ALT1)
#define BCM2712_SD2_DAT2_P34 BCM2712_PINMUX_LAYOUT(34, BCM2712_FUNC_ALT4, BCM2712_FUNC_ALT1)
#define BCM2712_SD2_DAT3_P35 BCM2712_PINMUX_LAYOUT(35, BCM2712_FUNC_ALT3, BCM2712_FUNC_ALT1)

#endif /* ZEPHYR_DT_BINDINGS_PINCTRL_BCM2712_PINCTRL_H_ */
