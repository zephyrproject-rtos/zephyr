/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief PMU counter accuracy / correctness tests (portable perf_counter_* API).
 *
 * The benchmark cases in main.c prove the counters *advance*. This suite
 * proves the returned numbers are *correct*, in three tiers that do
 * not depend on per-microarchitecture magic numbers:
 *
 *   Tier 1 (absolute, deterministic): a known-length NOP sled retires an exact
 *     number of instructions. Comparing two sleds of different lengths cancels
 *     all fixed start/stop/call overhead, so the INST_RETIRED delta must equal
 *     the nop-count delta to within a couple of instructions. A miscounting /
 *     mis-scaled counter fails by thousands.
 *
 *   Tier 2 (relational): mispredicted-branch and cache-refill events must move
 *     in the right direction between a favourable and an adverse workload
 *     (random >> predictable). True on any ARMv8 core without fixed constants.
 *
 *   Tier 3 (cross-check): the cycle counter's rate over a known wall-clock
 *     window must match a believable core frequency and the driver's own
 *     runtime calibration.
 *
 * All measurements run with the scheduler and interrupts locked so the thread
 * cannot migrate (PMU state is per-CPU) and no ISR pollutes the counts. On a
 * PMU-less target (e.g. QEMU virt) the suite skips cleanly.
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/arch/perf_counter.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/util.h>
#include <pmu_helpers.h>

/* NOP sled sizes. The DELTA is what the INST_RETIRED test actually checks. */
#define NOPS_SMALL 1024U
#define NOPS_LARGE 5120U
#define NOPS_DELTA (NOPS_LARGE - NOPS_SMALL) /* 4096 */

/* Workload sizes for the relational tests. */
#define BRANCH_COUNT 4096U
#define CACHE_WORDS  8192U /* 64 KiB > typical L1D, fits L2 */

static bool pmu_usable;

static uint8_t branch_pred_pattern[BRANCH_COUNT]; /* all-zero: perfectly predictable */
static uint8_t branch_rand_pattern[BRANCH_COUNT]; /* random 0/1: adversarial */
static uint64_t __aligned(64) cache_array[CACHE_WORDS];
static uint32_t cache_seq_idx[CACHE_WORDS];  /* identity: sequential sweep */
static uint32_t cache_rand_idx[CACHE_WORDS]; /* permutation: poor locality */
static volatile uint64_t work_sink;

/*
 * Fixed-length NOP sleds. .rept emits exactly N `nop`s; each retires as one
 * instruction. isb bookends keep the enable/measure/disable boundaries crisp.
 * __noinline + volatile + memory clobber stop the compiler from eliding or
 * reordering the block. The bl/ret and prologue are identical for both sizes,
 * so they cancel when the two measurements are subtracted.
 */
static void __noinline work_nops_small(void)
{
	__asm__ volatile("isb\n\t"
			 ".rept " STRINGIFY(NOPS_SMALL) "\n\t"
			 "nop\n\t"
			 ".endr\n\t"
			 "isb\n\t" ::: "memory");
}

static void __noinline work_nops_large(void)
{
	__asm__ volatile("isb\n\t"
			 ".rept " STRINGIFY(NOPS_LARGE) "\n\t"
			 "nop\n\t"
			 ".endr\n\t"
			 "isb\n\t" ::: "memory");
}

/*
 * Data-dependent conditional branch, forced in inline asm. A plain C
 * `if (pat[i])` gets if-converted to a branchless CSEL at -Os on ARMv8, leaving
 * nothing for BR_MIS_PRED to observe. The explicit `cbz` cannot be if-converted,
 * so an all-zero pattern is always-taken (perfectly predicted) while a random
 * pattern mispredicts ~50% of the time.
 */
static void __noinline branch_workload(const uint8_t *pat)
{
	uint64_t sink = 0;

	for (uint32_t i = 0; i < BRANCH_COUNT; i++) {
		uint32_t c = pat[i];

		__asm__ volatile("cbz %w[c], 1f\n\t"
				 "add %[s], %[s], #1\n\t"
				 "1:\n\t"
				 : [s] "+r"(sink)
				 : [c] "r"(c)
				 : "memory");
	}
	work_sink = sink;
}

static void __noinline work_branch_pred(void)
{
	branch_workload(branch_pred_pattern);
}

static void __noinline work_branch_rand(void)
{
	branch_workload(branch_rand_pattern);
}

/*
 * Both cache sweeps run the identical loop over an index table, so they issue
 * the same number of loads (idx[i] plus cache_array[idx[i]]); only the access
 * order differs. Sequential uses the identity table (prefetcher-friendly);
 * random uses a permutation of the same indices (poor locality). Driving both
 * through a table removes the asymmetry that would let an event misconfigured
 * as L1D_CACHE pass purely on the extra index-array accesses.
 */
static void __noinline work_cache_idx(const uint32_t *idx)
{
	uint64_t s = 0;

	for (uint32_t i = 0; i < CACHE_WORDS; i++) {
		s += cache_array[idx[i]];
	}
	work_sink = s;
}

static void __noinline work_cache_seq(void)
{
	work_cache_idx(cache_seq_idx);
}

static void __noinline work_cache_rand(void)
{
	work_cache_idx(cache_rand_idx);
}

/*
 * Measure a single event across one call to @work. Returns the event-0 count
 * and, via @cycles_out, the cycle count for the same window. The whole window
 * runs under sched-lock (no migration: PMU is per-CPU) and irq-lock (no ISR
 * instructions counted). perf_counter_init() is idempotent and only calibrates once.
 */
static uint64_t measure_event(perf_counter_evt_t event, void (*work)(void), uint64_t *cycles_out)
{
	unsigned int key;
	uint64_t c0;

	k_sched_lock();
	/*
	 * Initialise and program the counter on THIS CPU under the scheduler
	 * lock. On SMP the suite may run on a different CPU than setup, so the
	 * per-CPU init can still fail here; report it after unlocking rather
	 * than writing PMU registers on a CPU without a usable PMU.
	 */
	if (perf_counter_init() != 0) {
		k_sched_unlock();
		zassert_unreachable("perf_counter_init() failed on the measuring CPU");
		return 0ULL;
	}
	perf_counter_disable_all();
	if (perf_counter_config(0, event) != 0) {
		perf_counter_disable_all();
		k_sched_unlock();
		zassert_unreachable("perf_counter_config() failed on the measuring CPU");
		return 0ULL;
	}
	perf_counter_enable(0);

	key = irq_lock();
	perf_counter_reset_all();
	perf_counter_cycle_reset();
	perf_counter_start();
	work();
	perf_counter_stop();
	c0 = perf_counter_read(0);
	if (cycles_out != NULL) {
		*cycles_out = perf_counter_cycle_count();
	}
	irq_unlock(key);

	perf_counter_disable_all();
	k_sched_unlock();
	return c0;
}

/* ------------------------------------------------------------------ Tier 1 */

ZTEST(pmu_accuracy, test_inst_retired_exact_delta)
{
	uint64_t small, large;
	int64_t delta;

	if (!pmu_usable) {
		ztest_test_skip();
	}

	small = measure_event(PMU_EVT_INST_RETIRED, work_nops_small, NULL);
	large = measure_event(PMU_EVT_INST_RETIRED, work_nops_large, NULL);

	TC_PRINT("INST_RETIRED: small(%u nops)=%llu large(%u nops)=%llu delta=%lld\n",
		 NOPS_SMALL, (unsigned long long)small, NOPS_LARGE,
		 (unsigned long long)large, (long long)(large - small));

	/* Absolute lower bound: each sled retires at least its nop count. */
	zassert_true(small >= NOPS_SMALL, "small count %llu < %u nops",
		     (unsigned long long)small, NOPS_SMALL);
	zassert_true(large >= NOPS_LARGE, "large count %llu < %u nops",
		     (unsigned long long)large, NOPS_LARGE);

	/*
	 * The decisive check: fixed overhead cancels, so the delta must equal
	 * the extra nops within a couple of instructions. A broken or scaled
	 * counter misses by thousands.
	 */
	delta = (int64_t)large - (int64_t)small;
	zassert_within(delta, (int64_t)NOPS_DELTA, 16,
		       "INST_RETIRED delta %lld != %u (+-16); counter is not 1:1",
		       (long long)delta, NOPS_DELTA);
}

ZTEST(pmu_accuracy, test_ipc_within_plausible_band)
{
	uint64_t cyc = 0;
	uint64_t insn;

	if (!pmu_usable) {
		ztest_test_skip();
	}

	insn = measure_event(PMU_EVT_INST_RETIRED, work_nops_large, &cyc);

	TC_PRINT("IPC check: insn=%llu cycles=%llu\n", (unsigned long long)insn,
		 (unsigned long long)cyc);

	zassert_true(cyc > 0ULL, "cycle counter did not advance");
	/*
	 * IPC = insn/cyc must be physically plausible on any ARMv8 pipeline:
	 * neither near-zero (counter stuck/scaled) nor absurdly high. Bound
	 * 0.05 < IPC < 20 without needing the exact per-core width.
	 */
	zassert_true(insn < cyc * 20ULL, "IPC too high: insn=%llu cyc=%llu",
		     (unsigned long long)insn, (unsigned long long)cyc);
	zassert_true(insn * 20ULL > cyc, "IPC too low: insn=%llu cyc=%llu",
		     (unsigned long long)insn, (unsigned long long)cyc);
}

/* ------------------------------------------------------------------ Tier 2 */

ZTEST(pmu_accuracy, test_branch_mispredict_tracks_reality)
{
	uint64_t pred, rnd;

	if (!pmu_usable) {
		ztest_test_skip();
	}

	pred = measure_event(PMU_EVT_BR_MIS_PRED, work_branch_pred, NULL);
	rnd = measure_event(PMU_EVT_BR_MIS_PRED, work_branch_rand, NULL);

	TC_PRINT("BR_MIS_PRED: predictable=%llu random=%llu\n",
		 (unsigned long long)pred, (unsigned long long)rnd);

	/*
	 * A data-dependent random branch mispredicts far more than an
	 * always-taken-the-same-way branch. Require a clear separation and a
	 * meaningful absolute count so a stuck-at-zero counter fails.
	 */
	zassert_true(rnd > BRANCH_COUNT / 8U, "random mispredicts too few: %llu",
		     (unsigned long long)rnd);
	zassert_true(rnd > pred * 3ULL + 50ULL,
		     "BR_MIS_PRED did not separate random(%llu) from predictable(%llu)",
		     (unsigned long long)rnd, (unsigned long long)pred);
}

ZTEST(pmu_accuracy, test_cache_refill_tracks_locality)
{
	uint64_t seq, rnd;

	if (!pmu_usable) {
		ztest_test_skip();
	}

	seq = measure_event(PMU_EVT_L1D_CACHE_REFILL, work_cache_seq, NULL);
	rnd = measure_event(PMU_EVT_L1D_CACHE_REFILL, work_cache_rand, NULL);

	TC_PRINT("L1D_CACHE_REFILL: sequential=%llu random=%llu\n",
		 (unsigned long long)seq, (unsigned long long)rnd);

	/*
	 * A permuted sweep over a >L1 working set refills the L1D strictly more
	 * than a sequential sweep (which the hardware prefetcher hides). Both
	 * loops issue identical loads, so a strict inequality is safe and rules
	 * out a counter stuck at the sequential value or an event misconfigured
	 * as L1D_CACHE. Direction-only: the exact ratio is uarch dependent.
	 */
	zassert_true(rnd > 0ULL, "random refills unexpectedly zero");
	zassert_true(rnd > seq, "random refills(%llu) !> sequential(%llu)",
		     (unsigned long long)rnd, (unsigned long long)seq);
}

/* ------------------------------------------------------------------ Tier 3 */

ZTEST(pmu_accuracy, test_cycle_counter_frequency)
{
	const uint32_t window_ms = 5U;
	unsigned int key;
	uint64_t cyc;
	uint64_t hz;
	uint32_t cal_mhz;

	if (!pmu_usable) {
		ztest_test_skip();
	}

	k_sched_lock();
	if (perf_counter_init() != 0) {
		k_sched_unlock();
		zassert_unreachable("perf_counter_init() failed on the measuring CPU");
	}

	key = irq_lock();
	perf_counter_cycle_reset();
	perf_counter_start();
	k_busy_wait(window_ms * 1000U); /* spins on the arch timer; ok irq-locked */
	perf_counter_stop();
	cyc = perf_counter_cycle_count();
	irq_unlock(key);
	/* Read the calibration on the same CPU, still under the scheduler lock. */
	cal_mhz = pmu_cpu_freq_mhz();
	k_sched_unlock();

	hz = (cyc * 1000ULL) / window_ms;

	TC_PRINT("cycle freq: %llu Hz over %u ms (driver calibrated %u MHz)\n",
		 (unsigned long long)hz, window_ms, cal_mhz);

	/*
	 * Plausible core clock: not stuck at ~0, not impossibly fast. The lower
	 * bound is 10 MHz so a slow but legitimate counter (e.g. a 100 MHz
	 * model such as FVP) is not rejected at the boundary; a stuck or
	 * near-zero counter still fails.
	 */
	zassert_true(hz >= 10000000ULL && hz < 5000000000ULL,
		     "cycle frequency %llu Hz outside 10 MHz-5 GHz", (unsigned long long)hz);

	/*
	 * The driver caches 0 MHz when runtime calibration fails. On real
	 * hardware that is a defect, so require a non-zero value and cross-check
	 * it against the measured rate (+-15%); only an emulator without a
	 * calibratable timer is allowed to report 0.
	 */
	if (cal_mhz == 0U) {
		zassert_true(IS_ENABLED(CONFIG_QEMU_TARGET),
			     "runtime core-frequency calibration returned 0 MHz");
	} else {
		zassert_within(hz / 1000000ULL, (uint64_t)cal_mhz, cal_mhz / 6U + 1U,
			       "measured %llu MHz disagrees with calibrated %u MHz",
			       (unsigned long long)(hz / 1000000ULL), cal_mhz);
	}
}

/* ------------------------------------------------------------------- setup */

static void *pmu_accuracy_setup(void)
{
	int ret;

	bool counts_ok;

	for (uint32_t i = 0; i < BRANCH_COUNT; i++) {
		branch_pred_pattern[i] = 0U;
		branch_rand_pattern[i] = (uint8_t)(sys_rand32_get() & 1U);
	}
	for (uint32_t i = 0; i < CACHE_WORDS; i++) {
		cache_array[i] = i;
		cache_seq_idx[i] = i;
		cache_rand_idx[i] = i;
	}
	/* Fisher-Yates: cache_rand_idx becomes a permutation of cache_seq_idx, so
	 * both sweeps touch the same words, differing only in access order.
	 */
	for (uint32_t i = CACHE_WORDS - 1U; i > 0U; i--) {
		uint32_t j = sys_rand32_get() % (i + 1U);
		uint32_t tmp = cache_rand_idx[i];

		cache_rand_idx[i] = cache_rand_idx[j];
		cache_rand_idx[j] = tmp;
	}

	/*
	 * Hold the scheduler lock across init and the probe, as measure_event()
	 * does: ztest runs setup on a preemptible thread, and PMU state is
	 * per-CPU. Migration between perf_counter_init() and the probe could initialise
	 * one CPU while programming another's registers, or invalidate the
	 * probe between start and read.
	 */
	k_sched_lock();
	ret = perf_counter_init();
	if (ret != 0 || perf_counter_num_counters() == 0U) {
		k_sched_unlock();
		/* No usable PMU at this exception level: a legitimate skip. */
		TC_PRINT("PMU unavailable (init=%d, counters=%u) - accuracy tests skip\n",
			 ret, perf_counter_num_counters());
		pmu_usable = false;
		return NULL;
	}

	/* Confirm the counters actually advance before trusting any numbers. */
	perf_counter_disable_all();
	(void)perf_counter_config(0, PMU_EVT_INST_RETIRED);
	perf_counter_enable(0);
	perf_counter_reset_all();
	perf_counter_cycle_reset();
	perf_counter_start();
	work_nops_small();
	perf_counter_stop();
	counts_ok = (perf_counter_cycle_count() != 0ULL) && (perf_counter_read(0) != 0ULL);
	perf_counter_disable_all();
	k_sched_unlock();

	/*
	 * The PMU reports counters but they stayed idle. On an emulator that does
	 * not model counting (QEMU) this is expected, so skip. On real hardware a
	 * present-but-idle PMU is a defect, so let the suite run and fail rather
	 * than mask it with a skip.
	 */
	if (!counts_ok && IS_ENABLED(CONFIG_QEMU_TARGET)) {
		pmu_usable = false;
	} else {
		pmu_usable = true;
	}

	TC_PRINT("PMU accuracy suite: %s (%u counters, %u MHz calibrated)\n",
		 pmu_usable ? (counts_ok ? "ENABLED" : "present but idle - will fail")
			    : "no counting PMU - skipping",
		 perf_counter_num_counters(), pmu_cpu_freq_mhz());
	return NULL;
}

ZTEST_SUITE(pmu_accuracy, NULL, pmu_accuracy_setup, NULL, NULL, NULL);
