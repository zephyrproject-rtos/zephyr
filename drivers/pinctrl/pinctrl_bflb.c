/*
 * Copyright (c) 2021-2025 Gerson Fernando Budke <nandojve@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/pinctrl.h>

#include <zephyr/dt-bindings/pinctrl/bflb-common-pinctrl.h>

#if defined(CONFIG_SOC_SERIES_BL60X)
#include <zephyr/dt-bindings/pinctrl/bl60x-pinctrl.h>
#elif defined(CONFIG_SOC_SERIES_BL61X)
#include <zephyr/dt-bindings/pinctrl/bl61x-pinctrl.h>
#elif defined(CONFIG_SOC_SERIES_BL616CL)
#include <zephyr/dt-bindings/pinctrl/bl616cl-pinctrl.h>
#elif defined(CONFIG_SOC_SERIES_BL808)
#include <zephyr/dt-bindings/pinctrl/bl808-pinctrl.h>
#elif defined(CONFIG_SOC_SERIES_BL70X)
#include <zephyr/dt-bindings/pinctrl/bl70x-pinctrl.h>
#elif defined(CONFIG_SOC_SERIES_BL70XL)
#include <zephyr/dt-bindings/pinctrl/bl70xl-pinctrl.h>
#elif defined(CONFIG_SOC_QCR373)
#include <zephyr/dt-bindings/pinctrl/qcr373-pinctrl.h>
#else
#error "Unsupported Platform"
#endif

void pinctrl_bflb_configure_uart(uint8_t pin, uint8_t func);
void pinctrl_bflb_init_pin(pinctrl_soc_pin_t pin);
void pinctrl_bflb_configure_sf_pads(pinctrl_soc_pin_t pin);

#ifdef CONFIG_SOC_QCR373
int pinctrl_bflb_configure_ir_rx(pinctrl_soc_pin_t pin);
#endif

#if !defined(CONFIG_SOC_SERIES_BL60X)
void pinctrl_bflb_configure_clk_out(pinctrl_soc_pin_t pin);
#endif

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	uint8_t i;

	ARG_UNUSED(reg);

	for (i = 0U; i < pin_cnt; i++) {

		if ((BFLB_PINMUX_GET_FUN(pins[i]) & BFLB_PINMUX_FUN_MASK)
		    == BFLB_PINMUX_FUN_INST_uart0) {
			pinctrl_bflb_configure_uart(BFLB_PINMUX_GET_PIN(pins[i]),
			BFLB_PINMUX_GET_SIGNAL(pins[i]) + 4 * BFLB_PINMUX_GET_INST(pins[i]));
		}
#if !defined(CONFIG_SOC_SERIES_BL60X)
		if ((BFLB_PINMUX_GET_FUN(pins[i]) & BFLB_PINMUX_FUN_MASK)
		    == BFLB_PINMUX_FUN_INST_clock_out0) {
			pinctrl_bflb_configure_clk_out(pins[i]);
		}
#endif

		if ((BFLB_PINMUX_GET_FUN(pins[i]) & BFLB_PINMUX_FUN_MASK)
			== (BFLB_PINMUX_FUN_INST_sf1 & BFLB_PINMUX_FUN_MASK)) {
			pinctrl_bflb_configure_sf_pads(pins[i]);
		}

#ifdef CONFIG_SOC_QCR373
		if (((pins[i] >> BFLB_PINMUX_FUN_INST_POS) & BFLB_PINMUX_FUN_INST_MASK) ==
		    BFLB_PINMUX_FUN_INST_irrx) {
			int ret = pinctrl_bflb_configure_ir_rx(pins[i]);

			if (ret != 0) {
				return ret;
			}
		}
#endif

		/* gpio init*/
		pinctrl_bflb_init_pin(pins[i]);
	}

	return 0;
}
