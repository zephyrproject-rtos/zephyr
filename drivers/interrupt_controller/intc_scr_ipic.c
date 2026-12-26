/*
 * SPDX-FileCopyrightText: Copyright (C) 2023, Syntacore Ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Adapted from psk-sc's Syntacore SCR IPIC driver for Zephyr multilevel IRQs
 * and devicetree-based vector counts.
 */

#define DT_DRV_COMPAT riscv_scr_ipic

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/device.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/drivers/interrupt_controller/riscv_ipic.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/sw_isr_table.h>

#define IPIC_CISV 0xbf0
#define IPIC_EOI  0xbf4
#define IPIC_SOI  0xbf5
#define IPIC_IDX  0xbf6
#define IPIC_ICSR 0xbf7

#define IPIC_ICSR_IP BIT(0)
#define IPIC_ICSR_IE BIT(1)

#define IPIC_NUM_IRQS DT_INST_PROP(0, riscv_num_irqs)
#define IPIC_OFFSET   INTC_INST_ISR_TBL_OFFSET(0)

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1);
BUILD_ASSERT(IPIC_NUM_IRQS <= CONFIG_MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR);
BUILD_ASSERT(IPIC_OFFSET + IPIC_NUM_IRQS <= CONFIG_NUM_IRQS);

static void ipic_set_enabled(unsigned int irq, bool enable)
{
	unsigned int vector = irq_from_level_2(irq);
	unsigned int key;
	unsigned long icsr;

	if (vector >= IPIC_NUM_IRQS) {
		return;
	}

	/* IDX selects the vector for the following ICSR accesses. */
	key = irq_lock();
	csr_write(IPIC_IDX, vector);
	/* The pending bit is write-one-to-clear. Preserve pending events. */
	icsr = csr_read(IPIC_ICSR) & ~(IPIC_ICSR_IP | IPIC_ICSR_IE);
	csr_write(IPIC_ICSR, icsr | (enable ? IPIC_ICSR_IE : 0));
	irq_unlock(key);
}

void riscv_ipic_irq_enable(unsigned int irq)
{
	ipic_set_enabled(irq, true);
}

void riscv_ipic_irq_disable(unsigned int irq)
{
	ipic_set_enabled(irq, false);
}

int riscv_ipic_irq_is_enabled(unsigned int irq)
{
	unsigned int vector = irq_from_level_2(irq);
	unsigned int key;
	bool enabled;

	if (vector >= IPIC_NUM_IRQS) {
		return 0;
	}

	key = irq_lock();
	csr_write(IPIC_IDX, vector);
	enabled = (csr_read(IPIC_ICSR) & IPIC_ICSR_IE) != 0;
	irq_unlock(key);

	return enabled;
}

static void ipic_isr(const void *arg)
{
	unsigned int vector;

	ARG_UNUSED(arg);
	csr_write(IPIC_SOI, 0);
	vector = csr_read(IPIC_CISV);
	if (likely(vector < IPIC_NUM_IRQS)) {
		const struct _isr_table_entry *entry = &_sw_isr_table[IPIC_OFFSET + vector];

		entry->isr(entry->arg);
	}
	csr_write(IPIC_EOI, 0);
}

static int ipic_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Static line mapping, active-high level, disabled, clear pending. */
	for (unsigned int i = 0; i < IPIC_NUM_IRQS; i++) {
		csr_write(IPIC_IDX, i);
		csr_write(IPIC_ICSR, IPIC_ICSR_IP);
	}

	IRQ_CONNECT(DT_INST_IRQN(0), 0, ipic_isr, NULL, 0);
	irq_enable(DT_INST_IRQN(0));
	return 0;
}

IRQ_PARENT_ENTRY_DEFINE(ipic, DEVICE_DT_INST_GET(0), DT_INST_IRQN(0), IPIC_OFFSET,
			DT_INST_INTC_GET_AGGREGATOR_LEVEL(0));

DEVICE_DT_INST_DEFINE(0, ipic_init, NULL, NULL, NULL, PRE_KERNEL_1,
		      CONFIG_INTC_INIT_PRIORITY, NULL);
