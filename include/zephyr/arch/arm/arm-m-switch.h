/* Copyright 2025 The ChromiumOS Authors
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Cortex-M context-switch support helpers
 *
 * With `CONFIG_USE_SWITCH`, a suspended thread is an exception frame
 * with r4-r11 stored right below it.  arch_switch() saves the outgoing
 * thread that way in thread mode, and an interrupt that readies another
 * thread pends PendSV, which saves it from the frame the hardware pushed.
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

/* EXC_RETURN byte of a thread saved with a basic frame */
#define ARM_M_EXC_RETURN_BASIC (IS_ENABLED(CONFIG_ARM_NONSECURE_FIRMWARE) ? 0xBCU : 0xFDU)

/* Records the EXC_RETURN byte of the frame arch_switch() saves the
 * outgoing thread with.
 */
static ALWAYS_INLINE void arm_m_switch_save_exc_return(void **switched_from, uint8_t exc_return)
{
#if defined(CONFIG_USE_SWITCH) && defined(CONFIG_ARM_STORE_EXC_RETURN)
	CONTAINER_OF(switched_from, struct k_thread, switch_handle)->arch.mode_exc_return =
		exc_return;
#else
	ARG_UNUSED(switched_from);
	ARG_UNUSED(exc_return);
#endif
}

#if defined(CONFIG_USE_SWITCH) &&                                                                  \
	(defined(CONFIG_MPU_STACK_GUARD) || defined(CONFIG_BUILTIN_STACK_GUARD))
#define ARM_M_SWITCH_OUT_RECORD
/* The thread arch_switch() saves on its own stack, set before the save
 * and cleared by arm_m_switch_hook() or arm_m_switch_finish() before
 * they set the stack guard of the incoming thread.  _current is already
 * the incoming thread then, so z_arm_fault() uses this one for a fault
 * taken from thread mode.
 */
extern struct k_thread *arm_m_switch_out;

/* When the SVC frame overflows the stack, the SVC handler runs on a
 * frame that was not stacked: before the fault handler on ARMv7-M,
 * after it on ARMv8-M.  This store to the lowest word of that frame
 * faults in thread mode instead.
 */
#define ARM_M_SWITCH_SVC_PROBE \
	"str r1, [sp, #-32]!\n\t" \
	"add sp, #32\n\t"
#else
#define ARM_M_SWITCH_SVC_PROBE ""
#endif

#if defined(CONFIG_USE_SWITCH) && defined(CONFIG_MULTITHREADING) &&                               \
	defined(CONFIG_MPU_STACK_GUARD) && defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
#define ARM_M_PENDSV_SAVE_GUARD
/* The stores of PendSV below the exception frame of the thread it
 * saves, from arm_m_pendsv_save up to arm_m_pendsv_save_end.  When the
 * MPU stack guard of that thread catches one, z_arm_fault() resumes
 * PendSV at arm_m_pendsv_save_fail, which aborts the thread instead.
 */
extern const char arm_m_pendsv_save[];
extern const char arm_m_pendsv_save_end[];
extern const char arm_m_pendsv_save_fail[];
#endif

/* Run by the incoming thread, on its own stack, at the end of
 * arch_switch().  resumed is NULL when arch_switch() restored the
 * thread.  It is the nonzero r0 of the thread's frame when PendSV
 * resumed the thread, after arm_m_switch_hook() set it up.
 */
static ALWAYS_INLINE void arm_m_switch_finish(void *resumed)
{
	if (resumed != NULL) {
		return;
	}

#ifdef ARM_M_SWITCH_OUT_RECORD
	arm_m_switch_out = NULL;
#endif

#ifdef CONFIG_ARM_PAC_PER_THREAD
	/* Before any PAC check, as this thread signed with its own key */
	__set_PAC_KEY_P((uint32_t *)&_current->arch.pac_keys);
#ifdef CONFIG_USERSPACE
	__set_PAC_KEY_U((uint32_t *)&_current->arch.pac_keys);
#endif
#endif

#if defined(CONFIG_USERSPACE) || defined(CONFIG_MPU_STACK_GUARD)
	z_arm_configure_dynamic_mpu_regions(_current);
#endif

#ifdef CONFIG_THREAD_LOCAL_STORAGE
	z_arm_tls_ptr = _current->tls;
#endif

#ifdef CONFIG_BUILTIN_STACK_GUARD
	extern void configure_builtin_stack_guard(struct k_thread *thread);

	configure_builtin_stack_guard(_current);
#endif

#ifdef CONFIG_INSTRUMENT_THREAD_SWITCHING
	extern void z_thread_mark_switched_in(void);

	z_thread_mark_switched_in();
#endif
}

/**
 * @brief Core Cortex-M context switch routine.
 *
 * Switches to the thread suspended at @p switch_to and stores the
 * switch handle of the current thread in @p switched_from.
 *
 * The outgoing thread is saved here in thread mode, with interrupts
 * locked, as r4-r11 below an exception frame that resumes it right
 * after the switch.  A thread saved this way is also restored here, and
 * set up by arm_m_switch_finish() on its own stack, so the stack guard
 * of the outgoing thread covers the save.  A thread saved by PendSV, or
 * a new thread, has bit 0 of its switch handle set and needs an
 * exception return, which an SVC does.  The r0 slot of the saved frame
 * is nonzero, and arch_switch() restores a thread with r0 = 0, which
 * tells arm_m_switch_finish() which way the thread was resumed.
 *
 * @param switch_to     Switch handle for the next thread.
 * @param switched_from Storage location to write the outgoing switch handle.
 */
#ifdef CONFIG_ARMV6_M_ARMV8_M_BASELINE
/* Baseline has no BASEPRI, and an SVC taken with PRIMASK set escalates
 * to HardFault, so arm_m_resume_by_svc() unlocks interrupts before its
 * SVC.
 */
static ALWAYS_INLINE void arm_m_switch(void *switch_to, void **switched_from)
{
	arm_m_switch_save_exc_return(switched_from, ARM_M_EXC_RETURN_BASIC);

	register void *r0 __asm__("r0") = switch_to;
	register void **r1 __asm__("r1") = switched_from;

	__asm__ volatile(".syntax unified;"
			 "sub sp, #32;" /* exception frame */
			 "str r1, [sp];" /* r0: nonzero */
			 "ldr r2, 5f;"
			 "str r2, [sp, #24];" /* PC */
			 "movs r2, #1;"
			 "lsls r2, r2, #24;"
			 "str r2, [sp, #28];" /* xPSR: thumb bit */
			 "mov r2, r10;"
			 "mov r3, r11;"
			 "push {r2, r3};"
			 "mov r2, r8;"
			 "mov r3, r9;"
			 "push {r2, r3};"
			 "push {r4-r7};"
			 "mov r2, sp;"
			 "str r2, [r1];"
			 "movs r2, #1;"
			 "tst r0, r2;"
			 "bne 4f;"
#ifdef CONFIG_BUILTIN_STACK_GUARD
			 /* The incoming stack may be below the current limit */
			 "movs r2, #0;"
			 "msr PSPLIM, r2;"
#endif
			 "mov sp, r0;"
			 "pop {r4-r7};"
			 "pop {r2, r3};"
			 "mov r8, r2;"
			 "mov r9, r3;"
			 "pop {r2, r3};"
			 "mov r10, r2;"
			 "mov r11, r3;"
			 "ldr r2, [sp, #24];"
			 "adds r2, #1;" /* thumb bit for BX */
			 "add sp, #32;"
			 "movs r0, #0;"
			 "bx r2;"
			 "4:"
			 "bl arm_m_resume_by_svc;"
			 ".align 2;"
			 "5: .word 3f;"
			 "3:"
			 : "+r"(r0), "+r"(r1)
			 :
			 : "r2", "r3", "r12", "lr", "memory", "cc");

	arm_m_switch_finish(r0);
}
#elif defined(CONFIG_FPU_SHARING)
/* A thread with an FP context (CONTROL.FPCA set) is saved with an
 * extended frame holding s0-s15, FPSCR, and VPR with MVE, plus s16-s31
 * below r4-r11, as PendSV does.  s0-s15 are saved although caller-saved
 * for a C call: a system call is an SVC instruction whose clobbers don't
 * include them, so user code may hold values there across it.  The
 * EXC_RETURN byte of the thread records which frame it has.
 */
/* EXC_RETURN.FType: clear for a frame with FP state */
#define ARM_M_EXC_RETURN_FTYPE 0x10U

/* xPSR of the extended frame.  In Secure state, the exception return
 * loads CONTROL_S.SFPA from bit 20, and the first FP instruction with
 * SFPA clear resets FPSCR from FPDSCR_S.
 */
#if defined(CONFIG_ARMV8_M_SE) && !defined(CONFIG_ARM_NONSECURE_FIRMWARE)
#define ARM_M_XPSR_FP 0x01100000U
#else
#define ARM_M_XPSR_FP 0x01000000U
#endif

/* Clears s0-s31, FPSCR and CONTROL.FPCA, using register r */
#define ARM_M_SWITCH_FP_CLEAR(r) \
	"mov " r ", #0\n\t" \
	"vmov s0, s1, " r ", " r "\n\t" \
	"vmov s2, s3, " r ", " r "\n\t" \
	"vmov s4, s5, " r ", " r "\n\t" \
	"vmov s6, s7, " r ", " r "\n\t" \
	"vmov s8, s9, " r ", " r "\n\t" \
	"vmov s10, s11, " r ", " r "\n\t" \
	"vmov s12, s13, " r ", " r "\n\t" \
	"vmov s14, s15, " r ", " r "\n\t" \
	"vmov s16, s17, " r ", " r "\n\t" \
	"vmov s18, s19, " r ", " r "\n\t" \
	"vmov s20, s21, " r ", " r "\n\t" \
	"vmov s22, s23, " r ", " r "\n\t" \
	"vmov s24, s25, " r ", " r "\n\t" \
	"vmov s26, s27, " r ", " r "\n\t" \
	"vmov s28, s29, " r ", " r "\n\t" \
	"vmov s30, s31, " r ", " r "\n\t" \
	"vmsr fpscr, " r "\n\t" \
	"mrs " r ", control\n\t" \
	"bic " r ", " r ", #4\n\t" \
	"msr control, " r "\n\t"

static ALWAYS_INLINE void arm_m_switch(void *switch_to, void **switched_from)
{
	uint32_t out_fp = __get_CONTROL() & CONTROL_FPCA_Msk;
	uint32_t in_fp = (_current->arch.mode_exc_return & ARM_M_EXC_RETURN_FTYPE) == 0U;

	arm_m_switch_save_exc_return(switched_from,
				     (out_fp != 0U)
					     ? (ARM_M_EXC_RETURN_BASIC & ~ARM_M_EXC_RETURN_FTYPE)
					     : ARM_M_EXC_RETURN_BASIC);

	register void *r0 __asm__("r0") = switch_to;
	register void **r1 __asm__("r1") = switched_from;
	register uint32_t r2 __asm__("r2") = out_fp;
	register uint32_t r3 __asm__("r3") = in_fp;

	/* With interrupts locked through BASEPRI, the SVC is still taken */
	__asm__ volatile("cbz r2, 1f\n\t"
			 "sub sp, #104\n\t" /* extended exception frame */
			 "vmrs r12, fpscr\n\t"
			 "str r12, [sp, #96]\n\t"
#ifdef CONFIG_ARMV8_1_M_MVEI
			 "vmrs r12, p0\n\t"
			 "str r12, [sp, #100]\n\t"
#endif
			 "add r12, sp, #32\n\t"
			 "vstmia r12, {s0-s15}\n\t"
			 "mov r12, %[xpsr_fp]\n\t"
			 "b 2f\n"
			 "1:\n\t"
			 "sub sp, #32\n\t" /* basic exception frame */
			 "mov r12, #0x01000000\n" /* xPSR: thumb bit */
			 "2:\n\t"
			 "str r12, [sp, #28]\n\t"
			 "str r1, [sp]\n\t" /* r0: nonzero */
			 "adr r12, 3f\n\t"
			 "str r12, [sp, #24]\n\t" /* PC */
			 "push {r4-r11}\n\t"
			 "cbz r2, 5f\n\t"
			 "vpush {s16-s31}\n"
			 "5:\n\t"
			 "str sp, [r1]\n\t"
			 "tst r0, #1\n\t"
			 "bne 4f\n\t"
#ifdef CONFIG_BUILTIN_STACK_GUARD
			 /* The incoming stack may be below the current limit */
			 "movs r1, #0\n\t"
			 "msr psplim, r1\n\t"
#endif
			 "mov sp, r0\n\t"
			 "cbz r3, 6f\n\t"
			 "vpop {s16-s31}\n"
			 "6:\n\t"
			 "pop {r4-r11}\n\t"
			 "ldr r12, [sp, #24]\n\t"
			 "cbz r3, 7f\n\t"
			 "add r1, sp, #32\n\t"
			 "vldmia r1, {s0-s15}\n\t"
			 "ldr r1, [sp, #96]\n\t"
			 "vmsr fpscr, r1\n\t"
#ifdef CONFIG_ARMV8_1_M_MVEI
			 "ldr r1, [sp, #100]\n\t"
			 "vmsr p0, r1\n\t"
#endif
			 "add sp, #104\n\t"
			 "b 8f\n"
			 "7:\n\t"
			 "add sp, #32\n\t"
			 /* No FP context comes in: drop the outgoing one, saved
			  * above.  The incoming thread executed no FP instruction
			  * since it was saved, so it has no values in s0-s31.
			  */
			 "cbz r2, 8f\n\t"
			 ARM_M_SWITCH_FP_CLEAR("r1")
			 "8:\n\t"
			 "orr r12, r12, #1\n\t" /* thumb bit for BX */
			 "movs r0, #0\n\t"
			 "bx r12\n"
			 "4:\n\t"
			 /* The SVC resumes the incoming thread: drop the outgoing
			  * FP context, saved above, so the SVC stacks no FP state
			  */
			 "cbz r2, 10f\n\t"
			 ARM_M_SWITCH_FP_CLEAR("r12")
			 "isb\n"
			 "10:\n\t"
			 ARM_M_SWITCH_SVC_PROBE
			 "svc %[id]\n"
			 "3:\n\t"
			 IF_ENABLED(CONFIG_ARM_BTI, ("bti\n"))
			 : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
			 : [id] "i"(_SVC_CALL_CONTEXT_SWITCH), [xpsr_fp] "i"(ARM_M_XPSR_FP)
			 : "r12", "lr", "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8",
			   "s9", "s10", "s11", "s12", "s13", "s14", "s15", "memory", "cc");

	arm_m_switch_finish(r0);
}
#else
static ALWAYS_INLINE void arm_m_switch(void *switch_to, void **switched_from)
{
	arm_m_switch_save_exc_return(switched_from, ARM_M_EXC_RETURN_BASIC);

	register void *r0 __asm__("r0") = switch_to;
	register void **r1 __asm__("r1") = switched_from;

	/* With interrupts locked through BASEPRI, the SVC is still taken */
	__asm__ volatile("sub sp, #32\n\t" /* exception frame */
			 "str r1, [sp]\n\t" /* r0: nonzero */
			 "adr r2, 3f\n\t"
			 "str r2, [sp, #24]\n\t" /* PC */
			 "mov r2, #0x01000000\n\t"
			 "str r2, [sp, #28]\n\t" /* xPSR: thumb bit */
			 "push {r4-r11}\n\t"
			 "str sp, [r1]\n\t"
			 "tst r0, #1\n\t"
			 "bne 4f\n\t"
#ifdef CONFIG_BUILTIN_STACK_GUARD
			 /* The incoming stack may be below the current limit */
			 "movs r2, #0\n\t"
			 "msr psplim, r2\n\t"
#endif
			 "mov sp, r0\n\t"
			 "pop {r4-r11}\n\t"
			 "ldr r2, [sp, #24]\n\t"
			 "add sp, #32\n\t"
			 "orr r2, r2, #1\n\t" /* thumb bit for BX */
			 "movs r0, #0\n\t"
			 "bx r2\n"
			 "4:\n\t"
			 ARM_M_SWITCH_SVC_PROBE
			 "svc %[id]\n"
			 "3:\n\t"
			 IF_ENABLED(CONFIG_ARM_BTI, ("bti\n"))
			 : "+r"(r0), "+r"(r1)
			 : [id] "i"(_SVC_CALL_CONTEXT_SWITCH)
			 : "r2", "r3", "r12", "lr", "memory", "cc");

	arm_m_switch_finish(r0);
}
#endif

#ifdef CONFIG_USE_SWITCH
static ALWAYS_INLINE void arch_switch(void *switch_to, void **switched_from)
{
#ifdef ARM_M_SWITCH_OUT_RECORD
	arm_m_switch_out = CONTAINER_OF(switched_from, struct k_thread, switch_handle);
#endif
	arm_m_switch(switch_to, switched_from);
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_ARM_ARM_M_SWITCH_H_ */
