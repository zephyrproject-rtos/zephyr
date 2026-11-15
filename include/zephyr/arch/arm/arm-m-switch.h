/* Copyright 2025 The ChromiumOS Authors
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Cortex-M context-switch support helpers
 *
 * With `CONFIG_USE_SWITCH`, every context switch happens in an
 * exception handler: arch_switch() is an SVC, and an interrupt that
 * readies another thread pends PendSV.  A suspended thread is its
 * exception frame with r4-r11 stored right below it, and is resumed
 * by exception return.
 */
#ifndef ZEPHYR_INCLUDE_ARCH_ARM_ARM_M_SWITCH_H_
#define ZEPHYR_INCLUDE_ARCH_ARM_ARM_M_SWITCH_H_

#include <stdint.h>
#include <cmsis_core.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/kernel/thread.h>
#include <zephyr/arch/arm/syscall.h>

/**
 * @brief Create an initial switch frame on a new thread's stack.
 *
 * The frame makes the thread start at @p entry with arguments
 * @p arg0 through @p arg3. The stack base and size are aligned to the
 * 8-byte requirement mandated by the ARM EABI.
 *
 * @param base   Start address of the stack buffer (lowest address).
 * @param sz     Size of the stack buffer in bytes.
 * @param entry  Entry point the thread should begin executing.
 * @param arg0   First argument passed to @p entry.
 * @param arg1   Second argument passed to @p entry.
 * @param arg2   Third argument passed to @p entry.
 * @param arg3   Fourth argument passed to @p entry.
 *
 * @return Switch handle to store in `struct k_thread::switch_handle`,
 *         or NULL if the stack is too small to hold the frame.
 */
void *arm_m_new_stack(char *base, uint32_t sz, void *entry, void *arg0, void *arg1, void *arg2,
		      void *arg3);

void z_arm_configure_dynamic_mpu_regions(struct k_thread *thread);

/** Thread-local storage pointer for the currently running thread. */
extern uintptr_t z_arm_tls_ptr;

/** Stack space a switch uses below the exception frame. */
extern uint32_t arm_m_switch_stack_buffer;

#ifdef CONFIG_USE_SWITCH
void z_check_stack_sentinel(void);

/* Pends PendSV when the scheduler picked a thread other than _current.
 * This is also how a thread aborted in an ISR or fault handler gets
 * switched out.
 */
static ALWAYS_INLINE void arm_m_exc_tail(void)
{
	if (_kernel.ready_q.cache != _kernel.cpus[0].current) {
		/* PENDSVSET is write-one-to-set, and writing zero to the
		 * other ICSR bits has no effect
		 */
		SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
	}

	if (IS_ENABLED(CONFIG_STACK_SENTINEL)) {
		z_check_stack_sentinel();
	}
}

/* arm_m_exc_tail() for the SVC handler */
void arm_m_svc_exit(void);
#endif

/**
 * @brief Core Cortex-M context switch routine.
 *
 * Switches to the thread suspended at @p switch_to and stores the
 * switch handle of the current thread in @p switched_from.
 *
 * @param switch_to     Switch handle for the next thread.
 * @param switched_from Storage location to write the outgoing switch handle.
 */
static ALWAYS_INLINE void arm_m_switch(void *switch_to, void **switched_from)
{
	/* The SVC handler suspends this thread in its exception frame,
	 * and the exception return that resumes it restores every
	 * register.  _current is already the incoming thread.
	 */
	register void *r0 __asm__("r0") = switch_to;
	register void **r1 __asm__("r1") = switched_from;

	__asm__ volatile("svc %[id]"
			 : "+r"(r0), "+r"(r1)
			 : [id] "i"(_SVC_CALL_CONTEXT_SWITCH)
			 : "memory");
}

#ifdef CONFIG_USE_SWITCH
static ALWAYS_INLINE void arch_switch(void *switch_to, void **switched_from)
{
	arm_m_switch(switch_to, switched_from);
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_ARM_ARM_M_SWITCH_H_ */
