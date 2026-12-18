/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device_runtime.h>

#include "counter_pm.h"

static const struct device *const counter = DEVICE_DT_GET(COUNTER_PM_COUNTER_NODE);
#ifndef CONFIG_TEST_COUNTER_PM_RUNTIME
static const struct device *const owner = DEVICE_DT_GET(COUNTER_PM_OWNER_NODE);
#endif

static int wait_for_progress(void)
{
	k_timepoint_t deadline = sys_timepoint_calc(K_SECONDS(2));
	uint32_t initial;
	int ret = counter_get_value(counter, &initial);

	if (ret != 0) {
		return ret;
	}

	do {
		uint32_t ticks;

		k_msleep(1);
		ret = counter_get_value(counter, &ticks);
		if (ret != 0 || ticks != initial) {
			return ret;
		}
	} while (!sys_timepoint_expired(deadline));

	return -ETIMEDOUT;
}

static void expect_counter_progress(void)
{
	int ret;

	zassert_ok(counter_start(counter), "%s: start", counter->name);
	ret = wait_for_progress();
	zassert_ok(counter_stop(counter), "%s: stop", counter->name);
	zassert_ok(ret, "%s: counter did not advance", counter->name);
}

static void *setup(void)
{
	zassert_true(device_is_ready(counter), "%s: Counter not ready", counter->name);
#ifndef CONFIG_TEST_COUNTER_PM_RUNTIME
	zassert_true(device_is_ready(owner), "%s: PM owner not ready", owner->name);
#endif
	return NULL;
}

#ifdef CONFIG_TEST_COUNTER_PM_RUNTIME

static bool enabled_by_test;
static bool have_reference;

static void expect_runtime_idle(void)
{
	enum pm_device_state state;

	zassert_ok(pm_device_state_get(counter, &state), "%s: read PM state", counter->name);
	zassert_true(state == PM_DEVICE_STATE_SUSPENDED || state == PM_DEVICE_STATE_OFF,
		     "%s: unexpected idle PM state %d", counter->name, state);
}

static void set_runtime_active(bool active)
{
	int ret = active ? pm_device_runtime_get(counter) : pm_device_runtime_put(counter);

	zassert_ok(ret, "%s: %s runtime reference", counter->name, active ? "get" : "put");
	have_reference = active;
	if (active) {
		expect_pm_state(counter, PM_DEVICE_STATE_ACTIVE);
	} else {
		expect_runtime_idle();
	}
}

ZTEST(counter_pm, test_runtime_suspend_resume)
{
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE)) {
		zassert_true(pm_device_runtime_is_enabled(counter), "%s: Runtime PM not enabled",
			     counter->name);
	} else if (!pm_device_runtime_is_enabled(counter)) {
		zassert_ok(pm_device_runtime_enable(counter), "%s: enable Runtime PM",
			   counter->name);
		enabled_by_test = true;
	}
	expect_runtime_idle();

	set_runtime_active(true);
	expect_counter_progress();
	set_runtime_active(false);

	set_runtime_active(true);
	expect_counter_progress();
	set_runtime_active(false);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (have_reference) {
		int ret = pm_device_runtime_put(counter);

		zexpect_ok(ret, "%s: release test reference", counter->name);
		if (ret != 0) {
			return;
		}
		have_reference = false;
	}
	if (enabled_by_test) {
		int ret = pm_device_runtime_disable(counter);

		zexpect_ok(ret, "%s: disable Runtime PM", counter->name);
		enabled_by_test = ret != 0;
	}
}

#else

static bool suspended;

ZTEST(counter_pm, test_idle_suspend_resume)
{
	expect_pm_state(owner, PM_DEVICE_STATE_ACTIVE);
	expect_counter_progress();

	zassert_ok(pm_device_action_run(owner, PM_DEVICE_ACTION_SUSPEND), "%s: suspend",
		   owner->name);
	suspended = true;
	expect_pm_state(owner, PM_DEVICE_STATE_SUSPENDED);

	zassert_ok(pm_device_action_run(owner, PM_DEVICE_ACTION_RESUME), "%s: resume", owner->name);
	suspended = false;
	expect_pm_state(owner, PM_DEVICE_STATE_ACTIVE);
	expect_counter_progress();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (suspended) {
		int ret = pm_device_action_run(owner, PM_DEVICE_ACTION_RESUME);

		zexpect_ok(ret, "%s: resume during cleanup", owner->name);
		suspended = ret != 0;
	}
}

#endif /* CONFIG_TEST_COUNTER_PM_RUNTIME */

ZTEST_SUITE(counter_pm, NULL, setup, NULL, after, NULL);
