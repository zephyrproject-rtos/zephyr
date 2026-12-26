/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_ROCKCHIP_RV1106_PINCTRL_SOC_H_
#define ZEPHYR_SOC_ROCKCHIP_RV1106_PINCTRL_SOC_H_

#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>

typedef struct {
	uint8_t bank;
	uint8_t pin;
	uint8_t function;
	uint8_t bias;
} pinctrl_soc_pin_t;

#define RV1106_BIAS_DISABLE BIT(0)
#define RV1106_BIAS_UP      BIT(1)
#define RV1106_BIAS_DOWN    BIT(2)

#define RV1106_PIN_INIT(node, prop, idx)                                                           \
	{                                                                                          \
		.bank = DT_PROP_BY_IDX(node, prop, idx) >> 16,                                     \
		.pin = (DT_PROP_BY_IDX(node, prop, idx) >> 8) & 0xff,                              \
		.function = DT_PROP_BY_IDX(node, prop, idx) & 0xff,                                \
		.bias = (DT_PROP(node, bias_disable) * RV1106_BIAS_DISABLE) |                      \
			(DT_PROP(node, bias_pull_up) * RV1106_BIAS_UP) |                           \
			(DT_PROP(node, bias_pull_down) * RV1106_BIAS_DOWN),                        \
	},

#define RV1106_STATE_INIT(node, prop, idx, unused)                                                 \
	DT_FOREACH_CHILD_VARGS(DT_PHANDLE_BY_IDX(node, prop, idx), DT_FOREACH_PROP_ELEM, pinmux,   \
			       RV1106_PIN_INIT)

#define Z_PINCTRL_STATE_PINS_INIT(node, prop)                                                      \
	{DT_FOREACH_PROP_ELEM_VARGS(node, prop, RV1106_STATE_INIT, 0)}

#endif /* ZEPHYR_SOC_ROCKCHIP_RV1106_PINCTRL_SOC_H_ */
