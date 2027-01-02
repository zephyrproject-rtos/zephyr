/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/arch/cpuid.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

struct secondary_result {
	struct arch_cpuid_info info;
	uint64_t mpidr;
	int err;
	atomic_t done;
};

static FUNC_NORETURN void query_current_cpu(void *arg)
{
	struct secondary_result *result = arg;

	result->mpidr = read_mpidr_el1();
	result->err = arch_cpuid_info_get(ARCH_CPUID_CPU_CURRENT, &result->info);
	(void)atomic_set(&result->done, 1);

	/* The secondary CPU has no scheduler to return to. */
	while (true) {
		wfe();
	}
}

ZTEST(cpuid_mp, test_secondary_cpu_id)
{
	static K_KERNEL_STACK_DEFINE(stack, CONFIG_ISR_STACK_SIZE);
	static struct secondary_result result;
	struct arch_cpuid_info info;

	if (atomic_get(&result.done) == 0) {
		zassert_equal(arch_cpuid_info_get(1U, &info), -EAGAIN);
		arch_cpu_start(1, stack, K_KERNEL_STACK_SIZEOF(stack), query_current_cpu, &result);
		zassert_true(
			WAIT_FOR(atomic_get(&result.done) != 0, 5U * USEC_PER_SEC, k_busy_wait(10)),
			"CPU 1 query timed out");
	}

	zassert_ok(result.err);
	zassert_equal(result.info.cpu_index, 1U);
	zassert_equal(result.info.hardware_id, result.mpidr);
	zassert_ok(arch_cpuid_info_get(1U, &info));
	zassert_equal(info.cpu_index, result.info.cpu_index);
	zassert_equal(info.hardware_id, result.info.hardware_id);
}

ZTEST_SUITE(cpuid_mp, NULL, NULL, NULL, NULL, NULL);
