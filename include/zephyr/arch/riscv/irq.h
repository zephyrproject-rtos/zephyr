/*
 * Copyright (c) 2022 Carlo Caione <ccaione@baylibre.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief RISC-V public interrupt handling
 *
 * RISC-V-specific kernel interrupt handling interface.
 */

#ifndef ZEPHYR_INCLUDE_ARCH_RISCV_IRQ_H_
#define ZEPHYR_INCLUDE_ARCH_RISCV_IRQ_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <zephyr/arch/riscv/arch_inlines.h>
#include <zephyr/sys/util_macro.h>

#ifndef _ASMLANGUAGE
#include <zephyr/irq.h>
#include <zephyr/sw_isr_table.h>
#include <stdbool.h>
#include <stddef.h>
#endif /* !_ASMLANGUAGE */

/* Exceptions 0-15 (MCAUSE interrupt=0) */

/** Illegal instruction */
#define RISCV_EXC_ILLEGAL_INSTR    2
/** Breakpoint exception */
#define RISCV_EXC_BREAKPOINT 3
/* Environment Call from U-mode */
#define RISCV_EXC_ECALLU 8
/** Environment Call from S-mode */
#define RISCV_EXC_ECALLS  9
/** Environment Call from M-mode */
#define RISCV_EXC_ECALLM 11
/** Instruction page fault */
#define RISCV_EXC_INST_PAGE_FAULT  12
/** Load page fault */
#define RISCV_EXC_LOAD_PAGE_FAULT  13
/** Store/AMO page fault */
#define RISCV_EXC_STORE_PAGE_FAULT 15

/* IRQs 0-15 (MCAUSE interrupt=1) */

/** Supervisor Software Interrupt */
#define RISCV_IRQ_SSOFT 1
/** Machine Software Interrupt */
#define RISCV_IRQ_MSOFT 3
/** Supervisor External Interrupt */
#define RISCV_IRQ_SEXT  9
/** Machine External Interrupt */
#define RISCV_IRQ_MEXT  11

#ifdef CONFIG_64BIT
#define RISCV_MCAUSE_IRQ_POS          63U
#define RISCV_MCAUSE_IRQ_BIT          BIT64(RISCV_MCAUSE_IRQ_POS)
#else
#define RISCV_MCAUSE_IRQ_POS          31U
#define RISCV_MCAUSE_IRQ_BIT          BIT(RISCV_MCAUSE_IRQ_POS)
#endif

#ifndef _ASMLANGUAGE

#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
extern void __soc_save_context(struct soc_esf *context);
extern void __soc_restore_context(struct soc_esf *context);
#endif

/**
 * @brief What a direct ISR keeps of the context it interrupted
 *
 * A direct ISR is entered straight from the vector table, so it has no esf to
 * hold the trap CSRs, and an interrupt nested in its body overwrites them. The
 * ISR keeps its own copy in the frame the compiler gives it.
 */
struct arch_isr_direct_ctx {
	unsigned long cause;
	unsigned long epc;
	unsigned long status;
#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
#ifdef CONFIG_CLIC_SUPPORT_INTERRUPT_LEVEL
	/*
	 * __soc_restore_context() may access the saved mcause at its
	 * struct arch_esf offset from soc_context, so keep soc_context at
	 * the same distance from cause.
	 */
	unsigned long reserved[(offsetof(struct arch_esf, soc_context) -
				offsetof(struct arch_esf, mcause) - 3 * sizeof(unsigned long)) /
			       sizeof(unsigned long)];
#endif
	struct soc_esf soc_context;
#endif
};

#if defined(CONFIG_RISCV_SOC_CONTEXT_SAVE) && defined(CONFIG_CLIC_SUPPORT_INTERRUPT_LEVEL)
BUILD_ASSERT(offsetof(struct arch_isr_direct_ctx, soc_context) -
		     offsetof(struct arch_isr_direct_ctx, cause) ==
	     offsetof(struct arch_esf, soc_context) - offsetof(struct arch_esf, mcause));
#endif

static inline void arch_isr_direct_ctx_save(struct arch_isr_direct_ctx *ctx)
{
	ctx->cause = csr_read(RV_CAUSE_CSR);
	ctx->epc = csr_read(RV_EPC_CSR);
	ctx->status = csr_read(RV_STATUS_CSR);

#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
	__soc_save_context(&ctx->soc_context);
#endif
}

static inline void arch_isr_direct_ctx_restore(struct arch_isr_direct_ctx *ctx)
{
#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE
	__soc_restore_context(&ctx->soc_context);
#endif

	/* Leave the trap CSRs as this ISR found them */
	csr_write(RV_EPC_CSR, ctx->epc);
	csr_write(RV_STATUS_CSR, ctx->status);
	csr_write(RV_CAUSE_CSR, ctx->cause);
}

extern void arch_irq_enable(unsigned int irq);
extern void arch_irq_disable(unsigned int irq);
extern int arch_irq_is_enabled(unsigned int irq);

#if defined(CONFIG_RISCV_HAS_PLIC) || defined(CONFIG_RISCV_HAS_CLIC) ||                            \
	defined(CONFIG_RISCV_HAS_AIA)
extern void z_riscv_irq_priority_set(unsigned int irq,
				     unsigned int prio,
				     uint32_t flags);
#else
#define z_riscv_irq_priority_set(i, p, f) /* Nothing */
#endif /* CONFIG_RISCV_HAS_PLIC || CONFIG_RISCV_HAS_CLIC */

#ifdef CONFIG_RISCV_HAS_CLIC
extern void z_riscv_irq_vector_set(unsigned int irq);
#else
#define z_riscv_irq_vector_set(i) /* Nothing */
#endif /* CONFIG_RISCV_HAS_CLIC */

/**
 * @brief Log interrupt information on a spurious interrupt
 *
 * Called from z_irq_spurious() after the cause has been logged. The default
 * weak implementation does nothing; interrupt controllers and SoCs override
 * it to log the interrupt line that caused the spurious interrupt.
 *
 * @param cause Exception code from mcause (scause in S-mode), masked with
 *              CONFIG_RISCV_MCAUSE_EXCEPTION_MASK
 */
extern void z_riscv_log_saved_info(unsigned long cause);

#if CONFIG_RISCV_CUSTOM_VECTOR_TABLE_IRQ_LEVEL > 3
#error "RISCV_CUSTOM_VECTOR_TABLE_IRQ_LEVEL must be 3 or less"
#elif CONFIG_RISCV_CUSTOM_VECTOR_TABLE_IRQ_LEVEL == 3
#define Z_RISCV_LOCAL_IRQN(irq_p) \
	(((irq_p) >> (CONFIG_1ST_LEVEL_INTERRUPT_BITS + CONFIG_2ND_LEVEL_INTERRUPT_BITS)) - 1)
#elif CONFIG_RISCV_CUSTOM_VECTOR_TABLE_IRQ_LEVEL == 2
#define Z_RISCV_LOCAL_IRQN(irq_p) (((irq_p) >> CONFIG_1ST_LEVEL_INTERRUPT_BITS) - 1)
#else
#define Z_RISCV_LOCAL_IRQN(irq_p) (irq_p)
#endif

#define ARCH_IRQ_CONNECT(irq_p, priority_p, isr_p, isr_param_p, flags_p) \
{ \
	Z_ISR_DECLARE(irq_p + CONFIG_RISCV_RESERVED_IRQ_ISR_TABLES_OFFSET, \
		      0, isr_p, isr_param_p); \
	z_riscv_irq_priority_set(irq_p, priority_p, flags_p); \
}

#define ARCH_IRQ_DIRECT_CONNECT(irq_p, priority_p, isr_p, flags_p) \
{ \
	Z_ISR_DECLARE_DIRECT(Z_RISCV_LOCAL_IRQN(irq_p) + \
		      CONFIG_RISCV_RESERVED_IRQ_ISR_TABLES_OFFSET, \
		      ISR_FLAG_DIRECT, isr_p); \
	z_riscv_irq_priority_set(irq_p, priority_p, flags_p); \
	z_riscv_irq_vector_set(irq_p); \
}

#ifdef CONFIG_PM
extern void arch_isr_direct_pm(void);
#define ARCH_ISR_DIRECT_PM() arch_isr_direct_pm()
#else
#define ARCH_ISR_DIRECT_PM()                                                                       \
	do {                                                                                       \
	} while (false)
#endif

#define ARCH_ISR_DIRECT_HEADER() arch_isr_direct_header()
#define ARCH_ISR_DIRECT_FOOTER(swap) arch_isr_direct_footer(swap)

#ifdef CONFIG_TRACING_ISR
extern void sys_trace_isr_enter(void);
extern void sys_trace_isr_exit(void);
#endif

static inline void arch_isr_direct_header(void)
{
#ifdef CONFIG_TRACING_ISR
	sys_trace_isr_enter();
#endif
	/* We need to increment this so that arch_is_in_isr() keeps working */
	++(arch_curr_cpu()->nested);
}

extern unsigned long __soc_handle_irq(unsigned long mcause);

static inline void arch_isr_direct_footer(int swap)
{
	ARG_UNUSED(swap);
	unsigned long cause;

#ifdef CONFIG_RISCV_S_MODE
	__asm__ volatile("csrr %0, scause" : "=r" (cause));
#else
	__asm__ volatile("csrr %0, mcause" : "=r" (cause));
#endif
	cause &= CONFIG_RISCV_MCAUSE_EXCEPTION_MASK;

	/* Clear the pending IRQ */
	__soc_handle_irq(cause);

	/* We are not in the ISR anymore */
	--(arch_curr_cpu()->nested);

#ifdef CONFIG_TRACING_ISR
	sys_trace_isr_exit();
#endif
}

/*
 * TODO: Add support for rescheduling
 */
#ifdef CONFIG_RISCV_S_MODE
#define ARCH_ISR_DIRECT_DECLARE(name) \
	static inline int name##_body(void); \
	__attribute__ ((interrupt("supervisor"))) void name(void) \
	{ \
		struct arch_isr_direct_ctx ctx; \
		ISR_DIRECT_HEADER(); \
		arch_isr_direct_ctx_save(&ctx); \
		name##_body(); \
		arch_isr_direct_ctx_restore(&ctx); \
		ISR_DIRECT_FOOTER(0); \
	} \
	static inline int name##_body(void)
#else
#define ARCH_ISR_DIRECT_DECLARE(name) \
	static inline int name##_body(void); \
	__attribute__ ((interrupt)) void name(void) \
	{ \
		struct arch_isr_direct_ctx ctx; \
		ISR_DIRECT_HEADER(); \
		arch_isr_direct_ctx_save(&ctx); \
		name##_body(); \
		arch_isr_direct_ctx_restore(&ctx); \
		ISR_DIRECT_FOOTER(0); \
	} \
	static inline int name##_body(void)
#endif

#endif /* _ASMLANGUAGE */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_RISCV_IRQ_H_ */
