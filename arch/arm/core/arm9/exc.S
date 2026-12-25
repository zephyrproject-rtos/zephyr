/*
 * Copyright (c) 2025-2026, Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Exception handlers for ARM9
 */

#include <offsets_short.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

#include "macro_priv.inc"

_ASM_FILE_PROLOGUE

GTEXT(z_arm_arm9_exit_exc)
SECTION_SUBSEC_FUNC(TEXT, _HandlerModeExit, z_arm_arm9_exit_exc)
	/* decrement exception depth */
	ldr r2, =_kernel
	ldrb r1, [r2, #_cpu_offset_to_exc_depth]
	sub r1, r1, #1
	strb r1, [r2, #_cpu_offset_to_exc_depth]

	/*
	 * Restore r0-r3, r12, lr and return to the current thread.
	 *
	 * The frame is {r0-r3, r12, lr, pc, xpsr} on the SYS stack. Nothing
	 * may be read from the frame once sp has moved past it with
	 * interrupts unmasked, as an interrupt would push its own frame over
	 * it. So the return is made from SVC mode, where restoring the CPSR
	 * and the PC is a single instruction.
	 */
	mov r0, sp
	add sp, sp, #32
	ldr lr, [r0, #20]
	msr cpsr_c, #(MODE_SVC | I_BIT | F_BIT)
	ldr r1, [r0, #28]
	msr spsr_cxsf, r1
	ldr lr, [r0, #24]
	ldm r0, {r0-r3, r12}
	movs pc, lr
