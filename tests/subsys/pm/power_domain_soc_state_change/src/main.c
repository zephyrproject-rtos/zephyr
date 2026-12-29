/*
 * Copyright 2025-26 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/ztest.h>

#define TEST_DOMAIN DEVICE_DT_GET(DT_NODELABEL(test_soc_state_domain))

struct child_data {
	int suspend_count;
	int resume_count;
	int turn_off_count;
	int turn_on_count;
	int suspend_error;
	int resume_error;
	int turn_on_error;
	unsigned int last_resume_order;
};

static const struct device *children[3];
static const struct pm_state_info *requested_state;
static unsigned int resume_order;
static unsigned int off_at_entry;
static int state_entries;
static enum pm_state last_state;

const struct pm_state_info *pm_policy_next_state(uint8_t cpu, int32_t ticks)
{
	const struct pm_state_info *state = requested_state;

	ARG_UNUSED(cpu);
	ARG_UNUSED(ticks);

	requested_state = NULL;
	return state;
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(substate_id);

	state_entries++;
	last_state = state;
	off_at_entry = 0;
	for (size_t i = 0; i < ARRAY_SIZE(children); i++) {
		enum pm_device_state child_state;

		if (pm_device_state_get(children[i], &child_state) == 0 &&
		    child_state == PM_DEVICE_STATE_OFF) {
			off_at_entry |= BIT(i);
		}
	}
	k_cpu_idle();
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}

static int child_pm_action(const struct device *dev, enum pm_device_action action)
{
	struct child_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		data->suspend_count++;
		return data->suspend_error;
	case PM_DEVICE_ACTION_RESUME:
		data->resume_count++;
		data->last_resume_order = ++resume_order;
		return data->resume_error;
	case PM_DEVICE_ACTION_TURN_OFF:
		data->turn_off_count++;
		return 0;
	case PM_DEVICE_ACTION_TURN_ON:
		data->turn_on_count++;
		return data->turn_on_error;
	default:
		return -ENOTSUP;
	}
}

#define TEST_CHILD_DEFINE(node_id, idx)                                                            \
	static struct child_data child_##idx;                                                      \
	PM_DEVICE_DT_DEFINE(node_id, child_pm_action);                                             \
	DEVICE_DT_DEFINE(node_id, NULL, PM_DEVICE_DT_GET(node_id), &child_##idx, NULL,             \
			 PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL)

TEST_CHILD_DEFINE(DT_NODELABEL(test_dev_soc_state_change), 0);
TEST_CHILD_DEFINE(DT_NODELABEL(test_dev_soc_state_change_1), 1);
TEST_CHILD_DEFINE(DT_NODELABEL(test_dev_soc_state_change_2), 2);

static void *test_setup(void)
{
	size_t count = 0;
	const device_handle_t *handles = device_supported_handles_get(TEST_DOMAIN, &count);

	/* Use traversal order to place a rejecting or pending child after an active one. */
	zassert_true(device_is_ready(TEST_DOMAIN));
	zassert_equal(count, ARRAY_SIZE(children));
	for (size_t i = 0; i < count; i++) {
		children[i] = device_from_handle(handles[i]);
		zassert_true(device_is_ready(children[i]));
		zassert_ok(pm_device_runtime_enable(children[i]));
	}

	return NULL;
}

static void test_before(void *fixture)
{
	ztest_simple_1cpu_before(fixture);
	state_entries = 0;
	last_state = PM_STATE_ACTIVE;
	resume_order = 0;
	for (size_t i = 0; i < ARRAY_SIZE(children); i++) {
		struct child_data *data = children[i]->data;

		*data = (struct child_data){0};
	}
}

static enum pm_device_state child_state(const struct device *dev)
{
	enum pm_device_state state;

	zassert_ok(pm_device_state_get(dev, &state));
	return state;
}

static void test_after(void *fixture)
{
	requested_state = NULL;

	for (size_t i = 0; i < ARRAY_SIZE(children); i++) {
		const struct device *dev = children[i];
		struct child_data *data = dev->data;
		enum pm_device_state state = child_state(dev);

		*data = (struct child_data){0};
		if (state == PM_DEVICE_STATE_SUSPENDING) {
			zassert_ok(pm_device_runtime_get(dev));
			state = child_state(dev);
		}

		if (state == PM_DEVICE_STATE_SUSPENDED && pm_device_runtime_usage(dev) != 0) {
			/* Clear a possible failed TURN_ON before restoring a held device. */
			zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_TURN_OFF));
			state = PM_DEVICE_STATE_OFF;
		}

		if (state == PM_DEVICE_STATE_OFF) {
			zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_TURN_ON));
			state = PM_DEVICE_STATE_SUSPENDED;
		}

		if (pm_device_runtime_usage(dev) != 0) {
			if (state == PM_DEVICE_STATE_SUSPENDED) {
				zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME));
			}
			zassert_ok(pm_device_runtime_put(dev));
		}
	}
	ztest_simple_1cpu_after(fixture);
}

static struct child_data *activate_child(const struct device *dev)
{
	struct child_data *data = dev->data;

	zassert_ok(pm_device_runtime_get(dev));
	data->resume_count = 0;
	return data;
}

static void attempt_state(enum pm_state state)
{
	requested_state = pm_state_get(0, state, 0);
	zassert_not_null(requested_state);
	k_msleep(10);
	zassert_is_null(requested_state, "system PM did not attempt state %d", state);
}

static void check_veto(void)
{
	zassert_equal(state_entries, 0, "system PM entered a vetoed power state");
	for (size_t i = 0; i < ARRAY_SIZE(children); i++) {
		const struct child_data *data = children[i]->data;

		zassert_equal(data->turn_off_count, 0, "%s got TURN_OFF", children[i]->name);
	}
}

static void check_preflight_veto(void)
{
	check_veto();

	for (size_t i = 0; i < ARRAY_SIZE(children); i++) {
		const struct child_data *data = children[i]->data;

		zassert_equal(data->suspend_count, 0, "%s got SUSPEND", children[i]->name);
		zassert_equal(data->resume_count, 0, "%s got RESUME", children[i]->name);
		zassert_equal(data->turn_on_count, 0, "%s got TURN_ON", children[i]->name);
	}
}

ZTEST(power_domain_soc_state_change_1cpu, test_power_domain_soc_state_change)
{
	const struct child_data *data = activate_child(children[0]);

	zassert_false(pm_device_runtime_is_enabled(TEST_DOMAIN));

	attempt_state(PM_STATE_STANDBY);
	zassert_equal(last_state, PM_STATE_STANDBY);
	zassert_equal(off_at_entry, BIT_MASK(ARRAY_SIZE(children)));
	zassert_equal(data->turn_on_count, 1);
	zassert_equal(data->turn_off_count, 1);

	attempt_state(PM_STATE_SUSPEND_TO_IDLE);
	zassert_equal(last_state, PM_STATE_SUSPEND_TO_IDLE);
	zassert_equal(off_at_entry, BIT_MASK(ARRAY_SIZE(children)));
	zassert_equal(data->turn_on_count, 2);
	zassert_equal(data->turn_off_count, 2);

	attempt_state(PM_STATE_SUSPEND_TO_RAM);
	zassert_equal(last_state, PM_STATE_SUSPEND_TO_RAM);
	zassert_equal(off_at_entry, 0);
	zassert_equal(state_entries, 3);
	zassert_equal(data->turn_on_count, 2);
	zassert_equal(data->turn_off_count, 2);
	zassert_equal(data->suspend_count, 2);
	zassert_equal(data->resume_count, 2);
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_ACTIVE);
}

ZTEST(power_domain_soc_state_change_1cpu, test_pending_suspend_leaves_children_unchanged)
{
	activate_child(children[0]);
	activate_child(children[2]);
	zassert_ok(pm_device_runtime_put_async(children[2], K_SECONDS(10)));
	zassert_equal(child_state(children[2]), PM_DEVICE_STATE_SUSPENDING);

	attempt_state(PM_STATE_STANDBY);

	check_preflight_veto();
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_ACTIVE);
	zassert_equal(child_state(children[1]), PM_DEVICE_STATE_SUSPENDED);
	zassert_equal(child_state(children[2]), PM_DEVICE_STATE_SUSPENDING);
}

ZTEST(power_domain_soc_state_change_1cpu, test_busy_child_prevents_power_off)
{
	activate_child(children[0]);
	activate_child(children[2]);
	pm_device_busy_set(children[2]);

	attempt_state(PM_STATE_STANDBY);
	pm_device_busy_clear(children[2]);

	check_preflight_veto();
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_ACTIVE);
	zassert_equal(child_state(children[2]), PM_DEVICE_STATE_ACTIVE);
}

ZTEST(power_domain_soc_state_change_1cpu, test_wakeup_child_prevents_power_off)
{
	activate_child(children[0]);
	zassert_equal(child_state(children[2]), PM_DEVICE_STATE_SUSPENDED);
	zassert_true(pm_device_wakeup_enable(children[2], true));

	attempt_state(PM_STATE_STANDBY);
	zassert_true(pm_device_wakeup_enable(children[2], false));

	check_preflight_veto();
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_ACTIVE);
	zassert_equal(child_state(children[2]), PM_DEVICE_STATE_SUSPENDED);
}

ZTEST(power_domain_soc_state_change_1cpu, test_child_suspend_rejection)
{
	const struct child_data *first = activate_child(children[0]);
	const struct child_data *suspended = children[1]->data;
	struct child_data *rejecting = activate_child(children[2]);
	const int errors[] = {-EBUSY, -ENOTSUP, -ENOSYS, -EALREADY};

	for (size_t i = 0; i < ARRAY_SIZE(errors); i++) {
		rejecting->suspend_error = errors[i];
		attempt_state(PM_STATE_STANDBY);

		check_veto();
		zassert_equal(first->suspend_count, i + 1);
		zassert_equal(first->resume_count, i + 1);
		zassert_equal(child_state(children[0]), PM_DEVICE_STATE_ACTIVE);
		zassert_equal(suspended->suspend_count, 0);
		zassert_equal(suspended->resume_count, 0);
		zassert_equal(child_state(children[1]), PM_DEVICE_STATE_SUSPENDED);
		zassert_equal(rejecting->suspend_count, i + 1);
		zassert_equal(rejecting->resume_count, 0);
		zassert_equal(child_state(children[2]), PM_DEVICE_STATE_ACTIVE);
	}
}

ZTEST(power_domain_soc_state_change_1cpu, test_rollback_failure_recovers_on_wake)
{
	const struct child_data *restored = activate_child(children[0]);
	struct child_data *failed = activate_child(children[1]);
	struct child_data *rejecting = activate_child(children[2]);

	/* If this error replaced the veto, system PM would skip the domain. */
	failed->resume_error = -ENOTSUP;
	rejecting->suspend_error = -EBUSY;
	attempt_state(PM_STATE_STANDBY);

	check_veto();
	zassert_equal(failed->resume_count, 1);
	zassert_equal(child_state(children[1]), PM_DEVICE_STATE_SUSPENDED);
	zassert_equal(restored->resume_count, 1);
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_ACTIVE);
	zassert_true(failed->last_resume_order < restored->last_resume_order,
		     "rollback must continue in reverse suspend order after a failure");

	failed->resume_error = 0;
	attempt_state(PM_STATE_STANDBY);

	check_veto();
	zassert_equal(failed->resume_count, 1, "retried an earlier rollback");
	zassert_equal(child_state(children[1]), PM_DEVICE_STATE_SUSPENDED);
	zassert_equal(restored->resume_count, 2);
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_ACTIVE);

	rejecting->suspend_error = 0;
	attempt_state(PM_STATE_STANDBY);

	zassert_equal(state_entries, 1);
	zassert_equal(last_state, PM_STATE_STANDBY);
	zassert_equal(failed->turn_off_count, 1);
	zassert_equal(failed->resume_count, 2, "did not recover failed rollback on wake");
	zassert_equal(child_state(children[1]), PM_DEVICE_STATE_ACTIVE);
	zassert_equal(pm_device_runtime_usage(children[1]), 1);
	zassert_equal(restored->resume_count, 3);
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_ACTIVE);
	zassert_equal(child_state(children[2]), PM_DEVICE_STATE_ACTIVE);
}

ZTEST(power_domain_soc_state_change_1cpu, test_rollback_recovery_skips_released_child)
{
	struct child_data *released = activate_child(children[0]);
	struct child_data *rejecting = activate_child(children[2]);

	released->resume_error = -EIO;
	rejecting->suspend_error = -EBUSY;
	attempt_state(PM_STATE_STANDBY);

	check_veto();
	zassert_equal(released->resume_count, 1);
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_SUSPENDED);
	zassert_ok(pm_device_runtime_put(children[0]));
	zassert_equal(pm_device_runtime_usage(children[0]), 0);

	released->resume_error = 0;
	rejecting->suspend_error = 0;
	attempt_state(PM_STATE_STANDBY);

	zassert_equal(state_entries, 1);
	zassert_equal(released->turn_off_count, 1);
	zassert_equal(released->resume_count, 1);
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_SUSPENDED);
}

#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN_DYNAMIC
ZTEST(power_domain_soc_state_change_1cpu, test_rollback_recovery_ends_at_detach)
{
	struct child_data *detached = activate_child(children[0]);
	struct child_data *rejecting = activate_child(children[2]);

	detached->resume_error = -EIO;
	rejecting->suspend_error = -EBUSY;
	attempt_state(PM_STATE_STANDBY);

	check_veto();
	zassert_equal(detached->resume_count, 1);
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_SUSPENDED);

	zassert_ok(pm_device_power_domain_remove(children[0], TEST_DOMAIN));
	zassert_ok(pm_device_power_domain_add(children[0], TEST_DOMAIN));

	detached->resume_error = 0;
	rejecting->suspend_error = 0;
	attempt_state(PM_STATE_STANDBY);

	zassert_equal(state_entries, 1);
	zassert_equal(detached->turn_off_count, 1);
	zassert_equal(detached->resume_count, 1, "reattached child inherited a failed rollback");
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_SUSPENDED);
}
#endif

ZTEST(power_domain_soc_state_change_1cpu, test_turn_on_failure_leaves_child_suspended)
{
	struct child_data *data = activate_child(children[0]);

	data->turn_on_error = -EIO;
	attempt_state(PM_STATE_STANDBY);

	zassert_equal(data->turn_off_count, 1);
	zassert_equal(data->turn_on_count, 1);
	zassert_equal(data->resume_count, 0);
	zassert_equal(child_state(children[0]), PM_DEVICE_STATE_SUSPENDED);
}

ZTEST_SUITE(power_domain_soc_state_change_1cpu, NULL, test_setup, test_before, test_after, NULL);
