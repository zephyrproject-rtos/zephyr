/*
 * Copyright (c) 2026, Friedt Professional Engineering Services, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <zephyr/sys/sem.h>

/* the k_sem form of sys_sem; the futex form has its own in kernel/userspace/sem.c */
int sys_sem_take_interruptible(struct sys_sem *sem, k_timeout_t timeout)
{
	const k_timepoint_t end = z_sig_deadline(timeout);
	/* a take without a deadline has nothing to lose by restarting: it does, as on Linux */
	const bool restart = IS_ENABLED(CONFIG_SYS_SEM_TAKE_RESTART) ||
			     K_TIMEOUT_EQ(timeout, K_FOREVER);
	int ret;

	while (true) {
		unsigned long token;

		if (!z_sig_pend_begin(&token)) {
			ret = -EINTR;
		} else {
			ret = k_sem_take(&sem->kernel_sem, sys_timepoint_timeout(end));
			(void)z_sig_pend_end(token);
		}
		if ((ret == -EINTR) && z_sig_interrupted(token, restart, end)) {
			/* the handler ran here: wait again */
			continue;
		}
		break;
	}

	return ((ret == -EAGAIN) || (ret == -EBUSY)) ? -ETIMEDOUT : ret;
}
