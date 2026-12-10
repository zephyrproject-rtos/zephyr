/* Copyright (C) 2023 BeagleBoard.org Foundation
 * Copyright (C) 2023 S Prashanth
 * Copyright (c) 2024 Texas Instruments Incorporated
 *	Andrew Davis <afd@ti.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/irq.h>
#include <zephyr/sys/clock.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/syscon.h>

#include "ti_dmtimer.h"

#define DT_DRV_COMPAT ti_am654_timer

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(ti_am654_timer, CONFIG_KERNEL_LOG_LEVEL);

#define SYSTEM_TIMER_NODE DT_CHOSEN(zephyr_system_timer)

#define TIMER_IRQ_NUM   DT_IRQN(SYSTEM_TIMER_NODE)
#define TIMER_IRQ_PRIO  DT_IRQ(SYSTEM_TIMER_NODE, priority)
#define TIMER_IRQ_FLAGS DT_IRQ(SYSTEM_TIMER_NODE, flags)

#define CLKSEL_SYSCON DT_PHANDLE(SYSTEM_TIMER_NODE, clksel)
#define CLKSEL_OFFSET DT_PHA(SYSTEM_TIMER_NODE, clksel, offset)
#define CLKSEL_VALUE  DT_PHA(SYSTEM_TIMER_NODE, clksel, value)

#if defined(CONFIG_TEST)
const int32_t z_sys_timer_irq_for_test = TIMER_IRQ_NUM;
#endif

#define DEV_CFG(_dev)  ((const struct ti_dm_timer_config *)(_dev)->config)
#define DEV_DATA(_dev) ((struct ti_dm_timer_data *)(_dev)->data)

struct ti_dm_timer_config {
	DEVICE_MMIO_NAMED_ROM(reg_base);
};

struct ti_dm_timer_data {
	DEVICE_MMIO_NAMED_RAM(reg_base);
};

static const struct device *systick_timer_dev = DEVICE_DT_GET(SYSTEM_TIMER_NODE);

#define TI_DM_TIMER_MASK(reg)  TI_DM_TIMER_##reg##_MASK

#define TI_DM_TIMER_READ(dev, reg, bits)                                                           \
	ti_dm_timer_read_masks(DEVICE_MMIO_GET(dev) + TI_DM_TIMER_##reg,                           \
			       TI_DM_TIMER_MASK(reg##_##bits))
#define TI_DM_TIMER_WRITE(dev, data, reg, bits)                                                    \
	ti_dm_timer_write_masks(data, DEVICE_MMIO_GET(dev) + TI_DM_TIMER_##reg,                    \
				TI_DM_TIMER_MASK(reg##_##bits))
#define TI_DM_TIMER_READ_RAW(dev, reg)                                  \
	sys_read32(DEVICE_MMIO_GET(dev) + TI_DM_TIMER_##reg)
#define TI_DM_TIMER_WRITE_RAW(dev, reg, val)                            \
	sys_write32(val, DEVICE_MMIO_GET(dev) + TI_DM_TIMER_##reg)

static uint32_t ti_dm_timer_read_masks(uint32_t reg, uint32_t mask)
{
	return sys_read32(reg) & ~(mask);
}

static void ti_dm_timer_write_masks(uint32_t data, uint32_t reg, uint32_t mask)
{
	uint32_t reg_val;

	reg_val = sys_read32(reg);
	reg_val = (reg_val & ~(mask)) | FIELD_PREP(mask, data);
	sys_write32(reg_val, reg);
}

/* A 32-bit free-running counter with equality-match compare register */
#define TIMER_CORE_COUNTER_WIDTH 32
#define TIMER_CORE_BACKEND_COMPARE_EXACT

static inline uint32_t timer_driver_cycle_get(void)
{
	return TI_DM_TIMER_READ_RAW(systick_timer_dev, TCRR);
}

static inline void timer_driver_set_compare(uint64_t cycles)
{
	TI_DM_TIMER_WRITE_RAW(systick_timer_dev, TMAR, (uint32_t)cycles);

	/* In posted mode, wait for TMAR to reach the timer clock domain so the
	 * core's read-back of TCRR is ordered after it.
	 */
	while (TI_DM_TIMER_READ(systick_timer_dev, TWPS, W_PEND_TMAR) != 0U) {
	}
}

#include "system_timer_generic.h"

static void ti_dmtimer_isr(void *param)
{
	ARG_UNUSED(param);

	/* ACK match interrupt */
	TI_DM_TIMER_WRITE(systick_timer_dev, 1, IRQSTATUS, MAT_IT_FLAG);

	timer_core_announce();
}

static int sys_clock_driver_init(void)
{
#if DT_NODE_HAS_STATUS_OKAY(CLKSEL_SYSCON)
	int rv;

	rv = syscon_write_reg(DEVICE_DT_GET(CLKSEL_SYSCON), CLKSEL_OFFSET, CLKSEL_VALUE);
	if (rv != 0) {
		LOG_WRN("failed to set timer's source via clksel");
	}
#endif

	DEVICE_MMIO_NAMED_MAP(systick_timer_dev, reg_base, K_MEM_CACHE_NONE);

	IRQ_CONNECT(TIMER_IRQ_NUM, TIMER_IRQ_PRIO, ti_dmtimer_isr, NULL, TIMER_IRQ_FLAGS);

	/* Enable match interrupt */
	TI_DM_TIMER_WRITE(systick_timer_dev, 1, IRQENABLE_SET, MAT_EN_FLAG);

	/* Load timer counter value */
	TI_DM_TIMER_WRITE(systick_timer_dev, 0, TCRR, TIMER_COUNTER);

	/* Load timer load value */
	TI_DM_TIMER_WRITE(systick_timer_dev, 0, TLDR, LOAD_VALUE);

	/* Seed the core's baseline and arm the first tick while the counter is stopped */
	timer_core_init();

	/* Start the timer in autoreload and compare mode, with the prescaler disabled */
	TI_DM_TIMER_WRITE_RAW(systick_timer_dev, TCLR,
			      TI_DM_TIMER_MASK(TCLR_ST) | TI_DM_TIMER_MASK(TCLR_AR) |
			      TI_DM_TIMER_MASK(TCLR_CE));

	irq_enable(TIMER_IRQ_NUM);

	return 0;
}

#define TI_DM_TIMER(n)                                                                             \
	static struct ti_dm_timer_data ti_dm_timer_data_##n;                                       \
	static const struct ti_dm_timer_config ti_dm_timer_config_##n = {                          \
		DEVICE_MMIO_NAMED_ROM_INIT(reg_base, DT_DRV_INST(n)),                              \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, &ti_dm_timer_data_##n, &ti_dm_timer_config_##n,       \
			      PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(TI_DM_TIMER);

SYS_INIT(sys_clock_driver_init, PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);
