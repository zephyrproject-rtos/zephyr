/*
 * Copyright (c) 2020 Jabil Inc.
 * Copyright (c) 2023 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_input_sdl_touch

#include <stdbool.h>
#include <zephyr/input/input.h>
#include <zephyr/input/input_touch.h>
#include <zephyr/logging/log.h>
#include "input_sdl_touch_bottom.h"

LOG_MODULE_REGISTER(sdl_input, CONFIG_INPUT_LOG_LEVEL);

struct sdl_touch_config {
	struct input_touchscreen_common_config common;
};

INPUT_TOUCH_STRUCT_CHECK(struct sdl_touch_config);

struct sdl_touch_data {
	struct input_common_data common;
	struct sdl_input_data bottom;
};

static void sdl_input_callback(struct sdl_input_data *data)
{
	if (data->just_released == true) {
		input_report_key(data->dev, INPUT_BTN_TOUCH, 0);
		input_sync(data->dev);
		data->just_released = false;
	}

	if (data->pressed) {
		input_touchscreen_report_pos(data->dev, data->x, data->y);
		input_report_key(data->dev, INPUT_BTN_TOUCH, 1);
		input_sync(data->dev);
	}

	if (data->middle_pending) {
		input_report_key(data->dev, INPUT_BTN_MIDDLE, data->middle);
		input_sync(data->dev);
		data->middle_pending = false;
	}

	if (data->right_pending) {
		input_report_key(data->dev, INPUT_BTN_RIGHT, data->right);
		input_sync(data->dev);
		data->right_pending = false;
	}

	if (data->wheel != 0) {
		input_report_rel(data->dev, INPUT_REL_WHEEL, data->wheel);
		input_sync(data->dev);
		data->wheel = 0;
	}
}

static int sdl_init(const struct device *dev)
{
	struct sdl_touch_data *data = dev->data;

	LOG_INF("Init '%s' device", dev->name);

	data->bottom.dev = dev;
	data->bottom.callback = sdl_input_callback;
	sdl_input_init_bottom(&data->bottom);

	return 0;
}

/* The pointer position is already in pixels of the display: it is not scaled to it */
#define INPUT_SDL_TOUCH_DEFINE(inst)                                                               \
	static const struct sdl_touch_config sdl_config_##inst = {                                 \
		.common = {                                                                        \
			.screen_width = DT_INST_PROP(inst, screen_width),                          \
			.screen_height = DT_INST_PROP(inst, screen_height),                        \
			.inverted_x = DT_INST_PROP(inst, inverted_x),                              \
			.inverted_y = DT_INST_PROP(inst, inverted_y),                              \
			.swapped_x_y = DT_INST_PROP(inst, swapped_x_y),                            \
		},                                                                                 \
	};                                                                                         \
	static struct sdl_touch_data sdl_data_##inst = {                                           \
		.bottom = {                                                                        \
			.display_dev = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(inst, display)),      \
		},                                                                                 \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, sdl_init, NULL, &sdl_data_##inst, &sdl_config_##inst,          \
			      POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(INPUT_SDL_TOUCH_DEFINE)
