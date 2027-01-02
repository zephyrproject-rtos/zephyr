/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/ztest.h>
#include <kernel_internal.h>

#define SEM_ARRAY_SIZE	16

/* Show that extern declarations don't interfere with detecting kernel
 * objects, this was at one point a problem.
 */
extern struct k_sem sem1;

static struct k_sem semarray[SEM_ARRAY_SIZE];
static struct k_sem *dyn_sem[SEM_ARRAY_SIZE];

static struct k_mutex *test_dyn_mutex;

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

static K_THREAD_STACK_DEFINE(waiter_stack, 1024);

/* Start a supervisor thread that blocks in wait() on obj, drop the last
 * permission on obj while it waits, wake it with wake() and check that obj
 * stayed allocated meanwhile. The waiter then exits, which drops its
 * permissions on every object: check that this pass frees obj, now idle.
 */
static void check_release_with_waiter(void *obj, k_thread_entry_t wait, void (*wake)(void *obj))
{
	static struct k_thread waiter;
	int prio = k_thread_priority_get(k_current_get()) - 1;
	int result = -1;
	k_tid_t tid;

	tid = k_thread_create(&waiter, waiter_stack, K_THREAD_STACK_SIZEOF(waiter_stack), wait,
			      obj, &result, NULL, prio, 0, K_NO_WAIT);
	k_sleep(K_MSEC(10));
	zassert_true((waiter.base.thread_state & _THREAD_PENDING) != 0U,
		     "waiter is not pending on the object");

	k_object_access_revoke(obj, k_current_get());
	zassert_not_null(k_object_find(obj), "object freed with a thread waiting on it");

	wake(obj);
	zassert_ok(k_thread_join(tid, K_SECONDS(1)), "waiter did not wake up");
	zassert_ok(result, "waiter got an unexpected result");
	zassert_is_null(k_object_find(obj), "idle object not freed when the waiter exited");
}

struct queue_item {
	void *reserved;
};

static struct queue_item waiter_item;

static void queue_wait(void *obj, void *p2, void *p3)
{
	int *result = p2;

	ARG_UNUSED(p3);

	*result = (k_queue_get(obj, K_FOREVER) == &waiter_item) ? 0 : -EIO;
}

static void queue_poll(void *obj, void *p2, void *p3)
{
	int *result = p2;
	struct k_poll_event event = K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
							     K_POLL_MODE_NOTIFY_ONLY, obj);

	ARG_UNUSED(p3);

	*result = k_poll(&event, 1, K_FOREVER);
}

static void queue_wake(void *obj)
{
	k_queue_append(obj, &waiter_item);
}

#define WAITER_EVENT BIT(0)

static void event_wait(void *obj, void *p2, void *p3)
{
	int *result = p2;

	ARG_UNUSED(p3);

	*result = (k_event_wait(obj, WAITER_EVENT, false, K_FOREVER) == WAITER_EVENT) ? 0 : -EIO;
}

static void event_wake(void *obj)
{
	(void)k_event_post(obj, WAITER_EVENT);
}

/**
 * @brief Verify that a queue or event object is not freed while a thread
 *        waits on it.
 *
 * @ingroup kernel_memprotect_tests
 *
 * @details
 * Supervisor threads can wait on a kernel object without holding permission
 * on it, so the last permission on a dynamically allocated object can go
 * while a thread is still pending on it. The object must then stay allocated,
 * as freeing it would leave the waiter linked into freed memory that a new
 * object could reuse.
 *
 * Test steps:
 * - For a queue (waited on with k_queue_get() and with k_poll()) and an event
 *   object: allocate and initialize the object, block a supervisor thread on
 *   it and revoke the only permission on it.
 * - Wake the waiter through the object and let it exit.
 *
 * Expected result:
 * - The object stays allocated while the thread waits on it, the waiter
 *   wakes up with the data given through the object, and the idle object is
 *   freed when the waiter exits.
 *
 * @see k_object_alloc()
 * @see k_object_access_revoke()
 */
ZTEST(object_validation, test_kobj_release_queue_event_with_waiter)
{
	struct k_queue *queue;
	struct k_event *event;

	queue = k_object_alloc(K_OBJ_QUEUE);
	zassert_not_null(queue, "Can not allocate dynamic kernel object");
	k_queue_init(queue);
	check_release_with_waiter(queue, queue_wait, queue_wake);

	queue = k_object_alloc(K_OBJ_QUEUE);
	zassert_not_null(queue, "Can not allocate dynamic kernel object");
	k_queue_init(queue);
	check_release_with_waiter(queue, queue_poll, queue_wake);

	event = k_object_alloc(K_OBJ_EVENT);
	zassert_not_null(event, "Can not allocate dynamic kernel object");
	k_event_init(event);
	check_release_with_waiter(event, event_wait, event_wake);
}

void *object_validation_setup(void)
{
	k_thread_system_pool_assign(k_current_get());

	return NULL;
}

ZTEST_SUITE(object_validation, NULL, object_validation_setup, NULL, NULL, NULL);
