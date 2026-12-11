/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Arm64 CPU identification capture, identity and raw queries.
 */

#include <aarch64_id_regs.h>
#include <errno.h>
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
#include <zephyr/syscall.h>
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

/* Snapshot lookup and CPU validation. */

static int arm64_cpuid_snapshot_get(uint32_t cpu_index,
				    const struct arm64_cpuid_snapshot **snapshot)
{
	if (cpu_index == ARCH_CPUID_CPU_CURRENT) {
		unsigned int key = arch_irq_lock();

		cpu_index = arch_curr_cpu()->id;
		arch_irq_unlock(key);
	}
	if (cpu_index >= arch_num_cpus()) {
		return -EINVAL;
	}
	if (!atomic_test_bit(cpu_snapshots_ready, (int)cpu_index)) {
		return -EAGAIN;
	}

	*snapshot = &cpu_snapshots[cpu_index];
	return 0;
}

/* CPU identity. */

static const char *arm64_cpuid_vendor_name(uint8_t implementer)
{
	static const struct {
		uint8_t implementer;
		const char *name;
	} vendors[] = {
		{MIDR_EL1_IMPLEMENTER_ARM, "Arm Limited"},
		{MIDR_EL1_IMPLEMENTER_BROADCOM, "Broadcom Corporation"},
		{MIDR_EL1_IMPLEMENTER_CAVIUM, "Cavium Inc."},
		{MIDR_EL1_IMPLEMENTER_DEC, "Digital Equipment Corporation"},
		{MIDR_EL1_IMPLEMENTER_FUJITSU, "Fujitsu Ltd."},
		{MIDR_EL1_IMPLEMENTER_INFINEON, "Infineon Technologies AG"},
		{MIDR_EL1_IMPLEMENTER_MOTOROLA_FREESCALE,
		 "Motorola or Freescale Semiconductor Inc."},
		{MIDR_EL1_IMPLEMENTER_NVIDIA, "NVIDIA Corporation"},
		{MIDR_EL1_IMPLEMENTER_APPLIED_MICRO, "Applied Micro Circuits Corporation"},
		{MIDR_EL1_IMPLEMENTER_QUALCOMM, "Qualcomm Inc."},
		{MIDR_EL1_IMPLEMENTER_MARVELL, "Marvell International Ltd."},
		{MIDR_EL1_IMPLEMENTER_INTEL, "Intel Corporation"},
		{MIDR_EL1_IMPLEMENTER_AMPERE, "Ampere Computing"},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(vendors); i++) {
		if (vendors[i].implementer == implementer) {
			return vendors[i].name;
		}
	}

	return NULL;
}

static const char *arm64_cpuid_core_name(uint16_t part)
{
	static const struct {
		uint16_t part;
		const char *name;
	} cores[] = {
		{0xD03U, "Cortex-A53"},
		{0xD04U, "Cortex-A35"},
		{0xD05U, "Cortex-A55"},
		{0xD07U, "Cortex-A57"},
		{0xD08U, "Cortex-A72"},
		{0xD0BU, "Cortex-A76"},
		{0xD15U, "Cortex-R82"},
		{0xD41U, "Cortex-A78"},
		{0xD46U, "Cortex-A510"},
		{0xD80U, "Cortex-A520"},
		{0xD81U, "Cortex-A720"},
		{0xD8FU, "Cortex-A320"},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(cores); i++) {
		if (cores[i].part == part) {
			return cores[i].name;
		}
	}

	return NULL;
}

static uint8_t arm64_cpuid_pa_bits(uint64_t mmfr0)
{
	static const uint8_t pa_bits[] = {
		AARCH64_PA_BITS_32, AARCH64_PA_BITS_36, AARCH64_PA_BITS_40, AARCH64_PA_BITS_42,
		AARCH64_PA_BITS_44, AARCH64_PA_BITS_48, AARCH64_PA_BITS_52, AARCH64_PA_BITS_56,
	};
	uint8_t encoding = FIELD_GET(ID_AA64MMFR0_EL1_PARANGE_Msk, mmfr0);

	if (IS_ENABLED(CONFIG_CPU_AARCH64_CORTEX_R) &&
	    encoding > ID_AA64MMFR0_EL1_PARANGE_PA_52_BITS) {
		return 0U;
	}
	return encoding < ARRAY_SIZE(pa_bits) ? pa_bits[encoding] : 0U;
}

static void arm64_cpuid_info_decode(const struct arm64_cpuid_snapshot *snapshot,
				    struct arch_cpuid_info *info)
{
	uint64_t midr = snapshot->value[ARM64_CPUID_MIDR];
	uint16_t part = FIELD_GET(MIDR_EL1_PARTNUM_Msk, midr);
	uint8_t implementer = FIELD_GET(MIDR_EL1_IMPLEMENTER_Msk, midr);

	info->cpu_index = snapshot->cpu_index;
	info->hardware_id = snapshot->value[ARM64_CPUID_MPIDR];
	info->model_id = midr;
	info->profile_name =
		IS_ENABLED(CONFIG_CPU_AARCH64_CORTEX_R) ? "Arm R-profile" : "Arm A-profile";
	info->pa_bits = arm64_cpuid_pa_bits(snapshot->value[ARM64_CPUID_MMFR0]);
	info->vendor_name = arm64_cpuid_vendor_name(implementer);
	/* Part numbers are specific to the implementer. */
	info->core_name =
		implementer == MIDR_EL1_IMPLEMENTER_ARM ? arm64_cpuid_core_name(part) : NULL;
	info->arch.variant = (uint8_t)FIELD_GET(MIDR_EL1_VARIANT_Msk, midr);
	info->arch.revision = (uint8_t)FIELD_GET(MIDR_EL1_REVISION_Msk, midr);
}

int arch_cpuid_info_get(uint32_t cpu_index, struct arch_cpuid_info *info)
{
	const struct arm64_cpuid_snapshot *snapshot;
	int err;

	if (IS_ENABLED(CONFIG_USERSPACE)) {
		if (k_is_user_context()) {
			return -EPERM;
		}
		barrier_dmem_fence_full();
	}

	if (info == NULL) {
		return -EINVAL;
	}
	err = arm64_cpuid_snapshot_get(cpu_index, &snapshot);
	if (err != 0) {
		return err;
	}
	arm64_cpuid_info_decode(snapshot, info);
	return 0;
}

/* Raw identification entries. */

/* Validate each identifier against the caller-owned name buffer at build time. */
#define RAW_REG(_name, _reg)                                                                       \
	[ARM64_CPUID_##_reg + ZERO_OR_COMPILE_ERROR(sizeof(#_name) <= ARCH_CPUID_RAW_NAME_MAX)] =  \
		#_name

static const char *const register_names[ARCH_CPUID_RAW_MAX_COUNT] = {
	RAW_REG(MIDR_EL1, MIDR),
	RAW_REG(MPIDR_EL1, MPIDR),
	RAW_REG(REVIDR_EL1, REVIDR),
	RAW_REG(AIDR_EL1, AIDR),
	RAW_REG(ID_AA64PFR0_EL1, PFR0),
	RAW_REG(ID_AA64PFR1_EL1, PFR1),
	RAW_REG(ID_AA64PFR2_EL1, PFR2),
	RAW_REG(ID_AA64ISAR0_EL1, ISAR0),
	RAW_REG(ID_AA64ISAR1_EL1, ISAR1),
	RAW_REG(ID_AA64ISAR2_EL1, ISAR2),
#if !defined(CONFIG_CPU_AARCH64_CORTEX_R)
	RAW_REG(ID_AA64ISAR3_EL1, ISAR3),
#endif
	RAW_REG(ID_AA64MMFR0_EL1, MMFR0),
	RAW_REG(ID_AA64MMFR1_EL1, MMFR1),
	RAW_REG(ID_AA64MMFR2_EL1, MMFR2),
	RAW_REG(ID_AA64MMFR3_EL1, MMFR3),
	RAW_REG(ID_AA64MMFR4_EL1, MMFR4),
	RAW_REG(ID_AA64DFR0_EL1, DFR0),
	RAW_REG(ID_AA64DFR1_EL1, DFR1),
	RAW_REG(ID_AA64DFR2_EL1, DFR2),
	RAW_REG(ID_AA64AFR0_EL1, AFR0),
	RAW_REG(ID_AA64AFR1_EL1, AFR1),
#if !defined(CONFIG_CPU_AARCH64_CORTEX_R)
	RAW_REG(ID_AA64FPFR0_EL1, FPFR0),
	RAW_REG(ID_AA64ZFR0_EL1, ZFR0),
	RAW_REG(ID_AA64SMFR0_EL1, SMFR0),
#endif
	RAW_REG(CTR_EL0, CTR),
	RAW_REG(DCZID_EL0, DCZID),
};

#undef RAW_REG

int arch_cpuid_raw_get(uint32_t cpu_index, size_t index, struct arch_cpuid_raw *entry)
{
	const struct arm64_cpuid_snapshot *snapshot;
	int err;

	if (IS_ENABLED(CONFIG_USERSPACE)) {
		if (k_is_user_context()) {
			return -EPERM;
		}
		barrier_dmem_fence_full();
	}
	if (entry == NULL) {
		return -EINVAL;
	}
	err = arm64_cpuid_snapshot_get(cpu_index, &snapshot);
	if (err != 0) {
		return err;
	}
	if (index >= ARRAY_SIZE(register_names)) {
		return -ENOENT;
	}

	struct arch_cpuid_raw result = {
		.value = snapshot->value[index],
	};

	memcpy(result.name, register_names[index], strlen(register_names[index]) + 1U);
	*entry = result;
	return 0;
}
