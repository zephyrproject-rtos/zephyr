/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_ROCKCHIP_RK3568_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_ROCKCHIP_RK3568_H_

/*
 * RK3568 pinmux cell:
 *
 *   15..12  reserved
 *   11..9   GPIO bank (0-4)
 *    8..4   pin within bank (0-31)
 *    3..0   mux function (0-15)
 */
#define RK3568_PINMUX(bank, pin, function)                                                         \
	((((bank) & 0x7U) << 9U) | (((pin) & 0x1fU) << 4U) | ((function) & 0xfU))

#define RK3568_PINMUX_BANK(pinmux)     (((pinmux) >> 9U) & 0x7U)
#define RK3568_PINMUX_PIN(pinmux)      (((pinmux) >> 4U) & 0x1fU)
#define RK3568_PINMUX_FUNCTION(pinmux) ((pinmux) & 0xfU)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_ROCKCHIP_RK3568_H_ */
