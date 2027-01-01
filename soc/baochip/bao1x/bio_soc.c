/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/toolchain.h>

/* A BIO core has no interrupts, so there is nothing to lock out */

unsigned int z_soc_irq_lock(void)
{
	return 0;
}

void z_soc_irq_unlock(unsigned int key)
{
	ARG_UNUSED(key);
}

bool z_soc_irq_unlocked(unsigned int key)
{
	ARG_UNUSED(key);

	return true;
}

/* Nothing can wake a core that waits, so idling returns at once */

void arch_cpu_idle(void)
{
}

void arch_cpu_atomic_idle(unsigned int key)
{
	ARG_UNUSED(key);
}
