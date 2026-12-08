/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Xilinx IOModule interrupt controller (child of the IOModule MFD).
 *
 * The MFD parent owns the CPU interrupt and demultiplexes IPR:
 *   bits 0-14  internal (UART, PIT, FIT, GPI) — handled by those children
 *   bits 16-31 external inputs — handled here
 *
 * Devicetree interrupt cells are IOModule bit numbers. An external input
 * is named by its bit, 16 to (16 + N - 1), where N is xlnx,intc-intr-size
 * on the parent IOModule node (0..16). The bit is used directly for
 * IER/IPR/IAR access; no translation is applied.
 *
 * This file exports no public API. Clients use IRQ_CONNECT() and irq_enable();
 * the architecture layer reaches this driver through irq_next_level_api.
 */

#define DT_DRV_COMPAT xlnx_iomodule_intc

#include <zephyr/device.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/drivers/mfd/xlnx_iomodule.h>
#include <zephyr/irq_nextlevel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(xlnx_iomodule_intc, CONFIG_INTC_LOG_LEVEL);

#define IOMODULE_INTC_EXT_BASE 16U   /* first external input bit */
#define IOMODULE_INTC_MAX_EXT  16U   /* hardware limit: bits 16..31 */

/* Number of external lines of this instance, from the parent MFD node */
#define IOMODULE_INTC_NUM_EXT(inst) \
	DT_PROP(DT_INST_PARENT(inst), xlnx_intc_intr_size)

struct iomodule_intc_config {
	const struct device *parent;
	uint32_t isr_table_offset;
	uint32_t ext_mask;   /* hardware bits of the external lines that exist */
	uint8_t num_ext;
};

/* A line is the IOModule bit number of an external input (16..16+N-1) */
static inline bool iomodule_intc_line_valid(const struct iomodule_intc_config *cfg,
					    unsigned int line)
{
	return (line >= IOMODULE_INTC_EXT_BASE) &&
	       (line < IOMODULE_INTC_EXT_BASE + cfg->num_ext);
}

static inline mm_reg_t iomodule_intc_base(const struct device *dev)
{
	const struct iomodule_intc_config *cfg = dev->config;

	return xlnx_iomodule_get_base_addr(cfg->parent);
}

static void iomodule_intc_intr_enable(const struct device *dev, unsigned int line)
{
	const struct iomodule_intc_config *cfg = dev->config;

	__ASSERT_NO_MSG(iomodule_intc_line_valid(cfg, line));
	xlnx_iomodule_irq_enable(cfg->parent, BIT(line));
}

static void iomodule_intc_intr_disable(const struct device *dev, unsigned int line)
{
	const struct iomodule_intc_config *cfg = dev->config;

	__ASSERT_NO_MSG(iomodule_intc_line_valid(cfg, line));
	xlnx_iomodule_irq_disable(cfg->parent, BIT(line));
}

static unsigned int iomodule_intc_intr_get_state(const struct device *dev)
{
	const struct iomodule_intc_config *cfg = dev->config;

	return (xlnx_iomodule_irq_get_enabled(cfg->parent) & cfg->ext_mask) != 0U;
}

static int iomodule_intc_intr_get_line_state(const struct device *dev, unsigned int line)
{
	const struct iomodule_intc_config *cfg = dev->config;

	if (!iomodule_intc_line_valid(cfg, line)) {
		return 0;
	}

	return (int)((xlnx_iomodule_irq_get_enabled(cfg->parent) & BIT(line)) != 0U);
}

static const struct irq_next_level_api iomodule_intc_apis = {
	.intr_enable = iomodule_intc_intr_enable,
	.intr_disable = iomodule_intc_intr_disable,
	.intr_get_state = iomodule_intc_intr_get_state,
	.intr_get_line_state = iomodule_intc_intr_get_line_state,
};

static void iomodule_intc_ack(const struct device *dev, unsigned int line)
{
	sys_write32(BIT(line), iomodule_intc_base(dev) + IOMODULE_REG_IAR);
}

static inline uint32_t iomodule_intc_ext_pending(const struct device *dev)
{
	const struct iomodule_intc_config *cfg = dev->config;

	return sys_read32(iomodule_intc_base(dev) + IOMODULE_REG_IPR) & cfg->ext_mask;
}

static void iomodule_intc_ext_irq_handler(const struct device *dev)
{
	const struct iomodule_intc_config *cfg = dev->config;
	uint32_t pending;

	pending = iomodule_intc_ext_pending(dev);

	while (pending != 0U) {
		unsigned int line = find_lsb_set(pending) - 1U;
		uint32_t table_idx = cfg->isr_table_offset + line -
				     CONFIG_GEN_IRQ_START_VECTOR;
		const struct _isr_table_entry *ite = &_sw_isr_table[table_idx];

		if (ite->isr == z_irq_spurious) {
			/* Enabled line with no child handler: warn, acknowledge, continue */
			LOG_WRN("No handler for external line %u, acking", line);
			iomodule_intc_ack(dev, line);
			pending &= ~BIT(line);
			continue;
		}

		/*
		 * Service before acknowledging, matching intc_xlnx.c. Level-sensitive
		 * external lines (e.g. the AXI timer's INT_OCCURRED flag) stay
		 * asserted until the child ISR clears the source itself; acking
		 * the IOModule's IAR first just re-latches the still-active level
		 * and causes an interrupt storm.
		 */
		ite->isr(ite->arg);

		iomodule_intc_ack(dev, line);

		pending &= ~BIT(line);
	}
}

static int iomodule_intc_init(const struct device *dev)
{
	const struct iomodule_intc_config *cfg = dev->config;

	if (!device_is_ready(cfg->parent)) {
		LOG_ERR("IOModule MFD parent not ready");
		return -ENODEV;
	}

	xlnx_iomodule_set_irq_handler(cfg->parent, dev, XLNX_IOMODULE_PERIPH_INTC,
				      iomodule_intc_ext_irq_handler);

	return 0;
}

#define IOMODULE_INTC_INIT(inst)                                                                   \
	BUILD_ASSERT(DT_INST_IRQ_HAS_IDX(inst, 0),                                                 \
		     "IOModule INTC node must carry the IOModule CPU interrupt");                  \
	BUILD_ASSERT(DT_INST_INTC_GET_AGGREGATOR_LEVEL(inst) == 2,                                 \
		     "Only second-level interrupt aggregation is supported");                      \
	BUILD_ASSERT(IOMODULE_INTC_NUM_EXT(inst) <= IOMODULE_INTC_MAX_EXT,                         \
		     "xlnx,intc-intr-size on the IOModule parent must be 0..16");                  \
                                                                                                   \
	IRQ_PARENT_ENTRY_DEFINE(iomodule_intc_##inst, DEVICE_DT_INST_GET(inst),                    \
				DT_INST_IRQN(inst), INTC_INST_ISR_TBL_OFFSET(inst),                \
				DT_INST_INTC_GET_AGGREGATOR_LEVEL(inst));                          \
                                                                                                   \
	static const struct iomodule_intc_config iomodule_intc_config_##inst = {                   \
		.parent = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
		.isr_table_offset = INTC_INST_ISR_TBL_OFFSET(inst),                                \
		.num_ext = IOMODULE_INTC_NUM_EXT(inst),                                            \
		.ext_mask = (IOMODULE_INTC_NUM_EXT(inst) == 0) ? 0U :                              \
			    GENMASK(IOMODULE_INTC_EXT_BASE + IOMODULE_INTC_NUM_EXT(inst) - 1U,     \
				    IOMODULE_INTC_EXT_BASE),                                       \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, iomodule_intc_init, NULL, NULL,                                \
			      &iomodule_intc_config_##inst, PRE_KERNEL_1,                          \
			      CONFIG_MFD_XLNX_IOMODULE_CHILD_INIT_PRIORITY,                        \
			      &iomodule_intc_apis);

DT_INST_FOREACH_STATUS_OKAY(IOMODULE_INTC_INIT)
