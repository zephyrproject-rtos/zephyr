/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/call_offloader/call_offloader.h>

#define USER_WORKER_STACK_SZ 1024

CALL_OFFLOADER_ENGINE_DEFINE(user_eng, 1, USER_WORKER_STACK_SZ);

ZTEST_BMEM static k_tid_t runner;
ZTEST_BMEM static bool ran_in_user_mode;

static void record_runner(void *args)
{
	ARG_UNUSED(args);

	runner = k_current_get();
	ran_in_user_mode = k_is_user_context();
}

static int add_values(int a, int b)
{
	record_runner(NULL);

	return a + b;
}

CALL_OFFLOADER_WRAP(user_eng, int, add_values, (int) a, (int) b)
{
	return add_values(a, b);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	runner = NULL;
	ran_in_user_mode = false;
}

ZTEST_USER(call_offloader_userspace, test_user_dispatch_runs_inline)
{
	call_offloader_dispatch(&user_eng, record_runner, NULL);

	zassert_equal_ptr(runner, k_current_get(), "the user mode call did not run on the caller");
	zassert_true(ran_in_user_mode, "the user mode call did not run in user mode");
}

ZTEST_USER(call_offloader_userspace, test_user_wrapper_runs_inline)
{
	zassert_equal(call_offloader_add_values(2, 3), 5, "the wrapper returned the wrong value");
	zassert_equal_ptr(runner, k_current_get(), "the user wrapper did not run on the caller");
	zassert_true(ran_in_user_mode, "the user mode wrapper did not run in user mode");
}

ZTEST(call_offloader_userspace, test_supervisor_dispatch_is_offloaded)
{
	call_offloader_dispatch(&user_eng, record_runner, NULL);

	zassert_not_null(runner, "the supervisor call did not run");
	zassert_true(runner != k_current_get(), "the supervisor call ran on the caller");
	zassert_false(ran_in_user_mode, "the supervisor call ran in user mode");
}

ZTEST_SUITE(call_offloader_userspace, NULL, NULL, before, NULL, NULL);
