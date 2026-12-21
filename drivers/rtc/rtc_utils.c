/*
 * Copyright (c) 2023 Bjarki Arge Andreasen
 * Copyright (c) 2024 Andrew Featherstone
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include <zephyr/drivers/rtc.h>

#include "rtc_utils.h"

void rtc_time_to_tm(const struct rtc_time *timeptr, struct tm *tmptr)
{
	*tmptr = (struct tm){
		.tm_sec = timeptr->tm_sec,
		.tm_min = timeptr->tm_min,
		.tm_hour = timeptr->tm_hour,
		.tm_mday = timeptr->tm_mday,
		.tm_mon = timeptr->tm_mon,
		.tm_year = timeptr->tm_year,
		.tm_wday = timeptr->tm_wday,
		.tm_yday = timeptr->tm_yday,
		.tm_isdst = timeptr->tm_isdst,
	};
}

void rtc_time_from_tm(const struct tm *tmptr, struct rtc_time *timeptr)
{
	*timeptr = (struct rtc_time){
		.tm_sec = tmptr->tm_sec,
		.tm_min = tmptr->tm_min,
		.tm_hour = tmptr->tm_hour,
		.tm_mday = tmptr->tm_mday,
		.tm_mon = tmptr->tm_mon,
		.tm_year = tmptr->tm_year,
		.tm_wday = tmptr->tm_wday,
		.tm_yday = tmptr->tm_yday,
		.tm_isdst = tmptr->tm_isdst,
		.tm_nsec = 0,
	};
}

bool rtc_utils_validate_rtc_time(const struct rtc_time *timeptr, uint16_t mask)
{
	if ((mask & RTC_ALARM_TIME_MASK_SECOND) && (timeptr->tm_sec < 0 || timeptr->tm_sec > 59)) {
		return false;
	}

	if ((mask & RTC_ALARM_TIME_MASK_MINUTE) && (timeptr->tm_min < 0 || timeptr->tm_min > 59)) {
		return false;
	}

	if ((mask & RTC_ALARM_TIME_MASK_HOUR) && (timeptr->tm_hour < 0 || timeptr->tm_hour > 23)) {
		return false;
	}

	if ((mask & RTC_ALARM_TIME_MASK_MONTH) && (timeptr->tm_mon < 0 || timeptr->tm_mon > 11)) {
		return false;
	}

	if ((mask & RTC_ALARM_TIME_MASK_MONTHDAY) &&
	    (timeptr->tm_mday < 1 || timeptr->tm_mday > 31)) {
		return false;
	}

	if ((mask & RTC_ALARM_TIME_MASK_YEAR) && (timeptr->tm_year < 0 || timeptr->tm_year > 199)) {
		return false;
	}

	if ((mask & RTC_ALARM_TIME_MASK_WEEKDAY) &&
	    (timeptr->tm_wday < 0 || timeptr->tm_wday > 6)) {
		return false;
	}

	if ((mask & RTC_ALARM_TIME_MASK_YEARDAY) &&
	    (timeptr->tm_yday < 0 || timeptr->tm_yday > 365)) {
		return false;
	}

	if ((mask & RTC_ALARM_TIME_MASK_NSEC) &&
	    (timeptr->tm_nsec < 0 || timeptr->tm_nsec > 999999999)) {
		return false;
	}

	return true;
}
