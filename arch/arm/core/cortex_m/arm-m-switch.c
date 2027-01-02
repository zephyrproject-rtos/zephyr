/*
 * Copyright 2025 The ChromiumOS Authors
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <zephyr/sys/util.h>
#include <ksched.h>
#include <kernel_internal.h>

/* The basic exception frame, pushed by the hardware on exception entry */
struct hw_frame_base {
	uint32_t r0, r1, r2, r3;
	uint32_t r12;
	uint32_t lr;
	uint32_t pc;
	uint32_t apsr;
};

/* A suspended thread: r4-r11 stored right below the exception frame
 * of the SVC or PendSV that switched it out.  The switch handle
 * points to r4.
 */
struct switch_frame {
	uint32_t r4, r5, r6, r7, r8, r9, r10, r11;
	struct hw_frame_base hw;
};

/* Stack space a switch uses below the exception frame.  On Baseline,
 * the SVC of arm_m_resume_by_svc() stacks its frame below the switch
 * handle.
 */
uint32_t arm_m_switch_stack_buffer =
	sizeof(struct switch_frame) - sizeof(struct hw_frame_base) +
	(IS_ENABLED(CONFIG_FPU_SHARING) ? 16 * sizeof(uint32_t) : 0) +
	(IS_ENABLED(CONFIG_ARMV6_M_ARMV8_M_BASELINE) ? sizeof(struct hw_frame_base) : 0);

#ifdef ARM_M_SWITCH_OUT_RECORD
struct k_thread *arm_m_switch_out;
#endif

#if defined(CONFIG_USERSPACE) || defined(CONFIG_BUILTIN_STACK_GUARD) ||                           \
	(defined(CONFIG_MPU_STACK_GUARD) && defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE))
/* Called by PendSV when the stack of the outgoing thread can't hold the
 * registers PendSV stores below the exception frame.  PendSV doesn't
 * store them, as it does so with privileged stores, and the thread is
 * aborted.
 */
void arm_m_switch_stack_fail(const struct hw_frame_base *frame, uint32_t exc_return)
{
	struct arch_esf esf = {0};

	memcpy(&esf.basic, frame, sizeof(esf.basic));
#if defined(CONFIG_EXTRA_EXCEPTION_INFO)
	esf.extra_info.exc_return = exc_return;
#else
	ARG_UNUSED(exc_return);
#endif
	z_arm_fatal_error(K_ERR_STACK_CHK_FAIL, &esf);
}
#endif

void *arm_m_new_stack(char *base, uint32_t sz, void *entry, void *arg0, void *arg1, void *arg2,
		      void *arg3)
{
	struct switch_frame *f;
	uint32_t baddr;

	baddr = ((uint32_t)base + 7) & ~7;
	sz = ((uint32_t)(base + sz) - baddr) & ~7;

	if (sz < sizeof(*f)) {
		return NULL;
	}

	/* The frame is restored by exception return, which takes the
	 * PC without the thumb bit and the thumb state from xPSR.
	 */
	f = (void *)(baddr + sz - sizeof(*f));
	f->hw.r0 = (uint32_t)arg0;
	f->hw.r1 = (uint32_t)arg1;
	f->hw.r2 = (uint32_t)arg2;
	f->hw.r3 = (uint32_t)arg3;
	f->hw.pc = (uint32_t)entry & ~1U;
	f->hw.apsr = 0x01000000;

	/* Bit 0 tells arch_switch() to resume the frame by exception
	 * return, which loads r0-r3
	 */
	return (void *)((uintptr_t)f | 1);
}

#if defined(CONFIG_USERSPACE) || defined(CONFIG_MPU_STACK_GUARD) ||                               \
	defined(CONFIG_THREAD_LOCAL_STORAGE) || defined(CONFIG_BUILTIN_STACK_GUARD) ||             \
	defined(CONFIG_INSTRUMENT_THREAD_SWITCHING)
/* Called by the SVC and PendSV switch code once _current is the
 * incoming thread and PSP points to its stack.
 */
void arm_m_switch_hook(void)
{
#ifdef ARM_M_SWITCH_OUT_RECORD
	arm_m_switch_out = NULL;
#endif

#ifdef CONFIG_USERSPACE
	CONTROL_Type control;

	control.w = __get_CONTROL();
	control.b.nPRIV = _current->arch.mode & 1;
	__set_CONTROL(control.w);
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
	z_thread_mark_switched_in();
#endif
}
#endif
