/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/cpu_freq/cpu_freq.h>
#include <zephyr/cpu_freq/pstate.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/amlogic-meson-g12b-clk.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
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

/* Coalesce timer requests without retaining the caller's P-state. */
static struct k_spinlock lock;
static uint32_t pending_hz;
static bool changing;

static bool meson_cpu_freq_transient(int ret)
{
	return (ret == -EBUSY) || (ret == -EAGAIN) || (ret == -ETIMEDOUT);
}

/* A zero request consumes the latest queued rate. Never hold the lock across the switch. */
static int meson_cpu_freq_apply(uint32_t request)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	uint32_t previous = pending_hz;
	uint32_t hz = (request == 0U) ? previous : request;
	int ret;

	if (changing || (hz == 0U)) {
		ret = changing ? -EBUSY : 0;
		k_spin_unlock(&lock, key);
		return ret;
	}
	changing = true;
	pending_hz = 0U;
	k_spin_unlock(&lock, key);

	ret = clock_control_set_rate(clkc, CPU_CLK, UINT_TO_POINTER(hz));

	key = k_spin_lock(&lock);
	changing = false;
	/* A failed synchronous call must not discard a pending policy request. */
	if ((pending_hz == 0U) && (ret != 0) &&
	    ((request != 0U) || meson_cpu_freq_transient(ret))) {
		pending_hz = previous;
	}
	k_spin_unlock(&lock, key);
	return ret;
}

static void meson_cpu_freq_update(struct k_work *work)
{
	static bool retrying;
	int ret = meson_cpu_freq_apply(0U);

	/* The policy caches accepted requests. Back off until the clock is available. */
	if (meson_cpu_freq_transient(ret)) {
		int delay = retrying ? MAX(CONFIG_CPU_FREQ_INTERVAL_MS, 1) : 1;

		retrying = true;
		ret = k_work_schedule(k_work_delayable_from_work(work), K_MSEC(delay));
	} else {
		retrying = false;
	}
	if (ret < 0) {
		LOG_ERR("Failed to update CPU frequency (%d)", ret);
	}
}

int cpu_freq_pstate_set(const struct pstate *state)
{
	static K_WORK_DELAYABLE_DEFINE(update, meson_cpu_freq_update);
	const uint32_t *rate;
	int ret;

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

	if (*rate == 0U) {
		return -EINVAL;
	}
	if (!k_is_in_isr()) {
		return meson_cpu_freq_apply(*rate);
	}

	K_SPINLOCK(&lock) {
		pending_hz = *rate;
	}
	ret = k_work_reschedule(&update, K_NO_WAIT);
	return ret < 0 ? ret : 0;
}
