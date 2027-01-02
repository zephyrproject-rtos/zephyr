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

/*
 * Gated dedicated work queue.
 *
 * Execution-order assertions are only meaningful if every work item is pending
 * before the queue starts draining. On a single-core build the cooperative test
 * thread naturally submits all items before the queue thread runs, but on SMP
 * the queue thread runs concurrently on another CPU and would start draining
 * mid-submission. To make the tests deterministic on both, the queue thread is
 * parked inside a blocker handler (waiting on a gate semaphore) while the test
 * submits all its work items, and only released afterwards.
 */
#define TWQ_STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)
static K_THREAD_STACK_DEFINE(twq_stack, TWQ_STACK_SIZE);
static struct k_work_q twq;
static bool twq_started;
static struct k_work twq_blocker;
static struct k_sem twq_gate;		/* released to let the queue drain */
static struct k_sem twq_parked;		/* blocker signals the thread is parked */

static void twq_block_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	k_sem_give(&twq_parked);
	k_sem_take(&twq_gate, K_FOREVER);
}

/* Start the dedicated queue once, regardless of which test runs first. */
static void twq_ensure_started(void)
{
	static const struct k_work_queue_config cfg = {
		.name = "twq_prio",
		.priority_order = true,
	};

	if (!twq_started) {
		k_work_queue_start(&twq, twq_stack,
				   K_THREAD_STACK_SIZEOF(twq_stack), 5, &cfg);
		twq_started = true;
	}
}

/* Park the dedicated queue thread so submissions do not execute yet. */
static void twq_park(void)
{
	k_sem_init(&twq_gate, 0, 1);
	k_sem_init(&twq_parked, 0, 1);

	twq_ensure_started();

	k_work_init(&twq_blocker, twq_block_handler);
	k_work_submit_to_queue(&twq, &twq_blocker);
	k_sem_take(&twq_parked, K_FOREVER);
}

/* Release the parked queue thread; queued work now drains in priority order. */
static void twq_release(void)
{
	k_sem_give(&twq_gate);
}

/*
 * Flush helper: k_work_flush() is synchronous (it blocks until the flusher it
 * inserts has run), so it is issued from a higher-priority helper thread. The
 * helper inserts the flusher behind the target while the queue is still parked,
 * then blocks until the gate is released.
 */
#define FLUSH_HELPER_STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)
static K_THREAD_STACK_DEFINE(flush_helper_stack, FLUSH_HELPER_STACK_SIZE);
static struct k_thread flush_helper;
static struct k_work *flush_target;
static struct k_work_sync flush_sync;

static void flush_helper_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	/* Blocking: k_work_flush() links the flusher into the pending list
	 * behind flush_target, then waits until the gate is released and the
	 * flusher runs.
	 */
	k_work_flush(flush_target, &flush_sync);
}

static void start_flush_helper(struct k_work *target)
{
	int hp = k_thread_priority_get(k_current_get());

	if (hp > K_HIGHEST_THREAD_PRIO) {
		hp--;
	}

	flush_target = target;
	k_thread_create(&flush_helper, flush_helper_stack,
			K_THREAD_STACK_SIZEOF(flush_helper_stack),
			flush_helper_fn, NULL, NULL, NULL, hp, 0, K_NO_WAIT);

	/* Wait until the flusher is actually linked into the queue. k_work_flush()
	 * sets K_WORK_FLUSHING and inserts the flusher under work_lock; observing
	 * the bit via k_work_busy_get() (which retakes that lock) guarantees the
	 * flusher is queued on both UP and SMP, so the next submission reliably
	 * exercises the flusher-skip branch in queue_submit_locked().
	 */
	while ((k_work_busy_get(&flush_sync.flusher.work) & K_WORK_FLUSHING) == 0) {
		k_yield();
	}
}

/* Test basic priority ordering */
ZTEST(work_priority, test_basic_priority_ordering)
{
	static struct test_work work[5];

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	/* Higher priority (lower number) should execute first */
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

	twq_park();
	for (int i = 0; i < 5; i++) {
		k_work_submit_to_queue(&twq, &work[i].work);
	}
	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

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

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	for (int i = 0; i < 4; i++) {
		work[i].id = i;
		work[i].total_items = 4;
		k_work_init_priority(&work[i].work, work_handler, 5);
	}

	twq_park();
	for (int i = 0; i < 4; i++) {
		k_work_submit_to_queue(&twq, &work[i].work);
	}
	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	printk("FIFO execution order: ");
	for (int i = 0; i < 4; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	for (int i = 0; i < 4; i++) {
		zassert_equal(execution_order[i], i, "FIFO order not maintained");
	}
}

/* ISR context callback for testing ISR submission */
static void isr_submit_work(const void *param)
{
	struct test_work *tw = (struct test_work *)param;

	k_work_submit_to_queue(&twq, &tw->work);
}

/* Test ISR context submission maintains priority ordering */
ZTEST(work_priority, test_isr_submit_priority)
{
	static struct test_work work[4];

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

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

	twq_park();
	/* Submit all work items from ISR context while the queue is parked. */
	irq_offload(isr_submit_work, &work[0]);
	irq_offload(isr_submit_work, &work[1]);
	irq_offload(isr_submit_work, &work[2]);
	irq_offload(isr_submit_work, &work[3]);
	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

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

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	work[0].id = 0;
	work[0].total_items = 3;
	k_work_init_priority(&work[0].work, work_handler, 10);

	work[1].id = 1;
	work[1].total_items = 3;
	k_work_init_priority(&work[1].work, work_handler, 5);

	work[2].id = 2;
	work[2].total_items = 3;
	k_work_init_priority(&work[2].work, work_handler, 0);

	twq_park();
	k_work_submit_to_queue(&twq, &work[0].work);
	k_work_submit_to_queue(&twq, &work[1].work);
	k_work_submit_to_queue(&twq, &work[2].work);

	/* Flush work[1] from a helper (blocking); must not disrupt priority order. */
	start_flush_helper(&work[1].work);

	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	printk("Flush interaction order: ");
	for (int i = 0; i < 3; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	zassert_equal(execution_order[0], 2, "Work 2 (prio 0) should execute first");
	zassert_equal(execution_order[1], 1, "Work 1 (prio 5) should execute second");
	zassert_equal(execution_order[2], 0, "Work 0 (prio 10) should execute last");

	k_thread_join(&flush_helper, K_FOREVER);
}

/* Test ordering across the full priority range (0-255) on one sorted list. */
ZTEST(work_priority, test_wide_priority_ordering)
{
	static struct test_work work[6];

	/* Priorities span the full range, including adjacent values:
	 * 0, 84, 85, 170, 171, 255.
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

	twq_park();
	for (int i = 0; i < 6; i++) {
		k_work_submit_to_queue(&twq, &work[i].work);
	}
	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	printk("Priority order: ");
	for (int i = 0; i < 6; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	for (int i = 0; i < 6; i++) {
		zassert_equal(execution_order[i], expected[i],
			      "priority-ordered execution mismatch at slot %d", i);
	}
}

/* Submit-while-flusher-pending coverage.
 *
 * Exercises the flusher-skip logic in queue_submit_locked(): a new work item is
 * submitted while an internal flusher node is still pending in the queue. The
 * queue thread is parked, a higher-priority helper issues the
 * blocking k_work_flush() so the flusher stays parked behind the target, and the
 * main thread then submits a lower-priority item that must skip the flusher node.
 */
ZTEST(work_priority, test_submit_while_flusher_pending)
{
	static struct test_work a;
	static struct test_work b;

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	twq_park();

	/* Queue target work A at a mid-range priority. */
	a.id = 0;
	a.total_items = 2;
	k_work_init_priority(&a.work, work_handler, 100);
	k_work_submit_to_queue(&twq, &a.work);

	/* Flush A from a higher-priority helper so the flusher is inserted right
	 * after A; the helper then blocks, leaving the flusher pending.
	 */
	start_flush_helper(&a.work);

	/* Submit B (lower priority than A) while the flusher is pending. The
	 * insertion walk must skip the flusher node and append B at the tail,
	 * producing list order [A, flusher, B].
	 */
	b.id = 1;
	b.total_items = 2;
	k_work_init_priority(&b.work, work_handler, 150);
	k_work_submit_to_queue(&twq, &b.work);

	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	printk("Submit-while-flusher order: %d %d\n", execution_order[0], execution_order[1]);

	zassert_equal(execution_order[0], 0, "A (prio 100) should execute before B");
	zassert_equal(execution_order[1], 1,
		      "B (prio 150) should execute after the skipped flusher");

	k_thread_join(&flush_helper, K_FOREVER);
}

/* Verify k_work_init() assigns the default priority (128) and that a
 * default-initialized item orders correctly between higher- and lower-priority
 * items (i.e. it lands mid-range, not ahead of everything).
 */
ZTEST(work_priority, test_default_priority_ordering)
{
	static struct test_work work[3];

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	/* Higher-priority item (should run first) */
	work[0].id = 0;
	work[0].total_items = 3;
	k_work_init_priority(&work[0].work, work_handler, 50);

	/* Default-initialized item: must receive K_WORK_PRIORITY_DEFAULT (128) */
	work[1].id = 1;
	work[1].total_items = 3;
	k_work_init(&work[1].work, work_handler);
	zassert_equal(work[1].work.priority, K_WORK_PRIORITY_DEFAULT,
		      "k_work_init() must assign the default priority (128)");

	/* Lower-priority item (should run last) */
	work[2].id = 2;
	work[2].total_items = 3;
	k_work_init_priority(&work[2].work, work_handler, 200);

	twq_park();
	k_work_submit_to_queue(&twq, &work[0].work);
	k_work_submit_to_queue(&twq, &work[1].work);
	k_work_submit_to_queue(&twq, &work[2].work);
	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	zassert_equal(execution_order[0], 0, "prio 50 should run first");
	zassert_equal(execution_order[1], 1, "default prio 128 should run second");
	zassert_equal(execution_order[2], 2, "prio 200 should run last");
}

/* Cancellation across the priority range.
 *
 * Exercises queue_remove_locked(): items spanning the priority range are queued
 * while the queue is parked (so each stays pending, not running), a subset is
 * cancelled, and the queue is released. Only the non-cancelled items must run,
 * still in priority order.
 */
ZTEST(work_priority, test_cancel_priority_ordering)
{
	static struct test_work work[6];

	/* Priorities spanning the range (lower numeric value = higher priority). */
	const uint8_t prios[6] = {0, 84, 100, 170, 200, 255};

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	for (int i = 0; i < 6; i++) {
		work[i].id = i;
		/* Three items survive cancellation and run. */
		work[i].total_items = 3;
		k_work_init_priority(&work[i].work, work_handler, prios[i]);
	}

	twq_park();
	for (int i = 0; i < 6; i++) {
		k_work_submit_to_queue(&twq, &work[i].work);
	}

	/* Cancel a subset while they are queued (not running). k_work_cancel()
	 * returns 0 because the items are neither running nor flagged canceling
	 * once dequeued.
	 */
	zassert_equal(k_work_cancel(&work[1].work), 0, "cancel of work[1] failed");
	zassert_equal(k_work_cancel(&work[3].work), 0, "cancel of work[3] failed");
	zassert_equal(k_work_cancel(&work[5].work), 0, "cancel of work[5] failed");

	zassert_false(k_work_is_pending(&work[1].work), "cancelled work[1] still pending");
	zassert_false(k_work_is_pending(&work[3].work), "cancelled work[3] still pending");
	zassert_false(k_work_is_pending(&work[5].work), "cancelled work[5] still pending");

	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for work items to complete");

	printk("Cancel survivors order: ");
	for (int i = 0; i < 3; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	/* Only the survivors ran, in priority order: id0, id2, id4. */
	zassert_equal(execution_order[0], 0, "survivor prio 0 should run first");
	zassert_equal(execution_order[1], 2, "survivor prio 100 should run second");
	zassert_equal(execution_order[2], 4, "survivor prio 200 should run last");
	zassert_equal(execution_order[3], -1, "no cancelled item should have run");
}

/* Draining a queue with items pending across the priority range.
 *
 * Exercises the drain emptiness check: k_work_queue_drain() must not return
 * until the pending list is empty, i.e. until all submitted items have
 * executed. Execution order is irrelevant here (and intentionally not asserted,
 * since it is not deterministic without the park gate), so this check is
 * race-free on SMP: once drain returns, every handler must have run exactly
 * once.
 */
ZTEST(work_priority, test_drain_priority)
{
	static struct test_work work[6];

	/* Six items at distinct priorities spanning the range. */
	const uint8_t prios[6] = {0, 84, 100, 170, 200, 255};
	int rc;

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	twq_ensure_started();

	for (int i = 0; i < 6; i++) {
		work[i].id = i;
		work[i].total_items = 6;
		k_work_init_priority(&work[i].work, work_handler, prios[i]);
		k_work_submit_to_queue(&twq, &work[i].work);
	}

	/* Blocks until the queue is drained and all handlers have completed. */
	rc = k_work_queue_drain(&twq, false);
	zassert_true(rc >= 0, "drain failed (rc %d)", rc);

	/* All six items, spanning the priority range, must have executed. */
	zassert_equal(execution_index, 6, "drain returned before the queue was emptied");
}

/* Guard the delayable-work initializer: delayable items must default to
 * K_WORK_PRIORITY_DEFAULT (128), not 0, for both runtime and static init.
 * (Z_WORK_DELAYABLE_INITIALIZER previously left .priority zero-initialized,
 * which silently placed every delayable item at priority 0.)
 */
static void dummy_handler(struct k_work *work)
{
	ARG_UNUSED(work);
}

static K_WORK_DELAYABLE_DEFINE(static_dwork, dummy_handler);

ZTEST(work_priority, test_delayable_default_priority)
{
	struct k_work_delayable dwork;

	k_work_init_delayable(&dwork, dummy_handler);
	zassert_equal(dwork.work.priority, K_WORK_PRIORITY_DEFAULT,
		      "k_work_init_delayable() must default to priority 128");

	zassert_equal(static_dwork.work.priority, K_WORK_PRIORITY_DEFAULT,
		      "K_WORK_DELAYABLE_DEFINE must default to priority 128");
}

/* Verify k_work_init_delayable_priority() assigns the requested priority. */
ZTEST(work_priority, test_delayable_priority_init)
{
	struct k_work_delayable dwork;

	k_work_init_delayable_priority(&dwork, dummy_handler, 42);
	zassert_equal(dwork.work.priority, 42,
		      "k_work_init_delayable_priority() must set the given priority");
}

/* --- Delayable priority ordering --- */
struct test_dwork {
	struct k_work_delayable dwork;
	int id;
	int total_items;
};

static void dwork_handler(struct k_work *work)
{
	struct k_work_delayable *dw = k_work_delayable_from_work(work);
	struct test_dwork *tw = CONTAINER_OF(dw, struct test_dwork, dwork);

	execution_order[execution_index] = tw->id;
	execution_index++;
	if (execution_index >= tw->total_items) {
		k_sem_give(&completion_sem);
	}
}

/* Delayable items scheduled with different priorities must execute in priority
 * order once their (equal) delays expire and they are submitted to the queue.
 */
ZTEST(work_priority, test_delayable_priority_ordering)
{
	static struct test_dwork dwork[4];
	const uint8_t prios[4] = {200, 10, 100, 50};
	/* ids sorted by priority: id1(10), id3(50), id2(100), id0(200) */
	const int expected[4] = {1, 3, 2, 0};

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	twq_park();

	for (int i = 0; i < 4; i++) {
		dwork[i].id = i;
		dwork[i].total_items = 4;
		k_work_init_delayable_priority(&dwork[i].dwork, dwork_handler, prios[i]);
		k_work_schedule_for_queue(&twq, &dwork[i].dwork, K_MSEC(10));
	}

	/* Let every delay expire while the queue is parked, so all items are
	 * submitted (in priority order) before any of them runs.
	 */
	k_sleep(K_MSEC(100));

	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for delayable work to complete");

	printk("Delayable priority order: ");
	for (int i = 0; i < 4; i++) {
		printk("%d ", execution_order[i]);
	}
	printk("\n");

	for (int i = 0; i < 4; i++) {
		zassert_equal(execution_order[i], expected[i],
			      "delayable priority order mismatch at slot %d", i);
	}
}

/* A queue started without priority_order must keep FIFO ordering */
static K_THREAD_STACK_DEFINE(fifo_wq_stack, TWQ_STACK_SIZE);
static struct k_work_q fifo_wq;
static struct k_work fifo_blocker;
static struct k_sem fifo_gate;
static struct k_sem fifo_parked;

static void fifo_block_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	k_sem_give(&fifo_parked);
	k_sem_take(&fifo_gate, K_FOREVER);
}

ZTEST(work_priority, test_fifo_queue_ignores_priority)
{
	static struct test_work work[3];
	/* Submission order 0,1,2 with priorities that WOULD reorder on a
	 * priority queue; a FIFO queue must run them in submission order.
	 */
	const uint8_t prios[3] = {200, 10, 100};

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);
	k_sem_init(&fifo_gate, 0, 1);
	k_sem_init(&fifo_parked, 0, 1);

	/* Started with NULL config: priority_order defaults to false,
	 * so this queue stays FIFO.
	 */
	k_work_queue_start(&fifo_wq, fifo_wq_stack,
			   K_THREAD_STACK_SIZEOF(fifo_wq_stack), 5, NULL);

	k_work_init(&fifo_blocker, fifo_block_handler);
	k_work_submit_to_queue(&fifo_wq, &fifo_blocker);
	k_sem_take(&fifo_parked, K_FOREVER);

	for (int i = 0; i < 3; i++) {
		work[i].id = i;
		work[i].total_items = 3;
		k_work_init_priority(&work[i].work, work_handler, prios[i]);
		k_work_submit_to_queue(&fifo_wq, &work[i].work);
	}

	k_sem_give(&fifo_gate);

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for FIFO work to complete");

	printk("FIFO-queue order: %d %d %d\n",
	       execution_order[0], execution_order[1], execution_order[2]);

	zassert_equal(execution_order[0], 0, "FIFO queue must run id0 first");
	zassert_equal(execution_order[1], 1, "FIFO queue must run id1 second");
	zassert_equal(execution_order[2], 2, "FIFO queue must run id2 third");
}

/* Test canceling a scheduled delayable item before its delay expires */
ZTEST(work_priority, test_cancel_delayable_before_expiry)
{
	static struct test_dwork dwork;
	static struct k_work_sync sync;
	int ret;

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));

	/* Ensure queue is started */
	twq_ensure_started();

	dwork.id = 99;
	dwork.total_items = 1;
	k_work_init_delayable_priority(&dwork.dwork, dwork_handler, 50);

	/* Schedule with delay */
	ret = k_work_schedule_for_queue(&twq, &dwork.dwork, K_MSEC(500));
	zassert_equal(ret, 1, "schedule should succeed");


	/* Small delay to ensure work enters DELAYED state */
	k_sleep(K_MSEC(10));

	/* Cancel before timeout fires */
	ret = k_work_cancel_delayable_sync(&dwork.dwork, &sync);
	zassert_true(ret, "should cancel pending delayable");

	/* Wait longer than original delay to verify it doesn't execute */
	k_sleep(K_MSEC(600));

	zassert_equal(execution_index, 0, "canceled delayable must not execute");
}

/* Test priority ordering of mixed immediate and delayable work */
ZTEST(work_priority, test_mixed_immediate_and_delayable)
{
	static struct test_work immediate;
	static struct test_dwork delayed;

	execution_index = 0;
	memset(execution_order, -1, sizeof(execution_order));
	k_sem_init(&completion_sem, 0, 1);

	/* Submit lower-priority immediate work */
	immediate.id = 0;
	immediate.total_items = 2;
	k_work_init_priority(&immediate.work, work_handler, 100);

	/* Schedule higher-priority delayable work */
	delayed.id = 1;
	delayed.total_items = 2;
	k_work_init_delayable_priority(&delayed.dwork, dwork_handler, 50);

	twq_park();
	k_work_submit_to_queue(&twq, &immediate.work);
	k_work_schedule_for_queue(&twq, &delayed.dwork, K_MSEC(10));

	/* Let delay expire while queue is parked */
	k_sleep(K_MSEC(50));

	twq_release();

	zassert_ok(k_sem_take(&completion_sem, K_SECONDS(5)),
		   "timed out waiting for mixed work to complete");

	printk("Mixed work order: %d %d\n", execution_order[0], execution_order[1]);

	/* Delayable (prio 50) should run before immediate (prio 100) */
	zassert_equal(execution_order[0], 1, "higher-priority delayable should run first");
	zassert_equal(execution_order[1], 0, "lower-priority immediate should run second");
}

ZTEST_SUITE(work_priority, NULL, NULL, NULL, NULL, NULL);
