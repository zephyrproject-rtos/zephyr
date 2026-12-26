/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rockchip_rk3568_pinctrl

#include <errno.h>
#include <stdint.h>

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define RK3568_PMU_GRF_SIZE 0x10000U
#define RK3568_SYS_GRF_SIZE 0x10000U

#define RK3568_PMU_MUX_BASE     0x0000U
#define RK3568_PMU_PULL_BASE    0x0020U
#define RK3568_PMU_SCHMITT_BASE 0x0030U
#define RK3568_PMU_DRV_BASE     0x0070U

#define RK3568_SYS_MUX_BASE     0x0000U
#define RK3568_SYS_PULL_BASE    0x0080U
#define RK3568_SYS_SCHMITT_BASE 0x00c0U
#define RK3568_SYS_DRV_BASE     0x0200U

#define RK3568_PINCTRL_BANK_SIZE   32U
#define RK3568_PINCTRL_PIN_COUNT   160U
#define RK3568_PINCTRL_FUNCTION_MAX 15U
#define RK3568_PINCTRL_DRIVE_LEVEL_MAX 7U

#define RK3568_PULL_DISABLE 0U
#define RK3568_PULL_UP      1U
#define RK3568_PULL_DOWN    2U
#define RK3568_PULL_BUS_HOLD 3U

#define RK3568_SCHMITT_DISABLE 1U
#define RK3568_SCHMITT_ENABLE  2U

enum {
	RK3568_PINCTRL_ROUTE_PMU,
	RK3568_PINCTRL_ROUTE_SYS,
};

struct rk3568_mux_route {
	uint8_t bank;
	uint8_t pin;
	uint8_t function;
	uint8_t location;
	uint16_t reg;
	uint32_t val;
};

#define RK3568_ROUTE(b, p, f, l, r, v)                                                           \
	{ .bank = (b), .pin = (p), .function = (f), .location = (l), .reg = (r), .val = (v) }

/* Mux route registers used by alternate pin functions. */
static const struct rk3568_mux_route rk3568_mux_routes[] = {
	RK3568_ROUTE(0, 15, 1, RK3568_PINCTRL_ROUTE_PMU, 0x0110, 0x00030000U),
	RK3568_ROUTE(0, 23, 2, RK3568_PINCTRL_ROUTE_PMU, 0x0110, 0x00030001U),
	RK3568_ROUTE(0, 16, 1, RK3568_PINCTRL_ROUTE_PMU, 0x0110, 0x000c0000U),
	RK3568_ROUTE(0, 13, 4, RK3568_PINCTRL_ROUTE_PMU, 0x0110, 0x000c0004U),
	RK3568_ROUTE(0, 17, 1, RK3568_PINCTRL_ROUTE_PMU, 0x0110, 0x00300000U),
	RK3568_ROUTE(0, 14, 4, RK3568_PINCTRL_ROUTE_PMU, 0x0110, 0x00300010U),
	RK3568_ROUTE(0, 11, 2, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x00010000U),
	RK3568_ROUTE(2, 1, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x00010001U),
	RK3568_ROUTE(1, 1, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x00040000U),
	RK3568_ROUTE(4, 19, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x00040004U),
	RK3568_ROUTE(4, 13, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x00100000U),
	RK3568_ROUTE(2, 10, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x00100010U),
	RK3568_ROUTE(4, 20, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x00400000U),
	RK3568_ROUTE(0, 18, 2, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x00400040U),
	RK3568_ROUTE(3, 9, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x01000000U),
	RK3568_ROUTE(4, 7, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x01000100U),
	RK3568_ROUTE(4, 25, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x04000000U),
	RK3568_ROUTE(0, 23, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x04000400U),
	RK3568_ROUTE(0, 14, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x40000000U),
	RK3568_ROUTE(4, 12, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0300, 0x40004000U),
	RK3568_ROUTE(1, 0, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0304, 0x00010000U),
	RK3568_ROUTE(3, 14, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0304, 0x00010001U),
	RK3568_ROUTE(4, 10, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0304, 0x00040000U),
	RK3568_ROUTE(2, 9, 2, RK3568_PINCTRL_ROUTE_SYS, 0x0304, 0x00040004U),
	RK3568_ROUTE(3, 12, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0304, 0x00100000U),
	RK3568_ROUTE(4, 24, 2, RK3568_PINCTRL_ROUTE_SYS, 0x0304, 0x00100010U),
	RK3568_ROUTE(3, 9, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0304, 0x40000000U),
	RK3568_ROUTE(1, 29, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0304, 0x40004000U),
	RK3568_ROUTE(3, 10, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x00010000U),
	RK3568_ROUTE(1, 30, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x00010001U),
	RK3568_ROUTE(3, 13, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x00040000U),
	RK3568_ROUTE(2, 1, 2, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x00040004U),
	RK3568_ROUTE(3, 14, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x00100000U),
	RK3568_ROUTE(4, 16, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x00100010U),
	RK3568_ROUTE(3, 15, 2, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x00400000U),
	RK3568_ROUTE(4, 21, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x00400040U),
	RK3568_ROUTE(3, 16, 2, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x01000000U),
	RK3568_ROUTE(4, 22, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x01000100U),
	RK3568_ROUTE(3, 20, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x04000000U),
	RK3568_ROUTE(4, 18, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x04000400U),
	RK3568_ROUTE(3, 21, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x10000000U),
	RK3568_ROUTE(4, 19, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x10001000U),
	RK3568_ROUTE(3, 26, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x40000000U),
	RK3568_ROUTE(3, 5, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0308, 0x40004000U),
	RK3568_ROUTE(0, 13, 2, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x00010000U),
	RK3568_ROUTE(2, 27, 3, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x00010001U),
	RK3568_ROUTE(2, 13, 3, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x00040000U),
	RK3568_ROUTE(3, 19, 3, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x00040004U),
	RK3568_ROUTE(2, 17, 4, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x00100000U),
	RK3568_ROUTE(3, 0, 3, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x00100010U),
	RK3568_ROUTE(4, 11, 4, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x00400000U),
	RK3568_ROUTE(4, 18, 2, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x00400040U),
	RK3568_ROUTE(2, 12, 2, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x01000000U),
	RK3568_ROUTE(3, 30, 4, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x01000100U),
	RK3568_ROUTE(0, 25, 1, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x04000000U),
	RK3568_ROUTE(1, 29, 2, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x04000400U),
	RK3568_ROUTE(1, 1, 2, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x10000000U),
	RK3568_ROUTE(3, 15, 4, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x10001000U),
	RK3568_ROUTE(1, 6, 2, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x40000000U),
	RK3568_ROUTE(3, 10, 4, RK3568_PINCTRL_ROUTE_SYS, 0x030c, 0x40004000U),
	RK3568_ROUTE(2, 2, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00010000U),
	RK3568_ROUTE(3, 18, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00010001U),
	RK3568_ROUTE(2, 4, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00040000U),
	RK3568_ROUTE(1, 29, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00040004U),
	RK3568_ROUTE(2, 6, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00300000U),
	RK3568_ROUTE(3, 20, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00300010U),
	RK3568_ROUTE(4, 2, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00300020U),
	RK3568_ROUTE(2, 21, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00400000U),
	RK3568_ROUTE(2, 31, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x00400040U),
	RK3568_ROUTE(2, 8, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x03000000U),
	RK3568_ROUTE(4, 21, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x03000100U),
	RK3568_ROUTE(4, 4, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x03000200U),
	RK3568_ROUTE(1, 2, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x0c000000U),
	RK3568_ROUTE(3, 22, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x0c000400U),
	RK3568_ROUTE(2, 24, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x0c000800U),
	RK3568_ROUTE(2, 17, 1, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x10000000U),
	RK3568_ROUTE(4, 14, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x10001000U),
	RK3568_ROUTE(3, 2, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x40000000U),
	RK3568_ROUTE(4, 18, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0310, 0x40004000U),
	RK3568_ROUTE(1, 4, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00030000U),
	RK3568_ROUTE(1, 6, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00030000U),
	RK3568_ROUTE(3, 30, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00030001U),
	RK3568_ROUTE(4, 0, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00030001U),
	RK3568_ROUTE(3, 20, 5, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00030002U),
	RK3568_ROUTE(0, 5, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x000c0000U),
	RK3568_ROUTE(2, 24, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x000c0004U),
	RK3568_ROUTE(1, 8, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x000c0008U),
	RK3568_ROUTE(0, 4, 3, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00300000U),
	RK3568_ROUTE(2, 26, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00300010U),
	RK3568_ROUTE(1, 5, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00300020U),
	RK3568_ROUTE(0, 6, 2, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00c00000U),
	RK3568_ROUTE(2, 28, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00c00040U),
	RK3568_ROUTE(4, 18, 4, RK3568_PINCTRL_ROUTE_SYS, 0x0314, 0x00c00080U),
};

#define RK3568_PINCTRL_BIAS_COUNT(node_id)                                                         \
	(DT_PROP(node_id, bias_disable) + DT_PROP(node_id, bias_pull_down) +                       \
	 DT_PROP(node_id, bias_pull_up))

#define RK3568_PINCTRL_ASSERT_GROUP(node_id)                                                       \
	BUILD_ASSERT(RK3568_PINCTRL_BIAS_COUNT(node_id) <= 1,                                      \
		     "RK3568 pinctrl group must specify at most one bias property");

#define RK3568_PINCTRL_ASSERT_STATE(node_id, unused)                                               \
	DT_FOREACH_CHILD(node_id, RK3568_PINCTRL_ASSERT_GROUP)

#define RK3568_PINCTRL_ASSERT_CONTROLLER(node_id)                                                  \
	DT_FOREACH_CHILD_VARGS(node_id, RK3568_PINCTRL_ASSERT_STATE, 0)

DT_FOREACH_STATUS_OKAY(rockchip_rk3568_pinctrl, RK3568_PINCTRL_ASSERT_CONTROLLER)

static void rk3568_write_field(uintptr_t base, uint32_t reg, uint32_t bit, uint32_t width,
			       uint32_t value)
{
	uint32_t mask = (UINT32_C(1) << width) - 1U;
	uint32_t data;

	mask <<= bit;
	data = (value << bit) & mask;
	sys_write32((mask << 16U) | data, base + (uintptr_t)reg);
}

static int rk3568_set_pull(uint8_t pin, uint8_t bias, uintptr_t pmu_base, uintptr_t sys_base)
{
	uint8_t bank = (uint8_t)(pin / RK3568_PINCTRL_BANK_SIZE);
	uint8_t local = (uint8_t)(pin % RK3568_PINCTRL_BANK_SIZE);
	uintptr_t base;
	uint32_t reg;
	uint32_t value;

	if (bias == RK3568_PINCTRL_BIAS_NONE) {
		return 0;
	}

	switch (bias) {
	case RK3568_PINCTRL_BIAS_DISABLE:
		value = RK3568_PULL_DISABLE;
		break;
	case RK3568_PINCTRL_BIAS_PULL_UP:
		/* GPIO0_D3..D6 encode pull-up with the bus-hold value on RK3568. */
		value = ((bank == 0U) && (local >= 27U) && (local <= 30U)) ? RK3568_PULL_BUS_HOLD
									   : RK3568_PULL_UP;
		break;
	case RK3568_PINCTRL_BIAS_PULL_DOWN:
		value = RK3568_PULL_DOWN;
		break;
	default:
		return -EINVAL;
	}

	if (bank == 0U) {
		base = pmu_base;
		reg = RK3568_PMU_PULL_BASE + ((uint32_t)local / 8U) * 4U;
	} else {
		base = sys_base;
		reg = RK3568_SYS_PULL_BASE + (uint32_t)(bank - 1U) * 0x10U +
		      ((uint32_t)local / 8U) * 4U;
	}

	rk3568_write_field(base, reg, ((uint32_t)local % 8U) * 2U, 2U, value);

	return 0;
}

static int rk3568_set_drive(uint8_t pin, uint8_t level, uint8_t flags, uintptr_t pmu_base,
			    uintptr_t sys_base)
{
	uint8_t bank = (uint8_t)(pin / RK3568_PINCTRL_BANK_SIZE);
	uint8_t local = (uint8_t)(pin % RK3568_PINCTRL_BANK_SIZE);
	uintptr_t base;
	uint32_t reg;
	uint32_t value;

	if ((flags & RK3568_PINCTRL_DRIVE_ENABLE) == 0U) {
		return 0;
	}

	if (level > RK3568_PINCTRL_DRIVE_LEVEL_MAX) {
		return -EINVAL;
	}

	value = (UINT32_C(1) << (level + 1U)) - 1U;

	if (bank == 0U) {
		base = pmu_base;
		reg = RK3568_PMU_DRV_BASE + ((uint32_t)local / 2U) * 4U;
	} else {
		base = sys_base;
		reg = RK3568_SYS_DRV_BASE + (uint32_t)(bank - 1U) * 0x40U +
		      ((uint32_t)local / 2U) * 4U;
	}

	rk3568_write_field(base, reg, ((uint32_t)local % 2U) * 8U, 8U, value);

	return 0;
}

static int rk3568_set_schmitt(uint8_t pin, uint8_t flags, uintptr_t pmu_base, uintptr_t sys_base)
{
	uint8_t bank = (uint8_t)(pin / RK3568_PINCTRL_BANK_SIZE);
	uint8_t local = (uint8_t)(pin % RK3568_PINCTRL_BANK_SIZE);
	bool enable = (flags & RK3568_PINCTRL_SCHMITT_ENABLE) != 0U;
	bool disable = (flags & RK3568_PINCTRL_SCHMITT_DISABLE) != 0U;
	uintptr_t base;
	uint32_t reg;
	uint32_t value;

	if (!enable && !disable) {
		return 0;
	}

	if (enable && disable) {
		return -EINVAL;
	}

	value = enable ? RK3568_SCHMITT_ENABLE : RK3568_SCHMITT_DISABLE;

	if (bank == 0U) {
		base = pmu_base;
		reg = RK3568_PMU_SCHMITT_BASE + ((uint32_t)local / 8U) * 4U;
	} else {
		base = sys_base;
		reg = RK3568_SYS_SCHMITT_BASE + (uint32_t)(bank - 1U) * 0x10U +
		      ((uint32_t)local / 8U) * 4U;
	}

	rk3568_write_field(base, reg, ((uint32_t)local % 8U) * 2U, 2U, value);

	return 0;
}

static int rk3568_set_mux(uint8_t pin, uint8_t function, uintptr_t pmu_base, uintptr_t sys_base)
{
	uint8_t bank = (uint8_t)(pin / RK3568_PINCTRL_BANK_SIZE);
	uint8_t local = (uint8_t)(pin % RK3568_PINCTRL_BANK_SIZE);
	uintptr_t base;
	uint32_t reg;

	if (bank == 0U) {
		base = pmu_base;
		reg = RK3568_PMU_MUX_BASE + ((uint32_t)local / 8U) * 8U +
		      (((uint32_t)local % 8U) / 4U) * 4U;
	} else {
		base = sys_base;
		reg = RK3568_SYS_MUX_BASE + (uint32_t)(bank - 1U) * 0x20U +
		      ((uint32_t)local / 8U) * 8U + (((uint32_t)local % 8U) / 4U) * 4U;
	}

	for (size_t i = 0; i < ARRAY_SIZE(rk3568_mux_routes); i++) {
		const struct rk3568_mux_route *route = &rk3568_mux_routes[i];

		if ((route->bank == bank) && (route->pin == local) &&
		    (route->function == function)) {
			uintptr_t route_base = (route->location == RK3568_PINCTRL_ROUTE_PMU)
						       ? pmu_base
						       : sys_base;

			sys_write32(route->val, route_base + (uintptr_t)route->reg);
		}
	}

	rk3568_write_field(base, reg, ((uint32_t)local % 4U) * 4U, 4U, function);

	return 0;
}

static int rk3568_validate_pin(const pinctrl_soc_pin_t *pin)
{
	if (pin->pin >= RK3568_PIN_COUNT) {
		return -EINVAL;
	}

	if (pin->function > RK3568_PINCTRL_FUNCTION_MAX) {
		return -EINVAL;
	}

	if (pin->bias > RK3568_PINCTRL_BIAS_PULL_UP) {
		return -EINVAL;
	}

	if ((pin->flags & RK3568_PINCTRL_DRIVE_ENABLE) != 0U) {
		if (pin->drive_strength_level > RK3568_PINCTRL_DRIVE_LEVEL_MAX) {
			return -EINVAL;
		}
	}

	if ((pin->flags & RK3568_PINCTRL_SCHMITT_ENABLE) != 0U &&
	    (pin->flags & RK3568_PINCTRL_SCHMITT_DISABLE) != 0U) {
		return -EINVAL;
	}

	return 0;
}

ZTESTABLE_STATIC int rk3568_pinctrl_configure_pin(const pinctrl_soc_pin_t *pin, uintptr_t pmu_base,
						  uintptr_t sys_base)
{
	static struct k_spinlock rk3568_pinctrl_lock;
	int ret = rk3568_validate_pin(pin);

	if (ret == 0) {
		k_spinlock_key_t key = k_spin_lock(&rk3568_pinctrl_lock);

		ret = rk3568_set_pull(pin->pin, (uint8_t)pin->bias, pmu_base, sys_base);
		if (ret == 0) {
			ret = rk3568_set_drive(pin->pin, pin->drive_strength_level, pin->flags,
					       pmu_base, sys_base);
		}
		if (ret == 0) {
			ret = rk3568_set_schmitt(pin->pin, pin->flags, pmu_base, sys_base);
		}
		if (ret == 0) {
			ret = rk3568_set_mux(pin->pin, pin->function, pmu_base, sys_base);
		}

		k_spin_unlock(&rk3568_pinctrl_lock, key);
	}

	return ret;
}

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "RK3568 pinctrl requires exactly one enabled instance");
BUILD_ASSERT(DT_REG_SIZE(DT_INST_PHANDLE(0, rockchip_pmu)) == RK3568_PMU_GRF_SIZE &&
		     DT_REG_SIZE(DT_INST_PHANDLE(0, rockchip_grf)) == RK3568_SYS_GRF_SIZE,
	     "RK3568 pinctrl requires two 64 KiB GRF syscon nodes");

static mm_reg_t rk3568_pmu_base;
static mm_reg_t rk3568_sys_base;

static int rk3568_pinctrl_init(void)
{
	device_map(&rk3568_pmu_base, DT_REG_ADDR(DT_INST_PHANDLE(0, rockchip_pmu)),
		   DT_REG_SIZE(DT_INST_PHANDLE(0, rockchip_pmu)), K_MEM_CACHE_NONE);
	device_map(&rk3568_sys_base, DT_REG_ADDR(DT_INST_PHANDLE(0, rockchip_grf)),
		   DT_REG_SIZE(DT_INST_PHANDLE(0, rockchip_grf)), K_MEM_CACHE_NONE);

	return 0;
}

SYS_INIT(rk3568_pinctrl_init, PRE_KERNEL_1, 0);

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	int ret = 0;

	ARG_UNUSED(reg);

	for (uint8_t i = 0U; (i < pin_cnt) && (ret == 0); i++) {
		ret = rk3568_pinctrl_configure_pin(&pins[i], (uintptr_t)rk3568_pmu_base,
						   (uintptr_t)rk3568_sys_base);
	}

	return ret;
}
