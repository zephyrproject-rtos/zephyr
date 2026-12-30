/*
 * Copyright (c) 2026 Priyanshu Singh <singhpriyanshu9838@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>

struct test_work_ctx {
	struct k_work work;
	struct k_sem done_sem;
};

static void test_work_handler(struct k_work *work)
{
	struct test_work_ctx *ctx = CONTAINER_OF(work, struct test_work_ctx, work);

	k_sem_give(&ctx->done_sem);
}

ZTEST(sysworkq_stack_aggregation, test_stack_size)
{
	k_tid_t tid = k_work_queue_thread_get(&k_sys_work_q);

	zassert_not_null(tid, "System workqueue thread ID must not be NULL");

#if defined(CONFIG_THREAD_STACK_INFO)
	size_t stack_size = tid->stack_info.size;

	TC_PRINT("Runtime sysworkq thread stack size: %zu bytes (expected: %d)\n", stack_size,
		 CONFIG_TEST_EXPECTED_STACK_SIZE);

	zexpect_true(stack_size >= (size_t)CONFIG_TEST_EXPECTED_STACK_SIZE,
		     "Runtime thread stack size %zu is smaller than expected %d", stack_size,
		     CONFIG_TEST_EXPECTED_STACK_SIZE);
	zexpect_true(stack_size < (size_t)CONFIG_TEST_EXPECTED_STACK_SIZE + 512U,
		     "Runtime thread stack size %zu is unexpectedly larger than expected %d",
		     stack_size, CONFIG_TEST_EXPECTED_STACK_SIZE);
#endif
}

ZTEST(sysworkq_stack_aggregation, test_execution)
{
	static struct test_work_ctx ctx;
	int ret;

	k_sem_init(&ctx.done_sem, 0, 1);
	k_work_init(&ctx.work, test_work_handler);
	ret = k_work_submit(&ctx.work);
	zassert_true(ret >= 0, "k_work_submit failed: %d", ret);

	ret = k_sem_take(&ctx.done_sem, K_MSEC(1000));
	zassert_equal(ret, 0, "Timed out waiting for work item execution on sysworkq");
}

ZTEST_SUITE(sysworkq_stack_aggregation, NULL, NULL, NULL, NULL, NULL);
