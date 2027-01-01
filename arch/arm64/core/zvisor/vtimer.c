/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>

#include "zvisor_priv.h"

#define CNTV_CTL_ISTATUS_BIT	BIT64(2)

/* Set by vtimer_isr() when the physical PPI fires while the vCPU is in EL2 */
static bool vtimer_masked[CONFIG_MP_MAX_NUM_CPUS];

/* Mask the physical PPI in EL2 until arm64_vtimer_sync() activates it in the GICR */
static void vtimer_isr(const void *arg)
{
	ARG_UNUSED(arg);

	irq_disable(ARM_TIMER_VIRTUAL_IRQ);
	vtimer_masked[arch_curr_cpu()->id] = true;
}

void arm64_vtimer_init(void)
{
	IRQ_CONNECT(ARM_TIMER_VIRTUAL_IRQ, ARM_TIMER_VIRTUAL_PRIO, vtimer_isr, NULL,
		    ARM_TIMER_VIRTUAL_FLAGS);

	zero_cntv_ctl_el0();
	barrier_isync_fence_full();
	vtimer_masked[arch_curr_cpu()->id] = false;
	irq_enable(ARM_TIMER_VIRTUAL_IRQ);
}

void arm64_vtimer_reset(struct arm64_vtimer *vtimer)
{
	unsigned int key = arch_irq_lock();

	zero_cntv_ctl_el0();
	barrier_isync_fence_full();
	zero_sysreg(cntv_cval_el0);
	vtimer->asserted = false;
	vtimer_masked[arch_curr_cpu()->id] = false;
	irq_enable(ARM_TIMER_VIRTUAL_IRQ);
	arch_irq_unlock(key);
}

void arm64_vtimer_cleanup(struct arm64_vtimer *vtimer, struct arm64_vgic3_cpu *gic)
{
	unsigned int key = arch_irq_lock();

	zero_cntv_ctl_el0();
	barrier_isync_fence_full();
	zero_sysreg(cntv_cval_el0);
	arm64_vgic3_cpu_clear_ppi(gic, ARM_TIMER_VIRTUAL_IRQ);
	vtimer->asserted = false;
	vtimer_masked[arch_curr_cpu()->id] = false;
	irq_enable(ARM_TIMER_VIRTUAL_IRQ);
	arch_irq_unlock(key);
}

void arm64_vtimer_sync(struct arm64_vtimer *vtimer, struct arm64_vgic3_cpu *gic)
{
	unsigned int cpu = arch_curr_cpu()->id;
	uint64_t ctl = read_cntv_ctl_el0();
	bool line = (ctl & (CNTV_CTL_ENABLE_BIT | CNTV_CTL_IMASK_BIT | CNTV_CTL_ISTATUS_BIT)) ==
		    (CNTV_CTL_ENABLE_BIT | CNTV_CTL_ISTATUS_BIT);
	bool masked = vtimer_masked[cpu];

	if (!line && !vtimer->asserted && !masked) {
		return;
	}

	vtimer->asserted = line;
	arm64_vgic3_cpu_set_ppi(gic, ARM_TIMER_VIRTUAL_IRQ, line);
	if (masked) {
		vtimer_masked[cpu] = false;
		irq_enable(ARM_TIMER_VIRTUAL_IRQ);
	}
}
