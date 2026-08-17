/*
 * Copyright (c) 2019 Intel Corp.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_X86_INTEL64_EXCEPTION_H_
#define ZEPHYR_INCLUDE_ARCH_X86_INTEL64_EXCEPTION_H_

#ifndef _ASMLANGUAGE
#include <zephyr/arch/x86/intel64/thread.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * the exception stack frame
 */

struct arch_esf {
#ifdef CONFIG_EXCEPTION_DEBUG
	/* callee-saved */
	unsigned long rbx;
	unsigned long r12;
	unsigned long r13;
	unsigned long r14;
	unsigned long r15;
#endif /* CONFIG_EXCEPTION_DEBUG */
	unsigned long rbp;

	/* Caller-saved regs */
	unsigned long rax;
	unsigned long rcx;
	unsigned long rdx;
	unsigned long rsi;
	unsigned long rdi;
	unsigned long r8;
	unsigned long r9;
	unsigned long r10;
	/* Must be aligned 16 bytes from the end of this struct due to
	 * requirements of 'fxsave (%rsp)'
	 */
	char fxsave[X86_FXSAVE_SIZE];
	unsigned long r11;

	/* Pushed by CPU or assembly stub */
	unsigned long vector;
	unsigned long code;
	unsigned long rip;
	unsigned long cs;
	unsigned long rflags;
	unsigned long rsp;
	unsigned long ss;
};

struct x86_ssf {
	unsigned long rip;
	unsigned long rflags;
	unsigned long r10;
	unsigned long r9;
	unsigned long r8;
	unsigned long rdx;
	unsigned long rsi;
	char fxsave[X86_FXSAVE_SIZE];
	unsigned long rdi;
#ifdef CONFIG_SYSCALL_RETURN_HOOK
	/* Syscall return value stash (signal delivery), zeroed at entry */
	unsigned long rax;
#endif /* CONFIG_SYSCALL_RETURN_HOOK */
#ifdef CONFIG_PROCESS_VM
	/*
	 * Callee-saved registers. The C calling convention preserves them
	 * through the kernel, so the return path never restores them; they
	 * are captured so fork() can seed the child's resume context with
	 * the caller's complete register state.
	 */
	unsigned long r15;
	unsigned long r14;
	unsigned long r13;
	unsigned long r12;
	unsigned long rbp;
	unsigned long rbx;
#endif /* CONFIG_PROCESS_VM */
#ifdef CONFIG_SYSCALL_RETURN_HOOK
	/* the syscall id, read back at exit; also keeps the fxsave area 16-byte aligned */
	unsigned long syscall_id;
#endif /* CONFIG_SYSCALL_RETURN_HOOK */
	unsigned long rsp;
};

struct arch_sig_ctx {
	unsigned long rip;
	unsigned long rax;
	unsigned long rsp;
	unsigned long rflags;
	/*
	 * Callee-saved registers of the interrupted context. The signal trampoline chain
	 * clobbers them per the ABI, and k_sig_return() resumes the interrupted context
	 * without unwinding the trampoline's frames, so they are captured at redirection
	 * and restored on the k_sig_return() exit path.
	 */
	unsigned long s[6]; /* rbx, rbp, r12..r15 */
	unsigned long args[6]; /* rdi, rsi, rdx, r10, r8, r9: system call arguments */
};

#ifdef __cplusplus
}
#endif

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_X86_INTEL64_EXCEPTION_H_ */
