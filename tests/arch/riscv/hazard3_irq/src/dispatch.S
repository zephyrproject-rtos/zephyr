/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include "hardware/platform_defs.h"
#include "hardware/regs/rvcsr.h"

/* QEMU has no MEINEXT CSR. Supply pending IRQs, executing the real dispatcher. */
.macro csrr rd, csr
	.if \csr != RVCSR_MEINEXT_OFFSET
	.error "Unexpected CSR read"
	.endif
	la t0, hazard_pending
	lw t1, 0(t0)
	lw \rd, 0(t1)
	addi t1, t1, 4
	sw t1, 0(t0)
.endm

/* Isolate the dispatcher and its tracing hooks from the running kernel. */
#define __soc_handle_all_irqs hazard_dispatch
#define _sw_isr_table hazard_table
#define z_isr_invoke hazard_invoke
#define sys_trace_isr_enter hazard_trace_enter
#define sys_trace_isr_exit hazard_trace_exit
#define CONFIG_TRACING_ISR 1
#include "intc_hazard3.S"
.purgem csrr

SECTION_FUNC(text, hazard_trace_enter)
	la t0, hazard_enter_count
	lw t1, 0(t0)
	addi t1, t1, 1
	sw t1, 0(t0)
	/* A tracing hook may overwrite caller-saved a0. IRQ zero is a decoy. */
	li a0, 0
	ret

SECTION_FUNC(text, hazard_trace_exit)
	la t0, hazard_exit_count
	lw t1, 0(t0)
	addi t1, t1, 1
	sw t1, 0(t0)
	li a0, 0
	ret
