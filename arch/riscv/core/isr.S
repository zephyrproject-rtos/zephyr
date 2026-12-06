/*
 * Copyright (c) 2016 Jean-Paul Etienne <fractalclone@gmail.com>
 * Copyright (c) 2018 Foundries.io Ltd
 * Copyright (c) 2020 BayLibre, SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <offsets_short.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>
#include <zephyr/syscall.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/arch/riscv/irq.h>
#include <zephyr/arch/riscv/syscall.h>
#include "asm_macros.inc"

#ifdef CONFIG_RISCV_SOC_HAS_ISR_STACKING
#include <soc_isr_stacking.h>
#endif

#ifdef CONFIG_RISCV_SOC_HAS_SYSCALL_INTMASK
#include <soc_syscall.h>
#endif

/*
* Privilege-level abstractions. When CONFIG_RISCV_S_MODE is set the
* kernel runs in Supervisor mode and must use S-mode CSRs. Otherwise
* it runs in Machine mode and uses M-mode CSRs.
*/
#ifdef CONFIG_RISCV_S_MODE
#define RV_SCRATCH   sscratch
#define RV_CAUSE     scause
#define RV_EPC       sepc
#define RV_IE        sie
#define RV_IEH       sieh
#define RV_STATUS    sstatus
#define RV_TVAL      stval
#define STATUS_IE    SSTATUS_SIE
#define STATUS_PP    SSTATUS_SPP
#define STATUS_PIE   SSTATUS_SPIE
#define TRAP_RET     sret
/*
 * In S-mode, ecall (cause=9) is kept in M-mode for SBI.  ARCH_EXCEPT in
 * kernel context uses ebreak (cause=3, breakpoint) which IS delegated to
 * S-mode.  The is_kernel_syscall handler below recognises this via t0==0
 * (RV_ECALL_RUNTIME_EXCEPT) and reads the reason from saved a0.
 */
#define EXC_SYSCALL  RISCV_EXC_BREAKPOINT
#else
#define RV_SCRATCH   mscratch
#define RV_CAUSE     mcause
#define RV_EPC       mepc
#define RV_IE        mie
#define RV_IEH       mieh
#define RV_STATUS    mstatus
#define RV_TVAL      mtval
#define STATUS_IE    MSTATUS_IEN
#define STATUS_PP    MSTATUS_MPP
#define STATUS_PIE   MSTATUS_MPIE
#define TRAP_RET     mret
#define EXC_SYSCALL  RISCV_EXC_ECALLM
#endif


/* Convenience macro for loading/storing register states. */
#define DO_CALLER_SAVED(op) \
	RV_E(	op t0, __struct_arch_esf_t0_OFFSET(sp)	);\
	RV_E(	op t1, __struct_arch_esf_t1_OFFSET(sp)	);\
	RV_E(	op t2, __struct_arch_esf_t2_OFFSET(sp)	);\
	RV_I(	op t3, __struct_arch_esf_t3_OFFSET(sp)	);\
	RV_I(	op t4, __struct_arch_esf_t4_OFFSET(sp)	);\
	RV_I(	op t5, __struct_arch_esf_t5_OFFSET(sp)	);\
	RV_I(	op t6, __struct_arch_esf_t6_OFFSET(sp)	);\
	RV_E(	op a0, __struct_arch_esf_a0_OFFSET(sp)	);\
	RV_E(	op a1, __struct_arch_esf_a1_OFFSET(sp)	);\
	RV_E(	op a2, __struct_arch_esf_a2_OFFSET(sp)	);\
	RV_E(	op a3, __struct_arch_esf_a3_OFFSET(sp)	);\
	RV_E(	op a4, __struct_arch_esf_a4_OFFSET(sp)	);\
	RV_E(	op a5, __struct_arch_esf_a5_OFFSET(sp)	);\
	RV_I(	op a6, __struct_arch_esf_a6_OFFSET(sp)	);\
	RV_I(	op a7, __struct_arch_esf_a7_OFFSET(sp)	);\
	RV_E(	op ra, __struct_arch_esf_ra_OFFSET(sp)	)

#ifdef CONFIG_EXCEPTION_DEBUG
/*
 * Convenience macro for storing callee saved register [s0 - s11] states.
 * Note: s0 is callee-saved and the exception entry code already saved it
 * in struct arch_esf so it could be used as the current CPU pointer.
 * Also stores address of csf to the esf. Clobbers t0.
 */
#define STORE_CALLEE_SAVED(esf) \
		lr t0, __struct_arch_esf_s0_OFFSET(esf);\
	RV_E(	sr t0, ___callee_saved_t_s0_OFFSET(sp)		);\
	RV_E(	sr s1, ___callee_saved_t_s1_OFFSET(sp)		);\
	RV_I(	sr s2, ___callee_saved_t_s2_OFFSET(sp)		);\
	RV_I(	sr s3, ___callee_saved_t_s3_OFFSET(sp)		);\
	RV_I(	sr s4, ___callee_saved_t_s4_OFFSET(sp)		);\
	RV_I(	sr s5, ___callee_saved_t_s5_OFFSET(sp)		);\
	RV_I(	sr s6, ___callee_saved_t_s6_OFFSET(sp)		);\
	RV_I(	sr s7, ___callee_saved_t_s7_OFFSET(sp)		);\
	RV_I(	sr s8, ___callee_saved_t_s8_OFFSET(sp)		);\
	RV_I(	sr s9, ___callee_saved_t_s9_OFFSET(sp)		);\
	RV_I(	sr s10, ___callee_saved_t_s10_OFFSET(sp)	);\
	RV_I(	sr s11, ___callee_saved_t_s11_OFFSET(sp)	);\
		sr sp __struct_arch_esf_csf_OFFSET(esf)
#endif /* CONFIG_EXCEPTION_DEBUG */

	.macro get_current_cpu dst
#if defined(CONFIG_SMP) || defined(CONFIG_USERSPACE)
	csrr \dst, RV_SCRATCH
#else
	la \dst, _kernel + ___kernel_t_cpus_OFFSET
#endif
	.endm

/* imports */
#if defined(CONFIG_GEN_SW_ISR_TABLE)
GDATA(_sw_isr_table)
#endif
GDATA(_kernel)
GTEXT(__soc_handle_irq)
GTEXT(z_riscv_fault)
GTEXT(z_irq_spurious)
#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
GTEXT(__soc_save_context)
GTEXT(__soc_restore_context)
#endif /* CONFIG_RISCV_SOC_CONTEXT_SAVE */

GTEXT(z_riscv_fatal_error)
GTEXT(z_get_next_switch_handle)
GTEXT(z_riscv_switch)
GTEXT(z_riscv_thread_start)
#ifdef CONFIG_RISCV_MMU
GTEXT(z_riscv_userspace_enter)
#endif
#ifdef CONFIG_PROCESS_VM
GTEXT(z_riscv_fork_resume)
#endif

#ifdef CONFIG_TRACING
GTEXT(sys_trace_isr_enter)
GTEXT(sys_trace_isr_exit)
#endif

#ifdef CONFIG_USERSPACE
GDATA(_k_syscall_table)
#endif

#ifdef CONFIG_RISCV_SOC_HAS_CUSTOM_IRQ_HANDLING
GTEXT(__soc_handle_all_irqs)
#endif

#ifdef CONFIG_CUSTOM_STACK_GUARD
GTEXT(z_riscv_custom_stack_guard_enable)
GTEXT(z_riscv_custom_stack_guard_disable)
#endif /* CONFIG_CUSTOM_STACK_GUARD */

#if defined(CONFIG_SYSCALL_RETURN_HOOK) && defined(CONFIG_USERSPACE)
GTEXT(z_sig_handle)
#endif

#ifdef CONFIG_RISCV_NESTED_INTERRUPTS
#ifdef CONFIG_RISCV_HAS_CUSTOM_NESTED_INTERRUPTS
#include <custom_nested_irq.inc>
#else
/*
 * The interrupts each standard interrupt masks, in the priority order of the
 * RISC-V privileged architecture specification: MEI > MSI > MTI > SEI > SSI >
 * STI > LCOFI. MEI and SEI do not mask themselves, letting the next level
 * interrupt controller decide what may preempt.
 */
.balign 4
SECTION_VAR(RODATA, riscv_irq_mask_table)
	.word 0x0000	/*  0: Reserved */
	.word 0x2022	/*  1: SSI masks SSI, STI, LCOFI */
	.word 0x0000	/*  2: Reserved */
	.word 0x22aa	/*  3: MSI masks MSI, MTI, SEI, SSI, STI, LCOFI */
	.word 0x0000	/*  4: Reserved */
	.word 0x2020	/*  5: STI masks STI, LCOFI */
	.word 0x0000	/*  6: Reserved */
	.word 0x22a2	/*  7: MTI masks MTI, SEI, SSI, STI, LCOFI */
	.word 0x0000	/*  8: Reserved */
	.word 0x2022	/*  9: SEI masks SSI, STI, LCOFI */
	.word 0x0000	/* 10: Reserved */
	.word 0x22aa	/* 11: MEI masks MSI, MTI, SEI, SSI, STI, LCOFI */
	.word 0x0000	/* 12: Reserved */
	.word 0x2000	/* 13: LCOFI masks LCOFI */
	.word 0x0000	/* 14: Reserved */
	.word 0x0000	/* 15: Reserved */
#endif /* CONFIG_RISCV_HAS_CUSTOM_NESTED_INTERRUPTS */
#endif /* CONFIG_RISCV_NESTED_INTERRUPTS */

/* exports */
GTEXT(_isr_wrapper)

/* use ABI name of registers for the sake of simplicity */

/*
 * Generic architecture-level IRQ handling, along with callouts to
 * SoC-specific routines.
 *
 * Architecture level IRQ handling includes basic context save/restore
 * of standard registers and calling ISRs registered at Zephyr's driver
 * level.
 *
 * Since RISC-V does not completely prescribe IRQ handling behavior,
 * implementations vary (some implementations also deviate from
 * what standard behavior is defined). Hence, the arch level code expects
 * the following functions to be provided at the SOC level:
 *
 *     - __soc_handle_irq: handle SoC-specific details for a pending IRQ
 *       (e.g. clear a pending bit in a SoC-specific register)
 *
 * If CONFIG_RISCV_SOC_CONTEXT_SAVE=y, calls to SoC-level context save/restore
 * routines are also made here. For details, see the Kconfig help text.
 */

/*
 * Handler called upon each exception/interrupt/fault
 */
SECTION_FUNC(exception.entry, _isr_wrapper)

/* Provide requested alignment, which depends e.g. on MTVEC format */
.balign CONFIG_RISCV_TRAP_HANDLER_ALIGNMENT

#ifdef CONFIG_USERSPACE
	/* retrieve address of _current_cpu preserving s0 */
	csrrw s0, RV_SCRATCH, s0

	/* preserve t0 and t1 temporarily */
	sr t0, _curr_cpu_arch_user_exc_tmp0(s0)
	sr t1, _curr_cpu_arch_user_exc_tmp1(s0)

	/* determine if we come from user space */
	csrr t0, RV_STATUS
	li t1, STATUS_PP
	and t0, t0, t1
	bnez t0, 1f

	/* in user space we were: switch to our privileged stack */
	mv t0, sp
	lr sp, _curr_cpu_arch_user_exc_sp(s0)

	/* Save user stack value. Coming from user space, we know this
	 * can't overflow the privileged stack. The esf will be allocated
	 * later but it is safe to store our saved user sp here. */
	sr t0, (-__struct_arch_esf_SIZEOF + __struct_arch_esf_sp_OFFSET)(sp)

#ifdef CONFIG_RISCV_MMU
	/* Switch to kernel address space before touching any kernel data. */
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	/* the kernel's view of the current thread's address space */
	lr t1, ___cpu_t_current_OFFSET(s0)
	lr t1, _thread_offset_to_ksatp(t1)
#else
	la t1, z_riscv_kernel_satp_val
	lr t1, 0(t1)
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */
	csrw satp, t1
	RISCV_MMU_SWITCH_FENCE
#endif /* CONFIG_RISCV_MMU */

	/* Make sure tls pointer is sane */
	lr t0, ___cpu_t_current_OFFSET(s0)
	lr tp, _thread_offset_to_tls(t0)

	/* Make sure global pointer is sane */
#ifdef CONFIG_RISCV_GP
	.option push
	.option norelax
	la gp, __global_pointer$
	.option pop
#elif defined(CONFIG_RISCV_CURRENT_VIA_GP)
	lr gp, ___cpu_t_current_OFFSET(s0)
#endif /* CONFIG_RISCV_GP / CONFIG_RISCV_CURRENT_VIA_GP */

	/* Clear our per-thread usermode flag */
	lui t0, %tprel_hi(is_user_mode)
	add t0, t0, tp, %tprel_add(is_user_mode)
	sb zero, %tprel_lo(is_user_mode)(t0)
1:
	/* retrieve original t0/t1 values */
	lr t0, _curr_cpu_arch_user_exc_tmp0(s0)
	lr t1, _curr_cpu_arch_user_exc_tmp1(s0)

	/* retrieve original s0 and restore _current_cpu in RV_SCRATCH */
	csrrw s0, RV_SCRATCH, s0
#endif

#ifdef CONFIG_RISCV_SOC_HAS_ISR_STACKING
	SOC_ISR_SW_STACKING
#else
	/* Save caller-saved registers on current thread stack. */
	addi sp, sp, -__struct_arch_esf_SIZEOF
	DO_CALLER_SAVED(sr)		;
#endif /* CONFIG_RISCV_SOC_HAS_ISR_STACKING */

	/* Save s0 in the esf and load it with &_current_cpu. */
	sr s0, __struct_arch_esf_s0_OFFSET(sp)
	get_current_cpu s0

#ifdef CONFIG_CLIC_SUPPORT_INTERRUPT_LEVEL
	/* Save RV_CAUSE register */
	csrr t0, RV_CAUSE
	sr t0, __struct_arch_esf_mcause_OFFSET(sp)
#endif /* CONFIG_CLIC_SUPPORT_INTERRUPT_LEVEL */

	/* Save RV_EPC register */
	csrr t0, RV_EPC
	sr t0, __struct_arch_esf_mepc_OFFSET(sp)

	/* Save RV_STATUS register */
	csrr t2, RV_STATUS
	sr t2, __struct_arch_esf_mstatus_OFFSET(sp)

#if defined(CONFIG_FPU_SHARING)
	/* determine if FPU access was disabled */
	li t1, MSTATUS_FS
	and t1, t1, t2
	bnez t1, no_fp
	/* determine if this is an Illegal Instruction exception */
	csrr t2, RV_CAUSE
	li t1, CONFIG_RISCV_MCAUSE_EXCEPTION_MASK
	and t2, t2, t1
	li t1, 2		/* 2 = illegal instruction */
	bne t1, t2, no_fp
	/* determine if we trapped on an FP instruction. */
	csrr t2, RV_TVAL	/* get faulting instruction */
#ifdef CONFIG_RISCV_NO_MTVAL_ON_FP_TRAP
	/*
	 * Some implementations may not support MTVAL in this capacity.
	 * Notably QEMU when a CSR instruction is involved.
	 */
	bnez t2, 1f
#ifdef CONFIG_RISCV_NO_MTVAL_ON_FP_TRAP_UNALIGNED
	/* The CPU may not be capable of loading an unaligned instruction with lw,
	 * but would've been capable of executing it.
	 */
	/* Check if instruction is word-aligned */
	andi t2, t0, 3
	beqz t2, 2f
	/* Instruction is not aligned, fetch each halfword separately and concat into instruction */
	lhu t2, 2(t0)
	slli t2, t2, 16
	lhu t1, 0(t0)
	or t2, t2, t1
	j 1f
2:
#endif
	lw t2, 0(t0)		/* t0 = RV_EPC */
1:
#endif
	/* Move to RVC check if the instruction is not 32-bit encoded */
	andi t0, t2, 3
	xori t0, t0, 3
	bnez t0, 2f		/* not a 32-bit encoding, RVC check below */

	/* RISC-V base floating-point opcodes are 7 bits long. We map them
	 * into a 32-bit O(1) lookup table by shifting the opcode right by 2.
	 *
	 * Opcodes and their resulting lookup bit indices:
	 * Major FP opcodes:
	 * 0000111 = LOAD-FP  >> 2 -> 1
	 * 0100111 = STORE-FP >> 2 -> 9
	 * 1000011 = MADD     >> 2 -> 16
	 * 1000111 = MSUB     >> 2 -> 17
	 * 1001011 = NMSUB    >> 2 -> 18
	 * 1001111 = NMADD    >> 2 -> 19
	 * 1010011 = OP-FP    >> 2 -> 20
	 *
	 * Combined Bitmask: 0x001F0202
	 *
	 * When funct3 is not 1, 2, 3 or 4, 0*00111 is not floating point
	 * Combined Bitmask in this case: 0x001F0000
	 */
	/* 1. Preparing the Bitmask (Done first for efficient register usage) */
	/* Lower 12 bit masks should be 0 for vector instructions */
	li t0, 0x3c3c
	srli t1, t2, 12
	andi t1, t1, 7
	srl t0, t0, t1
	andi t0, t0, 0x202 /* 0 for vector instructions with opcode 0b0*00111 */
	li   t1, 0x001F0000 /* Load the pre-calculated O(1) upper 20 bits of FP opcode bitmask */
	or t1, t1, t0       /* Final bitmask which accounts for vector instructions */

	/* 2. Perform the O(1) branchless lookup */
	srli t0, t2, 2
	andi t0, t0, 0x1f
	srl  t1, t1, t0		/* bit 0 set = FP major opcode */
	andi t1, t1, 1
	bnez t1, is_fp
	/*
	 * The FRCSR, FSCSR, FRRM, FSRM, FSRMI, FRFLAGS, FSFLAGS and FSFLAGSI
	 * are in fact CSR instructions targeting the fcsr, frm and fflags
	 * registers. They should be caught as FPU instructions as well.
	 *
	 * CSR format: csr#[31-20] src[19-15] op[14-12] dst[11-7] SYSTEM[6-0]
	 * SYSTEM = 0b1110011, op = 0b.xx where xx is never 0
	 * The csr# of interest are: 1=fflags, 2=frm, 3=fcsr
	 */
	/* t0 holds t2[6:2]. Check for SYSTEM opcode (28) since its verified t2[1:0] == 0b11 */
	xori t1, t0, 0b11100
	bnez t1, 2f		/* not a CSR insn */
	srli t0, t2, 12
	andi t0, t0, 0x3
	beqz t0, 2f		/* not a CSR insn */
	srli t0, t2, 20		/* isolate the csr register number */
	beqz t0, 2f		/* 0=ustatus */
	andi t0, t0, ~0x3	/* 1=fflags, 2=frm, 3=fcsr */
#if !defined(CONFIG_RISCV_ISA_EXT_C)
	bnez t0, no_fp
#else
	beqz t0, is_fp
2:	/* remaining non RVC (0b11) and RVC with 0b01 are not FP instructions */
	andi t1, t2, 1
	bnez t1, no_fp
	/*
	 * 001...........00 = C.FLD    RV32/64  (RV128 = C.LQ)
	 * 001...........10 = C.FLDSP  RV32/64  (RV128 = C.LQSP)
	 * 011...........00 = C.FLW    RV32     (RV64/128 = C.LD)
	 * 011...........10 = C.FLWSPP RV32     (RV64/128 = C.LDSP)
	 * 101...........00 = C.FSD    RV32/64  (RV128 = C.SQ)
	 * 101...........10 = C.FSDSP  RV32/64  (RV128 = C.SQSP)
	 * 111...........00 = C.FSW    RV32     (RV64/128 = C.SD)
	 * 111...........10 = C.FSWSP  RV32     (RV64/128 = C.SDSP)
	 *
	 * so must be .01............. on RV64 and ..1............. on RV32.
	 */
	srli t0, t2, 8
#if defined(CONFIG_64BIT)
	andi t1, t0, 0b01100000
	xori t1, t1, 0b00100000
	bnez t1, no_fp
#else
	andi t1, t0, 0b00100000
	beqz t1, no_fp
#endif
#endif /* CONFIG_RISCV_ISA_EXT_C */

is_fp:	/* Process the FP trap and quickly return from exception */
	la ra, fp_trap_exit
	mv a0, sp
	tail z_riscv_fpu_trap
2:
no_fp:	/* increment _current->arch.exception_depth */
	lr t0, ___cpu_t_current_OFFSET(s0)
	lb t1, _thread_offset_to_exception_depth(t0)
	add t1, t1, 1
	sb t1, _thread_offset_to_exception_depth(t0)

	/* configure the FPU for exception mode */
	call z_riscv_fpu_enter_exc
#endif /* CONFIG_FPU_SHARING */

#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
	/* Handle context saving at SOC level. */
	addi a0, sp, __struct_arch_esf_soc_context_OFFSET
	jal ra, __soc_save_context
#endif /* CONFIG_RISCV_SOC_CONTEXT_SAVE */

	/*
	 * Check if exception is the result of an interrupt or not.
	 * Following the RISC-V architecture spec, the MSB
	 * of the RV_CAUSE register is used to indicate whether an exception
	 * is the result of an interrupt or an exception/fault.
	 */
	csrr t0, RV_CAUSE
	bltz t0, is_interrupt

	/*
	 * If the exception is the result of an ECALL, check whether to
	 * perform a context-switch or an IRQ offload. Otherwise call z_riscv_fault
	 * to report the exception.
	 */
	csrr t0, RV_CAUSE
#if CONFIG_RISCV_MCAUSE_EXCEPTION_MASK < ((1LLU << (__riscv_xlen - 1)) - 1LLU)
	li t2, CONFIG_RISCV_MCAUSE_EXCEPTION_MASK
	and t0, t0, t2
#endif

	/*
	 * If RV_CAUSE == RISCV_EXC_ECALLM, handle system call from
	 * kernel thread.
	 */
	li t1, EXC_SYSCALL
#if defined(CONFIG_RISCV_S_MODE) && defined(CONFIG_USERSPACE)
	bne t0, t1, 2f
	/* a breakpoint taken in user mode is a fault, not a kernel system call */
	csrr t1, RV_STATUS
	li t2, STATUS_PP
	and t1, t1, t2
	beqz t1, 2f
	j is_kernel_syscall
2:
#else
	beq t0, t1, is_kernel_syscall
#endif /* CONFIG_RISCV_S_MODE && CONFIG_USERSPACE */

#ifdef CONFIG_USERSPACE

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/*
	 * Enable custom stack guard when entering from user mode
	 * to protect the privileged stack.
	 */
	csrr t1, mstatus
	li t2, MSTATUS_MPP
	and t1, t1, t2
	bnez t1, 1f
	lr a0, ___cpu_t_current_OFFSET(s0)
	call z_riscv_custom_stack_guard_enable
1:
#endif /* CONFIG_CUSTOM_STACK_GUARD */

	/*
	 * If RV_CAUSE == RISCV_EXC_ECALLU, handle system call
	 * for user mode thread.
	 */
	li t1, RISCV_EXC_ECALLU
	beq t0, t1, is_user_syscall

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/*
	 * Determine if we come from user space. If so, reconfigure the PMP for
	 * kernel mode configuration.
	 */
	csrr t0, RV_STATUS
	li t1, STATUS_PP
	and t0, t0, t1
	bnez t0, 1f
	lr a0, ___cpu_t_current_OFFSET(s0)
	call z_riscv_pmp_kernelmode_enable
1:
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC */

#endif /* CONFIG_USERSPACE */

	/*
	 * Call z_riscv_fault to handle exception.
	 * Stack pointer is pointing to a struct_arch_esf structure, pass it
	 * to z_riscv_fault (via register a0).
	 * If z_riscv_fault shall return, set return address to
	 * no_reschedule to restore stack.
	 */
	mv a0, sp
#ifdef CONFIG_EXCEPTION_DEBUG
	/* Make space for callee-saved registers */
	addi sp, sp, -__callee_saved_t_SIZEOF
	STORE_CALLEE_SAVED(a0)

	call z_riscv_fault

	/* Restore SP if z_riscv_fault returns before jumping to no_reschedule */
	addi sp, sp, __callee_saved_t_SIZEOF

	j no_reschedule
#else
	la ra, no_reschedule
	tail z_riscv_fault
#endif /* CONFIG_EXCEPTION_DEBUG */

is_kernel_syscall:
	/*
	 * A syscall is the result of an ecall instruction, in which case the
	 * RV_EPC will contain the address of the ecall instruction.
	 * Increment saved RV_EPC by 4 to prevent triggering the same ecall
	 * again upon exiting the ISR.
	 *
	 * It's safe to always increment by 4, even with compressed
	 * instructions, because the ecall instruction is always 4 bytes.
	 */
	lr t0, __struct_arch_esf_mepc_OFFSET(sp)
	addi t0, t0, 4
	sr t0, __struct_arch_esf_mepc_OFFSET(sp)

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/* Re-activate PMP for m-mode */
	li t1, STATUS_PP
	csrc RV_STATUS, t1
	li t1, MSTATUS_MPRV
	csrs RV_STATUS, t1
#endif

	/* Determine what to do. Operation code is in t0. */
	lr t0, __struct_arch_esf_t0_OFFSET(sp)

	.if RV_ECALL_RUNTIME_EXCEPT != 0; .err; .endif
	beqz t0, do_fault

#if defined(CONFIG_IRQ_OFFLOAD)
	li t1, RV_ECALL_IRQ_OFFLOAD
	beq t0, t1, do_irq_offload
#endif

#ifdef CONFIG_RISCV_ALWAYS_SWITCH_THROUGH_ECALL
	li t1, RV_ECALL_SCHEDULE
	bne t0, t1, skip_schedule
	lr a0, __struct_arch_esf_a0_OFFSET(sp)
	lr a1, __struct_arch_esf_a1_OFFSET(sp)

#ifdef CONFIG_FPU_SHARING
	/*
	 * When an ECALL is used for a context-switch, the current thread has
	 * been updated to the next thread.
	 * Add the exception_depth back to the previous thread.
	 */
	lb t1, _thread_offset_to_exception_depth(a0)
	add t1, t1, -1
	sb t1, _thread_offset_to_exception_depth(a0)

	lb t1, _thread_offset_to_exception_depth(a1)
	add t1, t1, 1
	sb t1, _thread_offset_to_exception_depth(a1)
#endif

	j reschedule
skip_schedule:
#endif

	/* default fault code is K_ERR_KERNEL_OOPS */
	li a0, 3
	j 1f

do_fault:
	/* Handle RV_ECALL_RUNTIME_EXCEPT. Retrieve reason in a0, esf in A1. */
	lr a0, __struct_arch_esf_a0_OFFSET(sp)
1:	mv a1, sp

#ifdef CONFIG_EXCEPTION_DEBUG
	addi sp, sp, -__callee_saved_t_SIZEOF
	STORE_CALLEE_SAVED(a1)
#endif /* CONFIG_EXCEPTION_DEBUG */
	call z_riscv_fatal_error
	j check_reschedule

#if defined(CONFIG_IRQ_OFFLOAD)
do_irq_offload:
	/*
	 * Retrieve provided routine and argument from the stack.
	 * Routine pointer is in saved a0, argument in saved a1
	 * so we load them with a1/a0 (reversed).
	 */
	lr a1, __struct_arch_esf_a0_OFFSET(sp)
	lr a0, __struct_arch_esf_a1_OFFSET(sp)

	/* Increment _current_cpu->nested */
	lw t1, ___cpu_t_nested_OFFSET(s0)
	addi t2, t1, 1
	sw t2, ___cpu_t_nested_OFFSET(s0)
	bnez t1, 1f

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* Disable custom stack guard */
	call z_riscv_custom_stack_guard_disable
#endif /* CONFIG_CUSTOM_STACK_GUARD */

	/* Switch to interrupt stack */
	mv t0, sp
	lr sp, ___cpu_t_irq_stack_OFFSET(s0)

	/* Save thread stack pointer on interrupt stack */
	addi sp, sp, -16
	sr t0, 0(sp)

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* Enable the custom stack guard for interrupt stack */
	lr a0, ___cpu_t_current_OFFSET(s0)
	call z_riscv_custom_stack_guard_enable
	/*
	 * Reload the routine and argument from the stack, since the custom
	 * stack guard hook clobbers a0 and a1.
	 */
	lr t0, 0(sp)
	lr a1, __struct_arch_esf_a0_OFFSET(t0)
	lr a0, __struct_arch_esf_a1_OFFSET(t0)
#endif /* CONFIG_CUSTOM_STACK_GUARD */

1:
	/* Execute provided routine (argument is in a0 already). */
	jalr ra, a1, 0

	/* Leave through the regular IRQ exit path */
	j irq_done
#endif /* CONFIG_IRQ_OFFLOAD */

#ifdef CONFIG_USERSPACE
is_user_syscall:

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/*
	 * We came from userspace and need to reconfigure the
	 * PMP for kernel mode configuration.
	 */
	lr a0, ___cpu_t_current_OFFSET(s0)
	call z_riscv_pmp_kernelmode_enable
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC */

#ifdef CONFIG_RISCV_SOC_HAS_SYSCALL_INTMASK
	/* On some SoCs an interrupt taken in the syscall body must be held off
	 * without clearing mstatus.MIE. The SoC provides SOC_SYSCALL_INTMASK to
	 * mask the body its own way, for example by raising a hardware
	 * interrupt level threshold. The state it changes is part of the SoC
	 * context saved on entry, so the exception exit path restores it on
	 * syscall return, and a context switch out of the body lands in the
	 * incoming thread's own exit path with its own saved state.
	 *
	 * The caller-saved temporaries are free here: the dispatch above is
	 * done with them and the syscall arguments are reloaded from the ESF
	 * below, so the macro may clobber them.
	 */
	SOC_SYSCALL_INTMASK
#endif
#if defined(CONFIG_SYSCALL_RETURN_HOOK) && defined(CONFIG_SIGNAL)
	/*
	 * The return value overwrites a0: keep the a0 the call was entered with for a restart
	 * (arch_sig_restart()). Done before IRQs are enabled, while s0 still names this CPU.
	 */
	lr t1, ___cpu_t_current_OFFSET(s0)
	li t2, __thread_sig_user_a0_in_OFFSET
	add t1, t1, t2
	lr t2, __struct_arch_esf_a0_OFFSET(sp)
	sr t2, 0(t1)
#endif
#ifdef CONFIG_PROCESS_VM
	/*
	 * The callee-saved registers still hold the caller's values (the C
	 * convention preserves them through the kernel, so the exit path never
	 * restores them); bank them so fork() can seed the child's resume. Done
	 * before IRQs are enabled, while s0 still names this CPU.
	 */
	lr t1, ___cpu_t_current_OFFSET(s0)
	li t2, __thread_fork_s_OFFSET
	add t1, t1, t2
	sr s1, (0*RV_REGSIZE)(t1)
	sr s2, (1*RV_REGSIZE)(t1)
	sr s3, (2*RV_REGSIZE)(t1)
	sr s4, (3*RV_REGSIZE)(t1)
	sr s5, (4*RV_REGSIZE)(t1)
	sr s6, (5*RV_REGSIZE)(t1)
	sr s7, (6*RV_REGSIZE)(t1)
	sr s8, (7*RV_REGSIZE)(t1)
	sr s9, (8*RV_REGSIZE)(t1)
	sr s10, (9*RV_REGSIZE)(t1)
	sr s11, (10*RV_REGSIZE)(t1)
#endif /* CONFIG_PROCESS_VM */

	/* It is safe to re-enable IRQs now. */
	csrs RV_STATUS, STATUS_IE

#ifdef CONFIG_RISCV_SOC_SYSCALL_CLOSE_ECALL
	/*
	 * Leave the ecall exception before running the syscall body. On some
	 * SoCs a fault raised by the body itself, such as the stack guard
	 * catching a call chain that runs too deep, cannot be delivered while
	 * this exception is open and locks the core up instead.
	 *
	 * Return to the next instruction with the previous privilege set to
	 * machine mode, so the body continues on this stack with these
	 * privileges but outside the exception. The exception program counter
	 * and status register are already saved in the frame and the exit path
	 * reloads both, so borrowing them here is safe.
	 */
	la t0, close_ecall_done
	csrw RV_EPC, t0
	li t0, STATUS_PP | STATUS_PIE
	csrs RV_STATUS, t0
	TRAP_RET
close_ecall_done:
#endif /* CONFIG_RISCV_SOC_SYSCALL_CLOSE_ECALL */

	/*
	 * Same as for is_kernel_syscall: increment saved RV_EPC by 4 to
	 * prevent triggering the same ecall again upon exiting the ISR.
	 */
	lr t1, __struct_arch_esf_mepc_OFFSET(sp)
	addi t1, t1, 4
	sr t1, __struct_arch_esf_mepc_OFFSET(sp)

	/* Restore argument registers from user stack */
	lr a0, __struct_arch_esf_a0_OFFSET(sp)
	lr a1, __struct_arch_esf_a1_OFFSET(sp)
	lr a2, __struct_arch_esf_a2_OFFSET(sp)
	lr a3, __struct_arch_esf_a3_OFFSET(sp)
	lr a4, __struct_arch_esf_a4_OFFSET(sp)
	lr a5, __struct_arch_esf_a5_OFFSET(sp)
	lr t0, __struct_arch_esf_t0_OFFSET(sp)
#if defined(CONFIG_RISCV_ISA_RV32E)
	/* Stack alignment for RV32E is 4 bytes */
	addi sp, sp, -4
	mv t1, sp
	sw t1, 0(sp)
#else
	mv a6, sp
#endif /* CONFIG_RISCV_ISA_RV32E */

	/* validate syscall limit */
	li t1, K_SYSCALL_LIMIT
	bltu t0, t1, valid_syscall_id

	/* bad syscall id.  Set arg1 to bad id and set call_id to SYSCALL_BAD */
	mv a0, t0
	li t0, K_SYSCALL_BAD

valid_syscall_id:

	la t2, _k_syscall_table

	slli t1, t0, RV_REGSHIFT	# Determine offset from indice value
	add t2, t2, t1			# Table addr + offset = function addr
	lr t2, 0(t2)			# Load function address

	/* Execute syscall function */
	jalr ra, t2, 0

#if defined(CONFIG_RISCV_ISA_RV32E)
	addi sp, sp, 4
#endif /* CONFIG_RISCV_ISA_RV32E */

	/* Update a0 (return value) on the stack */
	sr a0, __struct_arch_esf_a0_OFFSET(sp)

#ifdef CONFIG_SYSCALL_RETURN_HOOK
	/*
	 * Mask IRQs before touching per-thread state again: the body may have blocked and
	 * resumed on another CPU than the one s0 names, so reload it.
	 */
	csrc RV_STATUS, STATUS_IE
	get_current_cpu s0

	/* reload the syscall id: t0 is caller-saved and the syscall may have clobbered it */
	lr t0, __struct_arch_esf_t0_OFFSET(sp)

	li t1, K_SYSCALL_K_SIG_ACTION
	beq t0, t1, skip_z_sig_handle
	li t1, K_SYSCALL_K_SIG_CURRENT
	beq t0, t1, skip_z_sig_handle
	li t1, K_SYSCALL_K_SIG_RETURN
	beq t0, t1, z_sig_return_restore

	/* nothing to do for this thread: the common case */
	lr t1, ___cpu_t_current_OFFSET(s0)
	li t2, __thread_sig_work_OFFSET
	add t1, t1, t2
	lr t1, 0(t1)
	beqz t1, skip_z_sig_handle

	mv a0, sp
	call z_sig_handle
	beqz a0, skip_z_sig_handle

	/*
	 * z_sig_handle() redirected the return path into the signal trampoline. The trampoline
	 * chain clobbers the callee-saved registers per the ABI and k_sig_return() resumes the
	 * interrupted context without unwinding, so capture them now: at this point they still
	 * hold the interrupted context's values (s0 is preserved via the esf).
	 */
	lr t1, ___cpu_t_current_OFFSET(s0)
	li t2, __thread_sig_user_s_OFFSET
	add t1, t1, t2
	sr s1, (0*RV_REGSIZE)(t1)
#if !defined(CONFIG_RISCV_ISA_RV32E)
	sr s2, (1*RV_REGSIZE)(t1)
	sr s3, (2*RV_REGSIZE)(t1)
	sr s4, (3*RV_REGSIZE)(t1)
	sr s5, (4*RV_REGSIZE)(t1)
	sr s6, (5*RV_REGSIZE)(t1)
	sr s7, (6*RV_REGSIZE)(t1)
	sr s8, (7*RV_REGSIZE)(t1)
	sr s9, (8*RV_REGSIZE)(t1)
	sr s10, (9*RV_REGSIZE)(t1)
	sr s11, (10*RV_REGSIZE)(t1)
#endif
	j skip_z_sig_handle

z_sig_return_restore:
	lr t1, ___cpu_t_current_OFFSET(s0)

	/* the return-value store above overwrote the resumed context's a0 */
	li t2, __thread_sig_user_a0_OFFSET
	add t2, t1, t2
	lr t0, 0(t2)
	sr t0, __struct_arch_esf_a0_OFFSET(sp)

	/* and its call number, which named this return k_sig_return()'s until now */
	li t2, __thread_sig_user_t0_OFFSET
	add t2, t1, t2
	lr t0, 0(t2)
	sr t0, __struct_arch_esf_t0_OFFSET(sp)

	/* restore the callee-saved registers captured when the trampoline was entered */
	li t2, __thread_sig_user_s_OFFSET
	add t1, t1, t2
	lr s1, (0*RV_REGSIZE)(t1)
#if !defined(CONFIG_RISCV_ISA_RV32E)
	lr s2, (1*RV_REGSIZE)(t1)
	lr s3, (2*RV_REGSIZE)(t1)
	lr s4, (3*RV_REGSIZE)(t1)
	lr s5, (4*RV_REGSIZE)(t1)
	lr s6, (5*RV_REGSIZE)(t1)
	lr s7, (6*RV_REGSIZE)(t1)
	lr s8, (7*RV_REGSIZE)(t1)
	lr s9, (8*RV_REGSIZE)(t1)
	lr s10, (9*RV_REGSIZE)(t1)
	lr s11, (10*RV_REGSIZE)(t1)
#endif

skip_z_sig_handle:
#endif


	/* Disable IRQs again before leaving */
	csrc RV_STATUS, STATUS_IE
	j might_have_rescheduled
#endif /* CONFIG_USERSPACE */

is_interrupt:

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
#ifdef CONFIG_USERSPACE
	/*
	 * If we came from userspace then we need to reconfigure the
	 * PMP for kernel mode configuration.
	 */
	lr t0, __struct_arch_esf_mstatus_OFFSET(sp)
	li t1, STATUS_PP
	and t0, t0, t1
	bnez t0, 1f
	lr a0, ___cpu_t_current_OFFSET(s0)
	call z_riscv_pmp_kernelmode_enable
	j 2f
#endif /* CONFIG_USERSPACE */
#ifndef CONFIG_RISCV_S_MODE
1:	/* Re-activate PMP for m-mode */
	li t1, STATUS_PP
	csrc RV_STATUS, t1
	li t1, MSTATUS_MPRV
	csrs RV_STATUS, t1
#else
1:
#endif
2:
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC */

	/* Increment _current_cpu->nested */
	lw t1, ___cpu_t_nested_OFFSET(s0)
	addi t2, t1, 1
	sw t2, ___cpu_t_nested_OFFSET(s0)
	bnez t1, on_irq_stack

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* Disable the custom stack guard */
	call z_riscv_custom_stack_guard_disable
#endif /* CONFIG_CUSTOM_STACK_GUARD */

	/* Switch to interrupt stack */
	mv t0, sp
	lr sp, ___cpu_t_irq_stack_OFFSET(s0)

	/*
	 * Save thread stack pointer on interrupt stack
	 * In RISC-V, stack pointer needs to be 16-byte aligned
	 */
	addi sp, sp, -16
	sr t0, 0(sp)

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* Enable the custom stack guard for interrupt stack */
	lr a0, ___cpu_t_current_OFFSET(s0)
	call z_riscv_custom_stack_guard_enable
#endif /* CONFIG_CUSTOM_STACK_GUARD */

on_irq_stack:

#ifdef CONFIG_RISCV_SOC_HAS_CUSTOM_IRQ_HANDLING
	call __soc_handle_all_irqs
#else

#ifdef CONFIG_TRACING_ISR
	call sys_trace_isr_enter
#endif

	/* Get IRQ causing interrupt */
	csrr a0, RV_CAUSE
	li t0, CONFIG_RISCV_MCAUSE_EXCEPTION_MASK
	and a0, a0, t0

	/*
	 * Clear pending IRQ generating the interrupt at SOC level
	 * Pass IRQ number to __soc_handle_irq via register a0
	 */
	jal ra, __soc_handle_irq

#if defined CONFIG_GEN_SW_ISR_TABLE
	/*
	 * Call corresponding registered function in _sw_isr_table.
	 * (table is 2-word wide, we should shift index accordingly)
	 */
	la t0, _sw_isr_table
	slli a0, a0, (RV_REGSHIFT + 1)
	add t0, t0, a0

	/* Load argument in a0 register */
	lr a0, 0(t0)

	/* Load ISR function address in register t1 */
	lr t1, RV_REGSIZE(t0)
#else
	/* Load spurious interrupt function in case _sw_isr_table does not exist */
	la t1, z_irq_spurious
	/* NULL as parameter */
	li a0, 0
#endif

#ifdef CONFIG_RISCV_NESTED_INTERRUPTS
#ifdef CONFIG_RISCV_HAS_CUSTOM_NESTED_INTERRUPTS
	/*
	 * Allow nesting. sp already points to the interrupt stack. The macro
	 * must preserve s0-s11, a0 (ISR argument) and t1 (ISR address).
	 */
	__custom_nested_interrupts_enable
#else
	/*
	 * Mask this interrupt and the lower priority ones, so only a higher
	 * priority one can preempt the ISR. The masked bits are saved on the
	 * interrupt stack and restored right after the ISR.
	 */
	csrr t0, RV_CAUSE
	li a1, CONFIG_RISCV_MCAUSE_EXCEPTION_MASK
	and t0, t0, a1
	addi sp, sp, -16
#if !defined(CONFIG_64BIT) && \
	(defined(CONFIG_RISCV_ISA_EXT_SMAIA) || defined(CONFIG_RISCV_ISA_EXT_SSAIA))
	/*
	 * On RV32 with AIA, interrupt IDs 32–63 use mieh/sieh.
	 * Mask the current and all lower-numbered interrupts in both mie/sie
	 * and mieh/sieh.
	 */
	addi a1, t0, -32
	bltz a1, 1f
	li t2, 2
	sll t2, t2, a1
	addi t2, t2, -1
	csrrc a1, RV_IEH, t2
	and t2, t2, a1
	sr t2, RV_REGSIZE(sp)
	li t2, -1
	j 3f
1:
	sr zero, RV_REGSIZE(sp)
#endif
	/*
	 * A standard interrupt takes its mask from the table above. IDs 16 and
	 * above are platform ones, so assume their IRQ number is the priority
	 * and preemption level.
	 */
	li a1, 15
	bgtu t0, a1, 2f
	la a1, riscv_irq_mask_table
	slli t0, t0, 2
	add a1, a1, t0
	lw t2, 0(a1)
	j 3f
2:
	li t2, 2
	sll t2, t2, t0
	addi t2, t2, -1
3:
	csrrc a1, RV_IE, t2
	and t2, t2, a1
	sr t2, 0(sp)
#endif /* CONFIG_RISCV_HAS_CUSTOM_NESTED_INTERRUPTS */
#endif /* CONFIG_RISCV_NESTED_INTERRUPTS */

	/* Call ISR function */
	jalr ra, t1, 0

#ifdef CONFIG_RISCV_NESTED_INTERRUPTS
#ifdef CONFIG_RISCV_HAS_CUSTOM_NESTED_INTERRUPTS
	/*
	 * Disallow nesting. The macro must preserve s0-s11, restore sp to its
	 * value before the enable macro, and leave interrupts disabled.
	 */
	__custom_nested_interrupts_disable
#else
	/* The ISR returns with interrupts disabled, so this cannot trap yet */
	lr t1, 0(sp)
	csrs RV_IE, t1
#if !defined(CONFIG_64BIT) && \
	(defined(CONFIG_RISCV_ISA_EXT_SMAIA) || defined(CONFIG_RISCV_ISA_EXT_SSAIA))
	lr t1, RV_REGSIZE(sp)
	csrs RV_IEH, t1
#endif
	addi sp, sp, 16
#endif /* CONFIG_RISCV_HAS_CUSTOM_NESTED_INTERRUPTS */
#endif /* CONFIG_RISCV_NESTED_INTERRUPTS */

#ifdef CONFIG_TRACING_ISR
	call sys_trace_isr_exit
#endif

#endif

irq_done:
	/* Decrement _current_cpu->nested */
	lw t2, ___cpu_t_nested_OFFSET(s0)
	addi t2, t2, -1
	sw t2, ___cpu_t_nested_OFFSET(s0)
	bnez t2, no_reschedule

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* Disable the custom stack guard for interrupt stack */
	call z_riscv_custom_stack_guard_disable
#endif /* CONFIG_CUSTOM_STACK_GUARD */

	/* nested count is back to 0: Return to thread stack */
	lr sp, 0(sp)

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* Enable the custom stack guard for thread stack */
	lr a0, ___cpu_t_current_OFFSET(s0)
	call z_riscv_custom_stack_guard_enable
#endif /* CONFIG_CUSTOM_STACK_GUARD */

#ifdef CONFIG_STACK_SENTINEL
	call z_check_stack_sentinel
#endif

check_reschedule:

#ifdef CONFIG_MULTITHREADING

	/* Get pointer to current thread on this CPU */
	lr a1, ___cpu_t_current_OFFSET(s0)

#if !defined(CONFIG_SMP) && !defined(CONFIG_SCHED_THREAD_USAGE)
	/*
	 * Fast path: when the scheduler's ready queue cache still designates
	 * the current thread, no reschedule is needed.  In that case all of
	 * the bookkeeping in z_get_next_switch_handle() reduces to no-ops on
	 * uniprocessor builds (and the stack sentinel, when enabled, was
	 * already checked above), so the call can be skipped altogether.
	 * This is the common case when returning from an interrupt.
	 */
	la t0, _kernel
	lr t0, _kernel_offset_to_ready_q_cache(t0)
	beq t0, a1, no_reschedule
#endif /* !CONFIG_SMP && !CONFIG_SCHED_THREAD_USAGE */

#ifdef CONFIG_RISCV_HAS_CUSTOM_CHECK_RESCHEDULE
	/* a0 = esf of the interrupted context, returns 0 to skip rescheduling */
	mv a0, sp
	call z_riscv_custom_check_reschedule
	beqz a0, no_reschedule
	lr a1, ___cpu_t_current_OFFSET(s0)
#endif /* CONFIG_RISCV_HAS_CUSTOM_CHECK_RESCHEDULE */

	/*
	 * Get next thread to schedule with z_get_next_switch_handle().
	 * We pass it a NULL as we didn't save the whole thread context yet.
	 * If no scheduling is necessary then NULL will be returned.
	 */
	addi sp, sp, -16
	sr a1, 0(sp)
	mv a0, zero
	call z_get_next_switch_handle
	lr a1, 0(sp)
	addi sp, sp, 16
	beqz a0, no_reschedule

reschedule:

	/*
	 * Perform context switch:
	 * a0 = new thread
	 * a1 = old thread
	 */
	call z_riscv_switch

z_riscv_thread_start:

might_have_rescheduled:
	/* reload s0 with &_current_cpu as it might have changed or be unset */
	get_current_cpu s0

#endif /* CONFIG_MULTITHREADING */

no_reschedule:

#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
	/* Restore context at SOC level */
	addi a0, sp, __struct_arch_esf_soc_context_OFFSET
	jal ra, __soc_restore_context
#endif /* CONFIG_RISCV_SOC_CONTEXT_SAVE */

#if defined(CONFIG_FPU_SHARING)
	/* FPU handling upon exception mode exit */
	mv a0, sp
	call z_riscv_fpu_exit_exc

	/* decrement _current->arch.exception_depth */
	lr t0, ___cpu_t_current_OFFSET(s0)
	lb t1, _thread_offset_to_exception_depth(t0)
	add t1, t1, -1
	sb t1, _thread_offset_to_exception_depth(t0)
fp_trap_exit:
#endif

#if defined(CONFIG_USERSPACE) && defined(CONFIG_SIGNAL)
	/* a killed thread returning to user mode resumes in z_sig_fault_entry() */
	lr t2, __struct_arch_esf_mstatus_OFFSET(sp)
	li t1, STATUS_PP
	and t2, t2, t1
	bnez t2, 3f
	lr t0, ___cpu_t_current_OFFSET(s0)
	li t1, __thread_sig_killed_OFFSET
	add t0, t0, t1
	lb t1, 0(t0)
	beqz t1, 3f
	la t1, z_sig_fault_entry
	sr t1, __struct_arch_esf_mepc_OFFSET(sp)
3:
#endif /* CONFIG_USERSPACE && CONFIG_SIGNAL */

	/* Restore RV_EPC and MSTATUS registers */
	lr t0, __struct_arch_esf_mepc_OFFSET(sp)
	lr t2, __struct_arch_esf_mstatus_OFFSET(sp)

#ifdef CONFIG_CLIC_SUPPORT_INTERRUPT_LEVEL
	/* Restore RV_CAUSE register for previous interrupt level. */
	lr t1, __struct_arch_esf_mcause_OFFSET(sp)
	csrw RV_CAUSE, t1
#endif /* CONFIG_CLIC_SUPPORT_INTERRUPT_LEVEL */

	csrw RV_EPC, t0
	csrw RV_STATUS, t2

#ifdef CONFIG_USERSPACE
	/*
	 * Check if we are returning to user mode. If so then we must
	 * set is_user_mode to true and preserve our kernel mode stack for
	 * the next exception to come.
	 */
	li t1, STATUS_PP
	and t0, t2, t1
	bnez t0, 1f

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/* Remove kernel mode configuration and Reconfigure PMP for user mode */
	lr a0, ___cpu_t_current_OFFSET(s0)
	call z_riscv_pmp_usermode_enable
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC */

#ifdef CONFIG_CUSTOM_STACK_GUARD
	/* Disable the custom stack guard in user mode */
	call z_riscv_custom_stack_guard_disable
#endif /* CONFIG_CUSTOM_STACK_GUARD */

	/* Set our per-thread usermode flag */
	li t1, 1
	lui t0, %tprel_hi(is_user_mode)
	add t0, t0, tp, %tprel_add(is_user_mode)
	sb t1, %tprel_lo(is_user_mode)(t0)

	/* preserve stack pointer for next exception entry */
	add t0, sp, __struct_arch_esf_SIZEOF
	sr t0, _curr_cpu_arch_user_exc_sp(s0)

#ifdef CONFIG_RISCV_MMU
	/* Switch to the thread's domain SATP before returning to user mode.
	 * This code runs from the exception.entry section which has PTE_USER=0
	 * in the domain page tables, so S-mode can safely execute it. */
	lr t0, ___cpu_t_current_OFFSET(s0)
	lr t0, _thread_offset_to_satp(t0)
	csrw satp, t0
	RISCV_MMU_SWITCH_FENCE
#endif /* CONFIG_RISCV_MMU */

	j 2f
1:
	/*
	 * We are returning to kernel mode. Store the stack pointer to
	 * be re-loaded further down.
	 */
	addi t0, sp, __struct_arch_esf_SIZEOF
	sr t0, __struct_arch_esf_sp_OFFSET(sp)
2:
#endif

	/* Restore s0 (it is no longer ours) */
	lr s0, __struct_arch_esf_s0_OFFSET(sp)

#ifdef CONFIG_RISCV_SOC_HAS_ISR_STACKING
	SOC_ISR_SW_UNSTACKING
#else
	/* Restore caller-saved registers from thread stack */
	DO_CALLER_SAVED(lr)

#ifdef CONFIG_USERSPACE
	/* retrieve saved stack pointer */
	lr sp, __struct_arch_esf_sp_OFFSET(sp)
#else
	/* remove esf from the stack */
	addi sp, sp, __struct_arch_esf_SIZEOF
#endif

#endif /* CONFIG_RISCV_SOC_HAS_ISR_STACKING */

	TRAP_RET

#ifdef CONFIG_RISCV_MMU
/*
 * z_riscv_userspace_enter - switch to domain SATP and SRET to user mode
 *
 * Called from arch_user_mode_enter() once sepc and sstatus are configured.
 * Prototype:
 *   void z_riscv_userspace_enter(k_thread_entry_t entry, void *p1,
 *                                void *p2, void *p3,
 *                                unsigned long user_sp,
 *                                uintptr_t domain_satp);
 * Arguments: a0=entry, a1=p1, a2=p2, a3=p3, a4=user_sp, a5=domain_satp
 *
 * MUST live in exception.entry so that the csrw satp + sret sequence
 * executes from a page with PTE_USER=0 in the domain SATP.
 */
SECTION_FUNC(exception.entry, z_riscv_userspace_enter)
	csrw satp, a5
	RISCV_MMU_SWITCH_FENCE
	mv sp, a4
	TRAP_RET
#endif /* CONFIG_RISCV_MMU */

#ifdef CONFIG_PROCESS_VM
/*
 * void z_riscv_fork_resume(struct arch_esf *esf, const unsigned long *s)
 *
 * First run of a forked child, in supervisor mode on its own stack: leave
 * through the exception exit path on the staged frame, the callee-saved
 * registers loaded with the values banked at the parent's syscall entry.
 */
SECTION_FUNC(exception.entry, z_riscv_fork_resume)
	csrc RV_STATUS, STATUS_IE
	mv sp, a0
	lr s1, (0*RV_REGSIZE)(a1)
	lr s2, (1*RV_REGSIZE)(a1)
	lr s3, (2*RV_REGSIZE)(a1)
	lr s4, (3*RV_REGSIZE)(a1)
	lr s5, (4*RV_REGSIZE)(a1)
	lr s6, (5*RV_REGSIZE)(a1)
	lr s7, (6*RV_REGSIZE)(a1)
	lr s8, (7*RV_REGSIZE)(a1)
	lr s9, (8*RV_REGSIZE)(a1)
	lr s10, (9*RV_REGSIZE)(a1)
	lr s11, (10*RV_REGSIZE)(a1)
#ifdef CONFIG_FPU_SHARING
	/* the exit path decrements exception_depth and re-evaluates FPU access */
	get_current_cpu s0
	lr t0, ___cpu_t_current_OFFSET(s0)
	lb t1, _thread_offset_to_exception_depth(t0)
	addi t1, t1, 1
	sb t1, _thread_offset_to_exception_depth(t0)
	call z_riscv_fpu_enter_exc
#endif /* CONFIG_FPU_SHARING */
	j might_have_rescheduled
#endif /* CONFIG_PROCESS_VM */
