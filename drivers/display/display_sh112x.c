/*
 * Copyright (c) 2025-2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(sh112x, CONFIG_DISPLAY_LOG_LEVEL);

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/mipi_dbi.h>
#include <zephyr/kernel.h>

#define SH112X_CONTROL_ALL_BYTES_CMD	0x00U
#define SH112X_CONTROL_ALL_BYTES_DATA	0x40U

#define SH112X_SET_PHASE_LENGTH		0xD9U
#define SH112X_SET_OSC_FREQ		0xD5U
#define SH112X_SET_VCOMH		0xDBU
#define SH112X_SET_DCDC			0xADU
#define SH112X_SET_DISPLAY_OFFSET	0xD3U
#define SH112X_DISPLAY_ON		0xAFU
#define SH112X_DISPLAY_OFF		0xAEU
#define SH112X_SET_MULTIPLEX_RATIO	0xA8U
#define SH112X_SET_SEG_ORDER_10		0xA0U
#define SH112X_SET_SEG_ORDER_01		0xA1U
#define SH112X_SET_COM_ORDER_10		0xC0U
#define SH112X_SET_COM_ORDER_01		0xC8U
#define SH112X_SET_CONTRAST_CTRL	0x81U
#define SH112X_SET_VSEGM		0xDCU
#define SH112X_SET_DISPLAY_RAM		0xA4U
#define SH112X_SET_DISPLAY_ALL_ON	0xA5U
#define SH112X_SET_NORMAL_DISPLAY	0xA6U
#define SH112X_SET_REVERSE_DISPLAY	0xA7U
#define SH112X_SET_ROW_ADDR		0xB0U
#define SH1126_SET_DISPLAY_START_LINE	0x40U

#define SH112X_SET_COLUMN_ADDR_HIGH(n)   (0x10U + ((n) >> 4U))
#define SH112X_SET_COLUMN_ADDR_LOW(n)    (0x0U + ((n) & 0xfU))
/* SH1122 is one byte 0x40 | offset, SH1126 is 2 bytes 0x40, offset */
#define SH1122_SET_DISPLAY_START_LINE(n) (0x40U + ((n) & 0x3fU))
#define SH112X_SET_VSL(n)                (0x30U + ((n) & 0xfU))

#define SH112X_RESET_DELAY		10
#define SH112X_MAXIMUM_CMD_LENGTH	16
#define SH112X_PIXELS_PER_BYTE		2U

/* The RAM pointer only moves to the next row at the end of a RAM row */
#define SH1122_RAM_WIDTH		256U
#define SH1126_RAM_WIDTH		384U

#define SH112X_CONV_BUFFER_SIZE(line_width, lines)                                                 \
	(DIV_ROUND_UP(line_width, SH112X_PIXELS_PER_BYTE) * (lines))

typedef int (*sh112x_write_bus_cmd_fn)(const struct device *dev, const uint8_t cmd,
				       const uint8_t *data, size_t len);
typedef int (*sh112x_write_pixels_fn)(const struct device *dev, const uint8_t *buf,
				      const struct display_buffer_descriptor *desc);
typedef int (*sh112x_release_bus_fn)(const struct device *dev);

enum sh112x_variant {
	SH1122 = 1,
	SH1126 = 2,
};

struct sh112x_config {
	struct i2c_dt_spec i2c;
	sh112x_write_bus_cmd_fn write_cmd;
	sh112x_write_pixels_fn write_pixels;
	sh112x_release_bus_fn release_bus;
	const struct device *mipi_dev;
	const struct mipi_dbi_config dbi_config;
	enum sh112x_variant variant;
	uint16_t height;
	uint16_t width;
	uint16_t ram_width;
	uint8_t column_offset;
	uint8_t oscillator_freq;
	uint8_t start_line;
	uint8_t display_offset;
	uint8_t multiplex_ratio;
	uint8_t dc_dc;
	uint8_t remap_value;
	uint8_t phase_length;
	uint8_t precharge_voltage;
	uint8_t vcomh_voltage;
	uint8_t low_voltage;
	bool color_inversion;
	bool inv_seg;
	bool inv_com;
	uint8_t *conversion_buf;
	size_t conversion_buf_lines;
	bool line_padding;
};

struct sh112x_data {
	uint8_t contrast;
	uint8_t scan_mode;
};

static inline int sh112x_write_bus_cmd_mipi(const struct device *dev, const uint8_t cmd,
					    const uint8_t *data, size_t len)
{
	const struct sh112x_config *config = dev->config;
	int err;

	/* Values given after the memory register must be sent with pin D/C set to 0. */
	/* Data is sent as a command following the mipi_cbi api */
	err = mipi_dbi_command_write(config->mipi_dev, &config->dbi_config, cmd, NULL, 0);
	if (err) {
		return err;
	}
	for (size_t i = 0; i < len; i++) {
		err = mipi_dbi_command_write(config->mipi_dev, &config->dbi_config, data[i], NULL,
					     0);
		if (err) {
			return err;
		}
	}

	return 0;
}

static inline int sh112x_write_bus_cmd_i2c(const struct device *dev, const uint8_t cmd,
					   const uint8_t *data, size_t len)
{
	const struct sh112x_config *config = dev->config;
	static uint8_t buf[SH112X_MAXIMUM_CMD_LENGTH + 1U];

	if (len > SH112X_MAXIMUM_CMD_LENGTH - 1U) {
		return -EINVAL;
	}

	buf[0] = SH112X_CONTROL_ALL_BYTES_CMD;
	buf[1] = cmd;
	memcpy(&(buf[2]), data, len);

	return i2c_write_dt(&config->i2c, buf, len + 2U);
}

static inline int sh112x_set_hardware_config(const struct device *dev)
{
	const struct sh112x_config *config = dev->config;
	int err;

	if (config->variant == SH1126) {
		err = config->write_cmd(dev, SH1126_SET_DISPLAY_START_LINE, &config->start_line,
					1U);
		if (err < 0) {
			return err;
		}
	} else {
		err = config->write_cmd(dev, SH1122_SET_DISPLAY_START_LINE(config->start_line),
					NULL, 0);
		if (err < 0) {
			return err;
		}
	}

	err = config->write_cmd(dev, SH112X_SET_DISPLAY_OFFSET, &config->display_offset, 1U);
	if (err < 0) {
		return err;
	}

	err = config->write_cmd(dev, SH112X_SET_DISPLAY_RAM, NULL, 0);
	if (err < 0) {
		return err;
	}
	err = config->write_cmd(
		dev, config->inv_com ? SH112X_SET_COM_ORDER_01 : SH112X_SET_COM_ORDER_10, NULL, 0);
	if (err < 0) {
		return err;
	}
	err = config->write_cmd(
		dev, config->inv_seg ? SH112X_SET_SEG_ORDER_01 : SH112X_SET_SEG_ORDER_10, NULL, 0);
	if (err < 0) {
		return err;
	}
	err = config->write_cmd(dev, SH112X_SET_VSL(config->low_voltage), NULL, 0);
	if (err < 0) {
		return err;
	}
	err = config->write_cmd(dev, SH112X_SET_MULTIPLEX_RATIO, &config->multiplex_ratio, 1U);
	if (err < 0) {
		return err;
	}

	err = config->write_cmd(dev, SH112X_SET_PHASE_LENGTH, &config->phase_length, 1U);
	if (err < 0) {
		return err;
	}
	err = config->write_cmd(dev, SH112X_SET_OSC_FREQ, &config->oscillator_freq, 1U);
	if (err < 0) {
		return err;
	}
	err = config->write_cmd(dev, SH112X_SET_VSEGM, &config->precharge_voltage, 1U);
	if (err < 0) {
		return err;
	}
	err = config->write_cmd(dev, SH112X_SET_VCOMH, &config->vcomh_voltage, 1U);
	if (err < 0) {
		return err;
	}
	return config->write_cmd(dev, SH112X_SET_DCDC, &config->dc_dc, 1U);
}

static int sh112x_resume(const struct device *dev)
{
	const struct sh112x_config *config = dev->config;
	int err;

	err = config->write_cmd(dev, SH112X_DISPLAY_ON, NULL, 0);
	if (err < 0) {
		return err;
	}
	return config->release_bus(dev);
}

static int sh112x_suspend(const struct device *dev)
{
	const struct sh112x_config *config = dev->config;
	int err;

	err = config->write_cmd(dev, SH112X_DISPLAY_OFF, NULL, 0);
	if (err < 0) {
		return err;
	}
	return config->release_bus(dev);
}

#if DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(sinowealth_sh1122, mipi_dbi) \
	|| DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(sinowealth_sh1126, mipi_dbi)
static int sh112x_write_pixels_mipi(const struct device *dev, const uint8_t *buf,
				    const struct display_buffer_descriptor *desc)
{
	const struct sh112x_config *config = dev->config;
	struct display_buffer_descriptor mipi_desc = {0};

	mipi_desc.buf_size = desc->width * desc->height / SH112X_PIXELS_PER_BYTE;
	mipi_desc.pitch = desc->pitch;
	mipi_desc.width = desc->width;
	mipi_desc.height = desc->height;
	mipi_desc.frame_incomplete = desc->frame_incomplete;

	/* This is the wrong format, but it doesn't matter to almost all mipi drivers */
	return mipi_dbi_write_display(config->mipi_dev, &config->dbi_config, buf, &mipi_desc,
				      PIXEL_FORMAT_L_8);
}

static int sh112x_release_bus_mipi(const struct device *dev)
{
	const struct sh112x_config *config = dev->config;

	return mipi_dbi_release(config->mipi_dev, &config->dbi_config);
}
#endif

#if DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(sinowealth_sh1122, i2c) \
	|| DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(sinowealth_sh1126, i2c)
static int sh112x_write_pixels_i2c(const struct device *dev, const uint8_t *buf,
				   const struct display_buffer_descriptor *desc)
{
	const struct sh112x_config *config = dev->config;

	return i2c_burst_write_dt(&config->i2c, SH112X_CONTROL_ALL_BYTES_DATA, buf,
				  desc->width * desc->height / SH112X_PIXELS_PER_BYTE);
}

static int sh112x_release_bus_i2c(const struct device *dev)
{
	return 0;
}
#endif

static int sh112x_set_address(const struct device *dev, const uint16_t x, const uint16_t y)
{
	const struct sh112x_config *config = dev->config;
	const uint8_t column = config->column_offset + x / SH112X_PIXELS_PER_BYTE;
	const uint8_t args[] = {SH112X_SET_COLUMN_ADDR_LOW(column), SH112X_SET_ROW_ADDR, y};

	return config->write_cmd(dev, SH112X_SET_COLUMN_ADDR_HIGH(column), args, sizeof(args));
}

static int sh112x_write(const struct device *dev, const uint16_t x, const uint16_t y,
			const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct sh112x_config *config = dev->config;
	const size_t pixel_count = desc->width * desc->height;
	const size_t line_len = desc->width / SH112X_PIXELS_PER_BYTE;
	const size_t ram_line_len = config->ram_width / SH112X_PIXELS_PER_BYTE;
	/* Full panel lines can be sent back to back without setting the address again, if the
	 * RAM columns outside of the panel are padded to reach the start of the next line.
	 */
	const bool streaming = x == 0U && desc->width == config->width &&
			       (config->line_padding || line_len == ram_line_len);
	const size_t stride = streaming ? ram_line_len : line_len;
	const size_t max_lines = streaming ? config->conversion_buf_lines : 1U;
	const uint8_t *src = buf;
	struct display_buffer_descriptor chunk = *desc;
	int err;

	if (desc->pitch != desc->width) {
		LOG_ERR("Pitch is not width");
		return -EINVAL;
	}

	if (buf == NULL || pixel_count == 0U || desc->buf_size < pixel_count) {
		LOG_ERR("Display buffer is not available or too small");
		return -EINVAL;
	}

	if (x + desc->width > config->width || y + desc->height > config->height) {
		LOG_ERR("Write outside of the display");
		return -EINVAL;
	}

	if ((x & 1U) != 0U) {
		LOG_ERR("Unsupported origin");
		return -EINVAL;
	}

	if ((desc->width & 1U) != 0U) {
		LOG_ERR("Unsupported width");
		return -EINVAL;
	}

	chunk.width = stride * SH112X_PIXELS_PER_BYTE;
	chunk.pitch = chunk.width;

	LOG_DBG("x %u, y %u, pitch %u, width %u, height %u, pixel_count %zu", x, y, desc->pitch,
		desc->width, desc->height, pixel_count);

	for (size_t line = 0; line < desc->height; line += chunk.height) {
		chunk.height = MIN(max_lines, desc->height - line);
		chunk.frame_incomplete =
			desc->frame_incomplete || line + chunk.height < desc->height;

		if (line == 0U || !streaming) {
			err = sh112x_set_address(dev, x, y + line);
			if (err) {
				return err;
			}
		}

		/* Convert to pixelx+1 (3:0) and pixelx (7:4)
		 * SH112X is 2 pixels per byte. The padding is not visible and is left as is.
		 */
		for (size_t row = 0; row < chunk.height; row++) {
			uint8_t *dst = &config->conversion_buf[row * stride];

			for (size_t i = 0; i < line_len; i++) {
				dst[i] = (src[0] & 0xF0U) | (src[1] >> 4U);
				src += SH112X_PIXELS_PER_BYTE;
			}
		}

		err = config->write_pixels(dev, config->conversion_buf, &chunk);
		if (err) {
			return err;
		}
	}
	return config->release_bus(dev);
}

static int sh112x_set_contrast(const struct device *dev, const uint8_t contrast)
{
	const struct sh112x_config *config = dev->config;
	int err;

	err = config->write_cmd(dev, SH112X_SET_CONTRAST_CTRL, &contrast, 1U);
	if (err < 0) {
		return err;
	}
	return config->release_bus(dev);
}

static const pixel_format_t sh112x_supported_pixel_formats[] = {
	PIXEL_FORMAT_L_8,
	0,
};

static void sh112x_get_capabilities(const struct device *dev, struct display_capabilities *caps)
{
	const struct sh112x_config *config = dev->config;

	caps->x_resolution = config->width;
	caps->y_resolution = config->height;
	caps->supported_pixel_formats = sh112x_supported_pixel_formats;
	caps->current_pixel_format = PIXEL_FORMAT_L_8;
	caps->screen_info = 0;
}

static int sh112x_set_pixel_format(const struct device *dev, const pixel_format_t pf)
{
	if (pf == PIXEL_FORMAT_L_8) {
		return 0;
	}
	LOG_ERR("Unsupported pixel format");
	return -ENOTSUP;
}

static int sh112x_init_device(const struct device *dev)
{
	const struct sh112x_config *config = dev->config;
	int err;

	/* Turn display off */
	err = sh112x_suspend(dev);
	if (err < 0) {
		return err;
	}

	if (config->variant == SH1126) {
		err = sh112x_set_contrast(dev, CONFIG_SH1126_DEFAULT_CONTRAST);
		if (err < 0) {
			return err;
		}
	} else {
		err = sh112x_set_contrast(dev, CONFIG_SH1122_DEFAULT_CONTRAST);
		if (err < 0) {
			return err;
		}
	}

	err = sh112x_set_hardware_config(dev);
	if (err < 0) {
		return err;
	}

	err = config->write_cmd(dev,
				config->color_inversion ? SH112X_SET_REVERSE_DISPLAY
							: SH112X_SET_NORMAL_DISPLAY,
				NULL, 0);
	if (err < 0) {
		return err;
	}

	return sh112x_resume(dev);
}

#if DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(sinowealth_sh1122, mipi_dbi) \
	|| DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(sinowealth_sh1126, mipi_dbi)
static int sh112x_init(const struct device *dev)
{
	const struct sh112x_config *config = dev->config;
	int err;

	LOG_DBG("Initializing device");

	if (!device_is_ready(config->mipi_dev)) {
		LOG_ERR("MIPI Device not ready!");
		return -EINVAL;
	}

	err = mipi_dbi_reset(config->mipi_dev, SH112X_RESET_DELAY);
	if (err < 0) {
		LOG_ERR("Failed to reset device!");
		return err;
	}
	k_msleep(SH112X_RESET_DELAY);

	err = sh112x_init_device(dev);
	if (err < 0) {
		LOG_ERR("Failed to initialize device! %d", err);
		return err;
	}

	return 0;
}
#endif

#if DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(sinowealth_sh1122, i2c) \
	|| DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(sinowealth_sh1126, i2c)
static int sh112x_init_i2c(const struct device *dev)
{
	const struct sh112x_config *config = dev->config;
	int err;

	LOG_DBG("Initializing device");

	if (!i2c_is_ready_dt(&config->i2c)) {
		LOG_ERR("I2C Device not ready!");
		return -EINVAL;
	}

	err = sh112x_init_device(dev);
	if (err < 0) {
		LOG_ERR("Failed to initialize device! %d", err);
		return err;
	}

	return 0;
}
#endif

static DEVICE_API(display, sh112x_driver_api) = {
	.blanking_on = sh112x_suspend,
	.blanking_off = sh112x_resume,
	.write = sh112x_write,
	.set_contrast = sh112x_set_contrast,
	.get_capabilities = sh112x_get_capabilities,
	.set_pixel_format = sh112x_set_pixel_format,
};

#define SH112X_WORD_SIZE(inst)                                                                     \
	((DT_STRING_UPPER_TOKEN(inst, mipi_mode) == MIPI_DBI_MODE_SPI_4WIRE) ? SPI_WORD_SET(8)     \
									     : SPI_WORD_SET(9))

#define SH112X_DEFINE_I2C(node_id, in_variant)                                                     \
	BUILD_ASSERT(DT_PROP(node_id, column_offset) * SH112X_PIXELS_PER_BYTE +                    \
			DT_PROP(node_id, width) <= in_variant##_RAM_WIDTH,                         \
		     "width and column-offset exceed the display RAM");                            \
	static uint8_t conversion_buf##node_id[SH112X_CONV_BUFFER_SIZE(                            \
		DT_PROP(node_id, width), CONFIG_SH112X_I2C_CONV_BUFFER_LINES)];                    \
	static struct sh112x_data data##node_id;                                                   \
	static const struct sh112x_config config##node_id = {                                      \
		.i2c = I2C_DT_SPEC_GET(node_id),                                                   \
		.variant = in_variant,                                                             \
		.height = DT_PROP(node_id, height),                                                \
		.width = DT_PROP(node_id, width),                                                  \
		.ram_width = in_variant##_RAM_WIDTH,                                               \
		.column_offset = DT_PROP(node_id, column_offset),                                  \
		.oscillator_freq = DT_PROP(node_id, oscillator_freq),                              \
		.display_offset = DT_PROP(node_id, display_offset),                                \
		.start_line = DT_PROP(node_id, start_line),                                        \
		.multiplex_ratio = DT_PROP(node_id, multiplex_ratio),                              \
		.color_inversion = DT_PROP(node_id, inversion_on),                                 \
		.phase_length = DT_PROP(node_id, phase_length),                                    \
		.dc_dc = DT_PROP(node_id, dc_dc),                                                  \
		.precharge_voltage = DT_PROP(node_id, precharge_voltage),                          \
		.vcomh_voltage = DT_PROP(node_id, vcomh_voltage),                                  \
		.low_voltage = DT_PROP(node_id, low_voltage),                                      \
		.inv_seg = DT_PROP(node_id, inv_seg),                                              \
		.inv_com = DT_PROP(node_id, inv_com),                                              \
		.write_cmd = sh112x_write_bus_cmd_i2c,                                             \
		.write_pixels = sh112x_write_pixels_i2c,                                           \
		.release_bus = sh112x_release_bus_i2c,                                             \
		.conversion_buf = conversion_buf##node_id,                                         \
		.conversion_buf_lines = CONFIG_SH112X_I2C_CONV_BUFFER_LINES,                       \
		.line_padding = false,                                                             \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_DEFINE(node_id, sh112x_init_i2c, NULL, &data##node_id, &config##node_id,         \
			 POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY, &sh112x_driver_api);

#define SH112X_DEFINE_MIPI(node_id, in_variant)                                                    \
	BUILD_ASSERT(DT_PROP(node_id, column_offset) * SH112X_PIXELS_PER_BYTE +                    \
			DT_PROP(node_id, width) <= in_variant##_RAM_WIDTH,                         \
		     "width and column-offset exceed the display RAM");                            \
	static uint8_t conversion_buf##node_id[SH112X_CONV_BUFFER_SIZE(                            \
		in_variant##_RAM_WIDTH, CONFIG_SH112X_MIPI_CONV_BUFFER_LINES)];                    \
	static struct sh112x_data data##node_id;                                                   \
	static const struct sh112x_config config##node_id = {                                      \
		.mipi_dev = DEVICE_DT_GET(DT_PARENT(node_id)),                                     \
		.dbi_config = MIPI_DBI_CONFIG_DT(                                                  \
			node_id, SH112X_WORD_SIZE(node_id) | SPI_OP_MODE_CONTROLLER, 0),           \
		.variant = in_variant,                                                             \
		.height = DT_PROP(node_id, height),                                                \
		.width = DT_PROP(node_id, width),                                                  \
		.ram_width = in_variant##_RAM_WIDTH,                                               \
		.column_offset = DT_PROP(node_id, column_offset),                                  \
		.oscillator_freq = DT_PROP(node_id, oscillator_freq),                              \
		.display_offset = DT_PROP(node_id, display_offset),                                \
		.start_line = DT_PROP(node_id, start_line),                                        \
		.multiplex_ratio = DT_PROP(node_id, multiplex_ratio),                              \
		.color_inversion = DT_PROP(node_id, inversion_on),                                 \
		.phase_length = DT_PROP(node_id, phase_length),                                    \
		.dc_dc = DT_PROP(node_id, dc_dc),                                                  \
		.precharge_voltage = DT_PROP(node_id, precharge_voltage),                          \
		.vcomh_voltage = DT_PROP(node_id, vcomh_voltage),                                  \
		.low_voltage = DT_PROP(node_id, low_voltage),                                      \
		.inv_seg = DT_PROP(node_id, inv_seg),                                              \
		.inv_com = DT_PROP(node_id, inv_com),                                              \
		.write_cmd = sh112x_write_bus_cmd_mipi,                                            \
		.write_pixels = sh112x_write_pixels_mipi,                                          \
		.release_bus = sh112x_release_bus_mipi,                                            \
		.conversion_buf = conversion_buf##node_id,                                         \
		.conversion_buf_lines = CONFIG_SH112X_MIPI_CONV_BUFFER_LINES,                      \
		.line_padding = true,                                                              \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_DEFINE(node_id, sh112x_init, NULL, &data##node_id, &config##node_id,             \
			 POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY, &sh112x_driver_api);

#define SH112X_DEFINE(node_id, in_variant)                                                         \
	COND_CODE_1(DT_ON_BUS(node_id, i2c), \
	(SH112X_DEFINE_I2C(node_id, in_variant)), (SH112X_DEFINE_MIPI(node_id, in_variant)))

DT_FOREACH_STATUS_OKAY_VARGS(sinowealth_sh1122, SH112X_DEFINE, SH1122)
DT_FOREACH_STATUS_OKAY_VARGS(sinowealth_sh1126, SH112X_DEFINE, SH1126)
