/*
 * Copyright (c) 2021 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_error_hook.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/kobject.h>
#include <zephyr/sys/libc-hooks.h>
#include <zephyr/app_memory/mem_domain.h>
#include <zephyr/sys/util_loops.h>
#include <zephyr/sys/time_units.h>
#include <zephyr/timing/timing.h>
#include <zephyr/rtio/rtio.h>

#include "rtio_iodev_test.h"

/* Repeat tests to ensure they are repeatable */
#define TEST_REPEATS 4

#define MEM_BLK_COUNT 4
#define MEM_BLK_SIZE 16
#define MEM_BLK_ALIGN 4

#define SQE_POOL_SIZE 5
#define CQE_POOL_SIZE 5

/*
 * Purposefully double the block count and half the block size. This leaves the same size mempool,
 * but ensures that allocation is done in larger blocks because the tests assume a larger block
 * size.
 */
RTIO_DEFINE_WITH_MEMPOOL(r_simple, SQE_POOL_SIZE, CQE_POOL_SIZE, MEM_BLK_COUNT * 2,
			 MEM_BLK_SIZE / 2, MEM_BLK_ALIGN);

RTIO_IODEV_TEST_DEFINE(iodev_test_simple);

/**
 * @brief Test the basics of the RTIO API
 *
 * Ensures that we can setup an RTIO context, enqueue a request, and receive
 * a completion event.
 */
void test_rtio_simple_(struct rtio *r)
{
	int res;
	uintptr_t userdata[2] = {0, 1};
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;

	rtio_iodev_test_init(&iodev_test_simple);

	TC_PRINT("setting up single no-op\n");
	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, (struct rtio_iodev *)&iodev_test_simple, &userdata[0]);

	TC_PRINT("submit with wait\n");
	res = rtio_submit(r, 1);
	zassert_ok(res, "Should return ok from rtio_execute");

	cqe = rtio_cqe_consume(r);
	zassert_not_null(cqe, "Expected a valid cqe");
	zassert_ok(cqe->result, "Result should be ok");
	zassert_equal_ptr(cqe->userdata, &userdata[0], "Expected userdata back");
	rtio_cqe_release(r, cqe);
}

ZTEST(rtio_api, test_rtio_simple)
{
	TC_PRINT("rtio simple simple\n");
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_simple_(&r_simple);
	}
}

ZTEST(rtio_api, test_rtio_no_response)
{
	int res;
	uintptr_t userdata[2] = {0, 1};
	struct rtio_sqe *sqe;
	struct rtio_cqe cqe;

	rtio_iodev_test_init(&iodev_test_simple);

	sqe = rtio_sqe_acquire(&r_simple);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, (struct rtio_iodev *)&iodev_test_simple, &userdata[0]);
	sqe->flags |= RTIO_SQE_NO_RESPONSE;

	res = rtio_submit(&r_simple, 0);
	zassert_ok(res, "Should return ok from rtio_execute");

	res = rtio_cqe_copy_out(&r_simple, &cqe, 1, K_MSEC(500));
	zassert_equal(0, res, "Expected no CQEs");
}

RTIO_DEFINE(r_chain, SQE_POOL_SIZE, CQE_POOL_SIZE);

RTIO_IODEV_TEST_DEFINE(iodev_test_chain0);
RTIO_IODEV_TEST_DEFINE(iodev_test_chain1);
struct rtio_iodev *iodev_test_chain[] = {&iodev_test_chain0, &iodev_test_chain1};

/**
 * @brief Test chained requests
 *
 * Ensures that we can setup an RTIO context, enqueue a chained requests,
 * and receive completion events in the correct order given the chained
 * flag and multiple devices where serialization isn't guaranteed.
 */
void test_rtio_chain_(struct rtio *r)
{
	int res;
	uint32_t userdata[4] = {0, 1, 2, 3};
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;
	uintptr_t cq_count = atomic_get(&r->cq_count);

	for (int i = 0; i < 4; i++) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe, "Expected a valid sqe");
		rtio_sqe_prep_nop(sqe, iodev_test_chain[i % 2],
				  &userdata[i]);
		sqe->flags |= RTIO_SQE_CHAINED;
		TC_PRINT("produce %d, sqe %p, userdata %d\n", i, sqe, userdata[i]);
	}

	/* Clear the last one */
	sqe->flags = 0;

	TC_PRINT("submitting\n");

	res = rtio_submit(r, 4);
	TC_PRINT("checking cq\n");
	zassert_ok(res, "Should return ok from rtio_execute");
	zassert_equal(atomic_get(&r->cq_count) - cq_count, 4, "Should have 4 pending completions");

	for (int i = 0; i < 4; i++) {
		cqe = rtio_cqe_consume(r);
		zassert_not_null(cqe, "Expected a valid cqe");
		TC_PRINT("consume %d, cqe %p, userdata %d\n", i, cqe, *(uint32_t *)cqe->userdata);
		zassert_ok(cqe->result, "Result should be ok");

		zassert_equal_ptr(cqe->userdata, &userdata[i], "Expected in order completions");
		rtio_cqe_release(r, cqe);
	}
}

ZTEST(rtio_api, test_rtio_chain)
{
	TC_PRINT("initializing iodev test devices\n");

	for (int i = 0; i < 2; i++) {
		rtio_iodev_test_init(iodev_test_chain[i]);
	}

	TC_PRINT("rtio chain simple\n");
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_chain_(&r_chain);
	}
}

RTIO_DEFINE(r_multi_chain, SQE_POOL_SIZE, CQE_POOL_SIZE);

RTIO_IODEV_TEST_DEFINE(iodev_test_multi0);
RTIO_IODEV_TEST_DEFINE(iodev_test_multi1);
struct rtio_iodev *iodev_test_multi[] = {&iodev_test_multi0, &iodev_test_multi1};

/**
 * @brief Test multiple asynchronous chains against one iodev
 */
void test_rtio_multiple_chains_(struct rtio *r)
{
	int res;
	uintptr_t userdata[4] = {0, 1, 2, 3};
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe = NULL;

	for (int i = 0; i < 2; i++) {
		for (int j = 0; j < 2; j++) {
			sqe = rtio_sqe_acquire(r);
			zassert_not_null(sqe, "Expected a valid sqe");
			rtio_sqe_prep_nop(sqe, iodev_test_multi[i],
					  (void *)userdata[i*2 + j]);
			if (j == 0) {
				sqe->flags |= RTIO_SQE_CHAINED;
			} else {
				sqe->flags |= 0;
			}
		}
	}

	TC_PRINT("calling submit from test case\n");
	res = rtio_submit(r, 0);
	zassert_ok(res, "Should return ok from rtio_execute");

	bool seen[4] = { 0 };

	TC_PRINT("waiting for 4 completions\n");
	for (int i = 0; i < 4; i++) {
		TC_PRINT("waiting on completion %d\n", i);

		cqe = rtio_cqe_consume(r);
		while (cqe == NULL) {
			k_sleep(K_MSEC(1));
			cqe = rtio_cqe_consume(r);
		}

		TC_PRINT("consumed cqe %p, result, %d, userdata %lu\n", cqe,
			 cqe->result, (uintptr_t)cqe->userdata);

		zassert_not_null(cqe, "Expected a valid cqe");
		zassert_ok(cqe->result, "Result should be ok");
		seen[(uintptr_t)cqe->userdata] = true;
		if (seen[1]) {
			zassert_true(seen[0], "Should see 0 before 1");
		}
		if (seen[3]) {
			zassert_true(seen[2], "Should see 2 before 3");
		}
		rtio_cqe_release(r, cqe);
	}
}

ZTEST(rtio_api, test_rtio_multiple_chains)
{
	for (int i = 0; i < 2; i++) {
		rtio_iodev_test_init(iodev_test_multi[i]);
	}

	TC_PRINT("rtio multiple chains\n");
	test_rtio_multiple_chains_(&r_multi_chain);
}

#ifdef CONFIG_USERSPACE
struct k_mem_domain rtio_domain;
#endif

RTIO_BMEM uint8_t syscall_bufs[4];

RTIO_DEFINE(r_syscall, SQE_POOL_SIZE, CQE_POOL_SIZE);
RTIO_IODEV_TEST_DEFINE(iodev_test_syscall);

ZTEST_USER(rtio_api, test_rtio_syscalls)
{
	int res;
	struct rtio_sqe sqe = {0};
	struct rtio_cqe cqe = {0};

	struct rtio *r = &r_syscall;

	for (int i = 0; i < 4; i++) {
		TC_PRINT("copying sqe in from stack\n");
		/* Not really legal from userspace! Ugh */
		rtio_sqe_prep_nop(&sqe, &iodev_test_syscall,
				  &syscall_bufs[i]);
		res = rtio_sqe_copy_in(r, &sqe, 1);
		zassert_equal(res, 0, "Expected success copying sqe");
	}

	TC_PRINT("submitting\n");
	res = rtio_submit(r, 4);

	for (int i = 0; i < 4; i++) {
		TC_PRINT("consume %d\n", i);
		res = rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER);
		zassert_equal(res, 1, "Expected success copying cqe");
		zassert_ok(cqe.result, "Result should be ok");
		zassert_equal_ptr(cqe.userdata, &syscall_bufs[i],
				  "Expected in order completions");
	}
}

RTIO_BMEM uint8_t mempool_data[MEM_BLK_SIZE];

static void test_rtio_simple_mempool_(struct rtio *r, int run_count)
{
	int res;
	struct rtio_sqe sqe = {0};
	struct rtio_cqe cqe = {0};

	for (int i = 0; i < MEM_BLK_SIZE; ++i) {
		mempool_data[i] = i + run_count;
	}

	TC_PRINT("setting up single mempool read %p\n", r);
	rtio_sqe_prep_read_with_pool(&sqe, (struct rtio_iodev *)&iodev_test_simple, 0,
				     mempool_data);
	TC_PRINT("Calling rtio_sqe_copy_in()\n");
	res = rtio_sqe_copy_in(r, &sqe, 1);
	zassert_ok(res);

	TC_PRINT("submit with wait\n");
	res = rtio_submit(r, 1);
	zassert_ok(res, "Should return ok from rtio_submit");

	TC_PRINT("Calling rtio_cqe_copy_out\n");
	res = rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER);
	zassert_equal(1, res);
	TC_PRINT("cqe result %d, userdata %p\n", cqe.result, cqe.userdata);
	zassert_ok(cqe.result, "Result should be ok");
	zassert_equal_ptr(cqe.userdata, mempool_data, "Expected userdata back");

	uint8_t *buffer = NULL;
	uint32_t buffer_len = 0;

	TC_PRINT("Calling rtio_cqe_get_mempool_buffer\n");
	zassert_ok(rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len));

	zassert_not_null(buffer, "Expected an allocated mempool buffer");
	zassert_equal(buffer_len, MEM_BLK_SIZE);
	zassert_mem_equal(buffer, mempool_data, MEM_BLK_SIZE, "Data expected to be the same");
	TC_PRINT("Calling rtio_cqe_get_mempool_buffer\n");
	rtio_release_buffer(r, buffer, buffer_len);
}

ZTEST_USER(rtio_api, test_rtio_simple_mempool)
{
	for (int i = 0; i < TEST_REPEATS * 2; i++) {
		test_rtio_simple_mempool_(&r_simple, i);
	}
}

static void test_rtio_simple_cancel_(struct rtio *r)
{
	struct rtio_sqe sqe[SQE_POOL_SIZE];
	struct rtio_cqe cqe;
	rtio_sqe_handle_t handle;

	rtio_sqe_prep_nop(sqe, (struct rtio_iodev *)&iodev_test_simple, NULL);
	rtio_sqe_copy_in_get_handles(r, sqe, &handle, 1);
	rtio_sqe_cancel(r, handle);
	TC_PRINT("Submitting 1 to RTIO\n");
	rtio_submit(r, 0);

	/* A cancelled submission still completes, reporting -ECANCELED */
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)));
	zassert_equal(-ECANCELED, cqe.result, "Cancelled sqe should complete with -ECANCELED");
	zassert_equal(0, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)), "Expected just the one");

	/* Check that the SQE pool is empty by filling it all the way */
	for (int i = 0; i < SQE_POOL_SIZE; ++i) {
		rtio_sqe_prep_nop(&sqe[i], (struct rtio_iodev *)&iodev_test_simple, NULL);
	}
	zassert_ok(rtio_sqe_copy_in(r, sqe, SQE_POOL_SIZE));

	/* Since there's no good way to just reset the RTIO context, wait for the nops to finish */
	rtio_submit(r, SQE_POOL_SIZE);
	for (int i = 0; i < SQE_POOL_SIZE; ++i) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	}
}

ZTEST_USER(rtio_api, test_rtio_simple_cancel)
{
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_simple_cancel_(&r_simple);
	}
}

static void test_rtio_cancel_completed_(struct rtio *r)
{
	struct rtio_sqe sqe;
	struct rtio_cqe cqe;
	rtio_sqe_handle_t handle;

	/* Submit a single nop and let it run to completion, recycling its slot. */
	rtio_sqe_prep_nop(&sqe, (struct rtio_iodev *)&iodev_test_simple, NULL);
	zassert_ok(rtio_sqe_copy_in_get_handles(r, &sqe, &handle, 1));
	rtio_submit(r, 1);
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_ok(cqe.result, "Result should be ok");

	/* Cancelling a stale handle to a completed/recycled slot must be a safe
	 * no-op rather than dereferencing a dangling chain.
	 */
	zassert_ok(rtio_sqe_cancel(r, handle),
		   "Cancel of a completed sqe should be a no-op");
}

ZTEST(rtio_api, test_rtio_cancel_completed)
{
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_cancel_completed_(&r_simple);
	}
}

ZTEST_USER(rtio_api, test_rtio_cancel_completed_user)
{
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_cancel_completed_(&r_simple);
	}
}

/* Exercises the identity primitive directly (rtio_sqe_handle /
 * rtio_iodev_sqe_from_handle), which PR-later cancel-by-handle builds on.
 */
static void test_rtio_sqe_handle_identity_(struct rtio *r)
{
	struct rtio_sqe *sqe = rtio_sqe_acquire(r);

	zassert_not_null(sqe, "Expected to acquire an sqe");

	rtio_sqe_handle_t handle = rtio_sqe_handle(r, sqe);
	struct rtio_iodev_sqe *resolved = rtio_iodev_sqe_from_handle(r, handle);

	zassert_not_null(resolved, "A live handle should resolve");
	zassert_equal_ptr(&resolved->sqe, sqe, "Handle should resolve to the same sqe");

	/* A mismatched generation must be rejected. */
	zassert_is_null(rtio_iodev_sqe_from_handle(r, handle ^ 1),
			"Stale generation must not resolve");

	/* An out-of-range block index must be rejected. */
	zassert_is_null(rtio_iodev_sqe_from_handle(r, (rtio_sqe_handle_t)0xffff0000),
			"Out-of-range handle must not resolve");

	rtio_sqe_drop_all(r);

	/* Once dropped (freed), the previously valid handle is stale. */
	zassert_is_null(rtio_iodev_sqe_from_handle(r, handle),
			"Handle to a freed slot must not resolve");
}

/* Kernel-only: rtio_sqe_handle() / rtio_iodev_sqe_from_handle() are inline
 * primitives that touch the SQE pool directly. User code never calls them (it
 * obtains handles through the rtio_sqe_copy_in_get_handles() syscall, exercised
 * by the *_user cancel tests), so there is no meaningful user-mode variant.
 */
ZTEST(rtio_api, test_rtio_sqe_handle_identity)
{
	test_rtio_sqe_handle_identity_(&r_simple);
}

/* Prove the generation counter (not just ALLOCD) rejects a handle whose pool
 * slot has been freed and reallocated to a *new* occupant.
 */
static void test_rtio_sqe_handle_generation_(struct rtio *r)
{
	struct rtio_sqe *sqes[SQE_POOL_SIZE];
	rtio_sqe_handle_t handles[SQE_POOL_SIZE];

	/* Fill the pool and capture a handle for every slot. */
	for (int i = 0; i < SQE_POOL_SIZE; i++) {
		sqes[i] = rtio_sqe_acquire(r);
		zassert_not_null(sqes[i], "Expected to acquire an sqe");
		handles[i] = rtio_sqe_handle(r, sqes[i]);
		zassert_equal_ptr(&rtio_iodev_sqe_from_handle(r, handles[i])->sqe, sqes[i],
				  "Live handle should resolve to its sqe");
	}

	/* Free everything (bumps each slot's generation) then refill completely, so
	 * every slot is allocated again (ALLOCD set) one generation newer.
	 */
	rtio_sqe_drop_all(r);
	for (int i = 0; i < SQE_POOL_SIZE; i++) {
		zassert_not_null(rtio_sqe_acquire(r), "Expected to reacquire an sqe");
	}

	/* Every old handle now targets a live slot (so ALLOCD alone would accept it)
	 * but with a stale generation, so it must be rejected by the generation check.
	 */
	for (int i = 0; i < SQE_POOL_SIZE; i++) {
		zassert_is_null(rtio_iodev_sqe_from_handle(r, handles[i]),
				"Stale-generation handle to a reallocated slot must not resolve");
	}

	rtio_sqe_drop_all(r);
}

/* Kernel-only for the same reason as test_rtio_sqe_handle_identity. */
ZTEST(rtio_api, test_rtio_sqe_handle_generation)
{
	test_rtio_sqe_handle_generation_(&r_simple);
}

static void test_rtio_chain_cancel_(struct rtio *r)
{
	struct rtio_sqe sqe[SQE_POOL_SIZE];
	struct rtio_cqe cqe;
	rtio_sqe_handle_t handle[2];

	/* Prepare the chain */
	rtio_sqe_prep_nop(&sqe[0], (struct rtio_iodev *)&iodev_test_simple, NULL);
	rtio_sqe_prep_nop(&sqe[1], (struct rtio_iodev *)&iodev_test_simple, NULL);
	sqe[0].flags |= RTIO_SQE_CHAINED;

	/* Copy the chain and cancel every member, which is what cancelling a
	 * whole chain takes: a handle only ever names its own submission.
	 */
	rtio_sqe_copy_in_get_handles(r, sqe, handle, 2);
	rtio_sqe_cancel(r, handle[0]);
	rtio_sqe_cancel(r, handle[1]);
	k_msleep(20);
	rtio_submit(r, 0);

	/* Every cancelled link reports its own -ECANCELED completion */
	for (int i = 0; i < 2; i++) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)));
		zassert_equal(-ECANCELED, cqe.result,
			      "Cancelled chain link should complete with -ECANCELED");
	}
	zassert_equal(0, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)), "Expected just the two");

	/* Check that the SQE pool is empty by filling it all the way */
	for (int i = 0; i < SQE_POOL_SIZE; ++i) {
		rtio_sqe_prep_nop(&sqe[i], (struct rtio_iodev *)&iodev_test_simple, NULL);
	}
	zassert_ok(rtio_sqe_copy_in(r, sqe, SQE_POOL_SIZE));

	/* Since there's no good way to just reset the RTIO context, wait for the nops to finish */
	rtio_submit(r, SQE_POOL_SIZE);
	for (int i = 0; i < SQE_POOL_SIZE; ++i) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	}

	/* Try cancelling the middle sqe in a chain */
	rtio_sqe_prep_nop(&sqe[0], (struct rtio_iodev *)&iodev_test_simple, NULL);
	rtio_sqe_prep_nop(&sqe[1], (struct rtio_iodev *)&iodev_test_simple, NULL);
	rtio_sqe_prep_nop(&sqe[2], (struct rtio_iodev *)&iodev_test_simple, NULL);
	sqe[0].flags |= RTIO_SQE_CHAINED;
	sqe[1].flags |= RTIO_SQE_CHAINED;

	/* Copy in the head alone, then the rest, to get handles to the middle and
	 * tail sqes; consecutive copies queue up the same chain.
	 */
	rtio_sqe_copy_in_get_handles(r, sqe, NULL, 1);
	rtio_sqe_copy_in_get_handles(r, &sqe[1], handle, 2);

	/* Cancel the tail of the chain before submitting; the head still runs. */
	rtio_sqe_cancel(r, handle[0]);
	rtio_sqe_cancel(r, handle[1]);
	rtio_submit(r, 1);

	/* The head still runs and completes ok */
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)));
	zassert_ok(cqe.result, "Head of the chain should complete ok");

	/* The cancelled middle and the tail behind it each report -ECANCELED */
	for (int i = 0; i < 2; i++) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)));
		zassert_equal(-ECANCELED, cqe.result,
			      "Cancelled chain member should complete with -ECANCELED");
	}
	zassert_equal(0, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)), "Expected just the three");

	/* Check that the SQE pool is empty by filling it all the way */
	for (int i = 0; i < SQE_POOL_SIZE; ++i) {
		rtio_sqe_prep_nop(&sqe[i], (struct rtio_iodev *)&iodev_test_simple, NULL);
	}
	zassert_ok(rtio_sqe_copy_in(r, sqe, SQE_POOL_SIZE));

	/* Since there's no good way to just reset the RTIO context, wait for the nops to finish */
	rtio_submit(r, SQE_POOL_SIZE);
	for (int i = 0; i < SQE_POOL_SIZE; ++i) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	}
}

ZTEST_USER(rtio_api, test_rtio_chain_cancel)
{
	TC_PRINT("start test\n");
	k_msleep(20);
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_chain_cancel_(&r_simple);
	}
}

static void test_rtio_transaction_cancel_(struct rtio *r)
{
	struct rtio_sqe sqe[SQE_POOL_SIZE];
	struct rtio_cqe cqe;
	rtio_sqe_handle_t handle[2];

	/* Prepare the chain */
	rtio_sqe_prep_nop(&sqe[0], (struct rtio_iodev *)&iodev_test_simple, NULL);
	rtio_sqe_prep_nop(&sqe[1], (struct rtio_iodev *)&iodev_test_simple, NULL);
	sqe[0].flags |= RTIO_SQE_TRANSACTION;

	/* Copy the transaction and cancel both members */
	rtio_sqe_copy_in_get_handles(r, sqe, handle, 2);
	rtio_sqe_cancel(r, handle[0]);
	rtio_sqe_cancel(r, handle[1]);
	TC_PRINT("Submitting 2 to RTIO\n");
	rtio_submit(r, 0);

	/* Every cancelled member reports its own -ECANCELED completion */
	for (int i = 0; i < 2; i++) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)));
		zassert_equal(-ECANCELED, cqe.result,
			      "Cancelled transaction member should complete with -ECANCELED");
	}
	zassert_equal(0, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)), "Expected just the two");

	/* Check that the SQE pool is empty by filling it all the way */
	for (int i = 0; i < SQE_POOL_SIZE; ++i) {
		rtio_sqe_prep_nop(&sqe[i], (struct rtio_iodev *)&iodev_test_simple, NULL);
	}
	zassert_ok(rtio_sqe_copy_in(r, sqe, SQE_POOL_SIZE));

	/* Since there's no good way to just reset the RTIO context, wait for the nops to finish */
	rtio_submit(r, SQE_POOL_SIZE);
	for (int i = 0; i < SQE_POOL_SIZE; ++i) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	}
}

ZTEST_USER(rtio_api, test_rtio_transaction_cancel)
{
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_transaction_cancel_(&r_simple);
	}
}

#define RTIO_CHAIN_MEMBER_ELEMS 2

RTIO_DEFINE(r_chain_member, RTIO_CHAIN_MEMBER_ELEMS, RTIO_CHAIN_MEMBER_ELEMS);

/**
 * @brief A chain member is canceled after submit through its own handle
 *
 * Cancellation only marks the submission it is handed, so the counterpart to
 * test_rtio_chain_cancel_partial is that the tail's own handle does stop the
 * tail. The head is an executor await, which parks until the test signals it,
 * so the tail is provably still undispatched when it is canceled and the
 * executor has to reject it on the way to its iodev.
 */
ZTEST(rtio_api, test_rtio_chain_cancel_member)
{
	struct rtio *r = &r_chain_member;
	struct rtio_sqe *head, *tail;
	rtio_sqe_handle_t tail_handle;
	struct rtio_cqe cqe;

	head = rtio_sqe_acquire(r);
	zassert_not_null(head, "Expected a valid sqe");
	rtio_sqe_prep_await_executor(head, RTIO_PRIO_NORM, (void *)0);
	head->flags |= RTIO_SQE_CHAINED;

	tail = rtio_sqe_acquire(r);
	zassert_not_null(tail, "Expected a valid sqe");
	rtio_sqe_prep_nop(tail, (struct rtio_iodev *)&iodev_test_simple, (void *)1);
	tail_handle = rtio_sqe_handle(r, tail);

	/* The head await blocks the chain, so the tail stays queued behind it. */
	zassert_ok(rtio_submit(r, 0));

	zassert_ok(rtio_sqe_cancel(r, tail_handle), "Tail cancel should succeed");

	/* Releasing the await completes the head and hands off to the tail, which
	 * the executor finds canceled before it reaches the iodev.
	 */
	rtio_sqe_signal(head);

	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_equal_ptr((void *)0, cqe.userdata, "Head await should complete");
	zassert_ok(cqe.result, "Head await should complete ok");

	/* Reclaiming the pool only works once both entries are back, so this is a
	 * barrier against checking the completions below too early.
	 */
	struct rtio_sqe *slots[RTIO_CHAIN_MEMBER_ELEMS];

	zassert_ok(rtio_sqe_acquire_array(r, RTIO_CHAIN_MEMBER_ELEMS, slots),
		   "Both slots should be back in the pool");
	rtio_sqe_drop_all(r);

	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_NO_WAIT),
		      "Canceled tail should still complete");
	zassert_equal_ptr((void *)1, cqe.userdata, "Completion should carry tail userdata");
	zassert_equal(-ECANCELED, cqe.result, "Canceled tail should complete with -ECANCELED");
}

#define RTIO_CHAIN_CASCADE_ELEMS 3

RTIO_DEFINE(r_chain_cascade, RTIO_CHAIN_CASCADE_ELEMS, RTIO_CHAIN_CASCADE_ELEMS);

/**
 * @brief Cancelling a chain member cascades the failure to the ones after it
 *
 * A chain describes failure cascading, so a member that ends in -ECANCELED must
 * stop the chain rather than let the submissions behind it run. The head is an
 * executor await holding the chain up, so the middle member is provably still
 * undispatched when it is canceled; signalling the await then releases the rest
 * of the chain. Only the head completes.
 */
ZTEST(rtio_api, test_rtio_chain_cancel_cascade)
{
	struct rtio *r = &r_chain_cascade;
	struct rtio_sqe *head, *middle, *tail;
	rtio_sqe_handle_t middle_handle;
	struct rtio_cqe cqe;

	head = rtio_sqe_acquire(r);
	zassert_not_null(head, "Expected a valid sqe");
	rtio_sqe_prep_await_executor(head, RTIO_PRIO_NORM, (void *)0);
	head->flags |= RTIO_SQE_CHAINED;

	middle = rtio_sqe_acquire(r);
	zassert_not_null(middle, "Expected a valid sqe");
	rtio_sqe_prep_nop(middle, (struct rtio_iodev *)&iodev_test_simple, (void *)1);
	middle->flags |= RTIO_SQE_CHAINED;
	middle_handle = rtio_sqe_handle(r, middle);

	tail = rtio_sqe_acquire(r);
	zassert_not_null(tail, "Expected a valid sqe");
	rtio_sqe_prep_nop(tail, (struct rtio_iodev *)&iodev_test_simple, (void *)2);

	/* The head await blocks the chain, so the middle and tail stay queued. */
	zassert_ok(rtio_submit(r, 0));

	/* Cancel only the middle; the tail is never named by a cancel. */
	zassert_ok(rtio_sqe_cancel(r, middle_handle), "Middle cancel should succeed");

	rtio_sqe_signal(head);

	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_equal_ptr((void *)0, cqe.userdata, "Head await should complete");
	zassert_ok(cqe.result, "Head await should complete ok");

	/* Barrier: the pool only reclaims once all three are resolved */
	struct rtio_sqe *slots[RTIO_CHAIN_CASCADE_ELEMS];

	zassert_ok(rtio_sqe_acquire_array(r, RTIO_CHAIN_CASCADE_ELEMS, slots),
		   "All slots should be back in the pool");
	rtio_sqe_drop_all(r);

	/* Neither runs, and both say so: cancellation cascades down the chain */
	for (uintptr_t expected = 1; expected <= 2; expected++) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_NO_WAIT),
			      "Canceled chain member should complete");
		zassert_equal_ptr((void *)expected, cqe.userdata, "Chain should complete in order");
		zassert_equal(-ECANCELED, cqe.result,
			      "Cancelling a chain member must cascade to the rest of the chain");
	}
}

#define RTIO_CANCEL_RESPONSE_ELEMS 2

RTIO_DEFINE(r_cancel_response, RTIO_CANCEL_RESPONSE_ELEMS, RTIO_CANCEL_RESPONSE_ELEMS);

/**
 * @brief A canceled submission completes unless it asked for no completion
 *
 * Cancellation produces a completion carrying -ECANCELED, and only
 * RTIO_SQE_NO_RESPONSE suppresses it. Suppressing it always would strand a
 * thread waiting in rtio_submit(), which the wait below catches.
 */
ZTEST(rtio_api, test_rtio_cancel_completion)
{
	struct rtio *r = &r_cancel_response;
	struct rtio_sqe sqe;
	struct rtio_cqe cqe;
	rtio_sqe_handle_t handle;

	/* Canceled before dispatch, so waiting on it has to return, not block */
	rtio_sqe_prep_nop(&sqe, (struct rtio_iodev *)&iodev_test_simple, (void *)1);
	zassert_ok(rtio_sqe_copy_in_get_handles(r, &sqe, &handle, 1));
	zassert_ok(rtio_sqe_cancel(r, handle), "Cancel should succeed");

	zassert_ok(rtio_submit(r, 1), "Waiting on a canceled submission should return");

	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_NO_WAIT),
		      "Canceled submission should complete");
	zassert_equal_ptr((void *)1, cqe.userdata, "Completion should carry the sqe userdata");
	zassert_equal(-ECANCELED, cqe.result, "Canceled submission should report -ECANCELED");

	/* The same submission asking for no completion stays silent. */
	rtio_sqe_prep_nop(&sqe, (struct rtio_iodev *)&iodev_test_simple, (void *)2);
	sqe.flags |= RTIO_SQE_NO_RESPONSE;
	zassert_ok(rtio_sqe_copy_in_get_handles(r, &sqe, &handle, 1));
	zassert_ok(rtio_sqe_cancel(r, handle), "Cancel should succeed");

	zassert_ok(rtio_submit(r, 0));

	zassert_equal(0, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)),
		      "RTIO_SQE_NO_RESPONSE should suppress the cancellation completion");

	/* Either way the entries came back to the pool. */
	struct rtio_sqe *slots[RTIO_CANCEL_RESPONSE_ELEMS];

	zassert_ok(rtio_sqe_acquire_array(r, RTIO_CANCEL_RESPONSE_ELEMS, slots),
		   "Both slots should be back in the pool");
	rtio_sqe_drop_all(r);
}

static inline void test_rtio_simple_multishot_(struct rtio *r, int idx)
{
	int res;
	struct rtio_sqe sqe;
	struct rtio_cqe cqe;
	rtio_sqe_handle_t handle;

	for (int i = 0; i < MEM_BLK_SIZE; ++i) {
		mempool_data[i] = i + idx;
	}

	TC_PRINT("setting up single mempool read\n");
	rtio_sqe_prep_read_multishot(&sqe, (struct rtio_iodev *)&iodev_test_simple, 0,
				     mempool_data);
	TC_PRINT("Calling rtio_sqe_copy_in()\n");
	res = rtio_sqe_copy_in_get_handles(r, &sqe, &handle, 1);
	zassert_ok(res);

	TC_PRINT("submit with wait, handle=%u\n", handle);
	res = rtio_submit(r, 1);
	zassert_ok(res, "Should return ok from rtio_execute");

	TC_PRINT("Calling rtio_cqe_copy_out\n");
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_ok(cqe.result, "Result should be ok but got %d", cqe.result);
	zassert_equal_ptr(cqe.userdata, mempool_data, "Expected userdata back");

	uint8_t *buffer = NULL;
	uint32_t buffer_len = 0;

	TC_PRINT("Calling rtio_cqe_get_mempool_buffer\n");
	zassert_ok(rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len));

	zassert_not_null(buffer, "Expected an allocated mempool buffer");
	zassert_equal(buffer_len, MEM_BLK_SIZE);
	zassert_mem_equal(buffer, mempool_data, MEM_BLK_SIZE, "Data expected to be the same");
	TC_PRINT("Calling rtio_release_buffer\n");
	rtio_release_buffer(r, buffer, buffer_len);

	TC_PRINT("Waiting for next cqe\n");
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_ok(cqe.result, "Result should be ok but got %d", cqe.result);
	zassert_equal_ptr(cqe.userdata, mempool_data, "Expected userdata back");
	zassert_ok(rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len));
	rtio_release_buffer(r, buffer, buffer_len);

	TC_PRINT("Canceling 0x%08x\n", handle);
	rtio_sqe_cancel(r, handle);
	/* Flush pending CQEs, releasing only the ones that carry a buffer */
	while (rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15)) != 0) {
		if (rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len) == 0) {
			rtio_release_buffer(r, buffer, buffer_len);
		}
	}
}

ZTEST_USER(rtio_api, test_rtio_multishot)
{
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_simple_multishot_(&r_simple, i);
	}
}

ZTEST(rtio_api, test_rtio_multishot_are_not_resubmitted_when_failed)
{
	int res;
	struct rtio_sqe sqe;
	struct rtio_cqe cqe;
	rtio_sqe_handle_t handle;
	struct rtio *r = &r_simple;
	uint8_t *buffer = NULL;
	uint32_t buffer_len = 0;

	for (int i = 0 ; i < MEM_BLK_SIZE; i++) {
		mempool_data[i] = i;
	}

	rtio_sqe_prep_read_multishot(&sqe, (struct rtio_iodev *)&iodev_test_simple, 0,
				     mempool_data);
	res = rtio_sqe_copy_in_get_handles(r, &sqe, &handle, 1);
	zassert_ok(res);

	rtio_iodev_test_set_result(&iodev_test_simple, -EIO);

	rtio_submit(r, 1);

	/** The multi-shot SQE should fail, transmit the result and stop resubmitting. */
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(100)));
	zassert_equal(cqe.result, -EIO, "Result should be %d but got %d", -EIO, cqe.result);

	/* The executor released the blocks, so the error CQE must not offer them */
	zassert_equal(-EINVAL, rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len),
		      "Error CQE should not report a mempool buffer");
	zassert_is_null(buffer, "Error CQE should not report a mempool buffer");

	/* No more CQE's coming as it should be aborted */
	zassert_equal(0, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(100)),
		      "Should not get more CQEs after the error CQE");

	rtio_sqe_drop_all(r);

	/* Flush any pending CQEs */
	while (rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(1000)) != 0) {
		if (rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len) == 0) {
			rtio_release_buffer(r, buffer, buffer_len);
		}
	}
}

RTIO_DEFINE(r_transaction, SQE_POOL_SIZE, CQE_POOL_SIZE);

RTIO_IODEV_TEST_DEFINE(iodev_test_transaction0);
RTIO_IODEV_TEST_DEFINE(iodev_test_transaction1);
struct rtio_iodev *iodev_test_transaction[] = {&iodev_test_transaction0, &iodev_test_transaction1};

/**
 * @brief Test transaction requests
 *
 * Ensures that we can setup an RTIO context, enqueue a transaction requests,
 * and receive completion events in the correct order given the transaction
 * flag and multiple devices where serialization isn't guaranteed.
 */
void test_rtio_transaction_(struct rtio *r)
{
	int res;
	uintptr_t userdata[2] = {0, 1};
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;
	bool seen[2] = { 0 };
	uintptr_t cq_count = atomic_get(&r->cq_count);

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_transaction0, NULL);
	sqe->flags |= RTIO_SQE_TRANSACTION;

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, NULL, &userdata[0]);

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_transaction1, NULL);
	sqe->flags |= RTIO_SQE_TRANSACTION;

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, NULL,
			  &userdata[1]);

	TC_PRINT("submitting userdata 0 %p, userdata 1 %p\n", &userdata[0], &userdata[1]);
	res = rtio_submit(r, 4);
	TC_PRINT("checking cq, completions available, count at start %lu, current count %lu\n",
		 cq_count, atomic_get(&r->cq_count));
	zassert_ok(res, "Should return ok from rtio_execute");
	zassert_equal(atomic_get(&r->cq_count) - cq_count, 4, "Should have 4 pending completions");

	for (int i = 0; i < 4; i++) {
		TC_PRINT("consume %d\n", i);
		cqe = rtio_cqe_consume(r);
		zassert_not_null(cqe, "Expected a valid cqe");
		zassert_ok(cqe->result, "Result should be ok");
		if (i % 2 == 0) {
			zassert_is_null(cqe->userdata);
			rtio_cqe_release(r, cqe);
			continue;
		}
		uintptr_t idx = *(uintptr_t *)cqe->userdata;

		TC_PRINT("userdata is %p, value %" PRIuPTR "\n", cqe->userdata, idx);
		zassert(idx == 0 || idx == 1, "idx should be 0 or 1");
		seen[idx] = true;
		rtio_cqe_release(r, cqe);
	}

	zassert_true(seen[0], "Should have seen transaction 0");
	zassert_true(seen[1], "Should have seen transaction 1");
}

#define TXN_MEMPOOL_ELEMS 4

RTIO_DEFINE_WITH_MEMPOOL(r_txn_mempool, TXN_MEMPOOL_ELEMS, TXN_MEMPOOL_ELEMS,
			 MEM_BLK_COUNT * 2, MEM_BLK_SIZE / 2, MEM_BLK_ALIGN);

RTIO_IODEV_TEST_DEFINE(iodev_test_txn_mempool);

/**
 * @brief A transaction's mempool buffer belongs to the member that read into it
 *
 * Each completion has to describe its own member, or a consumer either loses
 * the data or releases the same blocks once per member.
 */
ZTEST(rtio_api, test_rtio_transaction_mempool)
{
	struct rtio *r = &r_txn_mempool;
	struct rtio_iodev *iodev = (struct rtio_iodev *)&iodev_test_txn_mempool;
	struct rtio_sqe *sqe;
	struct rtio_cqe cqe;
	uint8_t *buffer = NULL;
	uint32_t buffer_len = 0;

	rtio_iodev_test_init(&iodev_test_txn_mempool);

	for (int i = 0; i < MEM_BLK_SIZE; i++) {
		mempool_data[i] = i + 1;
	}

	/* The head holds the iodev and reads nothing, the member behind it reads */
	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, iodev, NULL);
	sqe->flags |= RTIO_SQE_TRANSACTION;

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_read_with_pool(sqe, iodev, 0, mempool_data);

	zassert_ok(rtio_submit(r, 2));

	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_ok(cqe.result, "Transaction head should complete ok");
	zassert_is_null(cqe.userdata, "First completion should be the head");
	zassert_equal(-EINVAL, rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len),
		      "A member that read nothing must not carry a mempool buffer");

	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_ok(cqe.result, "Transaction read should complete ok");
	zassert_equal_ptr(mempool_data, cqe.userdata, "Second completion should be the read");
	zassert_ok(rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len),
		   "The member that read must carry the buffer it bound");
	zassert_not_null(buffer, "Expected an allocated mempool buffer");
	zassert_equal(MEM_BLK_SIZE, buffer_len);
	zassert_mem_equal(buffer, mempool_data, MEM_BLK_SIZE, "Expected the data that was read");
	rtio_release_buffer(r, buffer, buffer_len);

	/* The other way round, so only the head may claim the buffer */
	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_read_with_pool(sqe, iodev, 0, mempool_data);
	sqe->flags |= RTIO_SQE_TRANSACTION;

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, iodev, NULL);

	zassert_ok(rtio_submit(r, 2));

	buffer = NULL;
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_equal_ptr(mempool_data, cqe.userdata, "First completion should be the read");
	zassert_ok(rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len),
		   "The member that read must carry the buffer it bound");
	zassert_mem_equal(buffer, mempool_data, MEM_BLK_SIZE, "Expected the data that was read");
	rtio_release_buffer(r, buffer, buffer_len);

	buffer = NULL;
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_is_null(cqe.userdata, "Second completion should be the nop");
	zassert_equal(-EINVAL, rtio_cqe_get_mempool_buffer(r, &cqe, &buffer, &buffer_len),
		      "A member that read nothing must not claim the buffer the head read into");
	zassert_is_null(buffer, "Expected no buffer for the member that read nothing");
}

#define RELEASE_BLK_COUNT 8
#define RELEASE_BLK_SIZE  8

RTIO_DEFINE_WITH_MEMPOOL(r_release, 4, 4, RELEASE_BLK_COUNT, RELEASE_BLK_SIZE, MEM_BLK_ALIGN);

RTIO_IODEV_TEST_DEFINE(iodev_test_release);

/**
 * @brief Releasing a partial length returns every block the buffer spans
 *
 * rtio_release_buffer() rounds its byte count up to whole blocks, so a consumer
 * may hand back what it used rather than what it got. Rounding down strands the
 * tail block of every buffer and the pool runs dry a few reads later.
 */
ZTEST(rtio_api, test_rtio_release_buffer_rounds_up)
{
	struct rtio *r = &r_release;
	struct rtio_sqe *sqe;
	struct rtio_cqe cqe;
	uint8_t *buf;
	uint32_t buf_len;

	rtio_iodev_test_init(&iodev_test_release);
	for (int i = 0; i < MEM_BLK_SIZE; i++) {
		mempool_data[i] = i;
	}

	/* Each read binds more than one block, and each release names one byte
	 * less than it got, so a pool that rounds down never recovers.
	 */
	for (int i = 0; i < RELEASE_BLK_COUNT; i++) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe, "Expected a valid sqe");
		rtio_sqe_prep_read_with_pool(sqe, (struct rtio_iodev *)&iodev_test_release, 0,
					     mempool_data);

		zassert_ok(rtio_submit(r, 1));
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
		zassert_ok(cqe.result, "Read %d failed, blocks not returned?", i);

		buf = NULL;
		buf_len = 0;
		zassert_ok(rtio_cqe_get_mempool_buffer(r, &cqe, &buf, &buf_len));
		zassert_equal(MEM_BLK_SIZE, buf_len);

		rtio_release_buffer(r, buf, buf_len - 1);
	}
}

ZTEST(rtio_api, test_rtio_transaction)
{
	TC_PRINT("initializing iodev test devices\n");

	for (int i = 0; i < 2; i++) {
		rtio_iodev_test_init(iodev_test_transaction[i]);
	}

	TC_PRINT("rtio transaction simple\n");
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_transaction_(&r_transaction);
	}
}

ZTEST(rtio_api, test_rtio_cqe_count_overflow)
{
	/* atomic_t max value as `uintptr_t` */
	const atomic_t max_uval = UINTPTR_MAX;

	/* atomic_t max value as if it were a signed word `intptr_t` */
	const atomic_t max_sval = UINTPTR_MAX >> 1;

	TC_PRINT("initializing iodev test devices\n");

	for (int i = 0; i < 2; i++) {
		rtio_iodev_test_init(iodev_test_transaction[i]);
	}

	TC_PRINT("rtio transaction CQE overflow\n");
	atomic_set(&r_transaction.cq_count, max_uval - 3);
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_transaction_(&r_transaction);
	}

	TC_PRINT("initializing iodev test devices\n");

	for (int i = 0; i < 2; i++) {
		rtio_iodev_test_init(iodev_test_transaction[i]);
	}

	TC_PRINT("rtio transaction CQE overflow\n");
	atomic_set(&r_transaction.cq_count, max_sval - 3);
	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_transaction_(&r_transaction);
	}
}


#ifdef CONFIG_RTIO_OP_DELAY
#define RTIO_DELAY_NUM_ELEMS 10

RTIO_DEFINE(r_delay, RTIO_DELAY_NUM_ELEMS, RTIO_DELAY_NUM_ELEMS);

ZTEST(rtio_api, test_rtio_delay)
{
	int res;
	struct rtio *r = &r_delay;
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;

	uint8_t expected_expiration_order[RTIO_DELAY_NUM_ELEMS] = {4, 3, 2, 1, 0, 5, 6, 7, 8, 9};

	for (size_t i = 0; i < RTIO_DELAY_NUM_ELEMS; i++) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe, "Expected a valid sqe");

		/** Half of the delays will be earlier than the previous one submitted.
		 * The other half will be later.
		 */
		if (i < (RTIO_DELAY_NUM_ELEMS / 2)) {
			rtio_sqe_prep_delay(sqe, K_SECONDS(10 - i), (void *)i);
		} else {
			rtio_sqe_prep_delay(sqe, K_SECONDS(10 - 4 + i), (void *)i);
		}
	}

	res = rtio_submit(r, 0);
	zassert_ok(res, "Should return ok from rtio_execute");

	cqe = rtio_cqe_consume(r);
	zassert_is_null(cqe, "There should not be a cqe since delay has not expired");

	/** Wait until we expect delays start expiring */
	k_sleep(K_SECONDS(10 - (RTIO_DELAY_NUM_ELEMS / 2)));

	for (int i = 0; i < RTIO_DELAY_NUM_ELEMS; i++) {
		k_sleep(K_SECONDS(1));

		TC_PRINT("consume %d\n", i);
		cqe = rtio_cqe_consume(r);
		zassert_not_null(cqe, "Expected a valid cqe");
		zassert_ok(cqe->result, "Result should be ok");

		size_t expired_id = (size_t)(cqe->userdata);

		zassert_equal(expected_expiration_order[i], expired_id,
			      "Expected order not valid. Obtained: %d, expected: %d",
			      (int)expired_id, (int)expected_expiration_order[i]);

		rtio_cqe_release(r, cqe);

		cqe = rtio_cqe_consume(r);
		zassert_is_null(cqe, "There should not be a cqe since next delay has not expired");
	}
}

#define RTIO_DELAY_TIMING_ELEMS 6

RTIO_DEFINE(r_delay_timing, RTIO_DELAY_TIMING_ELEMS, RTIO_DELAY_TIMING_ELEMS);

/**
 * @brief Interlaced short/long delays expire in sorted order, at or after their tick
 *
 * Delays are submitted out of expiration order (shorter and longer durations
 * interlaced). They must complete in ascending-delay order (proving the timeout
 * iodev reorders them) and each must be observed at or after its scheduled tick
 * (proving the shared timeout is armed no earlier than the nearest deadline).
 */
ZTEST(rtio_api, test_rtio_delay_reorder_timing)
{
	struct rtio *r = &r_delay_timing;
	struct rtio_sqe *sqe;
	struct rtio_cqe cqe;

	/* Interlaced short/long delays, submitted out of expiration order. */
	const uint32_t delay_ms[RTIO_DELAY_TIMING_ELEMS] = {60, 10, 50, 20, 40, 30};
	/* Ids sorted by delay: the order completions must arrive in. */
	const size_t expected_order[RTIO_DELAY_TIMING_ELEMS] = {1, 3, 5, 4, 2, 0};
	int64_t start = k_uptime_ticks();
	int64_t scheduled_tick[RTIO_DELAY_TIMING_ELEMS];

	for (size_t i = 0; i < RTIO_DELAY_TIMING_ELEMS; i++) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe, "Expected a valid sqe");
		rtio_sqe_prep_delay(sqe, K_MSEC(delay_ms[i]), (void *)i);
		/* Lower bound on the expiration tick (the kernel arms no earlier). */
		scheduled_tick[i] = start + (int64_t)k_ms_to_ticks_floor64(delay_ms[i]);
	}

	zassert_ok(rtio_submit(r, 0), "Submit should succeed");

	for (size_t n = 0; n < RTIO_DELAY_TIMING_ELEMS; n++) {
		int got = rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER);
		int64_t now = k_uptime_ticks();
		size_t id = (size_t)(cqe.userdata);

		zassert_equal(1, got, "Expected to consume a completion");
		zassert_ok(cqe.result, "Delay completion should be ok");
		zassert_equal(expected_order[n], id,
			      "Delays expired out of order at %zu: got id %zu, expected %zu",
			      n, id, expected_order[n]);
		zassert_true(now >= scheduled_tick[id],
			     "Delay id %zu completed before its scheduled tick "
			     "(now %lld < scheduled %lld)",
			     id, (long long)now, (long long)scheduled_tick[id]);
	}

	zassert_equal(0, rtio_cqe_copy_out(r, &cqe, 1, K_NO_WAIT),
		      "No further completions expected");
}

#define RTIO_DELAY_CANCEL_ELEMS 4

RTIO_DEFINE(r_delay_cancel, RTIO_DELAY_CANCEL_ELEMS, RTIO_DELAY_CANCEL_ELEMS);

/**
 * @brief Cancellation actively removes pending delays from the timeout iodev
 *
 * An interlaced subset of pending delays is canceled after being dispatched to
 * the timeout iodev. Via the iodev .cancel hook the canceled delays are removed
 * from the sorted queue and freed immediately (not left to fire), producing no
 * completion. Non-canceled delays still complete normally.
 */
ZTEST(rtio_api, test_rtio_delay_cancel)
{
	struct rtio *r = &r_delay_cancel;
	struct rtio_sqe *sqe;
	rtio_sqe_handle_t handle[RTIO_DELAY_CANCEL_ELEMS];
	struct rtio_cqe cqe;

	const uint32_t delay_ms[RTIO_DELAY_CANCEL_ELEMS] = {20, 30, 40, 50};
	/* Cancel an interlaced subset of the pending delays. */
	const bool canceled[RTIO_DELAY_CANCEL_ELEMS] = {false, true, true, false};
	size_t expected_completions = 0;

	for (size_t i = 0; i < RTIO_DELAY_CANCEL_ELEMS; i++) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe, "Expected a valid sqe");
		rtio_sqe_prep_delay(sqe, K_MSEC(delay_ms[i]), (void *)i);
		handle[i] = rtio_sqe_handle(r, sqe);
		if (!canceled[i]) {
			expected_completions++;
		}
	}

	zassert_ok(rtio_submit(r, 0), "Submit should succeed");

	/* Cancel the selected delays while they are pending in the timeout iodev's
	 * sorted queue (dispatched, not yet expired). No simulated time has passed
	 * since submit, so no timer can have fired yet.
	 */
	for (size_t i = 0; i < RTIO_DELAY_CANCEL_ELEMS; i++) {
		if (canceled[i]) {
			zassert_ok(rtio_sqe_cancel(r, handle[i]), "Cancel should succeed");
		}
	}

	/* Canceled delays are freed at once rather than left to fire. Taking
	 * exactly that many and then failing to take one more pins the count.
	 */
	const size_t expected_freed = RTIO_DELAY_CANCEL_ELEMS - expected_completions;
	struct rtio_sqe *freed[RTIO_DELAY_CANCEL_ELEMS];

	zassert_ok(rtio_sqe_acquire_array(r, expected_freed, freed),
		   "Canceled delays should be removed and freed immediately");
	zassert_equal(-ENOMEM, rtio_sqe_acquire_array(r, 1, freed),
		      "Only the canceled delays should have been freed");
	rtio_sqe_drop_all(r);

	/* Wait past the longest delay so every timer has fired. */
	k_sleep(K_MSEC(delay_ms[RTIO_DELAY_CANCEL_ELEMS - 1] + 20));

	size_t completions = 0;
	size_t cancellations = 0;

	while (rtio_cqe_copy_out(r, &cqe, 1, K_NO_WAIT) == 1) {
		size_t id = (size_t)(cqe.userdata);

		if (canceled[id]) {
			zassert_equal(-ECANCELED, cqe.result,
				      "Canceled delay id %zu should report -ECANCELED", id);
			cancellations++;
		} else {
			zassert_ok(cqe.result, "Non-canceled delay should complete ok");
			completions++;
		}
	}

	zassert_equal(expected_completions, completions,
		      "Expected %zu completions, got %zu", expected_completions, completions);
	zassert_equal(RTIO_DELAY_CANCEL_ELEMS - expected_completions, cancellations,
		      "Expected %zu cancellations, got %zu",
		      RTIO_DELAY_CANCEL_ELEMS - expected_completions, cancellations);
}

RTIO_DEFINE(r_partial_chain, 2, 2);

/**
 * @brief Cancelling the head of a partially-completed chain is a safe no-op
 *
 * The head (a nop) completes and is recycled before the tail (a delay) fires, so
 * the head handle returned by copy_in is now stale. Cancelling it must be a
 * satisfied no-op and must not disturb the still-pending tail, which runs to
 * completion.
 */
ZTEST(rtio_api, test_rtio_chain_cancel_partial)
{
	struct rtio *r = &r_partial_chain;
	struct rtio_sqe sqe[2];
	rtio_sqe_handle_t handle[2];
	struct rtio_cqe cqe;

	rtio_sqe_prep_nop(&sqe[0], (struct rtio_iodev *)&iodev_test_simple, (void *)0);
	sqe[0].flags |= RTIO_SQE_CHAINED;
	rtio_sqe_prep_delay(&sqe[1], K_MSEC(30), (void *)1);

	zassert_ok(rtio_sqe_copy_in_get_handles(r, sqe, handle, 2));
	zassert_ok(rtio_submit(r, 0));

	/* Head nop completes first and is recycled; the tail delay is now pending. */
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	zassert_equal_ptr((void *)0, cqe.userdata, "Head nop should complete first");

	/* The head handle is stale: cancel is a no-op and, since a handle only
	 * names its own submission, the pending tail is left alone.
	 */
	zassert_ok(rtio_sqe_cancel(r, handle[0]), "Stale head cancel should be a no-op");

	/* The still-pending tail delay runs to completion, unaffected. */
	zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(70)));
	zassert_equal_ptr((void *)1, cqe.userdata, "Tail delay should still complete");
	zassert_ok(cqe.result, "Tail delay should complete ok");
}

#define RTIO_DELAY_CHAIN_ELEMS 4

RTIO_DEFINE(r_delay_chain, RTIO_DELAY_CHAIN_ELEMS, RTIO_DELAY_CHAIN_ELEMS);

/**
 * @brief Chained delays complete sequentially, exercising timeout-handler reentrancy
 *
 * The delays are chained, so each link is only dispatched to the timeout iodev once
 * its predecessor completes. Because a delay completes from the shared timeout
 * handler (the system clock announce context), dispatching the next link re-enters
 * rtio_timeout_iodev_submit() from within rtio_tq_expired(). This proves completions
 * are delivered with the instance lock released -- completing under the lock would
 * recursively deadlock on it -- and that chained delays are timed cumulatively and
 * complete strictly in submission order.
 */
ZTEST(rtio_api, test_rtio_delay_chained)
{
	struct rtio *r = &r_delay_chain;
	struct rtio_sqe *sqe;
	struct rtio_cqe cqe;

	const uint32_t delay_ms[RTIO_DELAY_CHAIN_ELEMS] = {20, 20, 20, 20};
	int64_t start = k_uptime_ticks();
	int64_t earliest_tick[RTIO_DELAY_CHAIN_ELEMS];
	int64_t cumulative_ms = 0;

	for (size_t i = 0; i < RTIO_DELAY_CHAIN_ELEMS; i++) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe, "Expected a valid sqe");
		rtio_sqe_prep_delay(sqe, K_MSEC(delay_ms[i]), (void *)i);
		if (i < RTIO_DELAY_CHAIN_ELEMS - 1) {
			sqe->flags |= RTIO_SQE_CHAINED;
		}
		/* A chained link only begins timing after its predecessor completes, so
		 * expirations are cumulative rather than concurrent.
		 */
		cumulative_ms += delay_ms[i];
		earliest_tick[i] = start + (int64_t)k_ms_to_ticks_floor64(cumulative_ms);
	}

	zassert_ok(rtio_submit(r, 0), "Submit should succeed");

	/* A chain completes strictly in submission order; each link is submitted from
	 * within the previous link's completion (timeout-handler reentrancy).
	 */
	for (size_t i = 0; i < RTIO_DELAY_CHAIN_ELEMS; i++) {
		int got = rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER);
		int64_t now = k_uptime_ticks();
		size_t id = (size_t)(cqe.userdata);

		zassert_equal(1, got, "Expected to consume a completion");
		zassert_ok(cqe.result, "Chained delay completion should be ok");
		zassert_equal(i, id,
			      "Chained delays completed out of order at %zu: got id %zu", i, id);
		zassert_true(now >= earliest_tick[id],
			     "Chained delay id %zu completed before its cumulative tick "
			     "(now %lld < earliest %lld)",
			     id, (long long)now, (long long)earliest_tick[id]);
	}

	zassert_equal(0, rtio_cqe_copy_out(r, &cqe, 1, K_NO_WAIT),
		      "No further completions expected");
}
#endif /* CONFIG_RTIO_OP_DELAY */

#define THROUGHPUT_ITERS 100000
RTIO_DEFINE(r_throughput, SQE_POOL_SIZE, CQE_POOL_SIZE);

void _test_rtio_throughput(struct rtio *r)
{
	timing_t start_time, end_time;
	struct rtio_cqe *cqe;
	struct rtio_sqe *sqe;

	timing_init();
	timing_start();

	start_time = timing_counter_get();

	for (uint32_t i = 0; i < THROUGHPUT_ITERS; i++) {
		sqe = rtio_sqe_acquire(r);
		rtio_sqe_prep_nop(sqe, NULL, NULL);
		rtio_submit(r, 0);
		cqe = rtio_cqe_consume(r);
		rtio_cqe_release(r, cqe);
	}

	end_time = timing_counter_get();

	uint64_t cycles = timing_cycles_get(&start_time, &end_time);
	uint64_t ns = timing_cycles_to_ns(cycles);

	TC_PRINT("%llu ns for %d iterations, %llu ns per op\n",
		 ns, THROUGHPUT_ITERS, ns/THROUGHPUT_ITERS);
}


ZTEST(rtio_api, test_rtio_throughput)
{
	_test_rtio_throughput(&r_throughput);
}

RTIO_DEFINE(r_callback_chaining, SQE_POOL_SIZE, CQE_POOL_SIZE);
RTIO_IODEV_TEST_DEFINE(iodev_test_callback_chaining0);
static bool cb_no_cqe_run;

/**
 * Callback for testing with
 */
void rtio_callback_chaining_cb(struct rtio *r, const struct rtio_sqe *sqe, int result, void *arg0)
{
	TC_PRINT("chaining callback with result %d and userdata %p\n", result, arg0);
}

void rtio_callback_chaining_cb_no_cqe(struct rtio *r, const struct rtio_sqe *sqe,
				      int result, void *arg0)
{
	TC_PRINT("Chaining callback with result %d and userdata %p (No CQE)\n", result, arg0);
	cb_no_cqe_run = true;
}

/**
 * @brief Test callback chaining requests
 *
 * Ensures that we can setup an RTIO context, enqueue a transaction of requests,
 * receive completion events, and catch a callback at the end  in the correct
 * order
 */
void test_rtio_callback_chaining_(struct rtio *r)
{
	int res;
	int32_t userdata[4] = {0, 1, 2, 3};
	int32_t ordering[4] = { -1, -1, -1, -1};
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;
	uintptr_t cq_count = atomic_get(&r->cq_count);

	rtio_iodev_test_init(&iodev_test_callback_chaining0);

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_callback(sqe, &rtio_callback_chaining_cb, sqe, &userdata[0]);
	sqe->flags |= RTIO_SQE_CHAINED;

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_callback_chaining0, &userdata[1]);
	sqe->flags |= RTIO_SQE_TRANSACTION;

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_callback_chaining0, &userdata[2]);
	sqe->flags |= RTIO_SQE_CHAINED;

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_callback_no_cqe(sqe, &rtio_callback_chaining_cb_no_cqe, sqe, NULL);
	sqe->flags |= RTIO_SQE_CHAINED;

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_callback(sqe, &rtio_callback_chaining_cb, sqe, &userdata[3]);

	TC_PRINT("submitting\n");
	res = rtio_submit(r, 4);
	TC_PRINT("checking cq, completions available, count at start %lu, current count %lu\n",
		 cq_count, atomic_get(&r->cq_count));
	zassert_ok(res, "Should return ok from rtio_execute");
	zassert_equal(atomic_get(&r->cq_count) - cq_count, 4, "Should have 4 pending completions");
	zassert_true(cb_no_cqe_run, "Callback without CQE should have run");

	for (int i = 0; i < 4; i++) {
		TC_PRINT("consume %d\n", i);
		cqe = rtio_cqe_consume(r);
		zassert_not_null(cqe, "Expected a valid cqe");
		zassert_ok(cqe->result, "Result should be ok");

		int32_t idx = *(int32_t *)cqe->userdata;

		TC_PRINT("userdata is %p, value %d\n", cqe->userdata, idx);
		ordering[idx] = i;

		rtio_cqe_release(r, cqe);
	}

	for (int i = 0; i < 4; i++) {
		zassert_equal(ordering[i], i,
			      "Execpted ordering of completions to match submissions");
	}
}

ZTEST(rtio_api, test_rtio_callback_chaining)
{
	test_rtio_callback_chaining_(&r_callback_chaining);
}

RTIO_DEFINE(r_await0, SQE_POOL_SIZE, CQE_POOL_SIZE);
RTIO_DEFINE(r_await1, SQE_POOL_SIZE, CQE_POOL_SIZE);
RTIO_IODEV_TEST_DEFINE(iodev_test_await0);

/**
 * @brief Test early signalling on await requests
 *
 * Ensures that the AWAIT operation will be skipped if rtio_seq_signal() was
 * called before the AWAIT SQE is executed.
 */
void test_rtio_await_early_signal_(struct rtio *r)
{
	int res;
	int32_t userdata = 0;
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;

	rtio_iodev_test_init(&iodev_test_await0);

	TC_PRINT("Prepare await sqe\n");
	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_await(sqe, &iodev_test_await0, RTIO_PRIO_LOW, &userdata);
	sqe->flags = 0;

	TC_PRINT("Signal await sqe prior to submission\n");
	rtio_sqe_signal(sqe);

	TC_PRINT("Submit await sqe\n");
	res = rtio_submit(r, 0);
	zassert_ok(res, "Submission failed");

	TC_PRINT("Ensure await sqe completed\n");
	cqe = rtio_cqe_consume_block(r);
	zassert_not_null(cqe, "Expected a valid cqe");
	zassert_equal(cqe->userdata, &userdata);
	rtio_cqe_release(r, cqe);
}

/**
 * @brief Test blocking rtio_iodev using await requests
 *
 * Ensures we can block execution of an RTIO iodev using the AWAIT operation,
 * and unblock it by calling rtio_seq_signal().
 */
void test_rtio_await_iodev_(struct rtio *rtio0, struct rtio *rtio1)
{
	int res;
	int32_t userdata[3] = {0, 1, 2};
	struct rtio_sqe *await_sqe;
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;

	rtio_iodev_test_init(&iodev_test_await0);

	sqe = rtio_sqe_acquire(rtio0);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_await0, &userdata[0]);
	sqe->flags = RTIO_SQE_TRANSACTION;

	await_sqe = rtio_sqe_acquire(rtio0);
	zassert_not_null(await_sqe, "Expected a valid sqe");
	rtio_sqe_prep_await(await_sqe, &iodev_test_await0, RTIO_PRIO_LOW, &userdata[1]);
	await_sqe->flags = 0;

	sqe = rtio_sqe_acquire(rtio1);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_await0, &userdata[2]);
	sqe->prio = RTIO_PRIO_HIGH;
	sqe->flags = 0;

	TC_PRINT("Submitting await sqe from rtio0\n");
	res = rtio_submit(rtio0, 0);
	zassert_ok(res, "Submission failed");

	TC_PRINT("Ensure rtio0 has started execution\n");
	k_sleep(K_MSEC(20));

	TC_PRINT("Submitting sqe from rtio1\n");
	res = rtio_submit(rtio1, 0);
	zassert_ok(res, "Submission failed");

	TC_PRINT("Ensure sqe from rtio1 not completed\n");
	k_sleep(K_MSEC(100));
	cqe = rtio_cqe_consume(rtio1);
	zassert_equal(cqe, NULL, "Expected no valid cqe");

	TC_PRINT("Signal await sqe from rtio0\n");
	rtio_sqe_signal(await_sqe);

	TC_PRINT("Ensure both sqe from rtio0 completed\n");
	cqe = rtio_cqe_consume_block(rtio0);
	zassert_not_null(cqe, "Expected a valid cqe");
	zassert_equal(cqe->userdata, &userdata[0]);
	rtio_cqe_release(rtio0, cqe);
	cqe = rtio_cqe_consume_block(rtio0);
	zassert_not_null(cqe, "Expected a valid cqe");
	zassert_equal(cqe->userdata, &userdata[1]);
	rtio_cqe_release(rtio0, cqe);

	TC_PRINT("Ensure sqe from rtio1 completed\n");
	cqe = rtio_cqe_consume_block(rtio1);
	zassert_not_null(cqe, "Expected a valid cqe");
	zassert_equal(cqe->userdata, &userdata[2]);
	rtio_cqe_release(rtio1, cqe);
}

/**
 * @brief Test await operations handled purely by the executor
 *
 * Ensures we can pause just one SQE chain using the AWAIT operation, letting the rtio_iodev serve
 * other sequences during the wait, and finally resume the executor by calling rtio_sqe_signal().
 */
void test_rtio_await_executor_(struct rtio *rtio0, struct rtio *rtio1)
{
	int res;
	int32_t userdata[4] = {0, 1, 2, 3};
	struct rtio_sqe *await_sqe;
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;

	rtio_iodev_test_init(&iodev_test_await0);

	/* Prepare a NOP->AWAIT chain on rtio0 to verify the blocking behavior of AWAIT */
	sqe = rtio_sqe_acquire(rtio0);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_await0, &userdata[0]);
	sqe->flags = RTIO_SQE_CHAINED;

	await_sqe = rtio_sqe_acquire(rtio0);
	zassert_not_null(await_sqe, "Expected a valid sqe");
	rtio_sqe_prep_await_executor(await_sqe, RTIO_PRIO_LOW, &userdata[1]);
	await_sqe->flags = 0;

	/*
	 * Prepare another NOP on rtio0, to verify that while the await is busy, the executor
	 * can process an unconnected operation
	 */
	sqe = rtio_sqe_acquire(rtio0);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_await0, &userdata[3]);
	sqe->flags = 0;

	/* Prepare a NOP sqe on rtio1 */
	sqe = rtio_sqe_acquire(rtio1);
	zassert_not_null(sqe, "Expected a valid sqe");
	rtio_sqe_prep_nop(sqe, &iodev_test_await0, &userdata[2]);
	sqe->prio = RTIO_PRIO_HIGH;
	sqe->flags = 0;

	/* Submit the rtio0 sequence and make sure it reaches the AWAIT sqe */
	TC_PRINT("Submitting await sqe from rtio0\n");
	res = rtio_submit(rtio0, 0);
	zassert_ok(res, "Submission failed");

	TC_PRINT("Wait for nop sqe from rtio0 completed\n");
	cqe = rtio_cqe_consume_block(rtio0);
	zassert_not_null(sqe, "Expected a valid sqe");
	zassert_equal(cqe->userdata, &userdata[0]);
	rtio_cqe_release(rtio0, cqe);

	/* Submit rtio1 sequence and ensure it completes while rtio0 is paused at the AWAIT */
	TC_PRINT("Submitting sqe from rtio1\n");
	res = rtio_submit(rtio1, 0);
	zassert_ok(res, "Submission failed");

	TC_PRINT("Ensure sqe from rtio1 completes\n");
	cqe = rtio_cqe_consume_block(rtio1);
	zassert_not_null(cqe, "Expected a valid cqe");
	zassert_equal(cqe->userdata, &userdata[2]);
	rtio_cqe_release(rtio1, cqe);

	/* Verify that rtio0 processes the freestanding NOP during the await */
	TC_PRINT("Ensure freestanding NOP completes while await is busy\n");
	cqe = rtio_cqe_consume_block(rtio0);
	zassert_not_null(cqe, "Expected a valid cqe");
	zassert_equal(cqe->userdata, &userdata[3]);
	rtio_cqe_release(rtio1, cqe);

	/* Make sure rtio0 is still paused at the AWAIT and finally complete it */
	TC_PRINT("Ensure await_sqe is not completed unintentionally\n");
	cqe = rtio_cqe_consume(rtio0);
	zassert_equal(cqe, NULL, "Expected no valid cqe");

	TC_PRINT("Signal await sqe from rtio0\n");
	rtio_sqe_signal(await_sqe);

	TC_PRINT("Ensure sqe from rtio0 completed\n");
	cqe = rtio_cqe_consume_block(rtio0);
	zassert_not_null(cqe, "Expected a valid cqe");
	zassert_equal(cqe->userdata, &userdata[1]);
	rtio_cqe_release(rtio0, cqe);
}

ZTEST(rtio_api, test_rtio_await)
{
	test_rtio_await_early_signal_(&r_await0);
	test_rtio_await_iodev_(&r_await0, &r_await1);
	test_rtio_await_executor_(&r_await0, &r_await1);
}


RTIO_DEFINE(r_callback_result, SQE_POOL_SIZE, CQE_POOL_SIZE);
RTIO_IODEV_TEST_DEFINE(iodev_test_callback_result);
static int callback_count;
static int callback_result;
static int expected_callback_result;

void callback_update_data(struct rtio *r, const struct rtio_sqe *sqe,
			  int result, void *arg0)
{
	_iodev_data_iodev_test_callback_result.result = expected_callback_result;
	callback_count++;
}

void callback_stash_result(struct rtio *r, const struct rtio_sqe *sqe,
			int result, void *arg0)
{
	callback_result = result;
	callback_count++;
}

/*
 * Ensure callbacks work as expected.
 *
 * 1. Callbacks always occur
 * 2. The result code always contains the first error result
 */
ZTEST(rtio_api, test_rtio_callbacks)
{
	struct rtio *r = &r_callback_result;
	struct rtio_iodev *iodev = &iodev_test_callback_result;
	struct rtio_sqe *nop1 = rtio_sqe_acquire(r);
	struct rtio_sqe *cb1 = rtio_sqe_acquire(r);
	struct rtio_sqe *nop2 = rtio_sqe_acquire(r);
	struct rtio_sqe *nop3 = rtio_sqe_acquire(r);
	struct rtio_sqe *cb2 = rtio_sqe_acquire(r);

	rtio_iodev_test_init(&iodev_test_callback_result);

	callback_result = 0;
	callback_count = 0;
	expected_callback_result = -EIO;

	rtio_sqe_prep_nop(nop1, iodev, NULL);
	nop1->flags |= RTIO_SQE_CHAINED;
	rtio_sqe_prep_callback(cb1, callback_update_data, NULL, NULL);
	cb1->flags |= RTIO_SQE_CHAINED;
	rtio_sqe_prep_nop(nop2, iodev, NULL);
	nop2->flags |= RTIO_SQE_CHAINED;
	rtio_sqe_prep_nop(nop3, iodev, NULL);
	nop3->flags |= RTIO_SQE_CHAINED;
	rtio_sqe_prep_callback(cb2, callback_stash_result, NULL, NULL);

	rtio_submit(r, 5);

	zassert_equal(callback_result, expected_callback_result,
		      "expected results given to second callback to be an predefine error");
	zassert_equal(callback_count, 2, "expected two callbacks to complete");
}


RTIO_DEFINE(r_acquire_array, SQE_POOL_SIZE, CQE_POOL_SIZE);

ZTEST(rtio_api, test_rtio_acquire_array)
{
	TC_PRINT("rtio acquire array\n");

	struct rtio_sqe *sqes[SQE_POOL_SIZE];

	int res = rtio_sqe_acquire_array(&r_acquire_array, SQE_POOL_SIZE, sqes);

	zassert_ok(res, "Expected to acquire sqes");

	struct rtio_sqe *last_sqe;

	res = rtio_sqe_acquire_array(&r_acquire_array, 1, &last_sqe);
	zassert_equal(res, -ENOMEM, "Expected to have no more sqes available");

	rtio_sqe_drop_all(&r_acquire_array);

	res = rtio_sqe_acquire_array(&r_acquire_array, SQE_POOL_SIZE - 1, sqes);
	zassert_ok(res, "Expected to acquire sqes");
	res = rtio_sqe_acquire_array(&r_acquire_array, 2, &last_sqe);
	zassert_equal(res, -ENOMEM, "Expected to have only have a single sqe available");
	res = rtio_sqe_acquire_array(&r_acquire_array, 1, &last_sqe);
	zassert_equal(res, 0, "Expected a single sqe available");
	res = rtio_sqe_acquire_array(&r_acquire_array, 1, &last_sqe);
	zassert_equal(res, -ENOMEM, "Expected to have no more sqes available");

	rtio_sqe_drop_all(&r_acquire_array);
}

RTIO_DEFINE(r_acquire_clean, SQE_POOL_SIZE, CQE_POOL_SIZE);

/**
 * @brief An acquired entry never carries the submission before it
 *
 * A slot is reachable by its handle from the moment it is acquired, which is
 * before the caller has filled it in, so what it holds in between must not be
 * whatever the previous occupant left there. The pool is cycled once first so
 * the slot that comes back is a used one rather than an untouched one.
 */
ZTEST(rtio_api, test_rtio_acquire_is_clean)
{
	struct rtio *r = &r_acquire_clean;
	struct rtio_sqe *sqe;
	struct rtio_cqe cqe;

	for (size_t i = 0; i < SQE_POOL_SIZE; i++) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe, "Expected a valid sqe");
		rtio_sqe_prep_nop(sqe, (struct rtio_iodev *)&iodev_test_simple, (void *)1);
	}

	zassert_ok(rtio_submit(r, SQE_POOL_SIZE));

	for (size_t i = 0; i < SQE_POOL_SIZE; i++) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
	}

	sqe = rtio_sqe_acquire(r);
	zassert_not_null(sqe, "Expected a valid sqe");
	zassert_equal(RTIO_OP_NOP, sqe->op, "Acquired sqe should hold no operation");
	zassert_is_null(sqe->iodev, "Acquired sqe should hold no iodev");
	zassert_is_null(sqe->userdata, "Acquired sqe should hold no userdata");
	zassert_equal(0, sqe->flags, "Acquired sqe should hold no flags");

	rtio_sqe_drop_all(r);
}

RTIO_DEFINE(r_copy_in, SQE_POOL_SIZE, CQE_POOL_SIZE);

ZTEST(rtio_api, test_rtio_copy_in_rollback)
{
	TC_PRINT("rtio copy in rollback\n");

	struct rtio *r = &r_copy_in;
	struct rtio_sqe sqes[SQE_POOL_SIZE + 1];
	rtio_sqe_handle_t handles[SQE_POOL_SIZE];

	for (size_t i = 0; i < ARRAY_SIZE(sqes); i++) {
		rtio_sqe_prep_nop(&sqes[i], NULL, NULL);
	}

	/* An oversized copy queues nothing and returns everything it took */
	zassert_equal(-ENOMEM, rtio_sqe_copy_in(r, sqes, SQE_POOL_SIZE + 1),
		      "Expected the oversized copy to be rejected");

	zassert_ok(rtio_sqe_copy_in_get_handles(r, sqes, handles, SQE_POOL_SIZE),
		   "Expected the rejected copy to have returned every entry");

	for (size_t i = 0; i < SQE_POOL_SIZE; i++) {
		zassert_not_null(rtio_iodev_sqe_from_handle(r, handles[i]),
				 "Expected a live handle for every copied sqe");
	}

	zassert_equal(-ENOMEM, rtio_sqe_copy_in(r, sqes, 1),
		      "Expected no entries left after filling the pool");

	rtio_sqe_drop_all(r);

	zassert_ok(rtio_sqe_copy_in(r, sqes, SQE_POOL_SIZE),
		   "Expected the dropped entries to be reusable");

	rtio_sqe_drop_all(r);
}

RTIO_DEFINE(r_copy_in_user, SQE_POOL_SIZE, CQE_POOL_SIZE);

/**
 * @brief The syscall copy rolls back the entries it took
 *
 * The verifier copies into its own entries rather than the caller's memory, so
 * it has a rollback of its own to get wrong. A batch that cannot fit must leave
 * the pool as it found it, which the full batch after it proves by fitting.
 */
ZTEST_USER(rtio_api, test_rtio_copy_in_rollback_user)
{
	struct rtio *r = &r_copy_in_user;
	struct rtio_sqe sqes[SQE_POOL_SIZE + 1];
	rtio_sqe_handle_t handles[SQE_POOL_SIZE];
	struct rtio_cqe cqe;

	for (size_t i = 0; i < ARRAY_SIZE(sqes); i++) {
		rtio_sqe_prep_nop(&sqes[i], (struct rtio_iodev *)&iodev_test_simple, NULL);
	}

	/* An oversized copy queues nothing and returns everything it took */
	zassert_equal(-ENOMEM, rtio_sqe_copy_in(r, sqes, SQE_POOL_SIZE + 1),
		      "Expected the oversized copy to be rejected");

	zassert_ok(rtio_sqe_copy_in_get_handles(r, sqes, handles, SQE_POOL_SIZE),
		   "Expected the rejected copy to have returned every entry");

	zassert_equal(-ENOMEM, rtio_sqe_copy_in(r, sqes, 1),
		      "Expected no entries left after filling the pool");

	/* rtio_sqe_drop_all() is not a syscall, so run the batch out instead */
	zassert_ok(rtio_submit(r, SQE_POOL_SIZE));

	for (size_t i = 0; i < SQE_POOL_SIZE; i++) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER),
			      "Expected every copied sqe to complete");
	}
}

#ifdef CONFIG_USERSPACE
RTIO_DEFINE(r_vrfy_reject, SQE_POOL_SIZE, CQE_POOL_SIZE);

#define VRFY_REJECT_STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)
static K_THREAD_STACK_DEFINE(vrfy_reject_stack, VRFY_REJECT_STACK_SIZE);
static struct k_thread vrfy_reject_thread;

static void vrfy_reject_entry(void *p1, void *p2, void *p3)
{
	struct rtio *r = p1;
	int not_an_iodev;
	struct rtio_sqe sqes[2];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	rtio_sqe_prep_nop(&sqes[0], (struct rtio_iodev *)&iodev_test_simple, &not_an_iodev);
	if (rtio_sqe_copy_in(r, sqes, 1) != 0) {
		return;
	}

	/* Only the second entry is bad, so the first is already in the pool when
	 * the verifier rejects the batch.
	 */
	rtio_sqe_prep_nop(&sqes[1], (struct rtio_iodev *)&not_an_iodev, NULL);

	ztest_set_fault_valid(true);
	(void)rtio_sqe_copy_in(r, sqes, ARRAY_SIZE(sqes));
	ztest_set_fault_valid(false);
}
#endif /* CONFIG_USERSPACE */

/**
 * @brief The syscall copy gives back a batch the verifier rejects
 *
 * A user thread queues one good submission and then copies in a batch whose
 * second entry names something that is not an iodev. The call must oops, give
 * back both entries it took and leave the earlier submission queued.
 */
ZTEST(rtio_api, test_rtio_copy_in_vrfy_reject)
{
#ifdef CONFIG_USERSPACE
	struct rtio *r = &r_vrfy_reject;
	struct rtio_sqe *sqes[SQE_POOL_SIZE - 1];
	struct rtio_cqe cqe;
	size_t queued_userdata = 0;
	k_tid_t tid;

	tid = k_thread_create(&vrfy_reject_thread, vrfy_reject_stack,
			      K_THREAD_STACK_SIZEOF(vrfy_reject_stack), vrfy_reject_entry, r, NULL,
			      NULL, K_PRIO_PREEMPT(0), K_USER, K_FOREVER);
	zassert_ok(k_mem_domain_add_thread(&rtio_domain, tid));
	rtio_access_grant(r, tid);
	k_object_access_grant(&iodev_test_simple, tid);
	k_thread_start(tid);
	zassert_ok(k_thread_join(tid, K_FOREVER));

	/* The rejected batch gave back both of its entries and the good one is
	 * still queued, so exactly one entry is missing from the pool.
	 */
	zassert_ok(rtio_sqe_acquire_array(r, ARRAY_SIZE(sqes), sqes),
		   "Expected the rejected batch to have returned its entries");
	zassert_is_null(rtio_sqe_acquire(r), "Expected the earlier submission to stay queued");

	for (size_t i = 0; i < ARRAY_SIZE(sqes); i++) {
		rtio_sqe_prep_nop(sqes[i], NULL, NULL);
	}

	zassert_ok(rtio_submit(r, SQE_POOL_SIZE));

	for (size_t i = 0; i < SQE_POOL_SIZE; i++) {
		zassert_equal(1, rtio_cqe_copy_out(r, &cqe, 1, K_FOREVER));
		if (cqe.userdata != NULL) {
			queued_userdata++;
		}
	}

	zassert_equal(1, queued_userdata, "Expected the earlier submission to complete");
#else
	ztest_test_skip();
#endif /* CONFIG_USERSPACE */
}

RTIO_DEFINE(r_cqe_callback, SQE_POOL_SIZE, CQE_POOL_SIZE);
RTIO_IODEV_TEST_DEFINE(iodev_test_cqe_callback);

static atomic_t cqe_callback_count;
static struct rtio *cqe_callback_rtio;
static void *cqe_callback_user_data;

static void test_cqe_callback(struct rtio *r, void *user_data)
{
	atomic_inc(&cqe_callback_count);
	zassert_equal_ptr(r, cqe_callback_rtio, "Expected callback on registered rtio");
	zassert_equal_ptr(user_data, cqe_callback_user_data,
			  "Expected registered CQE callback user_data");
}

/**
 * @brief Test completion queue event callbacks
 *
 * Ensures rtio_set_cqe_callback() is invoked once per produced CQE with the
 * registered user_data and can be disabled by passing NULL.
 */
static void test_rtio_cqe_callback_(struct rtio *r)
{
	int res;
	uintptr_t userdata[4] = {0, 1, 2, 3};
	uintptr_t cb_user_data = 0xdeadbeef;
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;

	rtio_iodev_test_init(&iodev_test_cqe_callback);

	atomic_set(&cqe_callback_count, 0);
	cqe_callback_rtio = r;
	cqe_callback_user_data = &cb_user_data;
	rtio_set_cqe_callback(r, test_cqe_callback, cqe_callback_user_data);

	ARRAY_FOR_EACH(userdata, i) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe);
		rtio_sqe_prep_nop(sqe, &iodev_test_cqe_callback, &userdata[i]);
	}

	res = rtio_submit(r, ARRAY_SIZE(userdata));
	zassert_ok(res);
	zassert_equal(atomic_get(&cqe_callback_count),
		      ARRAY_SIZE(userdata),
		      "Expected CQE callback once per completion");

	ARRAY_FOR_EACH(userdata, i) {
		cqe = rtio_cqe_consume(r);
		zassert_not_null(cqe);
		zassert_ok(cqe->result);
		rtio_cqe_release(r, cqe);
	}

	rtio_set_cqe_callback(r, NULL, NULL);

	ARRAY_FOR_EACH(userdata, i) {
		sqe = rtio_sqe_acquire(r);
		zassert_not_null(sqe);
		rtio_sqe_prep_nop(sqe, &iodev_test_cqe_callback, &userdata[i]);
	}

	res = rtio_submit(r, ARRAY_SIZE(userdata));
	zassert_ok(res);
	zassert_equal(atomic_get(&cqe_callback_count),
		      ARRAY_SIZE(userdata),
		      "Unexpected CQE callback");

	ARRAY_FOR_EACH(userdata, i) {
		cqe = rtio_cqe_consume(r);
		zassert_not_null(cqe);
		zassert_ok(cqe->result);
		rtio_cqe_release(r, cqe);
	}
}

ZTEST(rtio_api, test_rtio_cqe_callback)
{
	if (!IS_ENABLED(CONFIG_RTIO_CQE_CALLBACK)) {
		ztest_test_skip();
	}

	for (int i = 0; i < TEST_REPEATS; i++) {
		test_rtio_cqe_callback_(&r_cqe_callback);
	}
}

static void *rtio_api_setup(void)
{
#ifdef CONFIG_USERSPACE
	k_mem_domain_init(&rtio_domain, 0, NULL);
	k_mem_domain_add_partition(&rtio_domain, &rtio_partition);
#if Z_LIBC_PARTITION_EXISTS
	k_mem_domain_add_partition(&rtio_domain, &z_libc_partition);
#endif /* Z_LIBC_PARTITION_EXISTS */
#endif /* CONFIG_USERSPACE */

	return NULL;
}

static void rtio_api_before(void *a)
{
	ARG_UNUSED(a);

	STRUCT_SECTION_FOREACH(rtio, r)
	{
		struct rtio_cqe cqe;

		while (rtio_cqe_copy_out(r, &cqe, 1, K_MSEC(15))) {
		}
	}

	rtio_iodev_test_init(&iodev_test_simple);
	rtio_iodev_test_init(&iodev_test_syscall);
#ifdef CONFIG_USERSPACE
	k_mem_domain_add_thread(&rtio_domain, k_current_get());
	rtio_access_grant(&r_simple, k_current_get());
	rtio_access_grant(&r_syscall, k_current_get());
	rtio_access_grant(&r_copy_in_user, k_current_get());
	k_object_access_grant(&iodev_test_simple, k_current_get());
	k_object_access_grant(&iodev_test_syscall, k_current_get());
#endif
}

ZTEST_SUITE(rtio_api, NULL, rtio_api_setup, rtio_api_before, NULL, NULL);
