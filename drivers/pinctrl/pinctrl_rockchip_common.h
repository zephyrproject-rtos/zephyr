/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_PINCTRL_PINCTRL_ROCKCHIP_COMMON_H_
#define ZEPHYR_DRIVERS_PINCTRL_PINCTRL_ROCKCHIP_COMMON_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/*
 * Shared helpers for Rockchip pin controllers. Each register exposes 16
 * writable data bits in [15:0] and the matching write mask in [31:16].
 */

#define ROCKCHIP_PINCTRL_BIAS_COUNT(node_id)                                                      \
	(DT_PROP(node_id, bias_disable) + DT_PROP(node_id, bias_pull_down) +                       \
	 DT_PROP(node_id, bias_pull_up))

#define ROCKCHIP_PINCTRL_ASSERT_GROUP(node_id)                                                     \
	BUILD_ASSERT(ROCKCHIP_PINCTRL_BIAS_COUNT(node_id) <= 1,                                    \
		     "Rockchip pinctrl group must specify at most one bias property");             \
	BUILD_ASSERT(!(DT_PROP(node_id, input_schmitt_enable) &&                                   \
		       DT_PROP(node_id, input_schmitt_disable)),                                   \
		     "Rockchip pinctrl group must not both enable and disable Schmitt trigger");

#define ROCKCHIP_PINCTRL_ASSERT_STATE(node_id, unused)                                             \
	DT_FOREACH_CHILD(node_id, ROCKCHIP_PINCTRL_ASSERT_GROUP)

#define ROCKCHIP_PINCTRL_ASSERT_CONTROLLER(node_id)                                                \
	DT_FOREACH_CHILD_VARGS(node_id, ROCKCHIP_PINCTRL_ASSERT_STATE, 0)

#define ROCKCHIP_PINCTRL_DECLARE_ASSERTIONS(compat)                                                \
	DT_FOREACH_STATUS_OKAY(compat, ROCKCHIP_PINCTRL_ASSERT_CONTROLLER)

static inline void rockchip_pinctrl_write_field(uintptr_t base, uint32_t reg, uint32_t bit,
						uint32_t width, uint32_t value)
{
	uint32_t mask = (UINT32_C(1) << width) - 1U;
	uint32_t data;

	mask <<= bit;
	data = (value << bit) & mask;
	sys_write32((mask << 16U) | data, base + (uintptr_t)reg);
}

static inline bool rockchip_pinctrl_schmitt_conflict(uint8_t flags, uint8_t schmitt_enable,
						     uint8_t schmitt_disable)
{
	return ((flags & schmitt_enable) != 0U) && ((flags & schmitt_disable) != 0U);
}

#endif /* ZEPHYR_DRIVERS_PINCTRL_PINCTRL_ROCKCHIP_COMMON_H_ */
