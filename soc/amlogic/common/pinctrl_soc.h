/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_AMLOGIC_COMMON_PINCTRL_SOC_H_
#define ZEPHYR_SOC_AMLOGIC_COMMON_PINCTRL_SOC_H_

/*
 * Amlogic SoC pinctrl entry point, included by the generic pinctrl subsystem
 * through the soc/amlogic/common include directory.
 */

#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/pinctrl/amlogic-pinctrl-common.h>
#include <zephyr/types.h>

typedef uint32_t pinctrl_soc_pin_t;

/*
 * A pin is its pinmux entry ORed with the group's bias and drive strength.
 * The bias properties are mutually exclusive; setting more than one yields
 * a multi-bit value that the decoder rejects with -EINVAL.
 */
/* clang-format off */
#define Z_PINCTRL_AMLOGIC_PIN_BIAS(group_id) \
	(COND_CODE_1(DT_PROP_OR(group_id, bias_disable, 0), \
		     (AMLOGIC_PIN_CFG_BIAS_DISABLE), (0U)) | \
	 COND_CODE_1(DT_PROP_OR(group_id, bias_pull_up, 0), \
		     (AMLOGIC_PIN_CFG_BIAS_PULL_UP), (0U)) | \
	 COND_CODE_1(DT_PROP_OR(group_id, bias_pull_down, 0), \
		     (AMLOGIC_PIN_CFG_BIAS_PULL_DOWN), (0U)))
/* clang-format on */

#define Z_PINCTRL_AMLOGIC_PIN_DRV(group_id)                                                        \
	COND_CODE_1(DT_NODE_HAS_PROP(group_id, drive_strength_microamp), \
		    (AMLOGIC_PIN_CFG_DRV(AMLOGIC_DRV_LEVEL_FROM_UA( \
			     DT_PROP(group_id, drive_strength_microamp)))), (0U))

#define Z_PINCTRL_STATE_PIN_INIT(group_id, prop, idx)                                              \
	(DT_PROP_BY_IDX(group_id, prop, idx) | Z_PINCTRL_AMLOGIC_PIN_BIAS(group_id) |              \
	 Z_PINCTRL_AMLOGIC_PIN_DRV(group_id)),

/* pinctrl-N may reference multiple state nodes, each with group children. */
#define Z_PINCTRL_AMLOGIC_STATE_PINS(state_id, prop, idx, unused)                                  \
	DT_FOREACH_CHILD_VARGS(DT_PHANDLE_BY_IDX(state_id, prop, idx), DT_FOREACH_PROP_ELEM,       \
			       pinmux, Z_PINCTRL_STATE_PIN_INIT)

#define Z_PINCTRL_STATE_PINS_INIT(node_id, prop)                                                   \
	{DT_FOREACH_PROP_ELEM_VARGS(node_id, prop, Z_PINCTRL_AMLOGIC_STATE_PINS, 0)}

#endif /* ZEPHYR_SOC_AMLOGIC_COMMON_PINCTRL_SOC_H_ */
