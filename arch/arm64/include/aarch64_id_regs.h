/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ARM_AARCH64_ID_REGS_H_
#define ARM_AARCH64_ID_REGS_H_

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

#endif /* ARM_AARCH64_ID_REGS_H_ */
