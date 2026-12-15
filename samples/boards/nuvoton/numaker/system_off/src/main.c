/*
 * Copyright (c) 2024 Nuvoton Technology Corporation
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <time.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/printk.h>

/* Fri Jan 01 2021 13:29:50 GMT+0000 */
#define RTC_TEST_ALARM_SET_TIME		      1609507790
#define RTC_TEST_ALARM_TIME_MINUTE	      30
#define RTC_TEST_ALARM_TIME_HOUR	      13

static const struct device *rtc = DEVICE_DT_GET(DT_ALIAS(rtc));

static int set_alarm_10s(void)
{
	int ret;
	time_t timer_set;
	struct tm tm_time;
	struct rtc_time time_set;
	struct rtc_time alarm_time_set;
	uint16_t alarm_time_mask_set;

	/* Initialize RTC time to set */
	timer_set = RTC_TEST_ALARM_SET_TIME;

	if (gmtime_r(&timer_set, &tm_time) == NULL) {
		return -EINVAL;
	}

	rtc_time_from_tm(&tm_time, &time_set);
	time_set.tm_isdst = -1;

	/* Set RTC time */
	ret = rtc_set_time(rtc, &time_set);
	if (ret < 0) {
		return ret;
	}

	/* Set alarm time */
	alarm_time_set.tm_min = RTC_TEST_ALARM_TIME_MINUTE;
	alarm_time_set.tm_hour = RTC_TEST_ALARM_TIME_HOUR;
	alarm_time_mask_set = (RTC_ALARM_TIME_MASK_MINUTE | RTC_ALARM_TIME_MASK_HOUR);
	return rtc_alarm_set_time(rtc, 0, alarm_time_mask_set, &alarm_time_set);
}

int main(void)
{
	int ret;

	if (!device_is_ready(rtc)) {
		printk("RTC device not ready\n");
		return -ENODEV;
	}

	ret = set_alarm_10s();
	if (ret != 0) {
		printk("Failed to set wake-up alarm: %d\n", ret);
		return ret;
	}

	printk("Wake-up alarm set for 10 seconds.\n");

	/* Set PF.4~PF.11 as digital path disable to save power at power down */
	GPIO_DISABLE_DIGITAL_PATH(PF, BIT11 | BIT10 | BIT9 | BIT8 | BIT7 | BIT6 | BIT5 | BIT4);
	printk("Disable digital path pins\n");

	printk("Powering off ....................\n");
	sys_poweroff();

	return 0;
}
