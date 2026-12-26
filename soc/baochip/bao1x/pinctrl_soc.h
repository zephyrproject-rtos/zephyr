/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_BAOCHIP_BAO1X_PINCTRL_SOC_H_
#define ZEPHYR_SOC_BAOCHIP_BAO1X_PINCTRL_SOC_H_

#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/pinctrl/bao1x-pinctrl.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	/** Pin and function, see BAO1X_PINMUX() */
	uint16_t pinmux;
	/** Enable the pull-up */
	uint16_t pull_up: 1;
	/** Enable the output */
	uint16_t output_enable: 1;
	/** Disable the output */
	uint16_t input_enable: 1;
} pinctrl_soc_pin_t;

#define Z_PINCTRL_STATE_PIN_INIT(group, prop, idx)                                                 \
	{                                                                                          \
		.pinmux = DT_PROP_BY_IDX(group, prop, idx),                                        \
		.pull_up = DT_PROP(group, bias_pull_up),                                           \
		.output_enable = DT_PROP(group, output_enable),                                    \
		.input_enable = DT_PROP(group, input_enable),                                      \
	},

#define Z_PINCTRL_STATE_PINS_INIT(node_id, prop)                                                   \
	{DT_FOREACH_CHILD_VARGS(DT_PHANDLE(node_id, prop), DT_FOREACH_PROP_ELEM, pinmux,           \
				Z_PINCTRL_STATE_PIN_INIT)}

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SOC_BAOCHIP_BAO1X_PINCTRL_SOC_H_ */
