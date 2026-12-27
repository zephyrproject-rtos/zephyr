/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A build without threads. The main suite cannot run there: a zassert then leaves the test with
 * a plain return, so it cannot be used in a helper that returns a value.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/safety/self_test.h>
#include <zephyr/ztest.h>

static int fn_pass(const struct self_test_context *ctx)
{
	ARG_UNUSED(ctx);
	return 0;
}

static int fn_fail(const struct self_test_context *ctx)
{
	ARG_UNUSED(ctx);
	return -EIO;
}

SELF_TEST_DEFINE(boot_early, SELF_TEST_CAT_CPU, SELF_TEST_LEVEL_EARLY, 10,
		 SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_CRITICAL, fn_pass, "first boot level");
SELF_TEST_DEFINE(boot_app, SELF_TEST_CAT_CPU, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_CRITICAL, fn_pass, "last boot level");
SELF_TEST_DEFINE_EX(rt_pass, SELF_TEST_CAT_RAM, SELF_TEST_LEVEL_APPLICATION, 20,
		    SELF_TEST_FLAG_RUNTIME_OK | SELF_TEST_FLAG_IRQ_LOCK, fn_pass,
		    "passes with interrupts locked", NULL, 1000000);
SELF_TEST_DEFINE(rt_crit_fail, SELF_TEST_CAT_FLASH, SELF_TEST_LEVEL_APPLICATION, 30,
		 SELF_TEST_FLAG_RUNTIME_OK | SELF_TEST_FLAG_CRITICAL, fn_fail, "critical, fails");

static int hook_rc;

static void completion_hook(const struct self_test_context *ctx,
			    const struct self_test_result_record *rec)
{
	ARG_UNUSED(ctx);

	if (rec->result != SELF_TEST_RESULT_FAIL) {
		return;
	}

	hook_rc = self_test_run_by_name("rt_pass", 0, NULL);
}
SELF_TEST_COMPLETION_HOOK_DEFINE(no_threads_hook, completion_hook);

static int safe_state_calls;

enum self_test_action self_test_safe_state(const struct self_test_context *ctx,
					   const struct self_test_result_record *rec)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(rec);

	safe_state_calls++;

	return SELF_TEST_ACTION_CONTINUE;
}

ZTEST(self_test_no_threads, test_boot_tests_ran)
{
	bool passed = false;

	zassert_ok(self_test_boot_passed(&passed));
	zassert_true(passed);
}

ZTEST(self_test_no_threads, test_run_passes)
{
	struct self_test_stats stats;

	zassert_ok(self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_RAM), &stats));
	zassert_equal(stats.total, 1);
	zassert_equal(stats.passed, 1);
}

ZTEST(self_test_no_threads, test_critical_failure_reaches_safe_state)
{
	enum self_test_result result;

	hook_rc = 0;
	safe_state_calls = 0;

	zassert_ok(self_test_run_by_name("rt_crit_fail", 0, &result));
	zassert_equal(result, SELF_TEST_RESULT_FAIL);
	zassert_equal(hook_rc, -EALREADY, "a hook must not run tests");
	zassert_equal(safe_state_calls, 1);
}

static volatile int isr_rc;

static void isr_run(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	isr_rc = self_test_run_by_name("rt_pass", 0, NULL);
}
static K_TIMER_DEFINE(isr_timer, isr_run, NULL);

ZTEST(self_test_no_threads, test_isr_may_not_run_tests)
{
	isr_rc = 1;
	k_timer_start(&isr_timer, K_MSEC(20), K_NO_WAIT);

	for (int i = 0; i < 100 && isr_rc == 1; i++) {
		k_busy_wait(10 * USEC_PER_MSEC);
	}

	zassert_equal(isr_rc, -EWOULDBLOCK);
}

ZTEST_SUITE(self_test_no_threads, NULL, NULL, NULL, NULL, NULL);
