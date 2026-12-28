/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Check what the emulated MIPI DBI panels show against what was written to
 * them through the display API.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/display/mipi_dbi_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define PIXEL_SIZE_MAX 3U

/* Block written away from the origin, with sides of different lengths */
#define BLOCK_X      20U
#define BLOCK_Y      12U
#define BLOCK_WIDTH  16U
#define BLOCK_HEIGHT 8U

/* Side of the square that marks where a frame starts */
#define MARK_SIZE 8U

/* How far inside the screen a corner is looked at, to land on the mark */
#define CORNER_INSET 2U

/* Orientations are a quarter turn apart */
#define HALF_TURN 2

struct emul_panel {
	const struct device *dev;
	const struct device *emul;
	/* Size of the glass, whatever the orientation */
	uint16_t width;
	uint16_t height;
};

/* Clockwise, so that the opposite corner is two further */
enum corner {
	CORNER_TOP_LEFT,
	CORNER_TOP_RIGHT,
	CORNER_BOTTOM_RIGHT,
	CORNER_BOTTOM_LEFT,
	CORNER_COUNT,
	CORNER_NONE = CORNER_COUNT,
};

typedef int (*panel_check_t)(const struct emul_panel *panel);

/* The emulated screens have the size of their display node */
#define EMUL_PANEL(node_id)                                                                        \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_PHANDLE(node_id, panel)),                                  \
		.emul = DEVICE_DT_GET(node_id),                                                    \
		.width = DT_PROP(DT_PHANDLE(node_id, panel), width),                               \
		.height = DT_PROP(DT_PHANDLE(node_id, panel), height),                             \
	},

static const struct emul_panel emul_panels[] = {
	DT_FOREACH_STATUS_OKAY(zephyr_mipi_dbi_panel_emul, EMUL_PANEL)
};

static const struct mipi_dbi_emul_color black;
static const struct mipi_dbi_emul_color red = {.red = UINT8_MAX};
static const struct mipi_dbi_emul_color green = {.green = UINT8_MAX};
static const struct mipi_dbi_emul_color blue = {.blue = UINT8_MAX};

static const char *const orientation_names[] = {
	[DISPLAY_ORIENTATION_NORMAL] = "normal",
	[DISPLAY_ORIENTATION_ROTATED_90] = "rotated 90",
	[DISPLAY_ORIENTATION_ROTATED_180] = "rotated 180",
	[DISPLAY_ORIENTATION_ROTATED_270] = "rotated 270",
};

/* The test only writes the pixel formats it can encode */
static bool pixel_format_is_known(pixel_format_t format)
{
	switch (format) {
	case PIXEL_FORMAT_RGB_565:
	case PIXEL_FORMAT_RGB_565X:
	case PIXEL_FORMAT_RGB_888:
	case PIXEL_FORMAT_BGR_888:
		return true;
	default:
		return false;
	}
}

static void color_encode(pixel_format_t format, const struct mipi_dbi_emul_color *color,
			 uint8_t *pixel)
{
	uint16_t red5 = color->red >> 3;
	uint16_t green6 = color->green >> 2;
	uint16_t blue5 = color->blue >> 3;
	uint16_t rgb565 = (red5 << 11) | (green6 << 5) | blue5;

	switch (format) {
	case PIXEL_FORMAT_RGB_565:
		sys_put_le16(rgb565, pixel);
		break;
	case PIXEL_FORMAT_RGB_565X:
		sys_put_be16(rgb565, pixel);
		break;
	case PIXEL_FORMAT_RGB_888:
		pixel[0] = color->blue;
		pixel[1] = color->green;
		pixel[2] = color->red;
		break;
	case PIXEL_FORMAT_BGR_888:
		pixel[0] = color->red;
		pixel[1] = color->green;
		pixel[2] = color->blue;
		break;
	default:
		zassert_unreachable("pixel format 0x%x", format);
	}
}

static bool color_is(const struct mipi_dbi_emul_color *a, const struct mipi_dbi_emul_color *b)
{
	return (a->red == b->red) && (a->green == b->green) && (a->blue == b->blue);
}

/* Write a rectangle of one color with its first pixel at x, y */
static int panel_write_color(const struct emul_panel *panel, uint16_t x, uint16_t y,
			     uint16_t width, uint16_t height,
			     const struct mipi_dbi_emul_color *color)
{
	struct display_buffer_descriptor desc = {
		.width = width,
		.height = height,
		.pitch = width,
	};
	struct display_capabilities caps;
	uint8_t pixel[PIXEL_SIZE_MAX];
	size_t pixel_size;
	uint8_t *buf;
	int rc;

	display_get_capabilities(panel->dev, &caps);
	pixel_size = DISPLAY_BITS_PER_PIXEL(caps.current_pixel_format) / BITS_PER_BYTE;
	color_encode(caps.current_pixel_format, color, pixel);

	desc.buf_size = (size_t)width * height * pixel_size;
	buf = k_malloc(desc.buf_size);
	zassert_not_null(buf);

	for (size_t offset = 0; offset < desc.buf_size; offset += pixel_size) {
		memcpy(&buf[offset], pixel, pixel_size);
	}

	rc = display_write(panel->dev, x, y, &desc, buf);
	k_free(buf);

	return rc;
}

static int panel_fill(const struct emul_panel *panel, const struct mipi_dbi_emul_color *color)
{
	struct display_capabilities caps;

	display_get_capabilities(panel->dev, &caps);

	return panel_write_color(panel, 0, 0, caps.x_resolution, caps.y_resolution, color);
}

static enum display_orientation panel_orientation(const struct emul_panel *panel)
{
	struct display_capabilities caps;

	display_get_capabilities(panel->dev, &caps);

	return caps.current_orientation;
}

static struct mipi_dbi_emul_color screen_color_at(const struct emul_panel *panel, uint16_t x,
						  uint16_t y)
{
	struct mipi_dbi_emul_color shown;

	zassert_ok(mipi_dbi_emul_get_pixel(panel->emul, x, y, &shown));

	return shown;
}

/* One error if the screen does not show the color at x, y */
static int screen_check_pixel(const struct emul_panel *panel, uint16_t x, uint16_t y,
			      const struct mipi_dbi_emul_color *color, const char *what)
{
	struct mipi_dbi_emul_color shown = screen_color_at(panel, x, y);

	if (color_is(&shown, color)) {
		return 0;
	}

	printk("%s: %s shows %02x%02x%02x at %u,%u\n", panel->dev->name, what, shown.red,
	       shown.green, shown.blue, x, y);

	return 1;
}

/* Fill the screen with a color and look at its corners, its sides and its centre */
static int screen_check_fill(const struct emul_panel *panel,
			     const struct mipi_dbi_emul_color *color, const char *frame_name)
{
	const uint16_t columns[] = {0, panel->width / 2, panel->width - 1};
	const uint16_t rows[] = {0, panel->height / 2, panel->height - 1};
	int errors = 0;
	int rc;

	rc = panel_fill(panel, color);
	if (rc != 0) {
		printk("%s: %s not written (rc %d)\n", panel->dev->name, frame_name, rc);
		return 1;
	}

	ARRAY_FOR_EACH(rows, row) {
		ARRAY_FOR_EACH(columns, column) {
			errors += screen_check_pixel(panel, columns[column], rows[row], color,
						     frame_name);
		}
	}

	return errors;
}

/* Skips the panels that are not ready or use a pixel format the test cannot encode */
static bool panel_is_testable(const struct emul_panel *panel)
{
	struct display_capabilities caps;

	if (!device_is_ready(panel->dev) || !device_is_ready(panel->emul)) {
		return false;
	}

	display_get_capabilities(panel->dev, &caps);
	if (!pixel_format_is_known(caps.current_pixel_format)) {
		printk("%s: pixel format 0x%x not checked\n", panel->dev->name,
		       caps.current_pixel_format);
		return false;
	}

	return true;
}

/* Run a check on every panel with its display on, and count the errors */
static int check_every_panel(panel_check_t check)
{
	int errors = 0;

	ARRAY_FOR_EACH_PTR(emul_panels, panel) {
		if (!panel_is_testable(panel)) {
			continue;
		}

		(void)display_blanking_off(panel->dev);
		errors += check(panel);
	}

	return errors;
}

static int check_blanking(const struct emul_panel *panel)
{
	int errors = 0;

	if ((display_blanking_on(panel->dev) == 0) && mipi_dbi_emul_is_lit(panel->emul)) {
		printk("%s: screen lit after blanking_on\n", panel->dev->name);
		errors++;
	}

	if ((display_blanking_off(panel->dev) == 0) && !mipi_dbi_emul_is_lit(panel->emul)) {
		printk("%s: screen dark after blanking_off\n", panel->dev->name);
		errors++;
	}

	return errors;
}

ZTEST(mipi_dbi_panels, test_emul_panel_blanking)
{
	int errors = check_every_panel(check_blanking);

	zassert_equal(errors, 0, "%d blanking errors, see above", errors);
}

static int check_colors(const struct emul_panel *panel)
{
	int errors = 0;

	errors += screen_check_fill(panel, &red, "red frame");
	errors += screen_check_fill(panel, &green, "green frame");
	errors += screen_check_fill(panel, &blue, "blue frame");

	return errors;
}

ZTEST(mipi_dbi_panels, test_emul_panel_colors)
{
	int errors = check_every_panel(check_colors);

	zassert_equal(errors, 0, "%d wrong colors on the screens, see above", errors);
}

/*
 * Write a red block away from the origin of a black screen. The screen shows
 * it where it was written: red up to its four corners, black right outside
 * its four sides.
 */
static int check_block(const struct emul_panel *panel)
{
	const uint16_t left = BLOCK_X;
	const uint16_t top = BLOCK_Y;
	const uint16_t right = BLOCK_X + BLOCK_WIDTH - 1;
	const uint16_t bottom = BLOCK_Y + BLOCK_HEIGHT - 1;
	const uint16_t middle_x = BLOCK_X + BLOCK_WIDTH / 2;
	const uint16_t middle_y = BLOCK_Y + BLOCK_HEIGHT / 2;
	int errors = 0;
	int rc;

	rc = panel_fill(panel, &black);
	if (rc != 0) {
		printk("%s: black frame not written (rc %d)\n", panel->dev->name, rc);
		return 1;
	}

	rc = panel_write_color(panel, BLOCK_X, BLOCK_Y, BLOCK_WIDTH, BLOCK_HEIGHT, &red);
	if (rc != 0) {
		printk("%s: block not written (rc %d)\n", panel->dev->name, rc);
		return 1;
	}

	errors += screen_check_pixel(panel, left, top, &red, "block");
	errors += screen_check_pixel(panel, right, top, &red, "block");
	errors += screen_check_pixel(panel, right, bottom, &red, "block");
	errors += screen_check_pixel(panel, left, bottom, &red, "block");

	errors += screen_check_pixel(panel, left - 1, middle_y, &black, "left of the block");
	errors += screen_check_pixel(panel, right + 1, middle_y, &black, "right of the block");
	errors += screen_check_pixel(panel, middle_x, top - 1, &black, "above the block");
	errors += screen_check_pixel(panel, middle_x, bottom + 1, &black, "below the block");

	return errors;
}

/* The block is where it was written only with no rotation */
static int check_partial_write(const struct emul_panel *panel)
{
	enum display_orientation initial = panel_orientation(panel);
	int errors;

	/* Not every driver can change its orientation */
	(void)display_set_orientation(panel->dev, DISPLAY_ORIENTATION_NORMAL);
	errors = check_block(panel);
	(void)display_set_orientation(panel->dev, initial);

	return errors;
}

ZTEST(mipi_dbi_panels, test_emul_panel_partial_write)
{
	int errors = check_every_panel(check_partial_write);

	zassert_equal(errors, 0, "%d differences around the blocks, see above", errors);
}

/* A bus error is reported, and the next frame is shown once the bus works again */
static int check_bus_error(const struct emul_panel *panel)
{
	int errors = 0;
	int rc;

	mipi_dbi_emul_set_bus_error(panel->emul, true);
	rc = panel_fill(panel, &red);
	mipi_dbi_emul_set_bus_error(panel->emul, false);

	if (rc == 0) {
		printk("%s: bus error not reported\n", panel->dev->name);
		errors++;
	}

	errors += screen_check_fill(panel, &green, "green frame");

	return errors;
}

ZTEST(mipi_dbi_panels, test_emul_panel_bus_error)
{
	int errors = check_every_panel(check_bus_error);

	zassert_equal(errors, 0, "%d bus error violations, see above", errors);
}

static bool corner_shows(const struct emul_panel *panel, enum corner corner,
			 const struct mipi_dbi_emul_color *color)
{
	const uint16_t left = CORNER_INSET;
	const uint16_t top = CORNER_INSET;
	const uint16_t right = panel->width - 1 - CORNER_INSET;
	const uint16_t bottom = panel->height - 1 - CORNER_INSET;
	struct mipi_dbi_emul_color shown;

	switch (corner) {
	case CORNER_TOP_LEFT:
		shown = screen_color_at(panel, left, top);
		break;
	case CORNER_TOP_RIGHT:
		shown = screen_color_at(panel, right, top);
		break;
	case CORNER_BOTTOM_RIGHT:
		shown = screen_color_at(panel, right, bottom);
		break;
	default:
		shown = screen_color_at(panel, left, bottom);
		break;
	}

	return color_is(&shown, color);
}

static enum corner corner_opposite(enum corner corner)
{
	return (corner + CORNER_COUNT / 2) % CORNER_COUNT;
}

/*
 * The corner of the screen where frames start: the only one that shows a
 * square written at 0, 0. CORNER_NONE if no corner or several show it.
 */
static enum corner screen_start_corner(const struct emul_panel *panel)
{
	enum corner start = CORNER_NONE;
	int corners_marked = 0;

	if (panel_fill(panel, &black) != 0) {
		return CORNER_NONE;
	}

	if (panel_write_color(panel, 0, 0, MARK_SIZE, MARK_SIZE, &red) != 0) {
		return CORNER_NONE;
	}

	for (enum corner corner = CORNER_TOP_LEFT; corner < CORNER_COUNT; corner++) {
		if (corner_shows(panel, corner, &red)) {
			start = corner;
			corners_marked++;
		}
	}

	return (corners_marked == 1) ? start : CORNER_NONE;
}

/*
 * Drivers do not agree on the direction of a rotation, so only check what
 * holds either way: no two orientations start their frames in the same
 * corner, and two orientations half a turn apart start in opposite corners.
 * Orientations the driver refused have CORNER_NONE.
 */
static int check_start_corners(const struct emul_panel *panel, const enum corner *starts)
{
	const char *name = panel->dev->name;
	bool half_turn_apart;
	int errors = 0;

	for (int a = 0; a < ARRAY_SIZE(orientation_names); a++) {
		for (int b = a + 1; b < ARRAY_SIZE(orientation_names); b++) {
			if ((starts[a] == CORNER_NONE) || (starts[b] == CORNER_NONE)) {
				continue;
			}

			half_turn_apart = (b - a) == HALF_TURN;

			if (starts[a] == starts[b]) {
				printk("%s: %s and %s start in the same corner\n", name,
				       orientation_names[a], orientation_names[b]);
				errors++;
			} else if (half_turn_apart && (starts[b] != corner_opposite(starts[a]))) {
				printk("%s: %s and %s do not start in opposite corners\n", name,
				       orientation_names[a], orientation_names[b]);
				errors++;
			}
		}
	}

	return errors;
}

/* Each orientation the driver accepts still fills the screen, from a corner of its own */
static int check_orientations(const struct emul_panel *panel)
{
	enum display_orientation initial = panel_orientation(panel);
	enum corner starts[ARRAY_SIZE(orientation_names)];
	int errors = 0;

	ARRAY_FOR_EACH(orientation_names, orientation) {
		starts[orientation] = CORNER_NONE;

		if (display_set_orientation(panel->dev, orientation) != 0) {
			continue;
		}

		errors += screen_check_fill(panel, &green, "green frame");

		starts[orientation] = screen_start_corner(panel);
		if (starts[orientation] == CORNER_NONE) {
			printk("%s: %s does not start its frames in a corner\n", panel->dev->name,
			       orientation_names[orientation]);
			errors++;
		}
	}

	(void)display_set_orientation(panel->dev, initial);

	errors += check_start_corners(panel, starts);

	return errors;
}

ZTEST(mipi_dbi_panels, test_emul_panel_orientation)
{
	int errors = check_every_panel(check_orientations);

	zassert_equal(errors, 0, "%d orientation errors on the screens, see above", errors);
}
