/*
 * Copyright (c) 2017 Jan Van Winkel <jan.van_winkel@dxplore.eu>
 * Copyright (c) 2019 Nordic Semiconductor ASA
 * Copyright (c) 2019 Marc Reilly
 * Copyright (c) 2019 PHYTEC Messtechnik GmbH
 * Copyright (c) 2020 Endian Technologies AB
 * Copyright (c) 2020 Kim Bøndergaard <kim@fam-boendergaard.dk>
 * Copyright (c) 2022 Basalte bv
 * Copyright 2023-2024 NXP
 * SPDX-FileCopyrightText: 2026 Abderrahmane JARMOUNI
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "display_st77xx.h"

#include <zephyr/device.h>
#include <zephyr/display/mipi_display.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/mipi_dbi.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(display_st77xx, CONFIG_DISPLAY_LOG_LEVEL);

/* One command of a sequence */
struct st77xx_cmd {
	uint8_t cmd;
	uint8_t len;
	/* Wait after the command */
	uint8_t delay_ms;
	/* Not sent: the property it comes from is not set */
	bool skip;
	/* Sent only when the bus takes the tearing effect configuration */
	bool te;
	const uint8_t *data;
};

struct st77xx_sequence {
	const struct st77xx_cmd *cmds;
	uint8_t count;
};

struct st77xx_reset {
	/* Time after power up before the controller takes commands */
	uint8_t ready_time_ms;
	uint8_t pre_delay_ms;
	uint8_t pulse_ms;
	/* Wait after a reset by the pin, and after one by command */
	uint8_t delay_ms;
	uint8_t soft_delay_ms;
};

struct st77xx_config {
	const struct device *mipi_dev;
	struct mipi_dbi_config dbi_config;
	uint16_t width;
	uint16_t height;
	uint16_t x_offset;
	uint16_t y_offset;
	pixel_format_t pixel_format;
	/* pixel_format followed by 0 */
	const pixel_format_t *supported_pixel_formats;
	/* The bus keeps CS asserted until it is released */
	bool hold_cs;
	/* COLMOD is sent again before every write */
	bool colmod_per_write;
	uint8_t colmod;
	uint8_t te_mode;
	uint32_t te_delay;
	/* Brought up by the device power management: reset when turned on, woken on resume */
	bool pm_init;
	struct st77xx_reset reset;
	/* Sent after the reset, on resume and on suspend */
	struct st77xx_sequence init;
	struct st77xx_sequence resume;
	struct st77xx_sequence suspend;
};

struct st77xx_data {
	/* Size of a pixel of the current format, in bytes */
	uint8_t pixel_size;
};

static void st77xx_release(const struct device *dev)
{
	const struct st77xx_config *config = dev->config;

	if (config->hold_cs) {
		mipi_dbi_release(config->mipi_dev, &config->dbi_config);
	}
}

/* Send a command without releasing a held bus */
static int st77xx_transmit_hold(const struct device *dev, uint8_t cmd, const uint8_t *tx_data,
				size_t tx_count)
{
	const struct st77xx_config *config = dev->config;

	return mipi_dbi_command_write(config->mipi_dev, &config->dbi_config, cmd, tx_data,
				      tx_count);
}

static int st77xx_transmit(const struct device *dev, uint8_t cmd, const uint8_t *tx_data,
			   size_t tx_count)
{
	int ret;

	ret = st77xx_transmit_hold(dev, cmd, tx_data, tx_count);
	st77xx_release(dev);

	return ret;
}

static int st77xx_blanking_on(const struct device *dev)
{
	return st77xx_transmit(dev, MIPI_DCS_SET_DISPLAY_OFF, NULL, 0);
}

static int st77xx_blanking_off(const struct device *dev)
{
	return st77xx_transmit(dev, MIPI_DCS_SET_DISPLAY_ON, NULL, 0);
}

static int st77xx_set_window(const struct device *dev, uint16_t x, uint16_t y, uint16_t width,
			     uint16_t height)
{
	const struct st77xx_config *config = dev->config;
	uint16_t ram_x = x + config->x_offset;
	uint16_t ram_y = y + config->y_offset;
	uint16_t range[2];
	const uint8_t *range_bytes = (const uint8_t *)range;
	int ret;

	range[0] = sys_cpu_to_be16(ram_x);
	range[1] = sys_cpu_to_be16(ram_x + width - 1U);
	ret = st77xx_transmit_hold(dev, MIPI_DCS_SET_COLUMN_ADDRESS, range_bytes, sizeof(range));
	if (ret < 0) {
		return ret;
	}

	range[0] = sys_cpu_to_be16(ram_y);
	range[1] = sys_cpu_to_be16(ram_y + height - 1U);

	return st77xx_transmit_hold(dev, MIPI_DCS_SET_PAGE_ADDRESS, range_bytes, sizeof(range));
}

static int st77xx_write(const struct device *dev, const uint16_t x, const uint16_t y,
			const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct st77xx_config *config = dev->config;
	const struct st77xx_data *data = dev->data;
	size_t pixel_size = data->pixel_size;
	size_t row_stride = desc->pitch * pixel_size;
	const uint8_t *chunk = buf;
	struct display_buffer_descriptor mipi_desc = {0};
	uint16_t chunk_count;
	uint16_t i;
	bool last_chunk;
	int ret;

	__ASSERT(desc->width <= desc->pitch, "Pitch is smaller than width");
	__ASSERT(((((size_t)desc->height - 1U) * desc->pitch + desc->width) * pixel_size) <=
			 desc->buf_size,
		 "Input buffer too small");

	LOG_DBG("Writing %dx%d (w,h) @ %dx%d (x,y)", desc->width, desc->height, x, y);

	if (config->colmod_per_write) {
		ret = st77xx_transmit_hold(dev, MIPI_DCS_SET_PIXEL_FORMAT, &config->colmod,
					   sizeof(config->colmod));
		if (ret < 0) {
			goto out;
		}
	}

	ret = st77xx_set_window(dev, x, y, desc->width, desc->height);
	if (ret < 0) {
		goto out;
	}

	ret = st77xx_transmit_hold(dev, MIPI_DCS_WRITE_MEMORY_START, NULL, 0);
	if (ret < 0) {
		goto out;
	}

	/* The bus takes a buffer whose pitch is its width: send a buffer with
	 * a larger pitch one row at a time.
	 */
	if (desc->pitch > desc->width) {
		chunk_count = desc->height;
		mipi_desc.height = 1U;
	} else {
		chunk_count = 1U;
		mipi_desc.height = desc->height;
	}
	mipi_desc.width = desc->width;
	mipi_desc.pitch = desc->width;
	mipi_desc.buf_size = desc->width * mipi_desc.height * pixel_size;

	for (i = 0U; i < chunk_count; i++) {
		last_chunk = (i == (chunk_count - 1U));
		mipi_desc.frame_incomplete = !last_chunk || desc->frame_incomplete;
		ret = mipi_dbi_write_display(config->mipi_dev, &config->dbi_config, chunk,
					     &mipi_desc, config->pixel_format);
		if (ret < 0) {
			goto out;
		}
		chunk += row_stride;
	}

out:
	st77xx_release(dev);

	return ret;
}

static void st77xx_get_capabilities(const struct device *dev,
				    struct display_capabilities *capabilities)
{
	const struct st77xx_config *config = dev->config;

	capabilities->x_resolution = config->width;
	capabilities->y_resolution = config->height;
	capabilities->supported_pixel_formats = config->supported_pixel_formats;
	capabilities->current_pixel_format = config->pixel_format;
	capabilities->current_orientation = DISPLAY_ORIENTATION_NORMAL;
}

static int st77xx_set_pixel_format(const struct device *dev, const pixel_format_t pixel_format)
{
	const struct st77xx_config *config = dev->config;

	if (pixel_format == config->pixel_format) {
		return 0;
	}

	LOG_ERR("Pixel format change not implemented");

	return -ENOTSUP;
}

static int st77xx_set_orientation(const struct device *dev,
				  const enum display_orientation orientation)
{
	ARG_UNUSED(dev);

	if (orientation == DISPLAY_ORIENTATION_NORMAL) {
		return 0;
	}

	LOG_ERR("Changing display orientation not implemented");

	return -ENOTSUP;
}

static void st77xx_delay_ms(uint32_t ms)
{
	if (k_can_yield()) {
		(void)k_msleep(ms);
	} else {
		k_busy_wait(ms * USEC_PER_MSEC);
	}
}

static int st77xx_run(const struct device *dev, const struct st77xx_sequence *sequence)
{
	const struct st77xx_config *config = dev->config;
	const struct st77xx_cmd *cmd;
	uint8_t i;
	int ret;

	for (i = 0U; i < sequence->count; i++) {
		cmd = &sequence->cmds[i];
		if (cmd->skip) {
			continue;
		}

		if (cmd->te) {
			ret = mipi_dbi_configure_te(config->mipi_dev, config->te_mode,
						    config->te_delay);
			if (ret != 0) {
				continue;
			}
		}

		ret = st77xx_transmit(dev, cmd->cmd, cmd->data, cmd->len);
		if (ret < 0) {
			return ret;
		}

		if (cmd->delay_ms > 0U) {
			st77xx_delay_ms(cmd->delay_ms);
		}
	}

	return 0;
}

/* Reset by the pin, or by command where the bus has no reset pin */
static int st77xx_reset(const struct device *dev)
{
	const struct st77xx_config *config = dev->config;
	const struct st77xx_reset *reset = &config->reset;
	int ret;

	if (reset->ready_time_ms > 0U) {
		st77xx_delay_ms(reset->ready_time_ms);
	}

	if (reset->pre_delay_ms > 0U) {
		st77xx_delay_ms(reset->pre_delay_ms);
	}

	ret = mipi_dbi_reset(config->mipi_dev, reset->pulse_ms);
	if (ret == -ENOTSUP || ret == -ENOSYS) {
		ret = st77xx_transmit(dev, MIPI_DCS_SOFT_RESET, NULL, 0);
		if (ret < 0) {
			return ret;
		}
		st77xx_delay_ms(reset->soft_delay_ms);

		return 0;
	}
	if (ret < 0) {
		return ret;
	}
	st77xx_delay_ms(reset->delay_ms);

	return 0;
}

static int st77xx_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct st77xx_config *config = dev->config;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_TURN_ON:
		ret = st77xx_reset(dev);
		if (ret < 0) {
			LOG_ERR("Could not reset the display (%d)", ret);
			break;
		}
		ret = st77xx_run(dev, &config->init);
		break;
	case PM_DEVICE_ACTION_RESUME:
		ret = st77xx_run(dev, &config->resume);
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		ret = st77xx_run(dev, &config->suspend);
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	return ret;
}

static int st77xx_init(const struct device *dev)
{
	const struct st77xx_config *config = dev->config;

	if (!device_is_ready(config->mipi_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->mipi_dev);
		return -ENODEV;
	}

	if (config->pm_init) {
		return pm_device_driver_init(dev, st77xx_pm_action);
	}

	return st77xx_pm_action(dev, PM_DEVICE_ACTION_TURN_ON);
}

static DEVICE_API(display, st77xx_api) = {
	.blanking_on = st77xx_blanking_on,
	.blanking_off = st77xx_blanking_off,
	.write = st77xx_write,
	.get_capabilities = st77xx_get_capabilities,
	.set_pixel_format = st77xx_set_pixel_format,
	.set_orientation = st77xx_set_orientation,
};

#define ST77XX_CMD(_cmd) {.cmd = (_cmd)}

#define ST77XX_CMD_DELAY(_cmd, _delay_ms) {.cmd = (_cmd), .delay_ms = (_delay_ms)}

/* A command with the parameter bytes given */
#define ST77XX_CMD_DATA(_cmd, ...)								\
	{											\
		.cmd = (_cmd),									\
		.len = sizeof((const uint8_t[]){__VA_ARGS__}),					\
		.data = (const uint8_t[]){__VA_ARGS__},						\
	}

/* A command whose parameters are an array property of _len bytes */
#define ST77XX_CMD_PROP(_cmd, _len, inst, prop)							\
	{											\
		.cmd = (_cmd),									\
		.len = (_len),									\
		.data = (const uint8_t[_len])DT_INST_PROP(inst, prop),				\
	}

/* The same for an optional property: not sent when the property is not set */
#define ST77XX_CMD_PROP_OPT(_cmd, _len, inst, prop)						\
	{											\
		.cmd = (_cmd),									\
		.len = (_len),									\
		.skip = !DT_INST_NODE_HAS_PROP(inst, prop),					\
		.data = (const uint8_t[_len])DT_INST_PROP_OR(inst, prop, {0}),			\
	}

/* A command whose parameter is an optional one byte property */
#define ST77XX_CMD_BYTE_OPT(_cmd, inst, prop)							\
	{											\
		.cmd = (_cmd),									\
		.len = 1U,									\
		.skip = !DT_INST_NODE_HAS_PROP(inst, prop),					\
		.data = (const uint8_t[]){DT_INST_PROP_OR(inst, prop, 0)},			\
	}

#define ST77XX_CMD_INVERSION(_inverted)								\
	ST77XX_CMD((_inverted) ? MIPI_DCS_ENTER_INVERT_MODE : MIPI_DCS_EXIT_INVERT_MODE)

#define ST77XX_CMD_SEQUENCE(_cmds) {.cmds = (_cmds), .count = ARRAY_SIZE(_cmds)}

#define ST77XX_MADCTL_ROTATED_90  (MIPI_DCS_ADDRESS_MODE_SWAP_XY | MIPI_DCS_ADDRESS_MODE_MIRROR_X)
#define ST77XX_MADCTL_ROTATED_180 (MIPI_DCS_ADDRESS_MODE_MIRROR_X | MIPI_DCS_ADDRESS_MODE_MIRROR_Y)
#define ST77XX_MADCTL_ROTATED_270 (MIPI_DCS_ADDRESS_MODE_SWAP_XY | MIPI_DCS_ADDRESS_MODE_MIRROR_Y)

#define ST77XX_MADCTL_ROTATION(inst)								\
	((DT_INST_PROP(inst, rotation) == 90) ? ST77XX_MADCTL_ROTATED_90 :			\
	 (DT_INST_PROP(inst, rotation) == 180) ? ST77XX_MADCTL_ROTATED_180 :			\
	 (DT_INST_PROP(inst, rotation) == 270) ? ST77XX_MADCTL_ROTATED_270 : 0U)

/* The mirror properties apply on top of the rotation */
#define ST77XX_MADCTL_MIRROR(inst)								\
	((DT_INST_PROP(inst, h_mirror) ? MIPI_DCS_ADDRESS_MODE_MIRROR_X : 0U) ^			\
	 (DT_INST_PROP(inst, v_mirror) ? MIPI_DCS_ADDRESS_MODE_MIRROR_Y : 0U))

#define ST77XX_MADCTL_FLAGS(inst)								\
	((ST77XX_MADCTL_ROTATION(inst) ^ ST77XX_MADCTL_MIRROR(inst)) |				\
	 (DT_INST_PROP(inst, bottom_top_refresh) ? MIPI_DCS_ADDRESS_MODE_REFRESH_BT : 0U) |	\
	 (DT_INST_PROP(inst, red_blue_swap) ? MIPI_DCS_ADDRESS_MODE_BGR : 0U) |			\
	 (DT_INST_PROP(inst, right_left_refresh) ? MIPI_DCS_ADDRESS_MODE_LATCH_RL : 0U))

/* MADCTL of an instance: the deprecated raw property when present, else the properties above */
#define ST77XX_MADCTL(inst, raw_prop)								\
	DT_INST_PROP_OR(inst, raw_prop, ST77XX_MADCTL_FLAGS(inst))

#define ST77XX_BGR(inst, raw_prop)								\
	((ST77XX_MADCTL(inst, raw_prop) & MIPI_DCS_ADDRESS_MODE_BGR) != 0U)

/*
 * A quarter turn exchanges the panel size and offsets given in devicetree. The deprecated raw
 * value takes the place of the rotation property.
 */
#define ST77XX_ROTATED(inst)									\
	(!(DT_INST_NODE_HAS_PROP(inst, madctl) || DT_INST_NODE_HAS_PROP(inst, mdac)) &&		\
	 ((DT_INST_PROP(inst, rotation) == 90) || (DT_INST_PROP(inst, rotation) == 270)))

#define ST77XX_WIDTH(inst)									\
	(ST77XX_ROTATED(inst) ? DT_INST_PROP(inst, height) : DT_INST_PROP(inst, width))

#define ST77XX_HEIGHT(inst)									\
	(ST77XX_ROTATED(inst) ? DT_INST_PROP(inst, width) : DT_INST_PROP(inst, height))

#define ST77XX_X_OFFSET(inst)									\
	(ST77XX_ROTATED(inst) ? DT_INST_PROP_OR(inst, y_offset, 0) :				\
				DT_INST_PROP_OR(inst, x_offset, 0))

#define ST77XX_Y_OFFSET(inst)									\
	(ST77XX_ROTATED(inst) ? DT_INST_PROP_OR(inst, x_offset, 0) :				\
				DT_INST_PROP_OR(inst, y_offset, 0))

#define ST77XX_SPI_WORD_SIZE(inst)								\
	((DT_INST_STRING_UPPER_TOKEN(inst, mipi_mode) == MIPI_DBI_MODE_SPI_4WIRE) ?		\
	 SPI_WORD_SET(8) : SPI_WORD_SET(9))

/* The panel fields every controller takes from the same properties */
#define ST77XX_CONFIG_PANEL(inst)								\
	.mipi_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),					\
	.width = ST77XX_WIDTH(inst),								\
	.height = ST77XX_HEIGHT(inst),								\
	.x_offset = ST77XX_X_OFFSET(inst),							\
	.y_offset = ST77XX_Y_OFFSET(inst)

/* The tables an instance of a controller defines */
#define ST77XX_CONFIG_TABLES(_chip, inst)							\
	.supported_pixel_formats = _chip##_pixel_formats_##inst,				\
	.init = ST77XX_CMD_SEQUENCE(_chip##_init_##inst),					\
	.resume = ST77XX_CMD_SEQUENCE(_chip##_resume_##inst),					\
	.suspend = ST77XX_CMD_SEQUENCE(_chip##_suspend_##inst)

#define ST77XX_DEVICE_DEFINE(_chip, inst, _pixel_format)					\
	static struct st77xx_data _chip##_data_##inst = {					\
		.pixel_size = DISPLAY_BITS_PER_PIXEL(_pixel_format) / BITS_PER_BYTE,		\
	};											\
												\
	PM_DEVICE_DT_INST_DEFINE(inst, st77xx_pm_action);					\
	DEVICE_DT_INST_DEFINE(inst, st77xx_init, PM_DEVICE_DT_INST_GET(inst),			\
			      &_chip##_data_##inst, &_chip##_config_##inst, POST_KERNEL,	\
			      CONFIG_DISPLAY_INIT_PRIORITY, &st77xx_api)

/* ST7735R and ST7735S */
#define ST7735R_INVERSION(inst)									\
	(DT_INST_PROP(inst, display_inversion) || DT_INST_PROP(inst, inversion_on))

#define ST7735R_RGB_IS_INVERTED(inst) (DT_INST_PROP(inst, rgb_is_inverted) != 0)

/* The reported format is the one MADCTL selects, or the other one for a
 * panel that shows RGB as BGR (rgb-is-inverted).
 */
#define ST7735R_PIXEL_FORMAT(inst)								\
	((ST77XX_BGR(inst, madctl) != ST7735R_RGB_IS_INVERTED(inst)) ?				\
	 PIXEL_FORMAT_RGB_565X : PIXEL_FORMAT_RGB_565)

#define ST7735R_INIT(inst)									\
	static const pixel_format_t st7735r_pixel_formats_##inst[] = {				\
		ST7735R_PIXEL_FORMAT(inst), 0,							\
	};											\
												\
	static const struct st77xx_cmd st7735r_init_##inst[] = {				\
		ST77XX_CMD_DELAY(MIPI_DCS_EXIT_SLEEP_MODE, ST77XX_SLEEP_OUT_DELAY_MS),		\
		ST77XX_CMD_PROP(ST7735R_CMD_FRMCTR1, 3, inst, frmctr1),				\
		ST77XX_CMD_PROP(ST7735R_CMD_FRMCTR2, 3, inst, frmctr2),				\
		ST77XX_CMD_PROP(ST7735R_CMD_FRMCTR3, 6, inst, frmctr3),				\
		ST77XX_CMD_DATA(ST7735R_CMD_INVCTR, DT_INST_PROP(inst, invctr)),		\
		ST77XX_CMD_PROP(ST7735R_CMD_PWCTR1, 3, inst, pwctr1),				\
		ST77XX_CMD_PROP(ST7735R_CMD_PWCTR2, 1, inst, pwctr2),				\
		ST77XX_CMD_PROP(ST7735R_CMD_PWCTR3, 2, inst, pwctr3),				\
		ST77XX_CMD_PROP(ST7735R_CMD_PWCTR4, 2, inst, pwctr4),				\
		ST77XX_CMD_PROP(ST7735R_CMD_PWCTR5, 2, inst, pwctr5),				\
		ST77XX_CMD_DATA(ST7735R_CMD_VMCTR1, DT_INST_PROP(inst, vmctr1)),		\
		ST77XX_CMD_INVERSION(ST7735R_INVERSION(inst)),					\
		ST77XX_CMD_DATA(MIPI_DCS_SET_ADDRESS_MODE, ST77XX_MADCTL(inst, madctl)),	\
		ST77XX_CMD_DATA(MIPI_DCS_SET_PIXEL_FORMAT, DT_INST_PROP(inst, colmod)),		\
		ST77XX_CMD_PROP(MIPI_DCS_SET_COLUMN_ADDRESS, 4, inst, caset),			\
		ST77XX_CMD_PROP(MIPI_DCS_SET_PAGE_ADDRESS, 4, inst, raset),			\
		ST77XX_CMD_PROP(ST7735R_CMD_GAMCTRP1, 16, inst, gamctrp1),			\
		ST77XX_CMD_PROP(ST7735R_CMD_GAMCTRN1, 16, inst, gamctrn1),			\
		ST77XX_CMD(MIPI_DCS_ENTER_NORMAL_MODE),						\
		ST77XX_CMD(MIPI_DCS_SET_DISPLAY_ON),						\
	};											\
												\
	static const struct st77xx_cmd st7735r_resume_##inst[] = {				\
		ST77XX_CMD_DELAY(MIPI_DCS_EXIT_SLEEP_MODE, ST77XX_SLEEP_OUT_DELAY_MS),		\
	};											\
												\
	static const struct st77xx_cmd st7735r_suspend_##inst[] = {				\
		ST77XX_CMD(MIPI_DCS_ENTER_SLEEP_MODE),						\
	};											\
												\
	static const struct st77xx_config st7735r_config_##inst = {				\
		ST77XX_CONFIG_PANEL(inst),							\
		.dbi_config = MIPI_DBI_CONFIG_DT_INST(inst,					\
						      SPI_OP_MODE_CONTROLLER |			\
						      ST77XX_SPI_WORD_SIZE(inst) |		\
						      SPI_HOLD_ON_CS | SPI_LOCK_ON, 0),		\
		.pixel_format = ST7735R_PIXEL_FORMAT(inst),					\
		.hold_cs = true,								\
		/* ST7735S requires repeating COLMOD for each transfer */			\
		.colmod_per_write = true,							\
		.colmod = DT_INST_PROP(inst, colmod),						\
		.reset = {									\
			.pulse_ms = 1U,								\
			.delay_ms = 120U,							\
			.soft_delay_ms = 120U,							\
		},										\
		ST77XX_CONFIG_TABLES(st7735r, inst),						\
	};											\
												\
	ST77XX_DEVICE_DEFINE(st7735r, inst, ST7735R_PIXEL_FORMAT(inst));

/* ST7789V */
#define ST7789V_INVERSION(inst)									\
	(DT_INST_PROP(inst, display_inversion) && !DT_INST_PROP(inst, inversion_off))

#define ST7789V_COLMOD(inst)									\
	((PIX_FMT_DT_INST(inst) == PIXEL_FORMAT_RGB_888) ?					\
	 MIPI_DCS_PIXEL_FORMAT_18BIT : MIPI_DCS_PIXEL_FORMAT_16BIT)

/* VRH and VDV are set only when both properties are given */
#define ST7789V_NO_VDV_VRH(inst)								\
	(!(DT_INST_NODE_HAS_PROP(inst, vrhs) && DT_INST_NODE_HAS_PROP(inst, vdvs)))

#define ST7789V_CMD_VDV_VRH(_cmd, inst, _value)							\
	{											\
		.cmd = (_cmd),									\
		.len = 1U,									\
		.skip = ST7789V_NO_VDV_VRH(inst),						\
		.data = (const uint8_t[]){_value},						\
	}

#define ST7789V_INIT(inst)									\
	static const pixel_format_t st7789v_pixel_formats_##inst[] = {				\
		PIX_FMT_DT_INST(inst), 0,							\
	};											\
												\
	static const struct st77xx_cmd st7789v_init_##inst[] = {				\
		ST77XX_CMD(MIPI_DCS_SET_DISPLAY_OFF),						\
		ST77XX_CMD_PROP_OPT(ST7789V_CMD_CMD2EN, 4, inst, cmd2en_param),			\
		ST77XX_CMD_PROP_OPT(ST7789V_CMD_PORCTRL, 5, inst, porch_param),			\
		ST77XX_CMD_DATA(ST7789V_CMD_DGMEN, ST7789V_DGMEN_DISABLED),			\
		ST77XX_CMD_DATA(ST7789V_CMD_FRCTRL2, ST7789V_FRCTRL2_DEFAULT),			\
		ST77XX_CMD_BYTE_OPT(ST7789V_CMD_GCTRL, inst, gctrl),				\
		ST77XX_CMD_BYTE_OPT(ST7789V_CMD_VCOMS, inst, vcom),				\
		ST7789V_CMD_VDV_VRH(ST7789V_CMD_VDVVRHEN, inst, ST7789V_VDVVRHEN_ENABLE),	\
		ST7789V_CMD_VDV_VRH(ST7789V_CMD_VRH, inst, DT_INST_PROP_OR(inst, vrhs, 0)),	\
		ST7789V_CMD_VDV_VRH(ST7789V_CMD_VDS, inst, DT_INST_PROP_OR(inst, vdvs, 0)),	\
		ST77XX_CMD_PROP_OPT(ST7789V_CMD_PWCTRL1, 2, inst, pwctrl1_param),		\
		ST77XX_CMD_DATA(MIPI_DCS_SET_ADDRESS_MODE, ST77XX_MADCTL(inst, mdac)),		\
		ST77XX_CMD_DATA(MIPI_DCS_SET_PIXEL_FORMAT, ST7789V_COLMOD(inst)),		\
		ST77XX_CMD_BYTE_OPT(ST7789V_CMD_LCMCTRL, inst, lcm),				\
		ST77XX_CMD_BYTE_OPT(MIPI_DCS_SET_GAMMA_CURVE, inst, gamma),			\
		ST77XX_CMD_INVERSION(ST7789V_INVERSION(inst)),					\
		ST77XX_CMD_PROP_OPT(ST7789V_CMD_PVGAMCTRL, 14, inst, pvgam_param),		\
		ST77XX_CMD_PROP_OPT(ST7789V_CMD_NVGAMCTRL, 14, inst, nvgam_param),		\
		ST77XX_CMD_PROP_OPT(ST7789V_CMD_RAMCTRL, 2, inst, ram_param),			\
		ST77XX_CMD_PROP_OPT(ST7789V_CMD_RGBCTRL, 3, inst, rgb_param),			\
		ST77XX_CMD_DELAY(MIPI_DCS_EXIT_SLEEP_MODE, ST77XX_SLEEP_OUT_DELAY_MS),		\
	};											\
												\
	static const struct st77xx_cmd st7789v_resume_##inst[] = {				\
		ST77XX_CMD_DELAY(MIPI_DCS_EXIT_SLEEP_MODE, ST77XX_SLEEP_OUT_DELAY_MS),		\
	};											\
												\
	static const struct st77xx_cmd st7789v_suspend_##inst[] = {				\
		ST77XX_CMD(MIPI_DCS_ENTER_SLEEP_MODE),						\
	};											\
												\
	static const struct st77xx_config st7789v_config_##inst = {				\
		ST77XX_CONFIG_PANEL(inst),							\
		.dbi_config = MIPI_DBI_CONFIG_DT_INST(inst,					\
						      ST77XX_SPI_WORD_SIZE(inst) |		\
						      SPI_OP_MODE_CONTROLLER, 0),		\
		.pixel_format = PIX_FMT_DT_INST(inst),						\
		.reset = {									\
			.ready_time_ms = DT_INST_PROP(inst, ready_time_ms),			\
			.pre_delay_ms = 1U,							\
			.pulse_ms = 6U,								\
			.delay_ms = 20U,							\
			.soft_delay_ms = 5U,							\
		},										\
		ST77XX_CONFIG_TABLES(st7789v, inst),						\
	};											\
												\
	ST77XX_DEVICE_DEFINE(st7789v, inst, PIX_FMT_DT_INST(inst));

/* ST7796S */
#define ST7796S_INVERSION(n) (DT_INST_PROP(n, display_inversion) || DT_INST_PROP(n, color_invert))

#define ST7796S_RGB_IS_INVERTED(n) (DT_INST_PROP(n, rgb_is_inverted) != 0)

/* The reported format is the one MADCTL selects, or the other one for a
 * panel that shows RGB as BGR (rgb-is-inverted).
 */
#define ST7796S_PIXEL_FORMAT(n)									\
	((ST77XX_BGR(n, madctl) != ST7796S_RGB_IS_INVERTED(n)) ?				\
	 PIXEL_FORMAT_RGB_565 : PIXEL_FORMAT_RGB_565X)

/* The scanline is set only when the property is not 0 */
#define ST7796S_CMD_TEAR_SCANLINE(n)								\
	{											\
		.cmd = MIPI_DCS_SET_TEAR_SCANLINE,						\
		.len = 2U,									\
		.skip = (DT_INST_PROP(n, tear_scanline) == 0),					\
		.data = (const uint8_t[]){							\
			(DT_INST_PROP(n, tear_scanline) >> 8) & 0xFFU,				\
			DT_INST_PROP(n, tear_scanline) & 0xFFU,					\
		},										\
	}

#define ST7796S_CMD_TEAR_ON									\
	{											\
		.cmd = MIPI_DCS_SET_TEAR_ON,							\
		.len = 1U,									\
		.te = true,									\
		.data = (const uint8_t[]){ST7796S_TE_VBLANK},					\
	}

#define ST7796S_INIT(n)										\
	static const pixel_format_t st7796s_pixel_formats_##n[] = {				\
		ST7796S_PIXEL_FORMAT(n), 0,							\
	};											\
												\
	static const struct st77xx_cmd st7796s_init_##n[] = {					\
		ST77XX_CMD_DATA(ST7796S_CMD_CSCON, ST7796S_UNLOCK_1),				\
		ST77XX_CMD_DATA(ST7796S_CMD_CSCON, ST7796S_UNLOCK_2),				\
		ST77XX_CMD_DATA(ST7796S_CMD_DIC, DT_INST_ENUM_IDX(n, invert_mode)),		\
		ST77XX_CMD_PROP(ST7796S_CMD_FRMCTR1, 2, n, frmctl1),				\
		ST77XX_CMD_PROP(ST7796S_CMD_FRMCTR2, 2, n, frmctl2),				\
		ST77XX_CMD_PROP(ST7796S_CMD_FRMCTR3, 2, n, frmctl3),				\
		ST77XX_CMD_PROP(ST7796S_CMD_BPC, 4, n, bpc),					\
		ST77XX_CMD_PROP(ST7796S_CMD_DFC, 4, n, dfc),					\
		ST77XX_CMD_PROP(ST7796S_CMD_PWR1, 2, n, pwr1),					\
		ST77XX_CMD_DATA(ST7796S_CMD_PWR2, DT_INST_PROP(n, pwr2)),			\
		ST77XX_CMD_DATA(ST7796S_CMD_PWR3, DT_INST_PROP(n, pwr3)),			\
		ST77XX_CMD_DATA(ST7796S_CMD_VCMPCTL, DT_INST_PROP(n, vcmpctl)),			\
		ST77XX_CMD_PROP(ST7796S_CMD_DOCA, 8, n, doca),					\
		ST77XX_CMD_PROP(ST7796S_CMD_PGC, 14, n, pgc),					\
		ST77XX_CMD_PROP(ST7796S_CMD_NGC, 14, n, ngc),					\
		ST7796S_CMD_TEAR_SCANLINE(n),							\
		ST7796S_CMD_TEAR_ON,								\
		ST77XX_CMD_DATA(ST7796S_CMD_CSCON, ST7796S_LOCK_1),				\
		ST77XX_CMD_DATA(ST7796S_CMD_CSCON, ST7796S_LOCK_2),				\
		ST77XX_CMD_INVERSION(ST7796S_INVERSION(n)),					\
		ST77XX_CMD_DATA(MIPI_DCS_SET_PIXEL_FORMAT, ST7796S_CONTROL_16BIT),		\
		ST77XX_CMD_DATA(MIPI_DCS_SET_ADDRESS_MODE, ST77XX_MADCTL(n, madctl)),		\
	};											\
												\
	static const struct st77xx_cmd st7796s_resume_##n[] = {					\
		ST77XX_CMD_DELAY(MIPI_DCS_EXIT_SLEEP_MODE, ST77XX_SLEEP_OUT_DELAY_MS),		\
		ST77XX_CMD(MIPI_DCS_SET_DISPLAY_ON),						\
	};											\
												\
	static const struct st77xx_cmd st7796s_suspend_##n[] = {				\
		ST77XX_CMD_DELAY(MIPI_DCS_SET_DISPLAY_OFF, 10),					\
		ST77XX_CMD_DELAY(MIPI_DCS_ENTER_SLEEP_MODE, 120),				\
	};											\
												\
	static const struct st77xx_config st7796s_config_##n = {				\
		ST77XX_CONFIG_PANEL(n),								\
		.dbi_config = {									\
			.config = MIPI_DBI_SPI_CONFIG_DT(DT_DRV_INST(n),			\
							 SPI_OP_MODE_CONTROLLER |		\
							 SPI_WORD_SET(8), 0),			\
			.mode = DT_INST_STRING_UPPER_TOKEN_OR(n, mipi_mode,			\
							      MIPI_DBI_MODE_SPI_4WIRE),		\
			.color_coding = DT_INST_STRING_UPPER_TOKEN_OR(n, color_coding,		\
								      MIPI_DBI_MODE_RGB565),	\
		},										\
		.pixel_format = ST7796S_PIXEL_FORMAT(n),					\
		.te_mode = MIPI_DBI_TE_MODE_DT_INST(n, te_mode),				\
		.te_delay = DT_INST_PROP(n, te_delay),						\
		.pm_init = true,								\
		.reset = {									\
			.pulse_ms = 100U,							\
			.delay_ms = 100U,							\
			.soft_delay_ms = 120U,							\
		},										\
		ST77XX_CONFIG_TABLES(st7796s, n),						\
	};											\
												\
	ST77XX_DEVICE_DEFINE(st7796s, n, ST7796S_PIXEL_FORMAT(n));

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT sitronix_st7735r
DT_INST_FOREACH_STATUS_OKAY(ST7735R_INIT)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT sitronix_st7789v
DT_INST_FOREACH_STATUS_OKAY(ST7789V_INIT)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT sitronix_st7796s
DT_INST_FOREACH_STATUS_OKAY(ST7796S_INIT)
