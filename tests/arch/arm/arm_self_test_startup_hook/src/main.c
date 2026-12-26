/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/platform/hooks.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>

#define HOOK_MAGIC 0x5AFE0001U

static uint32_t bss_probe;
static uint32_t data_probe = 5U;
static __noinit uint32_t noinit_probe;
static uint32_t seen_at_early;

#define WDOG_NODE DT_NODELABEL(wdog0)

#if DT_NODE_HAS_COMPAT(WDOG_NODE, arm_cmsdk_watchdog)
#define TEST_FAILING_HOOK 1

/* Registers and bits of the watchdog. The driver is not running yet. */
#define WDOG_LOAD     (DT_REG_ADDR(WDOG_NODE) + 0x0)
#define WDOG_CTRL     (DT_REG_ADDR(WDOG_NODE) + 0x8)
#define WDOG_CTRL_RUN (BIT(1) | BIT(0))
#define WDOG_CYCLES   1000000U

#define FAILED_MAGIC 0x0BAD0001U

static __noinit uint32_t failed_once;
static __noinit uint32_t early_runs;

/* Fails after the first reset only. The watchdog then gets the device out of the stop. */
static int fail_once(void)
{
	if (failed_once == FAILED_MAGIC) {
		return 0;
	}

	failed_once = FAILED_MAGIC;
	early_runs = 0U;
	sys_write32(WDOG_CYCLES, WDOG_LOAD);
	sys_write32(WDOG_CTRL_RUN, WDOG_CTRL);

	return -EIO;
}
#endif

int self_test_startup_hook(void)
{
	bss_probe = 0xA5A5A5A5U;
	data_probe = 7U;
	noinit_probe = HOOK_MAGIC;

#ifdef TEST_FAILING_HOOK
	return fail_once();
#else
	return 0;
#endif
}

static int record_early(void)
{
	seen_at_early = noinit_probe;
#ifdef TEST_FAILING_HOOK
	early_runs++;
#endif

	return 0;
}

SYS_INIT(record_early, EARLY, 0);

ZTEST(arm_self_test_startup_hook, test_hook_runs_before_c_runtime)
{
	zassert_equal(noinit_probe, HOOK_MAGIC, "hook did not run");
	zassert_equal(seen_at_early, HOOK_MAGIC, "hook ran after EARLY");
	zassert_equal(bss_probe, 0U, "BSS was zeroed before the hook");
	zassert_equal(data_probe, 5U, ".data was copied before the hook");
}

ZTEST(arm_self_test_startup_hook, test_failing_hook_stops_the_start)
{
#ifdef TEST_FAILING_HOOK
	zassert_equal(failed_once, FAILED_MAGIC, "the hook did not fail");
	zassert_equal(early_runs, 1U, "Zephyr started after the hook failed");
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(arm_self_test_startup_hook, NULL, NULL, NULL, NULL, NULL);
