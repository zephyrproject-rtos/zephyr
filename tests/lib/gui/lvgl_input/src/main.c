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
	zassert_ok(input_report_abs(NULL, INPUT_ABS_X, x, false, K_NO_WAIT));
	zassert_ok(input_report_abs(NULL, INPUT_ABS_Y, y, false, K_NO_WAIT));
	zassert_ok(input_report_key(NULL, INPUT_BTN_TOUCH, pressed, true, K_NO_WAIT));
}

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
	report_pointer(0, 0, false);
	read_pointer();

	pressed_count = 0;
	released_count = 0;
}

ZTEST_SUITE(lvgl_input, NULL, lvgl_input_setup, lvgl_input_before, NULL, NULL);
