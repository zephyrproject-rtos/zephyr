/*
 * Copyright 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for auxdisplay custom commands for generic thermal printers
 * @ingroup auxdisplay_generic_thermal_printer
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_AUXDISPLAY_GENERIC_THERMAL_PRINTER_H_
#define ZEPHYR_INCLUDE_DRIVERS_AUXDISPLAY_GENERIC_THERMAL_PRINTER_H_

#include <zephyr/device.h>
#include <stdint.h>
#include <stdbool.h>

/**
 * @brief Generic Thermal Printer Custom Commands.
 * @defgroup auxdisplay_generic_thermal_printer Generic Thermal Printer Custom Commands.
 * @ingroup auxdisplay_interface
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Fonts for Generic Thermal Printers
 *
 * The values are deliberate as they are the font size in bytes.
 */
enum auxdisplay_generic_thermal_printer_font {
	/** Bigger Font (12x24 dots) */
	GTP_FONT_A = 3,
	/** Smaller font (6/7/8/9x12/16 dots) */
	GTP_FONT_B = 2,
};

/**
 * @brief Alignment for Generic Thermal Printers
 */
enum auxdisplay_generic_thermal_printer_alignment {
	/** Align text to the left */
	GTP_LEFT_ALIGN = 0,
	/** Align text to the middle */
	GTP_MID_ALIGN = 1,
	/** Align text to the right */
	GTP_RIGHT_ALIGN = 2,
	/** Alternative value to align text to the left */
	GTP_LEFT_ALIGN_ALT = 48,
	/** Alternative value to align text to the middle */
	GTP_MID_ALIGN_ALT = 49,
	/** Alternative value to align text to the right */
	GTP_RIGHT_ALIGN_ALT = 50,
};

/**
 * @brief Data structure for Generic Thermal Printers print timings.
 */
struct auxdisplay_generic_thermal_printer_timings {
	/** Maximum count of dots used at once. 8-2048 */
	uint32_t dots;
	/** Time to apply heat for in microseconds. 30-2550 */
	uint32_t time_;
	/** Time between heat application in microseconds. 0-2550 */
	uint32_t interval;
};

/**
 * @brief Custom commands for Generic Thermal Printers
 * The format is ID, then the parameters. Length is 1 + len.
 */
enum auxdisplay_custom_commands_generic_thermal_printer {
	/**
	 * Invalid ID 0 to reduce likelyness of errors.
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_INVALID = 0,
	/**
	 * Select Font A or Font B.
	 *
	 * data: one of enum auxdisplay_generic_thermal_printer_font
	 * len: 1
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_FONT = 1,
	/**
	 * Set character spacing
	 *
	 * data: 0-255
	 * len: 1
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SPACING = 2,
	/**
	 * Set row spacing
	 *
	 * data: 0-255
	 * len: 1
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_ROW_SPACING = 3,
	/**
	 * Set text mode to normal (no bold, no underline, no color inversion).
	 *
	 * len: 0
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_NORMAL = 4,
	/**
	 * Enable bold text.
	 *
	 * len: 0
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_BOLD = 5,
	/**
	 * Enable underlined text.
	 *
	 * len: 0
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_UNDERLINE = 6,
	/**
	 * Set alignment.
	 *
	 * data: one of enum auxdisplay_generic_thermal_printer_alignment
	 * len: 1
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_ALIGNMENT = 7,
	/**
	 * Set character scale width.
	 *
	 * data: 1-8
	 * len: 1
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_WIDTH = 8,
	/**
	 * Set character scale height.
	 *
	 * data: 1-8
	 * len: 1
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_CHARACTER_SCALE_HEIGHT = 9,
	/**
	 * Enable inverted text color.
	 *
	 * len: 0
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_COLOR_INVERT = 10,
	/**
	 * Set print timings.
	 *
	 * data: struct auxdisplay_generic_thermal_printer_timings
	 * len: sizeof(struct auxdisplay_generic_thermal_printer_timings)
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_TIMINGS = 11,
	/**
	 * Send user-defined commands.
	 *
	 * data: Anything
	 * len: A reasonable length
	 */
	AUXDISPLAY_GENERIC_THERMAL_PRINTER_CUSTOM_COMMAND = 0x80,
};

/**
 * @brief Recover printer in a bad state.
 *
 * This is the same as the MFD command, but applied to the auxdisplay API, allowing retrying
 * prints with only the auxdisplay peripheral.
 *
 * @param dev AuxDisplay device.
 * @retval 0 if the printer is ready to continue.
 * @retval <0 negative if the printer isn't ready.
 */
int auxdisplay_generic_thermal_printer_retry(const struct device *dev);

/**
 * @brief Print a bitmap as a character glyph
 *
 * Print a bitmap as a character glyph.
 * It is encoded as a standard vtiled 1bpp image with [0] as the top left, like displays such
 * as SSD1306.
 * The output glyph is always 24 dots high.
 *
 * @param dev AuxDisplay device.
 * @param width must be >= 1 and <= dots-per-line.
 * @param height either 8 (1 byte), or 24 (3 bytes).
 * This defines the height density rather than output size.
 * @param data image.
 * @param stretch_width stretch each bit over 2 pixels, width * 2 must then be <= dots-per-line.
 * @param print_now flush immediately if true
 * @retval 0 if the command has been processed.
 * @retval <0 negative if the command failed to be enqueued.
 */
int auxdisplay_generic_thermal_printer_bitmap(const struct device *dev,
					      const uint32_t width,
					      const uint32_t height,
					      const uint8_t *const data,
					      bool stretch_width,
					      bool print_now);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_AUXDISPLAY_GENERIC_THERMAL_PRINTER_H_ */
