/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/arch/cpu.h>
#include <offsets_short.h>
#include <zephyr/syscall.h>
#include <zephyr/kernel/mm.h>

/* Imports */
#if defined(CONFIG_SYSCALL_RETURN_HOOK)
GTEXT(z_sig_handle)
#endif

#ifdef CONFIG_X86_KPTI
/* Copy interrupt return stack context to the trampoline stack, switch back
 * to the user page table, and only then 'iret'. We jump to this instead
 * of calling 'iret' if KPTI is turned on. This must be invoked with interrupts
 * locked.
 *
 * Stack layout is expected to be what 'iretq' expects, which is as follows:
 *
 * 32 SS
 * 24 RSP
 * 16 RFLAGS
 * 8  CS
 * 0  RIP
 */
.global z_x86_trampoline_to_user
z_x86_trampoline_to_user:
	/* Stash EDI, need a free register */
	pushq	%rdi

	/* Store old stack pointer and switch to trampoline stack */
	movq	%rsp, %rdi
	movq	%gs:__x86_tss64_t_ist2_OFFSET, %rsp

	/* Copy context */
	pushq	40(%rdi)	/* SS */
	pushq	32(%rdi)	/* RSP */
	pushq	24(%rdi)	/* RFLAGS */
	pushq	16(%rdi)	/* CS */
	pushq   8(%rdi)		/* RIP */
	xchgq	%rdi, (%rdi)	/* Exchange old rdi to restore it and put
				   trampoline stack address in its old storage
				   area */

	/* Switch to thread's page table */
	pushq	%rax
	movq	%gs:__x86_tss64_t_cpu_OFFSET, %rax
	movq	___cpu_t_current_OFFSET(%rax), %rax
	movq	_thread_offset_to_ptables(%rax), %rax
	movq	%rax, %cr3
	popq	%rax
	movq	$0, -8(%rsp)	/* Delete stashed RAX data */

	/* Trampoline stack should have nothing sensitive in it at this point */
	swapgs
	iretq
#endif /* CONFIG_X86_KPTI */


/* Landing site for 'syscall' instruction
 *
 * Call id is in RAX
 * Arguments are in RDI, RSI, RDX, R10, R8, R9
 * Return address stored by CPU in RCX
 * User RFLAGS store by CPU in R11
 * Current RFLAGS has been masked with ~X86_FMASK_MSR
 */
.global z_x86_syscall_entry_stub
z_x86_syscall_entry_stub:
	swapgs

	/* Save original stack pointer from user mode in memory, at the
	 * moment we have no free registers or stack to save it to. This
	 * eventually gets put on the stack before we re-enable interrupts
	 * as this is a per-cpu and not per-thread area.
	 */
	movq	%rsp, %gs:__x86_tss64_t_usp_OFFSET

#ifdef CONFIG_X86_KPTI
	/* We need to switch to the trampoline stack so that we can
	 * switch to the kernel's page table
	 */
	movq	%gs:__x86_tss64_t_ist2_OFFSET, %rsp

	/* Load kernel's page table */
	pushq	%rax

	/* NOTE: Presumes phys=virt */
	movq	$K_MEM_PHYS_ADDR(z_x86_kernel_ptables), %rax
	movq	%rax, %cr3
	popq	%rax
	movq	$0, -8(%rsp)	/* Delete stashed RAX data */
#endif /* CONFIG_X86_KPTI */

	/* Switch to the privilege mode stack pointer stored in
	 * x86_tss64.psp
	 */
	movq	%gs:__x86_tss64_t_psp_OFFSET, %rsp

	/* We're now on the privilege mode stack; push the old user stack
	 * pointer onto it
	 */
	pushq	%gs:__x86_tss64_t_usp_OFFSET
#ifdef CONFIG_X86_KPTI
	movq	$0, %gs:__x86_tss64_t_usp_OFFSET
#endif

#ifdef CONFIG_SYSCALL_RETURN_HOOK
	/* The syscall id, read back at exit: a per-CPU stash would be stale after
	 * a preemption (another thread's syscall) or a migration.
	 */
	pushq	%rax	/* syscall id, read back at exit */
#endif /* CONFIG_SYSCALL_RETURN_HOOK */
#ifdef CONFIG_PROCESS_VM
	/* Callee-saved registers: the C convention preserves them through the
	 * kernel so the exit path never restores them, but fork() needs the
	 * caller's complete register state to seed the child's resume.
	 */
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
#endif /* CONFIG_PROCESS_VM */
#ifdef CONFIG_SYSCALL_RETURN_HOOK
	pushq	$0	/* rax: syscall return stash (signal delivery) */
#endif /* CONFIG_SYSCALL_RETURN_HOOK */

	sti			/* re-enable interrupts */

	/* call_id is in RAX. bounds-check it, must be less than
	 * K_SYSCALL_LIMIT.
	 */
	cmp	$K_SYSCALL_LIMIT, %rax
	jae	_bad_syscall

_id_ok:
#ifdef CONFIG_X86_BOUNDS_CHECK_BYPASS_MITIGATION
	/* Prevent speculation with bogus system call IDs */
	lfence
#endif

	/* Remaining registers not involved in the syscall operation are
	 * RBX, RBP, R12-R15, plus floating point / SIMD registers.
	 *
	 * We save caller-saved registers so we can restore to original values
	 * when we call 'sysretq' at the end.
	 */
	pushq	%rdi
	subq	$X86_FXSAVE_SIZE, %rsp
	fxsave	(%rsp)
	pushq	%rsi
	pushq	%rdx
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11	/* RFLAGS */
	pushq	%rcx	/* Return address stored by 'syscall' */
	pushq	%rsp	/* SSF parameter */

	/* All other args are in the right registers, except arg4 which
	 * we had to put in r10 instead of RCX
	 */
	movq	%r10, %rcx

	/* from the call ID in RAX, load R10 with the actual function pointer
	 * to call by looking it up in the system call dispatch table
	 */
	xorq	%r11, %r11
	movq	_k_syscall_table(%r11, %rax, 8), %r10

	/* Run the marshal function, which is some entry in _k_syscall_table */
	call	*%r10

#if defined(CONFIG_SYSCALL_RETURN_HOOK)
	/*
	 * The id comes from this thread's frame: a per-CPU stash would be stale
	 * after a preemption (another thread's syscall) or a migration.
	 */
	movq	(__struct_x86_ssf_syscall_id_OFFSET + 8)(%rsp), %rdi

	cmp	$K_SYSCALL_K_SIG_ACTION, %rdi
	je	_skip_z_sig_handle
	cmp	$K_SYSCALL_K_SIG_CURRENT, %rdi
	je	_skip_z_sig_handle
	cmp	$K_SYSCALL_K_SIG_RETURN, %rdi
	je	_do_sig_restore

	/* nothing to do for this thread: the common case */
	cli			/* the thread must not migrate between the two loads */
	movq	%gs:__x86_tss64_t_cpu_OFFSET, %rdi
	movq	___cpu_t_current_OFFSET(%rdi), %rdi
	cmpq	$0, __thread_sig_work_OFFSET(%rdi)
	sti			/* leaves the flags alone */
	je	_skip_z_sig_handle

	/* Store RAX (syscall return value) into privileged stack */
	movq	%rax, (__struct_x86_ssf_rax_OFFSET + 8)(%rsp)

	/* Pass privileged stack to z_sig_handle() */
	movq	%rsp, %rdi
	addq	$8, %rdi
	call	z_sig_handle
	testq	%rax, %rax
	jz	_do_sig_return

	/*
	 * z_sig_handle() redirected the return path into the signal trampoline. The trampoline
	 * chain clobbers the callee-saved registers per the ABI and k_sig_return() resumes the
	 * interrupted context without unwinding, so capture them now: at this point they still
	 * hold the interrupted context's values.
	 */
	movq	%gs:__x86_tss64_t_cpu_OFFSET, %rdi
	movq	___cpu_t_current_OFFSET(%rdi), %rdi
	movq	%rbx, (__thread_sig_user_s_OFFSET + 0)(%rdi)
	movq	%rbp, (__thread_sig_user_s_OFFSET + 8)(%rdi)
	movq	%r12, (__thread_sig_user_s_OFFSET + 16)(%rdi)
	movq	%r13, (__thread_sig_user_s_OFFSET + 24)(%rdi)
	movq	%r14, (__thread_sig_user_s_OFFSET + 32)(%rdi)
	movq	%r15, (__thread_sig_user_s_OFFSET + 40)(%rdi)
	jmp	_do_sig_return

_do_sig_restore:
	/* restore the callee-saved registers captured when the trampoline was entered */
	movq	%gs:__x86_tss64_t_cpu_OFFSET, %rdi
	movq	___cpu_t_current_OFFSET(%rdi), %rdi
	movq	(__thread_sig_user_s_OFFSET + 0)(%rdi), %rbx
	movq	(__thread_sig_user_s_OFFSET + 8)(%rdi), %rbp
	movq	(__thread_sig_user_s_OFFSET + 16)(%rdi), %r12
	movq	(__thread_sig_user_s_OFFSET + 24)(%rdi), %r13
	movq	(__thread_sig_user_s_OFFSET + 32)(%rdi), %r14
	movq	(__thread_sig_user_s_OFFSET + 40)(%rdi), %r15

_do_sig_return:
	/* Restore RAX (syscall return value) from privileged stack */
	movq	(__struct_x86_ssf_rax_OFFSET + 8)(%rsp), %rax

_skip_z_sig_handle:
#endif

	/* RAX now contains the return value
	 *
	 * Callee-saved registers are un-touched from original values per C
	 * calling convention, but sensitive data may lurk in caller-saved regs
	 * RDI, RSI, RDX, R8, R9, R10, XMM* after we have serviced the system
	 * call.  We saved them earlier, restore their original values when
	 * the syscall was made. This also preserves these registers if they
	 * were not used as arguments.
	 *
	 * We also can't have RCX and R11 clobbered as we need the original
	 * values to successfully 'sysretq'.
	 */
	addq	$8, %rsp	/* Discard ssf */

	/* Entered by z_x86_fork_resume() with RSP at a copied frame and RAX
	 * holding the child's return value.
	 */
.global z_x86_syscall_exit
z_x86_syscall_exit:
	popq	%rcx	/* Restore return address for 'sysretq' */
	popq	%r11	/* Restore RFLAGS for 'sysretq' */
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rdx
	popq	%rsi
	fxrstor	(%rsp)
	addq	$X86_FXSAVE_SIZE, %rsp
	popq	%rdi
	/* syscall id, callee-saved and rax stash: never restored from the frame; each pair or
	 * sextet keeps the fxsave area 16-byte aligned
	 */
#if defined(CONFIG_SYSCALL_RETURN_HOOK) && defined(CONFIG_PROCESS_VM)
	addq	$64, %rsp
#elif defined(CONFIG_PROCESS_VM)
	addq	$48, %rsp
#elif defined(CONFIG_SYSCALL_RETURN_HOOK)
	addq	$16, %rsp
#endif

#ifdef CONFIG_X86_KPTI
	/* Lock IRQs as we are using per-cpu memory areas and the
	 * trampoline stack
	 */
	cli

	/* Stash user stack pointer and switch to trampoline stack */
	popq	%gs:__x86_tss64_t_usp_OFFSET
	movq	%gs:__x86_tss64_t_ist2_OFFSET, %rsp

	/* Switch to thread's page table */
	pushq	%rax
	movq	%gs:__x86_tss64_t_cpu_OFFSET, %rax
	movq	___cpu_t_current_OFFSET(%rax), %rax
	movq	_thread_offset_to_ptables(%rax), %rax
	movq	%rax, %cr3
	popq	%rax
	movq	$0, -8(%rsp)	/* Delete stashed RAX data */

	/* Restore saved user stack pointer */
	movq	%gs:__x86_tss64_t_usp_OFFSET, %rsp
	movq	$0, %gs:__x86_tss64_t_usp_OFFSET
#else
	/* Restore user stack pointer */
	popq	%rsp

	/* Return to user mode, locking interrupts as the normal interrupt
	 * handling path will get very confused if it occurs between
	 * 'swapgs' and 'sysretq'
	 */
	cli
#endif /* CONFIG_X86_KPTI */

	swapgs
	sysretq

_bad_syscall:
	/* RAX had a bogus syscall value in it, replace with the bad syscall
	 * handler's ID, and put the bad ID as its first argument.
	 *
	 * TODO: On this and all other arches, simply immediately return
	 * with -ENOSYS, once all syscalls have a return value
	 */
	movq	%rax, %rdi
	movq	$K_SYSCALL_BAD, %rax
	jmp	_id_ok

#ifdef CONFIG_PROCESS_VM
/*
 * FUNC_NORETURN void z_x86_fork_resume(void *frame)
 *
 * Enter user mode resuming a fork-copied syscall frame: the child returns
 * from the fork syscall its parent made, with RAX = 0. Runs in supervisor
 * mode; the frame was staged at the top of this thread's privilege stack by
 * arch_fork_frame_init(), so the common syscall exit path unwinds it exactly
 * like a live syscall. Callee-saved registers are loaded here because the
 * exit path never restores them (the C convention preserved them for a real
 * syscall; a forked child has no such history).
 */
.global z_x86_fork_resume
z_x86_fork_resume:
	cli
	movq	%rdi, %rsp
	movq	__struct_x86_ssf_rbx_OFFSET(%rsp), %rbx
	movq	__struct_x86_ssf_rbp_OFFSET(%rsp), %rbp
	movq	__struct_x86_ssf_r12_OFFSET(%rsp), %r12
	movq	__struct_x86_ssf_r13_OFFSET(%rsp), %r13
	movq	__struct_x86_ssf_r14_OFFSET(%rsp), %r14
	movq	__struct_x86_ssf_r15_OFFSET(%rsp), %r15
	xorq	%rax, %rax	/* the child's fork returns 0 */
	jmp	z_x86_syscall_exit
#endif /* CONFIG_PROCESS_VM */

/*
 * size_t arch_user_string_nlen(const char *s, size_t maxsize, int *err_arg)
 *                              ^ RDI          ^ RSI           ^ RDX
 */
.global arch_user_string_nlen
arch_user_string_nlen:
	/* Initial error value, strlen_done adjusts this if we succeed */
	movl	$-1, %r8d

	/* use RAX as our length count (this function's return value) */
	xor	%rax, %rax

	/* This code might page fault */
strlen_loop:
	cmp	%rsi, %rax		/* Max length reached? */
	je	strlen_done
.global z_x86_user_string_nlen_fault_start
z_x86_user_string_nlen_fault_start:
	cmpb	$0x0, (%rdi, %rax, 1)	/* *(RDI + RAX) == 0? Could fault. */

.global z_x86_user_string_nlen_fault_end
z_x86_user_string_nlen_fault_end:
	je	strlen_done
	inc	%rax			/* EAX++ and loop again */
	jmp	strlen_loop

strlen_done:
	/* Set error value to 0 since we succeeded */
	xorl	%r8d, %r8d

.global z_x86_user_string_nlen_fixup
z_x86_user_string_nlen_fixup:
	/* Write error value to 32-bit integer err pointer parameter */
	movl	%r8d, (%rdx)
	retq

/*
 * Trampoline function to put the p3 parameter in the register expected
 * by the calling convention, we couldn't use RCX when we called 'sysret'
 */
z_x86_userspace_landing_site:
	/* Place argument 4 in the correct position */
	movq	%r10, %rcx
	call	z_thread_entry

/* FUNC_NORETURN void z_x86_userspace_enter(
 *		k_thread_entry_t user_entry,	<- RDI
 *		void *p1, void *p2, void *p3,	<- RSI, RDX, RCX
 *		uintptr_t stack_end,		<- R8
 *		uintptr_t stack_start)		<- R9
 *
 * A one-way trip to userspace.
 */
.global z_x86_userspace_enter
z_x86_userspace_enter:
	/* RCX is sysret return address, pass along p3 in r10,
	 * z_x86_userspace_landing_site will fix this up
	 */
	movq	%rcx, %r10

	/* switch to privilege mode stack so we can erase thread stack buffer,
	 * the buffer is the page immediately before the thread stack
	 */
	movq	%r9, %rsp

	/* Push callee-saved regs and go back into C code to erase the stack
	 * buffer and set US bit in page tables for it
	 */
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%r8
	pushq	%r10
	callq	z_x86_current_stack_perms
	popq	%r10
	popq	%r8
	popq	%rdi
	popq	%rsi
	popq	%rdx

	/* Reset to the beginning of the user stack */
	movq	%r8, %rsp

	/* set sysret entry point */
	movq	$z_x86_userspace_landing_site, %rcx

	/* Copy RFLAGS into r11, required by sysret */
	pushfq
	movq	(%rsp), %r11
	movq	$0, (%rsp)	/* Now a debugger-friendly return address */

	/* cleanse other registers */
	xorq	%rbx, %rbx
	xorq	%rbp, %rbp
	xorq	%r12, %r12
	xorq	%r13, %r13
	xorq	%r14, %r14
	xorq	%r15, %r15

	cli

#ifdef CONFIG_X86_KPTI
	/* Switch to thread's page table. We have free registers so no need
	 * to involve the trampoline stack.
	 */
	movq	%gs:__x86_tss64_t_cpu_OFFSET, %rax
	movq	___cpu_t_current_OFFSET(%rax), %rax
	movq	_thread_offset_to_ptables(%rax), %rax
	movq	%rax, %cr3
#endif
	swapgs
	sysretq

#ifdef CONFIG_SIGNAL
/*
 * A thread that faulted or was killed in user mode resumes here, in user mode. Nothing touches
 * the stack: the fault may have been on it.
 */
GTEXT(z_sig_fault_entry)
SECTION_FUNC(TEXT, z_sig_fault_entry)
	movq	$K_SYSCALL_K_SIG_FAULT, %rax
	syscall
	jmp	z_sig_fault_entry
#endif /* CONFIG_SIGNAL */
