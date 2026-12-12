/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/irq_offload.h>
#define STACK_SIZE (512 + CONFIG_TEST_EXTRA_STACK_SIZE)
#define STACK_LEN 4
#define HIGH_T1			0xaaa
#define HIGH_T2			0xbbb
#define LOW_PRIO			0xccc

/**TESTPOINT: init via K_STACK_DEFINE*/
K_STACK_DEFINE(kstack, STACK_LEN);
K_STACK_DEFINE(kstack_test_alloc, STACK_LEN);
struct k_stack stack;

K_THREAD_STACK_DEFINE(threadstack1, STACK_SIZE);
struct k_thread thread_data1;
K_THREAD_STACK_DEFINE(threadstack_t1, STACK_SIZE);
static struct k_thread high_pro_thread_t1;
K_THREAD_STACK_DEFINE(threadstack_t2, STACK_SIZE);
static struct k_thread high_pro_thread_t2;
static ZTEST_DMEM stack_data_t data[STACK_LEN] = { 0xABCD, 0x1234 };
struct k_sem end_sema1;

static void tstack_push(struct k_stack *pstack)
{
	for (int i = 0; i < STACK_LEN; i++) {
		/**TESTPOINT: stack push*/
		k_stack_push(pstack, data[i]);
	}
}

static void tstack_pop(struct k_stack *pstack)
{
	stack_data_t rx_data;

	for (int i = STACK_LEN - 1; i >= 0; i--) {
		/**TESTPOINT: stack pop*/
		zassert_false(k_stack_pop(pstack, &rx_data, K_NO_WAIT));
		zassert_equal(rx_data, data[i]);
	}
}

/*entry of contexts*/
static void tIsr_entry_push(const void *p)
{
	tstack_push((struct k_stack *)p);
}

static void tIsr_entry_pop(const void *p)
{
	tstack_pop((struct k_stack *)p);
}

static void tThread_entry(void *p1, void *p2, void *p3)
{
	tstack_pop((struct k_stack *)p1);
	k_sem_give(&end_sema1);
	tstack_push((struct k_stack *)p1);
	k_sem_give(&end_sema1);
}

static void tstack_thread_thread(struct k_stack *pstack)
{
	k_sem_init(&end_sema1, 0, 1);
	/**TESTPOINT: thread-thread data passing via stack*/
	k_tid_t tid = k_thread_create(&thread_data1, threadstack1, STACK_SIZE,
				      tThread_entry, pstack, NULL, NULL,
				      K_PRIO_PREEMPT(0), K_USER |
				      K_INHERIT_PERMS, K_NO_WAIT);
	tstack_push(pstack);
	k_sem_take(&end_sema1, K_FOREVER);

	k_sem_take(&end_sema1, K_FOREVER);
	tstack_pop(pstack);

	/* clear the spawn thread to avoid side effect */
	k_thread_abort(tid);
}

static void tstack_thread_isr(struct k_stack *pstack)
{
	k_sem_init(&end_sema1, 0, 1);
	/**TESTPOINT: thread-isr data passing via stack*/
	irq_offload(tIsr_entry_push, (const void *)pstack);
	tstack_pop(pstack);

	tstack_push(pstack);
	irq_offload(tIsr_entry_pop, (const void *)pstack);
}

/**
 * @addtogroup kernel_stack_tests
 * @{
 */

/**
 * @brief Test to verify data passing between threads via stack
 *
 * @details Static define and Dynamic define stacks,
 * Then initialize them.
 * Current thread push or pop data item into the stack.
 * Create a new thread pop or push data item into the stack.
 * Controlled by semaphore.
 * Verify data passing between threads via stack
 * And verify stack can be define at compile time.
 *
 * @ingroup kernel_stack_tests
 *
 * @see k_stack_init(), k_stack_push(), #K_STACK_DEFINE(x), k_stack_pop()
 * @verifies ZEP-SRS-30-5
 * @verifies ZEP-SRS-30-6
 */
ZTEST(stack_contexts, test_stack_thread2thread)
{
	/**TESTPOINT: test k_stack_init stack*/
	k_stack_init(&stack, data, STACK_LEN);
	tstack_thread_thread(&stack);

	/**TESTPOINT: test K_STACK_DEFINE stack*/
	tstack_thread_thread(&kstack);
}

/**
 * @brief Verify a stack defined at compile time is ready for use.
 *
 * @details A stack created with K_STACK_DEFINE() must be fully initialized
 * at boot: empty and immediately usable without any run-time
 * initialization call. Push an item onto the statically defined stack and
 * pop it back, verifying the value round-trips.
 *
 * @ingroup kernel_stack_tests
 *
 * @see #K_STACK_DEFINE(x), k_stack_push(), k_stack_pop()
 * @verifies ZEP-SRS-30-1
 */
ZTEST(stack_contexts, test_stack_define)
{
	stack_data_t rx_data;

	/* empty at boot: a non-blocking pop fails */
	zassert_equal(k_stack_pop(&kstack, &rx_data, K_NO_WAIT), -EBUSY);

	/* usable at boot without any run-time initialization */
	zassert_ok(k_stack_push(&kstack, data[0]));
	zassert_ok(k_stack_pop(&kstack, &rx_data, K_NO_WAIT));
	zassert_equal(rx_data, data[0]);
}

/**
 * @brief Verify run-time initialization of a stack over a caller buffer.
 *
 * @details k_stack_init() must set up a stack over a caller-provided memory
 * area with the given capacity: the stack starts empty (a non-blocking pop
 * fails) and accepts and returns items.
 *
 * @ingroup kernel_stack_tests
 *
 * @see k_stack_init(), k_stack_push(), k_stack_pop()
 * @verifies ZEP-SRS-30-2
 */
ZTEST(stack_contexts, test_stack_init)
{
	static stack_data_t init_buf[STACK_LEN];
	stack_data_t rx_data;

	k_stack_init(&stack, init_buf, STACK_LEN);

	/* starts out empty */
	zassert_equal(k_stack_pop(&stack, &rx_data, K_NO_WAIT), -EBUSY);

	zassert_ok(k_stack_push(&stack, data[0]));
	zassert_ok(k_stack_pop(&stack, &rx_data, K_NO_WAIT));
	zassert_equal(rx_data, data[0]);
}

/**
 * @brief Verify items pop in reverse push order (LIFO).
 *
 * @details Popping a stack must return the most recently pushed item that
 * has not yet been popped. Push two distinct items and verify they pop in
 * reverse order.
 *
 * @ingroup kernel_stack_tests
 *
 * @see k_stack_push(), k_stack_pop()
 * @verifies ZEP-SRS-30-6
 */
ZTEST(stack_contexts, test_stack_pop_order)
{
	static stack_data_t order_buf[STACK_LEN];
	stack_data_t rx_data;

	k_stack_init(&stack, order_buf, STACK_LEN);

	zassert_ok(k_stack_push(&stack, data[0]));
	zassert_ok(k_stack_push(&stack, data[1]));

	/* the most recently pushed item comes out first */
	zassert_ok(k_stack_pop(&stack, &rx_data, K_NO_WAIT));
	zassert_equal(rx_data, data[1]);
	zassert_ok(k_stack_pop(&stack, &rx_data, K_NO_WAIT));
	zassert_equal(rx_data, data[0]);
}

#ifdef CONFIG_USERSPACE
/**
 * @brief Verifies data passing between user threads via stack
 * @see k_stack_init(), k_stack_push(), #K_STACK_DEFINE(x), k_stack_pop()
 * @verifies ZEP-SRS-30-5
 * @verifies ZEP-SRS-30-6
 */
ZTEST_USER(stack_contexts, test_stack_user_thread2thread)
{
	struct k_stack *th_stack = k_object_alloc(K_OBJ_STACK);

	zassert_not_null(th_stack, "couldn't allocate stack object");
	zassert_false(k_stack_alloc_init(th_stack, STACK_LEN),
		      "stack init failed");

	tstack_thread_thread(th_stack);
}
#endif

/**
 * @brief Verifies data passing between thread and ISR via stack
 * @see k_stack_init(), k_stack_push(), #K_STACK_DEFINE(x), k_stack_pop()
 * @verifies ZEP-SRS-30-5
 * @verifies ZEP-SRS-30-6
 */
ZTEST(stack_contexts, test_stack_thread2isr)
{
	/**TESTPOINT: test k_stack_init stack*/
	k_stack_init(&stack, data, STACK_LEN);
	tstack_thread_isr(&stack);

	/**TESTPOINT: test K_STACK_DEFINE stack*/
	tstack_thread_isr(&kstack);
}

/**
 * @see k_stack_alloc_init(), k_stack_push(), #K_STACK_DEFINE(x), k_stack_pop(),
 * k_stack_cleanup()
 * @verifies ZEP-SRS-30-3
 * @verifies ZEP-SRS-30-4
 */
ZTEST(stack_contexts, test_stack_alloc_thread2thread)
{
	int ret;

	k_stack_alloc_init(&kstack_test_alloc, STACK_LEN);

	k_sem_init(&end_sema1, 0, 1);
	/**TESTPOINT: thread-thread data passing via stack*/
	k_tid_t tid = k_thread_create(&thread_data1, threadstack1, STACK_SIZE,
					tThread_entry, &kstack_test_alloc,
					NULL, NULL, K_PRIO_PREEMPT(0), 0,
					K_NO_WAIT);
	tstack_push(&kstack_test_alloc);
	k_sem_take(&end_sema1, K_FOREVER);

	k_sem_take(&end_sema1, K_FOREVER);
	tstack_pop(&kstack_test_alloc);

	/* clear the spawn thread to avoid side effect */
	k_thread_abort(tid);
	k_stack_cleanup(&kstack_test_alloc);

	/** Requested buffer allocation from the test pool.*/
	ret = k_stack_alloc_init(&kstack_test_alloc, (STACK_SIZE/2)+1);
	zassert_true(ret == -ENOMEM,
			"requested buffer is smaller than resource pool");
}

static void low_prio_wait_for_stack(void *p1, void *p2, void *p3)
{
	struct k_stack *pstack = p1;
	stack_data_t output;

	k_stack_pop(pstack, &output, K_FOREVER);
	zassert_true(output == LOW_PRIO,
	    "The low priority thread get the stack data failed lastly");
}

static void high_prio_t1_wait_for_stack(void *p1, void *p2, void *p3)
{
	struct k_stack *pstack = p1;
	stack_data_t output;

	k_stack_pop(pstack, &output, K_FOREVER);
	zassert_true(output == HIGH_T1,
	    "The highest priority and waited longest get the stack data failed firstly");
}

static void high_prio_t2_wait_for_stack(void *p1, void *p2, void *p3)
{
	struct k_stack *pstack = p1;
	stack_data_t output;

	k_stack_pop(pstack, &output, K_FOREVER);
	zassert_true(output == HIGH_T2,
	   "The higher priority and waited longer get the stack data failed secondly");
}

/**
 * @brief Test multi-threads to get data from stack.
 *
 * @details Define three threads, and set a higher priority for two of them,
 * and set a lower priority for the last one. Then Add a delay between
 * creating the two high priority threads.
 * Test point:
 * 1. Any number of threads may wait(K_FOREVER set) on an empty stack
 * simultaneously.
 * 2. When data is pushed, it is given to the highest priority
 * thread that has waited longest.
 *
 * @ingroup kernel_stack_tests
 * @verifies ZEP-SRS-30-6
 * @verifies ZEP-SRS-30-12
 */
ZTEST(stack_contexts, test_stack_multithread_competition)
{
	k_stack_init(&stack, data, STACK_LEN);

	int old_prio = k_thread_priority_get(k_current_get());
	int prio = 10;
	stack_data_t test_data[3];

	memset(test_data, 0, sizeof(test_data));
	k_thread_priority_set(k_current_get(), prio);

	/* Set up some values */
	test_data[0] = HIGH_T1;
	test_data[1] = HIGH_T2;
	test_data[2] = LOW_PRIO;

	k_thread_create(&thread_data1, threadstack1, STACK_SIZE,
			low_prio_wait_for_stack,
			&stack, NULL, NULL,
			prio + 4, 0, K_NO_WAIT);

	k_thread_create(&high_pro_thread_t1, threadstack_t1, STACK_SIZE,
			high_prio_t1_wait_for_stack,
			&stack, NULL, NULL,
			prio + 2, 0, K_NO_WAIT);

	/* Make thread thread_data1 and high_pro_thread_t1 wait more time */
	k_sleep(K_MSEC(10));

	k_thread_create(&high_pro_thread_t2, threadstack_t2, STACK_SIZE,
			high_prio_t2_wait_for_stack,
			&stack, NULL, NULL,
			prio + 2, 0, K_NO_WAIT);

	/* Initialize them and block */
	k_sleep(K_MSEC(50));

	/* Insert some data to wake up thread */
	k_stack_push(&stack, test_data[0]);
	k_stack_push(&stack, test_data[1]);
	k_stack_push(&stack, test_data[2]);

	/* Wait for thread exiting */
	k_thread_join(&thread_data1, K_FOREVER);
	k_thread_join(&high_pro_thread_t1, K_FOREVER);
	k_thread_join(&high_pro_thread_t2, K_FOREVER);

	/* Revert priority of the main thread */
	k_thread_priority_set(k_current_get(), old_prio);
}

/**
 * @brief Test case of requesting a buffer larger than resource pool.
 *
 * @details Try to request a buffer larger than resource pool for stack,
 * then see if returns an expected value.
 *
 * @ingroup kernel_stack_tests
 * @verifies ZEP-SRS-30-3
 * @verifies ZEP-SRS-30-13
 */
ZTEST(stack_contexts, test_stack_alloc_null)
{
	int ret;

	/* Requested buffer allocation from the test pool. */
	ret = k_stack_alloc_init(&kstack_test_alloc, (STACK_SIZE/2)+1);
	zassert_true(ret == -ENOMEM,
			"requested buffer is smaller than resource pool");
}

/**
 * @brief Reject stack entry counts that overflow the allocation size.
 *
 * @ingroup kernel_stack_tests
 * @verifies ZEP-SRS-30-13
 */
ZTEST(stack_contexts, test_stack_alloc_size_overflow)
{
	struct k_stack overflow_stack;
	uint32_t num_entries;
	int ret;

	if (sizeof(size_t) > sizeof(uint32_t)) {
		ztest_test_skip();
	}

	num_entries = (UINT32_MAX / sizeof(stack_data_t)) + 1U;
	ret = k_stack_alloc_init(&overflow_stack, num_entries);
	zassert_equal(ret, -ENOMEM,
		      "overflowing stack allocation must be rejected");
}

/**
 * @}
 */
