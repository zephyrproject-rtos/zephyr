/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Build test of the Microchip XLCDC extended display API: every function of
 * <zephyr/drivers/display/mchp_xlcdc_g1.h> is called once, so a change of a
 * prototype or a type breaks this build.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/display/mchp_xlcdc_g1.h>
#include <zephyr/kernel.h>

static const struct device *const base = DEVICE_DT_GET(DT_NODELABEL(xlcdc_base_layer));
static const struct device *const heo = DEVICE_DT_GET(DT_NODELABEL(xlcdc_heo_layer));

static uint32_t image[64 * 32] __aligned(64);

int main(void)
{
	struct mchp_xlcdc_g1_heo_rgb_surface rgb = {
		.buf = image,
		.pixel_format = MCHP_XLCDC_G1_RGBMODE_ARGB_8888,
		.filter = MCHP_XLCDC_G1_HEO_FILTER_BICUBIC,
		.img_w = 64,
		.img_h = 32,
		.win_w = 128,
		.win_h = 64,
		.xstride = 0,
	};
	struct mchp_xlcdc_g1_heo_yuv_surface yuv = {
		.mode = MCHP_XLCDC_G1_HEO_YCC_YUYV_422,
		.buf = image,
		.cb_buf = NULL,
		.cr_buf = NULL,
		.img_w = 64,
		.img_h = 32,
		.win_w = 64,
		.win_h = 32,
	};
	struct mchp_xlcdc_g1_error_counters err;
	int ret = 0;

	ret |= mchp_xlcdc_g1_commit_begin(base);
	ret |= mchp_xlcdc_g1_set_position(heo, 10, 20);
	ret |= mchp_xlcdc_g1_set_window_size(heo, 64, 32);
	ret |= mchp_xlcdc_g1_set_alpha(heo, 200);
	ret |= mchp_xlcdc_g1_set_premultiplied(heo, true);
	ret |= mchp_xlcdc_g1_heo_set_above(heo, false);
	ret |= mchp_xlcdc_g1_heo_get_above(heo);
	ret |= mchp_xlcdc_g1_enable(heo, true);
	ret |= mchp_xlcdc_g1_set_scanout(base, image, 0);
	ret |= mchp_xlcdc_g1_set_scanout_fmt(base, image, 0, MCHP_XLCDC_G1_RGBMODE_RGB_565);
	ret |= mchp_xlcdc_g1_set_framebuffer(heo, image, NULL);
	ret |= mchp_xlcdc_g1_get_format(base);
	ret |= mchp_xlcdc_g1_swap_buffers(base);
	ret |= mchp_xlcdc_g1_set_discard_area(base, 0, 0, 16, 16, true);
	ret |= mchp_xlcdc_g1_commit_end(base);
	ret |= mchp_xlcdc_g1_get_error_counters(base, &err);
	ret |= mchp_xlcdc_g1_reset_error_counters(base);
	ret |= mchp_xlcdc_g1_wait_row(base, 0, K_NO_WAIT);
	ret |= mchp_xlcdc_g1_wait_row_field(base, 0, K_MSEC(20));
	ret |= mchp_xlcdc_g1_heo_display_rgb(heo, &rgb);
	ret |= mchp_xlcdc_g1_heo_set_window(heo, 0, 0, 128, 64);
	ret |= mchp_xlcdc_g1_heo_set_crop(heo, image, 32, 16, 128, 0, 0, 128, 64);
	ret |= mchp_xlcdc_g1_heo_display_yuv(heo, &yuv);

	return ret;
}
