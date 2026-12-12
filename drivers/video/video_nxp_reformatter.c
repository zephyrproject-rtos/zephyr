/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_imxrt2660_reformatter

#include <zephyr/device.h>
#include <zephyr/devicetree/port-endpoint.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/video/video.h>

#include <fsl_reformatter.h>

#include "video_common.h"

LOG_MODULE_REGISTER(video_nxp_reformatter, CONFIG_VIDEO_LOG_LEVEL);

#define REFORMATTER_FENCE_ALL GENMASK(3, 0)

struct nxp_reformatter_config {
	REFORMATTER_Type *base;
	const struct device *source;
	const struct device *clock_dev;
	clock_control_subsys_t gate;
};

struct nxp_reformatter_data {
	struct k_mutex lock;
	struct video_format_cap *caps;
	bool streaming;
	bool source_pending_stop;
};

K_HEAP_DEFINE(reformatter_caps_heap, CONFIG_VIDEO_NXP_REFORMATTER_CAPS_HEAP_SIZE);

static void nxp_reformatter_default_config(reformatter_config_t *config)
{
	/* The HAL defaults enable PDI and its interrupt; keep both disabled here. */
	*config = (reformatter_config_t){
		.dataShift = kREFORMATTER_ShiftLsb,
		.streamFence = REFORMATTER_FENCE_ALL,
		.signalConfig = {
			.enable = true,
			.validForceHigh = true,
		},
		.yuv420LineOrder = kREFORMATTER_YUV420OddFirst,
	};
}

static void nxp_reformatter_disable(REFORMATTER_Type *base)
{
	base->PLM_CTRL.CLR = REFORMATTER_PLM_CTRL_ENABLE_MASK;
	base->PL_TO_PDI_CTRL.CLR = REFORMATTER_PL_TO_PDI_CTRL_PL_TO_PDI_EN_MASK;
}

static uint8_t reformatter_datatype(uint32_t pixelformat)
{
	switch (pixelformat) {
	case VIDEO_PIX_FMT_RGB565:
		return VIDEO_MIPI_CSI2_DT_RGB565;
	case VIDEO_PIX_FMT_YUYV:
		return VIDEO_MIPI_CSI2_DT_YUV422_8;
	default:
		return VIDEO_MIPI_CSI2_DT_NULL;
	}
}

static int nxp_reformatter_set_format(const struct device *dev, struct video_format *fmt)
{
	const struct nxp_reformatter_config *cfg = dev->config;
	struct nxp_reformatter_data *data = dev->data;
	uint8_t datatype = reformatter_datatype(fmt->pixelformat);
	struct video_format previous = {.type = VIDEO_BUF_TYPE_OUTPUT};
	int ret;
	int err;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT || datatype == VIDEO_MIPI_CSI2_DT_NULL) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->streaming || data->source_pending_stop) {
		ret = -EBUSY;
		goto out;
	}
	ret = video_get_format(cfg->source, &previous);
	if (ret < 0) {
		goto out;
	}
	ret = video_set_format(cfg->source, fmt);
	if (ret < 0) {
		goto out;
	}
	if (reformatter_datatype(fmt->pixelformat) != datatype) {
		ret = -ENOTSUP;
		err = video_set_format(cfg->source, &previous);
		if (err < 0) {
			LOG_ERR("%s: failed to restore source format (%d)", dev->name, err);
		}
		goto out;
	}
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int nxp_reformatter_get_format(const struct device *dev, struct video_format *fmt)
{
	const struct nxp_reformatter_config *cfg = dev->config;
	int ret;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	ret = video_get_format(cfg->source, fmt);
	if (ret < 0) {
		return ret;
	}
	return reformatter_datatype(fmt->pixelformat) == VIDEO_MIPI_CSI2_DT_NULL ? -ENOTSUP : 0;
}

static int nxp_reformatter_get_caps(const struct device *dev, struct video_caps *caps)
{
	const struct nxp_reformatter_config *cfg = dev->config;
	struct nxp_reformatter_data *data = dev->data;
	struct video_caps source_caps = {.type = VIDEO_BUF_TYPE_OUTPUT};
	const struct video_format_cap *source;
	struct video_format_cap *filtered;
	size_t count = 0;
	int ret;

	if (caps->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	ret = video_get_caps(cfg->source, &source_caps);
	if (ret < 0) {
		goto out;
	}
	for (source = source_caps.format_caps; source->pixelformat != 0U; source++) {
		if (reformatter_datatype(source->pixelformat) != VIDEO_MIPI_CSI2_DT_NULL) {
			count++;
		}
	}
	if (count == 0U) {
		ret = -ENOTSUP;
		goto out;
	}
	filtered = k_heap_alloc(&reformatter_caps_heap, (count + 1U) * sizeof(*filtered),
				K_NO_WAIT);
	if (filtered == NULL) {
		ret = -ENOMEM;
		goto out;
	}
	count = 0;
	for (source = source_caps.format_caps; source->pixelformat != 0U; source++) {
		if (reformatter_datatype(source->pixelformat) != VIDEO_MIPI_CSI2_DT_NULL) {
			filtered[count++] = *source;
		}
	}
	filtered[count] = (struct video_format_cap){0};
	k_heap_free(&reformatter_caps_heap, data->caps);
	data->caps = filtered;
	*caps = source_caps;
	caps->format_caps = filtered;
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int nxp_reformatter_stop(const struct device *dev)
{
	const struct nxp_reformatter_config *cfg = dev->config;
	struct nxp_reformatter_data *data = dev->data;
	k_timepoint_t end = sys_timepoint_calc(K_SECONDS(1));
	int ret = 0;
	int err;

	if (!data->streaming && !data->source_pending_stop) {
		return 0;
	}
	cfg->base->STREAM_FENCING_CTRL.SET = REFORMATTER_STREAM_FENCING_CTRL_FENCE_VC0_MASK;
	if (data->streaming) {
		while ((REFORMATTER_GetVcFenceState(cfg->base) & kREFORMATTER_FenceCh0) == 0U) {
			if (sys_timepoint_expired(end)) {
				LOG_ERR("%s: timed out waiting for a frame boundary", dev->name);
				ret = -ETIMEDOUT;
				break;
			}
			k_sleep(K_MSEC(1));
		}
	}
	err = video_stream_stop(cfg->source, VIDEO_BUF_TYPE_OUTPUT);
	nxp_reformatter_disable(cfg->base);
	data->streaming = false;
	data->source_pending_stop = err < 0;
	if (err < 0) {
		LOG_ERR("%s: failed to stop source (%d)", dev->name, err);
	}
	return ret < 0 ? ret : err;
}

static int nxp_reformatter_set_stream(const struct device *dev, bool enable,
				      enum video_buf_type type)
{
	const struct nxp_reformatter_config *cfg = dev->config;
	struct nxp_reformatter_data *data = dev->data;
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};
	reformatter_config_t config;
	uint8_t datatype;
	int ret = 0;
	int err;

	if (type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	if (!enable) {
		ret = nxp_reformatter_stop(dev);
		goto out;
	}
	if (data->streaming) {
		goto out;
	}
	if (data->source_pending_stop) {
		ret = -EBUSY;
		goto out;
	}
	ret = nxp_reformatter_get_format(dev, &fmt);
	if (ret < 0) {
		goto out;
	}
	datatype = reformatter_datatype(fmt.pixelformat);

	nxp_reformatter_default_config(&config);
	config.typeDisable = ~BIT(datatype - VIDEO_MIPI_CSI2_DT_YUV420_8);
	config.enableConversion = IS_ENABLED(CONFIG_VIDEO_NXP_REFORMATTER_PDI);
	cfg->base->STREAM_FENCING_CTRL.RW = REFORMATTER_FENCE_ALL;
	REFORMATTER_Init(cfg->base, &config);
	cfg->base->STREAM_FENCING_CTRL.CLR = REFORMATTER_STREAM_FENCING_CTRL_FENCE_VC0_MASK;
	ret = video_stream_start(cfg->source, type);
	if (ret < 0) {
		cfg->base->STREAM_FENCING_CTRL.SET = REFORMATTER_FENCE_ALL;
		nxp_reformatter_disable(cfg->base);
		err = video_stream_stop(cfg->source, type);
		data->source_pending_stop = err < 0;
		if (err < 0) {
			LOG_ERR("%s: failed to clean up source stream (%d)", dev->name, err);
		}
		goto out;
	}
	data->streaming = true;
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int nxp_reformatter_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct nxp_reformatter_config *cfg = dev->config;
	struct nxp_reformatter_data *data = dev->data;
	int ret;

	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->streaming || data->source_pending_stop) {
		ret = -EBUSY;
	} else {
		ret = video_set_frmival(cfg->source, frmival);
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int nxp_reformatter_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct nxp_reformatter_config *cfg = dev->config;

	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	return video_get_frmival(cfg->source, frmival);
}

static int nxp_reformatter_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct nxp_reformatter_config *cfg = dev->config;

	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	return video_enum_frmival(cfg->source, fie);
}

static DEVICE_API(video, nxp_reformatter_api) = {
	.set_format = nxp_reformatter_set_format,
	.get_format = nxp_reformatter_get_format,
	.get_caps = nxp_reformatter_get_caps,
	.set_stream = nxp_reformatter_set_stream,
	.set_frmival = nxp_reformatter_set_frmival,
	.get_frmival = nxp_reformatter_get_frmival,
	.enum_frmival = nxp_reformatter_enum_frmival,
};

static int nxp_reformatter_init(const struct device *dev)
{
	const struct nxp_reformatter_config *cfg = dev->config;
	struct nxp_reformatter_data *data = dev->data;
	reformatter_config_t config;
	int ret;

	k_mutex_init(&data->lock);
	if (!device_is_ready(cfg->clock_dev)) {
		return -ENODEV;
	}
	ret = clock_control_on(cfg->clock_dev, cfg->gate);
	if (ret < 0) {
		return ret;
	}
	nxp_reformatter_default_config(&config);
	config.signalConfig.enable = false;
	config.typeDisable = UINT32_MAX;
	REFORMATTER_Init(cfg->base, &config);
	return 0;
}

#define REFORMATTER_ENDPOINT(n, port) DT_INST_ENDPOINT_BY_ID(n, port, 0)
#define REFORMATTER_REMOTE(ep) DT_NODELABEL(DT_STRING_TOKEN(ep, remote_endpoint_label))
#define REFORMATTER_SOURCE(n) DT_NODE_REMOTE_DEVICE(REFORMATTER_ENDPOINT(n, 0))

#define NXP_REFORMATTER_DEFINE(n)								\
	static const struct nxp_reformatter_config nxp_reformatter_config_##n = {		\
		.base = (REFORMATTER_Type *)DT_INST_REG_ADDR(n),				\
		.source = DEVICE_DT_GET(REFORMATTER_SOURCE(n)),				\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),			\
		.gate = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(n, gate, name),	\
	};										\
	static struct nxp_reformatter_data nxp_reformatter_data_##n;			\
	DEVICE_DT_INST_DEFINE(n, nxp_reformatter_init, NULL, &nxp_reformatter_data_##n,	\
			      &nxp_reformatter_config_##n, POST_KERNEL,			\
			      CONFIG_VIDEO_NXP_REFORMATTER_INIT_PRIORITY,			\
			      &nxp_reformatter_api);						\
	VIDEO_DEVICE_DEFINE(nxp_reformatter_##n, DEVICE_DT_INST_GET(n),			\
			    DEVICE_DT_GET(REFORMATTER_SOURCE(n)));

DT_INST_FOREACH_STATUS_OKAY(NXP_REFORMATTER_DEFINE)
