/*
 * Copyright (c) 2026 MIPS Holding Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/arch/arc/asm-compat/assembler.h>
#include <zephyr/arch/arc/syscall.h>
#include <zephyr/syscall_list.h>
#include "regs.h"

GTEXT(regs_fill_caller_saved)
GTEXT(regs_spin)

/* void regs_fill_caller_saved(uintptr_t value) */
SECTION_FUNC(TEXT, regs_fill_caller_saved)
#ifdef CONFIG_ARC_HAS_ZOL
	/* No code runs at regs_stop, so lp_count can hold any value */
	MOVR r1, regs_stop
	SRR r1, [_ARC_V2_LP_START]
	SRR r1, [_ARC_V2_LP_END]
	MOVR lp_count, r0
#endif
#ifdef CONFIG_ARC_HAS_ACCL_REGS
	MOVR r58, r0
#ifndef CONFIG_64BIT
	MOVR r59, r0
#endif
#endif
#ifndef REGS_R30_IS_TP
	MOVR r30, r0
#endif
#ifdef __Xvdsp
	/* The compiler uses r25 as scratch with a vector DSP unit */
	MOVR r25, r0
#endif
	MOVR r1, r0
	MOVR r2, r0
	MOVR r3, r0
	MOVR r4, r0
	MOVR r5, r0
	MOVR r6, r0
	MOVR r7, r0
	MOVR r8, r0
	MOVR r9, r0
	MOVR r10, r0
	MOVR r11, r0
	MOVR r12, r0
	j_s [blink]

/* void regs_spin(uintptr_t value, uintptr_t *regs) */
SECTION_FUNC(TEXT, regs_spin)
	PUSHR blink
	PUSHR fp
	PUSHR r13
	PUSHR r14
	PUSHR r15
	PUSHR r16
	PUSHR r17
	PUSHR r18
	PUSHR r19
	PUSHR r20
	PUSHR r21
	PUSHR r22
	PUSHR r23
	PUSHR r24
	PUSHR r25
#ifndef REGS_R26_IS_TP
	PUSHR r26
#endif
	PUSHR r1

	bl regs_fill_caller_saved
	MOVR r13, r0
	MOVR r14, r0
	MOVR r15, r0
	MOVR r16, r0
	MOVR r17, r0
	MOVR r18, r0
	MOVR r19, r0
	MOVR r20, r0
	MOVR r21, r0
	MOVR r22, r0
	MOVR r23, r0
	MOVR r24, r0
	MOVR r25, r0
#ifndef REGS_R26_IS_TP
	MOVR r26, r0
#endif
	MOVR fp, r0
	MOVR blink, r0

	/* Only r0 changes while waiting, and r6 during a system call */
regs_wait:
#ifdef CONFIG_USERSPACE
	ld r0, [regs_yield]
	breq r0, 0, regs_no_yield
	MOVR r6, K_SYSCALL_K_YIELD
	trap_s _TRAP_S_CALL_SYSTEM_CALL
	/* r1 holds value, unless the system call lost it */
	MOVR r6, r1
regs_no_yield:
#endif
	ld r0, [regs_stop]
	breq r0, 0, regs_wait

	POPR r0
	STR.ab r1, r0, ARC_REGSZ
	STR.ab r2, r0, ARC_REGSZ
	STR.ab r3, r0, ARC_REGSZ
	STR.ab r4, r0, ARC_REGSZ
	STR.ab r5, r0, ARC_REGSZ
	STR.ab r6, r0, ARC_REGSZ
	STR.ab r7, r0, ARC_REGSZ
	STR.ab r8, r0, ARC_REGSZ
	STR.ab r9, r0, ARC_REGSZ
	STR.ab r10, r0, ARC_REGSZ
	STR.ab r11, r0, ARC_REGSZ
	STR.ab r12, r0, ARC_REGSZ
	STR.ab r13, r0, ARC_REGSZ
	STR.ab r14, r0, ARC_REGSZ
	STR.ab r15, r0, ARC_REGSZ
	STR.ab r16, r0, ARC_REGSZ
	STR.ab r17, r0, ARC_REGSZ
	STR.ab r18, r0, ARC_REGSZ
	STR.ab r19, r0, ARC_REGSZ
	STR.ab r20, r0, ARC_REGSZ
	STR.ab r21, r0, ARC_REGSZ
	STR.ab r22, r0, ARC_REGSZ
	STR.ab r23, r0, ARC_REGSZ
	STR.ab r24, r0, ARC_REGSZ
	STR.ab r25, r0, ARC_REGSZ
#ifndef REGS_R26_IS_TP
	STR.ab r26, r0, ARC_REGSZ
#endif
	STR.ab fp, r0, ARC_REGSZ
	STR.ab blink, r0, ARC_REGSZ
#ifndef REGS_R30_IS_TP
	STR.ab r30, r0, ARC_REGSZ
#endif
#ifdef CONFIG_ARC_HAS_ACCL_REGS
	STR.ab r58, r0, ARC_REGSZ
#ifndef CONFIG_64BIT
	STR.ab r59, r0, ARC_REGSZ
#endif
#endif
#ifdef CONFIG_ARC_HAS_ZOL
	MOVR r1, lp_count
	STR.ab r1, r0, ARC_REGSZ
#endif
#ifdef REGS_R26_IS_TP
	STR.ab r26, r0, ARC_REGSZ
#endif
#ifdef REGS_R30_IS_TP
	STR.ab r30, r0, ARC_REGSZ
#endif

#ifndef REGS_R26_IS_TP
	POPR r26
#endif
	POPR r25
	POPR r24
	POPR r23
	POPR r22
	POPR r21
	POPR r20
	POPR r19
	POPR r18
	POPR r17
	POPR r16
	POPR r15
	POPR r14
	POPR r13
	POPR fp
	POPR blink
	j_s [blink]
