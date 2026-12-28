/*
 * Copyright (c) 2024 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/tc_util.h>
#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <ksched.h>
#include <ipi.h>
#include <run_q.h>

#define STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)

#define NUM_THREADS (CONFIG_MP_MAX_NUM_CPUS - 1)

#define DELAY_FOR_IPIS 200
#define IPI_PRE_DRAIN_US 20000
#define IPI_POST_SETTLE_US 2000
#define WAIT_FOR_IPIS_US 100000
#define WAIT_FOR_THREAD_PENDING_US 100000

#define CPU_UNSET (-1)

static struct k_thread thread[NUM_THREADS];
static struct k_thread alt_thread;

static bool alt_thread_created;

static K_THREAD_STACK_ARRAY_DEFINE(stack, NUM_THREADS, STACK_SIZE);
static K_THREAD_STACK_DEFINE(alt_stack, STACK_SIZE);

static uint32_t ipi_count[CONFIG_MP_MAX_NUM_CPUS];
static struct k_spinlock ipilock;
static atomic_t busy_started;
static volatile bool alt_thread_done;
static atomic_t alt_cpu;

static atomic_t metairq_trigger;
static atomic_t metairq_initial_cpu;
static atomic_t metairq_cpu;
static atomic_t metairq_resumed_cpu;

static K_SEM_DEFINE(sem, 0, 1);
static K_SEM_DEFINE(metairq_sem, 0, 1);

void z_trace_sched_ipi(void)
{
	k_spinlock_key_t  key;

	key = k_spin_lock(&ipilock);
	ipi_count[_current_cpu->id]++;
	k_spin_unlock(&ipilock, key);
}

static void clear_ipi_counts(void)
{
	k_spinlock_key_t  key;

	key = k_spin_lock(&ipilock);
	memset(ipi_count, 0, sizeof(ipi_count));
	k_spin_unlock(&ipilock, key);
}

static void get_ipi_counts(uint32_t *set, size_t n_elem)
{
	k_spinlock_key_t  key;

	key = k_spin_lock(&ipilock);
	memcpy(set, ipi_count, n_elem * sizeof(*set));
	k_spin_unlock(&ipilock, key);
}

static uint32_t get_ipi_cpu_mask(void)
{
	uint32_t set[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t mask = 0U;

	get_ipi_counts(set, ARRAY_SIZE(set));
	for (unsigned int i = 0; i < ARRAY_SIZE(set); i++) {
		if (set[i] != 0U) {
			mask |= BIT(i);
		}
	}

	return mask;
}

static bool ipi_counts_seen(uint32_t *set, size_t n_elem, uint32_t expected_mask)
{
	unsigned int i;

	get_ipi_counts(set, n_elem);

	for (i = 0; i < n_elem; i++) {
		if (((expected_mask & BIT(i)) != 0U) && (set[i] == 0U)) {
			return false;
		}
	}

	return true;
}

static bool wait_for_ipis(uint32_t *set, size_t n_elem, uint32_t expected_mask)
{
	return WAIT_FOR(ipi_counts_seen(set, n_elem, expected_mask),
			WAIT_FOR_IPIS_US, k_busy_wait(10));
}

static void busy_thread_entry(void *p1, void *p2, void *p3)
{
	int  key;
	uint32_t id;

	key = arch_irq_lock();
	id = _current_cpu->id;
	arch_irq_unlock(key);

	atomic_or(&busy_started, BIT(id));

	while (1) {
	}
}

static bool wait_until_busy_threads_ready(uint32_t id)
{
	uint32_t  all;
	uint32_t  value;
	unsigned int i;

	all = IPI_ALL_CPUS_MASK ^ BIT(id);
	for (i = 0; i < 10; i++) {
		k_busy_wait(1000);

		value = (uint32_t)atomic_get(&busy_started);
		if (value == all) {
			break;
		}
	}

	return (i < 10);
}

static void pending_thread_entry(void *p1, void *p2, void *p3)
{
	int  key;

	k_sem_take(&sem, K_FOREVER);

	key = arch_irq_lock();
	atomic_set(&alt_cpu, (atomic_val_t)_current_cpu->id);
	arch_irq_unlock(key);

	while (!alt_thread_done) {
		key = arch_irq_lock();
		arch_spin_relax();
		arch_irq_unlock(key);
	}
}

static void metairq_thread_entry(void *p1, void *p2, void *p3)
{
	uint32_t id;
	int key;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_take(&metairq_sem, K_FOREVER);

	key = arch_irq_lock();
	id = _current_cpu->id;
	arch_irq_unlock(key);
	atomic_set(&metairq_cpu, (atomic_val_t)id);

	while (atomic_get(&metairq_resumed_cpu) == CPU_UNSET) {
		key = arch_irq_lock();
		arch_spin_relax();
		arch_irq_unlock(key);
	}
}

static void metairq_waker_entry(void *p1, void *p2, void *p3)
{
	uint32_t id;
	int key;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	key = arch_irq_lock();
	id = _current_cpu->id;
	arch_irq_unlock(key);
	atomic_set(&metairq_initial_cpu, (atomic_val_t)id);

	while (atomic_get(&metairq_trigger) == 0) {
		key = arch_irq_lock();
		arch_spin_relax();
		arch_irq_unlock(key);
	}

	k_sem_give(&metairq_sem);

	key = arch_irq_lock();
	id = _current_cpu->id;
	arch_irq_unlock(key);
	atomic_set(&metairq_resumed_cpu, (atomic_val_t)id);
}

static void alt_thread_create(int priority, const char *desc)
{
	k_thread_create(&alt_thread, alt_stack, STACK_SIZE,
			pending_thread_entry, NULL, NULL, NULL,
			priority, 0, K_NO_WAIT);
	alt_thread_created = true;

	/* Verify alt_thread is pending */

	zassert_true(WAIT_FOR(z_is_thread_pending(&alt_thread),
			      WAIT_FOR_THREAD_PENDING_US, k_msleep(1)),
		     "%s priority thread has not pended.\n", desc);
}

uint32_t busy_threads_create(int priority)
{
	unsigned int  i;
	uint32_t      id;
	int           key;

	atomic_clear(&busy_started);

	for (i = 0; i < NUM_THREADS; i++) {
		k_thread_create(&thread[i], stack[i], STACK_SIZE,
				busy_thread_entry, NULL, NULL, NULL,
				priority, 0, K_NO_WAIT);
	}

	/* Align to tick boundary to minimize probability of timer ISRs */

	k_sleep(K_TICKS(1));
	key = arch_irq_lock();
	id = _current_cpu->id;
	arch_irq_unlock(key);

	/*
	 * Spin until all busy threads are ready. It is assumed that as this
	 * thread and the busy threads are cooperative that they will not be
	 * rescheduled to execute on a different CPU.
	 */

	zassert_true(wait_until_busy_threads_ready(id),
		     "1 or more 'busy threads' not ready.\n");

	return id;
}

void busy_threads_priority_set(int priority, int delta)
{
	unsigned int  i;

	for (i = 0; i < NUM_THREADS; i++) {
		k_thread_priority_set(&thread[i], priority);
		priority += delta;
	}
}

/**
 * @brief Verify that arch_sched_broadcast_ipi() reaches every other CPU.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * A broadcast scheduler IPI must be delivered to all CPUs except the one that
 * issued it. Every CPU is kept busy by a cooperative thread so none of them is
 * idle, and the z_trace_sched_ipi() hook counts the IPIs each CPU receives.
 *
 * Test steps:
 * - Create one busy cooperative thread per other CPU and wait until all of
 *   them are running.
 * - Clear the per-CPU IPI counts.
 * - Call arch_sched_broadcast_ipi().
 * - Wait until the expected CPUs report an IPI, then read all counts.
 *
 * Expected result:
 * - Every CPU other than the issuing one received exactly one IPI, and the
 *   issuing CPU received none.
 *
 * @see arch_sched_broadcast_ipi()
 */
ZTEST(ipi, test_ipi_broadcast_reaches_all_cpus)
{
	uint32_t  set[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t  id;
	int priority;
	unsigned int j;

	priority = k_thread_priority_get(k_current_get());

	id = busy_threads_create(priority - 1);

	/* Broadcast the IPI. All other CPUs ought to receive and process it */

	clear_ipi_counts();
	arch_sched_broadcast_ipi();
	zassert_true(wait_for_ipis(set, CONFIG_MP_MAX_NUM_CPUS,
				  IPI_ALL_CPUS_MASK ^ BIT(id)),
		     "Timed out waiting for broadcast IPIs.\n");

	for (j = 0; j < CONFIG_MP_MAX_NUM_CPUS; j++) {
		if (id == j) {
			zassert_true(set[j] == 0,
				     "Broadcast-Expected 0, got %u\n",
				     set[j]);
		} else {
			zassert_true(set[j] == 1,
				     "Broadcast-Expected 1, got %u\n",
				     set[j]);
		}
	}
}

/* __DOXYGEN__ is predefined in the traceability build so the
 * requirement-annotated test below stays visible to Doxygen.
 */
#if defined(CONFIG_ARCH_HAS_DIRECTED_IPIS) || defined(__DOXYGEN__)
/**
 * @brief Verify that arch_sched_directed_ipi() reaches only the targeted CPU.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * On architectures with directed IPIs, an IPI sent to a single CPU mask must
 * be delivered to that CPU alone; no other CPU may take the interrupt. Each
 * CPU is targeted in turn while all of them are kept busy, and the
 * z_trace_sched_ipi() hook counts the IPIs each CPU receives.
 *
 * Test steps:
 * - Create one busy cooperative thread per other CPU and wait until all of
 *   them are running.
 * - For each CPU other than the current one: clear the IPI counts, call
 *   arch_sched_directed_ipi() with only that CPU's bit set, and wait for the
 *   IPI to be observed.
 * - Read the per-CPU counts after each directed IPI.
 *
 * Expected result:
 * - Only the targeted CPU received an IPI in each iteration; every other CPU
 *   count stayed at zero.
 *
 * @see arch_sched_directed_ipi()
 */
ZTEST(ipi, test_ipi_directed_reaches_target_cpu)
{
	uint32_t  set[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t  id;
	int priority;
	unsigned int j;

	priority = k_thread_priority_get(k_current_get());

	id = busy_threads_create(priority - 1);

	/*
	 * Send an IPI to each CPU, one at a time. Verify that only the
	 * targeted CPU received the IPI.
	 */
	for (unsigned int i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if (i == id) {
			continue;
		}

		clear_ipi_counts();
		arch_sched_directed_ipi(BIT(i));
		zassert_true(wait_for_ipis(set, CONFIG_MP_MAX_NUM_CPUS,
					  BIT(i)),
			     "Timed out waiting for directed IPI.\n");

		for (j = 0; j < CONFIG_MP_MAX_NUM_CPUS; j++) {
			if (i == j) {
				zassert_true(set[j] == 1,
					     "Direct-Expected 1, got %u\n",
					     set[j]);
			} else {
				zassert_true(set[j] == 0,
					     "Direct-Expected 0, got %u\n",
					     set[j]);
			}
		}
	}
}
#endif

/**
 * @brief Verify that waking a thread for an idle CPU signals that CPU only.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * With CONFIG_IPI_OPTIMIZE_IDLE, a thread that cannot preempt any executing
 * thread still has somewhere to run when a CPU is idle. The scheduler then
 * reserves one idle CPU for the thread and signals that CPU alone instead of
 * broadcasting. The woken thread records the CPU it runs on, and the
 * z_trace_sched_ipi() hook records which CPUs took an IPI.
 *
 * Test steps:
 * - Create a thread of lower priority than the test thread and wait until it
 *   pends on a semaphore, leaving every other CPU idle.
 * - Let pending IPIs drain, then clear the per-CPU IPI counts.
 * - Give the semaphore and wait until the woken thread reports its CPU.
 * - Let the IPI receivers enter their handlers, then read the set of CPUs
 *   that received an IPI.
 *
 * Expected result:
 * - The woken thread ran on a CPU other than the current one, and exactly one
 *   CPU other than the current one received an IPI.
 *
 * @see k_sem_give()
 */
ZTEST(ipi, test_ipi_idle_cpu_wake_sends_one)
{
	uint32_t id;
	uint32_t ipi_mask;
	int key;
	int priority = k_thread_priority_get(k_current_get());

	if (!IS_ENABLED(CONFIG_IPI_OPTIMIZE_IDLE)) {
		ztest_test_skip();
	}

	atomic_set(&alt_cpu, CPU_UNSET);
	alt_thread_create(priority + 1, "Idle");

	key = arch_irq_lock();
	id = _current_cpu->id;
	arch_irq_unlock(key);

	k_busy_wait(IPI_PRE_DRAIN_US);
	clear_ipi_counts();
	k_sem_give(&sem);
	bool started = WAIT_FOR(atomic_get(&alt_cpu) != CPU_UNSET,
				WAIT_FOR_IPIS_US, k_busy_wait(10));

	zassert_true(started, "Timed out waiting for idle target thread.\n");
	zassert_not_equal((uint32_t)atomic_get(&alt_cpu), id,
			  "Idle target thread ran on current CPU%u", id);
	/* Give all IPI receivers time to enter their handlers.
	 * Count receiver CPUs rather than individual IPI occurrences.
	 */
	k_busy_wait(IPI_POST_SETTLE_US);
	ipi_mask = get_ipi_cpu_mask();
	zassert_equal(POPCOUNT(ipi_mask & ~BIT(id)), 1U,
		      "Expected one remote IPI recipient, got mask 0x%x", ipi_mask);
	alt_thread_done = true;
}

/**
 * @brief Verify that idle CPU reservations are unique and can be rebound.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * ipi_mask_create() reserves one idle CPU for a runnable thread and returns
 * the mask of CPUs to signal. Two threads must never be given the same CPU, a
 * thread that already holds a reservation must not be given another, and a
 * reservation handed over to a different thread must not request a new IPI.
 * This is a unit test of the reservation bookkeeping: the two threads are
 * queued by hand under the scheduler lock so the masks can be inspected
 * before any IPI is flagged, and the queue state is restored before the lock
 * is released. With at least four CPUs, three remote idle CPUs leave one
 * spare that would expose a duplicate reservation.
 *
 * Test steps:
 * - Create two threads of lower priority than the test thread, started
 *   K_FOREVER so neither runs.
 * - Under the scheduler lock, mark both threads runnable and queue them.
 * - Call ipi_mask_create() for the first thread, for the second thread and
 *   for the second thread again.
 * - Release the first thread's reservation with ipi_idle_thread_unreserve(),
 *   rebind the second thread's reservation to the first thread with
 *   ipi_idle_thread_rebind() and call ipi_mask_create() for the first thread
 *   once more.
 * - Release the reservation, dequeue both threads and restore their sleeping
 *   state before unlocking.
 *
 * Expected result:
 * - The first two masks each name exactly one CPU and the two CPUs differ.
 * - The repeated call for the second thread returns an empty mask.
 * - The rebind succeeds and the following call for the first thread returns
 *   an empty mask.
 *
 * @see ipi_mask_create()
 * @see ipi_idle_thread_unreserve()
 * @see ipi_idle_thread_rebind()
 */
ZTEST(ipi, test_ipi_idle_reservation_unique_and_rebound)
{
	struct k_thread *t1 = &thread[0];
	struct k_thread *t2 = &alt_thread;
	atomic_val_t first_mask;
	atomic_val_t second_mask;
	atomic_val_t duplicate_mask;
	atomic_val_t rebound_mask;
	bool rebound;
	int priority = k_thread_priority_get(k_current_get());

	/* PM may intentionally make otherwise idle CPUs ineligible. */
	if (!IS_ENABLED(CONFIG_IPI_OPTIMIZE_IDLE) ||
	    IS_ENABLED(CONFIG_PM) ||
	    arch_num_cpus() < 4 ||
	    !IS_ENABLED(CONFIG_ARCH_HAS_DIRECTED_IPIS)) {
		ztest_test_skip();
	}

	k_thread_create(t1, stack[0], STACK_SIZE,
			pending_thread_entry, NULL, NULL, NULL,
			priority + 1, 0, K_FOREVER);
	k_thread_create(t2, alt_stack, STACK_SIZE,
			pending_thread_entry, NULL, NULL, NULL,
			priority + 1, 0, K_FOREVER);
	alt_thread_created = true;

	k_spinlock_key_t sched_key = k_spin_lock(&_sched_spinlock);

	/* This is a unit test of ipi_mask_create(), which requires its thread to
	 * be runnable and queued. z_sched_ready_locked() cannot be used here: it
	 * calls ipi_mask_create() itself and flags a pending IPI before the test
	 * can inspect the returned mask. Establish only the same relevant
	 * preconditions as ready_thread(), then restore them before unlocking.
	 * With three remote idle CPUs, one stays spare to expose a duplicate
	 * reservation for t2.
	 */
	z_mark_thread_as_not_sleeping(t1);
	queue_thread(t1);
	z_mark_thread_as_not_sleeping(t2);
	queue_thread(t2);

	first_mask = ipi_mask_create(t1);
	second_mask = ipi_mask_create(t2);
	duplicate_mask = ipi_mask_create(t2);
	ipi_idle_thread_unreserve(t1);
	rebound = ipi_idle_thread_rebind(t2, t1);
	rebound_mask = ipi_mask_create(t1);
	ipi_idle_thread_unreserve(t1);

	dequeue_thread(t1);
	z_mark_thread_as_sleeping(t1);
	dequeue_thread(t2);
	z_mark_thread_as_sleeping(t2);
	k_spin_unlock(&_sched_spinlock, sched_key);

	zassert_not_equal(first_mask, 0, "First thread was not reserved");
	zassert_not_equal(second_mask, 0, "Second thread was not reserved");
	zassert_equal(first_mask & (first_mask - 1), 0,
		      "First reservation mask 0x%lx was not single-CPU",
		      (long)first_mask);
	zassert_equal(second_mask & (second_mask - 1), 0,
		      "Second reservation mask 0x%lx was not single-CPU",
		      (long)second_mask);
	zassert_equal(first_mask & second_mask, 0,
		      "Threads shared reservation mask 0x%lx",
		      (long)(first_mask & second_mask));
	zassert_equal(duplicate_mask, 0,
		      "Reserved thread was duplicated on CPU mask 0x%lx",
		      (long)duplicate_mask);
	zassert_true(rebound, "Reservation was not rebound");
	zassert_equal(rebound_mask, 0,
		      "Rebound thread requested IPI mask 0x%lx", (long)rebound_mask);
}

/**
 * @brief Verify that a thread displaced by a MetaIRQ resumes on an idle CPU.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * A MetaIRQ thread preempts the thread that wakes it on that thread's own
 * CPU. With CONFIG_IPI_OPTIMIZE_IDLE and directed IPIs, the displaced waker
 * is still runnable and should be handed to one idle CPU with a single
 * directed IPI rather than a broadcast. Three CPUs are needed: one for the
 * test thread, one where the waker runs and is preempted, and one idle CPU
 * to take the displaced waker.
 *
 * Test steps:
 * - Create a MetaIRQ priority thread and wait until it pends on a semaphore.
 * - Let pending IPIs drain and clear the per-CPU IPI counts.
 * - Create a waker thread of lower priority than the test thread, wait until
 *   it reports the CPU it started on and until that setup IPI has been seen.
 * - Clear the IPI counts again and release the waker, which gives the
 *   semaphore and records the CPU it resumes on.
 * - Wait until the MetaIRQ thread and the resumed waker have both reported
 *   their CPUs, then read the set of CPUs that received an IPI.
 *
 * Expected result:
 * - The MetaIRQ thread ran on the CPU where the waker started.
 * - The waker resumed on a different CPU.
 * - Exactly one CPU other than the MetaIRQ's received an IPI.
 *
 * @see k_sem_give()
 * @see K_HIGHEST_THREAD_PRIO
 */
ZTEST(ipi, test_ipi_metairq_displaced_wake_sends_one)
{
	uint32_t id;
	uint32_t initial_cpu;
	uint32_t ipi_mask;
	bool setup_ipi_seen;
	int key;
	int priority = k_thread_priority_get(k_current_get());

	if (!IS_ENABLED(CONFIG_IPI_OPTIMIZE_IDLE) ||
	    CONFIG_NUM_METAIRQ_PRIORITIES == 0 ||
	    CONFIG_MP_MAX_NUM_CPUS < 3 ||
	    !IS_ENABLED(CONFIG_ARCH_HAS_DIRECTED_IPIS)) {
		ztest_test_skip();
	}

	atomic_clear(&metairq_trigger);
	atomic_set(&metairq_initial_cpu, CPU_UNSET);
	atomic_set(&metairq_cpu, CPU_UNSET);
	atomic_set(&metairq_resumed_cpu, CPU_UNSET);
	k_sem_reset(&metairq_sem);

	k_thread_create(&alt_thread, alt_stack, STACK_SIZE,
			metairq_thread_entry, NULL, NULL, NULL,
			K_HIGHEST_THREAD_PRIO, 0, K_FOREVER);
	alt_thread_created = true;
	k_thread_start(&alt_thread);
	zassert_true(WAIT_FOR(z_is_thread_pending(&alt_thread),
			      WAIT_FOR_THREAD_PENDING_US, k_busy_wait(10)),
		     "MetaIRQ thread did not pend");

	key = arch_irq_lock();
	id = _current_cpu->id;
	arch_irq_unlock(key);

	k_busy_wait(IPI_PRE_DRAIN_US);
	clear_ipi_counts();

	k_thread_create(&thread[0], stack[0], STACK_SIZE,
			metairq_waker_entry, NULL, NULL, NULL,
			priority + 1, 0, K_NO_WAIT);
	zassert_true(WAIT_FOR(atomic_get(&metairq_initial_cpu) != CPU_UNSET,
			      WAIT_FOR_THREAD_PENDING_US, k_busy_wait(10)),
		     "MetaIRQ waker did not start");

	initial_cpu = (uint32_t)atomic_get(&metairq_initial_cpu);
	setup_ipi_seen = WAIT_FOR((get_ipi_cpu_mask() & ~BIT(id)) != 0U,
				  WAIT_FOR_IPIS_US, k_busy_wait(10));
	zassert_true(setup_ipi_seen, "Timed out waiting for waker setup IPI");

	k_busy_wait(IPI_POST_SETTLE_US);
	clear_ipi_counts();
	atomic_set(&metairq_trigger, 1);

	zassert_true(WAIT_FOR(atomic_get(&metairq_cpu) != CPU_UNSET,
			      WAIT_FOR_IPIS_US, k_busy_wait(10)),
		     "MetaIRQ thread did not run");
	zassert_true(WAIT_FOR(atomic_get(&metairq_resumed_cpu) != CPU_UNSET,
			      WAIT_FOR_IPIS_US, k_busy_wait(10)),
		     "Displaced waker did not resume");

	zassert_equal((uint32_t)atomic_get(&metairq_cpu), initial_cpu,
		      "MetaIRQ did not stay on CPU%u", initial_cpu);
	zassert_not_equal((uint32_t)atomic_get(&metairq_resumed_cpu), initial_cpu,
			  "Displaced waker stayed on CPU%u", initial_cpu);
	/* The MetaIRQ runs locally; exactly one other CPU should be notified to
	 * pick up the displaced thread. Count receiver CPUs rather than IPIs.
	 */
	k_busy_wait(IPI_POST_SETTLE_US);
	ipi_mask = get_ipi_cpu_mask();
	zassert_equal(POPCOUNT(ipi_mask & ~BIT(initial_cpu)), 1U,
		      "Expected one remote IPI recipient, got mask 0x%x", ipi_mask);
}

/**
 * @brief Verify that waking a low priority thread sends no IPIs.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * With IPI optimization enabled, the scheduler only signals a CPU when the
 * newly ready thread could actually preempt what that CPU is running. A thread
 * whose priority is lower than every currently executing thread cannot preempt
 * anything, so waking it must not generate any IPI at all.
 *
 * Test steps:
 * - Create a low priority thread and wait until it pends on a semaphore.
 * - Create busy threads on all other CPUs, then lower their priority above the
 *   pending thread's.
 * - Clear the per-CPU IPI counts and give the semaphore to wake the low
 *   priority thread.
 * - Busy-wait for any IPIs to be processed, then read all counts.
 *
 * Expected result:
 * - The woken thread becomes ready and no CPU received an IPI.
 *
 * @see k_sem_give()
 * @see z_is_thread_ready()
 */
ZTEST(ipi, test_ipi_low_thread_wake_sends_none)
{
	uint32_t  set[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t  id;
	int priority;
	unsigned int i;

	if (!IS_ENABLED(CONFIG_IPI_OPTIMIZE)) {
		ztest_test_skip();
	}

	priority = k_thread_priority_get(k_current_get());
	atomic_clear(&busy_started);

	alt_thread_create(5, "Low");

	id = busy_threads_create(priority - 1);

	/*
	 * Lower the priority of the busy threads now that we know that they
	 * have started. As this is expected to generate IPIs, busy wait for
	 * some small amount of time to give them time to be processed.
	 */

	busy_threads_priority_set(0, 0);
	k_busy_wait(DELAY_FOR_IPIS);

	/*
	 * Low priority thread is pended. Current thread is cooperative.
	 * Other CPUs are executing preemptible threads @ priority 0.
	 */

	clear_ipi_counts();
	k_sem_give(&sem);
	k_busy_wait(DELAY_FOR_IPIS);
	get_ipi_counts(set, CONFIG_MP_MAX_NUM_CPUS);

	zassert_true(z_is_thread_ready(&alt_thread),
		     "Low priority thread is not ready.\n");

	alt_thread_done = true;

	for (i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		zassert_true(set[i] == 0,
			     "CPU %u unexpectedly received IPI.\n", i);
	}
}

/**
 * @brief Verify that waking a high priority thread sends the expected IPIs.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * The counterpart of the low priority case: a thread that outranks every
 * executing thread must preempt one of them, so the scheduler has to signal
 * the other CPUs. The current CPU is running a cooperative thread and must
 * never signal itself.
 *
 * Test steps:
 * - Create a high priority thread and wait until it pends on a semaphore.
 * - Create busy threads on all other CPUs, then lower their priorities.
 * - Clear the per-CPU IPI counts and give the semaphore to wake the high
 *   priority thread.
 * - Wait for the IPIs to be observed and read all counts.
 *
 * Expected result:
 * - The woken thread becomes ready, every other CPU received exactly one IPI,
 *   and the current CPU received none.
 *
 * @see k_sem_give()
 * @see z_is_thread_ready()
 */
ZTEST(ipi, test_ipi_high_thread_wake_sends_all)
{
	uint32_t  set[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t  id;
	int priority;
	unsigned int i;

	priority = k_thread_priority_get(k_current_get());
	atomic_clear(&busy_started);

	alt_thread_create(priority - 1 - NUM_THREADS, "High");

	id = busy_threads_create(priority - 1);

	/*
	 * Lower the priority of the busy threads now that we know that they
	 * have started and are busy waiting. As this is expected to generate
	 * IPIs, busy wait for some small amount of time to give them time to
	 * be processed.
	 */

	busy_threads_priority_set(0, 1);
	k_busy_wait(DELAY_FOR_IPIS);

	/*
	 * High priority thread is pended. Current thread is cooperative.
	 * Other CPUs are executing preemptible threads.
	 */

	clear_ipi_counts();
	k_sem_give(&sem);
	zassert_true(wait_for_ipis(set, CONFIG_MP_MAX_NUM_CPUS,
				  IPI_ALL_CPUS_MASK ^ BIT(id)),
		     "Timed out waiting for wake IPIs.\n");

	zassert_true(z_is_thread_ready(&alt_thread),
		     "High priority thread is not ready.\n");

	alt_thread_done = true;

	for (i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if (i == id) {
			continue;
		}

		zassert_true(set[i] == 1, "CPU%u got %u IPIs", i, set[i]);
	}

	zassert_true(set[id] == 0, "Current CPU got %u IPI(s).\n", set[id]);
}

/**
 * @brief Verify that lowering an executing thread's priority sends an IPI.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * Lowering the priority of a thread that is currently executing on another CPU
 * may make a ready thread eligible to preempt it, so that CPU must be told to
 * reschedule. Where directed IPIs are available only the CPU running the
 * demoted thread is signalled; otherwise the IPI is broadcast to every CPU but
 * the current one. The expected mask is built accordingly, so the test asserts
 * on exactly the CPUs that should have been signalled.
 *
 * Test steps:
 * - Create busy threads on all other CPUs and wait until they run.
 * - Compute the expected IPI mask: the CPU executing the target thread when
 *   directed IPIs are supported, otherwise all CPUs but the current one.
 * - Clear the per-CPU IPI counts and call k_thread_priority_set() to lower the
 *   target thread's priority.
 * - Wait for the expected IPIs and read all counts.
 *
 * Expected result:
 * - Exactly the CPUs in the expected mask received one IPI each, and the
 *   current CPU received none.
 *
 * @see k_thread_priority_set()
 */
ZTEST(ipi, test_ipi_priority_set_lower_sends)
{
	uint32_t  set[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t  id;
	uint32_t  expected_mask;
	int priority;
	unsigned int i;

	priority = k_thread_priority_get(k_current_get());

	id = busy_threads_create(priority - 1);
	expected_mask = IPI_ALL_CPUS_MASK ^ BIT(id);

#ifdef CONFIG_ARCH_HAS_DIRECTED_IPIS
	expected_mask = 0U;
	for (i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if ((i != id) && (_kernel.cpus[i].current == &thread[0])) {
			expected_mask = BIT(i);
			break;
		}
	}
	zassert_true(expected_mask != 0U,
		     "thread[0] is not executing on another CPU\n");
#endif

	clear_ipi_counts();
	k_thread_priority_set(&thread[0], priority);
	zassert_true(wait_for_ipis(set, CONFIG_MP_MAX_NUM_CPUS, expected_mask),
		     "Timed out waiting for priority change IPIs.\n");

	for (i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if (i == id) {
			continue;
		}

#ifdef CONFIG_ARCH_HAS_DIRECTED_IPIS
		if ((expected_mask & BIT(i)) != 0U) {
			zassert_true(set[i] == 1, "CPU%u got %u IPIs.\n",
				     i, set[i]);
		} else {
			zassert_true(set[i] == 0, "CPU%u got %u IPI(s).\n",
				     i, set[i]);
		}
#else
		zassert_true(set[i] == 1, "CPU%u got %u IPIs", i, set[i]);
#endif
	}

	zassert_true(set[id] == 0, "Current CPU got %u IPI(s).\n", set[id]);
}

static atomic_t halt_isr_done;
static atomic_t halt_isr_cpu;
static atomic_t halt_target_cpu;

static void remote_halt_timer_cb(struct k_timer *timer)
{
	unsigned int isr_cpu = _current_cpu->id;
	unsigned int target_cpu = CONFIG_MP_MAX_NUM_CPUS;
	unsigned int target_idx = NUM_THREADS;

	ARG_UNUSED(timer);

	for (unsigned int i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if (i == isr_cpu) {
			continue;
		}
		for (unsigned int t = 0; t < NUM_THREADS; t++) {
			if (_kernel.cpus[i].current == &thread[t]) {
				target_cpu = i;
				target_idx = t;
				break;
			}
		}
		if (target_idx < NUM_THREADS) {
			break;
		}
	}

	if (target_idx < NUM_THREADS) {
		atomic_set(&halt_isr_cpu, (atomic_val_t)isr_cpu);
		atomic_set(&halt_target_cpu, (atomic_val_t)target_cpu);
		clear_ipi_counts();
		k_thread_abort(&thread[target_idx]);
	}

	atomic_set(&halt_isr_done, 1);
}

/**
 * @brief Verify that halting a remote executing thread directs its IPI.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * Aborting a thread currently executing on another CPU from ISR context
 * invokes z_smp_halt_remote() without putting the caller on a wait queue
 * (avoiding an unrelated thread wakeup broadcast when CONFIG_IPI_OPTIMIZE
 * is disabled). Where directed IPIs are supported, only the CPU executing
 * that thread should be interrupted.
 *
 * @see k_thread_abort()
 */
ZTEST(ipi, test_ipi_remote_halt_sends)
{
	static struct k_timer halt_timer;
	uint32_t set[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t isr_cpu;
	uint32_t target_cpu;
	uint32_t expected_mask;
	int priority;
	unsigned int i;

	priority = k_thread_priority_get(k_current_get());

	(void)busy_threads_create(priority - 1);

	atomic_set(&halt_isr_done, 0);
	atomic_set(&halt_isr_cpu, CPU_UNSET);
	atomic_set(&halt_target_cpu, CPU_UNSET);

	k_timer_init(&halt_timer, remote_halt_timer_cb, NULL);
	k_timer_start(&halt_timer, K_TICKS(1), K_NO_WAIT);

	zassert_true(WAIT_FOR(atomic_get(&halt_isr_done) != 0,
			      WAIT_FOR_IPIS_US, k_busy_wait(10)),
		     "Timed out waiting for remote halt ISR.\n");

	isr_cpu = (uint32_t)atomic_get(&halt_isr_cpu);
	target_cpu = (uint32_t)atomic_get(&halt_target_cpu);
	zassert_true(target_cpu < CONFIG_MP_MAX_NUM_CPUS,
		     "No remote busy thread found to abort.\n");

	k_busy_wait(IPI_POST_SETTLE_US);
	get_ipi_counts(set, CONFIG_MP_MAX_NUM_CPUS);

	expected_mask = IPI_ALL_CPUS_MASK ^ BIT(isr_cpu);
#ifdef CONFIG_ARCH_HAS_DIRECTED_IPIS
	expected_mask = BIT(target_cpu);
#endif

	for (i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if (i == isr_cpu) {
			continue;
		}

#ifdef CONFIG_ARCH_HAS_DIRECTED_IPIS
		if ((expected_mask & BIT(i)) != 0U) {
			zassert_true(set[i] == 1U, "CPU%u got %u IPIs.\n",
				     i, set[i]);
		} else {
			zassert_true(set[i] == 0U, "CPU%u got %u IPI(s).\n",
				     i, set[i]);
		}
#else
		zassert_true(set[i] == 1U, "CPU%u got %u IPIs", i, set[i]);
#endif
	}

	zassert_true(set[isr_cpu] == 0U, "ISR CPU got %u IPI(s).\n", set[isr_cpu]);
}

/**
 * @brief Verify that no IPIs are sent to CPUs running cooperative threads.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * A cooperative thread cannot be preempted, so signalling the CPU it runs on
 * would achieve nothing. Even waking a thread of higher priority than every
 * running thread must therefore leave the CPUs executing cooperative threads
 * untouched.
 *
 * Test steps:
 * - Create a high priority thread and wait until it pends on a semaphore.
 * - Create cooperative busy threads on all other CPUs and leave their
 *   priorities unchanged.
 * - Clear the per-CPU IPI counts and give the semaphore to wake the high
 *   priority thread.
 * - Busy-wait for any IPIs to be processed, then read all counts.
 *
 * Expected result:
 * - The woken thread becomes ready and no CPU received an IPI.
 *
 * @see k_sem_give()
 * @see K_PRIO_COOP()
 */
ZTEST(ipi, test_ipi_coop_cpus_receive_none)
{
	uint32_t  set[CONFIG_MP_MAX_NUM_CPUS];
	uint32_t  id;
	int priority;
	unsigned int i;

	if (!IS_ENABLED(CONFIG_IPI_OPTIMIZE)) {
		ztest_test_skip();
	}

	priority = k_thread_priority_get(k_current_get());
	atomic_clear(&busy_started);

	alt_thread_create(priority - 1 - NUM_THREADS, "High");

	id = busy_threads_create(priority - 1);

	/*
	 * High priority thread is pended. Current thread is cooperative.
	 * Other CPUs are executing lower priority cooperative threads.
	 */

	clear_ipi_counts();
	k_sem_give(&sem);
	k_busy_wait(DELAY_FOR_IPIS);
	get_ipi_counts(set, CONFIG_MP_MAX_NUM_CPUS);

	zassert_true(z_is_thread_ready(&alt_thread),
		     "High priority thread is not ready.\n");

	alt_thread_done = true;

	for (i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		zassert_true(set[i] == 0, "CPU%u got %u IPIs", i, set[i]);
	}
}

/* __DOXYGEN__ keeps the test below visible to Doxygen, as above. */
#if defined(CONFIG_TEST_IPI_PM_HOOKS) || defined(__DOXYGEN__)
extern atomic_t pm_cpus_in_state;

static void pm_force_entry(void *p1, void *p2, void *p3)
{
	static const struct pm_state_info runtime_idle = {
		.state = PM_STATE_RUNTIME_IDLE,
	};

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Pinned to the CPU it forces: its exit leads straight into the idle
	 * entry that takes the state, so no idle entry can consume the force
	 * first.
	 */
	zassert_true(pm_state_force(arch_curr_cpu()->id, &runtime_idle),
		     "PM state not forced");
}

static void pm_target_entry(void *p1, void *p2, void *p3)
{
	int key;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	key = arch_irq_lock();
	atomic_set(&alt_cpu, (atomic_val_t)_current_cpu->id);
	arch_irq_unlock(key);
}

/**
 * @brief Verify that a thread made ready for a CPU in a PM state wakes it.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * pm_system_suspend() holds the scheduler lock on the idle thread while its
 * CPU is in a PM state, so that idle thread is not preemptible, yet only an
 * interrupt ends the state. A thread made ready for that CPU must therefore
 * still be signalled there. The test PM hooks record which CPUs are inside
 * pm_state_set(), and the z_trace_sched_ipi() hook counts the IPIs each CPU
 * receives.
 *
 * Test steps:
 * - Start a thread pinned to another CPU that forces PM_STATE_RUNTIME_IDLE
 *   on that CPU and exits, then wait until the CPU is in the state.
 * - Clear the per-CPU IPI counts.
 * - Start a thread pinned to the CPU in the PM state and wait until it
 *   reports the CPU it runs on.
 * - Read the per-CPU IPI counts.
 *
 * Expected result:
 * - The pinned thread ran, and the CPU in the PM state received an IPI.
 *
 * @see k_thread_cpu_pin()
 * @see pm_state_force()
 */
ZTEST(ipi, test_ipi_pm_state_cpu_wake_sends_ipi)
{
	uint32_t set[CONFIG_MP_MAX_NUM_CPUS];
	unsigned int target;
	unsigned int id;
	int priority = k_thread_priority_get(k_current_get());
	int key;
	bool ok;

	key = arch_irq_lock();
	id = _current_cpu->id;
	arch_irq_unlock(key);
	target = (id + 1U) % arch_num_cpus();

	/* Run a thread on the target so that its next idle takes the state. */
	k_thread_create(&alt_thread, alt_stack, STACK_SIZE,
			pm_force_entry, NULL, NULL, NULL,
			priority + 1, 0, K_FOREVER);
	alt_thread_created = true;
	zassert_ok(k_thread_cpu_pin(&alt_thread, target));
	k_thread_start(&alt_thread);

	ok = WAIT_FOR((atomic_get(&pm_cpus_in_state) & BIT(target)) != 0,
		      WAIT_FOR_IPIS_US, k_busy_wait(10));
	if (!ok) {
		/* Wake the target so that the suite can go on. */
		arch_sched_broadcast_ipi();
	}
	zassert_true(ok, "CPU%u did not enter the PM state", target);

	clear_ipi_counts();
	atomic_set(&alt_cpu, CPU_UNSET);
	k_thread_create(&thread[0], stack[0], STACK_SIZE,
			pm_target_entry, NULL, NULL, NULL,
			priority + 1, 0, K_FOREVER);
	zassert_ok(k_thread_cpu_pin(&thread[0], target));
	k_thread_start(&thread[0]);

	ok = WAIT_FOR(atomic_get(&alt_cpu) != CPU_UNSET,
		      WAIT_FOR_IPIS_US, k_busy_wait(10));
	get_ipi_counts(set, CONFIG_MP_MAX_NUM_CPUS);
	if (!ok) {
		/* Wake the target so that the suite can go on. */
		arch_sched_broadcast_ipi();
	}

	zassert_true(ok, "Thread pinned to CPU%u did not run while CPU%u was in a PM state",
		     target, target);
	zassert_true(set[target] != 0, "CPU%u received no scheduling IPI", target);
}
#endif /* CONFIG_TEST_IPI_PM_HOOKS || __DOXYGEN__ */

static void *ipi_tests_setup(void)
{
	/*
	 * Sleep a bit to guarantee that all CPUs enter an idle thread
	 * from which they can exit correctly to run the test.
	 */

#ifdef CONFIG_TEST_IPI_PM_HOOKS
	/* Only a forced state is taken: the other tests expect plain idle. */
	pm_policy_state_lock_get(PM_STATE_RUNTIME_IDLE, PM_ALL_SUBSTATES);
#endif

	k_sleep(K_MSEC(20));

	return NULL;
}

static void cleanup_threads(void *fixture)
{
	unsigned int  i;

	ARG_UNUSED(fixture);

	/*
	 * Ensure that spawned busy threads are aborted before
	 * proceeding to the next test.
	 */

	for (i = 0; i < NUM_THREADS; i++) {
		k_thread_abort(&thread[i]);
	}

	/* Ensure alt_thread ,if it was created, also gets aborted */

	if (alt_thread_created) {
		k_thread_abort(&alt_thread);
	}
	alt_thread_created = false;

	atomic_clear(&metairq_trigger);
	atomic_set(&metairq_initial_cpu, CPU_UNSET);
	atomic_set(&metairq_cpu, CPU_UNSET);
	atomic_set(&metairq_resumed_cpu, CPU_UNSET);
	alt_thread_done = false;
	atomic_set(&alt_cpu, CPU_UNSET);
}

ZTEST_SUITE(ipi, NULL, ipi_tests_setup, NULL, cleanup_threads, NULL);
