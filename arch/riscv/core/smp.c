/*
 * Copyright (c) 2021 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <counters.h>
#include <zephyr/irq.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/arch/riscv/irq.h>
#include <zephyr/drivers/pm_cpu_ops.h>
#include <zephyr/platform/hooks.h>
#if defined(CONFIG_RISCV_IMSIC)
#include <zephyr/drivers/interrupt_controller/riscv_imsic.h>
#endif

volatile struct {
	arch_cpustart_t fn;
	void *arg;
} riscv_cpu_init[CONFIG_MP_MAX_NUM_CPUS];

volatile uintptr_t __noinit riscv_cpu_wake_flag;
volatile uintptr_t riscv_cpu_boot_flag;
volatile void *riscv_cpu_sp;

extern void __start(void);

#if defined(CONFIG_RISCV_SOC_INTERRUPT_INIT)
void soc_interrupt_init(void);
#endif

void arch_cpu_start(int cpu_num, k_thread_stack_t *stack, int sz,
		    arch_cpustart_t fn, void *arg)
{
	riscv_cpu_init[cpu_num].fn = fn;
	riscv_cpu_init[cpu_num].arg = arg;

	riscv_cpu_sp = K_KERNEL_STACK_BUFFER(stack) + sz;
	riscv_cpu_boot_flag = 0U;

#ifdef CONFIG_PM_CPU_OPS
	if (pm_cpu_on(cpu_num, (uintptr_t)&__start)) {
		printk("Failed to boot secondary CPU %d\n", cpu_num);
		return;
	}
#endif

	/* Order startup data stores before publishing the hart ID. */
	__asm__ volatile("fence rw, w" ::: "memory");

	while (riscv_cpu_boot_flag == 0U) {
		riscv_cpu_wake_flag = _kernel.cpus[cpu_num].arch.hartid;
	}
}

void arch_secondary_cpu_init(int hartid)
{
	unsigned int i;
	unsigned int cpu_num = 0;

	for (i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if (_kernel.cpus[i].arch.hartid == hartid) {
			cpu_num = i;
			break;
		}
	}

#ifdef CONFIG_RISCV_S_MODE_EXTERNAL_SBI
	csr_write(sscratch, &_kernel.cpus[cpu_num]);
#else
	csr_write(mscratch, &_kernel.cpus[cpu_num]);
#endif

	/*
	 * The no-match check must sit after the mscratch write:
	 * arch_curr_cpu() reads mscratch, so the fatal path needs the
	 * per-CPU pointer set first. Note that on the no-match path
	 * cpu_num is still 0, so the panic is reported against whatever
	 * CPU 0 is running.
	 */
	if (i >= CONFIG_MP_MAX_NUM_CPUS) {
		k_panic();
	}

#ifdef CONFIG_RISCV_MMU
	/* Adopt the kernel page tables before any driver access: device MMIO
	 * is mapped at non-identity VAs and paging starts off on this hart.
	 */
	csr_write(satp, z_riscv_kernel_satp());
	__asm__ volatile("sfence.vma" ::: "memory");
#endif

#ifdef CONFIG_SMP
	_kernel.cpus[cpu_num].arch.online = true;
#endif
#if defined(CONFIG_MULTITHREADING) && defined(CONFIG_THREAD_LOCAL_STORAGE)
	__asm__("mv tp, %0" : : "r" (z_idle_threads[cpu_num].tls));
#endif
#if defined(CONFIG_RISCV_SOC_INTERRUPT_INIT)
	soc_interrupt_init();
#endif
#ifdef CONFIG_RISCV_PMP
	z_riscv_pmp_init();
#endif
#ifdef CONFIG_RISCV_USER_COUNTER_ACCESS
	z_riscv_counteren_init();
#endif
#ifdef CONFIG_RISCV_LANDING_PADS
	csr_set(mseccfg, MSECCFG_MLPE);
#endif
#ifdef CONFIG_CUSTOM_STACK_GUARD
	z_riscv_custom_stack_guard_init();
#endif /* CONFIG_CUSTOM_STACK_GUARD */
#ifdef CONFIG_SMP
#ifdef CONFIG_RISCV_S_MODE_EXTERNAL_SBI
	irq_enable(RISCV_IRQ_SSOFT);
#else
	irq_enable(RISCV_IRQ_MSOFT);
#endif
#endif /* CONFIG_SMP */
#if defined(CONFIG_PLIC_IRQ_AFFINITY) || defined(CONFIG_RISCV_APLIC_DIRECT_IRQ_AFFINITY)
	/* Enable on secondary cores so that they can respond to PLIC */
#ifdef CONFIG_RISCV_S_MODE_EXTERNAL_SBI
	irq_enable(RISCV_IRQ_SEXT);
#else
	irq_enable(RISCV_IRQ_MEXT);
#endif
#endif /* CONFIG_PLIC_IRQ_AFFINITY || CONFIG_RISCV_APLIC_DIRECT_IRQ_AFFINITY */
#if defined(CONFIG_RISCV_IMSIC) && defined(CONFIG_SMP)
	/* Initialize IMSIC on secondary CPU */
	z_riscv_imsic_secondary_init();
#endif /* CONFIG_RISCV_IMSIC && CONFIG_SMP */
#ifdef CONFIG_RISCV_SMRNMI_ENABLE_NMI_DELIVERY
	(void)csr_read_set(CSR_MNSTATUS, MNSTATUS_NMIE);
#endif
	soc_per_core_init_hook();
	riscv_cpu_init[cpu_num].fn(riscv_cpu_init[cpu_num].arg);
}
