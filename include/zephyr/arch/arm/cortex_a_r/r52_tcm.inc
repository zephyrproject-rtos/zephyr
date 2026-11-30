/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_ARCH_ARM_CORTEX_A_R_R52_TCM_INC_
#define ZEPHYR_INCLUDE_ARCH_ARM_CORTEX_A_R_R52_TCM_INC_

#include <zephyr/devicetree.h>

/*
 * Cortex-R52 TRM section 4.3.94. SIZE encodes log2(bytes) - 9 for
 * implemented banks. The caller must have access to IMP_*REGIONR and
 * execute from memory that remains accessible during remapping.
 *
 * Clobbers r0-r3. Branches to failure on a size or alignment mismatch.
 */
.macro arm_r52_configure_tcm bank, base, size, enables, failure
	mrc	p15, 0, r0, c9, c1, \bank
	ubfx	r0, r0, #2, #5
	cmp	r0, #4
	blo	\failure
	cmp	r0, #11
	bhi	\failure
	add	r0, r0, #9
	mov	r1, #1
	lsl	r1, r1, r0
	ldr	r2, =\size
	cmp	r1, r2
	bne	\failure
	ldr	r2, =\base
	sub	r1, r1, #1
	tst	r2, r1
	bne	\failure
	ldr	r3, .Lenable\@
	orr	r2, r2, r3
	dsb	sy
	mcr	p15, 0, r2, c9, c1, \bank
	isb
	b	.Ldone\@
	.balign 4
.Lenable\@:
	.word	\enables
.Ldone\@:
.endm

#define ARM_R52_TCM_DT_CONFIGURE(node_id, bank, failure) \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, arm_imp_regionr_config), \
		(arm_r52_configure_tcm bank, DT_REG_ADDR(node_id), DT_REG_SIZE(node_id), \
		 DT_PROP(DT_PHANDLE(node_id, arm_imp_regionr_config), arm_el_enable), failure ;), \
		())

#endif /* ZEPHYR_INCLUDE_ARCH_ARM_CORTEX_A_R_R52_TCM_INC_ */
