/*
 * Copyright (c) 2021 Intel Corporation.
 * Copyright (c) 2026 NXP.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>

#define NUMBER_OF_DEVICES 3

#define TEST_DOMAIN DT_NODELABEL(test_domain)
#define TEST_DEVA DT_NODELABEL(test_dev_a)
#define TEST_DEVB DT_NODELABEL(test_dev_b)

static const struct device *const domain = DEVICE_DT_GET(TEST_DOMAIN);
static const struct device *const deva = DEVICE_DT_GET(TEST_DEVA);
static const struct device *const devb = DEVICE_DT_GET(TEST_DEVB);
static const struct device *devc;
static int testing_domain_on_notitication;
static int testing_domain_off_notitication;
static unsigned int deva_suspend_count;
static const struct device *resume_failure_domain;
static const struct device *suspend_failure_domain;
static bool fail_after_domain_notification;

static int domain_pm_action(const struct device *dev,
	enum pm_device_action action)
{
	bool fail = (action == PM_DEVICE_ACTION_RESUME && dev == resume_failure_domain) ||
		    (action == PM_DEVICE_ACTION_SUSPEND && dev == suspend_failure_domain);
	int rc = 0;

	if (fail && !fail_after_domain_notification) {
		return -EIO;
	}

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		/* Switch power on */
		pm_device_children_action_run(dev, PM_DEVICE_ACTION_TURN_ON, NULL);
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		pm_device_children_action_run(dev, PM_DEVICE_ACTION_TURN_OFF, NULL);
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		__fallthrough;
	case PM_DEVICE_ACTION_TURN_OFF:
		break;
	default:
		rc = -ENOTSUP;
	}

	return fail ? -EIO : rc;

}

static int deva_pm_action(const struct device *dev,
		     enum pm_device_action pm_action)
{
	if (dev == deva && pm_action == PM_DEVICE_ACTION_SUSPEND) {
		deva_suspend_count++;
	}

	if (testing_domain_on_notitication > 0) {
		if (pm_action == PM_DEVICE_ACTION_TURN_ON) {
			testing_domain_on_notitication--;
		}
	} else if (testing_domain_off_notitication > 0) {
		if (pm_action == PM_DEVICE_ACTION_TURN_OFF) {
			testing_domain_off_notitication--;
		}
	}

	return 0;
}

static void assert_state(const struct device *dev, enum pm_device_state expected)
{
	enum pm_device_state state;

	zassert_ok(pm_device_state_get(dev, &state));
	zassert_equal(state, expected, "%s state", dev->name);
}

/*
 * Device B will return -ENOTSUP for TURN_ON and TURN_OFF actions.
 * This way we can check if the subsystem properly handled its state.
 */
static int devb_pm_action(const struct device *dev,
		     enum pm_device_action pm_action)
{
	int ret = 0;

	ARG_UNUSED(dev);

	if (testing_domain_on_notitication > 0) {
		if (pm_action == PM_DEVICE_ACTION_TURN_ON) {
			ret = -ENOTSUP;
			testing_domain_on_notitication--;
		}
	} else if (testing_domain_off_notitication > 0) {
		if (pm_action == PM_DEVICE_ACTION_TURN_OFF) {
			ret = -ENOTSUP;
			testing_domain_off_notitication--;
		}
	}

	return ret;
}


PM_DEVICE_DT_DEFINE(TEST_DOMAIN, domain_pm_action,
	COND_CODE_1(CONFIG_TEST_PM_DEVICE_ISR_SAFE, (PM_DEVICE_ISR_SAFE), (0)));

DEVICE_DT_DEFINE(TEST_DOMAIN, NULL, PM_DEVICE_DT_GET(TEST_DOMAIN),
		 NULL, NULL, POST_KERNEL, 10, NULL);

PM_DEVICE_DT_DEFINE(TEST_DEVA, deva_pm_action,
	COND_CODE_1(CONFIG_TEST_PM_DEVICE_ISR_SAFE, (PM_DEVICE_ISR_SAFE), (0)));
DEVICE_DT_DEFINE(TEST_DEVA, NULL, PM_DEVICE_DT_GET(TEST_DEVA),
		 NULL, NULL, POST_KERNEL, 20, NULL);

PM_DEVICE_DT_DEFINE(TEST_DEVB, devb_pm_action);
DEVICE_DT_DEFINE(TEST_DEVB, NULL, PM_DEVICE_DT_GET(TEST_DEVB),
		 NULL, NULL, POST_KERNEL, 30, NULL);

PM_DEVICE_DEFINE(devc, deva_pm_action);
DEVICE_DEFINE(devc, "devc", NULL, PM_DEVICE_GET(devc),
	      NULL, NULL, POST_KERNEL, 40, NULL);

/**
 * @brief Test the power domain behavior
 *
 * Scenarios tested:
 *
 * - get + put multiple devices under a domain
 * - notification when domain state changes
 */
ZTEST(power_domain_1cpu, test_power_domain_device_runtime)
{
	int ret;
	enum pm_device_state state;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	devc = DEVICE_GET(devc);

	pm_device_init_suspended(domain);
	pm_device_init_suspended(deva);
	pm_device_init_suspended(devb);
	pm_device_init_suspended(devc);

	pm_device_runtime_enable(domain);
	pm_device_runtime_enable(deva);
	pm_device_runtime_enable(devb);
	pm_device_runtime_enable(devc);

	ret = pm_device_power_domain_remove(devc, domain);
	zassert_equal(ret, -ENOENT);

	ret = pm_device_power_domain_add(devc, domain);
	zassert_equal(ret, 0);

	/* At this point all devices should be SUSPENDED */
	pm_device_state_get(domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);

	pm_device_state_get(deva, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);

	pm_device_state_get(devb, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);

	pm_device_state_get(devc, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);

	/* Now test if "get" a device will resume the domain */
	ret = pm_device_runtime_get(deva);
	zassert_equal(ret, 0);

	pm_device_state_get(deva, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);
	zassert_true(atomic_test_bit(&deva->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));

	pm_device_state_get(domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);

	ret = pm_device_runtime_get(devc);
	zassert_equal(ret, 0);
	zassert_true(atomic_test_bit(&devc->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));

	ret = pm_device_runtime_get(devb);
	zassert_equal(ret, 0);
	zassert_true(atomic_test_bit(&devb->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));

	ret = pm_device_runtime_put(deva);
	zassert_equal(ret, 0);
	zassert_false(atomic_test_bit(&deva->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));

	/*
	 * The domain has to still be active since device B
	 * is still in use.
	 */
	pm_device_state_get(domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);

	/*
	 * Now the domain should be suspended since there is no
	 * one using it.
	 */
	ret = pm_device_runtime_put(devb);
	zassert_equal(ret, 0);
	zassert_false(atomic_test_bit(&devb->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));

	ret = pm_device_runtime_put(devc);
	zassert_equal(ret, 0);
	zassert_false(atomic_test_bit(&devc->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));

	pm_device_state_get(domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);

	/*
	 * With the domain suspended the device state should be OFF, since
	 * the power was completely cut.
	 */
	pm_device_state_get(devb, &state);
	zassert_equal(state, PM_DEVICE_STATE_OFF);

	pm_device_state_get(deva, &state);
	zassert_equal(state, PM_DEVICE_STATE_OFF);

	/*
	 * Now lets test that devices are notified when the domain
	 * changes its state.
	 */

	/* Three devices has to get the notification */
	testing_domain_on_notitication = NUMBER_OF_DEVICES;
	ret = pm_device_runtime_get(domain);
	zassert_equal(ret, 0);

	zassert_equal(testing_domain_on_notitication, 0);

	testing_domain_off_notitication = NUMBER_OF_DEVICES;
	ret = pm_device_runtime_put(domain);
	zassert_equal(ret, 0);

	zassert_equal(testing_domain_off_notitication, 0);

	ret = pm_device_power_domain_remove(devc, domain);
	zassert_equal(ret, 0);
}

#define TEST_DOMAIN_BALANCED DT_NODELABEL(test_domain_balanced)
#define TEST_DEV_BALANCED DT_NODELABEL(test_dev_balanced)

PM_DEVICE_DT_DEFINE(TEST_DOMAIN_BALANCED, domain_pm_action);
DEVICE_DT_DEFINE(TEST_DOMAIN_BALANCED, NULL, PM_DEVICE_DT_GET(TEST_DOMAIN_BALANCED),
		 NULL, NULL, POST_KERNEL, 10, NULL);

PM_DEVICE_DT_DEFINE(TEST_DEV_BALANCED, deva_pm_action);
DEVICE_DT_DEFINE(TEST_DEV_BALANCED, NULL, PM_DEVICE_DT_GET(TEST_DEV_BALANCED),
		 NULL, NULL, POST_KERNEL, 20, NULL);

ZTEST(power_domain_1cpu, test_last_put_of_suspended_child)
{
	const bool has_domain = IS_ENABLED(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain);
	pm_device_init_suspended(deva);
	zassert_ok(pm_device_runtime_enable(domain));
	zassert_ok(pm_device_runtime_enable(deva));
	if (has_domain) {
		zassert_ok(pm_device_runtime_get(domain));
	}

	for (int async = 0; async <= IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_ASYNC); async++) {
		unsigned int suspend_count;

		zassert_ok(pm_device_runtime_get(deva));
		zassert_ok(pm_device_action_run(deva, PM_DEVICE_ACTION_SUSPEND));
		suspend_count = deva_suspend_count;

		if (async) {
			zassert_ok(pm_device_runtime_put_async(deva, K_SECONDS(1)));
#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
			if (!IS_ENABLED(CONFIG_TEST_PM_DEVICE_ISR_SAFE)) {
				struct k_work_sync sync;

				if (has_domain) {
					zexpect_equal(pm_device_runtime_usage(domain), 2,
						      "put_async released the parent early");
				}
				k_work_flush_delayable(&deva->pm->work, &sync);
			}
#endif
		} else {
			zassert_ok(pm_device_runtime_put(deva));
		}

		zexpect_equal(deva_suspend_count, suspend_count, "last put suspended twice");
		zassert_equal(pm_device_runtime_usage(deva), 0);
		zassert_equal(pm_device_runtime_put(deva), -EALREADY);
		if (has_domain) {
			zassert_equal(pm_device_runtime_usage(domain), 1);
		}
	}

	if (has_domain) {
		zassert_ok(pm_device_runtime_put(domain));
	}
}

ZTEST(power_domain_1cpu, test_disable_retains_parent_until_enable)
{
	const bool has_domain = IS_ENABLED(CONFIG_PM_DEVICE_POWER_DOMAIN);
	const struct device *other_domain = DEVICE_DT_GET(TEST_DOMAIN_BALANCED);

	pm_device_init_suspended(domain);
	pm_device_init_suspended(deva);
	zassert_ok(pm_device_runtime_enable(domain));
	zassert_ok(pm_device_runtime_enable(deva));
	zassert_ok(pm_device_runtime_get(deva));
	zassert_ok(pm_device_runtime_put(deva));

	/* Switch modes first without a claim, then with an existing claim. */
	for (int usage = 0; usage <= 1; usage++) {
		if (usage != 0) {
			zassert_ok(pm_device_runtime_get(deva));
		}
		zassert_ok(pm_device_runtime_disable(deva));
		zassert_ok(pm_device_runtime_disable(deva));
		zassert_false(pm_device_runtime_is_enabled(deva));
		assert_state(deva, PM_DEVICE_STATE_ACTIVE);

		if (has_domain) {
			zassert_true(pm_device_is_powered(deva));
			zassert_equal(pm_device_runtime_usage(domain), 1);
			zassert_equal(pm_device_power_domain_remove(deva, domain), -EBUSY);
			zassert_equal(pm_device_power_domain_add(deva, other_domain), -EBUSY);
		}

		zassert_ok(pm_device_runtime_get(deva));
		zassert_ok(pm_device_runtime_put(deva));
		assert_state(deva, PM_DEVICE_STATE_ACTIVE);
		zassert_ok(pm_device_runtime_enable(deva));
		zassert_equal(pm_device_runtime_usage(deva), 0);
		if (has_domain) {
			zassert_equal(pm_device_runtime_usage(domain), 0);
			assert_state(domain, PM_DEVICE_STATE_SUSPENDED);
			zassert_ok(pm_device_power_domain_remove(deva, domain));
			zassert_ok(pm_device_power_domain_add(deva, domain));
		} else {
			assert_state(deva, PM_DEVICE_STATE_SUSPENDED);
		}
	}
}

/**
 * @brief Test power domain requests are balanced
 *
 * Scenarios tested:
 *
 * - get + put device with a PD while PM is disabled
 */
ZTEST(power_domain_1cpu, test_power_domain_device_balanced)
{
	const struct device *balanced_domain = DEVICE_DT_GET(TEST_DOMAIN_BALANCED);
	const struct device *dev = DEVICE_DT_GET(TEST_DEV_BALANCED);
	enum pm_device_state state;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	/* Init domain */
	pm_device_init_suspended(balanced_domain);
	pm_device_runtime_enable(balanced_domain);

	/* At this point domain should be SUSPENDED */
	pm_device_state_get(balanced_domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);

	/* Get and put the device without PM enabled should not change the domain */
	ret = pm_device_runtime_get(dev);
	zassert_equal(ret, 0);
	ret = pm_device_runtime_put(dev);
	zassert_equal(ret, 0);

	pm_device_state_get(balanced_domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);

	/* Same thing with the domain in active state */
	ret = pm_device_runtime_get(balanced_domain);
	zassert_equal(ret, 0);
	pm_device_state_get(balanced_domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);

	ret = pm_device_runtime_get(dev);
	zassert_equal(ret, 0);
	ret = pm_device_runtime_put(dev);
	zassert_equal(ret, 0);

	pm_device_state_get(balanced_domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);

	/* Only child references prevent disabling a domain. */
	zassert_ok(pm_device_runtime_disable(balanced_domain));
	zassert_ok(pm_device_runtime_enable(balanced_domain));

	zassert_ok(pm_device_runtime_get(balanced_domain));
	zassert_ok(pm_device_runtime_enable(dev));
	zassert_ok(pm_device_runtime_get(dev));
	zassert_equal(pm_device_runtime_disable(balanced_domain), -EBUSY);
	zassert_ok(pm_device_runtime_put(dev));
	zassert_equal(pm_device_runtime_usage(balanced_domain), 1);
	zassert_ok(pm_device_runtime_disable(balanced_domain));
	zassert_ok(pm_device_runtime_enable(balanced_domain));
}


/* Devices and synchronization used to force get-vs-async-suspend ordering. */
#define TEST_DOMAIN_ASYNC DT_NODELABEL(test_domain_async)
#define TEST_DEV_ASYNC    DT_NODELABEL(test_dev_async)

static bool block_async_suspend;
static K_SEM_DEFINE(async_suspend_started, 0, 1);
static K_SEM_DEFINE(async_suspend_continue, 0, 1);
static K_SEM_DEFINE(async_get_started, 0, 1);
static struct k_thread async_get_thread;
K_THREAD_STACK_DEFINE(async_get_stack, 1024);
static int domain_async_resume_count;
static int domain_async_suspend_count;
static int async_resume_failures;
static const struct device *blocked_resume_device;
static int async_resume_count;
static K_SEM_DEFINE(disable_resume_started, 0, 1);
static K_SEM_DEFINE(disable_resume_continue, 0, 1);
static K_SEM_DEFINE(runtime_call_started, 0, 1);

static const struct device *const domain_async = DEVICE_DT_GET(TEST_DOMAIN_ASYNC);
static const struct device *const dev_async = DEVICE_DT_GET(TEST_DEV_ASYNC);

static void wait_in_runtime_resume(const struct device *dev)
{
	if (dev == blocked_resume_device) {
		k_sem_give(&disable_resume_started);
		k_sem_take(&disable_resume_continue, K_FOREVER);
		blocked_resume_device = NULL;
	}
}

static int domain_async_pm_action(const struct device *dev, enum pm_device_action pm_action)
{
	if (pm_action == PM_DEVICE_ACTION_RESUME) {
		domain_async_resume_count++;
		wait_in_runtime_resume(dev);
	} else if (pm_action == PM_DEVICE_ACTION_SUSPEND) {
		domain_async_suspend_count++;
	}

	return domain_pm_action(dev, pm_action);
}

static int async_pm_action(const struct device *dev, enum pm_device_action pm_action)
{
	/* Hold the device suspend action open after async suspend has started. */
	if ((pm_action == PM_DEVICE_ACTION_SUSPEND) && block_async_suspend) {
		k_sem_give(&async_suspend_started);
		k_sem_take(&async_suspend_continue, K_FOREVER);
		block_async_suspend = false;
	}

	if (pm_action == PM_DEVICE_ACTION_RESUME) {
		async_resume_count++;
		wait_in_runtime_resume(dev);
		if (async_resume_failures > 0) {
			async_resume_failures--;
			return -EIO;
		}
	}

	return deva_pm_action(dev, pm_action);
}

PM_DEVICE_DT_DEFINE(TEST_DOMAIN_ASYNC, domain_async_pm_action);
DEVICE_DT_DEFINE(TEST_DOMAIN_ASYNC, NULL, PM_DEVICE_DT_GET(TEST_DOMAIN_ASYNC), NULL, NULL,
		 POST_KERNEL, 10, NULL);

PM_DEVICE_DT_DEFINE(TEST_DEV_ASYNC, async_pm_action);
DEVICE_DT_DEFINE(TEST_DEV_ASYNC, NULL, PM_DEVICE_DT_GET(TEST_DEV_ASYNC), NULL, NULL, POST_KERNEL,
		 20, NULL);

ZTEST(power_domain_1cpu, test_get_cancels_delayed_domain_release)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(dev_async);
	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_enable(dev_async));
	domain_async_resume_count = 0;
	domain_async_suspend_count = 0;
	async_resume_count = 0;

	zassert_ok(pm_device_runtime_get(dev_async));
	zassert_ok(pm_device_action_run(dev_async, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_runtime_put_async(dev_async, K_SECONDS(1)));
	zassert_ok(pm_device_runtime_get(dev_async));

	zexpect_equal(domain_async_resume_count, 1, "the parent must not be power-cycled");
	zexpect_equal(domain_async_suspend_count, 0);
	zexpect_equal(async_resume_count, 2, "the suspended child must be resumed");
	zexpect_equal(pm_device_runtime_usage(domain_async), 1);
	zassert_ok(pm_device_runtime_put(dev_async));
}

static void get_async_device(void *arg1, void *arg2, void *arg3)
{
	int ret;

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	k_sem_give(&async_get_started);
	ret = pm_device_runtime_get(dev_async);
	zassert_equal(ret, 0);
}

ZTEST(power_domain_1cpu, test_power_domain_get_while_async_suspend)
{
	enum pm_device_state state;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(dev_async);
	domain_async_resume_count = 0;
	domain_async_suspend_count = 0;

	ret = pm_device_runtime_enable(domain_async);
	zassert_equal(ret, 0);
	ret = pm_device_runtime_enable(dev_async);
	zassert_equal(ret, 0);

	/* Start from an active child that has claimed its power domain. */
	ret = pm_device_runtime_get(dev_async);
	zassert_equal(ret, 0);
	zassert_true(pm_device_is_powered(dev_async));
	zassert_equal(domain_async_resume_count, 1);
	zassert_equal(domain_async_suspend_count, 0);

	k_sem_reset(&async_suspend_started);
	k_sem_reset(&async_suspend_continue);
	k_sem_reset(&async_get_started);
	block_async_suspend = true;

	/* Queue async suspend and stop it inside the child suspend callback. */
	ret = pm_device_runtime_put_async(dev_async, K_NO_WAIT);
	zassert_equal(ret, 0);
	zassert_equal(k_sem_take(&async_suspend_started, K_SECONDS(1)), 0);

	pm_device_state_get(dev_async, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDING);

	/* Force a resume request to arrive while the async suspend is running. */
	k_thread_create(&async_get_thread, async_get_stack, K_THREAD_STACK_SIZEOF(async_get_stack),
			get_async_device, NULL, NULL, NULL,
			K_PRIO_PREEMPT(CONFIG_SYSTEM_WORKQUEUE_PRIORITY), 0, K_NO_WAIT);

	zassert_equal(k_sem_take(&async_get_started, K_SECONDS(1)), 0);

	/* Keep the suspend blocked for a short duration while get() is running. */
	k_sleep(K_MSEC(100));

	/* Let suspend finish */
	k_sem_give(&async_suspend_continue);
	zassert_equal(k_thread_join(&async_get_thread, K_SECONDS(1)), 0);
	k_sleep(K_MSEC(10));

	/* The child must be active and must keep the domain powered/refcounted. */
	pm_device_state_get(dev_async, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);
	pm_device_state_get(domain_async, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);
	zassert_true(pm_device_is_powered(dev_async));
	zassert_true(atomic_test_bit(&dev_async->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));
	zassert_equal(pm_device_runtime_usage(dev_async), 1);
	zassert_equal(pm_device_runtime_usage(domain_async), 1);

	/* The domain should not have cycled */
	zassert_equal(domain_async_resume_count, 1);
	zassert_equal(domain_async_suspend_count, 0);

	ret = pm_device_runtime_put(dev_async);
	zassert_equal(ret, 0);
}

static void get_async_device_ret(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	*(int *)arg1 = pm_device_runtime_get(dev_async);
}

/**
 * @brief Test the power domain stays claimed when a resume fails with references left
 *
 * Two gets wait on an async suspend. The first resume fails and the second retries it.
 */
ZTEST(power_domain_1cpu, test_power_domain_resume_failure_with_references)
{
	static struct k_thread threads[2];
	int results[2];
	enum pm_device_state state;

	static K_THREAD_STACK_ARRAY_DEFINE(stacks, 2, 1024);

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(dev_async);
	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_enable(dev_async));

	zassert_ok(pm_device_runtime_get(dev_async));
	domain_async_resume_count = 0;
	domain_async_suspend_count = 0;

	k_sem_reset(&async_suspend_started);
	k_sem_reset(&async_suspend_continue);
	block_async_suspend = true;

	/* Hold the async suspend in the device callback */
	zassert_ok(pm_device_runtime_put_async(dev_async, K_NO_WAIT));
	zassert_ok(k_sem_take(&async_suspend_started, K_SECONDS(1)));

	for (size_t i = 0; i < ARRAY_SIZE(threads); i++) {
		k_thread_create(&threads[i], stacks[i], K_THREAD_STACK_SIZEOF(stacks[i]),
				get_async_device_ret, &results[i], NULL, NULL,
				K_PRIO_PREEMPT(CONFIG_SYSTEM_WORKQUEUE_PRIORITY), 0, K_NO_WAIT);
	}
	zassert_true(WAIT_FOR(pm_device_runtime_usage(dev_async) == 2, USEC_PER_SEC, k_msleep(1)));

	/* Fail the first resume after the suspend finishes */
	async_resume_failures = 1;
	k_sem_give(&async_suspend_continue);
	for (size_t i = 0; i < ARRAY_SIZE(threads); i++) {
		zassert_ok(k_thread_join(&threads[i], K_SECONDS(1)));
	}

	zassert_equal(async_resume_failures, 0);
	zassert_equal(results[0] + results[1], -EIO);
	zassert_true((results[0] == 0) || (results[1] == 0));

	/* The retry must find the domain still claimed and powered */
	pm_device_state_get(dev_async, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);
	pm_device_state_get(domain_async, &state);
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);
	zassert_true(atomic_test_bit(&dev_async->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));
	zassert_equal(pm_device_runtime_usage(dev_async), 1);
	zassert_equal(pm_device_runtime_usage(domain_async), 1);
	zassert_equal(domain_async_resume_count, 0);
	zassert_equal(domain_async_suspend_count, 0);

	zassert_ok(pm_device_runtime_put(dev_async));
}

struct runtime_call {
	int (*call)(const struct device *dev);
	const struct device *dev;
	int ret;
};

static int put_async_now(const struct device *dev)
{
	return pm_device_runtime_put_async(dev, K_NO_WAIT);
}

static void call_runtime_pm(void *arg, void *unused1, void *unused2)
{
	struct runtime_call *call = arg;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	k_sem_give(&runtime_call_started);
	call->ret = call->call(call->dev);
}

static void run_runtime_calls_during_disable(struct runtime_call *calls, size_t count)
{
	static struct k_thread threads[4];

	static K_THREAD_STACK_ARRAY_DEFINE(stacks, ARRAY_SIZE(threads), 1024);

	zassert_true(count <= ARRAY_SIZE(threads));
	blocked_resume_device = calls[0].dev;

	for (size_t i = 0; i < count; i++) {
		k_thread_create(&threads[i], stacks[i], K_THREAD_STACK_SIZEOF(stacks[i]),
				call_runtime_pm, &calls[i], NULL, NULL,
				K_PRIO_COOP(0), 0, K_NO_WAIT);
		zassert_ok(k_sem_take(&runtime_call_started, K_SECONDS(1)));
		if (i == 0) {
			zassert_ok(k_sem_take(&disable_resume_started, K_SECONDS(1)));
		}
	}

	/* The cooperative callers have reached the semaphore held by disable. */
	k_sem_give(&disable_resume_continue);
	for (size_t i = 0; i < count; i++) {
		zassert_ok(k_thread_join(&threads[i], K_SECONDS(1)));
	}
}

ZTEST(power_domain_1cpu, test_runtime_calls_waiting_on_disable)
{
	struct runtime_call calls[] = {
		{ .call = pm_device_runtime_disable, .dev = dev_async },
		{ .call = pm_device_runtime_put, .dev = dev_async },
		{ .call = put_async_now, .dev = dev_async },
		{ .call = pm_device_runtime_get, .dev = dev_async },
	};

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(dev_async);
	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_enable(dev_async));
	async_resume_count = 0;

	run_runtime_calls_during_disable(calls, ARRAY_SIZE(calls));
	for (size_t i = 0; i < ARRAY_SIZE(calls); i++) {
		zexpect_equal(calls[i].ret, 0, "runtime call %zu failed", i);
	}
	zexpect_equal(async_resume_count, 1, "only disable should have resumed the child");
	zexpect_equal(dev_async->pm_base->usage, 0);
	zassert_false(pm_device_runtime_is_enabled(dev_async));
	assert_state(dev_async, PM_DEVICE_STATE_ACTIVE);
	zassert_ok(pm_device_runtime_enable(dev_async));
	if (IS_ENABLED(CONFIG_PM_DEVICE_POWER_DOMAIN)) {
		zassert_equal(pm_device_runtime_usage(domain_async), 0);
	}
}

ZTEST(power_domain_1cpu, test_runtime_parent_disabled_during_child_claim)
{
	struct runtime_call calls[] = {
		{ .call = pm_device_runtime_disable, .dev = domain_async },
		{ .call = pm_device_runtime_disable, .dev = dev_async },
	};

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(dev_async);
	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_enable(dev_async));

	run_runtime_calls_during_disable(calls, ARRAY_SIZE(calls));
	zassert_ok(calls[0].ret);
	zexpect_equal(calls[1].ret, -EAGAIN);
	zassert_true(pm_device_runtime_is_enabled(dev_async));
	zexpect_false(atomic_test_bit(&dev_async->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));

	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_get(dev_async));
	zassert_ok(pm_device_runtime_put(dev_async));
	zassert_equal(pm_device_runtime_usage(domain_async), 0);
}

ZTEST(power_domain_1cpu, test_runtime_get_while_parent_disables)
{
	struct runtime_call calls[] = {
		{ .call = pm_device_runtime_disable, .dev = domain_async },
		{ .call = pm_device_runtime_get, .dev = dev_async },
	};
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(dev_async);
	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_enable(dev_async));

	run_runtime_calls_during_disable(calls, ARRAY_SIZE(calls));
	zassert_ok(calls[0].ret);
	zassert_ok(calls[1].ret);
	zassert_equal(pm_device_runtime_usage(dev_async), 1);

	zassert_ok(pm_device_runtime_disable(dev_async));
	ret = pm_device_power_domain_remove(dev_async, domain_async);
	zexpect_ok(ret, "get on the disabled parent did not acquire a reference");
	if (ret == 0) {
		zassert_ok(pm_device_power_domain_add(dev_async, domain_async));
	}
	zassert_ok(pm_device_runtime_enable(dev_async));
	zassert_ok(pm_device_runtime_enable(domain_async));
}

#define TEST_DOMAIN_RESUME_FAIL DT_NODELABEL(test_domain_resume_fail)
#define TEST_DEV_RESUME_FAIL    DT_NODELABEL(test_dev_resume_fail)

static bool fail_child_action;
static enum pm_device_action child_failed_action;
static unsigned int child_turn_on_count;

static int resume_fail_pm_action(const struct device *dev, enum pm_device_action pm_action)
{
	ARG_UNUSED(dev);

	if (pm_action == PM_DEVICE_ACTION_TURN_ON) {
		child_turn_on_count++;
	}

	return (fail_child_action && pm_action == child_failed_action) ? -EIO : 0;
}

PM_DEVICE_DT_DEFINE(TEST_DOMAIN_RESUME_FAIL, domain_pm_action,
		    COND_CODE_1(CONFIG_TEST_PM_DEVICE_ISR_SAFE, (PM_DEVICE_ISR_SAFE), (0)));
DEVICE_DT_DEFINE(TEST_DOMAIN_RESUME_FAIL, NULL, PM_DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL), NULL,
		 NULL, POST_KERNEL, 10, NULL);

PM_DEVICE_DT_DEFINE(TEST_DEV_RESUME_FAIL, resume_fail_pm_action,
		    COND_CODE_1(CONFIG_TEST_PM_DEVICE_ISR_SAFE, (PM_DEVICE_ISR_SAFE), (0)));
DEVICE_DT_DEFINE(TEST_DEV_RESUME_FAIL, NULL, PM_DEVICE_DT_GET(TEST_DEV_RESUME_FAIL), NULL, NULL,
		 POST_KERNEL, 20, NULL);

/**
 * @brief Test the power domain is released when a device fails to resume
 */
ZTEST(power_domain_1cpu, test_power_domain_resume_failure)
{
	const struct device *resume_fail_domain = DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL);
	const struct device *dev = DEVICE_DT_GET(TEST_DEV_RESUME_FAIL);
	enum pm_device_state state;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(resume_fail_domain);
	pm_device_init_suspended(dev);
	zassert_ok(pm_device_runtime_enable(resume_fail_domain));
	zassert_ok(pm_device_runtime_enable(dev));

	child_failed_action = PM_DEVICE_ACTION_RESUME;
	fail_child_action = true;
	ret = pm_device_runtime_get(dev);
	fail_child_action = false;
	zassert_equal(ret, -EIO);

	/* The domain claimed for the failed resume should be released */
	zassert_false(atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED));
	zassert_equal(pm_device_runtime_usage(resume_fail_domain), 0);
	pm_device_state_get(resume_fail_domain, &state);
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);
}

ZTEST(power_domain_1cpu, test_runtime_mode_switch_failures_can_retry)
{
	const bool has_domain = IS_ENABLED(CONFIG_PM_DEVICE_POWER_DOMAIN);
	const struct device *parent = DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL);
	const struct device *child = DEVICE_DT_GET(TEST_DEV_RESUME_FAIL);
	int ret;

	pm_device_init_suspended(parent);
	pm_device_init_suspended(child);
	zassert_ok(pm_device_runtime_enable(parent));
	zassert_ok(pm_device_runtime_enable(child));

	if (has_domain) {
		resume_failure_domain = parent;
		ret = pm_device_runtime_disable(child);
		resume_failure_domain = NULL;
		zassert_equal(ret, -EIO);
		zassert_true(pm_device_runtime_is_enabled(child));
		zassert_equal(pm_device_runtime_usage(parent), 0);
	}

	child_failed_action = PM_DEVICE_ACTION_RESUME;
	fail_child_action = true;
	ret = pm_device_runtime_disable(child);
	fail_child_action = false;
	zassert_equal(ret, -EIO);
	zassert_equal(pm_device_runtime_usage(child), 0);
	zassert_equal(pm_device_runtime_usage(parent), 0);

	if (has_domain) {
		/* Even if rollback fails, the retry must reuse the outstanding claim. */
		suspend_failure_domain = parent;
		fail_child_action = true;
		ret = pm_device_runtime_disable(child);
		fail_child_action = false;
		suspend_failure_domain = NULL;
		zassert_equal(ret, -EIO);
		zassert_equal(pm_device_runtime_usage(child), 0);
		zassert_equal(pm_device_runtime_usage(parent), 1);
	}

	zassert_ok(pm_device_runtime_disable(child));
	zassert_false(pm_device_runtime_is_enabled(child));
	assert_state(child, PM_DEVICE_STATE_ACTIVE);
	child_failed_action = PM_DEVICE_ACTION_SUSPEND;
	fail_child_action = true;
	ret = pm_device_runtime_enable(child);
	fail_child_action = false;
	zassert_equal(ret, -EIO);
	zassert_false(pm_device_runtime_is_enabled(child));
	assert_state(child, PM_DEVICE_STATE_ACTIVE);

	if (has_domain) {
		zassert_equal(pm_device_runtime_usage(parent), 1);
		suspend_failure_domain = parent;
		ret = pm_device_runtime_enable(child);
		suspend_failure_domain = NULL;
		zassert_equal(ret, -EIO);
		zassert_false(pm_device_runtime_is_enabled(child));
		assert_state(child, PM_DEVICE_STATE_ACTIVE);
		zassert_equal(pm_device_runtime_usage(parent), 1);
	}

	zassert_ok(pm_device_runtime_enable(child));
	zassert_equal(pm_device_runtime_usage(child), 0);
	zassert_equal(pm_device_runtime_usage(parent), 0);
}

ZTEST(power_domain_1cpu, test_runtime_claim_blocks_stale_detach)
{
	const struct device *child = DEVICE_GET(devc);

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(child);
	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_enable(child));
	zassert_ok(pm_device_power_domain_add(child, domain));
	zassert_ok(pm_device_power_domain_add(child, domain_async));
	zassert_ok(pm_device_runtime_disable(child));

	zexpect_equal(pm_device_power_domain_remove(child, domain), -EBUSY);
	zassert_ok(pm_device_runtime_enable(child));
	zassert_equal(pm_device_runtime_usage(domain_async), 0);

	zassert_ok(pm_device_power_domain_remove(child, domain));
	zassert_ok(pm_device_power_domain_remove(child, domain_async));
}

ZTEST(power_domain_1cpu, test_runtime_disable_failure_after_cancelling_domain_release)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(dev_async);
	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_enable(dev_async));
	zassert_ok(pm_device_runtime_get(dev_async));
	zassert_ok(pm_device_action_run(dev_async, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_runtime_put_async(dev_async, K_SECONDS(1)));

	async_resume_failures = 1;
	zassert_equal(pm_device_runtime_disable(dev_async), -EIO);
	zexpect_true(pm_device_runtime_is_enabled(dev_async));
	zexpect_equal(pm_device_runtime_usage(dev_async), 0);
	zexpect_equal(pm_device_runtime_usage(domain_async), 0);

	zassert_ok(pm_device_runtime_disable(dev_async));
	zassert_ok(pm_device_runtime_enable(dev_async));
}

ZTEST(power_domain_1cpu, test_runtime_power_on_failure_can_retry)
{
	const struct device *parent = DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL);
	const struct device *child = DEVICE_DT_GET(TEST_DEV_RESUME_FAIL);

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	for (int notify = 1; notify >= 0; notify--) {
		int ret;

		pm_device_init_suspended(parent);
		pm_device_init_off(child);
		zassert_ok(pm_device_runtime_enable(parent));
		zassert_ok(pm_device_runtime_enable(child));
		child_turn_on_count = 0;
		child_failed_action = PM_DEVICE_ACTION_TURN_ON;
		fail_child_action = true;
		suspend_failure_domain = parent;
		fail_after_domain_notification = notify != 0;
		ret = pm_device_runtime_disable(child);
		fail_child_action = false;
		suspend_failure_domain = NULL;
		fail_after_domain_notification = false;

		zassert_equal(ret, -EAGAIN);
		zassert_equal(pm_device_runtime_usage(child), 0);
		zassert_equal(pm_device_runtime_usage(parent), 1);
		assert_state(child, notify ? PM_DEVICE_STATE_OFF : PM_DEVICE_STATE_SUSPENDED);

		if (notify) {
			/* Another user can keep the domain active without powering on the child. */
			zassert_ok(pm_device_runtime_get(parent));
			zassert_equal(pm_device_runtime_get(child), -EAGAIN);
			assert_state(child, PM_DEVICE_STATE_OFF);
			zassert_equal(pm_device_runtime_usage(child), 0);
			zassert_equal(pm_device_runtime_usage(parent), 1);
			zassert_ok(pm_device_runtime_put(parent));

			zassert_ok(pm_device_runtime_get(child));
		}
		zassert_ok(pm_device_runtime_disable(child));
		assert_state(child, PM_DEVICE_STATE_ACTIVE);
		zassert_equal(child_turn_on_count, 2, "must power on before resuming the child");
		zassert_equal(pm_device_runtime_usage(parent), 1);
		zassert_ok(pm_device_runtime_enable(child));
		zassert_equal(pm_device_runtime_usage(parent), 0);
	}
}

ZTEST(power_domain_1cpu, test_runtime_reenable_nested_domain_failure)
{
	const struct device *parent = DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL);
	const struct device *child = DEVICE_DT_GET(TEST_DEV_RESUME_FAIL);
	enum pm_device_state state;
	int get_ret;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain);
	pm_device_init_suspended(parent);
	pm_device_init_suspended(child);
	zassert_ok(pm_device_runtime_enable(domain));
	zassert_ok(pm_device_runtime_enable(parent));
	zassert_ok(pm_device_runtime_enable(child));
	zassert_ok(pm_device_power_domain_add(parent, domain));
	zassert_ok(pm_device_runtime_get(child));
	zassert_ok(pm_device_runtime_disable(child));

	suspend_failure_domain = domain;
	ret = pm_device_runtime_enable(child);
	suspend_failure_domain = NULL;

	zassert_equal(ret, -EIO);
	zassert_false(pm_device_runtime_is_enabled(child));
	assert_state(child, PM_DEVICE_STATE_ACTIVE);
	zassert_equal(pm_device_runtime_usage(parent), 1);
	zassert_equal(pm_device_runtime_usage(domain), 1);

	suspend_failure_domain = domain;
	resume_failure_domain = parent;
	ret = pm_device_runtime_enable(child);
	suspend_failure_domain = NULL;
	get_ret = pm_device_runtime_get(parent);
	resume_failure_domain = NULL;

	zassert_equal(ret, -EIO);
	zassert_false(pm_device_runtime_is_enabled(child));
	assert_state(parent, PM_DEVICE_STATE_SUSPENDED);
	zexpect_equal(get_ret, -EIO, "get must report the parent resume failure");
	zexpect_equal(pm_device_runtime_usage(parent), 1);
	zexpect_equal(pm_device_runtime_usage(domain), 1);
	if (get_ret == 0) {
		zassert_ok(pm_device_runtime_put(parent));
	}

	zassert_ok(pm_device_runtime_get(parent));
	zassert_ok(pm_device_state_get(parent, &state));
	zexpect_equal(state, PM_DEVICE_STATE_ACTIVE, "get must resume the parent");
	zexpect_equal(pm_device_runtime_usage(parent), 2);
	zexpect_equal(pm_device_runtime_usage(domain), 1);
	zassert_ok(pm_device_runtime_put(parent));

	zassert_ok(pm_device_runtime_enable(child));
	zassert_equal(pm_device_runtime_usage(parent), 0);
	zassert_equal(pm_device_runtime_usage(domain), 0);
	zassert_ok(pm_device_power_domain_remove(parent, domain));
}

ZTEST(power_domain_1cpu, test_runtime_resume_nested_domain_failure_can_retry)
{
	const struct device *parent = DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL);
	const struct device *child = DEVICE_DT_GET(TEST_DEV_RESUME_FAIL);
	int get_ret;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain);
	pm_device_init_suspended(parent);
	pm_device_init_suspended(child);
	zassert_ok(pm_device_runtime_enable(domain));
	zassert_ok(pm_device_runtime_enable(parent));
	zassert_ok(pm_device_runtime_enable(child));
	zassert_ok(pm_device_power_domain_add(parent, domain));

	resume_failure_domain = parent;
	suspend_failure_domain = domain;
	ret = pm_device_runtime_disable(child);
	zexpect_equal(pm_device_runtime_usage(domain), 1);
	get_ret = pm_device_runtime_get(child);
	resume_failure_domain = NULL;
	suspend_failure_domain = NULL;

	zassert_equal(ret, -EIO);
	zassert_equal(get_ret, -EIO);
	zassert_equal(pm_device_runtime_usage(child), 0);
	zassert_equal(pm_device_runtime_usage(parent), 0);
	zassert_equal(pm_device_runtime_usage(domain), 1);
	zassert_equal(pm_device_runtime_disable(domain), -EBUSY);

	zassert_ok(pm_device_runtime_disable(child));
	zexpect_equal(pm_device_runtime_usage(domain), 1, "retry must reuse the reference");
	zassert_ok(pm_device_runtime_enable(child));
	zexpect_equal(pm_device_runtime_usage(parent), 0);
	zexpect_equal(pm_device_runtime_usage(domain), 0, "grandparent reference leaked");
	zassert_ok(pm_device_power_domain_remove(parent, domain));
}

ZTEST(power_domain_1cpu, test_runtime_rejects_disabling_claimed_domain)
{
	const struct device *parent = DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL);
	const struct device *child = DEVICE_DT_GET(TEST_DEV_RESUME_FAIL);
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(parent);
	pm_device_init_suspended(child);
	zassert_ok(pm_device_runtime_enable(parent));
	zassert_ok(pm_device_runtime_enable(child));

	/* The first child reference may be acquired while the domain is already active. */
	zassert_ok(pm_device_runtime_get(parent));
	zassert_ok(pm_device_runtime_disable(child));
	zassert_ok(pm_device_runtime_put(parent));
	zassert_equal(pm_device_runtime_usage(parent), 1);

	zexpect_equal(pm_device_runtime_disable(parent), -EBUSY);
	zassert_true(pm_device_runtime_is_enabled(parent));
	zassert_equal(pm_device_runtime_usage(parent), 1);
	assert_state(parent, PM_DEVICE_STATE_ACTIVE);

	zassert_ok(pm_device_runtime_enable(child));
	zassert_equal(pm_device_runtime_usage(parent), 0);
	zassert_ok(pm_device_runtime_disable(parent));
	zassert_false(pm_device_runtime_is_enabled(parent));

	zassert_ok(pm_device_runtime_get(child));
	zassert_ok(pm_device_runtime_disable(child));
	ret = pm_device_power_domain_remove(child, parent);
	zexpect_ok(ret);
	if (ret == 0) {
		zassert_ok(pm_device_power_domain_add(child, parent));
	}
	zassert_ok(pm_device_runtime_enable(child));
	zassert_ok(pm_device_runtime_enable(parent));
}

ZTEST(power_domain_1cpu, test_runtime_failed_put_retains_domain_reference)
{
	const struct device *parent = DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL);
	const struct device *child = DEVICE_DT_GET(TEST_DEV_RESUME_FAIL);
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(parent);
	pm_device_init_suspended(child);
	zassert_ok(pm_device_runtime_enable(parent));
	zassert_ok(pm_device_runtime_enable(child));
	zassert_ok(pm_device_runtime_get(child));

	fail_after_domain_notification = true;
	suspend_failure_domain = parent;
	ret = pm_device_runtime_put(child);
	suspend_failure_domain = NULL;
	fail_after_domain_notification = false;

	zexpect_equal(ret, IS_ENABLED(CONFIG_TEST_PM_DEVICE_ISR_SAFE) ? -EIO : 0);
	zexpect_equal(pm_device_runtime_usage(child), 0);
	assert_state(child, PM_DEVICE_STATE_OFF);
	zassert_equal(pm_device_runtime_usage(parent), 1);
	ret = pm_device_power_domain_remove(child, parent);
	zexpect_equal(ret, -EBUSY);
	if (ret == 0) {
		zassert_ok(pm_device_power_domain_add(child, parent));
	}

	child_turn_on_count = 0;
	zassert_ok(pm_device_runtime_get(child));
	zexpect_equal(child_turn_on_count, 1, "get must power the child back on");
	zexpect_equal(pm_device_runtime_usage(parent), 1);
	zassert_ok(pm_device_runtime_put(child));
	zexpect_equal(pm_device_runtime_usage(parent), 0, "parent reference leaked");
	zassert_ok(pm_device_runtime_disable(parent));
	zassert_ok(pm_device_runtime_enable(parent));
}

ZTEST(power_domain_1cpu, test_runtime_failed_async_put_retains_domain_reference)
{
#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
	static struct k_work_sync sync;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain_async);
	pm_device_init_suspended(dev_async);
	zassert_ok(pm_device_runtime_enable(domain_async));
	zassert_ok(pm_device_runtime_enable(dev_async));
	zassert_ok(pm_device_runtime_get(dev_async));

	suspend_failure_domain = domain_async;
	ret = pm_device_runtime_put_async(dev_async, K_NO_WAIT);
	k_work_flush_delayable(&dev_async->pm->work, &sync);
	suspend_failure_domain = NULL;

	zassert_ok(ret);
	assert_state(dev_async, PM_DEVICE_STATE_SUSPENDED);
	zexpect_equal(pm_device_runtime_usage(dev_async), 0);
	zassert_equal(pm_device_runtime_usage(domain_async), 1);

	zassert_ok(pm_device_runtime_get(dev_async));
	zexpect_equal(pm_device_runtime_usage(domain_async), 1, "get must reuse the reference");
	zassert_ok(pm_device_runtime_put_async(dev_async, K_NO_WAIT));
	k_work_flush_delayable(&dev_async->pm->work, &sync);
	zexpect_equal(pm_device_runtime_usage(domain_async), 0, "parent reference leaked");
	zassert_ok(pm_device_runtime_disable(domain_async));
	zassert_ok(pm_device_runtime_enable(domain_async));
#else
	ztest_test_skip();
#endif
}

ZTEST(power_domain_1cpu, test_runtime_failed_ancestor_put_releases_child_reference)
{
	const struct device *parent = DEVICE_DT_GET(TEST_DOMAIN_RESUME_FAIL);
	const struct device *child = DEVICE_DT_GET(TEST_DEV_RESUME_FAIL);
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	pm_device_init_suspended(domain);
	pm_device_init_suspended(parent);
	pm_device_init_suspended(child);
	zassert_ok(pm_device_runtime_enable(domain));
	zassert_ok(pm_device_runtime_enable(parent));
	zassert_ok(pm_device_runtime_enable(child));
	zassert_ok(pm_device_power_domain_add(parent, domain));
	zassert_ok(pm_device_runtime_get(child));

	suspend_failure_domain = domain;
	ret = pm_device_runtime_put(child);
	suspend_failure_domain = NULL;

	zexpect_equal(ret, IS_ENABLED(CONFIG_TEST_PM_DEVICE_ISR_SAFE) ? -EIO : 0);
	zexpect_equal(pm_device_runtime_usage(child), 0);
	zexpect_equal(pm_device_runtime_usage(parent), 0);
	zassert_equal(pm_device_runtime_usage(domain), 1);
	zassert_ok(pm_device_power_domain_remove(child, parent));
	zassert_ok(pm_device_power_domain_add(child, parent));

	ret = pm_device_runtime_disable(domain);
	zexpect_equal(ret, -EBUSY);
	if (ret == 0) {
		zassert_ok(pm_device_runtime_enable(domain));
	}

	zassert_ok(pm_device_runtime_get(child));
	zexpect_equal(pm_device_runtime_usage(domain), 1, "get must reuse the reference");
	zassert_ok(pm_device_runtime_put(child));
	zexpect_equal(pm_device_runtime_usage(parent), 0);
	zexpect_equal(pm_device_runtime_usage(domain), 0, "grandparent reference leaked");
	zassert_ok(pm_device_power_domain_remove(parent, domain));
}

ZTEST(power_domain_1cpu, test_on_power_domain)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	zassert_true(device_is_ready(domain), "Device is not ready!");
	zassert_true(device_is_ready(deva), "Device is not ready!");
	devc = DEVICE_GET(devc);
	zassert_true(device_is_ready(devc), "Device is not ready!");

	pm_device_power_domain_remove(deva, domain);
	zassert_false(pm_device_on_power_domain(deva), "deva is in the power domain.");
	pm_device_power_domain_add(deva, domain);
	zassert_true(pm_device_on_power_domain(deva), "deva is not in the power domain.");

	pm_device_power_domain_add(devc, domain);
	zassert_true(pm_device_on_power_domain(devc), "devc is not in the power domain.");
	pm_device_power_domain_remove(devc, domain);
	zassert_false(pm_device_on_power_domain(devc), "devc in the power domain.");
}

ZTEST(power_domain_1cpu, test_power_domain_add_remove_duplicate)
{
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	devc = DEVICE_GET(devc);
	zassert_true(device_is_ready(devc), "Device is not ready!");

	ret = pm_device_power_domain_remove(devc, domain);
	zassert_equal(ret, -ENOENT);

	ret = pm_device_power_domain_add(devc, domain);
	zassert_equal(ret, 0);
	zassert_true(pm_device_on_power_domain(devc), "devc is not in the power domain.");

	ret = pm_device_power_domain_add(devc, domain);
	zassert_equal(ret, -EALREADY);
	zassert_true(pm_device_on_power_domain(devc), "devc is not in the power domain.");

	ret = pm_device_power_domain_remove(devc, domain);
	zassert_equal(ret, 0);
	zassert_false(pm_device_on_power_domain(devc), "devc in the power domain.");

	ret = pm_device_power_domain_remove(devc, domain);
	zassert_equal(ret, -ENOENT);
}

/**
 * @brief Test adding and removing devices without power domain support
 *
 * Without @kconfig{CONFIG_PM_DEVICE_POWER_DOMAIN}, adding a device to or
 * removing it from a power domain is not supported, even when
 * @kconfig{CONFIG_DEVICE_DEPS_DYNAMIC} is enabled.
 */
ZTEST(power_domain_1cpu, test_power_domain_add_remove_unsupported)
{
	Z_TEST_SKIP_IFDEF(CONFIG_PM_DEVICE_POWER_DOMAIN);

	devc = DEVICE_GET(devc);
	zassert_true(device_is_ready(devc), "Device is not ready!");

	zassert_equal(pm_device_power_domain_add(devc, domain), -ENOSYS);
	zassert_equal(pm_device_power_domain_remove(devc, domain), -ENOSYS);
	zassert_false(pm_device_on_power_domain(devc));
}

ZTEST_SUITE(power_domain_1cpu, NULL, NULL, ztest_simple_1cpu_before,
			ztest_simple_1cpu_after, NULL);
