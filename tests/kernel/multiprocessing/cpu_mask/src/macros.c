/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/ztest_error_hook.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/util.h>
#include <ksmp.h>

#define LAST_CPU         (CONFIG_MP_MAX_NUM_CPUS - 1)

/**
 * @brief Tests for the CPU_MASK_ALL, cpu_mask_bit() and cpu_mask_range() helpers
 *
 * @defgroup kernel_cpu_mask_macros_tests CPU Mask Helpers
 *
 * @ingroup all_tests
 * @{
 * @}
 */

/* Test that CPU_MASK_ALL has exactly one bit for each configured CPU */
ZTEST(cpu_mask_macros, test_cpu_all)
{
	uint32_t expected = 0U;

	for (int i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		expected |= (uint32_t)BIT(i);
	}

	zassert_equal(CPU_MASK_ALL, expected, "CPU_MASK_ALL is 0x%x, expected 0x%x",
		      CPU_MASK_ALL, expected);
	zassert_equal(POPCOUNT(CPU_MASK_ALL), CONFIG_MP_MAX_NUM_CPUS, "wrong number of bits");

	/* No bit is set for a CPU that does not exist */
	for (int i = CONFIG_MP_MAX_NUM_CPUS; i < 32; i++) {
		zassert_equal(CPU_MASK_ALL & (uint32_t)BIT(i), 0U,
			      "bit %d of a nonexistent CPU is set", i);
	}
}

/* Test that cpu_mask_bit() yields the bit of each existing CPU */
ZTEST(cpu_mask_macros, test_single_cpu)
{
	uint32_t seen = 0U;

	for (int i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		uint32_t mask = cpu_mask_bit(i);

		zassert_equal(mask, (uint32_t)BIT(i), "CPU %d has mask 0x%x", i, mask);

		seen |= mask;
	}

	zassert_equal(seen, CPU_MASK_ALL, "the CPU masks do not add up to all CPUs");
}

/* Test that cpu_mask_range() covers first to last, both included, for random ranges */
ZTEST(cpu_mask_macros, test_range)
{
	for (int i = 0; i < 10; i++) {
		int a = (int)(sys_rand32_get() % (uint32_t)CONFIG_MP_MAX_NUM_CPUS);
		int b = (int)(sys_rand32_get() % (uint32_t)CONFIG_MP_MAX_NUM_CPUS);
		int first = MIN(a, b);
		int last = MAX(a, b);
		uint32_t expected = 0U;
		uint32_t actual;

		for (int cpu = first; cpu <= last; cpu++) {
			expected |= (uint32_t)BIT(cpu);
		}

		actual = cpu_mask_range(first, last);

		zassert_equal(actual, expected, "range %d-%d is 0x%x, expected 0x%x", first, last,
			      actual, expected);
	}

	zassert_equal(cpu_mask_range(0, LAST_CPU), CPU_MASK_ALL,
		      "range 0-%d is not all CPUs", LAST_CPU);
}

/* Test comparisons of masks against CPU_MASK_ALL */
ZTEST(cpu_mask_macros, test_compare_with_all)
{
	uint32_t one = cpu_mask_bit(LAST_CPU);
	uint32_t others = CPU_MASK_ALL & ~one;

	/* With a single CPU, that CPU is all CPUs */
	if (CONFIG_MP_MAX_NUM_CPUS > 1) {
		zassert_not_equal(one, CPU_MASK_ALL, "one CPU equals all CPUs");
	}

	zassert_not_equal(others, CPU_MASK_ALL, "all but one CPU equals all CPUs");

	/* A mask that includes bits of nonexistent CPUs is not all CPUs. With 32 CPUs there are
	 * no nonexistent CPUs.
	 */
	if (CONFIG_MP_MAX_NUM_CPUS < 32) {
		zassert_not_equal(UINT32_MAX, CPU_MASK_ALL, "0xffffffff equals all CPUs");
	}
}

/*
 * An out of range CPU makes the macros assert, which is a fatal error that ends the test thread.
 * Each case therefore needs a test of its own, and a macro that returns instead of asserting fails
 * the test. The arguments are volatile to keep the compiler from rejecting the shift of a constant
 * out of range.
 */
#define EXPECT_ASSERT(expr)                                                                        \
	do {                                                                                       \
		if (!IS_ENABLED(CONFIG_ASSERT)) {                                                  \
			ztest_test_skip();                                                         \
		}                                                                                  \
		ztest_set_fault_valid(true);                                                       \
		volatile uint32_t mask = (expr);                                                   \
                                                                                                   \
		ARG_UNUSED(mask);                                                                  \
		ztest_test_fail();                                                                 \
	} while (0)

/* Test that cpu_mask_bit() asserts for the CPU after the last one */
ZTEST(cpu_mask_macros, test_cpu_after_last_asserts)
{
	volatile int cpu = LAST_CPU + 1;

	EXPECT_ASSERT(cpu_mask_bit(cpu));
}

/* Test that cpu_mask_bit() asserts for a negative CPU */
ZTEST(cpu_mask_macros, test_cpu_negative_asserts)
{
	volatile int cpu = -1;

	EXPECT_ASSERT(cpu_mask_bit(cpu));
}

/* Test that cpu_mask_range() asserts when the last CPU does not exist */
ZTEST(cpu_mask_macros, test_range_last_after_last_asserts)
{
	volatile int first = 0;
	volatile int last = LAST_CPU + 1;

	EXPECT_ASSERT(cpu_mask_range(first, last));
}

/* Test that cpu_mask_range() asserts when the first CPU is negative */
ZTEST(cpu_mask_macros, test_range_first_negative_asserts)
{
	volatile int first = -1;
	volatile int last = 0;

	EXPECT_ASSERT(cpu_mask_range(first, last));
}

/* Test that cpu_mask_range() asserts when first is after last */
ZTEST(cpu_mask_macros, test_range_reversed_asserts)
{
	volatile int first = 1;
	volatile int last = 0;

	EXPECT_ASSERT(cpu_mask_range(first, last));
}

ZTEST_SUITE(cpu_mask_macros, NULL, NULL, NULL, NULL, NULL);
