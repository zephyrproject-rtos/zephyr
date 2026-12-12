/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_ARCH_ARM_CORTEX_A_R_R52_TCM_INC_
#define ZEPHYR_INCLUDE_ARCH_ARM_CORTEX_A_R_R52_TCM_INC_

#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/memory-attr/memory-attr.h>

/*
 * Cortex-R52 TRM section 4.3.94. SIZE encodes log2(bytes) - 9 for
 * implemented banks. The caller must have access to IMP_*REGIONR and
 * execute from memory that remains accessible during remapping.
 *
 * Fails the build when the enables leave the bank disabled at EL1 while
 * memory_attr requests an MPU region, as EL1 accesses would then reach
 * the system address space instead of the TCM.
 *
 * Clobbers r0-r2. Branches to failure on a size or alignment mismatch.
 */
.macro arm_r52_configure_tcm bank, base, size, enables, memory_attr, failure
	.if (((\enables) & 1) == 0) && (((\memory_attr) >> DT_MEM_ARCH_ATTR_SHIFT) != 0)
	.error "TCM bank with an MPU memory attribute must be enabled at EL1"
	.endif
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
	orr	r2, r2, #(\enables)
	dsb	sy
	mcr	p15, 0, r2, c9, c1, \bank
	isb
.endm

#define ARM_R52_TCM_DT_CONFIGURE(node_id, bank, failure) \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, arm_cortex_r_tcm_bank_config), \
		(arm_r52_configure_tcm bank, DT_REG_ADDR(node_id), DT_REG_SIZE(node_id), \
		 DT_PROP(node_id, arm_cortex_r_tcm_bank_config), \
		 DT_PROP_OR(node_id, zephyr_memory_attr, 0), failure ;), \
		())

#endif /* ZEPHYR_INCLUDE_ARCH_ARM_CORTEX_A_R_R52_TCM_INC_ */
