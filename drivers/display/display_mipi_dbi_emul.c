/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_mipi_dbi_panel_emul

#include <string.h>

#include <zephyr/display/mipi_display.h>
#include <zephyr/drivers/display/mipi_dbi_emul.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#if defined(CONFIG_MIPI_DBI_EMUL_SDL)
#include <soc.h>
#endif

#include "display_mipi_dbi_emul_bottom.h"

LOG_MODULE_REGISTER(mipi_dbi_emul, CONFIG_DISPLAY_LOG_LEVEL);

/* Bytes of the longest parameter list that is emulated, the one of an address window */
#define MIPI_DBI_EMUL_PARAMS_MAX 4U

/* Bytes of the longest group of pixels a format sends */
#define MIPI_DBI_EMUL_GROUP_BYTES_MAX 3U

/* The low three bits of COLMOD are the pixel format of the DBI interface */
#define MIPI_DBI_EMUL_COLMOD_DBI(colmod) ((colmod) & BIT_MASK(3))

/* Entry of the pixel format table for MIPI_DCS_PIXEL_FORMAT_<bits> */
#define MIPI_DBI_EMUL_FORMAT(bits, group_bytes, group_pixels, decode_fn)                           \
	[MIPI_DBI_EMUL_COLMOD_DBI(MIPI_DCS_PIXEL_FORMAT_##bits)] = {                               \
		.bytes = (group_bytes),                                                            \
		.pixels = (group_pixels),                                                          \
		.decode = (decode_fn),                                                             \
	}

/* An opaque pixel of the screen */
#define MIPI_DBI_EMUL_PIXEL(red_value, green_value, blue_value)                                    \
	((struct mipi_dbi_emul_pixel){                                                             \
		.red = (red_value),                                                                \
		.green = (green_value),                                                            \
		.blue = (blue_value),                                                              \
		.alpha = UINT8_MAX,                                                                \
	})

/* A pixel format of the DBI interface: a group of bytes carries a group of pixels */
struct mipi_dbi_emul_format {
	uint8_t bytes;
	uint8_t pixels;
	/* Pixel at index in the group, as the controller received it */
	struct mipi_dbi_emul_pixel (*decode)(const struct device *dev, const uint8_t *bytes,
					     uint8_t index);
};

/* A pixel of the screen as it is shown, in the byte order the bottom takes */
struct mipi_dbi_emul_pixel {
	uint8_t blue;
	uint8_t green;
	uint8_t red;
	uint8_t alpha;
};

struct mipi_dbi_emul_config {
	/* SPI controller of the MIPI DBI host of the panel, and its D/C pin */
	const struct device *spi;
	struct gpio_dt_spec dc;
	const char *title;
	struct mipi_dbi_emul_pixel *screen;
	uint16_t screen_width;
	uint16_t screen_height;
	/* Size of the controller memory */
	uint16_t ram_width;
	uint16_t ram_height;
	/* First column and row of the controller memory wired to the screen */
	uint16_t x_gap;
	uint16_t y_gap;
	/* The screen shows the right colors with the BGR bit of MADCTL set */
	bool bgr_panel;
	/* The screen shows the right colors with the inversion on */
	bool inverted_panel;
	/* 16 bit pixels arrive least significant byte first */
	bool lsb_first;
};

struct mipi_dbi_emul_data {
	/* Window that shows the screen */
	struct mipi_dbi_emul_bottom bottom;
	struct spi_emul spi_emul;
	struct k_mutex lock;
	/* Command the data bytes belong to, and its parameters so far */
	uint8_t cmd;
	uint8_t params[MIPI_DBI_EMUL_PARAMS_MAX];
	uint8_t params_len;
	uint8_t madctl;
	const struct mipi_dbi_emul_format *format;
	bool inversion;
	bool display_on;
	bool sleeping;
	/* Address window and the position the next pixel is written to */
	uint16_t x_start;
	uint16_t x_end;
	uint16_t y_start;
	uint16_t y_end;
	uint16_t x;
	uint16_t y;
	/* Bytes of a group of pixels split over two transfers */
	uint8_t carry[MIPI_DBI_EMUL_GROUP_BYTES_MAX];
	uint8_t carry_len;
	/* Transfers fail, for tests */
	bool bus_error;
};

/* Widen a color of the given number of bits to eight bits */
static uint8_t mipi_dbi_emul_widen(uint8_t color, uint8_t bits)
{
	return color * UINT8_MAX / BIT_MASK(bits);
}

/* Two pixels a byte, in bits 5 to 3 and in bits 2 to 0, one bit a color */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb111(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	uint8_t rgb111 = (index == 0U) ? (bytes[0] >> 3) : bytes[0];

	ARG_UNUSED(dev);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(BIT(2), rgb111), 1U),
				   mipi_dbi_emul_widen(FIELD_GET(BIT(1), rgb111), 1U),
				   mipi_dbi_emul_widen(FIELD_GET(BIT(0), rgb111), 1U));
}

/* Three bits of red, three of green and two of blue */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb332(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(index);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 5), bytes[0]), 3U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(4, 2), bytes[0]), 3U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(1, 0), bytes[0]), 2U));
}

/* Two pixels in three bytes, four bits a color */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb444(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	/* The first pixel is the high 12 bits of the group, the second the low 12 bits */
	uint32_t group = sys_get_be24(bytes);
	uint16_t rgb444 = (index == 0U) ? (group >> 12) : (group & BIT_MASK(12));

	ARG_UNUSED(dev);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(GENMASK(11, 8), rgb444), 4U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 4), rgb444), 4U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(3, 0), rgb444), 4U));
}

/* Five bits of red, six of green and five of blue */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb565(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	uint16_t rgb565 = config->lsb_first ? sys_get_le16(bytes) : sys_get_be16(bytes);

	ARG_UNUSED(index);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(GENMASK(15, 11), rgb565), 5U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(10, 5), rgb565), 6U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(4, 0), rgb565), 5U));
}

/* One byte a color, with the color in its high six bits */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb666(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(index);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 2), bytes[0]), 6U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 2), bytes[1]), 6U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 2), bytes[2]), 6U));
}

/* One byte a color */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb888(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(index);

	return MIPI_DBI_EMUL_PIXEL(bytes[0], bytes[1], bytes[2]);
}

/* Pixel format COLMOD selects for the DBI interface, NULL if it is not one of MIPI DCS */
static const struct mipi_dbi_emul_format *mipi_dbi_emul_format_get(uint8_t colmod)
{
	static const struct mipi_dbi_emul_format formats[BIT(3)] = {
		MIPI_DBI_EMUL_FORMAT(3BIT, 1U, 2U, mipi_dbi_emul_from_rgb111),
		MIPI_DBI_EMUL_FORMAT(8BIT, 1U, 1U, mipi_dbi_emul_from_rgb332),
		MIPI_DBI_EMUL_FORMAT(12BIT, 3U, 2U, mipi_dbi_emul_from_rgb444),
		MIPI_DBI_EMUL_FORMAT(16BIT, 2U, 1U, mipi_dbi_emul_from_rgb565),
		MIPI_DBI_EMUL_FORMAT(18BIT, 3U, 1U, mipi_dbi_emul_from_rgb666),
		MIPI_DBI_EMUL_FORMAT(24BIT, 3U, 1U, mipi_dbi_emul_from_rgb888),
	};
	const struct mipi_dbi_emul_format *format = &formats[MIPI_DBI_EMUL_COLMOD_DBI(colmod)];

	return (format->decode != NULL) ? format : NULL;
}

static void mipi_dbi_emul_swap_red_blue(struct mipi_dbi_emul_pixel *pixel)
{
	uint8_t red = pixel->red;

	pixel->red = pixel->blue;
	pixel->blue = red;
}

static void mipi_dbi_emul_invert(struct mipi_dbi_emul_pixel *pixel)
{
	pixel->red = ~pixel->red;
	pixel->green = ~pixel->green;
	pixel->blue = ~pixel->blue;
}

static bool mipi_dbi_emul_bgr(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	const struct mipi_dbi_emul_data *data = dev->data;

	return ((data->madctl & MIPI_DCS_ADDRESS_MODE_BGR) != 0U) != config->bgr_panel;
}

static bool mipi_dbi_emul_inverted(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	const struct mipi_dbi_emul_data *data = dev->data;

	return data->inversion != config->inverted_panel;
}

/* The screen is lit with the display on and the controller out of sleep */
static bool mipi_dbi_emul_lit(const struct device *dev)
{
	const struct mipi_dbi_emul_data *data = dev->data;

	return data->display_on && !data->sleeping;
}

/* Show the screen in the window */
static void mipi_dbi_emul_show(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;

	if (!IS_ENABLED(CONFIG_MIPI_DBI_EMUL_SDL)) {
		return;
	}

	mipi_dbi_emul_update_bottom(&data->bottom, config->screen, config->screen_width);
	mipi_dbi_emul_show_bottom(&data->bottom, mipi_dbi_emul_lit(dev));
}

/* Redraw the whole screen after a change to the color order or to the inversion */
static void mipi_dbi_emul_recolor(const struct device *dev, bool swap_red_blue, bool invert)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	size_t count = (size_t)config->screen_width * config->screen_height;
	size_t i;

	if (!swap_red_blue && !invert) {
		return;
	}

	for (i = 0U; i < count; i++) {
		if (swap_red_blue) {
			mipi_dbi_emul_swap_red_blue(&config->screen[i]);
		}
		if (invert) {
			mipi_dbi_emul_invert(&config->screen[i]);
		}
	}

	mipi_dbi_emul_show(dev);
}

/* Color of the pixel at index in a group of bytes, as the screen shows it */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_color(const struct device *dev,
						      const uint8_t *bytes, uint8_t index)
{
	const struct mipi_dbi_emul_data *data = dev->data;
	struct mipi_dbi_emul_pixel pixel = data->format->decode(dev, bytes, index);

	if (mipi_dbi_emul_bgr(dev)) {
		mipi_dbi_emul_swap_red_blue(&pixel);
	}
	if (mipi_dbi_emul_inverted(dev)) {
		mipi_dbi_emul_invert(&pixel);
	}

	return pixel;
}

/* Move to the next position of the address window, row by row */
static void mipi_dbi_emul_advance(const struct device *dev)
{
	struct mipi_dbi_emul_data *data = dev->data;

	if (data->x < data->x_end) {
		data->x++;
		return;
	}

	data->x = data->x_start;
	if (data->y < data->y_end) {
		data->y++;
		return;
	}

	data->y = data->y_start;
}

/*
 * Write one pixel where the address window and MADCTL put it, then advance.
 * A pixel outside the screen is counted in missed.
 */
static void mipi_dbi_emul_put_pixel(const struct device *dev, struct mipi_dbi_emul_pixel pixel,
				    uint32_t *missed)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	int32_t column = data->x;
	int32_t row = data->y;
	int32_t screen_x;
	int32_t screen_y;
	bool on_screen;

	/* Column and row of the controller memory, as MADCTL maps the position */
	if ((data->madctl & MIPI_DCS_ADDRESS_MODE_SWAP_XY) != 0U) {
		column = data->y;
		row = data->x;
	}
	if ((data->madctl & MIPI_DCS_ADDRESS_MODE_MIRROR_X) != 0U) {
		column = (int32_t)config->ram_width - 1 - column;
	}
	if ((data->madctl & MIPI_DCS_ADDRESS_MODE_MIRROR_Y) != 0U) {
		row = (int32_t)config->ram_height - 1 - row;
	}

	mipi_dbi_emul_advance(dev);

	/* The same place on the screen, if the screen is wired to it */
	screen_x = column - config->x_gap;
	screen_y = row - config->y_gap;
	on_screen = IN_RANGE(screen_x, 0, config->screen_width - 1) &&
		    IN_RANGE(screen_y, 0, config->screen_height - 1);
	if (!on_screen) {
		(*missed)++;
		return;
	}

	config->screen[(size_t)screen_y * config->screen_width + screen_x] = pixel;
}

/* Take one byte, and write the pixels of its group once the group is complete */
static void mipi_dbi_emul_put_byte(const struct device *dev, uint8_t byte, uint32_t *missed)
{
	struct mipi_dbi_emul_data *data = dev->data;
	uint8_t i;

	data->carry[data->carry_len] = byte;
	data->carry_len++;
	if (data->carry_len < data->format->bytes) {
		return;
	}

	data->carry_len = 0U;
	for (i = 0U; i < data->format->pixels; i++) {
		mipi_dbi_emul_put_pixel(dev, mipi_dbi_emul_color(dev, data->carry, i), missed);
	}
}

static void mipi_dbi_emul_put_pixels(const struct device *dev, const uint8_t *buf, size_t len)
{
	uint32_t missed = 0U;
	size_t i;

	for (i = 0U; i < len; i++) {
		mipi_dbi_emul_put_byte(dev, buf[i], &missed);
	}

	if (missed > 0U) {
		LOG_WRN("%u pixels written outside the screen", missed);
	}
}

static void mipi_dbi_emul_set_state_after_reset(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	bool was_bgr = mipi_dbi_emul_bgr(dev);
	bool was_inverted = mipi_dbi_emul_inverted(dev);

	data->madctl = 0U;
	data->format = mipi_dbi_emul_format_get(MIPI_DCS_PIXEL_FORMAT_24BIT);
	data->inversion = false;
	data->display_on = false;
	data->sleeping = true;
	data->x_start = 0U;
	data->x_end = config->ram_width - 1U;
	data->y_start = 0U;
	data->y_end = config->ram_height - 1U;
	data->x = 0U;
	data->y = 0U;
	data->carry_len = 0U;
	data->cmd = MIPI_DCS_NOP;
	data->params_len = 0U;

	/* The memory keeps its content over a reset */
	mipi_dbi_emul_recolor(dev, was_bgr != mipi_dbi_emul_bgr(dev),
			      was_inverted != mipi_dbi_emul_inverted(dev));
	mipi_dbi_emul_show(dev);
}

static void mipi_dbi_emul_set_address_mode(const struct device *dev, uint8_t madctl)
{
	struct mipi_dbi_emul_data *data = dev->data;
	bool was_bgr = mipi_dbi_emul_bgr(dev);

	LOG_DBG("MADCTL 0x%02x", madctl);
	data->madctl = madctl;

	mipi_dbi_emul_recolor(dev, was_bgr != mipi_dbi_emul_bgr(dev), false);
}

static void mipi_dbi_emul_set_inversion(const struct device *dev, bool inversion)
{
	struct mipi_dbi_emul_data *data = dev->data;
	bool was_inverted = mipi_dbi_emul_inverted(dev);

	LOG_DBG("Inversion %s", inversion ? "on" : "off");
	data->inversion = inversion;

	mipi_dbi_emul_recolor(dev, false, was_inverted != mipi_dbi_emul_inverted(dev));
}

static void mipi_dbi_emul_set_pixel_format(const struct device *dev, uint8_t colmod)
{
	struct mipi_dbi_emul_data *data = dev->data;
	const struct mipi_dbi_emul_format *format = mipi_dbi_emul_format_get(colmod);

	if (format == NULL) {
		LOG_WRN("COLMOD 0x%02x is not emulated", colmod);
		return;
	}

	data->format = format;
	data->carry_len = 0U;
}

/* Bytes of parameters a command takes before it is carried out */
static uint8_t mipi_dbi_emul_params_needed(uint8_t cmd)
{
	switch (cmd) {
	case MIPI_DCS_SET_ADDRESS_MODE:
	case MIPI_DCS_SET_PIXEL_FORMAT:
		return 1U;
	case MIPI_DCS_SET_COLUMN_ADDRESS:
	case MIPI_DCS_SET_PAGE_ADDRESS:
		return 4U;
	default:
		return 0U;
	}
}

/* A command byte: carried out at once unless it takes parameters */
static void mipi_dbi_emul_command(const struct device *dev, uint8_t cmd)
{
	struct mipi_dbi_emul_data *data = dev->data;

	data->cmd = cmd;
	data->params_len = 0U;

	switch (cmd) {
	case MIPI_DCS_SOFT_RESET:
		mipi_dbi_emul_set_state_after_reset(dev);
		break;
	case MIPI_DCS_ENTER_SLEEP_MODE:
		data->sleeping = true;
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_EXIT_SLEEP_MODE:
		data->sleeping = false;
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_SET_DISPLAY_OFF:
		data->display_on = false;
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_SET_DISPLAY_ON:
		data->display_on = true;
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_EXIT_INVERT_MODE:
		mipi_dbi_emul_set_inversion(dev, false);
		break;
	case MIPI_DCS_ENTER_INVERT_MODE:
		mipi_dbi_emul_set_inversion(dev, true);
		break;
	case MIPI_DCS_WRITE_MEMORY_START:
		data->x = data->x_start;
		data->y = data->y_start;
		data->carry_len = 0U;
		break;
	default:
		break;
	}
}

/* The parameters of the command are complete */
static void mipi_dbi_emul_command_params(const struct device *dev)
{
	struct mipi_dbi_emul_data *data = dev->data;

	switch (data->cmd) {
	case MIPI_DCS_SET_ADDRESS_MODE:
		mipi_dbi_emul_set_address_mode(dev, data->params[0]);
		break;
	case MIPI_DCS_SET_PIXEL_FORMAT:
		mipi_dbi_emul_set_pixel_format(dev, data->params[0]);
		break;
	case MIPI_DCS_SET_COLUMN_ADDRESS:
		data->x_start = sys_get_be16(&data->params[0]);
		data->x_end = sys_get_be16(&data->params[2]);
		break;
	case MIPI_DCS_SET_PAGE_ADDRESS:
		data->y_start = sys_get_be16(&data->params[0]);
		data->y_end = sys_get_be16(&data->params[2]);
		break;
	default:
		break;
	}
}

/* Data bytes: pixels after a memory write, parameters of the command otherwise */
static void mipi_dbi_emul_data_bytes(const struct device *dev, const uint8_t *buf, size_t len)
{
	struct mipi_dbi_emul_data *data = dev->data;
	uint8_t needed = mipi_dbi_emul_params_needed(data->cmd);
	size_t i;

	if ((data->cmd == MIPI_DCS_WRITE_MEMORY_START) ||
	    (data->cmd == MIPI_DCS_WRITE_MEMORY_CONTINUE)) {
		mipi_dbi_emul_put_pixels(dev, buf, len);
		mipi_dbi_emul_show(dev);
		return;
	}

	/* Commands outside the MIPI DCS command set are taken and ignored */
	for (i = 0U; (i < len) && (data->params_len < needed); i++) {
		data->params[data->params_len] = buf[i];
		data->params_len++;
		if (data->params_len == needed) {
			mipi_dbi_emul_command_params(dev);
		}
	}
}

static int mipi_dbi_emul_io(const struct emul *target, const struct spi_config *spi_config,
			    const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	const struct device *dev = target->dev;
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	bool dc_active_low = (config->dc.dt_flags & GPIO_ACTIVE_LOW) != 0U;
	const struct spi_buf *buf;
	const uint8_t *bytes;
	bool is_data;
	int dc_level;
	size_t i;
	size_t j;

	/* Only the 4 wire mode with 8 bit words is emulated */
	if (SPI_WORD_SIZE_GET(spi_config->operation) != BITS_PER_BYTE) {
		return -ENOTSUP;
	}

	dc_level = gpio_emul_output_get(config->dc.port, config->dc.pin);
	if (dc_level < 0) {
		return dc_level;
	}
	is_data = (dc_level != 0) != dc_active_low;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	if (data->bus_error) {
		(void)k_mutex_unlock(&data->lock);
		return -EIO;
	}

	for (i = 0U; (tx_bufs != NULL) && (i < tx_bufs->count); i++) {
		buf = &tx_bufs->buffers[i];
		bytes = buf->buf;
		if (bytes == NULL) {
			continue;
		}
		if (is_data) {
			mipi_dbi_emul_data_bytes(dev, bytes, buf->len);
			continue;
		}
		for (j = 0U; j < buf->len; j++) {
			mipi_dbi_emul_command(dev, bytes[j]);
		}
	}
	(void)k_mutex_unlock(&data->lock);

	/* Nothing can be read back from the panel */
	for (i = 0U; (rx_bufs != NULL) && (i < rx_bufs->count); i++) {
		buf = &rx_bufs->buffers[i];
		if (buf->buf != NULL) {
			memset(buf->buf, 0, buf->len);
		}
	}

	return 0;
}

static const struct spi_emul_api mipi_dbi_emul_spi_api = {
	.io = mipi_dbi_emul_io,
};

int mipi_dbi_emul_get_pixel(const struct device *dev, uint16_t x, uint16_t y,
			    struct mipi_dbi_emul_color *color)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	const struct mipi_dbi_emul_pixel *pixel;

	if ((x >= config->screen_width) || (y >= config->screen_height)) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	pixel = &config->screen[(size_t)y * config->screen_width + x];
	color->red = pixel->red;
	color->green = pixel->green;
	color->blue = pixel->blue;
	(void)k_mutex_unlock(&data->lock);

	return 0;
}

bool mipi_dbi_emul_is_lit(const struct device *dev)
{
	struct mipi_dbi_emul_data *data = dev->data;
	bool lit;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	lit = mipi_dbi_emul_lit(dev);
	(void)k_mutex_unlock(&data->lock);

	return lit;
}

void mipi_dbi_emul_set_bus_error(const struct device *dev, bool fail)
{
	struct mipi_dbi_emul_data *data = dev->data;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	data->bus_error = fail;
	(void)k_mutex_unlock(&data->lock);
}

/* The emulator is not on a bus that would call this */
static int mipi_dbi_emul_init_emul(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

/* Put the emulated panel in the place of the panel, at its chip select */
static int mipi_dbi_emul_start(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	size_t count = (size_t)config->screen_width * config->screen_height;
	size_t i;
	int ret;

	if (!device_is_ready(config->spi)) {
		LOG_ERR_DEVICE_NOT_READY(config->spi);
		return -ENODEV;
	}

	k_mutex_init(&data->lock);

	if (IS_ENABLED(CONFIG_MIPI_DBI_EMUL_SDL)) {
		ret = mipi_dbi_emul_init_bottom(&data->bottom, config->title, dev,
						config->screen_width, config->screen_height,
						CONFIG_MIPI_DBI_EMUL_ZOOM_PCT);
		if (ret < 0) {
			LOG_ERR("Could not open a window for the screen");
			return -EIO;
		}
	}

	for (i = 0U; i < count; i++) {
		config->screen[i] = MIPI_DBI_EMUL_PIXEL(0U, 0U, 0U);
	}
	mipi_dbi_emul_set_state_after_reset(dev);

	return spi_emul_register(config->spi, &data->spi_emul);
}

/*
 * The device depends on the panel in the devicetree, so it comes after every
 * panel driver. The emulated panel itself is there earlier, see below.
 */
#define MIPI_DBI_EMUL_DEVICE_INIT_PRIORITY 99

#define MIPI_DBI_EMUL_PANEL(n) DT_INST_PHANDLE(n, panel)
#define MIPI_DBI_EMUL_HOST(n)  DT_PARENT(MIPI_DBI_EMUL_PANEL(n))

#define MIPI_DBI_EMUL_WIDTH(n)  DT_PROP(MIPI_DBI_EMUL_PANEL(n), width)
#define MIPI_DBI_EMUL_HEIGHT(n) DT_PROP(MIPI_DBI_EMUL_PANEL(n), height)

#define MIPI_DBI_EMUL_RAM_WIDTH(n)  DT_INST_PROP_OR(n, ram_width, MIPI_DBI_EMUL_WIDTH(n))
#define MIPI_DBI_EMUL_RAM_HEIGHT(n) DT_INST_PROP_OR(n, ram_height, MIPI_DBI_EMUL_HEIGHT(n))

#if defined(CONFIG_MIPI_DBI_EMUL_SDL)
#define MIPI_DBI_EMUL_CLEANUP(n)                                                                   \
	static void mipi_dbi_emul_cleanup_##n(void)                                                \
	{                                                                                          \
		mipi_dbi_emul_cleanup_bottom(&mipi_dbi_emul_data_##n.bottom);                      \
	}                                                                                          \
                                                                                                   \
	NATIVE_TASK(mipi_dbi_emul_cleanup_##n, ON_EXIT, 1);
#else
#define MIPI_DBI_EMUL_CLEANUP(n)
#endif

#define MIPI_DBI_EMUL_INIT(n)                                                                      \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(MIPI_DBI_EMUL_HOST(n), zephyr_mipi_dbi_spi),               \
		     "The panel has to be on a zephyr,mipi-dbi-spi host");                         \
                                                                                                   \
	static struct mipi_dbi_emul_pixel                                                          \
		mipi_dbi_emul_screen_##n[MIPI_DBI_EMUL_WIDTH(n) * MIPI_DBI_EMUL_HEIGHT(n)];        \
                                                                                                   \
	static const struct mipi_dbi_emul_config mipi_dbi_emul_config_##n = {                      \
		.spi = DEVICE_DT_GET(DT_PHANDLE(MIPI_DBI_EMUL_HOST(n), spi_dev)),                  \
		.dc = GPIO_DT_SPEC_GET(MIPI_DBI_EMUL_HOST(n), dc_gpios),                           \
		.title = DT_INST_PROP_OR(n, title, "Zephyr MIPI DBI Panel"),                       \
		.screen = mipi_dbi_emul_screen_##n,                                                \
		.screen_width = MIPI_DBI_EMUL_WIDTH(n),                                            \
		.screen_height = MIPI_DBI_EMUL_HEIGHT(n),                                          \
		.ram_width = MIPI_DBI_EMUL_RAM_WIDTH(n),                                           \
		.ram_height = MIPI_DBI_EMUL_RAM_HEIGHT(n),                                         \
		.x_gap = DT_INST_PROP(n, x_gap),                                                   \
		.y_gap = DT_INST_PROP(n, y_gap),                                                   \
		.bgr_panel = DT_INST_PROP(n, bgr_panel),                                           \
		.inverted_panel = DT_INST_PROP(n, inverted_panel),                                 \
		.lsb_first = DT_INST_PROP(n, lsb_first),                                           \
	};                                                                                         \
                                                                                                   \
	EMUL_DT_INST_DEFINE(n, mipi_dbi_emul_init_emul, NULL, NULL, NULL, NULL);                   \
                                                                                                   \
	static struct mipi_dbi_emul_data mipi_dbi_emul_data_##n = {                                \
		.spi_emul =                                                                        \
			{                                                                          \
				.api = &mipi_dbi_emul_spi_api,                                     \
				.target = EMUL_DT_GET(DT_DRV_INST(n)),                             \
				.chipsel = DT_REG_ADDR(MIPI_DBI_EMUL_PANEL(n)),                    \
			},                                                                         \
	};                                                                                         \
                                                                                                   \
	MIPI_DBI_EMUL_CLEANUP(n)                                                                   \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, &mipi_dbi_emul_data_##n, &mipi_dbi_emul_config_##n,   \
			      POST_KERNEL, MIPI_DBI_EMUL_DEVICE_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(MIPI_DBI_EMUL_INIT)

#define MIPI_DBI_EMUL_DEVICE(n) DEVICE_DT_INST_GET(n),

static int mipi_dbi_emul_start_all(void)
{
	static const struct device *const devs[] = {
		DT_INST_FOREACH_STATUS_OKAY(MIPI_DBI_EMUL_DEVICE)};
	int ret;

	ARRAY_FOR_EACH(devs, i) {
		ret = mipi_dbi_emul_start(devs[i]);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/*
 * The emulated panels are there once the SPI controller is, and before the
 * panel drivers start.
 */
BUILD_ASSERT(CONFIG_SPI_INIT_PRIORITY < CONFIG_MIPI_DBI_INIT_PRIORITY);
BUILD_ASSERT(CONFIG_MIPI_DBI_INIT_PRIORITY < CONFIG_DISPLAY_INIT_PRIORITY);
SYS_INIT(mipi_dbi_emul_start_all, POST_KERNEL, CONFIG_MIPI_DBI_INIT_PRIORITY);
