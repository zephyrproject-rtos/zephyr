/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/barrier.h>
#include <kernel_internal.h>
#include <kernel_arch_func.h>
#include <ipi.h>
#include <ksmp.h>
#include <hexagon_vm.h>
#include <hexagon_mmu.h>
#include <irq.h>

BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS <= HEXAGON_VM_MAX_VCPUS, "more CPUs than HVM VCPUs");
BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS <= DT_CHILD_NUM_STATUS_OKAY(DT_PATH(cpus)),
	     "more CPUs than devicetree cpu nodes");

#ifdef CONFIG_SMP
struct z_hexagon_gp_block z_hexagon_gp_blocks[CONFIG_MP_MAX_NUM_CPUS];
struct z_hexagon_gp_block *z_hexagon_start_gp_block;
#endif

static struct {
	arch_cpustart_t fn;
	void *arg;
	char *stack;
} start_args;

FUNC_NORETURN void z_hexagon_secondary_entry(void);
FUNC_NORETURN void z_hexagon_secondary_c(void);

/* Each CPU enables only its own IPI line, so a post hits one CPU */
static void ipi_enable_curr(void)
{
	int32_t irq = HEXAGON_IPI_IRQ_BASE + (int32_t)arch_proc_id();

	(void)hexagon_vm_intop_locen(irq);
	(void)hexagon_vm_intop_globen(irq);
}

#ifdef CONFIG_SMP
static void ipi_isr(const void *arg)
{
	ARG_UNUSED(arg);

	if (IS_ENABLED(CONFIG_USERSPACE)) {
		hexagon_mmu_evict_poll();
	}
	z_sched_ipi();
}

void arch_sched_directed_ipi(uint32_t cpu_bitmap)
{
	unsigned int num_cpus = arch_num_cpus();

	for (unsigned int i = 0U; i < num_cpus; i++) {
		if ((cpu_bitmap & BIT(i)) != 0U) {
			(void)hexagon_vm_intop_post(HEXAGON_IPI_IRQ_BASE + (int32_t)i, 0);
		}
	}
}

void arch_sched_broadcast_ipi(void)
{
	arch_sched_directed_ipi(CPU_MASK_ALL & ~BIT(arch_proc_id()));
}

/*
 * Yield the VCPU every few spins so HVM can run the lock holder if it
 * shares our hardware thread. A yield traps, so not on every spin.
 */
#define SPIN_RELAX_YIELD_EVERY 8U

void arch_spin_relax(void)
{
	static uint8_t count[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t cpu = arch_proc_id();

	if (IS_ENABLED(CONFIG_USERSPACE)) {
		hexagon_mmu_evict_poll();
	}
	count[cpu]++;
	if ((count[cpu] % SPIN_RELAX_YIELD_EVERY) == 0U) {
		hexagon_vm_yield();
	}
}

#define IPI_CONNECT(n, _)                                                                          \
	IRQ_CONNECT(HEXAGON_IPI_IRQ_BASE + (n), HEXAGON_IRQ_PRIORITY_HIGHEST, ipi_isr, NULL, 0)

int arch_smp_init(void)
{
	LISTIFY(CONFIG_MP_MAX_NUM_CPUS, IPI_CONNECT, (;));
	ipi_enable_curr();

	return 0;
}
#endif

void arch_cpu_start(int cpu_num, k_thread_stack_t *stack, int sz, arch_cpustart_t fn, void *arg)
{
	char *top = (char *)ROUND_DOWN((uintptr_t)K_KERNEL_STACK_BUFFER(stack) + sz,
				       ARCH_STACK_PTR_ALIGN);

	start_args.fn = fn;
	start_args.arg = arg;
	start_args.stack = K_KERNEL_STACK_BUFFER(stack);
	if (IS_ENABLED(CONFIG_SMP)) {
		z_hexagon_start_gp_block = &z_hexagon_gp_blocks[cpu_num];
		z_hexagon_start_gp_block->cpu = &_kernel.cpus[cpu_num];
		z_hexagon_start_gp_block->id = (uint32_t)cpu_num;
	}

	barrier_dmem_fence_full();

	if (hexagon_vm_start(z_hexagon_secondary_entry, top) < 0) {
		printk("vmstart failed for CPU %d\n", cpu_num);
		k_panic();
	}
}

FUNC_NORETURN FUNC_NO_STACK_PROTECTOR void z_hexagon_secondary_c(void)
{
	if (IS_ENABLED(CONFIG_THREAD_LOCAL_STORAGE)) {
		z_hexagon_boot_tls_init(start_args.stack);
	}

	if (IS_ENABLED(CONFIG_SMP)) {
		ipi_enable_curr();
	}

	if (IS_ENABLED(CONFIG_IRQ_OFFLOAD)) {
		irq_enable(HEXAGON_IRQ_OFFLOAD_LINE);
	}

	start_args.fn(start_args.arg);
	CODE_UNREACHABLE;
}
