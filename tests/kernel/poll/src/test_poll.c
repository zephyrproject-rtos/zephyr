/*
 * Copyright (c) 2017 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>

/* global values and data structures */
struct fifo_msg {
	void *private;
	uint32_t msg;
};

struct lifo_msg {
	void *private;
	uint32_t msg;
};

#define SIGNAL_RESULT 0x1ee7d00d
#define FIFO_MSG_VALUE 0xdeadbeef
#define LIFO_MSG_VALUE 0xcafef00d
#define MSGQ_MSG_SIZE 4
#define MSGQ_MAX_MSGS 16
#define MSGQ_MSG_VALUE {'a', 'b', 'c', 'd'}
#define PIPE_DATA "atad_epip"
#define STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)

/** @cond INTERNAL_HIDDEN */
/* verify k_poll() without waiting */
static struct k_sem no_wait_sem;
static struct k_fifo no_wait_fifo;
static struct k_lifo no_wait_lifo;
static struct k_poll_signal no_wait_signal;
K_PIPE_DEFINE(no_wait_pipe, 32, 1);
K_PIPE_DEFINE(closed_empty_pipe, 32, 1);
K_PIPE_DEFINE(closed_data_pipe, 32, 1);
K_PIPE_DEFINE(close_wake_pipe, 32, 1);
static struct k_poll_signal test_signal;
#ifndef CONFIG_USERSPACE
static struct k_msgq no_wait_msgq;
#endif
static struct k_sem zero_events_sem;
static struct k_thread test_thread;
static struct k_thread test_loprio_thread;
K_THREAD_STACK_DEFINE(test_stack, STACK_SIZE);
K_THREAD_STACK_DEFINE(test_loprio_stack, STACK_SIZE);
K_MSGQ_DEFINE(msgq_high_prio_thread, sizeof(unsigned int), 4, 4);
static K_THREAD_STACK_DEFINE(high_prio_stack_area, 4096);
static struct k_thread high_prio_data;
static volatile bool wake_up_by_poll = true;
/** @endcond */

/**
 * @brief Test cases to verify poll
 *
 * @defgroup kernel_poll_tests Poll tests
 *
 * @ingroup all_tests
 *
 * @{
 * @}
 */

/**
 * @brief Test poll events with no wait
 *
 * @ingroup kernel_poll_tests
 *
 * @see K_POLL_EVENT_INITIALIZER(), k_poll_signal_init(),
 * k_poll_signal_raise(), k_poll_signal_check()
 * @verifies ZEP-SRS-33-1
 * @verifies ZEP-SRS-33-3
 * @verifies ZEP-SRS-33-4
 * @verifies ZEP-SRS-33-11
 * @verifies ZEP-SRS-33-13
 * @verifies ZEP-SRS-33-14
 */
ZTEST_USER(poll_api_1cpu, test_poll_no_wait)
{
	struct fifo_msg fifo_msg = { NULL, FIFO_MSG_VALUE }, *fifo_msg_ptr;
	struct lifo_msg lifo_msg = { NULL, LIFO_MSG_VALUE }, *lifo_msg_ptr;
	unsigned int signaled;
	char msgq_recv_buf[MSGQ_MSG_SIZE] = {0};
	char msgq_msg[MSGQ_MSG_SIZE] = MSGQ_MSG_VALUE;
	char pipe_recv_buf[sizeof(PIPE_DATA) + 4];
	int result;
	struct k_msgq *mq;
#ifdef CONFIG_USERSPACE
	mq = k_object_alloc(K_OBJ_MSGQ);
	zassert_not_null(mq, "");
#else
	mq = &no_wait_msgq;
#endif

	k_sem_init(&no_wait_sem, 1, 1);
	k_fifo_init(&no_wait_fifo);
	k_lifo_init(&no_wait_lifo);
	k_poll_signal_init(&no_wait_signal);

	k_msgq_alloc_init(mq, MSGQ_MSG_SIZE, MSGQ_MAX_MSGS);

	k_pipe_write(&no_wait_pipe, (const uint8_t *)PIPE_DATA, sizeof(PIPE_DATA), K_NO_WAIT);

	struct k_poll_event events[] = {
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SEM_AVAILABLE,
					 K_POLL_MODE_NOTIFY_ONLY,
					 &no_wait_sem),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
					 K_POLL_MODE_NOTIFY_ONLY,
					 &no_wait_fifo),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SIGNAL,
					 K_POLL_MODE_NOTIFY_ONLY,
					 &no_wait_signal),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_IGNORE,
					 K_POLL_MODE_NOTIFY_ONLY,
					 NULL),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_MSGQ_DATA_AVAILABLE,
					 K_POLL_MODE_NOTIFY_ONLY,
					 mq),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_PIPE_DATA_AVAILABLE,
					 K_POLL_MODE_NOTIFY_ONLY,
					 &no_wait_pipe),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_LIFO_DATA_AVAILABLE,
					 K_POLL_MODE_NOTIFY_ONLY,
					 &no_wait_lifo),
	};

#ifdef CONFIG_USERSPACE
	/* Test that k_poll() syscall handler safely handles being
	 * fed garbage
	 *
	 * TODO: Where possible migrate these to the main k_poll()
	 * implementation
	 */

	zassert_equal(k_poll(events, INT_MAX, K_NO_WAIT), -EINVAL);
	zassert_equal(k_poll(events, 4096, K_NO_WAIT), -ENOMEM);

	/* Allow zero events */
	zassert_equal(k_poll(events, 0, K_NO_WAIT), -EAGAIN);

	struct k_poll_event bad_events[] = {
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SEM_AVAILABLE,
					 K_POLL_NUM_MODES,
					 &no_wait_sem),
	};
	zassert_equal(k_poll(bad_events, ARRAY_SIZE(bad_events), K_NO_WAIT),
		      -EINVAL,
		      NULL);

	/* can't use the initializer to misconstruct this */
	struct k_poll_event bad_events2[] = {
		{ .type = 0xFU,
		  .state = K_POLL_STATE_NOT_READY,
		  .mode = K_POLL_MODE_NOTIFY_ONLY,
		  .obj = &no_wait_sem,
		},
	};
	zassert_equal(k_poll(bad_events2, ARRAY_SIZE(bad_events), K_NO_WAIT),
		      -EINVAL,
		      NULL);
#endif /* CONFIG_USERSPACE */

	/* test polling events that are already ready */
	zassert_false(k_fifo_alloc_put(&no_wait_fifo, &fifo_msg));
	zassert_false(k_lifo_alloc_put(&no_wait_lifo, &lifo_msg));
	k_poll_signal_raise(&no_wait_signal, SIGNAL_RESULT);
	zassert_false(k_msgq_put(mq, msgq_msg, K_NO_WAIT));

	zassert_equal(k_poll(events, ARRAY_SIZE(events), K_NO_WAIT), 0);

	zassert_equal(events[0].state, K_POLL_STATE_SEM_AVAILABLE);
	zassert_equal(k_sem_take(&no_wait_sem, K_NO_WAIT), 0);

	zassert_equal(events[1].state, K_POLL_STATE_FIFO_DATA_AVAILABLE);
	fifo_msg_ptr = k_fifo_get(&no_wait_fifo, K_NO_WAIT);
	zassert_not_null(fifo_msg_ptr);
	zassert_equal(fifo_msg_ptr, &fifo_msg);
	zassert_equal(fifo_msg_ptr->msg, FIFO_MSG_VALUE);

	zassert_equal(events[2].state, K_POLL_STATE_SIGNALED);
	k_poll_signal_check(&no_wait_signal, &signaled, &result);
	zassert_not_equal(signaled, 0);
	zassert_equal(result, SIGNAL_RESULT);

	zassert_equal(events[3].state, K_POLL_STATE_NOT_READY);

	zassert_equal(events[4].state, K_POLL_STATE_MSGQ_DATA_AVAILABLE);
	zassert_false(k_msgq_get(mq, msgq_recv_buf, K_NO_WAIT));
	zassert_false(memcmp(msgq_msg, msgq_recv_buf, MSGQ_MSG_SIZE));

	zassert_equal(events[5].state, K_POLL_STATE_PIPE_DATA_AVAILABLE);
	result = k_pipe_read(&no_wait_pipe, (uint8_t *)pipe_recv_buf,
			     sizeof(pipe_recv_buf), K_NO_WAIT);
	zassert_equal(result, sizeof(PIPE_DATA));
	zassert_str_equal(pipe_recv_buf, PIPE_DATA);

	zassert_equal(events[6].state, K_POLL_STATE_LIFO_DATA_AVAILABLE);
	zassert_equal(events[6].lifo, &no_wait_lifo);
	lifo_msg_ptr = k_lifo_get(&no_wait_lifo, K_NO_WAIT);
	zassert_not_null(lifo_msg_ptr);
	zassert_equal(lifo_msg_ptr, &lifo_msg);
	zassert_equal(lifo_msg_ptr->msg, LIFO_MSG_VALUE);

	/* verify events are not ready anymore (user has to clear them first) */
	events[0].state = K_POLL_STATE_NOT_READY;
	events[1].state = K_POLL_STATE_NOT_READY;
	events[2].state = K_POLL_STATE_NOT_READY;
	events[3].state = K_POLL_STATE_NOT_READY;
	events[4].state = K_POLL_STATE_NOT_READY;
	events[5].state = K_POLL_STATE_NOT_READY;
	events[6].state = K_POLL_STATE_NOT_READY;
	k_poll_signal_reset(&no_wait_signal);

	zassert_equal(k_poll(events, ARRAY_SIZE(events), K_NO_WAIT), -EAGAIN);
	zassert_equal(events[0].state, K_POLL_STATE_NOT_READY);
	zassert_equal(events[1].state, K_POLL_STATE_NOT_READY);
	zassert_equal(events[2].state, K_POLL_STATE_NOT_READY);
	zassert_equal(events[3].state, K_POLL_STATE_NOT_READY);
	zassert_equal(events[4].state, K_POLL_STATE_NOT_READY);
	zassert_equal(events[5].state, K_POLL_STATE_NOT_READY);
	zassert_equal(events[6].state, K_POLL_STATE_NOT_READY);

	zassert_not_equal(k_sem_take(&no_wait_sem, K_NO_WAIT), 0);
	zassert_is_null(k_fifo_get(&no_wait_fifo, K_NO_WAIT));
	zassert_is_null(k_lifo_get(&no_wait_lifo, K_NO_WAIT));
	zassert_not_equal(k_msgq_get(mq, msgq_recv_buf, K_NO_WAIT), 0);
}

/* verify k_poll() that has to wait */
static struct k_msgq wait_msgq;
static struct k_msgq *wait_msgq_ptr;

static K_SEM_DEFINE(wait_sem, 0, 1);
static K_FIFO_DEFINE(wait_fifo);
static K_LIFO_DEFINE(wait_lifo);
static struct k_poll_signal wait_signal =
	K_POLL_SIGNAL_INITIALIZER(wait_signal);

struct fifo_msg wait_fifo_msg = { NULL, FIFO_MSG_VALUE };
struct lifo_msg wait_lifo_msg = { NULL, LIFO_MSG_VALUE };

K_PIPE_DEFINE(wait_pipe, 32, 1);

#define TAG_0 10
#define TAG_1 11
#define TAG_2 12
#define TAG_3 13
#define TAG_4 14
#define TAG_5 15

struct k_poll_event wait_events[] = {
	K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_SEM_AVAILABLE,
					K_POLL_MODE_NOTIFY_ONLY,
					&wait_sem, TAG_0),
	K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
					K_POLL_MODE_NOTIFY_ONLY,
					&wait_fifo, TAG_1),
	K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_SIGNAL,
					K_POLL_MODE_NOTIFY_ONLY,
					&wait_signal, TAG_2),
	K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_IGNORE,
					K_POLL_MODE_NOTIFY_ONLY,
					NULL),
	K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_MSGQ_DATA_AVAILABLE,
					K_POLL_MODE_NOTIFY_ONLY,
					&wait_msgq, TAG_3),
	K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_PIPE_DATA_AVAILABLE,
					K_POLL_MODE_NOTIFY_ONLY,
					&wait_pipe, TAG_4),
	K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_LIFO_DATA_AVAILABLE,
					K_POLL_MODE_NOTIFY_ONLY,
					&wait_lifo, TAG_5),
};

#define USE_FIFO (1 << 0)
#define USE_MSGQ (1 << 1)
#define USE_PIPE (1 << 2)
#define USE_LIFO (1 << 3)

static void poll_wait_helper(void *use_queuelike, void *msgq, void *p3)
{
	(void)p3;

	k_sleep(K_MSEC(250));

	k_sem_give(&wait_sem);

	uintptr_t flags = (uintptr_t)use_queuelike;

	if (flags & USE_FIFO) {
		k_fifo_alloc_put(&wait_fifo, &wait_fifo_msg);
	}

	k_poll_signal_raise(&wait_signal, SIGNAL_RESULT);

	if (flags & USE_MSGQ) {
		char m[] = MSGQ_MSG_VALUE;

		k_msgq_put(msgq, &m[0], K_FOREVER);
	}

	if (flags & USE_PIPE) {
		k_pipe_write(&wait_pipe, (const uint8_t *)PIPE_DATA, sizeof(PIPE_DATA), K_NO_WAIT);
	}

	if (flags & USE_LIFO) {
		k_lifo_alloc_put(&wait_lifo, &wait_lifo_msg);
	}
}

enum check_results_event_type {
	CHECK_IGNORE,
	CHECK_SIGNAL,
	CHECK_SEM,
	CHECK_FIFO,
	CHECK_LIFO,
	CHECK_MSGQ,
	CHECK_PIPE,
};

/* check results for multiple events */
void check_results(struct k_poll_event *events, uint32_t event_type, bool is_available)
{
	struct fifo_msg *fifo_msg_ptr;
	struct lifo_msg *lifo_msg_ptr;
	char msgq_recv_buf[MSGQ_MSG_SIZE] = {0};
	char msg[] = MSGQ_MSG_VALUE;
	char pipe_recv_buf[sizeof(PIPE_DATA) + 4];
	int result;

	switch (event_type) {
	case CHECK_SEM:
		if (is_available) {
			zassert_equal(events->state, K_POLL_STATE_SEM_AVAILABLE);
			zassert_equal(k_sem_take(&wait_sem, K_NO_WAIT), 0);
			zassert_equal(events->tag, TAG_0);
			/* reset to not ready */
			events->state = K_POLL_STATE_NOT_READY;
		} else {
			zassert_equal(events->state, K_POLL_STATE_NOT_READY);
			zassert_equal(k_sem_take(&wait_sem, K_NO_WAIT), -EBUSY);
			zassert_equal(events->tag, TAG_0);
		}
		break;
	case CHECK_FIFO:
		if (is_available) {
			zassert_equal(events->state, K_POLL_STATE_FIFO_DATA_AVAILABLE);
			fifo_msg_ptr = k_fifo_get(&wait_fifo, K_NO_WAIT);
			zassert_not_null(fifo_msg_ptr);
			zassert_equal(fifo_msg_ptr, &wait_fifo_msg);
			zassert_equal(fifo_msg_ptr->msg, FIFO_MSG_VALUE);
			zassert_equal(events->tag, TAG_1);
			/* reset to not ready */
			events->state = K_POLL_STATE_NOT_READY;
		} else {
			zassert_equal(events->state, K_POLL_STATE_NOT_READY);
		}
		break;
	case CHECK_LIFO:
		if (is_available) {
			zassert_equal(events->state, K_POLL_STATE_LIFO_DATA_AVAILABLE);
			lifo_msg_ptr = k_lifo_get(&wait_lifo, K_NO_WAIT);
			zassert_not_null(lifo_msg_ptr);
			zassert_equal(lifo_msg_ptr, &wait_lifo_msg);
			zassert_equal(lifo_msg_ptr->msg, LIFO_MSG_VALUE);
			zassert_equal(events->tag, TAG_5);
			/* reset to not ready */
			events->state = K_POLL_STATE_NOT_READY;
		} else {
			zassert_equal(events->state, K_POLL_STATE_NOT_READY);
		}
		break;
	case CHECK_SIGNAL:
		if (is_available) {
			zassert_equal(wait_events[2].state, K_POLL_STATE_SIGNALED);
			zassert_equal(wait_signal.signaled, 1);
			zassert_equal(wait_signal.result, SIGNAL_RESULT);
			zassert_equal(wait_events[2].tag, TAG_2);
			/* reset to not ready */
			events->state = K_POLL_STATE_NOT_READY;
			wait_signal.signaled = 0U;
		} else {
			zassert_equal(events->state, K_POLL_STATE_NOT_READY);
		}
		break;
	case CHECK_IGNORE:
		zassert_equal(wait_events[3].state, K_POLL_STATE_NOT_READY);
		break;
	case CHECK_MSGQ:
		if (is_available) {
			zassert_equal(events->state, K_POLL_STATE_MSGQ_DATA_AVAILABLE);

			zassert_false(k_msgq_get(wait_msgq_ptr, msgq_recv_buf, K_NO_WAIT));
			zassert_false(memcmp(msg, msgq_recv_buf, MSGQ_MSG_SIZE));
			zassert_equal(events->tag, TAG_3);
			/* reset to not ready */
			events->state = K_POLL_STATE_NOT_READY;
		} else {
			zassert_equal(events->state, K_POLL_STATE_NOT_READY);
		}
		break;
	case CHECK_PIPE:
		if (is_available) {
			zassert_equal(events->state, K_POLL_STATE_PIPE_DATA_AVAILABLE);
			result = k_pipe_read(&wait_pipe, (uint8_t *)pipe_recv_buf,
					     sizeof(pipe_recv_buf), K_NO_WAIT);
			zassert_equal(result, sizeof(PIPE_DATA));
			zassert_str_equal(pipe_recv_buf, PIPE_DATA);
			zassert_equal(events->tag, TAG_4);
			/* reset to not ready */
			events->state = K_POLL_STATE_NOT_READY;
		} else {
			zassert_equal(events->state, K_POLL_STATE_NOT_READY);
		}
		break;
	default:
		__ASSERT(false, "invalid event type (0x%x)\n", event_type);
		break;
	}
}

/**
 * @brief Test polling with wait
 *
 * @ingroup kernel_poll_tests
 *
 * @details
 * Test Objective:
 * - Test the poll operation which enables waiting concurrently
 * for one/two/all conditions to be fulfilled.
 * - set a single timeout argument indicating
 * the maximum amount of time a thread shall wait.
 *
 * Testing techniques:
 * - function and block box testing.
 * - Interface testing.
 * - Dynamic analysis and testing.
 *
 * Prerequisite Conditions:
 * - CONFIG_TEST_USERSPACE
 * - CONFIG_DYNAMIC_OBJECTS
 * - CONFIG_POLL
 *
 * Input Specifications:
 * - N/A
 *
 * Test Procedure:
 * -# Use FIFO/semaphore/signal/message queue object to define poll event.
 * -# Initialize the FIFO/semaphore/signal/message queue object.
 * -# Create a thread to put FIFO,
 * give semaphore, raise signal, and put message queue.
 * -# Check the result when signal is raised,
 * semaphore is given, fifo is filled, and message is received.
 * -# Check the result when no event is satisfied.
 * -# Check the result when only semaphore is given.
 * -# Check the result when only FIFO is filled.
 * -# Check the result when only signal is raised.
 * -# Check the result when only message is received.
 *
 * Expected Test Result:
 * - FIFO/semaphore/signal/message queue events available/waitable in poll.
 *
 * Pass/Fail Criteria:
 * - Successful if check points in test procedure are all passed, otherwise failure.
 *
 * Assumptions and Constraints:
 * - N/A
 *
 * @see k_poll_signal_init(), k_poll()
 * @verifies ZEP-SRS-33-1
 * @verifies ZEP-SRS-33-2
 * @verifies ZEP-SRS-33-4
 * @verifies ZEP-SRS-33-11
 * @verifies ZEP-SRS-33-13
 * @verifies ZEP-SRS-33-14
 */
ZTEST(poll_api_1cpu, test_poll_wait)
{
	const int main_low_prio = 10;

#ifdef CONFIG_USERSPACE
	wait_msgq_ptr = k_object_alloc(K_OBJ_MSGQ);
	k_msgq_alloc_init(wait_msgq_ptr, MSGQ_MSG_SIZE, MSGQ_MAX_MSGS);

	k_poll_event_init(&wait_events[4],
			  K_POLL_TYPE_MSGQ_DATA_AVAILABLE,
			  K_POLL_MODE_NOTIFY_ONLY,
			  wait_msgq_ptr);
	wait_events[4].tag = TAG_3;
#else
	wait_msgq_ptr = &wait_msgq;
	k_msgq_alloc_init(wait_msgq_ptr, MSGQ_MSG_SIZE, MSGQ_MAX_MSGS);
#endif
	int rc;

	int old_prio = k_thread_priority_get(k_current_get());

	k_poll_signal_init(&wait_signal);
	/*
	 * Wait for 4 non-ready events to become ready from a higher priority
	 * thread.
	 */
	k_thread_priority_set(k_current_get(), main_low_prio);

	k_tid_t tid1 = k_thread_create(&test_thread, test_stack,
			K_THREAD_STACK_SIZEOF(test_stack),
			poll_wait_helper, (void *)(USE_FIFO | USE_MSGQ | USE_PIPE | USE_LIFO),
			wait_msgq_ptr, 0, main_low_prio - 1,
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	rc = k_poll(wait_events, ARRAY_SIZE(wait_events), K_NO_WAIT);
	zassert_equal(rc, -EAGAIN, "should return EAGAIN with K_NO_WAIT");

	rc = k_poll(wait_events, ARRAY_SIZE(wait_events), K_SECONDS(1));

	k_thread_priority_set(k_current_get(), old_prio);

	zassert_equal(rc, 0);
	/* all events should be available. */

	check_results(&wait_events[0], CHECK_SEM, true);
	check_results(&wait_events[1], CHECK_FIFO, true);
	check_results(&wait_events[2], CHECK_SIGNAL, true);
	check_results(&wait_events[3], CHECK_IGNORE, true);
	check_results(&wait_events[4], CHECK_MSGQ, true);
	check_results(&wait_events[5], CHECK_PIPE, true);
	check_results(&wait_events[6], CHECK_LIFO, true);

	/* verify events are not ready anymore */
	zassert_equal(k_poll(wait_events, ARRAY_SIZE(wait_events),
			     K_SECONDS(1)), -EAGAIN);
	/* all events should not be available. */

	check_results(&wait_events[0], CHECK_SEM, false);
	check_results(&wait_events[1], CHECK_FIFO, false);
	check_results(&wait_events[2], CHECK_SIGNAL, false);
	check_results(&wait_events[3], CHECK_IGNORE, false);
	check_results(&wait_events[4], CHECK_MSGQ, false);
	check_results(&wait_events[5], CHECK_PIPE, false);
	check_results(&wait_events[6], CHECK_LIFO, false);

	/*
	 * Wait for 2 out of 4 non-ready events to become ready from a higher
	 * priority thread.
	 */
	k_thread_priority_set(k_current_get(), main_low_prio);

	k_tid_t tid2 = k_thread_create(&test_thread, test_stack,
			K_THREAD_STACK_SIZEOF(test_stack),
			poll_wait_helper,
			0, 0, 0, main_low_prio - 1, 0, K_NO_WAIT);

	rc = k_poll(wait_events, ARRAY_SIZE(wait_events), K_SECONDS(1));

	k_thread_priority_set(k_current_get(), old_prio);

	zassert_equal(rc, 0);

	check_results(&wait_events[0], CHECK_SEM, true);
	check_results(&wait_events[1], CHECK_FIFO, false);
	check_results(&wait_events[2], CHECK_SIGNAL, true);
	check_results(&wait_events[4], CHECK_MSGQ, false);
	check_results(&wait_events[5], CHECK_PIPE, false);
	check_results(&wait_events[6], CHECK_LIFO, false);

	/*
	 * Wait for each event to be ready from a lower priority thread, one at
	 * a time.
	 */
	k_tid_t tid3 = k_thread_create(&test_thread, test_stack,
			K_THREAD_STACK_SIZEOF(test_stack),
			poll_wait_helper,
			(void *)(USE_FIFO | USE_MSGQ | USE_LIFO), wait_msgq_ptr, 0,
			old_prio + 1, K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	/* semaphore */
	rc = k_poll(wait_events, ARRAY_SIZE(wait_events), K_SECONDS(1));
	zassert_equal(rc, 0);

	check_results(&wait_events[0], CHECK_SEM, true);
	check_results(&wait_events[1], CHECK_FIFO, false);
	check_results(&wait_events[2], CHECK_SIGNAL, false);
	check_results(&wait_events[4], CHECK_MSGQ, false);
	check_results(&wait_events[5], CHECK_PIPE, false);
	check_results(&wait_events[6], CHECK_LIFO, false);

	/* fifo */
	rc = k_poll(wait_events, ARRAY_SIZE(wait_events), K_SECONDS(1));

	zassert_equal(rc, 0);

	check_results(&wait_events[0], CHECK_SEM, false);
	check_results(&wait_events[1], CHECK_FIFO, true);
	check_results(&wait_events[2], CHECK_SIGNAL, false);
	check_results(&wait_events[4], CHECK_MSGQ, false);
	check_results(&wait_events[5], CHECK_PIPE, false);
	check_results(&wait_events[6], CHECK_LIFO, false);

	/* poll signal */
	rc = k_poll(wait_events, ARRAY_SIZE(wait_events), K_SECONDS(1));

	zassert_equal(rc, 0);

	check_results(&wait_events[0], CHECK_SEM, false);
	check_results(&wait_events[1], CHECK_FIFO, false);
	check_results(&wait_events[2], CHECK_SIGNAL, true);
	check_results(&wait_events[4], CHECK_MSGQ, false);
	check_results(&wait_events[5], CHECK_PIPE, false);
	check_results(&wait_events[6], CHECK_LIFO, false);

	/* message queue */
	rc = k_poll(wait_events, ARRAY_SIZE(wait_events), K_SECONDS(1));

	zassert_equal(rc, 0);

	check_results(&wait_events[0], CHECK_SEM, false);
	check_results(&wait_events[1], CHECK_FIFO, false);
	check_results(&wait_events[2], CHECK_SIGNAL, false);
	check_results(&wait_events[4], CHECK_MSGQ, true);
	check_results(&wait_events[5], CHECK_PIPE, false);
	check_results(&wait_events[6], CHECK_LIFO, false);

	/* lifo */
	rc = k_poll(wait_events, ARRAY_SIZE(wait_events), K_SECONDS(1));

	zassert_equal(rc, 0);

	check_results(&wait_events[0], CHECK_SEM, false);
	check_results(&wait_events[1], CHECK_FIFO, false);
	check_results(&wait_events[2], CHECK_SIGNAL, false);
	check_results(&wait_events[4], CHECK_MSGQ, false);
	check_results(&wait_events[5], CHECK_PIPE, false);
	check_results(&wait_events[6], CHECK_LIFO, true);

	k_thread_abort(tid1);
	k_thread_abort(tid2);
	k_thread_abort(tid3);
}

/* verify k_poll() that waits on object which gets cancellation */

static struct k_fifo cancel_fifo;
static struct k_fifo non_cancel_fifo;

static void poll_cancel_helper(void *p1, void *p2, void *p3)
{
	(void)p1; (void)p2; (void)p3;

	static struct fifo_msg msg;

	k_sleep(K_MSEC(100));

	k_fifo_cancel_wait(&cancel_fifo);

	k_fifo_alloc_put(&non_cancel_fifo, &msg);
}

/**
 * @brief Test polling of cancelled fifo
 *
 * @details Test the FIFO(queue) data available/cancelable events
 * as events in poll.
 *
 * @ingroup kernel_poll_tests
 *
 * @see k_poll(), k_fifo_cancel_wait(), k_fifo_alloc_put
 */
void test_poll_cancel(bool is_main_low_prio)
{
	const int main_low_prio = 10;
	int old_prio = k_thread_priority_get(k_current_get());
	int rc;

	struct k_poll_event cancel_events[] = {
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
					K_POLL_MODE_NOTIFY_ONLY,
					&cancel_fifo),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
					K_POLL_MODE_NOTIFY_ONLY,
					&non_cancel_fifo),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_IGNORE,
					K_POLL_MODE_NOTIFY_ONLY,
					NULL),
	};

	k_fifo_init(&cancel_fifo);
	k_fifo_init(&non_cancel_fifo);

	if (is_main_low_prio) {
		k_thread_priority_set(k_current_get(), main_low_prio);
	}

	k_tid_t tid = k_thread_create(&test_thread, test_stack,
			K_THREAD_STACK_SIZEOF(test_stack),
			poll_cancel_helper, (void *)1, 0, 0,
			main_low_prio - 1, K_USER | K_INHERIT_PERMS,
			K_NO_WAIT);

	rc = k_poll(cancel_events, ARRAY_SIZE(cancel_events), K_SECONDS(1));

	k_thread_priority_set(k_current_get(), old_prio);

	zassert_equal(rc, -EINTR);

	zassert_equal(cancel_events[0].state, K_POLL_STATE_CANCELLED);

	if (is_main_low_prio) {
		/* If poller thread is lower priority than threads which
		 * generate poll events, it may get multiple poll events
		 * at once.
		 */
		zassert_equal(cancel_events[1].state, K_POLL_STATE_FIFO_DATA_AVAILABLE);
	} else {
		/* Otherwise, poller thread will be woken up on first
		 * event triggered.
		 */
		zassert_equal(cancel_events[1].state, K_POLL_STATE_NOT_READY);
	}

	k_thread_abort(tid);
}

/**
 * @brief k_poll() reports cancellation when a polled FIFO is cancelled (low-priority poller)
 *
 * @ingroup kernel_poll_tests
 * @verifies ZEP-SRS-33-4
 */
ZTEST(poll_api_1cpu, test_poll_cancel_main_low_prio)
{
	test_poll_cancel(true);
}

/**
 * @brief k_poll() reports cancellation when a polled FIFO is cancelled (high-priority poller)
 *
 * @ingroup kernel_poll_tests
 * @verifies ZEP-SRS-33-4
 */
ZTEST(poll_api_1cpu, test_poll_cancel_main_high_prio)
{
	test_poll_cancel(false);
}

#define CANCEL_POLL_TIMEOUT_MS 2000
#define CANCEL_POLL_SETTLE_MS 20
#define CANCEL_POLL_WAIT_MS (CANCEL_POLL_TIMEOUT_MS + 1000)

struct cancel_poll_waiter {
	struct k_poll_event event;
	int rc;
};

static struct k_fifo cancel_all_fifo;
static struct cancel_poll_waiter cancel_poll_waiters[2];
static struct k_thread cancel_poll_threads[2];
static K_THREAD_STACK_ARRAY_DEFINE(cancel_poll_stacks, 2, STACK_SIZE);

static void cancel_poll_waiter_thread(void *p1, void *p2, void *p3)
{
	struct cancel_poll_waiter *waiter = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_poll_event_init(&waiter->event, K_POLL_TYPE_FIFO_DATA_AVAILABLE,
			  K_POLL_MODE_NOTIFY_ONLY, &cancel_all_fifo);
	waiter->rc = k_poll(&waiter->event, 1, K_MSEC(CANCEL_POLL_TIMEOUT_MS));
}

/**
 * @brief Test that a cancelled FIFO wait ends every poll wait on it
 *
 * @details Two threads poll the same FIFO for data; k_queue_cancel_wait()
 * must end both waits with -EINTR and mark the events K_POLL_STATE_CANCELLED.
 *
 * @see k_queue_cancel_wait()
 *
 * @ingroup kernel_poll_tests
 * @verifies ZEP-SRS-33-17
 */
ZTEST(poll_api, test_poll_cancel_wakes_every_waiter)
{
	k_fifo_init(&cancel_all_fifo);

	for (size_t i = 0; i < ARRAY_SIZE(cancel_poll_waiters); i++) {
		cancel_poll_waiters[i].rc = -EINVAL;
		(void)k_thread_create(&cancel_poll_threads[i], cancel_poll_stacks[i],
				      K_THREAD_STACK_SIZEOF(cancel_poll_stacks[i]),
				      cancel_poll_waiter_thread, &cancel_poll_waiters[i], NULL,
				      NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	}

	(void)k_sleep(K_MSEC(CANCEL_POLL_SETTLE_MS));
	k_fifo_cancel_wait(&cancel_all_fifo);

	for (size_t i = 0; i < ARRAY_SIZE(cancel_poll_threads); i++) {
		zassert_equal(k_thread_join(&cancel_poll_threads[i], K_FOREVER), 0);
	}

	for (size_t i = 0; i < ARRAY_SIZE(cancel_poll_waiters); i++) {
		zassert_equal(cancel_poll_waiters[i].rc, -EINTR, "waiter %zu", i);
		zassert_equal(cancel_poll_waiters[i].event.state, K_POLL_STATE_CANCELLED,
			      "waiter %zu", i);
	}
}

struct cancel_work_poll {
	struct k_work_poll work;
	struct k_poll_event event;
	struct k_sem done;
	int result;
};

static struct cancel_work_poll cancel_work_polls[2];

static void cancel_work_poll_handler(struct k_work *work)
{
	struct k_work_poll *pwork = CONTAINER_OF(work, struct k_work_poll, work);
	struct cancel_work_poll *item = CONTAINER_OF(pwork, struct cancel_work_poll, work);

	item->result = pwork->poll_result;
	k_sem_give(&item->done);
}

/**
 * @brief Test that a cancelled FIFO wait triggers every waiting work poll
 *
 * @details Triggered work items polling the same FIFO must all be submitted
 * with a K_POLL_STATE_CANCELLED result when the wait is cancelled.
 *
 * @see k_queue_cancel_wait()
 *
 * @ingroup kernel_poll_tests
 * @verifies ZEP-SRS-33-17
 */
ZTEST(poll_api, test_poll_cancel_submits_every_work_poll)
{
	int rc[ARRAY_SIZE(cancel_work_polls)];

	k_fifo_init(&cancel_all_fifo);

	for (size_t i = 0; i < ARRAY_SIZE(cancel_work_polls); i++) {
		struct cancel_work_poll *item = &cancel_work_polls[i];

		item->result = -EINVAL;
		zassert_ok(k_sem_init(&item->done, 0, 1));
		k_work_poll_init(&item->work, cancel_work_poll_handler);
		k_poll_event_init(&item->event, K_POLL_TYPE_FIFO_DATA_AVAILABLE,
				  K_POLL_MODE_NOTIFY_ONLY, &cancel_all_fifo);
		zassert_ok(k_work_poll_submit(&item->work, &item->event, 1,
					      K_MSEC(CANCEL_POLL_TIMEOUT_MS)));
	}

	k_fifo_cancel_wait(&cancel_all_fifo);

	for (size_t i = 0; i < ARRAY_SIZE(cancel_work_polls); i++) {
		rc[i] = k_sem_take(&cancel_work_polls[i].done, K_MSEC(CANCEL_POLL_WAIT_MS));
	}

	for (size_t i = 0; i < ARRAY_SIZE(cancel_work_polls); i++) {
		zassert_equal(rc[i], 0, "item %zu", i);
		zassert_equal(cancel_work_polls[i].result, 0, "item %zu", i);
		zassert_equal(cancel_work_polls[i].event.state, K_POLL_STATE_CANCELLED,
			      "item %zu", i);
	}
}

/* verify multiple pollers */
static K_SEM_DEFINE(multi_sem, 0, 1);

static void multi_lowprio(void *p1, void *p2, void *p3)
{
	(void)p1; (void)p2; (void)p3;

	struct k_poll_event event;
	int rc;

	k_poll_event_init(&event, K_POLL_TYPE_SEM_AVAILABLE,
			  K_POLL_MODE_NOTIFY_ONLY, &multi_sem);

	(void)k_poll(&event, 1, K_FOREVER);
	rc = k_sem_take(&multi_sem, K_FOREVER);
	zassert_equal(rc, 0);
}

static K_SEM_DEFINE(multi_reply, 0, 1);

static void multi(void *p1, void *p2, void *p3)
{
	(void)p1; (void)p2; (void)p3;

	struct k_poll_event event;

	k_poll_event_init(&event, K_POLL_TYPE_SEM_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, &multi_sem);

	(void)k_poll(&event, 1, K_FOREVER);
	k_sem_take(&multi_sem, K_FOREVER);
	k_sem_give(&multi_reply);
}

static K_SEM_DEFINE(multi_ready_sem, 1, 1);

/**
 * @brief Test polling of multiple events
 *
 * @details
 * - Test the multiple semaphore events as waitable events in poll.
 *
 * @ingroup kernel_poll_tests
 *
 * @see K_POLL_EVENT_INITIALIZER(), k_poll(), k_poll_event_init()
 * @verifies ZEP-SRS-33-1
 * @verifies ZEP-SRS-33-2
 */
ZTEST(poll_api, test_poll_multi)
{
	int old_prio = k_thread_priority_get(k_current_get());
	const int main_low_prio = 10;
	int rc;

	struct k_poll_event events[] = {
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SEM_AVAILABLE,
					 K_POLL_MODE_NOTIFY_ONLY,
					 &multi_sem),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SEM_AVAILABLE,
					 K_POLL_MODE_NOTIFY_ONLY,
					 &multi_ready_sem),
	};

	k_thread_priority_set(k_current_get(), main_low_prio);

	k_tid_t tid1 = k_thread_create(&test_thread, test_stack,
			K_THREAD_STACK_SIZEOF(test_stack),
			multi, 0, 0, 0, main_low_prio - 1,
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/*
	 * create additional thread to add multiple(more than one)
	 * pending threads in events list to improve code coverage.
	 */
	k_tid_t tid2 = k_thread_create(&test_loprio_thread, test_loprio_stack,
			K_THREAD_STACK_SIZEOF(test_loprio_stack),
			multi_lowprio, 0, 0, 0, main_low_prio + 1,
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* Allow lower priority thread to add poll event in the list */
	k_sleep(K_MSEC(250));
	rc = k_poll(events, ARRAY_SIZE(events), K_SECONDS(1));

	zassert_equal(rc, 0);
	zassert_equal(events[0].state, K_POLL_STATE_NOT_READY);
	zassert_equal(events[1].state, K_POLL_STATE_SEM_AVAILABLE);

	/*
	 * free polling threads, ensuring it awoken from k_poll()
	 * and got the sem
	 */
	k_sem_give(&multi_sem);
	k_sem_give(&multi_sem);
	rc = k_sem_take(&multi_reply, K_SECONDS(1));

	zassert_equal(rc, 0);

	/* wait for polling threads to complete execution */
	k_thread_priority_set(k_current_get(), old_prio);
	k_sleep(K_MSEC(250));

	k_thread_abort(tid1);
	k_thread_abort(tid2);
}

struct sem_reset_poll_waiter {
	struct k_poll_event event;
	struct k_sem done;
	k_timeout_t timeout;
	int rc;
};

static struct k_sem sem_reset_poll;
static struct k_sem sem_reset_poll_done;
static struct k_sem sem_reset_poll_allow_give;
static struct k_thread sem_reset_poll_thread;
static K_THREAD_STACK_DEFINE(sem_reset_poll_stack, STACK_SIZE);
static struct sem_reset_poll_waiter sem_reset_poll_waiters[2];
static struct k_thread sem_reset_poll_threads[2];
static K_THREAD_STACK_ARRAY_DEFINE(sem_reset_poll_stacks, 2, STACK_SIZE);

/* Wait for the semaphore poll event and record the result. */
static void sem_reset_poll_waiter_thread(void *p1, void *p2, void *p3)
{
	struct sem_reset_poll_waiter *waiter = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_poll_event_init(&waiter->event, K_POLL_TYPE_SEM_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY,
			  &sem_reset_poll);
	waiter->rc = k_poll(&waiter->event, 1, waiter->timeout);
	k_sem_give(&waiter->done);
}

/* Delay reset long enough for the test thread to register its poll waiter. */
static void sem_reset_poll_reset_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sleep(K_MSEC(20));
	k_sem_reset(&sem_reset_poll);
	k_sem_give(&sem_reset_poll_done);
}

/* Reset the semaphore, then wait for permission to wake the poller with give. */
static void sem_reset_poll_reset_then_give_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sleep(K_MSEC(20));
	k_sem_reset(&sem_reset_poll);
	k_sem_give(&sem_reset_poll_done);
	k_sem_take(&sem_reset_poll_allow_give, K_FOREVER);
	k_sem_give(&sem_reset_poll);
}

/**
 * @brief Verify that reset does not wake a single semaphore poll waiter
 *
 * @details Resetting an unavailable semaphore must not report the semaphore
 * as available to a thread waiting in k_poll().
 *
 * @ingroup kernel_poll_tests
 */
ZTEST(poll_api, test_poll_sem_reset_single_waiter)
{
	/* Verify that the poll waiter remains pending until its timeout. */
	int rc;
	k_tid_t tid;
	struct k_poll_event event;

	k_sem_init(&sem_reset_poll, 0, 1);
	k_sem_init(&sem_reset_poll_done, 0, 1);
	k_poll_event_init(&event, K_POLL_TYPE_SEM_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY,
			  &sem_reset_poll);

	tid = k_thread_create(&sem_reset_poll_thread, sem_reset_poll_stack,
			      K_THREAD_STACK_SIZEOF(sem_reset_poll_stack),
			      sem_reset_poll_reset_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0,
			      K_NO_WAIT);

	rc = k_poll(&event, 1, K_MSEC(100));

	zassert_equal(k_sem_take(&sem_reset_poll_done, K_SECONDS(1)), 0);
	zassert_equal(rc, -EAGAIN);
	zassert_equal(event.state, K_POLL_STATE_NOT_READY);
	zassert_equal(k_sem_count_get(&sem_reset_poll), 0);

	k_thread_abort(tid);
}

/**
 * @brief Verify that reset does not wake multiple semaphore poll waiters
 *
 * @details
 * Resetting an unavailable semaphore must leave all poll waiters pending until
 * their poll timeouts expire.
 *
 * @ingroup kernel_poll_tests
 */
ZTEST(poll_api, test_poll_sem_reset_multiple_waiters)
{
	/* Verify that all poll waiters remain pending until their timeouts. */
	int rc;

	k_sem_init(&sem_reset_poll, 0, 1);

	for (size_t i = 0; i < ARRAY_SIZE(sem_reset_poll_waiters); i++) {
		struct sem_reset_poll_waiter *waiter = &sem_reset_poll_waiters[i];

		k_sem_init(&waiter->done, 0, 1);
		waiter->timeout = K_MSEC(100);
		waiter->rc = -EINVAL;
		k_thread_create(&sem_reset_poll_threads[i], sem_reset_poll_stacks[i],
				K_THREAD_STACK_SIZEOF(sem_reset_poll_stacks[i]),
				sem_reset_poll_waiter_thread, waiter, NULL, NULL, K_PRIO_PREEMPT(1),
				0, K_NO_WAIT);
	}

	k_sleep(K_MSEC(20));
	k_sem_reset(&sem_reset_poll);

	for (size_t i = 0; i < ARRAY_SIZE(sem_reset_poll_waiters); i++) {
		struct sem_reset_poll_waiter *waiter = &sem_reset_poll_waiters[i];

		rc = k_sem_take(&waiter->done, K_SECONDS(1));
		zassert_equal(rc, 0);
		zassert_equal(waiter->rc, -EAGAIN);
		zassert_equal(waiter->event.state, K_POLL_STATE_NOT_READY);
		k_thread_abort(&sem_reset_poll_threads[i]);
	}

	zassert_equal(k_sem_count_get(&sem_reset_poll), 0);
}

/**
 * @brief Verify that a semaphore poller wakes after reset and a subsequent give
 *
 * @details
 * Reset must not wake a pending poller, but a subsequent give that makes the
 * semaphore available must wake it normally.
 *
 * @ingroup kernel_poll_tests
 *
 * @see k_sem_reset(), k_sem_give(), k_poll()
 */
ZTEST(poll_api, test_poll_sem_reset_then_give)
{
	/* Verify that reset does not end the poll before the subsequent give. */
	struct sem_reset_poll_waiter *waiter = &sem_reset_poll_waiters[0];
	k_tid_t waiter_tid;
	k_tid_t reset_tid;

	k_sem_init(&sem_reset_poll, 0, 1);
	k_sem_init(&sem_reset_poll_done, 0, 1);
	k_sem_init(&sem_reset_poll_allow_give, 0, 1);
	k_sem_init(&waiter->done, 0, 1);
	waiter->timeout = K_FOREVER;
	waiter->rc = -EINVAL;

	waiter_tid = k_thread_create(&sem_reset_poll_threads[0], sem_reset_poll_stacks[0],
				     K_THREAD_STACK_SIZEOF(sem_reset_poll_stacks[0]),
				     sem_reset_poll_waiter_thread, waiter, NULL, NULL,
				     K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	k_sleep(K_MSEC(20));
	reset_tid = k_thread_create(&sem_reset_poll_thread, sem_reset_poll_stack,
				    K_THREAD_STACK_SIZEOF(sem_reset_poll_stack),
				    sem_reset_poll_reset_then_give_thread, NULL, NULL, NULL,
				    K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	zassert_equal(k_sem_take(&sem_reset_poll_done, K_SECONDS(1)), 0);
	zassert_equal(k_sem_take(&waiter->done, K_NO_WAIT), -EBUSY);

	k_sem_give(&sem_reset_poll_allow_give);

	zassert_equal(k_sem_take(&waiter->done, K_SECONDS(1)), 0);
	zassert_equal(waiter->rc, 0);
	zassert_equal(waiter->event.state, K_POLL_STATE_SEM_AVAILABLE);
	zassert_equal(k_sem_count_get(&sem_reset_poll), 1);

	k_thread_abort(reset_tid);
	k_thread_abort(waiter_tid);
}

static struct k_poll_signal signal;

static void threadstate(void *p1, void *p2, void *p3)
{
	(void)p2; (void)p3;

	k_sleep(K_MSEC(250));
	/* Update polling thread state explicitly to improve code coverage */
	k_thread_suspend(p1);
	/* Enable polling thread by signalling */
	k_poll_signal_raise(&signal, SIGNAL_RESULT);
	k_thread_resume(p1);
}

/**
 * @brief Test polling of events by manipulating polling thread state
 *
 * @details
 * - manipulating thread state to consider case where no polling thread
 * is available during event signalling.
 * - defined a signal poll as waitable events in poll and
 * verify the result after signal raised
 *
 * @ingroup kernel_poll_tests
 *
 * @see K_POLL_EVENT_INITIALIZER(), k_poll(), k_poll_signal_init(),
 * k_poll_signal_check(), k_poll_signal_raise()
 * @verifies ZEP-SRS-33-8
 */
ZTEST(poll_api_1cpu, test_poll_threadstate)
{
	unsigned int signaled;
	const int main_low_prio = 10;
	int result;

	k_poll_signal_init(&signal);

	struct k_poll_event event;

	k_poll_event_init(&event, K_POLL_TYPE_SIGNAL,
			  K_POLL_MODE_NOTIFY_ONLY, &signal);

	int old_prio = k_thread_priority_get(k_current_get());

	k_thread_priority_set(k_current_get(), main_low_prio);
	k_tid_t ztest_tid = k_current_get();

	k_tid_t tid = k_thread_create(&test_thread, test_stack,
			K_THREAD_STACK_SIZEOF(test_stack), threadstate,
			ztest_tid, 0, 0, main_low_prio - 1, K_INHERIT_PERMS,
			K_NO_WAIT);

	/* wait for spawn thread to take action */
	zassert_equal(k_poll(&event, 1, K_SECONDS(1)), 0);
	zassert_equal(event.state, K_POLL_STATE_SIGNALED);
	k_poll_signal_check(&signal, &signaled, &result);
	zassert_not_equal(signaled, 0);
	zassert_equal(result, SIGNAL_RESULT);

	event.state = K_POLL_STATE_NOT_READY;
	k_poll_signal_reset(&signal);
	/* teardown */
	k_thread_priority_set(k_current_get(), old_prio);

	k_thread_abort(tid);
}

void poll_test_grant_access(void)
{
	k_thread_access_grant(k_current_get(), &no_wait_sem, &no_wait_fifo,
			      &no_wait_lifo, &no_wait_signal, &wait_sem, &wait_fifo,
			      &wait_lifo, &cancel_fifo, &non_cancel_fifo, &wait_signal,
			      &test_thread, &test_signal, &test_stack, &multi_sem,
			      &multi_reply, &no_wait_pipe, &wait_pipe,
			      &closed_empty_pipe, &closed_data_pipe, &close_wake_pipe);
}


static void high_prio_main(void *param1, void *param2, void *param3)
{
	static struct k_poll_event poll_events[1];

	/* Setup wake-up for message queue */
	k_poll_event_init(&poll_events[0], K_POLL_TYPE_MSGQ_DATA_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY,
			  &msgq_high_prio_thread);
	(void)k_poll(poll_events, 1, K_FOREVER);

	zassert_equal(poll_events[0].state, K_POLL_STATE_MSGQ_DATA_AVAILABLE);
	zassert_equal(wake_up_by_poll, true);
}

/**
 * @brief k_poll() wakes a high-priority thread waiting on a message queue
 *
 * @ingroup kernel_poll_tests
 * @verifies ZEP-SRS-33-1
 * @verifies ZEP-SRS-33-2
 */
ZTEST(poll_api_1cpu, test_poll_msgq)
{
	int low_prio_thread_priority = 1;
	int high_prio_thread_priority = -2;
	unsigned int data_to_high_prio = 0x1234;

	k_thread_priority_set(k_current_get(), low_prio_thread_priority);

	/* Create high priority thread */
	(void)k_thread_create(&high_prio_data, high_prio_stack_area,
			      K_THREAD_STACK_SIZEOF(high_prio_stack_area), high_prio_main, NULL,
			      NULL, NULL, high_prio_thread_priority, 0, K_NO_WAIT);
	k_sleep(K_MSEC(1));
	/* Send message to high-priority thread */
	(void)k_msgq_put(&msgq_high_prio_thread, &data_to_high_prio, K_NO_WAIT);

	/* low priority thread should not execute here before wake up high priority task */
	wake_up_by_poll = false;
}

/**
 * @brief k_poll() with zero events returns -EAGAIN
 *
 * @ingroup kernel_poll_tests
 * @verifies ZEP-SRS-33-1
 */
ZTEST(poll_api_1cpu, test_poll_zero_events)
{
	struct k_poll_event event;

	k_sem_init(&zero_events_sem, 1, 1);

	k_poll_event_init(&event, K_POLL_TYPE_SEM_AVAILABLE,
			  K_POLL_MODE_NOTIFY_ONLY, &zero_events_sem);

	zassert_equal(k_poll(&event, 0, K_MSEC(50)), -EAGAIN);
}

static struct k_poll_signal lifecycle_signal;

/**
 * @brief Test poll signal initialization and raising
 *
 * @ingroup kernel_poll_tests
 *
 * @details A poll signal object initialized with k_poll_signal_init() must
 * start in the unsignaled state; raising it with k_poll_signal_raise() must
 * put it in the signaled state carrying the caller's result value, as
 * reported by k_poll_signal_check().
 *
 * @see k_poll_signal_init(), k_poll_signal_raise(), k_poll_signal_check()
 * @verifies ZEP-SRS-33-5
 * @verifies ZEP-SRS-33-6
 * @verifies ZEP-SRS-33-7
 * @verifies ZEP-SRS-33-10
 */
ZTEST(poll_api, test_poll_signal_raise)
{
	unsigned int signaled;
	int result;

	k_poll_signal_init(&lifecycle_signal);

	/* initialized signals start out unsignaled */
	k_poll_signal_check(&lifecycle_signal, &signaled, &result);
	zassert_equal(signaled, 0, "signal should start unsignaled");

	/* raising signals the object and stores the result value */
	zassert_equal(k_poll_signal_raise(&lifecycle_signal, SIGNAL_RESULT), 0);
	k_poll_signal_check(&lifecycle_signal, &signaled, &result);
	zassert_not_equal(signaled, 0, "signal should be signaled after raise");
	zassert_equal(result, SIGNAL_RESULT);
}

/**
 * @brief Test resetting a poll signal
 *
 * @ingroup kernel_poll_tests
 *
 * @details k_poll_signal_reset() must return a raised poll signal to the
 * unsignaled state.
 *
 * @see k_poll_signal_raise(), k_poll_signal_reset(), k_poll_signal_check()
 * @verifies ZEP-SRS-33-9
 */
ZTEST(poll_api, test_poll_signal_reset)
{
	unsigned int signaled;
	int result;

	k_poll_signal_init(&lifecycle_signal);
	zassert_equal(k_poll_signal_raise(&lifecycle_signal, SIGNAL_RESULT), 0);

	k_poll_signal_reset(&lifecycle_signal);
	k_poll_signal_check(&lifecycle_signal, &signaled, &result);
	zassert_equal(signaled, 0, "signal should be unsignaled after reset");
}

static struct k_poll_signal persist_signal;

/**
 * @brief Test that a raised poll signal persists until it is reset
 *
 * @ingroup kernel_poll_tests
 *
 * @details Raise a poll signal and verify it stays in the signaled state: it is
 * reported signaled by k_poll_signal_check(), and because a signal is not
 * consumed by polling it remains ready across repeated k_poll() calls. Only
 * after k_poll_signal_reset() does it return to the unsignaled state.
 *
 * @see k_poll_signal_raise(), k_poll_signal_check(), k_poll_signal_reset()
 * @verifies ZEP-SRS-33-5
 * @verifies ZEP-SRS-33-8
 */
ZTEST(poll_api, test_poll_signal_persist)
{
	struct k_poll_event event;
	unsigned int signaled;
	int result;

	k_poll_signal_init(&persist_signal);

	/* Initially unsignaled. */
	k_poll_signal_check(&persist_signal, &signaled, &result);
	zassert_equal(signaled, 0, "signal should start unsignaled");

	/* Raise it with a known result value. */
	k_poll_signal_raise(&persist_signal, SIGNAL_RESULT);
	k_poll_signal_check(&persist_signal, &signaled, &result);
	zassert_not_equal(signaled, 0, "signal should be signaled after raise");
	zassert_equal(result, SIGNAL_RESULT);

	k_poll_event_init(&event, K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY,
			  &persist_signal);

	/* A raised signal is not consumed by polling, so it stays signaled
	 * across repeated k_poll() calls until it is explicitly reset.
	 */
	for (int i = 0; i < 3; i++) {
		event.state = K_POLL_STATE_NOT_READY;
		zassert_equal(k_poll(&event, 1, K_NO_WAIT), 0,
			      "poll %d: a raised signal should be ready", i);
		zassert_equal(event.state, K_POLL_STATE_SIGNALED,
			      "poll %d: event should be signaled", i);
		k_poll_signal_check(&persist_signal, &signaled, &result);
		zassert_not_equal(signaled, 0,
			      "poll %d: signal must remain signaled (persistence)", i);
		zassert_equal(result, SIGNAL_RESULT);
	}

	/* After an explicit reset the signal returns to the unsignaled state. */
	k_poll_signal_reset(&persist_signal);
	k_poll_signal_check(&persist_signal, &signaled, &result);
	zassert_equal(signaled, 0, "signal should be unsignaled after reset");

	event.state = K_POLL_STATE_NOT_READY;
	zassert_equal(k_poll(&event, 1, K_NO_WAIT), -EAGAIN,
		      "a reset signal should no longer be ready");
	zassert_equal(event.state, K_POLL_STATE_NOT_READY);
}

/**
 * @brief Closed pipes must be poll-ready so k_pipe_read() can return -EPIPE
 *
 * @ingroup kernel_poll_tests
 *
 * @details k_pipe_read() on a closed empty pipe returns -EPIPE immediately.
 * k_poll() must do the same rather than wait forever. After leftover data is
 * drained, a closed pipe stays readable so a poll loop can observe the hangup.
 *
 * @see k_poll(), k_pipe_close(), k_pipe_read()
 */
ZTEST_USER(poll_api, test_poll_pipe_closed)
{
	struct k_poll_event empty_ev = K_POLL_EVENT_INITIALIZER(
		K_POLL_TYPE_PIPE_DATA_AVAILABLE,
		K_POLL_MODE_NOTIFY_ONLY,
		&closed_empty_pipe);
	struct k_poll_event data_ev = K_POLL_EVENT_INITIALIZER(
		K_POLL_TYPE_PIPE_DATA_AVAILABLE,
		K_POLL_MODE_NOTIFY_ONLY,
		&closed_data_pipe);
	uint8_t data[] = {0x11, 0x22, 0x33};
	uint8_t out[sizeof(data)];
	int rc;

	k_pipe_close(&closed_empty_pipe);

	rc = k_poll(&empty_ev, 1, K_NO_WAIT);
	zassert_equal(rc, 0, "closed empty pipe should be poll-ready");
	zassert_equal(empty_ev.state, K_POLL_STATE_PIPE_DATA_AVAILABLE);
	zassert_equal(k_pipe_read(&closed_empty_pipe, out, 1, K_NO_WAIT), -EPIPE);

	empty_ev.state = K_POLL_STATE_NOT_READY;
	rc = k_poll(&empty_ev, 1, K_NO_WAIT);
	zassert_equal(rc, 0, "closed pipe must stay poll-ready after a failed read");
	zassert_equal(empty_ev.state, K_POLL_STATE_PIPE_DATA_AVAILABLE);

	zassert_equal(k_pipe_write(&closed_data_pipe, data, sizeof(data), K_NO_WAIT),
		      sizeof(data));
	k_pipe_close(&closed_data_pipe);

	rc = k_poll(&data_ev, 1, K_NO_WAIT);
	zassert_equal(rc, 0);
	zassert_equal(data_ev.state, K_POLL_STATE_PIPE_DATA_AVAILABLE);
	zassert_equal(k_pipe_read(&closed_data_pipe, out, sizeof(out), K_NO_WAIT),
		      sizeof(data));
	zassert_mem_equal(out, data, sizeof(data));

	data_ev.state = K_POLL_STATE_NOT_READY;
	rc = k_poll(&data_ev, 1, K_NO_WAIT);
	zassert_equal(rc, 0, "closed pipe should stay readable after drain");
	zassert_equal(data_ev.state, K_POLL_STATE_PIPE_DATA_AVAILABLE);
	zassert_equal(k_pipe_read(&closed_data_pipe, out, 1, K_NO_WAIT), -EPIPE);
}

static void poll_pipe_close_helper(void *p1, void *p2, void *p3)
{
	(void)p1;
	(void)p2;
	(void)p3;

	k_sleep(K_MSEC(50));
	k_pipe_close(&close_wake_pipe);
}

/**
 * @brief Closing a pipe must wake a thread blocked in k_poll()
 *
 * @ingroup kernel_poll_tests
 *
 * @details Start k_poll() on an empty pipe, then close it from a higher
 * priority thread. The poller must wake with PIPE_DATA_AVAILABLE so it can
 * read and observe -EPIPE, matching k_pipe_read() waiters.
 *
 * @see k_poll(), k_pipe_close()
 */
ZTEST(poll_api_1cpu, test_poll_pipe_close_wakes)
{
	const int main_low_prio = 10;
	int old_prio = k_thread_priority_get(k_current_get());
	struct k_poll_event event;
	uint8_t byte;
	int rc;
	k_tid_t tid;

	k_poll_event_init(&event, K_POLL_TYPE_PIPE_DATA_AVAILABLE,
			  K_POLL_MODE_NOTIFY_ONLY, &close_wake_pipe);

	k_thread_priority_set(k_current_get(), main_low_prio);

	tid = k_thread_create(&test_thread, test_stack,
			      K_THREAD_STACK_SIZEOF(test_stack),
			      poll_pipe_close_helper, NULL, NULL, NULL,
			      main_low_prio - 1, K_USER | K_INHERIT_PERMS,
			      K_NO_WAIT);

	rc = k_poll(&event, 1, K_SECONDS(1));

	k_thread_priority_set(k_current_get(), old_prio);

	zassert_equal(rc, 0, "close must wake a blocked pipe poller");
	zassert_equal(event.state, K_POLL_STATE_PIPE_DATA_AVAILABLE);
	zassert_equal(k_pipe_read(&close_wake_pipe, &byte, 1, K_NO_WAIT), -EPIPE);

	k_thread_abort(tid);
}

static K_SEM_DEFINE(order_sem, 0, 1);
static K_THREAD_STACK_ARRAY_DEFINE(order_poll_stacks, 3, STACK_SIZE);
static struct k_thread order_poll_threads[3];
/** Order in which the pollers of test_poll_waiter_order were served. */
static k_tid_t poll_order[3];
static atomic_t poll_order_count;

static void ordered_poll_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct k_poll_event event = K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SEM_AVAILABLE,
							     K_POLL_MODE_NOTIFY_ONLY, &order_sem);

	if (k_poll(&event, 1, K_MSEC(1000)) != 0 || k_sem_take(&order_sem, K_NO_WAIT) != 0) {
		/* Exit quietly: the missing entry fails the count check in
		 * the test body, which cleanly reports the failure there.
		 */
		return;
	}

	poll_order[atomic_inc(&poll_order_count)] = k_current_get();
}

/**
 * @brief Verify poll events go to the highest-priority, longest-waiting poller.
 *
 * @details
 * When an object condition occurs while several threads poll it, the
 * event must be reported to the highest-priority poller, and among
 * pollers of equal priority to the one that has waited the longest.
 *
 * Test steps:
 * - Block two equal-priority pollers on a semaphore in a known order,
 *   then a third poller with higher priority.
 * - Give the semaphore three times; each woken poller takes it and
 *   records its position.
 *
 * Expected result:
 * - The high-priority poller is served first although it arrived last,
 *   then the equal-priority pollers in the order they started polling.
 *
 * @see k_poll()
 * @see k_sem_give()
 *
 * @ingroup kernel_poll_tests
 * @verifies ZEP-SRS-33-15
 * @verifies ZEP-SRS-33-16
 */
ZTEST(poll_api_1cpu, test_poll_waiter_order)
{
	atomic_clear(&poll_order_count);
	k_sem_reset(&order_sem);

	/* Two equal-priority pollers register first, in a known order... */
	k_tid_t first = k_thread_create(&order_poll_threads[0], order_poll_stacks[0], STACK_SIZE,
					ordered_poll_entry, NULL, NULL, NULL, K_PRIO_PREEMPT(2), 0,
					K_NO_WAIT);
	k_msleep(10);
	k_tid_t second = k_thread_create(&order_poll_threads[1], order_poll_stacks[1], STACK_SIZE,
					 ordered_poll_entry, NULL, NULL, NULL, K_PRIO_PREEMPT(2), 0,
					 K_NO_WAIT);
	k_msleep(10);
	/* ...then a higher-priority poller registers last. */
	k_tid_t highest = k_thread_create(&order_poll_threads[2], order_poll_stacks[2], STACK_SIZE,
					  ordered_poll_entry, NULL, NULL, NULL, K_PRIO_PREEMPT(1),
					  0, K_NO_WAIT);
	k_msleep(10);

	for (int i = 0; i < 3; i++) {
		k_sem_give(&order_sem);
		k_msleep(10);
	}

	zassert_equal(k_thread_join(first, K_MSEC(1100)), 0);
	zassert_equal(k_thread_join(second, K_MSEC(1100)), 0);
	zassert_equal(k_thread_join(highest, K_MSEC(1100)), 0);

	zassert_equal(atomic_get(&poll_order_count), 3, "a poller was not served");

	/* Priority wins over waiting time... */
	zassert_equal(poll_order[0], highest, "first event bypassed the priority order");
	/* ...and equal priorities are served longest-waiting first. */
	zassert_equal(poll_order[1], first, "tie not broken by waiting time");
	zassert_equal(poll_order[2], second, "last event went to the wrong poller");
}
