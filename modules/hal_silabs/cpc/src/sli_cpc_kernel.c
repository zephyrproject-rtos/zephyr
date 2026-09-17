/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Zephyr port of the CPC kernel abstraction (see port/silabs/src/sli_cpc_kernel.c).
 */

#include <zephyr/kernel.h>

#include "sl_status.h"
#include "sli_cpc_kernel.h"

BUILD_ASSERT(CONFIG_SILABS_CPC_THREAD_PRIORITY < CONFIG_NUM_PREEMPT_PRIORITIES,
	     "SILABS_CPC_THREAD_PRIORITY is not a preemptive priority");

sl_status_t sli_cpc_mutex_init(sli_cpc_mutex_t *mutex, const char *name)
{
	ARG_UNUSED(name);

	/* k_mutex is recursive and inherits the priority of the waiters */
	(void)k_mutex_init(mutex);

	return SL_STATUS_OK;
}

void sli_cpc_mutex_deinit(sli_cpc_mutex_t *mutex)
{
	ARG_UNUSED(mutex);
}

sl_status_t sli_cpc_mutex_lock(sli_cpc_mutex_t *mutex)
{
	if (k_mutex_lock(mutex, K_FOREVER) != 0) {
		return SL_STATUS_FAIL;
	}

	return SL_STATUS_OK;
}

sl_status_t sli_cpc_mutex_unlock(sli_cpc_mutex_t *mutex)
{
	if (k_mutex_unlock(mutex) != 0) {
		return SL_STATUS_FAIL;
	}

	return SL_STATUS_OK;
}

sl_status_t sli_cpc_sem_init(sli_cpc_sem_t *sem, uint32_t max_count, uint32_t initial_count)
{
	if (k_sem_init(sem, initial_count, max_count) != 0) {
		return SL_STATUS_INVALID_PARAMETER;
	}

	return SL_STATUS_OK;
}

void sli_cpc_sem_deinit(sli_cpc_sem_t *sem)
{
	ARG_UNUSED(sem);
}

sl_status_t sli_cpc_sem_give(sli_cpc_sem_t *sem)
{
	/* Giving a semaphore at its limit leaves the count unchanged */
	k_sem_give(sem);

	return SL_STATUS_OK;
}

sl_status_t sli_cpc_sem_take(sli_cpc_sem_t *sem)
{
	if (k_sem_take(sem, K_FOREVER) != 0) {
		return SL_STATUS_FAIL;
	}

	return SL_STATUS_OK;
}

static void sli_cpc_thread_entry(void *p1, void *p2, void *p3)
{
	sli_cpc_thread_fn_t fn = p1;

	ARG_UNUSED(p3);

	fn(p2);
}

sl_status_t sli_cpc_thread_create(sli_cpc_thread_t *thread, sli_cpc_thread_fn_t fn, void *arg,
				  const char *name)
{
	k_tid_t tid;

	tid = k_thread_create(&thread->thread, thread->stack, K_KERNEL_STACK_SIZEOF(thread->stack),
			      sli_cpc_thread_entry, (void *)fn, arg, NULL,
			      K_PRIO_PREEMPT(CONFIG_SILABS_CPC_THREAD_PRIORITY), 0, K_NO_WAIT);
	if (tid == NULL) {
		return SL_STATUS_ALLOCATION_FAILED;
	}
	(void)k_thread_name_set(tid, name);

	return SL_STATUS_OK;
}

void sli_cpc_thread_terminate(sli_cpc_thread_t *thread)
{
	k_thread_abort(&thread->thread);
}
