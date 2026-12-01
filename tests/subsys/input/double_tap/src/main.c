/*
 * Copyright 2024 Kelly Helmut Lord
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

static const struct device *const fake_dev = DEVICE_DT_GET(
		DT_NODELABEL(fake_input_device));
static const struct device *const double_tap_dev = DEVICE_DT_GET(
		DT_NODELABEL(double_tap));
static const struct device *const double_tap_single_dev = DEVICE_DT_GET(
		DT_NODELABEL(double_tap_single));

DEVICE_DT_DEFINE(DT_INST(0, vnd_input_device), NULL, NULL, NULL, NULL,
		 PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

static int event_count;
static struct input_event last_events[4];

static void test_cb(struct input_event *evt, void *user_data)
{
	TC_PRINT("%s: %d %x %x %d\n", __func__, event_count, evt->type, evt->code, evt->value);

	event_count++;
	memmove(&last_events[1], &last_events[0], sizeof(last_events) - sizeof(last_events[0]));
	memcpy(&last_events[0], evt, sizeof(struct input_event));
}
INPUT_CALLBACK_DEFINE(double_tap_dev, test_cb, NULL);

static int event_count_single;
static struct input_event last_events_single[4];

static void test_cb_single(struct input_event *evt, void *user_data)
{
	TC_PRINT("%s: %d %x %x %d\n", __func__, event_count_single, evt->type, evt->code,
		 evt->value);

	event_count_single++;
	memmove(&last_events_single[1], &last_events_single[0],
		sizeof(last_events_single) - sizeof(last_events_single[0]));
	memcpy(&last_events_single[0], evt, sizeof(struct input_event));
}
INPUT_CALLBACK_DEFINE(double_tap_single_dev, test_cb_single, NULL);

ZTEST(double_tap, test_double_tap_test)
{
	zassert_equal(event_count, 0);

	/* ignored */
	input_report_key(fake_dev, INPUT_KEY_3, 1);
	input_sync(fake_dev);
	input_report_key(fake_dev, INPUT_KEY_3, 0);
	input_sync(fake_dev);
	zassert_equal(event_count, 0);
	input_report_abs(fake_dev, INPUT_KEY_0, 1);
	input_sync(fake_dev);
	input_report_abs(fake_dev, INPUT_KEY_0, 0);
	input_sync(fake_dev);
	zassert_equal(event_count, 0);

	/* double tap*/
	input_report_key(fake_dev, INPUT_KEY_0, 1);
	input_sync(fake_dev);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);
	input_sync(fake_dev);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 1);
	input_sync(fake_dev);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);
	input_sync(fake_dev);
	zassert_equal(event_count, 4);
	zassert_equal(last_events[3].type, INPUT_EV_KEY);
	zassert_equal(last_events[3].code, INPUT_KEY_X);
	zassert_equal(last_events[3].value, 1);
	zassert_equal(last_events[2].type, INPUT_EV_SYN);
	zassert_equal(last_events[2].code, INPUT_SYN_REPORT);
	zassert_equal(last_events[1].type, INPUT_EV_KEY);
	zassert_equal(last_events[1].code, INPUT_KEY_X);
	zassert_equal(last_events[1].value, 0);
	zassert_equal(last_events[0].type, INPUT_EV_SYN);
	zassert_equal(last_events[0].code, INPUT_SYN_REPORT);

	/* double tap - other key */
	input_report_key(fake_dev, INPUT_KEY_1, 1);
	input_sync(fake_dev);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_1, 0);
	input_sync(fake_dev);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_1, 1);
	input_sync(fake_dev);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_1, 0);
	input_sync(fake_dev);
	zassert_equal(event_count, 8);
	zassert_equal(last_events[3].type, INPUT_EV_KEY);
	zassert_equal(last_events[3].code, INPUT_KEY_Y);
	zassert_equal(last_events[3].value, 1);
	zassert_equal(last_events[2].type, INPUT_EV_SYN);
	zassert_equal(last_events[2].code, INPUT_SYN_REPORT);
	zassert_equal(last_events[1].type, INPUT_EV_KEY);
	zassert_equal(last_events[1].code, INPUT_KEY_Y);
	zassert_equal(last_events[1].value, 0);
	zassert_equal(last_events[0].type, INPUT_EV_SYN);
	zassert_equal(last_events[0].code, INPUT_SYN_REPORT);
}

/* Test that "slow" double taps are not generating events */
ZTEST(double_tap, test_single_tap_timeout)
{
	event_count = 0;

	/* Single tap - should start double tap sequence */
	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);
	zassert_equal(event_count, 0, "No event should be generated for single tap");

	/* Wait for timeout to expire (double_tap_delay_ms is 300ms so we wait just a bit longer) */
	k_sleep(K_MSEC(310));
	zassert_equal(event_count, 0, "No event should be generated after timeout");

	/* Another single tap - should start a new sequence (not trigger double tap) */
	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);
	zassert_equal(event_count, 0, "No event should be generated for single tap");

	/* Quickly complete the double tap with an additional tap */
	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);
	zassert_equal(event_count, 4, "Double tap should be detected after timeout reset");
	zassert_equal(last_events[3].type, INPUT_EV_KEY);
	zassert_equal(last_events[3].code, INPUT_KEY_X);
	zassert_equal(last_events[3].value, 1);
	zassert_equal(last_events[2].type, INPUT_EV_SYN);
	zassert_equal(last_events[2].code, INPUT_SYN_REPORT);
	zassert_equal(last_events[1].type, INPUT_EV_KEY);
	zassert_equal(last_events[1].code, INPUT_KEY_X);
	zassert_equal(last_events[1].value, 0);
	zassert_equal(last_events[0].type, INPUT_EV_SYN);
	zassert_equal(last_events[0].code, INPUT_SYN_REPORT);
}

/* Test that a tap not followed by a second one generates a single tap event */
ZTEST(double_tap, test_single_tap)
{
	event_count = 0;
	event_count_single = 0;

	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);
	zassert_equal(event_count_single, 0, "No event before the double tap delay expires");

	k_sleep(K_MSEC(310));
	zassert_equal(event_count_single, 4);
	zassert_equal(last_events_single[3].type, INPUT_EV_KEY);
	zassert_equal(last_events_single[3].code, INPUT_KEY_A);
	zassert_equal(last_events_single[3].value, 1);
	zassert_equal(last_events_single[2].type, INPUT_EV_SYN);
	zassert_equal(last_events_single[2].code, INPUT_SYN_REPORT);
	zassert_equal(last_events_single[1].type, INPUT_EV_KEY);
	zassert_equal(last_events_single[1].code, INPUT_KEY_A);
	zassert_equal(last_events_single[1].value, 0);
	zassert_equal(last_events_single[0].type, INPUT_EV_SYN);
	zassert_equal(last_events_single[0].code, INPUT_SYN_REPORT);

	/* other key */
	input_report_key(fake_dev, INPUT_KEY_1, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_1, 0);
	k_sleep(K_MSEC(310));
	zassert_equal(event_count_single, 8);
	zassert_equal(last_events_single[3].code, INPUT_KEY_B);
	zassert_equal(last_events_single[3].value, 1);
	zassert_equal(last_events_single[2].type, INPUT_EV_SYN);
	zassert_equal(last_events_single[1].code, INPUT_KEY_B);
	zassert_equal(last_events_single[1].value, 0);
	zassert_equal(last_events_single[0].type, INPUT_EV_SYN);

	/* no single tap code specified, no event */
	zassert_equal(event_count, 0);
}

/* Test that a double tap does not generate any single tap event */
ZTEST(double_tap, test_single_tap_not_reported_on_double_tap)
{
	event_count_single = 0;

	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);

	k_sleep(K_MSEC(310));
	zassert_equal(event_count_single, 4, "Only the double tap event should be generated");
	zassert_equal(last_events_single[3].code, INPUT_KEY_X);
	zassert_equal(last_events_single[3].value, 1);
	zassert_equal(last_events_single[2].type, INPUT_EV_SYN);
	zassert_equal(last_events_single[1].code, INPUT_KEY_X);
	zassert_equal(last_events_single[1].value, 0);
	zassert_equal(last_events_single[0].type, INPUT_EV_SYN);

	/* a tap after a double tap starts a new sequence */
	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);

	k_sleep(K_MSEC(310));
	zassert_equal(event_count_single, 8);
	zassert_equal(last_events_single[3].code, INPUT_KEY_A);
	zassert_equal(last_events_single[3].value, 1);
	zassert_equal(last_events_single[2].type, INPUT_EV_SYN);
	zassert_equal(last_events_single[1].code, INPUT_KEY_A);
	zassert_equal(last_events_single[1].value, 0);
	zassert_equal(last_events_single[0].type, INPUT_EV_SYN);
}

/* Test that holding a key down does not generate a single tap event */
ZTEST(double_tap, test_single_tap_hold)
{
	event_count_single = 0;

	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(310));
	zassert_equal(event_count_single, 0, "No event should be generated while holding");

	input_report_key(fake_dev, INPUT_KEY_0, 0);
	k_sleep(K_MSEC(310));
	zassert_equal(event_count_single, 0, "No event should be generated on release");
}

/* Test that a release with no matching press does not generate any event */
ZTEST(double_tap, test_single_tap_release_only)
{
	event_count_single = 0;

	input_report_key(fake_dev, INPUT_KEY_0, 0);
	k_sleep(K_MSEC(310));
	zassert_equal(event_count_single, 0, "No event should be generated for a lone release");

	input_report_key(fake_dev, INPUT_KEY_0, 1);
	k_sleep(K_MSEC(50));
	input_report_key(fake_dev, INPUT_KEY_0, 0);

	k_sleep(K_MSEC(310));
	zassert_equal(event_count_single, 4, "Single tap should be reported");
	zassert_equal(last_events_single[3].code, INPUT_KEY_A);
	zassert_equal(last_events_single[3].value, 1);
	zassert_equal(last_events_single[2].type, INPUT_EV_SYN);
	zassert_equal(last_events_single[1].code, INPUT_KEY_A);
	zassert_equal(last_events_single[1].value, 0);
	zassert_equal(last_events_single[0].type, INPUT_EV_SYN);
}

ZTEST_SUITE(double_tap, NULL, NULL, NULL, NULL, NULL);
