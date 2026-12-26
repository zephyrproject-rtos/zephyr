/*
 * Copyright (c) 2023 Antmicro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/interrupt_controller/riscv_plic.h>
#include <zephyr/irq.h>
#include <zephyr/sw_isr_table.h>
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
 * An interrupt is enabled only on a CPU that has a context on the PLIC. In S-mode with
 * `alt_mapping.overlay`, Zephyr boots on hart 0, which has no supervisor context.
 */
ZTEST(intc_plic, test_irq_enable)
{
	const unsigned int irq = DT_IRQN(DT_NODELABEL(uart0));
	const bool has_context = !(IS_ENABLED(CONFIG_RISCV_S_MODE) &&
				   IS_ENABLED(CONFIG_TEST_INTC_PLIC_ALT_MAPPING));

	/* With more CPUs, the result also depends on the affinity */
	if (arch_num_cpus() > 1U) {
		ztest_test_skip();
	}

	irq_enable(irq);
	zassert_equal(irq_is_enabled(irq) != 0, has_context);

	irq_disable(irq);
	zassert_false(irq_is_enabled(irq));
}

/*
 * When the interrupt line of the PLIC is shared, its handler can run on a CPU that has no context.
 * Without a check, it accesses the claim register of a context that does not exist, and faults.
 */
ZTEST(intc_plic, test_handler_without_context)
{
	const struct _isr_table_entry *plic_isr = &_sw_isr_table[RISCV_IRQ_SEXT];
	unsigned int key;

	if (!IS_ENABLED(CONFIG_RISCV_S_MODE) || !IS_ENABLED(CONFIG_TEST_INTC_PLIC_ALT_MAPPING)) {
		ztest_test_skip();
	}

	/* With more CPUs, the test can run on one that has a context */
	if (arch_num_cpus() > 1U) {
		ztest_test_skip();
	}

	key = arch_irq_lock();
	plic_isr->isr(plic_isr->arg);
	riscv_plic_irq_complete(DT_IRQN(DT_NODELABEL(uart0)));
	arch_irq_unlock(key);
}

#ifdef CONFIG_PLIC_IRQ_AFFINITY
/*
 * An affinity that only has CPUs without a context is rejected, and changes nothing. In S-mode with
 * `alt_mapping.overlay`, CPU 0 has no context and CPU 1 has one.
 */
ZTEST(intc_plic, test_irq_affinity_without_context)
{
	const unsigned int irq = DT_IRQN(DT_NODELABEL(uart0));

	if (!IS_ENABLED(CONFIG_RISCV_S_MODE) || !IS_ENABLED(CONFIG_TEST_INTC_PLIC_ALT_MAPPING)) {
		ztest_test_skip();
	}

	zassert_ok(riscv_plic_irq_set_affinity(irq, BIT(1)));
	irq_enable(irq);
	zassert_true(irq_is_enabled(irq));

	zassert_equal(riscv_plic_irq_set_affinity(irq, BIT(0)), -EINVAL);
	zassert_true(irq_is_enabled(irq), "disabled by a rejected affinity");

	/* irq_enable() uses the stored affinity */
	irq_disable(irq);
	zassert_false(irq_is_enabled(irq));
	irq_enable(irq);
	zassert_true(irq_is_enabled(irq), "rejected affinity stored");

	/* One CPU with a context is enough */
	zassert_ok(riscv_plic_irq_set_affinity(irq, BIT(0) | BIT(1)));
	zassert_true(irq_is_enabled(irq));

	irq_disable(irq);
}
#endif /* CONFIG_PLIC_IRQ_AFFINITY */
