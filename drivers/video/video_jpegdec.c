/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Software baseline JPEG decoder based on the jpegdec module. Each input buffer holds one JPEG
 * image, decoded into one output buffer, in the thread calling video_enqueue().
 *
 * The input and output formats have the same size, which must be the size of every image.
 * Setting the input format also sets the size of the output format; an odd size is rejected
 * while the output format is YUV, so set an RGB565 output format first. An image of another size
 * is not decoded: video_enqueue() fails with -EINVAL and both buffers are returned, the output
 * one with no bytes used.
 */

#define DT_DRV_COMPAT zephyr_video_jpegdec

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/video/video.h>

#include <zephyr_jpegdec.h>

#include "video_common.h"

LOG_MODULE_REGISTER(video_jpegdec, CONFIG_VIDEO_LOG_LEVEL);

#define DEFAULT_WIDTH  320
#define DEFAULT_HEIGHT 240
#define DEFAULT_FPS    30
/* Room for the JPEG headers on top of the image data */
#define IN_MARGIN      1024U

struct jpegdec_data {
	struct k_mutex lock;
	struct video_format in_fmt;
	struct video_format out_fmt;
	struct video_frmival frmival;
	struct k_fifo in_fifo;
	struct k_fifo in_done;
	struct k_fifo out_fifo;
	struct k_fifo out_done;
	struct zephyr_jpegdec dec;
};

/* Destination of the RGB565 blocks of one image */
struct jpegdec_frame {
	uint8_t *buffer;
	uint32_t pitch;
	uint32_t width;
	uint32_t height;
};

#define JPEGDEC_FORMAT_CAP(fmt, step)                                                              \
	{                                                                                          \
		.pixelformat = fmt,                                                                \
		.width_min = step,                                                                 \
		.width_max = 4096,                                                                 \
		.height_min = step,                                                                \
		.height_max = 4096,                                                                \
		.width_step = step,                                                                \
		.height_step = step,                                                               \
	}

static const struct video_format_cap in_fmts[] = {
	JPEGDEC_FORMAT_CAP(VIDEO_PIX_FMT_JPEG, 1),
	{0},
};

/* The chroma planes of the YUV formats need an even size */
static const struct video_format_cap out_fmts[] = {
	JPEGDEC_FORMAT_CAP(VIDEO_PIX_FMT_RGB565, 1),
	JPEGDEC_FORMAT_CAP(VIDEO_PIX_FMT_RGB565X, 1),
	JPEGDEC_FORMAT_CAP(VIDEO_PIX_FMT_YUV420, 2),
	JPEGDEC_FORMAT_CAP(VIDEO_PIX_FMT_NV12, 2),
	{0},
};

static bool jpegdec_is_yuv(uint32_t pixelformat)
{
	return (pixelformat == VIDEO_PIX_FMT_YUV420) || (pixelformat == VIDEO_PIX_FMT_NV12);
}

static void jpegdec_set_layout(struct video_format *fmt)
{
	switch (fmt->pixelformat) {
	case VIDEO_PIX_FMT_RGB565:
	case VIDEO_PIX_FMT_RGB565X:
		fmt->pitch = fmt->width * 2U;
		fmt->size = fmt->pitch * fmt->height;
		break;
	case VIDEO_PIX_FMT_YUV420:
	case VIDEO_PIX_FMT_NV12:
		fmt->pitch = fmt->width;
		fmt->size = fmt->width * fmt->height * 3U / 2U;
		break;
	default:
		/* Generous upper bound of a baseline JPEG image, plus room for the headers */
		fmt->pitch = 0;
		fmt->size = fmt->width * fmt->height * 2U + IN_MARGIN;
		break;
	}
}

static int jpegdec_set_fmt(const struct device *dev, struct video_format *fmt)
{
	struct jpegdec_data *data = dev->data;
	const struct video_format_cap *caps =
		(fmt->type == VIDEO_BUF_TYPE_INPUT) ? in_fmts : out_fmts;
	size_t idx;
	int ret = 0;

	ret = video_format_caps_index(caps, fmt, &idx);
	if (ret < 0) {
		LOG_ERR("Unsupported format %s %ux%u", VIDEO_FOURCC_TO_STR(fmt->pixelformat),
			fmt->width, fmt->height);
		return -EINVAL;
	}

	if (jpegdec_is_yuv(fmt->pixelformat) &&
	    (((fmt->width % 2U) != 0U) || ((fmt->height % 2U) != 0U))) {
		LOG_ERR("%s needs an even size, not %ux%u", VIDEO_FOURCC_TO_STR(fmt->pixelformat),
			fmt->width, fmt->height);
		return -EINVAL;
	}

	jpegdec_set_layout(fmt);

	k_mutex_lock(&data->lock, K_FOREVER);
	if (fmt->type == VIDEO_BUF_TYPE_INPUT) {
		struct video_format out_fmt = data->out_fmt;

		/* The output keeps its pixel format and takes the size of the images */
		out_fmt.width = fmt->width;
		out_fmt.height = fmt->height;
		if (jpegdec_is_yuv(out_fmt.pixelformat) &&
		    (((out_fmt.width % 2U) != 0U) || ((out_fmt.height % 2U) != 0U))) {
			LOG_ERR("%s output needs an even size, not %ux%u",
				VIDEO_FOURCC_TO_STR(out_fmt.pixelformat), out_fmt.width,
				out_fmt.height);
			ret = -EINVAL;
		} else {
			jpegdec_set_layout(&out_fmt);
			data->in_fmt = *fmt;
			data->out_fmt = out_fmt;
		}
	} else if ((fmt->width == data->in_fmt.width) && (fmt->height == data->in_fmt.height)) {
		data->out_fmt = *fmt;
	} else {
		LOG_ERR("Output %ux%u differs from the input %ux%u, no scaling", fmt->width,
			fmt->height, data->in_fmt.width, data->in_fmt.height);
		ret = -EINVAL;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static int jpegdec_get_fmt(const struct device *dev, struct video_format *fmt)
{
	struct jpegdec_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	*fmt = (fmt->type == VIDEO_BUF_TYPE_INPUT) ? data->in_fmt : data->out_fmt;
	k_mutex_unlock(&data->lock);

	return 0;
}

static int jpegdec_get_caps(const struct device *dev, struct video_caps *caps)
{
	ARG_UNUSED(dev);

	caps->format_caps = (caps->type == VIDEO_BUF_TYPE_INPUT) ? in_fmts : out_fmts;
	caps->min_vbuf_count = 1;

	return 0;
}

static int jpegdec_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct jpegdec_data *data = dev->data;

	if ((frmival->numerator == 0U) || (frmival->denominator == 0U)) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	data->frmival = *frmival;
	k_mutex_unlock(&data->lock);

	return 0;
}

static int jpegdec_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct jpegdec_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	*frmival = data->frmival;
	k_mutex_unlock(&data->lock);

	return 0;
}

/* Copy one block of RGB565 pixels into the output buffer */
static int jpegdec_draw(const struct zephyr_jpegdec_block *block, void *user_data)
{
	const struct jpegdec_frame *frame = user_data;
	uint32_t x;
	uint32_t y;
	uint32_t width;
	uint32_t height;

	if ((block->x < 0) || (block->y < 0) || (block->width < 0) || (block->height < 0) ||
	    (block->pitch < block->width)) {
		return -EBADMSG;
	}

	x = (uint32_t)block->x;
	y = (uint32_t)block->y;
	if ((x >= frame->width) || (y >= frame->height)) {
		return 0;
	}

	/* Blocks cover whole MCUs: clip them to the image */
	width = MIN((uint32_t)block->width, frame->width - x);
	height = MIN((uint32_t)block->height, frame->height - y);

	for (uint32_t row = 0; row < height; row++) {
		memcpy(&frame->buffer[(y + row) * frame->pitch + x * 2U],
		       &block->pixels[row * (uint32_t)block->pitch], width * 2U);
	}

	return 0;
}

static int jpegdec_decode_image(struct jpegdec_data *data, struct video_buffer *out)
{
	const struct video_format *fmt = &data->out_fmt;
	uint32_t w = fmt->width;
	uint32_t h = fmt->height;
	uint8_t *y = out->buffer;
	struct jpegdec_frame frame = {
		.buffer = out->buffer,
		.pitch = fmt->pitch,
		.width = w,
		.height = h,
	};

	switch (fmt->pixelformat) {
	case VIDEO_PIX_FMT_RGB565:
		return zephyr_jpegdec_decode_rgb565(&data->dec, false, ZEPHYR_JPEGDEC_SCALE_1,
						    jpegdec_draw, &frame);
	case VIDEO_PIX_FMT_RGB565X:
		return zephyr_jpegdec_decode_rgb565(&data->dec, true, ZEPHYR_JPEGDEC_SCALE_1,
						    jpegdec_draw, &frame);
	case VIDEO_PIX_FMT_YUV420:
		return zephyr_jpegdec_decode_yuv420p(&data->dec, y, w, y + w * h, w / 2U,
						     y + w * h + w * h / 4U, w / 2U);
	case VIDEO_PIX_FMT_NV12:
		return zephyr_jpegdec_decode_nv12(&data->dec, y, w, y + w * h, w);
	default:
		return -ENOTSUP;
	}
}

/* Decode one input buffer into one output buffer; called with the lock held */
static int jpegdec_decode(struct jpegdec_data *data, struct video_buffer *in,
			  struct video_buffer *out)
{
	const struct video_format *fmt = &data->out_fmt;
	uint16_t img_w;
	uint16_t img_h;
	int ret;

	if ((fmt->width != data->in_fmt.width) || (fmt->height != data->in_fmt.height)) {
		LOG_ERR("Input %ux%u and output %ux%u sizes differ", data->in_fmt.width,
			data->in_fmt.height, fmt->width, fmt->height);
		return -EINVAL;
	}

	if ((in->bytesused == 0U) || (in->bytesused > in->size)) {
		LOG_ERR("Input buffer has %u bytes of %u", in->bytesused, in->size);
		return -EINVAL;
	}

	if (out->size < fmt->size) {
		LOG_ERR("Output buffer has %u bytes, needs %u", out->size, fmt->size);
		return -ENOSPC;
	}

	ret = zephyr_jpegdec_open(&data->dec, in->buffer, in->bytesused);
	if (ret < 0) {
		LOG_ERR("Invalid JPEG image: %d", ret);
		return ret;
	}

	zephyr_jpegdec_get_size(&data->dec, &img_w, &img_h);
	if ((img_w != fmt->width) || (img_h != fmt->height)) {
		LOG_ERR("Image is %ux%u, the format is %ux%u", img_w, img_h, fmt->width,
			fmt->height);
		ret = -EINVAL;
	} else {
		ret = jpegdec_decode_image(data, out);
		if (ret < 0) {
			LOG_ERR("Decoding failed: %d", ret);
		}
	}

	zephyr_jpegdec_close(&data->dec);

	if (ret < 0) {
		return ret;
	}

	out->bytesused = fmt->size;
	out->timestamp = in->timestamp;

	LOG_DBG("%ux%u %s frame from %u bytes", fmt->width, fmt->height,
		VIDEO_FOURCC_TO_STR(fmt->pixelformat), in->bytesused);

	return 0;
}

/* Called with the lock held, once both an input and an output buffer are queued */
static int jpegdec_process(struct jpegdec_data *data)
{
	struct video_buffer *in;
	struct video_buffer *out;
	int ret;

	if (k_fifo_is_empty(&data->in_fifo) || k_fifo_is_empty(&data->out_fifo)) {
		return 0;
	}

	in = k_fifo_get(&data->in_fifo, K_NO_WAIT);
	out = k_fifo_get(&data->out_fifo, K_NO_WAIT);

	ret = jpegdec_decode(data, in, out);
	if (ret < 0) {
		out->bytesused = 0;
	}

	k_fifo_put(&data->in_done, in);
	k_fifo_put(&data->out_done, out);

	return ret;
}

static int jpegdec_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	struct jpegdec_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	k_fifo_put((vbuf->type == VIDEO_BUF_TYPE_INPUT) ? &data->in_fifo : &data->out_fifo, vbuf);
	ret = jpegdec_process(data);
	k_mutex_unlock(&data->lock);

	return ret;
}

static int jpegdec_dequeue(const struct device *dev, struct video_buffer **vbuf,
			   k_timeout_t timeout)
{
	struct jpegdec_data *data = dev->data;

	*vbuf = k_fifo_get(((*vbuf)->type == VIDEO_BUF_TYPE_INPUT) ? &data->in_done
								   : &data->out_done,
			   timeout);

	return (*vbuf == NULL) ? -EAGAIN : 0;
}

/*
 * Images are decoded as soon as both an input and an output buffer are queued, so the only
 * buffers left are those waiting for the other one: return them, with or without cancel.
 */
static int jpegdec_flush(const struct device *dev, bool cancel)
{
	struct jpegdec_data *data = dev->data;
	struct video_buffer *vbuf;

	ARG_UNUSED(cancel);

	k_mutex_lock(&data->lock, K_FOREVER);
	while ((vbuf = k_fifo_get(&data->in_fifo, K_NO_WAIT)) != NULL) {
		k_fifo_put(&data->in_done, vbuf);
	}
	while ((vbuf = k_fifo_get(&data->out_fifo, K_NO_WAIT)) != NULL) {
		vbuf->bytesused = 0;
		k_fifo_put(&data->out_done, vbuf);
	}
	k_mutex_unlock(&data->lock);

	return 0;
}

static int jpegdec_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(enable);
	ARG_UNUSED(type);

	/* Each image is decoded independently: there is no stream state */
	return 0;
}

static DEVICE_API(video, jpegdec_driver_api) = {
	.set_format = jpegdec_set_fmt,
	.get_format = jpegdec_get_fmt,
	.get_caps = jpegdec_get_caps,
	.set_frmival = jpegdec_set_frmival,
	.get_frmival = jpegdec_get_frmival,
	.set_stream = jpegdec_set_stream,
	.enqueue = jpegdec_enqueue,
	.dequeue = jpegdec_dequeue,
	.flush = jpegdec_flush,
};

static int jpegdec_init(const struct device *dev)
{
	struct jpegdec_data *data = dev->data;
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_INPUT,
		.pixelformat = VIDEO_PIX_FMT_JPEG,
		.width = DEFAULT_WIDTH,
		.height = DEFAULT_HEIGHT,
	};

	k_mutex_init(&data->lock);
	k_fifo_init(&data->in_fifo);
	k_fifo_init(&data->in_done);
	k_fifo_init(&data->out_fifo);
	k_fifo_init(&data->out_done);

	data->frmival = (struct video_frmival){.numerator = 1, .denominator = DEFAULT_FPS};
	data->out_fmt = (struct video_format){
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.pixelformat = VIDEO_PIX_FMT_RGB565,
	};

	/* Also sets the size of the output format */
	return jpegdec_set_fmt(dev, &fmt);
}

#define JPEGDEC_DEFINE(n)                                                                          \
	static struct jpegdec_data jpegdec_data_##n;                                               \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, jpegdec_init, NULL, &jpegdec_data_##n, NULL, POST_KERNEL,         \
			      CONFIG_VIDEO_INIT_PRIORITY, &jpegdec_driver_api);                    \
                                                                                                   \
	VIDEO_DEVICE_DEFINE(jpegdec_##n, DEVICE_DT_INST_GET(n), NULL);

DT_INST_FOREACH_STATUS_OKAY(JPEGDEC_DEFINE)
