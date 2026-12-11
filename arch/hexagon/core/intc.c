/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/kernel.h>
#include <errno.h>
#include <hexagon_vm.h>
#include <irq.h>
#include <hexagon_intc.h>

/* Re-enable interrupt after delivery (end-of-interrupt) */
void hexagon_intc_ack(uint32_t irq)
{
	if (irq < ARCH_IRQ_COUNT) {
		hexagon_vm_intop_globen((int32_t)irq);
	}
}

/* Set interrupt pending (for software interrupts) */
void hexagon_intc_set_pending(uint32_t irq)
{
	if (irq < ARCH_IRQ_COUNT) {
		/* Use VM hypercall to post interrupt */
		hexagon_vm_intop_post((int32_t)irq, 0);
	}
}

/* Enable interrupt using VM hypercalls */
void hexagon_intc_enable(uint32_t irq)
{
	if (irq < ARCH_IRQ_COUNT) {
		/*
		 * Shared interrupts (16 and up) also need the per-cpu
		 * enable, or HVM never delivers them. locen fails for
		 * cpuints (0-15), which is harmless.
		 */
		unsigned int key = arch_irq_lock();

		hexagon_vm_intop_locen((int32_t)irq);
		hexagon_vm_intop_globen((int32_t)irq);
		arch_irq_unlock(key);
	}
}

/* Disable interrupt using VM hypercalls */
void hexagon_intc_disable(uint32_t irq)
{
	if (irq < ARCH_IRQ_COUNT) {
		hexagon_vm_intop_globdis((int32_t)irq);
	}
}

/* Set interrupt priority - not supported by VM operations, stub only */
void hexagon_intc_set_priority(uint32_t irq, uint32_t priority)
{
	/* VM interrupt operations don't support priority setting */
	/* This is a stub for compatibility */
	ARG_UNUSED(irq);
	ARG_UNUSED(priority);
}

/* Trigger software interrupt */
int hexagon_irq_trigger(unsigned int irq)
{
	if (irq >= ARCH_IRQ_COUNT) {
		return -EINVAL;
	}

	/* Use VM hypercall to post interrupt */
	hexagon_intc_set_pending(irq);
	return 0;
}

/* Initialize interrupt controller using VM hypercalls */
void hexagon_intc_init(void)
{
	/* Disable all interrupts initially */
	for (int i = 0; i < ARCH_IRQ_COUNT; i++) {
		hexagon_vm_intop_globdis(i);
	}
}

void arch_irq_set_pending(unsigned int irq)
{
	hexagon_intc_set_pending(irq);
}

void arch_irq_clear_pending(unsigned int irq)
{
	if (irq < ARCH_IRQ_COUNT) {
		hexagon_vm_intop_clear((int32_t)irq);
	}
}

bool arch_irq_is_pending(unsigned int irq)
{
	if (irq >= ARCH_IRQ_COUNT) {
		return false;
	}

	uint32_t status = (uint32_t)hexagon_vm_intop_status((int32_t)irq);

	return (status & HEXAGON_INTOP_STATUS_PENDING) != 0U;
}
