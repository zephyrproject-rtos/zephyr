/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/sw_isr_table.h>

#include "sw_isr_common.h"

#define DT_DRV_COMPAT infineon_sysintc

#define IFX_CPUSS_BASE DT_INST_REG_ADDR(0)

/* Block offsets from CPUSS base */
#define IFX_CPUSS_IDENTITY_OFFSET             0x0000U
#define IFX_CPUSS_CM7_0_INT_STATUS_OFFSET     0x0100U
#define IFX_CPUSS_CM7_1_INT_STATUS_OFFSET     0x0500U
#define IFX_CPUSS_CM0P_INT_STATUS_OFFSET      0x1100U
#define IFX_CPUSS_CM0P_SYSTEM_INT_CTL_OFFSET  0x8000U
#define IFX_CPUSS_CM7_0_SYSTEM_INT_CTL_OFFSET 0xA000U
#define IFX_CPUSS_CM7_1_SYSTEM_INT_CTL_OFFSET 0xC000U

/* Absolute addresses */
#define IFX_CPUSS_IDENTITY         ((mm_reg_t)(IFX_CPUSS_BASE + IFX_CPUSS_IDENTITY_OFFSET))
#define IFX_CPUSS_CM7_0_INT_STATUS ((mm_reg_t)(IFX_CPUSS_BASE + IFX_CPUSS_CM7_0_INT_STATUS_OFFSET))
#define IFX_CPUSS_CM7_1_INT_STATUS ((mm_reg_t)(IFX_CPUSS_BASE + IFX_CPUSS_CM7_1_INT_STATUS_OFFSET))
#define IFX_CPUSS_CM0P_INT_STATUS  ((mm_reg_t)(IFX_CPUSS_BASE + IFX_CPUSS_CM0P_INT_STATUS_OFFSET))
#define IFX_CPUSS_CM0P_SYSTEM_INT_CTL_BASE                                                         \
	((mm_reg_t)(IFX_CPUSS_BASE + IFX_CPUSS_CM0P_SYSTEM_INT_CTL_OFFSET))
#define IFX_CPUSS_CM7_0_SYSTEM_INT_CTL_BASE                                                        \
	((mm_reg_t)(IFX_CPUSS_BASE + IFX_CPUSS_CM7_0_SYSTEM_INT_CTL_OFFSET))
#define IFX_CPUSS_CM7_1_SYSTEM_INT_CTL_BASE                                                        \
	((mm_reg_t)(IFX_CPUSS_BASE + IFX_CPUSS_CM7_1_SYSTEM_INT_CTL_OFFSET))

/* INTx_STATUS fields */
#define IFX_SYSINT_STATUS_LINE_MSK  0x7U
#define IFX_SYSINT_STATUS_IDX_Pos   0U
#define IFX_SYSINT_STATUS_IDX_Msk   0x000003FFU
#define IFX_SYSINT_STATUS_VALID_Pos 31U
#define IFX_SYSINT_STATUS_VALID_Msk BIT(IFX_SYSINT_STATUS_VALID_Pos)

/* SYSTEM_INT_CTL fields */
#define IFX_SYSINT_CTL_CPU_INT_IDX_Pos   0U
#define IFX_SYSINT_CTL_CPU_INT_IDX_Msk   0x0000000FU
#define IFX_SYSINT_CTL_CPU_INT_VALID_Pos 31U
#define IFX_SYSINT_CTL_CPU_INT_VALID_Msk BIT(IFX_SYSINT_CTL_CPU_INT_VALID_Pos)
#define IFX_SYSINT_MAX                   CONFIG_MAX_IRQ_PER_AGGREGATOR
#define IFX_CPUSS_IDENTITY_MS_Pos        8U
#define IFX_CPUSS_IDENTITY_MS_Msk        GENMASK(11, 8)

/* Master IDs */
#define IFX_MS_ID_CM0P  0U
#define IFX_MS_ID_CM7_0 14U
#define IFX_MS_ID_CM7_1 13U

static inline uint32_t ifx_cpuss_master_id(void)
{
	return (sys_read32(IFX_CPUSS_IDENTITY) & IFX_CPUSS_IDENTITY_MS_Msk) >>
	       IFX_CPUSS_IDENTITY_MS_Pos;
}

static inline mm_reg_t ifx_sysint_ctl_base(void)
{
	switch (ifx_cpuss_master_id()) {
	case IFX_MS_ID_CM0P:
		return IFX_CPUSS_CM0P_SYSTEM_INT_CTL_BASE;
	case IFX_MS_ID_CM7_0:
		return IFX_CPUSS_CM7_0_SYSTEM_INT_CTL_BASE;
	case IFX_MS_ID_CM7_1:
		return IFX_CPUSS_CM7_1_SYSTEM_INT_CTL_BASE;
	default:
		__ASSERT(false, "unknown CPUSS master id");
	}
}

static inline mm_reg_t ifx_int_status_base(void)
{
	switch (ifx_cpuss_master_id()) {
	case IFX_MS_ID_CM0P:
		return IFX_CPUSS_CM0P_INT_STATUS;
	case IFX_MS_ID_CM7_0:
		return IFX_CPUSS_CM7_0_INT_STATUS;
	case IFX_MS_ID_CM7_1:
		return IFX_CPUSS_CM7_1_INT_STATUS;
	default:
		__ASSERT(false, "unknown CPUSS master id");
	}
}

static inline uint32_t ifx_sysint_get_active(uint32_t nvic_line)
{
	uint32_t line = nvic_line & IFX_SYSINT_STATUS_LINE_MSK;
	uint32_t status = sys_read32(ifx_int_status_base() + line * sizeof(uint32_t));

	if ((status & IFX_SYSINT_STATUS_VALID_Msk) == 0U) {
		return -ENODEV;
	}

	return status & IFX_SYSINT_STATUS_IDX_Msk;
}

static inline void ifx_sysint_set_source(uint32_t nvic_line, uint32_t sys_int)
{
	/* Each aggregator's ISR table slice holds MAX_IRQ_PER_AGGREGATOR entries */
	__ASSERT_NO_MSG(sys_int < IFX_SYSINT_MAX);
	__ASSERT_NO_MSG(nvic_line <= IFX_SYSINT_CTL_CPU_INT_IDX_Msk);

	uint32_t val =
		((nvic_line << IFX_SYSINT_CTL_CPU_INT_IDX_Pos) & IFX_SYSINT_CTL_CPU_INT_IDX_Msk) |
		IFX_SYSINT_CTL_CPU_INT_VALID_Msk;

	sys_write32(val, ifx_sysint_ctl_base() + sys_int * sizeof(uint32_t));
}

static inline void ifx_sysint_disable(uint32_t sys_int)
{
	sys_clear_bits(ifx_sysint_ctl_base() + sys_int * sizeof(uint32_t),
		       IFX_SYSINT_CTL_CPU_INT_VALID_Msk);
}

static inline bool ifx_sysint_is_enabled(uint32_t sys_int)
{
	return (sys_read32(ifx_sysint_ctl_base() + sys_int * sizeof(uint32_t)) &
		IFX_SYSINT_CTL_CPU_INT_VALID_Msk) != 0U;
}

static void sysintc_mux_isr(void)
{
	uint32_t sys_int;
	unsigned int zephyr_irq;
	uint32_t table_idx;
	uint32_t active_cpu_int = __get_IPSR() - 16;

	sys_int = ifx_sysint_get_active(active_cpu_int);
	if (sys_int < 0) {
		return;
	}

	zephyr_irq = irq_to_level_2((unsigned int)sys_int) | active_cpu_int;
	table_idx = z_get_sw_isr_table_idx(zephyr_irq);

#if defined(CONFIG_GEN_SW_ISR_TABLE_ARRAY)
	_sw_isr_table[table_idx].isr(_sw_isr_table[table_idx].arg);
#elif defined(CONFIG_GEN_SW_ISR_TABLE_SWITCH)
	struct _isr_table_entry entry;

	get_isr_entry(table_idx, &entry);
	entry.isr(entry.arg);
#endif
}

#define _SYSINTC_REGISTER_DISPATCHER(node_id)                                                      \
	IRQ_CONNECT(DT_IRQN(node_id), DT_IRQ(node_id, priority), sysintc_mux_isr, NULL, 0)

#define SYSINTC_REGISTER_DISPATCHERS(parent_id)                                                    \
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(parent_id, _SYSINTC_REGISTER_DISPATCHER, (;))

void z_soc_irq_enable(unsigned int irq)
{
	unsigned int parent;
	unsigned int sys_int;

	if (irq_get_level(irq) == 1) {
		arm_irq_enable(irq);
		return;
	}

	parent = irq_parent_level_2(irq);
	sys_int = irq_from_level_2(irq);

	ifx_sysint_set_source(parent, sys_int);
	arm_irq_enable(parent);
}

void z_soc_irq_disable(unsigned int irq)
{
	if (irq_get_level(irq) == 1) {
		arm_irq_disable(irq);
		return;
	}

	ifx_sysint_disable(irq_from_level_2(irq));
}

int z_soc_irq_is_enabled(unsigned int irq)
{
	unsigned int sys_int;

	if (irq_get_level(irq) == 1) {
		return arm_irq_is_enabled(irq);
	}

	sys_int = irq_from_level_2(irq);

	return ifx_sysint_is_enabled(sys_int);
}

void z_soc_irq_priority_set(unsigned int irq, unsigned int prio, unsigned int flags)
{
	/* L2 system interrupts share their parent NvicMux's priority,
	 * so only L1 priorities are programmed.
	 */
	if (irq_get_level(irq) == 1) {
		arm_irq_priority_set(irq, prio, flags);
		return;
	}

	/* System interrupts have no priority of their own; assert it is 0. */
	__ASSERT(prio == 0, "system interrupt priority must be 0");
}

static int sysintc_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	SYSINTC_REGISTER_DISPATCHERS(DT_NODELABEL(cpuss_intc));

	return 0;
}

DEVICE_DT_INST_DEFINE(0, sysintc_init, NULL, NULL, NULL, PRE_KERNEL_1, CONFIG_INTC_INIT_PRIORITY,
		      NULL);

#define SYSINTC_MUX_IRQ_PARENT_ENTRY(node_id)                                                      \
	IRQ_PARENT_ENTRY_DEFINE(CONCAT(sysintc_aggregator_, DT_NODE_CHILD_IDX(node_id)), NULL,     \
				DT_IRQN(node_id), INTC_CHILD_ISR_TBL_OFFSET(node_id),              \
				DT_INTC_GET_AGGREGATOR_LEVEL(node_id));

DT_INST_FOREACH_CHILD_STATUS_OKAY(0, SYSINTC_MUX_IRQ_PARENT_ENTRY);
