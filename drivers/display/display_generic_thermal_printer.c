/*
 * Copyright (c) 2026 The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_generic_thermal_printer_display

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/mfd/generic_thermal_printer.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(display_generic_thermal_printer, CONFIG_DISPLAY_LOG_LEVEL);

/* Raster mode bits: each pixel printed 2 dots wide and/or 2 dots high */
#define DISPLAY_GENERIC_THERMAL_PRINTER_MODE_DOUBLE_WIDTH	BIT(0)
#define DISPLAY_GENERIC_THERMAL_PRINTER_MODE_DOUBLE_HEIGHT	BIT(1)
/* Limit of the raster command height field */
#define DISPLAY_GENERIC_THERMAL_PRINTER_MAX_RASTER_ROWS	4095U

struct display_generic_thermal_printer_config {
	const struct device *mfd;
	const uint16_t width;
	const uint16_t height;
	const uint8_t raster_mode;
	const uint8_t *raster_image_cmd;
	const size_t raster_image_cmd_len;
	const size_t raster_image_cmd_replace_mode;
	const size_t raster_image_cmd_replace_width;
	const size_t raster_image_cmd_replace_height;
};

struct display_generic_thermal_printer_data {
	struct k_mutex lock;
	pixel_format_t pixel_format;
#ifdef CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED
	/*
	 * Virtual framebuffer in printer format: the raster command for the whole frame,
	 * followed by MONO10 rows, MSB is the leftmost pixel.
	 */
	uint8_t *fb;
	bool blanked;
	bool dirty;
#endif
};

#ifdef CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED
static inline uint8_t *display_generic_thermal_printer_raster(const struct device *dev)
{
	const struct display_generic_thermal_printer_config *config = dev->config;
	struct display_generic_thermal_printer_data *data = dev->data;

	return &data->fb[config->raster_image_cmd_len];
}
#endif

static void display_generic_thermal_printer_set_header(const struct device *dev, uint8_t *cmd,
						       const size_t stride, const size_t rows)
{
	const struct display_generic_thermal_printer_config *config = dev->config;

	memcpy(cmd, config->raster_image_cmd, config->raster_image_cmd_len);
	cmd[config->raster_image_cmd_replace_mode] = config->raster_mode;
	sys_put_le16(stride, &cmd[config->raster_image_cmd_replace_width]);
	sys_put_le16(rows, &cmd[config->raster_image_cmd_replace_height]);
}

#ifdef CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED
/* Print the whole framebuffer, must be called with the lock held */
static int display_generic_thermal_printer_print(const struct device *dev)
{
	const struct display_generic_thermal_printer_config *config = dev->config;
	struct display_generic_thermal_printer_data *data = dev->data;
	int ret;

	/* The framebuffer already holds the raster command for the whole frame */
	ret = mfd_generic_thermal_printer_queue(config->mfd, data->fb,
						config->raster_image_cmd_len +
						config->width / 8U * config->height,
						false);

	/* On failure the frame stays dirty and is printed again when turned on next time */
	data->dirty = ret != 0;

	return ret;
}

/* Copy an image to the framebuffer, must be called with the lock held */
static void display_generic_thermal_printer_fb_write(const struct device *dev,
						     const uint16_t x, const uint16_t y,
						     const struct display_buffer_descriptor *desc,
						     const uint8_t *src)
{
	const struct display_generic_thermal_printer_config *config = dev->config;
	const struct display_generic_thermal_printer_data *data = dev->data;
	const size_t stride = desc->width / 8U;
	const size_t fb_stride = config->width / 8U;
	uint8_t *const dst = &display_generic_thermal_printer_raster(dev)[y * fb_stride + x / 8U];

	if (data->pixel_format == PIXEL_FORMAT_MONO01) {
		for (size_t r = 0; r < desc->height; r++) {
			for (size_t i = 0; i < stride; i++) {
				dst[r * fb_stride + i] = (uint8_t)~src[r * stride + i];
			}
		}
	} else if (stride == fb_stride) {
		/* Full width rows are contiguous in the framebuffer */
		memcpy(dst, src, stride * desc->height);
	} else {
		for (size_t r = 0; r < desc->height; r++) {
			memcpy(&dst[r * fb_stride], &src[r * stride], stride);
		}
	}
}
#endif /* CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED */

/*
 * Print an image right away at the current paper position, x is kept with blank padding.
 * Must be called with the lock held.
 */
static int display_generic_thermal_printer_print_image(const struct device *dev,
						       const uint16_t x,
						       const struct display_buffer_descriptor *desc,
						       const uint8_t *src)
{
	const struct display_generic_thermal_printer_config *config = dev->config;
	const struct display_generic_thermal_printer_data *data = dev->data;
	const size_t stride = desc->width / 8U;
	const size_t pad = x / 8U;
	const size_t dst_stride = pad + stride;
	const size_t len = config->raster_image_cmd_len + dst_stride * desc->height;
	const bool invert = data->pixel_format == PIXEL_FORMAT_MONO01;
	uint8_t *chunk = k_malloc(len);
	uint8_t *dst;

	if (chunk == NULL) {
		return -ENOMEM;
	}

	display_generic_thermal_printer_set_header(dev, chunk, dst_stride, desc->height);
	dst = &chunk[config->raster_image_cmd_len];

	for (size_t r = 0; r < desc->height; r++) {
		const uint8_t *const s = &src[r * stride];
		uint8_t *const d = &dst[r * dst_stride];

		/* Left padding is blank */
		memset(d, 0, pad);

		if (invert) {
			for (size_t i = 0; i < stride; i++) {
				d[pad + i] = (uint8_t)~s[i];
			}
		} else {
			memcpy(&d[pad], s, stride);
		}
	}

	/* noalloc takes ownership of chunk, including on error */
	return mfd_generic_thermal_printer_queue_noalloc(config->mfd, chunk, len, false);
}

/*
 * While blanked and buffered, writes update the framebuffer, printed when the display is turned
 * on. Otherwise, only the written image is printed right away, y is ignored.
 */
static int display_generic_thermal_printer_write(const struct device *dev,
						 const uint16_t x, const uint16_t y,
						 const struct display_buffer_descriptor *desc,
						 const void *buf)
{
	const struct display_generic_thermal_printer_config *config = dev->config;
	const uint8_t *const src = buf;
	struct display_generic_thermal_printer_data *data = dev->data;
	int ret = 0;

	if (desc->width == 0U || desc->height == 0U || desc->pitch != desc->width) {
		return -EINVAL;
	}

	/* The raster command works on whole bytes */
	if ((x % 8U) != 0U || (desc->width % 8U) != 0U) {
		LOG_ERR("x and width must be multiples of 8");
		return -ENOTSUP;
	}

	if ((uint32_t)x + desc->width > config->width ||
	    (uint32_t)y + desc->height > config->height) {
		return -EINVAL;
	}

	if (desc->buf_size < desc->width / 8U * desc->height ||
	    desc->height > DISPLAY_GENERIC_THERMAL_PRINTER_MAX_RASTER_ROWS) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

#ifdef CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED
	if (data->blanked) {
		display_generic_thermal_printer_fb_write(dev, x, y, desc, src);
		data->dirty = true;
		(void)k_mutex_unlock(&data->lock);
		return 0;
	}
#endif

	ret = display_generic_thermal_printer_print_image(dev, x, desc, src);

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

/* Stop printing writes, they only update the framebuffer. Nothing to do if not buffered */
static int display_generic_thermal_printer_blanking_on(const struct device *dev)
{
#ifdef CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED
	struct display_generic_thermal_printer_data *data = dev->data;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	data->blanked = true;
	(void)k_mutex_unlock(&data->lock);
#else
	ARG_UNUSED(dev);
#endif

	return 0;
}

/*
 * Print the framebuffer if it changed while blanked, then print writes as they come.
 * Nothing to do if not buffered.
 */
static int display_generic_thermal_printer_blanking_off(const struct device *dev)
{
#ifdef CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED
	struct display_generic_thermal_printer_data *data = dev->data;
	int ret = 0;

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	if (data->dirty) {
		ret = display_generic_thermal_printer_print(dev);
	}

	data->blanked = false;

	(void)k_mutex_unlock(&data->lock);

	return ret;
#else
	ARG_UNUSED(dev);

	return 0;
#endif
}

static const pixel_format_t display_generic_thermal_printer_supported_pixel_formats[] = {
	PIXEL_FORMAT_MONO10,
	PIXEL_FORMAT_MONO01,
	0,
};

static void display_generic_thermal_printer_get_capabilities(const struct device *dev,
							     struct display_capabilities *caps)
{
	const struct display_generic_thermal_printer_config *config = dev->config;
	const struct display_generic_thermal_printer_data *data = dev->data;

	caps->x_resolution = config->width;
	caps->y_resolution = config->height;
	caps->supported_pixel_formats = display_generic_thermal_printer_supported_pixel_formats;
	caps->current_pixel_format = data->pixel_format;
	/* Slow, persistent output: behaves like an EPD for the display stack */
	caps->screen_info = SCREEN_INFO_MONO_MSB_FIRST | SCREEN_INFO_EPD;
	caps->current_orientation = DISPLAY_ORIENTATION_NORMAL;
}

static int display_generic_thermal_printer_set_pixel_format(const struct device *dev,
							    const pixel_format_t pixel_format)
{
	struct display_generic_thermal_printer_data *data = dev->data;

	if (pixel_format != PIXEL_FORMAT_MONO10 && pixel_format != PIXEL_FORMAT_MONO01) {
		return -ENOTSUP;
	}

	data->pixel_format = pixel_format;

	return 0;
}

static int display_generic_thermal_printer_init(const struct device *dev)
{
	const struct display_generic_thermal_printer_config *config = dev->config;
	struct display_generic_thermal_printer_data *data = dev->data;

	if (!device_is_ready(config->mfd)) {
		LOG_ERR_DEVICE_NOT_READY(config->mfd);
		return -ENODEV;
	}

#ifdef CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED
	display_generic_thermal_printer_set_header(dev, data->fb, config->width / 8U,
						   config->height);
#endif

	return k_mutex_init(&data->lock);
}

static DEVICE_API(display, display_generic_thermal_printer_api) = {
	.blanking_on = display_generic_thermal_printer_blanking_on,
	.blanking_off = display_generic_thermal_printer_blanking_off,
	.write = display_generic_thermal_printer_write,
	.get_capabilities = display_generic_thermal_printer_get_capabilities,
	.set_pixel_format = display_generic_thermal_printer_set_pixel_format,
};

#define GTP_MFP(inst) DT_INST_BUS(inst)

#define DISPLAY_GENERIC_THERMAL_PRINTER_DEFINE(inst)						\
	BUILD_ASSERT(DT_INST_PROP(inst, width) *						\
		     (DT_INST_PROP(inst, double_width) ? 2 : 1) <=				\
		     DT_PROP(GTP_MFP(inst), dots_per_line),					\
		     "width (times 2 with double-width) must not exceed dots-per-line");	\
	BUILD_ASSERT((DT_INST_PROP(inst, width) % 8) == 0,					\
		     "width must be a multiple of 8");						\
	BUILD_ASSERT(!IS_ENABLED(CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED) ||		\
		     DT_INST_PROP(inst, height) <=						\
		     DISPLAY_GENERIC_THERMAL_PRINTER_MAX_RASTER_ROWS,				\
		     "height must fit in a single raster command when buffered");		\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), raster_image_cmd_replace_mode)			\
		     < DT_PROP_LEN(GTP_MFP(inst), raster_image_cmd),				\
		     "raster-image-cmd-replace-mode must be within raster-image-cmd");		\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), raster_image_cmd_replace_width) + 1U		\
		< DT_PROP_LEN(GTP_MFP(inst), raster_image_cmd),					\
		"raster-image-cmd-replace-width (16-bit) must be within raster-image-cmd");	\
	BUILD_ASSERT(DT_PROP(GTP_MFP(inst), raster_image_cmd_replace_height) + 1U		\
		< DT_PROP_LEN(GTP_MFP(inst), raster_image_cmd),					\
		"raster-image-cmd-replace-height (16-bit) must be within raster-image-cmd");	\
												\
	static const struct display_generic_thermal_printer_config				\
		display_generic_thermal_printer_config_##inst = {				\
		.mfd = DEVICE_DT_GET(GTP_MFP(inst)),						\
		.width = DT_INST_PROP(inst, width),						\
		.height = DT_INST_PROP(inst, height),						\
		.raster_mode = (DT_INST_PROP(inst, double_width) ?				\
				DISPLAY_GENERIC_THERMAL_PRINTER_MODE_DOUBLE_WIDTH : 0U) |	\
			       (DT_INST_PROP(inst, double_height) ?				\
				DISPLAY_GENERIC_THERMAL_PRINTER_MODE_DOUBLE_HEIGHT : 0U),	\
		.raster_image_cmd = (const uint8_t[])DT_PROP(GTP_MFP(inst), raster_image_cmd),	\
		.raster_image_cmd_len = DT_PROP_LEN(GTP_MFP(inst), raster_image_cmd),		\
		.raster_image_cmd_replace_mode = DT_PROP(GTP_MFP(inst),				\
							 raster_image_cmd_replace_mode),	\
		.raster_image_cmd_replace_width = DT_PROP(GTP_MFP(inst),			\
							  raster_image_cmd_replace_width),	\
		.raster_image_cmd_replace_height = DT_PROP(GTP_MFP(inst),			\
							   raster_image_cmd_replace_height),	\
	};											\
												\
	IF_ENABLED(CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED, (				\
		static uint8_t									\
			display_generic_thermal_printer_fb_##inst[DT_PROP_LEN(GTP_MFP(inst),	\
				raster_image_cmd) +						\
				DT_INST_PROP(inst, width) / 8U * DT_INST_PROP(inst, height)];	\
	))											\
												\
	static struct display_generic_thermal_printer_data					\
		display_generic_thermal_printer_data_##inst = {					\
		.pixel_format = PIXEL_FORMAT_MONO10,						\
		IF_ENABLED(CONFIG_DISPLAY_GENERIC_THERMAL_PRINTER_BUFFERED, (			\
			.fb = display_generic_thermal_printer_fb_##inst,			\
			.blanked = true,							\
		))										\
	};											\
												\
	DEVICE_DT_INST_DEFINE(inst, display_generic_thermal_printer_init, NULL,			\
			      &display_generic_thermal_printer_data_##inst,			\
			      &display_generic_thermal_printer_config_##inst,			\
			      POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY,			\
			      &display_generic_thermal_printer_api);

DT_INST_FOREACH_STATUS_OKAY(DISPLAY_GENERIC_THERMAL_PRINTER_DEFINE)
