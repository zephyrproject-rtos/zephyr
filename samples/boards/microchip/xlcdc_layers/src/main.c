/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * XLCDC layers: a base layer background, a translucent OVR1 square that moves
 * and fades, and a small YCbCr color-bar image that HEO zooms into a larger
 * window, every change of a frame committed together.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/display/mchp_xlcdc_g1.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(xlcdc_layers, LOG_LEVEL_INF);

#define BASE_NODE DT_NODELABEL(xlcdc_base_layer)
#define PANEL_W   DT_PROP(BASE_NODE, width)
#define PANEL_H   DT_PROP(BASE_NODE, height)
#define SQ_SIZE   DT_PROP(DT_NODELABEL(xlcdc_ovr1_layer), width)

/* HEO source image: 8 vertical bars, YCbCr 4:2:2 */
#define IMG_W      160U
#define IMG_H      120U
#define ZOOM_STEPS 180U

static const struct device *const base = DEVICE_DT_GET(BASE_NODE);
static const struct device *const ovr1 = DEVICE_DT_GET(DT_NODELABEL(xlcdc_ovr1_layer));
static const struct device *const heo = DEVICE_DT_GET(DT_NODELABEL(xlcdc_heo_layer));

/* Full-window writes are shown in place, so these buffers stay valid while shown. */
static uint16_t background[PANEL_W * PANEL_H] __aligned(64);
static uint32_t square[SQ_SIZE * SQ_SIZE] __aligned(64);
/* One 32-bit word per pixel pair, bytes Y0 Cb Y1 Cr from the lowest address */
static uint32_t bars[(IMG_W / 2U) * IMG_H] __aligned(64);

/* BT.709 limited range Y, Cb, Cr: white, yellow, cyan, green, magenta, red, blue, black */
static const uint8_t bar_ycc[8][3] = {
	{235, 128, 128}, {219, 16, 138}, {188, 154, 16}, {173, 42, 26},
	{78, 214, 230},  {63, 102, 240}, {32, 240, 118}, {16, 128, 128},
};

static void draw(void)
{
	/* Background: a blue-to-green RGB565 gradient. */
	for (uint32_t y = 0U; y < PANEL_H; y++) {
		for (uint32_t x = 0U; x < PANEL_W; x++) {
			uint16_t g = (uint16_t)((y * 63U) / PANEL_H);
			uint16_t b = (uint16_t)(31U - (x * 31U) / PANEL_W);

			background[y * PANEL_W + x] = (uint16_t)((g << 5) | b);
		}
	}

	/* Square: translucent orange, opaque white border (ARGB8888). */
	for (uint32_t y = 0U; y < SQ_SIZE; y++) {
		for (uint32_t x = 0U; x < SQ_SIZE; x++) {
			bool border =
				(x < 4U) || (y < 4U) || (x >= SQ_SIZE - 4U) || (y >= SQ_SIZE - 4U);

			square[y * SQ_SIZE + x] = border ? 0xFFFFFFFFU : 0xA0FF8000U;
		}
	}

	for (uint32_t y = 0U; y < IMG_H; y++) {
		for (uint32_t x = 0U; x < IMG_W; x += 2U) {
			const uint8_t *c = bar_ycc[x / (IMG_W / 8U)];

			bars[y * (IMG_W / 2U) + x / 2U] = ((uint32_t)c[2] << 24) |
							  ((uint32_t)c[0] << 16) |
							  ((uint32_t)c[1] << 8) | c[0];
		}
	}
}

static int show(const struct device *dev, const void *buf, size_t size, uint16_t w, uint16_t h)
{
	struct display_buffer_descriptor desc = {
		.buf_size = size,
		.width = w,
		.height = h,
		.pitch = w,
	};
	int ret = display_write(dev, 0, 0, &desc, buf);

	return (ret != 0) ? ret : display_blanking_off(dev);
}

/* 0 .. max .. 0 over 2 * max steps, @p speed steps a frame */
static uint32_t triangle(uint32_t n, uint32_t speed, uint32_t max)
{
	uint32_t step = (uint32_t)(((uint64_t)n * speed) % (2U * max));

	return (step <= max) ? step : (2U * max - step);
}

static int frame(uint32_t n)
{
	uint16_t x = (uint16_t)triangle(n, 2U, PANEL_W - SQ_SIZE);
	uint16_t y = (uint16_t)triangle(n, 3U, PANEL_H - SQ_SIZE);
	uint8_t alpha = (uint8_t)(64U + triangle(n, 2U, 191U));
	uint16_t win_w =
		(uint16_t)(IMG_W + (2U * IMG_W * triangle(n, 1U, ZOOM_STEPS)) / ZOOM_STEPS);
	uint16_t win_h = (uint16_t)((win_w * IMG_H) / IMG_W);
	int ret;

	/* Everything below is taken at the same start of frame. */
	ret = mchp_xlcdc_g1_commit_begin(base);
	if (ret != 0) {
		return ret;
	}
	ret = mchp_xlcdc_g1_set_position(ovr1, x, y);
	if (ret == 0) {
		ret = mchp_xlcdc_g1_set_alpha(ovr1, alpha);
	}
	if (ret == 0) {
		ret = mchp_xlcdc_g1_heo_set_window(heo, (PANEL_W - win_w) / 2U,
						   (PANEL_H - win_h) / 2U, win_w, win_h);
	}
	if ((ret == 0) && ((n % (2U * ZOOM_STEPS)) == 0U)) {
		/* Each zoom cycle, HEO goes above or below the square. */
		ret = mchp_xlcdc_g1_heo_set_above(heo, (n / (2U * ZOOM_STEPS)) % 2U == 0U);
	}
	if (ret != 0) {
		(void)mchp_xlcdc_g1_commit_end(base);

		return ret;
	}

	return mchp_xlcdc_g1_commit_end(base);
}

int main(void)
{
	struct mchp_xlcdc_g1_heo_yuv_surface s = {
		.mode = MCHP_XLCDC_G1_HEO_YCC_YUYV_422,
		.buf = bars,
		.img_w = IMG_W,
		.img_h = IMG_H,
		.win_w = IMG_W,
		.win_h = IMG_H,
	};
	struct mchp_xlcdc_g1_error_counters err;
	int ret;

	if (!device_is_ready(base) || !device_is_ready(ovr1) || !device_is_ready(heo)) {
		LOG_ERR("Layers not ready");
		return 0;
	}

	draw();
	ret = show(base, background, sizeof(background), PANEL_W, PANEL_H);
	if (ret == 0) {
		ret = show(ovr1, square, sizeof(square), SQ_SIZE, SQ_SIZE);
	}
	if (ret == 0) {
		ret = mchp_xlcdc_g1_heo_display_yuv(heo, &s);
	}
	if (ret != 0) {
		LOG_ERR("Set-up: %d", ret);
		return 0;
	}
	LOG_INF("XLCDC layers running");

	for (uint32_t n = 0U;; n++) {
		/* One update a frame: wait for the first active row, then stage the next frame. */
		ret = mchp_xlcdc_g1_wait_row(base, 0U, K_MSEC(100));
		if (ret == 0) {
			ret = frame(n);
		}
		if (ret != 0) {
			LOG_ERR("Frame %u: %d", n, ret);
			return 0;
		}
		if ((n % 600U) == 599U) {
			(void)mchp_xlcdc_g1_get_error_counters(base, &err);
			LOG_INF("FIFO underflows %u, ATTRE writes %u", err.fifo_underflow,
				err.attre_writes);
		}
	}

	return 0;
}
