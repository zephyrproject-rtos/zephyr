/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/sys_io.h>

#define BOTH_PENDING (BIT(25) | BIT(26))

static uint32_t registers[0x100 / sizeof(uint32_t)];
static bool disable_26;
static void handle_25(const void *arg);
static void handle_26(const void *arg);

static const struct _isr_table_entry isr_table[128] = {
	[25] = {.isr = handle_25},
	[26] = {.isr = handle_26},
};

/* Model one INTMUX with a local ISR table and use source numbers as IRQs. */
#undef DT_INST_REG_ADDR
#define DT_INST_REG_ADDR(inst) ((mem_addr_t)registers)
#undef INTC_INST_ISR_TBL_OFFSET
#define INTC_INST_ISR_TBL_OFFSET(inst) 0U
#define _sw_isr_table                  isr_table
#define irq_from_level_3(irq)          (irq)

#undef DT_NUM_INST_STATUS_OKAY
#define DT_NUM_INST_STATUS_OKAY(compat) 1
#undef DT_INST_NUM_IRQS
#define DT_INST_NUM_IRQS(inst) 16
#undef DT_INST_IRQ
#define DT_INST_IRQ(inst, cell)                 0
#define CONFIG_3RD_LVL_INTR_00_OFFSET           0
#define CONFIG_MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR 128
#define CONFIG_NUM_IRQS                         ARRAY_SIZE(isr_table)

/* Leave the simulated board's clocks and interrupt routing untouched. */
#undef DEVICE_DT_GET
#define DEVICE_DT_GET(node) NULL
#undef DT_INST_CLOCKS_CELL
#define DT_INST_CLOCKS_CELL(inst, cell) 0
#undef IRQ_CONNECT
#define IRQ_CONNECT(...)
#undef irq_enable
#define irq_enable(irq)
#undef IRQ_PARENT_ENTRY_DEFINE
#define IRQ_PARENT_ENTRY_DEFINE(...)
#undef DEVICE_DT_INST_DEFINE
#define DEVICE_DT_INST_DEFINE(inst, init, ...) \
	static __unused __typeof__(&(init)) unused_init = (init)

#include "intc_rv1106_intmux.c"

static unsigned int calls_25;
static unsigned int calls_26;

static void handle_25(const void *arg)
{
	ARG_UNUSED(arg);
	calls_25++;
	if (disable_26) {
		rv1106_intmux_irq_disable(26);
	}
}

static void handle_26(const void *arg)
{
	ARG_UNUSED(arg);
	calls_26++;
}

static void dispatch_both(uint32_t enabled, bool disable_in_handler)
{
	calls_25 = 0;
	calls_26 = 0;
	disable_26 = disable_in_handler;
	sys_write32(enabled, INTMUX_ENABLE(0));
	sys_write32(BOTH_PENDING, INTMUX_FLAG(0));

	intmux_isr(NULL);
}

ZTEST(rv1106_intmux, test_disable_pending_source)
{
	dispatch_both(BOTH_PENDING, true);
	zassert_equal(calls_25, 1);
	zassert_equal(calls_26, 0);
}

ZTEST(rv1106_intmux, test_both_enabled)
{
	dispatch_both(BOTH_PENDING, false);
	zassert_equal(calls_25, 1);
	zassert_equal(calls_26, 1);
}

ZTEST(rv1106_intmux, test_initially_disabled_source)
{
	dispatch_both(BIT(25), false);
	zassert_equal(calls_25, 1);
	zassert_equal(calls_26, 0);
}

ZTEST_SUITE(rv1106_intmux, NULL, NULL, NULL, NULL, NULL);
