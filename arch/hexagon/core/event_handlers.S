/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Interrupt and exception handling for Hexagon under HVM (H2).
 *
 * When H2 delivers an event to the guest:
 *   - GELR (g0) = return PC (where the guest was interrupted)
 *   - GSR  (g1) = guest status register (IE bit 30, etc.)
 *   - Guest virtual interrupts are disabled (GSR.IE=0)
 *   - GPRs are unchanged (still hold the interrupted code's values)
 *
 * On exit the guest sets g0 = return PC, g1 = saved status, and
 * calls trap1(#vmrte) to resume the interrupted context.
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <hexagon_vm.h>
#include <irq.h>

/* Event context structure offsets */
#define EVENT_CTX_R0_R1     0x00
#define EVENT_CTX_R2_R3     0x08
#define EVENT_CTX_R4_R5     0x10
#define EVENT_CTX_R6_R7     0x18
#define EVENT_CTX_R8_R9     0x20
#define EVENT_CTX_R10_R11   0x28
#define EVENT_CTX_R12_R13   0x30
#define EVENT_CTX_R14_R15   0x38
#define EVENT_CTX_PRED      0x40
#define EVENT_CTX_LR        0x44
#define EVENT_CTX_GELR      0x48
#define EVENT_CTX_GSR       0x4C
#define EVENT_CTX_SA0       0x50
#define EVENT_CTX_LC0       0x54
#define EVENT_CTX_SA1       0x58
#define EVENT_CTX_LC1       0x5C
#define EVENT_CTX_M0        0x60
#define EVENT_CTX_M1        0x64
#define EVENT_CTX_USR       0x68
#define EVENT_CTX_R28       0x6C
#define EVENT_CTX_GOSP      0x70
#define EVENT_CTX_GBADVA    0x74
/* EVENT_EXIT reuses the GOSP slot after the handler returns. */
#define EVENT_CTX_SCRATCH   EVENT_CTX_GOSP
#ifdef CONFIG_HEXAGON_EVENT_SAVE_CALLEE_REGS
#define EVENT_CTX_R16_R17   0x78
#define EVENT_CTX_R18_R19   0x80
#define EVENT_CTX_R20_R21   0x88
#define EVENT_CTX_R22_R23   0x90
#define EVENT_CTX_R24_R25   0x98
#define EVENT_CTX_R26_R27   0xA0
#ifdef CONFIG_GDBSTUB
#define EVENT_CTX_SP        (EVENT_CTX_R26_R27 + 8)
#define EVENT_CTX_SIZE      (EVENT_CTX_SP + 8)
#define EVENT_CALLEE_SAVE_MAX HEXAGON_EVENT_TRAP0
#else
#define EVENT_CTX_SIZE      0xA8  /* 8-byte aligned */
#define EVENT_CALLEE_SAVE_MAX HEXAGON_EVENT_DEBUG
#endif
#else
#define EVENT_CTX_SIZE      0x78  /* 8-byte aligned */
#endif

GTEXT(z_hexagon_enhanced_machine_check)
GTEXT(z_hexagon_enhanced_exception)
GTEXT(z_hexagon_enhanced_debug)
GTEXT(z_hexagon_enhanced_trap0)
GTEXT(z_hexagon_enhanced_interrupt)
GTEXT(z_hexagon_event_handler)
#ifdef CONFIG_HW_STACK_PROTECTION
GTEXT(z_hexagon_stack_limit_handler)
#endif
GTEXT(z_get_next_switch_handle)
GTEXT(z_hexagon_arch_switch)
#ifdef CONFIG_USERSPACE
GTEXT(z_hexagon_event_exit_user_sync)
#endif
GDATA(_kernel)

/* offsets.h will be generated and included during build */
#include <offsets_short.h>
#include <hexagon_asm_cpu.h>

#if defined(CONFIG_HW_STACK_PROTECTION) && defined(CONFIG_USERSPACE)
/*
 * Set FRAMELIMIT (c16) from a _current->arch field. Clobbers r0.
 */
.macro LOAD_CURRENT_FRAMELIMIT field
	LOAD_CURRENT r0
	r0 = add(r0, #___thread_t_arch_OFFSET)
	r0 = memw(r0+#\field)
	c16 = r0
.endm
#endif

/*
 * Call func(r0, r1) on this CPU's ISR stack, with FRAMELIMIT at its bottom.
 * nolimit=1 clears FRAMELIMIT and leaves it cleared. Clobbers r2-r4.
 */
.macro ISR_STACK_SWITCH func, nolimit=0
	LOAD_CURR_CPU r2
	{
		r3 = memw(r2+#___cpu_t_irq_stack_OFFSET)
		r4 = r29
	}
	r29 = add(r3, #-8)
	memw(r29+#0) = r4
#ifdef CONFIG_HW_STACK_PROTECTION
.if \nolimit
	r4 = #0
.else
	r4 = c16
	memw(r29+#4) = r4
	r4 = add(r3, ##-CONFIG_ISR_STACK_SIZE)
.endif
	c16 = r4
#endif
	call ##\func
#ifdef CONFIG_HW_STACK_PROTECTION
.if !\nolimit
	r4 = memw(r29+#4)
	c16 = r4
.endif
#endif
	r29 = memw(r29+#0)
.endm

/*
 * Call func(r0, r1) on this CPU's ISR stack, or on the current stack if
 * already in an ISR. Clobbers r2-r4 and p0.
 */
.macro ISR_STACK_CALL func
#ifdef CONFIG_SMP
	r3 = memw(gp+#__struct_z_hexagon_gp_block_nested_OFFSET)
#else
	LOAD_CURR_CPU r2
	r3 = memw(r2+#___cpu_t_nested_OFFSET)
#endif
	{
		p0 = cmp.eq(r3, #0)
		if (!p0.new) jump:nt 5f
	}
	ISR_STACK_SWITCH \func
	jump 6f
5:
	call ##\func
6:
.endm

/* Common event entry macro */
.macro EVENT_ENTRY event_num
	/*
	 * Allocate space for event context on the interrupted code's stack.
	 * This is allocframe(#EVENT_CTX_SIZE) without its FRAMELIMIT check:
	 * on an event from user mode r29 is already the privileged stack
	 * while FRAMELIMIT still holds the user stack's limit, and on a
	 * stack-limit exception r29 is still at the limit. Not encoding LR
	 * with FRAMEKEY is fine as EVENT_EXIT pops the frame by hand too.
	 */
	{
		memd(r29+#-8) = r31:30
		r30 = add(r29, #-8)
		r29 = add(r29, #-(EVENT_CTX_SIZE + 8))
	}

	/* Save r0:r1 first -- we need r0 as scratch */
	memd(r29+#EVENT_CTX_R0_R1) = r1:0

	/* Save GELR (g0 = return PC) */
	r0 = gelr
	memw(r29+#EVENT_CTX_GELR) = r0

	/* Save GSR (g1 = guest status at time of event).
	 *
	 * For an event from user mode:
	 *
	 *   interrupted context
	 *          | event: save GSR, clear UM
	 *          v
	 *   privileged handler
	 *          | EVENT_EXIT: restore selected context's GSR, vmrte
	 *          v
	 *   selected context resumes
	 *
	 * H2 has already disabled guest interrupts (GSR.IE=0), but leaves UM
	 * as it was in the interrupted context. Clear UM so kernel data mapped
	 * without U remains accessible. EVENT_EXIT restores the selected
	 * context's saved GSR before vmrte.
	 */
	r0 = gsr
	memw(r29+#EVENT_CTX_GSR) = r0
	r0 = clrbit(r0, #31)
	gsr = r0

	/* Save remaining volatile registers */
	{
		memd(r29+#EVENT_CTX_R2_R3) = r3:2
		memd(r29+#EVENT_CTX_R4_R5) = r5:4
	}
	{
		memd(r29+#EVENT_CTX_R6_R7) = r7:6
		memd(r29+#EVENT_CTX_R8_R9) = r9:8
	}
	{
		memd(r29+#EVENT_CTX_R10_R11) = r11:10
		memd(r29+#EVENT_CTX_R12_R13) = r13:12
	}
	{
		memd(r29+#EVENT_CTX_R14_R15) = r15:14
	}

	/* Save predicate registers */
	r0 = p3:0
	memw(r29+#EVENT_CTX_PRED) = r0

	/* Save link register */
	memw(r29+#EVENT_CTX_LR) = r31

	/* Save r28 (caller-saved, not part of r0-r15 register pairs) */
	memw(r29+#EVENT_CTX_R28) = r28

#ifdef CONFIG_HEXAGON_EVENT_SAVE_CALLEE_REGS
.if \event_num <= EVENT_CALLEE_SAVE_MAX
	/*
	 * For the coredump, fault dump and GDB stub. C handlers preserve
	 * them, so EVENT_EXIT restores them only for the stub.
	 */
#ifdef CONFIG_GDBSTUB
	r0 = add(r30, #8)
	memw(r29+#EVENT_CTX_SP) = r0
#endif
	{
		memd(r29+#EVENT_CTX_R16_R17) = r17:16
		memd(r29+#EVENT_CTX_R18_R19) = r19:18
	}
	{
		memd(r29+#EVENT_CTX_R20_R21) = r21:20
		memd(r29+#EVENT_CTX_R22_R23) = r23:22
	}
	{
		memd(r29+#EVENT_CTX_R24_R25) = r25:24
		memd(r29+#EVENT_CTX_R26_R27) = r27:26
	}
.endif
#endif

	/* Save GOSP (G2) and GBADVA (G3) as raw event-time values. */
	r0 = g2
	memw(r29+#EVENT_CTX_GOSP) = r0
	r0 = g3
	memw(r29+#EVENT_CTX_GBADVA) = r0

	/* Save hardware loop, modifier, and USR registers.
	 * These are caller-saved and will be clobbered by the C handler.
	 */
	r0 = sa0
	memw(r29+#EVENT_CTX_SA0) = r0
	r0 = lc0
	memw(r29+#EVENT_CTX_LC0) = r0
	r0 = sa1
	memw(r29+#EVENT_CTX_SA1) = r0
	r0 = lc1
	memw(r29+#EVENT_CTX_LC1) = r0
	r0 = m0
	memw(r29+#EVENT_CTX_M0) = r0
	r0 = m1
	memw(r29+#EVENT_CTX_M1) = r0
	r0 = usr
	memw(r29+#EVENT_CTX_USR) = r0

#ifdef CONFIG_HW_STACK_PROTECTION
#ifdef CONFIG_USERSPACE
	/* From user mode: switch to the privileged stack's FRAMELIMIT. */
	r0 = memw(r29+#EVENT_CTX_GSR)
	{
		p0 = tstbit(r0, #31)
		if (!p0.new) jump:t 1f
	}
	LOAD_CURRENT_FRAMELIMIT ___thread_arch_t_framelimit_OFFSET
1:
#endif
.if \event_num == HEXAGON_EVENT_GENERAL_EXCEPTION
	/*
	 * A stack-limit fault leaves too little stack for the fatal
	 * handler, so run it on this CPU's ISR stack with no limit.
	 */
	r0 = memw(r29+#EVENT_CTX_GSR)
	{
		r0 = and(r0, #GSR_CAUSE_MASK)
	}
	{
		p0 = cmp.eq(r0, #HEXAGON_CAUSE_STACK_LIMIT)
		if (!p0.new) jump:t 2f
	}
	{
		r0 = #\event_num
		r1 = r29
	}
	ISR_STACK_SWITCH z_hexagon_stack_limit_handler, 1
	jump 4f
2:
.endif
#endif

	/* Call C handler with event number and saved context */
	{
		r0 = #\event_num
		r1 = r29
	}
.if \event_num == HEXAGON_EVENT_INTERRUPT
	ISR_STACK_CALL z_hexagon_event_handler
.else
	{
		call ##z_hexagon_event_handler
	}
.endif
4:
.endm

/* Common event exit macro */
.macro EVENT_EXIT event_id
#ifdef CONFIG_MULTITHREADING
	/*
	 * Check whether the scheduler wants to preempt.
	 *
	 * Only volatile (caller-saved) registers r0-r15 are used here.
	 * EVENT_ENTRY already saved r0-r15, so clobbering them is safe.
	 * We must NOT touch callee-saved r16-r27. The interrupted code
	 * expects them preserved, and EVENT_EXIT restores them only for
	 * the GDB stub.
	 */

	LOAD_CURRENT r5

	/* Save old thread pointer to scratch slot (r5 is caller-saved
	 * and will be clobbered by the function call below).
	 */
	{
		memw(r29+#EVENT_CTX_SCRATCH) = r5
	}

	/* Call z_get_next_switch_handle(NULL) - following RISC-V/ARM64 pattern */
	r0 = #0
.if \event_id == HEXAGON_EVENT_INTERRUPT
	ISR_STACK_CALL z_get_next_switch_handle
.else
	{
		call ##z_get_next_switch_handle
	}
.endif

	/* Check if we need to switch: if (r0 == 0) no switch */
	{
		p0 = cmp.eq(r0, #0)
		if (p0.new) jump:t ##_event_no_switch_\event_id
	}

	/* Reload old thread pointer from scratch slot */
	{
		r5 = memw(r29+#EVENT_CTX_SCRATCH)
	}

	/* r0 = new thread's switch_handle, r5 = old thread pointer */
	/* arch_switch needs &thread->switch_handle as second arg */
	{
		r1 = add(r5, #___thread_t_switch_handle_OFFSET)
		call ##z_hexagon_arch_switch
	}

_event_no_switch_\event_id:
#endif /* CONFIG_MULTITHREADING */

#ifdef CONFIG_USERSPACE
	/*
	 * _current now points to the thread that will actually resume; sync
	 * _hexagon_user_mode_active for it before the restore below returns.
	 */
	{
		call ##z_hexagon_event_exit_user_sync
	}

	/* Reinstall this thread's hardware memory-domain map, if needed. */
	{
		call ##z_hexagon_mem_domain_switch
	}
#endif

#if defined(CONFIG_HW_STACK_PROTECTION) && defined(CONFIG_USERSPACE)
	/*
	 * Back to user mode: load the user stack's FRAMELIMIT. Nothing
	 * opens a frame from here on.
	 */
	r0 = memw(r29+#EVENT_CTX_GSR)
	{
		p0 = tstbit(r0, #31)
		if (!p0.new) jump:t 3f
	}
	LOAD_CURRENT_FRAMELIMIT ___thread_arch_t_user_framelimit_OFFSET
3:
#endif

_event_restore_\event_id:
	/* Restore r28 */
	r28 = memw(r29+#EVENT_CTX_R28)

	/* Restore hardware loop, modifier, and USR registers */
	r0 = memw(r29+#EVENT_CTX_SA0)
	sa0 = r0
	r0 = memw(r29+#EVENT_CTX_LC0)
	lc0 = r0
	r0 = memw(r29+#EVENT_CTX_SA1)
	sa1 = r0
	r0 = memw(r29+#EVENT_CTX_LC1)
	lc1 = r0
	r0 = memw(r29+#EVENT_CTX_M0)
	m0 = r0
	r0 = memw(r29+#EVENT_CTX_M1)
	m1 = r0
	r0 = memw(r29+#EVENT_CTX_USR)
	usr = r0

	/* Restore link register */
	{
		r31 = memw(r29+#EVENT_CTX_LR)
	}

	/* Restore predicate registers */
	r0 = memw(r29+#EVENT_CTX_PRED)
	p3:0 = r0

	/* Restore volatile registers (except r0:r1 -- still needed as scratch) */
	{
		r15:14 = memd(r29+#EVENT_CTX_R14_R15)
		r13:12 = memd(r29+#EVENT_CTX_R12_R13)
	}
	{
		r11:10 = memd(r29+#EVENT_CTX_R10_R11)
		r9:8 = memd(r29+#EVENT_CTX_R8_R9)
	}
	{
		r7:6 = memd(r29+#EVENT_CTX_R6_R7)
		r5:4 = memd(r29+#EVENT_CTX_R4_R5)
	}
	{
		r3:2 = memd(r29+#EVENT_CTX_R2_R3)
	}

	/* Set GELR to saved return PC */
	r0 = memw(r29+#EVENT_CTX_GELR)
	gelr = r0

	/* Set GSR to saved guest status (restores IE state) */
	r0 = memw(r29+#EVENT_CTX_GSR)
	gsr = r0

	/* Restore r0:r1 last */
	{
		r1:0 = memd(r29+#EVENT_CTX_R0_R1)
	}

	/* Pop the event frame (deallocframe, minus FRAMEKEY decoding) */
#ifdef CONFIG_GDBSTUB
.if \event_id <= EVENT_CALLEE_SAVE_MAX
	/* The GDB stub may have changed r16-r27 and the SP. */
	{
		r17:16 = memd(r29+#EVENT_CTX_R16_R17)
		r19:18 = memd(r29+#EVENT_CTX_R18_R19)
	}
	{
		r21:20 = memd(r29+#EVENT_CTX_R20_R21)
		r23:22 = memd(r29+#EVENT_CTX_R22_R23)
	}
	{
		r25:24 = memd(r29+#EVENT_CTX_R24_R25)
		r27:26 = memd(r29+#EVENT_CTX_R26_R27)
	}
	{
		r31:30 = memd(r30+#0)
		r29 = memw(r29+#EVENT_CTX_SP)
	}
.else
	{
		r31:30 = memd(r30+#0)
		r29 = add(r30, #8)
	}
.endif
#else
	{
		r31:30 = memd(r30+#0)
		r29 = add(r30, #8)
	}
#endif

	/* Return to interrupted context via HVM vmrte */
	{
		trap1(#HEXAGON_VM_vmrte)
	}
.endm

/* Enhanced machine check handler */
SECTION_FUNC(TEXT, z_hexagon_enhanced_machine_check)
	EVENT_ENTRY HEXAGON_EVENT_MACHINE_CHECK
	EVENT_EXIT HEXAGON_EVENT_MACHINE_CHECK

/* Enhanced general exception handler */
SECTION_FUNC(TEXT, z_hexagon_enhanced_exception)
	EVENT_ENTRY HEXAGON_EVENT_GENERAL_EXCEPTION
	EVENT_EXIT HEXAGON_EVENT_GENERAL_EXCEPTION

/* Enhanced debug handler */
SECTION_FUNC(TEXT, z_hexagon_enhanced_debug)
	EVENT_ENTRY HEXAGON_EVENT_DEBUG
	EVENT_EXIT HEXAGON_EVENT_DEBUG

/* Enhanced trap0 (syscall) handler */
SECTION_FUNC(TEXT, z_hexagon_enhanced_trap0)
	EVENT_ENTRY HEXAGON_EVENT_TRAP0
	EVENT_EXIT HEXAGON_EVENT_TRAP0

/* Enhanced interrupt handler */
SECTION_FUNC(TEXT, z_hexagon_enhanced_interrupt)
	EVENT_ENTRY HEXAGON_EVENT_INTERRUPT
	EVENT_EXIT HEXAGON_EVENT_INTERRUPT

#if defined(CONFIG_ARCH_STACKWALK) && defined(CONFIG_MULTITHREADING)
/*
 * Return addresses of the EVENT_EXIT context switch call, zero-terminated.
 * A switch context whose LR is one of these was saved by a thread preempted
 * by an event; arch_stack_walk() unwinds it through the event frame.
 */
GDATA(z_hexagon_event_switch_ret)
SECTION_VAR(RODATA, z_hexagon_event_switch_ret)
	.balign 4
	.word _event_no_switch_1
	.word _event_no_switch_2
	.word _event_no_switch_3
	.word _event_no_switch_5
	.word _event_no_switch_7
	.word 0
#endif
