/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <threads.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/condvar.h>

int cnd_broadcast(cnd_t *cond)
{
	return (sys_condvar_broadcast(cond) == 0) ? thrd_success : thrd_error;
}

void cnd_destroy(cnd_t *cond)
{
	(void)sys_condvar_destroy(cond);
}

int cnd_init(cnd_t *cond)
{
	return (sys_condvar_init_ext(cond, SYS_CLOCK_REALTIME) == 0) ? thrd_success : thrd_error;
}

int cnd_signal(cnd_t *cond)
{
	return (sys_condvar_signal(cond) == 0) ? thrd_success : thrd_error;
}

int cnd_timedwait(cnd_t *restrict cond, mtx_t *restrict mtx, const struct timespec *restrict ts)
{
	switch (sys_condvar_timedwait(cond, mtx, ts)) {
	case 0:
		return thrd_success;
	case -ETIMEDOUT:
		return thrd_timedout;
	default:
		return thrd_error;
	}
}

int cnd_wait(cnd_t *cond, mtx_t *mtx)
{
	switch (sys_condvar_wait(cond, mtx, K_FOREVER)) {
	case 0:
		return thrd_success;
	default:
		return thrd_error;
	}
}
