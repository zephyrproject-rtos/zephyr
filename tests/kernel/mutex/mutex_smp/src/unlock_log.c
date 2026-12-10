/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief k_mutex_unlock() with deferred debug logging on SMP
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log_ctrl.h>

#ifdef CONFIG_LOG_MODE_DEFERRED

static K_MUTEX_DEFINE(log_mutex);

/**
 * @brief Verify unlocking can wake the logging thread
 *
 * With a trigger threshold of 2, the second message queued on an empty log
 * buffer wakes the logging thread, which takes the scheduler's spinlock. In
 * k_mutex_unlock() the second message is the one reporting the new owner, so
 * it must not be logged with that spinlock held.
 */
ZTEST(mutex_smp, test_unlock_wakes_log_thread)
{
	zassert_ok(k_mutex_lock(&log_mutex, K_NO_WAIT));

	/* Let the logging thread drain the buffer and go back to sleep */
	while (log_data_pending()) {
		k_msleep(10);
	}
	k_msleep(10);

	zassert_ok(k_mutex_unlock(&log_mutex));
}

#endif /* CONFIG_LOG_MODE_DEFERRED */
