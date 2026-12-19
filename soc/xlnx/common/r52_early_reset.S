/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/arch/arm/cortex_a_r/r52_tcm.inc>

_ASM_FILE_PROLOGUE

GTEXT(soc_early_reset_hook)
SECTION_SUBSEC_FUNC(text, soc_early_reset_hook, soc_early_reset_hook)
	DT_FOREACH_STATUS_OKAY_VARGS(arm_atcm, ARM_R52_TCM_DT_CONFIGURE, 0, .Ltcm_failure)
	DT_FOREACH_STATUS_OKAY_VARGS(arm_btcm, ARM_R52_TCM_DT_CONFIGURE, 1, .Ltcm_failure)
	DT_FOREACH_STATUS_OKAY_VARGS(arm_ctcm, ARM_R52_TCM_DT_CONFIGURE, 2, .Ltcm_failure)
	bx	lr

.Ltcm_failure:
	/* A requested bank is unavailable or cannot be mapped at its DT address. */
	b	.Ltcm_failure
	.ltorg
