/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/arch/hexagon/exception.h>
#include <hexagon_vm.h>
#include <hexagon_intc.h>
#include <hexagon_fatal.h>
#include <hexagon_gdbstub.h>
#include <irq.h>
#include <kernel_arch_func.h>
#include <event_context.h>
#include <hexagon_hvx.h>
#include <hexagon_mmu.h>
#include <zephyr/tracing/tracing.h>
#ifdef CONFIG_USERSPACE
extern void z_hexagon_syscall_handler(struct arch_esf *esf);
extern void z_hexagon_user_mode_sync(void);
#endif

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

/* Forward declarations for handlers defined below */
static void z_hexagon_exception_handler(unsigned int event_num,
					struct event_context *ctx);
static void z_hexagon_trap0_handler(struct event_context *ctx);
static void z_hexagon_interrupt_handler(struct event_context *ctx);

/* Main event handler called from assembly */
void z_hexagon_event_handler(unsigned int event_num, struct event_context *ctx)
{
#ifdef CONFIG_USERSPACE
	/* We're in kernel mode now; clear so arch_is_user_context()=false. */
	_hexagon_user_mode_active = 0;
#endif

	/* Breakpoints run the stub with interrupts still disabled. */
	if (IS_ENABLED(CONFIG_GDBSTUB) && (event_num == HEXAGON_EVENT_TRAP0) &&
	    z_hexagon_gdb_trap(ctx)) {
		return;
	}

	/*
	 * Re-enable guest interrupts for syscall handling: H2 disables IE on
	 * event entry, but kernel syscall code expects arch_irq_lock() to
	 * report IE was enabled. Nested interrupts are safe since EVENT_ENTRY
	 * saves all volatile state.
	 */
	if (event_num == HEXAGON_EVENT_TRAP0) {
		hexagon_vm_setie(VM_INT_ENABLE);
#ifdef CONFIG_USERSPACE
		/*
		 * Mark this thread's trap0 handling in flight, so a nested
		 * event's z_hexagon_event_exit_user_sync() knows it is
		 * resuming kernel-mode code, not user mode -- see
		 * arch.trap0_active's comment in thread.h.
		 */
		_current->arch.trap0_active = 1;
#endif
	}

	/* Faults stop in the GDB stub, which may resume elsewhere */
	if (IS_ENABLED(CONFIG_GDBSTUB) &&
	    ((event_num == HEXAGON_EVENT_MACHINE_CHECK) || (event_num == HEXAGON_EVENT_DEBUG)) &&
	    z_hexagon_gdb_fault(event_num, ctx)) {
		return;
	}

	switch (event_num) {
	case HEXAGON_EVENT_MACHINE_CHECK:
		z_hexagon_fatal_error_ctx(K_ERR_CPU_EXCEPTION, event_num, ctx);
		break;

	case HEXAGON_EVENT_GENERAL_EXCEPTION:
		z_hexagon_exception_handler(event_num, ctx);
		break;

	case HEXAGON_EVENT_DEBUG:
		z_hexagon_fatal_error_ctx(K_ERR_CPU_EXCEPTION, event_num, ctx);
		break;

	case HEXAGON_EVENT_TRAP0:
		z_hexagon_trap0_handler(ctx);
		break;

	case HEXAGON_EVENT_INTERRUPT:
		z_hexagon_interrupt_handler(ctx);
		break;

	default:
		z_hexagon_fatal_error_ctx(K_ERR_SPURIOUS_IRQ, event_num, ctx);
		break;
	}

#ifdef CONFIG_USERSPACE
	if (event_num == HEXAGON_EVENT_TRAP0) {
		/* This thread's own trap0 handling has finished normally. */
		_current->arch.trap0_active = 0;
	}
#endif

	/*
	 * Disable interrupts before returning to the EVENT_EXIT assembly
	 * path.  EVENT_EXIT expects IE=0 for the preemption check and
	 * vmrte sequence.  HVM clears IE on event entry and the interrupt
	 * path never sets it, so skip the trap there.
	 */
	if (event_num != HEXAGON_EVENT_INTERRUPT) {
		hexagon_vm_setie(VM_INT_DISABLE);
	}
}

#ifdef CONFIG_HW_STACK_PROTECTION
void z_hexagon_stack_limit_handler(unsigned int event_num, struct event_context *ctx)
{
	bool in_isr = arch_is_in_isr();

	z_hexagon_event_handler(event_num, ctx);

	if (in_isr) {
		k_fatal_halt(K_ERR_STACK_CHK_FAIL);
	}
}
#endif

#ifdef CONFIG_USERSPACE
/*
 * Called from EVENT_EXIT after any context switch, with _current already
 * the thread about to resume. Skipped when trap0_active is set: that
 * means this resumption point is still the thread's own kernel-mode trap0
 * handler (preempted, not returning to real user mode) -- see
 * arch.trap0_active's comment in thread.h.
 */
void z_hexagon_event_exit_user_sync(void)
{
	if (!_current->arch.trap0_active) {
		z_hexagon_user_mode_sync();
	}
}
#endif

/* Handle general exceptions */
#define HEXAGON_CAUSE_NO_COPROC   0x16U

static bool hexagon_is_guard_page(uintptr_t va)
{
#ifdef CONFIG_THREAD_STACK_MEM_MAPPED
	uintptr_t start = (uintptr_t)_current->stack_info.mapped.addr;
	uintptr_t end = start + _current->stack_info.mapped.sz;

	return (start != 0U) && (IN_RANGE(va, start - CONFIG_MMU_PAGE_SIZE, start - 1U) ||
				 IN_RANGE(va, end, end + CONFIG_MMU_PAGE_SIZE - 1U));
#else
	ARG_UNUSED(va);
	return false;
#endif
}

static void z_hexagon_exception_handler(unsigned int event_num,
					struct event_context *ctx)
{
	uint32_t cause = ctx->gsr & GSR_CAUSE_MASK;

	/*
	 * GELR points at the faulting packet, it runs again on return. If
	 * HVX can't be used here, fall through to the fatal error below.
	 */
	if (IS_ENABLED(CONFIG_HEXAGON_HVX) && (cause == HEXAGON_CAUSE_NO_COPROC)) {
		if (z_hexagon_hvx_trap((ctx->gsr & BIT(HEXAGON_VM_GSR_IE_BIT)) != 0U)) {
			return;
		}
	}

	/* The packet runs again with the thread's new domain installed */
	if (IS_ENABLED(CONFIG_SMP) && IS_ENABLED(CONFIG_USERSPACE) &&
	    ((ctx->gsr & BIT(HEXAGON_VM_GSR_UM_BIT)) != 0U) && hexagon_mmu_fault_is_stale()) {
		return;
	}

	if (IS_ENABLED(CONFIG_DEMAND_PAGING) &&
	    hexagon_mmu_page_fault(ctx->badva, cause, (ctx->gsr & BIT(HEXAGON_VM_GSR_UM_BIT)) != 0U,
				   (ctx->gsr & BIT(HEXAGON_VM_GSR_IE_BIT)) != 0U)) {
		return;
	}

	if (IS_ENABLED(CONFIG_GDBSTUB) && z_hexagon_gdb_fault(event_num, ctx)) {
		return;
	}

	LOG_ERR("exception: cause=0x%x pc=0x%x", cause, ctx->gelr);

	if ((cause == (uint32_t)HEXAGON_CAUSE_STACK_LIMIT) ||
	    ((cause == (uint32_t)HEXAGON_CAUSE_PAGE_FAULT) && hexagon_is_guard_page(ctx->badva))) {
		z_hexagon_fatal_error_ctx(K_ERR_STACK_CHK_FAIL, event_num, ctx);
	}


	z_hexagon_fatal_error_ctx(K_ERR_CPU_EXCEPTION, event_num, ctx);
}

/* Handle trap0 (syscall) events.
 *
 * Under H2, trap0 generates GEVB entry 5.  GELR points to the instruction
 * AFTER the trap0, so the trap0 itself is at GELR-4.
 *
 * The event_context r6_r7[0] holds r6 which is the syscall number by
 * convention.
 */
static void z_hexagon_trap0_handler(struct event_context *ctx)
{
	/*
	 * HVM passes us any trap0 the VM's trap mask doesn't cover, with the
	 * number in GSR.CAUSE. Make hwconfig fail instead of faulting.
	 */
	if ((ctx->gsr & GSR_CAUSE_MASK) == (uint32_t)HEXAGON_VM_hwconfig) {
		ctx->r0_r1[0] = (uint32_t)-1;
		return;
	}

#ifdef CONFIG_USERSPACE
	{
		/* Minimal arch_esf: only args and syscall number matter. */
		struct arch_esf esf = { 0 };

		esf.r0 = ctx->r0_r1[0];
		esf.r1 = ctx->r0_r1[1];
		esf.r2 = ctx->r2_r3[0];
		esf.r3 = ctx->r2_r3[1];
		esf.r4 = ctx->r4_r5[0];
		esf.r5 = ctx->r4_r5[1];
		esf.r6 = ctx->r6_r7[0]; /* syscall number */
		esf.r7 = ctx->r6_r7[1];

		z_hexagon_syscall_handler(&esf);

		/* Write return value back to the event context */
		ctx->r0_r1[0] = esf.r0;
	}
#else
	/* trap0 should never fire without CONFIG_USERSPACE. */
	ARG_UNUSED(ctx);
	z_hexagon_fatal_error(K_ERR_CPU_EXCEPTION);
#endif
}

#define ACTIVE_IRQ_OFFLOAD_LINE 0U

static unsigned int hexagon_active_irq[CONFIG_MP_MAX_NUM_CPUS];

/* Handle interrupts */
static void z_hexagon_interrupt_handler(struct event_context *ctx)
{
	uint32_t irq_num;
	uint32_t cause = ctx->gsr & GSR_CAUSE_MASK;
	uint32_t *nested;

	/*
	 * GSR.CAUSE (bits 7:0) contains the virtual IRQ number
	 * delivered by H2 (e.g. 12 for the timer).  The interrupt
	 * has already been consumed from the pending bitmap, so
	 * vmintop GET would not find it.
	 */
	irq_num = cause;

	if (irq_num >= ARCH_IRQ_COUNT) {
		return; /* Out of range -- spurious */
	}

	unsigned int *active = &hexagon_active_irq[_current_cpu->id];
	unsigned int prev_active = *active;

	if (!IS_ENABLED(CONFIG_IRQ_OFFLOAD) || (irq_num != ACTIVE_IRQ_OFFLOAD_LINE)) {
		*active = irq_num + 1U;
	}

	/* Track ISR nesting so arch_is_in_isr() works correctly */
	nested = z_hexagon_curr_nested();
	(*nested)++;

	if (IS_ENABLED(CONFIG_HEXAGON_HVX)) {
		z_hexagon_hvx_isr_enter();
	}

	/* Call ISR from SW ISR table */
#if defined(CONFIG_GEN_SW_ISR_TABLE)
	const struct _isr_table_entry *entry = &_sw_isr_table[irq_num];

	if (IS_ENABLED(CONFIG_TRACING_ISR)) {
		sys_trace_isr_enter();
	}

	entry->isr(entry->arg);

	if (IS_ENABLED(CONFIG_TRACING_ISR)) {
		sys_trace_isr_exit();
	}
#else
	ARG_UNUSED(irq_num);
	z_irq_spurious(NULL);
#endif

	(*nested)--;

	if (IS_ENABLED(CONFIG_HEXAGON_HVX) && (*nested == 0U)) {
		z_hexagon_hvx_switch();
	}

	/* Re-enable the interrupt (H2 disables it on delivery) */
	hexagon_intc_ack(irq_num);

	*active = prev_active;
}

/* Enable an IRQ */
void arch_irq_enable(unsigned int irq)
{
	if (irq >= ARCH_IRQ_COUNT) {
		return;
	}

	/* Use interrupt controller abstraction */
	hexagon_intc_enable(irq);
}

/* Disable an IRQ */
void arch_irq_disable(unsigned int irq)
{
	if (irq >= ARCH_IRQ_COUNT) {
		return;
	}

	/* Use interrupt controller abstraction */
	hexagon_intc_disable(irq);
}

/* Check if IRQ is enabled */
int arch_irq_is_enabled(unsigned int irq)
{
	uint32_t status;

	if (irq >= ARCH_IRQ_COUNT) {
		return 0;
	}

	/* Use vmintop to query interrupt state */
	status = hexagon_vm_intop_status(irq);

	return (status & HEXAGON_INTOP_STATUS_ENABLED) != 0U;
}

/* Connect IRQ at runtime */
int arch_irq_connect_dynamic(unsigned int irq, unsigned int priority,
			     void (*routine)(const void *parameter), const void *parameter,
			     uint32_t flags)
{
	if (irq >= ARCH_IRQ_COUNT) {
		return -EINVAL;
	}

#ifdef CONFIG_DYNAMIC_INTERRUPTS
	z_isr_install(irq, routine, parameter);
#endif

	/* Set interrupt priority */
	hexagon_irq_priority_set(irq, priority);

	return irq;
}

/* Set interrupt priority */
void hexagon_irq_priority_set(unsigned int irq, unsigned int priority)
{
	if (irq >= ARCH_IRQ_COUNT || priority > HEXAGON_IRQ_PRIORITY_LOWEST) {
		return;
	}

	/* Use interrupt controller abstraction */
	hexagon_intc_set_priority(irq, priority);
}

/* Spurious interrupt handler */
FUNC_NORETURN void z_irq_spurious(const void *unused)
{
	ARG_UNUSED(unused);

#ifdef CONFIG_EMPTY_IRQ_SPURIOUS
	for (;;) {
	}
#else
	LOG_ERR("Spurious interrupt detected!");
	z_hexagon_fatal_error(K_ERR_SPURIOUS_IRQ);
#endif

	CODE_UNREACHABLE;
}

unsigned int arch_irq_get_active(void)
{
	unsigned int key = arch_irq_lock();
	unsigned int biased = hexagon_active_irq[_current_cpu->id];

	arch_irq_unlock(key);

	return (biased == 0U) ? K_IRQ_ACTIVE_NONE : (biased - 1U);
}
