/*
 * Copyright 2023 Fabian Blatz <fabianblatz@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_MODULES_LVGL_LVGL_COMMON_INPUT_H_
#define ZEPHYR_MODULES_LVGL_LVGL_COMMON_INPUT_H_

#include <lvgl.h>
#include <zephyr/device.h>
#include <zephyr/input/input.h>

#ifdef __cplusplus
extern "C" {
#endif

struct lvgl_common_input_config {
	struct k_msgq *event_msgq;
	const struct device *display_dev;
};

/* Only the members of lv_indev_data_t that the input devices set, to keep the queues small */
struct lvgl_input_event {
	lv_point_t point;
	uint32_t key;
	int16_t enc_diff;
	uint8_t btn_id;
	bool pressed;
};

struct lvgl_common_input_data {
	lv_indev_t *indev;
	struct lvgl_input_event pending_event;
	struct lvgl_input_event previous_event;
};

int lvgl_input_register_driver(lv_indev_type_t indev_type, const struct device *dev,
			       lv_indev_read_cb_t read_cb);
int lvgl_init_input_devices(void);

#define LVGL_INPUT_EVENT_MSGQ(identifier, type) lvgl_input_msgq_##type##_##identifier
#define LVGL_INPUT_DEVICE(inst)                 DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(inst, input))

#define LVGL_COORD_VALID(coord) IN_RANGE(coord, LV_COORD_MIN, LV_COORD_MAX)
#define LVGL_KEY_VALID(key)     IN_RANGE(key, 0, UINT8_MAX)

#define LVGL_INPUT_DEFINE(input_device, lvgl_device, identifier, type, msg_type, msgq_size,        \
			  process_evt_cb)                                                          \
	INPUT_CALLBACK_DEFINE_NAMED(input_device, process_evt_cb, (void *)lvgl_device,             \
				    process_evt_cb_##identifier);                                  \
	K_MSGQ_DEFINE_STATIC_TYPE(lvgl_input_msgq_##type##_##identifier, msg_type, msgq_size)

#define LVGL_INPUT_INST_DEFINE(inst, type, msgq_size, process_evt_cb)                              \
	LVGL_INPUT_DEFINE(LVGL_INPUT_DEVICE(inst), DEVICE_DT_INST_GET(inst), inst, type,           \
			  struct lvgl_input_event, msgq_size, process_evt_cb)

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_MODULES_LVGL_LVGL_COMMON_INPUT_H_ */
