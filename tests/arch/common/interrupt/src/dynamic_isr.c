/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/interrupt_util.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/sys/iterable_sections.h>

#define ISR_DYN_ARG	0xab249cfd

static unsigned int handler_has_run;
static uintptr_t handler_test_result;

static void dyn_isr(const void *arg)
{
	ARG_UNUSED(arg);
	handler_test_result = (uintptr_t)arg;
	handler_has_run++;
}

#if defined(CONFIG_GEN_SW_ISR_TABLE)
extern
#ifndef CONFIG_DYNAMIC_INTERRUPTS
const
#endif
struct _isr_table_entry _sw_isr_table[];

#if defined(CONFIG_RISCV_RESERVED_IRQ_ISR_TABLES_OFFSET)
#define IRQ_OFFSET CONFIG_RISCV_RESERVED_IRQ_ISR_TABLES_OFFSET
#else
#define IRQ_OFFSET 0
#endif

/**
 * @brief Test dynamic ISR installation
 *
 * @ingroup kernel_interrupt_tests
 *
 * @details This routine locates an unused entry in the software ISR table,
 * installs a dynamic ISR to the unused entry by calling the dynamic
 * configured function, and verifies that the ISR is successfully installed
 * by checking the software ISR table entry.
 *
 * @see arch_irq_connect_dynamic()
 */
ZTEST(interrupt_feature, test_isr_dynamic)
{
	int i;
	const void *argval;

	for (i = 0; i < (CONFIG_NUM_IRQS - CONFIG_GEN_IRQ_START_VECTOR - IRQ_OFFSET); i++) {
		if (_sw_isr_table[i + IRQ_OFFSET].isr == z_irq_spurious) {
			break;
		}
	}

	zassert_true(_sw_isr_table[i + IRQ_OFFSET].isr == z_irq_spurious,
		     "could not find slot for dynamic isr");

	printk("installing dynamic ISR for IRQ %d\n",
	       CONFIG_GEN_IRQ_START_VECTOR + i);

	argval = (const void *)&i;
	arch_irq_connect_dynamic(i + CONFIG_GEN_IRQ_START_VECTOR, 0, dyn_isr,
				 argval, 0);

	zassert_true(_sw_isr_table[i + IRQ_OFFSET].isr == dyn_isr &&
		     _sw_isr_table[i + IRQ_OFFSET].arg == argval,
		     "dynamic isr did not install successfully");
}

static void never_installed_isr(const void *arg)
{
	ARG_UNUSED(arg);
}

/* Get an interrupt line that has no entry in the software ISR table */
static unsigned int invalid_irq_get(void)
{
#if defined(CONFIG_2ND_LEVEL_INTERRUPTS)
	/* A level 2 line of a level 1 line that has no aggregator */
	for (unsigned int parent = IRQ_OFFSET;
	     parent <= IRQ_OFFSET + CONFIG_NUM_2ND_LEVEL_AGGREGATORS; parent++) {
		bool has_aggregator = false;

		STRUCT_SECTION_FOREACH_ALTERNATE(intc_table, _irq_parent_entry, intc) {
			if ((intc->level == 2) && (intc->irq == parent)) {
				has_aggregator = true;
			}
		}

		if (!has_aggregator) {
			return (irq_to_level_2(0) | parent) - IRQ_OFFSET;
		}
	}

	zassert_unreachable("every level 1 line has an aggregator");
#endif /* CONFIG_2ND_LEVEL_INTERRUPTS */

	/* The first line past the table */
	return CONFIG_GEN_IRQ_START_VECTOR + IRQ_TABLE_SIZE - IRQ_OFFSET;
}

/**
 * @brief Test dynamic ISR installation for an invalid interrupt line
 *
 * @ingroup kernel_interrupt_tests
 *
 * @details An interrupt line without an entry in the software ISR table
 * cannot be connected: a line beyond the table or, with multi-level
 * interrupts, a level 2 line of a level 1 line that has no aggregator. The
 * request must be rejected with an error instead of being dropped silently,
 * written past the end of the table or installed on another line. With
 * assertions enabled such a line fails an assertion first, so the test only
 * runs without them.
 *
 * Test steps:
 * - Connect an ISR to an interrupt line without an entry in the software ISR
 *   table.
 * - Look for the ISR in the software ISR table and, with shared interrupts,
 *   among the clients of every line.
 *
 * Expected result:
 * - arch_irq_connect_dynamic() returns -EINVAL and the ISR is not installed
 *   anywhere.
 *
 * @see arch_irq_connect_dynamic()
 */
ZTEST(interrupt_feature, test_isr_dynamic_invalid_irq)
{
	int ret;

	if (IS_ENABLED(CONFIG_ASSERT)) {
		ztest_test_skip();
	}

	ret = arch_irq_connect_dynamic(invalid_irq_get(), 0, never_installed_isr, NULL, 0);

	for (unsigned int i = 0; i < IRQ_TABLE_SIZE; i++) {
		zassert_true(_sw_isr_table[i].isr != never_installed_isr,
			     "isr for an invalid line was installed at index %u", i);
#if defined(CONFIG_SHARED_INTERRUPTS)
		for (size_t j = 0; j < CONFIG_SHARED_IRQ_MAX_NUM_CLIENTS; j++) {
			zassert_true(z_shared_sw_isr_table[i].clients[j].isr != never_installed_isr,
				     "isr for an invalid line is client %zu of index %u", j, i);
		}
#endif /* CONFIG_SHARED_INTERRUPTS */
	}

	zassert_equal(ret, -EINVAL, "connecting an invalid line returned %d", ret);
}
#else
/*
 * For testing arch such as x86, x86_64 and posix which support dynamic
 * interrupt but without SW ISR table, we test it by applying for a
 * dynamic interrupt and then trigger it to check if happened correctly.
 */
#if defined(CONFIG_X86)
#define IV_IRQS 32	/* start of vectors available for x86 IRQs */
#define TEST_IRQ_DYN_LINE 25

#elif defined(CONFIG_ARCH_POSIX)
#define TEST_IRQ_DYN_LINE 5
#endif

/**
 * @brief Test dynamic ISR installation, enable and disable
 *
 * @ingroup kernel_interrupt_tests
 *
 * @details Install a dynamic ISR at run time with arch_irq_connect_dynamic(),
 * confirm the interrupt is initially disabled (its handler has not run), enable
 * the line, trigger it and confirm the handler runs with the configured
 * parameter, then disable the line again.
 *
 * @see arch_irq_connect_dynamic()
 * @see irq_enable()
 * @see irq_disable()
 */
ZTEST(interrupt_feature, test_isr_dynamic)
{
	int vector_num;

	/**TESTPOINT: configuration of interrupts dynamically at runtime */
	vector_num = arch_irq_connect_dynamic(TEST_IRQ_DYN_LINE, 1, dyn_isr,
				 (void *)ISR_DYN_ARG, 0);

#if defined(CONFIG_X86_64)
/* The isr table for x86_64 is visible, so check it up here */
extern void (*x86_irq_funcs[])(const void *);
extern const void *x86_irq_args[];

	zassert_true(x86_irq_funcs[vector_num - IV_IRQS] == dyn_isr &&
		     x86_irq_args[vector_num - IV_IRQS] == (void *)ISR_DYN_ARG,
		     "dynamic isr did not install successfully");
#endif

	TC_PRINT("vector(%d)\n", vector_num);
	zassert_true(vector_num > 0,
			"irq connect dynamic failed");

	zassert_equal(handler_has_run, 0,
			"handler has run before interrupt trigger");

	irq_enable(TEST_IRQ_DYN_LINE);

	trigger_irq(vector_num);

	zassert_equal(handler_has_run, 1,
			"interrupt triggered but handler has not run(%d)",
			handler_has_run);

	/**TESTPOINT: pass word-sized parameter to interrupt */
	zassert_equal(handler_test_result, ISR_DYN_ARG,
			"parameter(0x%" PRIxPTR ") in handler is not correct",
			handler_test_result);

	trigger_irq(vector_num);

	/**TESTPOINT: interrupt triggered again */
	zassert_equal(handler_has_run, 2,
			"interrupt triggered but handler has not run(%d)",
			handler_has_run);

	irq_disable(TEST_IRQ_DYN_LINE);
}
#endif /* CONFIG_GEN_SW_ISR_TABLE */
