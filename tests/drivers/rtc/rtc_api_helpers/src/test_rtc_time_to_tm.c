/*
 * Copyright 2022 Bjarki Arge Andreasen
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

#include <zephyr/drivers/rtc.h>
#include <zephyr/ztest.h>

/* Use the libc member names without changing the struct definition in this file. */
#if defined(__GLIBC__) && defined(__USE_MISC)
#define GLIBC_TM_GMTOFF tm_gmtoff
#define GLIBC_TM_ZONE   tm_zone
#elif defined(__GLIBC__)
#define GLIBC_TM_GMTOFF __tm_gmtoff
#define GLIBC_TM_ZONE   __tm_zone
#endif

static void assert_calendar_fields(const struct rtc_time *rtctime, const struct tm *tm_time)
{
	zassert_equal(rtctime->tm_sec, tm_time->tm_sec, "Seconds differ");
	zassert_equal(rtctime->tm_min, tm_time->tm_min, "Minutes differ");
	zassert_equal(rtctime->tm_hour, tm_time->tm_hour, "Hours differ");
	zassert_equal(rtctime->tm_mday, tm_time->tm_mday, "Days of the month differ");
	zassert_equal(rtctime->tm_mon, tm_time->tm_mon, "Months differ");
	zassert_equal(rtctime->tm_year, tm_time->tm_year, "Years differ");
	zassert_equal(rtctime->tm_wday, tm_time->tm_wday, "Days of the week differ");
	zassert_equal(rtctime->tm_yday, tm_time->tm_yday, "Days of the year differ");
	zassert_equal(rtctime->tm_isdst, tm_time->tm_isdst, "Daylight saving time flags differ");
}

ZTEST(rtc_api_helpers, test_rtc_time_to_tm)
{
	const struct rtc_time rtctime = {
		.tm_sec = 56,
		.tm_min = 34,
		.tm_hour = 19,
		.tm_mday = 14,
		.tm_mon = 2,
		.tm_year = 125,
		.tm_wday = 5,
		.tm_yday = 72,
		.tm_isdst = -1,
		.tm_nsec = 123456789,
	};
	struct tm tm_time = {
		.tm_isdst = 1,
#ifdef __GLIBC__
		.GLIBC_TM_GMTOFF = 3600,
		.GLIBC_TM_ZONE = "CET",
#endif
	};

	rtc_time_to_tm(&rtctime, &tm_time);

	assert_calendar_fields(&rtctime, &tm_time);
#ifdef __GLIBC__
	zassert_equal(tm_time.GLIBC_TM_GMTOFF, 0, "UTC offset must be zero");
	zassert_is_null(tm_time.GLIBC_TM_ZONE, "Time zone must be unset");
#endif
}

ZTEST(rtc_api_helpers, test_rtc_time_from_tm)
{
	const struct tm tm_time = {
		.tm_sec = 43,
		.tm_min = 7,
		.tm_hour = 15,
		.tm_mday = 10,
		.tm_mon = 4,
		.tm_year = 124,
		.tm_wday = 5,
		.tm_yday = 130,
		.tm_isdst = 1,
#ifdef __GLIBC__
		.GLIBC_TM_GMTOFF = 3600,
		.GLIBC_TM_ZONE = "CET",
#endif
	};
	struct rtc_time rtctime = {.tm_nsec = 123456789};

	rtc_time_from_tm(&tm_time, &rtctime);

	assert_calendar_fields(&rtctime, &tm_time);
	zassert_equal(rtctime.tm_nsec, 0, "Nanoseconds must be zero");
}
