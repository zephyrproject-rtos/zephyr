/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Self-Test subsystem core
 */

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/fatal.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/safety/self_test.h>
#ifdef CONFIG_REBOOT
#include <zephyr/sys/reboot.h>
#endif

#include "self_test_internal.h"

LOG_MODULE_REGISTER(self_test, CONFIG_SELF_TEST_LOG_LEVEL);

#define SELF_TEST_FOREACH(_test) TYPE_SECTION_FOREACH(const struct self_test, self_test, _test)

BUILD_ASSERT((SELF_TEST_OPT_MASK & 0xFFU) == 0U,
	     "self-test options must not overlap the flag range");

/*
 * self_test_run_lock serializes test execution. It is held across application code
 * (test functions, hooks, safe-state), so it must be a mutex and those paths are thread
 * context only. self_test_rec_lock protects only the result records and is never held
 * across application code, so the read-only queries stay callable from an ISR.
 */
#ifdef CONFIG_MULTITHREADING
static K_MUTEX_DEFINE(self_test_run_lock);
#endif
static struct k_spinlock self_test_rec_lock;

/*
 * Guarded by self_test_run_lock. true while a test function or a hook is executing, so a hook
 * that calls back into the run API is rejected with -EALREADY instead of silently nesting tests
 */
static bool test_in_flight;

/* Set once the system timer runs. Until then nothing here may log or measure time. */
static bool timer_ready;

/*
 * Written when a critical test starts and when it fails, and cleared when it passes. What is still
 * here after a reset names the test that failed/crashed the CPU or never returned. The next boot
 * logs it, if RAM content is present. Very useful for EARLY level tests.
 */
__noinit struct z_self_test_failure_record z_self_test_failure;

/* What the last boot left behind, saved before a test of this boot can overwrite it */
static struct z_self_test_failure_record last_boot;

static void failure_record_set(uint32_t state, const struct self_test *test, int error_code)
{
	z_self_test_failure.test = test;
	z_self_test_failure.error_code = error_code;
	z_self_test_failure.state = state;

	/* Write the record from the data cache to RAM, or a reset can lose it. */
	(void)sys_cache_data_flush_range(&z_self_test_failure, sizeof(z_self_test_failure));
}

static void failure_record_clear(void)
{
	failure_record_set(Z_SELF_TEST_RECORD_NONE, NULL, 0);
}

/* Trust the pointer only if it still matches a registered test. That rejects a stale record left
 * behind by a different image.
 */
static const struct self_test *last_boot_test(void)
{
	if (last_boot.state != Z_SELF_TEST_RECORD_RUNNING &&
	    last_boot.state != Z_SELF_TEST_RECORD_FAILED) {
		return NULL;
	}

	SELF_TEST_FOREACH(test) {
		if (test == last_boot.test) {
			return test;
		}
	}

	return NULL;
}

/*
 * Before the kernel is up (EARLY, PRE_KERNEL_1 and PRE_KERNEL_2), nothing else runs and no
 * mutex can be taken, so the run lock is skipped there. The record spinlock works at every
 * level.
 */
static void lock(void)
{
#ifdef CONFIG_MULTITHREADING
	if (!k_is_pre_kernel()) {
		k_mutex_lock(&self_test_run_lock, K_FOREVER);
	}
#endif
}

static void unlock(void)
{
#ifdef CONFIG_MULTITHREADING
	if (!k_is_pre_kernel()) {
		k_mutex_unlock(&self_test_run_lock);
	}
#endif
}

/* For the run API only, not for the boot levels. */
static int check_run_allowed(void)
{
	if (!timer_ready) {
		return test_in_flight ? -EALREADY : -EAGAIN;
	}

	return k_is_in_isr() ? -EWOULDBLOCK : 0;
}

static unsigned int irq_lock_for_test(void)
{
	return k_is_pre_kernel() ? arch_irq_lock() : k_irq_lock();
}

static void irq_unlock_after_test(unsigned int key)
{
	if (k_is_pre_kernel()) {
		arch_irq_unlock(key);
	} else {
		k_irq_unlock(key);
	}
}

/*
 * k_cycle_get_32() wraps every 2^32 cycles (8.9 s at 480 MHz). Use the 64-bit counter wherever
 * the target has one.
 */
static uint64_t cycles_get(void)
{
	if (IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)) {
		return k_cycle_get_64();
	}

	return k_cycle_get_32();
}

static uint64_t cycles_delta(uint64_t start, uint64_t end)
{
	if (IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)) {
		return end - start;
	}

	/*
	 * Truncating to 32 bits makes the unsigned subtraction correct across one wrap of
	 * the 32-bit counter. One wrap of the counter takes seconds. A diagnostic test that blocks
	 * for that long has already failed its purpose.
	 */
	return (uint32_t)(end - start);
}

static void record_store(const struct self_test *test, const struct self_test_result_record *rec)
{
	K_SPINLOCK(&self_test_rec_lock) {
		*test->result = *rec;
	}
}

static void invoke_completion_hooks(const struct self_test_context *ctx,
				    const struct self_test_result_record *rec)
{
	STRUCT_SECTION_FOREACH(self_test_completion_hook, hook) {
		if (hook->fn != NULL) {
			hook->fn(ctx, rec);
		}
	}
}

__weak enum self_test_action self_test_safe_state(const struct self_test_context *ctx,
						  const struct self_test_result_record *rec)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(rec);

	if (IS_ENABLED(CONFIG_SELF_TEST_DEFAULT_ACTION_RESET)) {
		return SELF_TEST_ACTION_RESET;
	}

	if (IS_ENABLED(CONFIG_SELF_TEST_DEFAULT_ACTION_CONTINUE)) {
		return SELF_TEST_ACTION_CONTINUE;
	}

	return SELF_TEST_ACTION_HALT;
}

static void handle_critical_failure(const struct self_test_context *ctx,
				    const struct self_test_result_record *rec)
{
	const bool can_log = timer_ready;
	enum self_test_action action;

	if (can_log) {
		LOG_ERR("critical test '%s' failed, entering safe state", ctx->test->name);
	}

	action = self_test_safe_state(ctx, rec);

	if (IS_ENABLED(CONFIG_SELF_TEST_STRICT_CRITICAL) && action == SELF_TEST_ACTION_CONTINUE) {
		if (can_log) {
			LOG_ERR("CONTINUE refused: CONFIG_SELF_TEST_STRICT_CRITICAL is set");
		}
		action = SELF_TEST_ACTION_HALT;
	}

	if (action == SELF_TEST_ACTION_CONTINUE) {
		if (can_log) {
			LOG_WRN("continuing after a critical failure");
		}
		failure_record_clear();
		return;
	}

	if (action == SELF_TEST_ACTION_RESET) {
#ifdef CONFIG_REBOOT
		if (can_log) {
			LOG_ERR("rebooting");
			LOG_PANIC();
		}
		sys_reboot(SYS_REBOOT_COLD);
#else
		if (can_log) {
			LOG_ERR("RESET refused: CONFIG_REBOOT is not enabled");
		}
#endif
	}

	if (can_log) {
		LOG_ERR("halting");
		LOG_PANIC();
	}

	k_fatal_halt(K_ERR_KERNEL_PANIC);
}

/**
 * @brief Execute a test and record the outcome. Applies no policy.
 */
static struct self_test_result_record run_one(const struct self_test *test,
					      enum self_test_init_level level)
{
	struct self_test_result_record rec = {0};
	const struct self_test_context ctx = {
		.init_level = level,
		.test = test,
		.user_data = test->user_data,
	};
	uint64_t start;
	uint64_t end;
	uint64_t elapsed_us;
	const bool lock_irq = (test->flags & SELF_TEST_FLAG_IRQ_LOCK) != 0;
	const bool critical = (test->flags & SELF_TEST_FLAG_CRITICAL) != 0;
	unsigned int key = 0U;
	bool timed;
	int rc;

	/* Logging follows the same rule, see timer_ready */
	timed = timer_ready;

	if (timed) {
		LOG_DBG("running %s", test->name);
	}

	if (critical) {
		failure_record_set(Z_SELF_TEST_RECORD_RUNNING, test, 0);
	}

	if (lock_irq) {
		key = irq_lock_for_test();
	}

	start = timed ? cycles_get() : 0U;
	rc = test->test_fn(&ctx);
	end = timed ? cycles_get() : 0U;

	if (lock_irq) {
		irq_unlock_after_test(key);
	}

	/*
	 * Clamp a longer time to UINT32_MAX, because a wrapped duration can sometimes satisfy a
	 * budget.
	 */
	elapsed_us = k_cyc_to_us_floor64(cycles_delta(start, end));
	rec.duration_us = (elapsed_us > UINT32_MAX) ? UINT32_MAX : (uint32_t)elapsed_us;
	rec.error_code = rc;
	rec.result = (rc == 0) ? SELF_TEST_RESULT_PASS : SELF_TEST_RESULT_FAIL;

	rec.run_counter = test->result->run_counter + 1U;
	rec.over_budget = timed && test->max_duration_us != 0 && rec.duration_us >
			  test->max_duration_us;
	if (rec.over_budget) {
		LOG_WRN("%s took %u us, over its %u us budget", test->name, rec.duration_us,
			test->max_duration_us);

		if (IS_ENABLED(CONFIG_SELF_TEST_BUDGET_FAILS)) {
			rec.result = SELF_TEST_RESULT_FAIL;
		}
	}

	if (critical) {
		if (rec.result == SELF_TEST_RESULT_FAIL) {
			failure_record_set(Z_SELF_TEST_RECORD_FAILED, test, rec.error_code);
		} else {
			failure_record_clear();
		}
	}

	record_store(test, &rec);

	if (rec.result == SELF_TEST_RESULT_FAIL) {
		if (timed && IS_ENABLED(CONFIG_SELF_TEST_BUDGET_FAILS) && rc == 0) {
			LOG_ERR("%s FAIL (over budget) after %u us", test->name, rec.duration_us);
		} else if (timed) {
			LOG_ERR("%s FAIL (%d) after %u us", test->name, rec.error_code,
				rec.duration_us);
		}
	} else if (timed) {
		LOG_DBG("%s PASS after %u us", test->name, rec.duration_us);
	}

	/* The caller still holds the lock */
	invoke_completion_hooks(&ctx, &rec);

	if ((rec.result == SELF_TEST_RESULT_FAIL) && critical) {
		handle_critical_failure(&ctx, &rec);
	}

	return rec;
}

/**
 * @brief Decide whether policy permits a runtime invocation.
 */
static bool runtime_allowed(const struct self_test *test, uint32_t opts)
{
	if ((test->flags & SELF_TEST_FLAG_RUNTIME_OK) == 0) {
		LOG_DBG("%s is not runtime-capable", test->name);
		return false;
	}

	if ((test->flags & SELF_TEST_FLAG_DESTRUCTIVE) != 0 &&
	    (opts & SELF_TEST_OPT_ALLOW_DESTRUCTIVE) == 0) {
		LOG_DBG("%s is destructive and was not opted into", test->name);
		return false;
	}

	return true;
}

static void stats_add(struct self_test_stats *stats, const struct self_test_result_record *rec)
{
	stats->total++;

	if (rec->over_budget) {
		stats->over_budget++;
	}

	switch (rec->result) {
	case SELF_TEST_RESULT_PASS:
		stats->passed++;
		break;
	case SELF_TEST_RESULT_FAIL:
		stats->failed++;
		break;
	case SELF_TEST_RESULT_SKIP:     /* a sweep did not run it */
	case SELF_TEST_RESULT_NOT_RUN: /* no finished run since boot */
	default:
		stats->not_run++;
		break;
	}
}

const struct self_test *self_test_get(const char *name)
{
	if (name == NULL) {
		return NULL;
	}

	SELF_TEST_FOREACH(test) {
		if (strcmp(test->name, name) == 0) {
			return test;
		}
	}

	return NULL;
}

void self_test_foreach(self_test_cb_t cb, void *user_data)
{
	if (cb == NULL) {
		return;
	}

	SELF_TEST_FOREACH(test) {
		if (!cb(test, user_data)) {
			return;
		}
	}
}

/* @p out reports the record this call produced. A skipped call writes no record, so it reports
 * SKIP and nothing else (reading the stored record instead would return a previous run's numbers)
 */
static int run_and_record(const struct self_test *test, uint32_t opts,
			  enum self_test_result *result, struct self_test_result_record *out)
{
	struct self_test_result_record rec = {0};
	int ret;

	/* So that even an early return leaves a defined record */
	if (out != NULL) {
		*out = rec;
	}

	if (test == NULL) {
		return -EINVAL;
	}

	ret = check_run_allowed();
	if (ret != 0) {
		return ret;
	}

	if ((opts & ~SELF_TEST_OPT_MASK) != 0U) {
		LOG_ERR("unknown option bits 0x%08x", (uint32_t)(opts & ~SELF_TEST_OPT_MASK));
		return -EINVAL;
	}

	lock();

	if (test_in_flight) {
		unlock();
		LOG_ERR("reentrant test execution: a hook must not run tests");
		return -EALREADY;
	}

	if (runtime_allowed(test, opts)) {
		test_in_flight = true;
		rec = run_one(test, SELF_TEST_LEVEL_APPLICATION);
		test_in_flight = false;
	} else {
		rec.result = SELF_TEST_RESULT_SKIP;
	}

	unlock();

	if (result != NULL) {
		*result = rec.result;
	}

	if (out != NULL) {
		*out = rec;
	}

	return 0;
}

int self_test_run(const struct self_test *test, uint32_t opts, enum self_test_result *result)
{
	return run_and_record(test, opts, result, NULL);
}

int self_test_run_by_name(const char *name, uint32_t opts, enum self_test_result *result)
{
	const struct self_test *test;
	int ret;

	if (name == NULL) {
		return -EINVAL;
	}

	ret = check_run_allowed();
	if (ret != 0) {
		return ret;
	}

	test = self_test_get(name);
	if (test == NULL) {
		LOG_ERR("no test named '%s'", name);
		return -ENOENT;
	}

	return self_test_run(test, opts, result);
}

int self_test_get_result(const struct self_test *test, struct self_test_result_record *rec)
{
	if (test == NULL || rec == NULL) {
		return -EINVAL;
	}

	K_SPINLOCK(&self_test_rec_lock) {
		*rec = *test->result;
	}

	return 0;
}

int self_test_run_category(uint32_t cat_mask, struct self_test_stats *stats)
{
	struct self_test_stats local = {0};
	int ret;

	if (cat_mask == 0) {
		return -EINVAL;
	}

	ret = check_run_allowed();
	if (ret != 0) {
		return ret;
	}

	SELF_TEST_FOREACH(test) {
		struct self_test_result_record rec = {0};

		if ((cat_mask & SELF_TEST_CAT_BIT(test->category)) == 0) {
			continue;
		}

		ret = run_and_record(test, 0, NULL, &rec);
		if (ret != 0) {
			return ret;
		}

		stats_add(&local, &rec);
	}

	if (stats != NULL) {
		*stats = local;
	}

	return 0;
}

int self_test_get_summary(struct self_test_summary *summary)
{
	k_spinlock_key_t key;

	if (summary == NULL) {
		return -EINVAL;
	}

	memset(summary, 0, sizeof(*summary));

	key = k_spin_lock(&self_test_rec_lock);

	SELF_TEST_FOREACH(test) {
		stats_add(&summary->global, test->result);

		if (test->category < SELF_TEST_CAT_COUNT) {
			stats_add(&summary->categories[test->category], test->result);
		}
	}

	k_spin_unlock(&self_test_rec_lock, key);

	return 0;
}

int self_test_boot_passed(bool *passed)
{
	k_spinlock_key_t key;
	bool found = false;
	bool all_passed = true;

	if (passed == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&self_test_rec_lock);

	SELF_TEST_FOREACH(test) {
		if ((test->flags & SELF_TEST_FLAG_BOOT_OK) == 0) {
			continue;
		}

		if ((test->flags & SELF_TEST_FLAG_CRITICAL) == 0) {
			continue;
		}

		found = true;

		if (test->result->result != SELF_TEST_RESULT_PASS) {
			all_passed = false;
			break;
		}
	}

	k_spin_unlock(&self_test_rec_lock, key);

	/* Nothing to judge is not the same as "did not pass". */
	if (!found) {
		return -ENOENT;
	}

	*passed = all_passed;

	return 0;
}

void z_self_test_run_level(enum self_test_init_level level)
{
	lock();

	test_in_flight = true;

	SELF_TEST_FOREACH(test) {
		if (test->init_level == level && (test->flags & SELF_TEST_FLAG_BOOT_OK) != 0) {
			(void)run_one(test, level);
		}
	}

	test_in_flight = false;
	unlock();
}

int z_self_test_startup_read(const struct self_test_context *ctx)
{
	struct z_self_test_startup_report *report =
		(struct z_self_test_startup_report *)ctx->user_data;
	const struct z_self_test_startup_report copy = *report;
	const struct self_test_result_record *last = ctx->test->result;

	/* RAM can survive a reset. Clear the report so next boot is not affected */
	*report = (struct z_self_test_startup_report){0};

	if (copy.check == Z_SELF_TEST_STARTUP_CHECK(copy.error_code)) {
		return copy.error_code;
	}

	if (last->result != SELF_TEST_RESULT_NOT_RUN) {
		return last->error_code;
	}

	return -ENODATA;
}

static int self_test_save_last_boot(void)
{
	last_boot = z_self_test_failure;

	return 0;
}
SYS_INIT(self_test_save_last_boot, EARLY, 0);

#define LAST_BOOT_REPORT_PRIORITY 1

BUILD_ASSERT(CONFIG_SYSTEM_CLOCK_INIT_PRIORITY < LAST_BOOT_REPORT_PRIORITY,
	     "self-test - CONFIG_SYSTEM_CLOCK_INIT_PRIORITY must be 0");
BUILD_ASSERT(CONFIG_SELF_TEST_INIT_PRIORITY > LAST_BOOT_REPORT_PRIORITY);

static int self_test_report_last_boot(void)
{
	const struct self_test *test = last_boot_test();

	timer_ready = true;

	if (test == NULL) {
		return 0;
	}

	if (IS_ENABLED(CONFIG_SELF_TEST_BUDGET_FAILS) &&
	    last_boot.state == Z_SELF_TEST_RECORD_FAILED && last_boot.error_code == 0) {
		LOG_ERR("critical test '%s' was over its budget in previous boot", test->name);
	} else if (last_boot.state == Z_SELF_TEST_RECORD_FAILED) {
		LOG_ERR("critical test '%s' failed in the previous boot (%d)", test->name,
			last_boot.error_code);
	} else {
		LOG_WRN("previous boot ended during critical test '%s'", test->name);
	}

	failure_record_clear();

	return 0;
}
SYS_INIT(self_test_report_last_boot, PRE_KERNEL_2, LAST_BOOT_REPORT_PRIORITY);

#ifdef CONFIG_SELF_TEST_EARLY_TESTS
static int self_test_boot_early(void)
{
	z_self_test_run_level(SELF_TEST_LEVEL_EARLY);

	return 0;
}
SYS_INIT(self_test_boot_early, EARLY, CONFIG_SELF_TEST_INIT_PRIORITY);
#endif

static int self_test_boot_pre_kernel_1(void)
{
	z_self_test_run_level(SELF_TEST_LEVEL_PRE_KERNEL_1);

	return 0;
}
SYS_INIT(self_test_boot_pre_kernel_1, PRE_KERNEL_1, CONFIG_SELF_TEST_INIT_PRIORITY);

static int self_test_boot_pre_kernel_2(void)
{
	z_self_test_run_level(SELF_TEST_LEVEL_PRE_KERNEL_2);

	return 0;
}
SYS_INIT(self_test_boot_pre_kernel_2, PRE_KERNEL_2, CONFIG_SELF_TEST_INIT_PRIORITY);

static int self_test_boot_post_kernel(void)
{
	z_self_test_run_level(SELF_TEST_LEVEL_POST_KERNEL);

	return 0;
}
SYS_INIT(self_test_boot_post_kernel, POST_KERNEL, CONFIG_SELF_TEST_INIT_PRIORITY);

static int self_test_boot_application(void)
{
	z_self_test_run_level(SELF_TEST_LEVEL_APPLICATION);

	return 0;
}
SYS_INIT(self_test_boot_application, APPLICATION, CONFIG_SELF_TEST_INIT_PRIORITY);
