/*
 * Copyright (c) 2026 Mateusz Wójcik
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT newvision_nv3007

#include <zephyr/device.h>
#include <zephyr/display/mipi_display.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/mipi_dbi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(display_nv3007, CONFIG_DISPLAY_LOG_LEVEL);

/* Frame memory size, larger than the visible part of the panel */
#define NV3007_COLUMNS 168U
#define NV3007_ROWS    428U

/* Reset pulse, and the wait after a reset and after leaving sleep */
#define NV3007_DELAY_MS 120U

struct nv3007_config {
	const struct device *mipi_dev;
	struct mipi_dbi_config dbi_config;
	/* Command, number of parameters, parameters, for each command */
	const uint8_t *init_seq;
	size_t init_seq_len;
	uint16_t width;
	uint16_t height;
	uint16_t x_offset;
	uint16_t y_offset;
	enum display_orientation rotation;
	bool inversion;
	bool red_blue_swap;
};

struct nv3007_data {
	enum display_orientation orientation;
	/* Frame memory address of the top left pixel in the current orientation */
	uint16_t x_start;
	uint16_t y_start;
};

static int nv3007_transmit(const struct device *dev, uint8_t cmd, const void *data, size_t len)
{
	const struct nv3007_config *config = dev->config;

	return mipi_dbi_command_write(config->mipi_dev, &config->dbi_config, cmd, data, len);
}

static int nv3007_blanking_on(const struct device *dev)
{
	return nv3007_transmit(dev, MIPI_DCS_SET_DISPLAY_OFF, NULL, 0U);
}

static int nv3007_blanking_off(const struct device *dev)
{
	return nv3007_transmit(dev, MIPI_DCS_SET_DISPLAY_ON, NULL, 0U);
}

static int nv3007_set_range(const struct device *dev, uint8_t cmd, uint16_t start, uint16_t count)
{
	uint8_t range[4];

	sys_put_be16(start, &range[0]);
	sys_put_be16(start + count - 1U, &range[2]);

	return nv3007_transmit(dev, cmd, range, sizeof(range));
}

static int nv3007_write(const struct device *dev, const uint16_t x, const uint16_t y,
			const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct nv3007_config *config = dev->config;
	const struct nv3007_data *data = dev->data;
	const size_t pixel_size = sizeof(uint16_t);
	/* The bus takes a buffer without gaps: send one with gaps row by row */
	const bool gaps = desc->pitch != desc->width;
	const uint16_t chunks = gaps ? desc->height : 1U;
	const uint8_t *src = buf;
	struct display_buffer_descriptor chunk = {
		.width = desc->width,
		.height = gaps ? 1U : desc->height,
		.pitch = desc->width,
	};
	int ret;

	__ASSERT(desc->width <= desc->pitch, "Pitch is smaller than width");
	__ASSERT(((desc->height - 1U) * desc->pitch + desc->width) * pixel_size <= desc->buf_size,
		 "Input buffer too small");

	ret = nv3007_set_range(dev, MIPI_DCS_SET_COLUMN_ADDRESS, data->x_start + x, desc->width);
	if (ret < 0) {
		return ret;
	}

	ret = nv3007_set_range(dev, MIPI_DCS_SET_PAGE_ADDRESS, data->y_start + y, desc->height);
	if (ret < 0) {
		return ret;
	}

	ret = nv3007_transmit(dev, MIPI_DCS_WRITE_MEMORY_START, NULL, 0U);

	chunk.buf_size = chunk.width * chunk.height * pixel_size;
	for (uint16_t i = 0U; ret == 0 && i < chunks; i++) {
		chunk.frame_incomplete = i < chunks - 1U || desc->frame_incomplete;
		ret = mipi_dbi_write_display(config->mipi_dev, &config->dbi_config, src, &chunk,
					     PIXEL_FORMAT_RGB_565X);
		src += desc->pitch * pixel_size;
	}

	return ret;
}

static void nv3007_get_capabilities(const struct device *dev, struct display_capabilities *caps)
{
	static const pixel_format_t formats[] = {PIXEL_FORMAT_RGB_565X, 0};
	const struct nv3007_config *config = dev->config;
	const struct nv3007_data *data = dev->data;
	const bool swap_xy = data->orientation == DISPLAY_ORIENTATION_ROTATED_90 ||
			     data->orientation == DISPLAY_ORIENTATION_ROTATED_270;

	caps->x_resolution = swap_xy ? config->height : config->width;
	caps->y_resolution = swap_xy ? config->width : config->height;
	caps->supported_pixel_formats = formats;
	caps->current_pixel_format = PIXEL_FORMAT_RGB_565X;
	caps->current_orientation = data->orientation;
}

static int nv3007_set_pixel_format(const struct device *dev, const pixel_format_t format)
{
	ARG_UNUSED(dev);

	return format == PIXEL_FORMAT_RGB_565X ? 0 : -ENOTSUP;
}

static int nv3007_set_orientation(const struct device *dev,
				  const enum display_orientation orientation)
{
	static const uint8_t modes[] = {
		[DISPLAY_ORIENTATION_NORMAL] = 0U,
		[DISPLAY_ORIENTATION_ROTATED_90] =
			MIPI_DCS_ADDRESS_MODE_SWAP_XY | MIPI_DCS_ADDRESS_MODE_MIRROR_X,
		[DISPLAY_ORIENTATION_ROTATED_180] =
			MIPI_DCS_ADDRESS_MODE_MIRROR_X | MIPI_DCS_ADDRESS_MODE_MIRROR_Y,
		[DISPLAY_ORIENTATION_ROTATED_270] =
			MIPI_DCS_ADDRESS_MODE_SWAP_XY | MIPI_DCS_ADDRESS_MODE_MIRROR_Y,
	};
	const struct nv3007_config *config = dev->config;
	struct nv3007_data *data = dev->data;
	uint16_t column = config->x_offset;
	uint16_t row = config->y_offset;
	uint8_t mode;
	int ret;

	if ((unsigned int)orientation >= ARRAY_SIZE(modes)) {
		return -EINVAL;
	}

	mode = modes[orientation] | (config->red_blue_swap ? MIPI_DCS_ADDRESS_MODE_BGR : 0U);
	ret = nv3007_transmit(dev, MIPI_DCS_SET_ADDRESS_MODE, &mode, sizeof(mode));
	if (ret < 0) {
		return ret;
	}

	/* A mirrored frame memory counts from the other side of the panel */
	if ((mode & MIPI_DCS_ADDRESS_MODE_MIRROR_X) != 0U) {
		column = NV3007_COLUMNS - config->width - config->x_offset;
	}
	if ((mode & MIPI_DCS_ADDRESS_MODE_MIRROR_Y) != 0U) {
		row = NV3007_ROWS - config->height - config->y_offset;
	}

	data->orientation = orientation;
	data->x_start = (mode & MIPI_DCS_ADDRESS_MODE_SWAP_XY) != 0U ? row : column;
	data->y_start = (mode & MIPI_DCS_ADDRESS_MODE_SWAP_XY) != 0U ? column : row;

	return 0;
}

static int nv3007_init(const struct device *dev)
{
	const struct nv3007_config *config = dev->config;
	const uint8_t *seq = config->init_seq;
	uint8_t pixel_format = MIPI_DCS_PIXEL_FORMAT_16BIT;
	size_t left = config->init_seq_len;
	int ret;

	if (!device_is_ready(config->mipi_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->mipi_dev);
		return -ENODEV;
	}

	ret = mipi_dbi_reset(config->mipi_dev, NV3007_DELAY_MS);
	if (ret == -ENOTSUP || ret == -ENOSYS) {
		/* The bus has no reset pin */
		ret = nv3007_transmit(dev, MIPI_DCS_SOFT_RESET, NULL, 0U);
	}
	if (ret < 0) {
		LOG_ERR("Could not reset the display (%d)", ret);
		return ret;
	}
	k_msleep(NV3007_DELAY_MS);

	while (left > 0U) {
		if (left < 2U || left < 2U + seq[1]) {
			LOG_ERR("init-sequence ends inside a command");
			return -EINVAL;
		}

		ret = nv3007_transmit(dev, seq[0], &seq[2], seq[1]);
		if (ret < 0) {
			LOG_ERR("Command 0x%02x failed (%d)", seq[0], ret);
			return ret;
		}

		left -= 2U + seq[1];
		seq += 2U + seq[1];
	}

	ret = nv3007_transmit(dev, MIPI_DCS_SET_PIXEL_FORMAT, &pixel_format, sizeof(pixel_format));
	if (ret < 0) {
		return ret;
	}

	ret = nv3007_set_orientation(dev, config->rotation);
	if (ret < 0) {
		return ret;
	}

	if (config->inversion) {
		ret = nv3007_transmit(dev, MIPI_DCS_ENTER_INVERT_MODE, NULL, 0U);
		if (ret < 0) {
			return ret;
		}
	}

	/* The display stays off until display_blanking_off() */
	ret = nv3007_transmit(dev, MIPI_DCS_EXIT_SLEEP_MODE, NULL, 0U);
	if (ret < 0) {
		return ret;
	}
	k_msleep(NV3007_DELAY_MS);

	return 0;
}

static DEVICE_API(display, nv3007_api) = {
	.blanking_on = nv3007_blanking_on,
	.blanking_off = nv3007_blanking_off,
	.write = nv3007_write,
	.get_capabilities = nv3007_get_capabilities,
	.set_pixel_format = nv3007_set_pixel_format,
	.set_orientation = nv3007_set_orientation,
};

#define NV3007_DEFINE(inst)                                                                        \
	BUILD_ASSERT(DT_INST_PROP(inst, width) + DT_INST_PROP(inst, x_offset) <= NV3007_COLUMNS,   \
		     "width and x-offset exceed the frame memory");                                \
	BUILD_ASSERT(DT_INST_PROP(inst, height) + DT_INST_PROP(inst, y_offset) <= NV3007_ROWS,     \
		     "height and y-offset exceed the frame memory");                               \
                                                                                                   \
	static const uint8_t nv3007_init_seq_##inst[] = DT_INST_PROP(inst, init_sequence);         \
	static struct nv3007_data nv3007_data_##inst;                                              \
	static const struct nv3007_config nv3007_config_##inst = {                                 \
		.mipi_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                   \
		.dbi_config = MIPI_DBI_CONFIG_DT_INST(inst, SPI_WORD_SET(8), 0),                   \
		.init_seq = nv3007_init_seq_##inst,                                                \
		.init_seq_len = sizeof(nv3007_init_seq_##inst),                                    \
		.width = DT_INST_PROP(inst, width),                                                \
		.height = DT_INST_PROP(inst, height),                                              \
		.x_offset = DT_INST_PROP(inst, x_offset),                                          \
		.y_offset = DT_INST_PROP(inst, y_offset),                                          \
		.rotation = DT_INST_ENUM_IDX(inst, rotation),                                      \
		.inversion = DT_INST_PROP(inst, display_inversion),                                \
		.red_blue_swap = DT_INST_PROP(inst, red_blue_swap),                                \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, nv3007_init, NULL, &nv3007_data_##inst, &nv3007_config_##inst, \
			      POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY, &nv3007_api);

DT_INST_FOREACH_STATUS_OKAY(NV3007_DEFINE)
