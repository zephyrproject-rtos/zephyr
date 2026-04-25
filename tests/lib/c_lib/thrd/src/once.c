/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "thrd.h"

#include <stdbool.h>
#include <stdint.h>
#include <threads.h>
#include <time.h>

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

static ZTEST_BMEM size_t number_of_calls;
static ZTEST_BMEM bool once_started;
static ZTEST_DMEM once_flag flag = ONCE_FLAG_INIT;

static void once_func(void)
{
	number_of_calls++;
}

static void once_slow(void)
{
	once_started = true;
	thrd_sleep(&(struct timespec){.tv_nsec = 20 * NSEC_PER_MSEC}, NULL);
	number_of_calls++;
}

static int once_thread(void *arg)
{
	call_once(&flag, arg);

	return 0;
}

static void call_once_single(void)
{
	zassert_equal(number_of_calls, 0);

	call_once(&flag, once_func);
	call_once(&flag, once_func);
	call_once(&flag, once_func);

	zassert_equal(number_of_calls, 1);
}

static void call_once_contended(void)
{
	thrd_t th;

	flag = (once_flag)ONCE_FLAG_INIT;
	number_of_calls = 0;
	once_started = false;

	zassert_equal(thrd_success, thrd_create(&th, once_thread, once_slow));
	while (!once_started) {
		thrd_sleep(&(struct timespec){.tv_nsec = NSEC_PER_MSEC}, NULL);
	}

	/* must block until the initializer in th completes */
	call_once(&flag, once_slow);
	zassert_equal(number_of_calls, 1, "returned before init routine completed");

	zassert_equal(thrd_success, thrd_join(th, NULL));
	zassert_equal(number_of_calls, 1);
}

ZTEST_USER(libc_once, test_call_once)
{
	call_once_single();
	call_once_contended();
}

ZTEST_SUITE(libc_once, NULL, NULL, NULL, NULL, NULL);
