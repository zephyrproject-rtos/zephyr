/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/irq_offload.h>

#include "test_sched.h"
#define THREADS_NUM     3
#define DURATION	K_MSEC(1)

BUILD_ASSERT(THREADS_NUM <= MAX_NUM_THREAD);

static struct thread_data tdata[THREADS_NUM];
static struct k_thread tthread[THREADS_NUM];
static int old_prio, init_prio;

struct k_thread t;

K_SEM_DEFINE(pend_sema, 0, 1);
K_SEM_DEFINE(timer_sema, 0, 1);
struct k_timer th_wakeup_timer;

static void thread_entry(void *p1, void *p2, void *p3)
{
	int sleep_ms = POINTER_TO_INT(p2);

	if (sleep_ms > 0) {
		k_msleep(sleep_ms);
	}

	int tnum = POINTER_TO_INT(p1);

	tdata[tnum].executed = 1;
}

static void setup_threads(void)
{
	old_prio = k_thread_priority_get(k_current_get());
	for (int i = 0; i < THREADS_NUM; i++) {
		if (i == 0) {
			/* spawn thread with higher priority */
			tdata[i].priority = init_prio - 1;
		} else if (i == 1) {
			/* spawn thread with same priority */
			tdata[i].priority = init_prio;
		} else {
			/* spawn thread with lower priority */
			tdata[i].priority = init_prio + 1;
		}
		tdata[i].executed = 0;
	}
	k_thread_priority_set(k_current_get(), init_prio);
}

static void spawn_threads(int sleep_msec)
{
	for (int i = 0; i < THREADS_NUM; i++) {
		tdata[i].tid = k_thread_create(&tthread[i], tstacks[i],
					       STACK_SIZE, thread_entry,
					       INT_TO_POINTER(i),
					       INT_TO_POINTER(sleep_msec),
					       NULL, tdata[i].priority, 0,
					       K_NO_WAIT);
	}
}

static void teardown_threads(void)
{
	for (int i = 0; i < THREADS_NUM; i++) {
		k_thread_abort(tdata[i].tid);
	}
	k_thread_priority_set(k_current_get(), old_prio);
}

static void timer_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	k_sem_give(&timer_sema);
}

static void thread_handler(void *p1, void *p2, void *p3)
{
	k_timer_init(&th_wakeup_timer, timer_handler, NULL);
	k_timer_start(&th_wakeup_timer, DURATION, K_NO_WAIT);
}

/* test cases */

/**
 * @brief Validate the behavior of cooperative thread
 * when it yields
 *
 * @ingroup tests_kernel_sched
 *
 * @details Create 3 threads of priority -2, -1 and 0.
 * Yield the main thread which is cooperative. Check
 * if all the threads gets executed.
 */
ZTEST(threads_scheduling, test_yield_cooperative)
{

	/* set current thread to a cooperative priority */
	init_prio = -1;
	setup_threads();

	spawn_threads(0);
	/* checkpoint: only higher priority thread get executed when yield */
	k_yield();
	zassert_true(tdata[0].executed == 1);
	zassert_true(tdata[1].executed == 1);
	for (int i = 2; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 0);
	}
	/* restore environment */
	teardown_threads();
}
/**
 * @brief Validate the behavior of cooperative thread when it sleeps
 *
 * @details Create 3 threads of priority -2, -1 and 0. Put the main
 * thread in timeout queue by calling k_sleep() which is cooperative.
 * Check if all the threads gets executed.
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_sleep_cooperative)
{
	/* set current thread to a cooperative priority */
	init_prio = -1;
	setup_threads();

	spawn_threads(0);
	/* checkpoint: all ready threads get executed when k_sleep */
	k_sleep(K_MSEC(100));
	for (int i = 0; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 1);
	}

	/* restore environment */
	teardown_threads();
}

/**
 * @brief Verify k_busy_wait() in a cooperative thread blocks other threads.
 *
 * @details
 * k_busy_wait() spins without yielding the CPU. From a cooperative thread (which
 * is never preempted), no other ready thread may run for the whole busy-wait
 * duration, unlike k_sleep() which would let them execute.
 *
 * Test steps:
 * - Set the current thread to a cooperative priority and spawn worker threads.
 * - Call k_busy_wait() for 100 ms.
 * - Verify none of the workers executed during the busy-wait.
 *
 * Expected result:
 * - No other thread runs while the cooperative thread busy-waits.
 *
 * @ingroup tests_kernel_sched
 *
 * @see k_busy_wait()
 */
ZTEST(threads_scheduling, test_busy_wait_cooperative)
{
	/* set current thread to a cooperative priority */
	init_prio = -1;
	setup_threads();

	spawn_threads(0);
	k_busy_wait(100000); /* 100 ms */
	/* checkpoint: No other threads get executed */
	for (int i = 0; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 0);
	}
	/* restore environment */
	teardown_threads();
}

/**
 * @brief Validate k_wakeup()
 *
 * @details Create 3 threads with main thread with priority 0
 * and other threads with -1, 0 ,+1 priority. Now -1 priority
 * thread gets executed and it is made to sleep for 10 sec.
 * Now, wake up the -1 priority thread and check if it starts
 * executing.
 *
 * @see k_wakeup()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_sleep_wakeup_preemptible)
{
	/* set current thread to a preemptible priority */
	init_prio = 0;
	setup_threads();

	spawn_threads(10 * 1000); /* 10 second */
	/* checkpoint: lower threads not executed, high threads are in sleep */
	for (int i = 0; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 0);
	}
	k_wakeup(tdata[0].tid);
	zassert_true(tdata[0].executed == 1);
	/* restore environment */
	teardown_threads();
}

static int executed;
static void coop_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_take(&pend_sema, K_MSEC(100));
	executed = 1;
}

/**
 * @brief Verify k_wakeup() behavior on pending thread
 *
 * @details The test creates a cooperative thread and let
 * it wait for semaphore. Then calls k_wakeup(). The k_wakeup()
 * call should return gracefully without waking up the thread
 *
 * @see k_wakeup()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_pending_thread_wakeup)
{
	/* Make current thread preemptible */
	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(1));

	/* Create a thread which waits for semaphore */
	k_tid_t tid = k_thread_create(&t, tstack, STACK_SIZE,
				      coop_thread,
				      NULL, NULL, NULL,
				      K_PRIO_COOP(1), 0, K_NO_WAIT);

	zassert_false(executed == 1, "The thread didn't wait"
		      " for semaphore acquisition");

	/* Call wakeup on pending thread */
	k_wakeup(tid);

	/* TESTPOINT: k_wakeup() shouldn't resume
	 * execution of pending thread
	 */
	zassert_true(executed != 1, "k_wakeup woke up a"
		     " pending thread!");

	k_thread_abort(tid);
}

/**
 * @brief Validate preemptive thread behavior with time slice
 *
 * @details Create 3 threads with -1, 0, and 1 as priority, setup
 * time slice for threads with priority 0. Make sure the threads
 * with equal priorities are executed in time slice.
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_time_slicing_preemptible)
{
#ifdef CONFIG_TIMESLICING
	/* set current thread to a preemptible priority */
	init_prio = 0;
	setup_threads();

	k_sched_time_slice_set(200, 0); /* 200 ms */
	spawn_threads(0);
	/* checkpoint: higher priority threads get executed immediately */
	zassert_true(tdata[0].executed == 1);
	k_busy_wait(500000); /* 500 ms */
	/* checkpoint: equal priority threads get executed every time slice */
	zassert_true(tdata[1].executed == 1);
	for (int i = 2; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 0);
	}

	/* restore environment */
	k_sched_time_slice_set(0, 0); /* disable time slice */
	teardown_threads();
#else /* CONFIG_TIMESLICING */
	ztest_test_skip();
#endif /* CONFIG_TIMESLICING */
}

/**
 * @brief Check the behavior of preemptive thread with k_busy_wait()
 *
 * @details Create 3 threads with -1, 0, and 1 as priority,
 * setup time slice for threads with priority 0. Make sure the
 * threads with equal priorities are executed in time slice.
 * Also run k_busy_wait() for 5 secs and check if other threads
 * are not executed at that time.
 *
 * @see k_busy_wait()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_time_slicing_disable_preemptible)
{
#ifdef CONFIG_TIMESLICING
	/* set current thread to a preemptible priority */
	init_prio = 0;
	setup_threads();
	k_sched_time_slice_set(0, 0); /* disable time slice */

	spawn_threads(0);
	/* checkpoint: higher priority threads get executed immediately */
	zassert_true(tdata[0].executed == 1);
	k_busy_wait(500000); /* 500 ms */
	/* checkpoint: equal priority threads get executed every time slice */
	zassert_true(tdata[1].executed == 0);
	for (int i = 2; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 0);
	}
	/* restore environment */
	teardown_threads();
#else /* CONFIG_TIMESLICING */
	ztest_test_skip();
#endif /* CONFIG_TIMESLICING */
}

/**
 * @brief Lock the scheduler when preemptive threads are running
 *
 * @details Create 3 threads and lock the scheduler. Make sure that the
 * threads are not executed. Call k_sleep() and check if the threads
 * have executed.
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_lock_preemptible)
{
	/* set current thread to a preemptible priority */
	init_prio = 0;
	setup_threads();

	k_sched_lock();
	spawn_threads(0);
	/* do critical thing */
	k_busy_wait(100000);
	/* checkpoint: all other threads not been executed */
	for (int i = 0; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 0);
	}
	/* make current thread unready */
	k_sleep(K_MSEC(100));
	/* checkpoint: all other threads get executed */
	for (int i = 0; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 1);
	}
	/* restore environment */
	teardown_threads();
}

/**
 * @brief Verify the scheduler lock survives the thread becoming unready.
 *
 * @details A thread that locked the scheduler sleeps, so other threads
 * may run while it is unready. Once it resumes, the lock must still be
 * in effect: newly spawned higher- and equal-priority threads must
 * not run until the thread unlocks the scheduler.
 *
 * @see k_sched_lock()
 * @see k_sched_unlock()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_lock_resumed_preemptible)
{
	/* set current thread to a preemptible priority */
	init_prio = 0;
	setup_threads();

	k_sched_lock();

	/* become unready while holding the scheduler lock */
	k_sleep(K_MSEC(100));

	/* resumed: the scheduler lock must still be in effect */
	spawn_threads(0);
	k_busy_wait(100000);

	/* checkpoint: no threads get executed */
	for (int i = 0; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 0);
	}

	k_sched_unlock();

	/* ensure threads of equal priority can run */
	k_yield();

	/* checkpoint: higher and equal threads get executed */
	zassert_true(tdata[0].executed == 1);
	zassert_true(tdata[1].executed == 1);
	zassert_true(tdata[2].executed == 0);

	/* restore environment */
	teardown_threads();
}

/**
 * @brief Validate k_sched_lock() and k_sched_unlock()
 *
 * @details  Lock the scheduler and create 3 threads. Check
 * that the threads are not executed. Call k_sched_unlock()
 * and check if the threads have executed.
 *
 * @see k_sched_lock(), k_sched_unlock()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_unlock_preemptible)
{
	/* set current thread to a preemptible priority */
	init_prio = 0;
	setup_threads();

	k_sched_lock();
	spawn_threads(0);
	/* do critical thing */
	k_busy_wait(100000);

	k_sched_unlock();

	/* ensure threads of equal priority can run */
	k_yield();

	/* checkpoint: higher and equal threads get executed */
	zassert_true(tdata[0].executed == 1);
	zassert_true(tdata[1].executed == 1);
	zassert_true(tdata[2].executed == 0);

	/* restore environment */
	teardown_threads();
}

/**
 * @brief Validate nested k_sched_lock() and k_sched_unlock()
 *
 * @details In a preemptive thread, lock the scheduler twice and
 * create a cooperative thread.  Call k_sched_unlock() and check the
 * cooperative thread haven't executed.  Unlock it again to see the
 * thread have executed this time.
 *
 * @see k_sched_lock(), k_sched_unlock()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_unlock_nested_sched_lock)
{
	/* set current thread to a preemptible priority */
	init_prio = 0;
	setup_threads();

	/* take the scheduler lock twice */
	k_sched_lock();
	k_sched_lock();

	/* spawn threads without wait */
	spawn_threads(0);

	/* do critical thing */
	k_busy_wait(100000);

	/* unlock once; this shouldn't let other threads to run */
	k_sched_unlock();

	/* checkpoint: no threads get executed */
	for (int i = 0; i < THREADS_NUM; i++) {
		zassert_true(tdata[i].executed == 0);
	}

	/* unlock another; this let the higher thread to run */
	k_sched_unlock();

	/* Ensure threads of equal priority run */
	k_yield();

	/* checkpoint: higher threads NOT get executed */
	zassert_true(tdata[0].executed == 1);
	zassert_true(tdata[1].executed == 1);
	zassert_true(tdata[2].executed == 0);

	/* restore environment */
	teardown_threads();
}

static void halt_waiter_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	(void)k_sem_take(p1, K_FOREVER);
	*(bool *)p2 = true;
}

static void halt_bystander_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sleep(K_FOREVER);
}

static void halt_interrupt(const void *arg)
{
	ARG_UNUSED(arg);
}

/* A thread that the scheduler must not switch out makes a higher priority
 * thread ready, halts a third thread and is interrupted. The higher priority
 * thread runs only once the caller lets it.
 */
static void check_halt_keeps_cpu(bool lock, bool abort)
{
	static struct k_sem sem;
	static bool waiter_ran;
	int prio = lock ? K_PRIO_PREEMPT(5) : K_PRIO_COOP(5);
	bool preempted;
	bool released;

	old_prio = k_thread_priority_get(k_current_get());
	k_thread_priority_set(k_current_get(), prio);
	k_sem_init(&sem, 0, 1);
	waiter_ran = false;

	k_thread_create(&tthread[0], tstacks[0], STACK_SIZE, halt_waiter_entry, &sem, &waiter_ran,
			NULL, prio - 1, 0, K_NO_WAIT);
	k_thread_create(&tthread[1], tstacks[1], STACK_SIZE, halt_bystander_entry, NULL, NULL, NULL,
			prio + 1, 0, K_NO_WAIT);
	/* let both threads block */
	k_msleep(10);

	if (lock) {
		k_sched_lock();
	}
	k_sem_give(&sem);

	if (abort) {
		k_thread_abort(&tthread[1]);
	} else {
		k_thread_suspend(&tthread[1]);
	}
	/* an interrupt ends with a pass through the scheduler */
	irq_offload(halt_interrupt, NULL);
	preempted = waiter_ran;

	if (lock) {
		k_sched_unlock();
	} else {
		k_yield();
	}
	released = waiter_ran;

	/* restore environment */
	k_thread_abort(&tthread[0]);
	k_thread_abort(&tthread[1]);
	k_thread_priority_set(k_current_get(), old_prio);

	zassert_false(preempted, "a higher priority thread ran after %s",
		      abort ? "k_thread_abort()" : "k_thread_suspend()");
	zassert_true(released, "the higher priority thread did not run");
}

/**
 * @brief Verify that suspending another thread keeps the scheduler locked.
 *
 * @details
 * A thread that holds the scheduler lock keeps its CPU when a higher
 * priority thread becomes ready. Suspending a third thread must not end that:
 * the lock still applies at the next interrupt.
 *
 * Test steps:
 * - Create a higher priority thread that waits for a semaphore, and a lower
 *   priority thread.
 * - Lock the scheduler and give the semaphore.
 * - Suspend the lower priority thread and take an interrupt.
 * - Unlock the scheduler.
 *
 * Expected result:
 * - The higher priority thread does not run before k_sched_unlock(), and runs
 *   after it.
 *
 * @see k_sched_lock()
 * @see k_sched_unlock()
 * @see k_thread_suspend()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling_1cpu, test_sched_lock_kept_on_suspend_other_thread)
{
	check_halt_keeps_cpu(true, false);
}

/**
 * @brief Verify that aborting another thread keeps the scheduler locked.
 *
 * @details
 * A thread that holds the scheduler lock keeps its CPU when a higher
 * priority thread becomes ready. Aborting a third thread must not end that:
 * the lock still applies at the next interrupt.
 *
 * Test steps:
 * - Create a higher priority thread that waits for a semaphore, and a lower
 *   priority thread.
 * - Lock the scheduler and give the semaphore.
 * - Abort the lower priority thread and take an interrupt.
 * - Unlock the scheduler.
 *
 * Expected result:
 * - The higher priority thread does not run before k_sched_unlock(), and runs
 *   after it.
 *
 * @see k_sched_lock()
 * @see k_sched_unlock()
 * @see k_thread_abort()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling_1cpu, test_sched_lock_kept_on_abort_other_thread)
{
	check_halt_keeps_cpu(true, true);
}

/**
 * @brief Verify that suspending another thread does not preempt a cooperative thread.
 *
 * @details
 * A cooperative thread keeps its CPU when a higher priority thread becomes
 * ready. Suspending a third thread must not end that: the thread is not
 * switched out at the next interrupt.
 *
 * Test steps:
 * - Create a higher priority thread that waits for a semaphore, and a lower
 *   priority thread.
 * - Give the semaphore from a cooperative thread.
 * - Suspend the lower priority thread and take an interrupt.
 * - Yield.
 *
 * Expected result:
 * - The higher priority thread does not run before k_yield(), and runs
 *   after it.
 *
 * @see k_thread_suspend()
 * @see k_yield()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling_1cpu, test_sched_coop_kept_on_suspend_other_thread)
{
	check_halt_keeps_cpu(false, false);
}

/**
 * @brief Verify that aborting another thread does not preempt a cooperative thread.
 *
 * @details
 * A cooperative thread keeps its CPU when a higher priority thread becomes
 * ready. Aborting a third thread must not end that: the thread is not
 * switched out at the next interrupt.
 *
 * Test steps:
 * - Create a higher priority thread that waits for a semaphore, and a lower
 *   priority thread.
 * - Give the semaphore from a cooperative thread.
 * - Abort the lower priority thread and take an interrupt.
 * - Yield.
 *
 * Expected result:
 * - The higher priority thread does not run before k_yield(), and runs
 *   after it.
 *
 * @see k_thread_abort()
 * @see k_yield()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling_1cpu, test_sched_coop_kept_on_abort_other_thread)
{
	check_halt_keeps_cpu(false, true);
}

#ifndef CONFIG_SMP
static void mark_ran(void *flag, void *unused1, void *unused2)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	atomic_set(flag, 1);
}

static void check_cached_thread(bool meta, bool early_unlock)
{
	atomic_t ran = ATOMIC_INIT(0);
	atomic_t meta_ran = ATOMIC_INIT(0);
	int saved = k_thread_priority_get(k_current_get());

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(5));
	k_thread_create(&tthread[0], tstacks[0], STACK_SIZE, mark_ran, &ran, NULL, NULL,
			K_PRIO_PREEMPT(4), 0, K_FOREVER);
	if (meta) {
		k_thread_create(&tthread[1], tstacks[1], STACK_SIZE, mark_ran, &meta_ran, NULL,
				NULL, K_HIGHEST_THREAD_PRIO, 0, K_FOREVER);
	}

	unsigned int key = irq_lock();

	k_thread_start(&tthread[0]);
	if (meta) {
		k_thread_start(&tthread[1]);
	}
	k_sched_lock();
	if (early_unlock) {
		k_sched_unlock();
	}
	irq_unlock(key);
	irq_offload(halt_interrupt, NULL);

	bool ran_at_irq_exit = atomic_get(&ran) != 0;
	bool meta_at_irq_exit = atomic_get(&meta_ran) != 0;

	if (!early_unlock) {
		k_sched_unlock();
	}
	bool released = atomic_get(&ran) != 0;

	k_thread_abort(&tthread[0]);
	if (meta) {
		k_thread_abort(&tthread[1]);
	}
	k_thread_priority_set(k_current_get(), saved);
	zassert_equal(meta_at_irq_exit, meta, "MetaIRQ dispatch");
	zassert_equal(ran_at_irq_exit, early_unlock, "incorrect return target");
	zassert_true(released, "ordinary thread did not run after unlock");
}

ZTEST(threads_scheduling_1cpu, test_cached_priority_change)
{
	atomic_t ran = ATOMIC_INIT(0);
	int saved = k_thread_priority_get(k_current_get());

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(5));
	k_thread_create(&tthread[0], tstacks[0], STACK_SIZE, mark_ran, &ran, NULL, NULL,
			K_PRIO_PREEMPT(4), 0, K_FOREVER);
	k_sched_lock();
	k_thread_start(&tthread[0]);
	k_thread_priority_set(&tthread[0], K_PRIO_PREEMPT(3));
	irq_offload(halt_interrupt, NULL);
	bool early = atomic_get(&ran) != 0;

	k_sched_unlock();
	bool released = atomic_get(&ran) != 0;

	k_thread_abort(&tthread[0]);
	k_thread_priority_set(k_current_get(), saved);
	zassert_false(early);
	zassert_true(released);
}

ZTEST(threads_scheduling_1cpu, test_cached_thread_lock)
{
	check_cached_thread(false, false);
}

#if CONFIG_NUM_METAIRQ_PRIORITIES > 0
ZTEST(threads_scheduling_1cpu, test_cached_metairq_return)
{
	check_cached_thread(true, false);
}

ZTEST(threads_scheduling_1cpu, test_cached_metairq_unlock)
{
	check_cached_thread(true, true);
}

/* A MetaIRQ thread is selected while the caller must not be switched out and
 * is suspended before it runs. The caller then gives up the CPU, which the
 * waiting higher priority thread must get.
 */
static void check_metairq_withdrawn(bool lock_first, bool block)
{
	atomic_t ran = ATOMIC_INIT(0);
	atomic_t meta_ran = ATOMIC_INIT(0);
	int saved = k_thread_priority_get(k_current_get());
	unsigned int key;
	bool gave_way;

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(5));
	k_thread_create(&tthread[0], tstacks[0], STACK_SIZE, mark_ran, &ran, NULL, NULL,
			K_PRIO_PREEMPT(4), 0, K_FOREVER);
	k_thread_create(&tthread[1], tstacks[1], STACK_SIZE, mark_ran, &meta_ran, NULL, NULL,
			K_HIGHEST_THREAD_PRIO, 0, K_FOREVER);

	if (lock_first) {
		k_sched_lock();
	}
	key = irq_lock();
	k_thread_start(&tthread[0]);
	k_thread_start(&tthread[1]);
	if (!lock_first) {
		k_sched_lock();
	}
	k_thread_suspend(&tthread[1]);
	irq_unlock(key);

	if (block) {
		k_sleep(K_TICKS(2));
	} else {
		k_yield();
	}
	gave_way = atomic_get(&ran) != 0;
	k_sched_unlock();

	k_thread_abort(&tthread[0]);
	k_thread_abort(&tthread[1]);
	k_thread_priority_set(k_current_get(), saved);
	zassert_true(gave_way, "caller kept the CPU");
	zassert_false(atomic_get(&meta_ran) != 0, "suspended MetaIRQ thread ran");
}

ZTEST(threads_scheduling_1cpu, test_cached_metairq_withdrawn_yield)
{
	check_metairq_withdrawn(false, false);
}

ZTEST(threads_scheduling_1cpu, test_cached_metairq_withdrawn_block)
{
	check_metairq_withdrawn(false, true);
}

ZTEST(threads_scheduling_1cpu, test_locked_metairq_withdrawn_yield)
{
	check_metairq_withdrawn(true, false);
}

ZTEST(threads_scheduling_1cpu, test_locked_metairq_withdrawn_block)
{
	check_metairq_withdrawn(true, true);
}
#endif

#ifdef CONFIG_TIMESLICING
ZTEST(threads_scheduling_1cpu, test_cached_global_slice)
{
	const int32_t slice_ms = 5;
	atomic_t ran = ATOMIC_INIT(0);
	atomic_t peer = ATOMIC_INIT(0);
	int saved = k_thread_priority_get(k_current_get());

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(5));
	k_thread_create(&tthread[0], tstacks[0], STACK_SIZE, mark_ran, &ran, NULL, NULL,
			K_PRIO_PREEMPT(4), 0, K_FOREVER);
	k_thread_create(&tthread[1], tstacks[1], STACK_SIZE, mark_ran, &peer, NULL, NULL,
			K_PRIO_PREEMPT(5), 0, K_FOREVER);
	unsigned int key = irq_lock();

	/* Only the caller and peer are sliceable. Selecting the more
	 * urgent thread disarms the CPU timer. Withdraw it before unlock.
	 */
	k_sched_time_slice_set(slice_ms, K_PRIO_PREEMPT(5));
	k_thread_start(&tthread[1]);
	k_thread_start(&tthread[0]);
	k_sched_lock();
	k_thread_suspend(&tthread[0]);
	k_sched_unlock();
	irq_unlock(key);
	/* The slice rounds up to whole ticks and starts at the next one. */
	k_busy_wait(k_ticks_to_us_ceil32(k_ms_to_ticks_ceil32(slice_ms) + 3U));
	bool rotated = atomic_get(&peer) != 0;

	k_thread_abort(&tthread[0]);
	k_thread_abort(&tthread[1]);
	k_sched_time_slice_set(CONFIG_TIMESLICE_SIZE, CONFIG_TIMESLICE_PRIORITY);
	k_thread_priority_set(k_current_get(), saved);
	zassert_true(rotated, "global slice was left disarmed");
	zassert_false(atomic_get(&ran) != 0);
}
#endif

#ifdef CONFIG_TIMESLICE_PER_THREAD
static void record_slice(struct k_thread *thread, void *data)
{
	ARG_UNUSED(thread);
	atomic_set(data, 1);
}

ZTEST(threads_scheduling_1cpu, test_cached_thread_slice)
{
	atomic_t expired = ATOMIC_INIT(0);
	atomic_t ran = ATOMIC_INIT(0);
	int saved = k_thread_priority_get(k_current_get());

	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(5));
	k_thread_create(&tthread[0], tstacks[0], STACK_SIZE, mark_ran, &ran, NULL, NULL,
			K_PRIO_PREEMPT(4), 0, K_FOREVER);
	unsigned int key = irq_lock();

	k_sched_time_slice_set(0, 0);
	k_thread_time_slice_set(k_current_get(), 3, record_slice, &expired);

	k_thread_start(&tthread[0]);
	k_sched_lock();
	/* Remove the candidate before expiry so only the callback is observed. */
	k_thread_suspend(&tthread[0]);
	irq_unlock(key);
	k_busy_wait(k_ticks_to_us_ceil32(8));
	bool fired = atomic_get(&expired) != 0;

	k_thread_time_slice_set(k_current_get(), 0, NULL, NULL);
	k_sched_unlock();
	k_sched_time_slice_set(CONFIG_TIMESLICE_SIZE, CONFIG_TIMESLICE_PRIORITY);
	k_thread_abort(&tthread[0]);
	k_thread_priority_set(k_current_get(), saved);
	zassert_true(fired, "lost current thread's explicit slice");
	zassert_false(atomic_get(&ran) != 0);
}
#endif
#endif /* !CONFIG_SMP */

/**
 * @brief validate k_wakeup() in some corner scenario
 * @details trigger a timer and after expiration of timer
 * call k_wakeup(), even the thread is not in sleep state neither
 * in pending state
 *
 * @see k_wakeup()
 *
 * @ingroup tests_kernel_sched
 */
ZTEST(threads_scheduling, test_wakeup_expired_timer_thread)
{
	k_tid_t tid = k_thread_create(&tthread[0], tstack, STACK_SIZE,
					thread_handler, NULL, NULL, NULL,
					K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
	k_sem_take(&timer_sema, K_FOREVER);
	/* wakeup a thread if the timer is expired */
	k_wakeup(tid);
	k_thread_abort(tid);
}
