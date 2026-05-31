/*
 * Copyright (c) 2026 Jonathan Elliot Peace <jep@alphabetiq.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Broadcom BCM2835 system timer as the system timer, on Zephyr's generic
 * timer core.
 *
 * The block is a free-running 64-bit count of microseconds with four
 * compare channels. A channel holds 32 bits and fires when the low half of
 * the count is equal to it, so the driver works on the low half alone and
 * tells the core that the match is exact. Channels 0 and 2 belong to the
 * VideoCore firmware; channel 3 is used here.
 */

#define DT_DRV_COMPAT brcm_bcm2835_system_timer

#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>

#define TIMER_IRQN DT_INST_IRQN(0)
#define TIMER_CH   3

#define ST_CS    0x00
#define ST_CLO   0x04
#define ST_C(n)  (0x0c + (n) * 4)
#define ST_MATCH BIT(TIMER_CH)

static mm_reg_t st_base;

#if defined(CONFIG_TEST)
const int32_t z_sys_timer_irq_for_test = TIMER_IRQN;
#endif

#define TIMER_CORE_BACKEND_COMPARE_EXACT
#define TIMER_CORE_COUNTER_WIDTH 32

static inline uint32_t timer_driver_cycle_get(void)
{
	return sys_read32(st_base + ST_CLO);
}

static inline void timer_driver_set_compare(uint32_t cycles)
{
	sys_write32(cycles, st_base + ST_C(TIMER_CH));
}

#include "system_timer_generic.h"

static void timer_isr(const void *arg)
{
	ARG_UNUSED(arg);

	sys_write32(ST_MATCH, st_base + ST_CS);
	timer_core_announce();
}

static int sys_clock_driver_init(void)
{
	/*
	 * The SoC selects KERNEL_DIRECT_MAP, so device_map() takes the
	 * identity-map path and works this early.
	 */
	device_map(&st_base, DT_INST_REG_ADDR(0), DT_INST_REG_SIZE(0), K_MEM_CACHE_NONE);

	IRQ_CONNECT(TIMER_IRQN, 0, timer_isr, NULL, 0);

	sys_write32(ST_MATCH, st_base + ST_CS);

	timer_core_init();

	irq_enable(TIMER_IRQN);

	return 0;
}

SYS_INIT(sys_clock_driver_init, PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);
