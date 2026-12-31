/*
 * Copyright (c) 2026 MemBrowse
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <lvgl.h>
#include <lvgl_input_device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define QUEUE_SIZE CONFIG_LV_Z_POINTER_INPUT_MSGQ_COUNT

static const struct device *const pointer = DEVICE_DT_GET(DT_NODELABEL(lvgl_pointer));

static int pressed_count;
static int released_count;

static void screen_event_cb(lv_event_t *e)
{
	switch (lv_event_get_code(e)) {
	case LV_EVENT_PRESSED:
		pressed_count++;
		break;
	case LV_EVENT_RELEASED:
		released_count++;
		break;
	default:
		break;
	}
}

static void report_pointer(int32_t x, int32_t y, bool pressed)
{
	zassert_ok(input_report_abs(NULL, INPUT_ABS_MT_SLOT, 0));
	zassert_ok(input_report_abs(NULL, INPUT_ABS_X, x));
	zassert_ok(input_report_abs(NULL, INPUT_ABS_Y, y));
	zassert_ok(input_report_key(NULL, INPUT_BTN_TOUCH, pressed));
	zassert_ok(input_sync(NULL));
}

#if LV_USE_GESTURE_RECOGNITION && CONFIG_LV_Z_POINTER_INPUT
struct gesture_event_counts {
	uint8_t recognized;
	uint8_t ended;
};

static void gesture_event_cb(lv_event_t *event)
{
	struct gesture_event_counts *counts = lv_event_get_user_data(event);

	if (lv_event_get_gesture_type(event) != LV_INDEV_GESTURE_PINCH) {
		return;
	}

	switch (lv_event_get_gesture_state(event, LV_INDEV_GESTURE_PINCH)) {
	case LV_INDEV_GESTURE_STATE_RECOGNIZED:
		counts->recognized++;
		break;
	case LV_INDEV_GESTURE_STATE_ENDED:
		counts->ended++;
		break;
	default:
		break;
	}
}

static void report_touch_scan(const int32_t x[2], bool pressed)
{
	for (uint8_t i = 0U; i < 2U; i++) {
		zassert_ok(input_report_abs(NULL, INPUT_ABS_MT_SLOT, i));
		zassert_ok(input_report_abs(NULL, INPUT_ABS_X, x[i]));
		zassert_ok(input_report_abs(NULL, INPUT_ABS_Y, 100));
		zassert_ok(input_report_key(NULL, INPUT_BTN_TOUCH, pressed));
	}
	zassert_ok(input_sync(NULL));
}

ZTEST(lvgl_input, test_pointer_pinch_gesture)
{
	static const int32_t start_x[2] = {60, 140};
	static const int32_t spread_x[2] = {20, 180};
	static struct gesture_event_counts counts;
	lv_indev_t *indev = lvgl_input_get_indev(pointer);

	counts = (struct gesture_event_counts){0};
	zassert_not_null(indev);
	lv_indev_add_event_cb(indev, gesture_event_cb, LV_EVENT_GESTURE, &counts);

	report_touch_scan(start_x, true);
	lv_indev_read(indev);
	report_touch_scan(spread_x, true);
	lv_indev_read(indev);
	lv_indev_read(indev);

	zassert_true(counts.recognized > 0U, "Pinch recognition event was not sent");

	report_touch_scan(spread_x, false);
	lv_indev_read(indev);
	zassert_true(counts.ended > 0U, "Pinch end event was not sent");
	lv_indev_read(indev);

	report_touch_scan(start_x, true);
	lv_indev_read(indev);
	report_touch_scan(spread_x, true);
	lv_indev_read(indev);
	zassert_true(counts.recognized > 1U, "A second pinch was not recognized");

	report_touch_scan(spread_x, false);
	lv_indev_read(indev);
	zassert_true(counts.ended > 1U, "A second pinch end event was not sent");
}
#endif /* LV_USE_GESTURE_RECOGNITION && CONFIG_LV_Z_POINTER_INPUT */

/* Let LVGL process everything that is queued */
static void read_pointer(void)
{
	lv_indev_read(lvgl_input_get_indev(pointer));
}

static void assert_pointer(int32_t x, int32_t y, lv_indev_state_t state)
{
	lv_indev_t *indev = lvgl_input_get_indev(pointer);
	lv_point_t point;

	lv_indev_get_point(indev, &point);
	zassert_equal(lv_indev_get_state(indev), state, "Unexpected pointer state");
	zassert_equal(point.x, x, "x is %d, expected %d", (int)point.x, (int)x);
	zassert_equal(point.y, y, "y is %d, expected %d", (int)point.y, (int)y);
}

ZTEST(lvgl_input, test_pointer_press_release)
{
	report_pointer(10, 20, true);
	report_pointer(10, 20, false);
	read_pointer();

	assert_pointer(10, 20, LV_INDEV_STATE_RELEASED);
	zassert_equal(pressed_count, 1);
	zassert_equal(released_count, 1);
}

/* LVGL shall see the release even if it did not read the queue during a long touch */
ZTEST(lvgl_input, test_pointer_release_queue_full)
{
	for (int i = 0; i < 2 * QUEUE_SIZE; i++) {
		report_pointer(10 + i, 20, true);
	}
	report_pointer(50, 60, false);
	read_pointer();

	assert_pointer(50, 60, LV_INDEV_STATE_RELEASED);
	zassert_equal(pressed_count, 1);
	zassert_equal(released_count, 1);
}

/* The last position shall be used if the queue is full and the pointer is still pressed */
ZTEST(lvgl_input, test_pointer_position_queue_full)
{
	for (int i = 0; i < 2 * QUEUE_SIZE; i++) {
		report_pointer(10 + i, 20, true);
	}
	read_pointer();

	assert_pointer(10 + 2 * QUEUE_SIZE - 1, 20, LV_INDEV_STATE_PRESSED);
}

static void *lvgl_input_setup(void)
{
	lv_obj_add_event_cb(lv_screen_active(), screen_event_cb, LV_EVENT_ALL, NULL);

	return NULL;
}

static void lvgl_input_before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Start each test with an empty queue and the pointer released */
	read_pointer();
#if LV_USE_GESTURE_RECOGNITION && CONFIG_LV_Z_POINTER_INPUT
	static const int32_t pos[2] = {0, 0};

	report_touch_scan(pos, false);
#else
	report_pointer(0, 0, false);
#endif
	read_pointer();

	pressed_count = 0;
	released_count = 0;
}

ZTEST_SUITE(lvgl_input, NULL, lvgl_input_setup, lvgl_input_before, NULL, NULL);
