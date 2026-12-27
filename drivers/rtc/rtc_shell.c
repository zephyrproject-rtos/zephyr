/*
 * Copyright (c) 2023, Prevas A/S <kim.bondergaard@prevas.dk>
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

/* _POSIX_C_SOURCE is required to expose gmtime_r declaration in glibc headers */
#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/sys/timeutil.h>
#include <time.h>
#include <stdlib.h>

/* Formats accepted when setting date and/or time */
static const char format_iso8601[] = "%FT%T";
static const char format_time[] = "%T";  /* hh:mm:ss */
static const char format_date[] = " %F"; /* yyyy-mm-dd */

static const char *consume_digits(const char *s, unsigned int cnt, int *value)
{
	int parsed = 0;

	for (unsigned int i = 0; i < cnt; i++) {
		if (s[i] < '0' || s[i] > '9') {
			return NULL;
		}

		parsed = parsed * 10 + (s[i] - '0');
	}

	*value = parsed;

	return s + cnt;
}

static const char *consume_char(const char *s, char ch)
{
	if (*s != ch) {
		return NULL;
	}
	return ++s;
}

static const char *consume_date(const char *s, struct rtc_time *rtctime)
{
	int year, month, day;

	s = consume_digits(s, 4, &year);
	if (!s) {
		return NULL;
	}

	s = consume_char(s, '-');
	if (!s) {
		return NULL;
	}

	s = consume_digits(s, 2, &month);
	if (!s) {
		return NULL;
	}

	s = consume_char(s, '-');
	if (!s) {
		return NULL;
	}

	s = consume_digits(s, 2, &day);
	if (!s) {
		return NULL;
	}

	rtctime->tm_year = year - 1900;
	rtctime->tm_mon = month - 1;
	rtctime->tm_mday = day;

	return s;
}

static const char *consume_time(const char *s, struct rtc_time *rtctime)
{
	int hour, minute, second;

	s = consume_digits(s, 2, &hour);
	if (!s) {
		return NULL;
	}

	s = consume_char(s, ':');
	if (!s) {
		return NULL;
	}

	s = consume_digits(s, 2, &minute);
	if (!s) {
		return NULL;
	}

	s = consume_char(s, ':');
	if (!s) {
		return NULL;
	}

	s = consume_digits(s, 2, &second);
	if (!s) {
		return NULL;
	}

	rtctime->tm_hour = hour;
	rtctime->tm_min = minute;
	rtctime->tm_sec = second;

	return s;
}

static const char *parse_time_fields(const char *s, const char *format, struct rtc_time *rtctime)
{
	if (!strcmp(format, format_iso8601)) {
		s = consume_date(s, rtctime);
		if (!s) {
			return NULL;
		}

		s = consume_char(s, 'T');
		if (!s) {
			return NULL;
		}

		return consume_time(s, rtctime);

	} else if (!strcmp(format, format_time)) {
		return consume_time(s, rtctime);

	} else if (!strcmp(format, format_date)) {
		return consume_date(s, rtctime);

	} else {
		return NULL;
	}
}

static const char *get_rtc_format(const char *str)
{
	if (strchr(str, 'T')) {
		return format_iso8601;
	} else if (strchr(str, '-')) {
		return format_date;
	} else {
		return format_time;
	}
}

static int parse_rtc_time(const char *str, struct rtc_time *rtctime)
{
	const char *format = get_rtc_format(str);

	const char *parse_res = parse_time_fields(str, format, rtctime);

	if (!parse_res || *parse_res != '\0') {
		return -EINVAL;
	}

	return 0;
}

static int derive_wday(const char *str, struct rtc_time *rtctime)
{
	const char *format = get_rtc_format(str);
	struct tm tm_time;
	time_t t;

	if (format != format_iso8601 && format != format_date) {
		return 0;
	}

	rtc_time_to_tm(rtctime, &tm_time);
	t = timeutil_timegm(&tm_time);

	if (t == (time_t)-1 || gmtime_r(&t, &tm_time) == NULL) {
		return -EINVAL;
	}

	rtctime->tm_wday = tm_time.tm_wday;

	return 0;
}

#ifdef CONFIG_RTC_ALARM
static int parse_uint16(const struct shell *sh, const char *str, uint16_t *out)
{
	char *endptr;
	unsigned long val = strtoul(str, &endptr, 0);

	if (endptr == str || *endptr != '\0') {
		shell_error(sh, "Invalid value '%s'", str);
		return -EINVAL;
	}

	if (val > UINT16_MAX) {
		shell_error(sh, "Value '%s' out of range", str);
		return -EINVAL;
	}
	*out = (uint16_t)val;

	return 0;
}

static int cmd_set_alarm(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = shell_device_get_binding(argv[1]);
	int res;
	uint16_t id, mask, mask_supported;

	if (!device_is_ready(dev)) {
		shell_error(sh, "Device %s not ready", argv[1]);
		return -ENODEV;
	}

	struct rtc_time rtctime = {0};

	if (parse_uint16(sh, argv[2], &id) != 0 || parse_uint16(sh, argv[3], &mask) != 0) {
		return -EINVAL;
	}

	if (parse_rtc_time(argv[4], &rtctime) != 0) {
		shell_error(sh, "Error in argument format");
		return -EINVAL;
	}

	res = rtc_alarm_get_supported_fields(dev, id, &mask_supported);
	if (res < 0) {
		switch (res) {
		case -EINVAL:
			shell_error(sh, "Invalid alarm id");
			break;
		case -ENOTSUP:
			shell_error(sh, "Alarm not supported by hardware");
			break;
		default:
			shell_error(sh, "Failed to get supported fields: %d", res);
			break;
		}
		return res;
	}

	if (mask & ~mask_supported) {
		shell_error(sh, "Unsupported alarm mask: 0x%04x (supported: 0x%04x)", mask,
			    mask_supported);
		return -EINVAL;
	}

	if (mask & RTC_ALARM_TIME_MASK_WEEKDAY) {
		/* Derive weekday from parsed datetime */
		if (derive_wday(argv[4], &rtctime) != 0) {
			shell_error(sh, "Error in time");
			return -EINVAL;
		}
	}

	res = rtc_alarm_set_time(dev, id, mask, &rtctime);
	if (res < 0) {
		switch (res) {
		case -EINVAL:
			shell_error(sh, "Invalid alarm id or time is invalid");
			break;
		case -ENOTSUP:
			shell_error(sh, "Alarm not supported by hardware");
			break;
		default:
			shell_error(sh, "Failed to set alarm: %d", res);
			break;
		}
		return res;
	}

	return res;
}

static int cmd_get_alarm(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = shell_device_get_binding(argv[1]);
	int res;
	uint16_t id, mask;

	if (!device_is_ready(dev)) {
		shell_error(sh, "device %s not ready", argv[1]);
		return -ENODEV;
	}

	if (parse_uint16(sh, argv[2], &id) != 0) {
		return -EINVAL;
	}

	struct rtc_time rtctime = {0};

	res = rtc_alarm_get_time(dev, id, &mask, &rtctime);
	if (res < 0) {
		switch (res) {
		case -EINVAL:
			shell_error(sh, "Invalid alarm id");
			break;
		case -ENOTSUP:
			shell_error(sh, "Alarm not supported by hardware");
			break;
		default:
			shell_error(sh, "Failed to get alarm: %d", res);
			break;
		}
		return res;
	}

	shell_print(sh, "Alarm %d: %04d-%02d-%02dT%02d:%02d:%02d (mask=0x%x)", id,
		    rtctime.tm_year + 1900, rtctime.tm_mon + 1, rtctime.tm_mday,
		    rtctime.tm_hour, rtctime.tm_min, rtctime.tm_sec, mask);

	return 0;
}

static int cmd_get_alarm_mask(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = shell_device_get_binding(argv[1]);
	int res;
	uint16_t id, mask;

	if (!device_is_ready(dev)) {
		shell_error(sh, "device %s not ready", argv[1]);
		return -ENODEV;
	}

	if (parse_uint16(sh, argv[2], &id) != 0) {
		return -EINVAL;
	}

	res = rtc_alarm_get_supported_fields(dev, id, &mask);
	if (res < 0) {
		switch (res) {
		case -EINVAL:
			shell_error(sh, "Invalid alarm id");
			break;
		case -ENOTSUP:
			shell_error(sh, "Alarm not supported by hardware");
			break;
		default:
			shell_error(sh, "Failed to get supported fields: %d", res);
			break;
		}
		return res;
	}

	shell_print(sh, "Supported mask: 0x%04x", mask);

	if (mask & RTC_ALARM_TIME_MASK_SECOND) {
		shell_print(sh, "  SECOND");
	}
	if (mask & RTC_ALARM_TIME_MASK_MINUTE) {
		shell_print(sh, "  MINUTE");
	}
	if (mask & RTC_ALARM_TIME_MASK_HOUR) {
		shell_print(sh, "  HOUR");
	}
	if (mask & RTC_ALARM_TIME_MASK_MONTHDAY) {
		shell_print(sh, "  MONTHDAY");
	}
	if (mask & RTC_ALARM_TIME_MASK_MONTH) {
		shell_print(sh, "  MONTH");
	}
	if (mask & RTC_ALARM_TIME_MASK_YEAR) {
		shell_print(sh, "  YEAR");
	}
	if (mask & RTC_ALARM_TIME_MASK_WEEKDAY) {
		shell_print(sh, "  WEEKDAY");
	}
	if (mask & RTC_ALARM_TIME_MASK_YEARDAY) {
		shell_print(sh, "  YEARDAY");
	}
	if (mask & RTC_ALARM_TIME_MASK_NSEC) {
		shell_print(sh, "  NSEC");
	}

	return 0;
}
#endif /* CONFIG_RTC_ALARM */

static int cmd_set(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = shell_device_get_binding(argv[1]);

	if (!device_is_ready(dev)) {
		shell_error(sh, "device %s not ready", argv[1]);
		return -ENODEV;
	}

	argc--;
	argv++;

	struct rtc_time rtctime = {0};

	(void)rtc_get_time(dev, &rtctime);

	if (parse_rtc_time(argv[1], &rtctime) != 0) {
		shell_error(sh, "Error in argument format");
		return -EINVAL;
	}

	/* Derive weekday from parsed datetime */
	if (derive_wday(argv[1], &rtctime) != 0) {
		shell_error(sh, "Error in time");
		return -EINVAL;
	}

	int res = rtc_set_time(dev, &rtctime);

	if (-EINVAL == res) {
		shell_error(sh, "error in time");
		return -EINVAL;
	}
	return res;
}

static int cmd_get(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = shell_device_get_binding(argv[1]);

	if (!device_is_ready(dev)) {
		shell_error(sh, "device %s not ready", argv[1]);
		return -ENODEV;
	}

	struct rtc_time rtctime;

	int res = rtc_get_time(dev, &rtctime);

	if (-ENODATA == res) {
		shell_print(sh, "RTC not set");
		return 0;
	}
	if (res < 0) {
		return res;
	}

	shell_print(sh, "%04d-%02d-%02dT%02d:%02d:%02d.%03d", rtctime.tm_year + 1900,
		    rtctime.tm_mon + 1, rtctime.tm_mday, rtctime.tm_hour, rtctime.tm_min,
		    rtctime.tm_sec, rtctime.tm_nsec / 1000000);

	return 0;
}

#ifdef CONFIG_RTC_CALIBRATION
static int cmd_get_calibration(const struct shell *sh, size_t argc, char **argv)
{
	int res;
	int32_t calibration_ppb;
	const struct device *dev = shell_device_get_binding(argv[1]);

	if (!device_is_ready(dev)) {
		shell_error(sh, "device %s not ready", argv[1]);
		return -ENODEV;
	}

	res = rtc_get_calibration(dev, &calibration_ppb);
	if (-ENOTSUP == res) {
		shell_error(sh, "Calibration not supported");
		return 0;
	}
	if (res < 0) {
		shell_error(sh, "Error getting calibration: %d", res);
		return res;
	}

	shell_print(sh, "%dppb", calibration_ppb);
	return 0;
}

static int cmd_set_calibration(const struct shell *sh, size_t argc, char **argv)
{
	int res;
	char *endptr;
	int32_t calibration_ppb;
	const struct device *dev = shell_device_get_binding(argv[1]);

	if (!device_is_ready(dev)) {
		shell_error(sh, "device %s not ready", argv[1]);
		return -ENODEV;
	}

	calibration_ppb = strtol(argv[2], &endptr, 10);
	if (*endptr != '\0') {
		return -EINVAL;
	}
	if (calibration_ppb > 1000000 || calibration_ppb < -1000000) {
		return -EINVAL;
	}

	res = rtc_set_calibration(dev, calibration_ppb);
	if (-ENOTSUP == res) {
		shell_error(sh, "Calibration not supported");
		return 0;
	}
	if (res < 0) {
		shell_error(sh, "Error setting calibration: %d", res);
	}

	return res;
}
#endif /* CONFIG_RTC_CALIBRATION */

static bool device_is_rtc(const struct device *dev)
{
	return DEVICE_API_IS(rtc, dev);
}

static void device_name_get(size_t idx, struct shell_static_entry *entry)
{
	const struct device *dev = shell_device_filter(idx, device_is_rtc);

	entry->syntax = (dev != NULL) ? dev->name : NULL;
	entry->handler = NULL;
	entry->help = NULL;
	entry->subcmd = NULL;
}

#define RTC_GET_HELP                                                                               \
	SHELL_HELP("Get current time (UTC)",                                                       \
		   "<device>")

#define RTC_SET_HELP                                                                               \
	SHELL_HELP("Set UTC time",                                                                 \
		   "<device> <YYYY-MM-DDThh:mm:ss> | <YYYY-MM-DD> | <hh:mm:ss>")

#ifdef CONFIG_RTC_ALARM
#define RTC_SET_ALARM_HELP                                                                         \
	SHELL_HELP("Set RTC alarm",                                                                \
		   "<device> <id> <mask> <YYYY-MM-DDThh:mm:ss> | <YYYY-MM-DD> | <hh:mm:ss>")
#define RTC_GET_ALARM_HELP      SHELL_HELP("Get RTC alarm", "<device> <id>")
#define RTC_GET_ALARM_MASK_HELP SHELL_HELP("Get supported alarm fields", "<device> <id>")
#endif /* CONFIG_RTC_ALARM */

#define RTC_GET_CALIBRATION_HELP SHELL_HELP("Get calibration", "<device>")
#define RTC_SET_CALIBRATION_HELP SHELL_HELP("Set calibration", "<device> <ppb>")

SHELL_DYNAMIC_CMD_CREATE(dsub_device_name, device_name_get);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_rtc, SHELL_CMD_ARG(set, &dsub_device_name, RTC_SET_HELP, cmd_set, 3, 0),
	SHELL_CMD_ARG(get, &dsub_device_name, RTC_GET_HELP, cmd_get, 2, 0),
#ifdef CONFIG_RTC_ALARM
	SHELL_CMD_ARG(set_alarm, &dsub_device_name, RTC_SET_ALARM_HELP, cmd_set_alarm, 5, 0),
	SHELL_CMD_ARG(get_alarm, &dsub_device_name, RTC_GET_ALARM_HELP, cmd_get_alarm, 3, 0),
	SHELL_CMD_ARG(get_alarm_mask, &dsub_device_name, RTC_GET_ALARM_MASK_HELP,
		      cmd_get_alarm_mask, 3, 0),
#endif /* CONFIG_RTC_ALARM */
#ifdef CONFIG_RTC_CALIBRATION
	SHELL_CMD_ARG(get_calibration, &dsub_device_name, RTC_GET_CALIBRATION_HELP,
		      cmd_get_calibration, 2, 0),
	SHELL_CMD_ARG(set_calibration, &dsub_device_name, RTC_SET_CALIBRATION_HELP,
		      cmd_set_calibration, 3, 0),
#endif /* CONFIG_RTC_CALIBRATION */
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(rtc, &sub_rtc, "RTC commands", NULL);
