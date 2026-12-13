/*
 * Copyright (c) 2021 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/riscv/hart.h>
#include <zephyr/kernel.h>
#include <kernel_arch_interface.h>
#include <ipi.h>

#define CLINT_NODE DT_NODELABEL(clint)
#if !DT_NODE_EXISTS(CLINT_NODE)
#error "Label 'clint' is not defined in the devicetree."
#endif
#define MSIP_BASE DT_REG_ADDR_RAW(CLINT_NODE)

/*
 * A SiFive CLINT has up to 4095 MSIP registers. The last word before
 * MTIMECMP at offset 0x4000 is reserved. Some nodes expose only MSIP.
 */
#define CLINT_MSIP_COUNT MIN(DT_REG_SIZE(CLINT_NODE) / sizeof(uint32_t), 4095U)

Z_RISCV_CHECK_HART_INDEXES(CLINT_NODE, RISCV_IRQ_MSOFT, CLINT_MSIP_COUNT);

#if Z_RISCV_HART_MAP_REQUIRED(CLINT_NODE)
static uint32_t msip_index[CONFIG_MP_MAX_NUM_CPUS];

#define MSIP(cpu) ((volatile uint32_t *)MSIP_BASE)[msip_index[cpu]]
#else
#define MSIP(cpu) ((volatile uint32_t *)MSIP_BASE)[z_riscv_cpu_hart_id(cpu)]
#endif

static atomic_val_t cpu_pending_ipi[CONFIG_MP_MAX_NUM_CPUS];
#define IPI_SCHED     0
#define IPI_FPU_FLUSH 1

void arch_sched_directed_ipi(uint32_t cpu_bitmap)
{
	unsigned int key = arch_irq_lock();
	unsigned int id = _current_cpu->id;
	unsigned int num_cpus = arch_num_cpus();

	for (unsigned int i = 0; i < num_cpus; i++) {
		if ((i != id) && _kernel.cpus[i].arch.online && ((cpu_bitmap & BIT(i)) != 0)) {
			atomic_set_bit(&cpu_pending_ipi[i], IPI_SCHED);
			MSIP(i) = 1;
		}
	}

	arch_irq_unlock(key);
}

#ifdef CONFIG_FPU_SHARING
void arch_flush_fpu_ipi(unsigned int cpu)
{
	atomic_set_bit(&cpu_pending_ipi[cpu], IPI_FPU_FLUSH);
	MSIP(cpu) = 1;
}
#endif /* CONFIG_FPU_SHARING */

static void sched_ipi_handler(const void *unused)
{
	ARG_UNUSED(unused);

	MSIP(_current_cpu->id) = 0;

	atomic_val_t pending_ipi = atomic_clear(&cpu_pending_ipi[_current_cpu->id]);

	if (pending_ipi & ATOMIC_MASK(IPI_SCHED)) {
		z_sched_ipi();
	}
#ifdef CONFIG_FPU_SHARING
	if (pending_ipi & ATOMIC_MASK(IPI_FPU_FLUSH)) {
		/* disable IRQs */
		csr_clear(mstatus, MSTATUS_IEN);
		/* perform the flush */
		arch_flush_local_fpu();
		/*
		 * No need to re-enable IRQs here as long as
		 * this remains the last case.
		 */
	}
#endif /* CONFIG_FPU_SHARING */
}

#ifdef CONFIG_FPU_SHARING
/*
 * Make sure there is no pending FPU flush request for this CPU while
 * waiting for a contended spinlock to become available. This prevents
 * a deadlock when the lock we need is already taken by another CPU
 * that also wants its FPU content to be reinstated while such content
 * is still live in this CPU's FPU.
 */
void arch_spin_relax(void)
{
	atomic_val_t *pending_ipi = &cpu_pending_ipi[_current_cpu->id];

	if (atomic_test_and_clear_bit(pending_ipi, IPI_FPU_FLUSH)) {
		/*
		 * We may not be in IRQ context here hence cannot use
		 * arch_flush_local_fpu() directly. Use the helper that
		 * flushes the FPU context without altering thread options.
		 */
		z_riscv_fpu_flush_thread(_current_cpu->arch.fpu_owner);
	}
}
#endif /* CONFIG_FPU_SHARING */

int arch_smp_init(void)
{
#if Z_RISCV_HART_MAP_REQUIRED(CLINT_NODE)
	static const struct z_riscv_hart_target targets[] = {
		Z_RISCV_HART_TARGETS(CLINT_NODE, RISCV_IRQ_MSOFT)
	};

	z_riscv_hart_map_init(msip_index, targets, ARRAY_SIZE(targets));
#endif

	IRQ_CONNECT(RISCV_IRQ_MSOFT, 0, sched_ipi_handler, NULL, 0);
	irq_enable(RISCV_IRQ_MSOFT);

	return 0;
}
