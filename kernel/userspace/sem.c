/*
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/sem.h>
#include <zephyr/internal/syscall_handler.h>

#define SYS_SEM_MINIMUM      0
#define SYS_SEM_CONTENDED    (SYS_SEM_MINIMUM - 1)

static inline atomic_t bounded_dec(atomic_t *val, atomic_t minimum)
{
	atomic_t old_value, new_value;

	do {
		old_value = atomic_get(val);
		if (old_value < minimum) {
			break;
		}

		new_value = old_value - 1;
	} while (atomic_cas(val, old_value, new_value) == 0);

	return old_value;
}

static inline atomic_t bounded_inc(atomic_t *val, atomic_t minimum,
				   atomic_t maximum)
{
	atomic_t old_value, new_value;

	do {
		old_value = atomic_get(val);
		if (old_value >= maximum) {
			break;
		}

		new_value = ((old_value < minimum) ? minimum : old_value) + 1;
	} while (atomic_cas(val, old_value, new_value) == 0U);

	return old_value;
}

int sys_sem_init(struct sys_sem *sem, unsigned int initial_count,
		 unsigned int limit)
{
	if ((sem == NULL) || (limit == SYS_SEM_MINIMUM) ||
	    (initial_count > limit) || (limit > INT_MAX)) {
		return -EINVAL;
	}

	(void)atomic_set(&sem->futex.val, initial_count);
	sem->limit = limit;
	(void)atomic_clear(&sem->futex.waiters);

	return 0;
}

int sys_sem_give(struct sys_sem *sem)
{
	int ret = 0;
	atomic_t old_value;

	old_value = bounded_inc(&sem->futex.val,
				SYS_SEM_MINIMUM, sem->limit);
	if (old_value < 0) {
		ret = k_futex_wake(&sem->futex, true);

		if (ret > 0) {
			return 0;
		}
	} else if (old_value >= sem->limit) {
		return -EAGAIN;
	} else {
		;
	}
	return ret;
}

int sys_sem_take(struct sys_sem *sem, k_timeout_t timeout)
{
	k_timepoint_t end;
	int ret;

	if (bounded_dec(&sem->futex.val, SYS_SEM_MINIMUM) > 0) {
		return 0;
	}

	end = sys_timepoint_calc(timeout);

	do {
		ret = k_futex_wait(&sem->futex, SYS_SEM_CONTENDED, timeout);
		if ((ret != 0) && (ret != -EAGAIN)) {
			return ret;
		}
		if (bounded_dec(&sem->futex.val, SYS_SEM_MINIMUM) > 0) {
			return 0;
		}
		timeout = sys_timepoint_timeout(end);
	} while (!K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	return -ETIMEDOUT;
}

#ifdef CONFIG_SIGNAL
int sys_sem_take_interruptible(struct sys_sem *sem, k_timeout_t timeout)
{
	const k_timepoint_t end = sys_timepoint_calc(timeout);
	int ret = 0;
	atomic_t old_value;

	do {
		old_value = bounded_dec(&sem->futex.val, SYS_SEM_MINIMUM);
		if (old_value > 0) {
			return 0;
		}

		/*
		 * a take without a deadline has nothing to lose by restarting: it does, as on Linux
		 */
		ret = k_futex_wait_interruptible(&sem->futex, SYS_SEM_CONTENDED,
						 sys_timepoint_timeout(end),
						 IS_ENABLED(CONFIG_SYS_SEM_TAKE_RESTART) ||
							 K_TIMEOUT_EQ(timeout, K_FOREVER));
	} while ((ret == 0) || (ret == -EAGAIN));

	return ret;
}
#endif /* CONFIG_SIGNAL */

unsigned int sys_sem_count_get(struct sys_sem *sem)
{
	int value = atomic_get(&sem->futex.val);

	return (value > SYS_SEM_MINIMUM) ? value : SYS_SEM_MINIMUM;
}

bool sys_sem_has_waiters(struct sys_sem *sem)
{
	return atomic_get(&sem->futex.waiters) > 0;
}
