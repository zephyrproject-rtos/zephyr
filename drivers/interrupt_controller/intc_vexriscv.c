/*
 * Copyright (c) 2026 Baochip contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT spinalhdl_vexriscv_intc

#include <zephyr/arch/cpu.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/arch/riscv/irq.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/drivers/interrupt_controller/vexriscv_intc.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/util.h>

/*
 * The mask and pending registers are CSRs. Each privilege mode has its own pair, and the
 * masked inputs of a pair drive the external interrupt of that mode.
 */
#ifdef CONFIG_RISCV_S_MODE
BUILD_ASSERT(DT_INST_REG_HAS_NAME(0, s_irq_mask) && DT_INST_REG_HAS_NAME(0, s_irq_pending),
	     "S-mode needs the supervisor mask and pending CSRs of the interrupt array");
BUILD_ASSERT(DT_INST_IRQ_HAS_IDX(0, 1),
	     "S-mode needs the supervisor external interrupt of the interrupt array");

#define VEXRISCV_INTC_MASK_CSR    DT_INST_REG_ADDR_BY_NAME(0, s_irq_mask)
#define VEXRISCV_INTC_PENDING_CSR DT_INST_REG_ADDR_BY_NAME(0, s_irq_pending)
#define VEXRISCV_INTC_HART_IRQ    DT_INST_IRQN_BY_IDX(0, 1)
#else
#define VEXRISCV_INTC_MASK_CSR    DT_INST_REG_ADDR_BY_NAME(0, m_irq_mask)
#define VEXRISCV_INTC_PENDING_CSR DT_INST_REG_ADDR_BY_NAME(0, m_irq_pending)
#define VEXRISCV_INTC_HART_IRQ    DT_INST_IRQN_BY_IDX(0, 0)
#endif

#define VEXRISCV_INTC_NUM_IRQS 32

BUILD_ASSERT(CONFIG_MAX_IRQ_PER_AGGREGATOR >= VEXRISCV_INTC_NUM_IRQS,
	     "The interrupt array needs 32 slots in the ISR table");

static inline uint32_t vexriscv_intc_mask_get(void)
{
	return csr_read_imm(VEXRISCV_INTC_MASK_CSR);
}

static inline uint32_t vexriscv_intc_pending_get(void)
{
	return csr_read_imm(VEXRISCV_INTC_PENDING_CSR);
}

void vexriscv_intc_irq_enable(uint32_t irq)
{
	/* A single csrrs, so there is nothing for an interrupt to tear */
	__asm__ volatile("csrrs x0, %0, %1"
			 :
			 : "i"(VEXRISCV_INTC_MASK_CSR), "r"(BIT(irq_from_level_2(irq))));
}

void vexriscv_intc_irq_disable(uint32_t irq)
{
	__asm__ volatile("csrrc x0, %0, %1"
			 :
			 : "i"(VEXRISCV_INTC_MASK_CSR), "r"(BIT(irq_from_level_2(irq))));
}

int vexriscv_intc_irq_is_enabled(uint32_t irq)
{
	return (vexriscv_intc_mask_get() & BIT(irq_from_level_2(irq))) != 0;
}

static void vexriscv_intc_isr(const void *arg)
{
	uint32_t pending = vexriscv_intc_pending_get() & vexriscv_intc_mask_get();

	ARG_UNUSED(arg);

	while (pending != 0) {
		const uint32_t local_irq = find_lsb_set(pending) - 1;
		struct _isr_table_entry entry;

		pending &= ~BIT(local_irq);
		z_sw_isr_table_lookup(INTC_INST_ISR_TBL_OFFSET(0) + local_irq, &entry);
		entry.isr(entry.arg);
	}
}

static int vexriscv_intc_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Mask every input. The inputs are level sensitive, so there is nothing to clear. */
	__asm__ volatile("csrw %0, x0" : : "i"(VEXRISCV_INTC_MASK_CSR));

	IRQ_CONNECT(VEXRISCV_INTC_HART_IRQ, 0, vexriscv_intc_isr, NULL, 0);
	irq_enable(VEXRISCV_INTC_HART_IRQ);

	return 0;
}

/*
 * As with the PLIC, the first interrupt of the node identifies the controller in the
 * multi-level IRQ numbers of its children, whichever line the handler is connected to.
 */
IRQ_PARENT_ENTRY_DEFINE(vexriscv_intc, DEVICE_DT_INST_GET(0), DT_INST_IRQN(0),
			INTC_INST_ISR_TBL_OFFSET(0), DT_INST_INTC_GET_AGGREGATOR_LEVEL(0));

DEVICE_DT_INST_DEFINE(0, vexriscv_intc_init, NULL, NULL, NULL, PRE_KERNEL_1,
		      CONFIG_INTC_INIT_PRIORITY, NULL);
