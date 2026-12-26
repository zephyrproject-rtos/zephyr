/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/offsets.h>
#include "asm_macros.inc"

/* The image is not built for the V extension, enable it in this file only. */
.option arch, +v

/*
 * Whole register loads and stores ignore vl and vtype but they do honor
 * vstart, which is not zero if a vector instruction was interrupted halfway.
 * It has to be cleared before moving the registers and set again afterwards.
 */

/* void z_riscv_vector_save(struct z_riscv_vector_context *ctx) */
GTEXT(z_riscv_vector_save)
SECTION_FUNC(TEXT, z_riscv_vector_save)

	csrr t0, vstart
	csrr t1, vl
	csrr t2, vtype
	csrr a1, vcsr
	sr t0, __z_riscv_vector_context_t_vstart_OFFSET(a0)
	sr t1, __z_riscv_vector_context_t_vl_OFFSET(a0)
	sr t2, __z_riscv_vector_context_t_vtype_OFFSET(a0)
	sr a1, __z_riscv_vector_context_t_vcsr_OFFSET(a0)

	csrw vstart, zero
	addi a0, a0, __z_riscv_vector_context_t_vregs_OFFSET
	csrr t1, vlenb
	slli t1, t1, 3		/* size of a group of 8 registers */
	vs8r.v v0, (a0)
	add a0, a0, t1
	vs8r.v v8, (a0)
	add a0, a0, t1
	vs8r.v v16, (a0)
	add a0, a0, t1
	vs8r.v v24, (a0)

	/* the live context remains valid */
	csrw vstart, t0
	ret

/* void z_riscv_vector_restore(const struct z_riscv_vector_context *ctx) */
GTEXT(z_riscv_vector_restore)
SECTION_FUNC(TEXT, z_riscv_vector_restore)

	csrw vstart, zero
	addi a1, a0, __z_riscv_vector_context_t_vregs_OFFSET
	csrr t1, vlenb
	slli t1, t1, 3		/* size of a group of 8 registers */
	vl8re8.v v0, (a1)
	add a1, a1, t1
	vl8re8.v v8, (a1)
	add a1, a1, t1
	vl8re8.v v16, (a1)
	add a1, a1, t1
	vl8re8.v v24, (a1)

	lr t0, __z_riscv_vector_context_t_vstart_OFFSET(a0)
	lr t1, __z_riscv_vector_context_t_vl_OFFSET(a0)
	lr t2, __z_riscv_vector_context_t_vtype_OFFSET(a0)
	lr a1, __z_riscv_vector_context_t_vcsr_OFFSET(a0)
	/* vl and vtype are read-only CSRs, this also clears vstart */
	vsetvl zero, t1, t2
	csrw vcsr, a1
	csrw vstart, t0
	ret
