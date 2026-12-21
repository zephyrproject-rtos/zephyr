/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/irq.h>
#include <zephyr/tracing/tracing.h>

/*
 * The core stops at a wfi that directly follows a return whose address was loaded just
 * before it, although the wfi is never reached, and stays stopped until the next
 * interrupt. With the wfi as the first instruction of a function, the last instruction
 * of the function that the linker places before it is such a return. Two instructions
 * ahead of the wfi keep it out of the reach of any jump before them.
 */
#define BAO1X_WFI ".option push\n.option norvc\nnop\nnop\nwfi\n.option pop\n"

void arch_cpu_idle(void)
{
	if (IS_ENABLED(CONFIG_SYS_IDLE_HOOKS)) {
		sys_trace_idle();
	}

	__asm__ volatile(BAO1X_WFI);

	if (IS_ENABLED(CONFIG_SYS_IDLE_HOOKS)) {
		sys_trace_idle_exit();
	}

	irq_unlock(RV_STATUS_IE);
}

void arch_cpu_atomic_idle(unsigned int key)
{
	if (IS_ENABLED(CONFIG_SYS_IDLE_HOOKS)) {
		sys_trace_idle();
	}

	__asm__ volatile(BAO1X_WFI);

	if (IS_ENABLED(CONFIG_SYS_IDLE_HOOKS)) {
		sys_trace_idle_exit();
	}

	irq_unlock(key);
}
