/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include "test_queue.h"

/**
 * @brief Removing a non-head node preserves the other nodes and their order.
 * @ingroup tests_kernel_queue
 */
ZTEST(queue_api, test_queue_remove_middle)
{
	struct k_queue local_queue;
	qdata_t nodes[3];

	k_queue_init(&local_queue);
	for (size_t i = 0; i < ARRAY_SIZE(nodes); i++) {
		k_queue_append(&local_queue, &nodes[i]);
	}

	zassert_true(k_queue_remove(&local_queue, &nodes[1]));
	zassert_equal_ptr(k_queue_peek_head(&local_queue), &nodes[0]);
	zassert_equal_ptr(k_queue_peek_tail(&local_queue), &nodes[2]);
	zassert_equal_ptr(k_queue_get(&local_queue, K_NO_WAIT), &nodes[0]);
	zassert_equal_ptr(k_queue_get(&local_queue, K_NO_WAIT), &nodes[2]);
	zassert_is_null(k_queue_get(&local_queue, K_NO_WAIT));
}

/**
 * @brief Searching a nonempty queue for an absent node leaves it unchanged.
 * @ingroup tests_kernel_queue
 */
ZTEST(queue_api, test_queue_remove_absent_nonempty)
{
	struct k_queue local_queue;
	qdata_t nodes[4];

	k_queue_init(&local_queue);
	for (size_t i = 0; i < ARRAY_SIZE(nodes) - 1; i++) {
		k_queue_append(&local_queue, &nodes[i]);
	}

	zassert_false(k_queue_remove(&local_queue, &nodes[3]));
	for (size_t i = 0; i < ARRAY_SIZE(nodes) - 1; i++) {
		zassert_equal_ptr(k_queue_get(&local_queue, K_NO_WAIT), &nodes[i]);
	}
	zassert_is_null(k_queue_get(&local_queue, K_NO_WAIT));
}

#ifdef CONFIG_POLL
struct queue_poll_action {
	struct k_queue queue;
	qdata_t nodes[2];
	bool cancel;
	int result;
};

static void queue_poll_producer(void *p1, void *p2, void *p3)
{
	struct queue_poll_action *action = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (action->cancel) {
		k_queue_cancel_wait(&action->queue);
	} else {
		action->nodes[0].snode.next = &action->nodes[1].snode;
		action->nodes[1].snode.next = NULL;
		action->result = k_queue_append_list(&action->queue, &action->nodes[0],
						     &action->nodes[1]);
	}
}

static void check_queue_poll_action(bool cancel)
{
	static K_THREAD_STACK_DEFINE(producer_stack, 512 + CONFIG_TEST_EXTRA_STACK_SIZE);
	static struct k_thread producer;
	struct queue_poll_action action = {.cancel = cancel};
	struct k_poll_event event;
	int priority = k_thread_priority_get(k_current_get());
	int result;
	int join_result;

	k_queue_init(&action.queue);
	k_poll_event_init(&event, K_POLL_TYPE_DATA_AVAILABLE,
			  K_POLL_MODE_NOTIFY_ONLY, &action.queue);

	/* On one CPU the lower-priority producer runs only after k_poll blocks. */
	k_thread_create(&producer, producer_stack, K_THREAD_STACK_SIZEOF(producer_stack),
			queue_poll_producer, &action, NULL, NULL, priority + 1, 0, K_NO_WAIT);
	result = k_poll(&event, 1, K_SECONDS(2));
	join_result = k_thread_join(&producer, K_SECONDS(2));
	if (join_result != 0) {
		/* Do not leave a producer referring to this function's stack. */
		k_thread_abort(&producer);
	}
	zassert_equal(join_result, 0, "producer did not terminate");

	if (cancel) {
		zassert_equal(result, -EINTR);
		zassert_equal(event.state, K_POLL_STATE_CANCELLED);
	} else {
		zassert_equal(action.result, 0);
		zassert_equal(result, 0);
		zassert_equal(event.state, K_POLL_STATE_DATA_AVAILABLE);
		zassert_equal_ptr(k_queue_get(&action.queue, K_NO_WAIT), &action.nodes[0]);
		zassert_equal_ptr(k_queue_get(&action.queue, K_NO_WAIT), &action.nodes[1]);
	}
	zassert_is_null(k_queue_get(&action.queue, K_NO_WAIT));
}

/**
 * @brief Cancelling an empty queue notifies a registered poll waiter.
 * @ingroup tests_kernel_queue
 */
ZTEST(queue_api_1cpu, test_queue_cancel_poll_waiter)
{
	check_queue_poll_action(true);
}

/**
 * @brief Appending a list notifies a poll waiter and preserves queued order.
 * @ingroup tests_kernel_queue
 */
ZTEST(queue_api_1cpu, test_queue_append_list_poll_data)
{
	check_queue_poll_action(false);
}
#endif /* CONFIG_POLL */
