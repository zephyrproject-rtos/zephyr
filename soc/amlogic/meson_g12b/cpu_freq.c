/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/cpu_freq/cpu_freq.h>
#include <zephyr/cpu_freq/pstate.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/amlogic-meson-g12b-clk.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

LOG_MODULE_REGISTER(meson_cpu_freq, CONFIG_CPU_FREQ_LOG_LEVEL);

#define MESON_PSTATE(node)                                                                         \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(node, amlogic_g12b_pstate) != 0,                           \
		     DT_NODE_PATH(node) " must be an Amlogic G12B performance state");             \
	PSTATE_DT_DEFINE(node, &(const uint32_t){(uint32_t)DT_PROP(node, clock_frequency)})

DT_FOREACH_CHILD_STATUS_OKAY(DT_PATH(performance_states), MESON_PSTATE)

#define CPU_CLK UINT_TO_POINTER(MESON_G12B_CLK_CPU)

static const struct device *const clkc = DEVICE_DT_GET(DT_INST(0, amlogic_g12b_clkc));
static uint32_t boot_hz;

static int meson_cpu_freq_init(void)
{
	if (!device_is_ready(clkc)) {
		LOG_ERR_DEVICE_NOT_READY(clkc);
		return -ENODEV;
	}

	return clock_control_get_rate(clkc, CPU_CLK, &boot_hz);
}

SYS_INIT(meson_cpu_freq_init, PRE_KERNEL_2, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

int cpu_freq_pstate_set(const struct pstate *state)
{
	const uint32_t *rate;

	if ((state == NULL) || (state->config == NULL)) {
		return -EINVAL;
	}
	if (boot_hz == 0U) {
		return -ENODEV;
	}

	rate = state->config;
	if (*rate > boot_hz) {
		LOG_WRN_ONCE("Limiting CPU performance states to the boot rate of %u Hz", boot_hz);
		rate = &boot_hz;
	}
	return clock_control_set_rate(clkc, CPU_CLK, UINT_TO_POINTER(*rate));
}
