/*
 * Copyright (c) 2026 Amlogic, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Amlogic system timer driver.
 *
 * The tick timer is a 16-bit down-counter clocked at 1 MHz with a reload
 * register and a single interrupt. It runs in periodic mode: the ISR
 * announces one tick and the hardware reloads the counter automatically.
 *
 * The cycle counter is a free-running 64-bit 1 MHz counter, enabled by
 * hardware default.
 */

#include <stdint.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#define TIMER_NODE DT_CHOSEN(zephyr_system_timer)

#define AMLOGIC_SYS_TIMER_CTRL_OFFSET    0x0U
#define AMLOGIC_SYS_TIMER_COUNTER_OFFSET 0x4U

#define AMLOGIC_SYS_TIMER_CTRL_ENABLE      BIT(7)
#define AMLOGIC_SYS_TIMER_CTRL_PERIODIC    BIT(6)
#define AMLOGIC_SYS_TIMER_CTRL_CLKSEL_MASK GENMASK(1, 0)
#define AMLOGIC_SYS_TIMER_CTRL_CLKSEL_1US  1U

#define AMLOGIC_SYS_TIMER_COUNTER_MAX UINT16_MAX
#define AMLOGIC_SYS_TIMER_CLOCK_HZ    1000000U
#define AMLOGIC_SYS_TIMER_CYCLES_PER_TICK                                                          \
	(AMLOGIC_SYS_TIMER_CLOCK_HZ / CONFIG_SYS_CLOCK_TICKS_PER_SEC)

#define AMLOGIC_SYS_TIMER_CYCLE_CTRL_OFFSET 0x0U
#define AMLOGIC_SYS_TIMER_CYCLE_LO_OFFSET   0x4U
#define AMLOGIC_SYS_TIMER_CYCLE_HI_OFFSET   0x8U

#define AMLOGIC_SYS_TIMER_CYCLE_CTRL_ENABLE   BIT(7)
#define AMLOGIC_SYS_TIMER_CYCLE_CTRL_MUX_MASK GENMASK(1, 0)
#define AMLOGIC_SYS_TIMER_CYCLE_CTRL_MUX_1US  1U

#define AMLOGIC_SYS_TIMER_CYCLE_TIMER_NODE DT_PHANDLE(TIMER_NODE, amlogic_cycle_timer)
#define AMLOGIC_SYS_TIMER_CYCLE_TIMER_BASE DT_REG_ADDR(AMLOGIC_SYS_TIMER_CYCLE_TIMER_NODE)

BUILD_ASSERT(DT_HAS_CHOSEN(zephyr_system_timer),
	     "zephyr,system-timer must point to an amlogic,sys-timer node");
BUILD_ASSERT(DT_NODE_HAS_COMPAT(TIMER_NODE, amlogic_sys_timer),
	     "zephyr,system-timer must point to an amlogic,sys-timer node");
BUILD_ASSERT((AMLOGIC_SYS_TIMER_CLOCK_HZ % CONFIG_SYS_CLOCK_TICKS_PER_SEC) == 0,
	     "system timer clock must be a multiple of CONFIG_SYS_CLOCK_TICKS_PER_SEC");
BUILD_ASSERT(AMLOGIC_SYS_TIMER_CYCLES_PER_TICK <= AMLOGIC_SYS_TIMER_COUNTER_MAX,
	     "system timer reload does not fit in 16 bits");
BUILD_ASSERT(CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC == AMLOGIC_SYS_TIMER_CLOCK_HZ,
	     "cycle timer clock must be 1 MHz");
BUILD_ASSERT(DT_NODE_HAS_COMPAT(AMLOGIC_SYS_TIMER_CYCLE_TIMER_NODE, amlogic_counter_timer),
	     "cycle timer must be an amlogic,counter-timer");

#if defined(CONFIG_TEST)
const int32_t z_sys_timer_irq_for_test = DT_IRQN(TIMER_NODE);
#endif

static ALWAYS_INLINE uint32_t amlogic_sys_timer_cycle_read32(void)
{
	return sys_read32(AMLOGIC_SYS_TIMER_CYCLE_TIMER_BASE + AMLOGIC_SYS_TIMER_CYCLE_LO_OFFSET);
}

/*
 * Stays in RAM when enable XIP.
 */
__ramfunc uint32_t sys_clock_cycle_get_32(void)
{
	return amlogic_sys_timer_cycle_read32();
}

uint64_t sys_clock_cycle_get_64(void)
{
	uint32_t lo;
	uint32_t hi;

	do {
		hi = sys_read32(AMLOGIC_SYS_TIMER_CYCLE_TIMER_BASE +
				AMLOGIC_SYS_TIMER_CYCLE_HI_OFFSET);
		lo = sys_read32(AMLOGIC_SYS_TIMER_CYCLE_TIMER_BASE +
				AMLOGIC_SYS_TIMER_CYCLE_LO_OFFSET);
	} while (hi != sys_read32(AMLOGIC_SYS_TIMER_CYCLE_TIMER_BASE +
				  AMLOGIC_SYS_TIMER_CYCLE_HI_OFFSET));

	return ((uint64_t)hi << 32) | lo;
}

void sys_clock_set_timeout(uint32_t ticks, bool idle)
{
	/* The timer runs in periodic mode with a fixed reload value. */
	ARG_UNUSED(ticks);
	ARG_UNUSED(idle);
}

uint32_t sys_clock_elapsed(void)
{
	/* Periodic tick: no ticks are pending beyond the last announce. */
	return 0U;
}

void sys_clock_disable(void)
{
	const uintptr_t control = DT_REG_ADDR(TIMER_NODE) + AMLOGIC_SYS_TIMER_CTRL_OFFSET;

	sys_write32(sys_read32(control) & ~AMLOGIC_SYS_TIMER_CTRL_ENABLE, control);
	irq_disable(DT_IRQN(TIMER_NODE));
}

static void amlogic_sys_timer_isr(const void *arg)
{
	ARG_UNUSED(arg);

	sys_clock_announce(1);
}

static int sys_clock_driver_init(void)
{
	const uintptr_t control = DT_REG_ADDR(TIMER_NODE) + AMLOGIC_SYS_TIMER_CTRL_OFFSET;
	const uintptr_t counter = DT_REG_ADDR(TIMER_NODE) + AMLOGIC_SYS_TIMER_COUNTER_OFFSET;
	const uintptr_t cycle_control =
		AMLOGIC_SYS_TIMER_CYCLE_TIMER_BASE + AMLOGIC_SYS_TIMER_CYCLE_CTRL_OFFSET;
	uint32_t value = sys_read32(cycle_control);

	__ASSERT((value &
		  (AMLOGIC_SYS_TIMER_CYCLE_CTRL_ENABLE | AMLOGIC_SYS_TIMER_CYCLE_CTRL_MUX_MASK)) ==
			 (AMLOGIC_SYS_TIMER_CYCLE_CTRL_ENABLE |
			  AMLOGIC_SYS_TIMER_CYCLE_CTRL_MUX_1US),
		 "timer state error");

	IRQ_CONNECT(DT_IRQN(TIMER_NODE), DT_IRQ(TIMER_NODE, priority), amlogic_sys_timer_isr, NULL,
		    DT_IRQ(TIMER_NODE, flags));

	value = sys_read32(control);
	sys_write32(value & ~AMLOGIC_SYS_TIMER_CTRL_ENABLE, control);
	sys_write32(AMLOGIC_SYS_TIMER_CYCLES_PER_TICK - 1, counter);

	value &= ~(AMLOGIC_SYS_TIMER_CTRL_ENABLE | AMLOGIC_SYS_TIMER_CTRL_PERIODIC |
		   AMLOGIC_SYS_TIMER_CTRL_CLKSEL_MASK);
	sys_write32(value | AMLOGIC_SYS_TIMER_CTRL_PERIODIC | AMLOGIC_SYS_TIMER_CTRL_CLKSEL_1US |
			    AMLOGIC_SYS_TIMER_CTRL_ENABLE,
		    control);
	irq_enable(DT_IRQN(TIMER_NODE));

	return 0;
}

SYS_INIT(sys_clock_driver_init, PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);

void smp_timer_init(void)
{
	/*
	 * Global SoC timer: the boot CPU already initialized it, so a
	 * secondary CPU must not reprogram it.
	 */
}
