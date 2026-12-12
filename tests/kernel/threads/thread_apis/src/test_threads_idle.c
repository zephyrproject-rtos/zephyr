/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>

/* internal kernel APIs */
#include <kernel_internal.h>
#include <ksched.h>
#include <kthread.h>

#include "tests_thread_apis.h"

static struct k_thread idle_test_thread;
static K_THREAD_STACK_DEFINE(idle_test_stack, STACK_SIZE);

static void idle_test_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
}

/*
 * A static thread defined with K_IDLE_THREAD. It is never started so that it
 * can be inspected without running.
 */
K_THREAD_DEFINE(idle_static_thread, STACK_SIZE, idle_test_entry, NULL, NULL, NULL,
		K_PRIO_PREEMPT(1), K_IDLE_THREAD, SYS_FOREVER_MS);

/**
 * @brief Verify that z_is_idle_thread_object() identifies idle threads.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * The kernel marks the idle thread of every CPU with K_IDLE_THREAD when it
 * creates it at boot. No other thread may carry the mark.
 *
 * Test steps:
 * - Query every CPU's idle thread.
 * - Query the current thread and the main thread.
 *
 * Expected result:
 * - The idle threads are reported as idle.
 * - The current thread and the main thread are not.
 *
 * @see z_is_idle_thread_object()
 */
ZTEST(threads_lifecycle, test_thread_is_idle_thread)
{
	for (unsigned int i = 0; i < arch_num_cpus(); i++) {
		if (_kernel.cpus[i].idle_thread == NULL) {
			continue;
		}
		zassert_true(z_is_idle_thread_object(&z_idle_threads[i]),
			     "idle thread of CPU %u not reported as idle", i);
	}

	zassert_false(z_is_idle_thread_object(k_current_get()),
		      "current thread reported as idle");
	zassert_false(z_is_idle_thread_object(&z_main_thread),
		      "main thread reported as idle");
}

/**
 * @brief Verify that k_thread_create() masks out K_IDLE_THREAD.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * Idle threads are only created by the kernel at boot, so a supervisor thread
 * passing K_IDLE_THREAD must not end up with an idle thread.
 *
 * Test steps:
 * - Create a supervisor thread with K_IDLE_THREAD set, without starting it.
 * - Query the new thread.
 *
 * Expected result:
 * - The new thread is not reported as an idle thread.
 *
 * @see k_thread_create()
 * @see z_is_idle_thread_object()
 */
ZTEST(threads_lifecycle, test_thread_create_masks_idle)
{
	k_tid_t tid = k_thread_create(&idle_test_thread, idle_test_stack, STACK_SIZE,
				      idle_test_entry, NULL, NULL, NULL,
				      K_PRIO_PREEMPT(1), K_IDLE_THREAD, K_FOREVER);

	zassert_false(z_is_idle_thread_object(tid),
		      "k_thread_create() created an idle thread");

	k_thread_abort(tid);
}

/**
 * @brief Verify that K_THREAD_DEFINE() masks out K_IDLE_THREAD.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * The static thread definition macros must drop K_IDLE_THREAD the same way
 * k_thread_create() does.
 *
 * Test steps:
 * - Query a static thread defined with K_IDLE_THREAD.
 *
 * Expected result:
 * - The static thread is not reported as an idle thread.
 *
 * @see K_THREAD_DEFINE
 * @see z_is_idle_thread_object()
 */
ZTEST(threads_lifecycle, test_thread_define_masks_idle)
{
	zassert_false(z_is_idle_thread_object(idle_static_thread),
		      "K_THREAD_DEFINE() created an idle thread");
}
