/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rockchip_rv1106_intmux

#include <zephyr/device.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/interrupt_controller/rv1106_intmux.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/sys_io.h>

#define INTMUX_GROUPS       4U
#define INTMUX_GROUP_BITS   32U
#define INTMUX_NUM_IRQS     (INTMUX_GROUPS * INTMUX_GROUP_BITS)
#define INTMUX_ENABLE(g)    (DT_INST_REG_ADDR(0) + (g) * sizeof(uint32_t))
#define INTMUX_FLAG(g)      (INTMUX_ENABLE(g) + 0x80U)
#define INTMUX_OFFSET       INTC_INST_ISR_TBL_OFFSET(0)

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1);
BUILD_ASSERT(DT_INST_NUM_IRQS(0) == 16);
BUILD_ASSERT(DT_INST_IRQ(0, irq) == CONFIG_3RD_LVL_INTR_00_OFFSET);
BUILD_ASSERT(INTMUX_NUM_IRQS <= CONFIG_MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR);
BUILD_ASSERT(INTMUX_OFFSET + INTMUX_NUM_IRQS <= CONFIG_NUM_IRQS);

static void intmux_set_enabled(unsigned int irq, bool enable)
{
	unsigned int source = irq_from_level_3(irq);
	unsigned int key;

	if (source >= INTMUX_NUM_IRQS) {
		return;
	}

	key = irq_lock();
	if (enable) {
		sys_bitfield_set_bit(INTMUX_ENABLE(0), source);
	} else {
		sys_bitfield_clear_bit(INTMUX_ENABLE(0), source);
	}
	irq_unlock(key);
}

void rv1106_intmux_irq_enable(unsigned int irq)
{
	intmux_set_enabled(irq, true);
}

void rv1106_intmux_irq_disable(unsigned int irq)
{
	intmux_set_enabled(irq, false);
}

int rv1106_intmux_irq_is_enabled(unsigned int irq)
{
	unsigned int source = irq_from_level_3(irq);

	return source < INTMUX_NUM_IRQS &&
	       sys_bitfield_test_bit(INTMUX_ENABLE(0), source);
}

static void intmux_isr(const void *arg)
{
	ARG_UNUSED(arg);

	/* The 16 round-robin outputs do not index the four flag registers. */
	for (unsigned int group = 0; group < INTMUX_GROUPS; group++) {
		uint32_t pending = sys_read32(INTMUX_FLAG(group)) &
				   sys_read32(INTMUX_ENABLE(group));

		while (pending != 0U) {
			unsigned int bit = __builtin_ctz(pending);
			unsigned int source = group * INTMUX_GROUP_BITS + bit;
			const struct _isr_table_entry *entry =
				&_sw_isr_table[INTMUX_OFFSET + source];

			pending &= pending - 1U;
			if ((sys_read32(INTMUX_ENABLE(group)) & BIT(bit)) != 0U) {
				entry->isr(entry->arg);
			}
		}
	}
}

#define INTMUX_CONNECT(idx, _)                                                    \
	IRQ_CONNECT(DT_INST_IRQN_BY_IDX(0, idx), 0, intmux_isr, NULL, 0);         \
	irq_enable(DT_INST_IRQN_BY_IDX(0, idx))

static int intmux_init(const struct device *dev)
{
	const struct device *clk = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(0));
	clock_control_subsys_t subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(0, clkid);
	int ret;

	ARG_UNUSED(dev);

	if (!device_is_ready(clk)) {
		return -ENODEV;
	}

	ret = clock_control_on(clk, subsys);
	if (ret != 0 && ret != -EALREADY) {
		return ret;
	}

	for (unsigned int group = 0; group < INTMUX_GROUPS; group++) {
		sys_write32(0, INTMUX_ENABLE(group));
	}

	LISTIFY(DT_INST_NUM_IRQS(0), INTMUX_CONNECT, (;), _);
	return 0;
}

/* DT_IRQN() encodes all sources with the first IPIC output as their parent. */
IRQ_PARENT_ENTRY_DEFINE(intmux, DEVICE_DT_INST_GET(0), DT_INST_IRQN(0), INTMUX_OFFSET,
			DT_INST_INTC_GET_AGGREGATOR_LEVEL(0));

DEVICE_DT_INST_DEFINE(0, intmux_init, NULL, NULL, NULL, PRE_KERNEL_1,
		      UTIL_INC(CONFIG_INTC_INIT_PRIORITY), NULL);
