/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/display.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>

#include <lvgl.h>

#define LOG_LEVEL CONFIG_LOG_DEFAULT_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(app);

#define CARD_WIDTH             260
#define CARD_HEIGHT            142
#define ORB_SIZE               68
#define ORB_MIN_SCALE          0.70f
#define ORB_MAX_SCALE          1.50f
#define ORB_MAX_ROTATION       1800
#define PINCH_UP_THRESHOLD     (CONFIG_LV_Z_DEMO_GESTURES_PINCH_UP_THRESHOLD / 100.0f)
#define PINCH_DOWN_THRESHOLD   (CONFIG_LV_Z_DEMO_GESTURES_PINCH_DOWN_THRESHOLD / 100.0f)
#define ROTATION_THRESHOLD_RAD (CONFIG_LV_Z_DEMO_GESTURES_ROTATION_THRESHOLD / 1000.0f)
#define RAD_TO_TENTH_DEGREES   572.958f

struct gesture_demo_state {
	lv_obj_t *card;
	lv_obj_t *status;
	lv_obj_t *metrics;
	lv_obj_t *orb;
	lv_point_t screen_size;
	int32_t card_x;
	int32_t card_y;
	int32_t start_x;
	int32_t start_y;
	int32_t base_rotation;
	int32_t rotation;
	float base_scale;
	float scale;
	bool swipe_active;
};

static struct gesture_demo_state demo;

static const char *gesture_direction_name(lv_dir_t direction)
{
	switch (direction) {
	case LV_DIR_LEFT:
		return "LEFT";
	case LV_DIR_RIGHT:
		return "RIGHT";
	case LV_DIR_TOP:
		return "UP";
	case LV_DIR_BOTTOM:
		return "DOWN";
	default:
		return "?";
	}
}

static void set_metrics(void)
{
	lv_label_set_text_fmt(demo.metrics, "ZOOM %d%%   ROTATION %d deg",
			      (int32_t)(demo.scale * 100.0f), demo.rotation / 10);
}

static void reset_demo(lv_event_t *event)
{
	ARG_UNUSED(event);
	demo.card_x = (demo.screen_size.x - CARD_WIDTH) / 2;
	demo.card_y = (demo.screen_size.y - CARD_HEIGHT) / 2 + 5;
	demo.base_scale = 1.0f;
	demo.scale = 1.0f;
	demo.base_rotation = 0;
	demo.rotation = 0;
	demo.swipe_active = false;
	lv_obj_set_pos(demo.card, demo.card_x, demo.card_y);
	lv_obj_set_style_transform_scale(demo.orb, LV_SCALE_NONE, LV_PART_MAIN);
	lv_obj_set_style_transform_rotation(demo.orb, 0, LV_PART_MAIN);
	lv_obj_set_style_border_color(demo.card, lv_color_hex(0x3c617f), LV_PART_MAIN);
	lv_obj_set_style_bg_color(demo.orb, lv_color_hex(0x36d6c3), LV_PART_MAIN);
	lv_label_set_text(demo.status, "READY  |  USE TWO FINGERS ON THE CARD");
	set_metrics();
}

static void handle_pinch_gesture(lv_event_t *event)
{
	lv_indev_gesture_state_t state = lv_event_get_gesture_state(event, LV_INDEV_GESTURE_PINCH);

	if (state == LV_INDEV_GESTURE_STATE_RECOGNIZED) {
		float event_scale = lv_event_get_pinch_scale(event);

		if (event_scale > 0.0f) {
			demo.scale =
				clamp(demo.base_scale * event_scale, ORB_MIN_SCALE, ORB_MAX_SCALE);
			lv_obj_set_style_transform_scale(
				demo.orb, (int32_t)(demo.scale * LV_SCALE_NONE), LV_PART_MAIN);
			lv_obj_set_style_border_color(demo.card, lv_color_hex(0x36d6c3),
						      LV_PART_MAIN);
			lv_label_set_text(demo.status, "PINCH  |  SPREAD OR SQUEEZE");
			set_metrics();
		}
	} else if (state == LV_INDEV_GESTURE_STATE_ENDED) {
		demo.base_scale = demo.scale;
		lv_label_set_text(demo.status, "PINCH SAVED  |  TRY ANOTHER GESTURE");
	}
}

static void handle_rotation_gesture(lv_event_t *event)
{
	lv_indev_gesture_state_t state = lv_event_get_gesture_state(event, LV_INDEV_GESTURE_ROTATE);

	if (state == LV_INDEV_GESTURE_STATE_RECOGNIZED) {
		int32_t delta = (int32_t)(lv_event_get_rotation(event) * RAD_TO_TENTH_DEGREES);

		demo.rotation =
			clamp(demo.base_rotation + delta, -ORB_MAX_ROTATION, ORB_MAX_ROTATION);
		lv_obj_set_style_transform_rotation(demo.orb, demo.rotation, LV_PART_MAIN);
		lv_obj_set_style_border_color(demo.card, lv_color_hex(0xffc857), LV_PART_MAIN);
		lv_label_set_text(demo.status, "ROTATE  |  TURN BOTH FINGERS");
		set_metrics();
	} else if (state == LV_INDEV_GESTURE_STATE_ENDED) {
		demo.base_rotation = demo.rotation;
		lv_label_set_text(demo.status, "ROTATION SAVED  |  KEEP EXPLORING");
	}
}

static void handle_two_fingers_swipe_gesture(lv_event_t *event)
{
	lv_indev_gesture_state_t state =
		lv_event_get_gesture_state(event, LV_INDEV_GESTURE_TWO_FINGERS_SWIPE);

	if (state == LV_INDEV_GESTURE_STATE_RECOGNIZED) {
		lv_dir_t direction = lv_event_get_two_fingers_swipe_dir(event);
		int32_t distance = (int32_t)lv_event_get_two_fingers_swipe_distance(event);
		int32_t x;
		int32_t y;

		if (!demo.swipe_active) {
			demo.start_x = demo.card_x;
			demo.start_y = demo.card_y;
			demo.swipe_active = true;
		}
		x = demo.start_x;
		y = demo.start_y;

		switch (direction) {
		case LV_DIR_LEFT:
			x -= distance;
			break;
		case LV_DIR_RIGHT:
			x += distance;
			break;
		case LV_DIR_TOP:
			y -= distance;
			break;
		case LV_DIR_BOTTOM:
			y += distance;
			break;
		default:
			break;
		}

		demo.card_x = clamp(x, 8, demo.screen_size.x - CARD_WIDTH - 8);
		demo.card_y = clamp(y, 64, demo.screen_size.y - CARD_HEIGHT - 38);
		lv_obj_set_pos(demo.card, demo.card_x, demo.card_y);
		lv_obj_set_style_border_color(demo.card, lv_color_hex(0xb28dff), LV_PART_MAIN);
		lv_label_set_text_fmt(demo.status, "SWIPE %s  |  %d px",
				      gesture_direction_name(direction), distance);
	} else if (state == LV_INDEV_GESTURE_STATE_ENDED) {
		demo.swipe_active = false;
		lv_label_set_text(demo.status, "SWIPE COMPLETE  |  CARD MOVED");
	}
}

static void gesture_event(lv_event_t *event)
{
	switch (lv_event_get_gesture_type(event)) {
	case LV_INDEV_GESTURE_PINCH:
		handle_pinch_gesture(event);
		break;
	case LV_INDEV_GESTURE_ROTATE:
		handle_rotation_gesture(event);
		break;
	case LV_INDEV_GESTURE_TWO_FINGERS_SWIPE:
		handle_two_fingers_swipe_gesture(event);
		break;
	default:
		break;
	}
}

static lv_indev_t *find_pointer_indev(void)
{
	for (lv_indev_t *indev = lv_indev_get_next(NULL); indev != NULL;
	     indev = lv_indev_get_next(indev)) {
		if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
			return indev;
		}
	}

	return NULL;
}

static void create_gesture_demo(void)
{
	lv_obj_t *screen = lv_screen_active();
	lv_obj_t *title;
	lv_obj_t *hint;
	lv_obj_t *orb_core;
	lv_obj_t *card_title;
	lv_obj_t *card_hint;
	lv_obj_t *reset_button;
	lv_obj_t *reset_label;
	lv_indev_t *indev;

	demo.screen_size.x = lv_display_get_horizontal_resolution(lv_display_get_default());
	demo.screen_size.y = lv_display_get_vertical_resolution(lv_display_get_default());
	if (demo.screen_size.x < 300 || demo.screen_size.y < 220) {
		LOG_ERR("Gesture demo needs a display of at least 300x220 pixels");
		return;
	}

	lv_obj_set_style_bg_color(screen, lv_color_hex(0x0d1726), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_pad_all(screen, 0, LV_PART_MAIN);
	lv_obj_set_scrollbar_mode(screen, LV_SCROLLBAR_MODE_OFF);

	title = lv_label_create(screen);
	lv_label_set_text(title, "GESTURE LAB");
	lv_obj_set_pos(title, 24, 14);
	lv_obj_set_style_text_color(title, lv_color_hex(0xf4f7fb), LV_PART_MAIN);
	lv_obj_set_style_text_font(title, &lv_font_montserrat_24, LV_PART_MAIN);

	hint = lv_label_create(screen);
	lv_label_set_text(hint, "TWO FINGERS  /  PINCH  /  ROTATE  /  SWIPE");
	lv_obj_set_pos(hint, 26, 44);
	lv_obj_set_style_text_color(hint, lv_color_hex(0x9aafc3), LV_PART_MAIN);
	lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, LV_PART_MAIN);

	demo.card = lv_obj_create(screen);
	lv_obj_set_size(demo.card, CARD_WIDTH, CARD_HEIGHT);
	demo.card_x = (demo.screen_size.x - CARD_WIDTH) / 2;
	demo.card_y = (demo.screen_size.y - CARD_HEIGHT) / 2 + 5;
	lv_obj_set_pos(demo.card, demo.card_x, demo.card_y);
	lv_obj_set_clickable(demo.card, true);
	lv_obj_set_scrollable(demo.card, false);
	lv_obj_set_style_bg_color(demo.card, lv_color_hex(0x182940), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(demo.card, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_radius(demo.card, 22, LV_PART_MAIN);
	lv_obj_set_style_border_width(demo.card, 2, LV_PART_MAIN);
	lv_obj_set_style_border_color(demo.card, lv_color_hex(0x3c617f), LV_PART_MAIN);
	lv_obj_set_style_shadow_width(demo.card, 18, LV_PART_MAIN);
	lv_obj_set_style_shadow_color(demo.card, lv_color_hex(0x06101c), LV_PART_MAIN);

	demo.orb = lv_obj_create(demo.card);
	lv_obj_set_size(demo.orb, ORB_SIZE, ORB_SIZE);
	lv_obj_set_pos(demo.orb, 22, 35);
	lv_obj_set_style_radius(demo.orb, 14, LV_PART_MAIN);
	lv_obj_set_style_bg_color(demo.orb, lv_color_hex(0x36d6c3), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(demo.orb, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(demo.orb, 2, LV_PART_MAIN);
	lv_obj_set_style_border_color(demo.orb, lv_color_hex(0xb7fff4), LV_PART_MAIN);
	lv_obj_set_style_shadow_width(demo.orb, 12, LV_PART_MAIN);
	lv_obj_set_style_shadow_color(demo.orb, lv_color_hex(0x36d6c3), LV_PART_MAIN);
	lv_obj_set_style_transform_pivot_x(demo.orb, ORB_SIZE / 2, LV_PART_MAIN);
	lv_obj_set_style_transform_pivot_y(demo.orb, ORB_SIZE / 2, LV_PART_MAIN);
	lv_obj_set_style_transform_scale(demo.orb, LV_SCALE_NONE, LV_PART_MAIN);

	orb_core = lv_obj_create(demo.orb);
	lv_obj_set_size(orb_core, 12, 12);
	lv_obj_set_pos(orb_core, ORB_SIZE - 19, 7);
	lv_obj_set_style_radius(orb_core, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_bg_color(orb_core, lv_color_hex(0xeafffb), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(orb_core, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(orb_core, 0, LV_PART_MAIN);

	card_title = lv_label_create(demo.card);
	lv_label_set_text(card_title, "GESTURE TILE");
	lv_obj_set_pos(card_title, 108, 38);
	lv_obj_set_style_text_color(card_title, lv_color_hex(0xf4f7fb), LV_PART_MAIN);
	lv_obj_set_style_text_font(card_title, &lv_font_montserrat_16, LV_PART_MAIN);

	card_hint = lv_label_create(demo.card);
	lv_label_set_text(card_hint, "Pinch to zoom\nRotate to turn\nSwipe to move");
	lv_obj_set_pos(card_hint, 109, 65);
	lv_obj_set_style_text_color(card_hint, lv_color_hex(0xa6bacd), LV_PART_MAIN);
	lv_obj_set_style_text_font(card_hint, &lv_font_montserrat_12, LV_PART_MAIN);

	demo.status = lv_label_create(screen);
	lv_label_set_text(demo.status, "READY  |  PLACE TWO FINGERS ON THE CARD");
	lv_obj_align(demo.status, LV_ALIGN_BOTTOM_LEFT, 24, -27);
	lv_obj_set_style_text_color(demo.status, lv_color_hex(0x36d6c3), LV_PART_MAIN);
	lv_obj_set_style_text_font(demo.status, &lv_font_montserrat_12, LV_PART_MAIN);

	demo.metrics = lv_label_create(screen);
	lv_label_set_text(demo.metrics, "ZOOM 100%   ROTATION 0 deg");
	lv_obj_align(demo.metrics, LV_ALIGN_BOTTOM_LEFT, 24, -8);
	lv_obj_set_style_text_color(demo.metrics, lv_color_hex(0x8fa6bc), LV_PART_MAIN);
	lv_obj_set_style_text_font(demo.metrics, &lv_font_montserrat_12, LV_PART_MAIN);

	reset_button = lv_button_create(screen);
	lv_obj_set_size(reset_button, 82, 34);
	lv_obj_align(reset_button, LV_ALIGN_BOTTOM_RIGHT, -20, -14);
	lv_obj_set_style_bg_color(reset_button, lv_color_hex(0x263b51), LV_PART_MAIN);
	lv_obj_set_style_radius(reset_button, 12, LV_PART_MAIN);
	lv_obj_add_event_cb(reset_button, reset_demo, LV_EVENT_CLICKED, NULL);
	reset_label = lv_label_create(reset_button);
	lv_label_set_text(reset_label, "RESET");
	lv_obj_center(reset_label);
	lv_obj_set_style_text_color(reset_label, lv_color_hex(0xf4f7fb), LV_PART_MAIN);
	lv_obj_set_style_text_font(reset_label, &lv_font_montserrat_12, LV_PART_MAIN);

	demo.base_scale = 1.0f;
	demo.scale = 1.0f;
	demo.base_rotation = 0;
	demo.rotation = 0;
	demo.swipe_active = false;
	set_metrics();

	indev = find_pointer_indev();
	if (indev == NULL) {
		LOG_WRN("No pointer input device found; gesture demo is idle");
		return;
	}
	lv_indev_set_pinch_up_threshold(indev, PINCH_UP_THRESHOLD);
	lv_indev_set_pinch_down_threshold(indev, PINCH_DOWN_THRESHOLD);
	lv_indev_set_rotation_rad_threshold(indev, ROTATION_THRESHOLD_RAD);
	lv_indev_add_event_cb(indev, gesture_event, LV_EVENT_GESTURE, NULL);
}

int main(void)
{
	const struct device *display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	int ret;

	if (!device_is_ready(display_dev)) {
		LOG_ERR("Display device is not ready");
		return -ENODEV;
	}

	create_gesture_demo();
	lv_timer_handler();

	ret = display_blanking_off(display_dev);
	if (ret < 0 && ret != -ENOSYS) {
		LOG_ERR("Failed to turn blanking off (error %d)", ret);
		return ret;
	}

	while (true) {
		uint32_t sleep_ms = lv_timer_handler();

		k_msleep(MIN(sleep_ms, INT32_MAX));
	}

	return 0;
}
