/*
 * Copyright (c) 2020 Jabil Inc.
 * Copyright (c) 2023 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_input_sdl_touch

#include <stdbool.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include "input_sdl_touch_bottom.h"

LOG_MODULE_REGISTER(sdl_input, CONFIG_INPUT_LOG_LEVEL);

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
		input_report_abs(data->dev, INPUT_ABS_X, data->x);
		input_report_abs(data->dev, INPUT_ABS_Y, data->y);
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

#define INPUT_SDL_TOUCH_DEFINE(inst)                                                               \
	static struct sdl_touch_data sdl_data_##inst = {                                           \
		.bottom = {                                                                        \
			.display_dev = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(inst, display)),      \
		},                                                                                 \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, sdl_init, NULL, &sdl_data_##inst, NULL, POST_KERNEL,           \
			      CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(INPUT_SDL_TOUCH_DEFINE)
