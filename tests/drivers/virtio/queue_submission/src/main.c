/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

BUILD_ASSERT(K_PRIO_COOP(1) < CONFIG_ZTEST_THREAD_PRIORITY,
	     "waiter thread must outrank the ztest thread");

static uint8_t submit_bufs[3][16] __aligned(4);

VIRTQ_STORAGE_DEFINE(test_vq, 2);
static struct virtq test_vq = VIRTQ_INITIALIZER(test_vq, 2);

struct isr_submit_ctx {
	struct virtq *vq;
	struct virtq_buf *buf;
	int *ret;
};

static void isr_submit_cb(const void *arg)
{
	const struct isr_submit_ctx *ctx = arg;

	*ctx->ret = virtq_add_buffer_chain(ctx->vq, ctx->buf, 1U, 0U, NULL, NULL, K_FOREVER);
}

struct waiter_ctx {
	struct virtq *vq;
	struct k_sem entered;
	int ret;
};

static void waiter_entry(void *p1, void *p2, void *p3)
{
	struct waiter_ctx *ctx = p1;
	struct virtq_buf bufs[2] = {
		{.addr = submit_bufs[0], .len = sizeof(submit_bufs[0])},
		{.addr = submit_bufs[1], .len = sizeof(submit_bufs[1])},
	};

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&ctx->entered);
	ctx->ret = virtq_add_buffer_chain(ctx->vq, bufs, 2U, 0U, NULL, NULL, K_MSEC(50));
}

ZTEST(queue_submission, test_chain_larger_than_queue_rejected)
{
	struct virtq_buf bufs[3] = {
		{.addr = submit_bufs[0], .len = sizeof(submit_bufs[0])},
		{.addr = submit_bufs[1], .len = sizeof(submit_bufs[1])},
		{.addr = submit_bufs[2], .len = sizeof(submit_bufs[2])},
	};

	zassert_ok(virtq_create(&test_vq, 2U));
	zassert_equal(virtq_add_buffer_chain(&test_vq, bufs, 3U, 0U, NULL, NULL, K_FOREVER),
		      -EINVAL);
	zassert_equal(atomic_get(&test_vq.free_desc_n), 2);
}

ZTEST(queue_submission, test_no_wait_exhaustion_leaves_descriptors_available)
{
	struct virtq_buf bufs[2] = {
		{.addr = submit_bufs[0], .len = sizeof(submit_bufs[0])},
		{.addr = submit_bufs[1], .len = sizeof(submit_bufs[1])},
	};

	zassert_ok(virtq_create(&test_vq, 2U));
	zassert_ok(virtq_add_buffer_chain(&test_vq, bufs, 1U, 0U, NULL, NULL, K_NO_WAIT));
	zassert_equal(atomic_get(&test_vq.free_desc_n), 1);

	/* A 2-descriptor chain does not fit and must not consume the remaining descriptor. */
	zassert_equal(virtq_add_buffer_chain(&test_vq, bufs, 2U, 0U, NULL, NULL, K_NO_WAIT),
		      -EBUSY);
	zassert_equal(atomic_get(&test_vq.free_desc_n), 1);

	zassert_ok(virtq_add_buffer_chain(&test_vq, bufs, 1U, 0U, NULL, NULL, K_NO_WAIT));
	zassert_equal(atomic_get(&test_vq.free_desc_n), 0);
}

ZTEST(queue_submission, test_isr_submission_returns_ebusy)
{
	struct virtq_buf buf = {.addr = submit_bufs[0], .len = sizeof(submit_bufs[0])};
	int ret = 0;
	const struct isr_submit_ctx ctx = {.vq = &test_vq, .buf = &buf, .ret = &ret};

	zassert_ok(virtq_create(&test_vq, 1U));
	zassert_ok(virtq_add_buffer_chain(&test_vq, &buf, 1U, 0U, NULL, NULL, K_NO_WAIT));

	irq_offload(isr_submit_cb, &ctx);
	zassert_equal(ret, -EBUSY);
}

ZTEST(queue_submission, test_waiting_chain_leaves_descriptors_available_and_times_out)
{
	static K_THREAD_STACK_DEFINE(waiter_stack, 1024);
	struct k_thread waiter_thread;
	struct waiter_ctx ctx = {.vq = &test_vq, .ret = 0};
	struct virtq_buf small = {.addr = submit_bufs[0], .len = sizeof(submit_bufs[0])};
	int small_ret;
	int join_ret;

	if (CONFIG_MP_MAX_NUM_CPUS > 1) {
		ztest_test_skip();
	}

	zassert_ok(virtq_create(&test_vq, 2U));
	zassert_ok(virtq_add_buffer_chain(&test_vq, &small, 1U, 0U, NULL, NULL, K_NO_WAIT));

	k_sem_init(&ctx.entered, 0U, 1U);
	k_thread_create(&waiter_thread, waiter_stack, K_THREAD_STACK_SIZEOF(waiter_stack),
			waiter_entry, &ctx, NULL, NULL, K_PRIO_COOP(1), 0U, K_NO_WAIT);

	/* The waiter is cooperative and outranks this thread, so it is blocked once we resume. */
	zassert_ok(k_sem_take(&ctx.entered, K_MSEC(500)));

	small_ret = virtq_add_buffer_chain(&test_vq, &small, 1U, 0U, NULL, NULL, K_NO_WAIT);
	join_ret = k_thread_join(&waiter_thread, K_MSEC(500));
	if (join_ret != 0) {
		k_thread_abort(&waiter_thread);
	}

	zassert_ok(join_ret);
	zassert_ok(small_ret);
	zassert_equal(ctx.ret, -EAGAIN);
}

ZTEST_SUITE(queue_submission, NULL, NULL, NULL, NULL, NULL);
