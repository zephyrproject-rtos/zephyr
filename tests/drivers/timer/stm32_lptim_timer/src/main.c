/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/sys/atomic.h>
#include <cmsis_core.h>

#define LPTIM_NODE    DT_CHOSEN(zephyr_system_timer)
#define LPTIM_EXC_NUM (16 + DT_IRQN(LPTIM_NODE))

/* Sleep long enough to see the interrupt rate, short enough to keep the test quick */
#define SLEEP_MS 500
/*
 * A 500 ms sleep needs only a few LPTIM interrupts. When the autoreload value
 * gets stuck at 1 (one count per tick), the LPTIM interrupts every second
 * count instead: about 500 interrupts at 2000 Hz.
 */
#define MAX_IRQS 100

static atomic_t lptim_irqs;

void sys_trace_isr_enter_user(void)
{
	if (__get_IPSR() == LPTIM_EXC_NUM) {
		atomic_inc(&lptim_irqs);
	}
}

void sys_trace_isr_exit_user(void)
{
}

void sys_trace_idle_user(void)
{
}

/*
 * A one-tick timeout must not leave the timer unable to schedule later,
 * longer timeouts (see zephyrproject-rtos/zephyr#125410).
 */
ZTEST(stm32_lptim_timer, test_long_sleep_after_one_tick_timeout)
{
	for (int i = 0; i < 5; i++) {
		/*
		 * Each wake-up happens right after a counter match, so back-to-back
		 * one-tick sleeps request a one-tick timeout close to CNT = 0.
		 */
		for (int j = 0; j < 10; j++) {
			k_sleep(K_TICKS(1));
		}

		atomic_set(&lptim_irqs, 0);
		k_msleep(SLEEP_MS);

		atomic_val_t irqs = atomic_get(&lptim_irqs);

		TC_PRINT("round %d: %ld LPTIM interrupts during %d ms\n", i, (long)irqs, SLEEP_MS);
		zassert_true(irqs <= MAX_IRQS, "%ld LPTIM interrupts during a %d ms sleep",
			     (long)irqs, SLEEP_MS);
	}
}

ZTEST_SUITE(stm32_lptim_timer, NULL, NULL, NULL, NULL, NULL);
