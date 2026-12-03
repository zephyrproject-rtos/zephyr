/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/ztest.h>

#define TIMEOUT 500
#define STACK_SIZE (512 + CONFIG_TEST_EXTRA_STACK_SIZE)
#define THREAD_HIGH_PRIORITY 1
#define THREAD_MID_PRIORITY 3
#define THREAD_LOW_PRIORITY 5

/** @cond INTERNAL_HIDDEN */
/* use to pass case type to threads */
static ZTEST_DMEM int case_type;
static ZTEST_DMEM int thread_ret = TC_FAIL;

/* TESTPOINT: init via K_MUTEX_DEFINE */
K_MUTEX_DEFINE(kmutex);
/* only used by test_mutex_define, never re-initialized at run time */
K_MUTEX_DEFINE(kmutex_define);
static struct k_mutex tmutex;

static K_THREAD_STACK_DEFINE(tstack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(tstack2, STACK_SIZE);
static K_THREAD_STACK_DEFINE(tstack3, STACK_SIZE);
static struct k_thread tdata;
static struct k_thread tdata2;
static struct k_thread tdata3;
/** @endcond */



/**
 * @defgroup kernel_mutex_tests Mutexes
 * @ingroup all_tests
 * @{
 * @}
 */

static void tThread_entry_lock_forever(void *p1, void *p2, void *p3)
{
	zassert_false(k_mutex_lock((struct k_mutex *)p1, K_FOREVER) == 0,
		      "access locked resource from spawn thread");
	/* should not hit here */
}

static void tThread_entry_lock_no_wait(void *p1, void *p2, void *p3)
{
	zassert_true(k_mutex_lock((struct k_mutex *)p1, K_NO_WAIT) != 0);
	TC_PRINT("bypass locked resource from spawn thread\n");
}

static void tThread_entry_lock_timeout_fail(void *p1, void *p2, void *p3)
{
	zassert_true(k_mutex_lock((struct k_mutex *)p1,
				  K_MSEC(TIMEOUT - 100)) != 0, NULL);
	TC_PRINT("bypass locked resource from spawn thread\n");
}

static void tThread_entry_lock_timeout_pass(void *p1, void *p2, void *p3)
{
	zassert_true(k_mutex_lock((struct k_mutex *)p1,
				  K_MSEC(TIMEOUT + 100)) == 0, NULL);
	TC_PRINT("access resource from spawn thread\n");
	k_mutex_unlock((struct k_mutex *)p1);
}

static void tmutex_test_lock(struct k_mutex *pmutex,
			     void (*entry_fn)(void *, void *, void *))
{
	k_mutex_init(pmutex);
	k_thread_create(&tdata, tstack, STACK_SIZE,
			entry_fn, pmutex, NULL, NULL,
			K_PRIO_PREEMPT(0),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	zassert_true(k_mutex_lock(pmutex, K_FOREVER) == 0);
	TC_PRINT("access resource from main thread\n");

	/* wait for spawn thread to take action */
	k_msleep(TIMEOUT);
}

static void tmutex_test_lock_timeout(struct k_mutex *pmutex,
				     void (*entry_fn)(void *, void *, void *))
{
	/**TESTPOINT: test k_mutex_init mutex*/
	k_mutex_init(pmutex);
	k_thread_create(&tdata, tstack, STACK_SIZE,
			entry_fn, pmutex, NULL, NULL,
			K_PRIO_PREEMPT(0),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	zassert_true(k_mutex_lock(pmutex, K_FOREVER) == 0);
	TC_PRINT("access resource from main thread\n");

	/* wait for spawn thread to take action */
	k_msleep(TIMEOUT);
	k_mutex_unlock(pmutex);
	k_msleep(TIMEOUT);

}

static void tmutex_test_lock_unlock(struct k_mutex *pmutex)
{
	k_mutex_init(pmutex);
	zassert_true(k_mutex_lock(pmutex, K_FOREVER) == 0,
		     "fail to lock K_FOREVER");
	k_mutex_unlock(pmutex);
	zassert_true(k_mutex_lock(pmutex, K_NO_WAIT) == 0,
		     "fail to lock K_NO_WAIT");
	k_mutex_unlock(pmutex);
	zassert_true(k_mutex_lock(pmutex, K_MSEC(TIMEOUT)) == 0,
		     "fail to lock TIMEOUT");
	k_mutex_unlock(pmutex);
}

static void tThread_T1_priority_inheritance(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	/* t1 will get mutex first */
	zassert_true(k_mutex_lock((struct k_mutex *)p1, K_FOREVER) == 0,
		      "access locked resource from spawn thread T1");

	/* record its original priority */
	int priority_origin = k_thread_priority_get((k_tid_t)p2);

	/* wait for a time period to see if priority inheritance happened */
	k_sleep(K_MSEC(500));

	int priority = k_thread_priority_get((k_tid_t)p2);

	if (case_type == 1) {
		zassert_equal(priority, THREAD_HIGH_PRIORITY,
			"priority inheritance not happened!");

		k_mutex_unlock((struct k_mutex *)p1);

		/* check if priority set back to original one */
		priority = k_thread_priority_get((k_tid_t)p2);

		zassert_equal(priority, priority_origin,
			"priority inheritance adjust back not happened!");
	} else if (case_type == 2) {
		zassert_equal(priority, priority_origin,
			"priority inheritance should not be happened!");

		/* wait for t2 timeout to get mutex*/
		k_sleep(K_MSEC(TIMEOUT));

		k_mutex_unlock((struct k_mutex *)p1);
	} else if (case_type == 3) {
		zassert_equal(priority, THREAD_HIGH_PRIORITY,
			"priority inheritance not happened!");

		/* wait for t2 timeout to get mutex*/
		k_sleep(K_MSEC(TIMEOUT));

		k_mutex_unlock((struct k_mutex *)p1);
	} else {
		zassert_true(0, "should not be here!");
	}
}

static void tThread_T2_priority_inheritance(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (case_type == 1) {
		zassert_true(k_mutex_lock((struct k_mutex *)p1, K_FOREVER) == 0,
		      "access locked resource from spawn thread T2");

		k_mutex_unlock((struct k_mutex *)p1);
	} else if (case_type == 2 || case_type == 3) {
		zassert_false(k_mutex_lock((struct k_mutex *)p1,
				K_MSEC(100)) == 0,
				"T2 should not get the resource");
	} else {
		zassert_true(0, "should not be here!");
	}
}

static void tThread_lock_with_time_period(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_true(k_mutex_lock((struct k_mutex *)p1, K_FOREVER) == 0,
		      "access locked resource from spawn thread");

	/* This thread will hold mutex for 600 ms, then release it */
	k_sleep(K_MSEC(TIMEOUT + 100));

	k_mutex_unlock((struct k_mutex *)p1);
}

static void tThread_waiter(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* This thread participates in recursive locking tests */
	/* Wait for mutex to be released */
	zassert_true(k_mutex_lock((struct k_mutex *)p1, K_FOREVER) == 0,
			"Failed to get the test_mutex");

	/* keep the next waiter waiting for a while */
	thread_ret = TC_PASS;
	k_mutex_unlock((struct k_mutex *)p1);
}

/*test cases*/
/**
 * @brief Verify a mutex defined at compile time is ready for use.
 *
 * @details
 * A mutex created with K_MUTEX_DEFINE() must be fully initialized at boot:
 * unowned and immediately lockable without any run-time initialization
 * call. The mutex used here is touched by no other test, so it is
 * exercised exactly as the macro left it.
 *
 * Test steps:
 * - Lock the statically defined mutex with K_NO_WAIT.
 * - Unlock it.
 *
 * Expected result:
 * - Both operations succeed without any prior k_mutex_init() call.
 *
 * @ingroup kernel_mutex_tests
 * @see K_MUTEX_DEFINE
 */
ZTEST(mutex_api, test_mutex_define)
{
	/* usable at boot without any run-time initialization */
	zassert_equal(k_mutex_lock(&kmutex_define, K_NO_WAIT), 0);
	zassert_equal(k_mutex_unlock(&kmutex_define), 0);
}

/**
 * @brief Verify run-time initialization of a mutex.
 *
 * @details
 * k_mutex_init() must succeed and yield an unowned mutex that is
 * immediately lockable.
 *
 * Test steps:
 * - Initialize a mutex at run time and check the call succeeds.
 * - Lock it with K_NO_WAIT and unlock it.
 *
 * Expected result:
 * - Initialization returns 0 and the mutex is immediately usable.
 *
 * @ingroup kernel_mutex_tests
 * @see k_mutex_init()
 */
ZTEST(mutex_api, test_mutex_init)
{
	zassert_equal(k_mutex_init(&tmutex), 0);
	zassert_equal(k_mutex_lock(&tmutex, K_NO_WAIT), 0);
	zassert_equal(k_mutex_unlock(&tmutex), 0);
}

/**
 * @brief Verify reentrant locking with a waiter blocking forever.
 *
 * @details
 * A thread holds the mutex while a second thread blocks on it with K_FOREVER;
 * the waiter acquires the mutex once it is released. Exercised on both a
 * run-time initialized mutex and a compile-time K_MUTEX_DEFINE() mutex.
 *
 * @ingroup kernel_mutex_tests
 * @see k_mutex_init()
 * @see k_mutex_lock()
 * @see k_mutex_unlock()
 */
ZTEST_USER(mutex_api_1cpu, test_mutex_reent_lock_forever)
{
	/**TESTPOINT: test k_mutex_init mutex*/
	k_mutex_init(&tmutex);
	tmutex_test_lock(&tmutex, tThread_entry_lock_forever);
	k_thread_abort(&tdata);
	k_mutex_unlock(&tmutex);

	/**TESTPOINT: test K_MUTEX_DEFINE mutex*/
	tmutex_test_lock(&kmutex, tThread_entry_lock_forever);
	k_thread_abort(&tdata);
	k_mutex_unlock(&kmutex);
}

/**
 * @brief Verify locking a held mutex with K_NO_WAIT fails immediately.
 *
 * @details
 * While the mutex is held by another thread, a K_NO_WAIT lock attempt must
 * return without blocking. Exercised on a run-time and a K_MUTEX_DEFINE() mutex.
 *
 * @ingroup kernel_mutex_tests
 * @see k_mutex_lock()
 * @see k_mutex_unlock()
 */
ZTEST_USER(mutex_api, test_mutex_reent_lock_no_wait)
{
	/**TESTPOINT: test k_mutex_init mutex*/
	tmutex_test_lock(&tmutex, tThread_entry_lock_no_wait);
	k_mutex_unlock(&tmutex);

	/**TESTPOINT: test K_MUTEX_DEFINE mutex*/
	tmutex_test_lock(&kmutex, tThread_entry_lock_no_wait);
	k_mutex_unlock(&kmutex);
}

/**
 * @brief Verify locking a held mutex with a finite timeout times out.
 *
 * @details
 * While the mutex is held, a lock attempt with a finite timeout must fail once
 * the timeout elapses without the mutex being released.
 *
 * @ingroup kernel_mutex_tests
 * @see k_mutex_lock()
 * @see k_mutex_unlock()
 */
ZTEST_USER(mutex_api, test_mutex_reent_lock_timeout_fail)
{
	/**TESTPOINT: test k_mutex_init mutex*/
	tmutex_test_lock_timeout(&tmutex, tThread_entry_lock_timeout_fail);

	/**TESTPOINT: test K_MUTEX_DEFINE mutex*/
	tmutex_test_lock_timeout(&kmutex, tThread_entry_lock_no_wait);
}

/**
 * @brief Verify a timed lock succeeds once the mutex is released in time.
 *
 * @details
 * A lock attempt with a finite timeout must succeed when the holding thread
 * releases the mutex before the timeout elapses.
 *
 * @ingroup kernel_mutex_tests
 * @see k_mutex_lock()
 * @see k_mutex_unlock()
 */
ZTEST_USER(mutex_api_1cpu, test_mutex_reent_lock_timeout_pass)
{
	/**TESTPOINT: test k_mutex_init mutex*/
	tmutex_test_lock_timeout(&tmutex, tThread_entry_lock_timeout_pass);

	/**TESTPOINT: test K_MUTEX_DEFINE mutex*/
	tmutex_test_lock_timeout(&kmutex, tThread_entry_lock_no_wait);
}

/**
 * @brief Verify basic mutex lock and unlock.
 *
 * @details
 * Lock and then unlock the mutex from a single thread and confirm the
 * operations succeed, on both a run-time initialized mutex and a compile-time
 * K_MUTEX_DEFINE() mutex.
 *
 * @ingroup kernel_mutex_tests
 * @see k_mutex_init()
 * @see k_mutex_lock()
 * @see k_mutex_unlock()
 */
ZTEST_USER(mutex_api_1cpu, test_mutex_lock_unlock)
{
	/**TESTPOINT: test k_mutex_init mutex*/
	tmutex_test_lock_unlock(&tmutex);

	/**TESTPOINT: test K_MUTEX_DEFINE mutex*/
	tmutex_test_lock_unlock(&kmutex);
}

/**
 * @brief Test recursive mutex
 * @details To verify that getting a lock of a mutex already locked will
 * succeed and waiters will be unblocked only when the number of locks
 * reaches zero.
 * @ingroup kernel_mutex_tests
 */
ZTEST_USER(mutex_api, test_mutex_recursive)
{
	k_mutex_init(&tmutex);

	/**TESTPOINT: when mutex has no owner, we cannot unlock it */
	zassert_true(k_mutex_unlock(&tmutex) == -EINVAL,
			"fail: mutex has no owner");

	zassert_true(k_mutex_lock(&tmutex, K_NO_WAIT) == 0,
			"Failed to lock mutex");

	/**TESTPOINT: lock the mutex recursively */
	zassert_true(k_mutex_lock(&tmutex, K_NO_WAIT) == 0,
		"Failed to recursively lock mutex");

	thread_ret = TC_FAIL;
	/* Spawn a waiter thread */
	k_thread_create(&tdata3, tstack3, STACK_SIZE,
			tThread_waiter, &tmutex, NULL, NULL,
			K_PRIO_PREEMPT(12),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	zassert_true(thread_ret == TC_FAIL,
		"waiter thread should block on the recursively locked mutex");

	zassert_true(k_mutex_unlock(&tmutex) == 0, "fail to unlock");

	/**TESTPOINT: unlock the mutex recursively */
	zassert_true(thread_ret == TC_FAIL,
		"waiter thread should still block on the locked mutex");

	zassert_true(k_mutex_unlock(&tmutex) == 0, "fail to unlock");

	/* Give thread_waiter a chance to get the mutex */
	k_sleep(K_MSEC(1));

	/**TESTPOINT: waiter thread got the mutex */
	zassert_true(thread_ret == TC_PASS,
			"waiter thread can't take the mutex");
}

/**
 * @brief Test mutex's priority inheritance mechanism
 * @details To verify mutex provide priority inheritance to prevent priority
 * inversion, and there are 3 cases need to run.
 * The thread T1 hold the mutex first and cases list as below:
 * - case 1. When priority T2 > T1, priority inheritance happened.
 * - case 2. When priority T1 > T2, priority inheritance won't happened.
 * - case 3. When priority T2 > T3 > T1, priority inheritance happened but T2
 *   wait for timeout and T3 got the mutex.
 * @ingroup kernel_mutex_tests
 */
ZTEST_USER(mutex_api_1cpu, test_mutex_priority_inheritance)
{
	/**TESTPOINT: run test case 1, given priority T1 < T2 */
	k_mutex_init(&tmutex);

	/* we told thread which case runs now */
	case_type = 1;

	/* spawn a lower priority thread t1 for holding the mutex */
	k_thread_create(&tdata, tstack, STACK_SIZE,
		tThread_T1_priority_inheritance,
			&tmutex, &tdata, NULL,
			K_PRIO_PREEMPT(THREAD_LOW_PRIORITY),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* wait for spawn thread t1 to take action */
	k_msleep(TIMEOUT);

	/**TESTPOINT: The current thread does not own the mutex.*/
	zassert_true(k_mutex_unlock(&tmutex) == -EPERM,
			"fail: current thread does not own the mutex");

	/* spawn a higher priority thread t2 for holding the mutex */
	k_thread_create(&tdata2, tstack2, STACK_SIZE,
		tThread_T2_priority_inheritance,
			&tmutex, &tdata2, NULL,
			K_PRIO_PREEMPT(THREAD_HIGH_PRIORITY),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* wait for spawn thread t2 to take action */
	k_msleep(TIMEOUT+1000);

	/**TESTPOINT: run test case 2, given priority T1 > T2, this means
	 * priority inheritance won't happen.
	 */
	k_mutex_init(&tmutex);
	case_type = 2;

	/* spawn a lower priority thread t1 for holding the mutex */
	k_thread_create(&tdata, tstack, STACK_SIZE,
		tThread_T1_priority_inheritance,
			&tmutex, &tdata, NULL,
			K_PRIO_PREEMPT(THREAD_HIGH_PRIORITY),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* wait for spawn thread t1 to take action */
	k_msleep(TIMEOUT);

	/* spawn a higher priority thread t2 for holding the mutex */
	k_thread_create(&tdata2, tstack2, STACK_SIZE,
		tThread_T2_priority_inheritance,
			&tmutex, &tdata2, NULL,
			K_PRIO_PREEMPT(THREAD_LOW_PRIORITY),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* wait for spawn thread t2 to take action */
	k_msleep(TIMEOUT+1000);

	/**TESTPOINT: run test case 3, given priority T1 < T3 < T2, but t2 do
	 * not get mutex due to timeout.
	 */
	k_mutex_init(&tmutex);
	case_type = 3;

	/* spawn a lower priority thread t1 for holding the mutex */
	k_thread_create(&tdata, tstack, STACK_SIZE,
		tThread_T1_priority_inheritance,
			&tmutex, &tdata, NULL,
			K_PRIO_PREEMPT(THREAD_LOW_PRIORITY),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* wait for spawn thread t1 to take action */
	k_msleep(TIMEOUT);

	/* spawn a higher priority thread t2 for holding the mutex */
	k_thread_create(&tdata2, tstack2, STACK_SIZE,
		tThread_T2_priority_inheritance,
			&tmutex, &tdata2, NULL,
			K_PRIO_PREEMPT(THREAD_HIGH_PRIORITY),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* spawn a higher priority thread t3 for holding the mutex */
	k_thread_create(&tdata3, tstack3, STACK_SIZE,
		tThread_lock_with_time_period,
			&tmutex, &tdata3, NULL,
			K_PRIO_PREEMPT(THREAD_MID_PRIORITY),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* wait for spawn thread t2 and t3 to take action */
	k_msleep(TIMEOUT+1000);
}

static void tThread_mutex_lock_should_fail(void *p1, void *p2, void *p3)
{
	struct k_mutex *mutex = (struct k_mutex *)p1;
	k_timeout_t timeout = *(k_timeout_t *)p2;

	zassert_equal(-EAGAIN, k_mutex_lock(mutex, timeout), NULL);
}

/**
 * @brief Test fix for subtle race during priority inversion
 *
 * - A low priority thread (Tlow) locks mutex A.
 * - A high priority thread (Thigh) blocks on mutex A, boosting the priority
 *   of Tlow.
 * - Thigh times out waiting for mutex A.
 * - Before Thigh has a chance to execute, Tlow unlocks mutex A (which now
 *   has no owner) and drops its own priority.
 * - Thigh now gets a chance to execute and finds that it timed out, and
 *   then enters the block of code to lower the priority of the thread that
 *   owns mutex A (now nobody).
 * - Thigh tries to the dereference the owner of mutex A (which is nobody,
 *   and thus it is NULL). This leads to an exception.
 *
 * @ingroup kernel_mutex_tests
 *
 * @see k_mutex_lock()
 */
ZTEST(mutex_api_1cpu, test_mutex_timeout_race_during_priority_inversion)
{
	const int low_prio = 2, helper_prio = 1, high_prio = 0;

	static ZTEST_DMEM k_timeout_t timeout;

	k_mutex_init(&tmutex);

	/* Set our priority to the "low" value so the thread can preempt us */
	k_thread_priority_set(k_current_get(), low_prio);

	timeout = K_TIMEOUT_ABS_TICKS(k_uptime_ticks()
		+ CONFIG_TEST_MUTEX_API_THREAD_CREATE_TICKS);

	k_mutex_lock(&tmutex, K_FOREVER);

	/* This thread will run immediately, preempt us, and boost our priority */
	k_thread_create(&tdata, tstack, K_THREAD_STACK_SIZEOF(tstack),
			tThread_mutex_lock_should_fail, &tmutex, &timeout, NULL, helper_prio,
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* Now we wait for the same absolute timeout the thread is
	 * blocked on, so we wake up simultaneously.  But further
	 * boost our own priority so that we wake up first, creating
	 * the situation where the target thread sees both a timeout
	 * and an unlocked mutex simultaneously.
	 */
	k_thread_priority_set(k_current_get(), high_prio);
	k_sleep(timeout);

	k_mutex_unlock(&tmutex);
}

/* used only by the thread exit tests below */
static K_MUTEX_DEFINE(exit_mutex);
static K_MUTEX_DEFINE(exit_mutex2);
static K_SEM_DEFINE(exit_sem, 0, 1);
static int exit_waiter_ret;
static struct k_thread *exit_waiter_owner;

static void tThread_lock_and_exit(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	zassert_ok(k_mutex_lock((struct k_mutex *)p1, K_NO_WAIT));
	zassert_ok(k_mutex_lock((struct k_mutex *)p1, K_NO_WAIT));
	zassert_ok(k_mutex_lock((struct k_mutex *)p2, K_NO_WAIT));

	/* return with both mutexes held, the first one locked twice */
}

static void tThread_lock_and_sleep(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_ok(k_mutex_lock((struct k_mutex *)p1, K_NO_WAIT));
	k_sem_give(&exit_sem);

	/* hold the mutex until aborted */
	k_sleep(K_FOREVER);
}

static void tThread_lock_after_abort(void *p1, void *p2, void *p3)
{
	struct k_mutex *mutex = (struct k_mutex *)p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	exit_waiter_ret = k_mutex_lock(mutex, K_MSEC(TIMEOUT));
	if (exit_waiter_ret == 0) {
		exit_waiter_owner = mutex->owner;
		k_mutex_unlock(mutex);
	}
}

/**
 * @brief Verify a thread that exits holding mutexes releases them.
 *
 * @details
 * A thread locks one mutex twice and a second mutex once, then returns
 * from its entry function without unlocking either. Once the thread has
 * terminated, both mutexes must be unlocked and lockable by another thread.
 *
 * Test steps:
 * - Spawn a thread that locks the mutexes and returns, and join it.
 * - Lock both mutexes with K_NO_WAIT, then unlock them.
 *
 * Expected result:
 * - Both K_NO_WAIT locks succeed and the test thread becomes the owner,
 *   with a lock count of 1.
 *
 * @ingroup kernel_mutex_tests
 * @see k_mutex_lock()
 * @see k_thread_join()
 */
ZTEST(mutex_api_1cpu, test_mutex_released_on_thread_exit)
{
	k_mutex_init(&exit_mutex);
	k_mutex_init(&exit_mutex2);

	k_thread_create(&tdata, tstack, STACK_SIZE,
			tThread_lock_and_exit, &exit_mutex, &exit_mutex2, NULL,
			K_PRIO_PREEMPT(THREAD_HIGH_PRIORITY), 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&tdata, K_MSEC(TIMEOUT)));

	zassert_ok(k_mutex_lock(&exit_mutex, K_NO_WAIT),
		   "mutex still locked after its owner exited");
	zassert_equal(exit_mutex.owner, k_current_get());
	zassert_equal(exit_mutex.lock_count, 1);

	zassert_ok(k_mutex_lock(&exit_mutex2, K_NO_WAIT),
		   "mutex still locked after its owner exited");
	zassert_equal(exit_mutex2.owner, k_current_get());
	zassert_equal(exit_mutex2.lock_count, 1);

	zassert_ok(k_mutex_unlock(&exit_mutex2));
	zassert_ok(k_mutex_unlock(&exit_mutex));
}

/**
 * @brief Verify aborting a mutex owner hands the mutex to its waiter.
 *
 * @details
 * A thread holds a mutex while a second thread waits for it. Aborting the
 * owner must pass the mutex to the waiter, as unlocking it would.
 *
 * Test steps:
 * - Spawn a thread that locks the mutex and sleeps.
 * - Spawn a waiter that locks the mutex with a finite timeout.
 * - Abort the owner and join the waiter.
 *
 * Expected result:
 * - The waiter's lock succeeds with the waiter as the owner, and the
 *   mutex is unlocked once the waiter has released it.
 *
 * @ingroup kernel_mutex_tests
 * @see k_mutex_lock()
 * @see k_thread_abort()
 */
ZTEST(mutex_api_1cpu, test_mutex_handed_off_on_owner_abort)
{
	k_mutex_init(&exit_mutex);
	k_sem_reset(&exit_sem);
	exit_waiter_ret = -1;
	exit_waiter_owner = NULL;

	k_thread_create(&tdata, tstack, STACK_SIZE,
			tThread_lock_and_sleep, &exit_mutex, NULL, NULL,
			K_PRIO_PREEMPT(THREAD_LOW_PRIORITY), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&exit_sem, K_MSEC(TIMEOUT)));

	k_thread_create(&tdata2, tstack2, STACK_SIZE,
			tThread_lock_after_abort, &exit_mutex, NULL, NULL,
			K_PRIO_PREEMPT(THREAD_HIGH_PRIORITY), 0, K_NO_WAIT);

	/* let the waiter block on the mutex */
	k_sleep(K_MSEC(10));

	k_thread_abort(&tdata);
	zassert_ok(k_thread_join(&tdata2, K_MSEC(2 * TIMEOUT)));

	zassert_ok(exit_waiter_ret, "waiter did not get the mutex of the aborted owner");
	zassert_equal(exit_waiter_owner, &tdata2);
	zassert_is_null(exit_mutex.owner);
	zassert_equal(exit_mutex.lock_count, 0);
}

static void *mutex_api_tests_setup(void)
{
#ifdef CONFIG_USERSPACE
	k_thread_access_grant(k_current_get(), &tdata, &tstack, &tdata2,
				&tstack2, &tdata3, &tstack3, &kmutex,
				&tmutex);
#endif
	return NULL;
}

ZTEST_SUITE(mutex_api, NULL, mutex_api_tests_setup, NULL, NULL, NULL);
ZTEST_SUITE(mutex_api_1cpu, NULL, mutex_api_tests_setup,
			ztest_simple_1cpu_before, ztest_simple_1cpu_after, NULL);
