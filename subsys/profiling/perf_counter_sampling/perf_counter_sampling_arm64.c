/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "perf_counter_sampling_priv.h"

#include <zephyr/devicetree.h>
#include <zephyr/profiling/perf_counter_sampling.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/arch/perf_counter.h>
#if defined(CONFIG_ARM64)
#include <zephyr/arch/arm64/pmuv3.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#endif
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

LOG_MODULE_DECLARE(perf_counter_sampling);

/* PMCNTENSET/PMINTENSET/PMOVS bit for the dedicated cycle counter. */
#define PMU_CYCLE_CNT_BIT BIT(31)

/*
 * reload_period is written once before sampling starts (single writer,
 * multiple readers in ISR). Volatile is sufficient; no atomic needed.
 */
static volatile uint32_t reload_period = 1000U;

/*
 * True when the active sampling source is the dedicated cycle counter
 * (PMCCNTR_EL0) rather than general-purpose event counter 0. Set on each CPU
 * by z_arm64_perf_counter_sampling_arm_local(); read in the overflow ISR and stop path.
 * Single writer per CPU before sampling starts; volatile is sufficient.
 */
static volatile bool use_cycle_counter;

/*
 * Resolve the PMU overflow interrupt: the devicetree node if present, else the
 * board-provided fallback INTID. Defined here, before the ISR, so the ISR and
 * its one-time connect state can be compiled only when an interrupt exists.
 */
#if DT_HAS_COMPAT_STATUS_OKAY(arm_armv8_pmu)
#define PMU_IRQ DT_IRQN(DT_COMPAT_GET_ANY_STATUS_OKAY(arm_armv8_pmu))
#elif defined(CONFIG_ARM64_PMU_OVERFLOW_IRQ) && (CONFIG_ARM64_PMU_OVERFLOW_IRQ >= 0)
#define PMU_IRQ CONFIG_ARM64_PMU_OVERFLOW_IRQ
#endif

#if defined(PMU_IRQ)
static atomic_t irq_connected;
#endif

static ALWAYS_INLINE void pmu_write_pmintenset_el1(uint64_t v)
{
	__asm__ volatile("msr pmintenset_el1, %0" :: "r"(v) : "memory");
}

static ALWAYS_INLINE void pmu_write_pmintenclr_el1(uint64_t v)
{
	__asm__ volatile("msr pmintenclr_el1, %0" :: "r"(v) : "memory");
}

/*
 * Preload the cycle counter so it overflows after period_events cycles.
 * Writing (0 - period) works for both the 32-bit (PMCR.LC=0) and 64-bit
 * (PMCR.LC=1) cycle counter: in either width the counter wraps past its
 * maximum exactly period_events increments later.
 */
static ALWAYS_INLINE void perf_counter_sampling_cycle_preload(uint32_t period_events)
{
	write_pmccntr_el0((uint64_t)(0ULL - (uint64_t)period_events));
}

#if defined(PMU_IRQ)
static void arm64_pmu_overflow_isr(const void *arg)
{
	uintptr_t pc;

	ARG_UNUSED(arg);

	__asm__ volatile("mrs %0, elr_el1" : "=r"(pc));

	z_perf_counter_sampling_on_overflow(pc);

	/* Reload with -period so the next sample lands after reload_period
	 * events, then clear the overflow flag for the active source.
	 */
	if (use_cycle_counter) {
		perf_counter_sampling_cycle_preload((uint32_t)reload_period);
		write_pmovsclr_el0(PMU_CYCLE_CNT_BIT);
	} else {
		perf_counter_clear_overflow(0);
		(void)perf_counter_write32(0, (uint32_t)(-(uint32_t)reload_period));
	}
}
#endif /* PMU_IRQ */

/*
 * Program and start the local CPU's PMU for overflow sampling. The caller must
 * have pinned the current thread to this CPU (SMP) and initialised the PMU.
 */
void z_arm64_perf_counter_sampling_arm_local(uint32_t event, uint32_t period_events)
{
	use_cycle_counter = (event == PMU_EVT_CPU_CYCLES);

	perf_counter_stop();
	perf_counter_disable_all();

	/*
	 * Clear the interrupt enable and overflow state of BOTH possible sources
	 * (the dedicated cycle counter and general-purpose counter 0) before
	 * arming the selected one. Switching event between sessions must not
	 * leave the previous source's overflow interrupt enabled: perf_counter_start()
	 * re-enables the cycle counter, and the ISR only clears the active
	 * source's overflow flag, so a stale enable on the other source would
	 * keep the level-triggered PMU IRQ asserted.
	 */
	pmu_write_pmintenclr_el1(PMU_CYCLE_CNT_BIT);
	write_pmovsclr_el0(PMU_CYCLE_CNT_BIT);
	perf_counter_overflow_interrupt_set(0U, false);
	perf_counter_clear_overflow(0U);

	if (use_cycle_counter) {
		/*
		 * Drive sampling from the dedicated cycle counter. Some ARMv8-A
		 * cores do not increment a general-purpose counter for the
		 * CPU_CYCLES event, so counter 0 would never overflow.
		 */
		perf_counter_sampling_cycle_preload(period_events);
		pmu_write_pmintenset_el1(PMU_CYCLE_CNT_BIT);
		/* Cycle counter (bit 31) is enabled by perf_counter_start(). */
	} else {
		/*
		 * Configure and preload counter 0 only. Do not call
		 * perf_counter_reset_all(): PMCR_EL0.P resets every event counter,
		 * which would destroy a measurement another PMU user left on
		 * counters 1+. The write32 below loads counter 0 directly.
		 */
		(void)perf_counter_config(0U, event);
		(void)perf_counter_write32(0U, (uint32_t)(-period_events));
		perf_counter_overflow_interrupt_set(0U, true);
		perf_counter_enable(0U);
	}

	perf_counter_start();
}

int z_arm64_perf_counter_sampling_irq_init(void)
{
#if !defined(PMU_IRQ)
	LOG_ERR("PMU sampling: enable arm,armv8-pmu in DTS or set CONFIG_ARM64_PMU_OVERFLOW_IRQ");
	return -ENODEV;
#else
	if (atomic_cas(&irq_connected, 0, 1) == false) {
		/*
		 * IRQ_CONNECT runs once (it is a compile-time macro that fills
		 * the ISR table). irq_enable() must still be called on every
		 * CPU for PPIs, so fall through after the first call.
		 */
		irq_enable(PMU_IRQ);
		return 0;
	}

	IRQ_CONNECT(PMU_IRQ, IRQ_DEFAULT_PRIORITY, arm64_pmu_overflow_isr, NULL, 0);
	irq_enable(PMU_IRQ);

	LOG_INF("PMU overflow IRQ %d connected", PMU_IRQ);
	return 0;
#endif
}

void z_arm64_perf_counter_sampling_set_period(uint32_t period_events)
{
	reload_period = period_events;
}

void z_arm64_perf_counter_sampling_cpu_stop(void)
{
	if (use_cycle_counter) {
		pmu_write_pmintenclr_el1(PMU_CYCLE_CNT_BIT);
		write_pmcntenclr_el0(PMU_CYCLE_CNT_BIT);
	} else {
		perf_counter_overflow_interrupt_set(0U, false);
		perf_counter_disable(0U);
	}
	perf_counter_stop();
}

#if defined(CONFIG_SMP)
void z_arm64_perf_counter_sampling_cpu_start(uint32_t event, uint32_t period_events)
{
	/*
	 * Called on each secondary CPU via a per-CPU work item. Each CPU has its
	 * own PMU register file, so PMU init, counter config and IRQ enable must
	 * all run locally on the target CPU. Use arch_perf_counter_init_secondary() rather
	 * than perf_counter_init(): it performs the same per-CPU reset without the LOG
	 * output and frequency calibration of the primary path. Logging from this
	 * high-priority work-item context under LOG_MODE_IMMEDIATE can deadlock
	 * against the shell transport mutex held by the lower-priority shell
	 * thread.
	 */
	(void)arch_perf_counter_init_secondary();

	/* Enable PMU overflow PPI on this CPU. */
	(void)z_arm64_perf_counter_sampling_irq_init();

	z_arm64_perf_counter_sampling_arm_local(event, period_events);
}
#else
void z_arm64_perf_counter_sampling_cpu_start(uint32_t event, uint32_t period_events)
{
	ARG_UNUSED(event);
	ARG_UNUSED(period_events);
}
#endif /* CONFIG_SMP */
