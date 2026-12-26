/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_ROCKCHIP_RK3568_PINCTRL_SOC_H_
#define ZEPHYR_SOC_ROCKCHIP_RK3568_PINCTRL_SOC_H_

#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/pinctrl/rockchip-rk3568.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum rk3568_pinctrl_bias {
	RK3568_PINCTRL_BIAS_NONE,
	RK3568_PINCTRL_BIAS_DISABLE,
	RK3568_PINCTRL_BIAS_PULL_DOWN,
	RK3568_PINCTRL_BIAS_PULL_UP,
} rk3568_pinctrl_bias_t;

#define RK3568_PIN_COUNT 160U

#define RK3568_PINCTRL_SCHMITT_ENABLE  BIT(0)
#define RK3568_PINCTRL_SCHMITT_DISABLE BIT(1)
#define RK3568_PINCTRL_DRIVE_ENABLE    BIT(2)

struct rk3568_pinctrl_soc_pin {
	uint8_t pin;
	uint8_t function;
	rk3568_pinctrl_bias_t bias;
	uint8_t drive_strength_level;
	uint8_t flags;
};

typedef struct rk3568_pinctrl_soc_pin pinctrl_soc_pin_t;

#define RK3568_DT_PIN(pinmux) ((RK3568_PINMUX_BANK(pinmux) * 32U) + RK3568_PINMUX_PIN(pinmux))

#define RK3568_DT_BIAS(node_id)                                                                    \
	(DT_PROP(node_id, bias_pull_up)     ? RK3568_PINCTRL_BIAS_PULL_UP                          \
	 : DT_PROP(node_id, bias_pull_down) ? RK3568_PINCTRL_BIAS_PULL_DOWN                        \
	 : DT_PROP(node_id, bias_disable)   ? RK3568_PINCTRL_BIAS_DISABLE                          \
					    : RK3568_PINCTRL_BIAS_NONE)

#define RK3568_DT_FLAGS(node_id)                                                                   \
	((DT_PROP(node_id, input_schmitt_enable) ? RK3568_PINCTRL_SCHMITT_ENABLE : 0U) |           \
	 (DT_PROP(node_id, input_schmitt_disable) ? RK3568_PINCTRL_SCHMITT_DISABLE : 0U) |         \
	 (DT_NODE_HAS_PROP(node_id, rockchip_drive_strength_level)                                 \
		  ? RK3568_PINCTRL_DRIVE_ENABLE                                                    \
		  : 0U))

#define RK3568_PINCTRL_STATE_PIN_INIT(node_id, prop, idx)                                          \
	{                                                                                          \
		.pin = (uint8_t)RK3568_DT_PIN(DT_PROP_BY_IDX(node_id, prop, idx)),                 \
		.function = (uint8_t)RK3568_PINMUX_FUNCTION(DT_PROP_BY_IDX(node_id, prop, idx)),   \
		.bias = (rk3568_pinctrl_bias_t)RK3568_DT_BIAS(node_id),                            \
		.drive_strength_level =                                                            \
			(uint8_t)DT_PROP_OR(node_id, rockchip_drive_strength_level, 0),            \
		.flags = (uint8_t)RK3568_DT_FLAGS(node_id),                                        \
	},

#define RK3568_PINCTRL_STATE_INIT(node_id, prop, idx, unused)                                      \
	DT_FOREACH_CHILD_VARGS(DT_PHANDLE_BY_IDX(node_id, prop, idx), DT_FOREACH_PROP_ELEM,        \
			       pinmux, RK3568_PINCTRL_STATE_PIN_INIT)

#define Z_PINCTRL_STATE_PINS_INIT(node_id, prop)                                                   \
	{DT_FOREACH_PROP_ELEM_VARGS(node_id, prop, RK3568_PINCTRL_STATE_INIT, 0)}

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SOC_ROCKCHIP_RK3568_PINCTRL_SOC_H_ */
