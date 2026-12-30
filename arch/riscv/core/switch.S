/*
 * Copyright (c) 2022 BayLibre, SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <offsets_short.h>
#include <zephyr/arch/cpu.h>
#include "asm_macros.inc"

#ifdef CONFIG_CUSTOM_STACK_GUARD
GTEXT(z_riscv_custom_stack_guard_enable)
GTEXT(z_riscv_custom_stack_guard_disable)
#endif /* CONFIG_CUSTOM_STACK_GUARD */

/* Convenience macros for loading/storing register states. */

#define DO_CALLEE_SAVED(op, reg) \
	RV_E(	op ra, _thread_offset_to_ra(reg)	);\
	RV_E(	op s0, _thread_offset_to_s0(reg)	);\
	RV_E(	op s1, _thread_offset_to_s1(reg)	);\
	RV_I(	op s2, _thread_offset_to_s2(reg)	);\
	RV_I(	op s3, _thread_offset_to_s3(reg)	);\
	RV_I(	op s4, _thread_offset_to_s4(reg)	);\
	RV_I(	op s5, _thread_offset_to_s5(reg)	);\
	RV_I(	op s6, _thread_offset_to_s6(reg)	);\
	RV_I(	op s7, _thread_offset_to_s7(reg)	);\
	RV_I(	op s8, _thread_offset_to_s8(reg)	);\
	RV_I(	op s9, _thread_offset_to_s9(reg)	);\
	RV_I(	op s10, _thread_offset_to_s10(reg)	);\
	RV_I(	op s11, _thread_offset_to_s11(reg)	)

GTEXT(z_riscv_switch)
GTEXT(z_thread_mark_switched_in)
GTEXT(z_riscv_configure_stack_guard)
GTEXT(z_riscv_fpu_thread_context_switch)

/* void z_riscv_switch(k_thread_t *switch_to, k_thread_t *switch_from) */
SECTION_FUNC(TEXT, z_riscv_switch)

	/* Save the old thread's callee-saved registers */
	DO_CALLEE_SAVED(sr, a1)

	/* Save the old thread's stack pointer */
	sr sp, _thread_offset_to_sp(a1)

#ifdef CONFIG_SMP
	/*
	 * Release barrier: ensure the stores above (stack pointer and
	 * callee-saved registers) are globally visible BEFORE we publish
	 * switch_handle below. z_sched_switch_spin() on another hart uses a
	 * plain volatile load to observe switch_handle; without this fence a
	 * weakly-ordered core could see switch_handle before the saved
	 * context, causing an SMP hang.
	 */
	fence rw, w
#endif

	/* Set thread->switch_handle = thread to mark completion */
	sr a1, ___thread_t_switch_handle_OFFSET(a1)

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* Disable the custom stack guard */
	mv s0, a0
	call z_riscv_custom_stack_guard_disable
	mv a0, s0
#endif /* CONFIG_CUSTOM_STACK_GUARD */

	/* Get the new thread's stack pointer */
	lr sp, _thread_offset_to_sp(a0)

#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	/* run on the incoming thread's kernel view of its address space */
	lr t0, _thread_offset_to_ksatp(a0)
	csrr t1, satp
	beq t0, t1, 1f
	csrw satp, t0
	RISCV_MMU_SWITCH_FENCE
1:
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */

#ifdef CONFIG_CUSTOM_STACK_GUARD
#ifdef CONFIG_USERSPACE
	/*
	 * Check whether the new thread is a user thread.
	 * If it is, skip enabling the custom stack guard.
	 */
	lh t0, _thread_offset_to_user_options(a0)
	andi t0, t0, K_USER
	bnez t0, 1f
#endif /* CONFIG_USERSPACE */

	/* Kernel thread: enable the custom stack guard */
	mv s0, a0
	call z_riscv_custom_stack_guard_enable
	mv a0, s0
1:
#endif /* CONFIG_CUSTOM_STACK_GUARD */

#if defined(CONFIG_THREAD_LOCAL_STORAGE)
	/* Get the new thread's tls pointer */
	lr tp, _thread_offset_to_tls(a0)
#endif

#if defined(CONFIG_FPU_SHARING)
	 /* Preserve a0 across following call. s0 is not yet restored. */
	mv s0, a0
	call z_riscv_fpu_thread_context_switch
	mv a0, s0
#endif

#if defined(CONFIG_RISCV_MMU) && defined(CONFIG_MEM_DOMAIN_ISOLATED_STACKS) && \
	defined(CONFIG_USERSPACE)
	/*
	 * Update PTE_USER on stack pages: remove from outgoing thread,
	 * grant to incoming thread.  a0 = new thread, a1 = old thread.
	 */
	mv s0, a0
	mv s1, a1
	mv a0, a1		/* old_thread = first arg */
	mv a1, s0		/* new_thread = second arg */
	call z_riscv_mmu_switch_stack_perms
	mv a0, s0
	mv a1, s1
#endif

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/* Kernel mode has priority over user space for PMP usage. */
	mv s0, a0
	call z_riscv_pmp_kernelmode_enable
	mv a0, s0
#elif defined(CONFIG_USERSPACE) && !defined(CONFIG_RISCV_MMU)
	/*
	 * When kernel mode dynamic configuration is not enabled, we need to
	 * configure the PMP only at context switch time as the PMP is not
	 * in effect while in m-mode. (it is done on every exception return
	 * otherwise).
	 */
	lh t0, _thread_offset_to_user_options(a0)
	andi t0, t0, K_USER
	beqz t0, not_user_task
	mv s0, a0
	call z_riscv_pmp_usermode_enable
	mv a0, s0
not_user_task:
#endif

#if CONFIG_INSTRUMENT_THREAD_SWITCHING
	mv s0, a0
	call z_thread_mark_switched_in
	mv a0, s0
#endif

	/* Restore the new thread's callee-saved registers */
	DO_CALLEE_SAVED(lr, a0)

	/* Return to arch_switch() or _irq_wrapper() */
	ret
