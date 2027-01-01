/*
 * Copyright (c) 2026 Baochip contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_ticktimer

#include <zephyr/devicetree.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

DEVICE_MMIO_TOPLEVEL_STATIC(ticktimer_regs, DT_DRV_INST(0));

#define TICKTIMER_BASE DEVICE_MMIO_TOPLEVEL_GET(ticktimer_regs)
#define TICKTIMER_IRQN DT_INST_IRQN(0)

/* 64-bit registers are split in two words, the high word first */
#define TICKTIMER_TIME_HI         (TICKTIMER_BASE + 0x04)
#define TICKTIMER_TIME_LO         (TICKTIMER_BASE + 0x08)
#define TICKTIMER_TARGET_HI       (TICKTIMER_BASE + 0x0c)
#define TICKTIMER_TARGET_LO       (TICKTIMER_BASE + 0x10)
#define TICKTIMER_EV_ENABLE       (TICKTIMER_BASE + 0x1c)
#define TICKTIMER_CLOCKS_PER_TICK (TICKTIMER_BASE + 0x20)

#define TICKTIMER_EV_ALARM BIT(0)

#if defined(CONFIG_TEST)
const int32_t z_sys_timer_irq_for_test = TICKTIMER_IRQN;
#endif

static uint64_t ticktimer_time(void)
{
	uint32_t hi;
	uint32_t lo;

	/* The words are read separately, so read again if the low word carried in between */
	do {
		hi = sys_read32(TICKTIMER_TIME_HI);
		lo = sys_read32(TICKTIMER_TIME_LO);
	} while (sys_read32(TICKTIMER_TIME_HI) != hi);

	return ((uint64_t)hi << 32) | lo;
}

static void ticktimer_set_target(uint64_t target)
{
	/*
	 * Each word of the target takes effect as it is written. Setting the low word to its
	 * maximum first keeps the target at or after the old or the new value throughout, so
	 * the alarm never fires early.
	 */
	sys_write32(UINT32_MAX, TICKTIMER_TARGET_LO);
	sys_write32((uint32_t)(target >> 32), TICKTIMER_TARGET_HI);
	sys_write32((uint32_t)target, TICKTIMER_TARGET_LO);
}

/*
 * The alarm is asserted while the count is at or past the target, so a target already in the
 * past fires right away.
 */
#define TIMER_CORE_BACKEND_COMPARE_ORDERED
#define TIMER_CORE_COUNTER_WIDTH 64

#ifndef CONFIG_64BIT
#define TIMER_CORE_HAVE_CYCLE_GET_32

uint32_t sys_clock_cycle_get_32(void)
{
	return sys_read32(TICKTIMER_TIME_LO);
}
#endif

static inline uint64_t timer_driver_cycle_get(void)
{
	return ticktimer_time();
}

static inline void timer_driver_set_compare(uint64_t cycles)
{
	ticktimer_set_target(cycles);
}

#include "system_timer_generic.h"

static void ticktimer_isr(const void *arg)
{
	ARG_UNUSED(arg);

	/*
	 * The alarm is level sensitive and only a new target clears it. Push the target out of
	 * reach so that this interrupt fires once for the deadline it was armed with.
	 */
	ticktimer_set_target(UINT64_MAX);

	timer_core_announce();
}

static int sys_clock_driver_init(void)
{
	DEVICE_MMIO_TOPLEVEL_MAP(ticktimer_regs, K_MEM_CACHE_NONE);

	ticktimer_set_target(UINT64_MAX);

	/*
	 * Count every cycle of the CPU cluster clock. The new rate applies from the end of the
	 * current period, and the count never goes back, so it is safe to use right away.
	 */
	sys_write32(0, TICKTIMER_CLOCKS_PER_TICK);
	sys_write32(TICKTIMER_EV_ALARM, TICKTIMER_EV_ENABLE);

	IRQ_CONNECT(TICKTIMER_IRQN, 0, ticktimer_isr, NULL, 0);
	timer_core_init();
	irq_enable(TICKTIMER_IRQN);

	return 0;
}

SYS_INIT(sys_clock_driver_init, PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);
