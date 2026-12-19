/*
 * Copyright (c) 2025 TOKITA Hiroshi
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_BRCM_BCM2712_PINCTRL_SOC_H_
#define ZEPHYR_SOC_BRCM_BCM2712_PINCTRL_SOC_H_

#include <zephyr/drivers/pinctrl/pinctrl_bcm2712_common.h>
#include <zephyr/drivers/pinctrl/pinctrl_rp1_common.h>

enum bcm2712_pinctrl_kind {
	BCM2712_PINCTRL_SOC,
	BCM2712_PINCTRL_RP1,
};

struct bcm2712_composite_pinctrl_soc_pin {
	enum bcm2712_pinctrl_kind kind;
	union {
		struct brcm_bcm2712_pinctrl_pinconfig brcm_bcm2712_pinctrl;
		struct raspberrypi_rp1_pinctrl_pinconfig raspberrypi_rp1_pinctrl;
	};
};

typedef struct bcm2712_composite_pinctrl_soc_pin pinctrl_soc_pin_t;

#define Z_BCM2712_PINCTRL_PIN_INIT(node_id, prop, idx)                                             \
	{                                                                                          \
		.kind = BCM2712_PINCTRL_SOC,                                                       \
		.brcm_bcm2712_pinctrl = BRCM_BCM2712_PINCTRL_STATE_PIN_INIT(node_id, prop, idx),   \
	},

/* DT_BINDING_COMPAT_UPPER_TOKEN() selects these initializers by binding. */
#define Z_PINCTRL_INIT_BRCM_BCM2712_PINCTRL       Z_BCM2712_PINCTRL_PIN_INIT
#define Z_PINCTRL_INIT_BRCM_BCM2712_AON_PINCTRL   Z_BCM2712_PINCTRL_PIN_INIT
#define Z_PINCTRL_INIT_BRCM_BCM2712C0_PINCTRL     Z_BCM2712_PINCTRL_PIN_INIT
#define Z_PINCTRL_INIT_BRCM_BCM2712C0_AON_PINCTRL Z_BCM2712_PINCTRL_PIN_INIT
#define Z_PINCTRL_INIT_BRCM_BCM2712D0_PINCTRL     Z_BCM2712_PINCTRL_PIN_INIT
#define Z_PINCTRL_INIT_BRCM_BCM2712D0_AON_PINCTRL Z_BCM2712_PINCTRL_PIN_INIT

#define Z_PINCTRL_INIT_RASPBERRYPI_RP1_PINCTRL(node_id, prop, idx)                                 \
	{                                                                                          \
		.kind = BCM2712_PINCTRL_RP1,                                                       \
		.raspberrypi_rp1_pinctrl =                                                         \
			RASPBERRYPI_RP1_PINCTRL_STATE_PIN_INIT(node_id, prop, idx),                \
	},

#define Z_PINCTRL_STATE_PIN_INIT(node_id, prop, idx)                                               \
	UTIL_CAT(Z_PINCTRL_INIT_, DT_BINDING_COMPAT_UPPER_TOKEN(DT_GPARENT(node_id)))(node_id,     \
										      prop, idx)

#define Z_BCM2712_PINCTRL_STATE_INIT(node_id, prop, idx, unused)                                   \
	DT_FOREACH_CHILD_VARGS(DT_PHANDLE_BY_IDX(node_id, prop, idx), DT_FOREACH_PROP_ELEM,        \
			       pinmux, Z_PINCTRL_STATE_PIN_INIT)

#define Z_PINCTRL_STATE_PINS_INIT(node_id, prop)                                                   \
	{DT_FOREACH_PROP_ELEM_VARGS(node_id, prop, Z_BCM2712_PINCTRL_STATE_INIT, 0)}

#endif /* ZEPHYR_SOC_BRCM_BCM2712_PINCTRL_SOC_H_ */
