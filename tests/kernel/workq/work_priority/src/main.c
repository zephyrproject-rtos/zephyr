/*
 * Copyright (c) 2026 Qualcomm Innovation Center, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>

/* Track execution order */
#define MAX_WORK_ITEMS 10
static int execution_order[MAX_WORK_ITEMS];
static int execution_index;
static struct k_sem completion_sem;

/* Work item wrapper to track ID */
struct test_work {
	struct k_work work;
	int id;
	int total_items;
};

/* Work handler that records execution order */
static void work_handler(struct k_work *work)
{
	struct test_work *tw = CONTAINER_OF(work, struct test_work, work);

	execution_order[execution_index] = tw->id;
	execution_index++;
	printk("Work %d executed (priority: %d)\n", tw->id, work->priority);

	/* Signal completion when all items processed */
	if (execution_index >= tw->total_items) {
		k_sem_give(&completion_sem);
	}
}

/* Test basic priority ordering with system work queue */
ZTEST(work_priority, test_basic_priority_ordering)
{
	static struct test_work work[5];

	/* Initialize test state */
	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	/* Initialize work items with different priorities
	 * Higher priority (lower number) should execute first
	 */
	work[0].id = 0;
	work[0].total_items = 5;
	k_work_init_priority(&work[0].work, work_handler, 5); /* Lowest priority */

	work[1].id = 1;
	work[1].total_items = 5;
	k_work_init_priority(&work[1].work, work_handler, 1); /* High priority */

	work[2].id = 2;
	work[2].total_items = 5;
	k_work_init_priority(&work[2].work, work_handler, 3); /* Medium priority */

	work[3].id = 3;
	work[3].total_items = 5;
	k_work_init_priority(&work[3].work, work_handler, 0); /* Highest priority */

	work[4].id = 4;
	work[4].total_items = 5;
	k_work_init_priority(&work[4].work, work_handler, 2); /* Medium-high priority */

	/* Submit all work items quickly to system work queue */
	k_work_submit(&work[0].work);
	k_work_submit(&work[1].work);
	k_work_submit(&work[2].work);
	k_work_submit(&work[3].work);
	k_work_submit(&work[4].work);

	/* Wait for all work to complete */
	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	/* Verify execution order: should be 3, 1, 4, 2, 0 */
	printk("Execution order: ");
	for (int i = 0; i < 5; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	zassert_equal(execution_order[0], 3, "Work 3 (prio 0) should execute first");
	zassert_equal(execution_order[1], 1, "Work 1 (prio 1) should execute second");
	zassert_equal(execution_order[2], 4, "Work 4 (prio 2) should execute third");
	zassert_equal(execution_order[3], 2, "Work 2 (prio 3) should execute fourth");
	zassert_equal(execution_order[4], 0, "Work 0 (prio 5) should execute last");
}

/* Test FIFO ordering for equal priority items */
ZTEST(work_priority, test_equal_priority_fifo)
{
	static struct test_work work[4];

	/* Initialize test state */
	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	/* Initialize all work items with same priority */
	for (int i = 0; i < 4; i++) {
		work[i].id = i;
		work[i].total_items = 4;
		k_work_init_priority(&work[i].work, work_handler, 5);
	}

	/* Submit in order 0, 1, 2, 3 */
	for (int i = 0; i < 4; i++) {
		k_work_submit(&work[i].work);
	}

	/* Wait for all work to complete */
	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	/* With equal priority, should maintain FIFO: 0, 1, 2, 3 */
	printk("FIFO execution order: ");
	for (int i = 0; i < 4; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	for (int i = 0; i < 4; i++) {
		zassert_equal(execution_order[i], i, "FIFO order not maintained");
	}
}

/* Test mixed priority and dynamic submission */
ZTEST(work_priority, test_dynamic_priority_insertion)
{
	static struct test_work work[6];

	/* Initialize test state */
	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	/* Submit items with various priorities at different times */
	work[0].id = 0;
	work[0].total_items = 6;
	k_work_init_priority(&work[0].work, work_handler, 5);
	k_work_submit(&work[0].work);

	work[1].id = 1;
	work[1].total_items = 6;
	k_work_init_priority(&work[1].work, work_handler, 3);
	k_work_submit(&work[1].work);

	work[2].id = 2;
	work[2].total_items = 6;
	k_work_init_priority(&work[2].work, work_handler, 1);
	k_work_submit(&work[2].work);

	work[3].id = 3;
	work[3].total_items = 6;
	k_work_init_priority(&work[3].work, work_handler, 0);
	k_work_submit(&work[3].work);

	work[4].id = 4;
	work[4].total_items = 6;
	k_work_init_priority(&work[4].work, work_handler, 2);
	k_work_submit(&work[4].work);

	work[5].id = 5;
	work[5].total_items = 6;
	k_work_init_priority(&work[5].work, work_handler, 4);
	k_work_submit(&work[5].work);

	/* Wait for all work to complete */
	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	/* Should execute in priority order: 3, 2, 4, 1, 5, 0 */
	printk("Dynamic insertion order: ");
	for (int i = 0; i < 6; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	zassert_equal(execution_order[0], 3, "Highest priority first");
	zassert_equal(execution_order[1], 2, "Second highest priority");
	zassert_equal(execution_order[2], 4, "Third priority");
	zassert_equal(execution_order[3], 1, "Fourth priority");
	zassert_equal(execution_order[4], 5, "Fifth priority");
	zassert_equal(execution_order[5], 0, "Lowest priority last");
}

/* ISR context callback for testing ISR submission */
static void isr_submit_work(const void *param)
{
	struct test_work *tw = (struct test_work *)param;

	k_work_submit(&tw->work);
}

/* Test ISR context submission maintains priority ordering */
ZTEST(work_priority, test_isr_submit_priority)
{
	static struct test_work work[4];

	/* Initialize test state */
	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	/* Initialize work items with different priorities */
	work[0].id = 0;
	work[0].total_items = 4;
	k_work_init_priority(&work[0].work, work_handler, 10);

	work[1].id = 1;
	work[1].total_items = 4;
	k_work_init_priority(&work[1].work, work_handler, 0);

	work[2].id = 2;
	work[2].total_items = 4;
	k_work_init_priority(&work[2].work, work_handler, 5);

	work[3].id = 3;
	work[3].total_items = 4;
	k_work_init_priority(&work[3].work, work_handler, 2);

	/* Submit all work items from ISR context */
	irq_offload(isr_submit_work, &work[0]);
	irq_offload(isr_submit_work, &work[1]);
	irq_offload(isr_submit_work, &work[2]);
	irq_offload(isr_submit_work, &work[3]);

	/* Wait for all work to complete */
	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	/* Verify execution order: should be 1(0), 3(2), 2(5), 0(10) */
	printk("ISR submission order: ");
	for (int i = 0; i < 4; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	zassert_equal(execution_order[0], 1, "Work 1 (prio 0) should execute first");
	zassert_equal(execution_order[1], 3, "Work 3 (prio 2) should execute second");
	zassert_equal(execution_order[2], 2, "Work 2 (prio 5) should execute third");
	zassert_equal(execution_order[3], 0, "Work 0 (prio 10) should execute last");
}

/* Test flush interaction with priority ordering */
ZTEST(work_priority, test_flush_with_priority)
{
	static struct test_work work[3];
	struct k_work_sync sync;

	/* Initialize test state */
	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	/* Initialize work items with different priorities */
	work[0].id = 0;
	work[0].total_items = 3;
	k_work_init_priority(&work[0].work, work_handler, 10);

	work[1].id = 1;
	work[1].total_items = 3;
	k_work_init_priority(&work[1].work, work_handler, 5);

	work[2].id = 2;
	work[2].total_items = 3;
	k_work_init_priority(&work[2].work, work_handler, 0);

	/* Submit all work items */
	k_work_submit(&work[0].work);
	k_work_submit(&work[1].work);
	k_work_submit(&work[2].work);

	/* Flush work[1] - should not disrupt priority ordering */
	k_work_flush(&work[1].work, &sync);

	/* Wait for all work to complete */
	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	/* Verify execution order: should be 2(0), 1(5), 0(10) */
	printk("Flush interaction order: ");
	for (int i = 0; i < 3; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	zassert_equal(execution_order[0], 2, "Work 2 (prio 0) should execute first");
	zassert_equal(execution_order[1], 1, "Work 1 (prio 5) should execute second");
	zassert_equal(execution_order[2], 0, "Work 0 (prio 10) should execute last");
}

/* Test ordering across all three priority bands and their boundaries. */
ZTEST(work_priority, test_priority_band_boundaries)
{
	static struct test_work work[6];

	/* Priorities straddle both band boundaries:
	 * HIGH: 0, 84   NORMAL: 85, 170   LOW: 171, 255
	 */
	const uint8_t prios[6] = {171, 85, 255, 0, 170, 84};
	/* Expected order (by id) ascending by priority:
	 * id3(0), id5(84), id1(85), id4(170), id0(171), id2(255)
	 */
	const int expected[6] = {3, 5, 1, 4, 0, 2};

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	for (int i = 0; i < 6; i++) {
		work[i].id = i;
		work[i].total_items = 6;
		k_work_init_priority(&work[i].work, work_handler, prios[i]);
	}

	for (int i = 0; i < 6; i++) {
		k_work_submit(&work[i].work);
	}

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	printk("Band boundary order: ");
	for (int i = 0; i < 6; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	for (int i = 0; i < 6; i++) {
		zassert_equal(execution_order[i], expected[i],
			      "band-ordered execution mismatch at slot %d", i);
	}
}

/* Submit-while-flusher-pending coverage.
 *
 * Exercises the flusher-skip logic in queue_submit_locked(): a new work item is
 * submitted while an internal flusher node is still pending in the target
 * priority list. A dedicated work queue is gated by a blocker handler so the
 * queue thread cannot drain during setup, and the blocking k_work_flush() is
 * issued from a higher-priority helper thread so the flusher stays parked in
 * the list while the main thread submits the new item.
 */
#define FLQ_STACK_SIZE 1024
K_THREAD_STACK_DEFINE(flq_stack, FLQ_STACK_SIZE);
K_THREAD_STACK_DEFINE(flusher_thread_stack, FLQ_STACK_SIZE);
static struct k_work_q flq;
static struct k_work flq_blocker;
static struct k_sem flq_gate;          /* parks the WQ thread in the blocker */
static struct k_sem flq_blocker_ready; /* blocker signals it is running */
static struct k_thread flusher_thread;
static struct k_work *flq_flush_target;
static struct k_work_sync flq_sync;

static void flq_blocker_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	k_sem_give(&flq_blocker_ready);
	k_sem_take(&flq_gate, K_FOREVER);
}

static void flusher_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	/* Inserts the flusher after the target, then blocks until the flusher
	 * node runs (after the gate is released below).
	 */
	k_work_flush(flq_flush_target, &flq_sync);
}

ZTEST(work_priority, test_submit_while_flusher_pending)
{
	static struct test_work a;
	static struct test_work b;
	int hp;

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);
	k_sem_init(&flq_gate, 0, 1);
	k_sem_init(&flq_blocker_ready, 0, 1);

	k_work_queue_start(&flq, flq_stack, K_THREAD_STACK_SIZEOF(flq_stack), 5, NULL);

	/* 1. Occupy the work-queue thread so nothing drains during setup. */
	k_work_init(&flq_blocker, flq_blocker_handler);
	k_work_submit_to_queue(&flq, &flq_blocker);
	k_sem_take(&flq_blocker_ready, K_FOREVER);

	/* 2. Queue target work A in the normal band. */
	a.id = 0;
	a.total_items = 2;
	k_work_init_priority(&a.work, work_handler, 100);
	k_work_submit_to_queue(&flq, &a.work);

	/* 3. Flush A from a higher-priority helper so the flusher is inserted
	 * right after A; the helper then blocks, leaving the flusher pending.
	 */
	flq_flush_target = &a.work;
	hp = k_thread_priority_get(k_current_get());
	if (hp > K_HIGHEST_THREAD_PRIO) {
		hp--;
	}
	k_thread_create(&flusher_thread, flusher_thread_stack,
					K_THREAD_STACK_SIZEOF(flusher_thread_stack), flusher_thread_fn,
					NULL, NULL, NULL, hp, 0, K_NO_WAIT);

	/* 4. Submit B (lower priority than A) while the flusher is pending.
	 * queue_submit_locked() must skip the flusher node and append B at the
	 * tail, producing list order [A, flusher, B].
	 */
	b.id = 1;
	b.total_items = 2;
	k_work_init_priority(&b.work, work_handler, 150);
	k_work_submit_to_queue(&flq, &b.work);

	/* 5. Release the WQ thread: it drains A, runs the flusher (waking the
	 * helper), then B.
	 */
	k_sem_give(&flq_gate);

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	printk("Submit-while-flusher order: %d %d\n", execution_order[0], execution_order[1]);

	zassert_equal(execution_order[0], 0, "A (prio 100) should execute before B");
	zassert_equal(execution_order[1], 1,
		      "B (prio 150) should execute after the skipped flusher");

	/* Clean up the helper and the dedicated queue thread. */
	k_thread_join(&flusher_thread, K_FOREVER);
	k_work_queue_drain(&flq, true);
}

ZTEST_SUITE(work_priority, NULL, NULL, NULL, NULL, NULL);
