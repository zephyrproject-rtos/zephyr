/*
 * Copyright 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_generic_thermal_printer_auxdisplay

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/auxdisplay.h>
#include <zephyr/drivers/auxdisplay/generic_thermal_printer.h>
#include <zephyr/drivers/mfd/generic_thermal_printer.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/bit_rev.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(auxdisplay_generic_thermal_printer, CONFIG_AUXDISPLAY_LOG_LEVEL);

#define AUXDISPLAY_GENERIC_THERMAL_PRINTER_BUFFER_SIZE			16

#define AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_WIDTH_MASK	0x70U
#define AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_WIDTH_POS	4U
#define AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_HEIGHT_MASK	0x07U

#define AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_MIN		1
#define AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_MAX		8

struct auxdisplay_generic_thermal_printer_config {
	const struct device *mfd;
	const uint32_t dots_per_line;
	const uint32_t dots_per_mm;
	const uint8_t *disable_kanji_mode_cmd;
	const size_t disable_kanji_mode_cmd_len;
	const uint8_t *set_normal_font_cmd;
	const size_t set_normal_font_cmd_len;
	const uint8_t *set_small_font_cmd;
	const size_t set_small_font_cmd_len;
	const uint8_t *flush_feed_cmd;
	const size_t flush_feed_cmd_len;
	const size_t flush_feed_cmd_replace;
	const uint8_t *move_column_cmd;
	const size_t move_column_cmd_len;
	const size_t move_column_cmd_replace;
	const uint32_t small_font_width;
	const uint32_t small_font_height;
	const uint32_t small_font_spacing;
	const uint32_t normal_font_width;
	const uint32_t normal_font_height;
	const uint32_t custom_character_count;
	const uint32_t custom_character_start_id;
	const uint8_t *custom_character_cmd;
	const size_t custom_character_cmd_len;
	const uint8_t *enable_custom_character_cmd;
	const size_t enable_custom_character_cmd_len;
	const size_t enable_custom_character_cmd_replace;
	const uint8_t *clear_custom_character_cmd;
	const size_t clear_custom_character_cmd_len;
	const size_t clear_custom_character_cmd_replace;
	const uint8_t *character_spacing_cmd;
	const size_t character_spacing_cmd_len;
	const size_t character_spacing_cmd_replace;
	const uint8_t *row_spacing_cmd;
	const size_t row_spacing_cmd_len;
	const size_t row_spacing_cmd_replace;
	const uint8_t *set_bold_cmd;
	const size_t set_bold_cmd_len;
	const size_t set_bold_cmd_replace;
	const uint8_t *set_underline_cmd;
	const size_t set_underline_cmd_len;
	const size_t set_underline_cmd_replace;
	const uint8_t *set_alignment_cmd;
	const size_t set_alignment_cmd_len;
	const size_t set_alignment_cmd_replace;
	const uint8_t *set_character_scale_cmd;
	const size_t set_character_scale_cmd_len;
	const size_t set_character_scale_cmd_replace;
	const uint8_t *set_color_invert_cmd;
	const size_t set_color_invert_cmd_len;
	const size_t set_color_invert_cmd_replace;
	const uint8_t *character_image_cmd;
	const size_t character_image_cmd_len;
	const size_t character_image_cmd_replace_density;
	const size_t character_image_cmd_replace_width;
};

struct auxdisplay_generic_thermal_printer_data {
	bool kanji_mode;
	enum auxdisplay_generic_thermal_printer_font font;
	uint32_t character_spacing;
	uint32_t row_spacing;
	bool bold;
	bool underline;
	enum auxdisplay_generic_thermal_printer_alignment alignment;
	uint32_t character_scale_width;
	uint32_t character_scale_height;
	bool color_invert;
	uint8_t *custom_characters;
};

static int auxdisplay_generic_thermal_printer_clear(const struct device *dev)
{
	ARG_UNUSED(dev);

	return -ENOTSUP;
}

static int auxdisplay_generic_thermal_printer_capabilities_get(const struct device *dev,
						struct auxdisplay_capabilities *capabilities)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;
	struct auxdisplay_generic_thermal_printer_data *data = dev->data;

	memset(capabilities, 0, sizeof(struct auxdisplay_capabilities));

	capabilities->rows = UINT16_MAX;
	capabilities->custom_characters = config->custom_character_count;
	if (data->font == GTP_FONT_B) {
		capabilities->custom_character_width = config->small_font_width;
		capabilities->custom_character_height = config->small_font_height;
		capabilities->columns = config->dots_per_line /
			(config->small_font_spacing + config->small_font_width);
	} else {
		capabilities->custom_character_width = config->normal_font_width;
		capabilities->custom_character_height = config->normal_font_height;
		capabilities->columns = config->dots_per_line / config->normal_font_width;
	}

	capabilities->columns /= data->character_scale_width;

	return 0;
}

static int auxdisplay_generic_thermal_printer_write(const struct device *dev,
						    const uint8_t *data, uint16_t len)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;

	return mfd_generic_thermal_printer_queue(config->mfd, data, len, false);
}

static int auxdisplay_generic_thermal_printer_cursor_position_set(const struct device *dev,
								  enum auxdisplay_position type,
								  int16_t x, int16_t y)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;
	uint8_t buf[AUXDISPLAY_GENERIC_THERMAL_PRINTER_BUFFER_SIZE];
	int ret;

	if (type != AUXDISPLAY_POSITION_RELATIVE) {
		return -ENOTSUP;
	}

	if (y < 0 || x < 0 || y > 0xff || x > 0xff) {
		return -EINVAL;
	}

	if (y != 0U) {
		memcpy(buf, config->flush_feed_cmd, config->flush_feed_cmd_len);
		buf[config->flush_feed_cmd_replace] = (uint8_t)y;
		ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
							config->flush_feed_cmd_len, false);
		if (ret != 0) {
			return ret;
		}
	}

	if (x != 0U) {
		memcpy(buf, config->move_column_cmd, config->move_column_cmd_len);
		buf[config->move_column_cmd_replace] = (uint8_t)x;
		ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
							config->move_column_cmd_len, true);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

/* API documentation isn't very detailed and there are no examples.
 * This expects a table where the first byte is x 0, y 0, the top left of the character,
 * and mapped t[x + y * width], and the last byte is the bottom right of the character.
 * On the printer this was written with, only 12x24 (Font A) supported custom characters.
 * Here is the zephyr logo for example:
 * Character 1:
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0xff, 0xff,
 * 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xff,
 * 0x00, 0xff, 0xff, 0x00, 0x00, 0xff, 0xff, 0xff, 0x00, 0xff, 0x00, 0xff,
 * 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff,
 * 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0x00, 0x00, 0xff, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * Character 2:
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
 * 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00,
 * 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00,
 * 0x00, 0x00, 0xff, 0x00, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0xff, 0x00,
 * 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00,
 * 0x00, 0xff, 0x00, 0x00, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00,
 * 0x00, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0x00, 0x00, 0xff, 0x00,
 * 0x00, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0x00, 0xff, 0x00,
 * 0xff, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
 * 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
 * 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0xff, 0xff,
 * 0x00, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff,
 * 0x00, 0xff, 0xff, 0xff, 0x00, 0x00, 0xff, 0x00, 0x00, 0xff, 0xff, 0x00,
 * 0x00, 0xff, 0x00, 0xff, 0x00, 0x00, 0xff, 0x00, 0x00, 0xff, 0x00, 0xff,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 *
 *
 */
static int auxdisplay_generic_thermal_printer_custom_character_set(const struct device *dev,
	struct auxdisplay_character *character)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;
	struct auxdisplay_generic_thermal_printer_data *data = dev->data;
	const size_t width = data->font == GTP_FONT_B ?
		config->small_font_width : config->normal_font_width;
	const size_t height = data->font == GTP_FONT_B ?
		config->small_font_height : config->normal_font_height;
	const size_t size = width * height / 8U + 1U;
	const size_t id_start = config->custom_character_start_id;
	const size_t id_end = config->custom_character_start_id + config->custom_character_count;
	const size_t character_code = character->index + config->custom_character_start_id;
	uint8_t *ch_buf;
	uint8_t buf[AUXDISPLAY_GENERIC_THERMAL_PRINTER_BUFFER_SIZE];
	int ret;

	if (character_code < id_start || character_code >= id_end) {
		return -EINVAL;
	}

	character->character_code = character_code;

	memcpy(data->custom_characters, config->custom_character_cmd,
	       config->custom_character_cmd_len);
	data->custom_characters[config->custom_character_cmd_len] = data->font;
	data->custom_characters[config->custom_character_cmd_len + 1U] = id_start;
	data->custom_characters[config->custom_character_cmd_len + 2U] = id_end - 1U;
	ch_buf = &data->custom_characters[config->custom_character_cmd_len + 3U];

	for (size_t i = 0U; i < config->custom_character_count; i++) {
		ch_buf[i * size] = width;
	}

	ch_buf = &ch_buf[size * character->index + 1U];

	for (size_t y = 0U; y < height; y += 8U) {
		for (size_t x = 0U; x < width; x++) {
			ch_buf[x + (y / 8U) * width] =
				(character->data[x + (y * width)] > 128U ? 0x80U : 0U) |
				(character->data[x + ((y + 1U) * width)] > 128U ? 0x40U : 0U) |
				(character->data[x + ((y + 2U) * width)] > 128U ? 0x20U : 0U) |
				(character->data[x + ((y + 3U) * width)] > 128U ? 0x10U : 0U) |
				(character->data[x + ((y + 4U) * width)] > 128U ? 0x8U : 0U) |
				(character->data[x + ((y + 5U) * width)] > 128U ? 0x4U : 0U) |
				(character->data[x + ((y + 6U) * width)] > 128U ? 0x2U : 0U) |
				(character->data[x + ((y + 7U) * width)] > 128U ? 0x1U : 0U);
		}
	}

	/* Clear character ID in case it was used before */
	memcpy(buf, config->clear_custom_character_cmd, config->clear_custom_character_cmd_len);
	buf[config->clear_custom_character_cmd_replace] = character_code;
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
						config->clear_custom_character_cmd_len, true);
	if (ret != 0) {
		return ret;
	}

	ret = mfd_generic_thermal_printer_queue(config->mfd, data->custom_characters,
		config->custom_character_cmd_len + size * config->custom_character_count + 3U,
		true);
	if (ret != 0) {
		return ret;
	}

	memcpy(buf, config->enable_custom_character_cmd, config->enable_custom_character_cmd_len);
	buf[config->enable_custom_character_cmd_replace] = 1U;
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
						config->enable_custom_character_cmd_len, true);
	return ret;
}

static int auxdisplay_generic_thermal_printer_configure(const struct device *dev)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;
	struct auxdisplay_generic_thermal_printer_data *data = dev->data;
	uint8_t buf[AUXDISPLAY_GENERIC_THERMAL_PRINTER_BUFFER_SIZE];
	int ret;

	if (data->font == GTP_FONT_B) {
		ret = mfd_generic_thermal_printer_queue(config->mfd, config->set_small_font_cmd,
							config->set_small_font_cmd_len, true);
	} else {
		ret = mfd_generic_thermal_printer_queue(config->mfd, config->set_normal_font_cmd,
							config->set_normal_font_cmd_len, true);
	}
	if (ret != 0) {
		return ret;
	}

	memcpy(buf, config->character_spacing_cmd, config->character_spacing_cmd_len);
	buf[config->character_spacing_cmd_replace] = data->character_spacing;
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
						config->character_spacing_cmd_len, true);
	if (ret != 0) {
		return ret;
	}

	memcpy(buf, config->row_spacing_cmd, config->row_spacing_cmd_len);
	buf[config->row_spacing_cmd_replace] = data->row_spacing;
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
						config->row_spacing_cmd_len, true);
	if (ret != 0) {
		return ret;
	}

	memcpy(buf, config->set_bold_cmd, config->set_bold_cmd_len);
	buf[config->set_bold_cmd_replace] = data->bold ? 1U : 0U;
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf, config->set_bold_cmd_len, true);
	if (ret != 0) {
		return ret;
	}

	memcpy(buf, config->set_underline_cmd, config->set_underline_cmd_len);
	buf[config->set_underline_cmd_replace] = data->underline ? 1U : 0U;
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
						config->set_underline_cmd_len, true);
	if (ret != 0) {
		return ret;
	}

	memcpy(buf, config->set_alignment_cmd, config->set_alignment_cmd_len);
	buf[config->set_alignment_cmd_replace] = data->alignment;
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
						config->set_alignment_cmd_len, true);
	if (ret != 0) {
		return ret;
	}

	memcpy(buf, config->set_character_scale_cmd, config->set_character_scale_cmd_len);
	buf[config->set_character_scale_cmd_replace] = ((data->character_scale_height - 1U) &
		AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_HEIGHT_MASK) |
		(((data->character_scale_width - 1U) <<
		  AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_WIDTH_POS) &
		 AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_WIDTH_MASK);
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
						config->set_character_scale_cmd_len, true);
	if (ret != 0) {
		return ret;
	}

	memcpy(buf, config->set_color_invert_cmd, config->set_color_invert_cmd_len);
	buf[config->set_color_invert_cmd_replace] = data->color_invert ? 1U : 0U;
	ret = mfd_generic_thermal_printer_queue(config->mfd, buf,
						config->set_color_invert_cmd_len, true);

	return ret;
}

static int auxdisplay_generic_thermal_printer_custom_command(const struct device *dev,
							     struct auxdisplay_custom_data *command)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;
	struct auxdisplay_generic_thermal_printer_data *data = dev->data;
	enum auxdisplay_custom_commands_generic_thermal_printer cmd;

	if (command->len < 1U) {
		return -EINVAL;
	}

	cmd = (enum auxdisplay_custom_commands_generic_thermal_printer)command->data[0];

	switch (cmd) {
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_FONT:
		if (command->len != 2U) {
			return -EINVAL;
		}
		if (command->data[1] != GTP_FONT_A && command->data[1] != GTP_FONT_B) {
			return -EINVAL;
		}
		data->font = command->data[1];
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SPACING:
		if (command->len != 2U) {
			return -EINVAL;
		}
		data->character_spacing = command->data[1];
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_ROW_SPACING:
		if (command->len != 2U) {
			return -EINVAL;
		}
		data->row_spacing = command->data[1];
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_NORMAL:
		data->bold = false;
		data->underline = false;
		data->color_invert = false;
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_BOLD:
		data->bold = true;
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_UNDERLINE:
		data->underline = true;
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_ALIGNMENT:
		if (command->len != 2U) {
			return -EINVAL;
		}
		if (command->data[1] != GTP_LEFT_ALIGN
		     && command->data[1] != GTP_MID_ALIGN
		     && command->data[1] != GTP_RIGHT_ALIGN
		     && command->data[1] != GTP_LEFT_ALIGN_ALT
		     && command->data[1] != GTP_MID_ALIGN_ALT
		     && command->data[1] != GTP_RIGHT_ALIGN_ALT) {
			return -EINVAL;
		}
		data->alignment = command->data[1];
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_WIDTH:
		if (command->len != 2U) {
			return -EINVAL;
		}
		if (command->data[1] < AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_MIN
		    || command->data[1] > AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_MAX) {
			return -EINVAL;
		}
		data->character_scale_width = command->data[1];
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_HEIGHT:
		if (command->len != 2U) {
			return -EINVAL;
		}
		if (command->data[1] < AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_MIN
		    || command->data[1] > AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_MAX) {
			return -EINVAL;
		}
		data->character_scale_height = command->data[1];
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_COLOR_INVERT:
		data->color_invert = true;
		break;
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_TIMINGS: {
		if (command->len !=
		    1U + sizeof(struct auxdisplay_generic_thermal_printer_timings)) {
			return -EINVAL;
		}
		struct auxdisplay_generic_thermal_printer_timings timings;

		memcpy(&timings, &command->data[1], sizeof(timings));
		return mfd_generic_thermal_printer_timings(config->mfd, timings.dots,
							   timings.time_, timings.interval);
	}
	case AUXDISPLAY_GENERIC_THERMAL_PRINTER_CUSTOM_COMMAND: {
		size_t len = command->len - 1U;

		if (command->len < 2U) {
			return -EINVAL;
		}
		return mfd_generic_thermal_printer_queue(config->mfd,
								&command->data[1], len, true);
	}
	default:
		return -EINVAL;
	}

	return auxdisplay_generic_thermal_printer_configure(dev);
}

static int auxdisplay_generic_thermal_printer_init(const struct device *dev)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;
	int ret;

	if (!device_is_ready(config->mfd)) {
		LOG_ERR_DEVICE_NOT_READY(config->mfd);
		return -ENODEV;
	}

	LOG_DBG("Configuring default fonts for printer at %p", dev);
	ret = mfd_generic_thermal_printer_queue(config->mfd, config->disable_kanji_mode_cmd,
						config->disable_kanji_mode_cmd_len, true);
	if (ret != 0) {
		return ret;
	}

	return auxdisplay_generic_thermal_printer_configure(dev);
}

static DEVICE_API(auxdisplay, auxdisplay_generic_thermal_printer_auxdisplay_api) = {
	.capabilities_get = auxdisplay_generic_thermal_printer_capabilities_get,
	.clear = auxdisplay_generic_thermal_printer_clear,
	.write = auxdisplay_generic_thermal_printer_write,
	.cursor_position_set = auxdisplay_generic_thermal_printer_cursor_position_set,
	.custom_character_set = auxdisplay_generic_thermal_printer_custom_character_set,
	.custom_command = auxdisplay_generic_thermal_printer_custom_command,
};

int auxdisplay_generic_thermal_printer_retry(const struct device *dev)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;

	return mfd_generic_thermal_printer_retry(config->mfd);
}

/* Example glyph, same image as the character example:
 * 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
 * 0x00, 0xe0, 0x9e, 0xaa, 0xd2, 0x62, 0xe2, 0x82, 0x12, 0x06, 0xfe, 0x00,
 * 0x80, 0x80, 0x84, 0x8c, 0x30, 0x20, 0x00, 0x08, 0x18, 0x00, 0x10, 0x30,
 * 0x0e, 0x0d, 0x0e, 0x07, 0x07, 0x07, 0x06, 0x07, 0x03, 0x02, 0x03, 0x00,
 * 0x0c, 0x0a, 0x0a, 0x09, 0x00, 0x0f, 0x0b, 0x03, 0x00, 0x0f, 0x05, 0x07,
 * 0x00, 0x0f, 0x04, 0x0c, 0x00, 0x03, 0x0c, 0x03, 0x00, 0x0f, 0x05, 0x0b,
 *
 * with a size of 24x24.
 */
int auxdisplay_generic_thermal_printer_bitmap(const struct device *dev,
					      const uint32_t i_width,
					      const uint32_t height,
					      const uint8_t *const data,
					      bool stretch_width,
					      bool print_now)
{
	const struct auxdisplay_generic_thermal_printer_config *config = dev->config;
	const size_t size = i_width * height / 8;
	const size_t width = stretch_width ? i_width * 2 : i_width;
	uint8_t *buf;
	uint8_t cmd_buf[AUXDISPLAY_GENERIC_THERMAL_PRINTER_BUFFER_SIZE];
	int ret;

	if (width > config->dots_per_line || i_width <= 0U) {
		return -EINVAL;
	}

	if (height != 8U && height != 24U) {
		return -EINVAL;
	}

	buf = k_malloc(size + config->character_image_cmd_len);
	if (buf == NULL) {
		return -ENOMEM;
	}

	memcpy(buf, config->character_image_cmd, config->character_image_cmd_len);
	buf[config->character_image_cmd_replace_density] = (stretch_width ? 0x0U : 0x1U) |
							   (height == 8U ? 0x0U : 0x20U);
	sys_put_le16(i_width, &buf[config->character_image_cmd_replace_width]);

	for (size_t x = 0U; x < i_width; x++) {
		for (size_t y = 0U; y < height / 8U; y++) {
			buf[config->character_image_cmd_len + x * (height / 8U) + y] =
				sys_bit_rev8(data[x + y * i_width]);
		}
	}

	/* Fail in there frees the buffer */
	ret = mfd_generic_thermal_printer_queue_noalloc(config->mfd, buf,
							size + config->character_image_cmd_len,
							false);

	if (ret == 0 && print_now) {
		memcpy(cmd_buf, config->flush_feed_cmd, config->flush_feed_cmd_len);
		cmd_buf[config->flush_feed_cmd_replace] = 24U;
		ret = mfd_generic_thermal_printer_queue(config->mfd, cmd_buf,
							config->flush_feed_cmd_len, false);
	}

	return ret;
}

#define GTP_MFP(inst)	DT_INST_BUS(inst)

#define GTP_ASSERT_CMD(inst, name)								\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), name##_replace) <					\
		     DT_PROP_LEN(GTP_MFP(inst), name),						\
		     STRINGIFY(name) "_replace must be within " STRINGIFY(name));		\
	BUILD_ASSERT(DT_PROP_LEN(GTP_MFP(inst), name) <=					\
		     AUXDISPLAY_GENERIC_THERMAL_PRINTER_BUFFER_SIZE,				\
		     STRINGIFY(name) " must not be longer than "				\
		     STRINGIFY(AUXDISPLAY_GENERIC_THERMAL_PRINTER_BUFFER_SIZE))

#define AUXDISPLAY_GENERIC_THERMAL_PRINTER_DEFINE(inst)						\
	static uint8_t custom_characters_##inst[DT_PROP(GTP_MFP(inst), custom_character_count)	\
		* (DT_PROP(GTP_MFP(inst), normal_font_width)					\
		   * DT_PROP(GTP_MFP(inst), normal_font_height) / 8U + 1U)			\
		+ 3U										\
		+ DT_PROP_LEN(GTP_MFP(inst), custom_character_cmd)] = {0};			\
	static struct auxdisplay_generic_thermal_printer_data					\
			auxdisplay_generic_thermal_printer_data_##inst = {			\
		.kanji_mode = false,								\
		COND_CODE_1(DT_PROP(GTP_MFP(inst), init_font_small),				\
		(										\
			.font = GTP_FONT_B,							\
		), (										\
			.font = GTP_FONT_A,							\
		))										\
		.character_spacing = DT_PROP_OR(GTP_MFP(inst), init_character_spacing, 0),	\
		.row_spacing = DT_PROP_OR(GTP_MFP(inst), init_row_spacing, 30),			\
		.alignment = DT_ENUM_IDX_OR(GTP_MFP(inst), init_alignment, 0),			\
		.character_scale_width = DT_PROP_OR(GTP_MFP(inst),				\
						    init_character_scale_width, 1),		\
		.character_scale_height = DT_PROP_OR(GTP_MFP(inst),				\
						     init_character_scale_height, 1),		\
		.custom_characters = custom_characters_##inst,					\
	};											\
												\
	GTP_ASSERT_CMD(inst, flush_feed_cmd);							\
	GTP_ASSERT_CMD(inst, move_column_cmd);							\
	GTP_ASSERT_CMD(inst, enable_custom_character_cmd);					\
	GTP_ASSERT_CMD(inst, clear_custom_character_cmd);					\
	GTP_ASSERT_CMD(inst, character_spacing_cmd);						\
	GTP_ASSERT_CMD(inst, row_spacing_cmd);							\
	GTP_ASSERT_CMD(inst, set_bold_cmd);							\
	GTP_ASSERT_CMD(inst, set_underline_cmd);						\
	GTP_ASSERT_CMD(inst, set_alignment_cmd);						\
	GTP_ASSERT_CMD(inst, set_character_scale_cmd);						\
	GTP_ASSERT_CMD(inst, set_color_invert_cmd);						\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), character_image_cmd_replace_density) <		\
		     DT_PROP_LEN(GTP_MFP(inst), character_image_cmd),				\
		     "character_image_cmd_replace_density must be within character_image_cmd");	\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), character_image_cmd_replace_width) + 1 <		\
		     DT_PROP_LEN(GTP_MFP(inst), character_image_cmd),				\
		     "character_image_cmd_replace_width (16-bit) must be within "		\
		     "character_image_cmd");							\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), custom_character_start_id) +			\
		     DT_PROP(GTP_MFP(inst), custom_character_count) <= 256,			\
		     "custom character codes must fit in a byte");				\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), small_font_height) % 8U == 0U &&			\
		     DT_PROP(GTP_MFP(inst), normal_font_height) % 8U == 0U,			\
		     "font heights must be multiples of 8");					\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), small_font_height) <=				\
		     DT_PROP(GTP_MFP(inst), normal_font_height),				\
		     "small font height must be <= than normal font height");			\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), small_font_width) <=				\
		     DT_PROP(GTP_MFP(inst), normal_font_width),					\
		     "small font width must be <= than normal font width");			\
												\
	static const struct auxdisplay_generic_thermal_printer_config				\
			auxdisplay_generic_thermal_printer_config_##inst = {			\
		.mfd = DEVICE_DT_GET(GTP_MFP(inst)),						\
		.dots_per_line = DT_PROP(GTP_MFP(inst), dots_per_line),				\
		.dots_per_mm = DT_PROP(GTP_MFP(inst), dots_per_mm),				\
		.flush_feed_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst), flush_feed_cmd),	\
		.flush_feed_cmd_len = DT_PROP_LEN(GTP_MFP(inst), flush_feed_cmd),		\
		.flush_feed_cmd_replace = DT_PROP(GTP_MFP(inst), flush_feed_cmd_replace),	\
		.move_column_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst), move_column_cmd),	\
		.move_column_cmd_len = DT_PROP_LEN(GTP_MFP(inst), move_column_cmd),		\
		.move_column_cmd_replace = DT_PROP(GTP_MFP(inst), move_column_cmd_replace),	\
		.disable_kanji_mode_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),		\
								    disable_kanji_mode_cmd),	\
		.disable_kanji_mode_cmd_len = DT_PROP_LEN(GTP_MFP(inst),			\
							  disable_kanji_mode_cmd),		\
		.set_normal_font_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),			\
								 set_normal_font_cmd),		\
		.set_normal_font_cmd_len = DT_PROP_LEN(GTP_MFP(inst), set_normal_font_cmd),	\
		.set_small_font_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),			\
								set_small_font_cmd),		\
		.set_small_font_cmd_len = DT_PROP_LEN(GTP_MFP(inst), set_small_font_cmd),	\
		.small_font_width = DT_PROP(GTP_MFP(inst), small_font_width),			\
		.small_font_height = DT_PROP(GTP_MFP(inst), small_font_height),			\
		.small_font_spacing = DT_PROP(GTP_MFP(inst), small_font_spacing),		\
		.normal_font_width = DT_PROP(GTP_MFP(inst), normal_font_width),			\
		.normal_font_height = DT_PROP(GTP_MFP(inst), normal_font_height),		\
		.custom_character_count = DT_PROP(GTP_MFP(inst), custom_character_count),	\
		.custom_character_start_id = DT_PROP(GTP_MFP(inst), custom_character_start_id),	\
		.custom_character_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),		\
								  custom_character_cmd),	\
		.custom_character_cmd_len = DT_PROP_LEN(GTP_MFP(inst), custom_character_cmd),	\
		.enable_custom_character_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),		\
			enable_custom_character_cmd),						\
		.enable_custom_character_cmd_len = DT_PROP_LEN(GTP_MFP(inst),			\
							       enable_custom_character_cmd),	\
		.enable_custom_character_cmd_replace = DT_PROP(GTP_MFP(inst),			\
			enable_custom_character_cmd_replace),					\
		.clear_custom_character_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),		\
			clear_custom_character_cmd),						\
		.clear_custom_character_cmd_len = DT_PROP_LEN(GTP_MFP(inst),			\
							      clear_custom_character_cmd),	\
		.clear_custom_character_cmd_replace = DT_PROP(GTP_MFP(inst),			\
			clear_custom_character_cmd_replace),					\
		.character_spacing_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),		\
								   character_spacing_cmd),	\
		.character_spacing_cmd_len = DT_PROP_LEN(GTP_MFP(inst), character_spacing_cmd),	\
		.character_spacing_cmd_replace = DT_PROP(GTP_MFP(inst),				\
							 character_spacing_cmd_replace),	\
		.row_spacing_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst), row_spacing_cmd),	\
		.row_spacing_cmd_len = DT_PROP_LEN(GTP_MFP(inst), row_spacing_cmd),		\
		.row_spacing_cmd_replace = DT_PROP(GTP_MFP(inst), row_spacing_cmd_replace),	\
		.set_bold_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst), set_bold_cmd),		\
		.set_bold_cmd_len = DT_PROP_LEN(GTP_MFP(inst), set_bold_cmd),			\
		.set_bold_cmd_replace = DT_PROP(GTP_MFP(inst), set_bold_cmd_replace),		\
		.set_underline_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),			\
							       set_underline_cmd),		\
		.set_underline_cmd_len = DT_PROP_LEN(GTP_MFP(inst), set_underline_cmd),		\
		.set_underline_cmd_replace = DT_PROP(GTP_MFP(inst), set_underline_cmd_replace),	\
		.set_alignment_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),			\
							       set_alignment_cmd),		\
		.set_alignment_cmd_len = DT_PROP_LEN(GTP_MFP(inst), set_alignment_cmd),		\
		.set_alignment_cmd_replace = DT_PROP(GTP_MFP(inst), set_alignment_cmd_replace),	\
		.set_character_scale_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),		\
								     set_character_scale_cmd),	\
		.set_character_scale_cmd_len = DT_PROP_LEN(GTP_MFP(inst),			\
							   set_character_scale_cmd),		\
		.set_character_scale_cmd_replace = DT_PROP(GTP_MFP(inst),			\
							   set_character_scale_cmd_replace),	\
		.set_color_invert_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),		\
								  set_color_invert_cmd),	\
		.set_color_invert_cmd_len = DT_PROP_LEN(GTP_MFP(inst),				\
							set_color_invert_cmd),			\
		.set_color_invert_cmd_replace = DT_PROP(GTP_MFP(inst),				\
							set_color_invert_cmd_replace),		\
		.character_image_cmd = (const uint8_t[]) DT_PROP(GTP_MFP(inst),			\
								 character_image_cmd),		\
		.character_image_cmd_len = DT_PROP_LEN(GTP_MFP(inst), character_image_cmd),	\
		.character_image_cmd_replace_density = DT_PROP(GTP_MFP(inst),			\
			character_image_cmd_replace_density),	\
		.character_image_cmd_replace_width = DT_PROP(GTP_MFP(inst),			\
			character_image_cmd_replace_width),	\
	};											\
	DEVICE_DT_INST_DEFINE(inst,								\
			&auxdisplay_generic_thermal_printer_init,				\
			NULL,									\
			&auxdisplay_generic_thermal_printer_data_##inst,			\
			&auxdisplay_generic_thermal_printer_config_##inst,			\
			POST_KERNEL,								\
			CONFIG_AUXDISPLAY_INIT_PRIORITY,					\
			&auxdisplay_generic_thermal_printer_auxdisplay_api);

DT_INST_FOREACH_STATUS_OKAY(AUXDISPLAY_GENERIC_THERMAL_PRINTER_DEFINE)
