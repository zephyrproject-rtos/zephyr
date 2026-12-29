/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/workqs/fifo.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(workq_tests, LOG_LEVEL_DBG);

#define WORKQ_TEST_STACK_SIZE 2048

WORKQ_FIFO_DEFINE(test_define_workq);
WORKQ_FIFO_THREAD_DEFINE(test_define_wqt, test_define_workq, WORKQ_TEST_STACK_SIZE, 0);

struct container {
	struct workq_fifo_work item;
	struct k_sem *sem;
};

static void work_fn(struct work_base *item)
{
	struct container *c = CONTAINER_OF(item, struct container, item.base);

	k_sem_give(c->sem);
	k_free(c);
}

ZTEST(basic, test_macro_defined_workq)
{
	zassert_true(test_define_workq.engine.flags == WORKQ_FLAG_OPEN, "workq should be open");
	zassert_true(test_define_wqt.running,
			"workq thread should be running");
	zassert_true(workq_fifo_run(&test_define_workq, K_NO_WAIT) == -EAGAIN,
			"workq have no work, should return -EAGAIN");

	zassert_true(workq_fifo_thread_start(&test_define_wqt) == -EALREADY,
			"workq thread already started, should return -EALREADY");
	zassert_true(workq_fifo_thread_stop(&test_define_wqt, K_MSEC(10)) == 0,
			"workq thread should stop");
}

ZTEST(basic, test_setup)
{
	struct k_work_q oq;
	struct workq_fifo q;
	struct workq_thread wqt;

	LOG_INF("----------------------------");
	LOG_INF("sizeof k_work %zu", sizeof(struct k_work));
	LOG_INF("sizeof k_work_delayable %zu", sizeof(struct k_work_delayable));
	LOG_INF("sizeof k_workq %zu", sizeof(struct k_work_q));
	LOG_INF("----------------------------");
	LOG_INF("sizeof work %zu", sizeof(struct workq_fifo_work));
	LOG_INF("sizeof q %zu", sizeof(struct workq_fifo));
	LOG_INF("sizeof wqt %zu", sizeof(struct workq_thread));
	LOG_INF("----------------------------");
	LOG_INF("sizeof workq.flags %zu", sizeof(q.engine.flags));
	LOG_INF("sizeof workq.lock %zu", sizeof(q.engine.lock));
	LOG_INF("sizeof workq.timeout %zu", sizeof(q.engine.timeout));
	LOG_INF("sizeof workq.running %zu", sizeof(q.engine.running));
	LOG_INF("sizeof workq.pending %zu", sizeof(q.engine.pending));
	LOG_INF("sizeof workq.delayed %zu", sizeof(q.engine.delayed));
	LOG_INF("sizeof workq.idle %zu", sizeof(q.engine.idle));
	LOG_INF("sizeof workq.drain %zu", sizeof(q.engine.drain));
	LOG_INF("----------------------------");
	LOG_INF("sizeof wqt.stop %zu", sizeof(wqt.stop));
	LOG_INF("sizeof wqt.wq %zu", sizeof(wqt.wq));
	LOG_INF("sizeof wqt.running %zu", sizeof(wqt.running));
	LOG_INF("sizeof wqt.cfg %zu", sizeof(wqt.cfg));
	LOG_INF("sizeof wqt.thread %zu", sizeof(wqt.thread));
	LOG_INF("sizeof wqt.stack %zu", sizeof(wqt.stack));
	LOG_INF("sizeof wqt.stack_size %zu", sizeof(wqt.stack_size));
	LOG_INF("----------------------------");
	LOG_INF("sizeof k_work_q.flags %zu", sizeof(oq.flags));
	LOG_INF("sizeof k_work_q.thread %zu", sizeof(oq.thread));
	LOG_INF("sizeof k_work_q.thread_id %zu", sizeof(oq.thread_id));
	LOG_INF("sizeof k_work_q.pending %zu", sizeof(oq.pending));
	LOG_INF("sizeof k_work_q.notifyq %zu", sizeof(oq.notifyq));
	LOG_INF("sizeof k_work_q.drainq %zu", sizeof(oq.drainq));
	LOG_INF("----------------------------");

	workq_fifo_init(&q);
	zassert_true(workq_fifo_run(&q, K_NO_WAIT) == -EAGAIN,
			"workq have no work, should return -EAGAIN");
}

ZTEST(basic, test_submit)
{
	struct workq_fifo q;
	struct k_sem sem;
	struct container *c;

	k_sem_init(&sem, 0, 3);
	workq_fifo_init(&q);

	for (size_t i = 0; i < 3; i++) {
		c = k_malloc(sizeof(struct container));
		zassert_not_null(c, "Failed to allocate memory for container");
		c->sem = &sem;
		workq_fifo_work_init(&c->item, work_fn);
		zassert_true(workq_fifo_submit(&q, &c->item) == 0, "workq_fifo_submit failed");
	}
	for (size_t i = 0; i < 3; i++) {
		zassert_ok(workq_fifo_run(&q, K_NO_WAIT), "workq_fifo_run failed");
		zassert_ok(k_sem_take(&sem, K_NO_WAIT), "work_fn not called");
	}
}

ZTEST(basic, test_submit_delayed)
{
	struct workq_fifo q;
	struct k_sem sem;
	struct container *c;

	workq_fifo_init(&q);
	k_sem_init(&sem, 0, 3);

	for (size_t i = 0; i < 3; i++) {
		c = k_malloc(sizeof(struct container));
		zassert_not_null(c, "Failed to allocate memory for container");
		workq_fifo_work_init(&c->item, work_fn);
		c->sem = &sem;
		zassert_true(workq_fifo_delayed_submit(&q, &c->item, K_MSEC(10 + i*10)) == 0,
				"workq_fifo_submit failed");
	}

	for (size_t i = 0; i < 3; i++) {
		zassert_ok(workq_fifo_run(&q, K_MSEC(50)), "workq_fifo_run failed");
		zassert_ok(k_sem_take(&sem, K_NO_WAIT), "work_fn not called");
	}
}

ZTEST(basic, test_cancel)
{
	struct workq_fifo q;
	struct k_sem sem;
	struct container *c;

	workq_fifo_init(&q);
	k_sem_init(&sem, 0, 1);

	c = k_malloc(sizeof(struct container));
	zassert_not_null(c, "Failed to allocate memory for container");
	c->sem = &sem;
	workq_fifo_work_init(&c->item, work_fn);

	zassert_true(workq_fifo_delayed_submit(&q, &c->item, K_MSEC(50)) == 0,
			"workq_fifo_submit failed");
	zassert_ok(workq_fifo_cancel(&q, &c->item), "workq_fifo_cancel failed");
	zassert_true(workq_fifo_run(&q, K_MSEC(100)) == -EAGAIN, "workq_fifo_run should timeout");
	zassert_not_ok(k_sem_take(&sem, K_NO_WAIT), "work_fn called?");
}

static void work_fn_nonfree(struct work_base *item)
{
	LOG_DBG("%s called", __func__);
}

static struct k_sem started_sem;
static struct k_sem block_sem;

static void work_fn_block(struct work_base *item)
{
	k_sem_give(&started_sem);
	k_sem_take(&block_sem, K_SECONDS(1));
}

K_THREAD_STACK_DEFINE(stack, WORKQ_TEST_STACK_SIZE);
K_THREAD_STACK_DEFINE(busy_stack, WORKQ_TEST_STACK_SIZE);
ZTEST(basic, test_drain)
{
	struct workq_thread wqt;
	struct workq_fifo q;
	struct workq_fifo_work item;
	struct workq_fifo_work item2;

	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_nonfree);
	workq_fifo_work_init(&item2, work_fn_nonfree);
	workq_fifo_thread_init(&wqt, &q, stack, K_THREAD_STACK_SIZEOF(stack), NULL);

	zassert_ok(workq_fifo_thread_start(&wqt), "workq_fifo_thread_start failed");
	zassert_ok(workq_fifo_delayed_submit(&q, &item, K_MSEC(500)), "workq_fifo_submit failed");
	zassert_true(-EAGAIN == workq_fifo_drain(&q, K_MSEC(200)), "workq_fifo_drain failed");
	zassert_ok(workq_fifo_drain(&q, K_MSEC(350)), "workq_fifo_drain failed");

	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)), "Failed to stop workq thread");
}

ZTEST(basic, test_reschedule)
{
	struct workq_thread wqt;
	struct workq_fifo_work item;
	struct workq_fifo q;

	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_nonfree);
	workq_fifo_thread_init(&wqt, &q, stack, K_THREAD_STACK_SIZEOF(stack), NULL);

	zassert_ok(workq_fifo_thread_start(&wqt), "workq_fifo_thread_start failed");
	zassert_ok(workq_fifo_delayed_submit(&q, &item, K_MSEC(500)), "workq_fifo_submit failed");
	zassert_ok(workq_fifo_reschedule(&q, &item, K_MSEC(100)), "workq_fifo_reschedule failed");
	zassert_ok(workq_fifo_drain(&q, K_MSEC(200)), "workq_fifo_drain failed");

	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)), "Failed to stop workq thread");
}

ZTEST(basic, test_open_close)
{
	struct workq_fifo q;
	struct k_sem sem;
	struct container *c;

	k_sem_init(&sem, 0, 1);
	c = k_malloc(sizeof(struct container));
	zassert_not_null(c, "Failed to allocate memory for container");
	c->sem = &sem;
	workq_fifo_work_init(&c->item, work_fn);

	workq_fifo_init(&q);

	workq_fifo_close(&q);
	zassert_true(-EAGAIN == workq_fifo_submit(&q, &c->item),
			"workq_fifo_submit should fail when closed");

	workq_fifo_open(&q);
	zassert_ok(workq_fifo_submit(&q, &c->item), "workq_fifo_open failed");
	zassert_ok(workq_fifo_run(&q, K_MSEC(100)),
			"workq_fifo_run should have successfully run the work");
	zassert_ok(k_sem_take(&sem, K_NO_WAIT), "work_fn not called");
}

ZTEST(basic, test_freeze_thaw)
{
	struct workq_fifo q;
	struct k_sem sem, sem2;
	struct container *c, *c2;

	k_sem_init(&sem, 0, 1);
	c = k_malloc(sizeof(struct container));
	zassert_not_null(c, "Failed to allocate memory for container");
	c->sem = &sem;
	workq_fifo_work_init(&c->item, work_fn);

	workq_fifo_init(&q);
	zassert_ok(workq_fifo_delayed_submit(&q, &c->item, K_MSEC(50)), "workq_fifo_submit failed");
	workq_fifo_freeze(&q);

	/* Sleep a bit to make sure the work would(c) have been executed if it wasn't frozen */
	k_msleep(100);
	/* Sleep a bit more to make sure the work(c) would have been executed if it wasn't frozen */
	k_msleep(100);

	c2 = k_malloc(sizeof(struct container));
	zassert_not_null(c2, "Failed to allocate memory for container");
	k_sem_init(&sem2, 0, 1);
	c2->sem = &sem2;
	workq_fifo_work_init(&c2->item, work_fn);
	zassert_ok(workq_fifo_submit(&q, &c2->item), "workq_fifo_submit failed");
	zassert_ok(workq_fifo_run(&q, K_MSEC(100)),
			"workq_fifo_run should have successfully run the work");
	zassert_ok(k_sem_take(&sem2, K_NO_WAIT), "work_fn not called");
	zassert_not_ok(k_sem_take(&sem, K_NO_WAIT),
		"work_fn should not have been called for frozen work");
	k_msleep(100);
	zassert_true(workq_fifo_submit(&q, &c->item) == -EALREADY,
			"work should already be submitted");
	workq_fifo_thaw(&q);
	zassert_ok(workq_fifo_run(&q, K_MSEC(10)),
			"workq_fifo_run should have successfully run the work");
	zassert_ok(k_sem_take(&sem, K_NO_WAIT), "work_fn not called");
}

ZTEST(basic, test_submit_already)
{
	struct workq_fifo q;
	struct workq_fifo_work item;

	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_nonfree);

	zassert_ok(workq_fifo_submit(&q, &item), "first submit should succeed");
	zassert_equal(-EALREADY, workq_fifo_submit(&q, &item),
			"resubmit of a pending item should return -EALREADY");
	zassert_ok(workq_fifo_run(&q, K_NO_WAIT), "workq_fifo_run failed");
}

ZTEST(basic, test_cancel_enoent)
{
	struct workq_fifo q;
	struct workq_fifo_work item;

	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_nonfree);

	zassert_equal(-ENOENT, workq_fifo_cancel(&q, &item),
			"cancel of an unknown item should return -ENOENT");
}

ZTEST(basic, test_cancel_running)
{
	struct workq_thread wqt;
	struct workq_fifo q;
	struct workq_fifo_work item;

	k_sem_init(&started_sem, 0, 1);
	k_sem_init(&block_sem, 0, 1);
	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_block);
	workq_fifo_thread_init(&wqt, &q, busy_stack, K_THREAD_STACK_SIZEOF(busy_stack), NULL);

	zassert_ok(workq_fifo_thread_start(&wqt), "workq_fifo_thread_start failed");
	zassert_ok(workq_fifo_submit(&q, &item), "workq_fifo_submit failed");
	zassert_ok(k_sem_take(&started_sem, K_MSEC(100)), "work did not start");

	zassert_equal(-ENOENT, workq_fifo_cancel(&q, &item),
			"cancel of a running item should return -ENOENT");

	k_sem_give(&block_sem);
	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)), "Failed to stop workq thread");
}

ZTEST(basic, test_closed_delayed_submit)
{
	struct workq_fifo q;
	struct workq_fifo_work item;

	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_nonfree);
	workq_fifo_close(&q);

	zassert_equal(-EAGAIN, workq_fifo_delayed_submit(&q, &item, K_MSEC(10)),
			"workq_fifo_delayed_submit on a closed queue should return -EAGAIN");
	zassert_equal(-EAGAIN, workq_fifo_reschedule(&q, &item, K_MSEC(10)),
			"workq_fifo_reschedule on a closed queue should return -EAGAIN");
}

ZTEST(basic, test_stop_idle_worker)
{
	struct workq_thread wqt;
	struct workq_fifo q;

	workq_fifo_init(&q);
	workq_fifo_thread_init(&wqt, &q, stack, K_THREAD_STACK_SIZEOF(stack), NULL);

	zassert_ok(workq_fifo_thread_start(&wqt), "workq_fifo_thread_start failed");
	k_msleep(10); /* let the worker block waiting for work */

	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)),
			"stopping an idle worker should succeed");
	zassert_false(wqt.running, "thread should not be marked running after stop");
}

ZTEST(basic, test_thaw_not_frozen)
{
	struct workq_fifo q;
	struct workq_fifo_work item;

	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_nonfree);

	workq_fifo_thaw(&q);

	zassert_ok(workq_fifo_submit(&q, &item), "queue should stay usable after thaw");
	zassert_ok(workq_fifo_run(&q, K_NO_WAIT), "workq_fifo_run failed");
}

static struct k_sem drained_sem;

static void drain_fn(void *arg1, void *arg2, void *arg3)
{
	if (workq_fifo_drain(arg1, K_FOREVER) == 0) {
		k_sem_give(&drained_sem);
	}
}

ZTEST(basic, test_cancel_wakes_drain)
{
	struct k_thread drainer;
	struct workq_fifo q;
	struct workq_fifo_work item;

	k_sem_init(&drained_sem, 0, 1);
	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_nonfree);

	zassert_ok(workq_fifo_delayed_submit(&q, &item, K_SECONDS(10)),
			"workq_fifo_delayed_submit failed");
	k_thread_create(&drainer, stack, K_THREAD_STACK_SIZEOF(stack), drain_fn, &q, NULL, NULL,
			0, 0, K_NO_WAIT);
	k_msleep(10);
	zassert_not_ok(k_sem_take(&drained_sem, K_NO_WAIT),
			"drain should block while an item is delayed");

	zassert_ok(workq_fifo_cancel(&q, &item), "workq_fifo_cancel failed");
	zassert_ok(k_sem_take(&drained_sem, K_MSEC(100)), "cancel should wake the drainer");
	zassert_ok(k_thread_join(&drainer, K_MSEC(100)), "drainer did not exit");
}

ZTEST(basic, test_restart)
{
	struct workq_thread wqt;
	struct workq_fifo q;
	struct workq_fifo_work item;

	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_nonfree);
	workq_fifo_thread_init(&wqt, &q, stack, K_THREAD_STACK_SIZEOF(stack), NULL);

	zassert_ok(workq_fifo_thread_start(&wqt), "workq_fifo_thread_start failed");
	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)), "Failed to stop workq thread");
	zassert_ok(workq_fifo_thread_start(&wqt), "restart after stop should succeed");

	zassert_ok(workq_fifo_submit(&q, &item), "workq_fifo_submit failed");
	zassert_ok(workq_fifo_drain(&q, K_MSEC(100)), "restarted worker should run the work");

	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)), "Failed to stop workq thread");
}

ZTEST(basic, test_stop_timeout_blocks_start)
{
	struct workq_thread wqt;
	struct workq_fifo q;
	struct workq_fifo_work item;

	k_sem_init(&started_sem, 0, 1);
	k_sem_init(&block_sem, 0, 1);
	workq_fifo_init(&q);
	workq_fifo_work_init(&item, work_fn_block);
	workq_fifo_thread_init(&wqt, &q, busy_stack, K_THREAD_STACK_SIZEOF(busy_stack), NULL);

	zassert_ok(workq_fifo_thread_start(&wqt), "workq_fifo_thread_start failed");
	zassert_ok(workq_fifo_submit(&q, &item), "workq_fifo_submit failed");
	zassert_ok(k_sem_take(&started_sem, K_MSEC(100)), "work did not start");

	zassert_equal(-EAGAIN, workq_fifo_thread_stop(&wqt, K_MSEC(10)),
			"stop should time out while the callback is blocked");
	zassert_equal(-EALREADY, workq_fifo_thread_start(&wqt),
			"start should be refused until stop has succeeded");

	k_sem_give(&block_sem);
	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)), "Failed to stop workq thread");
	zassert_ok(workq_fifo_thread_start(&wqt), "start after a completed stop should succeed");
	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)), "Failed to stop workq thread");
}

ZTEST(basic, test_stop_leaves_work_queued)
{
	struct workq_thread wqt;
	struct workq_fifo q;
	struct workq_fifo_work blocker;
	struct workq_fifo_work item;

	k_sem_init(&started_sem, 0, 1);
	k_sem_init(&block_sem, 0, 1);
	workq_fifo_init(&q);
	workq_fifo_work_init(&blocker, work_fn_block);
	workq_fifo_work_init(&item, work_fn_nonfree);
	workq_fifo_thread_init(&wqt, &q, busy_stack, K_THREAD_STACK_SIZEOF(busy_stack), NULL);

	zassert_ok(workq_fifo_thread_start(&wqt), "workq_fifo_thread_start failed");
	zassert_ok(workq_fifo_submit(&q, &blocker), "workq_fifo_submit failed");
	zassert_ok(k_sem_take(&started_sem, K_MSEC(100)), "work did not start");
	zassert_ok(workq_fifo_submit(&q, &item), "workq_fifo_submit failed");

	zassert_equal(-EBUSY, workq_fifo_thread_stop(&wqt, K_NO_WAIT),
			"stop should not complete while the callback is blocked");
	k_sem_give(&block_sem);
	zassert_ok(workq_fifo_thread_stop(&wqt, K_MSEC(100)), "Failed to stop workq thread");

	zassert_ok(workq_fifo_run(&q, K_NO_WAIT), "queued work should survive the stop");
	zassert_equal(-EAGAIN, workq_fifo_run(&q, K_NO_WAIT), "queue should be empty");
}

ZTEST(basic, test_pop)
{
	struct workq_fifo q;
	struct workq_fifo_work items[4];

	workq_fifo_init(&q);
	zassert_is_null(workq_fifo_pop(&q), "empty queue should return NULL");

	for (size_t i = 0; i < ARRAY_SIZE(items); i++) {
		workq_fifo_work_init(&items[i], work_fn_nonfree);
	}

	zassert_ok(workq_fifo_delayed_submit(&q, &items[3], K_SECONDS(20)), "submit failed");
	zassert_ok(workq_fifo_delayed_submit(&q, &items[2], K_SECONDS(10)), "submit failed");
	zassert_ok(workq_fifo_submit(&q, &items[0]), "submit failed");
	zassert_ok(workq_fifo_submit(&q, &items[1]), "submit failed");

	for (size_t i = 0; i < ARRAY_SIZE(items); i++) {
		zassert_equal_ptr(&items[i], workq_fifo_pop(&q), "wrong item at %zu", i);
	}

	zassert_is_null(workq_fifo_pop(&q), "queue should be empty");
	zassert_ok(workq_fifo_drain(&q, K_NO_WAIT), "popped queue should be idle");
	zassert_ok(workq_fifo_submit(&q, &items[0]), "popped item should be reusable");
	zassert_equal_ptr(&items[0], workq_fifo_pop(&q), "resubmitted item not returned");
}

ZTEST(basic, test_pop_rearms_delayed)
{
	struct workq_fifo q;
	struct workq_fifo_work first;
	struct workq_fifo_work second;

	workq_fifo_init(&q);
	workq_fifo_work_init(&first, work_fn_nonfree);
	workq_fifo_work_init(&second, work_fn_nonfree);

	zassert_ok(workq_fifo_delayed_submit(&q, &first, K_MSEC(20)), "submit failed");
	zassert_ok(workq_fifo_delayed_submit(&q, &second, K_MSEC(50)), "submit failed");
	zassert_equal_ptr(&first, workq_fifo_pop(&q), "earliest delayed item not returned");

	zassert_ok(workq_fifo_run(&q, K_MSEC(200)), "remaining delayed item should run");
	zassert_equal(-EAGAIN, workq_fifo_run(&q, K_NO_WAIT), "popped item should not run");
}

ZTEST(basic, test_system_workq)
{
	struct workq_fifo_work item;

	k_sem_init(&started_sem, 0, 1);
	k_sem_init(&block_sem, 1, 1);
	workq_fifo_work_init(&item, work_fn_block);

	zassert_ok(workq_fifo_submit(&sys_workq_fifo, &item), "workq_fifo_submit failed");
	zassert_ok(k_sem_take(&started_sem, K_MSEC(100)), "system queue did not run the work");
	zassert_ok(workq_fifo_drain(&sys_workq_fifo, K_MSEC(100)), "system queue did not drain");
}

ZTEST_SUITE(basic, NULL, NULL, ztest_simple_1cpu_before,
	    ztest_simple_1cpu_after, NULL);
