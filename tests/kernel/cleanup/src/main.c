/**
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/cleanup/kernel.h>

/**
 * @brief Scoped Cleanup Tests
 * @defgroup cleanup_tests Scoped Cleanup
 * @ingroup all_tests
 */

extern struct k_heap _system_heap;
static size_t free_bytes;

static void *cleanup_setup(void)
{
	struct sys_memory_stats stats;

	zassert_ok(sys_heap_runtime_stats_get(&_system_heap.heap, &stats));

	/* Store the amount of heap bytes usable in tests */
	free_bytes = stats.free_bytes;

	return NULL;
}

static void cleanup_after(void *fixture)
{
	struct sys_memory_stats stats;

	ARG_UNUSED(fixture);

	zassert_ok(sys_heap_runtime_stats_get(&_system_heap.heap, &stats));
	zassert_equal(free_bytes, stats.free_bytes, "Memory leaked in a test");
}

/**
 * @brief Verify a mutex guard locks on scope entry and unlocks on exit.
 *
 * @ingroup cleanup_tests
 * @verifies ZEP-SRS-42-1
 * @verifies ZEP-SRS-42-2
 */
ZTEST(cleanup_api, test_guard_k_mutex)
{
	struct k_mutex lock;
	int ret;

	ret = k_mutex_init(&lock);
	zassert_ok(ret);

	{
		scope_guard(k_mutex)(&lock);
		zexpect_equal(lock.lock_count, 1);
	}

	zexpect_equal(lock.lock_count, 0);
}

/**
 * @brief Verify a deferred k_mutex_unlock() releases the mutex on scope exit.
 *
 * @ingroup cleanup_tests
 */
ZTEST(cleanup_api, test_defer_k_mutex_unlock)
{
	struct k_mutex lock;
	int ret;

	ret = k_mutex_init(&lock);
	zassert_ok(ret);

	{
		ret = k_mutex_lock(&lock, K_NO_WAIT);
		zassert_ok(ret);
		scope_defer(k_mutex_unlock)(&lock);

		zexpect_equal(lock.lock_count, 1);
	}

	zexpect_equal(lock.lock_count, 0);
}

/**
 * @brief Verify a semaphore guard takes on scope entry and gives on exit.
 *
 * @ingroup cleanup_tests
 * @verifies ZEP-SRS-42-2
 */
ZTEST(cleanup_api, test_guard_k_sem)
{
	struct k_sem lock;
	int ret;

	ret = k_sem_init(&lock, 1, 1);
	zassert_ok(ret);

	{
		scope_guard(k_sem)(&lock);
		zexpect_equal(lock.count, 0);
	}

	zexpect_equal(lock.count, 1);
}

/**
 * @brief Verify a deferred k_sem_give() restores the semaphore count on scope exit.
 *
 * @ingroup cleanup_tests
 */
ZTEST(cleanup_api, test_defer_k_sem_give)
{
	struct k_sem lock;
	int ret;

	ret = k_sem_init(&lock, 1, 1);
	zassert_ok(ret);

	{
		ret = k_sem_take(&lock, K_NO_WAIT);
		zassert_ok(ret);
		scope_defer(k_sem_give)(&lock);

		zexpect_equal(lock.count, 0);
	}

	zexpect_equal(lock.count, 1);
}

/**
 * @brief Verify scoped_guard() holds a mutex exactly for the body's duration.
 *
 * @ingroup cleanup_tests
 */
ZTEST(cleanup_api, test_scoped_guard_k_mutex)
{
	struct k_mutex lock;
	int runs = 0;

	zassert_ok(k_mutex_init(&lock));

	scoped_guard(k_mutex, &lock) {
		runs++;
		zexpect_equal(lock.lock_count, 1);
	}

	zexpect_equal(runs, 1);
	zexpect_equal(lock.lock_count, 0);
}

/**
 * @brief Verify scoped_guard() holds a semaphore token exactly for the body's duration.
 *
 * @ingroup cleanup_tests
 */
ZTEST(cleanup_api, test_scoped_guard_k_sem)
{
	struct k_sem lock;
	int runs = 0;

	zassert_ok(k_sem_init(&lock, 1, 1));

	scoped_guard(k_sem, &lock) {
		runs++;
		zexpect_equal(lock.count, 0);
	}

	zexpect_equal(runs, 1);
	zexpect_equal(lock.count, 1);
}

/**
 * @brief Verify an early exit from a scoped guard still releases the resource.
 *
 * @ingroup cleanup_tests
 * @verifies ZEP-SRS-42-5
 */
ZTEST(cleanup_api, test_scoped_guard_break)
{
	struct k_mutex lock;
	int runs = 0;

	zassert_ok(k_mutex_init(&lock));

	scoped_guard(k_mutex, &lock) {
		runs++;
		zexpect_equal(lock.lock_count, 1);
		break;
	}

	zexpect_equal(runs, 1);             /* ran once, break did not re-enter */
	zexpect_equal(lock.lock_count, 0);  /* break released the guard */
}

/**
 * @brief Verify a conditional guard reports acquisition and releases on exit.
 *
 * @ingroup cleanup_tests
 * @verifies ZEP-SRS-42-3
 */
ZTEST(cleanup_api, test_scoped_cond_guard_acquired)
{
	struct k_sem lock;
	int runs = 0;

	zassert_ok(k_sem_init(&lock, 1, 1));

	scoped_cond_guard(k_sem_try, zassert_unreachable(), &lock) {
		runs++;
		zexpect_equal(lock.count, 0);
	}

	zexpect_equal(runs, 1);
	zexpect_equal(lock.count, 1);
}

/**
 * @brief Verify a conditional guard reports failure and releases nothing.
 *
 * @ingroup cleanup_tests
 * @verifies ZEP-SRS-42-3
 */
ZTEST(cleanup_api, test_scoped_cond_guard_busy)
{
	struct k_sem lock;
	int runs = 0;
	bool failed = false;

	/* No tokens available, so the take with K_NO_WAIT must fail */
	zassert_ok(k_sem_init(&lock, 0, 1));

	scoped_cond_guard(k_sem_try, failed = true, &lock) {
		runs++;
	}

	/* The body must be skipped and the fail statement must run */
	zexpect_equal(runs, 0);
	zexpect_true(failed);
	zexpect_equal(lock.count, 0);
}

/**
 * @brief Verify scoped_guard() skips the body when a conditional guard cannot acquire.
 *
 * @ingroup cleanup_tests
 */
ZTEST(cleanup_api, test_scoped_guard_cond_busy_skips)
{
	struct k_sem lock;
	int runs = 0;

	/* No tokens available, so the take with K_NO_WAIT must fail */
	zassert_ok(k_sem_init(&lock, 0, 1));

	/* Using a conditional guard with the plain scoped_guard must skip the body
	 * when the lock cannot be acquired, never run it without the lock held.
	 */
	scoped_guard(k_sem_try, &lock) {
		runs++;
	}

	zexpect_equal(runs, 0);
	zexpect_equal(lock.count, 0);
}

/**
 * @brief Verify a deferred function call runs when the scope is exited.
 *
 * @ingroup cleanup_tests
 * @verifies ZEP-SRS-42-4
 */
ZTEST(cleanup_api, test_defer_k_free)
{
	void *my_ptr = k_malloc(10);

	scope_defer(k_free)(my_ptr);

	zassert_not_null(my_ptr);

	/* Rely on cleanup_after to check that the ptr is freed */
}

/**
 * @brief Verify a deferred k_heap_free() releases the allocation on scope exit.
 *
 * @ingroup cleanup_tests
 */
ZTEST(cleanup_api, test_defer_k_heap_free)
{
	void *my_ptr = k_heap_alloc(&_system_heap, 42, K_FOREVER);

	scope_defer(k_heap_free)(&_system_heap, my_ptr);

	zassert_not_null(my_ptr);

	/* Rely on cleanup_after to check that the ptr is freed */
}

K_MEM_SLAB_DEFINE_STATIC(test_slabs, 4, 1, 1);
/**
 * @brief Verify a deferred k_mem_slab_free() returns the block on scope exit.
 *
 * @ingroup cleanup_tests
 */
ZTEST(cleanup_api, test_defer_k_mem_slab_free)
{
	void *ptr;
	int ret;

	zexpect_equal(k_mem_slab_num_used_get(&test_slabs), 0);

	{
		ret = k_mem_slab_alloc(&test_slabs, &ptr, K_NO_WAIT);
		zassert_ok(ret);
		scope_defer(k_mem_slab_free)(&test_slabs, ptr);

		zexpect_equal(k_mem_slab_num_used_get(&test_slabs), 1);
	}

	zexpect_equal(k_mem_slab_num_used_get(&test_slabs), 0);
}

static bool void_function_called;
static void void_function(void)
{
	void_function_called = true;
}
SCOPE_DEFER_DEFINE(void_function);

/**
 * @brief Verify a deferred call to a plain void function runs on scope exit.
 *
 * @ingroup cleanup_tests
 */
ZTEST(cleanup_api, test_defer_void_function)
{
	{
		scope_defer(void_function)();

		zexpect_false(void_function_called);
	}

	zexpect_true(void_function_called);
}

struct foo {
	uint8_t *const buf;
	const size_t buf_len;
};

static inline struct foo foo_constructor(size_t len)
{
	return (struct foo){
		.buf = k_malloc(len),
		.buf_len = len,
	};
}

static inline void foo_destructor(struct foo f)
{
	k_free(f.buf);
}

SCOPE_VAR_DEFINE(foo, struct foo, foo_destructor(_T), foo_constructor(len), size_t len);

/**
 * @brief Verify an application-defined cleanup helper type works.
 *
 * @ingroup cleanup_tests
 * @verifies ZEP-SRS-42-6
 */
ZTEST(cleanup_api, test_custom_cleanup_helper)
{
	scope_var(foo, f)(42);

	zexpect_not_null(f.buf);
	zexpect_equal(f.buf_len, 42);

	/* Rely on cleanup_after to check that f is destructed */
}

ZTEST_SUITE(cleanup_api, NULL, cleanup_setup, NULL, cleanup_after, NULL);
