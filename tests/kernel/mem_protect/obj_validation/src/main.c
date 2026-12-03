/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/ztest.h>
#include <kernel_internal.h>
#include <wait_q.h>

#define SEM_ARRAY_SIZE	16
#define HELPER_STACK_SIZE	(1024 + CONFIG_TEST_EXTRA_STACK_SIZE)
#define HELPER_TIMEOUT	K_SECONDS(5)

/* Show that extern declarations don't interfere with detecting kernel
 * objects, this was at one point a problem.
 */
extern struct k_sem sem1;

static struct k_sem semarray[SEM_ARRAY_SIZE];
static struct k_sem *dyn_sem[SEM_ARRAY_SIZE];

static struct k_mutex *test_dyn_mutex;

K_THREAD_STACK_DEFINE(mutex_user_stack, HELPER_STACK_SIZE);
static struct k_thread mutex_user_thread;
K_SEM_DEFINE(mutex_released_sem, 0, 1);
K_SEM_DEFINE(mutex_resume_sem, 0, 1);
K_MUTEX_DEFINE(other_mutex);
ZTEST_BMEM static struct k_mutex *user_dyn_mutex;
ZTEST_BMEM static int user_mutex_ret[5];

K_THREAD_STACK_DEFINE(msgq_user_stack, HELPER_STACK_SIZE);
static struct k_thread msgq_user_thread;
K_KERNEL_STACK_DEFINE(msgq_waiter_stack, HELPER_STACK_SIZE);
static struct k_thread msgq_waiter_thread;
static int waiter_ret;
static uint32_t waiter_data;

K_SEM_DEFINE(sem1, 0, 1);
static struct k_sem sem2;
static char bad_sem[sizeof(struct k_sem)];
static struct k_sem sem3;

static int test_object(struct k_sem *sem, int retval)
{
	int ret;

	if (retval) {
		/* Expected to fail; bypass k_object_validation_check() so we don't
		 * fill the logs with spam
		 */
		ret = k_object_validate(k_object_find(sem), K_OBJ_SEM, 0);
	} else {
		ret = k_object_validation_check(k_object_find(sem), sem,
					    K_OBJ_SEM, 0);
	}

	if (ret != retval) {
		TC_PRINT("FAIL check of %p is not %d, got %d instead\n", sem,
			 retval, ret);
		return 1;
	}
	return 0;
}

void object_permission_checks(struct k_sem *sem, bool skip_init)
{
	/* Should fail because we don't have perms on this object */
	zassert_false(test_object(sem, -EPERM),
		      "object should not have had permission granted");

	k_object_access_grant(sem, k_current_get());

	if (!skip_init) {
		/* Should fail, not initialized and we have no permissions */
		zassert_false(test_object(sem, -EINVAL),
			      "object should not have been initialized");
		k_sem_init(sem, 0, 1);
	}

	/* This should succeed now */
	zassert_false(test_object(sem, 0),
		      "object should have had sufficient permissions");
}

/**
 * @brief Verify that kernel object validation reports address, permission,
 *        type and init state.
 *
 * @ingroup kernel_memprotect_tests
 *
 * @details
 * Every system call that takes a kernel object has to answer three questions
 * about it before trusting it: is this address a kernel object at all, does
 * the calling thread have access to it, and is it initialized and of the
 * expected type. Each answer has its own error code, so the test drives an
 * address through every state in turn -- unknown to the table, known but not
 * granted, granted but uninitialized, and fully usable -- and checks the code
 * that comes back. Dynamically allocated objects are put through the same
 * sequence and then freed, which also covers an object leaving the table.
 *
 * Test steps:
 * - Validate a stack variable, a bad address and a wild pointer, none of
 *   which are in the object table.
 * - Validate static objects with and without permission granted, before and
 *   after initialization.
 * - Allocate objects at run time, granting an extra reference so they survive
 *   revocation, and validate them through the same states.
 * - Free each dynamic object and validate it once more.
 *
 * Expected result:
 * - Addresses outside the table report -EBADF, objects without permission or
 *   not yet initialized report -EINVAL, usable objects validate successfully,
 *   and a freed object goes back to reporting -EBADF.
 *
 * @see k_object_alloc()
 * @see k_object_access_grant()
 * @see k_object_free()
 */
ZTEST(object_validation, test_kobj_validate_states)
{
	struct k_sem stack_sem = {};

	/* None of these should be even in the table */
	zassert_false(test_object(&stack_sem, -EBADF));
	zassert_false(test_object((struct k_sem *)&bad_sem, -EBADF));
	zassert_false(test_object((struct k_sem *)0xFFFFFFFF, -EBADF));
	object_permission_checks(&sem3, false);
	object_permission_checks(&sem1, true);
	object_permission_checks(&sem2, false);

	for (int i = 0; i < SEM_ARRAY_SIZE; i++) {
		object_permission_checks(&semarray[i], false);
		dyn_sem[i] = k_object_alloc(K_OBJ_SEM);
		zassert_not_null(dyn_sem[i], "couldn't allocate semaphore");
		/* Give an extra reference to another thread so the object
		 * doesn't disappear if we revoke our own
		 */
		k_object_access_grant(dyn_sem[i], &z_main_thread);
	}

	/* dynamic object table well-populated with semaphores at this point */
	for (int i = 0; i < SEM_ARRAY_SIZE; i++) {
		/* Should have permission granted but be uninitialized */
		zassert_false(test_object(dyn_sem[i], -EINVAL));
		k_object_access_revoke(dyn_sem[i], k_current_get());
		object_permission_checks(dyn_sem[i], false);
		k_object_free(dyn_sem[i]);
		zassert_false(test_object(dyn_sem[i], -EBADF));
	}
}

/**
 * @brief Verify that allocating an object grants the caller permission on it.
 *
 * @ingroup kernel_memprotect_tests
 *
 * @details
 * A thread that allocates a kernel object must be able to use it straight
 * away, without a separate grant: the allocation implicitly gives the
 * requesting thread permission. The object also has to come out of that
 * thread's own resource pool, so its address is checked against the pool
 * bounds, and it is then used through an ordinary API call, which would fail
 * the permission check if the implicit grant were missing.
 *
 * Test steps:
 * - Allocate a semaphore object with k_object_alloc().
 * - Check its address lies within the calling thread's resource pool.
 * - Call k_sem_init() on it from the same thread.
 *
 * Expected result:
 * - The allocation succeeds, the object lies in the thread's pool, and the
 *   thread can initialize it without being granted access explicitly.
 *
 * @see k_object_alloc()
 * @see k_sem_init()
 */
ZTEST(object_validation, test_kobj_assign_perms_on_alloc_obj)
{
	static struct k_sem *test_dyn_sem;
	struct k_thread *thread = _current;

	uintptr_t start_addr, end_addr;
	size_t size_heap = K_HEAP_MEM_POOL_SIZE;

	/* dynamically allocate kernel object semaphore */
	test_dyn_sem = k_object_alloc(K_OBJ_SEM);
	zassert_not_null(test_dyn_sem, "Cannot allocate sem k_object");

	start_addr = *((uintptr_t *)(void *)thread->resource_pool);
	end_addr = start_addr + size_heap;

	/* check semaphore initialized within thread's mem pool address space */
	zassert_true(((uintptr_t)test_dyn_sem > start_addr) &&
				 ((uintptr_t)test_dyn_sem < end_addr),
				 "semaphore object not in bound of thread's memory pool");

	/* try to init that object, thread should have permissions implicitly */
	k_sem_init(test_dyn_sem, 1, 1);
}

/**
 * @brief Verify that a kernel object is freed once nothing references it.
 *
 * @ingroup kernel_memprotect_tests
 *
 * @details
 * For a dynamically allocated object the set of threads holding permission on
 * it doubles as its reference count, so revoking the last permission has to
 * release the memory rather than leak it. The object is looked up again
 * afterwards, and its disappearance from the object table is what shows the
 * release happened.
 *
 * Test steps:
 * - Allocate a mutex object with k_object_alloc().
 * - Revoke the allocating thread's access, leaving no thread with permission.
 * - Look the object up and validate it.
 *
 * Expected result:
 * - The object is no longer in the table, reported as -EBADF, so its memory
 *   was released.
 *
 * @see k_object_alloc()
 * @see k_object_access_revoke()
 */
ZTEST(object_validation, test_kobj_freed_when_unreferenced)
{
	int ret;

	/* dynamically allocate kernel object mutex */
	test_dyn_mutex = k_object_alloc(K_OBJ_MUTEX);
	zassert_not_null(test_dyn_mutex,
					 "Can not allocate dynamic kernel object");

	struct k_thread *thread = _current;

	/* revoke access from the current thread */
	k_object_access_revoke(test_dyn_mutex, thread);

	/* check object was released, when no threads have access to it */
	ret = k_object_validate(k_object_find(test_dyn_mutex), K_OBJ_MUTEX, 0);
	zassert_true(ret == -EBADF, "Dynamic kernel object not released");
}

/**
 * @brief Verify that releasing an uninitialized message queue or stack
 *        does not free memory it does not own.
 *
 * @ingroup kernel_memprotect_tests
 *
 * @details
 * k_object_alloc() does not zero the object, so an allocated but never
 * initialized k_msgq or k_stack holds whatever the heap chunk held before.
 * When such an object loses its last reference, its cleanup must not take
 * those stale contents for a buffer allocated by k_msgq_alloc_init() or
 * k_stack_alloc_init() and free it.
 *
 * Test steps:
 * - Allocate a buffer and a message queue (then a stack) object.
 * - Make the never initialized object look like it owns the buffer, as
 *   stale heap contents could.
 * - Revoke the allocating thread's access, releasing the object.
 * - Free the buffer.
 *
 * Expected result:
 * - The object is released, and freeing the buffer is not a double free.
 *
 * @see k_object_alloc()
 * @see k_object_access_revoke()
 */
ZTEST(object_validation, test_kobj_release_uninitialized)
{
	struct k_msgq *msgq;
	struct k_stack *stack;
	void *buf;

	buf = k_malloc(16);
	zassert_not_null(buf, "Can not allocate buffer");
	msgq = k_object_alloc(K_OBJ_MSGQ);
	zassert_not_null(msgq, "Can not allocate dynamic kernel object");

	(void)memset(msgq, 0, sizeof(*msgq));
	msgq->buffer_start = buf;
	msgq->flags = K_MSGQ_FLAG_ALLOC;
	k_object_access_revoke(msgq, _current);
	zassert_equal(k_object_validate(k_object_find(msgq), K_OBJ_MSGQ, 0), -EBADF,
		      "Dynamic kernel object not released");
	k_free(buf);

	buf = k_malloc(16);
	zassert_not_null(buf, "Can not allocate buffer");
	stack = k_object_alloc(K_OBJ_STACK);
	zassert_not_null(stack, "Can not allocate dynamic kernel object");

	(void)memset(stack, 0, sizeof(*stack));
	stack->base = buf;
	stack->flags = K_STACK_FLAG_ALLOC;
	k_object_access_revoke(stack, _current);
	zassert_equal(k_object_validate(k_object_find(stack), K_OBJ_STACK, 0), -EBADF,
		      "Dynamic kernel object not released");
	k_free(buf);
}

static void locked_mutex_user_entry(void *p1, void *p2, void *p3)
{
	struct k_mutex *mutex;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	mutex = k_object_alloc(K_OBJ_MUTEX);
	user_dyn_mutex = mutex;
	if (mutex == NULL) {
		k_sem_give(&mutex_released_sem);
		return;
	}

	user_mutex_ret[0] = k_mutex_init(mutex);
	user_mutex_ret[1] = k_mutex_lock(mutex, K_NO_WAIT);
	k_object_release(mutex);
	k_sem_give(&mutex_released_sem);

	/* Go on only once the supervisor has checked the mutex is still
	 * allocated and granted access to it again.
	 */
	if (k_sem_take(&mutex_resume_sem, HELPER_TIMEOUT) != 0) {
		return;
	}

	user_mutex_ret[2] = k_mutex_lock(&other_mutex, K_NO_WAIT);
	user_mutex_ret[3] = k_mutex_unlock(&other_mutex);
	user_mutex_ret[4] = k_mutex_unlock(mutex);
	k_object_release(mutex);
}

/**
 * @brief Verify that releasing the last permission on a locked dynamic mutex
 *        does not free it.
 *
 * @ingroup kernel_memprotect_tests
 *
 * @details
 * A locked mutex is referenced by its owner: with priority inheritance it is
 * linked into the owner's list of held mutexes. Dropping the last permission
 * on a dynamically allocated mutex while it is locked must therefore keep it
 * allocated, and the owner must still be able to lock and unlock other
 * mutexes afterwards. Once unlocked, releasing it frees it as usual.
 *
 * Test steps:
 * - From a user thread, allocate, initialize and lock a mutex, then release
 *   the thread's permission on it, the only one.
 * - From the supervisor, look the mutex up.
 * - Grant the user thread access again; let it lock and unlock a second
 *   mutex, then unlock and release the first one.
 * - Look the first mutex up again.
 *
 * Expected result:
 * - The locked mutex stays in the object table, owned by the user thread,
 *   the second mutex locks and unlocks, and the first mutex is freed once it
 *   is unlocked and released.
 *
 * @see k_object_alloc()
 * @see k_object_release()
 */
ZTEST(object_validation, test_kobj_locked_mutex_kept)
{
	struct k_mutex *mutex;

	k_thread_create(&mutex_user_thread, mutex_user_stack, HELPER_STACK_SIZE,
			locked_mutex_user_entry, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), K_USER, K_FOREVER);
	k_thread_system_pool_assign(&mutex_user_thread);
	k_thread_access_grant(&mutex_user_thread, &mutex_released_sem,
			      &mutex_resume_sem, &other_mutex);
	k_thread_start(&mutex_user_thread);

	zassert_equal(k_sem_take(&mutex_released_sem, HELPER_TIMEOUT), 0,
		      "user thread did not release the mutex");
	mutex = user_dyn_mutex;
	zassert_not_null(mutex, "Can not allocate dynamic kernel object");
	zassert_equal(user_mutex_ret[0], 0, "k_mutex_init() failed");
	zassert_equal(user_mutex_ret[1], 0, "k_mutex_lock() failed");

	zassert_not_null(k_object_find(mutex), "Locked mutex was freed");
	zassert_equal_ptr(mutex->owner, &mutex_user_thread,
			  "Locked mutex lost its owner");

	k_object_access_grant(mutex, &mutex_user_thread);
	k_sem_give(&mutex_resume_sem);
	zassert_equal(k_thread_join(&mutex_user_thread, HELPER_TIMEOUT), 0,
		      "user thread did not finish");

	zassert_equal(user_mutex_ret[2], 0, "locking the second mutex failed");
	zassert_equal(user_mutex_ret[3], 0, "unlocking the second mutex failed");
	zassert_equal(user_mutex_ret[4], 0, "unlocking the first mutex failed");
	zassert_is_null(k_object_find(mutex),
			"Unlocked mutex not freed when unreferenced");
}

static void msgq_waiter_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	waiter_ret = k_msgq_get(p1, &waiter_data, HELPER_TIMEOUT);
}

static void msgq_user_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_object_release(p1);
}

/**
 * @brief Verify that releasing the last permission on a dynamic message queue
 *        with a waiting thread does not free it.
 *
 * @ingroup kernel_memprotect_tests
 *
 * @details
 * A thread pending on a message queue is referenced from the queue's wait
 * queue, and does not need a permission on the queue if it is a supervisor
 * thread. Dropping the last permission while such a thread waits must keep
 * the queue allocated, so the waiter can still be woken through it.
 *
 * Test steps:
 * - Allocate and initialize a message queue, and move the only permission
 *   on it to a user thread.
 * - Have a supervisor thread wait on the queue.
 * - Let the user thread release its permission.
 * - Look the queue up, then put a message on it.
 *
 * Expected result:
 * - The queue stays in the object table and the waiting thread receives the
 *   message.
 *
 * @see k_object_alloc()
 * @see k_object_release()
 * @see k_msgq_cleanup()
 */
ZTEST(object_validation, test_kobj_waited_msgq_kept)
{
	struct k_msgq *msgq;
	uint32_t data = 0x5a5a1234U;
	int i;

	msgq = k_object_alloc(K_OBJ_MSGQ);
	zassert_not_null(msgq, "Can not allocate dynamic kernel object");
	zassert_equal(k_msgq_alloc_init(msgq, sizeof(data), 1), 0,
		      "k_msgq_alloc_init() failed");

	k_thread_create(&msgq_user_thread, msgq_user_stack, HELPER_STACK_SIZE,
			msgq_user_entry, msgq, NULL, NULL,
			K_PRIO_PREEMPT(1), K_USER, K_FOREVER);
	k_object_access_grant(msgq, &msgq_user_thread);
	k_object_access_revoke(msgq, k_current_get());

	waiter_ret = -EINVAL;
	waiter_data = 0U;
	k_thread_create(&msgq_waiter_thread, msgq_waiter_stack, HELPER_STACK_SIZE,
			msgq_waiter_entry, msgq, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	for (i = 0; (i < 1000) && (z_waitq_head(&msgq->wait_q) == NULL); i++) {
		k_msleep(1);
	}
	zassert_not_null(z_waitq_head(&msgq->wait_q),
			 "waiter did not pend on the queue");

	k_thread_start(&msgq_user_thread);
	zassert_equal(k_thread_join(&msgq_user_thread, HELPER_TIMEOUT), 0,
		      "user thread did not finish");

	zassert_not_null(k_object_find(msgq), "Waited-on message queue was freed");

	zassert_equal(k_msgq_put(msgq, &data, K_NO_WAIT), 0, "k_msgq_put() failed");
	zassert_equal(k_thread_join(&msgq_waiter_thread, HELPER_TIMEOUT), 0,
		      "waiter did not finish");
	zassert_equal(waiter_ret, 0, "waiter was not woken by the message");
	zassert_equal(waiter_data, data, "waiter received the wrong message");

	zassert_equal(k_msgq_cleanup(msgq), 0, "k_msgq_cleanup() failed");
	k_object_free(msgq);
}

void *object_validation_setup(void)
{
	k_thread_system_pool_assign(k_current_get());

	return NULL;
}

ZTEST_SUITE(object_validation, NULL, object_validation_setup, NULL, NULL, NULL);
