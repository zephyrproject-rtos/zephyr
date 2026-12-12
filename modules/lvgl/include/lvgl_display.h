/*
 * Copyright (c) 2019 Jan Van Winkel <jan.van_winkel@dxplore.eu>
 * Copyright 2023 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_MODULES_LVGL_DISPLAY_H_
#define ZEPHYR_MODULES_LVGL_DISPLAY_H_

#include <zephyr/drivers/display.h>
#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

#if (CONFIG_LV_Z_BITS_PER_PIXEL == 1) || defined(CONFIG_LV_COLOR_FORMAT_I1)
#define IS_MONOCHROME_DISPLAY 1
#else
#define IS_MONOCHROME_DISPLAY 0
#endif

struct lvgl_disp_data {
	const struct device *display_dev;
	struct display_capabilities cap;
#ifdef CONFIG_LV_Z_FLUSH_THREAD
	struct k_sem flush_complete;
#endif
#ifdef CONFIG_LV_Z_MONOCHROME_CONVERSION_BUFFER
	uint8_t *mono_conv_buf;
	uint32_t mono_conv_buf_size;
#endif
	bool blanking_on;
};

struct lvgl_display_flush {
	lv_display_t *display;
	uint16_t x;
	uint16_t y;
	struct display_buffer_descriptor desc;
	void *buf;
};

/**
 * @brief Derive the logical display resolution from the display capabilities
 *
 * The driver reports the physical panel resolution and the current rotation.
 * The logical geometry swaps the axes for 90 and 270 degree rotations.
 *
 * @param cap Display capabilities as returned by display_get_capabilities()
 * @param hor_res Pointer to store the logical horizontal resolution
 * @param ver_res Pointer to store the logical vertical resolution
 */
static inline void lvgl_display_logical_resolution(const struct display_capabilities *cap,
						   uint16_t *hor_res, uint16_t *ver_res)
{
	*hor_res = cap->x_resolution;
	*ver_res = cap->y_resolution;

	if (cap->current_orientation == DISPLAY_ORIENTATION_ROTATED_90 ||
	    cap->current_orientation == DISPLAY_ORIENTATION_ROTATED_270) {
		*hor_res = cap->y_resolution;
		*ver_res = cap->x_resolution;
	}
}

void lvgl_flush_cb_mono(lv_display_t *display, const lv_area_t *area, uint8_t *px_map);
void lvgl_flush_cb_8bit(lv_display_t *display, const lv_area_t *area, uint8_t *px_map);
void lvgl_flush_cb_16bit(lv_display_t *display, const lv_area_t *area, uint8_t *px_map);
void lvgl_flush_cb_24bit(lv_display_t *display, const lv_area_t *area, uint8_t *px_map);
void lvgl_flush_cb_32bit(lv_display_t *display, const lv_area_t *area, uint8_t *px_map);

void lvgl_rounder_cb_mono(lv_event_t *e);

int set_lvgl_rendering_cb(lv_display_t *display);

void lvgl_flush_display(struct lvgl_display_flush *request);

#ifdef CONFIG_LV_Z_USE_ROUNDER_CB
void lvgl_rounder_cb(lv_event_t *e);
#endif

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_MODULES_LVGL_DISPLAY_H_ */
