/*
 * Copyright (c) 2016 Jean-Paul Etienne <fractalclone@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <inttypes.h>
#include <zephyr/arch/common/exc_handle.h>
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

#ifdef CONFIG_USERSPACE
Z_EXC_DECLARE(z_riscv_user_string_nlen);

static const struct z_exc_handle exceptions[] = {
	Z_EXC_HANDLE(z_riscv_user_string_nlen),
};
#endif /* CONFIG_USERSPACE */

#if __riscv_xlen == 32
 #define PR_REG "%08" PRIxPTR
 #define NO_REG "        "
#elif __riscv_xlen == 64
 #define PR_REG "%016" PRIxPTR
 #define NO_REG "                "
#endif

/* Stack trace function */
void z_riscv_unwind_stack(const struct arch_esf *esf, const _callee_saved_t *csf);

uintptr_t z_riscv_get_sp_before_exc(const struct arch_esf *esf)
{
	/*
	 * Kernel stack pointer prior this exception i.e. before
	 * storing the exception stack frame.
	 */
	uintptr_t sp = (uintptr_t)esf + sizeof(struct arch_esf);

#ifdef CONFIG_USERSPACE
	if ((esf->mstatus & RV_STATUS_PP) == RV_STATUS_PP_U) {
		/*
		 * Exception happened in user space:
		 * consider the saved user stack instead.
		 */
		sp = esf->sp;
	}
#endif

	return sp;
}

const char *z_riscv_mcause_str(unsigned long cause)
{
	static const char *const mcause_str[] = {
		[0] = "Instruction address misaligned",
		[1] = "Instruction Access fault",
		[2] = "Illegal instruction",
		[3] = "Breakpoint",
		[4] = "Load address misaligned",
		[5] = "Load access fault",
		[6] = "Store/AMO address misaligned",
		[7] = "Store/AMO access fault",
		[8] = "Environment call from U-mode",
		[9] = "Environment call from S-mode",
		[10] = "unknown",
		[11] = "Environment call from M-mode",
		[12] = "Instruction page fault",
		[13] = "Load page fault",
		[14] = "unknown",
		[15] = "Store/AMO page fault",
		[16] = "unknown",
#ifdef CONFIG_RISCV_LANDING_PADS
		[17] = "unknown",
		[18] = "Software Check Exception",
		[19] = "unknown",
#endif
	};

	return mcause_str[MIN(cause, ARRAY_SIZE(mcause_str) - 1)];
}

void z_riscv_fatal_error(unsigned int reason,
				       const struct arch_esf *esf)
{
	__maybe_unused _callee_saved_t *csf = NULL;
	unsigned long mcause;

#ifdef CONFIG_RISCV_S_MODE
	__asm__ volatile("csrr %0, scause" : "=r" (mcause));
#else
	__asm__ volatile("csrr %0, mcause" : "=r" (mcause));
#endif

	mcause &= CONFIG_RISCV_MCAUSE_EXCEPTION_MASK;
	EXCEPTION_DUMP("");
	EXCEPTION_DUMP(" mcause: %ld, %s", mcause, z_riscv_mcause_str(mcause));

#ifndef CONFIG_SOC_OPENISA_RV32M1
	unsigned long mtval;

#ifdef CONFIG_RISCV_S_MODE
	__asm__ volatile("csrr %0, stval" : "=r" (mtval));
#else
	__asm__ volatile("csrr %0, mtval" : "=r" (mtval));
#endif
	EXCEPTION_DUMP("  mtval: %lx", mtval);
#endif /* CONFIG_SOC_OPENISA_RV32M1 */

#ifdef CONFIG_EXCEPTION_DEBUG
	if (esf != NULL) {
		EXCEPTION_DUMP("     a0: " PR_REG "    t0: " PR_REG, esf->a0, esf->t0);
		EXCEPTION_DUMP("     a1: " PR_REG "    t1: " PR_REG, esf->a1, esf->t1);
		EXCEPTION_DUMP("     a2: " PR_REG "    t2: " PR_REG, esf->a2, esf->t2);
#if defined(CONFIG_RISCV_ISA_RV32E)
		EXCEPTION_DUMP("     a3: " PR_REG, esf->a3);
		EXCEPTION_DUMP("     a4: " PR_REG, esf->a4);
		EXCEPTION_DUMP("     a5: " PR_REG, esf->a5);
#else
		EXCEPTION_DUMP("     a3: " PR_REG "    t3: " PR_REG, esf->a3, esf->t3);
		EXCEPTION_DUMP("     a4: " PR_REG "    t4: " PR_REG, esf->a4, esf->t4);
		EXCEPTION_DUMP("     a5: " PR_REG "    t5: " PR_REG, esf->a5, esf->t5);
		EXCEPTION_DUMP("     a6: " PR_REG "    t6: " PR_REG, esf->a6, esf->t6);
		EXCEPTION_DUMP("     a7: " PR_REG, esf->a7);
#endif /* CONFIG_RISCV_ISA_RV32E */
		EXCEPTION_DUMP("     sp: " PR_REG, z_riscv_get_sp_before_exc(esf));
		EXCEPTION_DUMP("     ra: " PR_REG, esf->ra);
		EXCEPTION_DUMP("   mepc: " PR_REG, esf->mepc);
		EXCEPTION_DUMP("mstatus: " PR_REG, esf->mstatus);
		EXCEPTION_DUMP("");

		csf = esf->csf;
	}

	if (csf != NULL) {
#if defined(CONFIG_RISCV_ISA_RV32E)
		EXCEPTION_DUMP("     s0: " PR_REG, csf->s0);
		EXCEPTION_DUMP("     s1: " PR_REG, csf->s1);
#else
		EXCEPTION_DUMP("     s0: " PR_REG "    s6: " PR_REG, csf->s0, csf->s6);
		EXCEPTION_DUMP("     s1: " PR_REG "    s7: " PR_REG, csf->s1, csf->s7);
		EXCEPTION_DUMP("     s2: " PR_REG "    s8: " PR_REG, csf->s2, csf->s8);
		EXCEPTION_DUMP("     s3: " PR_REG "    s9: " PR_REG, csf->s3, csf->s9);
		EXCEPTION_DUMP("     s4: " PR_REG "   s10: " PR_REG, csf->s4, csf->s10);
		EXCEPTION_DUMP("     s5: " PR_REG "   s11: " PR_REG, csf->s5, csf->s11);
#endif /* CONFIG_RISCV_ISA_RV32E */
		EXCEPTION_DUMP("");
	}
#endif /* CONFIG_EXCEPTION_DEBUG */

#ifdef CONFIG_EXCEPTION_STACK_TRACE
	z_riscv_unwind_stack(esf, csf);
#endif /* CONFIG_EXCEPTION_STACK_TRACE */

	z_fatal_error(reason, esf);
}

static bool bad_stack_pointer(struct arch_esf *esf)
{
#ifdef CONFIG_PMP_STACK_GUARD
	/*
	 * Check if the kernel stack pointer prior this exception (before
	 * storing the exception stack frame) was in the stack guard area.
	 */
	uintptr_t sp = (uintptr_t)esf + sizeof(struct arch_esf);

#if CONFIG_MULTITHREADING
	uintptr_t guard = z_riscv_pmp_stack_guard_start(_current);

	if (sp >= guard && sp < guard + Z_RISCV_STACK_GUARD_SIZE) {
		return true;
	}
#else
	uintptr_t isr_stack = (uintptr_t)z_interrupt_stacks;
	uintptr_t main_stack = (uintptr_t)z_main_stack;

	if ((sp >= isr_stack && sp < isr_stack + Z_RISCV_STACK_GUARD_SIZE) ||
	    (sp >= main_stack && sp < main_stack + Z_RISCV_STACK_GUARD_SIZE)) {
		return true;
	}
#endif /* CONFIG_MULTITHREADING */
#endif /* CONFIG_PMP_STACK_GUARD */

#ifdef CONFIG_CUSTOM_STACK_GUARD
	if (z_riscv_custom_stack_guard_is_fault(esf)) {
		return true;
	}
#endif /* CONFIG_CUSTOM_STACK_GUARD */

#ifdef CONFIG_USERSPACE
	/*
	 * Check whether the user-mode stack pointer is within bounds.
	 * Only do this when the exception was actually taken from U-mode.
	 */
	if ((esf->mstatus & RV_STATUS_PP) == RV_STATUS_PP_U &&
	    (esf->sp < _current->stack_info.start ||
	     esf->sp > _current->stack_info.start +
		       _current->stack_info.size -
		       _current->stack_info.delta)) {
		/* user stack pointer moved outside of its allowed stack */
		return true;
	}
#endif

	return false;
}

#ifdef CONFIG_SIGNAL_FAULT
/* a fault taken in U-mode generates the signal Linux generates for it */
static bool user_fault_signal(struct arch_esf *esf)
{
	unsigned long cause;
	unsigned long tval;
	int signo = K_SIG_SEGV;
	int code = K_SEGV_ACCERR;

#ifdef CONFIG_RISCV_S_MODE
	cause = csr_read(scause);
	tval = csr_read(stval);
#else
	cause = csr_read(mcause);
	tval = csr_read(mtval);
#endif
	void *addr = (void *)tval;

	switch (cause & CONFIG_RISCV_MCAUSE_EXCEPTION_MASK) {
	case 0: /* instruction address misaligned */
	case 4: /* load address misaligned */
	case 6: /* store address misaligned */
		signo = K_SIG_BUS;
		code = K_BUS_ADRALN;
		break;
	case 1: /* instruction access fault */
	case 5: /* load access fault */
	case 7: /* store access fault */
		break;
	case 2: /* illegal instruction */
		signo = K_SIG_ILL;
		code = K_ILL_ILLOPC;
		addr = (void *)esf->mepc;
		break;
	case RISCV_EXC_BREAKPOINT:
		signo = K_SIG_TRAP;
		code = K_TRAP_BRKPT;
		addr = (void *)esf->mepc;
		break;
#ifdef CONFIG_RISCV_MMU
	case RISCV_EXC_INST_PAGE_FAULT:
	case RISCV_EXC_LOAD_PAGE_FAULT:
	case RISCV_EXC_STORE_PAGE_FAULT: {
		uintptr_t phys;

		/* mapped for the kernel: a permission the user lacks */
		code = (arch_page_phys_get(addr, &phys) == 0) ? K_SEGV_ACCERR : K_SEGV_MAPERR;
		break;
	}
#endif /* CONFIG_RISCV_MMU */
	default:
		signo = K_SIG_ILL;
		code = K_ILL_ILLTRP;
		addr = (void *)esf->mepc;
		break;
	}

	if (!z_sig_fault(signo, code, addr)) {
		return false;
	}
	esf->mepc = (unsigned long)z_sig_fault_entry;

	return true;
}
#endif /* CONFIG_SIGNAL_FAULT */

void z_riscv_fault(struct arch_esf *esf)
{
#ifdef CONFIG_RISCV_HAS_CUSTOM_FAULT_HANDLER
	if (z_riscv_custom_fault_handler(esf)) {
		return;
	}
#endif /* CONFIG_RISCV_HAS_CUSTOM_FAULT_HANDLER */

#ifdef CONFIG_RISCV_MMU
	unsigned long mcause;

	mcause = csr_read(scause);
	mcause &= CONFIG_RISCV_MCAUSE_EXCEPTION_MASK;

#ifdef CONFIG_MEM_WRITE_FAULT_HOOK
	if ((mcause == RISCV_EXC_STORE_PAGE_FAULT) &&
	    z_mem_write_fault((void *)csr_read(stval))) {
		/* Write fault resolved, re-try */
		return;
	}
#endif /* CONFIG_MEM_WRITE_FAULT_HOOK */

	if (mcause == RISCV_EXC_INST_PAGE_FAULT ||
	    mcause == RISCV_EXC_LOAD_PAGE_FAULT ||
	    mcause == RISCV_EXC_STORE_PAGE_FAULT) {
		/*
		 * TODO: demand paging - pass the faulting address (stval)
		 * to z_page_fault() to allow the kernel to resolve the
		 * fault on-demand. For now fall through to fatal error
		 * handling.
		 */
	}
#endif /* CONFIG_RISCV_MMU */

#ifdef CONFIG_USERSPACE
	/*
	 * Perform an assessment whether an PMP fault shall be
	 * treated as recoverable.
	 */
	for (int i = 0; i < ARRAY_SIZE(exceptions); i++) {
		unsigned long start = (unsigned long)exceptions[i].start;
		unsigned long end = (unsigned long)exceptions[i].end;

		if (esf->mepc >= start && esf->mepc < end) {
			esf->mepc = (unsigned long)exceptions[i].fixup;
			return;
		}
	}
#endif /* CONFIG_USERSPACE */

#ifdef CONFIG_SIGNAL_FAULT
	if (((esf->mstatus & RV_STATUS_PP) == RV_STATUS_PP_U) && user_fault_signal(esf)) {
		return;
	}
#endif /* CONFIG_SIGNAL_FAULT */

	unsigned int reason = K_ERR_CPU_EXCEPTION;

	if (bad_stack_pointer(esf)) {
#if defined(CONFIG_PMP_STACK_GUARD) && defined(CONFIG_MULTITHREADING)
		/*
		 * Remove the thread's PMP setting to prevent triggering a stack
		 * overflow error again due to the previous configuration.
		 */
		z_riscv_pmp_kernelmode_disable();
#endif /* CONFIG_PMP_STACK_GUARD */
		reason = K_ERR_STACK_CHK_FAIL;
	}

	/*
	 * z_riscv_fatal_error() may return: when the fatal error is handled
	 * (e.g. an expected fault in test mode aborting the current thread),
	 * z_fatal_error() returns and the exception exit path in isr.S takes
	 * care of rescheduling. Do not mark this as unreachable: the compiler
	 * would place a trapping instruction (or arbitrary code) on the
	 * return path, causing a fatal error loop.
	 */
	z_riscv_fatal_error(reason, esf);
}

#ifdef CONFIG_USERSPACE
FUNC_NORETURN void arch_syscall_oops(void *ssf_ptr)
{
	user_fault(K_ERR_KERNEL_OOPS);
	CODE_UNREACHABLE;
}

void z_impl_user_fault(unsigned int reason)
{
	struct arch_esf *oops_esf = _current->syscall_frame;

#ifdef CONFIG_EXCEPTION_DEBUG
	/* csf isn't populated in the syscall frame */
	if (oops_esf != NULL) {
		oops_esf->csf = NULL;
	}
#endif /* CONFIG_EXCEPTION_DEBUG */

	if (k_thread_is_user_thread(_current) && reason != K_ERR_STACK_CHK_FAIL) {
		reason = K_ERR_KERNEL_OOPS;
	}
	z_riscv_fatal_error(reason, oops_esf);
	CODE_UNREACHABLE;
}

static void z_vrfy_user_fault(unsigned int reason)
{
	z_impl_user_fault(reason);
}

#include <zephyr/syscalls/user_fault_mrsh.c>

#endif /* CONFIG_USERSPACE */
