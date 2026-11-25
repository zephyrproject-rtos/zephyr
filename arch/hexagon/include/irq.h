/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_IRQ_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_IRQ_H_

#ifndef _ASMLANGUAGE
#include <zephyr/irq.h>
#include <zephyr/sw_isr_table.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Number of interrupts matches the Kconfig-defined NUM_IRQS */
#define ARCH_IRQ_COUNT CONFIG_NUM_IRQS

/* Event numbers */
#define HEXAGON_EVENT_MACHINE_CHECK     1
#define HEXAGON_EVENT_GENERAL_EXCEPTION 2
#define HEXAGON_EVENT_DEBUG             3
#define HEXAGON_EVENT_TRAP0             5
#define HEXAGON_EVENT_INTERRUPT         7

/* Interrupt priority levels (0-63, 0 is highest) */
#define HEXAGON_IRQ_PRIORITY_HIGHEST 0
#define HEXAGON_IRQ_PRIORITY_LOWEST  63

/*
 * Software trigger for irq_offload. The lowest device IRQ is the timer at
 * 0x0c, so IRQ 0 is free.
 */
#define HEXAGON_IRQ_OFFLOAD_LINE 0

/* The scheduler IPI of CPU n is IRQ HEXAGON_IPI_IRQ_BASE + n */
#define HEXAGON_IPI_IRQ_BASE 26

#ifndef _ASMLANGUAGE

/*
 * Interrupt lock/unlock via HVM trap1 calls (vmsetie/vmgetie).
 *
 * vmsetie (trap1 #3) sets the interrupt-enable flag and returns the
 * previous value in r0.  vmgetie (trap1 #4) returns the current value.
 * With CCR.GRE set these are fast virtual instructions handled inline
 * by the CPU.
 *
 * Following the same pattern as the Linux kernel:
 *   arch_irq_lock   -> vmsetie(VM_INT_DISABLE)  returns old IE
 *   arch_irq_unlock -> vmsetie(key)              restores old IE
 */
static ALWAYS_INLINE unsigned int arch_irq_lock(void)
{
	return hexagon_vm_setie(VM_INT_DISABLE);
}

static ALWAYS_INLINE void arch_irq_unlock(unsigned int key)
{
	hexagon_vm_setie(key);
}

static ALWAYS_INLINE bool arch_irq_unlocked(unsigned int key)
{
	return key != 0;
}

static ALWAYS_INLINE bool arch_cpu_irqs_are_enabled(void)
{
	return hexagon_vm_getie() != VM_INT_DISABLE;
}

/* Enable specific IRQ */
void arch_irq_enable(unsigned int irq);

/* Disable specific IRQ */
void arch_irq_disable(unsigned int irq);

/* Check if IRQ is enabled */
int arch_irq_is_enabled(unsigned int irq);

#ifdef CONFIG_DYNAMIC_INTERRUPTS
/* Connect IRQ at runtime */
int arch_irq_connect_dynamic(unsigned int irq, unsigned int priority,
			     void (*routine)(const void *parameter), const void *parameter,
			     uint32_t flags);
#endif

/* Hexagon-specific interrupt operations */
void hexagon_irq_priority_set(unsigned int irq, unsigned int priority);
int hexagon_irq_trigger(unsigned int irq);

#ifdef __cplusplus
}
#endif

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_IRQ_H_ */
