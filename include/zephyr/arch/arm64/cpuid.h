/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_ARM64_CPUID_H_
#define ZEPHYR_INCLUDE_ARCH_ARM64_CPUID_H_

#include <stdint.h>

/**
 * @brief Arm64 CPU information decoded from MIDR_EL1.
 * @ingroup arch_cpuid
 *
 * Both fields range from 0 to 15. Zero is a valid value for either field.
 */
struct arch_cpuid_info_ext {
	uint8_t variant;  /**< Processor variant from MIDR_EL1[23:20]. */
	uint8_t revision; /**< Processor revision from MIDR_EL1[3:0]. */
};

/**
 * @brief Arm64 register indices for arch_cpuid_raw_get().
 * @ingroup arch_cpuid
 *
 * Use the named indices in the current build. Numeric positions can differ
 * between processor profiles.
 */
enum arm64_cpuid_reg {
	ARM64_CPUID_MIDR,      /**< MIDR_EL1 */
	ARM64_CPUID_MPIDR,     /**< MPIDR_EL1 */
	ARM64_CPUID_REVIDR,    /**< REVIDR_EL1 */
	ARM64_CPUID_AIDR,      /**< AIDR_EL1 */
	ARM64_CPUID_PFR0,      /**< ID_AA64PFR0_EL1 */
	ARM64_CPUID_PFR1,      /**< ID_AA64PFR1_EL1 */
	ARM64_CPUID_PFR2,      /**< ID_AA64PFR2_EL1 */
	ARM64_CPUID_ISAR0,     /**< ID_AA64ISAR0_EL1 */
	ARM64_CPUID_ISAR1,     /**< ID_AA64ISAR1_EL1 */
	ARM64_CPUID_ISAR2,     /**< ID_AA64ISAR2_EL1 */
#if !defined(CONFIG_CPU_AARCH64_CORTEX_R)
	ARM64_CPUID_ISAR3,     /**< ID_AA64ISAR3_EL1 */
#endif
	ARM64_CPUID_MMFR0,     /**< ID_AA64MMFR0_EL1 */
	ARM64_CPUID_MMFR1,     /**< ID_AA64MMFR1_EL1 */
	ARM64_CPUID_MMFR2,     /**< ID_AA64MMFR2_EL1 */
	ARM64_CPUID_MMFR3,     /**< ID_AA64MMFR3_EL1 */
	ARM64_CPUID_MMFR4,     /**< ID_AA64MMFR4_EL1 */
	ARM64_CPUID_DFR0,      /**< ID_AA64DFR0_EL1 */
	ARM64_CPUID_DFR1,      /**< ID_AA64DFR1_EL1 */
	ARM64_CPUID_DFR2,      /**< ID_AA64DFR2_EL1 */
	ARM64_CPUID_AFR0,      /**< ID_AA64AFR0_EL1 */
	ARM64_CPUID_AFR1,      /**< ID_AA64AFR1_EL1 */
#if !defined(CONFIG_CPU_AARCH64_CORTEX_R)
	ARM64_CPUID_FPFR0,     /**< ID_AA64FPFR0_EL1 */
	ARM64_CPUID_ZFR0,      /**< ID_AA64ZFR0_EL1 */
	ARM64_CPUID_SMFR0,     /**< ID_AA64SMFR0_EL1 */
#endif
	ARM64_CPUID_CTR,       /**< CTR_EL0 */
	ARM64_CPUID_DCZID,     /**< DCZID_EL0 */
	ARM64_CPUID_REG_COUNT, /**< Number of entries for the selected profile. */
};

/**
 * @brief Maximum number of raw CPU identification entries per CPU.
 * @ingroup arch_cpuid
 */
#define ARCH_CPUID_RAW_MAX_COUNT ARM64_CPUID_REG_COUNT

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_CPUID_H_ */
