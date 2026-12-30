/*
 * Copyright 2023 Fabian Blatz <fabianblatz@gmail.com>
 * Copyright 2025 Abderrahmane JARMOUNI
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_lvgl_pointer_input

#include "lvgl_common_input.h"
#include "lvgl_pointer_input.h"

#include <lvgl_display.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(lvgl, CONFIG_LV_Z_LOG_LEVEL);

struct lvgl_pointer_input_config {
	struct lvgl_common_input_config common_config; /* Needs to be first member */
	bool swap_xy;
	bool invert_x;
	bool invert_y;
};

/* LVGL gesture recognizers track two contacts, plain pointer input only needs one */
#define LVGL_POINTER_MAX_TOUCHES (IS_ENABLED(CONFIG_LV_USE_GESTURE_RECOGNITION) ? 2 : 1)

struct lvgl_pointer_touch {
	lv_point_t point;
	lv_indev_state_t state;
};

/* One touch per multi-touch slot, slot 0 drives the LVGL pointer */
struct lvgl_pointer_event {
	struct lvgl_pointer_touch touches[LVGL_POINTER_MAX_TOUCHES];
};

struct lvgl_pointer_input_data {
	struct lvgl_common_input_data common_data;
	struct lvgl_pointer_touch touches[LVGL_POINTER_MAX_TOUCHES];
	struct lvgl_pointer_event previous_event;
	int32_t slot;
	bool dirty;
};

static void lvgl_pointer_transform_point(const struct lvgl_pointer_input_config *cfg,
					 const struct display_capabilities *cap,
					 const lv_point_t *raw_point, lv_point_t *point)
{
	lv_point_t tmp_point = *raw_point;

	if (cfg->invert_x) {
		if (cap->current_orientation == DISPLAY_ORIENTATION_NORMAL ||
		    cap->current_orientation == DISPLAY_ORIENTATION_ROTATED_180) {
			tmp_point.x = cap->x_resolution - tmp_point.x;
		} else {
			tmp_point.x = cap->y_resolution - tmp_point.x;
		}
	}

	if (cfg->invert_y) {
		if (cap->current_orientation == DISPLAY_ORIENTATION_NORMAL ||
		    cap->current_orientation == DISPLAY_ORIENTATION_ROTATED_180) {
			tmp_point.y = cap->y_resolution - tmp_point.y;
		} else {
			tmp_point.y = cap->x_resolution - tmp_point.y;
		}
	}

	/* rotate touch point to match display rotation */
	switch (cap->current_orientation) {
	case DISPLAY_ORIENTATION_NORMAL:
		point->x = tmp_point.x;
		point->y = tmp_point.y;
		break;
	case DISPLAY_ORIENTATION_ROTATED_90:
		point->x = tmp_point.y;
		point->y = cap->y_resolution - tmp_point.x;
		break;
	case DISPLAY_ORIENTATION_ROTATED_180:
		point->x = cap->x_resolution - tmp_point.x;
		point->y = cap->y_resolution - tmp_point.y;
		break;
	case DISPLAY_ORIENTATION_ROTATED_270:
		point->x = cap->x_resolution - tmp_point.y;
		point->y = tmp_point.x;
		break;
	default:
		LOG_ERR("Invalid display orientation");
		break;
	}

	/* filter readings within display */
	if (point->x <= 0) {
		point->x = 0;
	} else if (point->x >= cap->x_resolution) {
		point->x = cap->x_resolution - 1;
	}

	if (point->y <= 0) {
		point->y = 0;
	} else if (point->y >= cap->y_resolution) {
		point->y = cap->y_resolution - 1;
	}
}

static void lvgl_pointer_process_event(struct input_event *evt, void *user_data)
{
	const struct device *dev = user_data;
	const struct lvgl_pointer_input_config *cfg = dev->config;
	struct lvgl_pointer_input_data *data = dev->data;
	lv_display_t *disp = lv_indev_get_display(data->common_data.indev);
	struct lvgl_disp_data *disp_data = (struct lvgl_disp_data *)lv_display_get_user_data(disp);
	struct lvgl_pointer_touch *touch;
	struct lvgl_pointer_event event;

	if (disp_data == NULL) {
		LOG_WRN_ONCE("disp_data is NULL");
		return;
	}

	if (evt->type == INPUT_EV_SYN) {
		if (evt->code != INPUT_SYN_REPORT || !data->dirty) {
			return;
		}
		data->dirty = false;

		for (uint8_t i = 0U; i < LVGL_POINTER_MAX_TOUCHES; i++) {
			lvgl_pointer_transform_point(cfg, &disp_data->cap, &data->touches[i].point,
						     &event.touches[i].point);
			event.touches[i].state = data->touches[i].state;
		}

		/* Every event holds the complete pointer state, so keep the newest one. */
		if (k_msgq_put_overwrite(cfg->common_config.event_msgq, &event) != 0) {
			LOG_WRN("Input queue full, discarded oldest event");
		}
		return;
	}

	if (evt->type == INPUT_EV_ABS && evt->code == INPUT_ABS_MT_SLOT) {
		data->slot = evt->value;
		return;
	}

	/* Contacts in slots beyond LVGL_POINTER_MAX_TOUCHES are ignored */
	if (!IN_RANGE(data->slot, 0, LVGL_POINTER_MAX_TOUCHES - 1)) {
		return;
	}

	touch = &data->touches[data->slot];

	switch (evt->type) {
	case INPUT_EV_ABS:
		switch (evt->code) {
		case INPUT_ABS_X:
			if (cfg->swap_xy) {
				touch->point.y = evt->value;
			} else {
				touch->point.x = evt->value;
			}
			data->dirty = true;
			break;
		case INPUT_ABS_Y:
			if (cfg->swap_xy) {
				touch->point.x = evt->value;
			} else {
				touch->point.y = evt->value;
			}
			data->dirty = true;
			break;
		default:
			break;
		}
		break;
	case INPUT_EV_KEY:
		switch (evt->code) {
		case INPUT_BTN_TOUCH:
		case INPUT_BTN_LEFT:
			touch->state =
				evt->value != 0 ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
			data->dirty = true;
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}
}

#ifdef CONFIG_LV_USE_GESTURE_RECOGNITION
static void lvgl_pointer_process_gestures(lv_indev_t *indev, lv_indev_data_t *data,
					  const struct lvgl_pointer_event *event)
{
	lv_indev_touch_data_t touches[LVGL_POINTER_MAX_TOUCHES];

	for (uint8_t i = 0U; i < LVGL_POINTER_MAX_TOUCHES; i++) {
		touches[i] = (lv_indev_touch_data_t){
			.point = event->touches[i].point,
			.state = event->touches[i].state,
			.id = i,
		};
	}

	lv_indev_gesture_recognizers_update(indev, touches, LVGL_POINTER_MAX_TOUCHES);
	lv_indev_gesture_recognizers_set_data(indev, data);
}
#endif /* CONFIG_LV_USE_GESTURE_RECOGNITION */

static void lvgl_pointer_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
	const struct device *dev = lv_indev_get_user_data(indev);
	const struct lvgl_pointer_input_config *cfg = dev->config;
	struct lvgl_pointer_input_data *pointer_data = dev->data;
	struct lvgl_pointer_event *event = &pointer_data->previous_event;
	int ret;

	/* If the queue is empty, the previous event is reported again */
	ret = k_msgq_get(cfg->common_config.event_msgq, event, K_NO_WAIT);

#ifdef CONFIG_LV_USE_GESTURE_RECOGNITION
	lvgl_pointer_process_gestures(indev, data, event);
#endif /* CONFIG_LV_USE_GESTURE_RECOGNITION */

	/* Set after the gesture data, which overwrites the state */
	data->point = event->touches[0].point;
	data->state = event->touches[0].state;
	data->continue_reading = ret == 0 && k_msgq_num_used_get(cfg->common_config.event_msgq) > 0;
}

int lvgl_pointer_input_init(const struct device *dev)
{
	return lvgl_input_register_driver(LV_INDEV_TYPE_POINTER, dev, lvgl_pointer_read_cb);
}

#define LVGL_POINTER_INPUT_DEFINE(inst)                                                            \
	LVGL_INPUT_DEFINE(LVGL_INPUT_DEVICE(inst), DEVICE_DT_INST_GET(inst), inst, pointer,        \
			  struct lvgl_pointer_event, CONFIG_LV_Z_POINTER_INPUT_MSGQ_COUNT,         \
			  lvgl_pointer_process_event);                                             \
	static const struct lvgl_pointer_input_config lvgl_pointer_input_config_##inst = {         \
		.common_config.event_msgq = &LVGL_INPUT_EVENT_MSGQ(inst, pointer),                 \
		.common_config.display_dev =                                                       \
			DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(inst, display)),                     \
		.swap_xy = DT_INST_PROP(inst, swap_xy),                                            \
		.invert_x = DT_INST_PROP(inst, invert_x),                                          \
		.invert_y = DT_INST_PROP(inst, invert_y),                                          \
	};                                                                                         \
	static struct lvgl_pointer_input_data lvgl_pointer_input_data_##inst;                      \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &lvgl_pointer_input_data_##inst,                   \
			      &lvgl_pointer_input_config_##inst, POST_KERNEL,                      \
			      CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(LVGL_POINTER_INPUT_DEFINE)

#ifdef CONFIG_LV_Z_POINTER_FROM_CHOSEN_TOUCH

#define CHOSEN_TOUCH_DEV                 DEVICE_DT_GET(DT_CHOSEN(zephyr_touch))
#define LVGL_CHOSEN_TOUCH_POINTER_DEV_ID pointer_chosen_zephyr_touch

DEVICE_DECLARE(LVGL_CHOSEN_TOUCH_POINTER_DEV_ID);

LVGL_INPUT_DEFINE(CHOSEN_TOUCH_DEV, DEVICE_GET(LVGL_CHOSEN_TOUCH_POINTER_DEV_ID),
		  LVGL_CHOSEN_TOUCH_POINTER_DEV_ID, pointer, struct lvgl_pointer_event,
		  CONFIG_LV_Z_POINTER_INPUT_MSGQ_COUNT, lvgl_pointer_process_event);

static const struct lvgl_pointer_input_config chosen_touch_pointer_config = {
	.common_config.event_msgq =
		&LVGL_INPUT_EVENT_MSGQ(LVGL_CHOSEN_TOUCH_POINTER_DEV_ID, pointer),
#ifdef CONFIG_LV_Z_POINTER_FROM_CHOSEN_TOUCH_INFER_DISPLAY
	.common_config.display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display)),
#endif /* CONFIG_LV_Z_POINTER_FROM_CHOSEN_TOUCH_INFER_DISPLAY */
};
static struct lvgl_pointer_input_data chosen_touch_pointer_data;

DEVICE_DEFINE(LVGL_CHOSEN_TOUCH_POINTER_DEV_ID, STRINGIFY(LVGL_CHOSEN_TOUCH_POINTER_DEV_ID), NULL,
							  NULL, &chosen_touch_pointer_data,
							  &chosen_touch_pointer_config, POST_KERNEL,
							  CONFIG_INPUT_INIT_PRIORITY, NULL);

const struct device *lvgl_pointer_from_chosen_get(void)
{
	return DEVICE_GET(LVGL_CHOSEN_TOUCH_POINTER_DEV_ID);
}

#endif /* CONFIG_LV_Z_POINTER_FROM_CHOSEN_TOUCH */
