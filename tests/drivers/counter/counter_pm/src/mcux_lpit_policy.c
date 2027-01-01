/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/counter.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/ztest.h>

#define COUNTER_NODE DT_ALIAS(counter_pm_counter)

static const struct device *const counter = DEVICE_DT_GET(COUNTER_NODE);
static const struct pm_state_info deep_sleep = PM_STATE_INFO_DT_INIT(DT_NODELABEL(deep_sleep));
static bool started;

static void wait_for_deep_sleep_available(void)
{
	zassert_true(WAIT_FOR(!pm_policy_state_lock_is_active(deep_sleep.state,
							     deep_sleep.substate_id),
			      100U * USEC_PER_MSEC, k_msleep(1)),
		     "Deep Sleep already locked before LPIT starts");
}

ZTEST(lpit_policy, test_running_channel_locks_deep_sleep)
{
	wait_for_deep_sleep_available();

	zassert_ok(counter_start(counter));
	started = true;
	zassert_true(pm_policy_state_lock_is_active(deep_sleep.state, deep_sleep.substate_id),
		     "running LPIT did not lock Deep Sleep");

	zassert_ok(counter_stop(counter));
	started = false;
	zassert_false(pm_policy_state_lock_is_active(deep_sleep.state, deep_sleep.substate_id),
		      "stopped LPIT kept Deep Sleep locked");
}

static void *setup(void)
{
	zassert_true(device_is_ready(counter), "%s: Counter not ready", counter->name);
	return NULL;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (started) {
		zexpect_ok(counter_stop(counter), "%s: cleanup", counter->name);
		started = false;
	}
}

ZTEST_SUITE(lpit_policy, NULL, setup, NULL, after, NULL);
