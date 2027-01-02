/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/ztest.h>

#define DOMAIN_NODE DT_NODELABEL(test_soc_state_domain)
#define SYSTEM_NODE DT_NODELABEL(test_dev_soc_state_change)
#define RUNTIME_NODE DT_NODELABEL(test_runtime_child)

static const struct device *const domain = DEVICE_DT_GET(DOMAIN_NODE);
static const struct device *const system_child = DEVICE_DT_GET(SYSTEM_NODE);
static const struct device *const runtime_child = DEVICE_DT_GET(RUNTIME_NODE);

struct child_data {
	enum pm_device_action actions[4];
	size_t count;
	size_t count_at_entry;
	int suspend_error;
	int turn_on_error;
};

static struct child_data system_data;
static struct child_data runtime_data;
static unsigned int state_entries[PM_STATE_COUNT];
static bool fail_next_turn_off;

static int child_action(const struct device *dev, enum pm_device_action action)
{
	struct child_data *data = dev->data;

	if (data->count < ARRAY_SIZE(data->actions)) {
		data->actions[data->count] = action;
	}
	data->count++;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		return data->suspend_error;
	case PM_DEVICE_ACTION_TURN_OFF:
		if (fail_next_turn_off) {
			fail_next_turn_off = false;
			return -EIO;
		}
		return 0;
	case PM_DEVICE_ACTION_TURN_ON:
		return data->turn_on_error;
	default:
		return 0;
	}
}

PM_DEVICE_DT_DEFINE(SYSTEM_NODE, child_action);
DEVICE_DT_DEFINE(SYSTEM_NODE, NULL, PM_DEVICE_DT_GET(SYSTEM_NODE), &system_data, NULL, POST_KERNEL,
		 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

PM_DEVICE_DT_DEFINE(RUNTIME_NODE, child_action);
DEVICE_DT_DEFINE(RUNTIME_NODE, NULL, PM_DEVICE_DT_GET(RUNTIME_NODE), &runtime_data, NULL,
		 POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(substate_id);

	if (state == PM_STATE_STANDBY) {
		system_data.count_at_entry = system_data.count;
		runtime_data.count_at_entry = runtime_data.count;
	}
	state_entries[state]++;
	k_cpu_idle();
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}

static void try_state(enum pm_state state, unsigned int expected_entries)
{
	const struct pm_state_info *info = pm_state_get(0, state, 0);
	unsigned int before = state_entries[state];

	system_data.count = 0;
	runtime_data.count = 0;
	zassert_not_null(info);
	zassert_true(pm_state_force(0, info));
	k_msleep(10);
	zexpect_equal(state_entries[state] - before, expected_entries, "unexpected state entry");
}

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED
static void check_runtime_state(enum pm_device_state expected_state, int expected_usage)
{
	enum pm_device_state state;

	zassert_ok(pm_device_state_get(runtime_child, &state));
	zexpect_equal(state, expected_state);
	zexpect_equal(pm_device_runtime_usage(runtime_child), expected_usage);
}

#ifdef CONFIG_PM_DEVICE_RUNTIME
ZTEST(power_domain_veto, test_domain_keeps_system_pm_ownership)
{
	zassert_false(pm_device_runtime_is_enabled(domain));

	int ret = pm_device_runtime_enable(domain);

	if (ret == 0) {
		zassert_ok(pm_device_runtime_disable(domain));
	}
	zexpect_equal(ret, -ENOTSUP);
}

ZTEST(power_domain_veto, test_active_runtime_child_vetoes)
{
	zassert_ok(pm_device_runtime_get(runtime_child));
	try_state(PM_STATE_STANDBY, 0);
	zexpect_equal(runtime_data.count, 0);
	check_runtime_state(PM_DEVICE_STATE_ACTIVE, 1);
	zassert_ok(pm_device_runtime_put(runtime_child));

	zassert_equal(system_data.count, 2);
	zexpect_equal(system_data.actions[0], PM_DEVICE_ACTION_SUSPEND);
	zexpect_equal(system_data.actions[1], PM_DEVICE_ACTION_RESUME);
}

ZTEST(power_domain_veto, test_active_runtime_child_allows_unlisted_state)
{
	zassert_ok(pm_device_runtime_get(runtime_child));
	try_state(PM_STATE_SUSPEND_TO_IDLE, 1);
	zexpect_equal(runtime_data.count, 0);
	check_runtime_state(PM_DEVICE_STATE_ACTIVE, 1);
	zassert_ok(pm_device_runtime_put(runtime_child));
}

ZTEST(power_domain_veto, test_pending_runtime_suspend_vetoes)
{
	zassert_ok(pm_device_runtime_get(runtime_child));
	zassert_ok(pm_device_runtime_put_async(runtime_child, K_MSEC(250)));
	check_runtime_state(PM_DEVICE_STATE_SUSPENDING, 0);
	try_state(PM_STATE_STANDBY, 0);
	zexpect_equal(runtime_data.count, 0);
	check_runtime_state(PM_DEVICE_STATE_SUSPENDING, 0);
	zassert_ok(pm_device_runtime_get(runtime_child));
	zassert_ok(pm_device_runtime_put(runtime_child));
}

ZTEST(power_domain_veto, test_busy_and_wakeup_enabled_children_veto)
{
	pm_device_busy_set(runtime_child);
	try_state(PM_STATE_STANDBY, 0);
	pm_device_busy_clear(runtime_child);
	zexpect_equal(runtime_data.count, 0);

	zassert_true(pm_device_wakeup_enable(runtime_child, true));
	try_state(PM_STATE_STANDBY, 0);
	zassert_true(pm_device_wakeup_enable(runtime_child, false));
	zexpect_equal(runtime_data.count, 0);
}

ZTEST(power_domain_veto, test_runtime_owner_sees_turn_on_failure)
{
	runtime_data.turn_on_error = -EIO;
	try_state(PM_STATE_STANDBY, 1);
	runtime_data.turn_on_error = 0;
	zexpect_equal(runtime_data.count, 2);
	check_runtime_state(PM_DEVICE_STATE_SUSPENDED, 0);

	int ret = pm_device_runtime_get(runtime_child);

	zexpect_equal(ret, -EAGAIN);
	if (ret == 0) {
		zassert_ok(pm_device_runtime_put(runtime_child));
	}

	try_state(PM_STATE_STANDBY, 1);
	zassert_ok(pm_device_runtime_get(runtime_child));
	zassert_ok(pm_device_runtime_put(runtime_child));
}
#endif /* CONFIG_PM_DEVICE_RUNTIME */

ZTEST(power_domain_veto, test_unsupported_system_suspend_vetoes_without_notifications)
{
	system_data.suspend_error = -ENOTSUP;
	try_state(PM_STATE_STANDBY, 0);
	system_data.suspend_error = 0;

	zassert_equal(system_data.count, 1);
	zexpect_equal(system_data.actions[0], PM_DEVICE_ACTION_SUSPEND);
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zexpect_equal(runtime_data.count, 0);
	} else {
		zassert_equal(runtime_data.count, 2);
		zexpect_equal(runtime_data.actions[0], PM_DEVICE_ACTION_SUSPEND);
		zexpect_equal(runtime_data.actions[1], PM_DEVICE_ACTION_RESUME);
	}
}

static void check_system_child_cycle(const struct child_data *data)
{
	static const enum pm_device_action actions[] = {
		PM_DEVICE_ACTION_SUSPEND,
		PM_DEVICE_ACTION_TURN_OFF,
		PM_DEVICE_ACTION_TURN_ON,
		PM_DEVICE_ACTION_RESUME,
	};

	zexpect_equal(data->count_at_entry, 2);
	zassert_equal(data->count, ARRAY_SIZE(actions));
	zexpect_mem_equal(data->actions, actions, sizeof(actions));
}

static void check_child_cycles(void)
{
	static const enum pm_device_action runtime_actions[] = {
		PM_DEVICE_ACTION_TURN_OFF,
		PM_DEVICE_ACTION_TURN_ON,
	};

	check_system_child_cycle(&system_data);
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zexpect_equal(runtime_data.count_at_entry, 1);
		zassert_equal(runtime_data.count, ARRAY_SIZE(runtime_actions));
		zexpect_mem_equal(runtime_data.actions, runtime_actions, sizeof(runtime_actions));
		check_runtime_state(PM_DEVICE_STATE_SUSPENDED, 0);
	} else {
		check_system_child_cycle(&runtime_data);
	}
}

ZTEST(power_domain_veto, test_idle_children_can_cycle_without_changing_owners)
{
	for (int i = 0; i < 2; i++) {
		try_state(PM_STATE_STANDBY, 1);
		check_child_cycles();
		if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
			zassert_ok(pm_device_runtime_get(runtime_child));
			check_runtime_state(PM_DEVICE_STATE_ACTIVE, 1);
			zassert_ok(pm_device_runtime_put(runtime_child));
		}
	}
}

ZTEST(power_domain_veto, test_turn_off_failure_does_not_stop_transition)
{
	fail_next_turn_off = true;
	try_state(PM_STATE_STANDBY, 1);
	fail_next_turn_off = false;

	check_child_cycles();
}

ZTEST(power_domain_veto, test_system_child_not_resumed_after_turn_on_failure)
{
	enum pm_device_state state;

	system_data.turn_on_error = -EIO;
	try_state(PM_STATE_STANDBY, 1);
	system_data.turn_on_error = 0;

	zassert_ok(pm_device_state_get(system_child, &state));
	zexpect_equal(system_data.count, 3, "RESUME ran after failed TURN_ON");
	zexpect_equal(state, PM_DEVICE_STATE_SUSPENDED);

	if (state == PM_DEVICE_STATE_SUSPENDED) {
		try_state(PM_STATE_STANDBY, 1);
		zassert_ok(pm_device_action_run(system_child, PM_DEVICE_ACTION_RESUME));
	}
}
#else
ZTEST(power_domain_veto, test_runtime_domain_available_without_system_sweep)
{
	zassert_ok(pm_device_runtime_enable(domain), "veto must not prevent runtime ownership");
	zassert_ok(pm_device_runtime_get(runtime_child));
	try_state(PM_STATE_STANDBY, 1);
	zexpect_equal(system_data.count, 0);
	zexpect_equal(runtime_data.count, 0);
	zassert_ok(pm_device_runtime_put(runtime_child));
	zassert_ok(pm_device_runtime_disable(domain));
}
#endif /* CONFIG_PM_DEVICE_SYSTEM_MANAGED */

static void *setup(void)
{
	zassert_true(device_is_ready(domain));
	zassert_true(device_is_ready(system_child));
	zassert_true(device_is_ready(runtime_child));
	pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_ok(pm_device_runtime_disable(system_child));
		zassert_ok(pm_device_runtime_enable(runtime_child));
	}
	return NULL;
}

static void teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
}

ZTEST_SUITE(power_domain_veto, NULL, setup, NULL, NULL, teardown);
