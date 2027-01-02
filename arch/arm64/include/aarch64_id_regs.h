/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ARM_AARCH64_ID_REGS_H_
#define ARM_AARCH64_ID_REGS_H_

#include <zephyr/sys/util_macro.h>

/*
 * Arm architectural register definitions
 * A-profile: DDI 0601 (2026-09).
 * R-profile: DDI 0628 (A.b), section D12.1.
 */

/* System register encodings for assembler compatibility. */
#define ID_AA64PFR2_EL1  S3_0_C0_C4_2
#define ID_AA64ZFR0_EL1  S3_0_C0_C4_4
#define ID_AA64SMFR0_EL1 S3_0_C0_C4_5
#define ID_AA64FPFR0_EL1 S3_0_C0_C4_7
#define ID_AA64DFR1_EL1  S3_0_C0_C5_1
#define ID_AA64DFR2_EL1  S3_0_C0_C5_2
#define ID_AA64AFR0_EL1  S3_0_C0_C5_4
#define ID_AA64AFR1_EL1  S3_0_C0_C5_5
#define ID_AA64ISAR3_EL1 S3_0_C0_C6_3
#define ID_AA64MMFR3_EL1 S3_0_C0_C7_3
#define ID_AA64MMFR4_EL1 S3_0_C0_C7_4
#define AIDR_EL1         S3_1_C0_C0_7

#define MIDR_EL1_IMPLEMENTER_Msk     GENMASK64(31, 24)
#define MIDR_EL1_VARIANT_Msk         GENMASK64(23, 20)
#define MIDR_EL1_PARTNUM_Msk         GENMASK64(15, 4)
#define MIDR_EL1_REVISION_Msk        GENMASK64(3, 0)
#define ID_AA64MMFR0_EL1_PARANGE_Msk GENMASK64(3, 0)

/*
 * MIDR_EL1.Implementer codes published in the Main ID Register descriptions
 * in DDI 0601 (2026-09) and DDI 0628 (A.b), section D12.2.76.
 */
#define MIDR_EL1_IMPLEMENTER_ARM                0x41U
#define MIDR_EL1_IMPLEMENTER_BROADCOM           0x42U
#define MIDR_EL1_IMPLEMENTER_CAVIUM             0x43U
#define MIDR_EL1_IMPLEMENTER_DEC                0x44U
#define MIDR_EL1_IMPLEMENTER_FUJITSU            0x46U
#define MIDR_EL1_IMPLEMENTER_INFINEON           0x49U
#define MIDR_EL1_IMPLEMENTER_MOTOROLA_FREESCALE 0x4DU
#define MIDR_EL1_IMPLEMENTER_NVIDIA             0x4EU
#define MIDR_EL1_IMPLEMENTER_APPLIED_MICRO      0x50U
#define MIDR_EL1_IMPLEMENTER_QUALCOMM           0x51U
#define MIDR_EL1_IMPLEMENTER_MARVELL            0x56U
#define MIDR_EL1_IMPLEMENTER_INTEL              0x69U
#define MIDR_EL1_IMPLEMENTER_AMPERE             0xC0U

#define ID_AA64MMFR0_EL1_PARANGE_PA_52_BITS 0x6U

/* Physical address sizes associated with PARange encodings. */
#define AARCH64_PA_BITS_32 32U
#define AARCH64_PA_BITS_36 36U
#define AARCH64_PA_BITS_40 40U
#define AARCH64_PA_BITS_42 42U
#define AARCH64_PA_BITS_44 44U
#define AARCH64_PA_BITS_48 48U
#define AARCH64_PA_BITS_52 52U
#define AARCH64_PA_BITS_56 56U

#endif /* ARM_AARCH64_ID_REGS_H_ */
