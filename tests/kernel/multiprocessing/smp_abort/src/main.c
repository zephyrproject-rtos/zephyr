/*
 * Copyright (c) 2024 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/tc_util.h>
#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/irq_offload.h>
#include <kthread.h>

#if CONFIG_MP_MAX_NUM_CPUS < 2
#error "SMP test requires at least two CPUs!"
#endif

#define NUM_THREADS CONFIG_MP_MAX_NUM_CPUS
#define STACK_SIZE 1024 + CONFIG_TEST_EXTRA_STACK_SIZE

K_THREAD_STACK_ARRAY_DEFINE(thread_stack, NUM_THREADS, STACK_SIZE);
struct k_thread thread[NUM_THREADS];

struct isr_args {
	volatile bool *sync;
	struct k_thread *target;
};

volatile bool sync[NUM_THREADS];

struct isr_args isr_args[NUM_THREADS];

static void isr(const void *args)
{
	const struct isr_args *var = args;

	*(var->sync) = true;            /* Flag that ISR is in progress */

	/*
	 * Wait until every ISR is in progress. An ISR that only waited for
	 * the next one may complete its k_thread_abort() call and return
	 * before the last thread is scheduled, and its own thread is then
	 * never aborted.
	 */
	for (unsigned int i = 0; i < NUM_THREADS; i++) {
		while (sync[i] == false) {
		}
	}

	k_thread_abort(var->target);    /* Abort thread on another CPU */

	/*
	 * Give other CPUs time to also call k_thread_abort() to establish
	 * the circular dependency that this test is designed to exercise.
	 * On platforms with large emulator/simulator quantum sizes, without
	 * this delay one thread may complete its ISR and return before
	 * another thread even calls k_thread_abort() on it.
	 */
	k_busy_wait(100);
}

static void thread_entry(void *p1, void *p2, void *p3)
{
	unsigned int index = (unsigned int)(uintptr_t)p1;
	struct isr_args *var = p2;

	printk("Thread %u started\n", index);

	irq_offload(isr, var);

	zassert_true(false, "Thread %u did not abort!", index);
}

/**
 * @brief Verify that circular cross-CPU thread aborts from ISRs do not
 *        deadlock.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * Aborting a thread that is running on another CPU makes the aborting CPU wait
 * for that thread to be switched out. If every CPU simultaneously aborts the
 * thread interrupted on the next CPU, the wait becomes circular and a naive
 * implementation deadlocks. The test sets up exactly that ring: one thread per
 * CPU, each entering an ISR that waits for every thread to reach its own
 * ISR before aborting the next thread.
 *
 * Test steps:
 * - Build the abort ring so thread i aborts thread i+1, wrapping around at
 *   the last thread.
 * - Create one thread per CPU at a priority above the test thread; each thread
 *   immediately invokes an ISR through irq_offload().
 * - In each ISR, flag that it is in progress, spin until every ISR is in
 *   progress, call k_thread_abort() on the next thread, then delay so the
 *   other CPUs reach their abort call too.
 * - Join every thread from the test thread.
 *
 * Expected result:
 * - All threads are aborted and joined, and no thread returns from its ISR
 *   into its entry point.
 *
 * @see k_thread_abort()
 * @see irq_offload()
 */
ZTEST(smp_abort, test_smp_thread_abort_deadlock)
{
	unsigned int  i;
	int  priority;

	priority = k_thread_priority_get(k_current_get());

	/*
	 * Each thread will run on its own CPU and invoke an ISR.
	 * Each ISR will wait until every thread enters its ISR
	 * before attempting to abort the next thread. This ensures that
	 * we have a scenario where each CPU is attempting to abort
	 * the active thread that was interrupted by an ISR.
	 */

	for (i = 0; i < NUM_THREADS; i++) {
		isr_args[i].sync = &sync[i];
		isr_args[i].target = &thread[(i + 1) % NUM_THREADS];
	}

	for (i = 0; i < NUM_THREADS; i++) {

		k_thread_create(&thread[i], thread_stack[i],
				STACK_SIZE, thread_entry,
				(void *)(uintptr_t)i, &isr_args[i], NULL,
				priority - 1, 0, K_NO_WAIT);
	}

	for (i = 0; i < NUM_THREADS; i++) {
		k_thread_join(&thread[i], K_FOREVER);
	}

	printk("Done!\n");
}

#define POLL_NUM_EVENTS      16U
#define POLL_ABORT_ITERATIONS 100U

/* The last event is always ready: k_poll() returns at once and the thread
 * keeps running inside k_poll() with the other events registered.
 */
static void poll_spin_entry(void *p1, void *p2, void *p3)
{
	struct k_poll_event *events = p1;
	atomic_t *loops = p2;

	ARG_UNUSED(p3);

	while (true) {
		(void)k_poll(events, POLL_NUM_EVENTS, K_FOREVER);
		for (unsigned int i = 0U; i < POLL_NUM_EVENTS; i++) {
			events[i].state = K_POLL_STATE_NOT_READY;
		}
		(void)atomic_inc(loops);
	}
}

static void join_entry(void *p1, void *p2, void *p3)
{
	int *rc = p2;

	ARG_UNUSED(p3);

	*rc = k_thread_join(p1, K_FOREVER);
}

/**
 * @brief Verify that aborting a thread running k_poll() on another CPU
 *        unregisters its events and releases its joiner.
 *
 * @ingroup kernel_smp_tests
 *
 * @details
 * A thread aborted while running on another CPU halts itself from the
 * scheduler, which cannot unregister its k_poll() events; the aborting
 * thread and the joiners finish that cleanup. A thread repeatedly polls
 * a never-given semaphore together with an always-ready one, so it is
 * almost always inside k_poll() with events registered when it is aborted.
 * A joiner pends on it before the abort. The race is repeated to make
 * hitting the deferred cleanup likely.
 *
 * Expected result:
 * - The joiner returns 0 and no event is left registered on the semaphore.
 *
 * @see k_poll()
 * @see k_thread_abort()
 * @see k_thread_join()
 */
ZTEST(smp_abort, test_smp_abort_polling_thread)
{
	static K_THREAD_STACK_DEFINE(poll_stack, STACK_SIZE);
	static K_THREAD_STACK_DEFINE(join_stack, STACK_SIZE);
	static struct k_thread poll_thread;
	static struct k_thread join_thread;
	static struct k_poll_event events[POLL_NUM_EVENTS];
	static struct k_sem busy_sem;
	static struct k_sem ready_sem;
	atomic_t loops;
	int join_rc;

	k_sem_init(&busy_sem, 0U, 1U);
	k_sem_init(&ready_sem, 1U, 1U);

	for (unsigned int n = 0U; n < POLL_ABORT_ITERATIONS; n++) {
		for (unsigned int i = 0U; i < (POLL_NUM_EVENTS - 1U); i++) {
			k_poll_event_init(&events[i], K_POLL_TYPE_SEM_AVAILABLE,
					  K_POLL_MODE_NOTIFY_ONLY, &busy_sem);
		}
		k_poll_event_init(&events[POLL_NUM_EVENTS - 1U], K_POLL_TYPE_SEM_AVAILABLE,
				  K_POLL_MODE_NOTIFY_ONLY, &ready_sem);
		atomic_set(&loops, 0);
		join_rc = -EINVAL;

		(void)k_thread_create(&poll_thread, poll_stack, K_THREAD_STACK_SIZEOF(poll_stack),
				      poll_spin_entry, events, &loops, NULL, K_PRIO_PREEMPT(10),
				      0U, K_NO_WAIT);
		(void)k_thread_create(&join_thread, join_stack, K_THREAD_STACK_SIZEOF(join_stack),
				      join_entry, &poll_thread, &join_rc, NULL, K_PRIO_PREEMPT(0),
				      0U, K_NO_WAIT);

		/* The cooperative test thread keeps this CPU: the poller runs
		 * on another one, where the joiner pends on it.
		 */
		while ((atomic_get(&loops) == 0) || !z_is_thread_pending(&join_thread)) {
			k_busy_wait(10U);
		}

		k_thread_abort(&poll_thread);

		zassert_ok(k_thread_join(&join_thread, K_MSEC(1000)), "joiner did not return");
		zassert_ok(join_rc, "joiner returned %d", join_rc);
		zassert_true(sys_dlist_is_empty(&busy_sem.poll_events),
			     "aborted poller left events registered");
	}
}

ZTEST_SUITE(smp_abort, NULL, NULL, NULL, NULL, NULL);
