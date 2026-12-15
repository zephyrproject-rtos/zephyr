/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdint.h>

#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

/* Exported from drivers/timer/ite_it8xxx2_timer.c via ZTESTABLE_STATIC. */
int sys_clock_driver_init(void);

/* One 32.768 kHz free-running timer cycle in microseconds (~30.5 us). */
#define HW_CYCLE_US          DIV_ROUND_UP(USEC_PER_SEC, CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC)
/* Wait >2 slow-clock edges for CNTOX to latch after timer reset. */
#define CNTOX_LATCH_WAIT_US  (3U * HW_CYCLE_US)
/* Advance >=4 system ticks so an unlatched CNTOX seeds a non-zero tick count. */
#define MIN_TIMER_ADVANCE_US (4U * DIV_ROUND_UP(USEC_PER_SEC, CONFIG_SYS_CLOCK_TICKS_PER_SEC))

static uint32_t entry_cyc;

static void test_before(void *fixture)
{
	ARG_UNUSED(fixture);

	entry_cyc = k_cycle_get_32();
}

static void test_after(void *fixture)
{
	ARG_UNUSED(fixture);

	/*
	 * sys_clock_driver_init() resets k_cycle_get_32() to 0, while ztest
	 * computes duration as (k_cycle_get_32() - start_cyc). Wait for the
	 * counter to catch back up to entry_cyc so the duration does not wrap.
	 */
	while (k_cycle_get_32() < entry_cyc) {
		k_busy_wait(HW_CYCLE_US);
	}
}

ZTEST(ite_it8xxx2_timer, test_reinit_while_running)
{
	for (uint32_t i = 0U; i <= HW_CYCLE_US; i++) {
		/*
		 * Let the timer count ahead so a stale pre-reset read underflows
		 * uptime, stepping by 1 us to cover all phases of the 32.768 kHz edge.
		 */
		k_busy_wait(MIN_TIMER_ADVANCE_US + i);

		/* Re-run timer init to simulate booting with the timer already running. */
		unsigned int key = irq_lock();
		int ret = sys_clock_driver_init();

		irq_unlock(key);
		zassert_equal(ret, 0, "sys_clock_driver_init failed (%d)", ret);

		/* Wait past the CNTOX latch window so any stale seed underflows. */
		k_busy_wait(CNTOX_LATCH_WAIT_US);

		int64_t up_ms = k_uptime_get();

		zassert_true((up_ms >= 0) && (up_ms < MSEC_PER_SEC),
			     "uptime jumped: %" PRId64 " ms", up_ms);
	}
}

ZTEST_SUITE(ite_it8xxx2_timer, NULL, NULL, test_before, test_after, NULL);
