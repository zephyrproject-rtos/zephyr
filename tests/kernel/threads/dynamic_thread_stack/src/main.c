/*
 * Copyright (c) 2022, Meta
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/internal/syscall_handler.h>

#define TIMEOUT_MS 500

#ifdef CONFIG_USERSPACE
#define STACK_OBJ_SIZE K_THREAD_STACK_LEN(CONFIG_DYNAMIC_THREAD_STACK_SIZE)
#else
#define STACK_OBJ_SIZE K_KERNEL_STACK_LEN(CONFIG_DYNAMIC_THREAD_STACK_SIZE)
#endif

/* Heap taken by one stack. With CONFIG_GEN_PRIV_STACKS, a dynamic user stack
 * is allocated together with its privileged stack and alignment padding.
 */
#if defined(CONFIG_USERSPACE) && defined(CONFIG_GEN_PRIV_STACKS)
#define STACK_HEAP_SIZE (2 * STACK_OBJ_SIZE + CONFIG_PRIVILEGED_STACK_SIZE)
#else
#define STACK_HEAP_SIZE STACK_OBJ_SIZE
#endif

#define POOL_SIZE MAX(28672, 4 * STACK_HEAP_SIZE)

#define MAX_HEAP_STACKS (POOL_SIZE / STACK_OBJ_SIZE)

K_HEAP_DEFINE(stack_heap, POOL_SIZE);

ZTEST_DMEM bool tflag[MAX(CONFIG_DYNAMIC_THREAD_POOL_SIZE, MAX_HEAP_STACKS)];

static void func(void *arg1, void *arg2, void *arg3)
{
	bool *flag = (bool *)arg1;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	printk("Hello, dynamic world!\n");

	*flag = true;
}

/**
 * @brief Verify that a user thread can create a thread from dynamic objects.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * A user thread has no statically defined thread object or stack to hand to
 * k_thread_create(), so both have to come from the dynamic allocators: the
 * thread object from k_object_alloc() and the stack from
 * k_thread_stack_alloc() with K_USER. The spawned thread raises a flag, so a
 * pass proves the pair of dynamic objects really produced a runnable user
 * thread. Skipped when userspace is not enabled.
 *
 * Test steps:
 * - Allocate a thread object and a user-mode thread stack.
 * - Create and start a user thread on them.
 * - Join the thread with a timeout and check its flag.
 * - Free the stack.
 *
 * Expected result:
 * - Both allocations succeed, the thread runs and sets its flag, and the
 *   stack is freed without error.
 *
 * @see k_thread_stack_alloc()
 * @see k_object_alloc()
 * @see k_thread_create()
 */
ZTEST_USER(dynamic_thread_stack, test_dynamic_thread_stack_userspace_dyn_obj)
{
	k_tid_t tid;
	struct k_thread *th;
	k_thread_stack_t *stack;

	if (!IS_ENABLED(CONFIG_USERSPACE)) {
		ztest_test_skip();
	}

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_PREFER_ALLOC)) {
		ztest_test_skip();
	}

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC)) {
		ztest_test_skip();
	}

	stack = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE, K_USER);
	zassert_not_null(stack);

	th = k_object_alloc(K_OBJ_THREAD);
	zassert_not_null(th);

	tid = k_thread_create(th, stack, CONFIG_DYNAMIC_THREAD_STACK_SIZE, func,
			      &tflag[0], NULL, NULL, 0,
			      K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	zassert_not_null(tid);

	zassert_ok(k_thread_join(tid, K_MSEC(TIMEOUT_MS)));
	zassert_true(tflag[0]);
	zassert_ok(k_thread_stack_free(stack));
}

#ifdef CONFIG_DYNAMIC_OBJECTS
static K_THREAD_STACK_DEFINE(creator_stack, CONFIG_DYNAMIC_THREAD_STACK_SIZE);
static struct k_thread creator_thread;
K_SEM_DEFINE(child_go_sem, 0, 1);
K_SEM_DEFINE(creator_ready_sem, 0, 1);
K_SEM_DEFINE(creator_done_sem, 0, 1);
ZTEST_BMEM static struct k_thread *child_thread;
ZTEST_BMEM static k_thread_stack_t *child_stack;
ZTEST_BMEM static volatile bool child_ran;

static void release_child(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	k_sem_take(&child_go_sem, K_FOREVER);
	child_ran = true;
}

static void release_creator(void *arg1, void *arg2, void *arg3)
{
	k_thread_stack_t *stack;
	struct k_thread *th;

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	stack = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE, K_USER);
	th = k_object_alloc(K_OBJ_THREAD);

	if ((stack != NULL) && (th != NULL)) {
		/* Without K_INHERIT_PERMS the child gets no permission on its
		 * stack, so this thread holds the only one.
		 */
		(void)k_thread_create(th, stack, CONFIG_DYNAMIC_THREAD_STACK_SIZE, release_child,
				      NULL, NULL, NULL, 0, K_USER, K_FOREVER);
		k_object_access_grant(&child_go_sem, th);
		k_thread_start(th);

		/* Drop all permissions of this thread on the stack and thread
		 * object of the child while the child still runs on them.
		 */
		k_object_release(stack);
		k_object_release(th);
	}

	child_stack = stack;
	child_thread = th;
	k_sem_give(&creator_ready_sem);
	k_sem_take(&creator_done_sem, K_FOREVER);
}
#endif /* CONFIG_DYNAMIC_OBJECTS */

/**
 * @brief Verify that a thread's dynamic stack and thread object stay
 *        allocated while the thread uses them.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * A dynamically allocated kernel object is freed once no thread has
 * permission on it anymore. The stack and thread object of a thread are in
 * use for its whole life though, whatever permissions are dropped on them.
 * A user thread creates a child on a stack and a thread object it allocated,
 * without passing its permissions on, and then releases both while the child
 * still runs. Skipped unless userspace and heap allocated thread stacks are
 * enabled.
 *
 * Test steps:
 * - From a user thread, allocate a stack and a thread object, create a child
 *   on them, and release both.
 * - Check that both objects are still kernel objects while the child runs.
 * - Let the child return, join it and check both objects again.
 * - Let the creator exit and check that both objects are gone.
 *
 * Expected result:
 * - Both objects stay allocated until the child has exited and the kernel is
 *   done with them, and are then freed.
 *
 * @see k_thread_stack_alloc()
 * @see k_object_alloc()
 * @see k_object_release()
 */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_userspace_kept_in_use)
{
#ifdef CONFIG_DYNAMIC_OBJECTS
	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_PREFER_ALLOC)) {
		ztest_test_skip();
	}

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC)) {
		ztest_test_skip();
	}

	(void)k_thread_create(&creator_thread, creator_stack, K_THREAD_STACK_SIZEOF(creator_stack),
			      release_creator, NULL, NULL, NULL, 0, K_USER, K_FOREVER);
	k_thread_heap_assign(&creator_thread, &stack_heap);
	k_thread_access_grant(&creator_thread, &child_go_sem, &creator_ready_sem,
			      &creator_done_sem);
	k_thread_start(&creator_thread);

	zassert_ok(k_sem_take(&creator_ready_sem, K_MSEC(TIMEOUT_MS)));
	zassert_not_null(child_stack);
	zassert_not_null(child_thread);

	/* No thread has permission on the stack anymore, but the child runs
	 * on it.
	 */
	zassert_not_null(k_object_find(child_stack), "stack of a running thread was freed");
	zassert_not_null(k_object_find(child_thread),
			 "thread object of a running thread was freed");

	/* The child clears its own permission on its thread object when it
	 * exits, but it still runs on its stack and thread object until it is
	 * switched out. The kernel cannot tell when that has happened for a
	 * thread that ends itself, so it keeps both until the next thread
	 * abort, which is the exit of the creator below.
	 */
	k_sem_give(&child_go_sem);
	zassert_ok(k_thread_join(child_thread, K_MSEC(TIMEOUT_MS)));
	zassert_true(child_ran);
	zassert_not_null(k_object_find(child_thread),
			 "thread object of an exiting thread was freed");
	zassert_not_null(k_object_find(child_stack), "stack of an exiting thread was freed");

	/* Once the kernel is done with the child, nothing keeps them anymore */
	k_sem_give(&creator_done_sem);
	zassert_ok(k_thread_join(&creator_thread, K_MSEC(TIMEOUT_MS)));
	zassert_is_null(k_object_find(child_thread), "thread object was not freed");
	zassert_is_null(k_object_find(child_stack), "stack was not freed");
#else
	ztest_test_skip();
#endif /* CONFIG_DYNAMIC_OBJECTS */
}

/**
 * @brief Verify that a user thread can be created on a thread object whose
 *        memory is not zeroed.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * k_object_alloc() does not zero the memory of the objects it returns, so a
 * dynamically allocated thread object can hold whatever the heap memory held
 * before. k_thread_create() must initialize every field of the thread that
 * the kernel and the architecture read, rather than rely on it being zero.
 * Reusing heap memory only leaves stale data in some of the fields some of
 * the time, so the thread object is filled with a non-zero pattern instead.
 * Skipped unless userspace is enabled and heap allocation is the preferred
 * allocator.
 *
 * Test steps:
 * - Allocate a thread object and a user-mode thread stack.
 * - Fill the thread object with a non-zero pattern.
 * - Create and start a user thread on them.
 * - Join the thread with a timeout and check its flag.
 * - Free the stack.
 *
 * Expected result:
 * - The thread runs and sets its flag, and the stack is freed without error.
 *
 * @see k_object_alloc()
 * @see k_thread_create()
 */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_user_dyn_obj_unzeroed)
{
	/* Without userspace, k_object_alloc() is a stub returning NULL, which
	 * the compiler rejects as the destination of memset().
	 */
#ifdef CONFIG_USERSPACE
	k_tid_t tid;
	struct k_thread *th;
	k_thread_stack_t *stack;

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_PREFER_ALLOC)) {
		ztest_test_skip();
	}

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC)) {
		ztest_test_skip();
	}

	stack = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE, K_USER);
	zassert_not_null(stack);

	th = k_object_alloc(K_OBJ_THREAD);
	zassert_not_null(th);

	/* The kernel object metadata is kept outside the thread object */
	(void)memset(th, 0xa5, sizeof(*th));

	tflag[0] = false;
	tid = k_thread_create(th, stack, CONFIG_DYNAMIC_THREAD_STACK_SIZE, func,
			      &tflag[0], NULL, NULL, 0,
			      K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	zassert_not_null(tid);

	zassert_ok(k_thread_join(tid, K_MSEC(TIMEOUT_MS)));
	zassert_true(tflag[0]);
	zassert_ok(k_thread_stack_free(stack));
#else
	ztest_test_skip();
#endif
}

/**
 * @brief Verify that the thread stack pool serves and reclaims every slot.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * With CONFIG_DYNAMIC_THREAD_PREFER_POOL the allocator hands out stacks from a
 * fixed pool of CONFIG_DYNAMIC_THREAD_POOL_SIZE entries. Allocating exactly
 * that many stacks must succeed, and each one has to be usable as a real
 * thread stack rather than merely being a non-NULL pointer, which is why a
 * thread is run on every one of them. Skipped when the pool is not the
 * preferred allocator.
 *
 * Test steps:
 * - Allocate one stack per pool entry.
 * - Create and start a thread on each stack.
 * - Join every thread and check the flag it raised.
 * - Free all stacks back to the pool.
 *
 * Expected result:
 * - The pool satisfies every allocation, all threads run, and all stacks are
 *   freed without error.
 *
 * @see k_thread_stack_alloc()
 * @see k_thread_stack_free()
 */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_pool)
{
	static k_tid_t tid[CONFIG_DYNAMIC_THREAD_POOL_SIZE];
	static struct k_thread th[CONFIG_DYNAMIC_THREAD_POOL_SIZE];
	static k_thread_stack_t *stack[CONFIG_DYNAMIC_THREAD_POOL_SIZE];

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_PREFER_POOL)) {
		ztest_test_skip();
	}

	/* allocate all thread stacks from the pool */
	for (size_t i = 0; i < CONFIG_DYNAMIC_THREAD_POOL_SIZE; ++i) {
		stack[i] = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE,
						IS_ENABLED(CONFIG_USERSPACE) ? K_USER : 0);

		zassert_not_null(stack[i]);
	}

	if (IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC)) {
		/* ensure 1 thread can be allocated from the heap when the pool is depleted */
		zassert_ok(k_thread_stack_free(
			k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE,
					     IS_ENABLED(CONFIG_USERSPACE) ? K_USER : 0)));
	} else {
		/* ensure that no more thread stacks can be allocated from the pool */
		zassert_is_null(k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE,
						     IS_ENABLED(CONFIG_USERSPACE) ? K_USER : 0));
	}

	/* spawn our threads */
	for (size_t i = 0; i < CONFIG_DYNAMIC_THREAD_POOL_SIZE; ++i) {
		tflag[i] = false;
		tid[i] = k_thread_create(&th[i], stack[i],
				CONFIG_DYNAMIC_THREAD_STACK_SIZE, func,
				&tflag[i], NULL, NULL, 0,
				K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	}

	/* join all threads and check that flags have been set */
	for (size_t i = 0; i < CONFIG_DYNAMIC_THREAD_POOL_SIZE; ++i) {
		zassert_ok(k_thread_join(tid[i], K_MSEC(TIMEOUT_MS)));
		zassert_true(tflag[i]);
	}

	/* clean up stacks allocated from the pool */
	for (size_t i = 0; i < CONFIG_DYNAMIC_THREAD_POOL_SIZE; ++i) {
		zassert_ok(k_thread_stack_free(stack[i]));
	}
}

/**
 * @brief Verify that thread stacks can be allocated from the heap.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * With CONFIG_DYNAMIC_THREAD_PREFER_ALLOC the stacks come from the heap
 * instead of the fixed pool, so the number available is bounded by memory
 * rather than by a compile-time count. Each allocated stack has to carry a
 * running thread, and freeing them has to return the memory so the sequence
 * can be repeated. Skipped when heap allocation is not the preferred
 * allocator.
 *
 * Test steps:
 * - Allocate stacks from the heap up to the test's limit.
 * - Create and start a thread on each stack.
 * - Join every thread and check the flag it raised.
 * - Free all stacks.
 *
 * Expected result:
 * - Every allocation succeeds, all threads run, and all stacks are freed
 *   without error.
 *
 * @see k_thread_stack_alloc()
 * @see k_thread_stack_free()
 */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_alloc)
{
	size_t N;
	static k_tid_t tid[MAX_HEAP_STACKS];
	static struct k_thread th[MAX_HEAP_STACKS];
	static k_thread_stack_t *stack[MAX_HEAP_STACKS];

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_PREFER_ALLOC)) {
		ztest_test_skip();
	}

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC)) {
		ztest_test_skip();
	}

	/* allocate all thread stacks from the heap */
	for (N = 0; N < MAX_HEAP_STACKS; ++N) {
		stack[N] = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE,
						IS_ENABLED(CONFIG_USERSPACE) ? K_USER : 0);
		if (stack[N] == NULL) {
			break;
		}
	}

	/* spawn our threads */
	for (size_t i = 0; i < N; ++i) {
		tflag[i] = false;
		tid[i] = k_thread_create(&th[i], stack[i],
					 CONFIG_DYNAMIC_THREAD_STACK_SIZE, func,
					 &tflag[i], NULL, NULL, 0,
					 K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	}

	/* join all threads and check that flags have been set */
	for (size_t i = 0; i < N; ++i) {
		zassert_ok(k_thread_join(tid[i], K_MSEC(TIMEOUT_MS)));
		zassert_true(tflag[i]);
	}

	/* clean up stacks allocated from the heap */
	for (size_t i = 0; i < N; ++i) {
		zassert_ok(k_thread_stack_free(stack[i]));
	}
}

/** @brief Reject dynamically allocated kernel stacks with overflowing sizes. */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_size_overflow)
{
	k_thread_stack_t *stack;

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC)) {
		ztest_test_skip();
	}

	stack = k_thread_stack_alloc(SIZE_MAX, 0);
	zassert_is_null(stack, "overflowing stack size must be rejected");
}

/**
 * @brief Verify that freeing a NULL thread stack is rejected.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * k_thread_stack_free() must return -EINVAL for a NULL stack in every
 * configuration, rather than silently succeeding when heap allocation is
 * enabled and failing otherwise.
 *
 * Test steps:
 * - Call k_thread_stack_free() with NULL from a supervisor thread.
 *
 * Expected result:
 * - The call returns -EINVAL.
 *
 * @see k_thread_stack_free()
 */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_free_null)
{
	zassert_equal(k_thread_stack_free(NULL), -EINVAL,
		      "freeing a NULL stack must return -EINVAL");
}

K_SEM_DEFINE(perm_sem, 0, 1);
ZTEST_BMEM static volatile bool expect_fault;
ZTEST_BMEM static volatile unsigned int expected_reason;

static void set_fault(unsigned int reason)
{
	expect_fault = true;
	expected_reason = reason;
	compiler_barrier();
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *pEsf)
{
	if (expect_fault) {
		if (expected_reason == reason) {
			printk("System error was expected\n");
			expect_fault = false;
		} else {
			printk("Wrong fault reason, expecting %d\n",
			       expected_reason);
			TC_END_REPORT(TC_FAIL);
			k_fatal_halt(reason);
		}
	} else {
		printk("Unexpected fault during test\n");
		TC_END_REPORT(TC_FAIL);
		k_fatal_halt(reason);
	}
}

static void perm_func(void *arg1, void *arg2, void *arg3)
{
	k_sem_take((struct k_sem *)arg1, K_FOREVER);
}

static void perm_func_violator(void *arg1, void *arg2, void *arg3)
{
	(void)k_thread_stack_free((k_thread_stack_t *)arg2);

	zassert_unreachable("should not reach here");
}

/**
 * @brief Verify that a thread cannot free a stack it does not own.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * A dynamically allocated stack is owned by the thread it was granted to, so
 * k_thread_stack_free() must refuse a caller that was never given access to
 * it. Two threads are started on two separately allocated stacks and one of
 * them attempts to free the other's, which must fault rather than release
 * memory still in use. Skipped when heap allocation is not the preferred
 * allocator.
 *
 * Test steps:
 * - Allocate two thread stacks and start a thread on each.
 * - Have the second thread call k_thread_stack_free() on the first thread's
 *   stack, which it was not granted.
 * - Observe that the violating thread does not run past that call.
 *
 * Expected result:
 * - The attempt faults instead of freeing the stack, and the code after it is
 *   never reached.
 *
 * @see k_thread_stack_free()
 * @see k_thread_stack_alloc()
 */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_permission)
{
	static k_tid_t tid[2];
	static struct k_thread th[2];
	static k_thread_stack_t *stack[2];

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_PREFER_ALLOC)) {
		ztest_test_skip();
	}

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC)) {
		ztest_test_skip();
	}

	if (!IS_ENABLED(CONFIG_USERSPACE)) {
		ztest_test_skip();
	}

	stack[0] = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE, K_USER);
	zassert_not_null(stack[0]);

	stack[1] = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE, K_USER);
	zassert_not_null(stack[1]);

	k_thread_access_grant(k_current_get(), &perm_sem);

	/* First thread inherit permissions */
	tid[0] = k_thread_create(&th[0], stack[0], CONFIG_DYNAMIC_THREAD_STACK_SIZE, perm_func,
				 &perm_sem, NULL, NULL, 0, K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	zassert_not_null(tid[0]);

	/* Second thread will have access to specific kobjects only */
	tid[1] = k_thread_create(&th[1], stack[1], CONFIG_DYNAMIC_THREAD_STACK_SIZE,
				 perm_func_violator, &perm_sem, stack[0], NULL, 0, K_USER,
				 K_FOREVER);
	zassert_not_null(tid[1]);
	k_thread_access_grant(tid[1], &perm_sem);
	k_thread_access_grant(tid[1], &stack[1]);

	set_fault(K_ERR_KERNEL_OOPS);

	k_thread_start(tid[1]);

	/* join all threads and check that flags have been set */
	zassert_ok(k_thread_join(tid[1], K_MSEC(TIMEOUT_MS)));

	k_sem_give(&perm_sem);
	zassert_ok(k_thread_join(tid[0], K_MSEC(TIMEOUT_MS)));

	/* clean up stacks allocated from the heap */
	zassert_ok(k_thread_stack_free(stack[0]));
	zassert_ok(k_thread_stack_free(stack[1]));
}

static void oversize_func(void *arg1, void *arg2, void *arg3)
{
	k_thread_stack_t *stack = arg1;
	struct k_thread *th = arg2;
	size_t max_size = STACK_OBJ_SIZE - K_THREAD_STACK_RESERVED;
	k_tid_t tid;

	ARG_UNUSED(arg3);

	/* The largest stack size the stack object can hold is accepted */
	tid = k_thread_create(th, stack, max_size, func, &tflag[0], NULL, NULL, 0, K_USER,
			      K_NO_WAIT);
	zassert_ok(k_thread_join(tid, K_MSEC(TIMEOUT_MS)));
	zassert_true(tflag[0]);

	/* One byte more is not */
	(void)k_thread_create(th, stack, max_size + 1U, func, &tflag[0], NULL, NULL, 0, K_USER,
			      K_FOREVER);

	zassert_unreachable("should not reach here");
}

/**
 * @brief Verify that a user thread cannot use more than the requested size of
 *        a dynamically allocated stack.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * A user stack from k_thread_stack_alloc() shares its allocation with the
 * thread's privileged stack on some architectures. k_thread_create() from
 * user mode must only accept a stack size the stack object was allocated
 * for, otherwise the user stack region could cover the privileged stack.
 * Skipped when heap allocation is not the preferred allocator.
 *
 * Test steps:
 * - Allocate a user stack and a thread object.
 * - From a user thread, create a thread on that stack with the largest
 *   stack size the stack object can hold, and wait for it to finish.
 * - From the same user thread, create a thread on that stack with a stack
 *   size one byte larger.
 *
 * Expected result:
 * - The thread with the largest stack size runs, and the oversized
 *   k_thread_create() oopses the calling thread.
 *
 * @see k_thread_stack_alloc()
 * @see k_thread_create()
 */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_user_oversize)
{
	static struct k_thread th;
	k_thread_stack_t *stack[2];
	struct k_thread *dyn_th;
	k_tid_t tid;

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_PREFER_ALLOC) ||
	    !IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC) ||
	    !IS_ENABLED(CONFIG_USERSPACE)) {
		ztest_test_skip();
	}

	stack[0] = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE, K_USER);
	zassert_not_null(stack[0]);
	stack[1] = k_thread_stack_alloc(CONFIG_DYNAMIC_THREAD_STACK_SIZE, K_USER);
	zassert_not_null(stack[1]);
	dyn_th = k_object_alloc(K_OBJ_THREAD);
	zassert_not_null(dyn_th);

	tid = k_thread_create(&th, stack[0], CONFIG_DYNAMIC_THREAD_STACK_SIZE, oversize_func,
			      stack[1], dyn_th, NULL, 0, K_USER, K_FOREVER);
	k_thread_access_grant(tid, stack[1], dyn_th);

	tflag[0] = false;
	set_fault(K_ERR_KERNEL_OOPS);
	k_thread_start(tid);
	zassert_ok(k_thread_join(tid, K_MSEC(TIMEOUT_MS)));
	/* func() only runs if the largest stack size was accepted */
	zassert_true(tflag[0], "largest stack size was rejected");
	zassert_false(expect_fault, "oversized stack was accepted");

	zassert_ok(k_thread_stack_free(stack[0]));
	zassert_ok(k_thread_stack_free(stack[1]));
}

/**
 * @brief Verify that the privileged stack of a dynamically allocated stack
 *        is outside the stack object.
 *
 * @ingroup kernel_thread_tests
 *
 * @details
 * With CONFIG_GEN_PRIV_STACKS and an MPU or PMP, a user stack from
 * k_thread_stack_alloc() shares its allocation with the thread's privileged
 * stack. The privileged stack must not be part of the stack object, whose
 * size bounds the stack size user mode threads may request. Stacks larger
 * than CONFIG_DYNAMIC_THREAD_STACK_SIZE may be less aligned than the stack
 * object alignment, so they are checked too. Skipped on other
 * configurations.
 *
 * Test steps:
 * - Allocate as many user stacks of CONFIG_DYNAMIC_THREAD_STACK_SIZE, and
 *   then of one and a half times that size, as the heap holds, up to four.
 * - Look up the privileged stack and the stack object size of each.
 *
 * Expected result:
 * - Every privileged stack starts at or after the end of its stack object.
 *
 * @see k_thread_stack_alloc()
 */
ZTEST(dynamic_thread_stack, test_dynamic_thread_stack_priv_outside_obj)
{
#if defined(CONFIG_USERSPACE) && defined(CONFIG_GEN_PRIV_STACKS) &&                              \
	(defined(CONFIG_ARM_MPU) || defined(CONFIG_ARC_MPU) || defined(CONFIG_RISCV_PMP))
	const size_t sizes[] = {
		CONFIG_DYNAMIC_THREAD_STACK_SIZE,
		CONFIG_DYNAMIC_THREAD_STACK_SIZE + CONFIG_DYNAMIC_THREAD_STACK_SIZE / 2,
	};
	k_thread_stack_t *stack[4];

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD_PREFER_ALLOC) ||
	    !IS_ENABLED(CONFIG_DYNAMIC_THREAD_ALLOC)) {
		ztest_test_skip();
	}

	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
		size_t n;

		for (n = 0; n < ARRAY_SIZE(stack); n++) {
			struct k_object *ko;
			uintptr_t obj_end;

			stack[n] = k_thread_stack_alloc(sizes[i], K_USER);
			if (stack[n] == NULL) {
				break;
			}

			ko = k_object_find(stack[n]);
			zassert_not_null(ko);
			obj_end = (uintptr_t)stack[n] + ko->data.stack_data->size;
			zassert_true((uintptr_t)ko->data.stack_data->priv >= obj_end,
				     "size %zu: privileged stack at %p, stack object %p-%p",
				     sizes[i], ko->data.stack_data->priv, stack[n],
				     (void *)obj_end);
		}
		zassert_true(n > 0, "couldn't allocate a stack of size %zu", sizes[i]);

		while (n > 0) {
			zassert_ok(k_thread_stack_free(stack[--n]));
		}
	}
#else
	ztest_test_skip();
#endif
}

static void *dynamic_thread_stack_setup(void)
{
	k_thread_heap_assign(k_current_get(), &stack_heap);
	return NULL;
}

ZTEST_SUITE(dynamic_thread_stack, NULL, dynamic_thread_stack_setup, NULL, NULL, NULL);
