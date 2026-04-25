/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <threads.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/mutex.h>
#include <zephyr/sys/timeutil.h>

int mtx_init(mtx_t *mutex, int type)
{
	uint32_t opts;

	switch (type) {
	case mtx_plain:
	case mtx_timed:
		opts = K_MUTEX_NORMAL;
		break;
	case mtx_plain | mtx_recursive:
	case mtx_timed | mtx_recursive:
		opts = K_MUTEX_RECURSIVE;
		break;
	default:
		return thrd_error;
	}

	return (sys_mutex_init_ext(mutex, opts) == 0) ? thrd_success : thrd_error;
}

void mtx_destroy(mtx_t *mutex)
{
	(void)sys_mutex_destroy(mutex);
}

int mtx_lock(mtx_t *mutex)
{
	switch (sys_mutex_lock(mutex, K_FOREVER)) {
	case 0:
		return thrd_success;
	default:
		return thrd_error;
	}
}

int mtx_timedlock(mtx_t *restrict mutex, const struct timespec *restrict time_point)
{
	k_timepoint_t end = timespec_abs_rt_to_timepoint(time_point);

	switch (sys_mutex_lock(mutex, sys_timepoint_timeout(end))) {
	case 0:
		return thrd_success;
	case -EAGAIN:
		return thrd_timedout;
	default:
		return thrd_error;
	}
}

int mtx_trylock(mtx_t *mutex)
{
	switch (sys_mutex_lock(mutex, K_NO_WAIT)) {
	case 0:
		return thrd_success;
	case -EBUSY:
		return thrd_busy;
	default:
		return thrd_error;
	}
}

int mtx_unlock(mtx_t *mutex)
{
	switch (sys_mutex_unlock(mutex)) {
	case 0:
		return thrd_success;
	default:
		return thrd_error;
	}
}
