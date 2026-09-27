/*
 * Copyright (c) 2019 Carlo Caione <ccaione@baylibre.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Kernel fatal error handler for ARM64 Cortex-A
 *
 * This module provides the z_arm64_fatal_error() routine for ARM64 Cortex-A
 * CPUs and z_arm64_do_kernel_oops() routine to manage software-generated fatal
 * exceptions
 */

#include <zephyr/debug/symtab.h>
#include <zephyr/drivers/pm_cpu_ops.h>
#include <zephyr/arch/common/exc_handle.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <kernel_internal.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/poweroff.h>
#include <kernel_arch_func.h>
#include <kernel_arch_interface.h>
#include <kernel_internal.h>
#include <zephyr/arch/exception.h>

#include "paging.h"
#ifdef CONFIG_ARM_MMU
#include "mmu.h"
#endif
#ifdef CONFIG_ARM_PAC
#include <zephyr/arch/arm64/pac.h>
#endif

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

#ifdef CONFIG_ARM64_SAFE_EXCEPTION_STACK
K_KERNEL_STACK_ARRAY_DEFINE(z_arm64_safe_exception_stacks,
				   CONFIG_MP_MAX_NUM_CPUS,
				   CONFIG_ARM64_SAFE_EXCEPTION_STACK_SIZE);

void z_arm64_safe_exception_stack_init(void)
{
	int cpu_id;
	char *safe_exc_sp;

	cpu_id = arch_curr_cpu()->id;
	safe_exc_sp = K_KERNEL_STACK_BUFFER(z_arm64_safe_exception_stacks[cpu_id]) +
		      CONFIG_ARM64_SAFE_EXCEPTION_STACK_SIZE;
	arch_curr_cpu()->arch.safe_exception_stack = (uint64_t)safe_exc_sp;
	write_sp_el0((uint64_t)safe_exc_sp);

	arch_curr_cpu()->arch.current_stack_limit = 0UL;
	arch_curr_cpu()->arch.corrupted_sp = 0UL;
}
#endif

#ifdef CONFIG_USERSPACE
Z_EXC_DECLARE(z_arm64_user_string_nlen);

static const struct z_exc_handle exceptions[] = {
	Z_EXC_HANDLE(z_arm64_user_string_nlen),
};
#endif /* CONFIG_USERSPACE */

#ifdef CONFIG_EXCEPTION_DEBUG
static void dump_esr(uint64_t esr, bool *dump_far)
{
	const char *err;

	switch (GET_ESR_EC(esr)) {
	case 0b000000: /* 0x00 */
		err = "Unknown reason";
		break;
	case 0b000001: /* 0x01 */
		err = "Trapped WFI or WFE instruction execution";
		break;
	case 0b000011: /* 0x03 */
		err = "Trapped MCR or MRC access with (coproc==0b1111) that "
		      "is not reported using EC 0b000000";
		break;
	case 0b000100: /* 0x04 */
		err = "Trapped MCRR or MRRC access with (coproc==0b1111) "
		      "that is not reported using EC 0b000000";
		break;
	case 0b000101: /* 0x05 */
		err = "Trapped MCR or MRC access with (coproc==0b1110)";
		break;
	case 0b000110: /* 0x06 */
		err = "Trapped LDC or STC access";
		break;
	case 0b000111: /* 0x07 */
		err = "Trapped access to SVE, Advanced SIMD, or "
		      "floating-point functionality";
		break;
	case 0b001100: /* 0x0c */
		err = "Trapped MRRC access with (coproc==0b1110)";
		break;
	case 0b001101: /* 0x0d */
		err = "Branch Target Exception";
		break;
	case 0b001110: /* 0x0e */
		err = "Illegal Execution state";
		break;
	case 0b010001: /* 0x11 */
		err = "SVC instruction execution in AArch32 state";
		break;
	case 0b011000: /* 0x18 */
		err = "Trapped MSR, MRS or System instruction execution in "
		      "AArch64 state, that is not reported using EC "
		      "0b000000, 0b000001 or 0b000111";
		break;
	case 0b011001: /* 0x19 */
		err = "Trapped access to SVE functionality";
		break;
	case 0b100000: /* 0x20 */
		*dump_far = true;
		err = "Instruction Abort from a lower Exception level, that "
		      "might be using AArch32 or AArch64";
		break;
	case 0b100001: /* 0x21 */
		*dump_far = true;
		err = "Instruction Abort taken without a change in Exception "
		      "level.";
		break;
	case 0b100010: /* 0x22 */
		*dump_far = true;
		err = "PC alignment fault exception.";
		break;
	case 0b100100: /* 0x24 */
		*dump_far = true;
		err = "Data Abort from a lower Exception level, that might "
		      "be using AArch32 or AArch64";
		break;
	case 0b100101: /* 0x25 */
		*dump_far = true;
		err = "Data Abort taken without a change in Exception level";
		break;
	case 0b100110: /* 0x26 */
		err = "SP alignment fault exception";
		break;
	case 0b101000: /* 0x28 */
		err = "Trapped floating-point exception taken from AArch32 "
		      "state";
		break;
	case 0b101100: /* 0x2c */
		err = "Trapped floating-point exception taken from AArch64 "
		      "state.";
		break;
	case 0b101111: /* 0x2f */
		err = "SError interrupt";
		break;
	case 0b110000: /* 0x30 */
		err = "Breakpoint exception from a lower Exception level, "
		      "that might be using AArch32 or AArch64";
		break;
	case 0b110001: /* 0x31 */
		err = "Breakpoint exception taken without a change in "
		      "Exception level";
		break;
	case 0b110010: /* 0x32 */
		err = "Software Step exception from a lower Exception level, "
		      "that might be using AArch32 or AArch64";
		break;
	case 0b110011: /* 0x33 */
		err = "Software Step exception taken without a change in "
		      "Exception level";
		break;
	case 0b110100: /* 0x34 */
		*dump_far = true;
		err = "Watchpoint exception from a lower Exception level, "
		      "that might be using AArch32 or AArch64";
		break;
	case 0b110101: /* 0x35 */
		*dump_far = true;
		err = "Watchpoint exception taken without a change in "
		      "Exception level.";
		break;
	case 0b111000: /* 0x38 */
		err = "BKPT instruction execution in AArch32 state";
		break;
	case 0b111100: /* 0x3c */
		err = "BRK instruction execution in AArch64 state.";
		break;
	case 0b011100: /* 0x1c */
		err = "FPAC - Pointer Authentication failure";
		break;
	default:
		err = "Unknown";
	}

	EXCEPTION_DUMP("ESR_ELn: 0x%016llx", esr);
	EXCEPTION_DUMP("  EC:  0x%llx (%s)", GET_ESR_EC(esr), err);
	EXCEPTION_DUMP("  IL:  0x%llx", GET_ESR_IL(esr));
	EXCEPTION_DUMP("  ISS: 0x%llx", GET_ESR_ISS(esr));
}

static void esf_dump(const struct arch_esf *esf)
{
	EXCEPTION_DUMP("x0:  0x%016llx  x1:  0x%016llx", esf->x0, esf->x1);
	EXCEPTION_DUMP("x2:  0x%016llx  x3:  0x%016llx", esf->x2, esf->x3);
	EXCEPTION_DUMP("x4:  0x%016llx  x5:  0x%016llx", esf->x4, esf->x5);
	EXCEPTION_DUMP("x6:  0x%016llx  x7:  0x%016llx", esf->x6, esf->x7);
	EXCEPTION_DUMP("x8:  0x%016llx  x9:  0x%016llx", esf->x8, esf->x9);
	EXCEPTION_DUMP("x10: 0x%016llx  x11: 0x%016llx", esf->x10, esf->x11);
	EXCEPTION_DUMP("x12: 0x%016llx  x13: 0x%016llx", esf->x12, esf->x13);
	EXCEPTION_DUMP("x14: 0x%016llx  x15: 0x%016llx", esf->x14, esf->x15);
	EXCEPTION_DUMP("x16: 0x%016llx  x17: 0x%016llx", esf->x16, esf->x17);
#ifdef CONFIG_EXTRA_EXCEPTION_INFO
	EXCEPTION_DUMP("x18: 0x%016llx  x19: 0x%016llx", esf->x18, esf->x19);
	EXCEPTION_DUMP("x20: 0x%016llx  x21: 0x%016llx", esf->x20, esf->x21);
	EXCEPTION_DUMP("x22: 0x%016llx  x23: 0x%016llx", esf->x22, esf->x23);
	EXCEPTION_DUMP("x24: 0x%016llx  x25: 0x%016llx", esf->x24, esf->x25);
	EXCEPTION_DUMP("x26: 0x%016llx  x27: 0x%016llx", esf->x26, esf->x27);
	EXCEPTION_DUMP("x28: 0x%016llx  lr:  0x%016llx", esf->x28, esf->lr);
#else
	EXCEPTION_DUMP("x18: 0x%016llx  lr:  0x%016llx", esf->x18, esf->lr);
#endif
}
#endif /* CONFIG_EXCEPTION_DEBUG */

#ifdef CONFIG_ARCH_STACKWALK
typedef bool (*arm64_stacktrace_cb)(void *cookie, unsigned long addr, void *fp);
typedef bool (*stack_verify_fn)(uintptr_t, const struct k_thread *const, const struct arch_esf *);

static inline bool is_address_mapped(uintptr_t addr)
{
#ifdef CONFIG_ARM_MMU
	uintptr_t *phys = NULL;

	return !arch_page_phys_get((void *) addr, phys);
#else
	ARG_UNUSED(addr);
	return true;
#endif
}

static inline bool in_kernel_thread_stack_bound(uintptr_t addr, const struct k_thread *const thread)
{
#ifdef CONFIG_THREAD_STACK_INFO
	uintptr_t start, end;

	start = thread->stack_info.start;
	end = Z_STACK_PTR_ALIGN(thread->stack_info.start + thread->stack_info.size);
	return (addr >= start) && (addr < end) && is_address_mapped(addr);
#elif defined(CONFIG_THREAD_LOCAL_STORAGE)
	uintptr_t end;

	end = thread->tls;
	return (addr < end) && is_address_mapped(addr);
#else
	ARG_UNUSED(thread);
	return is_address_mapped(addr);
#endif
}

#ifdef CONFIG_USERSPACE
static inline bool in_user_thread_stack_bound(uintptr_t addr, const struct k_thread *const thread)
{
	uintptr_t start, end;

	start = thread->stack_info.start - CONFIG_PRIVILEGED_STACK_SIZE;
	end = Z_STACK_PTR_ALIGN(thread->stack_info.start + thread->stack_info.size);

	return (addr >= start) && (addr < end) && is_address_mapped(addr);
}
#endif /* CONFIG_USERSPACE */

static bool in_stack_bound(uintptr_t addr, const struct k_thread *const thread,
			   const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	if (!IS_ALIGNED(addr, sizeof(uintptr_t *))) {
		return false;
	}

#ifdef CONFIG_USERSPACE
	if (k_thread_is_user_thread(thread)) {
		return in_user_thread_stack_bound(addr, thread);
	}
#endif /* CONFIG_USERSPACE */

	return in_kernel_thread_stack_bound(addr, thread);
}

static inline bool in_text_region(uintptr_t addr)
{
	return (addr >= (uintptr_t)__text_region_start) && (addr < (uintptr_t)__text_region_end)
		&& IS_ALIGNED(addr, sizeof(uint32_t));
}

static void walk_stackframe(arm64_stacktrace_cb cb, void *cookie, const struct k_thread *thread,
			    const struct arch_esf *esf, stack_verify_fn vrfy, int max_frames)
{
	/*
	 * For GCC:
	 *
	 *  ^  +-----------------+
	 *  |  |                 |
	 *  |  |                 |
	 *  |  |                 |
	 *  |  |                 |
	 *  |  | function stack  |
	 *  |  |                 |
	 *  |  |                 |
	 *  |  |                 |
	 *  |  |                 |
	 *  |  +-----------------+
	 *  |  |       LR        |
	 *  |  +-----------------+
	 *  |  |   previous FP   | <---+ FP
	 *  +  +-----------------+
	 */

	uintptr_t *fp, *last_fp = NULL;
	uintptr_t lr;

	if (esf != NULL) {
		fp = (uintptr_t *) esf->fp;
	} else if (thread == _current) {
		fp = (uintptr_t *) __builtin_frame_address(0);
	} else {
		fp = (uintptr_t *) thread->callee_saved.x29;
		if (thread->callee_saved.sp_elx == thread->callee_saved.x29) {
			/* not idle thread: show z_swap() as riscv */
			lr = thread->callee_saved.lr;
			if (in_text_region(lr) && !cb(cookie, lr, fp)) {
				return;
			}
		}
	}

	for (int i = 0; i < max_frames; i++) {
		if ((fp <= last_fp) || !vrfy((uintptr_t)fp, thread, esf)) {
			break;
		}
		lr = fp[1];
		if (!in_text_region(lr) || !cb(cookie, lr, fp)) {
			break;
		}
		last_fp = fp;
		fp = (uintptr_t *) fp[0];
	}
}

void arch_stack_walk(stack_trace_callback_fn callback_fn, void *cookie,
		     const struct k_thread *thread, const struct arch_esf *esf)
{
	if (thread == NULL) {
		/* In case `thread` is NULL, default that to `_current` and try to unwind */
		thread = _current;
	}

	walk_stackframe((arm64_stacktrace_cb)callback_fn, cookie, thread, esf, in_stack_bound,
			CONFIG_ARCH_STACKWALK_MAX_FRAMES);
}
#endif /* CONFIG_ARCH_STACKWALK */

#ifdef CONFIG_EXCEPTION_STACK_TRACE
static inline bool in_irq_stack_bound(uintptr_t addr, uint8_t cpu_id)
{
	uintptr_t start, end;

	start = (uintptr_t)K_KERNEL_STACK_BUFFER(z_interrupt_stacks[cpu_id]);
	end = start + CONFIG_ISR_STACK_SIZE;

	return (addr >= start) && (addr < end) && is_address_mapped(addr);
}

static bool in_fatal_stack_bound(uintptr_t addr, const struct k_thread *const thread,
				 const struct arch_esf *esf)
{
	if (!IS_ALIGNED(addr, sizeof(uintptr_t *))) {
		return false;
	}

	if ((thread == NULL) || arch_is_in_isr()) {
		/* We were servicing an interrupt */
		uint8_t cpu_id = IS_ENABLED(CONFIG_SMP) ? arch_curr_cpu()->id : 0U;

		return in_irq_stack_bound(addr, cpu_id);
	}

	return in_stack_bound(addr, thread, esf);
}

static bool print_trace_address(void *arg, unsigned long lr, void *fp)
{
	int *i = arg;
#ifdef CONFIG_SYMTAB
	uint32_t offset = 0;
	const char *name = symtab_find_symbol_name(lr, &offset);

	EXCEPTION_DUMP("     %d: fp: 0x%016llx lr: 0x%016lx [%s+0x%x]",
			(*i)++, (uint64_t)fp, lr, name, offset);
#else
	EXCEPTION_DUMP("     %d: fp: 0x%016llx lr: 0x%016lx",
			(*i)++, (uint64_t)fp, lr);
#endif /* CONFIG_SYMTAB */

	return true;
}

static void esf_unwind(const struct arch_esf *esf)
{
	int i = 0;

	EXCEPTION_DUMP("");
	EXCEPTION_DUMP("call trace:");
	walk_stackframe(print_trace_address, &i, _current, esf, in_fatal_stack_bound,
			CONFIG_ARCH_STACKWALK_MAX_FRAMES);
	EXCEPTION_DUMP("");
}
#endif /* CONFIG_EXCEPTION_STACK_TRACE */

static void esf_fatal_error(unsigned int reason, struct arch_esf *esf)
{
#ifdef CONFIG_EXCEPTION_DEBUG
	if (esf != NULL) {
		esf_dump(esf);
	}

#ifdef CONFIG_EXCEPTION_STACK_TRACE
	esf_unwind(esf);
#endif /* CONFIG_EXCEPTION_STACK_TRACE */
#endif /* CONFIG_EXCEPTION_DEBUG */

	z_fatal_error(reason, esf);
}

#ifdef CONFIG_ARM64_STACK_PROTECTION
static bool z_arm64_stack_corruption_check(struct arch_esf *esf, uint64_t esr, uint64_t far)
{
	uint64_t sp, sp_limit, guard_start;
	/* 0x25 means data abort from current EL */
	if (GET_ESR_EC(esr) == 0x25) {
		sp_limit = arch_curr_cpu()->arch.current_stack_limit;
		guard_start = sp_limit - Z_ARM64_STACK_GUARD_SIZE;
		sp = arch_curr_cpu()->arch.corrupted_sp;
		if ((sp != 0 && sp <= sp_limit) || (guard_start <= far && far <= sp_limit)) {
#ifdef CONFIG_FPU_SHARING
			/*
			 * We are in exception stack, and now we are sure the stack does overflow,
			 * so flush the fpu context to its owner, and then set no fpu trap to avoid
			 * a new nested exception triggered by FPU accessing (var_args).
			 */
			arch_flush_local_fpu();
			write_cpacr_el1(read_cpacr_el1() | CPACR_EL1_FPEN);
#endif
			arch_curr_cpu()->arch.corrupted_sp = 0UL;
			EXCEPTION_DUMP("STACK OVERFLOW FROM KERNEL,"
				" SP: 0x%llx OR FAR: 0x%llx INVALID,"
				" SP LIMIT: 0x%llx", sp, far, sp_limit);
			return true;
		}
	}
#ifdef CONFIG_USERSPACE
	else if (k_thread_is_user_thread(_current) && GET_ESR_EC(esr) == 0x24) {
		sp_limit = (uint64_t)_current->stack_info.start;
		guard_start = sp_limit - CONFIG_PRIVILEGED_STACK_SIZE - Z_ARM64_STACK_GUARD_SIZE;
		sp = esf->sp;
		if (sp <= sp_limit || (guard_start <= far && far <= sp_limit)) {
			EXCEPTION_DUMP("STACK OVERFLOW FROM USERSPACE,"
					"SP: 0x%llx OR FAR: 0x%llx INVALID,"
					" SP LIMIT: 0x%llx", sp, far, sp_limit);
			return true;
		}
	}
#endif
	return false;
}
#endif

/**
 * @brief Check if exception is a BTI violation
 */
static bool is_bti_violation(uint64_t esr)
{
#ifdef CONFIG_ARM_BTI
	/* BTI violations have Exception Class 0x0d */
	return (GET_ESR_EC(esr) == 0x0d);
#else
	ARG_UNUSED(esr);
	return false;
#endif
}

/**
 * @brief Check if exception is a PAC authentication failure
 *
 * PAC authentication failures typically manifest as FPAC exceptions
 * with Exception Class (EC) 0x1c.
 */
#ifdef CONFIG_MEM_WRITE_FAULT_HOOK
/* a data abort caused by a write to a page the translation table protects */
static bool is_write_permission_fault(uint64_t esr)
{
	uint64_t ec = GET_ESR_EC(esr);
	uint64_t iss = GET_ESR_ISS(esr);

	/* data abort from a lower or the current exception level */
	if ((ec != 0x24) && (ec != 0x25)) {
		return false;
	}

	/* WnR set and a permission fault status code (0b0011LL) */
	return ((iss & BIT(6)) != 0) && ((iss & 0x3c) == 0x0c);
}
#endif /* CONFIG_MEM_WRITE_FAULT_HOOK */

static bool is_pac_failure(uint64_t esr, uint64_t far)
{
#ifdef CONFIG_ARM_PAC
	uint64_t ec = GET_ESR_EC(esr);

	/* Check for FPAC exception (EC 0x1c) - dedicated PAC authentication failure */
	if (ec == 0x1c) {
		return true;
	}
#else
	ARG_UNUSED(esr);
	ARG_UNUSED(far);
#endif
	return false;
}

/**
 * @brief Handle PACBTI-related exceptions
 *
 * @param esf Exception stack frame
 * @param esr Exception syndrome register value
 * @param far Fault address register value
 * @return true if this was a PACBTI exception and was handled, false otherwise
 */
static bool z_arm64_handle_pacbti_exception(struct arch_esf *esf, uint64_t esr, uint64_t far)
{
	ARG_UNUSED(esf);

	if (is_pac_failure(esr, far)) {
		EXCEPTION_DUMP("PAC AUTHENTICATION FAILURE");
		EXCEPTION_DUMP("This indicates a potential ROP/JOP attack or corrupted pointer");
#ifdef CONFIG_THREAD_NAME
		EXCEPTION_DUMP("Thread: %s", _current ? _current->name : "unknown");
#else
		EXCEPTION_DUMP("Thread: %p", _current);
#endif
		return true;  /* Treat as fatal */
	}

	if (is_bti_violation(esr)) {
		EXCEPTION_DUMP("BTI VIOLATION - Indirect branch to invalid target");
		EXCEPTION_DUMP("This indicates a potential JOP attack or software bug");
#ifdef CONFIG_THREAD_NAME
		EXCEPTION_DUMP("Thread: %s", _current ? _current->name : "unknown");
#else
		EXCEPTION_DUMP("Thread: %p", _current);
#endif
		return true;  /* Treat as fatal */
	}

	return false;
}

static bool is_recoverable(struct arch_esf *esf, uint64_t esr, uint64_t far,
			   uint64_t elr)
{
	ARG_UNUSED(esr);
	ARG_UNUSED(far);
	ARG_UNUSED(elr);

	if (!esf) {
		return false;
	}

#ifdef CONFIG_USERSPACE
	for (int i = 0; i < ARRAY_SIZE(exceptions); i++) {
		/* Mask out instruction mode */
		uint64_t start = (uint64_t)exceptions[i].start;
		uint64_t end = (uint64_t)exceptions[i].end;

		if (esf->elr >= start && esf->elr < end) {
			esf->elr = (uint64_t)(exceptions[i].fixup);
			return true;
		}
	}
#endif

	return false;
}

#if defined(CONFIG_EXCEPTION_DEBUG) && defined(CONFIG_ARM_MMU)
static void dump_ptable_walk(uintptr_t addr)
{
	uint64_t ttbr0 = read_ttbr0_el1();
	uint64_t *table = (uint64_t *)(ttbr0 & PTE_PHYSADDR_MASK);
	unsigned int level = BASE_XLAT_LEVEL;

	EXCEPTION_DUMP("PTE walk for 0x%lx (TTBR0=0x%016llx):",
		       (unsigned long)addr, ttbr0);

	for (;;) {
		unsigned int idx = XLAT_TABLE_VA_IDX(addr, level);
		uint64_t pte = table[idx];

		EXCEPTION_DUMP("  L%d[%03d] @ %p = 0x%016llx",
			       level, idx, &table[idx], pte);

		if ((pte & PTE_DESC_TYPE_MASK) == 0) {
			break;
		}
		if (level == XLAT_LAST_LEVEL || (pte & PTE_DESC_TYPE_MASK) != PTE_TABLE_DESC) {
			EXCEPTION_DUMP("    %s AP=%s%s%s%s",
				level == XLAT_LAST_LEVEL ? "page" : "block",
				(pte & PTE_BLOCK_DESC_AP_ELx) ? "ELx" : "EL_higher",
				(pte & PTE_BLOCK_DESC_AP_RO)  ? " RO" : " RW",
				(pte & PTE_BLOCK_DESC_NG)     ? " nG" : " G",
				(pte & PTE_BLOCK_DESC_AF)     ? " AF" : "");
			break;
		}
		table = (uint64_t *)(pte & PTE_PHYSADDR_MASK);
		level++;
	}
}
#endif

#ifdef CONFIG_SIGNAL_FAULT
/* PSTATE.BTYPE: the resume in z_sig_fault_entry() is not a branch */
#define SPSR_BTYPE_MASK (3ULL << 10)

/* a fault taken at EL0 generates the signal Linux generates for it */
static bool user_fault_signal(struct arch_esf *esf, uint64_t esr, uint64_t far)
{
	int signo = K_SIG_SEGV;
	int code;
	void *addr = (void *)far;
	uint64_t fsc = esr & 0x3fULL;

	switch (GET_ESR_EC(esr)) {
	case 0x20: /* instruction abort */
	case 0x24: /* data abort */
		if (fsc == 0x21U) {
			signo = K_SIG_BUS;
			code = K_BUS_ADRALN;
		} else if (fsc == 0x10U) {
			signo = K_SIG_BUS;
			code = K_BUS_OBJERR;
		} else {
			/* address size and translation faults: nothing mapped there */
			code = (fsc < 0x08U) ? K_SEGV_MAPERR : K_SEGV_ACCERR;
		}
		break;
	case 0x22: /* PC alignment */
		signo = K_SIG_BUS;
		code = K_BUS_ADRALN;
		break;
	case 0x26: /* SP alignment */
		signo = K_SIG_BUS;
		code = K_BUS_ADRALN;
		addr = (void *)read_sp_el0();
		break;
	case 0x00: /* unknown reason: an undefined instruction */
	case 0x0d: /* branch target identification */
	case 0x18: /* trapped system register access */
		signo = K_SIG_ILL;
		code = K_ILL_ILLOPC;
		addr = (void *)esf->elr;
		break;
	case 0x0e: /* illegal execution state */
		signo = K_SIG_ILL;
		code = K_ILL_ILLOPN;
		addr = (void *)esf->elr;
		break;
	case 0x15: /* an SVC that is not a system call */
		signo = K_SIG_ILL;
		code = K_ILL_ILLTRP;
		addr = (void *)esf->elr;
		break;
	case 0x2c: /* trapped floating-point exception */
		signo = K_SIG_FPE;
		code = K_FPE_FLTINV;
		addr = (void *)esf->elr;
		break;
	case 0x3c: /* BRK */
		signo = K_SIG_TRAP;
		code = K_TRAP_BRKPT;
		addr = (void *)esf->elr;
		break;
	default:
		return false;
	}

	if (!z_sig_fault(signo, code, addr)) {
		return false;
	}

	esf->elr = (uint64_t)(uintptr_t)z_sig_fault_entry;
	esf->spsr &= ~SPSR_BTYPE_MASK;

	return true;
}
#endif /* CONFIG_SIGNAL_FAULT */

static void arm64_fatal_error(unsigned int reason, struct arch_esf *esf, bool allow_demand_paging)
{
	uint64_t esr = 0;
	uint64_t elr = 0;
	uint64_t far = 0;
	uint64_t el;
#ifdef CONFIG_SIGNAL_FAULT
	/* the stack overflow check below may turn a fault into K_ERR_STACK_CHK_FAIL */
	bool cpu_fault = (reason == K_ERR_CPU_EXCEPTION);
#endif /* CONFIG_SIGNAL_FAULT */

	if (reason != K_ERR_SPURIOUS_IRQ) {
		el = read_currentel();

		switch (GET_EL(el)) {
		case MODE_EL1:
			esr = read_esr_el1();
			far = read_far_el1();
			elr = read_elr_el1();
			break;
#if !defined(CONFIG_ARMV8_R)
		case MODE_EL3:
			esr = read_esr_el3();
			far = read_far_el3();
			elr = read_elr_el3();
			break;
#endif /* CONFIG_ARMV8_R */
		default:
			/* The fault registers are not read at other exception levels */
			break;
		}

#ifdef CONFIG_ARM64_STACK_PROTECTION
		if (z_arm64_stack_corruption_check(esf, esr, far)) {
			reason = K_ERR_STACK_CHK_FAIL;
		}
#endif

		/* Check for PACBTI-related exceptions */
		if (z_arm64_handle_pacbti_exception(esf, esr, far)) {
			reason = K_ERR_CPU_EXCEPTION;
		}

#ifdef CONFIG_MEM_WRITE_FAULT_HOOK
		if (allow_demand_paging && (reason != K_ERR_STACK_CHK_FAIL) &&
		    is_write_permission_fault(esr) && z_mem_write_fault((void *)far)) {
			return;
		}
#endif /* CONFIG_MEM_WRITE_FAULT_HOOK */

		if (IS_ENABLED(CONFIG_DEMAND_PAGING) && allow_demand_paging &&
		    reason != K_ERR_STACK_CHK_FAIL && z_arm64_do_demand_paging(esf, esr, far)) {
			return;
		}

#ifdef CONFIG_SIGNAL_FAULT
		if (cpu_fault && (esf != NULL) && ((esf->spsr & SPSR_MODE_MASK) == 0U) &&
		    user_fault_signal(esf, esr, far)) {
			return;
		}
#endif /* CONFIG_SIGNAL_FAULT */

		if (GET_EL(el) != MODE_EL0) {
#ifdef CONFIG_EXCEPTION_DEBUG
			bool dump_far = false;

			EXCEPTION_DUMP("ELR_ELn: 0x%016llx", elr);

			dump_esr(esr, &dump_far);

			if (dump_far) {
				EXCEPTION_DUMP("FAR_ELn: 0x%016llx", far);
#ifdef CONFIG_ARM_MMU
				dump_ptable_walk(far);
#endif
			}

			EXCEPTION_DUMP("TPIDRRO: 0x%016llx", read_tpidrro_el0());
#endif /* CONFIG_EXCEPTION_DEBUG */

			if (is_recoverable(esf, esr, far, elr) &&
			    reason != K_ERR_STACK_CHK_FAIL) {
				return;
			}
		}
	}

	esf_fatal_error(reason, esf);
}

void z_arm64_fatal_error(unsigned int reason, struct arch_esf *esf)
{
	arm64_fatal_error(reason, esf, false);
}

void z_arm64_sync_exc_fatal(unsigned int reason, struct arch_esf *esf)
{
	arm64_fatal_error(reason, esf, true);
}

/**
 * @brief Handle a software-generated fatal exception
 * (e.g. kernel oops, panic, etc.).
 *
 * @param esf exception frame
 */
void z_arm64_do_kernel_oops(struct arch_esf *esf)
{
	/* x8 holds the exception reason */
	unsigned int reason = esf->x8;

#if defined(CONFIG_USERSPACE)
	/*
	 * User mode is only allowed to induce oopses and stack check
	 * failures via software-triggered system fatal exceptions.
	 */
	if (k_thread_is_user_thread(_current) && reason != K_ERR_STACK_CHK_FAIL) {
		reason = K_ERR_KERNEL_OOPS;
	}
#endif

	z_arm64_fatal_error(reason, esf);
}

#ifdef CONFIG_USERSPACE
FUNC_NORETURN void arch_syscall_oops(void *ssf_ptr)
{
	/* raised inside a system call: the syndrome registers hold an earlier exception */
	esf_fatal_error(K_ERR_KERNEL_OOPS, ssf_ptr);
	CODE_UNREACHABLE;
}
#endif

#if defined(CONFIG_PM_CPU_OPS_PSCI)
FUNC_NORETURN void arch_system_halt(unsigned int reason)
{
	ARG_UNUSED(reason);

	(void)arch_irq_lock();

#ifdef CONFIG_POWEROFF
	sys_poweroff();
#endif /* CONFIG_POWEROFF */

	for (;;) {
		/* Spin endlessly as fallback */
	}
}
#endif
