/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <zephyr/ztest.h>
#include <zephyr/logging/log.h>

#define SECS_TO_SLEEP  2
#define DURATION_SECS  1
#define DURATION_NSECS 0
#define PERIOD_SECS    0
#define PERIOD_NSECS   100000000

#define TEST_SIGNAL_VAL SIGTSTP

LOG_MODULE_REGISTER(timer_test);

static int exp_count;
static timer_t timerid = -1;

void handler(union sigval val)
{
	++exp_count;
	LOG_DBG("Handler Signal value %d for %d times", val.sival_int, exp_count);
	zassert_equal(val.sival_int, TEST_SIGNAL_VAL);
}

void test_timer(clockid_t clock_id, int sigev_notify)
{
	struct sigevent sig = {0};
	struct itimerspec value, ovalue;
	struct timespec ts, te;
	int64_t nsecs_elapsed, secs_elapsed;

	exp_count = 0;
	sig.sigev_notify = sigev_notify;
	sig.sigev_notify_function = handler;
	sig.sigev_value.sival_int = TEST_SIGNAL_VAL;

	/*TESTPOINT: Check if timer is created successfully*/
	zassert_ok(timer_create(clock_id, &sig, &timerid));

	value.it_value.tv_sec = DURATION_SECS;
	value.it_value.tv_nsec = DURATION_NSECS;
	value.it_interval.tv_sec = PERIOD_SECS;
	value.it_interval.tv_nsec = PERIOD_NSECS;
	zassert_ok(timer_settime(timerid, 0, &value, &ovalue));
	usleep(100 * USEC_PER_MSEC);
	/*TESTPOINT: Check if timer has started successfully*/
	zassert_ok(timer_gettime(timerid, &value));

	LOG_DBG("Timer fires every %d secs and  %d nsecs", (int)value.it_interval.tv_sec,
		(int)value.it_interval.tv_nsec);
	LOG_DBG("Time remaining to fire %d secs and  %d nsecs", (int)value.it_value.tv_sec,
		(int)value.it_value.tv_nsec);

	clock_gettime(clock_id, &ts);
	sleep(SECS_TO_SLEEP);
	clock_gettime(clock_id, &te);

	if (te.tv_nsec >= ts.tv_nsec) {
		secs_elapsed = te.tv_sec - ts.tv_sec;
		nsecs_elapsed = te.tv_nsec - ts.tv_nsec;
	} else {
		nsecs_elapsed = NSEC_PER_SEC + te.tv_nsec - ts.tv_nsec;
		secs_elapsed = (te.tv_sec - ts.tv_sec - 1);
	}

	uint64_t elapsed = secs_elapsed * NSEC_PER_SEC + nsecs_elapsed;
	uint64_t first_sig = value.it_value.tv_sec * NSEC_PER_SEC + value.it_value.tv_nsec;
	uint64_t sig_interval = value.it_interval.tv_sec * NSEC_PER_SEC + value.it_interval.tv_nsec;
	int expected_signal_count = (elapsed - first_sig) / sig_interval + 1;

	/*TESTPOINT: Check if POSIX timer test passed*/
	zassert_within(exp_count, expected_signal_count, 1, "POSIX timer test has failed %i != %i",
		       exp_count, expected_signal_count);
}

ZTEST(posix_timers, test_CLOCK_REALTIME__SIGEV_SIGNAL)
{
	test_timer(CLOCK_REALTIME, SIGEV_SIGNAL);
}

ZTEST(posix_timers, test_CLOCK_REALTIME__SIGEV_THREAD)
{
	test_timer(CLOCK_REALTIME, SIGEV_THREAD);
}

ZTEST(posix_timers, test_CLOCK_MONOTONIC__SIGEV_SIGNAL)
{
	test_timer(CLOCK_MONOTONIC, SIGEV_SIGNAL);
}

ZTEST(posix_timers, test_CLOCK_MONOTONIC__SIGEV_THREAD)
{
	test_timer(CLOCK_MONOTONIC, SIGEV_THREAD);
}

ZTEST(posix_timers, test_timer_overrun)
{
	struct sigevent sig = {0};
	struct itimerspec value;

	sig.sigev_notify = SIGEV_NONE;

	zassert_ok(timer_create(CLOCK_MONOTONIC, &sig, &timerid));

	/* Overrun count must be 0 before any timer expiration */
	zassert_equal(timer_getoverrun(timerid), 0, "Overrun count should be 0 before expiration");

	/* Set the timer to expire every 500 milliseconds */
	value.it_interval.tv_sec = 0;
	value.it_interval.tv_nsec = 500000000;
	value.it_value.tv_sec = 0;
	value.it_value.tv_nsec = 500000000;
	zassert_ok(timer_settime(timerid, 0, &value, NULL));
	k_sleep(K_MSEC(2500));

	zassert_equal(timer_getoverrun(timerid), 4, "Number of overruns is incorrect");

	/* Subsequent call must return 0 since overruns were already reported */
	zassert_equal(timer_getoverrun(timerid), 0,
		      "Consecutive timer_getoverrun() call should return 0");
}

ZTEST(posix_timers, test_timer_invalid_params)
{
	struct sigevent sig = {0};
	struct itimerspec value;

	sig.sigev_notify = SIGEV_NONE;

	zassert_ok(timer_create(CLOCK_MONOTONIC, &sig, &timerid));

	/* timer_getoverrun with NULL timer */
	errno = 0;
	zassert_equal(timer_getoverrun((timer_t)0), -1);
	zassert_equal(errno, EINVAL);

	/* timer_gettime with NULL timer */
	errno = 0;
	zassert_equal(timer_gettime((timer_t)0, &value), -1);
	zassert_equal(errno, EINVAL);

	/* timer_gettime with NULL its */
	errno = 0;
	zassert_equal(timer_gettime(timerid, NULL), -1);
	zassert_equal(errno, EINVAL);

	/* timer_settime with NULL timer */
	value.it_interval.tv_sec = 0;
	value.it_interval.tv_nsec = 0;
	value.it_value.tv_sec = 1;
	value.it_value.tv_nsec = 0;
	errno = 0;
	zassert_equal(timer_settime((timer_t)0, 0, &value, NULL), -1);
	zassert_equal(errno, EINVAL);

	/* timer_settime with NULL value */
	errno = 0;
	zassert_equal(timer_settime(timerid, 0, NULL, NULL), -1);
	zassert_equal(errno, EINVAL);

	/* timer_settime with invalid flags */
	errno = 0;
	zassert_equal(timer_settime(timerid, ~TIMER_ABSTIME, &value, NULL), -1);
	zassert_equal(errno, EINVAL);

	/* timer_settime with negative it_value.tv_sec */
	value.it_value.tv_sec = -1;
	errno = 0;
	zassert_equal(timer_settime(timerid, 0, &value, NULL), -1);
	zassert_equal(errno, EINVAL);

	/* timer_settime with negative it_interval.tv_sec */
	value.it_value.tv_sec = 1;
	value.it_interval.tv_sec = -1;
	errno = 0;
	zassert_equal(timer_settime(timerid, 0, &value, NULL), -1);
	zassert_equal(errno, EINVAL);
}

ZTEST(posix_timers, test_one_shot__SIGEV_SIGNAL)
{
	struct sigevent sig = {0};
	struct itimerspec value;

	exp_count = 0;
	sig.sigev_notify = SIGEV_SIGNAL;
	sig.sigev_notify_function = handler;
	sig.sigev_value.sival_int = TEST_SIGNAL_VAL;

	zassert_ok(timer_create(CLOCK_MONOTONIC, &sig, &timerid));

	/*Set the timer to expire only once*/
	value.it_interval.tv_sec = 0;
	value.it_interval.tv_nsec = 0;
	value.it_value.tv_sec = 0;
	value.it_value.tv_nsec = 100 * NSEC_PER_MSEC;
	zassert_ok(timer_settime(timerid, 0, &value, NULL));
	k_sleep(K_MSEC(300));

	zassert_equal(exp_count, 1, "Number of expiry is incorrect");
}

ZTEST(posix_timers, test_TIMER_ABSTIME_reference_clock)
{
	struct sigevent sig = {0};
	struct itimerspec value;
	struct timespec now;

	exp_count = 0;
	sig.sigev_notify = SIGEV_SIGNAL;
	sig.sigev_notify_function = handler;
	sig.sigev_value.sival_int = TEST_SIGNAL_VAL;

	zassert_ok(timer_create(CLOCK_MONOTONIC, &sig, &timerid));

	/*Set a 2-second relative timer to prime k_timer_remaining_get()*/
	value.it_interval.tv_sec = 0;
	value.it_interval.tv_nsec = 0;
	value.it_value.tv_sec = 2;
	value.it_value.tv_nsec = 0;
	zassert_ok(timer_settime(timerid, 0, &value, NULL));

	/*Re-arm immediately with TIMER_ABSTIME for now + 200 ms*/
	zassert_ok(clock_gettime(CLOCK_MONOTONIC, &now));
	value.it_interval.tv_sec = 0;
	value.it_interval.tv_nsec = 0;
	value.it_value.tv_sec = now.tv_sec;
	value.it_value.tv_nsec = now.tv_nsec + 200 * NSEC_PER_MSEC;
	if (value.it_value.tv_nsec >= NSEC_PER_SEC) {
		value.it_value.tv_sec++;
		value.it_value.tv_nsec -= NSEC_PER_SEC;
	}
	zassert_ok(timer_settime(timerid, TIMER_ABSTIME, &value, NULL));

	/*Verify the timer has not fired before the absolute expiry*/
	k_sleep(K_MSEC(100));
	zassert_equal(exp_count, 0, "TIMER_ABSTIME fired too early");

	/*Verify the timer fired after the absolute expiry*/
	k_sleep(K_MSEC(300));
	zassert_equal(exp_count, 1, "TIMER_ABSTIME fired %d times, expected 1", exp_count);
}

ZTEST(posix_timers, test_TIMER_ABSTIME_large_timeout)
{
	struct sigevent sig = {0};
	struct itimerspec value;
	struct timespec ref, orig;

	exp_count = 0;
	sig.sigev_notify = SIGEV_SIGNAL;
	sig.sigev_notify_function = handler;
	sig.sigev_value.sival_int = TEST_SIGNAL_VAL;

	zassert_ok(timer_create(CLOCK_REALTIME, &sig, &timerid));

	/*
	 * TIMER_ABSTIME at a large CLOCK_REALTIME value with a 5 s offset.
	 * Guards two timeout conversion bugs on 32-bit time_t toolchains:
	 * - uint32 truncation: storing absolute milliseconds in a uint32_t
	 *   instead of the relative wait from timespec_to_timeoutms()
	 * - time_t overflow: tv_sec * NSEC_PER_SEC wraps in 32-bit math
	 *   unless widened to int64_t before scaling (needs a multi-second
	 *   offset; same-second offsets cancel in the subtraction)
	 * After 2 s the timer must still be pending; after 5.5 s it must
	 * have fired once.
	 */
	zassert_ok(clock_gettime(CLOCK_REALTIME, &orig));
	ref.tv_sec = 1700000000;
	ref.tv_nsec = 0;
	zassert_ok(clock_settime(CLOCK_REALTIME, &ref));

	/* Set TIMER_ABSTIME to ref + 5 s */
	value.it_interval.tv_sec = 0;
	value.it_interval.tv_nsec = 0;
	value.it_value.tv_sec = ref.tv_sec + 5;
	value.it_value.tv_nsec = 0;
	zassert_ok(timer_settime(timerid, TIMER_ABSTIME, &value, NULL));
	zassert_ok(clock_settime(CLOCK_REALTIME, &orig));

	/* A broken build fires early; a correct 5 s timeout has not fired yet */
	k_sleep(K_MSEC(2000));
	zassert_equal(exp_count, 0, "TIMER_ABSTIME fired too early: tv_sec overflow not widened");

	/* A correct build fires exactly once at the 5 s absolute expiry */
	k_sleep(K_MSEC(3500));
	zassert_equal(exp_count, 1, "TIMER_ABSTIME fired %d times, expected 1", exp_count);
}

static atomic_t in_handler;
static atomic_t handler_calls;
static atomic_t helper_done;
static atomic_t helper_quit;
static K_SEM_DEFINE(helper_sem, 0, 1);
static struct k_thread helper_thread;
static K_THREAD_STACK_DEFINE(helper_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);

static void busy_handler(union sigval val)
{
	ARG_UNUSED(val);

	atomic_set(&in_handler, 1);
	atomic_inc(&handler_calls);
	k_busy_wait(USEC_PER_MSEC);
	atomic_set(&in_handler, 0);
}

struct helper_args {
	const struct itimerspec *value;
	int create_ret;
	int settime_ret;
};

/* Create and arm a timer when asked, so that it usually expires on this thread's CPU. */
static void timer_start_helper(void *p1, void *p2, void *p3)
{
	struct helper_args *args = p1;
	struct sigevent sig = {
		.sigev_notify = SIGEV_SIGNAL,
		.sigev_notify_function = busy_handler,
	};

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_sem_take(&helper_sem, K_FOREVER);
		if (atomic_get(&helper_quit) != 0) {
			break;
		}

		args->create_ret = timer_create(CLOCK_MONOTONIC, &sig, &timerid);
		args->settime_ret = -1;
		if (args->create_ret == 0) {
			args->settime_ret = timer_settime(timerid, 0, args->value, NULL);
		}
		atomic_set(&helper_done, 1);
	}
}

ZTEST(posix_timers, test_timer_delete_waits_for_handler)
{
	static const struct itimerspec periodic = {
		.it_value.tv_nsec = NSEC_PER_MSEC,
		.it_interval.tv_nsec = NSEC_PER_MSEC,
	};
	static const struct itimerspec oneshot = {
		.it_value.tv_nsec = NSEC_PER_MSEC,
	};
	struct helper_args args;
	bool still_running = false;
	int seen_periodic = 0;
	int seen_oneshot = 0;
	atomic_val_t calls;
	bool is_periodic;
	int64_t end;
	int ret = 0;

	if (!IS_ENABLED(CONFIG_SMP) || (arch_num_cpus() < 2)) {
		ztest_test_skip();
	}

	atomic_clear(&helper_quit);
	k_thread_create(&helper_thread, helper_stack, K_THREAD_STACK_SIZEOF(helper_stack),
			timer_start_helper, &args, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	for (int i = 0; i < 20; i++) {
		is_periodic = (i % 2) == 0;
		args.value = is_periodic ? &periodic : &oneshot;
		atomic_clear(&helper_done);
		k_sem_give(&helper_sem);

		/* Delete the timer while its expiry function runs on another CPU. */
		end = k_uptime_get() + 100;
		while ((atomic_get(&helper_done) == 0) && (k_uptime_get() < end)) {
		}
		while ((atomic_get(&in_handler) == 0) && (k_uptime_get() < end)) {
		}

		if (atomic_get(&in_handler) != 0) {
			if (is_periodic) {
				seen_periodic++;
			} else {
				seen_oneshot++;
			}
		}

		/* The helper thread has not run yet; let it arm the timer. */
		while (atomic_get(&helper_done) == 0) {
			k_msleep(1);
		}
		if ((args.create_ret != 0) || (args.settime_ret != 0)) {
			break;
		}

		ret = timer_delete(timerid);
		if (ret == 0) {
			timerid = -1;
		}
		still_running = atomic_get(&in_handler) != 0;
		if ((ret != 0) || still_running) {
			break;
		}
	}

	atomic_set(&helper_quit, 1);
	k_sem_give(&helper_sem);
	k_thread_join(&helper_thread, K_FOREVER);

	zassert_ok(args.create_ret);
	zassert_ok(args.settime_ret);
	zassert_ok(ret);
	zassert_false(still_running, "expiry function still running after timer_delete()");

	calls = atomic_get(&handler_calls);
	k_msleep(20);
	zassert_equal(atomic_get(&handler_calls), calls,
		      "expiry function called after timer_delete()");

	TC_PRINT("handler seen: periodic %d/10, one-shot %d/10\n", seen_periodic, seen_oneshot);

	if ((seen_periodic + seen_oneshot) == 0) {
		ztest_test_skip();
	}
}

ZTEST(posix_timers, test_timer_create_null_evp)
{
	struct itimerspec value, ovalue;

	zassert_ok(timer_create(CLOCK_MONOTONIC, NULL, &timerid));
	zassert_not_equal(timerid, -1);

	/* Arm one-shot timer with short expiration (50 ms) */
	value.it_interval.tv_sec = 0;
	value.it_interval.tv_nsec = 0;
	value.it_value.tv_sec = 0;
	value.it_value.tv_nsec = 50 * NSEC_PER_MSEC;
	zassert_ok(timer_settime(timerid, 0, &value, &ovalue));

	/* Verify remaining time is initially non-zero */
	zassert_ok(timer_gettime(timerid, &value));
	zassert_true(value.it_value.tv_sec > 0 || value.it_value.tv_nsec > 0);

	/* Wait for timer expiration */
	k_sleep(K_MSEC(100));

	/*
	 * Under IEEE Std 1003.1-2017, NULL evp defaults to SIGEV_SIGNAL/SIGALRM.
	 * Asynchronous signal delivery is not yet implemented in Zephyr,
	 * so verify observable expiration state via timer_gettime().
	 */
	zassert_ok(timer_gettime(timerid, &value));
	zassert_equal(value.it_value.tv_sec, 0);
	zassert_equal(value.it_value.tv_nsec, 0);

	/* Verify timer delete succeeds */
	zassert_ok(timer_delete(timerid));
	timerid = -1;
}

ZTEST(posix_timers, test_timer_create_invalid_params)
{
	timer_t tid;

	/* Null timerid must fail with EINVAL */
	zassert_equal(timer_create(CLOCK_MONOTONIC, NULL, NULL), -1);
	zassert_equal(errno, EINVAL);

	/* Invalid clockid must fail with EINVAL */
	zassert_equal(timer_create((clockid_t)-1, NULL, &tid), -1);
	zassert_equal(errno, EINVAL);

	zassert_equal(timer_create((clockid_t)9999, NULL, &tid), -1);
	zassert_equal(errno, EINVAL);
}

static void after(void *arg)
{
	ARG_UNUSED(arg);

	if (timerid != -1) {
		(void)timer_delete(timerid);
		timerid = -1;
	}
}

ZTEST_SUITE(posix_timers, NULL, NULL, NULL, after, NULL);
