/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon userspace support
 */

#include <zephyr/kernel.h>
#include <zephyr/arch/hexagon/arch.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/logging/log.h>
#include <kernel_internal.h>
#include <hexagon_mmu.h>
#include <hexagon_gdbstub.h>

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

#ifdef CONFIG_USERSPACE

/* Unused-stack fill byte that z_stack_space_get() counts */
#define STACK_FILL_BYTE 0xaa

/* Called from here, switch.S and event_handlers.S */
void z_hexagon_mem_domain_switch(void);

/*
 * A supervisor thread has no installed user map. Allow access to its
 * own stack, plus reads from global text/rodata.
 */
static bool hexagon_supervisor_buffer_ok(const struct k_thread *thread, uintptr_t start,
					 size_t size, int write)
{
	if (hexagon_range_within(start, size, thread->stack_info.start, thread->stack_info.size)) {
		return true;
	}

	if (write != 0) {
		return false;
	}

	if (hexagon_range_within(start, size, (uintptr_t)__rom_region_start,
				 (uintptr_t)__rom_region_end - (uintptr_t)__rom_region_start)) {
		return true;
	}

	return hexagon_range_within(
		start, size, (uintptr_t)__rodata_region_start,
		(uintptr_t)__rodata_region_end - (uintptr_t)__rodata_region_start);
}

/* Check against the translation HVM enforces on the caller in user mode */
int arch_buffer_validate(const void *addr, size_t size, int write)
{
	struct k_thread *thread = k_current_get();
	uint32_t need =
		HEXAGON_MMU_PERM_U | ((write != 0) ? HEXAGON_MMU_PERM_W : HEXAGON_MMU_PERM_R);
	uintptr_t start = (uintptr_t)addr;
	uintptr_t va;
	uintptr_t last;
	k_spinlock_key_t key;
	int ret = 0;

	if (size > (UINTPTR_MAX - start)) {
		return -EPERM;
	}
	/* Treat a zero-length request like a one-byte one: still confirm addr's page is mapped. */
	last = start + ((size != 0U) ? (size - 1U) : 0U);

	/*
	 * Only user-mode threads have a translation. trap0 re-enables
	 * interrupts, so hold the lock against partition add/remove.
	 */
	key = k_spin_lock(&z_mem_domain_lock);

	if (thread->arch.priv_level == 0 || thread->mem_domain_info.mem_domain == NULL) {
		ret = hexagon_supervisor_buffer_ok(thread, start, size, write) ? 0 : -EPERM;
		goto out;
	}

	va = start;
	while (true) {
		uintptr_t end;

		if ((hexagon_mmu_user_perms(thread, va, &end) & need) != need) {
			ret = -EPERM;
			break;
		}
		if ((end == 0U) || (last < end)) {
			break;
		}
		va = end;
	}

out:
	k_spin_unlock(&z_mem_domain_lock, key);
	return ret;
}

size_t arch_user_string_nlen(const char *s, size_t maxsize, int *err_arg)
{
	/*
	 * A zero-length request must never touch *s, matching
	 * strnlen(s, 0)'s contract of accepting an arbitrary pointer.
	 */
	if (maxsize == 0) {
		*err_arg = 0;
		return 0;
	}

	if (arch_buffer_validate(s, maxsize, 0)) {
		*err_arg = -1;
		return 0;
	}

	*err_arg = 0;
	return strnlen(s, maxsize);
}

/*
 * __naked comes from picolibc's sys/cdefs.h, so it silently disappears on
 * any other libc (e.g. CONFIG_MINIMAL_LIBC). Define it locally instead.
 */
#ifndef __naked
#define __naked __attribute__((naked))
#endif

/*
 * Guest register usage for vmrte:
 *   G0 = GELR (entry point)
 *   G1 = GSR (bit 31 = user mode, bit 30 = IE)
 *   G2 = GOSP (user stack pointer)
 *   G3 = GBADVA (0 for normal entry)
 */
static void __used __naked hexagon_user_thread_exit(void)
{
	/*
	 * User function returned -- call k_thread_abort(self) via explicit
	 * trap0 syscalls; a C wrapper's user-mode check could be optimized
	 * away. Syscall convention: r0 = arg/return value, r6 = syscall number.
	 *
	 * This runs in user mode, so ask the kernel for the current thread
	 * rather than reading _kernel directly.
	 */
	__asm__ volatile(
		/* syscall: r0 = k_sched_current_thread_query() */
		"r6 = #%[query_id]\n\t"
		"trap0(#0x1)\n\t"
		/* syscall: k_thread_abort(r0) */
		"r6 = #%[abort_id]\n\t"
		"trap0(#0x1)\n\t"
		/* should not return -- loop as backstop */
		"1: jump 1b\n\t"
		:
		: [query_id] "i"(K_SYSCALL_K_SCHED_CURRENT_THREAD_QUERY),
		  [abort_id] "i"(K_SYSCALL_K_THREAD_ABORT)
		:
	);
}

void arch_user_mode_enter(k_thread_entry_t user_entry, void *p1, void *p2, void *p3)
{
	/*
	 * Not k_current_get(): k_thread_user_mode_enter() just called
	 * arch_tls_stack_setup(), which zeroes z_tls_current along with the
	 * rest of .tbss, and ugp is not reloaded until the vmrte below.
	 */
	struct k_thread *thread = k_sched_current_thread_query();

	/*
	 * Events taken from user mode run on priv_stack, so the user stack
	 * never needs its reserved area. Hand it back to the stack buffer:
	 * the map rounds the stack to whole pages, so leaving it out of
	 * stack_info would not keep user mode out of it anyway.
	 */
	thread->stack_info.start -= K_THREAD_STACK_RESERVED;
	thread->stack_info.size += K_THREAD_STACK_RESERVED;

	/*
	 * stack_info.delta reserves the TLS block at the top of the stack
	 * buffer; without subtracting it, user_sp would land inside the TLS
	 * block arch_tls_stack_setup() just populated.
	 */
	uintptr_t user_sp = thread->stack_info.start + thread->stack_info.size -
			    thread->stack_info.delta;

	user_sp = ROUND_DOWN(user_sp, ARCH_STACK_PTR_ALIGN);

	__ASSERT(user_sp >= thread->stack_info.start,
		 "declared stack (%zu bytes) too small to hold TLS/headroom (%zu bytes)",
		 thread->stack_info.size, thread->stack_info.delta);

	/*
	 * GOSP needs its own per-thread stack, separate from both the
	 * current call frame (overwritten almost immediately) and a single
	 * shared address (a preempted thread can resume onto it mid-syscall,
	 * reproduced with test_syscall_switch_stress). priv_stack is a fixed
	 * CONFIG_PRIVILEGED_STACK_SIZE-byte array in the TCB, the same
	 * approach RISC-V/ARM/ARC/x86/xtensa use for their privileged
	 * stacks.
	 */
	uintptr_t kernel_sp = ROUND_DOWN((uintptr_t)thread->arch.priv_stack +
					 sizeof(thread->arch.priv_stack),
					 ARCH_STACK_PTR_ALIGN);

	/* Unused until the first event from user mode */
	if (IS_ENABLED(CONFIG_INIT_STACKS)) {
		(void)memset(thread->arch.priv_stack, STACK_FILL_BYTE,
			     sizeof(thread->arch.priv_stack));
	}

	/*
	 * Zero only the unused portion below the live C call chain, on this
	 * thread's own stack. Stop 8 bytes short of SP: memset() opens its
	 * own leaf frame there before writing anything.
	 */
	uintptr_t stack_ptr;

	__asm__ volatile("%0 = r29" : "=r"(stack_ptr));

	/*
	 * Guard against underflow for an unusually small stack combined
	 * with a deep call chain before this point; skip the clear instead
	 * of memset() past the stack buffer.
	 */
	if (stack_ptr > thread->stack_info.start + 8) {
		memset((void *)thread->stack_info.start, 0,
		       stack_ptr - 8 - thread->stack_info.start);
	}

	/*
	 * arch_tls_stack_setup() zeroed z_tls_current along with the rest
	 * of .tbss; ugp keeps pointing at this block, so restore it now for
	 * this thread's first syscall onward.
	 */
#ifdef CONFIG_CURRENT_THREAD_USE_TLS
	extern Z_THREAD_LOCAL k_tid_t z_tls_current;

	z_tls_current = thread;
#endif

	/*
	 * Record the drop to user mode so z_hexagon_user_mode_sync() keeps
	 * _hexagon_user_mode_active set on every later event exit. Interrupts
	 * stay off until vmrte, so no switch sees it before the stack is
	 * mapped.
	 */
	unsigned int irq_key = arch_irq_lock();
	int ret = 0;

	K_SPINLOCK(&z_mem_domain_lock) {
		thread->arch.priv_level = 1;
		ret = hexagon_mmu_thread_add(thread);
		if (ret != 0) {
			thread->arch.priv_level = 0;
		}
	}

	if (ret != 0) {
		arch_irq_unlock(irq_key);
		LOG_ERR("no translation for the user stack: %d", ret);
		k_oops();
	}

	/* Install the translation before dropping privilege */
	z_hexagon_mem_domain_switch();

	/*
	 * Set the thread-local flag now so arch_is_user_context() is already
	 * correct right after vmrte, before the first trap0 fires.
	 */
	_hexagon_user_mode_active = 1;

#ifdef CONFIG_HW_STACK_PROTECTION
	/*
	 * Once this thread's FRAMELIMIT is priv_stack's, a switch away and
	 * back would load it while SP is still on this stack.
	 */
	z_hexagon_stack_protect_user_enter(thread);
#endif

	/*
	 * H2 vmrte with GSSR.UM swaps r29 <-> GOSP.  To end up with
	 * r29=user_sp in user mode, set:
	 *   r29 = kernel_sp (will become gosp after swap)
	 *   GOSP (g2) = user_sp (will become r29 after swap)
	 */
	__asm__ volatile(
		"r4 = %[entry]\n\t"
		"r5 = %[vmest]\n\t"
		"r6 = %[stack]\n\t"      /* GOSP = user SP (becomes r29) */
		"r7 = #0\n\t"
		"g0 = r4\n\t"            /* GELR = user entry */
		"g1 = r5\n\t"            /* GSR = UM + IE */
		"g2 = r6\n\t"            /* GOSP = user SP */
		"g3 = r7\n\t"            /* GBADVA = 0 */
		"r0 = %[p1]\n\t"
		"r1 = %[p2]\n\t"
		"r2 = %[p3]\n\t"
		"r29 = %[ksp]\n\t"       /* kernel SP (becomes gosp) */
		"r31 = %[exit_fn]\n\t"   /* LR = user thread exit stub */
		"r30 = #0\n\t"           /* FP = 0 (no parent frame) */
		"trap1(#1)\n\t"          /* vmrte */
		:
		: [entry] "r"((uintptr_t)user_entry),
		  [vmest] "r"((uint32_t)0xC0000000), /* User mode + IE */
		  [ksp] "r"(kernel_sp),
		  [stack] "r"(user_sp),
		  [p1] "r"(p1),
		  [p2] "r"(p2),
		  [p3] "r"(p3),
		  [exit_fn] "r"((uintptr_t)hexagon_user_thread_exit)
		: "r0", "r1", "r2", "r4", "r5", "r6", "r7",
		  "r29", "r30", "r31", "memory"
	);

	CODE_UNREACHABLE;
}

void arch_syscall_invoke(uint32_t syscall_id, uint32_t arg1, uint32_t arg2, uint32_t arg3,
			 uint32_t arg4, uint32_t arg5, uint32_t arg6, struct arch_esf *esf)
{
	if (syscall_id >= K_SYSCALL_LIMIT) {
		esf->r0 = -ENOSYS;
		return;
	}

	esf->r0 = (uint32_t)_k_syscall_table[syscall_id](
		arg1, arg2, arg3, arg4, arg5, arg6, esf);
}

void z_hexagon_syscall_handler(struct arch_esf *esf)
{
	uint32_t syscall_id = esf->r6;

	arch_syscall_invoke(syscall_id, esf->r0, esf->r1, esf->r2, esf->r3, esf->r4, esf->r5, esf);
}

FUNC_NORETURN void arch_syscall_oops(void *ssf)
{
	struct arch_esf *esf = (struct arch_esf *)ssf;

	if (IS_ENABLED(CONFIG_GDBSTUB)) {
		z_hexagon_gdb_abort(K_ERR_KERNEL_OOPS);
	}
	z_fatal_error(K_ERR_KERNEL_OOPS, esf);
	CODE_UNREACHABLE;
}

void z_impl_hexagon_user_fault(unsigned int reason)
{
	if (reason != K_ERR_STACK_CHK_FAIL) {
		reason = K_ERR_KERNEL_OOPS;
	}
	if (IS_ENABLED(CONFIG_GDBSTUB)) {
		z_hexagon_gdb_abort(reason);
	}
	z_fatal_error(reason, NULL);
	CODE_UNREACHABLE;
}

static void z_vrfy_hexagon_user_fault(unsigned int reason)
{
	z_impl_hexagon_user_fault(reason);
}
#include <zephyr/syscalls/hexagon_user_fault_mrsh.c>

/*
 * Install _current's translation, on switch-in (z_hexagon_thread_start,
 * EVENT_EXIT) and on the first drop to user mode.
 */
void z_hexagon_mem_domain_switch(void)
{
	struct k_thread *thread = k_sched_current_thread_query();

	if ((thread->arch.priv_level == 0U) || (thread->mem_domain_info.mem_domain == NULL)) {
		thread = NULL;
	}

	hexagon_mmu_switch(thread);
}

int arch_thread_priv_stack_space_get(const struct k_thread *thread, size_t *stack_size,
				     size_t *unused_ptr)
{
	if (!IS_ENABLED(CONFIG_INIT_STACKS) || !IS_ENABLED(CONFIG_THREAD_STACK_INFO)) {
		/* Lets the linker drop z_stack_space_get(), see #98491 */
		return -EINVAL;
	}

	if (!k_thread_is_user_thread(thread)) {
		return -EINVAL;
	}

	*stack_size = sizeof(thread->arch.priv_stack);

	return z_stack_space_get(thread->arch.priv_stack, *stack_size, unused_ptr);
}

#endif /* CONFIG_USERSPACE */
