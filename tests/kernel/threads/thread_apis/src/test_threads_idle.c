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
