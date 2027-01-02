/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_mipi_csi2rx_rambus

#include <zephyr/device.h>
#include <zephyr/devicetree/port-endpoint.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/video/video.h>

#include <fsl_mipi_csi2rx.h>

#include "video_common.h"

LOG_MODULE_REGISTER(video_nxp_mipi_csi2rx_rambus, CONFIG_VIDEO_LOG_LEVEL);

struct rambus_csi_config {
	MIPI_CSI2RX_Type *base;
	const struct device *source;
	const struct device *clock_dev;
	clock_control_subsys_t gate;
	clock_control_subsys_t core;
	clock_control_subsys_t escape;
	const uint32_t *link_frequencies;
	const uint8_t *hs_settle;
	size_t num_frequencies;
	uint8_t lanes;
	uint8_t clock_settle;
};

struct rambus_csi_data {
	struct k_mutex lock;
	csi2rx_config_t settings;
	bool streaming;
	bool source_pending_stop;
};

static int rambus_csi_update_settings(const struct device *dev)
{
	const struct rambus_csi_config *cfg = dev->config;
	struct rambus_csi_data *data = dev->data;
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};
	int64_t link_frequency;
	uint32_t core_rate;
	uint8_t bpp;
	int ret;

	ret = video_get_format(cfg->source, &fmt);
	if (ret < 0) {
		return ret;
	}
	bpp = video_bits_per_pixel(fmt.pixelformat);
	if (bpp == 0U) {
		return -ENOTSUP;
	}

	link_frequency = video_get_csi_link_freq(cfg->source, bpp, cfg->lanes);
	if (link_frequency < 0) {
		return (int)link_frequency;
	}
	/* Higher lane rates need a different D-PHY high-speed/deskew configuration. */
	if (link_frequency == 0 || link_frequency > 750000000) {
		return -ENOTSUP;
	}

	ret = clock_control_get_rate(cfg->clock_dev, cfg->gate, &core_rate);
	if (ret < 0) {
		return ret;
	}
	if (core_rate < DIV_ROUND_UP((uint64_t)link_frequency * 2U, BITS_PER_BYTE)) {
		LOG_ERR("%s: receiver clock cannot sustain the lane byte rate", dev->name);
		return -ERANGE;
	}

	for (size_t i = 0; i < cfg->num_frequencies; i++) {
		if (link_frequency == cfg->link_frequencies[i]) {
			data->settings.tHsSettle_EscClk = cfg->hs_settle[i];
			return 0;
		}
	}

	LOG_ERR("%s: no D-PHY timing for link frequency %lld", dev->name, link_frequency);
	return -ENOTSUP;
}

static int rambus_csi_set_format(const struct device *dev, struct video_format *fmt)
{
	const struct rambus_csi_config *cfg = dev->config;
	struct rambus_csi_data *data = dev->data;
	struct video_format previous = {.type = VIDEO_BUF_TYPE_OUTPUT};
	int ret;
	int err;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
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
	ret = rambus_csi_update_settings(dev);
	if (ret < 0) {
		err = video_set_format(cfg->source, &previous);
		if (err < 0) {
			LOG_ERR("%s: failed to restore sensor format (%d)", dev->name, err);
		}
	}
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int rambus_csi_get_format(const struct device *dev, struct video_format *fmt)
{
	const struct rambus_csi_config *cfg = dev->config;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	return video_get_format(cfg->source, fmt);
}

static int rambus_csi_get_caps(const struct device *dev, struct video_caps *caps)
{
	const struct rambus_csi_config *cfg = dev->config;

	if (caps->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	return video_get_caps(cfg->source, caps);
}

static int rambus_csi_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	const struct rambus_csi_config *cfg = dev->config;
	struct rambus_csi_data *data = dev->data;
	status_t status;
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
		if (data->streaming || data->source_pending_stop) {
			ret = video_stream_stop(cfg->source, type);
			CSI2RX_Deinit(cfg->base);
			data->streaming = false;
			data->source_pending_stop = ret < 0;
		}
		goto out;
	}
	if (data->streaming) {
		goto out;
	}
	if (data->source_pending_stop) {
		ret = -EBUSY;
		goto out;
	}

	ret = rambus_csi_update_settings(dev);
	if (ret < 0) {
		goto out;
	}
	status = CSI2RX_Init(cfg->base, &data->settings);
	if (status != kStatus_Success) {
		CSI2RX_Deinit(cfg->base);
		LOG_ERR("%s: D-PHY initialization failed (%d)", dev->name, status);
		ret = status == kStatus_Timeout ? -ETIMEDOUT : -EIO;
		goto out;
	}
	ret = video_stream_start(cfg->source, type);
	if (ret < 0) {
		err = video_stream_stop(cfg->source, type);
		data->source_pending_stop = err < 0;
		CSI2RX_Deinit(cfg->base);
		if (err < 0) {
			LOG_ERR("%s: failed to clean up sensor stream (%d)", dev->name, err);
		}
		goto out;
	}
	data->streaming = true;
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int rambus_csi_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct rambus_csi_config *cfg = dev->config;
	struct rambus_csi_data *data = dev->data;
	struct video_frmival previous;
	int ret;
	int err;

	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->streaming || data->source_pending_stop) {
		ret = -EBUSY;
		goto out;
	}
	ret = video_get_frmival(cfg->source, &previous);
	if (ret < 0) {
		goto out;
	}
	ret = video_set_frmival(cfg->source, frmival);
	if (ret < 0) {
		goto out;
	}
	ret = rambus_csi_update_settings(dev);
	if (ret < 0) {
		err = video_set_frmival(cfg->source, &previous);
		if (err < 0) {
			LOG_ERR("%s: failed to restore sensor frame interval (%d)", dev->name, err);
		}
	}
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int rambus_csi_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct rambus_csi_config *cfg = dev->config;

	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	return video_get_frmival(cfg->source, frmival);
}

static int rambus_csi_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct rambus_csi_config *cfg = dev->config;

	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	return video_enum_frmival(cfg->source, fie);
}

static DEVICE_API(video, rambus_csi_api) = {
	.set_format = rambus_csi_set_format,
	.get_format = rambus_csi_get_format,
	.get_caps = rambus_csi_get_caps,
	.set_stream = rambus_csi_set_stream,
	.set_frmival = rambus_csi_set_frmival,
	.get_frmival = rambus_csi_get_frmival,
	.enum_frmival = rambus_csi_enum_frmival,
};

static int rambus_csi_init(const struct device *dev)
{
	const struct rambus_csi_config *cfg = dev->config;
	struct rambus_csi_data *data = dev->data;
	int ret;

	k_mutex_init(&data->lock);
	CSI2RX_GetDefaultConfig(&data->settings);
	data->settings.laneNum = cfg->lanes;
	data->settings.tClkSettle_EscClk = cfg->clock_settle;

	if (!device_is_ready(cfg->clock_dev)) {
		return -ENODEV;
	}
	ret = clock_control_configure(cfg->clock_dev, cfg->core, NULL);
	if (ret < 0) {
		return ret;
	}
	ret = clock_control_configure(cfg->clock_dev, cfg->escape, NULL);
	if (ret < 0) {
		return ret;
	}
	return clock_control_on(cfg->clock_dev, cfg->gate);
}

#define RAMBUS_CSI_INPUT(n) DT_INST_ENDPOINT_BY_ID(n, 1, 0)
#define RAMBUS_CSI_OUTPUT(n) DT_INST_ENDPOINT_BY_ID(n, 0, 0)
#define RAMBUS_CSI_REMOTE(ep) DT_NODELABEL(DT_STRING_TOKEN(ep, remote_endpoint_label))
#define RAMBUS_CSI_SOURCE(n) DT_NODE_REMOTE_DEVICE(RAMBUS_CSI_INPUT(n))

#define RAMBUS_CSI_DEFINE(n)									\
	static const uint32_t rambus_csi_frequencies_##n[] =				\
		DT_PROP(RAMBUS_CSI_INPUT(n), link_frequencies);				\
	static const uint8_t rambus_csi_settle_##n[] = DT_INST_PROP(n, nxp_hs_settle);	\
	static const struct rambus_csi_config rambus_csi_config_##n = {			\
		.base = (MIPI_CSI2RX_Type *)DT_INST_REG_ADDR(n),				\
		.source = DEVICE_DT_GET(RAMBUS_CSI_SOURCE(n)),				\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),			\
		.gate = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(n, gate, name),	\
		.core = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(n, core, name),	\
		.escape = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(n, escape, name), \
		.link_frequencies = rambus_csi_frequencies_##n,				\
		.hs_settle = rambus_csi_settle_##n,						\
		.num_frequencies = ARRAY_SIZE(rambus_csi_frequencies_##n),			\
		.lanes = DT_PROP_LEN(RAMBUS_CSI_INPUT(n), data_lanes),			\
		.clock_settle = DT_INST_PROP(n, nxp_clock_settle),				\
	};										\
	static struct rambus_csi_data rambus_csi_data_##n;					\
	DEVICE_DT_INST_DEFINE(n, rambus_csi_init, NULL, &rambus_csi_data_##n,		\
			      &rambus_csi_config_##n, POST_KERNEL,			\
			      CONFIG_VIDEO_NXP_MIPI_CSI2RX_RAMBUS_INIT_PRIORITY,		\
			      &rambus_csi_api);						\
	VIDEO_DEVICE_DEFINE(rambus_csi_##n, DEVICE_DT_INST_GET(n),				\
			    DEVICE_DT_GET(RAMBUS_CSI_SOURCE(n)));

DT_INST_FOREACH_STATUS_OKAY(RAMBUS_CSI_DEFINE)
