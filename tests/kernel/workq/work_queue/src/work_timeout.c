/*
 * Copyright (c) 2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define TEST_WORK_TIMEOUT_MS     100
#define TEST_WORK_DURATION_MS    (TEST_WORK_TIMEOUT_MS / 2)
#define TEST_WORK_DELAY          K_MSEC(TEST_WORK_DURATION_MS * 6)
#define TEST_WORK_BLOCKING_DELAY K_MSEC(TEST_WORK_TIMEOUT_MS * 2)

static struct k_work_q test_workq;
static K_KERNEL_STACK_DEFINE(test_workq_stack, CONFIG_MAIN_STACK_SIZE);

static void test_work_handler(struct k_work *work)
{
	k_msleep(TEST_WORK_DURATION_MS);
}

static K_WORK_DEFINE(test_work0, test_work_handler);
static K_WORK_DEFINE(test_work1, test_work_handler);
static K_WORK_DEFINE(test_work2, test_work_handler);
static K_WORK_DEFINE(test_work3, test_work_handler);

static void test_work_handler_blocking(struct k_work *work)
{
	k_sleep(K_FOREVER);
}

static K_WORK_DEFINE(test_work_blocking, test_work_handler_blocking);

static void *test_setup(void)
{
	const struct k_work_queue_config config = {
		.name = "sysworkq",
		.no_yield = false,
		.essential = false,
		.work_timeout_ms = TEST_WORK_TIMEOUT_MS,
	};

	k_work_queue_start(&test_workq,
			   test_workq_stack,
			   K_KERNEL_STACK_SIZEOF(test_workq_stack),
			   0,
			   &config);

	return NULL;
}

ZTEST_SUITE(workqueue_work_timeout, NULL, test_setup, NULL, NULL, NULL);

/**
 * @brief Verify a work queue thread is aborted when a work item exceeds the
 * configured timeout.
 *
 * @details
 * A work queue configured with a work timeout monitors how long each work item
 * handler runs. This test submits several short items (which must not trip the
 * timeout) followed by a blocking item that runs forever, and confirms the work
 * queue thread is aborted only when work timeout monitoring is enabled.
 *
 * Test steps:
 * - Submit several work items that each run for less than the timeout.
 * - Confirm the work queue thread is not aborted while processing them.
 * - Submit a work item whose handler blocks forever.
 * - Join the work queue thread.
 *
 * Expected result:
 * - With CONFIG_WORKQUEUE_WORK_TIMEOUT enabled the thread is aborted (join
 *   returns 0); otherwise the join times out with -EAGAIN.
 *
 * @see k_work_queue_start()
 * @see k_work_submit_to_queue()
 * @ingroup kernel_workqueue_tests
 */
ZTEST(workqueue_work_timeout, test_workq_work_timeout)
{
	int ret;

	/* Submit multiple items which take less time than TEST_WORK_TIMEOUT_MS each */
	zassert_equal(k_work_submit_to_queue(&test_workq, &test_work0), 1);
	zassert_equal(k_work_submit_to_queue(&test_workq, &test_work1), 1);
	zassert_equal(k_work_submit_to_queue(&test_workq, &test_work2), 1);
	zassert_equal(k_work_submit_to_queue(&test_workq, &test_work3), 1);

	/*
	 * Submitted items takes longer than TEST_WORK_TIMEOUT_MS, but each item takes
	 * less time than TEST_WORK_DELAY so workqueue thread will not be aborted.
	 */
	zassert_equal(k_thread_join(test_workq.thread_id, TEST_WORK_DELAY), -EAGAIN);

	/* Submit single item which takes longer than TEST_WORK_TIMEOUT_MS */
	zassert_equal(k_work_submit_to_queue(&test_workq, &test_work_blocking), 1);

	/*
	 * Submitted item shall cause the work to time out and the workqueue thread be
	 * aborted if CONFIG_WORKQUEUE_WORK_TIMEOUT is enabled.
	 */
	ret = k_thread_join(test_workq.thread_id, TEST_WORK_BLOCKING_DELAY);
	if (IS_ENABLED(CONFIG_WORKQUEUE_WORK_TIMEOUT)) {
		struct k_work_sync sync;

		zassert_equal(ret, 0);

		/* After timeout abort, the queue must be stopped: new submissions
		 * and drains fail with -ENODEV, stop returns -EALREADY, and
		 * flushing the aborted work item does not block.
		 */
		zassert_equal(k_work_busy_get(&test_work_blocking), 0);
		zassert_equal(k_work_submit_to_queue(&test_workq, &test_work0), -ENODEV);
		zassert_equal(k_work_queue_stop(&test_workq, K_NO_WAIT), -EALREADY);
		zassert_equal(k_work_queue_drain(&test_workq, false), -ENODEV);
		zassert_equal(k_work_queue_drain(&test_workq, true), -ENODEV);
		zassert_false(k_work_flush(&test_work_blocking, &sync));
	} else {
		zassert_equal(ret, -EAGAIN);
	}
}

#if defined(CONFIG_WORKQUEUE_WORK_TIMEOUT)
static struct k_work_q waiter_workq;
static K_KERNEL_STACK_DEFINE(waiter_workq_stack, CONFIG_MAIN_STACK_SIZE);

static K_THREAD_STACK_DEFINE(flush_running_stack, CONFIG_MAIN_STACK_SIZE);
static K_THREAD_STACK_DEFINE(flush_queued_stack, CONFIG_MAIN_STACK_SIZE);
static K_THREAD_STACK_DEFINE(cancel_running_stack, CONFIG_MAIN_STACK_SIZE);
static K_THREAD_STACK_DEFINE(drain_stack, CONFIG_MAIN_STACK_SIZE);

static K_SEM_DEFINE(blocking_started_sem, 0, 1);
static K_SEM_DEFINE(restarted_ran_sem, 0, 1);
static bool queued_item_ran;

static void blocking_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_sem_give(&blocking_started_sem);
	k_sleep(K_FOREVER);
}

static void queued_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	queued_item_ran = true;
}

static void restarted_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_sem_give(&restarted_ran_sem);
}

static K_WORK_DEFINE(waiter_blocking_work, blocking_work_handler);
static K_WORK_DEFINE(waiter_queued_work, queued_work_handler);
static K_WORK_DEFINE(waiter_restarted_work, restarted_work_handler);

static bool flush_running_res;
static bool flush_queued_res;
static bool cancel_running_res;
static int drain_res;

static void flush_running_entry(void *p1, void *p2, void *p3)
{
	struct k_work_sync sync;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	flush_running_res = k_work_flush(&waiter_blocking_work, &sync);
}

static void flush_queued_entry(void *p1, void *p2, void *p3)
{
	struct k_work_sync sync;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	flush_queued_res = k_work_flush(&waiter_queued_work, &sync);
}

static void cancel_running_entry(void *p1, void *p2, void *p3)
{
	struct k_work_sync sync;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	cancel_running_res = k_work_cancel_sync(&waiter_blocking_work, &sync);
}

static void drain_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	drain_res = k_work_queue_drain(&waiter_workq, true);
}

/**
 * @brief Verify pending flush, cancel, and drain waiters are released when a
 * work timeout aborts the work queue thread, and that the queue can be
 * restarted afterwards.
 */
ZTEST(workqueue_work_timeout, test_workq_work_timeout_releases_waiters)
{
	static struct k_thread flush_running_thread;
	static struct k_thread flush_queued_thread;
	static struct k_thread cancel_running_thread;
	static struct k_thread drain_thread;
	const struct k_work_queue_config config = {
		.name = "waiter_workq",
		.no_yield = false,
		.essential = false,
		.work_timeout_ms = TEST_WORK_TIMEOUT_MS,
	};
	int prio = k_thread_priority_get(k_current_get());

	queued_item_ran = false;
	k_work_queue_init(&waiter_workq);
	k_work_queue_start(&waiter_workq, waiter_workq_stack,
			   K_KERNEL_STACK_SIZEOF(waiter_workq_stack), prio - 1, &config);

	zassert_equal(k_work_submit_to_queue(&waiter_workq, &waiter_blocking_work), 1);
	zassert_ok(k_sem_take(&blocking_started_sem, K_MSEC(TEST_WORK_TIMEOUT_MS)));

	/* Queue a second work item behind the blocked item. */
	zassert_equal(k_work_submit_to_queue(&waiter_workq, &waiter_queued_work), 1);

	/* Start threads blocking on flush, cancel_sync, and drain before the
	 * work timeout expires.
	 */
	k_thread_create(&flush_running_thread, flush_running_stack,
			K_THREAD_STACK_SIZEOF(flush_running_stack),
			flush_running_entry, NULL, NULL, NULL, prio - 1, 0, K_NO_WAIT);
	k_thread_create(&flush_queued_thread, flush_queued_stack,
			K_THREAD_STACK_SIZEOF(flush_queued_stack),
			flush_queued_entry, NULL, NULL, NULL, prio - 1, 0, K_NO_WAIT);
	k_thread_create(&cancel_running_thread, cancel_running_stack,
			K_THREAD_STACK_SIZEOF(cancel_running_stack),
			cancel_running_entry, NULL, NULL, NULL, prio - 1, 0, K_NO_WAIT);
	k_thread_create(&drain_thread, drain_stack,
			K_THREAD_STACK_SIZEOF(drain_stack),
			drain_entry, NULL, NULL, NULL, prio - 1, 0, K_NO_WAIT);

	/* Wait for the work timeout to abort the work queue thread and verify
	 * all waiter threads are released without deadlocking.
	 */
	zassert_ok(k_thread_join(waiter_workq.thread_id, TEST_WORK_BLOCKING_DELAY));
	zassert_ok(k_thread_join(&flush_running_thread, TEST_WORK_BLOCKING_DELAY));
	zassert_ok(k_thread_join(&flush_queued_thread, TEST_WORK_BLOCKING_DELAY));
	zassert_ok(k_thread_join(&cancel_running_thread, TEST_WORK_BLOCKING_DELAY));
	zassert_ok(k_thread_join(&drain_thread, TEST_WORK_BLOCKING_DELAY));

	zassert_true(flush_running_res);
	zassert_true(flush_queued_res);
	zassert_true(cancel_running_res);
	zassert_equal(drain_res, -ENODEV);
	zassert_false(queued_item_ran);
	zassert_equal(k_work_busy_get(&waiter_blocking_work), 0);
	zassert_equal(k_work_busy_get(&waiter_queued_work), 0);
	zassert_equal(k_work_submit_to_queue(&waiter_workq, &waiter_restarted_work), -ENODEV);

	/* Verify the queue can be cleanly restarted after timeout abort. */
	k_work_queue_start(&waiter_workq, waiter_workq_stack,
			   K_KERNEL_STACK_SIZEOF(waiter_workq_stack), prio - 1, &config);
	zassert_equal(k_work_submit_to_queue(&waiter_workq, &waiter_restarted_work), 1);
	zassert_ok(k_sem_take(&restarted_ran_sem, TEST_WORK_BLOCKING_DELAY));

	zassert_true(k_work_queue_drain(&waiter_workq, true) >= 0);
	zassert_ok(k_work_queue_stop(&waiter_workq, TEST_WORK_BLOCKING_DELAY));
}
#endif /* defined(CONFIG_WORKQUEUE_WORK_TIMEOUT) */
