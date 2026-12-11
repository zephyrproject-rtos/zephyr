/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/arch/cpuid.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/sys/util.h>
#include <zephyr/syscall.h>
#include <zephyr/ztest.h>

static void check_name(const char *actual, const char *expected)
{
	if (expected == NULL) {
		zassert_is_null(actual);
	} else {
		zassert_not_null(actual);
		zassert_str_equal(actual, expected);
	}
}

ZTEST(cpuid, test_cpu_info)
{
	struct arch_cpuid_info info;

	zassert_ok(arch_cpuid_info_get(0U, &info));
	zassert_equal(info.model_id, CPUID_TEST_MIDR);
	zassert_equal(info.arch.variant, (CPUID_TEST_MIDR >> 20U) & 0xfU);
	zassert_equal(info.arch.revision, CPUID_TEST_MIDR & 0xfU);
	check_name(info.core_name, CPUID_TEST_CORE);
	check_name(info.vendor_name, CPUID_TEST_VENDOR);
}

ZTEST(cpuid, test_invalid_arguments)
{
	struct arch_cpuid_info info;

	zassert_equal(arch_cpuid_info_get(ARCH_CPUID_CPU_CURRENT, NULL), -EINVAL);
	zassert_equal(arch_cpuid_info_get(arch_num_cpus(), &info), -EINVAL);
}

ZTEST_SUITE(cpuid, NULL, NULL, NULL, NULL, NULL);

static void check_raw_error(uint32_t cpu, size_t index, int expected_error)
{
	struct arch_cpuid_raw entry;
	uint8_t expected[sizeof(entry)];

	memset(&entry, 0xa5, sizeof(entry));
	memcpy(expected, &entry, sizeof(expected));
	zassert_equal(arch_cpuid_raw_get(cpu, index, &entry), expected_error);
	zassert_mem_equal(&entry, expected, sizeof(expected));
}

ZTEST(cpuid_raw, test_invalid_arguments)
{
	zassert_equal(arch_cpuid_raw_get(ARCH_CPUID_CPU_CURRENT, ARM64_CPUID_MIDR, NULL), -EINVAL);
	check_raw_error(arch_num_cpus(), ARM64_CPUID_MIDR, -EINVAL);
}

static uint64_t check_raw_name(uint32_t cpu, size_t index, const char *name)
{
	struct arch_cpuid_raw entry;

	memset(&entry, 0xa5, sizeof(entry));
	zassert_ok(arch_cpuid_raw_get(cpu, index, &entry));
	zassert_not_null(memchr(entry.name, '\0', sizeof(entry.name)));
	zassert_str_equal(entry.name, name, "CPU %u index %zu", cpu, index);
	return entry.value;
}

ZTEST(cpuid_raw, test_real_raw_inventory)
{
	unsigned int key = arch_irq_lock();
	uint32_t cpu = arch_curr_cpu()->id;
	const struct {
		enum arm64_cpuid_reg index;
		const char *name;
		uint64_t value;
	} expected[] = {
		/* EL1 may see VPIDR_EL2 instead of the configured physical MIDR. */
		{ARM64_CPUID_MIDR, "MIDR_EL1", CPUID_TEST_MIDR},
		{ARM64_CPUID_MPIDR, "MPIDR_EL1", read_mpidr_el1()},
		{ARM64_CPUID_REVIDR, "REVIDR_EL1", read_sysreg(revidr_el1)},
		{ARM64_CPUID_AIDR, "AIDR_EL1", read_sysreg(S3_1_C0_C0_7)},
		{ARM64_CPUID_PFR0, "ID_AA64PFR0_EL1", read_id_aa64pfr0_el1()},
		{ARM64_CPUID_PFR1, "ID_AA64PFR1_EL1", read_id_aa64pfr1_el1()},
		{ARM64_CPUID_PFR2, "ID_AA64PFR2_EL1", read_sysreg(S3_0_C0_C4_2)},
		{ARM64_CPUID_ISAR0, "ID_AA64ISAR0_EL1", read_id_aa64isar0_el1()},
		{ARM64_CPUID_ISAR1, "ID_AA64ISAR1_EL1", read_id_aa64isar1_el1()},
		{ARM64_CPUID_ISAR2, "ID_AA64ISAR2_EL1", read_id_aa64isar2_el1()},
#if !defined(CONFIG_CPU_AARCH64_CORTEX_R)
		{ARM64_CPUID_ISAR3, "ID_AA64ISAR3_EL1", read_sysreg(S3_0_C0_C6_3)},
#endif
		{ARM64_CPUID_MMFR0, "ID_AA64MMFR0_EL1", read_id_aa64mmfr0_el1()},
		{ARM64_CPUID_MMFR1, "ID_AA64MMFR1_EL1", read_id_aa64mmfr1_el1()},
		{ARM64_CPUID_MMFR2, "ID_AA64MMFR2_EL1", read_id_aa64mmfr2_el1()},
		{ARM64_CPUID_MMFR3, "ID_AA64MMFR3_EL1", read_sysreg(S3_0_C0_C7_3)},
		{ARM64_CPUID_MMFR4, "ID_AA64MMFR4_EL1", read_sysreg(S3_0_C0_C7_4)},
		{ARM64_CPUID_DFR0, "ID_AA64DFR0_EL1", read_sysreg(id_aa64dfr0_el1)},
		{ARM64_CPUID_DFR1, "ID_AA64DFR1_EL1", read_sysreg(S3_0_C0_C5_1)},
		{ARM64_CPUID_DFR2, "ID_AA64DFR2_EL1", read_sysreg(S3_0_C0_C5_2)},
		{ARM64_CPUID_AFR0, "ID_AA64AFR0_EL1", read_sysreg(S3_0_C0_C5_4)},
		{ARM64_CPUID_AFR1, "ID_AA64AFR1_EL1", read_sysreg(S3_0_C0_C5_5)},
#if !defined(CONFIG_CPU_AARCH64_CORTEX_R)
		{ARM64_CPUID_FPFR0, "ID_AA64FPFR0_EL1", read_sysreg(S3_0_C0_C4_7)},
		{ARM64_CPUID_ZFR0, "ID_AA64ZFR0_EL1", read_sysreg(S3_0_C0_C4_4)},
		{ARM64_CPUID_SMFR0, "ID_AA64SMFR0_EL1", read_sysreg(S3_0_C0_C4_5)},
#endif
		{ARM64_CPUID_CTR, "CTR_EL0", read_sysreg(ctr_el0)},
		{ARM64_CPUID_DCZID, "DCZID_EL0", read_sysreg(dczid_el0)},
	};

	arch_irq_unlock(key);
	zassert_equal(ARRAY_SIZE(expected), ARCH_CPUID_RAW_MAX_COUNT);
	zassert_false(IS_ENABLED(CONFIG_SHELL), "raw retrieval must work without the shell");
	for (size_t i = 0U; i < ARRAY_SIZE(expected); i++) {
		uint64_t value = check_raw_name(cpu, i, expected[i].name);

		zassert_equal(expected[i].index, i, "%s", expected[i].name);
		zassert_equal(value, expected[i].value, "%s", expected[i].name);
		if (cpu != 0U) {
			(void)check_raw_name(0U, expected[i].index, expected[i].name);
		}
	}
	check_raw_error(0U, ARM64_CPUID_REG_COUNT, -ENOENT);
}

ZTEST(cpuid_raw, test_caller_owned_entries)
{
	struct arch_cpuid_raw midr;
	struct arch_cpuid_raw mpidr;

	zassert_ok(arch_cpuid_raw_get(0U, ARM64_CPUID_MIDR, &midr));
	zassert_ok(arch_cpuid_raw_get(0U, ARM64_CPUID_MPIDR, &mpidr));
	zassert_str_equal(midr.name, "MIDR_EL1");
	zassert_equal(midr.value, CPUID_TEST_MIDR);
	zassert_str_equal(mpidr.name, "MPIDR_EL1");

	midr.name[0] = '?';
	midr.value = UINT64_MAX;
	zassert_ok(arch_cpuid_raw_get(0U, ARM64_CPUID_MIDR, &midr));
	zassert_str_equal(midr.name, "MIDR_EL1");
	zassert_equal(midr.value, CPUID_TEST_MIDR);
	zassert_str_equal(mpidr.name, "MPIDR_EL1");
}

ZTEST_SUITE(cpuid_raw, NULL, NULL, NULL, NULL, NULL);

#ifdef CONFIG_USERSPACE
ZTEST_USER(cpuid_userspace, test_info_not_permitted)
{
	struct arch_cpuid_info info;
	uint8_t expected[sizeof(info)];

	zassert_true(k_is_user_context());
	memset(&info, 0xa5, sizeof(info));
	memset(expected, 0xa5, sizeof(expected));
	zassert_equal(arch_cpuid_info_get(ARCH_CPUID_CPU_CURRENT, &info), -EPERM);
	zassert_mem_equal(&info, expected, sizeof(info));
	zassert_equal(arch_cpuid_info_get(ARCH_CPUID_CPU_CURRENT, NULL), -EPERM);
	zassert_equal(arch_cpuid_info_get(UINT32_MAX - 1U, &info), -EPERM);
	zassert_mem_equal(&info, expected, sizeof(info));
}

ZTEST_SUITE(cpuid_userspace, NULL, NULL, NULL, NULL, NULL);

ZTEST_USER(cpuid_userspace_raw, test_raw_not_permitted)
{
	zassert_true(k_is_user_context());
	check_raw_error(ARCH_CPUID_CPU_CURRENT, ARM64_CPUID_MIDR, -EPERM);
	zassert_equal(arch_cpuid_raw_get(ARCH_CPUID_CPU_CURRENT, ARM64_CPUID_MIDR, NULL), -EPERM);
	check_raw_error(UINT32_MAX - 1U, ARM64_CPUID_MIDR, -EPERM);
	check_raw_error(ARCH_CPUID_CPU_CURRENT, ARCH_CPUID_RAW_MAX_COUNT, -EPERM);
}

ZTEST_SUITE(cpuid_userspace_raw, NULL, NULL, NULL, NULL, NULL);
#endif
