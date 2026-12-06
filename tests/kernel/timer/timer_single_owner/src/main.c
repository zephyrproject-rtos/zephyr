/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#if CONFIG_MP_MAX_NUM_CPUS < 2
#error "Single-owner timer test requires at least two CPUs"
#endif

/**
 * @brief Single-owner SMP system timer tests
 * @defgroup kernel_timer_single_owner_tests Single-owner SMP system timer
 * @ingroup all_tests
 * @{
 * @}
 */

#define STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)
#if CONFIG_MP_MAX_NUM_CPUS > 8
#define MAX_WORKERS 8
#else
#define MAX_WORKERS CONFIG_MP_MAX_NUM_CPUS
#endif

/* Duration the secondary CPU keeps local interrupts masked. Long enough for
 * multiple 10 ms periodic timer expirations to fire on the boot CPU.
 */
#define SECONDARY_LOCK_US   100000U
#define PERIODIC_PERIOD_MS  10
#define MIN_EXPIRIES_LOCKED 3

/* Iterations per CPU for concurrent timer start/stop/sleep stress testing. */
#define STRESS_ITERS 80

static K_THREAD_STACK_ARRAY_DEFINE(worker_stacks, MAX_WORKERS, STACK_SIZE);
static struct k_thread worker_threads[MAX_WORKERS];
static struct k_timer worker_timers[MAX_WORKERS];

static atomic_t isr_on_boot_cpu;
static atomic_t isr_on_non_boot_cpu;
static atomic_t secondary_irq_locked;
static atomic_t expiries_while_locked;
static atomic_t stress_done;

static struct k_sem secondary_ready_sem;
static struct k_sem stress_start_sem;

static int current_cpu_id(void)
{
	unsigned int key = arch_irq_lock();
	int id = arch_curr_cpu()->id;

	arch_irq_unlock(key);
	return id;
}

static void owner_check_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	if (arch_curr_cpu()->id == 0) {
		(void)atomic_inc(&isr_on_boot_cpu);
		if (atomic_get(&secondary_irq_locked) != 0) {
			(void)atomic_inc(&expiries_while_locked);
		}
	} else {
		(void)atomic_inc(&isr_on_non_boot_cpu);
	}
}

static struct k_timer owner_timer;

static void timer_single_owner_before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_timer_init(&owner_timer, owner_check_expiry, NULL);
}

static void timer_single_owner_after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)k_timer_cleanup(&owner_timer);
}

static void secondary_blackout_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Arm timeouts from the secondary CPU first. Without
	 * CONFIG_TIMER_SINGLE_OWNER, these calls program this CPU's local
	 * comparator and migrate timer ownership away from CPU 0.
	 */
	for (int i = 0; i < 5; i++) {
		k_sleep(K_MSEC(5));
	}

	zassert_equal(current_cpu_id(), 1, "worker not running on CPU 1");

	/* Signal CPU 0 that we are about to mask local interrupts, then hold
	 * local interrupts off for SECONDARY_LOCK_US using arch_irq_lock()
	 * (not irq_lock(), which would acquire the global SMP lock).
	 */
	k_sem_give(&secondary_ready_sem);

	unsigned int key = arch_irq_lock();

	atomic_set(&secondary_irq_locked, 1);
	k_busy_wait(SECONDARY_LOCK_US);
	atomic_set(&secondary_irq_locked, 0);

	arch_irq_unlock(key);
}

/**
 * @brief Verify secondary CPU local IRQ masking causes no timeout blackout.
 *
 * @ingroup kernel_timer_single_owner_tests
 *
 * @details
 * Pin a worker to CPU 1, have it arm timeouts (which would migrate timer
 * ownership without CONFIG_TIMER_SINGLE_OWNER), and then mask local interrupts
 * on CPU 1 with arch_irq_lock() for 100 ms. Meanwhile a periodic 10 ms k_timer
 * runs and records both which CPU services its ISR and how many expirations
 * fire while CPU 1 has interrupts masked.
 *
 * @see CONFIG_TIMER_SINGLE_OWNER
 */
ZTEST(timer_single_owner, test_no_blackout_on_secondary_irq_lock)
{
	if (arch_num_cpus() < 2U) {
		ztest_test_skip();
	}

	int prio = k_thread_priority_get(k_current_get());
	k_tid_t tid;
	int ret;

	atomic_set(&isr_on_boot_cpu, 0);
	atomic_set(&isr_on_non_boot_cpu, 0);
	atomic_set(&secondary_irq_locked, 0);
	atomic_set(&expiries_while_locked, 0);
	k_sem_init(&secondary_ready_sem, 0, 1);

	tid = k_thread_create(&worker_threads[0], worker_stacks[0], STACK_SIZE,
			      secondary_blackout_worker, NULL, NULL, NULL, prio, 0, K_FOREVER);

	ret = k_thread_cpu_pin(tid, 1);
	zassert_equal(ret, 0, "k_thread_cpu_pin(1) failed: %d", ret);

	k_timer_start(&owner_timer, K_MSEC(PERIODIC_PERIOD_MS), K_MSEC(PERIODIC_PERIOD_MS));

	k_thread_start(tid);

	ret = k_sem_take(&secondary_ready_sem, K_MSEC(2000));
	zassert_equal(ret, 0, "secondary worker did not become ready");

	ret = k_thread_join(tid, K_MSEC(2000));
	zassert_equal(ret, 0, "secondary worker did not finish");

	k_timer_stop(&owner_timer);

	zassert_equal(atomic_get(&isr_on_non_boot_cpu), 0,
		      "timer ISR ran %ld times on non-boot CPU",
		      (long)atomic_get(&isr_on_non_boot_cpu));
	zassert_true(atomic_get(&isr_on_boot_cpu) > 0, "timer ISR never ran on boot CPU");
	zassert_true(atomic_get(&expiries_while_locked) >= MIN_EXPIRIES_LOCKED,
		     "expected >= %d timer expirations while CPU 1 masked IRQs, got %ld",
		     MIN_EXPIRIES_LOCKED, (long)atomic_get(&expiries_while_locked));
}

static void secondary_wakeup_worker(void *p1, void *p2, void *p3)
{
	int expected_cpu = POINTER_TO_INT(p1);
	struct k_timer *local_timer = &worker_timers[0];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_timer_init(local_timer, owner_check_expiry, NULL);

	zassert_equal(current_cpu_id(), expected_cpu, "worker ran on CPU %d, expected %d",
		      current_cpu_id(), expected_cpu);

	for (int i = 0; i < 5; i++) {
		int64_t before = k_uptime_get();

		k_timer_start(local_timer, K_MSEC(5), K_NO_WAIT);
		(void)k_timer_status_sync(local_timer);
		k_sleep(K_MSEC(5));

		zassert_true(k_uptime_get() >= before, "uptime went backwards on CPU %d",
			     expected_cpu);
		zassert_equal(current_cpu_id(), expected_cpu, "worker migrated off CPU %d",
			      expected_cpu);
	}

	(void)k_timer_cleanup(local_timer);
}

/**
 * @brief Verify timeouts armed on every secondary CPU expire on CPU 0 and wake callers.
 *
 * @ingroup kernel_timer_single_owner_tests
 *
 * @details
 * Pin a worker to each secondary CPU, arm one-shot k_timer and k_sleep
 * timeouts from that CPU, and verify that the worker wakes up via IPI while
 * every timer ISR executes exclusively on CPU 0.
 *
 * @see CONFIG_TIMER_SINGLE_OWNER
 */
ZTEST(timer_single_owner, test_secondary_cpu_timeouts_fire_on_boot_cpu)
{
	unsigned int ncpus = arch_num_cpus();

	if (ncpus < 2U) {
		ztest_test_skip();
	}

	int prio = k_thread_priority_get(k_current_get());

	atomic_set(&isr_on_boot_cpu, 0);
	atomic_set(&isr_on_non_boot_cpu, 0);

	for (unsigned int cpu = 1U; cpu < ncpus; cpu++) {
		k_tid_t tid;
		int ret;

		tid = k_thread_create(&worker_threads[0], worker_stacks[0], STACK_SIZE,
				      secondary_wakeup_worker, INT_TO_POINTER((int)cpu), NULL, NULL,
				      prio, 0, K_FOREVER);

		ret = k_thread_cpu_pin(tid, (int)cpu);
		zassert_equal(ret, 0, "k_thread_cpu_pin(%u) failed: %d", cpu, ret);

		k_thread_start(tid);

		ret = k_thread_join(tid, K_MSEC(3000));
		zassert_equal(ret, 0, "worker on CPU %u timed out", cpu);
	}

	zassert_equal(atomic_get(&isr_on_non_boot_cpu), 0,
		      "timer ISR ran %ld times on non-boot CPU",
		      (long)atomic_get(&isr_on_non_boot_cpu));
	zassert_true(atomic_get(&isr_on_boot_cpu) > 0, "expected timer ISRs on boot CPU");
}

static void stress_reprogram_worker(void *p1, void *p2, void *p3)
{
	int cpu = POINTER_TO_INT(p1);
	struct k_timer *local_timer = &worker_timers[cpu];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_timer_init(local_timer, owner_check_expiry, NULL);
	(void)k_sem_take(&stress_start_sem, K_FOREVER);

	for (int i = 0; i < STRESS_ITERS; i++) {
		k_timer_start(local_timer, K_TICKS(1 + ((i + cpu) % 3)), K_NO_WAIT);
		if ((i & 1) == 0) {
			k_timer_stop(local_timer);
		} else {
			k_sleep(K_TICKS(1));
		}
	}

	(void)k_timer_cleanup(local_timer);
	(void)atomic_inc(&stress_done);
}

/**
 * @brief Stress concurrent timer reprogramming across all CPUs.
 *
 * @ingroup kernel_timer_single_owner_tests
 *
 * @details
 * Run pinned workers across every CPU concurrently starting, stopping, and
 * expiring short timeouts to exercise serialized cross-CPU comparator writes
 * and locked ISR disarming (especially multi-word writes on 32-bit targets).
 *
 * @see CONFIG_TIMER_SINGLE_OWNER
 */
ZTEST(timer_single_owner, test_concurrent_reprogram_across_cpus)
{
	unsigned int ncpus = MIN(arch_num_cpus(), (unsigned int)MAX_WORKERS);

	if (ncpus < 2U) {
		ztest_test_skip();
	}

	int prio = k_thread_priority_get(k_current_get());
	k_tid_t tids[MAX_WORKERS];

	atomic_set(&isr_on_boot_cpu, 0);
	atomic_set(&isr_on_non_boot_cpu, 0);
	atomic_set(&stress_done, 0);
	k_sem_init(&stress_start_sem, 0, ncpus);

	for (unsigned int cpu = 0U; cpu < ncpus; cpu++) {
		int ret;

		tids[cpu] = k_thread_create(&worker_threads[cpu], worker_stacks[cpu], STACK_SIZE,
					    stress_reprogram_worker, INT_TO_POINTER((int)cpu), NULL,
					    NULL, prio, 0, K_FOREVER);

		ret = k_thread_cpu_pin(tids[cpu], (int)cpu);
		zassert_equal(ret, 0, "k_thread_cpu_pin(%u) failed: %d", cpu, ret);

		k_thread_start(tids[cpu]);
	}

	for (unsigned int cpu = 0U; cpu < ncpus; cpu++) {
		k_sem_give(&stress_start_sem);
	}

	for (unsigned int cpu = 0U; cpu < ncpus; cpu++) {
		int ret = k_thread_join(tids[cpu], K_MSEC(5000));

		zassert_equal(ret, 0, "stress worker on CPU %u timed out", cpu);
	}

	zassert_equal(atomic_get(&stress_done), (atomic_val_t)ncpus,
		      "not all stress workers completed");
	zassert_equal(atomic_get(&isr_on_non_boot_cpu), 0,
		      "timer ISR ran %ld times on non-boot CPU",
		      (long)atomic_get(&isr_on_non_boot_cpu));
}

ZTEST_SUITE(timer_single_owner, NULL, NULL, timer_single_owner_before, timer_single_owner_after,
	    NULL);
