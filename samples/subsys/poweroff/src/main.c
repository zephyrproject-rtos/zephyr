/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/drivers/wuc.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/timeutil.h>

#define RTC_WAKE_DELAY_SECONDS 10U
#define POWEROFF_DELAY_MS      1000U

#define BUTTON_NODE DT_ALIAS(sw0)
#define RTC_NODE    DT_ALIAS(rtc)

#define HAS_BUTTON DT_NODE_HAS_STATUS_OKAY(BUTTON_NODE)
#define HAS_RTC    DT_NODE_HAS_STATUS_OKAY(RTC_NODE)

#if !HAS_BUTTON && !HAS_RTC
#error "Unsupported board: neither sw0 nor rtc devicetree alias is defined"
#endif

#if HAS_BUTTON
static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(BUTTON_NODE, gpios);
#endif

#if HAS_RTC
static const struct device *const rtc = DEVICE_DT_GET(RTC_NODE);

#if defined(CONFIG_WUC) && DT_NODE_HAS_PROP(RTC_NODE, wakeup_ctrls)
#define RTC_WAKE_USES_WUC 1
static const struct wuc_dt_spec rtc_wakeup = WUC_DT_SPEC_GET(RTC_NODE);
#else
#define RTC_WAKE_USES_WUC 0
#endif
#endif

#if HAS_RTC
static int setup_rtc_wakeup(uint32_t wakeup_delay)
{
	static const uint16_t alarm_mask = RTC_ALARM_TIME_MASK_YEAR | RTC_ALARM_TIME_MASK_MONTH |
					   RTC_ALARM_TIME_MASK_MONTHDAY | RTC_ALARM_TIME_MASK_HOUR |
					   RTC_ALARM_TIME_MASK_MINUTE | RTC_ALARM_TIME_MASK_SECOND;
	struct rtc_time alarm = {};
	time_t alarm_time;
	int ret;

	if (!device_is_ready(rtc)) {
		return -ENODEV;
	}

	ret = rtc_get_time(rtc, &alarm);
	if (ret != 0) {
		alarm = (struct rtc_time){
			.tm_year = 126,
			.tm_mon = 0,
			.tm_mday = 1,
		};
		ret = rtc_set_time(rtc, &alarm);
		if (ret != 0) {
			return ret;
		}
	}

	alarm_time = timeutil_timegm((struct tm *)&alarm);
	if (alarm_time == (time_t)-1) {
		return -EINVAL;
	}

	alarm_time += wakeup_delay;
	if (gmtime_r(&alarm_time, (struct tm *)&alarm) == NULL) {
		return -EINVAL;
	}

	ret = rtc_alarm_set_time(rtc, 0U, alarm_mask, &alarm);
	if (ret != 0) {
		return ret;
	}

#if RTC_WAKE_USES_WUC
	ret = wuc_enable_wakeup_source_dt(&rtc_wakeup);
#endif

	return ret;
}
#endif

#if HAS_BUTTON
static int setup_button_wakeup(void)
{
	int ret;

	if (!gpio_is_ready_dt(&button)) {
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&button, GPIO_INPUT | GPIO_INT_WAKEUP);
	if (ret != 0) {
		return ret;
	}

	ret = gpio_pin_interrupt_configure_dt(&button, GPIO_INT_LEVEL_ACTIVE | GPIO_INT_WAKEUP);
	return ret;
}
#endif

static bool setup_wakeup_sources(void)
{
	__maybe_unused int ret;
	bool wake_source_ready = false;

#if HAS_RTC
	ret = setup_rtc_wakeup(RTC_WAKE_DELAY_SECONDS);

	if (ret == 0) {
		printk("RTC wake alarm armed for %u seconds.\n", RTC_WAKE_DELAY_SECONDS);
		wake_source_ready = true;
	} else {
		printk("RTC wake setup failed (%d)\n", ret);
	}
#endif

#if HAS_BUTTON
	ret = setup_button_wakeup();

	if (ret == 0) {
		printk("GPIO is set as wakeup source, click to wake!\n");
		wake_source_ready = true;
	} else {
		printk("GPIO wake setup failed (%d)\n", ret);
	}
#endif

	return wake_source_ready;
}

int main(void)
{
	printk("System poweroff sample\n");
	k_msleep(POWEROFF_DELAY_MS);

	if (!setup_wakeup_sources()) {
		printk("Poweroff rejected: wake source setup failed.\n");
		return 0;
	}

	printk("Powering off; RTC or button will restart the system.\n");
	sys_poweroff();

	return -EIO;
}
