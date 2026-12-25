/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef MESON_DEVICE_SUBSYS_H_
#define MESON_DEVICE_SUBSYS_H_

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/clock/amlogic-meson-g12b-clk.h>
#include <zephyr/sys/util.h>

#include "device_subsys.h"

/* Exercise an unused UART in each domain, leaving the AO console running. */
static const struct device_subsys_data ee_clocks[] = {
	{.subsys = UINT_TO_POINTER(MESON_G12B_CLK_UART1)},
};

#if DT_HAS_COMPAT_STATUS_OKAY(amlogic_meson_g12a_aoclkc)
static const struct device_subsys_data ao_clocks[] = {
	{.subsys = UINT_TO_POINTER(MESON_G12B_AO_CLK_UART2)},
};
#endif /* DT_HAS_COMPAT_STATUS_OKAY(amlogic_meson_g12a_aoclkc) */

static const struct device_data devices[] = {
	{
		.dev = DEVICE_DT_GET_ONE(amlogic_g12b_clkc),
		.subsys_data = ee_clocks,
		.subsys_cnt = ARRAY_SIZE(ee_clocks),
	},
#if DT_HAS_COMPAT_STATUS_OKAY(amlogic_meson_g12a_aoclkc)
	{
		.dev = DEVICE_DT_GET_ONE(amlogic_meson_g12a_aoclkc),
		.subsys_data = ao_clocks,
		.subsys_cnt = ARRAY_SIZE(ao_clocks),
	},
#endif /* DT_HAS_COMPAT_STATUS_OKAY(amlogic_meson_g12a_aoclkc) */
};

#endif /* MESON_DEVICE_SUBSYS_H_ */
