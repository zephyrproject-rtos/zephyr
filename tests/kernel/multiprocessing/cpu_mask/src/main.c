/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <ksched.h>
#include <ksmp.h>

#if CONFIG_MP_MAX_NUM_CPUS < 2
#error "CPU mask test requires at least two CPUs"
#endif

#define STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)
#define NUM_THREADS CONFIG_MP_MAX_NUM_CPUS
#define DELAY_US    50000U
#define IPI_DRAIN_US 20000U

/**
 * @brief Tests for the per-thread CPU mask / CPU affinity scheduler APIs
 *
 * @defgroup kernel_cpu_mask_tests CPU Mask
 *
 * @ingroup all_tests
 *
 * This module tests the per-thread CPU affinity APIs:
 * k_thread_cpu_mask_clear(), k_thread_cpu_mask_enable_all(),
 * k_thread_cpu_mask_enable(), k_thread_cpu_mask_disable(),
 * k_thread_cpu_pin(), k_thread_cpu_mask_set(), k_thread_cpu_mask_get(),
 * and k_thread_cpu_mask_default_get().
 * @{
 * @}
 */

/* Stacks and thread objects for worker threads */
static struct k_thread worker_threads[NUM_THREADS];
static K_THREAD_STACK_ARRAY_DEFINE(worker_stacks, NUM_THREADS, STACK_SIZE);

/* Per-thread execution tracking */
static volatile int worker_ran[NUM_THREADS];
static volatile int worker_cpu[NUM_THREADS];

K_SEM_DEFINE(worker_sem, 0, NUM_THREADS);

/* Scheduling IPIs received per CPU, counted by z_trace_sched_ipi() */
static atomic_t ipi_count[CONFIG_MP_MAX_NUM_CPUS];

void z_trace_sched_ipi(void);

void z_trace_sched_ipi(void)
{
	(void)atomic_inc(&ipi_count[_current_cpu->id]);
}

/* Mask of CPUs other than CPU 0 that received a scheduling IPI */
static uint32_t secondary_ipi_mask(void)
{
	unsigned int ncpus = arch_num_cpus();
	uint32_t mask = 0U;

	for (unsigned int i = 1U; i < ncpus; i++) {
		if (atomic_get(&ipi_count[i]) != 0) {
			mask |= cpu_mask_bit(i);
		}
	}

	return mask;
}

static void clear_ipi_counts(void)
{
	unsigned int ncpus = arch_num_cpus();

	for (unsigned int i = 0U; i < ncpus; i++) {
		atomic_clear(&ipi_count[i]);
	}
}

static int curr_cpu(void)
{
	unsigned int k = arch_irq_lock();
	int id = arch_curr_cpu()->id;

	arch_irq_unlock(k);
	return id;
}

static void worker_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	int idx = POINTER_TO_INT(p1);

	worker_cpu[idx] = curr_cpu();
	worker_ran[idx] = 1;
	k_sem_give(&worker_sem);
}

static void reset_state(void)
{
	unsigned int ncpus = arch_num_cpus();

	k_sem_reset(&worker_sem);
	for (unsigned int i = 0U; i < ncpus; i++) {
		worker_ran[i] = 0;
		worker_cpu[i] = -1;
	}
}

/**
 * @brief Verify that the cpu_mask APIs reject a running thread with -EINVAL.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * The CPU affinity APIs may only modify a thread that is prevented from
 * running. Operating on a thread that is already running (here, the calling
 * thread itself) must be rejected. In PIN_ONLY mode cpu_mask_mod() uses
 * __ASSERT rather than the soft -EINVAL return, so the test is skipped in
 * that configuration.
 *
 * Test steps:
 * - Obtain the currently running thread via k_current_get().
 * - Invoke each cpu_mask API (clear, enable_all, enable, disable, pin) on it.
 * - Check the return value of every call.
 *
 * Expected result:
 * - Every cpu_mask API returns -EINVAL.
 *
 * @see k_thread_cpu_mask_clear()
 * @see k_thread_cpu_mask_enable_all()
 * @see k_thread_cpu_mask_enable()
 * @see k_thread_cpu_mask_disable()
 * @see k_thread_cpu_pin()
 */
ZTEST(cpu_mask, test_cpu_mask_rejects_running_thread)
{
	/* PIN_ONLY places __ASSERT before the soft -EINVAL path in
	 * cpu_mask_mod(), so calling any mask API on a running thread
	 * would panic rather than return -EINVAL.
	 */
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	k_tid_t self = k_current_get();
	int ret;

	ret = k_thread_cpu_mask_clear(self);
	zassert_equal(ret, -EINVAL, "expected -EINVAL, got %d", ret);

	ret = k_thread_cpu_mask_enable_all(self);
	zassert_equal(ret, -EINVAL, "expected -EINVAL, got %d", ret);

	ret = k_thread_cpu_mask_enable(self, 0);
	zassert_equal(ret, -EINVAL, "expected -EINVAL, got %d", ret);

	ret = k_thread_cpu_mask_disable(self, 0);
	zassert_equal(ret, -EINVAL, "expected -EINVAL, got %d", ret);

	ret = k_thread_cpu_pin(self, 0);
	zassert_equal(ret, -EINVAL, "expected -EINVAL, got %d", ret);
}

/**
 * @brief Verify that the cpu_mask APIs reject an out-of-range CPU index.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * k_thread_cpu_mask_enable(), k_thread_cpu_mask_disable() and
 * k_thread_cpu_pin() take a CPU index. An index outside
 * [0, arch_num_cpus()) has no corresponding CPU; it must be rejected with
 * -EINVAL rather than accepted. A regression: an out-of-range index used to be
 * fed straight into BIT() and returned 0, leaving the thread with a mask bit
 * that matches no CPU so it was ready but never eligible.
 *
 * Test steps:
 * - Create a high-priority thread in the K_FOREVER (prevented-from-running)
 *   state, so the index check is reached rather than the runnable-thread
 *   rejection.
 * - Call enable/disable/pin with a negative index and with arch_num_cpus()
 *   (the first index past the valid range).
 * - Pin the thread to a valid CPU, start it and wait for it to run.
 *
 * Expected result:
 * - Every out-of-range call returns -EINVAL.
 * - The thread is unharmed: pinned to a valid CPU it still runs.
 *
 * @see k_thread_cpu_mask_enable()
 * @see k_thread_cpu_mask_disable()
 * @see k_thread_cpu_pin()
 */
ZTEST(cpu_mask, test_cpu_mask_rejects_bad_cpu)
{
	int bad = (int)arch_num_cpus();
	k_tid_t tid;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_enable(tid, -1);
	zassert_equal(ret, -EINVAL, "enable(-1) returned %d", ret);

	ret = k_thread_cpu_mask_enable(tid, bad);
	zassert_equal(ret, -EINVAL, "enable(ncpus) returned %d", ret);

	ret = k_thread_cpu_mask_disable(tid, -1);
	zassert_equal(ret, -EINVAL, "disable(-1) returned %d", ret);

	ret = k_thread_cpu_mask_disable(tid, bad);
	zassert_equal(ret, -EINVAL, "disable(ncpus) returned %d", ret);

	ret = k_thread_cpu_pin(tid, -1);
	zassert_equal(ret, -EINVAL, "pin(-1) returned %d", ret);

	ret = k_thread_cpu_pin(tid, bad);
	zassert_equal(ret, -EINVAL, "pin(ncpus) returned %d", ret);

	/* The rejected calls must not have wedged the thread: pinned to a
	 * valid CPU it still runs.
	 */
	ret = k_thread_cpu_pin(tid, 0);
	zassert_equal(ret, 0, "k_thread_cpu_pin(0) failed: %d", ret);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "thread did not run after bad-index rejections");

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that a thread with a cleared CPU mask never executes.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Clearing a thread's CPU mask leaves it ineligible to run on any CPU, so the
 * scheduler must never dispatch it. Skipped in PIN_ONLY mode, where
 * cpu_mask_mod() asserts that exactly one mask bit is set and a clear would
 * panic.
 *
 * Test steps:
 * - Create a high-priority thread in the K_FOREVER (not-started) state.
 * - Clear its CPU mask with k_thread_cpu_mask_clear().
 * - Start the thread and sleep to give the scheduler a chance to run it.
 * - Inspect the per-thread "ran" flag.
 *
 * Expected result:
 * - The thread never runs (its ran flag stays 0).
 *
 * @see k_thread_cpu_mask_clear()
 */
ZTEST(cpu_mask, test_cpu_mask_clear_prevents_execution)
{
	/* k_thread_cpu_mask_clear() sets the mask to zero.  In PIN_ONLY mode
	 * cpu_mask_mod() asserts that the mask is a single set bit after every
	 * modification, so a clear would panic rather than succeed.
	 */
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	k_tid_t tid;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_clear(tid);
	zassert_equal(ret, 0, "k_thread_cpu_mask_clear failed: %d", ret);

	k_thread_start(tid);
	k_msleep(100);

	zassert_equal(worker_ran[0], 0,
		      "thread ran despite cleared CPU mask");

	k_thread_abort(tid);
	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that k_thread_cpu_mask_enable_all() restores eligibility.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * After a thread's mask has been cleared, enable_all() must re-enable every
 * CPU bit so the thread becomes runnable again. Skipped in PIN_ONLY mode,
 * which permits only a single CPU bit.
 *
 * Test steps:
 * - Create a high-priority thread in the K_FOREVER state.
 * - Clear its CPU mask, then call k_thread_cpu_mask_enable_all().
 * - Start the thread and wait on the worker semaphore.
 *
 * Expected result:
 * - The thread runs: the semaphore take succeeds and the ran flag is set.
 *
 * @see k_thread_cpu_mask_enable_all()
 */
ZTEST(cpu_mask, test_cpu_mask_enable_all_allows_execution)
{
	/* enable_all sets all CPU bits; PIN_ONLY allows only one bit. */
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	k_tid_t tid;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_clear(tid);
	zassert_equal(ret, 0, "k_thread_cpu_mask_clear failed: %d", ret);

	ret = k_thread_cpu_mask_enable_all(tid);
	zassert_equal(ret, 0, "k_thread_cpu_mask_enable_all failed: %d", ret);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "thread did not run after enable_all");

	zassert_equal(worker_ran[0], 1, "thread flag not set");

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that disabling a CPU in the mask excludes that CPU.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Disabling the current CPU in a thread's mask must prevent the scheduler
 * from dispatching it on that CPU; with at least one other CPU available the
 * thread must instead run elsewhere. Skipped in PIN_ONLY mode, where leaving
 * more than one bit set is not permitted.
 *
 * Test steps:
 * - Record the current CPU id.
 * - Create a high-priority thread in the K_FOREVER state.
 * - Disable the current CPU in its mask with k_thread_cpu_mask_disable().
 * - Start the thread and wait for it to run.
 * - Read back the CPU id the thread recorded.
 *
 * Expected result:
 * - The thread runs, and it runs on a CPU other than the excluded one.
 *
 * @see k_thread_cpu_mask_disable()
 */
ZTEST(cpu_mask, test_cpu_mask_disable_local_cpu)
{
	/* disable() on a thread with all CPUs enabled leaves more than one bit
	 * set in the mask, which PIN_ONLY does not permit.
	 */
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	k_tid_t tid;
	int local = curr_cpu();
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU)) {
		/* New threads start with only CPU 0 enabled; widen the mask so
		 * that disabling the local CPU leaves a non-empty mask.
		 */
		ret = k_thread_cpu_mask_enable_all(tid);
		zassert_equal(ret, 0, "k_thread_cpu_mask_enable_all failed: %d", ret);
	}

	ret = k_thread_cpu_mask_disable(tid, local);
	zassert_equal(ret, 0, "k_thread_cpu_mask_disable failed: %d", ret);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "thread did not run after disabling local CPU");

	zassert_not_equal(worker_cpu[0], local,
			  "thread ran on excluded CPU %d", local);

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that k_thread_cpu_pin() constrains a thread to one CPU.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Pinning a thread to a specific CPU must force the scheduler to dispatch it
 * only on that CPU. Pinning to a CPU other than the current one makes the
 * constraint observable.
 *
 * Test steps:
 * - Compute a target CPU id that differs from the current CPU.
 * - Create a high-priority thread in the K_FOREVER state.
 * - Pin it to the target CPU with k_thread_cpu_pin().
 * - Start the thread, wait for it to run, and read back its recorded CPU id.
 *
 * Expected result:
 * - The thread runs on the target CPU.
 *
 * @see k_thread_cpu_pin()
 */
ZTEST(cpu_mask, test_cpu_mask_pin_runs_on_target)
{
	unsigned int ncpus = arch_num_cpus();
	k_tid_t tid;
	int local = curr_cpu();
	int target = (local + 1) % (int)ncpus;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	ret = k_thread_cpu_pin(tid, target);
	zassert_equal(ret, 0, "k_thread_cpu_pin failed: %d", ret);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "pinned thread did not run");

	zassert_equal(worker_cpu[0], target,
		      "thread ran on CPU %d instead of pinned CPU %d",
		      worker_cpu[0], target);

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that threads pinned to distinct CPUs each run on their CPU.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * When one thread is pinned to each CPU, the scheduler must honour every
 * pin simultaneously and place each thread on its own CPU.
 *
 * Test steps:
 * - For each available CPU i, create a thread in the K_FOREVER state and pin
 *   it to CPU i with k_thread_cpu_pin().
 * - Start every thread.
 * - Wait on the worker semaphore once per thread.
 * - Read back the CPU id each thread recorded.
 *
 * Expected result:
 * - Every thread runs, and thread i runs on CPU i.
 *
 * @see k_thread_cpu_pin()
 */
ZTEST(cpu_mask, test_cpu_mask_pin_each_thread_distinct)
{
	unsigned int ncpus = arch_num_cpus();
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	for (unsigned int i = 0U; i < ncpus; i++) {
		k_thread_create(&worker_threads[i], worker_stacks[i],
				STACK_SIZE, worker_fn,
				INT_TO_POINTER(i), NULL, NULL,
				prio, 0, K_FOREVER);

		ret = k_thread_cpu_pin(&worker_threads[i], (int)i);
		zassert_equal(ret, 0,
			      "k_thread_cpu_pin(%u) failed: %d", i, ret);
	}

	for (unsigned int i = 0U; i < ncpus; i++) {
		k_thread_start(&worker_threads[i]);
	}

	for (unsigned int i = 0U; i < ncpus; i++) {
		ret = k_sem_take(&worker_sem, K_MSEC(5000));
		zassert_equal(ret, 0,
			      "timed out waiting for thread %u", i);
	}

	for (unsigned int i = 0U; i < ncpus; i++) {
		zassert_equal(worker_cpu[i], (int)i,
			      "thread %u ran on CPU %d, expected %u",
			      i, worker_cpu[i], i);
	}

	for (unsigned int i = 0U; i < ncpus; i++) {
		k_thread_join(&worker_threads[i], K_FOREVER);
	}
}

/**
 * @brief Verify per-CPU enable/disable toggles a thread's eligibility.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Enabling then disabling the only set CPU bit must leave the thread
 * ineligible to run; a later enable_all() must make it runnable again.
 * Mask modifications require the thread to be prevented from running, so the
 * thread is suspended before re-enabling. Skipped in PIN_ONLY mode, which
 * permits only a single CPU bit.
 *
 * Test steps:
 * - Create a high-priority thread in the K_FOREVER state.
 * - Clear its mask, enable CPU 0, then disable CPU 0.
 * - Start the thread and sleep; confirm it does not run.
 * - Suspend the thread, call k_thread_cpu_mask_enable_all(), resume it.
 * - Wait on the worker semaphore.
 *
 * Expected result:
 * - The thread does not run while all CPUs are disabled.
 * - The thread runs after the mask is re-enabled.
 *
 * @see k_thread_cpu_mask_enable()
 * @see k_thread_cpu_mask_disable()
 */
ZTEST(cpu_mask, test_cpu_mask_enable_disable_single_cpu)
{
	/* enable_all sets all CPU bits; PIN_ONLY allows only one bit. */
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	k_tid_t tid;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	/* Clear mask, then enable and immediately disable CPU 0 */
	ret = k_thread_cpu_mask_clear(tid);
	zassert_equal(ret, 0, "clear failed: %d", ret);

	ret = k_thread_cpu_mask_enable(tid, 0);
	zassert_equal(ret, 0, "enable failed: %d", ret);

	ret = k_thread_cpu_mask_disable(tid, 0);
	zassert_equal(ret, 0, "disable failed: %d", ret);

	k_thread_start(tid);
	k_msleep(100);

	zassert_equal(worker_ran[0], 0,
		      "thread ran with all CPUs disabled");

	/* Suspend the thread so it is prevented-from-running, which is
	 * required by the cpu_mask API before modifying the mask.
	 */
	k_thread_suspend(tid);

	ret = k_thread_cpu_mask_enable_all(tid);
	zassert_equal(ret, 0, "enable_all failed: %d", ret);

	k_thread_resume(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "thread never ran after re-enabling CPUs");

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that a cooperative thread honours its CPU pin.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * CPU pinning must apply to cooperative-priority threads as well as
 * preemptible ones: a pinned cooperative thread must run only on its target
 * CPU.
 *
 * Test steps:
 * - Compute a target CPU id that differs from the current CPU.
 * - Create a cooperative-priority thread (K_PRIO_COOP) in the K_FOREVER state.
 * - Pin it to the target CPU with k_thread_cpu_pin().
 * - Start the thread, wait for it to run, and read back its recorded CPU id.
 *
 * Expected result:
 * - The thread runs on the target CPU.
 *
 * @see k_thread_cpu_pin()
 */
ZTEST(cpu_mask, test_cpu_mask_pin_coop_thread)
{
	unsigned int ncpus = arch_num_cpus();
	int local = curr_cpu();
	int target = (local + 1) % (int)ncpus;
	k_tid_t tid;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      K_PRIO_COOP(2), 0, K_FOREVER);

	ret = k_thread_cpu_pin(tid, target);
	zassert_equal(ret, 0, "k_thread_cpu_pin failed: %d", ret);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "cooperative pinned thread did not run");

	zassert_equal(worker_cpu[0], target,
		      "thread ran on CPU %d, expected %d",
		      worker_cpu[0], target);

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that PIN_ONLY mode supports single-CPU pinning.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * When CONFIG_SCHED_CPU_MASK_PIN_ONLY is selected, each thread must be bound
 * to exactly one CPU. This test exercises the supported pin path in that
 * configuration and is skipped when PIN_ONLY is not enabled.
 *
 * Test steps:
 * - Create a high-priority thread in the K_FOREVER state.
 * - Pin it to CPU 0 with k_thread_cpu_pin().
 * - Start the thread, wait for it to run, and read back its recorded CPU id.
 *
 * Expected result:
 * - The thread runs only on CPU 0.
 *
 * @see k_thread_cpu_pin()
 */
ZTEST(cpu_mask, test_cpu_mask_pin_only_single_cpu)
{
	if (!IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	k_tid_t tid;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	ret = k_thread_cpu_pin(tid, 0);
	zassert_equal(ret, 0, "k_thread_cpu_pin failed: %d", ret);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "pinned thread did not run");

	zassert_equal(worker_cpu[0], 0,
		      "thread ran on CPU %d, expected 0", worker_cpu[0]);

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that a pinned thread does not starve an unpinned thread.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * An affinity constraint on one thread must not prevent other threads from
 * being scheduled on the remaining CPUs. A thread pinned to CPU 0 and a
 * second thread eligible for all CPUs must both complete. Skipped in
 * PIN_ONLY mode, where the "free" thread's enable_all() is not permitted.
 *
 * Test steps:
 * - Create a thread pinned to CPU 0 with k_thread_cpu_pin().
 * - Create a second thread made eligible for all CPUs via enable_all().
 * - Start both threads and wait on the worker semaphore once per thread.
 * - Inspect both ran flags and the pinned thread's recorded CPU id.
 *
 * Expected result:
 * - Both threads run; the pinned thread runs on CPU 0.
 *
 * @see k_thread_cpu_pin()
 * @see k_thread_cpu_mask_enable_all()
 */
ZTEST(cpu_mask, test_cpu_mask_pinned_and_free_coexist)
{
	/* The "free" thread uses enable_all which sets all CPU bits;
	 * PIN_ONLY allows only one bit.
	 */
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	k_tid_t pinned, unmasked;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	pinned = k_thread_create(&worker_threads[0], worker_stacks[0],
				 STACK_SIZE, worker_fn,
				 INT_TO_POINTER(0), NULL, NULL,
				 prio, 0, K_FOREVER);

	ret = k_thread_cpu_pin(pinned, 0);
	zassert_equal(ret, 0, "k_thread_cpu_pin failed: %d", ret);

	unmasked = k_thread_create(&worker_threads[1], worker_stacks[1],
				   STACK_SIZE, worker_fn,
				   INT_TO_POINTER(1), NULL, NULL,
				   prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_enable_all(unmasked);
	zassert_equal(ret, 0, "enable_all failed: %d", ret);

	k_thread_start(pinned);
	k_thread_start(unmasked);

	for (int i = 0; i < 2; i++) {
		ret = k_sem_take(&worker_sem, K_MSEC(5000));
		zassert_equal(ret, 0,
			      "timed out waiting for thread %d", i);
	}

	zassert_equal(worker_ran[0], 1, "pinned thread did not run");
	zassert_equal(worker_ran[1], 1, "unmasked thread did not run");
	zassert_equal(worker_cpu[0], 0,
		      "pinned thread ran on CPU %d, expected 0",
		      worker_cpu[0]);

	k_thread_join(pinned, K_FOREVER);
	k_thread_join(unmasked, K_FOREVER);
}

/* Worker body for test_cpu_mask_pin_persists_across_yield: re-checks that it
 * is still on its pinned CPU after each of 30 k_yield() calls.
 */
static void check_affinity(void *arg0, void *arg1, void *arg2)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);

	int affinity = POINTER_TO_INT(arg0);
	int counter = 30;

	while (counter != 0) {
		zassert_equal(affinity, curr_cpu(),
			      "affinity lost after yield: on CPU %d, expected %d",
			      curr_cpu(), affinity);
		counter--;
		k_yield();
	}
}

/**
 * @brief Verify that CPU pinning persists across k_yield().
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * A pinned thread must remain on its target CPU even after voluntarily
 * yielding the processor; the scheduler must always return it to the same
 * CPU rather than migrating it.
 *
 * Test steps:
 * - For each available CPU i, create a thread pinned to CPU i.
 * - Each worker thread yields 30 times, asserting after every yield that it
 *   is still running on its pinned CPU.
 * - Join all worker threads.
 *
 * Expected result:
 * - Every thread observes its pinned CPU after each yield (no migration).
 *
 * @see k_thread_cpu_pin()
 * @see k_yield()
 */
ZTEST(cpu_mask, test_cpu_mask_pin_persists_across_yield)
{
	unsigned int ncpus = arch_num_cpus();

	for (unsigned int i = 0U; i < ncpus; i++) {
		k_thread_create(&worker_threads[i], worker_stacks[i],
				STACK_SIZE, check_affinity,
				INT_TO_POINTER(i), NULL, NULL,
				0, 0U, K_FOREVER);

		(void)k_thread_cpu_pin(&worker_threads[i], (int)i);
		k_thread_start(&worker_threads[i]);
	}

	for (unsigned int i = 0U; i < ncpus; i++) {
		k_thread_join(&worker_threads[i], K_FOREVER);
	}
}

/**
 * @brief Verify that new threads default to CPU 0 with DEFAULT_SINGLE_CPU.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * With CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU a newly created thread has only
 * logical CPU 0 in its CPU mask and must run on CPU 0. Skipped when the
 * option is disabled.
 *
 * Test steps:
 * - Create a high-priority thread in the K_FOREVER state.
 * - Inspect the thread's CPU mask.
 * - Start the thread, wait for it to run, and read back its recorded CPU id.
 *
 * Expected result:
 * - The CPU mask is cpu_mask_bit(0) and the thread runs on CPU 0.
 *
 * @see CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU
 */
ZTEST(cpu_mask, test_cpu_mask_default_single_cpu)
{
	if (!IS_ENABLED(CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU)) {
		ztest_test_skip();
	}

	k_tid_t tid;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	zassert_equal(tid->base.cpu_mask, cpu_mask_bit(0),
		      "unexpected default CPU mask 0x%x", tid->base.cpu_mask);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "thread did not run");

	zassert_equal(worker_cpu[0], 0,
		      "thread ran on CPU %d, expected 0", worker_cpu[0]);

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that a default CPU 0 mask can be moved to another CPU.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * With CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU, enabling CPU 1 and disabling CPU 0
 * before the thread starts must make it run on CPU 1. Skipped when the
 * option is disabled.
 *
 * Test steps:
 * - Create a high-priority thread in the K_FOREVER state.
 * - Enable CPU 1 and disable CPU 0 in its mask.
 * - Start the thread, wait for it to run, and read back its recorded CPU id.
 *
 * Expected result:
 * - The thread runs on CPU 1.
 *
 * @see k_thread_cpu_mask_enable()
 * @see k_thread_cpu_mask_disable()
 */
ZTEST(cpu_mask, test_cpu_mask_default_single_cpu_widen)
{
	if (!IS_ENABLED(CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU)) {
		ztest_test_skip();
	}

	k_tid_t tid;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_enable(tid, 1);
	zassert_equal(ret, 0, "k_thread_cpu_mask_enable failed: %d", ret);

	ret = k_thread_cpu_mask_disable(tid, 0);
	zassert_equal(ret, 0, "k_thread_cpu_mask_disable failed: %d", ret);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "thread did not run on CPU 1");

	zassert_equal(worker_cpu[0], 1,
		      "thread ran on CPU %d, expected 1", worker_cpu[0]);

	k_thread_join(tid, K_FOREVER);
}

/**
 * @brief Verify that early kernel threads stay on CPU 0 with DEFAULT_SINGLE_CPU.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Threads created before application code runs, such as the system
 * workqueue and the test thread, inherit the default CPU mask. Skipped when
 * CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU is disabled.
 *
 * Test steps:
 * - Read the CPU mask of the system workqueue thread.
 * - Read the CPU mask of the calling (ztest) thread.
 *
 * Expected result:
 * - Both masks are cpu_mask_bit(0).
 *
 * @see CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU
 */
ZTEST(cpu_mask, test_cpu_mask_default_single_cpu_early_threads)
{
	if (!IS_ENABLED(CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU)) {
		ztest_test_skip();
	}

	k_tid_t self = k_current_get();
	k_tid_t wq = k_work_queue_thread_get(&k_sys_work_q);

	zassert_equal(wq->base.cpu_mask, cpu_mask_bit(0),
		      "system workqueue CPU mask 0x%x", wq->base.cpu_mask);

	zassert_equal(self->base.cpu_mask, cpu_mask_bit(0),
		      "test thread CPU mask 0x%x", self->base.cpu_mask);
}

/**
 * @brief Verify that idle threads keep an all-CPU mask with DEFAULT_SINGLE_CPU.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Idle threads are exempt from the CPU 0 default; their mask must keep every
 * bit set. Skipped when CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU is disabled.
 *
 * Test steps:
 * - For each CPU, read the CPU mask of its idle thread.
 *
 * Expected result:
 * - Every idle thread's mask has all bits set.
 *
 * @see CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU
 */
ZTEST(cpu_mask, test_cpu_mask_default_single_cpu_idle_exempt)
{
	if (!IS_ENABLED(CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU)) {
		ztest_test_skip();
	}

	unsigned int ncpus = arch_num_cpus();

	for (unsigned int i = 0U; i < ncpus; i++) {
		struct k_thread *idle_thread = _kernel.cpus[i].idle_thread;

		zassert_not_null(idle_thread, "no idle thread for CPU %u", i);
		zassert_equal(idle_thread->base.cpu_mask, CPU_MASK_ALL,
			      "idle thread %u CPU mask 0x%x", i,
			      idle_thread->base.cpu_mask);
	}
}

/**
 * @brief Verify that threads defaulting to CPU 0 do not send scheduling IPIs.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * With CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU and CONFIG_IPI_OPTIMIZE, a
 * thread made ready on CPU 0 with the default CPU 0 mask must not cause a
 * scheduling IPI to any other CPU. A thread whose mask was widened to all CPUs
 * must still cause one, which shows that the IPI counting hook works. Skipped
 * unless both options and CONFIG_TRACE_SCHED_IPI are enabled.
 *
 * Test steps:
 * - Let IPIs from earlier tests drain, then clear the per-CPU IPI counts.
 * - Start a high-priority thread with the default CPU 0 mask and wait for it
 *   to run.
 * - Wait for any IPI to be delivered and read the counts.
 * - Clear the counts, start a high-priority thread whose mask was widened with
 *   k_thread_cpu_mask_enable_all() and wait for it to run.
 * - Wait for an IPI to reach a CPU other than CPU 0.
 *
 * Expected result:
 * - No CPU other than CPU 0 receives an IPI for the default-mask thread.
 * - At least one CPU other than CPU 0 receives an IPI for the widened thread.
 *
 * @see CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU
 * @see CONFIG_IPI_OPTIMIZE
 */
ZTEST(cpu_mask, test_cpu_mask_default_single_cpu_no_ipi)
{
	if (!IS_ENABLED(CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU) ||
	    !IS_ENABLED(CONFIG_IPI_OPTIMIZE) ||
	    !IS_ENABLED(CONFIG_TRACE_SCHED_IPI)) {
		ztest_test_skip();
	}

	k_tid_t tid;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	zassert_equal(curr_cpu(), 0, "test thread not on CPU 0");

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL,
			      prio, 0, K_FOREVER);

	k_busy_wait(IPI_DRAIN_US);
	clear_ipi_counts();

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "thread did not run");
	zassert_equal(worker_cpu[0], 0,
		      "thread ran on CPU %d, expected 0", worker_cpu[0]);

	k_busy_wait(IPI_DRAIN_US);
	zassert_equal(secondary_ipi_mask(), 0U,
		      "CPU 0 thread sent IPIs to CPU mask 0x%x",
		      secondary_ipi_mask());

	k_thread_join(tid, K_FOREVER);

	/* Control: a thread that may run on any CPU must still send an IPI */
	tid = k_thread_create(&worker_threads[1], worker_stacks[1],
			      STACK_SIZE, worker_fn,
			      INT_TO_POINTER(1), NULL, NULL,
			      prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_enable_all(tid);
	zassert_equal(ret, 0, "k_thread_cpu_mask_enable_all failed: %d", ret);

	clear_ipi_counts();

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "widened thread did not run");

	zassert_true(WAIT_FOR(secondary_ipi_mask() != 0U, IPI_DRAIN_US,
			      k_busy_wait(10)),
		     "widened thread sent no IPI to another CPU");

	k_thread_join(tid, K_FOREVER);
}

static uint32_t expected_valid_cpu_mask(void)
{
	return cpu_mask_range(0, (int)arch_num_cpus() - 1);
}

/**
 * @brief Verify k_thread_cpu_mask_default_get() matches initial thread masks.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Verify that k_thread_cpu_mask_default_get() returns the expected default
 * bitmask for the active scheduler configuration, matches the mask read back
 * from a newly created thread, and is accepted by k_thread_cpu_mask_set().
 *
 * @see k_thread_cpu_mask_default_get()
 * @see k_thread_cpu_mask_get()
 * @see k_thread_cpu_mask_set()
 */
ZTEST(cpu_mask, test_cpu_mask_default_get)
{
	uint32_t expected = (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY) ||
			     IS_ENABLED(CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU))
				    ? cpu_mask_bit(0)
				    : expected_valid_cpu_mask();
	uint32_t def_mask = k_thread_cpu_mask_default_get();
	uint32_t thread_mask = 0U;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	k_tid_t tid;
	int ret;

	zassert_equal(def_mask, expected, "default mask 0x%x, expected 0x%x", def_mask, expected);

	tid = k_thread_create(&worker_threads[0], worker_stacks[0], STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL, prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_get(tid, &thread_mask);
	zassert_equal(ret, 0, "k_thread_cpu_mask_get failed: %d", ret);
	zassert_equal(thread_mask, def_mask, "new thread mask 0x%x != default mask 0x%x",
		      thread_mask, def_mask);

	ret = k_thread_cpu_mask_set(tid, def_mask);
	zassert_equal(ret, 0, "k_thread_cpu_mask_set(default) failed: %d", ret);

	k_thread_abort(tid);
}

/**
 * @brief Verify k_thread_cpu_mask_get() argument validation and live queries.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Passing NULL for thread or mask must return -EINVAL. Querying the currently
 * running thread must succeed and include the executing CPU.
 *
 * @see k_thread_cpu_mask_get()
 */
ZTEST(cpu_mask, test_cpu_mask_get_null_and_running)
{
	uint32_t mask = 0U;
	int ret;

	ret = k_thread_cpu_mask_get(NULL, &mask);
	zassert_equal(ret, -EINVAL, "NULL thread expected -EINVAL, got %d", ret);

	ret = k_thread_cpu_mask_get(k_current_get(), NULL);
	zassert_equal(ret, -EINVAL, "NULL mask expected -EINVAL, got %d", ret);

	ret = k_thread_cpu_mask_get(NULL, NULL);
	zassert_equal(ret, -EINVAL, "NULL args expected -EINVAL, got %d", ret);

	ret = k_thread_cpu_mask_get(k_current_get(), &mask);
	zassert_equal(ret, 0, "running thread get failed: %d", ret);
	zassert_not_equal(mask & cpu_mask_bit(curr_cpu()), 0U,
			  "running thread mask 0x%x missing current CPU %d", mask, curr_cpu());
	zassert_equal(mask & ~expected_valid_cpu_mask(), 0U,
		      "mask 0x%x has bits outside valid CPUs 0x%x", mask,
		      expected_valid_cpu_mask());
}

/**
 * @brief Verify k_thread_cpu_mask_set() rejects invalid arguments.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Verify that k_thread_cpu_mask_set() returns -EINVAL for NULL thread, zero
 * mask, and masks setting bits at or above arch_num_cpus(), leaving the
 * thread's mask unchanged.
 *
 * @see k_thread_cpu_mask_set()
 */
ZTEST(cpu_mask, test_cpu_mask_set_rejects_invalid)
{
	unsigned int ncpus = arch_num_cpus();
	int prio = k_thread_priority_get(k_current_get()) - 1;
	uint32_t before = 0U;
	uint32_t after = 0U;
	k_tid_t tid;
	int ret;

	ret = k_thread_cpu_mask_set(NULL, cpu_mask_bit(0));
	zassert_equal(ret, -EINVAL, "NULL thread expected -EINVAL, got %d", ret);

	tid = k_thread_create(&worker_threads[0], worker_stacks[0], STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL, prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_get(tid, &before);
	zassert_equal(ret, 0, "k_thread_cpu_mask_get failed: %d", ret);

	ret = k_thread_cpu_mask_set(tid, 0U);
	zassert_equal(ret, -EINVAL, "zero mask expected -EINVAL, got %d", ret);

	if (ncpus < 32U) {
		uint32_t oob_bit = UINT32_C(1) << ncpus;

		ret = k_thread_cpu_mask_set(tid, oob_bit);
		zassert_equal(ret, -EINVAL, "out-of-range mask 0x%x expected -EINVAL, got %d",
			      oob_bit, ret);

		ret = k_thread_cpu_mask_set(tid, cpu_mask_bit(0) | oob_bit);
		zassert_equal(ret, -EINVAL, "mixed out-of-range mask expected -EINVAL, got %d",
			      ret);
	}

	ret = k_thread_cpu_mask_get(tid, &after);
	zassert_equal(ret, 0, "k_thread_cpu_mask_get failed: %d", ret);
	zassert_equal(after, before, "mask changed after rejected calls: 0x%x -> 0x%x", before,
		      after);

	k_thread_abort(tid);
}

/**
 * @brief Verify k_thread_cpu_mask_set() rejects a running thread.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Calling k_thread_cpu_mask_set() on the currently executing thread must
 * return -EINVAL without altering its mask. Skipped under PIN_ONLY where
 * running-thread modification triggers an assertion.
 *
 * @see k_thread_cpu_mask_set()
 */
ZTEST(cpu_mask, test_cpu_mask_set_rejects_running_thread)
{
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	k_tid_t self = k_current_get();
	uint32_t before = 0U;
	uint32_t after = 0U;
	int ret;

	ret = k_thread_cpu_mask_get(self, &before);
	zassert_equal(ret, 0, "k_thread_cpu_mask_get failed: %d", ret);

	ret = k_thread_cpu_mask_set(self, cpu_mask_bit(0));
	zassert_equal(ret, -EINVAL, "set on running thread expected -EINVAL, got %d", ret);

	ret = k_thread_cpu_mask_get(self, &after);
	zassert_equal(ret, 0, "k_thread_cpu_mask_get failed: %d", ret);
	zassert_equal(after, before, "running thread mask changed: 0x%x -> 0x%x", before, after);
}

/**
 * @brief Verify k_thread_cpu_mask_set() pins a thread to each single CPU.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * For every available CPU, set a thread's mask to a single bit with
 * k_thread_cpu_mask_set(), confirm k_thread_cpu_mask_get() returns that bit,
 * and verify the thread executes on that CPU.
 *
 * @see k_thread_cpu_mask_set()
 * @see k_thread_cpu_mask_get()
 */
ZTEST(cpu_mask, test_cpu_mask_set_and_get_single_cpu)
{
	unsigned int ncpus = arch_num_cpus();
	int prio = k_thread_priority_get(k_current_get()) - 1;

	for (unsigned int cpu = 0U; cpu < ncpus; cpu++) {
		uint32_t target = cpu_mask_bit(cpu);
		uint32_t readback = 0U;
		k_tid_t tid;
		int ret;

		reset_state();

		tid = k_thread_create(&worker_threads[0], worker_stacks[0], STACK_SIZE, worker_fn,
				      INT_TO_POINTER(0), NULL, NULL, prio, 0, K_FOREVER);

		ret = k_thread_cpu_mask_set(tid, target);
		zassert_equal(ret, 0, "set CPU %u mask failed: %d", cpu, ret);

		ret = k_thread_cpu_mask_get(tid, &readback);
		zassert_equal(ret, 0, "get CPU %u mask failed: %d", cpu, ret);
		zassert_equal(readback, target, "readback 0x%x != target 0x%x", readback, target);

		k_thread_start(tid);

		ret = k_sem_take(&worker_sem, K_MSEC(2000));
		zassert_equal(ret, 0, "worker did not run on CPU %u", cpu);
		zassert_equal(worker_cpu[0], (int)cpu, "worker ran on CPU %d, expected %u",
			      worker_cpu[0], cpu);

		k_thread_join(tid, K_FOREVER);
	}
}

/**
 * @brief Verify read-modify-write and multi-CPU masks with set/get APIs.
 *
 * @ingroup kernel_cpu_mask_tests
 *
 * @details
 * Confirm that k_thread_cpu_mask_get() reports 0 after clear, round-trips a
 * non-contiguous mask (0x5) when at least 3 CPUs are available, and returns a
 * valid mask after k_thread_cpu_mask_enable_all() that can be modified
 * (clearing CPU 0) and passed to k_thread_cpu_mask_set(), restricting
 * execution to the remaining CPUs. Skipped under
 * CONFIG_SCHED_CPU_MASK_PIN_ONLY.
 *
 * @see k_thread_cpu_mask_set()
 * @see k_thread_cpu_mask_get()
 */
ZTEST(cpu_mask, test_cpu_mask_set_multi_cpu_and_rmw)
{
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		ztest_test_skip();
	}

	uint32_t valid_mask = expected_valid_cpu_mask();
	uint32_t mask = 0U;
	uint32_t target_mask;
	uint32_t readback = 0U;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	k_tid_t tid;
	int ret;

	reset_state();

	tid = k_thread_create(&worker_threads[0], worker_stacks[0], STACK_SIZE, worker_fn,
			      INT_TO_POINTER(0), NULL, NULL, prio, 0, K_FOREVER);

	ret = k_thread_cpu_mask_clear(tid);
	zassert_equal(ret, 0, "k_thread_cpu_mask_clear failed: %d", ret);

	ret = k_thread_cpu_mask_get(tid, &readback);
	zassert_equal(ret, 0, "k_thread_cpu_mask_get after clear failed: %d", ret);
	zassert_equal(readback, 0U, "cleared mask expected 0, got 0x%x", readback);

	if (arch_num_cpus() >= 3U) {
		uint32_t sparse_mask = cpu_mask_bit(0) | cpu_mask_bit(2);

		ret = k_thread_cpu_mask_set(tid, sparse_mask);
		zassert_equal(ret, 0, "k_thread_cpu_mask_set(0x%x) failed: %d", sparse_mask, ret);

		ret = k_thread_cpu_mask_get(tid, &readback);
		zassert_equal(ret, 0, "k_thread_cpu_mask_get after sparse set failed: %d", ret);
		zassert_equal(readback, sparse_mask, "readback 0x%x != sparse mask 0x%x", readback,
			      sparse_mask);
	}

	ret = k_thread_cpu_mask_enable_all(tid);
	zassert_equal(ret, 0, "k_thread_cpu_mask_enable_all failed: %d", ret);

	ret = k_thread_cpu_mask_get(tid, &mask);
	zassert_equal(ret, 0, "k_thread_cpu_mask_get after enable_all failed: %d", ret);
	zassert_equal(mask, valid_mask, "enable_all mask 0x%x != valid_mask 0x%x", mask,
		      valid_mask);

	/* Read-modify-write: exclude CPU 0 from the full mask */
	target_mask = mask & ~cpu_mask_bit(0);
	ret = k_thread_cpu_mask_set(tid, target_mask);
	zassert_equal(ret, 0, "k_thread_cpu_mask_set(0x%x) failed: %d", target_mask, ret);

	ret = k_thread_cpu_mask_get(tid, &readback);
	zassert_equal(ret, 0, "k_thread_cpu_mask_get after set failed: %d", ret);
	zassert_equal(readback, target_mask, "readback 0x%x != target 0x%x", readback, target_mask);

	k_thread_start(tid);

	ret = k_sem_take(&worker_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "worker did not run on mask 0x%x", target_mask);
	zassert_not_equal(worker_cpu[0], 0, "worker ran on excluded CPU 0");
	zassert_not_equal(target_mask & cpu_mask_bit(worker_cpu[0]), 0U,
			  "worker ran on CPU %d outside mask 0x%x", worker_cpu[0], target_mask);

	k_thread_join(tid, K_FOREVER);
}

ZTEST_SUITE(cpu_mask, NULL, NULL, NULL, NULL, NULL);
