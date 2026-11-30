/*
 * Copyright (c) 2026 The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/drivers/rtc.h>

#include <time.h>

/* date "+%s" -d "Mon Feb 28 2000 23:59:59 GMT+0000" */
#define RTC_TEST_LEAP_DAY_SET_TIME (951782399UL)
#define RTC_TEST_LEAP_DAY_WAIT_S   (2U)

static const struct device *rtc = DEVICE_DT_GET(DT_ALIAS(rtc));

ZTEST(rtc_api, test_leap_day_rollover)
{
	struct rtc_time datetime_set;
	struct rtc_time datetime_get;
	time_t timer_set = RTC_TEST_LEAP_DAY_SET_TIME;
	int ret;

	zassert_not_null(gmtime_r(&timer_set, (struct tm *)(&datetime_set)));

	datetime_set.tm_isdst = -1;
	datetime_set.tm_nsec = 0;

	ret = rtc_set_time(rtc, &datetime_set);
	if (ret == -EINVAL) {
		TC_PRINT("Year 2000 not supported\n");
		ztest_test_skip();
	}
	zassert_ok(ret, "Failed to set time");

	/* Wait long enough for the emulated RTC's 1 Hz tick to cross midnight */
	k_sleep(K_SECONDS(RTC_TEST_LEAP_DAY_WAIT_S));

	zassert_ok(rtc_get_time(rtc, &datetime_get), "Failed to get time");

	/* 2000 is a Gregorian leap year: Feb 28 must roll to Feb 29, not Mar 1 */
	zassert_equal(datetime_get.tm_year + 1900, 2000, "wrong year: %d",
		      datetime_get.tm_year + 1900);
	zassert_equal(datetime_get.tm_mon, 1, "wrong month: %d", datetime_get.tm_mon);
	zassert_equal(datetime_get.tm_mday, 29, "wrong day-of-month: %d", datetime_get.tm_mday);
}
