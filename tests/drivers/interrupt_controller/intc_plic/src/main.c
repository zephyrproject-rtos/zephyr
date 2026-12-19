/*
 * Copyright (c) 2023 Antmicro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/ztest.h>

uint32_t local_irq_to_reg_index(uint32_t local_irq);
uint32_t local_irq_to_reg_offset(uint32_t local_irq);

ZTEST_SUITE(intc_plic, NULL, NULL, NULL, NULL, NULL);

/* Test calculating the register index from a local IRQ number */
ZTEST(intc_plic, test_local_irq_to_reg_index)
{
	zassert_equal(0, local_irq_to_reg_index(0x1f));
	zassert_equal(1, local_irq_to_reg_index(0x20));
	zassert_equal(1, local_irq_to_reg_index(0x3f));
	zassert_equal(2, local_irq_to_reg_index(0x40));
}

/* Test calculating the register offset from a local IRQ number */
ZTEST(intc_plic, test_local_irq_to_reg_offset)
{
	zassert_equal(0, local_irq_to_reg_offset(0x1f));
	zassert_equal(4, local_irq_to_reg_offset(0x20));
	zassert_equal(4, local_irq_to_reg_offset(0x3f));
	zassert_equal(8, local_irq_to_reg_offset(0x40));
}

/* Same layout as an entry of the context table in intc_plic.c */
struct plic_hart_context {
	uint32_t hartid;
	uint32_t context;
};

/* Hart ID of the CPU that has `hlic<i>` as its interrupt controller */
#define HLIC_HARTID(i, _) DT_REG_ADDR(DT_PARENT(DT_NODELABEL(hlic##i)))

ZTEST(intc_plic, test_hart_context_mapping)
{
	extern const struct plic_hart_context plic_hart_contexts_0[];
	static const uint32_t hartid[] = {LISTIFY(8, HLIC_HARTID, (,))};
	const bool smode = IS_ENABLED(CONFIG_RISCV_S_MODE);
	const bool alt = IS_ENABLED(CONFIG_TEST_INTC_PLIC_ALT_MAPPING);
	/* In `alt_mapping.overlay` the first hart has no supervisor context, so no entry */
	const size_t first = (smode && alt) ? 1 : 0;

	for (size_t i = first; i < ARRAY_SIZE(hartid); i++) {
		/*
		 * Each hart has a machine context followed by a supervisor one, except the
		 * first hart of `alt_mapping.overlay`, which only has a machine context.
		 */
		uint32_t context = (uint32_t)((2U * i) + (smode ? 1U : 0U) -
					      ((alt && (i > 0U)) ? 1U : 0U));

		zassert_equal(plic_hart_contexts_0[i - first].hartid, hartid[i]);
		zassert_equal(plic_hart_contexts_0[i - first].context, context);
	}
}

/*
 * An interrupt is enabled only on the CPUs that have a context on the PLIC. In S-mode with
 * `alt_mapping.overlay`, Zephyr boots on hart 0, which has no supervisor context.
 */
ZTEST(intc_plic, test_irq_enable)
{
	const unsigned int irq = DT_IRQN(DT_NODELABEL(uart0));
	const bool has_context = !(IS_ENABLED(CONFIG_RISCV_S_MODE) &&
				   IS_ENABLED(CONFIG_TEST_INTC_PLIC_ALT_MAPPING));

	irq_enable(irq);
	if (!has_context) {
		zassert_false(irq_is_enabled(irq), "enabled in another context");
	} else if (arch_num_cpus() == 1U) {
		zassert_true(irq_is_enabled(irq));
	} else {
		/* With more CPUs, the result also depends on CONFIG_PLIC_IRQ_AFFINITY */
	}

	irq_disable(irq);
	zassert_false(irq_is_enabled(irq));
}
