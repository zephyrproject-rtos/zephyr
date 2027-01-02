/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/arch/cpuid.h>
#include <zephyr/kernel/smp.h>
#include <zephyr/ztest.h>

struct cpu_observation {
	uint32_t index;
	uint64_t mpidr;
	uint8_t parange;
};

static void check_cpu_snapshot(uint32_t cpu, const struct cpu_observation *expected)
{
	static const uint8_t pa_bits[] = {32U, 36U, 40U, 42U, 44U, 48U, 52U, 56U};
	struct arch_cpuid_info info;
	struct arch_cpuid_raw entry;

	zassert_ok(arch_cpuid_info_get(cpu, &info));
	zassert_equal(info.cpu_index, expected->index);
	zassert_equal(info.model_id, CPUID_TEST_MIDR);
	zassert_equal(info.hardware_id, expected->mpidr);
	zassert_equal(info.arch.variant, (CPUID_TEST_MIDR >> 20U) & 0xfU);
	zassert_equal(info.arch.revision, CPUID_TEST_MIDR & 0xfU);
	zassert_not_null(info.profile_name);
	zassert_str_equal(info.profile_name, IS_ENABLED(CONFIG_CPU_AARCH64_CORTEX_R)
						     ? "Arm R-profile"
						     : "Arm A-profile");
	zassert_true(expected->parange < ARRAY_SIZE(pa_bits));
	zassert_equal(info.pa_bits, pa_bits[expected->parange]);

	zassert_ok(arch_cpuid_raw_get(cpu, ARM64_CPUID_MIDR, &entry));
	zassert_equal(entry.value, CPUID_TEST_MIDR);
	zassert_ok(arch_cpuid_raw_get(cpu, ARM64_CPUID_MPIDR, &entry));
	zassert_str_equal(entry.name, "MPIDR_EL1");
	zassert_equal(entry.value, expected->mpidr);
}

static void observe_cpu(void *arg, void *unused1, void *unused2)
{
	struct cpu_observation *observation = arg;
	unsigned int key = arch_irq_lock();

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	observation->index = arch_curr_cpu()->id;
	observation->mpidr = read_mpidr_el1();
	observation->parange = read_id_aa64mmfr0_el1() & 0xfU;
	arch_irq_unlock(key);

	check_cpu_snapshot(ARCH_CPUID_CPU_CURRENT, observation);
}

static void query_foreign_cpu(void *arg, void *unused1, void *unused2)
{
	const struct cpu_observation *expected = arg;
	unsigned int key = arch_irq_lock();
	uint32_t current = arch_curr_cpu()->id;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	arch_irq_unlock(key);
	zassert_not_equal(current, expected->index);
	check_cpu_snapshot(expected->index, expected);
}

static void start_deferred_cpu(void *arg, void *unused1, void *unused2)
{
	uint32_t cpu = *(uint32_t *)arg;
	struct arch_cpuid_info info;
	struct arch_cpuid_raw original;
	struct arch_cpuid_raw entry;
	uint8_t unchanged[sizeof(entry)];

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	zassert_equal(arch_cpuid_info_get(cpu, &info), -EAGAIN, "CPU %u captured before startup",
		      cpu);
	memset(&entry, 0xa5, sizeof(entry));
	memcpy(unchanged, &entry, sizeof(unchanged));
	zassert_equal(arch_cpuid_raw_get(cpu, ARM64_CPUID_MIDR, &entry), -EAGAIN);
	zassert_mem_equal(&entry, unchanged, sizeof(unchanged));
	zassert_ok(arch_cpuid_raw_get(0U, ARM64_CPUID_MPIDR, &original));
	/* Arm64 secondary startup must run on the primary CPU. */
	k_smp_cpu_start(cpu, NULL, NULL);
	zassert_ok(arch_cpuid_raw_get(0U, ARM64_CPUID_MPIDR, &entry));
	zassert_equal(entry.value, original.value);
	zassert_ok(arch_cpuid_info_get(cpu, &info));
	zassert_ok(arch_cpuid_raw_get(cpu, ARM64_CPUID_MIDR, &entry));
	zassert_str_equal(entry.name, "MIDR_EL1");
	zassert_equal(entry.value, info.model_id);
}

static void run_on_cpu(uint32_t cpu, k_thread_entry_t entry, void *arg)
{
	static K_THREAD_STACK_DEFINE(stack, 2048);
	static struct k_thread thread;

	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), entry, arg, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_FOREVER);
	zassert_ok(k_thread_cpu_pin(&thread, cpu));
	k_thread_start(&thread);
	zassert_ok(k_thread_join(&thread, K_SECONDS(5)), "CPU %u worker timed out", cpu);
}

ZTEST(cpuid_smp, test_all_cpu_snapshots)
{
	static bool deferred_cpu_started;
	struct cpu_observation observation;
	uint32_t cpu_count = arch_num_cpus();
	uint32_t deferred_cpu = cpu_count - 1U;

	zassert_equal(cpu_count, 4U);
	if (!deferred_cpu_started) {
		run_on_cpu(0U, start_deferred_cpu, &deferred_cpu);
		deferred_cpu_started = true;
	}
	for (uint32_t cpu = 0U; cpu < cpu_count; cpu++) {
		run_on_cpu(cpu, observe_cpu, &observation);
		zassert_equal(observation.index, cpu);
		run_on_cpu((cpu + 1U) % cpu_count, query_foreign_cpu, &observation);
	}
}

ZTEST_SUITE(cpuid_smp, NULL, NULL, NULL, NULL, NULL);
