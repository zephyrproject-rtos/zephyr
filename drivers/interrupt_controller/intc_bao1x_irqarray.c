/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_irqarray

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/irq_nextlevel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* Inputs that the bank looks at for an edge, and not for a level: none here */
#define IRQARRAY_EDGE_TRIGGERED 0x04
/* The inputs as they are now */
#define IRQARRAY_STATUS         0x0c
/* The inputs that have been high since the bit was cleared by a write of one */
#define IRQARRAY_PENDING        0x10
/* The pending inputs that raise the interrupt of the bank */
#define IRQARRAY_ENABLE         0x14

#define IRQARRAY_NUM_IRQS 16U

BUILD_ASSERT(CONFIG_MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR >= IRQARRAY_NUM_IRQS,
	     "A bank needs 16 slots in the ISR table");

struct bao1x_irqarray_config {
	DEVICE_MMIO_ROM;
	void (*irq_config)(void);
	unsigned int isr_table_offset;
};

struct bao1x_irqarray_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static void bao1x_irqarray_irq_enable(const struct device *dev, unsigned int irq)
{
	struct bao1x_irqarray_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(base + IRQARRAY_ENABLE) | BIT(irq_from_level_3(irq)),
		    base + IRQARRAY_ENABLE);
	k_spin_unlock(&data->lock, key);
}

static void bao1x_irqarray_irq_disable(const struct device *dev, unsigned int irq)
{
	struct bao1x_irqarray_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(sys_read32(base + IRQARRAY_ENABLE) & ~BIT(irq_from_level_3(irq)),
		    base + IRQARRAY_ENABLE);
	k_spin_unlock(&data->lock, key);
}

static unsigned int bao1x_irqarray_get_state(const struct device *dev)
{
	return (sys_read32(DEVICE_MMIO_GET(dev) + IRQARRAY_ENABLE) != 0U) ? 1U : 0U;
}

static int bao1x_irqarray_get_line_state(const struct device *dev, unsigned int irq)
{
	return ((sys_read32(DEVICE_MMIO_GET(dev) + IRQARRAY_ENABLE) &
		 BIT(irq_from_level_3(irq))) != 0U) ? 1 : 0;
}

static void bao1x_irqarray_isr(const struct device *dev)
{
	const struct bao1x_irqarray_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t pending = sys_read32(base + IRQARRAY_PENDING) & sys_read32(base + IRQARRAY_ENABLE);

	while (pending != 0U) {
		const uint32_t line = find_lsb_set(pending) - 1U;
		struct _isr_table_entry entry;

		pending &= ~BIT(line);
		z_sw_isr_table_lookup(cfg->isr_table_offset + line, &entry);

		/*
		 * An input that is still high sets its pending bit again at once, so that
		 * bit can only be cleared once the handler has taken the input down. A
		 * pulse is gone by now and must be cleared before the handler runs, so
		 * that the next one is not lost.
		 */
		if ((sys_read32(base + IRQARRAY_STATUS) & BIT(line)) != 0U) {
			entry.isr(entry.arg);
			sys_write32(BIT(line), base + IRQARRAY_PENDING);
		} else {
			sys_write32(BIT(line), base + IRQARRAY_PENDING);
			entry.isr(entry.arg);
		}
	}
}

static int bao1x_irqarray_init(const struct device *dev)
{
	const struct bao1x_irqarray_config *cfg = dev->config;
	mm_reg_t base;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	sys_write32(0, base + IRQARRAY_ENABLE);
	sys_write32(0, base + IRQARRAY_EDGE_TRIGGERED);
	sys_write32(BIT_MASK(IRQARRAY_NUM_IRQS), base + IRQARRAY_PENDING);

	cfg->irq_config();

	return 0;
}

static const struct irq_next_level_api bao1x_irqarray_api = {
	.intr_enable = bao1x_irqarray_irq_enable,
	.intr_disable = bao1x_irqarray_irq_disable,
	.intr_get_state = bao1x_irqarray_get_state,
	.intr_get_line_state = bao1x_irqarray_get_line_state,
};

/*
 * The registers of a bank are memory mapped, so a bank can only be set up once the MMU
 * is, for which the SoC gives the interrupt controllers a later priority.
 */
#define BAO1X_IRQARRAY_INIT(n)                                                             \
	static void bao1x_irqarray_irq_config_##n(void)                                    \
	{                                                                                  \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, bao1x_irqarray_isr, DEVICE_DT_INST_GET(n), 0); \
		irq_enable(DT_INST_IRQN(n));                                               \
	}                                                                                  \
                                                                                           \
	static struct bao1x_irqarray_data bao1x_irqarray_data_##n;                         \
                                                                                           \
	static const struct bao1x_irqarray_config bao1x_irqarray_cfg_##n = {               \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                      \
		.irq_config = bao1x_irqarray_irq_config_##n,                               \
		.isr_table_offset = INTC_INST_ISR_TBL_OFFSET(n),                           \
	};                                                                                 \
                                                                                           \
	IRQ_PARENT_ENTRY_DEFINE(bao1x_irqarray_##n, DEVICE_DT_INST_GET(n), DT_INST_IRQN(n), \
				INTC_INST_ISR_TBL_OFFSET(n),                               \
				DT_INST_INTC_GET_AGGREGATOR_LEVEL(n));                     \
                                                                                           \
	DEVICE_DT_INST_DEFINE(n, bao1x_irqarray_init, NULL, &bao1x_irqarray_data_##n,      \
			      &bao1x_irqarray_cfg_##n, PRE_KERNEL_1, CONFIG_INTC_INIT_PRIORITY, \
			      &bao1x_irqarray_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_IRQARRAY_INIT)
