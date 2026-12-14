/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * k_float_enable() must only change the floating point option bits of a
 * thread. A user thread passing other option bits, such as K_ESSENTIAL, must
 * not change how the kernel treats that thread: it must still exit normally.
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/fatal.h>

#define STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)

static ZTEST_BMEM volatile bool fatal_error_signaled;
static ZTEST_BMEM volatile unsigned int fatal_error_reason;

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	fatal_error_reason = reason;
	fatal_error_signaled = true;
}

static void user_thread_entry(void *p1, void *p2, void *p3)
{
	int ret;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ret = k_float_enable(k_current_get(), K_ESSENTIAL);
	zassert_equal(ret, -EINVAL, "Passing K_ESSENTIAL returned %d\n", ret);
}

ZTEST(x86_ia32_fpu_sharing, test_float_enable_ignores_non_fp_options)
{
	static struct k_thread user_thread;

	static K_THREAD_STACK_DEFINE(user_thread_stack, STACK_SIZE);

	int ret;

	fatal_error_signaled = false;
	fatal_error_reason = 0U;

	k_thread_create(&user_thread, user_thread_stack, STACK_SIZE, user_thread_entry, NULL, NULL,
			NULL, K_PRIO_PREEMPT(1), K_INHERIT_PERMS | K_USER, K_NO_WAIT);

	ret = k_thread_join(&user_thread, K_MSEC(1000));
	zassert_equal(ret, 0, "user thread did not exit: %d", ret);

	zassert_false(fatal_error_signaled, "user thread exit raised fatal error, reason %u",
		      fatal_error_reason);
	zassert_equal(user_thread.base.user_options & K_ESSENTIAL, 0U,
		      "k_float_enable() set K_ESSENTIAL");
}

ZTEST_SUITE(x86_ia32_fpu_sharing, NULL, NULL, NULL, NULL, NULL);
