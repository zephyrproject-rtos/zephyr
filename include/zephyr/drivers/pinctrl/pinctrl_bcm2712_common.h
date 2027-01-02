/*
 * Copyright (c) 2025 TOKITA Hiroshi
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Common definitions for the Broadcom BCM2712 pinctrl driver.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_PINCTRL_PINCTRL_BCM2712_COMMON_H_
#define ZEPHYR_INCLUDE_DRIVERS_PINCTRL_PINCTRL_BCM2712_COMMON_H_

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/device.h>
#include <zephyr/dt-bindings/pinctrl/bcm2712-pinctrl.h>

/**
 * @cond INTERNAL_HIDDEN
 */

/* Initialize one BCM2712 pinctrl entry from a devicetree property item. */
#define BRCM_BCM2712_PINCTRL_STATE_PIN_INIT(node_id, prop, idx)                                    \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_GPARENT(node_id)),                                         \
		.pinmux = DT_PROP_BY_IDX(node_id, prop, idx),                                      \
		.pull = DT_PROP(node_id, bias_pull_up)     ? 2U                                    \
			: DT_PROP(node_id, bias_pull_down) ? 1U                                    \
							   : 0U,                                   \
		.set_pull = DT_PROP(node_id, bias_pull_up) || DT_PROP(node_id, bias_pull_down) ||  \
			    DT_PROP(node_id, bias_disable),                                        \
	}

/* Per-pin configuration container for BCM2712 pinctrl state data. */
struct brcm_bcm2712_pinctrl_pinconfig {
	const struct device *dev;
	uint32_t pinmux;
	uint8_t pull;
	bool set_pull;
};

#ifdef __cplusplus
extern "C" {
#endif

/* Apply one BCM2712 pin configuration entry. */
int brcm_bcm2712_pinctrl_configure_pin(const struct brcm_bcm2712_pinctrl_pinconfig *pin);

#ifdef __cplusplus
}
#endif

/**
 * @endcond
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_PINCTRL_PINCTRL_BCM2712_COMMON_H_ */
