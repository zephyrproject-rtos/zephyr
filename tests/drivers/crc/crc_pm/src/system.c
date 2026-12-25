/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/atomic.h>

#include "crc_pm.h"

#define CRC_PM_STATE_TIMEOUT_US (100U * USEC_PER_MSEC)

static const struct pm_state_info sleep = PM_STATE_INFO_DT_INIT(DT_NODELABEL(sleep));
static const struct pm_state_info deep_sleep = PM_STATE_INFO_DT_INIT(DT_NODELABEL(deep_sleep));

const struct pm_state_info *pm_policy_next_state(uint8_t cpu, int32_t ticks)
{
	ARG_UNUSED(cpu);
	ARG_UNUSED(ticks);

	return NULL;
}

static bool state_locked(const struct pm_state_info *info)
{
	return pm_policy_state_lock_is_active(info->state, info->substate_id);
}

static void wait_for_deep_sleep_available(void)
{
	zassert_true(WAIT_FOR(!state_locked(&deep_sleep), CRC_PM_STATE_TIMEOUT_US, k_msleep(1)),
		     "Deep Sleep was already locked");
}

#ifndef CONFIG_PM_DEVICE
ZTEST(crc_pm_policy, test_transaction_locks_deep_sleep)
{
	wait_for_deep_sleep_available();
	crc_pm_begin_open();
	zassert_true(state_locked(&deep_sleep));
	zassert_false(state_locked(&sleep));
	crc_pm_finish_open();
	zassert_false(state_locked(&deep_sleep));

	crc_pm_begin_open();
	zassert_true(state_locked(&deep_sleep));
	zassert_equal(crc_update(crc_pm_dev, &crc_pm_ctx, NULL, 1), -EINVAL);
	zassert_false(state_locked(&deep_sleep));
}
#else
static enum pm_state requested_state;
static atomic_t crc_state_at_entry;
static atomic_t state_exited;

static void state_entry(enum pm_state state)
{
	if (state == requested_state) {
		enum pm_device_state crc_state;
		int ret = pm_device_state_get(crc_pm_dev, &crc_state);

		atomic_set(&crc_state_at_entry, ret == 0 ? (atomic_val_t)crc_state : ret);
	}
}

static void state_exit(enum pm_state state)
{
	if (state == requested_state) {
		atomic_set(&state_exited, 1);
	}
}

static struct pm_notifier notifier = {
	.state_entry = state_entry,
	.state_exit = state_exit,
};

static void enter_state(const struct pm_state_info *info, enum pm_device_state expected)
{
	bool forced;
	bool exited;

	requested_state = info->state;
	atomic_set(&crc_state_at_entry, -EAGAIN);
	atomic_clear(&state_exited);

	pm_policy_state_lock_get(sleep.state, sleep.substate_id);
	pm_policy_state_lock_get(deep_sleep.state, deep_sleep.substate_id);
	pm_notifier_register(&notifier);
	forced = pm_state_force(0, info);
	exited = forced &&
		 WAIT_FOR(atomic_get(&state_exited) != 0, CRC_PM_STATE_TIMEOUT_US, k_msleep(1));
	pm_notifier_unregister(&notifier);
	pm_policy_state_lock_put(deep_sleep.state, deep_sleep.substate_id);
	pm_policy_state_lock_put(sleep.state, sleep.substate_id);

	zassert_true(forced, "Could not force state %d", info->state);
	zassert_true(exited, "State %d did not exit within 100 ms", info->state);
	zassert_equal(atomic_get(&crc_state_at_entry), expected,
		      "CRC state at entry was %ld, expected %d",
		      (long)atomic_get(&crc_state_at_entry), expected);
}

static void check_active_calculation_allows_sleep(void)
{
	wait_for_deep_sleep_available();
	crc_pm_begin_open();
	zassert_true(pm_device_is_busy(crc_pm_dev));
	zassert_true(state_locked(&deep_sleep), "Active CRC did not lock Deep Sleep");
	zassert_false(state_locked(&sleep), "Active CRC locked retained Sleep");

	enter_state(&sleep, PM_DEVICE_STATE_ACTIVE);
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_equal(pm_device_runtime_usage(crc_pm_dev), 1);
	}

	crc_pm_finish_open();
	zassert_false(pm_device_is_busy(crc_pm_dev));
	zassert_false(state_locked(&deep_sleep), "CRC finish did not unlock Deep Sleep");
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
		crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
	}
}

#ifdef CONFIG_PM_DEVICE_RUNTIME
ZTEST(crc_pm_system_runtime, test_active_calculation_allows_sleep)
{
	check_active_calculation_allows_sleep();
}

ZTEST(crc_pm_system_runtime, test_deep_sleep_recovery)
{
	wait_for_deep_sleep_available();
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);

	enter_state(&deep_sleep, PM_DEVICE_STATE_OFF);
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
	crc_pm_calculate();
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
}
#else
ZTEST(crc_pm_system, test_active_calculation_allows_sleep)
{
	check_active_calculation_allows_sleep();
}

ZTEST(crc_pm_system, test_deep_sleep_recovery)
{
	wait_for_deep_sleep_available();
	enter_state(&deep_sleep, PM_DEVICE_STATE_OFF);
	crc_pm_expect_state(PM_DEVICE_STATE_ACTIVE);
	crc_pm_calculate();
}
#endif /* CONFIG_PM_DEVICE_RUNTIME */
#endif /* CONFIG_PM_DEVICE */

static void *setup(void)
{
	zassert_true(device_is_ready(crc_pm_dev), "CRC device not ready");
#ifdef CONFIG_PM_DEVICE_RUNTIME
	zassert_true(pm_device_runtime_is_enabled(crc_pm_dev), "CRC Runtime PM not enabled");
#endif
	return NULL;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	crc_pm_cleanup();
}

#ifndef CONFIG_PM_DEVICE
ZTEST_SUITE(crc_pm_policy, NULL, setup, NULL, after, NULL);
#elif defined(CONFIG_PM_DEVICE_RUNTIME)
ZTEST_SUITE(crc_pm_system_runtime, NULL, setup, NULL, after, NULL);
#else
ZTEST_SUITE(crc_pm_system, NULL, setup, NULL, after, NULL);
#endif
