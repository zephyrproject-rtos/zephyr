/*
 * Copyright (c) 2019, Linaro Limited
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_video_sw_generator

#include <inttypes.h>

#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/video/video.h>

#include "video_common.h"

LOG_MODULE_REGISTER(video_sw_generator, CONFIG_VIDEO_LOG_LEVEL);

#define VIDEO_PATTERN_COLOR_BAR 0
#define DEFAULT_FRAME_RATE      30
/*
 * The pattern generator needs about 1.5 ms to fill out a 320x160 RGB565
 * buffer and 25 ms for a 720p XRGB32 buffer (tested on i.MX RT1064). So,
 * the max frame rate actually varies between 40 and 666 fps depending on
 * the buffer format. There is no way to determine this value for each
 * format. 60 fps is therefore chosen as a common value in practice.
 */
#define MAX_FRAME_RATE          60
#define MIN_FRAME_RATE          1

/* Default frame configuration */
#define DEFAULT_FRAME_WIDTH  320
#define DEFAULT_FRAME_HEIGHT 160

enum sw_ctrl_idx {
	SW_CTRL_HFLIP,
	SW_CTRL_TEST_PATTERN,
	SW_CTRL_COUNT,
};

/* Static JPEG frame buffers. 2 320x160 color-bar pattern frames, h-flipped. */
static uint8_t jpeg_frame_buffer[] = {
#include "jpeg_frame_buffer.inc"
};

static uint8_t jpeg_frame_buffer_hflip[] = {
#include "jpeg_frame_buffer_hflip.inc"
};

/* Static PNG frame buffers. 2 320x160 color-bar pattern frames, h-flipped. */
static uint8_t png_frame_buffer[] = {
#include "png_frame_buffer.inc"
};

static uint8_t png_frame_buffer_hflip[] = {
#include "png_frame_buffer_hflip.inc"
};

#ifdef CONFIG_VIDEO_SW_GENERATOR_H264
#define H264_NAL_TYPE_MASK 0x1f
#define H264_NAL_TYPE_AUD  9

/* Static H.264 Annex-B test stream generated at build time. */
static const uint8_t h264_frame_buffer[] = {
#include "video_sw_generator_h264.inc"
};

static const uint8_t h264_start_code_3[] = {0x00, 0x00, 0x01};
static const uint8_t h264_start_code_4[] = {0x00, 0x00, 0x00, 0x01};
#endif

struct video_sw_generator_data {
	const struct device *dev;
	struct video_ctrl ctrls[SW_CTRL_COUNT];
	struct video_format fmt;
	struct k_fifo fifo_in;
	struct k_fifo fifo_out;
	struct k_work_delayable work;
	int pattern;
	struct k_poll_signal *sig;
	uint32_t frame_rate;
#ifdef CONFIG_VIDEO_SW_GENERATOR_H264
	size_t h264_offset;
#endif
};

#define VIDEO_SW_GENERATOR_FORMAT_CAP(pixfmt)                                                      \
	{                                                                                          \
		.pixelformat = pixfmt,                                                             \
		.width_min = 64,                                                                   \
		.width_max = 1920,                                                                 \
		.height_min = 64,                                                                  \
		.height_max = 1080,                                                                \
		.width_step = 1,                                                                   \
		.height_step = 1,                                                                  \
	}

static const struct video_format_cap fmts[] = {
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_RGB24),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_BGR24),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_YUYV),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_UYVY),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_YVYU),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_VYUY),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_YUV420),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_NV12),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_NV21),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_RGB565),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_RGB565X),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_XRGB32),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_BGRX32),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_SRGGB8),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_SGRBG8),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_SBGGR8),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_SGBRG8),
	VIDEO_SW_GENERATOR_FORMAT_CAP(VIDEO_PIX_FMT_GREY),
	{
		.pixelformat = VIDEO_PIX_FMT_JPEG,
		.width_min = CONFIG_VIDEO_SW_GENERATOR_JPEG_WIDTH,
		.width_max = CONFIG_VIDEO_SW_GENERATOR_JPEG_WIDTH,
		.height_min = CONFIG_VIDEO_SW_GENERATOR_JPEG_HEIGHT,
		.height_max = CONFIG_VIDEO_SW_GENERATOR_JPEG_HEIGHT,
		.width_step = 1,
		.height_step = 1,
	},
	{
		.pixelformat = VIDEO_PIX_FMT_PNG,
		.width_min = CONFIG_VIDEO_SW_GENERATOR_PNG_WIDTH,
		.width_max = CONFIG_VIDEO_SW_GENERATOR_PNG_WIDTH,
		.height_min = CONFIG_VIDEO_SW_GENERATOR_PNG_HEIGHT,
		.height_max = CONFIG_VIDEO_SW_GENERATOR_PNG_HEIGHT,
		.width_step = 1,
		.height_step = 1,
	},
#ifdef CONFIG_VIDEO_SW_GENERATOR_H264
	{
		.pixelformat = VIDEO_PIX_FMT_H264,
		.width_min = CONFIG_VIDEO_SW_GENERATOR_H264_WIDTH,
		.width_max = CONFIG_VIDEO_SW_GENERATOR_H264_WIDTH,
		.height_min = CONFIG_VIDEO_SW_GENERATOR_H264_HEIGHT,
		.height_max = CONFIG_VIDEO_SW_GENERATOR_H264_HEIGHT,
		.width_step = 1,
		.height_step = 1,
	},
#endif
	{0},
};

#ifdef CONFIG_VIDEO_SW_GENERATOR_H264
static bool video_sw_generator_h264_match_start_code(size_t offset, const uint8_t *start_code,
						     size_t start_code_len)
{
	if (offset + start_code_len > sizeof(h264_frame_buffer)) {
		return false;
	}

	for (size_t i = 0; i < start_code_len; i++) {
		if (h264_frame_buffer[offset + i] != start_code[i]) {
			return false;
		}
	}

	return true;
}

/* Scan through raw bytes of the buffer searching for the next start code */
static int video_sw_generator_h264_next_start_code(size_t offset, size_t *start, size_t *prefix_len)
{
	for (size_t i = offset; i + sizeof(h264_start_code_3) <= sizeof(h264_frame_buffer); i++) {
		if (video_sw_generator_h264_match_start_code(i, h264_start_code_4,
							     sizeof(h264_start_code_4))) {
			*start = i;
			*prefix_len = sizeof(h264_start_code_4);
			return 0;
		}

		if (video_sw_generator_h264_match_start_code(i, h264_start_code_3,
							     sizeof(h264_start_code_3))) {
			*start = i;
			*prefix_len = sizeof(h264_start_code_3);
			return 0;
		}
	}

	return -EINVAL;
}

/* Verify if the current NAL block at position "start" is a AUD (access unit delmiter) */
static bool video_sw_generator_h264_is_aud(size_t start, size_t prefix_len)
{
	if (start + prefix_len >= sizeof(h264_frame_buffer)) {
		return false;
	}

	return (h264_frame_buffer[start + prefix_len] & H264_NAL_TYPE_MASK) == H264_NAL_TYPE_AUD;
}

static int video_sw_generator_h264_next_access_unit(size_t offset, size_t *start, size_t *end)
{
	size_t prefix_len;
	size_t next;
	size_t next_prefix_len;

	if (offset >= sizeof(h264_frame_buffer)) {
		offset = 0;
	}

	if (video_sw_generator_h264_next_start_code(offset, start, &prefix_len) < 0) {
		return -EINVAL;
	}

	if (!video_sw_generator_h264_is_aud(*start, prefix_len)) {
		return -EINVAL;
	}

	*end = sizeof(h264_frame_buffer);
	next = *start + prefix_len;

    /* Skip NALs blocks until the next AUD (access unit delimiter) */
	while (video_sw_generator_h264_next_start_code(next, &next, &next_prefix_len) == 0) {
		if (next > *start && video_sw_generator_h264_is_aud(next, next_prefix_len)) {
			*end = next;
			break;
		}

		next += next_prefix_len;
	}

	return *end > *start ? 0 : -EINVAL;
}

static size_t video_sw_generator_h264_max_access_unit_size(void)
{
	size_t offset = 0;
	size_t max_size = 0;

	do {
		size_t start;
		size_t end;

		if (video_sw_generator_h264_next_access_unit(offset, &start, &end) < 0) {
			break;
		}

		max_size = MAX(max_size, end - start);
		offset = end;
	} while (offset < sizeof(h264_frame_buffer));

	return max_size;
}
#endif

static const char *const test_pattern_menu[] = {
	"Color bars",
	NULL,
};

static int video_sw_generator_set_fmt(const struct device *dev, struct video_format *fmt)
{
	struct video_sw_generator_data *data = dev->data;
	size_t idx;
	int ret;

	ret = video_format_caps_index(fmts, fmt, &idx);
	if (ret < 0) {
		LOG_ERR("Unsupported pixel format or resolution");
		return ret;
	}

	ret = video_estimate_fmt_size(fmt);
	if (ret < 0) {
		return ret;
	}

	/* Special handling for JPEG and PNG file size */
	if (fmt->pixelformat == VIDEO_PIX_FMT_JPEG) {
		fmt->size = MAX(sizeof(jpeg_frame_buffer), sizeof(jpeg_frame_buffer_hflip));
	}
	if (fmt->pixelformat == VIDEO_PIX_FMT_PNG) {
		fmt->size = MAX(sizeof(png_frame_buffer), sizeof(png_frame_buffer_hflip));
	}
#ifdef CONFIG_VIDEO_SW_GENERATOR_H264
	if (fmt->pixelformat == VIDEO_PIX_FMT_H264) {
		fmt->size = video_sw_generator_h264_max_access_unit_size();
		if (fmt->size == 0) {
			LOG_ERR("Invalid generated H.264 stream");
			return -EINVAL;
		}
		data->h264_offset = 0;
	}
#endif

	data->fmt = *fmt;
	return 0;
}

static int video_sw_generator_get_fmt(const struct device *dev, struct video_format *fmt)
{
	struct video_sw_generator_data *data = dev->data;

	*fmt = data->fmt;

	return 0;
}

static int video_sw_generator_set_stream(const struct device *dev, bool enable,
					 enum video_buf_type type)
{
	struct video_sw_generator_data *data = dev->data;
	struct k_work_sync work_sync = {0};

	if (enable) {
		k_work_schedule(&data->work, K_MSEC(1000 / data->frame_rate));
	} else {
		k_work_cancel_delayable_sync(&data->work, &work_sync);
	}

	return 0;
}

static const uint8_t pattern_rggb_idx[] = {0, 1, 1, 2};
static const uint8_t pattern_bggr_idx[] = {2, 1, 1, 0};
static const uint8_t pattern_gbrg_idx[] = {1, 2, 0, 1};
static const uint8_t pattern_grbg_idx[] = {1, 0, 2, 1};

static const uint8_t pattern_yuyv_idx[] = {0, 1, 0, 2};
static const uint8_t pattern_uyvy_idx[] = {1, 0, 2, 0};
static const uint8_t pattern_yvyu_idx[] = {0, 2, 0, 1};
static const uint8_t pattern_vyuy_idx[] = {2, 0, 1, 0};

/* White, Yellow, Cyan, Green, Magenta, Red, Blue, Black */

static const uint16_t pattern_8bars_yuv_bt709[8][3] = {
	{0xFE, 0x80, 0x7F}, {0xEC, 0x00, 0x8B}, {0xC8, 0x9D, 0x00}, {0xB6, 0x1D, 0x0C},
	{0x48, 0xE2, 0xF3}, {0x36, 0x62, 0xFF}, {0x12, 0xFF, 0x74}, {0x00, 0x80, 0x80},
};

static const uint16_t pattern_8bars_rgb[8][3] = {
	{0xFF, 0xFF, 0xFF}, {0xFF, 0xFF, 0x00}, {0x00, 0xFF, 0xFF}, {0x00, 0xFF, 0x00},
	{0xFF, 0x00, 0xFF}, {0xFF, 0x00, 0x00}, {0x00, 0x00, 0xFF}, {0x00, 0x00, 0x00},
};

static const uint8_t pattern_8bars_grey[8] = {
	0xFF, 0xE2, 0xB3, 0x96, 0x69, 0x4C, 0x1D, 0x00,
};

static inline int video_sw_generator_get_color_idx(uint16_t w, uint16_t width, bool hflip)
{
	/* If hflip is on, start from the right instead */
	w = (hflip) ? (width - w - 1) : (w);

	/* Downscale from w/width to #/8 */
	return 8 * w / width;
}

static uint16_t video_sw_generator_fill_yuv422(uint8_t *buffer, uint16_t width, bool hflip,
					       const uint8_t *yuv422_idx)
{
	if (width % 2 != 0) {
		LOG_ERR("YUV422 pixels always go by pairs");
		return 0;
	}

	for (size_t w = 0; w < width; w += 2) {
		int color_idx = video_sw_generator_get_color_idx(w, width, hflip);

		buffer[w * 2 + 0] = pattern_8bars_yuv_bt709[color_idx][yuv422_idx[0]];
		buffer[w * 2 + 1] = pattern_8bars_yuv_bt709[color_idx][yuv422_idx[1]];
		buffer[w * 2 + 2] = pattern_8bars_yuv_bt709[color_idx][yuv422_idx[2]];
		buffer[w * 2 + 3] = pattern_8bars_yuv_bt709[color_idx][yuv422_idx[3]];
	}
	return 1;
}

/* Fill a whole frame of a planar or semi-planar 4:2:0 YUV format (Y plane first) */
static int video_sw_generator_fill_yuv_planar(struct video_buffer *vbuf, bool hflip,
					      struct video_format *fmt)
{
	uint8_t *y_plane = vbuf->buffer;
	uint8_t *c_plane = vbuf->buffer + (size_t)fmt->width * fmt->height;
	bool is_420 = (fmt->pixelformat == VIDEO_PIX_FMT_YUV420);

	if ((fmt->width % 2 != 0) || (fmt->height % 2 != 0)) {
		LOG_ERR("4:2:0 formats need even width and height");
		return -EINVAL;
	}

	if (vbuf->size < fmt->size) {
		LOG_ERR("Buffer too small (need %u, have %u)", fmt->size, vbuf->size);
		return -ENOBUFS;
	}

	/* Luma: build the first line, then replicate it */
	for (size_t w = 0; w < fmt->width; w++) {
		y_plane[w] = pattern_8bars_yuv_bt709[video_sw_generator_get_color_idx(w, fmt->width,
										      hflip)][0];
	}
	for (size_t h = 1; h < fmt->height; h++) {
		memcpy(y_plane + h * fmt->width, y_plane, fmt->width);
	}

	if (is_420) {
		size_t cw = fmt->width / 2;
		size_t ch = fmt->height / 2;
		uint8_t *u_plane = c_plane;
		uint8_t *v_plane = c_plane + cw * ch;

		for (size_t w = 0; w < cw; w++) {
			int idx = video_sw_generator_get_color_idx(w * 2, fmt->width, hflip);

			u_plane[w] = pattern_8bars_yuv_bt709[idx][1];
			v_plane[w] = pattern_8bars_yuv_bt709[idx][2];
		}
		for (size_t h = 1; h < ch; h++) {
			memcpy(u_plane + h * cw, u_plane, cw);
			memcpy(v_plane + h * cw, v_plane, cw);
		}
	} else {
		/* NV12 is U then V, NV21 is V then U; one pair per 2x2 pixels */
		size_t u_pos = (fmt->pixelformat == VIDEO_PIX_FMT_NV12) ? 0 : 1;

		for (size_t w = 0; w < fmt->width; w += 2) {
			int idx = video_sw_generator_get_color_idx(w, fmt->width, hflip);

			c_plane[w + u_pos] = pattern_8bars_yuv_bt709[idx][1];
			c_plane[w + 1 - u_pos] = pattern_8bars_yuv_bt709[idx][2];
		}
		for (size_t h = 1; h < fmt->height / 2; h++) {
			memcpy(c_plane + h * fmt->width, c_plane, fmt->width);
		}
	}

	vbuf->bytesused = fmt->size;
	vbuf->timestamp = k_uptime_get_32();
	vbuf->line_offset = 0;

	return 0;
}

static uint16_t video_sw_generator_fill_xrgb32(uint8_t *buffer, uint16_t width, bool hflip)
{
	for (size_t w = 0; w < width; w++) {
		int color_idx = video_sw_generator_get_color_idx(w, width, hflip);

		buffer[w * 4 + 0] = 0xff;
		buffer[w * 4 + 1] = pattern_8bars_rgb[color_idx][0];
		buffer[w * 4 + 2] = pattern_8bars_rgb[color_idx][1];
		buffer[w * 4 + 3] = pattern_8bars_rgb[color_idx][2];
	}
	return 1;
}

static uint16_t video_sw_generator_fill_bgrx32(uint8_t *buffer, uint16_t width, bool hflip)
{
	for (size_t w = 0; w < width; w++) {
		int color_idx = video_sw_generator_get_color_idx(w, width, hflip);

		buffer[w * 4 + 0] = pattern_8bars_rgb[color_idx][2];
		buffer[w * 4 + 1] = pattern_8bars_rgb[color_idx][1];
		buffer[w * 4 + 2] = pattern_8bars_rgb[color_idx][0];
		buffer[w * 4 + 3] = 0xff;
	}

	return 1;
}

static uint16_t video_sw_generator_fill_rgb24(uint8_t *buffer, uint16_t width, bool hflip)
{
	for (size_t w = 0; w < width; w++) {
		int color_idx = video_sw_generator_get_color_idx(w, width, hflip);

		buffer[w * 3 + 0] = pattern_8bars_rgb[color_idx][0];
		buffer[w * 3 + 1] = pattern_8bars_rgb[color_idx][1];
		buffer[w * 3 + 2] = pattern_8bars_rgb[color_idx][2];
	}
	return 1;
}

static uint16_t video_sw_generator_fill_bgr24(uint8_t *buffer, uint16_t width, bool hflip)
{
	for (size_t w = 0; w < width; w++) {
		int color_idx = video_sw_generator_get_color_idx(w, width, hflip);

		buffer[w * 3 + 0] = pattern_8bars_rgb[color_idx][2];
		buffer[w * 3 + 1] = pattern_8bars_rgb[color_idx][1];
		buffer[w * 3 + 2] = pattern_8bars_rgb[color_idx][0];
	}

	return 1;
}

static uint16_t video_sw_generator_fill_rgb565(uint8_t *buffer, uint16_t width, bool hflip,
					       bool endian)
{
	for (size_t w = 0; w < width; w++) {
		int color_idx = video_sw_generator_get_color_idx(w, width, hflip);
		uint8_t r = pattern_8bars_rgb[color_idx][0] >> (8 - 5);
		uint8_t g = pattern_8bars_rgb[color_idx][1] >> (8 - 6);
		uint8_t b = pattern_8bars_rgb[color_idx][2] >> (8 - 5);
		uint16_t pix = (r << 11) | (g << 5) | (b << 0);

		if (!endian) {
			((uint16_t *)buffer)[w] = sys_cpu_to_le16(pix);
		} else {
			((uint16_t *)buffer)[w] = sys_cpu_to_be16(pix);
		}
	}
	return 1;
}

static uint16_t video_sw_generator_fill_bayer8(uint8_t *buffer, uint16_t width, bool hflip,
					       const uint8_t *bayer_idx)
{
	uint8_t *row0 = buffer + 0;
	uint8_t *row1 = buffer + width;

	if (width % 2 != 0) {
		LOG_ERR("Bayer pixels always go by pairs (vertically and horizontally)");
		return 0;
	}

	for (size_t w = 0; w < width; w += 2) {
		int color_idx = video_sw_generator_get_color_idx(w, width, hflip);

		row0[w + 0] = pattern_8bars_rgb[color_idx][bayer_idx[0]];
		row0[w + 1] = pattern_8bars_rgb[color_idx][bayer_idx[1]];
		row1[w + 0] = pattern_8bars_rgb[color_idx][bayer_idx[2]];
		row1[w + 1] = pattern_8bars_rgb[color_idx][bayer_idx[3]];
	}
	return 2;
}

#ifdef CONFIG_VIDEO_SW_GENERATOR_H264
static int video_sw_generator_fill_h264(struct video_sw_generator_data *data,
					struct video_buffer *vbuf)
{
	size_t start;
	size_t end;
	size_t frame_size;

	if (video_sw_generator_h264_next_access_unit(data->h264_offset, &start, &end) < 0) {
		data->h264_offset = 0;
		return -EINVAL;
	}

	frame_size = end - start;
	if (vbuf->size < frame_size) {
		LOG_ERR("Buffer too small (need %u, have %u)", frame_size, vbuf->size);
		return -ENOBUFS;
	}

	memcpy(vbuf->buffer, &h264_frame_buffer[start], frame_size);
	vbuf->bytesused = frame_size;
	vbuf->timestamp = k_uptime_get_32();
	vbuf->line_offset = 0;
	data->h264_offset = end < sizeof(h264_frame_buffer) ? end : 0;

	return 0;
}
#endif

static int video_sw_generator_fill_compressed(struct video_buffer *vbuf, bool hflip,
					      uint32_t pix_format)
{
	uint8_t *frame;
	uint32_t frame_size;

	switch (pix_format) {
	case VIDEO_PIX_FMT_JPEG:
		if (hflip) {
			frame = jpeg_frame_buffer_hflip;
			frame_size = sizeof(jpeg_frame_buffer_hflip);
		} else {
			frame = jpeg_frame_buffer;
			frame_size = sizeof(jpeg_frame_buffer);
		}
		break;
	case VIDEO_PIX_FMT_PNG:
		if (hflip) {
			frame = png_frame_buffer_hflip;
			frame_size = sizeof(png_frame_buffer_hflip);
		} else {
			frame = png_frame_buffer;
			frame_size = sizeof(png_frame_buffer);
		}
		break;
	default:
		LOG_ERR("Unsupported compressed format: %u", pix_format);
		return -EINVAL;
	}

	/* Check if buffer is large enough */
	if (vbuf->size < frame_size) {
		LOG_ERR("Buffer too small (need %" PRIu32 ", have %" PRIu32 ")", frame_size,
			vbuf->size);
		return -ENOMEM;
	}

	/* Copy the compressed frame data to the video buffer */
	memcpy(vbuf->buffer, frame, frame_size);
	vbuf->bytesused = frame_size;
	vbuf->timestamp = k_uptime_get_32();
	vbuf->line_offset = 0;

	return 0;
}

static uint16_t video_sw_generator_fill_grey(uint8_t *buffer, uint16_t width, bool hflip)
{
	for (size_t w = 0; w < width; w++) {
		int color_idx = video_sw_generator_get_color_idx(w, width, hflip);

		buffer[w] = pattern_8bars_grey[color_idx];
	}

	return 1;
}

static int video_sw_generator_fill(const struct device *const dev, struct video_buffer *vbuf)
{
	struct video_sw_generator_data *data = dev->data;
	struct video_format *fmt = &data->fmt;
	size_t pitch = fmt->width * video_bits_per_pixel(fmt->pixelformat) / BITS_PER_BYTE;
	bool hflip = data->ctrls[SW_CTRL_HFLIP].val;
	uint16_t lines = 0;

#ifdef CONFIG_VIDEO_SW_GENERATOR_H264
	if (data->fmt.pixelformat == VIDEO_PIX_FMT_H264) {
		return video_sw_generator_fill_h264(data, vbuf);
	}
#endif

	/* Handle JPEG and PNG formats specially */
	if ((data->fmt.pixelformat == VIDEO_PIX_FMT_JPEG) ||
	    (data->fmt.pixelformat == VIDEO_PIX_FMT_PNG)) {
		return video_sw_generator_fill_compressed(vbuf, hflip, data->fmt.pixelformat);
	}

	/* Handle YUV planar formats */
	if (fmt->pixelformat == VIDEO_PIX_FMT_YUV420 ||
	    fmt->pixelformat == VIDEO_PIX_FMT_NV12 ||
	    fmt->pixelformat == VIDEO_PIX_FMT_NV21) {
		return video_sw_generator_fill_yuv_planar(vbuf, hflip, &data->fmt);
	}

	if (vbuf->size < pitch * 2) {
		LOG_ERR("At least 2 lines needed for bayer formats support");
		return -EINVAL;
	}

	/* Fill the first row of the emulated framebuffer */
	switch (data->fmt.pixelformat) {
	case VIDEO_PIX_FMT_YUYV:
		lines = video_sw_generator_fill_yuv422(vbuf->buffer, fmt->width, hflip,
						       pattern_yuyv_idx);
		break;
	case VIDEO_PIX_FMT_UYVY:
		lines = video_sw_generator_fill_yuv422(vbuf->buffer, fmt->width, hflip,
						       pattern_uyvy_idx);
		break;
	case VIDEO_PIX_FMT_YVYU:
		lines = video_sw_generator_fill_yuv422(vbuf->buffer, fmt->width, hflip,
						       pattern_yvyu_idx);
		break;
	case VIDEO_PIX_FMT_VYUY:
		lines = video_sw_generator_fill_yuv422(vbuf->buffer, fmt->width, hflip,
						       pattern_vyuy_idx);
		break;
	case VIDEO_PIX_FMT_XRGB32:
		lines = video_sw_generator_fill_xrgb32(vbuf->buffer, fmt->width, hflip);
		break;
	case VIDEO_PIX_FMT_BGRX32:
		lines = video_sw_generator_fill_bgrx32(vbuf->buffer, fmt->width, hflip);
		break;
	case VIDEO_PIX_FMT_RGB24:
		lines = video_sw_generator_fill_rgb24(vbuf->buffer, fmt->width, hflip);
		break;
	case VIDEO_PIX_FMT_BGR24:
		lines = video_sw_generator_fill_bgr24(vbuf->buffer, fmt->width, hflip);
		break;
	case VIDEO_PIX_FMT_RGB565:
		lines = video_sw_generator_fill_rgb565(vbuf->buffer, fmt->width, hflip, false);
		break;
	case VIDEO_PIX_FMT_RGB565X:
		lines = video_sw_generator_fill_rgb565(vbuf->buffer, fmt->width, hflip, true);
		break;
	case VIDEO_PIX_FMT_SRGGB8:
		lines = video_sw_generator_fill_bayer8(vbuf->buffer, fmt->width, hflip,
						       pattern_rggb_idx);
		break;
	case VIDEO_PIX_FMT_SGBRG8:
		lines = video_sw_generator_fill_bayer8(vbuf->buffer, fmt->width, hflip,
						       pattern_gbrg_idx);
		break;
	case VIDEO_PIX_FMT_SBGGR8:
		lines = video_sw_generator_fill_bayer8(vbuf->buffer, fmt->width, hflip,
						       pattern_bggr_idx);
		break;
	case VIDEO_PIX_FMT_SGRBG8:
		lines = video_sw_generator_fill_bayer8(vbuf->buffer, fmt->width, hflip,
						       pattern_grbg_idx);
		break;
	case VIDEO_PIX_FMT_GREY:
		lines = video_sw_generator_fill_grey(vbuf->buffer, fmt->width, hflip);
		break;
	default:
		CODE_UNREACHABLE;
		break;
	}

	if (lines == 0) {
		return -EINVAL;
	}

	/* How much was filled in so far */
	vbuf->bytesused = data->fmt.pitch * lines;

	/* Duplicate the first line(s) all over the buffer */
	for (int h = lines; h < data->fmt.height; h += lines) {
		if (vbuf->size < vbuf->bytesused + pitch * lines) {
			LOG_WRN("Generation stopped early: buffer too small");
			break;
		}
		memcpy(vbuf->buffer + h * pitch, vbuf->buffer, pitch * lines);
		vbuf->bytesused += pitch * lines;
	}

	vbuf->timestamp = k_uptime_get_32();
	vbuf->line_offset = 0;

	return 0;
}

static void video_sw_generator_worker(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct video_sw_generator_data *data;
	struct video_buffer *vbuf;

	data = CONTAINER_OF(dwork, struct video_sw_generator_data, work);

	k_work_reschedule(&data->work, K_MSEC(1000 / data->frame_rate));

	vbuf = k_fifo_get(&data->fifo_in, K_NO_WAIT);
	if (vbuf == NULL) {
		return;
	}

	switch (data->pattern) {
	case VIDEO_PATTERN_COLOR_BAR:
		video_sw_generator_fill(data->dev, vbuf);
		break;
	}

	k_fifo_put(&data->fifo_out, vbuf);

	if (IS_ENABLED(CONFIG_POLL) && data->sig) {
		k_poll_signal_raise(data->sig, VIDEO_BUF_DONE);
	}

	k_yield();
}

static int video_sw_generator_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	struct video_sw_generator_data *data = dev->data;

	k_fifo_put(&data->fifo_in, vbuf);

	return 0;
}

static int video_sw_generator_dequeue(const struct device *dev, struct video_buffer **vbuf,
				      k_timeout_t timeout)
{
	struct video_sw_generator_data *data = dev->data;

	*vbuf = k_fifo_get(&data->fifo_out, timeout);
	if (*vbuf == NULL) {
		return -EAGAIN;
	}

	return 0;
}

static int video_sw_generator_flush(const struct device *dev, bool cancel)
{
	struct video_sw_generator_data *data = dev->data;
	struct video_buffer *vbuf;

	if (!cancel) {
		/* wait for all buffer to be processed */
		do {
			k_sleep(K_MSEC(1));
		} while (!k_fifo_is_empty(&data->fifo_in));
	} else {
		while ((vbuf = k_fifo_get(&data->fifo_in, K_NO_WAIT))) {
			k_fifo_put(&data->fifo_out, vbuf);
			if (IS_ENABLED(CONFIG_POLL) && data->sig) {
				k_poll_signal_raise(data->sig, VIDEO_BUF_ABORTED);
			}
		}
	}

	return 0;
}

static int video_sw_generator_get_caps(const struct device *dev, struct video_caps *caps)
{
	caps->format_caps = fmts;
	caps->min_vbuf_count = 1;

	return 0;
}

#ifdef CONFIG_POLL
static int video_sw_generator_set_signal(const struct device *dev, struct k_poll_signal *sig)
{
	struct video_sw_generator_data *data = dev->data;

	if (data->sig && sig != NULL) {
		return -EALREADY;
	}

	data->sig = sig;

	return 0;
}
#endif

static int video_sw_generator_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct video_sw_generator_data *data = dev->data;

	data->frame_rate = CLAMP(DIV_ROUND_CLOSEST(frmival->denominator, frmival->numerator),
				 MIN_FRAME_RATE, MAX_FRAME_RATE);
	frmival->numerator = 1;
	frmival->denominator = data->frame_rate;

	return 0;
}

static int video_sw_generator_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct video_sw_generator_data *data = dev->data;

	frmival->numerator = 1;
	frmival->denominator = data->frame_rate;

	return 0;
}

static int video_sw_generator_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	size_t idx;
	int ret;

	if (fie->index >= 1) {
		return -ERANGE;
	}

	ret = video_format_caps_index(fmts, fie->format, &idx);
	if (ret < 0) {
		LOG_ERR("Unsupported pixel format or resolution");
		return ret;
	}

	fie->type = VIDEO_FRMIVAL_TYPE_STEPWISE;
	fie->stepwise.min.numerator = 1;
	fie->stepwise.min.denominator = MAX_FRAME_RATE;
	fie->stepwise.max.numerator = UINT32_MAX;
	fie->stepwise.max.denominator = 1;
	/* The frame interval step size is the minimum resolution of K_MSEC(), which is 1ms */
	fie->stepwise.step.numerator = 1;
	fie->stepwise.step.denominator = 1000;

	return 0;
}

static DEVICE_API(video, video_sw_generator_driver_api) = {
	.set_format = video_sw_generator_set_fmt,
	.get_format = video_sw_generator_get_fmt,
	.set_stream = video_sw_generator_set_stream,
	.flush = video_sw_generator_flush,
	.enqueue = video_sw_generator_enqueue,
	.dequeue = video_sw_generator_dequeue,
	.get_caps = video_sw_generator_get_caps,
	.set_frmival = video_sw_generator_set_frmival,
	.get_frmival = video_sw_generator_get_frmival,
	.enum_frmival = video_sw_generator_enum_frmival,
#ifdef CONFIG_POLL
	.set_signal = video_sw_generator_set_signal,
#endif
};

static int video_sw_generator_init_controls(const struct device *dev)
{
	struct video_sw_generator_data *data = dev->data;

	return video_register_ctrls(data->ctrls, ARRAY_SIZE(data->ctrls), dev);
}

static int video_sw_generator_init(const struct device *dev)
{
	struct video_sw_generator_data *data = dev->data;

	data->dev = dev;
	k_fifo_init(&data->fifo_in);
	k_fifo_init(&data->fifo_out);
	k_work_init_delayable(&data->work, video_sw_generator_worker);

	return video_sw_generator_init_controls(dev);
}

#define VIDEO_SW_GENERATOR_DEFINE(n)                                                               \
	static struct video_sw_generator_data video_sw_generator_data_##n = {                      \
		.fmt.width = DEFAULT_FRAME_WIDTH,                                                  \
		.fmt.height = DEFAULT_FRAME_HEIGHT,                                                \
		.fmt.pitch = DEFAULT_FRAME_WIDTH * 2,                                              \
		.fmt.pixelformat = VIDEO_PIX_FMT_RGB565,                                           \
		.fmt.size = DEFAULT_FRAME_WIDTH * 2 * DEFAULT_FRAME_HEIGHT,                        \
		.frame_rate = DEFAULT_FRAME_RATE,                                                  \
		.ctrls = {                                                                         \
			[SW_CTRL_HFLIP] = {.id = VIDEO_CID_HFLIP},                                 \
			[SW_CTRL_TEST_PATTERN] = {.id = VIDEO_CID_TEST_PATTERN,                    \
				.menu = test_pattern_menu},                                        \
		},                                                                                 \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, &video_sw_generator_init, NULL, &video_sw_generator_data_##n,     \
			      NULL, POST_KERNEL, CONFIG_VIDEO_INIT_PRIORITY,                       \
			      &video_sw_generator_driver_api);                                     \
                                                                                                   \
	VIDEO_DEVICE_DEFINE(video_sw_generator_##n, DEVICE_DT_INST_GET(n), NULL);

DT_INST_FOREACH_STATUS_OKAY(VIDEO_SW_GENERATOR_DEFINE)
