/*
 * Copyright (c) 2018 - 2019 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The LiteX timer has a 32-bit down-counter and a free-running 64-bit uptime
 * counter, both clocked by the system clock.
 *
 * While disabled, the down-counter holds the load value. Once enabled, it
 * counts down to zero and then restarts from the reload value, or stays at
 * zero if that is 0. Reaching zero raises the event. Loading a delay is the
 * only way to arm it, so this is a RELOAD backend of the generic timer core,
 * with the uptime counter as its time base.
 */

#define DT_DRV_COMPAT litex_timer0

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/drivers/misc/litex/litex_csr.h>
#include <zephyr/drivers/timer/system_timer.h>

#define TIMER_LOAD_ADDR			DT_INST_REG_ADDR_BY_NAME(0, load)
#define TIMER_RELOAD_ADDR		DT_INST_REG_ADDR_BY_NAME(0, reload)
#define TIMER_EN_ADDR			DT_INST_REG_ADDR_BY_NAME(0, en)
#define TIMER_EV_PENDING_ADDR		DT_INST_REG_ADDR_BY_NAME(0, ev_pending)
#define TIMER_EV_ENABLE_ADDR		DT_INST_REG_ADDR_BY_NAME(0, ev_enable)
#define TIMER_UPTIME_LATCH_ADDR		DT_INST_REG_ADDR_BY_NAME(0, uptime_latch)
#define TIMER_UPTIME_CYCLES_ADDR	DT_INST_REG_ADDR_BY_NAME(0, uptime_cycles)

#define TIMER_EV		0x1
#define TIMER_IRQ		DT_INST_IRQN(0)
#define TIMER_DISABLE		0x0
#define TIMER_ENABLE		0x1
#define TIMER_UPTIME_LATCH	0x1
#if defined(CONFIG_TEST)
const int32_t z_sys_timer_irq_for_test = TIMER_IRQ;
#endif

#define TIMER_CORE_BACKEND_RELOAD
#define TIMER_CORE_COUNTER_WIDTH 64
/* A latch followed by a two-word read: a concurrent latch can tear it. */
#define TIMER_CORE_COUNTER_NONATOMIC
#define TIMER_CORE_ALARM_MAX_CYCLES UINT32_MAX

static uint64_t timer_driver_cycle_get(void)
{
	sys_write32(TIMER_UPTIME_LATCH, TIMER_UPTIME_LATCH_ADDR);

	return litex_read64(TIMER_UPTIME_CYCLES_ADDR);
}

/* The down-counter takes the load value while disabled, and reaches zero that
 * many cycles after being enabled. The reload value is 0, so it stays there.
 */
static void timer_driver_set_reload(uint32_t cycles)
{
	sys_write32(TIMER_DISABLE, TIMER_EN_ADDR);
	sys_write32(cycles, TIMER_LOAD_ADDR);
	sys_write32(TIMER_ENABLE, TIMER_EN_ADDR);
}

#include "system_timer_generic.h"

static void litex_timer_irq_handler(__unused const void *arg)
{
	sys_write32(TIMER_EV, TIMER_EV_PENDING_ADDR);
	timer_core_announce();
}

static int sys_clock_driver_init(void)
{
	sys_write32(TIMER_DISABLE, TIMER_EN_ADDR);
	sys_write32(0, TIMER_RELOAD_ADDR);
	sys_write32(sys_read32(TIMER_EV_PENDING_ADDR), TIMER_EV_PENDING_ADDR);
	sys_write32(TIMER_EV, TIMER_EV_ENABLE_ADDR);

	IRQ_CONNECT(TIMER_IRQ, DT_INST_IRQ(0, priority),
		    litex_timer_irq_handler, NULL, 0);
	irq_enable(TIMER_IRQ);

	timer_core_init();

	if (!IS_ENABLED(CONFIG_TICKLESS_KERNEL)) {
		/* Reaching zero and restarting from the reload value takes
		 * one cycle more than the reload value.
		 */
		sys_write32(TIMER_CORE_CYC_PER_TICK - 1U, TIMER_RELOAD_ADDR);
		timer_driver_set_reload(TIMER_CORE_CYC_PER_TICK);
	}

	return 0;
}

SYS_INIT(sys_clock_driver_init, PRE_KERNEL_2,
	 CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);
