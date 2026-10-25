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

/** @brief Encode a main-bank GPIO number and its mux function (0..8), or BCM2712_FUNC_SD2. */
#define BCM2712_PINMUX(pin, function) (((pin) << 4) | (function))

/** @brief Select GPIO mode. */
#define BCM2712_FUNC_GPIO 0U
/** @brief Select SDIO2 on GPIO30 through GPIO35 using the controller pad layout. */
#define BCM2712_FUNC_SD2  0xfU

#endif /* ZEPHYR_DT_BINDINGS_PINCTRL_BCM2712_PINCTRL_H_ */
