/*
 * Copyright (c) 2017 Linaro Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_fifo.h"

#define STACK_SIZE (512 + CONFIG_TEST_EXTRA_STACK_SIZE)
#define LIST_LEN 2
/**TESTPOINT: init via K_FIFO_DEFINE*/
K_FIFO_DEFINE(kfifo_c);

struct k_fifo fifo_c;

static K_THREAD_STACK_DEFINE(tstack_cancel, STACK_SIZE);
static struct k_thread thread;

static void t_cancel_wait_entry(void *p1, void *p2, void *p3)
{
	k_sleep(K_MSEC(50));
	k_fifo_cancel_wait((struct k_fifo *)p1);
}

static void tfifo_thread_thread(struct k_fifo *pfifo)
{
	k_tid_t tid = k_thread_create(&thread, tstack_cancel, STACK_SIZE,
				      t_cancel_wait_entry, pfifo, NULL, NULL,
				      K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
	uint32_t start_t = k_uptime_get_32();
	void *ret = k_fifo_get(pfifo, K_MSEC(500));
	uint32_t dur = k_uptime_get_32() - start_t;

	/* While we observed the side effect of the last statement
	 * ( call to k_fifo_cancel_wait) of the thread, it's not fact
	 * that it returned, within the thread. Then it may happen
	 * that the test runner below will try to create another
	 * thread in the same stack space, then 1st thread returns
	 * from the call, leading to crash.
	 */
	k_thread_abort(tid);
	zassert_is_null(ret,
			"k_fifo_get didn't get 'timeout expired' status");
	/* 80 includes generous fuzz factor as k_sleep() will add an extra
	 * tick for non-tickless systems, and we may cross another tick
	 * boundary while doing this. We just want to ensure we didn't
	 * hit the timeout anyway.
	 */
	zassert_true(dur < 80,
		     "k_fifo_get didn't get cancelled in expected timeframe");
}

/**
 * @addtogroup tests_kernel_fifo
 * @{
 */

/**
 * @brief Verify k_fifo_cancel_wait() wakes a pending getter with NULL.
 *
 * @details
 * A thread blocked in k_fifo_get() with a long timeout must return immediately
 * with NULL when another thread calls k_fifo_cancel_wait() on that FIFO, rather
 * than waiting for its own timeout to expire. The test confirms both the NULL
 * return and that it happened well before the 500 ms get timeout.
 *
 * Test steps:
 * - Start a helper thread that sleeps briefly then calls k_fifo_cancel_wait().
 * - In the main thread, call k_fifo_get() with a 500 ms timeout and time it.
 * - Verify the get returned NULL and far sooner than its timeout.
 * - Repeat for a statically defined FIFO.
 *
 * Expected result:
 * - k_fifo_get() returns NULL promptly due to the cancel, not the timeout.
 *
 * @see k_fifo_cancel_wait()
 * @see k_fifo_get()
 * @verifies ZEP-SRS-24-2
 */
ZTEST(fifo_api_1cpu, test_fifo_cancel_wait)
{
	/**TESTPOINT: init via k_fifo_init*/
	k_fifo_init(&fifo_c);
	tfifo_thread_thread(&fifo_c);

	/**TESTPOINT: test K_FIFO_DEFINEed fifo*/
	tfifo_thread_thread(&kfifo_c);
}

static K_THREAD_STACK_ARRAY_DEFINE(tstack_order, 3, STACK_SIZE);
static struct k_thread order_threads[3];
/** Order in which the waiters of test_fifo_cancel_wait_order were released. */
static k_tid_t cancel_order[3];
static atomic_t cancel_count;

static void t_cancel_order_entry(void *p1, void *p2, void *p3)
{
	zassert_is_null(k_fifo_get((struct k_fifo *)p1, K_MSEC(1000)),
			"waiter got an item instead of the cancellation");

	cancel_order[atomic_inc(&cancel_count)] = k_current_get();
}

/**
 * @brief Verify cancel wait releases the highest-priority, longest-waiting thread.
 *
 * @details
 * Each k_fifo_cancel_wait() call releases exactly one blocked getter: the
 * highest-priority one, and among waiters of equal priority the one that
 * has waited the longest.
 *
 * Test steps:
 * - Block two equal-priority getters on an empty FIFO in a known order,
 *   then a third getter with higher priority.
 * - Cancel the wait three times, letting each released thread run.
 * - Record the order in which the waiters were released.
 *
 * Expected result:
 * - The high-priority waiter is released first although it arrived last,
 *   then the equal-priority waiters in the order they started waiting.
 *
 * @see k_fifo_cancel_wait()
 * @see k_fifo_get()
 * @verifies ZEP-SRS-24-2
 */
ZTEST(fifo_api_1cpu, test_fifo_cancel_wait_order)
{
	k_fifo_init(&fifo_c);
	atomic_clear(&cancel_count);

	/* Two equal-priority waiters pend first, in a known order... */
	k_tid_t first = k_thread_create(&order_threads[0], tstack_order[0], STACK_SIZE,
					t_cancel_order_entry, &fifo_c, NULL, NULL,
					K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	k_msleep(10);
	k_tid_t second = k_thread_create(&order_threads[1], tstack_order[1], STACK_SIZE,
					 t_cancel_order_entry, &fifo_c, NULL, NULL,
					 K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	k_msleep(10);
	/* ...then a higher-priority waiter pends last. */
	k_tid_t highest = k_thread_create(&order_threads[2], tstack_order[2], STACK_SIZE,
					  t_cancel_order_entry, &fifo_c, NULL, NULL,
					  K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_msleep(10);

	for (int i = 0; i < 3; i++) {
		k_fifo_cancel_wait(&fifo_c);
		k_msleep(10);
		/* Each cancel must have released exactly one more waiter. */
		zassert_equal(atomic_get(&cancel_count), i + 1,
			      "one cancel released the wrong number of waiters");
	}

	zassert_equal(k_thread_join(first, K_MSEC(100)), 0);
	zassert_equal(k_thread_join(second, K_MSEC(100)), 0);
	zassert_equal(k_thread_join(highest, K_MSEC(100)), 0);

	zassert_equal(atomic_get(&cancel_count), 3, "a waiter was not released");

	/* Priority wins over waiting time... */
	zassert_equal(cancel_order[0], highest, "first cancel bypassed the priority order");
	/* ...and equal priorities are released longest-waiting first. */
	zassert_equal(cancel_order[1], first, "tie not broken by waiting time");
	zassert_equal(cancel_order[2], second, "last cancel released the wrong waiter");
}

/**
 * @}
 */
