/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/utils.h>
#include <zephyr/platform/hooks.h>
#include <zephyr/safety/self_test.h>
#include <zephyr/ztest.h>

#include "self_test_internal.h"

/* Comfortably over the 100 us budget on any target. */
#define SLOW_US      5000
#define TIGHT_BUDGET 100
#define LOOSE_BUDGET 10000000

/* Test functions */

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

static int fn_slow(const struct self_test_context *ctx)
{
	ARG_UNUSED(ctx);
	k_busy_wait(SLOW_US);
	return 0;
}

static int fn_slow_fail(const struct self_test_context *ctx)
{
	ARG_UNUSED(ctx);
	k_busy_wait(SLOW_US);
	return -EIO;
}

/* Records the order boot tests actually ran in, via the context. */
#define BOOT_ORDER_MAX 4
static uint8_t boot_order[BOOT_ORDER_MAX];
static uint8_t boot_order_n;

static int fn_record(const struct self_test_context *ctx)
{
	if (boot_order_n < BOOT_ORDER_MAX) {
		boot_order[boot_order_n++] = ctx->test->priority;
	}
	return 0;
}

static bool interrupts_are_on(void)
{
	unsigned int key = arch_irq_lock();
	bool on = arch_irq_unlocked(key);

	arch_irq_unlock(key);

	return on;
}

/* The value lands in the result record, so each test tells what it saw. */
static int fn_interrupts_must_be_off(const struct self_test_context *ctx)
{
	ARG_UNUSED(ctx);
	return interrupts_are_on() ? -EPERM : 0;
}

/*
 * Overwrites RAM that an interrupt handler reads, until the handler has had time to run, and
 * restores it. The second version keeps the handler out.
 */
#define LIVE_VALUE   0x600dda7aU
#define LIVE_PATTERN 0x55555555U
static volatile uint32_t live_ram = LIVE_VALUE;
static volatile bool live_isr_ran;

static bool pre_kernel_1_started;

static int note_pre_kernel_1(void)
{
	pre_kernel_1_started = true;
	return 0;
}
SYS_INIT(note_pre_kernel_1, PRE_KERNEL_1, 0);

static int fn_at_early(const struct self_test_context *ctx)
{
	return (ctx->init_level == SELF_TEST_LEVEL_EARLY && !pre_kernel_1_started) ? 0 : -EIO;
}

static int fn_live_ram(const struct self_test_context *ctx)
{
	const uint32_t backup = live_ram;

	ARG_UNUSED(ctx);

	live_ram = LIVE_PATTERN;
	/* The timer is set to one tick, so it expires within two. */
	k_busy_wait(k_ticks_to_us_ceil32(3));
	/* An emulator on a busy host can deliver the interrupt later than that. */
	for (int i = 0; i < 100 && interrupts_are_on() && !live_isr_ran; i++) {
		k_busy_wait(k_ticks_to_us_ceil32(1));
	}
	live_ram = backup;

	return 0;
}

static int fn_live_ram_locked(const struct self_test_context *ctx)
{
	unsigned int key = k_irq_lock();
	int rc = fn_live_ram(ctx);

	k_irq_unlock(key);

	return rc;
}

/* The failure record as a test, a completion hook and the safe-state handler found it. */
static struct z_self_test_failure_record record_in_test;
static struct z_self_test_failure_record record_in_hook;
static struct z_self_test_failure_record record_in_safe_state;

static int fn_copy_record(const struct self_test_context *ctx)
{
	ARG_UNUSED(ctx);
	record_in_test = z_self_test_failure;
	return 0;
}

/*
 * Registrations. One runtime test per category that a sweep below checks, so each sweep has
 * an unambiguous expected membership.
 */

SELF_TEST_DEFINE(rt_cpu_ok, SELF_TEST_CAT_CPU, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK, fn_pass, "runtime, passes");

SELF_TEST_DEFINE(rt_ram_fail, SELF_TEST_CAT_RAM, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK, fn_fail, "runtime, fails");

SELF_TEST_DEFINE(rt_flash_ok, SELF_TEST_CAT_FLASH, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK, fn_pass, "runtime, passes");

SELF_TEST_DEFINE(rt_destructive, SELF_TEST_CAT_CLOCK, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK | SELF_TEST_FLAG_DESTRUCTIVE, fn_pass,
		 "runtime, destructive");

/* Nothing runs it with the opt-in, so its stored result stays NOT_RUN. Keep CLOCK destructive. */
SELF_TEST_DEFINE(rt_never_run, SELF_TEST_CAT_CLOCK, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK | SELF_TEST_FLAG_DESTRUCTIVE, fn_pass,
		 "runtime, destructive, never run");

SELF_TEST_DEFINE_EX(rt_slow, SELF_TEST_CAT_ADC, SELF_TEST_LEVEL_APPLICATION, 10,
		    SELF_TEST_FLAG_RUNTIME_OK, fn_slow, "over budget, sound", NULL, TIGHT_BUDGET);

SELF_TEST_DEFINE_EX(rt_slow_fail, SELF_TEST_CAT_WATCHDOG, SELF_TEST_LEVEL_APPLICATION, 10,
		    SELF_TEST_FLAG_RUNTIME_OK, fn_slow_fail, "over budget and broken", NULL,
		    TIGHT_BUDGET);

SELF_TEST_DEFINE_EX(rt_quick, SELF_TEST_CAT_COMM, SELF_TEST_LEVEL_APPLICATION, 10,
		    SELF_TEST_FLAG_RUNTIME_OK, fn_pass, "within budget", NULL, LOOSE_BUDGET);

SELF_TEST_DEFINE(rt_crit_fail, SELF_TEST_CAT_GPIO, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK | SELF_TEST_FLAG_CRITICAL, fn_fail,
		 "runtime, critical, fails");

SELF_TEST_DEFINE(rt_live_ram, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK, fn_live_ram, "runtime, takes no lock");

SELF_TEST_DEFINE(rt_live_ram_locked, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK, fn_live_ram_locked, "runtime, takes its own lock");

SELF_TEST_DEFINE_EX(rt_live_ram_flag, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_APPLICATION, 10,
		    SELF_TEST_FLAG_RUNTIME_OK | SELF_TEST_FLAG_IRQ_LOCK, fn_live_ram,
		    "runtime, locked by the subsystem", NULL, LOOSE_BUDGET);

SELF_TEST_DEFINE_EX(rt_locked_crit_fail, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_APPLICATION, 10,
		    SELF_TEST_FLAG_RUNTIME_OK | SELF_TEST_FLAG_CRITICAL | SELF_TEST_FLAG_IRQ_LOCK,
		    fn_slow_fail, "locked, over budget and broken", NULL, TIGHT_BUDGET);

SELF_TEST_DEFINE(rt_copy_record, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK, fn_copy_record, "runtime, passes");

SELF_TEST_DEFINE(rt_crit_copy_record, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_APPLICATION, 10,
		 SELF_TEST_FLAG_RUNTIME_OK | SELF_TEST_FLAG_CRITICAL, fn_copy_record,
		 "runtime, critical, passes");

/* One before the kernel starts and one after. */
SELF_TEST_DEFINE_EX(boot_locked_pre, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_PRE_KERNEL_1, 10,
		    SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_IRQ_LOCK, fn_interrupts_must_be_off,
		    "boot, locked, no kernel yet", NULL, LOOSE_BUDGET);
SELF_TEST_DEFINE_EX(boot_locked_post, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_POST_KERNEL, 10,
		    SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_IRQ_LOCK, fn_interrupts_must_be_off,
		    "boot, locked", NULL, LOOSE_BUDGET);

SELF_TEST_DEFINE(boot_at_early, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_EARLY, 10,
		 SELF_TEST_FLAG_BOOT_OK, fn_at_early, "boot, before PRE_KERNEL_1");

/* Makes the completion hook see a failure before there is a system timer. */
SELF_TEST_DEFINE(boot_early_fail, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_PRE_KERNEL_1, 20,
		 SELF_TEST_FLAG_BOOT_OK, fn_fail, "boot, fails, no timer yet");

/*
 * Boot-order probes. One, two and three digit priorities with names out of order, so only
 * a correct linker layout runs them as 5, 20, 100. One priority comes from a macro.
 */
#define PROBE_PRIO 20

SELF_TEST_DEFINE(boot_alpha, SELF_TEST_CAT_STACK, SELF_TEST_LEVEL_POST_KERNEL, 100,
		 SELF_TEST_FLAG_BOOT_OK, fn_record, "third");
SELF_TEST_DEFINE(boot_bravo, SELF_TEST_CAT_STACK, SELF_TEST_LEVEL_POST_KERNEL, 5,
		 SELF_TEST_FLAG_BOOT_OK, fn_record, "first");
SELF_TEST_DEFINE(boot_charlie, SELF_TEST_CAT_STACK, SELF_TEST_LEVEL_POST_KERNEL, PROBE_PRIO,
		 SELF_TEST_FLAG_BOOT_OK, fn_record, "second");

#ifdef CONFIG_SELF_TEST_TESTS_BOOT_PASS
SELF_TEST_DEFINE(boot_crit, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_POST_KERNEL, 40,
		 SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_CRITICAL, fn_pass,
		 "critical boot, passes");
#endif
#ifdef CONFIG_SELF_TEST_TESTS_BOOT_FAIL
SELF_TEST_DEFINE(boot_crit, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_POST_KERNEL, 40,
		 SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_CRITICAL, fn_fail, "critical boot, fails");
#endif

/* Start-up tests: the result is reported before the kernel starts and published later. */
SELF_TEST_STARTUP_DEFINE(start_pass, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_PRE_KERNEL_2, 10, 0,
			 "reported as passed");
SELF_TEST_STARTUP_DEFINE(start_fail, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_PRE_KERNEL_2, 20, 0,
			 "reported as failed");
SELF_TEST_STARTUP_DEFINE(start_silent, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_PRE_KERNEL_2, 30, 0,
			 "never reported");
SELF_TEST_STARTUP_DEFINE(start_torn, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_PRE_KERNEL_2, 40, 0,
			 "report cut short");
#ifdef CONFIG_SELF_TEST_TESTS_BOOT_FAIL
SELF_TEST_STARTUP_DEFINE(start_crit, SELF_TEST_CAT_OTHER, SELF_TEST_LEVEL_PRE_KERNEL_2, 50,
			 SELF_TEST_FLAG_CRITICAL, "critical, reported as failed");
#endif

static void report_startup_tests(void)
{
	SELF_TEST_STARTUP_REPORT(start_pass, 0);
	SELF_TEST_STARTUP_REPORT(start_fail, -EIO);

	/* A reset between the two writes leaves a check word that does not match. */
	SELF_TEST_STARTUP_REPORT(start_torn, -EIO);
	Z_SELF_TEST_STARTUP(start_torn).error_code = 0;

#ifdef CONFIG_SELF_TEST_TESTS_BOOT_FAIL
	SELF_TEST_STARTUP_REPORT(start_crit, -EILSEQ);
#endif
}

#ifdef CONFIG_SELF_TEST_STARTUP_HOOK
int self_test_startup_hook(void)
{
	report_startup_tests();

	return 0;
}
#else
static int report_startup_tests_early(void)
{
	report_startup_tests();

	return 0;
}

SYS_INIT(report_startup_tests_early, EARLY, 0);
#endif

/* Hooks */

/* Counts every completion hook and safe-state call, to check their order. */
static int call_order;

static int completion_calls;
static int completion_order;
static int completion_nested_rc;
static const struct self_test *completion_test;
static struct self_test_result_record completion_rec;

/* Set by the completion hook for a failed run only. */
static atomic_t failed_runs;
static int hook_cat_rc;
static struct self_test_stats hook_cat_stats;
static bool hook_interrupts_on;
static int early_hook_rc;

static void completion_hook(const struct self_test_context *ctx,
			    const struct self_test_result_record *rec)
{
	completion_calls++;
	completion_order = ++call_order;
	completion_test = ctx->test;
	completion_rec = *rec;
	completion_nested_rc = self_test_run_by_name("rt_cpu_ok", 0, NULL);

	if (rec->result != SELF_TEST_RESULT_FAIL) {
		return;
	}

	atomic_inc(&failed_runs);
	record_in_hook = z_self_test_failure;
	hook_interrupts_on = interrupts_are_on();
	hook_cat_rc = self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_CPU), &hook_cat_stats);

	if (ctx->init_level == SELF_TEST_LEVEL_PRE_KERNEL_1) {
		early_hook_rc = completion_nested_rc;
	}
}
SELF_TEST_COMPLETION_HOOK_DEFINE(suite_hook, completion_hook);

static atomic_t safe_state_calls;
static int safe_state_order;
static int safe_state_nested_rc;
static int safe_state_get_rc;
static bool safe_state_interrupts_on;

enum self_test_action self_test_safe_state(const struct self_test_context *ctx,
					   const struct self_test_result_record *rec)
{
	struct self_test_result_record tmp;

	ARG_UNUSED(ctx);
	ARG_UNUSED(rec);

	atomic_inc(&safe_state_calls);
	safe_state_order = ++call_order;
	record_in_safe_state = z_self_test_failure;
	safe_state_interrupts_on = interrupts_are_on();
	safe_state_nested_rc = self_test_run_by_name("rt_cpu_ok", 0, NULL);
	safe_state_get_rc = self_test_get_result(self_test_get("rt_cpu_ok"), &tmp);

	return SELF_TEST_ACTION_CONTINUE;
}

/* Calls the run API before there is a system timer. The test it asks for would fail. */
static int early_run_rc;
static int early_category_rc;
static struct self_test_result_record early_rec;

static int run_tests_too_early(void)
{
	early_run_rc = self_test_run_by_name("rt_ram_fail", 0, NULL);
	early_category_rc = self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_RAM), NULL);
	(void)self_test_get_result(self_test_get("rt_ram_fail"), &early_rec);

	return 0;
}
SYS_INIT(run_tests_too_early, PRE_KERNEL_1, 0);

/* Helpers */

struct cat_count {
	enum self_test_category cat;
	uint32_t n;
};

static bool count_in_category(const struct self_test *test, void *user_data)
{
	struct cat_count *c = user_data;

	if (test->category == c->cat) {
		c->n++;
	}
	return true;
}

static uint32_t registered_in_category(enum self_test_category cat)
{
	struct cat_count c = {.cat = cat, .n = 0};

	self_test_foreach(count_in_category, &c);
	return c.n;
}

static const struct self_test *must_get(const char *name)
{
	const struct self_test *t = self_test_get(name);

	zassert_not_null(t, "test '%s' is not registered", name);
	return t;
}

static struct self_test_result_record result_of(const char *name)
{
	struct self_test_result_record rec;

	zassert_ok(self_test_get_result(must_get(name), &rec));
	return rec;
}

/*
 * Boot-time observations, captured once before any test perturbs the stored
 * records.
 */

static uint8_t captured_order[BOOT_ORDER_MAX];
static uint8_t captured_order_n;
static int captured_boot_rc;
static bool captured_boot_passed;

static void *suite_setup(void)
{
	captured_order_n = boot_order_n;
	memcpy(captured_order, boot_order, sizeof(captured_order));
	captured_boot_rc = self_test_boot_passed(&captured_boot_passed);

	return NULL;
}

ZTEST_SUITE(self_test_api, NULL, suite_setup, NULL, NULL, NULL);

/* Registration and lookup */

ZTEST(self_test_api, test_get_by_name)
{
	const struct self_test *t = must_get("rt_cpu_ok");

	zassert_str_equal(t->name, "rt_cpu_ok");
	zassert_equal(t->category, SELF_TEST_CAT_CPU);
	zassert_equal(t->init_level, SELF_TEST_LEVEL_APPLICATION);
	zassert_is_null(self_test_get("no_such_test"));
	zassert_is_null(self_test_get(NULL));
}

static bool count_all(const struct self_test *test, void *user_data)
{
	ARG_UNUSED(test);
	(*(uint32_t *)user_data)++;
	return true;
}

static bool stop_after_first(const struct self_test *test, void *user_data)
{
	ARG_UNUSED(test);
	(*(uint32_t *)user_data)++;
	return false;
}

ZTEST(self_test_api, test_foreach)
{
	uint32_t all = 0;
	uint32_t one = 0;

	self_test_foreach(count_all, &all);
	zassert_true(all >= 8, "expected at least the suite's own tests, saw %u", all);

	self_test_foreach(stop_after_first, &one);
	zassert_equal(one, 1, "returning false must stop iteration");

	self_test_foreach(NULL, NULL);
}

/* Argument validation */

ZTEST(self_test_api, test_invalid_arguments)
{
	struct self_test_result_record rec;
	struct self_test_summary summary;
	struct self_test_stats stats;
	bool passed;

	zassert_equal(self_test_run(NULL, 0, NULL), -EINVAL);
	zassert_equal(self_test_run_by_name(NULL, 0, NULL), -EINVAL);
	zassert_equal(self_test_run_by_name("no_such_test", 0, NULL), -ENOENT);
	zassert_equal(self_test_get_result(NULL, &rec), -EINVAL);
	zassert_equal(self_test_get_result(must_get("rt_cpu_ok"), NULL), -EINVAL);
	zassert_equal(self_test_get_summary(NULL), -EINVAL);
	zassert_equal(self_test_boot_passed(NULL), -EINVAL);
	zassert_equal(self_test_run_category(0, &stats), -EINVAL);

	ARG_UNUSED(summary);
	ARG_UNUSED(passed);
}

/* Execution and policy */

ZTEST(self_test_api, test_run_pass_and_fail)
{
	enum self_test_result r;
	struct self_test_result_record rec;

	zassert_ok(self_test_run_by_name("rt_cpu_ok", 0, &r));
	zassert_equal(r, SELF_TEST_RESULT_PASS);
	rec = result_of("rt_cpu_ok");
	zassert_equal(rec.result, SELF_TEST_RESULT_PASS);
	zassert_equal(rec.error_code, 0);

	zassert_ok(self_test_run_by_name("rt_ram_fail", 0, &r));
	zassert_equal(r, SELF_TEST_RESULT_FAIL);
	rec = result_of("rt_ram_fail");
	zassert_equal(rec.result, SELF_TEST_RESULT_FAIL);
	zassert_equal(rec.error_code, -EIO, "the test's own return value must be preserved");
}

ZTEST(self_test_api, test_run_counter_counts_finished_runs)
{
	const uint32_t passed = result_of("rt_cpu_ok").run_counter;
	const uint32_t failed = result_of("rt_ram_fail").run_counter;
	const uint32_t skipped = result_of("boot_bravo").run_counter;
	enum self_test_result r;

	for (int i = 1; i <= 2; i++) {
		zassert_ok(self_test_run_by_name("rt_cpu_ok", 0, NULL));
		zassert_equal(result_of("rt_cpu_ok").run_counter, passed + i);

		zassert_ok(self_test_run_by_name("rt_ram_fail", 0, NULL));
		zassert_equal(result_of("rt_ram_fail").run_counter, failed + i);
	}

	zassert_true(skipped > 0, "the run at boot counts");
	zassert_ok(self_test_run_by_name("boot_bravo", 0, &r));
	zassert_equal(r, SELF_TEST_RESULT_SKIP);
	zassert_equal(result_of("boot_bravo").run_counter, skipped);
}

ZTEST(self_test_api, test_run_counter_wraps)
{
	const struct self_test *test = must_get("rt_cpu_ok");

	test->result->run_counter = UINT32_MAX;
	zassert_ok(self_test_run(test, 0, NULL));
	zassert_equal(result_of("rt_cpu_ok").run_counter, 0);
}

ZTEST(self_test_api, test_boot_only_test_is_skipped_at_runtime)
{
	struct self_test_result_record before = result_of("boot_bravo");
	struct self_test_result_record after;
	enum self_test_result r;

	zassert_ok(self_test_run_by_name("boot_bravo", 0, &r));
	zassert_equal(r, SELF_TEST_RESULT_SKIP, "no RUNTIME_OK flag");

	after = result_of("boot_bravo");
	zassert_equal(after.result, before.result, "a skip must not overwrite the record");
	zassert_equal(after.duration_us, before.duration_us);
}

ZTEST(self_test_api, test_destructive_needs_opt_in)
{
	enum self_test_result r;

	zassert_ok(self_test_run_by_name("rt_destructive", 0, &r));
	zassert_equal(r, SELF_TEST_RESULT_SKIP, "destructive without the opt-in");

	zassert_ok(self_test_run_by_name("rt_destructive", SELF_TEST_OPT_ALLOW_DESTRUCTIVE, &r));
	zassert_equal(r, SELF_TEST_RESULT_PASS, "destructive with the opt-in");
}

/* Category mask encoding */

ZTEST(self_test_api, test_category_mask_selects_that_category)
{
	struct self_test_stats stats;

	zassert_ok(self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_FLASH), &stats));
	zassert_equal(stats.total, registered_in_category(SELF_TEST_CAT_FLASH));
	zassert_equal(stats.passed, 1, "rt_flash_ok is the only FLASH test and it passes");
	zassert_equal(stats.failed, 0);
}

ZTEST(self_test_api, test_category_mask_combines)
{
	struct self_test_stats stats;
	uint32_t expect = registered_in_category(SELF_TEST_CAT_CPU) +
			  registered_in_category(SELF_TEST_CAT_FLASH);

	zassert_ok(self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_CPU) |
						  SELF_TEST_CAT_BIT(SELF_TEST_CAT_FLASH),
					  &stats));
	zassert_equal(stats.total, expect);
	zassert_equal(stats.passed, expect);
}

/*
 * Regression guard for the original defect: the mask is bit-encoded, so a raw
 * category value selects whatever category sits at that bit position, not the
 * category itself. SELF_TEST_CAT_RAM is 1, which is BIT(SELF_TEST_CAT_CPU).
 */
ZTEST(self_test_api, test_category_mask_is_bit_encoded_not_value_encoded)
{
	struct self_test_stats by_raw_value;
	struct self_test_stats by_cpu_bit;

	BUILD_ASSERT(SELF_TEST_CAT_RAM == 1, "this guard assumes CAT_RAM is enum value 1");
	BUILD_ASSERT(SELF_TEST_CAT_BIT(SELF_TEST_CAT_CPU) == 1);

	zassert_ok(self_test_run_category(SELF_TEST_CAT_RAM, &by_raw_value));
	zassert_ok(self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_CPU), &by_cpu_bit));

	zassert_equal(by_raw_value.total, by_cpu_bit.total);
	zassert_equal(by_raw_value.passed, by_cpu_bit.passed);
	zassert_equal(by_raw_value.total, registered_in_category(SELF_TEST_CAT_CPU),
		      "a raw category value must select by bit position, not by value");
}

ZTEST(self_test_api, test_category_mask_all)
{
	struct self_test_stats stats;
	uint32_t all = 0;

	self_test_foreach(count_all, &all);

	zassert_ok(self_test_run_category(UINT32_MAX, &stats));
	zassert_equal(stats.total, all, "UINT32_MAX must consider every registered test");
	zassert_true(stats.not_run > 0, "boot-only tests must be counted as not run");
	zassert_equal(stats.total, stats.passed + stats.failed + stats.not_run,
		      "the outcome buckets must account for every test");
}

ZTEST(self_test_api, test_sweep_counts_the_tests_it_skips_as_not_run)
{
	struct self_test_stats stats;

	/* Every CLOCK test is destructive, so a sweep runs none of them */
	zassert_ok(self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_CLOCK), &stats));
	zassert_equal(stats.total, registered_in_category(SELF_TEST_CAT_CLOCK));
	zassert_true(stats.total >= 2);
	zassert_equal(stats.not_run, stats.total);
	zassert_equal(stats.passed, 0);
	zassert_equal(stats.failed, 0);
}

/* Duration budget */

ZTEST(self_test_api, test_budget_overrun_is_recorded)
{
	struct self_test_result_record rec;

	zassert_ok(self_test_run_by_name("rt_slow", 0, NULL));
	rec = result_of("rt_slow");

	zassert_true(rec.over_budget, "a %u us test must exceed a %u us budget", SLOW_US,
		     TIGHT_BUDGET);
	zassert_true(rec.duration_us >= SLOW_US, "duration %u us is implausibly short",
		     rec.duration_us);
	zassert_equal(rec.error_code, 0, "the test returned 0 and that must survive");

	if (IS_ENABLED(CONFIG_SELF_TEST_BUDGET_FAILS)) {
		zassert_equal(rec.result, SELF_TEST_RESULT_FAIL,
			      "with BUDGET_FAILS the overrun becomes the verdict");
	} else {
		zassert_equal(rec.result, SELF_TEST_RESULT_PASS,
			      "by default an overrun must not fail a sound test");
	}
}

/* The overrun used to be dropped entirely when the test had already failed. */
ZTEST(self_test_api, test_budget_overrun_recorded_on_a_failing_test)
{
	struct self_test_result_record rec;

	zassert_ok(self_test_run_by_name("rt_slow_fail", 0, NULL));
	rec = result_of("rt_slow_fail");

	zassert_equal(rec.result, SELF_TEST_RESULT_FAIL);
	zassert_equal(rec.error_code, -EIO, "-ETIME must not overwrite the test's own error");
	zassert_true(rec.over_budget, "an overrun on a failing test must still be recorded");
}

ZTEST(self_test_api, test_within_budget_is_not_flagged)
{
	struct self_test_result_record rec;

	zassert_ok(self_test_run_by_name("rt_quick", 0, NULL));
	rec = result_of("rt_quick");

	zassert_equal(rec.result, SELF_TEST_RESULT_PASS);
	zassert_false(rec.over_budget);
}

ZTEST(self_test_api, test_stats_count_overruns)
{
	struct self_test_stats stats;

	zassert_ok(self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_ADC), &stats));
	zassert_equal(stats.total, registered_in_category(SELF_TEST_CAT_ADC));
	zassert_equal(stats.over_budget, 1, "an advisory overrun must stay visible in stats");

	zassert_ok(self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_COMM), &stats));
	zassert_equal(stats.over_budget, 0);
}

/* Reentrancy */

static void check_one_completion(const char *name, enum self_test_result result)
{
	const struct self_test *test = must_get(name);
	struct self_test_result_record stored;

	completion_calls = 0;
	completion_nested_rc = 0;
	zassert_ok(self_test_run(test, 0, NULL));
	stored = result_of(name);

	zassert_equal(completion_calls, 1, "%s: once per finished run", name);
	zassert_equal_ptr(completion_test, test);
	zassert_equal(completion_rec.result, result);
	zassert_equal(completion_rec.error_code, stored.error_code);
	zassert_equal(completion_rec.duration_us, stored.duration_us);
	zassert_equal(completion_rec.over_budget, stored.over_budget);
	zassert_equal(completion_rec.run_counter, stored.run_counter);
	zassert_equal(completion_nested_rc, -EALREADY, "a hook must not run tests");
}

ZTEST(self_test_api, test_completion_hook_sees_every_finished_run)
{
	check_one_completion("rt_cpu_ok", SELF_TEST_RESULT_PASS);
	check_one_completion("rt_ram_fail", SELF_TEST_RESULT_FAIL);
	check_one_completion("rt_slow", IS_ENABLED(CONFIG_SELF_TEST_BUDGET_FAILS)
						? SELF_TEST_RESULT_FAIL
						: SELF_TEST_RESULT_PASS);
	zassert_true(completion_rec.over_budget, "the result must be final");
}

ZTEST(self_test_api, test_completion_hook_ignores_a_skipped_run)
{
	completion_calls = 0;
	zassert_ok(self_test_run_by_name("boot_bravo", 0, NULL));
	zassert_equal(completion_calls, 0);
}

ZTEST(self_test_api, test_completion_hook_then_safe_state)
{
	call_order = 0;
	zassert_ok(self_test_run_by_name("rt_crit_fail", 0, NULL));

	zassert_equal(completion_order, 1);
	zassert_equal(safe_state_order, 2);
}

ZTEST(self_test_api, test_safe_state_may_not_run_tests)
{
	atomic_val_t before = atomic_get(&safe_state_calls);

	safe_state_nested_rc = 0;
	safe_state_get_rc = -1;
	zassert_ok(self_test_run_by_name("rt_crit_fail", 0, NULL));

	zassert_true(atomic_get(&safe_state_calls) > before, "safe_state must have run");
	zassert_equal(safe_state_nested_rc, -EALREADY,
		      "safe_state calling back into the run API must be rejected");
	zassert_ok(safe_state_get_rc, "safe_state must still be able to read results");
}

/*
 * A sweep started from inside a hook has every test refused, and must still report
 * a defined answer rather than counters built from whatever was on the stack.
 */
ZTEST(self_test_api, test_category_sweep_from_hook_is_refused)
{
	const struct self_test_stats untouched = {0};

	memset(&hook_cat_stats, 0, sizeof(hook_cat_stats));
	hook_cat_rc = 0;

	zassert_ok(self_test_run_by_name("rt_ram_fail", 0, NULL));

	zassert_equal(hook_cat_rc, -EALREADY);
	zassert_mem_equal(&hook_cat_stats, &untouched, sizeof(untouched));
}

/* The failure record */

ZTEST(self_test_api, test_record_names_a_running_critical_test)
{
	memset(&record_in_test, 0, sizeof(record_in_test));

	zassert_ok(self_test_run_by_name("rt_crit_copy_record", 0, NULL));

	zassert_equal(record_in_test.state, Z_SELF_TEST_RECORD_RUNNING);
	zassert_equal_ptr(record_in_test.test, must_get("rt_crit_copy_record"));
	zassert_equal(z_self_test_failure.state, Z_SELF_TEST_RECORD_NONE,
		      "nothing may be left after a pass");
}

ZTEST(self_test_api, test_record_names_a_failed_critical_test)
{
	const struct self_test *test = must_get("rt_crit_fail");

	memset(&record_in_hook, 0, sizeof(record_in_hook));
	memset(&record_in_safe_state, 0, sizeof(record_in_safe_state));

	zassert_ok(self_test_run(test, 0, NULL));

	zassert_equal(record_in_hook.state, Z_SELF_TEST_RECORD_FAILED,
		      "a hook that crashes must not hide the failure");
	zassert_equal_ptr(record_in_hook.test, test);
	zassert_equal(record_in_hook.error_code, -EIO);
	zassert_mem_equal(&record_in_safe_state, &record_in_hook, sizeof(record_in_hook));
	zassert_equal(z_self_test_failure.state, Z_SELF_TEST_RECORD_NONE,
		      "nothing may be left when the system carries on");
}

ZTEST(self_test_api, test_record_ignores_tests_that_are_not_critical)
{
	memset(&record_in_test, 0xff, sizeof(record_in_test));

	zassert_ok(self_test_run_by_name("rt_copy_record", 0, NULL));

	zassert_equal(record_in_test.state, Z_SELF_TEST_RECORD_NONE);
}

/* Interrupt context */

static volatile bool isr_done;
static bool isr_was_isr;
static int isr_get_rc;
static int isr_summary_rc;
static int isr_boot_rc;
static int isr_run_rc;
static int isr_category_rc;

static void isr_probe(struct k_timer *timer)
{
	struct self_test_result_record rec;
	struct self_test_summary summary;
	bool passed;

	ARG_UNUSED(timer);

	isr_was_isr = k_is_in_isr();
	isr_get_rc = self_test_get_result(self_test_get("rt_cpu_ok"), &rec);
	isr_summary_rc = self_test_get_summary(&summary);
	isr_boot_rc = self_test_boot_passed(&passed);
	isr_run_rc = self_test_run_by_name("rt_cpu_ok", 0, NULL);
	isr_category_rc = self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_CPU), NULL);
	isr_done = true;
}
static K_TIMER_DEFINE(isr_timer, isr_probe, NULL);

ZTEST(self_test_api, test_isr_can_read_results_but_not_run_tests)
{
	const uint32_t runs = result_of("rt_cpu_ok").run_counter;

	isr_done = false;
	k_timer_start(&isr_timer, K_MSEC(20), K_NO_WAIT);

	for (int i = 0; i < 100 && !isr_done; i++) {
		k_msleep(10);
	}

	zassert_true(isr_done, "the timer callback never ran");
	zassert_true(isr_was_isr, "a k_timer expiry is expected to run in ISR context");
	zassert_ok(isr_get_rc, "self_test_get_result() must work from an ISR");
	zassert_ok(isr_summary_rc, "self_test_get_summary() must work from an ISR");
	zassert_equal(isr_run_rc, -EWOULDBLOCK);
	zassert_equal(isr_category_rc, -EWOULDBLOCK);
	zassert_equal(result_of("rt_cpu_ok").run_counter, runs, "a refused test must not run");

	if (IS_ENABLED(CONFIG_SELF_TEST_TESTS_BOOT_NONE)) {
		zassert_equal(isr_boot_rc, -ENOENT);
	} else {
		zassert_ok(isr_boot_rc, "self_test_boot_passed() must work from an ISR");
	}
}

/* Exclusive access. One CPU only: the lock does not stop a handler on another one. */

static volatile uint32_t live_isr_saw;

static void live_isr(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	live_isr_saw = live_ram;
	live_isr_ran = true;
}
static K_TIMER_DEFINE(live_timer, live_isr, NULL);

static uint32_t value_seen_by_isr_during(const char *name)
{
	enum self_test_result result;

	live_isr_ran = false;
	k_timer_start(&live_timer, K_TICKS(1), K_NO_WAIT);
	zassert_ok(self_test_run_by_name(name, 0, &result));

	for (int i = 0; i < 100 && !live_isr_ran; i++) {
		k_msleep(10);
	}

	zassert_equal(result, SELF_TEST_RESULT_PASS);
	zassert_true(live_isr_ran, "the handler must run during the test or right after it");
	zassert_equal(live_ram, LIVE_VALUE, "the test must restore what it changed");

	return live_isr_saw;
}

ZTEST_SUITE(self_test_exclusive, NULL, NULL, ztest_simple_1cpu_before, ztest_simple_1cpu_after,
	    NULL);

ZTEST(self_test_exclusive, test_subsystem_does_not_lock_for_the_test)
{
	zassert_equal(value_seen_by_isr_during("rt_live_ram"), LIVE_PATTERN,
		      "interrupts must stay on unless the test masks them");
}

ZTEST(self_test_exclusive, test_lock_taken_by_the_test_is_enough)
{
	zassert_equal(value_seen_by_isr_during("rt_live_ram_locked"), LIVE_VALUE,
		      "the handler must never see the test pattern");
}

ZTEST(self_test_exclusive, test_flag_locks_for_the_whole_test)
{
	zassert_equal(value_seen_by_isr_during("rt_live_ram_flag"), LIVE_VALUE,
		      "the handler must never see the test pattern");
	zassert_true(interrupts_are_on(), "the lock must be released after the test");
}

ZTEST(self_test_exclusive, test_flag_does_not_cover_hooks_or_safe_state)
{
	struct self_test_result_record rec;

	atomic_clear(&failed_runs);
	atomic_clear(&safe_state_calls);
	hook_interrupts_on = false;
	safe_state_interrupts_on = false;

	zassert_ok(self_test_run_by_name("rt_locked_crit_fail", 0, NULL));
	rec = result_of("rt_locked_crit_fail");

	zassert_equal(rec.error_code, -EIO);
	zassert_true(rec.over_budget, "the budget is the limit for the time under lock");
	zassert_equal(atomic_get(&failed_runs), 1);
	zassert_equal(atomic_get(&safe_state_calls), 1);
	zassert_true(hook_interrupts_on, "a completion hook may block");
	zassert_true(safe_state_interrupts_on);
	zassert_true(interrupts_are_on(), "the lock must be released after a failure");
}

ZTEST(self_test_exclusive, test_flag_works_at_boot)
{
	zassert_equal(result_of("boot_locked_pre").result, SELF_TEST_RESULT_PASS,
		      "interrupts must be locked, also before the kernel starts");
	zassert_equal(result_of("boot_locked_post").result, SELF_TEST_RESULT_PASS,
		      "interrupts must be locked during the test");
}

/* Boot behaviour */

ZTEST(self_test_api, test_boot_tests_ran_in_priority_order)
{
	zassert_equal(captured_order_n, 3, "all three boot probes must have run");
	zassert_equal(captured_order[0], 5);
	zassert_equal(captured_order[1], 20);
	zassert_equal(captured_order[2], 100,
		      "boot tests must run by ascending priority, not by symbol name");
}

ZTEST(self_test_api, test_early_test_ran_at_early)
{
	zassert_equal(result_of("boot_at_early").result, SELF_TEST_RESULT_PASS);
}

ZTEST(self_test_api, test_boot_passed_reports_three_distinct_answers)
{
	if (IS_ENABLED(CONFIG_SELF_TEST_TESTS_BOOT_NONE)) {
		zassert_equal(captured_boot_rc, -ENOENT,
			      "no critical boot test is not the same answer as a failure");
	} else if (IS_ENABLED(CONFIG_SELF_TEST_TESTS_BOOT_FAIL)) {
		zassert_ok(captured_boot_rc);
		zassert_false(captured_boot_passed, "a failing critical boot test must not pass");
	} else {
		zassert_ok(captured_boot_rc);
		zassert_true(captured_boot_passed, "every critical boot test passed");
	}
}

ZTEST(self_test_api, test_boot_passed_leaves_output_alone_on_error)
{
	bool sentinel = true;
	int rc;

	Z_TEST_SKIP_IFNDEF(CONFIG_SELF_TEST_TESTS_BOOT_NONE);

	rc = self_test_boot_passed(&sentinel);
	zassert_equal(rc, -ENOENT);
	zassert_true(sentinel, "the output must not be written when the call fails");
}

ZTEST(self_test_api, test_run_level_is_idempotent_for_boot_tests)
{
	boot_order_n = 0;
	z_self_test_run_level(SELF_TEST_LEVEL_POST_KERNEL);

	zassert_equal(boot_order_n, 3, "the three boot probes must have run again");
	zassert_equal(boot_order[0], 5);
	zassert_equal(boot_order[1], 20);
	zassert_equal(boot_order[2], 100, "a re-run must apply priority too, not section order");
}

ZTEST(self_test_api, test_run_api_refuses_before_the_timer_runs)
{
	zassert_equal(early_run_rc, -EAGAIN);
	zassert_equal(early_category_rc, -EAGAIN);
	zassert_equal(early_rec.result, SELF_TEST_RESULT_NOT_RUN, "a refused test must not run");
}

ZTEST(self_test_api, test_early_completion_hook_may_not_run_tests)
{
	zassert_equal(result_of("boot_early_fail").result, SELF_TEST_RESULT_FAIL);
	zassert_equal(early_hook_rc, -EALREADY,
		      "a hook must get the same answer before the timer runs");
}

/* Start-up tests */

static void check_startup_results(void)
{
	struct self_test_result_record rec;

	rec = result_of("start_pass");
	zassert_equal(rec.result, SELF_TEST_RESULT_PASS);
	zassert_equal(rec.error_code, 0);

	rec = result_of("start_fail");
	zassert_equal(rec.result, SELF_TEST_RESULT_FAIL);
	zassert_equal(rec.error_code, -EIO);
}

ZTEST(self_test_api, test_startup_reports_are_published)
{
	check_startup_results();
}

ZTEST(self_test_api, test_startup_without_a_valid_report_fails)
{
	struct self_test_result_record rec;

	rec = result_of("start_silent");
	zassert_equal(rec.result, SELF_TEST_RESULT_FAIL);
	zassert_equal(rec.error_code, -ENODATA);

	rec = result_of("start_torn");
	zassert_equal(rec.result, SELF_TEST_RESULT_FAIL);
	zassert_equal(rec.error_code, -ENODATA);
}

/* RAM can survive a reset, so the next boot must not find this boot's report. */
ZTEST(self_test_api, test_startup_report_is_used_once)
{
	const struct z_self_test_startup_report blank = {0};

	zassert_mem_equal(&Z_SELF_TEST_STARTUP(start_pass), &blank, sizeof(blank));
	zassert_mem_equal(&Z_SELF_TEST_STARTUP(start_fail), &blank, sizeof(blank));
}

ZTEST(self_test_api, test_startup_results_survive_a_second_level_run)
{
	atomic_val_t before = atomic_get(&failed_runs);

	z_self_test_run_level(SELF_TEST_LEVEL_PRE_KERNEL_2);
	zassert_true(atomic_get(&failed_runs) > before, "the failing tests must have run again");
	check_startup_results();
}

ZTEST(self_test_api, test_startup_test_is_skipped_at_runtime)
{
	enum self_test_result result;

	zassert_ok(self_test_run_by_name("start_pass", 0, &result));
	zassert_equal(result, SELF_TEST_RESULT_SKIP);
	check_startup_results();
}

ZTEST(self_test_api, test_startup_critical_failure_reaches_safe_state)
{
	atomic_val_t before = atomic_get(&safe_state_calls);

	Z_TEST_SKIP_IFNDEF(CONFIG_SELF_TEST_TESTS_BOOT_FAIL);

	zassert_equal(result_of("start_crit").error_code, -EILSEQ);
	z_self_test_run_level(SELF_TEST_LEVEL_PRE_KERNEL_2);
	zassert_equal(atomic_get(&safe_state_calls), before + 1);
}

static bool check_sorted(const struct self_test *test, void *user_data)
{
	uint8_t *last = user_data;
	unsigned int level = test->init_level;

	zassert_true(test->priority >= last[level],
		     "%s at level %u priority %u is linked after priority %u", test->name, level,
		     test->priority, last[level]);
	last[level] = test->priority;

	return true;
}

ZTEST(self_test_api, test_section_is_sorted_by_priority)
{
	uint8_t last[SELF_TEST_LEVEL_APPLICATION + 1] = {0};

	self_test_foreach(check_sorted, last);
}

/* A stray write must not be able to change which function is called. */
ZTEST(self_test_api, test_lists_are_in_read_only_memory)
{
	if (!linker_is_in_rodata("a constant")) {
		/* The architecture cannot tell. */
		ztest_test_skip();
	}

	zassert_true(linker_is_in_rodata(must_get("rt_cpu_ok")));

	STRUCT_SECTION_FOREACH(self_test_completion_hook, hook) {
		zassert_true(linker_is_in_rodata(hook));
	}
}

/* Summary */

ZTEST(self_test_api, test_summary_totals_match_registrations)
{
	struct self_test_summary summary;
	uint32_t all = 0;
	uint32_t sum_of_categories = 0;

	self_test_foreach(count_all, &all);
	zassert_ok(self_test_get_summary(&summary));

	zassert_equal(summary.global.total, all);
	zassert_equal(summary.global.total,
		      summary.global.passed + summary.global.failed + summary.global.not_run,
		      "the outcome buckets must account for every test");

	for (int i = 0; i < SELF_TEST_CAT_COUNT; i++) {
		const struct self_test_stats *cat = &summary.categories[i];

		zassert_equal(cat->total, cat->passed + cat->failed + cat->not_run);
		sum_of_categories += cat->total;
	}
	zassert_equal(sum_of_categories, all, "per-category totals must sum to the global");

	zassert_equal(summary.categories[SELF_TEST_CAT_STACK].total,
		      registered_in_category(SELF_TEST_CAT_STACK));
}

ZTEST(self_test_api, test_summary_reports_stored_state)
{
	struct self_test_summary summary;

	zassert_ok(self_test_run_by_name("rt_ram_fail", 0, NULL));
	zassert_ok(self_test_get_summary(&summary));

	zassert_true(summary.global.failed >= 1);
	zassert_equal(summary.categories[SELF_TEST_CAT_RAM].failed, 1);
}

ZTEST(self_test_api, test_summary_counts_a_test_that_never_ran)
{
	struct self_test_summary summary;
	enum self_test_result r;

	/* A skipped call writes no record, so the test still has no finished run */
	zassert_ok(self_test_run_by_name("rt_never_run", 0, &r));
	zassert_equal(r, SELF_TEST_RESULT_SKIP);
	zassert_equal(result_of("rt_never_run").result, SELF_TEST_RESULT_NOT_RUN);

	zassert_ok(self_test_get_summary(&summary));
	zassert_true(summary.categories[SELF_TEST_CAT_CLOCK].not_run >= 1);
	zassert_true(summary.global.not_run >= 1);
}
