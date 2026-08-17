/*
 * Copyright (c) 2019 Carlo Caione <ccaione@baylibre.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Thread context switching for ARM64 Cortex-A (AArch64)
 *
 * This module implements the routines necessary for thread context switching
 * on ARM64 Cortex-A (AArch64)
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <offsets_short.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/syscall.h>
#include "macro_priv.inc"

_ASM_FILE_PROLOGUE

/*
 * Routine to handle context switches
 *
 * This function is directly called either by _isr_wrapper() in case of
 * preemption, or arch_switch() in case of cooperative switching.
 *
 * void z_arm64_context_switch(struct k_thread *new, struct k_thread *old);
 */

GTEXT(z_arm64_context_switch)
SECTION_FUNC(TEXT, z_arm64_context_switch)

#ifndef CONFIG_ARM64_SAFE_EXCEPTION_STACK
	/* Save the current SP_EL0 */
	mrs	x4, sp_el0
#endif

	/* the thread object may hold callee_saved beyond a load/store pair offset */
	add	x3, x1, #___thread_t_callee_saved_OFFSET
	stp	x19, x20, [x3, #___callee_saved_t_x19_x20_OFFSET]
	stp	x21, x22, [x3, #___callee_saved_t_x21_x22_OFFSET]
	stp	x23, x24, [x3, #___callee_saved_t_x23_x24_OFFSET]
	stp	x25, x26, [x3, #___callee_saved_t_x25_x26_OFFSET]
	stp	x27, x28, [x3, #___callee_saved_t_x27_x28_OFFSET]
#ifndef CONFIG_ARM64_SAFE_EXCEPTION_STACK
	stp	x29, x4,  [x3, #___callee_saved_t_x29_sp_el0_OFFSET]
#else
	str	x29,      [x3, #___callee_saved_t_x29_sp_el0_OFFSET]
#endif

	/* Save the current SP_ELx and return address */
	mov	x4, sp
	add	x5, x1, #_thread_offset_to_callee_saved_sp_elx_lr
	stp	x4, lr, [x5]

	/* save current thread's exception depth */
	mrs	x4, tpidrro_el0
	lsr	x2, x4, #TPIDRROEL0_EXC_SHIFT
	strb	w2, [x1, #_thread_offset_to_exception_depth]

	/* retrieve next thread's exception depth */
	ldrb	w2, [x0, #_thread_offset_to_exception_depth]
	bic	x4, x4, #TPIDRROEL0_EXC_DEPTH
	orr	x4, x4, x2, lsl #TPIDRROEL0_EXC_SHIFT
	msr	tpidrro_el0, x4

#ifdef CONFIG_FPU_SHARING
	/*
	 * Do this after tpidrro_el0 is updated with the new exception
	 * depth value, and before old->switch_handle is updated (making
	 * it available for grab by another CPU) as we still use its stack.
	 */
	stp	x0, x1, [sp, #-16]!
	bl	z_arm64_fpu_thread_context_switch
	ldp	x0, x1, [sp], #16
#endif

#ifdef CONFIG_ARM_PAC_PER_THREAD
	/*
	 * Save and restore PAC keys during context switch.
	 * This ensures each thread has its own unique PAC keys for security isolation.
	 * Now safe to call C function since PAC key management functions are compiled
	 * without PAC protection (branch-protection=none).
	 */
	stp	x0, x1, [sp, #-16]!
	bl	z_arm64_pac_thread_context_switch
	ldp	x0, x1, [sp], #16
#endif

#if defined(CONFIG_USERSPACE) || defined(CONFIG_ARM64_STACK_PROTECTION)
	/*
	 * Switch page tables before touching the incoming thread's stack: a
	 * domain may map a stack page at a frame of its own (a fork child's
	 * copy of its parent's), so nothing is stored through the outgoing
	 * tables to be loaded back through the incoming ones. The outgoing
	 * thread's callee-saved registers are saved already: three of them
	 * carry what the call clobbers. The call runs on the outgoing
	 * thread's stack, so it comes before old->switch_handle is updated.
	 */
	mov	x19, lr
	mov	x20, x0
	mov	x21, x1
	bl	z_arm64_swap_mem_domains
	mov	x0, x20
	mov	x1, x21
	mov	lr, x19
#endif

#ifdef CONFIG_SMP
	/* Write barrier: ensure all preceding writes are executed
	* before writing the switch handle
	*/
	dmb sy
#endif

	/* save old thread into switch handle which is required by
	 * z_sched_switch_spin()
	 */
	 str	x1, [x1, #___thread_t_switch_handle_OFFSET]

#ifdef CONFIG_THREAD_LOCAL_STORAGE
	/* Grab the TLS pointer */
	ldr	x2, [x0, #_thread_offset_to_tls]

	/* Store in the "Thread ID" register.
	 * This register is used as a base pointer to all
	 * thread variables with offsets added by toolchain.
	 */
	msr	tpidr_el0, x2
#endif

	/* the thread object may hold callee_saved beyond a load/store pair offset */
	add	x3, x0, #___thread_t_callee_saved_OFFSET
	ldp	x19, x20, [x3, #___callee_saved_t_x19_x20_OFFSET]
	ldp	x21, x22, [x3, #___callee_saved_t_x21_x22_OFFSET]
	ldp	x23, x24, [x3, #___callee_saved_t_x23_x24_OFFSET]
	ldp	x25, x26, [x3, #___callee_saved_t_x25_x26_OFFSET]
	ldp	x27, x28, [x3, #___callee_saved_t_x27_x28_OFFSET]
#ifndef CONFIG_ARM64_SAFE_EXCEPTION_STACK
	ldp	x29, x4,  [x3, #___callee_saved_t_x29_sp_el0_OFFSET]

	/* Restore SP_EL0 */
	msr	sp_el0, x4
#else
	ldr	x29,      [x3, #___callee_saved_t_x29_sp_el0_OFFSET]
#endif

	/* Restore SP_EL1 and return address */
	add	x5, x0, #_thread_offset_to_callee_saved_sp_elx_lr
	ldp	x4, lr, [x5]
	mov	sp, x4

#if defined(CONFIG_ARM64_SAFE_EXCEPTION_STACK)
	/* arch_curr_cpu()->arch.current_stack_limit = thread->arch.stack_limit */
	get_cpu	x4
	ldr	x2, [x0, #_thread_offset_to_stack_limit]
	str	x2, [x4, #_cpu_offset_to_current_stack_limit]
#endif


#ifdef CONFIG_INSTRUMENT_THREAD_SWITCHING
	str	lr, [sp, #-16]!
	bl	z_thread_mark_switched_in
	ldr	lr, [sp], #16
#endif

	/* Return to arch_switch() or _isr_wrapper() */
	ret

/*
 * Synchronous exceptions handler
 *
 * The service call (SVC) is used in the following occasions:
 * - Cooperative context switching
 * - IRQ offloading
 */

GTEXT(z_arm64_sync_exc)
SECTION_FUNC(TEXT, z_arm64_sync_exc)

	/*
	 * CFI: exception entered with SP pointing at struct arch_esf built by
	 * z_arm64_enter_exc. Describe the interrupted context so GDB can unwind.
	 */
	.cfi_sections .debug_frame
	.cfi_startproc
	.cfi_def_cfa sp, ___esf_t_SIZEOF
	/* Return address (ELR_EL1) is saved at esf.spsr_elr + 8 */
	.cfi_offset 30, (___esf_t_spsr_elr_OFFSET + 8 - ___esf_t_SIZEOF)
#ifdef CONFIG_FRAME_POINTER
	.cfi_offset 29, (___esf_t_fp_OFFSET - ___esf_t_SIZEOF)
#endif

	mrs	x0, esr_el1
	lsr	x1, x0, #26

#ifdef CONFIG_FPU_SHARING
	cmp	x1, #0x07 /*Access to SIMD or floating-point */
	beq	fpu_sve_trap
#ifdef CONFIG_ARM64_SVE
	cmp	x1, #0x19 /*Trapped access to SVE functionality */
	beq	fpu_sve_trap
#endif
	b	1f
fpu_sve_trap:
	mov	x0, sp  /* ESF pointer */
	/* x1 already contains exception class (EC) - pass as second argument */
	bl	z_arm64_fpu_trap
	b	z_arm64_exit_exc_fpu_done
1:
#endif

	cmp	x1, #0x15 /* 0x15 = SVC */
	bne	not_svc

	/* Demux the SVC call */
	and	x1, x0, #0xff

	/*
	 * The IRQ offload entry must never be reached from EL0: it jumps to a
	 * caller-supplied address at EL1. The runtime-except entry stays
	 * reachable from EL0 so user threads can raise kernel oopses and
	 * stack-check failures (z_arm64_do_kernel_oops() sanitizes the
	 * user-supplied reason), and the system call entry is the regular
	 * syscall path. Verify which exception level the SVC was taken from.
	 */
	ldr	x2, [sp, ___esf_t_spsr_elr_OFFSET]
	tst	x2, #SPSR_MODE_MASK
	beq	svc_from_user

	cmp	x1, #_SVC_CALL_RUNTIME_EXCEPT
	beq	oops

#ifdef CONFIG_IRQ_OFFLOAD
	cmp	x1, #_SVC_CALL_IRQ_OFFLOAD
	beq	offload
	b	inv
offload:
	/*
	 * Retrieve provided routine and argument from the stack.
	 * Routine pointer is in saved x0, argument in saved x1
	 * so we load them with x1/x0 (reversed).
	 */
	ldp	x1, x0, [sp, ___esf_t_x0_x1_OFFSET]

	/* ++_current_cpu->nested to be checked by arch_is_in_isr() */
	get_cpu	x2
	ldr	w3, [x2, #___cpu_t_nested_OFFSET]
	add	w4, w3, #1
	str	w4, [x2, #___cpu_t_nested_OFFSET]

	/* If not nested: switch to IRQ stack and save current sp on it. */
	cbnz	w3, 1f
	ldr	x3, [x2, #___cpu_t_irq_stack_OFFSET]
	mov	x4, sp
	mov	sp, x3
	str	x4, [sp, #-16]!
#if defined(CONFIG_ARM64_SAFE_EXCEPTION_STACK)
	/* update the stack limit with IRQ stack limit */
	sub	x3, x3, #CONFIG_ISR_STACK_SIZE
	str	x3, [x2, #_cpu_offset_to_current_stack_limit]
#endif
1:
	/* Execute provided routine (argument is in x0 already). */
	blr	x1

	/* Exit through regular IRQ exit path */
	b	z_arm64_irq_done
#endif
	b	inv

svc_from_user:
#ifdef CONFIG_USERSPACE
	cmp	x1, #_SVC_CALL_SYSTEM_CALL
	beq	z_arm64_do_syscall
#endif
	cmp	x1, #_SVC_CALL_RUNTIME_EXCEPT
	beq	oops
	b	inv

oops:
#ifdef CONFIG_EXTRA_EXCEPTION_INFO
	z_arm64_save_exception_info sp
#endif
	mov	x0, sp
	b	z_arm64_do_kernel_oops

not_svc:
#ifdef CONFIG_GDBSTUB
	/*
	 * Debug exceptions taken to EL1:
	 *  0x30/0x31 - hardware breakpoint
	 *  0x32/0x33 - software step
	 *  0x34/0x35 - watchpoint (routed; Z2-Z4 not supported in gdbstub.c)
	 *  0x3c      - BRK instruction
	 */
	cmp	x1, #0x30
	b.lt	inv
	cmp	x1, #0x35
	b.le	gdb_debug_exc
	cmp	x1, #0x3c
	b.ne	inv

gdb_debug_exc:
	/* Keep debug exceptions on the normal fatal path until gdb_init() runs */
	ldr	x0, =z_arm64_gdb_ready
	ldrb	w0, [x0]
	cbz	w0, inv
	/* Save callee-saved GPRs (x19-x28) in arch_esf for C gdbstub */
#ifdef CONFIG_EXTRA_EXCEPTION_INFO
	z_arm64_save_exception_info sp
#endif

	mov	x0, sp
	/* GDB_EXCEPTION_BREAKPOINT */
	mov	x1, #5
	bl	z_gdb_entry

#ifdef CONFIG_EXTRA_EXCEPTION_INFO
	/* Restore possibly GDB-modified x19-x28 from arch_esf */
	z_arm64_restore_exception_info sp
#endif

	b	z_arm64_exit_exc
#endif /* CONFIG_GDBSTUB */

inv:
	mov	x0, #0 /* K_ERR_CPU_EXCEPTION */
	mov	x1, sp
#ifdef CONFIG_EXTRA_EXCEPTION_INFO
	z_arm64_save_exception_info sp
#endif
	bl	z_arm64_sync_exc_fatal

	/* Return here only in case of recoverable error */
	.cfi_endproc
	b	z_arm64_exit_exc
