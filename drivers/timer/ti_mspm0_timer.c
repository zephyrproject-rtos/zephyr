/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/dt-bindings/clock/mspm0_clock.h>

#include <soc.h>

BUILD_ASSERT(!(IS_ENABLED(CONFIG_CORTEX_M_SYSTICK) && IS_ENABLED(CONFIG_TI_MSPM0_SYSTEM_TIMER)),
	     "CORTEX_M_SYSTICK and TI_MSPM0_SYSTEM_TIMER cannot both be enabled");

#define MSPM0_TMR_NODE          DT_CHOSEN(zephyr_system_timer)
#define MSPM0_TMR_BASE          DT_REG_ADDR(MSPM0_TMR_NODE)
#define MSPM0_TMR_IRQ_NUM       DT_IRQN(MSPM0_TMR_NODE)
#define MSPM0_TMR_IRQ_PRIO      DT_IRQ(MSPM0_TMR_NODE, priority)
#define MSPM0_TMR_CLOCK         DT_CLOCKS_CELL_BY_IDX(MSPM0_TMR_NODE, 0, clk)
#define MSPM0_TMR_CLK_DIV       DT_PROP(MSPM0_TMR_NODE, ti_clk_div)
#define MSPM0_TMR_CLK_PRESCALER DT_PROP(MSPM0_TMR_NODE, ti_clk_prescaler)

/*
 * Driver is fixed to use timg12 (32 bit). At MCLK speed, 16 bit doesn't improve
 * anything compared to systick
 */
#define TIMER_CORE_COUNTER_WIDTH 32

BUILD_ASSERT(DT_SAME_NODE(MSPM0_TMR_NODE, DT_NODELABEL(timg12)),
	     "Only TIMG12 is supported as system timer");
BUILD_ASSERT(DT_CHILD_NUM_STATUS_OKAY(MSPM0_TMR_NODE) == 0,
	     "System timer's child nodes must be disabled");
/* Dividing the fast running MCLK doesn't give much, and some dividers cause fractionals */
BUILD_ASSERT((MSPM0_TMR_CLK_DIV == 1U) && (MSPM0_TMR_CLK_PRESCALER == 0U),
	     "System timer clock must not be divided");
BUILD_ASSERT((MSPM0_TMR_CLOCK == MSPM0_CLOCK_MCLK) ||
	     ((MSPM0_TMR_CLOCK == MSPM0_CLOCK_ULPCLK) &&
	      (DT_PROP_OR(DT_NODELABEL(ulpclk), clk_div, 1) == 1)),
	     "System timer must be clocked at the MCLK rate");

/*
 * MSPM0 timer register offset
 */

/* Power/Reset/Clock registers */
#define MSPM0_TMR_REG_PWREN   0x800U
#define MSPM0_TMR_REG_RSTCTL  0x804U
#define MSPM0_TMR_REG_CLKSEL  0x1008U
#define MSPM0_TMR_REG_CCLKCTL 0x1108U

/* Counter control registers */
#define MSPM0_TMR_REG_CTR    0x1800U
#define MSPM0_TMR_REG_CTRCTL 0x1804U
#define MSPM0_TMR_REG_LOAD   0x1808U

/* Compare and compare control registers */
#define MSPM0_TMR_REG_CC_0 0x1810U

/* CPU interrupt registers */
#define MSPM0_TMR_REG_CPU_INT_IIDX  0x1020U
#define MSPM0_TMR_REG_CPU_INT_IMASK 0x1028U
#define MSPM0_TMR_REG_CPU_INT_ICLR  0x1048U

/*
 * Register mask and bit field values
 */

/* Reset control */
#define MSPM0_TMR_RSTCTL_UNLOCK_KEY      0xb1000000U
#define MSPM0_TMR_RSTCTL_CLEAR_RESETSTKY BIT(1)
#define MSPM0_TMR_RSTCTL_ASSERT_RESET    BIT(0)

/* Power Enable */
#define MSPM0_TMR_PWREN_UNLOCK_KEY 0x26000000U
#define MSPM0_TMR_PWREN_ENABLE     BIT(0)

/* Clock Select */
#define MSPM0_TMR_CLKSEL        MSPM0_CLOCK_PERIPH_REG_MASK(MSPM0_TMR_CLOCK)
#define MSPM0_TMR_CCLKCTL_CLKEN BIT(0)

/* Counter control */
#define MSPM0_TMR_CTRCTL_COUNT_UP_MASK GENMASK(5, 4)
#define MSPM0_TMR_CTRCTL_REPEAT_MASK   GENMASK(3, 1)
#define MSPM0_TMR_CTRCTL_COUNT_UP      FIELD_PREP(MSPM0_TMR_CTRCTL_COUNT_UP_MASK, 0x2U)
#define MSPM0_TMR_CTRCTL_REPEAT        FIELD_PREP(MSPM0_TMR_CTRCTL_REPEAT_MASK, 0x1U)
#define MSPM0_TMR_CTRCTL_ENABLE        BIT(0)

/* Interrupts (Events) */
#define MSPM0_TMR_CPU_INT_IIDX_COMPARE_UP 0x9U
#define MSPM0_TMR_CPU_INT_COMPARE_UP      BIT(8)

/* Helper macro for BASE_ADDR + REG_OFF */
#define REG_ADDR(reg) (MSPM0_TMR_BASE + MSPM0_TMR_REG_##reg)

static inline void mspm0_compare_irq_enable(void)
{
	sys_set_bits(REG_ADDR(CPU_INT_IMASK), MSPM0_TMR_CPU_INT_COMPARE_UP);
}

static inline void mspm0_compare_irq_disable(void)
{
	sys_clear_bits(REG_ADDR(CPU_INT_IMASK), MSPM0_TMR_CPU_INT_COMPARE_UP);
}

/*
 * The timg12 is a 32 bit free-running up counter using compare channel 0.
 * The interrupt fires on an exact match between CTR and CC_0, so the
 * COMPARE_EXACT backend is used.
 */
#define TIMER_CORE_BACKEND_COMPARE_EXACT

#if !defined(CONFIG_SYSTEM_TIMER_LPM_COMPANION_NONE)
/* Cycle offset preserved across low-power timer freezes. */
static uint32_t cycle_base;
/* Cycle count snapshot taken right before entering idle. */
static uint32_t cycle_pre_idle;
#endif

static uint32_t timer_driver_cycle_get(void)
{
#if !defined(CONFIG_SYSTEM_TIMER_LPM_COMPANION_NONE)
	return cycle_base + sys_read32(REG_ADDR(CTR));
#else
	return sys_read32(REG_ADDR(CTR));
#endif
}

static void timer_driver_set_compare(uint32_t cycles)
{
#if !defined(CONFIG_SYSTEM_TIMER_LPM_COMPANION_NONE)
	sys_write32(cycles - cycle_base, REG_ADDR(CC_0));
#else
	sys_write32(cycles, REG_ADDR(CC_0));
#endif
}

#include "system_timer_generic.h"

static void mspm0_timer_isr(const void *arg)
{
	ARG_UNUSED(arg);
	uint32_t pending_irq;

	/* Pending interrupt is cleared on the read to IIDX */
	pending_irq = sys_read32(REG_ADDR(CPU_INT_IIDX));
	if (pending_irq != MSPM0_TMR_CPU_INT_IIDX_COMPARE_UP) {
		return;
	}

	timer_core_announce();
}

/* Disable the interrupt and the counter */
void sys_clock_disable(void)
{
	mspm0_compare_irq_disable();
	sys_clear_bits(REG_ADDR(CTRCTL), MSPM0_TMR_CTRCTL_ENABLE);
	sys_write32(MSPM0_TMR_CPU_INT_COMPARE_UP, REG_ADDR(CPU_INT_ICLR));
}

void sys_clock_idle_enter(sys_clock_ticks_t ticks)
{
	__ASSERT(sys_clock_is_locked(), "system clock lock not held");

#if !defined(CONFIG_SYSTEM_TIMER_LPM_COMPANION_NONE)
	uint64_t idle_timeout_us = k_ticks_to_us_ceil64(ticks);

	mspm0_compare_irq_disable();
	z_sys_clock_lpm_enter(idle_timeout_us);
	cycle_pre_idle = timer_driver_cycle_get();
#else
	if (ticks != SYS_CLOCK_IDLE_FOREVER) {
		sys_clock_set_timeout(ticks, false);
		return;
	}
	mspm0_compare_irq_disable();
#endif
}

void sys_clock_idle_exit(void)
{
#if !defined(CONFIG_SYSTEM_TIMER_LPM_COMPANION_NONE)
	k_spinlock_key_t key = sys_clock_lock();
	uint32_t timer_diff = timer_core_cycles_since(cycle_pre_idle);
	uint64_t timer_us = k_cyc_to_us_floor64(timer_diff);
	uint64_t companion_us = z_sys_clock_lpm_exit();
	uint64_t missed_cycles = 0U;

	if (companion_us > timer_us) {
		missed_cycles = k_us_to_cyc_floor64(companion_us - timer_us);
	}

	cycle_base += (uint32_t)missed_cycles;
	sys_write32(MSPM0_TMR_CPU_INT_COMPARE_UP, REG_ADDR(CPU_INT_ICLR));
	mspm0_compare_irq_enable();

	timer_core_announce_cycles64_from(key, missed_cycles + (uint64_t)timer_diff);
#else
	mspm0_compare_irq_enable();
#endif
}

static int mspm0_timer_init(void)
{
	/* Reset and power on the timer */
	sys_write32(MSPM0_TMR_RSTCTL_UNLOCK_KEY | MSPM0_TMR_RSTCTL_CLEAR_RESETSTKY |
			    MSPM0_TMR_RSTCTL_ASSERT_RESET,
		    REG_ADDR(RSTCTL));
	sys_write32(MSPM0_TMR_PWREN_UNLOCK_KEY | MSPM0_TMR_PWREN_ENABLE, REG_ADDR(PWREN));
	msp_delay_peripheral_startup();

	/* Clock configuration */
	sys_write32(MSPM0_TMR_CLKSEL, REG_ADDR(CLKSEL));
	sys_write32(MSPM0_TMR_CCLKCTL_CLKEN, REG_ADDR(CCLKCTL));

	/* Initialize the counter to its maximum value for free-running operation. */
	sys_write32(UINT32_MAX, REG_ADDR(LOAD));

	IRQ_CONNECT(MSPM0_TMR_IRQ_NUM, MSPM0_TMR_IRQ_PRIO, mspm0_timer_isr, NULL, 0);

	/* Clear any stale interrupt, unmask CC_0, and start the timer */
	sys_write32(MSPM0_TMR_CPU_INT_COMPARE_UP, REG_ADDR(CPU_INT_ICLR));
	mspm0_compare_irq_enable();
	sys_write32(MSPM0_TMR_CTRCTL_COUNT_UP | MSPM0_TMR_CTRCTL_REPEAT | MSPM0_TMR_CTRCTL_ENABLE,
		    REG_ADDR(CTRCTL));

	timer_core_init();

	/* Enable the interrupt */
	irq_enable(MSPM0_TMR_IRQ_NUM);

	return 0;
}

SYS_INIT(mspm0_timer_init, PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);
