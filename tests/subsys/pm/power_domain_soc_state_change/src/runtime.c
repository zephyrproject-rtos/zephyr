/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/ztest.h>

#define DOMAIN   DEVICE_DT_GET(DT_NODELABEL(test_soc_state_domain))
#define CONSUMER DEVICE_DT_GET(DT_NODELABEL(test_dev_soc_state_change))
#define SUPPLIER DEVICE_DT_GET(DT_NODELABEL(test_supplier))
#define UNMANAGED_DOMAIN DEVICE_DT_GET(DT_NODELABEL(test_unmanaged_domain))
#define UNMANAGED_MEMBER DEVICE_DT_GET(DT_NODELABEL(test_unmanaged))
#define NESTED_DOMAIN DEVICE_DT_GET(DT_NODELABEL(test_nested_domain))

static bool lose_power;
static bool supplier_valid = true;
static bool entered;
static int entry_status;
static int prepare_error;
static int recover_error;
static int prepare_calls;
static int recover_calls;
static int consumer_resume_calls;

static K_SEM_DEFINE(prepare_failed, 0, 1);

static void test_log_process(const struct log_backend *const backend, union log_msg_generic *msg)
{
	ARG_UNUSED(backend);
	ARG_UNUSED(msg);

	/* Like the UART backend, take a runtime reference before writing. */
	if (pm_device_runtime_get(CONSUMER) == 0) {
		(void)pm_device_runtime_put(CONSUMER);
	}
}

static const struct log_backend_api test_log_api = {
	.process = test_log_process,
};

LOG_BACKEND_DEFINE(test_log_backend, test_log_api, false);

const struct pm_state_info *pm_policy_next_state(uint8_t cpu, int32_t ticks)
{
	ARG_UNUSED(cpu);
	ARG_UNUSED(ticks);

	return NULL;
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	entered = true;
	if (state != PM_STATE_SUSPEND_TO_RAM || substate_id != 0) {
		entry_status = -EINVAL;
		return;
	}
	if (lose_power) {
		supplier_valid = false;
		entry_status = pm_device_action_run(DOMAIN, PM_DEVICE_ACTION_TURN_OFF);
		if (entry_status == 0) {
			entry_status = pm_device_action_run(DOMAIN, PM_DEVICE_ACTION_TURN_ON);
		}
	}
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}

static void attempt_entry(bool power_loss)
{
	const struct pm_state_info state = {.state = PM_STATE_SUSPEND_TO_RAM};

	lose_power = power_loss;
	entered = false;
	entry_status = 0;
	zassert_true(pm_state_force(0, &state));
	k_sleep(K_MSEC(10));

	zassert_true(entered);
	zassert_ok(entry_status);
}

static int member_action(const struct device *dev, enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_TURN_OFF:
		prepare_calls++;
		if (dev == SUPPLIER) {
			if (prepare_error != 0) {
				k_sem_give(&prepare_failed);
			}
			return prepare_error;
		}
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		recover_calls++;
		if (dev == SUPPLIER) {
			supplier_valid = recover_error == 0;
			return recover_error;
		}
		return supplier_valid ? 0 : -ENODEV;
	case PM_DEVICE_ACTION_RESUME:
		if (dev == CONSUMER) {
			consumer_resume_calls++;
			return supplier_valid ? 0 : -ENODEV;
		}
		break;
	default:
		break;
	}
	return 0;
}

#define TEST_DEVICE(node_id)								\
	PM_DEVICE_DT_DEFINE(node_id, member_action);					\
	DEVICE_DT_DEFINE(node_id, NULL, PM_DEVICE_DT_GET(node_id), NULL, NULL,		\
			 POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL)

TEST_DEVICE(DT_NODELABEL(test_supplier));
TEST_DEVICE(DT_NODELABEL(test_dev_soc_state_change));

DEVICE_DT_DEFINE(DT_NODELABEL(test_unmanaged), NULL, NULL, NULL, NULL, POST_KERNEL,
		 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

static void *test_setup(void)
{
	zassert_ok(pm_device_runtime_enable(SUPPLIER));
	zassert_ok(pm_device_runtime_enable(CONSUMER));
	zassert_ok(pm_device_runtime_enable(DOMAIN));
	return NULL;
}

static void test_before(void *fixture)
{
	ARG_UNUSED(fixture);

	prepare_calls = 0;
	recover_calls = 0;
	consumer_resume_calls = 0;
	k_sem_reset(&prepare_failed);
}

ZTEST(runtime_soc_domain, test_prepare_on_last_put)
{
	zassert_ok(pm_device_runtime_get(SUPPLIER));
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_ok(pm_device_runtime_put(CONSUMER));
	zassert_equal(prepare_calls, 0, "prepared while the supplier still held the domain");
	zassert_ok(pm_device_runtime_put(SUPPLIER));
	zassert_equal(prepare_calls, 2, "last put did not prepare both members");
	zassert_false(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 0));

	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_true(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 0));
	zassert_false(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 1));
	zassert_ok(pm_device_runtime_put(CONSUMER));
}

ZTEST(runtime_soc_domain, test_failed_prepare_keeps_constraint_and_can_retry)
{
	zassert_ok(pm_device_runtime_get(CONSUMER));
	prepare_error = -EIO;
	int ret = pm_device_runtime_put(CONSUMER);

	prepare_error = 0;
	zassert_ok(ret);
	zassert_true(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 0));
	zassert_equal(pm_device_runtime_usage(DOMAIN), 1);

	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_equal(pm_device_runtime_usage(DOMAIN), 1, "old domain claim was lost");
	zassert_ok(pm_device_runtime_put(CONSUMER));
	zassert_equal(pm_device_runtime_usage(DOMAIN), 0);
	zassert_false(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 0));
}

ZTEST(runtime_soc_domain, test_failed_prepare_with_immediate_logging)
{
	zassert_ok(pm_device_runtime_get(CONSUMER));
	log_backend_enable(&test_log_backend, NULL, LOG_LEVEL_WRN);
	prepare_error = -EIO;
	int ret = pm_device_runtime_put(CONSUMER);

	log_backend_disable(&test_log_backend);
	prepare_error = 0;
	zassert_ok(ret);
	zassert_true(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 0));
	zassert_equal(pm_device_runtime_usage(DOMAIN), 1);
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_ok(pm_device_runtime_put(CONSUMER));
}

ZTEST(runtime_soc_domain, test_domain_with_unmanaged_member_stays_locked)
{
	zassert_true(device_is_ready(UNMANAGED_MEMBER));
	zassert_ok(pm_device_runtime_enable(UNMANAGED_DOMAIN));
	zassert_true(pm_policy_state_lock_is_active(PM_STATE_RUNTIME_IDLE, 0));
	zassert_equal(pm_device_action_run(UNMANAGED_DOMAIN, PM_DEVICE_ACTION_TURN_OFF), -EPERM);
	zassert_ok(pm_device_action_run(UNMANAGED_DOMAIN, PM_DEVICE_ACTION_TURN_ON));
	zassert_ok(pm_device_runtime_get(UNMANAGED_DOMAIN));
	int ret = pm_device_runtime_put(UNMANAGED_DOMAIN);

	zassert_true(pm_policy_state_lock_is_active(PM_STATE_RUNTIME_IDLE, 0),
		     "last put unlocked a domain with a member that cannot prepare");
	zassert_equal(ret, -ENOTSUP);
	zassert_equal(pm_device_runtime_usage(UNMANAGED_DOMAIN), 1);
}

ZTEST(runtime_soc_domain, test_constraint_held_after_failed_domain_init)
{
	zassert_false(device_is_ready(NESTED_DOMAIN));
	zassert_ok(pm_device_runtime_enable(NESTED_DOMAIN));
	zassert_ok(pm_device_runtime_get(NESTED_DOMAIN));
	int ret = pm_device_runtime_put(NESTED_DOMAIN);

	zassert_true(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_IDLE, 0),
		     "last put unlocked a domain that failed initialization");
	zassert_equal(ret, -ENODEV);
	zassert_equal(pm_device_runtime_usage(NESTED_DOMAIN), 1);
}

ZTEST(runtime_soc_domain, test_direct_async_put_leaves_domain_reference)
{
	zassert_ok(pm_device_runtime_get(DOMAIN));
	prepare_error = -EIO;
	int ret = pm_device_runtime_put_async(DOMAIN, K_NO_WAIT);

	zassert_equal(ret, -ENOTSUP);
	zassert_equal(pm_device_runtime_usage(DOMAIN), 1);
	zassert_equal(pm_device_runtime_put(DOMAIN), -EIO);
	prepare_error = 0;
	zassert_ok(pm_device_runtime_put(DOMAIN));
}

ZTEST(runtime_soc_domain, test_failed_async_prepare_keeps_domain_claim)
{
	zassert_ok(pm_device_runtime_get(CONSUMER));
	prepare_error = -EIO;
	zassert_ok(pm_device_runtime_put_async(CONSUMER, K_NO_WAIT));
	zassert_ok(k_sem_take(&prepare_failed, K_SECONDS(1)));
	zassert_ok(pm_device_runtime_get(CONSUMER));
	prepare_error = 0;
	zassert_equal(pm_device_runtime_usage(DOMAIN), 1);
	zassert_ok(pm_device_runtime_put(CONSUMER));
	zassert_false(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 0));
}

ZTEST(runtime_soc_domain, test_cannot_disable_runtime_pm_after_preparation)
{
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_ok(pm_device_runtime_put(CONSUMER));
	zassert_false(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 0));

	zassert_equal(pm_device_runtime_disable(CONSUMER), -ENOTSUP);
	zassert_equal(consumer_resume_calls, 1);
	zassert_equal(pm_device_runtime_disable(DOMAIN), -ENOTSUP);
	attempt_entry(true);
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_equal(recover_calls, 2);
	zassert_ok(pm_device_runtime_put(CONSUMER));
}

ZTEST(runtime_soc_domain, test_canceled_entry_does_not_rebuild)
{
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_ok(pm_device_runtime_put(CONSUMER));
	attempt_entry(false);
	zassert_equal(prepare_calls, 2, "canceled an unprepared transition");
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_equal(recover_calls, 0);
	zassert_equal(consumer_resume_calls, 2);
	zassert_ok(pm_device_runtime_put(CONSUMER));
}

ZTEST(runtime_soc_domain, test_confirmed_loss_recovers_supplier_before_consumer)
{
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_ok(pm_device_runtime_put(CONSUMER));
	attempt_entry(true);
	zassert_equal(recover_calls, 0, "restored devices in the system PM hook");

	int ret = pm_device_runtime_get(CONSUMER);

	supplier_valid = true;
	zassert_ok(ret, "first get did not recover the supplier");
	zassert_equal(recover_calls, 2);
	zassert_ok(pm_device_runtime_put(CONSUMER));
}

ZTEST(runtime_soc_domain, test_failed_supplier_blocks_consumer)
{
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_ok(pm_device_runtime_put(CONSUMER));
	attempt_entry(true);
	recover_error = -EIO;
	int ret = pm_device_runtime_get(CONSUMER);

	recover_error = 0;
	supplier_valid = true;
	zassert_equal(ret, -EIO, "get did not return the supplier's error");
	zassert_equal(recover_calls, 1);
	zassert_equal(consumer_resume_calls, 1);
	zassert_equal(pm_device_runtime_usage(CONSUMER), 0);
	zassert_true(pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, 0));
	zassert_ok(pm_device_runtime_get(CONSUMER));
	zassert_ok(pm_device_runtime_put(CONSUMER));
}

ZTEST_SUITE(runtime_soc_domain, NULL, test_setup, test_before, NULL, NULL);
