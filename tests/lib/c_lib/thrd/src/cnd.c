/*
 * Copyright (c) 2023, Meta
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "thrd.h"

#include <stdint.h>
#include <threads.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/clock.h>
#include <zephyr/ztest.h>

#define WAIT_TIME_MS 200

static ZTEST_BMEM struct libc_cnd_fixture {
	/* shared between threads in tests */
	cnd_t cond;
	mtx_t mutex;

	/* de-duplicate local variables in test cases */
	int res1;
	int res2;
	thrd_t thrd1;
	thrd_t thrd2;
	bool do_timedwait;
	bool is_broadcast;
	struct timespec time_point;
	atomic_t workers_in_wait;
} _libc_cnd_fixture;

ZTEST_USER_F(libc_cnd, test_cnd_init_destroy)
{
	/* happy path tested in before() / after() */
}

static int test_cnd_thread_fn(void *arg)
{
	int res = thrd_success;
	struct timespec time_point;
	struct libc_cnd_fixture *const fixture = arg;

	zassert_equal(thrd_success, mtx_lock(&fixture->mutex));

	atomic_inc(&fixture->workers_in_wait);

	if (fixture->do_timedwait) {
		zassume_ok(sys_clock_gettime(SYS_CLOCK_REALTIME, &time_point));
		timespec_add_ms(&time_point, WAIT_TIME_MS);
		res = cnd_timedwait(&fixture->cond, &fixture->mutex, &time_point);
	} else {
		res = cnd_wait(&fixture->cond, &fixture->mutex);
	}

	zassert_equal(thrd_success, mtx_unlock(&fixture->mutex));

	return res;
}

static void tst_cnd_common(struct libc_cnd_fixture *fixture, bool th2, int exp1, int exp2)
{
	uint32_t n_workers = th2 ? 2 : 1;

	zassert_equal(thrd_success, thrd_create(&fixture->thrd1, test_cnd_thread_fn, fixture));
	if (th2) {
		zassert_equal(thrd_success,
			      thrd_create(&fixture->thrd2, test_cnd_thread_fn, fixture));
	}

	while (atomic_get(&fixture->workers_in_wait) < n_workers) {
		k_yield();
	}

	if (exp1 != thrd_timedout) {
		zassert_equal(thrd_success, mtx_lock(&fixture->mutex));
		if (fixture->is_broadcast) {
			zassert_equal(thrd_success, cnd_broadcast(&fixture->cond));
		} else {
			zassert_equal(thrd_success, cnd_signal(&fixture->cond));
		}
		zassert_equal(thrd_success, mtx_unlock(&fixture->mutex));
	}

	zassert_equal(thrd_success, thrd_join(fixture->thrd1, &fixture->res1));
	if (th2) {
		zassert_equal(thrd_success, thrd_join(fixture->thrd2, &fixture->res2));
	}

	zassert_equal(exp1, fixture->res1, "%d not equal to %d", fixture->res1, exp1);
	if (th2) {
		zassert_equal(exp2, fixture->res2, "%d not equal to %d", fixture->res2, exp2);
	}
}

ZTEST_USER_F(libc_cnd, test_cnd_signal_wait)
{
	tst_cnd_common(fixture, false, thrd_success, DONT_CARE);
}

ZTEST_USER_F(libc_cnd, test_cnd_signal_timedwait)
{
	fixture->do_timedwait = true;
	tst_cnd_common(fixture, false, thrd_success, DONT_CARE);
}

ZTEST_USER_F(libc_cnd, test_cnd_timedwait_timeout)
{
	fixture->do_timedwait = true;
	tst_cnd_common(fixture, false, thrd_timedout, DONT_CARE);
}

ZTEST_USER_F(libc_cnd, test_cnd_broadcast_wait)
{
	fixture->is_broadcast = true;
	tst_cnd_common(fixture, true, thrd_success, thrd_success);
}

static void *setup(void)
{
	return &_libc_cnd_fixture;
}

static void before(void *arg)
{
	struct libc_cnd_fixture *const fixture = arg;

	ztest_simple_1cpu_before(arg);

	*fixture = (struct libc_cnd_fixture){
		.res1 = FORTY_TWO,
		.res2 = SEVENTY_THREE,
	};

	zassert_equal(thrd_success, mtx_init(&fixture->mutex, mtx_plain));
	zassert_equal(thrd_success, cnd_init(&fixture->cond));
}

static void after(void *arg)
{
	struct libc_cnd_fixture *const fixture = arg;

	cnd_destroy(&fixture->cond);
	mtx_destroy(&fixture->mutex);

	ztest_simple_1cpu_after(arg);
}
ZTEST_SUITE(libc_cnd, NULL, setup, before, after, NULL);
