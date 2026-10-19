/*
 * Copyright (c) 2024 MASSDRIVER EI (massdriver.space)
 * Copyright (c) 2018-2023 Intel Corporation
 * Copyright (c) 2026 Alexios Lyrakis <alexios.lyrakis@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/sys/clock.h>
#include <zephyr/spinlock.h>
#include <zephyr/irq.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/arch/riscv/sbi.h>

#if defined(CONFIG_TEST)
const int32_t z_sys_timer_irq_for_test = IRQ_S_TIMER;
#endif

static uint64_t stime(void)
{
#ifdef CONFIG_64BIT
	return csr_read(time);
#else
	/* guard against lower half rollover */
	uint32_t hi, lo;

	do {
		hi = csr_read(timeh);
		lo = csr_read(time);
	} while (csr_read(timeh) != hi);
	return ((uint64_t)hi << 32) | lo;
#endif
}

/*
 * Free-running "time" counter plus an absolute SBI set-timer deadline: a
 * COMPARE_ORDERED backend. The counter is 64 bits wide whatever the register
 * width of the build. The generic core owns the tick accounting and the clock
 * lock; the driver only reads the counter and programs the deadline.
 */
#define TIMER_CORE_BACKEND_COMPARE_ORDERED
#define TIMER_CORE_COUNTER_WIDTH 64

/*
 * Xen converts SBI deadlines to signed 64-bit nanoseconds since boot.
 * A distant deadline can overflow this conversion and appear overdue,
 * triggering an immediate interrupt each time Zephyr rearms the timer.
 *
 * Limit each interval to UINT32_MAX seconds to leave over half the
 * range for Xen's uptime. The timer core splits longer waits.
 */
#define TIMER_CORE_ALARM_MAX_CYCLES ((uint64_t)UINT32_MAX * TIMER_CORE_CYCLES_PER_SEC)

static inline uint64_t timer_driver_cycle_get(void)
{
	return stime();
}

static inline void timer_driver_set_compare(uint64_t cycles)
{
	(void)sbi_set_timer(cycles);
}

#include "system_timer_generic.h"

static void timer_isr(const void *arg)
{
	ARG_UNUSED(arg);

	/* Disarm the IRQ. STIP is level sensitive and only the SBI timer call
	 * clears it, so ask for an infinite expiry, which the SBI spec defines
	 * as clearing the pending interrupt without scheduling another. This
	 * interrupt then fires once for the deadline it was armed with,
	 * whether or not another one is programmed afterwards.
	 */
	(void)sbi_set_timer(UINT64_MAX);

#ifdef CONFIG_RISCV_NESTED_INTERRUPTS
	/*
	 * The SBI timer call above clears STIP, so enable interrupts to let
	 * the announce below be preempted.
	 */
	arch_irq_unlock(RV_STATUS_IE);
#endif /* CONFIG_RISCV_NESTED_INTERRUPTS */

	timer_core_announce();

#ifdef CONFIG_RISCV_NESTED_INTERRUPTS
	(void)arch_irq_lock();
#endif /* CONFIG_RISCV_NESTED_INTERRUPTS */
}

static int sys_clock_driver_init(void)
{
	IRQ_CONNECT(IRQ_S_TIMER, 0, timer_isr, NULL, 0);
	timer_core_init();
	irq_enable(IRQ_S_TIMER);
	return 0;
}

#ifdef CONFIG_SMP
void smp_timer_init(void)
{
	timer_core_smp_prime();
	irq_enable(IRQ_S_TIMER);
}
#endif

SYS_INIT(sys_clock_driver_init, PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);
