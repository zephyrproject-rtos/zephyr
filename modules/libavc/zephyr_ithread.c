/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Replacement for libavc's common/ithread.c on top of the Zephyr kernel, so that
 * the library doesn't need the POSIX API. libavc keeps these objects in memory
 * that the caller provides, after asking for their size.
 *
 * libavc only creates threads when it is told to use more than one core. The
 * module builds it for one core, so creating a thread always fails.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "ih264_typedefs.h"
#include "ithread.h"

UWORD32 ithread_get_handle_size(void)
{
	return sizeof(void *);
}

WORD32 ithread_create(void *thread_handle, void *attribute, void *strt, void *argument)
{
	ARG_UNUSED(thread_handle);
	ARG_UNUSED(attribute);
	ARG_UNUSED(strt);
	ARG_UNUSED(argument);

	return -1;
}

WORD32 ithread_join(void *thread_handle, void **val_ptr)
{
	ARG_UNUSED(thread_handle);
	ARG_UNUSED(val_ptr);

	return -1;
}

void ithread_set_name(CHAR *pc_thread_name)
{
	ARG_UNUSED(pc_thread_name);
}

WORD32 ithread_set_affinity(WORD32 core_id)
{
	ARG_UNUSED(core_id);

	/* Same as common/ithread.c without affinity support */
	return 1;
}

void ithread_yield(void)
{
	k_yield();
}

void ithread_sleep(UWORD32 u4_time)
{
	k_sleep(K_SECONDS(u4_time));
}

void ithread_msleep(UWORD32 u4_time_ms)
{
	k_msleep(u4_time_ms);
}

void ithread_usleep(UWORD32 u4_time_us)
{
	k_usleep(u4_time_us);
}

/*
 * With the object core framework, the kernel links every object it initializes
 * into a list, so the objects must be unlinked before libavc gives their memory
 * back to the caller.
 */

UWORD32 ithread_get_mutex_lock_size(void)
{
	return sizeof(struct k_mutex);
}

WORD32 ithread_get_mutex_struct_size(void)
{
	return sizeof(struct k_mutex);
}

WORD32 ithread_mutex_init(void *mutex)
{
	__ASSERT_NO_MSG(IS_ALIGNED(mutex, sizeof(void *)));

	return k_mutex_init(mutex);
}

WORD32 ithread_mutex_destroy(void *mutex)
{
#ifdef CONFIG_OBJ_CORE_MUTEX
	k_obj_core_unlink(K_OBJ_CORE((struct k_mutex *)mutex));
#else
	ARG_UNUSED(mutex);
#endif

	return 0;
}

WORD32 ithread_mutex_lock(void *mutex)
{
	return k_mutex_lock(mutex, K_FOREVER);
}

WORD32 ithread_mutex_unlock(void *mutex)
{
	return k_mutex_unlock(mutex);
}

UWORD32 ithread_get_sem_struct_size(void)
{
	return sizeof(struct k_sem);
}

WORD32 ithread_sem_init(void *sem, WORD32 pshared, UWORD32 value)
{
	ARG_UNUSED(pshared);
	__ASSERT_NO_MSG(IS_ALIGNED(sem, sizeof(void *)));

	return k_sem_init(sem, value, K_SEM_MAX_LIMIT);
}

WORD32 ithread_sem_post(void *sem)
{
	k_sem_give(sem);

	return 0;
}

WORD32 ithread_sem_wait(void *sem)
{
	return k_sem_take(sem, K_FOREVER);
}

WORD32 ithread_sem_destroy(void *sem)
{
#ifdef CONFIG_OBJ_CORE_SEM
	k_obj_core_unlink(K_OBJ_CORE((struct k_sem *)sem));
#else
	ARG_UNUSED(sem);
#endif

	return 0;
}

WORD32 ithread_get_cond_struct_size(void)
{
	return sizeof(struct k_condvar);
}

UWORD32 ithread_get_cond_size(void)
{
	return sizeof(struct k_condvar);
}

WORD32 ithread_cond_init(void *cond)
{
	__ASSERT_NO_MSG(IS_ALIGNED(cond, sizeof(void *)));

	return k_condvar_init(cond);
}

WORD32 ithread_cond_destroy(void *cond)
{
#ifdef CONFIG_OBJ_CORE_CONDVAR
	k_obj_core_unlink(K_OBJ_CORE((struct k_condvar *)cond));
#else
	ARG_UNUSED(cond);
#endif

	return 0;
}

WORD32 ithread_cond_wait(void *cond, void *mutex)
{
	return k_condvar_wait(cond, mutex, K_FOREVER);
}

WORD32 ithread_cond_signal(void *cond)
{
	return k_condvar_signal(cond);
}

WORD32 ithread_cond_broadcast(void *cond)
{
	(void)k_condvar_broadcast(cond);

	return 0;
}
