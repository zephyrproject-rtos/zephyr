/*
 * Copyright (c) 2016 Jean-Paul Etienne <fractalclone@gmail.com>
 * Copyright (c) 2020 BayLibre, SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/llext/symbol.h>
#include <pmp.h>

#ifdef CONFIG_USERSPACE
/*
 * Per-thread (TLS) variable indicating whether execution is in user mode.
 */
Z_THREAD_LOCAL uint8_t is_user_mode;

/*
 * Exported accessor for the user-mode flag so loadable extensions (llext) -
 * which cannot relocate a thread-local symbol - can resolve it and thus call
 * syscalls. Mirrors the Arm z_arm_thread_is_in_user_mode().
 */
bool z_riscv_thread_is_user_mode(void)
{
	return is_user_mode != 0;
}
EXPORT_SYMBOL(z_riscv_thread_is_user_mode);
#endif

void arch_new_thread(struct k_thread *thread, k_thread_stack_t *stack,
		     char *stack_ptr, k_thread_entry_t entry,
		     void *p1, void *p2, void *p3)
{
	extern void z_riscv_thread_start(void);
	struct arch_esf *stack_init;

#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
	const struct soc_esf soc_esf_init = {SOC_ESF_INIT};
#endif

	/* Initial stack frame for thread */
	stack_init = (struct arch_esf *)Z_STACK_PTR_ALIGN(
				Z_STACK_PTR_TO_FRAME(struct arch_esf, stack_ptr)
				);

	/* Setup the initial stack frame */
	stack_init->a0 = (unsigned long)entry;
	stack_init->a1 = (unsigned long)p1;
	stack_init->a2 = (unsigned long)p2;
	stack_init->a3 = (unsigned long)p3;

	/*
	 * Following the RISC-V architecture,
	 * the MSTATUS register (used to globally enable/disable interrupt),
	 * as well as the MEPC register (used to by the core to save the
	 * value of the program counter at which an interrupt/exception occurs)
	 * need to be saved on the stack, upon an interrupt/exception
	 * and restored prior to returning from the interrupt/exception.
	 * This shall allow to handle nested interrupts.
	 *
	 * Given that thread startup happens through the exception exit
	 * path, initially set:
	 * 1) MSTATUS to RV_STATUS_DEF_RESTORE in the thread stack to enable
	 *    interrupts when the newly created thread will be scheduled;
	 * 2) MEPC to the address of the z_thread_entry in the thread
	 *    stack.
	 * Hence, when going out of an interrupt/exception/context-switch,
	 * after scheduling the newly created thread:
	 * 1) interrupts will be enabled, as the MSTATUS register will be
	 *    restored following the MSTATUS value set within the thread stack;
	 * 2) the core will jump to z_thread_entry, as the program
	 *    counter will be restored following the MEPC value set within the
	 *    thread stack.
	 */
	stack_init->mstatus = RV_STATUS_DEF_RESTORE;

#if defined(CONFIG_FPU_SHARING)
	/* thread birth happens through the exception return path */
	thread->arch.exception_depth = 1;

	/*
	 * The k_thread object may be recycled from a terminated thread, in
	 * which case it still holds that thread's FP registers and fcsr.
	 * Start from a clean FP context so that nothing leaks into the new
	 * thread, and so that it starts with the default rounding mode and
	 * no pending exception flags.
	 */
	memset(&thread->arch.saved_fp_context, 0, sizeof(thread->arch.saved_fp_context));
	thread->arch.fpu_recently_used = false;
#elif defined(CONFIG_FPU)
	/* Unshared FP mode: enable FPU of each thread. */
	stack_init->mstatus |= MSTATUS_FS_INIT;
#endif

#if defined(CONFIG_USERSPACE)
	/* Clear user thread context */
#ifdef CONFIG_RISCV_PMP
	z_riscv_pmp_usermode_init(thread);
#endif
	thread->arch.priv_stack_start = 0;
#endif /* CONFIG_USERSPACE */

	/* Assign thread entry point and mstatus.MPRV mode. */
	if (IS_ENABLED(CONFIG_USERSPACE) && k_thread_is_user_thread(thread)) {
		/* User thread */
		stack_init->mepc = (unsigned long)k_thread_user_mode_enter;

	} else {
		/* Supervisor thread */
		stack_init->mepc = (unsigned long)z_thread_entry;

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
		/* Enable PMP in mstatus.MPRV mode for RISC-V machine mode
		 * if thread is supervisor thread.
		 */
		stack_init->mstatus |= MSTATUS_MPRV;
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC */
	}

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/* Setup PMP regions of kernel mode configuration of thread. */
	z_riscv_pmp_kernelmode_prepare(thread);
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC */

#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
	stack_init->soc_context = soc_esf_init;
#endif

#ifdef CONFIG_RISCV_HAS_CUSTOM_THREAD_CONTEXT
	z_riscv_custom_thread_init(thread);
#endif

#ifdef CONFIG_RISCV_SOC_HAS_ISR_STACKING
	SOC_ISR_STACKING_ESR_INIT;
#endif

#ifdef CONFIG_CLIC_SUPPORT_INTERRUPT_LEVEL
	/* Clear the previous interrupt level. */
	stack_init->mcause = 0;
#endif

	thread->callee_saved.sp = (unsigned long)stack_init;

	/* where to go when returning from z_riscv_switch() */
	thread->callee_saved.ra = (unsigned long)z_riscv_thread_start;

#ifdef CONFIG_RISCV_MMU
	thread->arch.satp = z_riscv_kernel_satp();
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	thread->arch.ksatp = thread->arch.satp;
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */
#endif

#ifdef CONFIG_RISCV_MMU_STACK_GUARD
	z_riscv_mmu_map_guard_page(thread);
#endif

	/* our switch handle is the thread pointer itself */
	thread->switch_handle = thread;
}

#ifdef CONFIG_USERSPACE

/*
 * User space entry function
 *
 * This function is the entry point to user mode from privileged execution.
 * The conversion is one way, and threads which transition to user mode do
 * not transition back later, unless they are doing system calls.
 */
/* the mode switch shared by the first entry and a restart */
static FUNC_NORETURN void riscv_user_mode_enter(k_thread_entry_t user_entry, void *p1,
						void *p2, void *p3,
						unsigned long top_of_priv_stack)
{
	unsigned long top_of_user_stack;
	unsigned long status;

	top_of_user_stack = Z_STACK_PTR_ALIGN(
				_current->stack_info.start +
				_current->stack_info.size -
				_current->stack_info.delta);

#ifdef CONFIG_RISCV_S_MODE
	status = csr_read(sstatus);
	/* Clear SPP so that sret returns to U-mode */
	status = INSERT_FIELD(status, SSTATUS_SPP, 0);
	/* Enable IRQs when entering user mode (SPIE) */
	status = INSERT_FIELD(status, SSTATUS_SPIE, 1);
	/* Disable IRQs in S-mode until the mode switch */
	status = INSERT_FIELD(status, SSTATUS_SIE, 0);
	csr_write(sstatus, status);
	csr_write(sepc, z_thread_entry);
#else
	status = csr_read(mstatus);
	/* Set next CPU status to user mode */
	status = INSERT_FIELD(status, MSTATUS_MPP, PRV_U);
	/* Enable IRQs for user mode */
	status = INSERT_FIELD(status, MSTATUS_MPIE, 1);
	/* Disable IRQs for m-mode until the mode switch */
	status = INSERT_FIELD(status, MSTATUS_MIE, 0);
	csr_write(mstatus, status);
	csr_write(mepc, z_thread_entry);
#endif

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/* reconfigure as the kernel mode configuration will be different */
	z_riscv_pmp_kernelmode_prepare(_current);
#endif

	/* Set up Physical Memory Protection */
#ifdef CONFIG_RISCV_PMP
	z_riscv_pmp_usermode_prepare(_current);
	z_riscv_pmp_usermode_enable(_current);
#endif

	/* preserve stack pointer for next exception entry */
	arch_curr_cpu()->arch.user_exc_sp = top_of_priv_stack;

	is_user_mode = true;

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* disable custom stack guard before enter user mode */
	z_riscv_custom_stack_guard_disable();
#endif /* CONFIG_CUSTOM_STACK_GUARD */

#ifdef CONFIG_RISCV_MMU
	/*
	 * Map the thread's stack with PTE_USER=1 in the domain page tables.
	 * This is needed here (not just in arch_mem_domain_thread_add) because
	 * a kernel thread that drops to user mode via k_thread_user_mode_enter
	 * is not created with K_USER, so thread_add skips the stack mapping.
	 * This call is idempotent for threads already mapped via thread_add.
	 */
	if (z_riscv_mmu_map_user_stack(_current) != 0) {
		/* no page table left for the stack: user mode is unreachable */
		k_thread_abort(_current);
	}

	/*
	 * Switch to domain SATP and SRET into user mode via the helper
	 * that lives in the exception.entry section.  That section has
	 * PTE_USER=0 in the domain page tables, allowing S-mode to execute
	 * the csrw satp/sfence.vma/sret sequence safely.
	 */
	z_riscv_userspace_enter(user_entry, p1, p2, p3,
				top_of_user_stack, _current->arch.satp);
#else
	register void *a0 __asm__("a0") = user_entry;
	register void *a1 __asm__("a1") = p1;
	register void *a2 __asm__("a2") = p2;
	register void *a3 __asm__("a3") = p3;

#ifdef CONFIG_RISCV_S_MODE
	__asm__ volatile (
	"mv sp, %4; sret"
	:
	: "r" (a0), "r" (a1), "r" (a2), "r" (a3), "r" (top_of_user_stack)
	: "memory");
#else
	__asm__ volatile (
	"mv sp, %4; mret"
	:
	: "r" (a0), "r" (a1), "r" (a2), "r" (a3), "r" (top_of_user_stack)
	: "memory");
#endif
#endif /* CONFIG_RISCV_MMU */

	CODE_UNREACHABLE;
}

FUNC_NORETURN void arch_user_mode_enter(k_thread_entry_t user_entry,
					void *p1, void *p2, void *p3)
{
	unsigned long top_of_priv_stack;

	/* Set up privileged stack */
#ifdef CONFIG_GEN_PRIV_STACKS
	_current->arch.priv_stack_start =
			(unsigned long)z_priv_stack_find(_current->stack_obj);
	/* remove the stack guard from the main stack */
	_current->stack_info.start -= K_THREAD_STACK_RESERVED;
	_current->stack_info.size += K_THREAD_STACK_RESERVED;
#else
	_current->arch.priv_stack_start = (unsigned long)_current->stack_obj;
#endif /* CONFIG_GEN_PRIV_STACKS */
	top_of_priv_stack = Z_STACK_PTR_ALIGN(_current->arch.priv_stack_start +
					      K_KERNEL_STACK_RESERVED +
					      CONFIG_PRIVILEGED_STACK_SIZE);

#ifdef CONFIG_INIT_STACKS
	/* Initialize the privileged stack, leaving its guard area untouched */
	(void)memset((void *)(_current->arch.priv_stack_start + K_KERNEL_STACK_RESERVED), 0xaa,
		     top_of_priv_stack - _current->arch.priv_stack_start - K_KERNEL_STACK_RESERVED);
#endif /* CONFIG_INIT_STACKS */

	riscv_user_mode_enter(user_entry, p1, p2, p3, top_of_priv_stack);
}

FUNC_NORETURN void arch_user_mode_restart(k_thread_entry_t user_entry, void *p1, void *p2, void *p3)
{
	/* a user thread in a system call: the privileged stack was set up on the first entry */
	unsigned long top_of_priv_stack = Z_STACK_PTR_ALIGN(_current->arch.priv_stack_start +
							    K_KERNEL_STACK_RESERVED +
							    CONFIG_PRIVILEGED_STACK_SIZE);

	riscv_user_mode_enter(user_entry, p1, p2, p3, top_of_priv_stack);
}

int arch_thread_priv_stack_space_get(const struct k_thread *thread, size_t *stack_size,
				     size_t *unused_ptr)
{
	uintptr_t priv_stack_bottom;

	if (!IS_ENABLED(CONFIG_INIT_STACKS) || !IS_ENABLED(CONFIG_THREAD_STACK_INFO)) {
		/*
		 * This is needed to ensure that the call to z_stack_space_get() below is properly
		 * dead-stripped when linking using LLVM / lld. For more info, please see issue
		 * #98491.
		 */
		return -EINVAL;
	}

	if (!k_thread_is_user_thread(thread)) {
		return -EINVAL;
	}

	if (thread->arch.priv_stack_start == 0) {
		return -EINVAL;
	}

	priv_stack_bottom = thread->arch.priv_stack_start + K_KERNEL_STACK_RESERVED;
	*stack_size = Z_STACK_PTR_ALIGN(priv_stack_bottom + CONFIG_PRIVILEGED_STACK_SIZE) -
		      priv_stack_bottom;

	return z_stack_space_get((void *)priv_stack_bottom, *stack_size, unused_ptr);
}

#endif /* CONFIG_USERSPACE */

#ifndef CONFIG_MULTITHREADING

K_KERNEL_STACK_ARRAY_DECLARE(z_interrupt_stacks, CONFIG_MP_MAX_NUM_CPUS, CONFIG_ISR_STACK_SIZE);
K_THREAD_STACK_DECLARE(z_main_stack, CONFIG_MAIN_STACK_SIZE);

FUNC_NORETURN void z_riscv_switch_to_main_no_multithreading(k_thread_entry_t main_entry,
							    void *p1, void *p2, void *p3)
{
	void *main_stack;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	_kernel.cpus[0].id = 0;
	_kernel.cpus[0].irq_stack = (K_KERNEL_STACK_BUFFER(z_interrupt_stacks[0]) +
				     K_KERNEL_STACK_SIZEOF(z_interrupt_stacks[0]));

	main_stack = (K_THREAD_STACK_BUFFER(z_main_stack) +
		      K_THREAD_STACK_SIZEOF(z_main_stack));

#ifdef CONFIG_CUSTOM_STACK_GUARD
	z_riscv_custom_stack_guard_disable();

	/*
	 * No thread object exists in no-multithreading mode, so pass NULL:
	 * the callee's contract allows a NULL thread and expects the
	 * implementation to guard the main stack in that case.
	 */
	register struct k_thread *a0 __asm__("a0") = NULL;

	/*
	 * Bind main_entry to a callee-saved register: the call below
	 * clobbers the caller-saved registers, and jalr consumes %1 only
	 * after the call returns. %0 is safe anywhere because mv sp
	 * consumes it before the call. RV_STATUS_IE is passed with constraint
	 * "K" (5-bit unsigned immediate) so the assembler emits csrsi without
	 * allocating a caller-saved register that could be clobbered by the call.
	 */
	register k_thread_entry_t s1 __asm__("s1") = main_entry;

	__asm__ volatile (
	"mv sp, %0\n"
	"call z_riscv_custom_stack_guard_enable\n"
	"csrs " STRINGIFY(RV_STATUS_CSR) ", %2\n"
	"jalr ra, %1, 0\n"
	:
	: "r" (main_stack), "r" (s1), "K" (RV_STATUS_IE), "r" (a0)
	: "memory");
#else
	__asm__ volatile (
	"mv sp, %0\n"
	"csrs " STRINGIFY(RV_STATUS_CSR) ", %2\n"
	"jalr ra, %1, 0\n"
	:
	: "r" (main_stack), "r" (main_entry), "K" (RV_STATUS_IE)
	: "memory");
#endif /* CONFIG_CUSTOM_STACK_GUARD */

	/* infinite loop */
	irq_lock();
	while (true) {
		k_cpu_idle();
	}

	CODE_UNREACHABLE; /* LCOV_EXCL_LINE */
}
#endif /* !CONFIG_MULTITHREADING */

int arch_coprocessors_disable(struct k_thread *thread)
{
#ifdef CONFIG_RISCV_HAS_CUSTOM_THREAD_CONTEXT
	z_riscv_custom_thread_abort(thread);
#endif

#ifdef CONFIG_FPU_SHARING
	return arch_float_disable(thread);
#elif defined(CONFIG_RISCV_HAS_CUSTOM_THREAD_CONTEXT)
	return 0;
#else
	return -ENOTSUP;
#endif
}

#ifdef CONFIG_PROCESS_VM
/*
 * A forked child resumes through the exception exit path on a copy of the
 * parent's syscall frame, staged where a live user trap would build it: at
 * the top of the child's privilege stack.  The parent's callee-saved
 * registers, banked at syscall entry, seed the child's; a0 reads 0, the
 * child's fork() return.
 */
void *arch_fork_frame_init(struct k_thread *child, void *parent_ssf)
{
	const struct arch_esf *pesf = parent_ssf;
	struct arch_esf *esf;
	unsigned long top;

	child->arch.priv_stack_start = (unsigned long)child->stack_obj;
	top = Z_STACK_PTR_ALIGN(child->arch.priv_stack_start + K_KERNEL_STACK_RESERVED +
				CONFIG_PRIVILEGED_STACK_SIZE);
	esf = Z_STACK_PTR_TO_FRAME(struct arch_esf, top);

	*esf = *pesf;
	esf->a0 = 0;
	(void)memcpy(child->arch.fork_s, _current->arch.fork_s, sizeof(child->arch.fork_s));

	return esf;
}

uintptr_t arch_syscall_frame_sp(const void *ssf)
{
	return ((const struct arch_esf *)ssf)->sp;
}

FUNC_NORETURN void arch_fork_resume(void *frame)
{
	extern FUNC_NORETURN void z_riscv_fork_resume(struct arch_esf *esf,
						       const unsigned long *s);
#ifdef CONFIG_INIT_STACKS
	uintptr_t bottom = _current->arch.priv_stack_start + K_KERNEL_STACK_RESERVED;

	/* the privilege stack below the staged frame, as arch_user_mode_enter() would */
	(void)memset((void *)bottom, 0xaa, (uintptr_t)frame - bottom);
#endif /* CONFIG_INIT_STACKS */

	z_riscv_fork_resume(frame, _current->arch.fork_s);
}
#endif /* CONFIG_PROCESS_VM */
