/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief PMU overflow-sampling primitive tests (perf_counter_write32 /
 *        perf_counter_overflow_interrupt_set).
 *
 * The overflow sampling path preloads an event counter with (0 - period) so it
 * wraps exactly @p period events later and signals the PMU overflow interrupt.
 * These two tests pin the primitives this depends on, without any
 * per-microarchitecture magic numbers:
 *
 *   test_overflow_irq_delivered: preload counter 0 to overflow well inside a
 *     fixed NOP sled, unmask the overflow interrupt, and confirm the PMU
 *     overflow ISR actually fires. Proves write32 + overflow_interrupt_set
 *     drive a real interrupt end to end.
 *
 *   test_overflow_threshold_respected: preload counter 0 to a distance far
 *     larger than the same sled retires, and confirm neither the ISR fires nor
 *     the hardware overflow flag sets. Proves the preloaded value sets the real
 *     distance to overflow (the counter does not wrap early).
 *
 * The window runs under sched-lock so the thread cannot migrate (PMU state is
 * per-CPU) with interrupts enabled so the overflow can be delivered. This suite
 * owns the PMU overflow IRQ, so it must not be built with the PMU sampling
 * subsystem enabled. On a target with no PMU overflow interrupt it skips.
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/irq.h>
#include <zephyr/devicetree.h>
#include <zephyr/arch/perf_counter.h>
#include <zephyr/arch/arm64/pmuv3.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

/* Resolve the PMU overflow interrupt from devicetree, else a board fallback. */
#if DT_HAS_COMPAT_STATUS_OKAY(arm_armv8_pmu)
#define PMU_IRQ DT_IRQN(DT_COMPAT_GET_ANY_STATUS_OKAY(arm_armv8_pmu))
#elif defined(CONFIG_ARM64_PMU_OVERFLOW_IRQ) && (CONFIG_ARM64_PMU_OVERFLOW_IRQ >= 0)
#define PMU_IRQ CONFIG_ARM64_PMU_OVERFLOW_IRQ
#endif

/* NOP sled length. A sled of this many instructions retires at least this many
 * INST_RETIRED events, so the overflow point is bracketed by it: LOW < sled,
 * HIGH > sled.
 */
#define NOPS         5120U
#define OVF_LOW      1024U          /* << NOPS: must overflow inside the sled   */
#define OVF_HIGH     (NOPS * 32U)   /* >> NOPS: must NOT overflow in the sled   */

static atomic_t overflow_hits;

#if defined(PMU_IRQ)
static void pmu_overflow_isr(const void *arg)
{
	ARG_UNUSED(arg);

	atomic_inc(&overflow_hits);

	/* Level-triggered PMU IRQ: mask and clear so it deasserts. */
	perf_counter_overflow_interrupt_set(0, false);
	perf_counter_clear_overflow(0);
}

/* Fixed-length NOP sled. .rept emits exactly NOPS `nop`s, each retiring as one
 * instruction; isb bookends keep the measure boundaries crisp and __noinline +
 * memory clobber stop the compiler eliding the block.
 */
static void __noinline work_nops(void)
{
	__asm__ volatile("isb\n\t"
			 ".rept " STRINGIFY(NOPS) "\n\t"
			 "nop\n\t"
			 ".endr\n\t"
			 "isb\n\t" ::: "memory");
}

/*
 * Arm counter 0 for INST_RETIRED, preloaded to overflow @p to_overflow events
 * later, run the sled with the overflow interrupt unmasked, then disarm.
 * Returns the hardware overflow flag sampled before the counter is cleared.
 * The thread is pinned (sched-lock) because PMU state is per-CPU; interrupts
 * stay enabled so the overflow IRQ can be taken.
 */
static bool run_overflow_window(uint32_t to_overflow)
{
	bool hw_ovf;

	atomic_set(&overflow_hits, 0);

	k_sched_lock();
	(void)perf_counter_init();
	perf_counter_disable_all();
	(void)perf_counter_config(0, PMU_EVT_INST_RETIRED);
	perf_counter_clear_overflow(0);
	(void)perf_counter_write32(0, (uint32_t)(0U - to_overflow));
	perf_counter_overflow_interrupt_set(0, true);
	irq_enable(PMU_IRQ);
	perf_counter_enable(0);
	perf_counter_start();

	work_nops();

	perf_counter_stop();
	perf_counter_overflow_interrupt_set(0, false);
	hw_ovf = perf_counter_overflow(0);
	irq_disable(PMU_IRQ);
	perf_counter_disable_all();
	k_sched_unlock();

	return hw_ovf;
}
#endif /* PMU_IRQ */

static bool pmu_usable;

ZTEST(perf_counter_overflow, test_overflow_irq_delivered)
{
#if defined(PMU_IRQ)
	if (!pmu_usable) {
		ztest_test_skip();
	}

	(void)run_overflow_window(OVF_LOW);

	TC_PRINT("overflow at %u events, sled %u: ISR hits=%ld\n", OVF_LOW, NOPS,
		 (long)atomic_get(&overflow_hits));

	zassert_true(atomic_get(&overflow_hits) >= 1,
		     "preload -%u in a %u-instruction sled did not deliver the overflow IRQ",
		     OVF_LOW, NOPS);
#else
	ztest_test_skip();
#endif
}

ZTEST(perf_counter_overflow, test_overflow_threshold_respected)
{
#if defined(PMU_IRQ)
	bool hw_ovf;

	if (!pmu_usable) {
		ztest_test_skip();
	}

	hw_ovf = run_overflow_window(OVF_HIGH);

	TC_PRINT("overflow at %u events, sled %u: ISR hits=%ld hw_ovf=%d\n", OVF_HIGH,
		 NOPS, (long)atomic_get(&overflow_hits), (int)hw_ovf);

	zassert_equal(atomic_get(&overflow_hits), 0,
		      "counter wrapped early: preload -%u overflowed within a %u-instruction sled",
		      OVF_HIGH, NOPS);
	zassert_false(hw_ovf, "overflow flag set before the preloaded distance elapsed");
#else
	ztest_test_skip();
#endif
}

static void *setup(void)
{
#if defined(PMU_IRQ)
	int ret = perf_counter_init();

	IRQ_CONNECT(PMU_IRQ, IRQ_DEFAULT_PRIORITY, pmu_overflow_isr, NULL, 0);

	if ((ret != 0) || (perf_counter_num_counters() == 0U)) {
		TC_PRINT("PMU unavailable (init=%d, counters=%u) - overflow tests skip\n",
			 ret, perf_counter_num_counters());
		pmu_usable = false;
	} else if (IS_ENABLED(CONFIG_QEMU_TARGET)) {
		/* QEMU virt does not model counting, so the counter never wraps. */
		TC_PRINT("QEMU target - overflow tests skip\n");
		pmu_usable = false;
	} else {
		pmu_usable = true;
	}
#else
	pmu_usable = false;
#endif
	return NULL;
}

ZTEST_SUITE(perf_counter_overflow, NULL, setup, NULL, NULL, NULL);
