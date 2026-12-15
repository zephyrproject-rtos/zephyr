/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/hexagon/thread.h>
#include <kernel_internal.h>
#include <hexagon_hvx.h>

extern void z_hexagon_thread_start(void);

#ifdef CONFIG_USERSPACE
/**
 * Wrapper entry for K_USER threads. z_thread_entry calls this as
 * entry(p1, p2, p3), where args are unused.  We read the real entry
 * and parameters from the thread's arch struct (saved in
 * arch_new_thread) and drop into user mode.
 */
static void hexagon_user_thread_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct k_thread *thread = k_current_get();

	k_thread_user_mode_enter(thread->arch.user_entry,
				 thread->arch.user_p1,
				 thread->arch.user_p2,
				 thread->arch.user_p3);
}
#endif

void arch_new_thread(struct k_thread *thread, k_thread_stack_t *stack, char *stack_ptr,
		     k_thread_entry_t entry, void *p1, void *p2, void *p3)
{
	uintptr_t stack_end = ROUND_DOWN((uintptr_t)stack_ptr, ARCH_STACK_PTR_ALIGN);
	k_thread_entry_t thread_entry = entry;

#ifdef CONFIG_USERSPACE
	/*
	 * Reset unconditionally, not just under the K_USER branch below:
	 * struct k_thread objects are reused, and a stale priv_level/
	 * trap0_active from an earlier life would make z_hexagon_user_mode_sync()
	 * misreport this thread's mode.
	 */
	thread->arch.priv_level = 0;
	thread->arch.trap0_active = 0;
	thread->arch.stack_domain = NULL;

	if (k_thread_is_user_thread(thread)) {
		thread->arch.user_entry = entry;
		thread->arch.user_p1 = p1;
		thread->arch.user_p2 = p2;
		thread->arch.user_p3 = p3;
		thread_entry = hexagon_user_thread_entry;
	}
#endif

	/*
	 * The first z_hexagon_arch_switch() into this thread loads r16-r19
	 * and jumps to z_hexagon_thread_start. r30 = 0 ends backtraces.
	 */
	memset(&thread->callee_saved, 0, sizeof(thread->callee_saved));
	thread->callee_saved.r16 = (uint32_t)thread_entry;
	thread->callee_saved.r17 = (uint32_t)p1;
	thread->callee_saved.r18 = (uint32_t)p2;
	thread->callee_saved.r19 = (uint32_t)p3;
	thread->callee_saved.r29_sp = (uint32_t)stack_end;
	thread->callee_saved.r31_lr = (uint32_t)z_hexagon_thread_start;
#ifdef CONFIG_THREAD_LOCAL_STORAGE
	/* Set earlier by arch_tls_stack_setup() */
	thread->callee_saved.ugp = (uint32_t)thread->tls;
#endif
	thread->switch_handle = thread;

#ifdef CONFIG_HW_STACK_PROTECTION
	z_arch_stack_protection_setup(thread);
#endif

#ifdef CONFIG_HEXAGON_HVX
	thread->arch.hvx_ctx = -1;
	thread->arch.hvx_saved = false;
#endif
}

char *arch_k_thread_stack_buffer(k_thread_stack_t *stack)
{
	return (char *)stack;
}

int arch_coprocessors_disable(struct k_thread *thread)
{
#ifdef CONFIG_HEXAGON_HVX
	unsigned int key = arch_irq_lock();

	z_hexagon_hvx_thread_release(thread);
	arch_irq_unlock(key);

	return 0;
#else
	ARG_UNUSED(thread);
	return -ENOTSUP;
#endif
}
