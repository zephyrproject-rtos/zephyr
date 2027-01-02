/*
 * Copyright (c) 2016 Jean-Paul Etienne <fractalclone@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Private kernel definitions
 *
 * This file contains private kernel function/macro definitions and various
 * other definitions for the RISCV processor architecture.
 */

#ifndef ZEPHYR_ARCH_RISCV_INCLUDE_KERNEL_ARCH_FUNC_H_
#define ZEPHYR_ARCH_RISCV_INCLUDE_KERNEL_ARCH_FUNC_H_

#include <kernel_arch_data.h>
#include <pmp.h>
#include <counters.h>

#include <zephyr/platform/hooks.h>

#ifdef CONFIG_CUSTOM_STACK_GUARD
void z_riscv_custom_stack_guard_init(void);

/*
 * Enable the custom stack guard for the given thread's stack.
 *
 * @thread may be NULL when CONFIG_MULTITHREADING is disabled, since no
 * thread object exists for the main thread in that mode; implementations
 * must handle NULL and guard the main stack instead.
 */
void z_riscv_custom_stack_guard_enable(struct k_thread *thread);

void z_riscv_custom_stack_guard_disable(void);
bool z_riscv_custom_stack_guard_is_fault(struct arch_esf *esf);
#endif /* CONFIG_CUSTOM_STACK_GUARD */

#ifdef CONFIG_RISCV_HAS_CUSTOM_CHECK_RESCHEDULE
/*
 * Called from the ISR wrapper on the way back to thread context, when a
 * reschedule is pending. @esf is the context the trap interrupted. Return
 * false to resume it without rescheduling.
 */
bool z_riscv_custom_check_reschedule(const struct arch_esf *esf);
#endif /* CONFIG_RISCV_HAS_CUSTOM_CHECK_RESCHEDULE */

#ifdef CONFIG_RISCV_HAS_CUSTOM_FAULT_HANDLER
/* Called first by z_riscv_fault(). Return true when the exception is
 * resolved and the faulting context can resume.
 */
bool z_riscv_custom_fault_handler(struct arch_esf *esf);
#endif /* CONFIG_RISCV_HAS_CUSTOM_FAULT_HANDLER */

#ifdef CONFIG_RISCV_HAS_CUSTOM_THREAD_CONTEXT
void z_riscv_custom_thread_init(struct k_thread *thread);
void z_riscv_custom_thread_abort(struct k_thread *thread);
#endif /* CONFIG_RISCV_HAS_CUSTOM_THREAD_CONTEXT */

#ifdef __cplusplus
extern "C" {
#endif

#ifndef _ASMLANGUAGE

static ALWAYS_INLINE void arch_kernel_init(void)
{
#if defined(CONFIG_THREAD_LOCAL_STORAGE) && !defined(CONFIG_STACK_CANARIES_TLS_PREPEND)
	__asm__ volatile ("li tp, 0");
#endif
#if defined(CONFIG_SMP) || defined(CONFIG_USERSPACE)
#ifdef CONFIG_RISCV_S_MODE
	csr_write(sscratch, &_kernel.cpus[0]);
#else
	csr_write(mscratch, &_kernel.cpus[0]);
#endif
#endif
#ifdef CONFIG_SMP
#ifdef CONFIG_RISCV_S_MODE_EXTERNAL_SBI
	/* mhartid is an M-mode CSR and traps from S-mode; use the boot hart id
	 * kconfig variable.
	 */
	_kernel.cpus[0].arch.hartid = CONFIG_RV_BOOT_HART;
#else
	_kernel.cpus[0].arch.hartid = csr_read(mhartid);
#endif /* CONFIG_RISCV_S_MODE_EXTERNAL_SBI */
	_kernel.cpus[0].arch.online = true;
#endif
#if ((CONFIG_MP_MAX_NUM_CPUS) > 1)
	unsigned int cpu_node_list[] = {
		DT_FOREACH_CPU_STATUS_OKAY_SEP(DT_REG_ADDR, (,))
	};
	unsigned int cpu_num, hart_x;

	for (cpu_num = 1, hart_x = 0; cpu_num < arch_num_cpus(); cpu_num++) {
		if (cpu_node_list[hart_x] == _kernel.cpus[0].arch.hartid) {
			hart_x++;
		}
		_kernel.cpus[cpu_num].arch.hartid = cpu_node_list[hart_x];
		hart_x++;
	}
#endif
#if defined(CONFIG_RISCV_PMP) && !defined(CONFIG_RISCV_S_MODE)
	z_riscv_pmp_init();
#endif
#ifdef CONFIG_RISCV_USER_COUNTER_ACCESS
	z_riscv_counteren_init();
#endif
#if defined(CONFIG_RISCV_LANDING_PADS) && !defined(CONFIG_RISCV_S_MODE)
	csr_set(mseccfg, MSECCFG_MLPE);
#elif defined(CONFIG_RISCV_LANDING_PADS)

#if defined(CONFIG_RISCV_S_MODE_EXTERNAL_SBI)
/* TODO: Implement SBI FWFT call once FWFT extension is supported in M-mode SBI runtime */
#endif

#if defined(CONFIG_USERSPACE)
	csr_set(senvcfg, SENVCFG_LPE);
#endif
#endif
#ifdef CONFIG_CUSTOM_STACK_GUARD
	z_riscv_custom_stack_guard_init();
#endif /* CONFIG_CUSTOM_STACK_GUARD */
	soc_per_core_init_hook();
}

static ALWAYS_INLINE void
arch_switch(void *switch_to, void **switched_from)
{
	extern void z_riscv_switch(struct k_thread *new, struct k_thread *old);
	struct k_thread *new = switch_to;
	struct k_thread *old = CONTAINER_OF(switched_from, struct k_thread,
					    switch_handle);
#ifdef CONFIG_RISCV_ALWAYS_SWITCH_THROUGH_ECALL
	arch_syscall_invoke2((uintptr_t)new, (uintptr_t)old, RV_ECALL_SCHEDULE);
#else
	z_riscv_switch(new, old);
#endif
}

void z_riscv_fatal_error(unsigned int reason,
				       const struct arch_esf *esf);

#ifdef CONFIG_RISCV_MMU
uintptr_t z_riscv_kernel_satp(void);
#ifdef CONFIG_RISCV_MMU_STACK_GUARD
void z_riscv_mmu_map_guard_page(const struct k_thread *thread);
#endif
#ifdef CONFIG_USERSPACE
void z_riscv_mmu_map_user_stack(struct k_thread *thread);
#ifdef CONFIG_MEM_DOMAIN_ISOLATED_STACKS
void z_riscv_mmu_switch_stack_perms(struct k_thread *old_thread,
				    struct k_thread *new_thread);
#endif /* CONFIG_MEM_DOMAIN_ISOLATED_STACKS */
__attribute__((noreturn)) void z_riscv_userspace_enter(k_thread_entry_t entry,
						       void *p1, void *p2,
						       void *p3,
						       unsigned long user_sp,
						       uintptr_t domain_satp);
#endif /* CONFIG_USERSPACE */
#endif /* CONFIG_RISCV_MMU */

static inline bool arch_is_in_isr(void)
{
#ifdef CONFIG_SMP
	unsigned int key = arch_irq_lock();
	bool ret = arch_curr_cpu()->nested != 0U;

	arch_irq_unlock(key);
	return ret;
#else
	return _kernel.cpus[0].nested != 0U;
#endif
}


#ifdef CONFIG_IRQ_OFFLOAD
int z_irq_do_offload(void);
#endif

#ifdef CONFIG_FPU_SHARING
void arch_flush_local_fpu(void);
void arch_flush_fpu_ipi(unsigned int cpu);
void z_riscv_fpu_flush_thread(struct k_thread *thread);
#endif

#ifdef CONFIG_RISCV_VECTOR
void z_riscv_vector_init(void);

/* OP-V instructions of the OPFVV and OPFVF categories access the FPU state. */
static inline bool z_riscv_is_vector_fp_insn(uint32_t insn)
{
	uint32_t funct3 = (insn >> 12) & 0x7U;

	return (insn & 0x7fU) == 0x57U && (funct3 == 1U || funct3 == 5U);
}
#endif

#ifndef CONFIG_MULTITHREADING
extern FUNC_NORETURN void z_riscv_switch_to_main_no_multithreading(
	k_thread_entry_t main_func, void *p1, void *p2, void *p3);

#define ARCH_SWITCH_TO_MAIN_NO_MULTITHREADING \
	z_riscv_switch_to_main_no_multithreading

#endif /* !CONFIG_MULTITHREADING */

#endif /* _ASMLANGUAGE */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_RISCV_INCLUDE_KERNEL_ARCH_FUNC_H_ */
