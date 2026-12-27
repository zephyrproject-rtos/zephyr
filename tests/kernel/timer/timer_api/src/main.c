/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <zephyr/ztest.h>
#include <zephyr/types.h>

/** Bookkeeping shared with the timer expiry/stop callbacks. */
struct timer_data {
	int expire_cnt;     /**< Number of times the expiry function ran. */
	int stop_cnt;       /**< Number of times the stop function ran. */
	int64_t timestamp;  /**< Uptime captured at the last expiry. */
};

#define DURATION 100
#define PERIOD 50
#define EXPIRE_TIMES 4
#define WITHIN_ERROR(var, target, epsilon) (llabs((int64_t) ((target) - (var))) <= (epsilon))

/* ms can be converted precisely to ticks only when a ms is exactly
 * represented by an integral number of ticks.  If the conversion is
 * not precise, then the reverse conversion of a difference in ms can
 * end up being off by a tick depending on the relative error between
 * the first and second ms conversion, and we need to adjust the
 * tolerance interval.
 */
#define INEXACT_MS_CONVERT ((CONFIG_SYS_CLOCK_TICKS_PER_SEC % MSEC_PER_SEC) != 0)

#if CONFIG_NRF_RTC_TIMER || CONFIG_NRF_GRTC_TIMER
/* On Nordic SOCs one or both of the tick and busy-wait clocks may
 * derive from sources that have slews that sum to +/- 13%.
 */
#define BUSY_TICK_SLEW_PPM 130000U
#else
/* On other platforms assume the clocks are perfectly aligned. */
#define BUSY_TICK_SLEW_PPM 0U
#endif
#define PPM_DIVISOR 1000000U

/* If the tick clock is faster or slower than the busywait clock the
 * remaining time for a partially elapsed timer in ticks will be
 * larger or smaller than expected by a value that depends on the slew
 * between the two clocks.  Produce a maximum error for a given
 * duration in microseconds.
 */
#define BUSY_SLEW_THRESHOLD_TICKS(_us)					\
	k_us_to_ticks_ceil32((_us) * (uint64_t)BUSY_TICK_SLEW_PPM	\
			     / PPM_DIVISOR)

static void duration_expire(struct k_timer *timer);
static void duration_stop(struct k_timer *timer);

/** TESTPOINT: init timer via K_TIMER_DEFINE */
K_TIMER_DEFINE(ktimer, duration_expire, duration_stop);

static struct k_timer duration_timer;
static struct k_timer period0_timer;
static struct k_timer expire_timer;
static struct k_timer sync_timer;
static struct k_timer periodicity_timer;
static struct k_timer status_timer;
static struct k_timer status_anytime_timer;
static struct k_timer status_stop_timer;
static struct k_timer status_sync_timer;
static struct k_timer remain_timer;
static struct k_timer overdue_timer;

static ZTEST_BMEM struct timer_data tdata;

#define TIMER_ASSERT(exp, tmr)			 \
	do {					 \
		if (!(exp)) {			 \
			k_timer_stop(tmr);	 \
			zassert_true(exp); \
		}				 \
	} while (0)

static void init_timer_data(void)
{
	tdata.expire_cnt = 0;
	tdata.stop_cnt = 0;

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_usleep(1); /* align to tick */
	}

	tdata.timestamp = k_uptime_get();
}

static bool interval_check(int64_t interval, int64_t desired)
{
	int64_t slop = INEXACT_MS_CONVERT ? 1 : 0;

	/* z_add_timeout() rounds up by one tick to guarantee "at least
	 * N ticks" -- that can push the first fire a whole tick past
	 * the nominal duration.
	 */
	slop += k_ticks_to_ms_ceil32(1);

	/* Tickless kernels will advance time inside of an ISR, so it
	 * is always possible (especially with high tick rates and
	 * slow CPUs) for us to arrive at the uptime check above too
	 * late to see a full period elapse before the next period.
	 * We can alias at both sides of the interval, so two
	 * one-ticks deltas (NOT one two-tick delta!)
	 */
	if (IS_ENABLED(CONFIG_TICKLESS_KERNEL)) {
		slop += 2 * k_ticks_to_ms_ceil32(1);
	}

	if (!WITHIN_ERROR(interval, desired, slop)) {
		return false;
	}

	return true;
}

/* entry routines */
static void duration_expire(struct k_timer *timer)
{
	/** TESTPOINT: expire function */
	int64_t interval = k_uptime_delta(&tdata.timestamp);

	tdata.expire_cnt++;
	if (tdata.expire_cnt == 1) {
		TIMER_ASSERT(interval_check(interval, DURATION), timer);
	} else {
		TIMER_ASSERT(interval_check(interval, PERIOD), timer);
	}

	if (tdata.expire_cnt >= EXPIRE_TIMES) {
		k_timer_stop(timer);
	}
}

static void duration_stop(struct k_timer *timer)
{
	tdata.stop_cnt++;
}

static void period0_expire(struct k_timer *timer)
{
	tdata.expire_cnt++;
}

static void status_expire(struct k_timer *timer)
{
	/** TESTPOINT: status get upon timer expired */
	TIMER_ASSERT(k_timer_status_get(timer) == 1, timer);
	/** TESTPOINT: remaining get upon timer expired */
	TIMER_ASSERT(k_timer_remaining_get(timer) >= PERIOD, timer);

	if (tdata.expire_cnt >= EXPIRE_TIMES) {
		k_timer_stop(timer);
	}
}

static void busy_wait_ms(int32_t ms)
{
	k_busy_wait(ms*1000);
}

static void status_stop(struct k_timer *timer)
{
	/** TESTPOINT: remaining get upon timer stopped */
	TIMER_ASSERT(k_timer_remaining_get(timer) == 0, timer);
}

/**
 * @brief Tests for the Timer kernel object
 * @defgroup kernel_timer_tests Timer
 * @ingroup all_tests
 * @{
 * @}
 */

/**
 * @brief Test duration and period of Timer
 *
 * Validates initial duration and period of timer.
 *
 * It initializes the timer with k_timer_init(), then starts the timer
 * using k_timer_start() with specific initial duration and period.
 * Stops the timer using k_timer_stop() and checks for proper completion
 * of duration and period.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_stop()
 * @see k_uptime_get()
 * @see k_busy_wait()
 */
ZTEST_USER(timer_api, test_timer_duration_period)
{
	init_timer_data();
	/** TESTPOINT: init timer via k_timer_init */
	k_timer_start(&duration_timer, K_MSEC(DURATION), K_MSEC(PERIOD));
	busy_wait_ms(DURATION + PERIOD * EXPIRE_TIMES + PERIOD / 2);
	/** TESTPOINT: check expire and stop times */
	TIMER_ASSERT(tdata.expire_cnt == EXPIRE_TIMES, &duration_timer);
	TIMER_ASSERT(tdata.stop_cnt == 1, &duration_timer);

	k_timer_start(&duration_timer, K_FOREVER, K_MSEC(PERIOD));
	TIMER_ASSERT(tdata.stop_cnt == 1, &duration_timer);
	/* cleanup environment */
	k_timer_stop(&duration_timer);
}

/**
 * @brief Verify run-time initialization of a timer.
 *
 * @details A timer initialized at run time with k_timer_init() must start
 * out inactive -- no expiries recorded and no time remaining -- and be
 * immediately usable: starting it as a one-shot invokes the expiry function
 * set at initialization, and stopping it while running invokes the stop
 * function set at initialization.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_stop()
 * @see k_timer_status_get()
 */
ZTEST(timer_api, test_timer_init_runtime)
{
	static struct k_timer runtime_timer;

	init_timer_data();
	k_timer_init(&runtime_timer, period0_expire, duration_stop);

	/* freshly initialized: inactive, no expiries */
	zassert_equal(k_timer_status_get(&runtime_timer), 0);
	zassert_equal(k_timer_remaining_get(&runtime_timer), 0);

	/* immediately usable as a one-shot timer, calling the expiry fn */
	k_timer_start(&runtime_timer, K_MSEC(DURATION), K_NO_WAIT);
	busy_wait_ms(DURATION + 50);
	zassert_equal(k_timer_status_get(&runtime_timer), 1);
	zassert_equal(tdata.expire_cnt, 1);
	zassert_equal(tdata.stop_cnt, 0);

	/* stopping the running timer calls the stop fn */
	k_timer_start(&runtime_timer, K_MSEC(DURATION), K_NO_WAIT);
	k_timer_stop(&runtime_timer);
	zassert_equal(tdata.stop_cnt, 1);
}

/**
 *
 * @brief Test restart the timer
 *
 * @details Validates initial duration and period of timer. Start the timer with
 * specific duration and period. Then starts the timer again, and check
 * the status of timer.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_stop()
 * @see k_uptime_get()
 * @see k_busy_wait()
 */
ZTEST_USER(timer_api, test_timer_restart)
{
	init_timer_data();
	k_timer_start(&status_anytime_timer, K_MSEC(DURATION),
		      K_MSEC(PERIOD));
	busy_wait_ms(DURATION + PERIOD * (EXPIRE_TIMES - 1) + PERIOD / 2);

	/** TESTPOINT: restart the timer */
	k_timer_start(&status_anytime_timer, K_MSEC(DURATION),
		      K_MSEC(PERIOD));
	/* Restart timer, timer's status is reset to zero */
	TIMER_ASSERT(k_timer_status_get(&status_anytime_timer) == 0,
		     &status_anytime_timer);

	/* cleanup environment */
	k_timer_stop(&status_anytime_timer);
}


/**
 * @brief Test Timer with zero period value
 *
 * Validates initial timer duration, keeping timer period to zero.
 * Basically, acting as one-shot timer.
 * It initializes the timer with k_timer_init(), then starts the timer
 * using k_timer_start() with specific initial duration and period as
 * zero. Stops the timer using k_timer_stop() and checks for proper
 * completion.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_stop()
 * @see k_uptime_get()
 * @see k_busy_wait()
 */
ZTEST_USER(timer_api, test_timer_period_0)
{
	init_timer_data();
	/** TESTPOINT: set period 0 */
	k_timer_start(&period0_timer,
		      K_TICKS(k_ms_to_ticks_floor32(DURATION)
			      - BUSY_SLEW_THRESHOLD_TICKS(DURATION
							  * USEC_PER_MSEC)),
		      K_NO_WAIT);
	/* Need to wait at least 2 durations to ensure one-shot behavior. */
	busy_wait_ms(2 * DURATION + 1);

	/** TESTPOINT: ensure it is one-shot timer */
	TIMER_ASSERT((tdata.expire_cnt == 1)
		     || (INEXACT_MS_CONVERT
			 && (tdata.expire_cnt == 0)), &period0_timer);
	TIMER_ASSERT(tdata.stop_cnt == 0, &period0_timer);

	/* cleanup environment */
	k_timer_stop(&period0_timer);
}

/**
 * @brief Test Timer with K_FOREVER period value
 *
 * Validates initial timer duration, keeping timer period to K_FOREVER.
 * Basically, acting as one-shot timer.
 * It initializes the timer with k_timer_init(), then starts the timer
 * using k_timer_start() with specific initial duration and period as
 * zero. Stops the timer using k_timer_stop() and checks for proper
 * completion.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_stop()
 * @see k_uptime_get()
 * @see k_busy_wait()
 */
ZTEST_USER(timer_api, test_timer_period_k_forever)
{
	init_timer_data();
	/** TESTPOINT: set period 0 */
	k_timer_start(
		&period0_timer,
		K_TICKS(k_ms_to_ticks_floor32(DURATION) -
			BUSY_SLEW_THRESHOLD_TICKS(DURATION * USEC_PER_MSEC)),
		K_FOREVER);
	tdata.timestamp = k_uptime_get();

	/* Need to wait at least 2 durations to ensure one-shot behavior. */
	busy_wait_ms(2 * DURATION + 1);

	/** TESTPOINT: ensure it is one-shot timer */
	TIMER_ASSERT((tdata.expire_cnt == 1) ||
			     (INEXACT_MS_CONVERT && (tdata.expire_cnt == 0)),
		     &period0_timer);
	TIMER_ASSERT(tdata.stop_cnt == 0, &period0_timer);

	/* cleanup environment */
	k_timer_stop(&period0_timer);
}

/**
 * @brief Verify that a timer started with an absolute period expires once.
 *
 * @details
 * The period of a timer is an interval and an absolute timeout is not a
 * valid one. k_timer_start() handles it as K_FOREVER, so the timer is a
 * one-shot timer and does not expire again at the ticks that follow.
 *
 * Test steps:
 * - Start a timer with a relative duration and an absolute timeout as period.
 * - Wait for three times the duration.
 *
 * Expected result:
 * - The expiry function ran once and the timer is stopped.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_start()
 * @see K_TIMEOUT_ABS_TICKS
 */
ZTEST_USER(timer_api, test_timer_period_absolute)
{
#ifndef CONFIG_TIMEOUT_64BIT
	ztest_test_skip();
#else
	k_ticks_t remaining;

	init_timer_data();
	k_timer_start(
		&period0_timer, K_MSEC(DURATION),
		K_TIMEOUT_ABS_TICKS(k_uptime_ticks() + k_ms_to_ticks_ceil64(DURATION + PERIOD)));

	busy_wait_ms(3 * DURATION);

	remaining = k_timer_remaining_ticks(&period0_timer);
	TIMER_ASSERT(tdata.expire_cnt == 1, &period0_timer);
	TIMER_ASSERT(remaining == 0, &period0_timer);

	k_timer_stop(&period0_timer);
#endif
}

/**
 * @brief Test Timer without any timer expiry callback function
 *
 * Validates timer without any expiry_fn(set to NULL). expiry_fn() is a
 * function that is invoked each time the timer expires.
 *
 * It initializes the timer with k_timer_init(), then starts the timer
 * using k_timer_start(). Stops the timer using k_timer_stop() and
 * checks for expire_cnt to zero, as expiry_fn was not defined at all.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_stop()
 * @see k_uptime_get()
 * @see k_busy_wait()
 */
ZTEST_USER(timer_api, test_timer_expirefn_null)
{
	init_timer_data();
	/** TESTPOINT: expire function NULL */
	k_timer_start(&expire_timer, K_MSEC(DURATION), K_MSEC(PERIOD));
	busy_wait_ms(DURATION + PERIOD * EXPIRE_TIMES + PERIOD / 2);

	k_timer_stop(&expire_timer);
	/** TESTPOINT: expire handler is not invoked */
	TIMER_ASSERT(tdata.expire_cnt == 0, &expire_timer);
	/** TESTPOINT: stop handler is invoked */
	TIMER_ASSERT(tdata.stop_cnt == 1, &expire_timer);

	/** TESTPOINT: stopping a stopped timer does not invoke the stop handler */
	k_timer_stop(&expire_timer);
	TIMER_ASSERT(tdata.stop_cnt == 1, &expire_timer);
}

/* Wait for the next expiration of an OS timer tick, to synchronize
 * test start
 */
static void tick_sync(void)
{
	k_timer_start(&sync_timer, K_NO_WAIT, K_MSEC(1));
	k_timer_status_sync(&sync_timer);
	k_timer_stop(&sync_timer);
}

/**
 * @brief Test to check timer periodicity
 *
 * Timer test to check for the predictability with which the timer
 * expires depending on the period configured.
 *
 * It initializes the timer with k_timer_init(), then starts the timer
 * using k_timer_start() with specific period. It resets the timer’s
 * status to zero with k_timer_status_sync and identifies the delta
 * between each timer expiry to check for the timer expiration period
 * correctness. Finally, stops the timer using k_timer_stop().
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_status_sync()
 * @see k_timer_stop()
 * @see k_uptime_get()
 * @see k_uptime_delta()
 */
ZTEST_USER(timer_api, test_timer_periodicity)
{
	uint64_t period_ms = k_ticks_to_ms_floor64(k_ms_to_ticks_ceil32(PERIOD));
	int64_t delta;

	/* Start at a tick boundary, otherwise a tick expiring between
	 * the unlocked (and unlockable) start/uptime/sync steps below
	 * will throw off the math.
	 */
	tick_sync();

	init_timer_data();
	/** TESTPOINT: set duration 0 */
	k_timer_start(&periodicity_timer, K_NO_WAIT, K_MSEC(PERIOD));

	/* clear the expiration that would have happened due to
	 * whatever duration that was set. Since timer is likely
	 * to fire before call to k_timer_status_sync(), we have
	 * to synchronize twice to ensure that the timestamp will
	 * be fetched as soon as possible after timer firing.
	 */
	k_timer_status_sync(&periodicity_timer);
	k_timer_status_sync(&periodicity_timer);
	tdata.timestamp = k_uptime_get();

	for (int i = 0; i < EXPIRE_TIMES; i++) {
		/** TESTPOINT: expired times returned by status sync */
		TIMER_ASSERT(k_timer_status_sync(&periodicity_timer) == 1,
			     &periodicity_timer);

		delta = k_uptime_delta(&tdata.timestamp);

		/** TESTPOINT: check if timer fired within 1ms of the
		 *  expected period (firing time).
		 *
		 * Please note, that expected firing time is not the
		 * one requested, as the kernel uses the ticks to manage
		 * time. The actual period will be equal to [tick time]
		 * multiplied by k_ms_to_ticks_ceil32(PERIOD).
		 *
		 * In the case of inexact conversion the delta will
		 * occasionally be one less than the expected number.
		 */
		TIMER_ASSERT(WITHIN_ERROR(delta, period_ms, 1)
			     || (INEXACT_MS_CONVERT
				 && (delta == period_ms - 1)),
			     &periodicity_timer);
	}

	/* cleanup environment */
	k_timer_stop(&periodicity_timer);
}

/**
 * @brief Test Timer status and time remaining before next expiry
 *
 * Timer test to validate timer status and next trigger expiry time
 *
 * It initializes the timer with k_timer_init(), then starts the timer
 * using k_timer_start() and checks for timer current status with
 * k_timer_status_get() and remaining time before next expiry using
 * k_timer_remaining_get(). Stops the timer using k_timer_stop().
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_status_get()
 * @see k_timer_remaining_get()
 * @see k_timer_stop()
 */
ZTEST_USER(timer_api, test_timer_status_get)
{
	init_timer_data();
	k_timer_start(&status_timer, K_MSEC(DURATION), K_MSEC(PERIOD));
	/** TESTPOINT: status get upon timer starts */
	TIMER_ASSERT(k_timer_status_get(&status_timer) == 0, &status_timer);
	/** TESTPOINT: remaining get upon timer starts */
	TIMER_ASSERT(k_timer_remaining_get(&status_timer) >= DURATION / 2,
		     &status_timer);

	/* cleanup environment */
	k_timer_stop(&status_timer);
}

/**
 * @brief Test Timer status randomly after certain duration
 *
 * Validate timer status function using k_timer_status_get().
 *
 * It initializes the timer with k_timer_init(), then starts the timer
 * using k_timer_start() with specific initial duration and period.
 * Checks for timer status randomly after certain duration.
 * Stops the timer using k_timer_stop().
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_status_get()
 * @see k_timer_stop()
 * @see k_busy_wait()
 */
ZTEST_USER(timer_api, test_timer_status_get_anytime)
{
	init_timer_data();
	k_timer_start(&status_anytime_timer, K_MSEC(DURATION),
		      K_MSEC(PERIOD));
	busy_wait_ms(DURATION + PERIOD * (EXPIRE_TIMES - 1) + PERIOD / 2);

	/** TESTPOINT: status get at any time */
	TIMER_ASSERT(k_timer_status_get(&status_anytime_timer) == EXPIRE_TIMES,
		     &status_anytime_timer);
	busy_wait_ms(PERIOD);
	TIMER_ASSERT(k_timer_status_get(&status_anytime_timer) == 1,
		     &status_anytime_timer);

	/* cleanup environment */
	k_timer_stop(&status_anytime_timer);
}

/**
 * @brief Test timer status preserved across a stop
 *
 * Validate that stopping a running timer does not discard the expirations
 * accumulated so far, so k_timer_status_get() still reports them after
 * the stop.
 *
 * It starts a periodic timer, busy-waits for a known number of
 * expirations, stops the timer and only then reads the status.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_start()
 * @see k_timer_stop()
 * @see k_timer_status_get()
 * @see k_busy_wait()
 */
ZTEST_USER(timer_api, test_timer_status_preserved_by_stop)
{
	init_timer_data();
	k_timer_start(&status_stop_timer, K_MSEC(DURATION), K_MSEC(PERIOD));
	busy_wait_ms(DURATION + PERIOD * (EXPIRE_TIMES - 1) + PERIOD / 2);

	k_timer_stop(&status_stop_timer);

	/** TESTPOINT: the expiration count survives the stop */
	TIMER_ASSERT(k_timer_status_get(&status_stop_timer) == EXPIRE_TIMES, &status_stop_timer);
}

/**
 * @brief Test Timer thread synchronization
 *
 * Validate thread synchronization by blocking the calling thread until
 * the timer expires.
 *
 * It initializes the timer with k_timer_init(), then starts the timer
 * using k_timer_start() and checks timer status with
 * k_timer_status_sync() for thread synchronization with expiry count.
 * Stops the timer using k_timer_stop.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_status_sync()
 * @see k_timer_stop()
 */
ZTEST_USER(timer_api, test_timer_status_sync)
{
	init_timer_data();
	k_timer_start(&status_sync_timer, K_MSEC(DURATION), K_MSEC(PERIOD));

	for (int i = 0; i < EXPIRE_TIMES; i++) {
		/** TESTPOINT: check timer not expire */
		TIMER_ASSERT(tdata.expire_cnt == i, &status_sync_timer);
		/** TESTPOINT: expired times returned by status sync */
		TIMER_ASSERT(k_timer_status_sync(&status_sync_timer) == 1,
			     &status_sync_timer);
		/** TESTPOINT: check timer not expire */
		TIMER_ASSERT(tdata.expire_cnt == (i + 1), &status_sync_timer);
	}

	init_timer_data();
	k_timer_start(&status_sync_timer, K_MSEC(DURATION), K_MSEC(PERIOD));
	busy_wait_ms(PERIOD*2);
	zassert_true(k_timer_status_sync(&status_sync_timer));

	/* cleanup environment */
	k_timer_stop(&status_sync_timer);
	zassert_false(k_timer_status_sync(&status_sync_timer));
}

/**
 * @brief Test statically defined Timer init
 *
 * Validate statically defined timer init using K_TIMER_DEFINE
 *
 * It creates prototype of K_TIMER_DEFINE to statically define timer
 * init and starts the timer with k_timer_start() with specific initial
 * duration and period. Stops the timer using k_timer_stop() and checks
 * for proper completion of duration and period.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_start()
 * @see K_TIMER_DEFINE()
 * @see k_timer_stop()
 * @see k_uptime_get()
 * @see k_busy_wait()
 */
ZTEST_USER(timer_api, test_timer_k_define)
{
	init_timer_data();
	/** TESTPOINT: init timer via k_timer_init */
	k_timer_start(&ktimer, K_MSEC(DURATION), K_MSEC(PERIOD));
	busy_wait_ms(DURATION + PERIOD * EXPIRE_TIMES + PERIOD / 2);

	/** TESTPOINT: check expire and stop times */
	TIMER_ASSERT(tdata.expire_cnt == EXPIRE_TIMES, &ktimer);
	TIMER_ASSERT(tdata.stop_cnt == 1, &ktimer);

	/* cleanup environment */
	k_timer_stop(&ktimer);

	init_timer_data();
	/** TESTPOINT: init timer via k_timer_init */
	k_timer_start(&ktimer, K_MSEC(DURATION), K_MSEC(PERIOD));

	/* Call the k_timer_start() again to make sure that
	 * the initial timeout request gets cancelled and new
	 * one will get added.
	 */
	busy_wait_ms(DURATION / 2);
	k_timer_start(&ktimer, K_MSEC(DURATION), K_MSEC(PERIOD));
	tdata.timestamp = k_uptime_get();
	busy_wait_ms(DURATION + PERIOD * EXPIRE_TIMES + PERIOD / 2);

	/** TESTPOINT: check expire and stop times */
	TIMER_ASSERT(tdata.expire_cnt == EXPIRE_TIMES, &ktimer);
	TIMER_ASSERT(tdata.stop_cnt == 1, &ktimer);

	/* cleanup environment */
	k_timer_stop(&ktimer);
}

static void user_data_timer_handler(struct k_timer *timer);

K_TIMER_DEFINE(timer0, user_data_timer_handler, NULL);
K_TIMER_DEFINE(timer1, user_data_timer_handler, NULL);
K_TIMER_DEFINE(timer2, user_data_timer_handler, NULL);
K_TIMER_DEFINE(timer3, user_data_timer_handler, NULL);
K_TIMER_DEFINE(timer4, user_data_timer_handler, NULL);

static ZTEST_DMEM struct k_timer *user_data_timer[5] = {
	&timer0, &timer1, &timer2, &timer3, &timer4
};

static const intptr_t user_data[5] = { 0x1337, 0xbabe, 0xd00d, 0xdeaf, 0xfade };

static ZTEST_BMEM int user_data_correct[5];

static void user_data_timer_handler(struct k_timer *timer)
{
	int timer_num = timer == user_data_timer[0] ? 0 :
			timer == user_data_timer[1] ? 1 :
			timer == user_data_timer[2] ? 2 :
			timer == user_data_timer[3] ? 3 :
			timer == user_data_timer[4] ? 4 : -1;

	if (timer_num == -1) {
		return;
	}

	intptr_t data_retrieved = (intptr_t)k_timer_user_data_get(timer);

	user_data_correct[timer_num] = user_data[timer_num] == data_retrieved;
}

/**
 * @brief Test user-specific data associated with timer
 *
 * Validate user-specific data associated with timer
 *
 * It creates prototype of K_TIMER_DEFINE and starts the timer using
 * k_timer_start() with specific initial duration, along with associated
 * user data using k_timer_user_data_set and k_timer_user_data_get().
 * Stops the timer using k_timer_stop() and checks for correct data
 * retrieval after timer completion.
 *
 * @ingroup kernel_timer_tests
 *
 * @see K_TIMER_DEFINE()
 * @see k_timer_user_data_set()
 * @see k_timer_start()
 * @see k_timer_user_data_get()
 * @see k_timer_stop()
 */
ZTEST_USER(timer_api, test_timer_user_data)
{
	int ii;

	for (ii = 0; ii < 5; ii++) {
		intptr_t check;

		k_timer_user_data_set(user_data_timer[ii],
				      (void *)user_data[ii]);
		check = (intptr_t)k_timer_user_data_get(user_data_timer[ii]);

		zassert_true(check == user_data[ii]);
	}

	for (ii = 0; ii < 5; ii++) {
		k_timer_start(user_data_timer[ii], K_MSEC(50 + ii * 50),
			      K_NO_WAIT);
	}

	uint32_t wait_ms = 50 * ii + 50;

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_msleep(wait_ms);
	} else {
		uint32_t wait_us = 1000 * wait_ms;

		k_busy_wait(wait_us + (wait_us * BUSY_TICK_SLEW_PPM) / PPM_DIVISOR);
	}

	for (ii = 0; ii < 5; ii++) {
		k_timer_stop(user_data_timer[ii]);
	}

	for (ii = 0; ii < 5; ii++) {
		zassert_true(user_data_correct[ii]);
	}
}

/**
 * @brief Test accuracy of k_timer_remaining_get()
 *
 * Validate countdown of time to expiration
 *
 * Starts a timer, busy-waits for half the DURATION, then checks the
 * remaining time to expiration and stops the timer. The remaining time
 * should reflect the passage of at least the busy-wait interval.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_init()
 * @see k_timer_start()
 * @see k_timer_stop()
 * @see k_timer_remaining_get()
 */

ZTEST_USER(timer_api, test_timer_remaining)
{
	uint32_t target_rem_ticks = k_ms_to_ticks_ceil32(DURATION / 2);
	uint32_t rem_ms, rem_ticks, exp_ticks, max_rem_ticks;
	uint32_t latency_ticks;
	int32_t delta_ticks;
	uint32_t slew_ticks;
	uint64_t now;

	/* Test is running in a user space thread so there is an additional latency
	 * involved in executing k_busy_wait and k_timer_remaining_ticks. Due
	 * to that latency, returned ticks won't be exact as expected even if
	 * k_busy_wait is running using the same clock source as the system clock.
	 * If system clock frequency is low (e.g. 100Hz) 1 tick will be enough but
	 * for cases where clock frequency is much higher we need to accept higher
	 * deviation (in ticks). Arbitrary value of 100 us processing overhead is used.
	 */
	latency_ticks = k_us_to_ticks_ceil32(100);

	init_timer_data();
	k_timer_start(&remain_timer, K_MSEC(DURATION), K_NO_WAIT);
	busy_wait_ms(DURATION / 2);
	rem_ticks = k_timer_remaining_ticks(&remain_timer);
	now = k_uptime_ticks();
	rem_ms = k_timer_remaining_get(&remain_timer);
	exp_ticks = k_timer_expires_ticks(&remain_timer);
	k_timer_stop(&remain_timer);
	TIMER_ASSERT(tdata.expire_cnt == 0, &remain_timer);
	TIMER_ASSERT(tdata.stop_cnt == 1, &remain_timer);

	/*
	 * The timer expires DURATION, rounded up to whole ticks, plus one
	 * tick for the partial tick it was started in. At least DURATION / 2,
	 * rounded down to whole ticks, has elapsed since then, and
	 * k_timer_remaining_get() rounds the rest up to the next ms. At a
	 * 1024 Hz tick rate that is 103 + 1 - 51 = 53 ticks, or 52 ms.
	 */
	max_rem_ticks = k_ms_to_ticks_ceil32(DURATION) + 1U -
			k_ms_to_ticks_floor32(DURATION / 2);
	zassert_true(rem_ms <= k_ticks_to_ms_ceil32(max_rem_ticks),
		     "remaining %u ms, expected at most %u ms", rem_ms,
		     k_ticks_to_ms_ceil32(max_rem_ticks));

	/* We stopped half way through the wait, so the remaining ticks
	 * should match the half duration converted to ticks. That is
	 * target_rem_ticks, k_ms_to_ticks_ceil32(DURATION / 2). Halving
	 * the full duration in ticks would not do: it truncates when
	 * DURATION / 2 is not a whole number of ticks (at a 2048 Hz tick
	 * rate the full duration rounds to 205 ticks, half of which floors
	 * to 102 while ceil(50 ms) is 103). Allow the larger of the
	 * busy-wait clock skew and the read latency.
	 */
	delta_ticks = (int32_t)(rem_ticks - target_rem_ticks);
	slew_ticks = BUSY_SLEW_THRESHOLD_TICKS(DURATION * USEC_PER_MSEC / 2U);
	zassert_true(abs(delta_ticks) <= MAX(slew_ticks, latency_ticks),
		     "tick/busy slew %d larger than test threshold %u",
		     delta_ticks, slew_ticks);

	/* k_timer_expires_ticks() returns the absolute expiry tick, so
	 * "now" plus the remaining ticks must land on it. This checks the
	 * three queries agree; it is not another half-way check, so neither
	 * the duration nor the busy-wait slew enter into it.
	 *
	 * rem_ticks, now and exp_ticks are read in three separate syscalls.
	 * exp_ticks is invariant over time, but "now" can only have advanced
	 * past the rem_ticks sample, so (exp_ticks - now) is at most rem_ticks
	 * and falls short of it by at most the read latency.
	 */
	zassert_between_inclusive((int64_t)rem_ticks -
				  ((int64_t)exp_ticks - (int64_t)now),
				  0, latency_ticks, NULL);
}

/**
 * @brief Overdue timers must report 0 remaining ticks, not a wrapped value
 *
 * Start a 1-tick timer, then hold IRQs and busy-wait so announce cannot
 * run while time still advances. Remaining ticks must saturate at 0.
 *
 * @ingroup kernel_timer_tests
 *
 * @see k_timer_remaining_ticks()
 */
ZTEST(timer_api, test_timer_remaining_overdue)
{
	k_ticks_t rem;
	k_ticks_t expires;
	int64_t t1;
	unsigned int key;

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_usleep(1); /* align to tick */
	}

	k_timer_start(&overdue_timer, K_TICKS(1), K_NO_WAIT);

	key = irq_lock();
	k_busy_wait(k_ticks_to_us_ceil32(3));
	t1 = k_uptime_ticks();
	expires = k_timer_expires_ticks(&overdue_timer);
	rem = k_timer_remaining_ticks(&overdue_timer);
	k_timer_stop(&overdue_timer);
	irq_unlock(key);

	zassume_true(t1 > expires, "busy wait did not overshoot the timeout");
	zassert_equal(rem, 0, "overdue remaining was %lld", (long long)rem);
}

/**
 * @brief Test absolute timeouts
 *
 * @details Where 64-bit timeouts are enabled, verify that a timeout specified
 * as an absolute point in time (via K_TIMEOUT_ABS_*) yields the expected
 * remaining time until expiry.
 *
 * @ingroup kernel_timer_tests
 * @see K_TIMEOUT_ABS_TICKS
 * @see k_timer_remaining_ticks()
 */
ZTEST_USER(timer_api, test_timeout_abs)
{
#ifdef CONFIG_TIMEOUT_64BIT
	const uint64_t exp_ms = 10000000;
	uint64_t rem_ticks;
	uint64_t exp_ticks = k_ms_to_ticks_ceil64(exp_ms);
	k_timeout_t t = K_TIMEOUT_ABS_TICKS(exp_ticks), t2;
	uint64_t t0, t1;
	uint32_t rpt;

	/* Ensure second alignment for K_TIMEOUT_ABS_SEC */
	zassert_true(exp_ms % MSEC_PER_SEC == 0);

	/* Check K_TIMEOUT_ABS_TICKS() and Z_IS_TIMEOUT_RELATIVE macros */
	t2 = K_NO_WAIT;
	zassert_true(Z_IS_TIMEOUT_RELATIVE(t2));
	t2 = K_TICKS(1);
	zassert_true(Z_IS_TIMEOUT_RELATIVE(t2));
	t2 = K_TICKS(INT64_MAX-1);
	zassert_true(Z_IS_TIMEOUT_RELATIVE(t2));
	t2 = K_TICKS(INT64_MAX);
	zassert_true(Z_IS_TIMEOUT_RELATIVE(t2));

	zassert_false(Z_IS_TIMEOUT_RELATIVE(t));
	t2 = K_TIMEOUT_ABS_TICKS(1);
	zassert_false(Z_IS_TIMEOUT_RELATIVE(t2));
	t2 = K_TIMEOUT_ABS_TICKS(INT64_MAX-1);
	zassert_false(Z_IS_TIMEOUT_RELATIVE(t2));

	/* Check when INT64_MAX passed to K_TIMEOUT_ABS_TICKS(), with
	 * both a literal and variable argument.
	 */
	t2 = K_TIMEOUT_ABS_TICKS(INT64_MAX);
	zassert_false(Z_IS_TIMEOUT_RELATIVE(t2));

	uint64_t max_int64 = INT64_MAX;

	t2 = K_TIMEOUT_ABS_TICKS(max_int64);
	zassert_false(Z_IS_TIMEOUT_RELATIVE(t2));

	/* Check the other generator macros to make sure they produce
	 * the same (whiteboxed) converted values
	 */
	t2 = K_TIMEOUT_ABS_SEC(exp_ms / MSEC_PER_SEC);
	zassert_true(t2.ticks == t.ticks);

	t2 = K_TIMEOUT_ABS_MS(exp_ms);
	zassert_true(t2.ticks == t.ticks);

	t2 = K_TIMEOUT_ABS_US(USEC_PER_MSEC * exp_ms);
	zassert_true(t2.ticks == t.ticks);

	t2 = K_TIMEOUT_ABS_NS(NSEC_PER_MSEC * exp_ms);
	zassert_true(t2.ticks == t.ticks);

	t2 = K_TIMEOUT_ABS_CYC(k_ms_to_cyc_ceil64(exp_ms));
	zassert_true(t2.ticks == t.ticks);

	/* Now set the timeout and make sure the expiration time is
	 * correct vs. current time.  Tick units and tick alignment
	 * makes this math exact, no slop is needed.  Note that time
	 * is advancing always, so we add a retry condition to be sure
	 * that a tick advance did not happen between our reads of
	 * "now" and "expires".
	 */
	init_timer_data();
	k_timer_start(&remain_timer, t, K_FOREVER);

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_usleep(1);
	}

	/* Attempt to read rem_ticks and a known point in time. If that is not possible,
	 * due to target being slow and system clock being fast, then use known tick range to
	 * validate rem_ticks.
	 */
	rpt = 4;
	do {
		t0 = k_uptime_ticks();
		rem_ticks = k_timer_remaining_ticks(&remain_timer);
		t1 = k_uptime_ticks();
		rpt--;
	} while ((t0 != t1) && (rpt > 0));

	if (t0 == t1) {
		zassert_true(t0 + rem_ticks == exp_ticks,
		     "Wrong remaining: now %lld rem %lld expires %lld (%lld)",
		     t0, rem_ticks, exp_ticks, t0 + rem_ticks - exp_ticks);
	} else {
		zassert_true(IN_RANGE(exp_ticks, t0 + rem_ticks, t1 + rem_ticks),
		     "Wrong remaining: now %lld-%lld rem %lld expires %lld",
		     t0, t1, rem_ticks, exp_ticks);
	}


	k_timer_stop(&remain_timer);

	/* Rerun test with t set to INT64_MAX. K_TIMEOUT_ABS_TICKS()
	 * should adjust the abs timeout to INT64_MAX-1 because the negative
	 * range used for absolute timeouts needs to reserve -1 for
	 * K_TIMEOUT_FOREVER.
	 */
	init_timer_data();
	exp_ticks = INT64_MAX - 1;
	k_timer_start(&remain_timer, K_TIMEOUT_ABS_TICKS(INT64_MAX), K_FOREVER);

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_usleep(1);
	}

	/* Attempt to read rem_ticks and a known point in time. If that is not possible,
	 * due to target being slow and system clock being fast, then use known tick range to
	 * validate rem_ticks.
	 */
	rpt = 4;
	do {
		t0 = k_uptime_ticks();
		rem_ticks = k_timer_remaining_ticks(&remain_timer);
		t1 = k_uptime_ticks();
		rpt--;
	} while ((t0 != t1) && (rpt > 0));

	if (t0 == t1) {
		zassert_true(t0 + rem_ticks == exp_ticks,
		     "Wrong remaining: now %lld rem %lld expires %lld (%lld)",
		     t0, rem_ticks, exp_ticks, t0 + rem_ticks - exp_ticks);
	} else {
		zassert_true(IN_RANGE(exp_ticks, t0 + rem_ticks, t1 + rem_ticks),
		     "Wrong remaining: now %lld-%lld rem %lld expires %lld",
		     t0, t1, rem_ticks, exp_ticks);
	}

	k_timer_stop(&remain_timer);

#endif
}

/**
 * @brief Test sleeping until an absolute deadline
 *
 * @details Verify that k_sleep() with an absolute timeout (K_TIMEOUT_ABS_TICKS)
 * wakes the thread at the requested tick-aligned point in time.
 *
 * @ingroup kernel_timer_tests
 * @see k_sleep()
 * @see K_TIMEOUT_ABS_TICKS
 */
ZTEST_USER(timer_api, test_sleep_abs)
{
#ifndef CONFIG_TIMEOUT_64BIT
	ztest_test_skip();
#else
	if (!IS_ENABLED(CONFIG_MULTITHREADING)) {
		/* k_sleep is not supported when multithreading is off. */
		return;
	}

	const int sleep_ticks = 50;
	int64_t start, end;

	k_usleep(1); /* tick align */

	start = k_uptime_ticks();
	k_sleep(K_TIMEOUT_ABS_TICKS(start + sleep_ticks));
	end = k_uptime_ticks();

	/* Systems with very high tick rates, slow idle resume, or QEMU
	 * timing instability can occasionally take more than a tick to
	 * return from k_sleep().
	 *
	 * The Xilinx QEMU, used to emulate the ZynqMP and Versal platforms,
	 * is particularly unstable in terms of timing and can be several
	 * ticks late waking from sleep.
	 */
	k_ticks_t late = end - (start + sleep_ticks);
#if defined(CONFIG_SOC_XILINX_ZYNQMP) || defined(CONFIG_SOC_VERSAL_RPU)
	/* QEMU timing instability requires larger margin */
	int slop = MAX(10, k_us_to_ticks_ceil32(1000));
#else
	int slop = MAX(2, k_us_to_ticks_ceil32(250));
#endif

	zassert_true(late >= 0 && late <= slop,
		     "expected wakeup at %lld, got %lld (late %lld)",
		     start + sleep_ticks, end, late);

	/* Let's test that an absolute delay awakes at the correct time
	 * even if the system did not get some ticks announcements
	 */
	int tickless_wait = 5;

	start = end;
	k_busy_wait(k_ticks_to_us_ceil32(tickless_wait));
	/* We expect to not have got <tickless_wait> tick announcements,
	 * as there is currently nothing scheduled
	 */
	k_sleep(K_TIMEOUT_ABS_TICKS(start + sleep_ticks));
	end = k_uptime_ticks();
	late = end - (start + sleep_ticks);

	zassert_true(late >= 0 && late <= slop,
		     "expected wakeup at %lld, got %lld (late %lld)",
		     start + sleep_ticks, end, late);
#endif
}

static struct k_timer isr_ctx_timer;
static volatile bool isr_ctx_expiry_ran;
static volatile bool isr_ctx_expiry_in_isr;

static void isr_ctx_expire(struct k_timer *timer)
{
	isr_ctx_expiry_in_isr = k_is_in_isr();
	isr_ctx_expiry_ran = true;
}

/**
 * @brief Test that a timer expiry function runs in interrupt context
 *
 * @ingroup kernel_timer_tests
 *
 * @details Start a one-shot timer whose expiry callback records, via
 * k_is_in_isr(), whether it executes in interrupt context. After the timer has
 * expired, verify the callback ran and that it observed itself running in
 * interrupt context.
 *
 * @see k_timer_start()
 * @see k_is_in_isr()
 */
ZTEST(timer_api, test_timer_expiry_in_isr)
{
	isr_ctx_expiry_ran = false;
	isr_ctx_expiry_in_isr = false;

	k_timer_init(&isr_ctx_timer, isr_ctx_expire, NULL);
	k_timer_start(&isr_ctx_timer, K_MSEC(DURATION), K_NO_WAIT);

	/* Wait long enough for the one-shot timer to expire. */
	k_msleep(DURATION * 2);

	zassert_true(isr_ctx_expiry_ran,
		     "timer expiry function did not run");
	zassert_true(isr_ctx_expiry_in_isr,
		     "timer expiry function did not run in interrupt context");

	k_timer_stop(&isr_ctx_timer);
}

static struct k_timer cleanup_timer;

/**
 * @brief Test releasing the resources associated with a timer
 *
 * @ingroup kernel_timer_tests
 *
 * @details Start and stop a timer so it has no pending waiters, then call
 * k_timer_cleanup() and verify it succeeds (returns 0), indicating the timer's
 * resources may be released.
 *
 * @see k_timer_cleanup()
 */
ZTEST(timer_api, test_timer_cleanup)
{
	k_timer_init(&cleanup_timer, NULL, NULL);
	k_timer_start(&cleanup_timer, K_MSEC(DURATION), K_NO_WAIT);
	k_timer_stop(&cleanup_timer);

	/* No threads are waiting on the timer, so cleanup must succeed. */
	zassert_equal(k_timer_cleanup(&cleanup_timer), 0,
		      "cleanup of an idle timer should succeed");
}

#if defined(CONFIG_MULTITHREADING)
static struct k_timer cleanup_pending_timer;
static struct k_thread cleanup_thread;
static K_THREAD_STACK_DEFINE(cleanup_stack, 512 + CONFIG_TEST_EXTRA_STACK_SIZE);
static K_SEM_DEFINE(cleanup_started, 0, 1);
static void cleanup_waiter(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&cleanup_started);
	/* Block on the timer's wait queue. The timer is armed far in the
	 * future, so this thread stays pending until the timer is stopped.
	 */
	k_timer_status_sync(&cleanup_pending_timer);
}
#endif

/**
 * @brief Test cleaning up a timer that still has waiting threads
 *
 * @ingroup kernel_timer_tests
 *
 * @details Arm a timer with a far-future expiry and have a separate thread
 * block on it via k_timer_status_sync(). While that thread is pending on the
 * timer, call k_timer_cleanup() and verify it returns -EAGAIN, indicating the
 * cleanup could not be performed. Then stop the timer to release the waiter.
 *
 * @see k_timer_cleanup()
 * @see k_timer_status_sync()
 */
ZTEST(timer_api, test_timer_cleanup_pending)
{
#if !defined(CONFIG_MULTITHREADING)
	ztest_test_skip();
#else
	k_timer_init(&cleanup_pending_timer, NULL, NULL);
	/* Far-future one-shot: the timeout stays active but does not fire,
	 * so a thread synchronizing on it pends on the timer's wait queue.
	 */
	k_timer_start(&cleanup_pending_timer, K_SECONDS(3600), K_NO_WAIT);

	k_tid_t tid = k_thread_create(&cleanup_thread, cleanup_stack,
				      K_THREAD_STACK_SIZEOF(cleanup_stack),
				      cleanup_waiter, NULL, NULL, NULL,
				      K_HIGHEST_THREAD_PRIO, 0, K_NO_WAIT);

	k_sem_take(&cleanup_started, K_FOREVER);
	/* Give the waiter time to reach k_timer_status_sync() and pend. */
	k_msleep(10);

	/* A thread is pending on the timer, so cleanup must be refused. */
	zassert_equal(k_timer_cleanup(&cleanup_pending_timer), -EAGAIN,
		      "cleanup with a pending waiter should return -EAGAIN");

	/* Release the waiter and join it. */
	k_timer_stop(&cleanup_pending_timer);
	k_thread_join(tid, K_FOREVER);
#endif
}

static void timer_init(struct k_timer *timer, k_timer_expiry_t expiry_fn,
		       k_timer_stop_t stop_fn)
{
	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_object_access_grant(timer, k_current_get());
	}

	k_timer_init(timer, expiry_fn, stop_fn);
}

void *setup_timer_api(void)
{
	timer_init(&duration_timer, duration_expire, duration_stop);
	timer_init(&period0_timer, period0_expire, NULL);
	timer_init(&expire_timer, NULL, duration_stop);
	timer_init(&sync_timer, NULL, NULL);
	timer_init(&periodicity_timer, NULL, NULL);
	timer_init(&status_timer, status_expire, status_stop);
	timer_init(&status_anytime_timer, NULL, NULL);
	timer_init(&status_stop_timer, NULL, NULL);
	timer_init(&status_sync_timer, duration_expire, duration_stop);
	timer_init(&remain_timer, duration_expire, duration_stop);
	timer_init(&overdue_timer, NULL, NULL);

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_thread_access_grant(k_current_get(), &ktimer, &timer0, &timer1,
			      &timer2, &timer3, &timer4);
	}

	return NULL;
}

ZTEST_SUITE(timer_api, NULL, setup_timer_api, NULL, NULL, NULL);
