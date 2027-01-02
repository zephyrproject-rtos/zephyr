/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/pm/device_runtime.h>

#include "crc_pm.h"

#ifdef CONFIG_PM_DEVICE
static void check_invalid_begin(struct crc_ctx *ctx, int expected)
{
	zassert_equal(crc_begin(crc_pm_dev, ctx), expected);
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
	}
	zassert_false(pm_device_is_busy(crc_pm_dev));
}

static void check_invalid_begin_has_no_ownership(void)
{
	/* Keep synthetic states out of the context used by fixture cleanup. */
	struct crc_ctx ctx = crc_pm_initial_context();

	ctx.state = CRC_STATE_IN_PROGRESS;
	check_invalid_begin(&ctx, -EINVAL);

	ctx = crc_pm_initial_context();
	ctx.type = CRC8;
	check_invalid_begin(&ctx, -ENOTSUP);

	crc_pm_calculate();
}
#endif

#if defined(CONFIG_PM_DEVICE) && !defined(CONFIG_PM_DEVICE_RUNTIME)
static bool suspended;
static bool powered_off;

static int crc_pm_driver_action(enum pm_device_action action)
{
	zassert_not_null(crc_pm_dev->pm_base, "CRC has no PM resources");
	zassert_not_null(crc_pm_dev->pm_base->action_cb, "CRC has no PM callback");

	return crc_pm_dev->pm_base->action_cb(crc_pm_dev, action);
}

ZTEST(crc_pm_device, test_invalid_begin_has_no_ownership)
{
	check_invalid_begin_has_no_ownership();
}

ZTEST(crc_pm_device, test_active_pm_actions_are_rejected)
{
	crc_pm_begin_open();
	zassert_true(pm_device_is_busy(crc_pm_dev));
	zassert_equal(pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_SUSPEND), -EBUSY);
	zassert_equal(crc_pm_driver_action(PM_DEVICE_ACTION_TURN_OFF), -EBUSY);
	crc_pm_expect_state(PM_DEVICE_STATE_ACTIVE);
	crc_pm_finish_open();
	zassert_false(pm_device_is_busy(crc_pm_dev));
}

ZTEST(crc_pm_device, test_idle_suspend_resume)
{
	crc_pm_expect_state(PM_DEVICE_STATE_ACTIVE);
	zassert_ok(pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_SUSPEND));
	suspended = true;
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);

	zassert_ok(pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_RESUME));
	suspended = false;
	crc_pm_expect_state(PM_DEVICE_STATE_ACTIVE);
	crc_pm_calculate();
}

ZTEST(crc_pm_device, test_idle_power_cycle)
{
	zassert_ok(pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_SUSPEND));
	suspended = true;
	zassert_ok(pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_TURN_OFF));
	suspended = false;
	powered_off = true;
	crc_pm_expect_state(PM_DEVICE_STATE_OFF);

	zassert_equal(crc_pm_driver_action(PM_DEVICE_ACTION_RESUME), -EIO);
	zassert_ok(pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_TURN_ON));
	powered_off = false;
	suspended = true;
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
	zassert_ok(pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_RESUME));
	suspended = false;
	crc_pm_expect_state(PM_DEVICE_STATE_ACTIVE);
	crc_pm_calculate();
}

ZTEST(crc_pm_device, test_invalid_update_releases_ownership)
{
	crc_pm_begin_open();
	zassert_equal(crc_update(crc_pm_dev, &crc_pm_ctx, NULL, 1), -EINVAL);
	zassert_equal(crc_pm_ctx.state, CRC_STATE_IDLE);
	zassert_false(pm_device_is_busy(crc_pm_dev));
	crc_pm_calculate();
}
#elif defined(CONFIG_PM_DEVICE_RUNTIME)
static uint32_t crc_put_count;
static int suspend_error;
static bool suspend_injected;

int __real_pm_device_runtime_put(const struct device *dev);

int __wrap_pm_device_runtime_put(const struct device *dev)
{
	if (dev == crc_pm_dev) {
		crc_put_count++;
	}

	return __real_pm_device_runtime_put(dev);
}

ZTEST(crc_pm_runtime, test_unmanaged_finish_does_not_put)
{
	zassert_ok(pm_device_runtime_disable(crc_pm_dev));
	crc_put_count = 0U;
	crc_pm_calculate();
	zassert_equal(crc_put_count, 0U);

	zassert_ok(pm_device_runtime_enable(crc_pm_dev));
	crc_pm_calculate();
	zassert_equal(crc_put_count, 1U);
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
}

ZTEST(crc_pm_runtime, test_disable_during_calculation)
{
	crc_pm_begin_open();
	zassert_ok(pm_device_runtime_disable(crc_pm_dev));
	crc_put_count = 0U;
	crc_pm_finish_open();
	zassert_equal(crc_put_count, 0U);

	zassert_ok(pm_device_runtime_enable(crc_pm_dev));
	crc_pm_calculate();
	zassert_equal(crc_put_count, 1U);
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
}

static int fail_suspend(const struct device *dev, enum pm_device_action action)
{
	ARG_UNUSED(dev);

	suspend_injected = (action == PM_DEVICE_ACTION_SUSPEND);
	return suspend_injected ? suspend_error : -ENOTSUP;
}

static void inject_suspend_failure(bool invalid_update, int error)
{
	struct pm_device_base *pm = crc_pm_dev->pm_base;
	pm_device_action_cb_t action_cb = pm->action_cb;
	int ret;

	crc_pm_begin_open();
	if (!invalid_update) {
		zassert_ok(crc_update(crc_pm_dev, &crc_pm_ctx, &crc_pm_input[CRC_PM_SPLIT],
				      sizeof(crc_pm_input) - CRC_PM_SPLIT));
	}

	suspend_injected = false;
	suspend_error = error;
	pm->action_cb = fail_suspend;
	ret = invalid_update ? crc_update(crc_pm_dev, &crc_pm_ctx, NULL, 1)
			     : crc_finish(crc_pm_dev, &crc_pm_ctx);
	pm->action_cb = action_cb;

	zassert_true(suspend_injected, "Expected a suspend callback");
	if (invalid_update) {
		zassert_equal(ret, -EINVAL);
	} else {
		zassert_ok(ret);
		zassert_equal(crc_pm_ctx.result, crc_pm_expected);
	}
	zassert_equal(crc_pm_ctx.state, CRC_STATE_IDLE);
	zassert_false(pm_device_is_busy(crc_pm_dev));
	crc_pm_expect_state(PM_DEVICE_STATE_ACTIVE);
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 1);
}

static void check_suspend_failure_recovery(bool invalid_update, int error)
{
	inject_suspend_failure(invalid_update, error);
	crc_pm_begin_open();
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 1, "Retained reference not reused");
	crc_pm_finish_open();
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
}

ZTEST(crc_pm_runtime, test_finish_recovers_from_suspend_failure)
{
	check_suspend_failure_recovery(false, -EIO);
	check_suspend_failure_recovery(false, -EALREADY);
}

ZTEST(crc_pm_runtime, test_abort_recovers_from_suspend_failure)
{
	check_suspend_failure_recovery(true, -EIO);
}

ZTEST(crc_pm_runtime, test_recovery_preserves_caller_reference)
{
	inject_suspend_failure(false, -EIO);
	zassert_ok(pm_device_runtime_get(crc_pm_dev));
	crc_pm_calculate();
	zexpect_equal(pm_device_runtime_usage(crc_pm_dev), 1);
	zassert_ok(pm_device_runtime_put(crc_pm_dev));
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
}

ZTEST(crc_pm_runtime, test_reenable_after_suspend_failure)
{
	inject_suspend_failure(false, -EIO);
	zassert_ok(pm_device_runtime_disable(crc_pm_dev));
	zassert_ok(pm_device_runtime_enable(crc_pm_dev));
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);

	crc_pm_calculate();
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
}

ZTEST(crc_pm_runtime, test_invalid_begin_has_no_ownership)
{
	check_invalid_begin_has_no_ownership();
}

ZTEST(crc_pm_runtime, test_balanced_calculation)
{
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);

	crc_pm_begin_open();
	crc_pm_expect_state(PM_DEVICE_STATE_ACTIVE);
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 1);
	zassert_true(pm_device_is_busy(crc_pm_dev));

	crc_pm_finish_open();
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
	zassert_false(pm_device_is_busy(crc_pm_dev));
	crc_pm_calculate();
}

ZTEST(crc_pm_runtime, test_abort_releases_ownership)
{
	crc_pm_begin_open();
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 1);
	zassert_equal(crc_update(crc_pm_dev, &crc_pm_ctx, NULL, 1), -EINVAL);
	zassert_equal(crc_pm_ctx.state, CRC_STATE_IDLE);
	zassert_equal(pm_device_runtime_usage(crc_pm_dev), 0);
	crc_pm_expect_state(PM_DEVICE_STATE_SUSPENDED);
	zassert_false(pm_device_is_busy(crc_pm_dev));
	crc_pm_calculate();
}
#else
ZTEST(crc_pm_disabled, test_multichunk_calculation)
{
	crc_pm_calculate();
	zassert_false(pm_device_is_busy(crc_pm_dev));
}
#endif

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

#if defined(CONFIG_PM_DEVICE_RUNTIME)
	if (!pm_device_runtime_is_enabled(crc_pm_dev)) {
		zexpect_ok(pm_device_runtime_enable(crc_pm_dev), "Re-enable CRC Runtime PM");
	}
#elif defined(CONFIG_PM_DEVICE)
	if (powered_off) {
		int ret = pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_TURN_ON);

		zexpect_ok(ret, "Turn on CRC during cleanup");
		if (ret == 0) {
			powered_off = false;
			suspended = true;
		}
	}
	if (suspended) {
		int ret = pm_device_action_run(crc_pm_dev, PM_DEVICE_ACTION_RESUME);

		zexpect_ok(ret, "Resume CRC during cleanup");
		suspended = ret != 0;
	}
#endif
}

#if defined(CONFIG_PM_DEVICE_RUNTIME)
ZTEST_SUITE(crc_pm_runtime, NULL, setup, NULL, after, NULL);
#elif defined(CONFIG_PM_DEVICE)
ZTEST_SUITE(crc_pm_device, NULL, setup, NULL, after, NULL);
#else
ZTEST_SUITE(crc_pm_disabled, NULL, setup, NULL, after, NULL);
#endif
