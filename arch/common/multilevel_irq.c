/*
 * Copyright (c) 2018 Intel Corporation.
 * Copyright (c) 2023 Meta.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_2ND_LEVEL_INTERRUPTS
BUILD_ASSERT(CONFIG_MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR < BIT(CONFIG_2ND_LEVEL_INTERRUPT_BITS),
	     "L2 bits not enough to cover the number of L2 IRQs");
/* With a window size of 0 every aggregator of a level gets the same slots */
BUILD_ASSERT(CONFIG_NUM_2ND_LEVEL_AGGREGATORS == 1 || CONFIG_MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR > 0,
	     "L2 aggregators need a nonzero MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR");
/* Unlisted aggregators share the spurious block at the end of _sw_isr_table,
 * which is CONFIG_MAX_IRQ_PER_AGGREGATOR entries long.
 */
BUILD_ASSERT(CONFIG_MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR <= CONFIG_MAX_IRQ_PER_AGGREGATOR,
	     "MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR exceeds MAX_IRQ_PER_AGGREGATOR");
#ifdef CONFIG_3RD_LEVEL_INTERRUPTS
BUILD_ASSERT(CONFIG_MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR < BIT(CONFIG_3RD_LEVEL_INTERRUPT_BITS),
	     "L3 bits not enough to cover the number of L3 IRQs");
BUILD_ASSERT(CONFIG_NUM_3RD_LEVEL_AGGREGATORS == 1 || CONFIG_MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR > 0,
	     "L3 aggregators need a nonzero MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR");
BUILD_ASSERT(CONFIG_MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR <= CONFIG_MAX_IRQ_PER_AGGREGATOR,
	     "MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR exceeds MAX_IRQ_PER_AGGREGATOR");
#endif /* CONFIG_3RD_LEVEL_INTERRUPTS */

/* A level whose _sw_isr_table offset is left at 0 has no region in the table,
 * since slot 0 onwards holds the level 1 vectors. Only levels with a region
 * are checked. The regions may end past _sw_isr_table: a SoC can size
 * CONFIG_NUM_IRQS to the highest IRQ it uses, and gen_isr_tables.py rejects a
 * connected IRQ that falls outside the table.
 */
#ifdef CONFIG_3RD_LEVEL_INTERRUPTS
BUILD_ASSERT(CONFIG_2ND_LVL_ISR_TBL_OFFSET == 0 || CONFIG_3RD_LVL_ISR_TBL_OFFSET == 0 ||
		     CONFIG_2ND_LVL_ISR_TBL_OFFSET +
				     CONFIG_NUM_2ND_LEVEL_AGGREGATORS *
					     CONFIG_MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR <=
			     CONFIG_3RD_LVL_ISR_TBL_OFFSET,
	     "L2 region in _sw_isr_table overlaps the L3 region");
#endif /* CONFIG_3RD_LEVEL_INTERRUPTS */
#endif /* CONFIG_2ND_LEVEL_INTERRUPTS */

/* Aggregator window size in _sw_isr_table for the given interrupt level. */
static inline unsigned int __maybe_unused max_irq_per_aggregator(unsigned int level)
{
	ARG_UNUSED(level);
#ifdef CONFIG_2ND_LEVEL_INTERRUPTS
#ifdef CONFIG_3RD_LEVEL_INTERRUPTS
	if (level == 3) {
		return CONFIG_MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR;
	}
#endif /* CONFIG_3RD_LEVEL_INTERRUPTS */
	return CONFIG_MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR;
#else
	return 0;
#endif /* CONFIG_2ND_LEVEL_INTERRUPTS */
}

/**
 * @brief Get the aggregator that's responsible for the given irq
 *
 * @param irq IRQ number to query
 *
 * @return Aggregator entry, NULL if irq is level 1 or not found.
 */
static const struct _irq_parent_entry *get_intc_entry_for_irq(unsigned int irq)
{
	const unsigned int level = irq_get_level(irq);

	/* 1st level aggregator is not registered */
	if (level == 1) {
		return NULL;
	}

	const unsigned int intc_irq = irq_get_intc_irq(irq);

	/* Find an aggregator entry that matches the level & intc_irq */
	STRUCT_SECTION_FOREACH_ALTERNATE(intc_table, _irq_parent_entry, intc) {
		if ((intc->level == level) && (intc->irq == intc_irq)) {
			return intc;
		}
	}

	return NULL;
}

const struct device *z_get_sw_isr_device_from_irq(unsigned int irq)
{
	const struct _irq_parent_entry *intc = get_intc_entry_for_irq(irq);

	__ASSERT(intc != NULL, "can't find an aggregator to handle irq(%X)", irq);

	return intc != NULL ? intc->dev : NULL;
}

unsigned int z_get_sw_isr_irq_from_device(const struct device *dev)
{
	/* Get the IRQN for the aggregator */
	STRUCT_SECTION_FOREACH_ALTERNATE(intc_table, _irq_parent_entry, intc) {
		if (intc->dev == dev) {
			return intc->irq;
		}
	}

	__ASSERT(false, "dev(%p) not found", dev);

	return 0;
}

unsigned int z_get_sw_isr_table_idx(unsigned int irq)
{
	unsigned int table_idx, local_irq;
	const struct _irq_parent_entry *intc = get_intc_entry_for_irq(irq);
	const unsigned int level = irq_get_level(irq);

	if (intc != NULL) {
		const unsigned int window = max_irq_per_aggregator(level);

		local_irq = irq_from_level(irq, level);
		__ASSERT_NO_MSG(local_irq < window);

		/* A window size of 0 means the size is not set: nothing to check */
		if ((window != 0U) && (local_irq >= window)) {
			return IRQ_TABLE_SIZE;
		}

		table_idx = intc->offset + local_irq;
	} else {
		/* irq level must be 1 if no intc entry */
		__ASSERT(level == 1, "can't find an aggregator to handle irq(%X)", irq);

		if (level != 1) {
			return IRQ_TABLE_SIZE;
		}

		table_idx = irq;
	}

	table_idx -= CONFIG_GEN_IRQ_START_VECTOR;

	__ASSERT(table_idx < IRQ_TABLE_SIZE, "table_idx(%d) < IRQ_TABLE_SIZE(%d)", table_idx,
		 IRQ_TABLE_SIZE);

	return table_idx;
}
