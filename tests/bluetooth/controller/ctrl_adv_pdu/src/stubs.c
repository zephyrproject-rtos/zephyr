/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/types.h>
#include <zephyr/ztest.h>

void bt_ctlr_assert_handle(char *file, uint32_t line)
{
	zassert_unreachable("Controller assert at %s:%u", file, line);
}

/* Counting semaphore without blocking, ULL and LLL execute in the same
 * thread in the test.
 */
int k_sem_init(struct k_sem *sem, unsigned int initial_count, unsigned int limit)
{
	sem->count = initial_count;
	sem->limit = limit;

	return 0;
}

int k_sem_take(struct k_sem *sem, k_timeout_t timeout)
{
	ARG_UNUSED(timeout);

	if (sem->count == 0U) {
		return -EAGAIN;
	}

	sem->count--;

	return 0;
}

void k_sem_give(struct k_sem *sem)
{
	if (sem->count < sem->limit) {
		sem->count++;
	}
}

void k_sem_reset(struct k_sem *sem)
{
	sem->count = 0U;
}
