/*
 * Copyright 2025-26 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/ztest.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>

#define TEST_DEV DT_NODELABEL(test_dev_soc_state_change)
#define TEST_ROLLBACK_DEV DT_NODELABEL(test_rollback_dev_soc_state_change)
#define TEST_ISR_DEV DT_NODELABEL(test_isr_dev_soc_state_change)

static int testing_domain_on_notitication;
static int testing_domain_off_notitication;
static int testing_dev_suspend;
static int testing_dev_resume;
static bool testing_dev_fail_turn_on;
static int testing_suspend_error;
static int testing_state_entries;
static int testing_isr_dev_actions;

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(substate_id);

	testing_state_entries++;

	switch (testing_domain_off_notitication) {
	case 1:
		zassert_equal(state, PM_STATE_STANDBY, "Wrong system state %d", state);
		break;
	case 2:
		zassert_true(
			((state == PM_STATE_SUSPEND_TO_IDLE) || (state == PM_STATE_RUNTIME_IDLE)),
			"Wrong system state %d", state);
		break;
	default:
		break;
	}

	k_cpu_idle();
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}

static int dev_pm_action(const struct device *dev, enum pm_device_action pm_action)
{
	if (testing_suspend_error != 0) {
		if (pm_action == PM_DEVICE_ACTION_SUSPEND) {
			testing_dev_suspend++;
			if (testing_dev_suspend == 2) {
				return testing_suspend_error;
			}
		}

		if (pm_action == PM_DEVICE_ACTION_RESUME) {
			testing_dev_resume++;
		}

		return 0;
	}

	if (dev != DEVICE_DT_GET(TEST_DEV)) {
		return 0;
	}

	if (pm_action == PM_DEVICE_ACTION_TURN_ON) {
		testing_domain_on_notitication++;
		if (testing_dev_fail_turn_on) {
			return -EIO;
		}
	}

	if (pm_action == PM_DEVICE_ACTION_TURN_OFF) {
		testing_domain_off_notitication++;
	}

	if (pm_action == PM_DEVICE_ACTION_SUSPEND) {
		testing_dev_suspend++;
	}

	if (pm_action == PM_DEVICE_ACTION_RESUME) {
		testing_dev_resume++;
	}

	return 0;
}

PM_DEVICE_DT_DEFINE(TEST_DEV, dev_pm_action);
/* Same init priority as the domain: the init-entry ordinal still orders the
 * child after the domain (its power-domain dependency), while the device list
 * the suspend sweep walks has no such ordinal, so the domain is reached first
 * and suspends the still-active child, exercising the resume path.
 */
DEVICE_DT_DEFINE(TEST_DEV, NULL, PM_DEVICE_DT_GET(TEST_DEV), NULL, NULL, PRE_KERNEL_1,
		 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

PM_DEVICE_DT_DEFINE(TEST_ROLLBACK_DEV, dev_pm_action);
DEVICE_DT_DEFINE(TEST_ROLLBACK_DEV, NULL, PM_DEVICE_DT_GET(TEST_ROLLBACK_DEV), NULL, NULL,
		 PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

static int isr_dev_pm_action(const struct device *dev, enum pm_device_action action)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(action);

	testing_isr_dev_actions++;
	return 0;
}

PM_DEVICE_DT_DEFINE(TEST_ISR_DEV, isr_dev_pm_action, PM_DEVICE_ISR_SAFE);
DEVICE_DT_DEFINE(TEST_ISR_DEV, NULL, PM_DEVICE_DT_GET(TEST_ISR_DEV), NULL, NULL, PRE_KERNEL_1,
		 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

static void check_resumed(int expected)
{
	const struct device *dev = DEVICE_DT_GET(TEST_DEV);
	enum pm_device_state state;

	zassert_equal(testing_dev_suspend, expected);
	zassert_equal(testing_dev_resume, expected);
	zassert_ok(pm_device_state_get(dev, &state));
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);
}

static void check_not_resumed(int suspend_expected, int resume_expected)
{
	const struct device *dev = DEVICE_DT_GET(TEST_DEV);
	enum pm_device_state state;

	zassert_equal(testing_dev_suspend, suspend_expected);
	zassert_equal(testing_dev_resume, resume_expected);
	zassert_ok(pm_device_state_get(dev, &state));
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);
}

static void force_state_once(const struct pm_state_info *cpu_states, uint8_t num_states,
			     const struct pm_state_info *state)
{
	bool forced;

	for (uint8_t i = 0U; i < num_states; i++) {
		pm_policy_state_lock_get(cpu_states[i].state, cpu_states[i].substate_id);
	}

	forced = pm_state_force(_current_cpu->id, state);
	if (forced) {
		k_msleep(10);
	}

	for (uint8_t i = 0U; i < num_states; i++) {
		pm_policy_state_lock_put(cpu_states[i].state, cpu_states[i].substate_id);
	}

	zassert_true(forced, "failed to force state %d", state->state);
}

static void check_child_suspend_rejected(const struct pm_state_info *cpu_states,
					 uint8_t num_states,
					 const struct device *dev,
					 const struct device *rollback_dev,
					 int error)
{
	enum pm_device_state device_state;

	testing_dev_suspend = 0;
	testing_dev_resume = 0;
	testing_suspend_error = error;
	force_state_once(cpu_states, num_states, &cpu_states[2]);
	testing_suspend_error = 0;

	zassert_equal(testing_state_entries, 0, "entered state after child returned %d", error);
	zassert_equal(testing_domain_off_notitication, 0);
	zassert_equal(testing_dev_suspend, 2);
	zassert_equal(testing_dev_resume, 1);
	zassert_ok(pm_device_state_get(dev, &device_state));
	zassert_equal(device_state, PM_DEVICE_STATE_ACTIVE);
	zassert_ok(pm_device_state_get(rollback_dev, &device_state));
	zassert_equal(device_state, PM_DEVICE_STATE_ACTIVE);
	zassert_false(atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED));
	zassert_false(
		atomic_test_bit(&rollback_dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED));
	zassert_equal(pm_device_runtime_usage(dev), 1);
	zassert_equal(pm_device_runtime_usage(rollback_dev), 1);
}

ZTEST(power_domain_soc_state_change_1cpu, test_power_domain_soc_state_change)
{
	const struct pm_state_info *cpu_states, *state;
	const struct device *dev = DEVICE_DT_GET(TEST_DEV);
	const struct device *rollback_dev = DEVICE_DT_GET(TEST_ROLLBACK_DEV);
	enum pm_device_state device_state;
	int suspend_count;
	uint8_t num_states;

	num_states = pm_state_cpu_get_all(_current_cpu->id, &cpu_states);

	zassert_ok(pm_device_runtime_enable(dev));
	zassert_ok(pm_device_runtime_get(dev));
	zassert_ok(pm_device_runtime_enable(rollback_dev));
	zassert_ok(pm_device_runtime_get(rollback_dev));

	zassert_ok(pm_device_runtime_put_async(rollback_dev, K_SECONDS(10)));
	zassert_ok(pm_device_state_get(rollback_dev, &device_state));
	zassert_equal(device_state, PM_DEVICE_STATE_SUSPENDING);
	force_state_once(cpu_states, num_states, &cpu_states[2]);

	zassert_equal(testing_state_entries, 0,
		      "entered state while a child was still suspending");
	zassert_equal(testing_domain_off_notitication, 0);
	zassert_ok(pm_device_state_get(dev, &device_state));
	zassert_equal(device_state, PM_DEVICE_STATE_ACTIVE);
	zassert_ok(pm_device_state_get(rollback_dev, &device_state));
	zassert_equal(device_state, PM_DEVICE_STATE_SUSPENDING);
	zassert_false(atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED));
	zassert_false(
		atomic_test_bit(&rollback_dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED));
	zassert_ok(pm_device_runtime_get(rollback_dev));
	zassert_ok(pm_device_state_get(rollback_dev, &device_state));
	zassert_equal(device_state, PM_DEVICE_STATE_ACTIVE);
	zassert_equal(pm_device_runtime_usage(rollback_dev), 1);

	check_child_suspend_rejected(cpu_states, num_states, dev, rollback_dev, -EBUSY);
	check_child_suspend_rejected(cpu_states, num_states, dev, rollback_dev, -ENOTSUP);

	testing_dev_suspend = 0;
	testing_dev_resume = 0;
	zassert_true(atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND));
	suspend_count = testing_dev_suspend;
	zassert_ok(pm_device_runtime_put_async(dev, K_NO_WAIT));
	k_msleep(10);
	zassert_equal(testing_dev_suspend, suspend_count,
		      "async put repeated an existing suspend");
	zassert_false(atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));
	zassert_ok(pm_device_runtime_put(rollback_dev));
	zassert_ok(pm_device_runtime_disable(rollback_dev));
	zassert_ok(pm_device_runtime_disable(dev));
	testing_dev_suspend = 0;
	testing_dev_resume = 0;

	state = &cpu_states[2];
	/* Sleep to transition to STATE: STANDBY */
	k_usleep(state->min_residency_us + state->exit_latency_us);

	zassert_equal(testing_domain_on_notitication, 1);
	zassert_equal(testing_domain_off_notitication, 1);
	check_resumed(1);

	state = &cpu_states[1];
	/* Sleep to transition to STATE: SUSPEND-TO-IDLE */
	k_usleep(state->min_residency_us + state->exit_latency_us);

	zassert_equal(testing_domain_on_notitication, 2);
	zassert_equal(testing_domain_off_notitication, 2);
	check_resumed(2);

	state = &cpu_states[0];
	/* Sleep to transition to STATE: RUNTIME-IDLE */
	k_usleep(state->min_residency_us + state->exit_latency_us);

	/* The domain notification flags should remain the same as RUNTIME-IDLE
	 * is not listed as an ON/OFF power state in device-tree.
	 */
	zassert_equal(testing_domain_on_notitication, 2);
	zassert_equal(testing_domain_off_notitication, 2);
	check_resumed(2);

	zassert_ok(pm_device_runtime_enable(dev));
	zassert_ok(pm_device_runtime_get(dev));
	testing_dev_fail_turn_on = true;

	state = &cpu_states[2];
	force_state_once(cpu_states, num_states, state);

	zassert_equal(testing_domain_on_notitication, 3);
	zassert_equal(testing_domain_off_notitication, 3);
	check_not_resumed(4, 3);
	zassert_equal(pm_device_runtime_usage(dev), 1);
	zassert_true(atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_TURN_ON_FAILED));

	testing_dev_fail_turn_on = false;
	suspend_count = testing_dev_suspend;
	zassert_ok(pm_device_runtime_put(dev));
	zassert_equal(testing_dev_suspend, suspend_count,
		      "put repeated suspend after failed turn on");
	zassert_equal(pm_device_runtime_usage(dev), 0);
	zassert_true(atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_TURN_ON_FAILED));

	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_TURN_OFF));
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_TURN_ON));
	zassert_ok(pm_device_runtime_disable(dev));
}

ZTEST(power_domain_soc_state_change_1cpu, test_isr_safe_put_after_external_suspend)
{
	const struct device *dev = DEVICE_DT_GET(TEST_ISR_DEV);
	enum pm_device_state state;
	int action_count;

	zassert_ok(pm_device_runtime_enable(dev));
	zassert_ok(pm_device_runtime_get(dev));
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND));
	action_count = testing_isr_dev_actions;

	zassert_ok(pm_device_runtime_put(dev));
	zassert_equal(testing_isr_dev_actions, action_count,
		      "ISR-safe put repeated an existing suspend");
	zassert_equal(pm_device_runtime_usage(dev), 0);
	zassert_ok(pm_device_state_get(dev, &state));
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);

	zassert_ok(pm_device_runtime_disable(dev));
}

ZTEST_SUITE(power_domain_soc_state_change_1cpu, NULL, NULL, ztest_simple_1cpu_before,
	    ztest_simple_1cpu_after, NULL);
