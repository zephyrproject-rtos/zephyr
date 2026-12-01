/*
 * Copyright (c) 2022 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>

/**
 * @addtogroup sys_util_tests
 * @{
 */

/**
 * @brief Test wait_for works as expected with typical use cases
 *
 * @see WAIT_FOR()
 */

ZTEST(sys_util, test_wait_for)
{
	uint32_t start, end, expected;
	int i = 0;

	zassert_true(WAIT_FOR(true, 0, NULL), "true, no wait, NULL");
	zassert_true(WAIT_FOR(true, 0, k_yield()), "true, no wait, yield");
	zassert_false(WAIT_FOR(false, 0, k_yield()), "false, no wait, yield");
	zassert_true(WAIT_FOR(true, 1, k_yield()), "true, 1usec, yield");
	zassert_false(WAIT_FOR(false, 1, k_yield()), "false, 1usec, yield");
	zassert_true(WAIT_FOR(true, 1000, k_yield()), "true, 1msec, yield");

	WAIT_FOR(++i == 2, 1000, NULL);
	zassert_equal(i, 2);

	expected = 1000*(sys_clock_hw_cycles_per_sec()/USEC_PER_SEC);
	start = k_cycle_get_32();
	zassert_false(WAIT_FOR(false, 1000, k_yield()), "true, 1msec, yield");
	end = k_cycle_get_32();
	zassert_true(end-start >= expected, "wait for 1ms");
}

static bool wait_for_preempted_expr(int *cnt, int target_cnt, uint32_t busy_wait_us)
{
	k_busy_wait(busy_wait_us);
	return ++(*cnt) == target_cnt;
}

/**
 * @brief Test wait_for re-evaluates expr on timeout after preemption
 *
 * @see WAIT_FOR()
 */
ZTEST(sys_util, test_wait_for_preempted)
{
	const uint32_t timeout_us = 100;
	const uint32_t preempt_us = timeout_us * 2;
	int i = 0;

	zassert_true(WAIT_FOR(wait_for_preempted_expr(&i, 2, preempt_us), timeout_us, NULL));
	zassert_equal(i, 2);

	i = 0;
	zassert_false(WAIT_FOR(wait_for_preempted_expr(&i, 3, preempt_us), timeout_us, NULL));
	zassert_equal(i, 2);
}

static int wait_for_timepoint_delays;

static void wait_for_timepoint_delay(void)
{
	wait_for_timepoint_delays++;
	k_yield();
}

/**
 * @brief Test WAIT_FOR_TIMEPOINT works as expected with typical use cases
 *
 * @see WAIT_FOR_TIMEPOINT()
 */
ZTEST(sys_util, test_wait_for_timepoint)
{
	k_timepoint_t expired = sys_timepoint_calc(K_NO_WAIT);
	k_timepoint_t forever = sys_timepoint_calc(K_FOREVER);
	k_timepoint_t end;
	int i = 0;

	zassert_true(WAIT_FOR_TIMEPOINT(true, expired, NULL), "true, expired, NULL");
	zassert_true(WAIT_FOR_TIMEPOINT(true, forever, k_yield()), "true, forever, yield");
	zassert_true(WAIT_FOR_TIMEPOINT(true, sys_timepoint_calc(K_MSEC(1)), k_yield()),
		     "true, 1msec, yield");

	/* An expired timepoint still evaluates the expression exactly once */
	zassert_false(WAIT_FOR_TIMEPOINT(++i == 0, expired, k_yield()), "false, expired, yield");
	zassert_equal(i, 1);

	/* Polls until the expression is true, delaying between each attempt */
	i = 0;
	wait_for_timepoint_delays = 0;
	zassert_true(WAIT_FOR_TIMEPOINT(++i == 3, forever, wait_for_timepoint_delay()));
	zassert_equal(i, 3);
	zassert_equal(wait_for_timepoint_delays, 2);

	/* Times out at the timepoint, not before */
	end = sys_timepoint_calc(K_MSEC(1));
	zassert_false(WAIT_FOR_TIMEPOINT(false, end, k_yield()), "false, 1msec, yield");
	zassert_true(sys_timepoint_expired(end), "returned before the timepoint");
}

/**
 * @brief Test WAIT_FOR_TIMEPOINT re-evaluates expr on expiry after preemption
 *
 * @see WAIT_FOR_TIMEPOINT()
 */
ZTEST(sys_util, test_wait_for_timepoint_preempted)
{
	/* The expression takes longer than the time remaining to the timepoint */
	const uint32_t preempt_us = k_ticks_to_us_ceil32(3);
	k_timepoint_t end = sys_timepoint_calc(K_TICKS(2));
	int i = 0;

	zassert_true(WAIT_FOR_TIMEPOINT(wait_for_preempted_expr(&i, 2, preempt_us), end, NULL));
	zassert_equal(i, 2);

	i = 0;
	end = sys_timepoint_calc(K_TICKS(2));
	zassert_false(WAIT_FOR_TIMEPOINT(wait_for_preempted_expr(&i, 3, preempt_us), end, NULL));
	zassert_equal(i, 2);
}

/**
 * @brief Test NUM_VA_ARGS works as expected with typical use cases
 *
 * @see NUM_VA_ARGS()
 */

ZTEST(sys_util, test_NUM_VA_ARGS)
{
	zassert_equal(0, NUM_VA_ARGS());
	zassert_equal(1, NUM_VA_ARGS(_1));
	zassert_equal(2, NUM_VA_ARGS(_1, _2));
	/* support up to 63 args */
	zassert_equal(63, NUM_VA_ARGS(LISTIFY(63, ~, (,))));
}

/**
 * @brief Test NUM_VA_ARGS_LESS_1 works as expected with typical use cases
 *
 * @see NUM_VA_ARGS_LESS_1()
 */

ZTEST(sys_util, test_NUM_VA_ARGS_LESS_1)
{
	zassert_equal(0, NUM_VA_ARGS_LESS_1());
	zassert_equal(0, NUM_VA_ARGS_LESS_1(_1));
	zassert_equal(1, NUM_VA_ARGS_LESS_1(_1, _2));
	/* support up to 64 args */
	zassert_equal(63, NUM_VA_ARGS_LESS_1(LISTIFY(64, ~, (,))));
}

/**
 * @brief Test WRITE_BIT works as expected with typical use cases
 *
 * @see WRITE_BIT()
 */
ZTEST(sys_util, test_WRITE_BIT)
{
	uint64_t bit_field = 0;

	for (size_t i = 0; i < 64; i++) {
		WRITE_BIT(bit_field, i, true);
		zassert_true(IS_BIT_SET(bit_field, i), "Bit %zu not set, but it shall.", i);
		WRITE_BIT(bit_field, i, false);
		zassert_false(IS_BIT_SET(bit_field, i), "Bit %zu set, but it shall not.", i);
	}
}
/**
 * @}
 */


/**
 * @defgroup sys_util_tests Sys Util Tests
 * @ingroup all_tests
 * @{
 * @}
 */

ZTEST(sys_util, test_gcd_mixed_sign)
{
	int32_t a = -12;
	uint32_t b = 8;

	zexpect_equal(sys_gcd(0U, -15), 15U);
	zexpect_equal(sys_gcd(-15, 0U), 15U);
	zexpect_equal(sys_gcd(0, UINT32_MAX), UINT32_MAX);
	zexpect_equal(sys_gcd(UINT32_MAX, 0), UINT32_MAX);
	zexpect_equal(sys_gcd(15U, -15), 15U);
	zexpect_equal(sys_gcd(-15, 15U), 15U);
	zexpect_equal(sys_gcd(INT32_MIN, UINT32_MAX), 1U);
	zexpect_equal(sys_gcd(UINT32_MAX, INT32_MIN), 1U);
	zexpect_equal(sys_gcd(a++, b++), 4U);
	zexpect_equal(a, -11);
	zexpect_equal(b, 9U);
}

ZTEST(sys_util, test_lcm_mixed_sign)
{
	int32_t a = -12;
	uint32_t b = 8;

	zexpect_equal(sys_lcm(5U, -15), 15U);
	zexpect_equal(sys_lcm(-15, 5U), 15U);
	zexpect_equal(sys_lcm(1, UINT32_MAX), UINT32_MAX);
	zexpect_equal(sys_lcm(UINT32_MAX, 1), UINT32_MAX);
	zexpect_equal(sys_lcm(0U, -15), 0U);
	zexpect_equal(sys_lcm(-15, 0U), 0U);
	zexpect_equal(sys_lcm(a++, b++), 24U);
	zexpect_equal(a, -11);
	zexpect_equal(b, 9U);
}

ZTEST_SUITE(sys_util, NULL, NULL, NULL, NULL, NULL);
