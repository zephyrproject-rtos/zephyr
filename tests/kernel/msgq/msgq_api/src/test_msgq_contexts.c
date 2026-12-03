/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_msgq.h"

/**TESTPOINT: init via K_MSGQ_DEFINE*/
K_MSGQ_DEFINE(kmsgq, MSG_SIZE, MSGQ_LEN, 4);
K_MSGQ_DEFINE(kmsgq_test_alloc, MSG_SIZE, MSGQ_LEN, 4);
struct k_msgq msgq;
struct k_msgq msgq1;
K_THREAD_STACK_DEFINE(tstack, STACK_SIZE);
K_THREAD_STACK_DEFINE(tstack1, STACK_SIZE);
K_THREAD_STACK_DEFINE(tstack2, STACK_SIZE);
ZTEST_BMEM k_tid_t tids[2];
struct k_thread tdata;
struct k_thread tdata1;
struct k_thread tdata2;
static ZTEST_BMEM char __aligned(4) tbuffer[MSG_SIZE * MSGQ_LEN];
static ZTEST_DMEM char __aligned(4) tbuffer1[MSG_SIZE];
static ZTEST_DMEM uint32_t data[MSGQ_LEN] = { MSG0, MSG1 };
static ZTEST_DMEM uint32_t msg3 = 0x2345;
struct k_sem end_sema;

static void put_msgq(struct k_msgq *pmsgq)
{
	int ret;
	uint32_t read_data;

	for (int i = 0; i < MSGQ_LEN; i++) {
		ret = IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ?
					k_msgq_put_front(pmsgq, (void *) &data[i]) :
					k_msgq_put(pmsgq, (void *)&data[i], K_NO_WAIT);
		zassert_equal(ret, 0);

		/**TESTPOINT: Check if k_msgq_peek reads msgq.
		 */
		zassert_equal(k_msgq_peek(pmsgq, &read_data), 0);
		zassert_equal(read_data, IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ?
			data[i] : data[0]);

		/**TESTPOINT: msgq free get*/
		zassert_equal(k_msgq_num_free_get(pmsgq),
				MSGQ_LEN - 1 - i, NULL);
		/**TESTPOINT: msgq used get*/
		zassert_equal(k_msgq_num_used_get(pmsgq), i + 1);
	}
}

static void get_msgq(struct k_msgq *pmsgq)
{
	uint32_t rx_data, read_data;
	int ret;

	for (int i = 0; i < MSGQ_LEN; i++) {
		zassert_equal(k_msgq_peek(pmsgq, &read_data), 0);

		ret = k_msgq_get(pmsgq, &rx_data, K_FOREVER);
		zassert_equal(ret, 0);
		zassert_equal(rx_data,
			IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ? data[MSGQ_LEN - i - 1] : data[i]);

		/**TESTPOINT: Check if msg read is the msg deleted*/
		zassert_equal(read_data, rx_data);
		/**TESTPOINT: msgq free get*/
		zassert_equal(k_msgq_num_free_get(pmsgq), i + 1);
		/**TESTPOINT: msgq used get*/
		zassert_equal(k_msgq_num_used_get(pmsgq),
				MSGQ_LEN - 1 - i, NULL);
	}
}

static void purge_msgq(struct k_msgq *pmsgq)
{
	uint32_t read_data;

	k_msgq_purge(pmsgq);
	zassert_equal(k_msgq_num_free_get(pmsgq), MSGQ_LEN);
	zassert_equal(k_msgq_num_used_get(pmsgq), 0);
	zassert_equal(k_msgq_peek(pmsgq, &read_data), -ENOMSG);
}

static void tisr_entry(const void *p)
{
	put_msgq((struct k_msgq *)p);
}

static void thread_entry(void *p1, void *p2, void *p3)
{
	get_msgq((struct k_msgq *)p1);
	k_sem_give(&end_sema);
}

static void msgq_thread(struct k_msgq *pmsgq)
{
	/**TESTPOINT: thread-thread data passing via message queue*/
	put_msgq(pmsgq);
	tids[0] = k_thread_create(&tdata, tstack, STACK_SIZE,
				  thread_entry, pmsgq, NULL, NULL,
				  K_PRIO_PREEMPT(0),
				  K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	k_sem_take(&end_sema, K_FOREVER);
	k_thread_abort(tids[0]);

	/**TESTPOINT: msgq purge*/
	purge_msgq(pmsgq);
}

static void thread_entry_overflow(void *p1, void *p2, void *p3)
{
	int ret;

	uint32_t rx_buf[MSGQ_LEN];

	ret = k_msgq_get(p1, &rx_buf[0], K_FOREVER);

	zassert_equal(ret, 0);

	ret = k_msgq_get(p1, &rx_buf[1], K_FOREVER);

	zassert_equal(ret, 0);

	k_sem_give(&end_sema);
}

static void msgq_thread_overflow(struct k_msgq *pmsgq)
{
	int ret;

	ret = k_msgq_put(pmsgq, (void *)&data[0], K_FOREVER);

	zassert_equal(ret, 0);

	/**TESTPOINT: thread-thread data passing via message queue*/
	tids[0] = k_thread_create(&tdata, tstack, STACK_SIZE,
				  thread_entry_overflow, pmsgq, NULL, NULL,
				  K_PRIO_PREEMPT(0),
				  K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	ret = k_msgq_put(pmsgq, (void *)&data[1], K_FOREVER);
	zassert_equal(ret, 0);

	k_sem_take(&end_sema, K_FOREVER);
	k_thread_abort(tids[0]);

	/**TESTPOINT: msgq purge*/
	k_msgq_purge(pmsgq);
}

static void msgq_isr(struct k_msgq *pmsgq)
{
	/**TESTPOINT: thread-isr data passing via message queue*/
	irq_offload(tisr_entry, (const void *)pmsgq);
	get_msgq(pmsgq);

	/**TESTPOINT: msgq purge*/
	purge_msgq(pmsgq);
}

static void thread_entry_get_data(void *p1, void *p2, void *p3)
{
	static uint32_t rx_buf[MSGQ_LEN];
	int i = 0;

	while (k_msgq_get(p1, &rx_buf[i], K_NO_WAIT) != 0) {
		++i;
	}

	k_sem_give(&end_sema);
}

static void pend_thread_entry(void *p1, void *p2, void *p3)
{
	int ret;

	ret = IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ?
		k_msgq_put_front(p1, &data[1]) :
		k_msgq_put(p1, &data[1], TIMEOUT);
	zassert_equal(ret, IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ? -ENOMSG : 0);
}

static void msgq_thread_data_passing(struct k_msgq *pmsgq)
{
	while (
		IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ?
			k_msgq_put_front(pmsgq, &data[0]) != 0 :
			k_msgq_put(pmsgq, &data[0], K_NO_WAIT) != 0
		) {
	}

	tids[0] = k_thread_create(&tdata2, tstack2, STACK_SIZE,
				  pend_thread_entry, pmsgq, NULL,
				  NULL, K_PRIO_PREEMPT(0), 0, K_NO_WAIT);

	tids[1] = k_thread_create(&tdata1, tstack1, STACK_SIZE,
				  thread_entry_get_data, pmsgq, NULL,
				  NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	k_sem_take(&end_sema, K_FOREVER);
	k_thread_abort(tids[0]);
	k_thread_abort(tids[1]);

	/**TESTPOINT: msgq purge*/
	k_msgq_purge(pmsgq);
}

static void get_empty_entry(void *p1, void *p2, void *p3)
{
	int ret;
	static uint32_t rx_buf[MSGQ_LEN];

	/* make sure there is no message in the queue */
	ret = k_msgq_peek(p1, rx_buf);
	zassert_equal(ret, -ENOMSG, "Peek message from empty queue");

	ret = k_msgq_get(p1, rx_buf, K_NO_WAIT);
	zassert_equal(ret, -ENOMSG, "Got message from empty queue");

	/* blocked to TIMEOUT */
	ret = k_msgq_get(p1, rx_buf, TIMEOUT);
	zassert_equal(ret, -EAGAIN, "Got message from empty queue");

	k_sem_give(&end_sema);
	/* blocked forever */
	ret = k_msgq_get(p1, rx_buf, K_FOREVER);
	zassert_equal(ret, 0);
}

static void put_full_entry(void *p1, void *p2, void *p3)
{
	int ret;

	/* make sure the queue is full */
	zassert_equal(k_msgq_num_free_get(p1), 0);
	zassert_equal(k_msgq_num_used_get(p1), 1);

	ret = k_msgq_put(p1, &data[1], K_NO_WAIT);
	zassert_equal(ret, -ENOMSG, "Put message to full queue");

	/* blocked to TIMEOUT */
	ret = k_msgq_put(p1, &data[1], TIMEOUT);
	zassert_equal(ret, -EAGAIN, "Put message to full queue");

	k_sem_give(&end_sema);
	/* blocked forever */
	ret = k_msgq_put(p1, &data[1], K_FOREVER);
	zassert_equal(ret, 0);
}

static void prepend_full_entry(void *p1, void *p2, void *p3)
{
	int ret;

	/* make sure the queue is full */
	zassert_equal(k_msgq_num_free_get(p1), 0);
	zassert_equal(k_msgq_num_used_get(p1), 2);
	k_sem_give(&end_sema);

	/* prepend a new message */
	ret = IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ? k_msgq_put_front(p1, &msg3) :
		k_msgq_put(p1, &msg3, K_FOREVER);
	zassert_equal(ret, IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ? -ENOMSG : 0);
}

/**
 * @addtogroup tests_kernel_msgq
 * @{
 */

/**
 * @brief Verify FIFO data passing through a message queue between two threads.
 *
 * @details
 * A producer fills the queue and a consumer thread drains it; messages must be
 * delivered in FIFO order and the occupancy counters (num_free/num_used) and
 * k_msgq_peek() must track the contents throughout. Run against both a
 * k_msgq_init()ed and a K_MSGQ_DEFINE()d queue.
 *
 * Test steps:
 * - Producer puts MSGQ_LEN messages, checking peek and free/used counts.
 * - A consumer thread gets them all and verifies FIFO order.
 * - Purge the queue and confirm it is empty.
 *
 * Expected result:
 * - All messages are received in order and the counters stay consistent.
 *
 * @note The kernel.message_queue.put_front scenario builds this with
 *       CONFIG_TEST_MSGQ_PUT_FRONT=y, exercising k_msgq_put_front() in place of
 *       k_msgq_put() and checking the resulting prepend (LIFO) ordering.
 *
 * @see k_msgq_put()
 * @see k_msgq_put_front()
 * @see k_msgq_get()
 */
ZTEST(msgq_api_1cpu, test_msgq_thread)
{
	int ret;

	/**TESTPOINT: init via k_msgq_init*/
	k_msgq_init(&msgq, tbuffer, MSG_SIZE, MSGQ_LEN);
	ret = k_sem_init(&end_sema, 0, 1);
	zassert_equal(ret, 0);

	msgq_thread(&msgq);
	msgq_thread(&kmsgq);
}

/**
 * @brief Verify a message queue defined at compile time is ready for use.
 *
 * @details
 * A queue created with K_MSGQ_DEFINE() must be fully initialized at boot for
 * the size and depth given to the macro: empty, with all slots free, and
 * immediately usable for message passing without any run-time initialization
 * call.
 *
 * Test steps:
 * - Check the statically defined queue is empty with MSGQ_LEN free slots and
 *   that a peek reports no message.
 * - Put a message and get it back, verifying the data round-trips.
 *
 * Expected result:
 * - The statically defined queue accepts and delivers messages as-is.
 *
 * @see K_MSGQ_DEFINE
 */
ZTEST_USER(msgq_api, test_msgq_define)
{
	uint32_t rx_data;

	k_msgq_purge(&kmsgq);

	/* usable without any run-time initialization */
	zassert_equal(k_msgq_num_used_get(&kmsgq), 0);
	zassert_equal(k_msgq_num_free_get(&kmsgq), MSGQ_LEN);
	zassert_equal(k_msgq_peek(&kmsgq, &rx_data), -ENOMSG);

	zassert_equal(k_msgq_put(&kmsgq, &data[0], K_NO_WAIT), 0);
	zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, data[0]);
}

/**
 * @brief Verify run-time initialization of a message queue.
 *
 * @details
 * k_msgq_init() must set up a message queue over a caller-provided buffer for
 * the given message size and depth: the queue starts empty, with all slots
 * free, and is immediately usable for message passing.
 *
 * Test steps:
 * - Initialize a queue at run time with a caller-provided buffer.
 * - Check it is empty (no used slots, all slots free, peek reports no
 *   message).
 * - Put a message and get it back, verifying the data round-trips.
 *
 * Expected result:
 * - The initialized queue is empty and accepts and delivers messages.
 *
 * @see k_msgq_init()
 */
ZTEST(msgq_api, test_msgq_init)
{
	uint32_t read_data;
	uint32_t rx_data;

	k_msgq_init(&msgq, tbuffer, MSG_SIZE, MSGQ_LEN);

	zassert_equal(k_msgq_num_used_get(&msgq), 0);
	zassert_equal(k_msgq_num_free_get(&msgq), MSGQ_LEN);
	zassert_equal(k_msgq_peek(&msgq, &read_data), -ENOMSG);

	zassert_equal(k_msgq_put(&msgq, &data[0], K_NO_WAIT), 0);
	zassert_equal(k_msgq_get(&msgq, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, data[0]);
}

/**
 * @brief Verify a front-inserted message is received before queued ones.
 *
 * @details
 * k_msgq_put_front() inserts a message at the front of the queue, so a
 * receiver must get it before messages that were already queued, while the
 * messages sent to the end keep their relative order.
 *
 * Test steps:
 * - Put a message at the end of the queue.
 * - Put a second message at the front with k_msgq_put_front().
 * - Get both messages and verify the front-inserted one arrives first.
 *
 * Expected result:
 * - The front-inserted message is received first, the end-queued one second.
 *
 * @see k_msgq_put_front()
 * @see k_msgq_get()
 */
ZTEST_USER(msgq_api, test_msgq_put_front_order)
{
	uint32_t rx_data;

	k_msgq_purge(&kmsgq);

	zassert_equal(k_msgq_put(&kmsgq, &data[0], K_NO_WAIT), 0);
	zassert_equal(k_msgq_put_front(&kmsgq, &data[1]), 0);

	/* the front-inserted message is received first */
	zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, data[1]);
	zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, data[0]);
}

/**
 * @brief Verify overwriting the message at the head of a full queue.
 *
 * @details
 * k_msgq_put_overwrite() must behave like k_msgq_put() while there is space, and
 * discard only the message at the head when the queue is full. The number of
 * messages is larger than the queue, so that the ring buffer wraps around.
 *
 * Test steps:
 * - Put more messages than fit, and check the return value and used count.
 * - Get all messages, and verify that the last ones are received in order.
 *
 * Expected result:
 * - 0 is returned while there is space, 1 once a message is discarded.
 * - The last MSGQ_LEN messages are received in FIFO order.
 *
 * @see k_msgq_put_overwrite()
 */
ZTEST_USER(msgq_api, test_msgq_put_overwrite)
{
	const uint32_t count = 2 * MSGQ_LEN + 1;
	uint32_t rx_data;

	k_msgq_purge(&kmsgq);

	for (uint32_t i = 0; i < count; i++) {
		zassert_equal(k_msgq_put_overwrite(&kmsgq, &i), (i < MSGQ_LEN) ? 0 : 1);
		zassert_equal(k_msgq_num_used_get(&kmsgq), MIN(i + 1, MSGQ_LEN));
	}

	for (uint32_t i = count - MSGQ_LEN; i < count; i++) {
		zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), 0);
		zassert_equal(rx_data, i);
	}
	zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), -ENOMSG);
}

/**
 * @brief Verify overwriting a message that was put at the front of the queue.
 *
 * @details
 * k_msgq_put_overwrite() must discard the message at the head of a full queue,
 * even if it is newer than the others because of k_msgq_put_front().
 *
 * Test steps:
 * - Put a message at the end of the queue, and a newer one at the front.
 * - Overwrite a message of the full queue.
 * - Get all messages.
 *
 * Expected result:
 * - The message that was put at the front is discarded.
 * - The older message is received first, then the overwriting one.
 *
 * @see k_msgq_put_overwrite()
 * @see k_msgq_put_front()
 */
ZTEST_USER(msgq_api, test_msgq_put_overwrite_after_put_front)
{
	uint32_t rx_data;

	k_msgq_purge(&kmsgq);

	zassert_equal(k_msgq_put(&kmsgq, &data[0], K_NO_WAIT), 0);
	zassert_equal(k_msgq_put_front(&kmsgq, &data[1]), 0);
	zassert_equal(k_msgq_put_overwrite(&kmsgq, &msg3), 1);

	zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, data[0]);
	zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, msg3);
	zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), -ENOMSG);
}

static void put_overwrite_isr(const void *arg)
{
	struct k_msgq *q = (struct k_msgq *)arg;

	zassert_equal(k_msgq_put_overwrite(q, &data[0]), 0);
	zassert_equal(k_msgq_put_overwrite(q, &data[1]), 1);
}

/**
 * @brief Verify overwriting the only message of a queue from an ISR.
 *
 * @details
 * k_msgq_put_overwrite() must be ISR-safe, and on a length-1 queue the message
 * at the head is the only one, so only the last message must remain.
 *
 * Test steps:
 * - From an ISR, put two messages into a length-1 queue.
 * - In thread context, get the message.
 *
 * Expected result:
 * - The second message replaces the first one.
 *
 * @see k_msgq_put_overwrite()
 */
ZTEST(msgq_api, test_msgq_put_overwrite_isr)
{
	uint32_t rx_data;

	k_msgq_init(&msgq1, tbuffer1, MSG_SIZE, 1);
	irq_offload(put_overwrite_isr, &msgq1);

	zassert_equal(k_msgq_num_used_get(&msgq1), 1);
	zassert_equal(k_msgq_get(&msgq1, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, data[1]);
}

static void put_blocking_entry(void *p1, void *p2, void *p3)
{
	zassert_equal(k_msgq_put(p1, &msg3, K_FOREVER), 0);
}

/**
 * @brief Verify overwriting a message while a sender waits for space.
 *
 * @details
 * Overwriting a message does not free space, so a thread that is blocked in
 * k_msgq_put() must keep waiting, and its message must not be lost.
 *
 * Test steps:
 * - Fill a length-1 queue, and start a thread that waits to put a message.
 * - Overwrite the queued message.
 * - Get two messages.
 *
 * Expected result:
 * - The sender keeps waiting when the message is overwritten.
 * - The overwriting message is received first, then that of the sender.
 *
 * @see k_msgq_put_overwrite()
 */
ZTEST(msgq_api_1cpu, test_msgq_put_overwrite_pending_sender)
{
	int pri = k_thread_priority_get(k_current_get()) - 1;
	uint32_t rx_data;

	k_msgq_init(&msgq1, tbuffer1, MSG_SIZE, 1);
	zassert_equal(k_msgq_put(&msgq1, &data[0], K_NO_WAIT), 0);

	tids[0] = k_thread_create(&tdata2, tstack2, STACK_SIZE, put_blocking_entry, &msgq1, NULL,
				  NULL, pri, 0, K_NO_WAIT);
	k_sleep(TIMEOUT);

	zassert_equal(k_msgq_put_overwrite(&msgq1, &data[1]), 1);
	zassert_equal(k_thread_join(tids[0], K_NO_WAIT), -EBUSY);

	zassert_equal(k_msgq_get(&msgq1, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, data[1]);
	zassert_equal(k_msgq_get(&msgq1, &rx_data, TIMEOUT), 0);
	zassert_equal(rx_data, msg3);
}

static void get_blocking_entry(void *p1, void *p2, void *p3)
{
	uint32_t rx_data;

	zassert_equal(k_msgq_get(p1, &rx_data, K_FOREVER), 0);
	zassert_equal(rx_data, data[0]);
}

/**
 * @brief Verify k_msgq_put_overwrite() wakes a waiting receiver.
 *
 * @details
 * On an empty queue, k_msgq_put_overwrite() must hand the message to a thread
 * that is blocked in k_msgq_get(), like k_msgq_put() does.
 *
 * Test steps:
 * - Start a thread that waits for a message on an empty queue.
 * - Put a message with k_msgq_put_overwrite().
 *
 * Expected result:
 * - The thread receives the message, and the queue stays empty.
 *
 * @see k_msgq_put_overwrite()
 */
ZTEST(msgq_api_1cpu, test_msgq_put_overwrite_pending_receiver)
{
	int pri = k_thread_priority_get(k_current_get()) - 1;

	k_msgq_init(&msgq1, tbuffer1, MSG_SIZE, 1);
	tids[0] = k_thread_create(&tdata2, tstack2, STACK_SIZE, get_blocking_entry, &msgq1, NULL,
				  NULL, pri, 0, K_NO_WAIT);
	k_sleep(TIMEOUT);

	zassert_equal(k_msgq_put_overwrite(&msgq1, &data[0]), 0);
	zassert_equal(k_thread_join(tids[0], TIMEOUT), 0);
	zassert_equal(k_msgq_num_used_get(&msgq1), 0);
}

/**
 * @brief Verify peeking reads the front message without removing it.
 *
 * @details
 * k_msgq_peek() must report -ENOMSG on an empty queue, return the message at
 * the front of a non-empty queue without consuming it, and a subsequent get
 * must return the same message that was peeked.
 *
 * Test steps:
 * - Peek at an empty queue and expect -ENOMSG.
 * - Put two messages, peek, and verify the front message is returned and the
 *   used count is unchanged.
 * - Get a message and verify it matches the peeked one.
 *
 * Expected result:
 * - Peek returns the front message without removing it and fails with
 *   -ENOMSG on an empty queue.
 *
 * @see k_msgq_peek()
 */
ZTEST_USER(msgq_api, test_msgq_peek)
{
	uint32_t read_data;
	uint32_t rx_data;

	k_msgq_purge(&kmsgq);

	/* peeking at an empty queue reports no message */
	zassert_equal(k_msgq_peek(&kmsgq, &read_data), -ENOMSG);

	zassert_equal(k_msgq_put(&kmsgq, &data[0], K_NO_WAIT), 0);
	zassert_equal(k_msgq_put(&kmsgq, &data[1], K_NO_WAIT), 0);

	/* peek reads the message at the front without removing it */
	zassert_equal(k_msgq_peek(&kmsgq, &read_data), 0);
	zassert_equal(read_data, data[0]);
	zassert_equal(k_msgq_num_used_get(&kmsgq), MSGQ_LEN);

	/* the peeked message is the one a get returns */
	zassert_equal(k_msgq_get(&kmsgq, &rx_data, K_NO_WAIT), 0);
	zassert_equal(rx_data, read_data);

	k_msgq_purge(&kmsgq);
}

/**
 * @brief Verify the ring buffer wraps correctly across put/get cycles.
 *
 * @details
 * After messages have been consumed, new puts must reuse freed slots and the
 * internal write pointer must advance (wrap) rather than reset to the buffer
 * start. A blocked consumer and interleaved puts exercise the wrap, and the test
 * asserts the write pointer did not return to the buffer start.
 *
 * Test steps:
 * - Initialize a length-2 queue and put one message.
 * - Start a consumer that gets two messages, then put the second message.
 * - After the exchange, verify the write pointer is not at buffer_start.
 *
 * Expected result:
 * - Messages pass correctly and the write pointer wraps within the ring buffer.
 *
 * @see k_msgq_put()
 * @see k_msgq_get()
 */
ZTEST(msgq_api, test_msgq_thread_overflow)
{
	int ret;

	/**TESTPOINT: init via k_msgq_init*/
	k_msgq_init(&msgq, tbuffer, MSG_SIZE, 2);
	ret = k_sem_init(&end_sema, 0, 1);
	zassert_equal(ret, 0);

	ret = k_msgq_put(&msgq, (void *)&data[0], K_FOREVER);
	zassert_equal(ret, 0);

	msgq_thread_overflow(&msgq);
	msgq_thread_overflow(&kmsgq);

	/*verify the write pointer not reset to the buffer start*/
	zassert_false(msgq.write_ptr == msgq.buffer_start,
		"Invalid add operation of message queue");
}

#ifdef CONFIG_USERSPACE
/**
 * @brief Verify thread-to-thread message passing from user mode.
 *
 * @details
 * Same FIFO data-passing contract as test_msgq_thread(), exercised from a
 * user-mode thread on a queue created with k_msgq_alloc_init(), confirming the
 * put/get/purge flow works under userspace.
 *
 * Test steps:
 * - Allocate and alloc-init a queue as a user thread.
 * - Run the producer/consumer data-passing sequence and purge.
 *
 * Expected result:
 * - Messages pass in order from user mode.
 *
 * @see k_msgq_alloc_init()
 * @see k_msgq_put()
 * @see k_msgq_get()
 */
ZTEST_USER(msgq_api, test_msgq_user_thread)
{
	struct k_msgq *q;
	int ret;

	q = k_object_alloc(K_OBJ_MSGQ);
	zassert_not_null(q, "couldn't alloc message queue");
	zassert_false(k_msgq_alloc_init(q, MSG_SIZE, MSGQ_LEN));
	ret = k_sem_init(&end_sema, 0, 1);
	zassert_equal(ret, 0);

	msgq_thread(q);
}

/**
 * @brief Verify ring-buffer wrap from user mode.
 *
 * @details
 * User-mode counterpart of test_msgq_thread_overflow(): on a length-1 queue
 * created with k_msgq_alloc_init(), interleaved puts and gets must reuse freed
 * slots correctly from userspace.
 *
 * Test steps:
 * - Allocate and alloc-init a length-1 queue as a user thread.
 * - Run the overflow put/get sequence with a blocked consumer.
 *
 * Expected result:
 * - Messages pass correctly with buffer wrap from user mode.
 *
 * @see k_msgq_alloc_init()
 * @see k_msgq_put()
 * @see k_msgq_get()
 */
ZTEST_USER(msgq_api, test_msgq_user_thread_overflow)
{
	struct k_msgq *q;
	int ret;

	q = k_object_alloc(K_OBJ_MSGQ);
	zassert_not_null(q, "couldn't alloc message queue");
	zassert_false(k_msgq_alloc_init(q, MSG_SIZE, 1));
	ret = k_sem_init(&end_sema, 0, 1);
	zassert_equal(ret, 0);

	msgq_thread_overflow(q);
}
#endif /* CONFIG_USERSPACE */

/**
 * @brief Verify message passing from an ISR to a thread.
 *
 * @details
 * Messages enqueued from interrupt context (via irq_offload()) must be retrieved
 * in thread context in FIFO order, confirming k_msgq_put() is ISR-safe. Run
 * against both an init()ed and a K_MSGQ_DEFINE()d queue.
 *
 * Test steps:
 * - From an ISR, put MSGQ_LEN messages into the queue.
 * - In thread context, get them all and verify FIFO order, then purge.
 *
 * Expected result:
 * - The thread receives every ISR-enqueued message in order.
 *
 * @note The kernel.message_queue.put_front scenario builds this with
 *       CONFIG_TEST_MSGQ_PUT_FRONT=y, so the ISR enqueues via k_msgq_put_front()
 *       and the thread checks the prepend (LIFO) ordering.
 *
 * @see k_msgq_put()
 * @see k_msgq_put_front()
 * @see k_msgq_get()
 */
ZTEST(msgq_api, test_msgq_isr)
{
	static struct k_msgq stack_msgq;

	/**TESTPOINT: init via k_msgq_init*/
	k_msgq_init(&stack_msgq, tbuffer, MSG_SIZE, MSGQ_LEN);

	msgq_isr(&stack_msgq);
	msgq_isr(&kmsgq);
}

/**
 * @brief Verify a writer pending on a full queue is served when space frees.
 *
 * @details
 * On a length-1 queue, a writer that blocks because the queue is full must be
 * unblocked and complete its put once a reader removes a message, passing the
 * data through to the reader.
 *
 * Test steps:
 * - Fill a length-1 queue, then start a writer that pends on a put.
 * - Start a reader that drains the queue.
 * - Confirm the pending put completes and the data is delivered, then purge.
 *
 * Expected result:
 * - The blocked writer is woken and its message reaches the reader.
 *
 * @note Under the kernel.message_queue.put_front scenario
 *       (CONFIG_TEST_MSGQ_PUT_FRONT=y) the writer uses k_msgq_put_front(), which
 *       does not block: on a full queue it returns -ENOMSG instead of pending.
 *
 * @see k_msgq_put()
 * @see k_msgq_put_front()
 * @see k_msgq_get()
 */
ZTEST(msgq_api_1cpu, test_msgq_pend_thread)
{
	int ret;

	k_msgq_init(&msgq1, tbuffer1, MSG_SIZE, 1);
	ret = k_sem_init(&end_sema, 0, 1);
	zassert_equal(ret, 0);

	msgq_thread_data_passing(&msgq1);
}

/**
 * @brief Verify k_msgq_alloc_init() allocation success and failure paths.
 *
 * @details
 * k_msgq_alloc_init() draws its buffer from the thread's resource pool. It must
 * succeed for a request the pool can satisfy, return -ENOMEM when the requested
 * buffer exceeds the pool, and -EINVAL when the message size would overflow.
 *
 * Test steps:
 * - Alloc-init a queue that fits the pool and use it, then clean it up.
 * - Request a buffer larger than the pool and expect -ENOMEM.
 * - Request an overflowing message size and expect -EINVAL.
 *
 * Expected result:
 * - Success for a valid request; -ENOMEM and -EINVAL for the failing requests.
 *
 * @see k_msgq_alloc_init()
 * @see k_msgq_cleanup()
 */
ZTEST(msgq_api, test_msgq_alloc)
{
	int ret;

	k_msgq_alloc_init(&kmsgq_test_alloc, MSG_SIZE, MSGQ_LEN);
	msgq_isr(&kmsgq_test_alloc);
	k_msgq_cleanup(&kmsgq_test_alloc);

	/** Requesting buffer allocation from the test pool.*/
	ret = k_msgq_alloc_init(&kmsgq_test_alloc, MSG_SIZE * 128, MSGQ_LEN);
	zassert_true(ret == -ENOMEM,
		"resource pool is smaller then requested buffer");

	/* Requesting a huge size of MSG to validate overflow*/
	ret = k_msgq_alloc_init(&kmsgq_test_alloc, OVERFLOW_SIZE_MSG, MSGQ_LEN);
	zassert_true(ret == -EINVAL, "Invalid request");
}

/**
 * @brief Verify get-from-empty timeout behavior and cleanup-while-pending.
 *
 * @details
 * A get on an empty queue must return -ENOMSG for K_NO_WAIT, -EAGAIN after a
 * finite timeout, and block under K_FOREVER until a put arrives. While a thread
 * is pending on the queue, k_msgq_cleanup() must refuse with -EBUSY.
 *
 * Test steps:
 * - Start a thread that gets from an empty queue with K_NO_WAIT (-ENOMSG),
 *   a finite timeout (-EAGAIN), then blocks on K_FOREVER.
 * - While it is pending, call k_msgq_cleanup() and expect -EBUSY.
 * - Put a message to wake the pending getter.
 *
 * Expected result:
 * - The get returns -ENOMSG/-EAGAIN as appropriate, cleanup returns -EBUSY, and
 *   the K_FOREVER get completes once a message is put.
 *
 * @see k_msgq_get()
 * @see k_msgq_cleanup()
 */
ZTEST(msgq_api_1cpu, test_msgq_empty)
{
	int pri = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	k_msgq_init(&msgq1, tbuffer1, MSG_SIZE, 1);
	ret = k_sem_init(&end_sema, 0, 1);
	zassert_equal(ret, 0);

	tids[0] = k_thread_create(&tdata2, tstack2, STACK_SIZE,
				  get_empty_entry, &msgq1, NULL,
				  NULL, pri, 0, K_NO_WAIT);

	k_sem_take(&end_sema, K_FOREVER);
	/* that getting thread is being blocked now */
	zassert_equal(tids[0]->base.thread_state, _THREAD_PENDING);
	/* since there is a thread is waiting for message, this queue
	 * can't be cleanup
	 */
	ret = k_msgq_cleanup(&msgq1);
	zassert_equal(ret, -EBUSY);

	/* put a message to wake that getting thread */
	ret = k_msgq_put(&msgq1, &data[0], K_NO_WAIT);
	zassert_equal(ret, 0);

	k_thread_abort(tids[0]);
}

/**
 * @brief Verify put-to-full timeout behavior.
 *
 * @details
 * A put on a full queue must return -ENOMSG for K_NO_WAIT, -EAGAIN after a
 * finite timeout, and block under K_FOREVER until space becomes available.
 *
 * Test steps:
 * - Fill a length-1 queue, then start a thread that puts with K_NO_WAIT
 *   (-ENOMSG), a finite timeout (-EAGAIN), then blocks on K_FOREVER.
 * - Confirm the thread is pending after the non-blocking attempts.
 *
 * Expected result:
 * - The put returns -ENOMSG/-EAGAIN as appropriate and blocks under K_FOREVER.
 *
 * @see k_msgq_put()
 */
ZTEST(msgq_api_1cpu, test_msgq_full)
{
	int pri = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	k_msgq_init(&msgq1, tbuffer1, MSG_SIZE, 1);
	ret = k_sem_init(&end_sema, 0, 1);
	zassert_equal(ret, 0);

	ret = k_msgq_put(&msgq1, &data[0], K_NO_WAIT);
	zassert_equal(ret, 0);

	tids[0] = k_thread_create(&tdata2, tstack2, STACK_SIZE,
				  put_full_entry, &msgq1, NULL,
				  NULL, pri, 0, K_NO_WAIT);
	k_sem_take(&end_sema, K_FOREVER);
	/* that putting thread is being blocked now */
	zassert_equal(tids[0]->base.thread_state, _THREAD_PENDING);
	k_thread_abort(tids[0]);
}

/**
 * @brief Verify message ordering when a writer pends on a full queue.
 *
 * @details
 * With a full length-2 queue, a thread attempting another put (or put_front)
 * blocks; once the main thread drains the queue, the messages must come out in
 * the expected order, validating that pending writers do not corrupt ordering.
 *
 * Test steps:
 * - Fill a length-2 queue (using put and put_front).
 * - Start a thread that attempts a further prepend/put and pends.
 * - Drain the queue and verify the messages are returned in the expected order.
 *
 * Expected result:
 * - Messages are dequeued in the correct order despite the pending writer.
 *
 * @note The kernel.message_queue.put_front scenario
 *       (CONFIG_TEST_MSGQ_PUT_FRONT=y) fills the queue and prepends via
 *       k_msgq_put_front(), checking that a full-queue prepend returns -ENOMSG
 *       and that the front-inserted message is dequeued first.
 *
 * @see k_msgq_put()
 * @see k_msgq_put_front()
 */
ZTEST(msgq_api_1cpu, test_msgq_thread_pending)
{
	uint32_t rx_data;
	int pri = k_thread_priority_get(k_current_get()) - 1;
	int ret;

	k_msgq_init(&msgq1, tbuffer, MSG_SIZE, 2);
	ret = k_sem_init(&end_sema, 0, 1);
	zassert_equal(ret, 0);

	ret = IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ?
		k_msgq_put_front(&msgq1, &data[1]) :
		k_msgq_put(&msgq1, &data[0], K_NO_WAIT);
	zassert_equal(ret, 0);
	ret = IS_ENABLED(CONFIG_TEST_MSGQ_PUT_FRONT) ?
		k_msgq_put(&msgq1, &data[0], K_NO_WAIT) :
		k_msgq_put_front(&msgq1, &data[1]);
	zassert_equal(ret, 0);

	k_tid_t tid = k_thread_create(&tdata2, tstack2, STACK_SIZE,
					prepend_full_entry, &msgq1, NULL,
					NULL, pri, 0, K_NO_WAIT);

	/* that putting thread is being blocked now */
	k_sem_take(&end_sema, K_FOREVER);

	ret = k_msgq_get(&msgq1, &rx_data, K_FOREVER);
	zassert_equal(ret, 0);
	zassert_equal(rx_data, data[1]);

	ret = k_msgq_get(&msgq1, &rx_data, K_FOREVER);
	zassert_equal(ret, 0);
	zassert_equal(rx_data, data[0]);
	k_thread_abort(tid);
}

/**
 * @brief Test peeking at a message by index without removing it
 *
 * @details Put two distinct messages into a message queue, then use
 * k_msgq_peek_at() to read the message at each valid index and verify the
 * returned values match what was enqueued, without removing them (the used
 * count stays unchanged). Also verify that peeking at an index beyond the
 * number of queued messages returns -ENOMSG.
 *
 * @see k_msgq_peek_at()
 */
ZTEST_USER(msgq_api, test_msgq_peek_at)
{
	uint32_t read_data;

	k_msgq_purge(&kmsgq);

	zassert_equal(k_msgq_put(&kmsgq, &data[0], K_NO_WAIT), 0);
	zassert_equal(k_msgq_put(&kmsgq, &data[1], K_NO_WAIT), 0);

	/* Peek at each index; messages are queued FIFO so index 0 is oldest. */
	zassert_equal(k_msgq_peek_at(&kmsgq, &read_data, 0), 0);
	zassert_equal(read_data, data[0]);
	zassert_equal(k_msgq_peek_at(&kmsgq, &read_data, 1), 0);
	zassert_equal(read_data, data[1]);

	/* Peeking must not remove any message. */
	zassert_equal(k_msgq_num_used_get(&kmsgq), MSGQ_LEN);

	/* An index at or beyond the number of queued messages returns -ENOMSG. */
	zassert_equal(k_msgq_peek_at(&kmsgq, &read_data, MSGQ_LEN), -ENOMSG);

	k_msgq_purge(&kmsgq);
}

/** Order in which the receivers of test_msgq_waiter_order got a message. */
static ZTEST_BMEM struct {
	k_tid_t tid;
	uint32_t msg;
} rx_order[3];
static ZTEST_BMEM atomic_t rx_count;

static void receive_one_entry(void *pq, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct k_msgq *q = pq;
	uint32_t msg;

	if (k_msgq_get(q, &msg, TIMEOUT) != 0) {
		/* Exit quietly: the missing entry fails the rx_count check
		 * in the test body, which cleanly reports the failure there.
		 */
		return;
	}

	atomic_val_t i = atomic_inc(&rx_count);

	rx_order[i].tid = k_current_get();
	rx_order[i].msg = msg;
}

/**
 * @brief Verify messages go to the highest-priority, longest-waiting receiver.
 *
 * @details
 * When several threads wait for a message, each sent message must be
 * delivered to the highest-priority waiter, and among waiters of equal
 * priority to the one that has waited the longest.
 *
 * Test steps:
 * - Block two equal-priority receivers on an empty queue in a known order,
 *   then a third receiver with higher priority.
 * - Send three distinct messages, letting each delivery finish.
 * - Record which receiver got which message.
 *
 * Expected result:
 * - The first message goes to the high-priority receiver although it
 *   arrived last, the second to the longest-waiting equal-priority
 *   receiver, the third to the remaining one.
 *
 * @see k_msgq_get()
 * @see k_msgq_put()
 */
ZTEST(msgq_api_1cpu, test_msgq_waiter_order)
{
	uint32_t msgs[3] = {0x111, 0x222, 0x333};

	k_msgq_init(&msgq1, tbuffer1, MSG_SIZE, 1);
	atomic_clear(&rx_count);

	/* Two equal-priority receivers pend first, in a known order... */
	k_tid_t first = k_thread_create(&tdata, tstack, STACK_SIZE, receive_one_entry, &msgq1, NULL,
					NULL, K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	k_msleep(10);
	k_tid_t second = k_thread_create(&tdata1, tstack1, STACK_SIZE, receive_one_entry, &msgq1,
					 NULL, NULL, K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	k_msleep(10);
	/* ...then a higher-priority receiver pends last. */
	k_tid_t highest = k_thread_create(&tdata2, tstack2, STACK_SIZE, receive_one_entry, &msgq1,
					  NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_msleep(10);

	for (int i = 0; i < 3; i++) {
		zassert_equal(k_msgq_put(&msgq1, &msgs[i], K_NO_WAIT), 0);
		k_msleep(10);
	}

	zassert_equal(k_thread_join(first, TIMEOUT), 0);
	zassert_equal(k_thread_join(second, TIMEOUT), 0);
	zassert_equal(k_thread_join(highest, TIMEOUT), 0);

	zassert_equal(atomic_get(&rx_count), 3, "not every receiver got a message");

	/* Priority wins over waiting time... */
	zassert_equal(rx_order[0].tid, highest, "first message bypassed the priority order");
	zassert_equal(rx_order[0].msg, msgs[0]);
	/* ...and equal priorities are served longest-waiting first. */
	zassert_equal(rx_order[1].tid, first, "tie not broken by waiting time");
	zassert_equal(rx_order[1].msg, msgs[1]);
	zassert_equal(rx_order[2].tid, second, "last message went to the wrong receiver");
	zassert_equal(rx_order[2].msg, msgs[2]);
}

/**
 * @}
 */
