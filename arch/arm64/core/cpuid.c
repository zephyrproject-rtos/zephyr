/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <aarch64_id_regs.h>
#include <kernel_arch_func.h>
#include <string.h>
#include <zephyr/arch/cache.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/arch/cpuid.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>
#include "boot.h"

/* Snapshot storage and startup capture. */

struct arm64_cpuid_snapshot {
	uint64_t value[ARM64_CPUID_REG_COUNT];
	uint32_t cpu_index;
};

static struct arm64_cpuid_snapshot cpu_snapshots[CONFIG_MP_MAX_NUM_CPUS];
static ATOMIC_DEFINE(cpu_snapshots_ready, CONFIG_MP_MAX_NUM_CPUS);

/*
 * CPUs start one at a time. Each secondary publishes its snapshot before
 * releasing arm64_cpu_boot_params, so the next CPU can reuse this buffer.
 * Keep it outside BSS and on its own cache lines.
 */
struct arm64_cpuid_early_snapshot {
	uint64_t value[ARM64_CPUID_REG_COUNT];
} __aligned(L1_CACHE_BYTES);

static struct arm64_cpuid_early_snapshot early_snapshot __noinit;

FUNC_NO_STACK_PROTECTOR void arm64_cpuid_early_capture(void)
{
	struct arm64_cpuid_early_snapshot *snapshot = &early_snapshot;
	uint32_t dminline;
	size_t line_size;

	snapshot->value[ARM64_CPUID_MIDR] = read_midr_el1();
	snapshot->value[ARM64_CPUID_MPIDR] = read_mpidr_el1();
	snapshot->value[ARM64_CPUID_REVIDR] = read_sysreg(revidr_el1);
	snapshot->value[ARM64_CPUID_AIDR] = read_sysreg(AIDR_EL1);
	snapshot->value[ARM64_CPUID_PFR0] = read_id_aa64pfr0_el1();
	snapshot->value[ARM64_CPUID_PFR1] = read_id_aa64pfr1_el1();
	snapshot->value[ARM64_CPUID_PFR2] = read_sysreg(ID_AA64PFR2_EL1);
	snapshot->value[ARM64_CPUID_ISAR0] = read_id_aa64isar0_el1();
	snapshot->value[ARM64_CPUID_ISAR1] = read_id_aa64isar1_el1();
	snapshot->value[ARM64_CPUID_ISAR2] = read_id_aa64isar2_el1();
#if !defined(CONFIG_CPU_AARCH64_CORTEX_R)
	snapshot->value[ARM64_CPUID_ISAR3] = read_sysreg(ID_AA64ISAR3_EL1);
#endif
	snapshot->value[ARM64_CPUID_MMFR0] = read_id_aa64mmfr0_el1();
	snapshot->value[ARM64_CPUID_MMFR1] = read_id_aa64mmfr1_el1();
	snapshot->value[ARM64_CPUID_MMFR2] = read_id_aa64mmfr2_el1();
	snapshot->value[ARM64_CPUID_MMFR3] = read_sysreg(ID_AA64MMFR3_EL1);
	snapshot->value[ARM64_CPUID_MMFR4] = read_sysreg(ID_AA64MMFR4_EL1);
	snapshot->value[ARM64_CPUID_DFR0] = read_sysreg(id_aa64dfr0_el1);
	snapshot->value[ARM64_CPUID_DFR1] = read_sysreg(ID_AA64DFR1_EL1);
	snapshot->value[ARM64_CPUID_DFR2] = read_sysreg(ID_AA64DFR2_EL1);
	snapshot->value[ARM64_CPUID_AFR0] = read_sysreg(ID_AA64AFR0_EL1);
	snapshot->value[ARM64_CPUID_AFR1] = read_sysreg(ID_AA64AFR1_EL1);
#if !defined(CONFIG_CPU_AARCH64_CORTEX_R)
	snapshot->value[ARM64_CPUID_FPFR0] = read_sysreg(ID_AA64FPFR0_EL1);
	snapshot->value[ARM64_CPUID_ZFR0] = read_sysreg(ID_AA64ZFR0_EL1);
	snapshot->value[ARM64_CPUID_SMFR0] = read_sysreg(ID_AA64SMFR0_EL1);
#endif
	snapshot->value[ARM64_CPUID_CTR] = read_sysreg(ctr_el0);
	snapshot->value[ARM64_CPUID_DCZID] = read_sysreg(dczid_el0);

	/*
	 * Make the values visible across the change in cache attributes.
	 * The normal cache helpers keep the line size in BSS, which has
	 * not been initialized yet on the primary CPU.
	 */
	dminline = (snapshot->value[ARM64_CPUID_CTR] >> CTR_EL0_DMINLINE_SHIFT) &
		   CTR_EL0_DMINLINE_MASK;
	line_size = 4U << dminline;
	barrier_dsync_fence_full();
	for (uintptr_t addr = (uintptr_t)snapshot & ~(line_size - 1U);
	     addr < (uintptr_t)snapshot + sizeof(*snapshot); addr += line_size) {
		dc_ops("civac", addr);
	}
	barrier_dsync_fence_full();
}

void arm64_cpuid_publish(uint32_t cpu_index)
{
	struct arm64_cpuid_snapshot *snapshot;

	__ASSERT_NO_MSG(cpu_index < CONFIG_MP_MAX_NUM_CPUS);

	/* A restarted CPU keeps its original snapshot. */
	if (atomic_test_bit(cpu_snapshots_ready, (int)cpu_index)) {
		return;
	}

	snapshot = &cpu_snapshots[cpu_index];
	snapshot->cpu_index = cpu_index;
	memcpy(snapshot->value, early_snapshot.value, sizeof(snapshot->value));
	atomic_set_bit(cpu_snapshots_ready, (int)cpu_index);
}
