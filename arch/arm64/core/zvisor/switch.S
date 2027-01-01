/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/arch/cpu.h>

#include "zvisor_priv.h"

_ASM_FILE_PROLOGUE

/* Host stack frame: x19 to x30, then the registers shared with the guest */
#define FRAME_SP_EL0	96
#define FRAME_TPIDR_EL1	112
#define FRAME_DAIF	128
#define FRAME_SIZE	144

/* uint64_t z_arm64_vcpu_enter(struct arm64_vcpu_context *ctx) */
GTEXT(z_arm64_vcpu_enter)
SECTION_FUNC(TEXT, z_arm64_vcpu_enter)
	sub	sp, sp, #FRAME_SIZE
	stp	x19, x20, [sp, #0]
	stp	x21, x22, [sp, #16]
	stp	x23, x24, [sp, #32]
	stp	x25, x26, [sp, #48]
	stp	x27, x28, [sp, #64]
	stp	x29, x30, [sp, #80]
	mov	x19, x0

	/*
	 * Mask SError before host TPIDR pointers are replaced with guest values,
	 * then grant guest FP access (the caller ensured hardware holds ctx->fp;
	 * eret synchronizes cptr_el2).
	 */
	mrs	x1, daif
	str	x1, [sp, #FRAME_DAIF]
	msr	daifset, #DAIFSET_ABT_BIT
	mrs	x0, cptr_el2
	bic	x0, x0, #CPTR_TFP_BIT
	msr	cptr_el2, x0

	mrs	x0, sp_el0
	mrs	x1, tpidr_el0
	stp	x0, x1, [sp, #FRAME_SP_EL0]
	mrs	x0, tpidr_el1
	mrs	x1, tpidrro_el0
	stp	x0, x1, [sp, #FRAME_TPIDR_EL1]

	ldp	x0, x1, [x19, #CTX_SP_EL0]
	msr	sp_el0, x0
	msr	elr_el2, x1
	ldp	x0, x1, [x19, #CTX_PSTATE]
	msr	spsr_el2, x0
	msr	tpidr_el0, x1
	ldp	x0, x1, [x19, #CTX_TPIDRRO_EL0]
	msr	tpidrro_el0, x0
	msr	tpidr_el1, x1
	ldr	x0, [x19, #CTX_PAR_EL1]
	msr	par_el1, x0
	msr	tpidr_el2, x19

	ldp	x0, x1, [x19, #CTX_X(0)]
	ldp	x2, x3, [x19, #CTX_X(2)]
	ldp	x4, x5, [x19, #CTX_X(4)]
	ldp	x6, x7, [x19, #CTX_X(6)]
	ldp	x8, x9, [x19, #CTX_X(8)]
	ldp	x10, x11, [x19, #CTX_X(10)]
	ldp	x12, x13, [x19, #CTX_X(12)]
	ldp	x14, x15, [x19, #CTX_X(14)]
	ldp	x16, x17, [x19, #CTX_X(16)]
	ldp	x20, x21, [x19, #CTX_X(20)]
	ldp	x22, x23, [x19, #CTX_X(22)]
	ldp	x24, x25, [x19, #CTX_X(24)]
	ldp	x26, x27, [x19, #CTX_X(26)]
	ldp	x28, x29, [x19, #CTX_X(28)]
	ldr	x30, [x19, #CTX_X(30)]
	ldp	x18, x19, [x19, #CTX_X(18)]
	eret

/*
 * Return from z_arm64_vcpu_enter(). The lower EL vectors branch here with the
 * exit reason in x1 and the guest x0 and x1 on the stack.
 */
GTEXT(z_arm64_vcpu_exit)
SECTION_FUNC(TEXT, z_arm64_vcpu_exit)
	mrs	x0, tpidr_el2
	stp	x2, x3, [x0, #CTX_X(2)]
	stp	x4, x5, [x0, #CTX_X(4)]
	stp	x6, x7, [x0, #CTX_X(6)]
	stp	x8, x9, [x0, #CTX_X(8)]
	stp	x10, x11, [x0, #CTX_X(10)]
	stp	x12, x13, [x0, #CTX_X(12)]
	stp	x14, x15, [x0, #CTX_X(14)]
	stp	x16, x17, [x0, #CTX_X(16)]
	stp	x18, x19, [x0, #CTX_X(18)]
	stp	x20, x21, [x0, #CTX_X(20)]
	stp	x22, x23, [x0, #CTX_X(22)]
	stp	x24, x25, [x0, #CTX_X(24)]
	stp	x26, x27, [x0, #CTX_X(26)]
	stp	x28, x29, [x0, #CTX_X(28)]
	str	x30, [x0, #CTX_X(30)]
	ldp	x2, x3, [sp], #16
	stp	x2, x3, [x0, #CTX_X(0)]
	mov	x19, x0
	mov	x20, x1

	mrs	x0, sp_el0
	mrs	x1, elr_el2
	stp	x0, x1, [x19, #CTX_SP_EL0]
	mrs	x0, spsr_el2
	mrs	x1, tpidr_el0
	stp	x0, x1, [x19, #CTX_PSTATE]
	mrs	x0, tpidrro_el0
	mrs	x1, tpidr_el1
	stp	x0, x1, [x19, #CTX_TPIDRRO_EL0]
	mrs	x0, esr_el2
	mrs	x1, far_el2
	stp	x0, x1, [x19, #CTX_ESR]
	mrs	x0, hpfar_el2
	mrs	x1, par_el1
	stp	x0, x1, [x19, #CTX_HPFAR]

	/*
	 * Trap host FP/SIMD accesses while guest FP registers stay resident,
	 * so z_arm64_fpu_trap() lazily saves them if EL2 code uses FP.
	 */
	mrs	x0, cptr_el2
	orr	x0, x0, #CPTR_TFP_BIT
	msr	cptr_el2, x0

	ldp	x0, x1, [sp, #FRAME_SP_EL0]
	msr	sp_el0, x0
	msr	tpidr_el0, x1
	ldp	x0, x1, [sp, #FRAME_TPIDR_EL1]
	msr	tpidr_el1, x0
	msr	tpidrro_el0, x1
	ldr	x0, [sp, #FRAME_DAIF]
	msr	daif, x0
	isb

	mov	x0, x20
	ldp	x19, x20, [sp, #0]
	ldp	x21, x22, [sp, #16]
	ldp	x23, x24, [sp, #32]
	ldp	x25, x26, [sp, #48]
	ldp	x27, x28, [sp, #64]
	ldp	x29, x30, [sp, #80]
	add	sp, sp, #FRAME_SIZE
	ret
