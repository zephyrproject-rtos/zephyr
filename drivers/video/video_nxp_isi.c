/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/devicetree/port-endpoint.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/video.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/video/controls.h>
#include <zephyr/video/video.h>

#include <fsl_isi.h>

#include "video_common.h"

LOG_MODULE_REGISTER(video_nxp_isi, CONFIG_VIDEO_LOG_LEVEL);

struct video_nxp_isi_core_config {
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
};

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT nxp_isi

static int video_nxp_isi_core_init(const struct device *dev)
{
	const struct video_nxp_isi_core_config *cfg = dev->config;
	int ret;

	if (cfg->clock_dev != NULL) {
		if (!device_is_ready(cfg->clock_dev)) {
			LOG_ERR("%s: clock device not ready", dev->name);
			return -ENODEV;
		}

		ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
		if (ret < 0) {
			LOG_ERR("%s: failed to enable clock (%d)", dev->name, ret);
			return ret;
		}
	}

	return 0;
}

#define VIDEO_NXP_ISI_CORE_DEVICE(inst)							\
	static const struct video_nxp_isi_core_config video_nxp_isi_core_config_##inst = {	\
		.clock_dev = COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, clocks),			\
			(DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst))), (NULL)),			\
		.clock_subsys = COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, clocks),		\
			((clock_control_subsys_t)DT_INST_CLOCKS_CELL(inst, name)), (NULL)),	\
	};											\
	DEVICE_DT_INST_DEFINE(inst, video_nxp_isi_core_init, NULL,				\
			      NULL,								\
			      &video_nxp_isi_core_config_##inst, POST_KERNEL,			\
			      CONFIG_VIDEO_NXP_ISI_CORE_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(VIDEO_NXP_ISI_CORE_DEVICE)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT nxp_isi_channel

#define ISI_MAX_ACTIVE_BUF 2U

struct video_nxp_isi_channel_config {
	DEVICE_MMIO_NAMED_ROM(isi);
	const struct device *core_dev;
	const struct device *source_dev;
	uint8_t channel;
	uint8_t input_port;
	uint32_t irq;
	void (*irq_config_func)(const struct device *dev);
};

struct video_nxp_isi_ctrls {
	struct video_ctrl hflip;
	struct video_ctrl vflip;
};

struct video_nxp_isi_channel_data {
	DEVICE_MMIO_NAMED_RAM(isi);
	ISI_Type *base;

	struct k_queue q_in;
	struct k_queue q_out;

	isi_config_t isi_config;

	/* Output format (this device endpoint) */
	struct video_format fmt;
	isi_output_format_t isi_format;

	/* Cached upstream/source format */
	struct video_format in_fmt;

	struct video_rect crop;
	bool crop_en;
	struct video_rect compose;
	bool compose_en;

	/* Drop buffer used when no queued buffer is available at frame done. */
	struct video_buffer *drop_vbuf;

	struct video_buffer *active_vbuf[ISI_MAX_ACTIVE_BUF];
	uint8_t buffer_index;

	bool streaming;

	struct video_nxp_isi_ctrls ctrls;

	/* Statistics (updated in ISR) */
	uint32_t drop_cnt;
	uint32_t last_stat_ms;
};

#define DEV_CFG(dev) ((const struct video_nxp_isi_channel_config *)(dev)->config)
#define DEV_DATA(dev) ((struct video_nxp_isi_channel_data *)(dev)->data)

struct isi_format_map {
	uint32_t pixelformat;
	isi_output_format_t isi_format;
};

static const struct isi_format_map isi_formats[] = {
	{.pixelformat = VIDEO_PIX_FMT_RGB565, .isi_format = kISI_OutputRGB565},
	{.pixelformat = VIDEO_PIX_FMT_XRGB32, .isi_format = kISI_OutputXRGB8888},
	{.pixelformat = VIDEO_PIX_FMT_ABGR32, .isi_format = kISI_OutputARGB8888},
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .isi_format = kISI_OutputYUV422_1P8P},
	{.pixelformat = VIDEO_PIX_FMT_XYUV32, .isi_format = kISI_OutputYUV444_1P8P},
	{.pixelformat = VIDEO_PIX_FMT_SRGGB8, .isi_format = kISI_OutputRaw8},
	{.pixelformat = VIDEO_PIX_FMT_SRGGB10, .isi_format = kISI_OutputRaw16P},
	{.pixelformat = VIDEO_PIX_FMT_SRGGB12, .isi_format = kISI_OutputRaw16P},
	{.pixelformat = VIDEO_PIX_FMT_GREY, .isi_format = kISI_OutputRaw8},
};

#define ISI_VIDEO_FORMAT_CAP(width, height, format)                                                \
	{.pixelformat = (format),                                                                  \
	 .width_min = 1,                                                                           \
	 .width_max = (width),                                                                     \
	 .height_min = 1,                                                                          \
	 .height_max = (height),                                                                   \
	 .width_step = 1,                                                                          \
	 .height_step = 1}

static const struct video_format_cap isi_fmts[] = {
	ISI_VIDEO_FORMAT_CAP(2048, 8191, VIDEO_PIX_FMT_RGB565),
	ISI_VIDEO_FORMAT_CAP(2048, 8191, VIDEO_PIX_FMT_XRGB32),
	ISI_VIDEO_FORMAT_CAP(2048, 8191, VIDEO_PIX_FMT_ABGR32),
	ISI_VIDEO_FORMAT_CAP(2048, 8191, VIDEO_PIX_FMT_YUYV),
	ISI_VIDEO_FORMAT_CAP(2048, 8191, VIDEO_PIX_FMT_XYUV32),
	ISI_VIDEO_FORMAT_CAP(8191, 8191, VIDEO_PIX_FMT_SRGGB8),
	ISI_VIDEO_FORMAT_CAP(8191, 8191, VIDEO_PIX_FMT_SRGGB10),
	ISI_VIDEO_FORMAT_CAP(8191, 8191, VIDEO_PIX_FMT_SRGGB12),
	ISI_VIDEO_FORMAT_CAP(8191, 8191, VIDEO_PIX_FMT_GREY),
	{0},
};

static const struct isi_format_map *isi_find_format(uint32_t pixelformat)
{
	for (size_t i = 0; i < ARRAY_SIZE(isi_formats); i++) {
		if (isi_formats[i].pixelformat == pixelformat) {
			return &isi_formats[i];
		}
	}

	return NULL;
}

static inline bool isi_pixfmt_is_yuv(uint32_t pixelformat)
{
	switch (pixelformat) {
	case VIDEO_PIX_FMT_YUYV:
	case VIDEO_PIX_FMT_UYVY:
	case VIDEO_PIX_FMT_XYUV32:
		return true;
	default:
		return false;
	}
}

static int isi_configure_csc(const struct device *dev)
{
	struct video_nxp_isi_channel_data *data = dev->data;
	const bool in_is_yuv = isi_pixfmt_is_yuv(data->in_fmt.pixelformat);
	const bool out_is_yuv = isi_pixfmt_is_yuv(data->fmt.pixelformat);
	ISI_Type *base = data->base;

	static const isi_csc_config_t csc_yuv2rgb = {
		.mode = kISI_CscYCbCr2RGB,
		.A1 = 1.164f,
		.A2 = 0.0f,
		.A3 = 1.596f,
		.B1 = 1.164f,
		.B2 = -0.392f,
		.B3 = -0.813f,
		.C1 = 1.164f,
		.C2 = 2.017f,
		.C3 = 0.0f,
		.D1 = -16,
		.D2 = -128,
		.D3 = -128,
	};

	static const isi_csc_config_t csc_rgb2yuv = {
		.mode = kISI_CscRGB2YCbCr,
		.A1 = 0.257f,
		.A2 = 0.504f,
		.A3 = 0.098f,
		.B1 = -0.148f,
		.B2 = -0.291f,
		.B3 = 0.439f,
		.C1 = 0.439f,
		.C2 = -0.368f,
		.C3 = -0.071f,
		.D1 = 16,
		.D2 = 128,
		.D3 = 128,
	};

	if (data->in_fmt.pixelformat == 0U || data->fmt.pixelformat == 0U) {
		return -ENOTSUP;
	}

	/* Tell ISI whether the input is YCbCr (YUV) or RGB. */
	data->isi_config.isYCbCr = in_is_yuv;

	if (in_is_yuv == out_is_yuv) {
		ISI_EnableColorSpaceConversion(base, false);
		return 0;
	}

	if (out_is_yuv) {
		ISI_SetColorSpaceConversionConfig(base, &csc_rgb2yuv);
		ISI_EnableColorSpaceConversion(base, true);
		return 0;
	}

	/* out is RGB */
	ISI_SetColorSpaceConversionConfig(base, &csc_yuv2rgb);
	ISI_EnableColorSpaceConversion(base, true);

	return 0;
}

static isi_flip_mode_t video_nxp_isi_get_flip(const struct video_nxp_isi_ctrls *ctrls)
{
	bool hflip = ctrls->hflip.val != 0;
	bool vflip = ctrls->vflip.val != 0;

	if (hflip && vflip) {
		return kISI_FlipBoth;
	} else if (hflip) {
		return kISI_FlipHorizontal;
	} else if (vflip) {
		return kISI_FlipVertical;
	}
	return kISI_FlipDisable;
}

static void isi_return_buffer_to_queue(struct video_nxp_isi_channel_data *data,
				      struct video_buffer *vbuf)
{
	if (vbuf == NULL) {
		return;
	}

	/* Mark as not containing a valid frame when returning to user. */
	vbuf->bytesused = 0U;

	k_queue_append(&data->q_out, vbuf);
}

static void isi_return_all_buffers(struct video_nxp_isi_channel_data *data)
{
	struct video_buffer *vbuf;
	struct video_buffer *drop;
	struct video_buffer *active0;
	struct video_buffer *active1;

	/*
	 * Take local copies first and clear state, so that we don't accidentally
	 * re-return buffers due to aliasing (active buffer can be drop buffer).
	 */
	drop = data->drop_vbuf;
	active0 = data->active_vbuf[0];
	active1 = data->active_vbuf[1];

	data->drop_vbuf = NULL;
	data->active_vbuf[0] = NULL;
	data->active_vbuf[1] = NULL;

	/* Return special drop buffer first. */
	isi_return_buffer_to_queue(data, drop);

	/* Return HW active buffers if distinct from drop. */
	if (active0 != drop) {
		isi_return_buffer_to_queue(data, active0);
	}
	if (active1 != drop && active1 != active0) {
		isi_return_buffer_to_queue(data, active1);
	}

	/* Return queued input buffers. */
	vbuf = k_queue_get(&data->q_in, K_NO_WAIT);
	while (vbuf != NULL) {
		if (vbuf != drop && vbuf != active0 && vbuf != active1) {
			isi_return_buffer_to_queue(data, vbuf);
		}
		vbuf = k_queue_get(&data->q_in, K_NO_WAIT);
	}
}

static int isi_channel_configure(const struct device *dev)
{
	struct video_nxp_isi_channel_data *data = dev->data;
	ISI_Type *base = data->base;
	uint32_t scale_w;
	uint32_t scale_h;
	bool hw_crop_en = false;
	int ret;

	if (data->fmt.pixelformat == 0U) {
		LOG_ERR("Video format not configured");
		return -ENOTSUP;
	}

	if (data->in_fmt.pixelformat == 0U) {
		return -ENOTSUP;
	}
	data->isi_config.isYCbCr = isi_pixfmt_is_yuv(data->in_fmt.pixelformat);

	data->isi_config.inputWidth = data->in_fmt.width;
	data->isi_config.inputHeight = data->in_fmt.height;
	data->isi_config.outputFormat = data->isi_format;

	/* Default: no scaling unless crop/compose requires it. */
	scale_w = data->in_fmt.width;
	scale_h = data->in_fmt.height;

	if (data->compose_en) {
		scale_w = data->compose.width;
		scale_h = data->compose.height;
	}

	if (data->crop_en) {
		if ((data->crop.left + data->crop.width) > scale_w ||
		    (data->crop.top + data->crop.height) > scale_h) {
			return -EINVAL;
		}

		/* Enable crop only when it actually crops. */
		hw_crop_en = !((data->crop.left == 0U) && (data->crop.top == 0U) &&
			       (data->crop.width == scale_w) && (data->crop.height == scale_h));
	}

	data->isi_config.outputLinePitchBytes = data->fmt.pitch;

	ISI_Init(base);
	ISI_SetConfig(base, &data->isi_config);
	ISI_SetScalerConfig(base, data->in_fmt.width, data->in_fmt.height, scale_w, scale_h);

	if (hw_crop_en) {
		const isi_crop_config_t crop_cfg = {
			.upperLeftX = data->crop.left,
			.upperLeftY = data->crop.top,
			.lowerRightX = data->crop.left + data->crop.width,
			.lowerRightY = data->crop.top + data->crop.height,
		};
		ISI_SetCropConfig(base, &crop_cfg);
		ISI_EnableCrop(base, true);
	} else {
		ISI_EnableCrop(base, false);
	}

	ISI_SetFlipMode(base, video_nxp_isi_get_flip(&data->ctrls));

	ret = isi_configure_csc(dev);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static int isi_output_format(const struct video_nxp_isi_channel_data *data,
			     const struct video_format *in_fmt, struct video_format *out_fmt)
{
	size_t index;
	int ret;

	ret = video_format_caps_index(isi_fmts, in_fmt, &index);
	if (ret < 0) {
		return -EINVAL;
	}

	*out_fmt = *in_fmt;
	if (data->compose_en) {
		if (data->compose.width > in_fmt->width ||
		    data->compose.height > in_fmt->height ||
		    data->compose.width < DIV_ROUND_UP(in_fmt->width, 16U) ||
		    data->compose.height < DIV_ROUND_UP(in_fmt->height, 16U)) {
			return -EINVAL;
		}
		out_fmt->width = data->compose.width;
		out_fmt->height = data->compose.height;
		ret = video_estimate_fmt_size(out_fmt);
		if (ret < 0) {
			return ret;
		}
		if ((out_fmt->width != in_fmt->width || out_fmt->height != in_fmt->height) &&
		    out_fmt->pitch <= 256U) {
			return -EINVAL;
		}
	}

	if (data->crop_en) {
		if (data->crop.width > out_fmt->width || data->crop.height > out_fmt->height ||
		    data->crop.left > out_fmt->width - data->crop.width ||
		    data->crop.top > out_fmt->height - data->crop.height) {
			return -EINVAL;
		}
		out_fmt->width = data->crop.width;
		out_fmt->height = data->crop.height;
	}

	return video_estimate_fmt_size(out_fmt);
}

static void isi_store_format(struct video_nxp_isi_channel_data *data,
			      const struct video_format *in_fmt,
			      const struct video_format *out_fmt, isi_output_format_t isi_format)
{
	data->in_fmt = *in_fmt;
	data->in_fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	data->fmt = *out_fmt;
	data->fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	data->isi_format = isi_format;
	if (!data->compose_en) {
		data->compose = (struct video_rect){
			.width = in_fmt->width,
			.height = in_fmt->height,
		};
	}
	if (!data->crop_en) {
		data->crop = data->compose;
	}
}

static int video_nxp_isi_set_fmt(const struct device *dev, struct video_format *fmt)
{
	const struct video_nxp_isi_channel_config *cfg = dev->config;
	struct video_nxp_isi_channel_data *data = dev->data;
	const struct isi_format_map *map;
	struct video_format in_fmt;
	struct video_format out_fmt;
	int ret;

	if (data->streaming || data->drop_vbuf != NULL) {
		return -EBUSY;
	}

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}

	map = isi_find_format(fmt->pixelformat);
	if (map == NULL) {
		return -ENOTSUP;
	}

	ret = isi_output_format(data, fmt, &out_fmt);
	if (ret < 0) {
		return ret;
	}

	if (!device_is_ready(cfg->source_dev)) {
		return -ENODEV;
	}

	in_fmt = *fmt;

	ret = video_estimate_fmt_size(&in_fmt);
	if (ret < 0) {
		return ret;
	}

	ret = video_set_format(cfg->source_dev, &in_fmt);
	if (ret < 0) {
		LOG_ERR("%s: failed to set source format (%d)", dev->name, ret);
		return ret;
	}

	ret = isi_output_format(data, &in_fmt, &out_fmt);
	if (in_fmt.pixelformat != fmt->pixelformat) {
		ret = -ENOTSUP;
	}
	if (ret < 0) {
		LOG_ERR("%s: source selected an incompatible format (%d)", dev->name, ret);
		if (data->in_fmt.pixelformat != 0U) {
			struct video_format previous_fmt = data->in_fmt;
			int restore_ret = video_set_format(cfg->source_dev, &previous_fmt);

			if (restore_ret < 0) {
				LOG_ERR("%s: failed to restore source format (%d)",
					dev->name, restore_ret);
				data->fmt.pixelformat = 0U;
				data->in_fmt.pixelformat = 0U;
			}
		}
		return ret;
	}

	isi_store_format(data, &in_fmt, &out_fmt, map->isi_format);

	/* Return effective output format to the caller. */
	*fmt = out_fmt;

	return 0;
}

static int video_nxp_isi_get_fmt(const struct device *dev, struct video_format *fmt)
{
	const struct video_nxp_isi_channel_config *cfg = dev->config;
	struct video_nxp_isi_channel_data *data = dev->data;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}

	if (data->fmt.pixelformat == 0U) {
		struct video_format in_fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};
		struct video_format out_fmt;
		const struct isi_format_map *map;
		int ret;

		ret = video_get_format(cfg->source_dev, &in_fmt);
		if (ret < 0) {
			return ret;
		}
		map = isi_find_format(in_fmt.pixelformat);
		if (map == NULL) {
			return -ENOTSUP;
		}
		ret = isi_output_format(data, &in_fmt, &out_fmt);
		if (ret < 0) {
			return ret;
		}
		isi_store_format(data, &in_fmt, &out_fmt, map->isi_format);
	}

	*fmt = data->fmt;

	return 0;
}

static int video_nxp_isi_stream_stop(const struct device *dev)
{
	const struct video_nxp_isi_channel_config *cfg = dev->config;
	struct video_nxp_isi_channel_data *data = dev->data;
	ISI_Type *base = data->base;
	int ret;

	if (!data->streaming) {
		return 0;
	}

	ret = video_stream_stop(cfg->source_dev, VIDEO_BUF_TYPE_OUTPUT);
	irq_disable(cfg->irq);
	ISI_Stop(base);
	ISI_DisableInterrupts(base, (uint32_t)kISI_FrameReceivedInterrupt);
	ISI_ClearInterruptStatus(base, (uint32_t)kISI_FrameReceivedInterrupt);

	data->streaming = false;

	return ret;
}

static int video_nxp_isi_stream_start(const struct device *dev)
{
	const struct video_nxp_isi_channel_config *cfg = dev->config;
	struct video_nxp_isi_channel_data *data = dev->data;
	ISI_Type *base = data->base;
	int ret;

	if (data->streaming) {
		return 0;
	}

	if (!device_is_ready(cfg->source_dev)) {
		LOG_ERR("%s: source device not ready", dev->name);
		return -ENODEV;
	}

	ret = isi_channel_configure(dev);
	if (ret < 0) {
		return ret;
	}

	if (data->drop_vbuf == NULL || data->active_vbuf[0] == NULL ||
	    data->active_vbuf[1] == NULL) {
		LOG_ERR("%s: requires 1 drop buffer + %u active buffers", dev->name,
			ISI_MAX_ACTIVE_BUF);
		return -ENOMEM;
	}

	for (size_t i = 0; i < ISI_MAX_ACTIVE_BUF; i++) {
		ISI_SetOutputBufferAddr(base, i,
				       (uint32_t)(uintptr_t)data->active_vbuf[i]->buffer, 0, 0);
	}

	data->buffer_index = 0U;
	data->streaming = true;

	ISI_ClearInterruptStatus(base, (uint32_t)kISI_FrameReceivedInterrupt);
	ISI_EnableInterrupts(base, (uint32_t)kISI_FrameReceivedInterrupt);
	irq_enable(cfg->irq);
	ISI_Start(base);

	ret = video_stream_start(cfg->source_dev, VIDEO_BUF_TYPE_OUTPUT);
	if (ret < 0) {
		int stop_ret;

		stop_ret = video_nxp_isi_stream_stop(dev);
		isi_return_all_buffers(data);
		if (stop_ret < 0) {
			LOG_ERR("%s: failed to clean up source stream (%d)", dev->name, stop_ret);
		}
		LOG_ERR("%s: failed to start source stream (%d)", dev->name, ret);
		return ret;
	}

	return 0;
}

static int video_nxp_isi_set_stream(const struct device *dev, bool enable,
				     enum video_buf_type type)
{
	if (type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}

	if (enable) {
		return video_nxp_isi_stream_start(dev);
	}

	return video_nxp_isi_stream_stop(dev);
}

static int video_nxp_isi_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	struct video_nxp_isi_channel_data *data = dev->data;

	if (data->fmt.pixelformat == 0U) {
		return -ENOTSUP;
	}

	if (vbuf->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}

	if (vbuf->size < data->fmt.size) {
		return -ENOMEM;
	}

	vbuf->bytesused = data->fmt.size;

	if (!data->streaming) {
		if (data->drop_vbuf == NULL) {
			data->drop_vbuf = vbuf;
			LOG_DBG("%s: drop frame buffer set: %p", dev->name, vbuf->buffer);
			return 0;
		}

		for (size_t i = 0; i < ISI_MAX_ACTIVE_BUF; i++) {
			if (data->active_vbuf[i] == NULL) {
				data->active_vbuf[i] = vbuf;
				return 0;
			}
		}
	}

	k_queue_append(&data->q_in, vbuf);

	return 0;
}

static int video_nxp_isi_dequeue(const struct device *dev, struct video_buffer **vbuf,
				  k_timeout_t timeout)
{
	struct video_nxp_isi_channel_data *data = dev->data;

	*vbuf = k_queue_get(&data->q_out, timeout);
	if (*vbuf == NULL) {
		return -EAGAIN;
	}

	return 0;
}

static int video_nxp_isi_flush(const struct device *dev, bool cancel)
{
	struct video_nxp_isi_channel_data *data = dev->data;
	struct video_buffer *vbuf;

	if (!cancel) {
		if (!data->streaming) {
			return -EAGAIN;
		}

		while (!k_queue_is_empty(&data->q_in) ||
		       data->active_vbuf[0] != data->drop_vbuf ||
		       data->active_vbuf[1] != data->drop_vbuf) {
			k_sleep(K_MSEC(1));
		}
		return 0;
	}

	/*
	 * Cancel all queued buffers.
	 *
	 * If streaming, do not touch active HW buffers here. Users should stop the
	 * stream first to reclaim those buffers.
	 */
	vbuf = k_queue_get(&data->q_in, K_NO_WAIT);
	while (vbuf != NULL) {
		isi_return_buffer_to_queue(data, vbuf);
		vbuf = k_queue_get(&data->q_in, K_NO_WAIT);
	}

	if (!data->streaming) {
		isi_return_all_buffers(data);
	}

	return 0;
}

static int video_nxp_isi_get_caps(const struct device *dev, struct video_caps *caps)
{
	ARG_UNUSED(dev);

	if (caps->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}

	caps->format_caps = isi_fmts;
	/* ISI requires at least 3 buffers (2 active + 1 drop frame). */
	caps->min_vbuf_count = 3;

	return 0;
}

static int video_nxp_isi_set_ctrl(const struct device *dev, uint32_t id)
{
	struct video_nxp_isi_channel_data *data = dev->data;

	switch (id) {
	case VIDEO_CID_HFLIP:
	case VIDEO_CID_VFLIP:
		if (data->streaming) {
			return -EBUSY;
		}

		/* The control core caches the new value; stream start programs both flips. */
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int video_nxp_isi_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct video_nxp_isi_channel_config *cfg = dev->config;

	return video_set_frmival(cfg->source_dev, frmival);
}

static int video_nxp_isi_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct video_nxp_isi_channel_config *cfg = dev->config;

	return video_get_frmival(cfg->source_dev, frmival);
}

static int video_nxp_isi_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct video_nxp_isi_channel_config *cfg = dev->config;

	return video_enum_frmival(cfg->source_dev, fie);
}

static int video_nxp_isi_set_selection(const struct device *dev, struct video_selection *sel)
{
	struct video_nxp_isi_channel_data *data = dev->data;
	struct video_format fmt = data->fmt;
	const struct video_rect *rect = &sel->rect;
	int ret;

	if (data->streaming || data->drop_vbuf != NULL) {
		return -EBUSY;
	}

	if (sel->type != VIDEO_BUF_TYPE_OUTPUT || data->fmt.pixelformat == 0U) {
		return -ENOTSUP;
	}

	if (rect->width == 0U || rect->height == 0U) {
		return -EINVAL;
	}

	switch (sel->target) {
	case VIDEO_SEL_TGT_CROP:
		if (rect->width > data->compose.width || rect->height > data->compose.height ||
		    rect->left > data->compose.width - rect->width ||
		    rect->top > data->compose.height - rect->height) {
			return -EINVAL;
		}
		fmt.width = rect->width;
		fmt.height = rect->height;
		ret = video_estimate_fmt_size(&fmt);
		if (ret < 0) {
			return ret;
		}
		data->fmt = fmt;
		data->crop = *rect;
		data->crop_en = rect->left != 0U || rect->top != 0U ||
				rect->width != data->compose.width ||
				rect->height != data->compose.height;
		return 0;
	case VIDEO_SEL_TGT_COMPOSE:
		if (rect->left != 0U || rect->top != 0U ||
		    rect->width > data->in_fmt.width || rect->height > data->in_fmt.height ||
		    rect->width < DIV_ROUND_UP(data->in_fmt.width, 16U) ||
		    rect->height < DIV_ROUND_UP(data->in_fmt.height, 16U)) {
			return -EINVAL;
		}
		if (data->crop_en &&
		    (data->crop.width > rect->width || data->crop.height > rect->height ||
		     data->crop.left > rect->width - data->crop.width ||
		     data->crop.top > rect->height - data->crop.height)) {
			return -EINVAL;
		}
		fmt.width = rect->width;
		fmt.height = rect->height;
		ret = video_estimate_fmt_size(&fmt);
		if (ret < 0) {
			return ret;
		}
		if ((rect->width != data->in_fmt.width || rect->height != data->in_fmt.height) &&
		    fmt.pitch <= 256U) {
			return -EINVAL;
		}
		if (data->crop_en) {
			fmt.width = data->crop.width;
			fmt.height = data->crop.height;
			ret = video_estimate_fmt_size(&fmt);
			if (ret < 0) {
				return ret;
			}
		}
		data->fmt = fmt;
		data->compose = *rect;
		data->compose_en = rect->width != data->in_fmt.width ||
				   rect->height != data->in_fmt.height;
		if (!data->crop_en) {
			data->crop = *rect;
		}
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int video_nxp_isi_get_selection(const struct device *dev, struct video_selection *sel)
{
	struct video_nxp_isi_channel_data *data = dev->data;

	if (sel->type != VIDEO_BUF_TYPE_OUTPUT || data->fmt.pixelformat == 0U) {
		return -ENOTSUP;
	}

	switch (sel->target) {
	case VIDEO_SEL_TGT_CROP:
		sel->rect = data->crop;
		return 0;
	case VIDEO_SEL_TGT_CROP_BOUND:
		sel->rect = data->compose;
		return 0;
	case VIDEO_SEL_TGT_COMPOSE:
		sel->rect = data->compose;
		return 0;
	case VIDEO_SEL_TGT_COMPOSE_BOUND:
		sel->rect = (struct video_rect){
			.width = data->in_fmt.width,
			.height = data->in_fmt.height,
		};
		return 0;
	default:
		return -ENOTSUP;
	}
}

static DEVICE_API(video, video_nxp_isi_driver_api) = {
	.set_format = video_nxp_isi_set_fmt,
	.get_format = video_nxp_isi_get_fmt,
	.set_stream = video_nxp_isi_set_stream,
	.enqueue = video_nxp_isi_enqueue,
	.dequeue = video_nxp_isi_dequeue,
	.flush = video_nxp_isi_flush,
	.get_caps = video_nxp_isi_get_caps,
	.set_ctrl = video_nxp_isi_set_ctrl,
	.set_selection = video_nxp_isi_set_selection,
	.get_selection = video_nxp_isi_get_selection,
	.set_frmival = video_nxp_isi_set_frmival,
	.get_frmival = video_nxp_isi_get_frmival,
	.enum_frmival = video_nxp_isi_enum_frmival,
};

static void video_nxp_isi_isr(const struct device *dev)
{
	struct video_nxp_isi_channel_data *data = dev->data;
	ISI_Type *base = data->base;
	uint32_t int_status;
	struct video_buffer *vbuf;
	uint32_t buffer_addr;
	uint32_t now_ms;

	int_status = ISI_GetInterruptStatus(base);
	ISI_ClearInterruptStatus(base, int_status);

	if (!data->streaming || (int_status & (uint32_t)kISI_FrameReceivedInterrupt) == 0U) {
		return;
	}

	__ASSERT_NO_MSG(data->drop_vbuf != NULL);
	if (data->drop_vbuf == NULL) {
		LOG_ERR("%s: missing drop buffer", dev->name);
		return;
	}

	vbuf = data->active_vbuf[data->buffer_index];
	if (vbuf != NULL && vbuf != data->drop_vbuf) {
		vbuf->timestamp = k_uptime_get_32();
		vbuf->bytesused = data->fmt.size;
		k_queue_append(&data->q_out, vbuf);
	}

	vbuf = k_queue_get(&data->q_in, K_NO_WAIT);
	if (vbuf == NULL) {
		vbuf = data->drop_vbuf;
		data->drop_cnt++;
	}

	buffer_addr = (uint32_t)(uintptr_t)vbuf->buffer;
	data->active_vbuf[data->buffer_index] = vbuf;

	ISI_SetOutputBufferAddr(base, data->buffer_index, buffer_addr, 0, 0);
	data->buffer_index ^= 1U;

	now_ms = k_uptime_get_32();
	if ((now_ms - data->last_stat_ms) >= 1000U) {
		if (data->drop_cnt != 0U) {
			LOG_DBG("%s dropped %u frame(s) (no input buffer)", dev->name,
				data->drop_cnt);
			data->drop_cnt = 0U;
		}
		data->last_stat_ms = now_ms;
	}
}

static int video_nxp_isi_init_ctrls(const struct device *dev)
{
	struct video_nxp_isi_channel_data *data = dev->data;
	int ret;

	data->ctrls.hflip.id = VIDEO_CID_HFLIP;
	ret = video_register_ctrl(&data->ctrls.hflip, dev);
	if (ret < 0) {
		return ret;
	}

	data->ctrls.vflip.id = VIDEO_CID_VFLIP;
	return video_register_ctrl(&data->ctrls.vflip, dev);
}

static int video_nxp_isi_init(const struct device *dev)
{
	const struct video_nxp_isi_channel_config *cfg = dev->config;
	struct video_nxp_isi_channel_data *data = dev->data;

	if (!device_is_ready(cfg->core_dev)) {
		LOG_ERR("%s: ISI core device not ready", dev->name);
		return -ENODEV;
	}

	if (!device_is_ready(cfg->source_dev)) {
		LOG_ERR("%s: source device not ready", dev->name);
		return -ENODEV;
	}

	memset(data, 0, sizeof(*data));
	DEVICE_MMIO_NAMED_MAP(dev, isi, K_MEM_CACHE_NONE);
	data->base = (ISI_Type *)&((ISI_Type *)DEVICE_MMIO_NAMED_GET(dev, isi))->CHNL[cfg->channel];

	k_queue_init(&data->q_in);
	k_queue_init(&data->q_out);
	data->last_stat_ms = k_uptime_get_32();

	ISI_GetDefaultConfig(&data->isi_config);
	data->isi_config.isChannelBypassed = false;
	data->isi_config.isSourceMemory = false;
	data->isi_config.sourcePort = cfg->input_port;
	data->isi_config.mipiChannel = 0;

	cfg->irq_config_func(dev);

	return video_nxp_isi_init_ctrls(dev);
}

#define ISI_CORE_NODE(inst)								 \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_INST_PARENT(inst), nxp_isi),			 \
		(DT_INST_PARENT(inst)), (DT_PARENT(DT_INST_PARENT(inst))))

#define ISI_CORE_DEV(inst) DEVICE_DT_GET(ISI_CORE_NODE(inst))

#define ISI_PARENT_INPUT_PORT(inst) DT_PROP_OR(ISI_CORE_NODE(inst), input_port, 0)

#define ISI_INPUT_PORT(inst)								 \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, input_port),				 \
		(DT_INST_PROP(inst, input_port)), (ISI_PARENT_INPUT_PORT(inst)))

#define ISI_SOURCE_ENDPOINT(inst)							 \
	DT_NODELABEL(DT_STRING_TOKEN(DT_INST_ENDPOINT_BY_ID(inst, 0, 0), remote_endpoint_label))

#define ISI_SOURCE_DEV(inst) DEVICE_DT_GET(DT_NODE_BY_ENDPOINT(ISI_SOURCE_ENDPOINT(inst)))

#define VIDEO_NXP_ISI_CHANNEL_DEVICE(inst)						 \
	BUILD_ASSERT(DT_INST_REG_ADDR(inst) < ARRAY_SIZE(((ISI_Type *)0)->CHNL));		 \
	BUILD_ASSERT(DT_SAME_NODE(DT_NODELABEL(DT_STRING_TOKEN(ISI_SOURCE_ENDPOINT(inst),	 \
							     remote_endpoint_label)),	 \
				 DT_INST_ENDPOINT_BY_ID(inst, 0, 0)),			 \
		     "ISI requires a dedicated reciprocal source endpoint");		 \
	static void video_nxp_isi_irq_config_##inst(const struct device *dev)		 \
	{										 \
		ARG_UNUSED(dev);								 \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority),		 \
			    video_nxp_isi_isr, DEVICE_DT_INST_GET(inst), 0);		 \
		irq_disable(DT_INST_IRQN(inst));						 \
	}										 \
	static const struct video_nxp_isi_channel_config video_nxp_isi_channel_config_##inst = { \
		DEVICE_MMIO_NAMED_ROM_INIT(isi, ISI_CORE_NODE(inst)),			 \
		.core_dev = ISI_CORE_DEV(inst),						 \
		.source_dev = ISI_SOURCE_DEV(inst),					 \
		.channel = DT_INST_REG_ADDR(inst),					 \
		.input_port = ISI_INPUT_PORT(inst),					 \
		.irq = DT_INST_IRQN(inst),						 \
		.irq_config_func = video_nxp_isi_irq_config_##inst,			 \
	};										 \
	static struct video_nxp_isi_channel_data video_nxp_isi_channel_data_##inst;	 \
	DEVICE_DT_INST_DEFINE(inst, video_nxp_isi_init, NULL,				 \
			      &video_nxp_isi_channel_data_##inst,				 \
			      &video_nxp_isi_channel_config_##inst, POST_KERNEL,		 \
			      CONFIG_VIDEO_INIT_PRIORITY, &video_nxp_isi_driver_api);		 \
	VIDEO_DEVICE_DEFINE(video_nxp_isi_##inst, DEVICE_DT_INST_GET(inst), ISI_SOURCE_DEV(inst));

DT_INST_FOREACH_STATUS_OKAY(VIDEO_NXP_ISI_CHANNEL_DEVICE)
