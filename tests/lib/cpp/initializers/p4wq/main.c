/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/p4wq.h>
#include <zephyr/ztest.h>

static void work_done(struct k_p4wq_work *work)
{
	ARG_UNUSED(work);
}

K_P4WQ_DEFINE_WITH_DONE_HANDLER(queue, 1, 1024, work_done);
K_P4WQ_ARRAY_DEFINE_WITH_DONE_HANDLER(queues, 2, 1536, K_P4WQ_DELAYED_START, work_done);

ZTEST(initializer_probe, test_p4wq)
{
	zassert_equal(_init_queue.num, 1);
	zassert_equal(_init_queue.stack_size, 1024);
	zassert_equal_ptr(_init_queue.queue, &queue);
	zassert_equal_ptr(_init_queue.threads, _p4threads_queue);
	zassert_equal_ptr(_init_queue.stacks, &_p4stacks_queue[0][0]);
	zassert_equal(_init_queue.flags, 0);
	zassert_true(_init_queue.done_handler == work_done);
	zassert_equal(_init_queues.num, 2);
	zassert_equal(_init_queues.stack_size, 1536);
	zassert_equal_ptr(_init_queues.queue, queues);
	zassert_equal_ptr(_init_queues.threads, _p4threads_queues);
	zassert_equal_ptr(_init_queues.stacks, &_p4stacks_queues[0][0]);
	zassert_equal(_init_queues.flags, K_P4WQ_QUEUE_PER_THREAD | K_P4WQ_DELAYED_START);
	zassert_true(_init_queues.done_handler == work_done);
}

ZTEST(initializer_probe, test_init)
{
	struct k_p4wq dynamic_queue;

	k_p4wq_init(&dynamic_queue);
	zassert_true(sys_dlist_is_empty(&dynamic_queue.active));
	zassert_is_null(dynamic_queue.queue.root);
}

ZTEST_SUITE(initializer_probe, NULL, NULL, NULL, NULL, NULL);
