/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <time.h>

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define SLEEP_MS 100

static pthread_mutex_t mutex;

static void *normal_mutex_entry(void *p1)
{
	int i, rc;

	/* Sleep for maximum 300 ms as main thread is sleeping for 100 ms */

	for (i = 0; i < 3; i++) {
		rc = pthread_mutex_trylock(&mutex);
		if (rc == 0) {
			break;
		}
		k_msleep(SLEEP_MS);
	}

	zassert_false(rc, "try lock failed");
	TC_PRINT("mutex lock is taken\n");
	zassert_false(pthread_mutex_unlock(&mutex), "mutex unlock is failed");
	return NULL;
}

static void *recursive_mutex_entry(void *p1)
{
	zassert_false(pthread_mutex_lock(&mutex), "mutex is not taken");
	zassert_false(pthread_mutex_lock(&mutex), "mutex is not taken 2nd time"); /* NOSONAR */
	TC_PRINT("recursive mutex lock is taken\n");
	zassert_false(pthread_mutex_unlock(&mutex), "mutex is not unlocked");
	zassert_false(pthread_mutex_unlock(&mutex), "mutex is not unlocked");
	return NULL;
}

static void test_mutex_common(int type, void *(*entry)(void *arg))
{
	pthread_t th;
	int protocol;
	int actual_type;
	pthread_mutexattr_t mut_attr;
	struct sched_param schedparam;

	schedparam.sched_priority = 2;

	zassert_ok(pthread_mutexattr_init(&mut_attr));
	zassert_ok(pthread_mutexattr_settype(&mut_attr, type), "setting mutex type is failed");
	zassert_ok(pthread_mutex_init(&mutex, &mut_attr), "mutex initialization is failed");

	zassert_ok(pthread_mutexattr_gettype(&mut_attr, &actual_type),
		   "reading mutex type is failed");
	zassert_not_ok(pthread_mutexattr_getprotocol(NULL, &protocol));
	zassert_not_ok(pthread_mutexattr_getprotocol(&mut_attr, NULL));
	zassert_not_ok(pthread_mutexattr_getprotocol(NULL, NULL));

	zassert_not_ok(pthread_mutexattr_setprotocol(&mut_attr, PTHREAD_PRIO_INHERIT));
	zassert_not_ok(pthread_mutexattr_setprotocol(&mut_attr, PTHREAD_PRIO_PROTECT));
	zassert_ok(pthread_mutexattr_setprotocol(&mut_attr, PTHREAD_PRIO_NONE));
	zassert_ok(pthread_mutexattr_getprotocol(&mut_attr, &protocol),
		   "reading mutex protocol is failed");
	zassert_ok(pthread_mutexattr_destroy(&mut_attr));

	zassert_ok(pthread_mutex_lock(&mutex));

	zassert_equal(actual_type, type, "mutex type is not normal");
	zassert_equal(protocol, PTHREAD_PRIO_NONE, "mutex protocol is not prio_none");

	zassert_ok(pthread_create(&th, NULL, entry, NULL));

	k_msleep(SLEEP_MS);
	zassert_ok(pthread_mutex_unlock(&mutex));

	zassert_ok(pthread_join(th, NULL));
	zassert_ok(pthread_mutex_destroy(&mutex), "Destroying mutex is failed");
}

ZTEST(mutex, test_mutex_prioceiling_stubs)
{
#ifdef CONFIG_POSIX_THREAD_PRIO_PROTECT
	zassert_equal(pthread_mutex_getprioceiling(NULL, NULL), ENOSYS);
	zassert_equal(pthread_mutex_setprioceiling(NULL, 0, NULL), ENOSYS);
	zassert_equal(pthread_mutexattr_getprioceiling(NULL, NULL), ENOSYS);
	zassert_equal(pthread_mutexattr_setprioceiling(NULL, 0), ENOSYS);
#else
	ztest_test_skip();
#endif /* CONFIG_POSIX_THREAD_PRIO_PROTECT */
}

/**
 * @brief Test to demonstrate PTHREAD_MUTEX_NORMAL
 *
 * @details Mutex type is setup as normal. pthread_mutex_trylock
 *	    and pthread_mutex_lock are tested with mutex type being
 *	    normal.
 */
ZTEST(mutex, test_mutex_normal)
{
	test_mutex_common(PTHREAD_MUTEX_NORMAL, normal_mutex_entry);
}

/**
 * @brief Test to demonstrate PTHREAD_MUTEX_RECURSIVE
 *
 * @details Mutex type is setup as recursive. mutex will be locked
 *	    twice and unlocked for the same number of time.
 *
 */
ZTEST(mutex, test_mutex_recursive)
{
	test_mutex_common(PTHREAD_MUTEX_RECURSIVE, recursive_mutex_entry);
}

/**
 * @brief Test to demonstrate limited mutex resources
 *
 * @details Exactly CONFIG_MAX_PTHREAD_MUTEX_COUNT can be in use at once.
 */
ZTEST(mutex, test_mutex_resource_exhausted)
{
	size_t i;
	pthread_mutex_t m[CONFIG_MAX_PTHREAD_MUTEX_COUNT + 1];

	for (i = 0; i < CONFIG_MAX_PTHREAD_MUTEX_COUNT; ++i) {
		zassert_ok(pthread_mutex_init(&m[i], NULL), "failed to init mutex %zu", i);
	}

	/* try to initialize one more than CONFIG_MAX_PTHREAD_MUTEX_COUNT */
	zassert_equal(i, CONFIG_MAX_PTHREAD_MUTEX_COUNT);
	zassert_not_equal(0, pthread_mutex_init(&m[i], NULL),
			  "should not have initialized mutex %zu", i);

	for (; i > 0; --i) {
		zassert_ok(pthread_mutex_destroy(&m[i - 1]), "failed to destroy mutex %zu", i - 1);
	}
}

/**
 * @brief Test to that there are no mutex resource leaks
 *
 * @details Demonstrate that mutexes may be used over and over again.
 */
ZTEST(mutex, test_mutex_resource_leak)
{
	pthread_mutex_t m;

	for (size_t i = 0; i < 2 * CONFIG_MAX_PTHREAD_MUTEX_COUNT; ++i) {
		zassert_ok(pthread_mutex_init(&m, NULL), "failed to init mutex %zu", i);
		zassert_ok(pthread_mutex_destroy(&m), "failed to destroy mutex %zu", i);
	}
}

#define TIMEDLOCK_TIMEOUT_MS       200
#define TIMEDLOCK_TIMEOUT_DELAY_MS 100

BUILD_ASSERT(TIMEDLOCK_TIMEOUT_DELAY_MS >= 100, "TIMEDLOCK_TIMEOUT_DELAY_MS too small");
BUILD_ASSERT(TIMEDLOCK_TIMEOUT_MS >= 2 * TIMEDLOCK_TIMEOUT_DELAY_MS,
	     "TIMEDLOCK_TIMEOUT_MS too small");

static void timespec_add_ms(struct timespec *ts, uint32_t ms)
{
	bool oflow;

	ts->tv_nsec += ms * NSEC_PER_MSEC;
	oflow = ts->tv_nsec >= NSEC_PER_SEC;
	ts->tv_sec += oflow;
	ts->tv_nsec -= oflow * NSEC_PER_SEC;
}

static void *test_mutex_timedlock_fn(void *arg)
{
	struct timespec time_point;
	pthread_mutex_t *mtx = (pthread_mutex_t *)arg;
	int ret;

	zassume_ok(clock_gettime(CLOCK_REALTIME, &time_point));
	timespec_add_ms(&time_point, TIMEDLOCK_TIMEOUT_MS);

	ret = pthread_mutex_timedlock(mtx, &time_point);
	if (ret == 0) {
		(void)pthread_mutex_unlock(mtx);
	}

	return INT_TO_POINTER(ret);
}

/** @brief Test to verify @ref pthread_mutex_timedlock returns ETIMEDOUT */
ZTEST(mutex, test_mutex_timedlock)
{
	void *ret;
	pthread_t th;

	zassert_ok(pthread_mutex_init(&mutex, NULL));

	printk("Expecting timedlock with timeout of %d ms to fail\n", TIMEDLOCK_TIMEOUT_MS);
	zassert_ok(pthread_mutex_lock(&mutex));
	zassert_ok(pthread_create(&th, NULL, test_mutex_timedlock_fn, &mutex));
	zassert_ok(pthread_join(th, &ret));
	/* ensure timeout occurs */
	zassert_equal(ETIMEDOUT, POINTER_TO_INT(ret));

	printk("Expecting timedlock with timeout of %d ms to succeed after 100ms\n",
	       TIMEDLOCK_TIMEOUT_MS);
	zassert_ok(pthread_create(&th, NULL, test_mutex_timedlock_fn, &mutex));
	/* unlock before timeout expires */
	k_msleep(TIMEDLOCK_TIMEOUT_DELAY_MS);
	zassert_ok(pthread_mutex_unlock(&mutex));
	zassert_ok(pthread_join(th, &ret));
	/* ensure lock is successful, in spite of delay  */
	zassert_ok(POINTER_TO_INT(ret));

	zassert_ok(pthread_mutex_destroy(&mutex));
}

static void *static_init_contender(void *arg)
{
	pthread_mutex_t *m = arg;

	/* The main thread holds the mutex, so a non-blocking lock must fail. */
	zassert_equal(EBUSY, pthread_mutex_trylock(m));
	return NULL;
}

/**
 * @brief Verify a statically-initialized mutex works without pthread_mutex_init()
 *
 * @details A PTHREAD_MUTEX_INITIALIZER mutex must auto-initialize on first use
 *          and provide mutual exclusion, exercising the lazy-init path in
 *          to_posix_mutex().
 */
ZTEST(mutex, test_mutex_static_initializer)
{
	static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	pthread_t th;

	/* First lock triggers auto-initialization. */
	zassert_ok(pthread_mutex_lock(&m));

	/* A second thread must observe the mutex as held. */
	zassert_ok(pthread_create(&th, NULL, static_init_contender, &m));
	zassert_ok(pthread_join(th, NULL));

	zassert_ok(pthread_mutex_unlock(&m));

	/* Usable again after being released. */
	zassert_ok(pthread_mutex_lock(&m));
	zassert_ok(pthread_mutex_unlock(&m));

	zassert_ok(pthread_mutex_destroy(&m));
}

/**
 * @brief Verify a statically-initialized mutex reuses a slot with default type
 *
 * @details Destroying a recursive mutex must reset the pool slot's type. A
 *          subsequently auto-initialized static mutex reusing that slot must
 *          behave as PTHREAD_MUTEX_DEFAULT (non-recursive).
 */
ZTEST(mutex, test_mutex_static_initializer_after_destroy)
{
	static pthread_mutex_t m_static = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutexattr_t attr;
	pthread_mutex_t m_rec;

	zassert_ok(pthread_mutexattr_init(&attr));
	zassert_ok(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE));
	zassert_ok(pthread_mutex_init(&m_rec, &attr));
	zassert_ok(pthread_mutexattr_destroy(&attr));

	/* Lock twice and unlock twice to verify recursive behavior */
	zassert_ok(pthread_mutex_lock(&m_rec));
	zassert_ok(pthread_mutex_lock(&m_rec));
	zassert_ok(pthread_mutex_unlock(&m_rec));
	zassert_ok(pthread_mutex_unlock(&m_rec));

	/* Destroy recursive mutex to return slot to pool */
	zassert_ok(pthread_mutex_destroy(&m_rec));

	/* Lock statically-initialized mutex, which reclaims the pool slot */
	zassert_ok(pthread_mutex_lock(&m_static));

	/* Relocking from the same thread must return EBUSY, not succeed */
	zassert_equal(EBUSY, pthread_mutex_trylock(&m_static),
		      "static mutex inherited recursive type from destroyed slot");

	zassert_ok(pthread_mutex_unlock(&m_static));
	zassert_ok(pthread_mutex_destroy(&m_static));
}

static void before(void *arg)
{
	ARG_UNUSED(arg);

	if (!IS_ENABLED(CONFIG_DYNAMIC_THREAD)) {
		/* skip redundant testing if there is no thread pool / heap allocation */
		ztest_test_skip();
	}
}

ZTEST(mutex, test_mutex_errorcheck)
{
	pthread_mutex_t m;
	pthread_mutexattr_t attr;
	const struct timespec past = {0};
	int unlock_unlocked, lock, relock, trylock, timedlock, unlock, unlock_again;

	zassert_ok(pthread_mutexattr_init(&attr));
	zassert_ok(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK));
	zassert_ok(pthread_mutex_init(&m, &attr));
	zassert_ok(pthread_mutexattr_destroy(&attr));

	/* Collect the results first, so that a failure does not leak the mutex */
	unlock_unlocked = pthread_mutex_unlock(&m);
	lock = pthread_mutex_lock(&m);
	relock = pthread_mutex_lock(&m);
	trylock = pthread_mutex_trylock(&m);
	timedlock = pthread_mutex_timedlock(&m, &past);
	unlock = pthread_mutex_unlock(&m);
	unlock_again = pthread_mutex_unlock(&m);
	zassert_ok(pthread_mutex_destroy(&m));

	zassert_ok(lock);
	zassert_ok(unlock);

	/* The caller does not own the mutex */
	zassert_equal(unlock_unlocked, EPERM);
	zassert_equal(unlock_again, EPERM);

	/* Relocking is a deadlock, but trylock only reports a locked mutex */
	zassert_equal(relock, EDEADLK);
	zassert_equal(timedlock, EDEADLK);
	zassert_equal(trylock, EBUSY);
}

static void *unlock_not_owner_entry(void *arg)
{
	return INT_TO_POINTER(pthread_mutex_unlock(arg));
}

static void test_mutex_unlock_not_owner(int type)
{
	pthread_t th;
	pthread_mutex_t m;
	pthread_mutexattr_t attr;
	void *other = NULL;
	int unlocked, created, joined = -1;

	zassert_ok(pthread_mutexattr_init(&attr));
	zassert_ok(pthread_mutexattr_settype(&attr, type));
	zassert_ok(pthread_mutex_init(&m, &attr));
	zassert_ok(pthread_mutexattr_destroy(&attr));

	/* Not locked at all */
	unlocked = pthread_mutex_unlock(&m);

	/* Locked by this thread, unlocked by another one */
	zassert_ok(pthread_mutex_lock(&m));
	created = pthread_create(&th, NULL, unlock_not_owner_entry, &m);
	if (created == 0) {
		joined = pthread_join(th, &other);
	}
	zassert_ok(pthread_mutex_unlock(&m));
	zassert_ok(pthread_mutex_destroy(&m));

	zassert_ok(created);
	zassert_ok(joined);
	zassert_equal(unlocked, EPERM);
	zassert_equal(POINTER_TO_INT(other), EPERM);
}

ZTEST(mutex, test_mutex_unlock_not_owner)
{
	test_mutex_unlock_not_owner(PTHREAD_MUTEX_ERRORCHECK);
	test_mutex_unlock_not_owner(PTHREAD_MUTEX_RECURSIVE);
}

ZTEST_SUITE(mutex, NULL, NULL, before, NULL, NULL);
