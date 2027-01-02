/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/ztest.h>

#ifdef CONFIG_MULTI_LEVEL_INTERRUPTS
/* qemu_cortex_m3 has only an NVIC. Exercise the extra vector slots without
 * requiring a second interrupt controller on the emulated SoC.
 */
void z_soc_irq_enable(unsigned int irq)
{
	arm_irq_enable(irq);
}

void z_soc_irq_disable(unsigned int irq)
{
	arm_irq_disable(irq);
}

int z_soc_irq_is_enabled(unsigned int irq)
{
	return arm_irq_is_enabled(irq);
}
#endif

ZTEST(vector_layout, test_vector_extent)
{
	/* Cortex-M has sixteen exception entries before the generated IRQ vectors. */
	const size_t exception_count = 16U;
	const size_t expected_bytes = (exception_count + IRQ_TABLE_SIZE) * sizeof(uint32_t);

	zassert_equal((uintptr_t)_vector_end - (uintptr_t)_vector_start, expected_bytes,
		      "Vector end must include every IRQ vector and exclude guard padding");
}

ZTEST_SUITE(vector_layout, NULL, NULL, NULL, NULL, NULL);
