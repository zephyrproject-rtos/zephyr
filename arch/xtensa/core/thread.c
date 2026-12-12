/*
 * Copyright (c) 2017, 2023 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <kernel_internal.h>

#include <xtensa_asm2_context.h>
#include <xtensa_internal.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

#ifdef CONFIG_XTENSA_CP_SHARING
BUILD_ASSERT(XTENSA_CP_MASK != 0, "No coprocessor is selected for sharing");
BUILD_ASSERT((XCHAL_CP_MASK & XTENSA_CP_MASK) == XTENSA_CP_MASK,
	     "A shared coprocessor is not a coprocessor of this core");
#endif

#ifdef CONFIG_XTENSA_HIFI_SHARING
BUILD_ASSERT(XCHAL_CP_ID_AUDIOENGINELX == 1, "The HiFi coprocessor is not coprocessor 1");
#endif

#ifdef CONFIG_USERSPACE

#ifdef CONFIG_THREAD_LOCAL_STORAGE
/*
 * Per-thread (TLS) variable indicating whether execution is in user mode.
 */
Z_THREAD_LOCAL uint32_t is_user_mode;
#endif

#endif /* CONFIG_USERSPACE */

#if defined(CONFIG_XTENSA_LIBC)
#include <sys/reent.h>
#if !defined(CONFIG_XTENSA_LIBC_DYNAMIC_REENT)
extern struct _reent *_reent_ptr;
#endif
#endif

/**
 * @brief Build the initial context frame of a new thread.
 *
 * Initializes a stack area such that it can be "restored" later and
 * begin running with the specified function and three arguments.  The
 * entry function takes three arguments to match the signature of
 * Zephyr's k_thread_entry_t.  Thread will start with EXCM clear and
 * INTLEVEL set to zero (i.e. it's a user thread, we don't start with
 * anything masked, so don't assume that!).
 *
 * @param thread Thread being created.
 * @param stack_top Initial top of the thread stack.
 * @param entry Thread entry function.
 * @param arg1 First argument to @p entry.
 * @param arg2 Second argument to @p entry.
 * @param arg3 Third argument to @p entry.
 *
 * @return Switch handle of the new thread.
 */
static void *init_stack(struct k_thread *thread, int *stack_top,
			void (*entry)(void *, void *, void *),
			void *arg1, void *arg2, void *arg3)
{
	void *ret;
	_xtensa_irq_stack_frame_a11_t *frame;
#ifdef CONFIG_USERSPACE
	thread->arch.psp = NULL;
#endif

	/* Not-a-cpu ID Ensures that the first time this is run, the
	 * stack will be invalidated.  That covers the edge case of
	 * restarting a thread on a stack that had previously been run
	 * on one CPU, but then initialized on this one, and
	 * potentially run THERE and not HERE.
	 */
	thread->arch.last_cpu = -1;

	/* We cheat and shave 16 bytes off, the top four words are the
	 * A0-A3 spill area for the caller of the entry function,
	 * which doesn't exist.  It will never be touched, so we
	 * arrange to enter the function with a CALLINC of 1 and a
	 * stack pointer 16 bytes above the top, so its ENTRY at the
	 * start will decrement the stack pointer by 16.
	 */
	const int bsasz = sizeof(*frame) - 16;

	frame = (void *)(((char *) stack_top) - bsasz);

	(void)memset(frame, 0, bsasz);

#ifdef CONFIG_USERSPACE
	/* _restore_context uses this instead of frame->bsa.ps to
	 * restore PS value.
	 */
	thread->arch.return_ps = PS_WOE | PS_UM | PS_CALLINC(1);

	if (k_thread_is_user_thread(thread)) {
		frame->bsa.pc = (uintptr_t)arch_user_mode_enter;
	} else {
		frame->bsa.pc = (uintptr_t)z_thread_entry;
	}
#else
	frame->bsa.ps = PS_WOE | PS_UM | PS_CALLINC(1);
	frame->bsa.pc = (uintptr_t)z_thread_entry;
#endif

#if XCHAL_HAVE_THREADPTR
#ifdef CONFIG_THREAD_LOCAL_STORAGE
	frame->bsa.threadptr = thread->tls;
#elif CONFIG_USERSPACE
	frame->bsa.threadptr = (uintptr_t)(k_thread_is_user_thread(thread) ? thread : NULL);
#endif
#endif

	/* Arguments to z_thread_entry().  Remember these start at A6,
	 * which will be rotated into A2 by the ENTRY instruction that
	 * begins the C function.  And A4-A7 and A8-A11 are optional
	 * quads that live below the BSA!
	 */
	frame->a7 = (uintptr_t)arg1;  /* a7 */
	frame->a6 = (uintptr_t)entry; /* a6 */
	frame->a5 = 0;                /* a5 */
	frame->a4 = 0;                /* a4 */

	frame->a11 = 0;                /* a11 */
	frame->a10 = 0;                /* a10 */
	frame->a9  = (uintptr_t)arg3;  /* a9 */
	frame->a8  = (uintptr_t)arg2;  /* a8 */

	/* Finally push the BSA pointer and return the stack pointer
	 * as the handle
	 */
	frame->ptr_to_bsa = (void *)&frame->bsa;
	ret = &frame->ptr_to_bsa;

	return ret;
}

void arch_new_thread(struct k_thread *thread, k_thread_stack_t *stack,
		     char *stack_ptr, k_thread_entry_t entry,
		     void *p1, void *p2, void *p3)
{
	thread->switch_handle = init_stack(thread, (int *)stack_ptr, entry,
					   p1, p2, p3);

#if defined(CONFIG_USERSPACE) && defined(CONFIG_XTENSA_MMU)
	/*
	 * Start with no page tables. arch_mem_domain_thread_add() uses a
	 * non-NULL arch.ptables to detect that the thread is migrating from a
	 * previous memory domain and reset its stack there. For a brand new
	 * thread - in particular a dynamically allocated one (k_object_alloc()),
	 * whose backing memory is not zeroed - this field would otherwise hold
	 * garbage and the "migration" would walk a bogus page table.
	 */
	thread->arch.ptables = NULL;
#endif

#if defined(CONFIG_USERSPACE) && defined(CONFIG_XTENSA_MPU)
	/*
	 * Start with no MPU map, for the same reason as arch.ptables above:
	 * arch_mem_domain_thread_add() takes a non-NULL arch.mpu_map to mean
	 * the thread is migrating from a previous memory domain, and edits
	 * that map to take the thread's stack back out of it. A stale pointer
	 * left in a dynamically allocated thread object would make it edit
	 * whatever the pointer happens to reference.
	 */
	thread->arch.mpu_map = NULL;
#endif

#ifdef CONFIG_XTENSA_LAZY_CP_SHARING
#ifdef CONFIG_XTENSA_CP1_SHARING
	memset(thread->arch.cp1_regs, 0, sizeof(thread->arch.cp1_regs));
#endif
#ifdef CONFIG_XTENSA_CP2_SHARING
	memset(thread->arch.cp2_regs, 0, sizeof(thread->arch.cp2_regs));
#endif
#ifdef CONFIG_XTENSA_CP3_SHARING
	memset(thread->arch.cp3_regs, 0, sizeof(thread->arch.cp3_regs));
#endif
#ifdef CONFIG_XTENSA_CP4_SHARING
	memset(thread->arch.cp4_regs, 0, sizeof(thread->arch.cp4_regs));
#endif
#ifdef CONFIG_XTENSA_CP5_SHARING
	memset(thread->arch.cp5_regs, 0, sizeof(thread->arch.cp5_regs));
#endif
#ifdef CONFIG_XTENSA_CP6_SHARING
	memset(thread->arch.cp6_regs, 0, sizeof(thread->arch.cp6_regs));
#endif
#ifdef CONFIG_XTENSA_CP7_SHARING
	memset(thread->arch.cp7_regs, 0, sizeof(thread->arch.cp7_regs));
#endif
#endif /* CONFIG_XTENSA_LAZY_CP_SHARING */

#ifdef CONFIG_KERNEL_COHERENCE
	__ASSERT_NO_MSG((((size_t)stack) % XCHAL_DCACHE_LINESIZE) == 0);

	/* Here, we need to commit the changes made thus far in the stack,
	 * so that if the thread starts on another CPU, it will have
	 * current data. Also, we need to invalidate the cache on this CPU
	 * or else it would contain stale data when the thread comes back
	 * to this CPU to run.
	 *
	 * Note that the incoming stack_ptr points to an already modified
	 * stack where the kernel thread setup routine has already put
	 * data above it. So we need to add back the delta to include
	 * all modified data.
	 */
	size_t flush_sz = (size_t)stack_ptr - (size_t)stack;

	flush_sz += (size_t)thread->stack_info.delta;
	flush_sz = ROUND_UP(flush_sz, XCHAL_DCACHE_LINESIZE);

	sys_cache_data_flush_and_invd_range(stack, flush_sz);
#endif
#if defined(CONFIG_XTENSA_LIBC)
	_init_reent(&thread->arch.reent);
#endif
}

#if defined(CONFIG_FPU) && defined(CONFIG_FPU_SHARING)
int arch_float_disable(struct k_thread *thread)
{
	ARG_UNUSED(thread);
	/* xtensa always has FPU enabled so cannot be disabled */
	return -ENOTSUP;
}

int arch_float_enable(struct k_thread *thread, unsigned int options)
{
	ARG_UNUSED(thread);
	ARG_UNUSED(options);
	/* xtensa always has FPU enabled so nothing to do here */
	return 0;
}
#endif /* CONFIG_FPU && CONFIG_FPU_SHARING */


#if defined(CONFIG_XTENSA_LAZY_CP_SHARING)
/**
 * @brief Drop shared coprocessor ownership of a thread.
 *
 * Clears each shared coprocessor owner that is @p thread, on every CPU: the
 * thread can still own a coprocessor on a CPU it has since left.
 *
 * @param thread Thread giving up the shared coprocessors.
 */
void xtensa_cp_disown(struct k_thread *thread)
{
	for (unsigned int i = 0U; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		for (unsigned int cp = 1U; cp <= XTENSA_CP_MAX; cp++) {
			if ((XTENSA_CP_MASK & BIT(cp)) == 0U) {
				continue;
			}

			(void)atomic_ptr_cas(&_kernel.cpus[i].arch.cp_owner[cp - 1U], thread, NULL);
		}
	}
}
#endif

int arch_coprocessors_disable(struct k_thread *thread)
{
	bool enotsup = true;

#if defined(CONFIG_FPU) && defined(CONFIG_FPU_SHARING)
	arch_float_disable(thread);
	enotsup = false;
#endif

#if defined(CONFIG_XTENSA_LAZY_CP_SHARING)
	xtensa_cp_disown(thread);

	/*
	 * This routine is only called when aborting a thread and we
	 * deliberately do not disable the coprocessors here.
	 * 1. Such disabling can only be done for the current CPU, and we do
	 *    not have control over which CPU the thread is running on.
	 * 2. If the thread (being deleted) is a currently executing thread,
	 *    there will be a context switch to another thread and that CPU
	 *    will automatically disable the coprocessors upon the switch.
	 */
	enotsup = false;
#endif
	return enotsup ? -ENOTSUP : 0;
}

#ifdef CONFIG_USERSPACE
FUNC_NORETURN void arch_user_mode_enter(k_thread_entry_t user_entry,
					void *p1, void *p2, void *p3)
{
	struct k_thread *current = _current;
	size_t stack_end;

	struct xtensa_thread_stack_header *header =
		(struct xtensa_thread_stack_header *)current->stack_obj;

	current->arch.psp = header->privilege_stack +
		sizeof(header->privilege_stack);

#ifdef CONFIG_INIT_STACKS
	/* setup_thread_stack() does not initialize the architecture specific
	 * privileged stack. So we need to do it manually here as this function
	 * is called by arch_new_thread() via z_setup_new_thread() after
	 * setup_thread_stack() but before thread starts running.
	 *
	 * Note that only user threads have privileged stacks and kernel
	 * only threads do not.
	 */
	(void)memset(&header->privilege_stack[0], 0xaa, sizeof(header->privilege_stack));

#endif

#ifdef CONFIG_KERNEL_COHERENCE
	sys_cache_data_flush_and_invd_range(&header->privilege_stack[0],
					    sizeof(header->privilege_stack));
#endif

	/* Transition will reset stack pointer to initial, discarding
	 * any old context since this is a one-way operation
	 */
	stack_end = Z_STACK_PTR_ALIGN(current->stack_info.start +
				      current->stack_info.size -
				      current->stack_info.delta);

	xtensa_userspace_enter(user_entry, p1, p2, p3,
			       stack_end, current->stack_info.start);

	CODE_UNREACHABLE;
}

int arch_thread_priv_stack_space_get(const struct k_thread *thread, size_t *stack_size,
				     size_t *unused_ptr)
{
	if (!IS_ENABLED(CONFIG_INIT_STACKS) || !IS_ENABLED(CONFIG_THREAD_STACK_INFO)) {
		/*
		 * This is needed to ensure that the call to z_stack_space_get() below is properly
		 * dead-stripped when linking using LLVM / lld. For more info, please see issue
		 * #98491.
		 */
		return -EINVAL;
	}

	struct xtensa_thread_stack_header *hdr_stack_obj;

	if (!k_thread_is_user_thread(thread)) {
		return -EINVAL;
	}

	hdr_stack_obj = (struct xtensa_thread_stack_header *)thread->stack_obj;

	return z_stack_space_get(&hdr_stack_obj->privilege_stack[0],
				 sizeof(hdr_stack_obj->privilege_stack),
				 unused_ptr);
}
#endif /* CONFIG_USERSPACE */
