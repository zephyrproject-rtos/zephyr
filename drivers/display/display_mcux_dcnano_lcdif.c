/*
 * Copyright 2023-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_dcnano_lcdif

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>
#include <zephyr/linker/devicetree_regions.h>
#include <fsl_lcdif.h>
#ifdef CONFIG_HAS_MCUX_CACHE
#include <fsl_cache.h>
#endif


LOG_MODULE_REGISTER(display_mcux_dcnano_lcdif, CONFIG_DISPLAY_LOG_LEVEL);

#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
#define MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN (64)
#else
#define MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN (1)
#endif

/* The video layer */
#define MCUX_DCNANO_LCDIF_MAX_PLANES 1U

/* Longer than any frame: a frame done that does not come means the display is not running */
#define MCUX_DCNANO_LCDIF_FRAME_TIMEOUT K_MSEC(200)

/*
 * State of one hardware layer. Staging a layer only updates the staged
 * configuration and sets dirty; the commit programs the dirty layers
 * and, once the frame done shows the hardware loaded them, moves the staged
 * buffer to held.
 */
struct mcux_dcnano_lcdif_plane {
	/* Configuration the next commit programs; a NULL buf disables the layer */
	struct display_plane_config staged;
	/*
	 * Buffer the layer reads now. It must stay valid until a later commit
	 * replaces it; display_get_framebuffer() returns it for plane 0.
	 */
	const void *held;
	/* staged differs from what the hardware has; the next commit programs it */
	bool dirty;
};

struct mcux_dcnano_lcdif_config {
	LCDIF_Type *base;
	void (*irq_config_func)(const struct device *dev);
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	const struct gpio_dt_spec backlight_gpio;
	struct reset_dt_spec reset;
	lcdif_dpi_config_t dpi_config;
	/* Pointer to start of first framebuffer */
	uint8_t *fb_ptr;
};

struct mcux_dcnano_lcdif_data {
	/* Pixel format */
	pixel_format_t format;
	uint8_t *fb[CONFIG_MCUX_DCNANO_LCDIF_FB_NUM];
	lcdif_fb_config_t fb_config;
	/* Pixel format of the driver framebuffers and of display_write() */
	pixel_format_t pixel_format;
	uint8_t pixel_bytes;
	uint16_t pitch_bytes;
	struct k_sem sem;
	/* Number of bytes used for each framebuffer, changed when pixel format is changed. */
	uint32_t fb_bytes;
	/* Tracks index of next active driver framebuffer */
	uint8_t next_idx;
	/* The next framebuffer contains an unfinished partial update. */
	bool draw_pending;
	struct mcux_dcnano_lcdif_plane planes[MCUX_DCNANO_LCDIF_MAX_PLANES];
	/* Serializes writes, staging and commits across the threads driving the planes */
	struct k_mutex lock;
};

static void mcux_dcnano_lcdif_flush_rows(uint8_t *row, size_t row_bytes, size_t pitch_bytes,
					 uint16_t height)
{
#if defined(CONFIG_HAS_MCUX_CACHE) && defined(CONFIG_MCUX_DCNANO_LCDIF_MAINTAIN_CACHE)
	if (height > 0U) {
		CACHE64_CleanCacheByRange((uint32_t)row,
					  ((size_t)(height - 1U) * pitch_bytes) + row_bytes);
	}
#endif
}

static int mcux_dcnano_lcdif_hal_format(pixel_format_t fmt, lcdif_fb_config_t *fb)
{
	switch (fmt) {
	case PIXEL_FORMAT_RGB_565:
		fb->format = kLCDIF_PixelFormatRGB565;
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
		fb->inOrder = kLCDIF_PixelInputOrderARGB;
#endif
		break;
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
	case PIXEL_FORMAT_RGB_888:
		fb->format = kLCDIF_PixelFormatRGB888;
		fb->inOrder = kLCDIF_PixelInputOrderARGB;
		break;
	case PIXEL_FORMAT_BGR_888:
		fb->format = kLCDIF_PixelFormatRGB888;
		fb->inOrder = kLCDIF_PixelInputOrderABGR;
		break;
	case PIXEL_FORMAT_ARGB_8888:
		fb->format = kLCDIF_PixelFormatARGB8888;
		fb->inOrder = kLCDIF_PixelInputOrderARGB;
		break;
	case PIXEL_FORMAT_ABGR_8888:
		fb->format = kLCDIF_PixelFormatARGB8888;
		fb->inOrder = kLCDIF_PixelInputOrderABGR;
		break;
	case PIXEL_FORMAT_RGBA_8888:
		fb->format = kLCDIF_PixelFormatARGB8888;
		fb->inOrder = kLCDIF_PixelInputOrderRGBA;
		break;
	case PIXEL_FORMAT_BGRA_8888:
		fb->format = kLCDIF_PixelFormatARGB8888;
		fb->inOrder = kLCDIF_PixelInputOrderBGRA;
		break;
#else
	case PIXEL_FORMAT_ARGB_8888:
		/* The legacy layer ignores the alpha byte */
		fb->format = kLCDIF_PixelFormatXRGB8888;
		break;
#endif
	default:
		return -ENOTSUP;
	}

	return 0;
}

/*
 * Write the staged configuration of a plane to its layer registers: plane 0
 * is the video layer, plane N (N >= 1) the overlay layer N - 1 of the HAL,
 * whose overlay index starts at 0. A NULL buffer disables the layer. On the
 * DC8000 the registers are shadowed: the layer changes only at the frame
 * start after LCDIF_SetUpdateReady(), so a commit programs all dirty layers
 * first and they switch together.
 */
static void mcux_dcnano_lcdif_program_layer(const struct device *dev, uint8_t plane)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	struct mcux_dcnano_lcdif_data *data = dev->data;
	const struct display_plane_config *cfg = &data->planes[plane].staged;
	lcdif_fb_config_t fb_config = {0};
	uint32_t stride = 0U;

	if (cfg->buf != NULL) {
		(void)mcux_dcnano_lcdif_hal_format(cfg->pixel_format, &fb_config);
		fb_config.enable = true;
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
		fb_config.rotateFlipMode = kLCDIF_Rotate0;
		fb_config.topLeftX = cfg->x;
		fb_config.topLeftY = cfg->y;
		fb_config.width = cfg->desc.width;
		fb_config.height = cfg->desc.height;
#endif
		stride =
			cfg->desc.pitch * DISPLAY_BITS_PER_PIXEL(cfg->pixel_format) / BITS_PER_BYTE;
#if defined(CONFIG_HAS_MCUX_CACHE) && defined(CONFIG_MCUX_DCNANO_LCDIF_MAINTAIN_CACHE)
		CACHE64_CleanCacheByRange((uint32_t)cfg->buf, cfg->desc.buf_size);
#endif
		LCDIF_SetFrameBufferStride(config->base, 0, stride);
		LCDIF_SetFrameBufferAddr(config->base, 0, (uint32_t)cfg->buf);
	}
	LCDIF_SetFrameBufferConfig(config->base, 0, &fb_config);
}

/*
 * Program every dirty layer and wait for the end of the frame that loads
 * them: from then on the new buffers are read and the previous ones are free.
 * On the DC8000 the shadow registers are marked valid so that all layers load
 * at the same frame start.
 */
static int mcux_dcnano_lcdif_commit_locked(const struct device *dev)
{
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
	const struct mcux_dcnano_lcdif_config *config = dev->config;
#endif
	struct mcux_dcnano_lcdif_data *data = dev->data;
	bool any = false;
	int ret = 0;

	for (uint8_t i = 0; i < MCUX_DCNANO_LCDIF_MAX_PLANES; i++) {
		if (data->planes[i].dirty) {
			mcux_dcnano_lcdif_program_layer(dev, i);
			any = true;
		}
	}
	if (!any) {
		return 0;
	}

	k_sem_reset(&data->sem);
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
	LCDIF_Start(config->base);
	LCDIF_SetUpdateReady(config->base);
#endif

	if (k_sem_take(&data->sem, MCUX_DCNANO_LCDIF_FRAME_TIMEOUT) != 0) {
		LOG_ERR("No frame done: display not running");
		ret = -EIO;
	}

	for (uint8_t i = 0; i < MCUX_DCNANO_LCDIF_MAX_PLANES; i++) {
		struct mcux_dcnano_lcdif_plane *plane = &data->planes[i];

		if (plane->dirty) {
			plane->held = plane->staged.buf;
			plane->dirty = false;
		}
	}

	return ret;
}

/* A write stages plane 0 over the whole panel and commits it */
static int mcux_dcnano_lcdif_write(const struct device *dev, const uint16_t x, const uint16_t y,
				   const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	struct mcux_dcnano_lcdif_data *data = dev->data;
	uint32_t h_idx;
	struct mcux_dcnano_lcdif_plane *plane0 = &data->planes[0];
	const uint8_t *src;
	uint8_t *dst;
	uint8_t *row;
	int ret;

	__ASSERT((data->pixel_bytes * desc->pitch * desc->height) <= desc->buf_size,
		 "Input buffer too small");

	LOG_DBG("W=%d, H=%d @%d,%d", desc->width, desc->height, x, y);

	k_mutex_lock(&data->lock, K_FOREVER);

	plane0->staged = (struct display_plane_config){
		.desc = {.buf_size = data->fb_bytes,
			 .width = config->dpi_config.panelWidth,
			 .height = config->dpi_config.panelHeight,
			 .pitch = data->pitch_bytes / data->pixel_bytes},
		.pixel_format = data->pixel_format,
		.alpha = 255,
		.blend_mode = DISPLAY_BLEND_NONE,
	};

	if ((x == 0) && (y == 0) && (desc->width == config->dpi_config.panelWidth) &&
	    (desc->height == config->dpi_config.panelHeight) && (desc->pitch == desc->width) &&
	    ((data->pixel_bytes * desc->pitch) == data->pitch_bytes) &&
	    (((uintptr_t)buf % LCDIF_FB_ALIGN) == 0U)) {
		/* We can use the display buffer directly, without copying */
		LOG_DBG("Setting FB from %p->%p", (void *)plane0->held, (void *)buf);
		plane0->staged.buf = buf;
		plane0->staged.desc.buf_size = desc->buf_size;
		data->draw_pending = false;
	} else {
		/* We must use partial framebuffer copy */
		if (CONFIG_MCUX_DCNANO_LCDIF_FB_NUM == 0) {
			LOG_ERR("Partial or unaligned refresh requires driver framebuffers");
			k_mutex_unlock(&data->lock);
			return -ENOTSUP;
		} else if (!data->draw_pending && (plane0->held != NULL) &&
			   (plane0->held != data->fb[data->next_idx])) {
			/*
			 * Copy the entirety of the current framebuffer to new
			 * buffer, since we are changing the active buffer address
			 */
			src = plane0->held;
			dst = data->fb[data->next_idx];
			memcpy(dst, src, data->fb_bytes);

#if defined(CONFIG_HAS_MCUX_CACHE) && defined(CONFIG_MCUX_DCNANO_LCDIF_MAINTAIN_CACHE)
			CACHE64_CleanCacheByRange((uint32_t)dst, data->fb_bytes);
#endif
		}
		/* Write the display update to the active framebuffer */
		src = buf;
		row = data->fb[data->next_idx];
		row += data->pixel_bytes * x + (y * data->pitch_bytes);
		dst = row;

		for (h_idx = 0; h_idx < desc->height; h_idx++) {
			memcpy(dst, src, data->pixel_bytes * desc->width);
			src += data->pixel_bytes * desc->pitch;
			dst += data->pitch_bytes;
		}

		mcux_dcnano_lcdif_flush_rows(row, (size_t)data->pixel_bytes * desc->width,
					     data->pitch_bytes, desc->height);

		data->draw_pending = desc->frame_incomplete;
		if (data->draw_pending) {
			k_mutex_unlock(&data->lock);
			return 0;
		}

		LOG_DBG("Setting FB from %p->%p", (void *)plane0->held,
			(void *)data->fb[data->next_idx]);
		/* Set new active framebuffer */
		plane0->staged.buf = data->fb[data->next_idx];
	}
	plane0->dirty = true;

#if CONFIG_MCUX_DCNANO_LCDIF_FB_NUM != 0
	/* Update index of active framebuffer */
	data->next_idx = (data->next_idx + 1) % CONFIG_MCUX_DCNANO_LCDIF_FB_NUM;
#endif

	ret = mcux_dcnano_lcdif_commit_locked(dev);
	k_mutex_unlock(&data->lock);

	return ret;
}

static const pixel_format_t mcux_dcnano_lcdif_supported_pixel_formats[] = {
	PIXEL_FORMAT_RGB_565,
	PIXEL_FORMAT_ARGB_8888,
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
	PIXEL_FORMAT_RGB_888,
	PIXEL_FORMAT_BGR_888,
	PIXEL_FORMAT_ABGR_8888,
	PIXEL_FORMAT_RGBA_8888,
	PIXEL_FORMAT_BGRA_8888,
#endif
	0,
};

static void mcux_dcnano_lcdif_get_capabilities(const struct device *dev,
		struct display_capabilities *capabilities)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	struct mcux_dcnano_lcdif_data *data = dev->data;

	capabilities->y_resolution = config->dpi_config.panelHeight;
	capabilities->x_resolution = config->dpi_config.panelWidth;
	capabilities->supported_pixel_formats = mcux_dcnano_lcdif_supported_pixel_formats;
	capabilities->current_pixel_format = data->pixel_format;
	capabilities->current_orientation = DISPLAY_ORIENTATION_NORMAL;
}

static void *mcux_dcnano_lcdif_get_framebuffer(const struct device *dev)
{
	struct mcux_dcnano_lcdif_data *data = dev->data;

	return (void *)data->planes[0].held;
}

static int mcux_dcnano_lcdif_display_blanking_off(const struct device *dev)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;

	return gpio_pin_set_dt(&config->backlight_gpio, 1);
}

static int mcux_dcnano_lcdif_display_blanking_on(const struct device *dev)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;

	return gpio_pin_set_dt(&config->backlight_gpio, 0);
}

static int mcux_dcnano_lcdif_set_pixel_format(const struct device *dev,
					      const pixel_format_t pixel_format)
{
	struct mcux_dcnano_lcdif_data *data = dev->data;
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	uint8_t lowest_bit;
	uint32_t align_px;

	if (mcux_dcnano_lcdif_hal_format(pixel_format, &data->fb_config) != 0) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	data->pixel_format = pixel_format;
	data->pixel_bytes = DISPLAY_BITS_PER_PIXEL(pixel_format) / BITS_PER_BYTE;

	/*
	 * Update the pitch bytes and framebuffer size based on new pixel format,
	 * they will be used in pixel write.
	 */
	/* A whole number of pixels per line, as plane 0 takes its pitch in pixels */
	lowest_bit = data->pixel_bytes & (uint8_t)(~data->pixel_bytes + 1U);
	align_px = MAX(1U, MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN / lowest_bit);
	data->pitch_bytes = ROUND_UP(config->dpi_config.panelWidth, align_px) * data->pixel_bytes;
	data->fb_bytes = data->pitch_bytes * config->dpi_config.panelHeight;

	/* Update frame buffer pointer. */
	for (int i = 0; i < CONFIG_MCUX_DCNANO_LCDIF_FB_NUM; i++) {
		/* Record pointers to each driver framebuffer */
		data->fb[i] = config->fb_ptr + (data->fb_bytes * i);
	}
	data->planes[0].held = (CONFIG_MCUX_DCNANO_LCDIF_FB_NUM != 0) ? data->fb[0] : NULL;
	data->draw_pending = false;

	/* Clear the framebuffer since the frame size may be larger. */
	memset(config->fb_ptr, 0, data->fb_bytes * CONFIG_MCUX_DCNANO_LCDIF_FB_NUM);

	k_mutex_unlock(&data->lock);

	return 0;
}

static void mcux_dcnano_lcdif_isr(const struct device *dev)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	struct mcux_dcnano_lcdif_data *data = dev->data;
	uint32_t status;

	status = LCDIF_GetAndClearInterruptPendingFlags(config->base);

	if (0 != (status & kLCDIF_Display0FrameDoneInterrupt)) {
		k_sem_give(&data->sem);
	}
}

static int mcux_dcnano_lcdif_init(const struct device *dev)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	struct mcux_dcnano_lcdif_data *data = dev->data;
	int ret;

	if (config->clock_dev != NULL) {
		if (!device_is_ready(config->clock_dev)) {
			return -ENODEV;
		}

		ret = clock_control_on(config->clock_dev, config->clock_subsys);
		if (ret != 0) {
			return ret;
		}
	}

	ret = gpio_pin_configure_dt(&config->backlight_gpio, GPIO_OUTPUT_ACTIVE);
	if (ret) {
		return ret;
	}

	if (config->reset.dev != NULL) {
		if (!device_is_ready(config->reset.dev)) {
			LOG_ERR("reset controller not ready");
			return -ENODEV;
		}

		ret = reset_line_deassert_dt(&config->reset);
		if (ret != 0) {
			LOG_ERR("Failed to deassert reset line (%d)", ret);
			return ret;
		}
	}

	k_mutex_init(&data->lock);

	/* Convert pixel format from devicetree to the format used by HAL */
	ret = mcux_dcnano_lcdif_set_pixel_format(dev, data->format);
	if (ret) {
		return ret;
	}

	LCDIF_Init(config->base);

	LCDIF_DpiModeSetConfig(config->base, 0, &config->dpi_config);

#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
	lcdif_panel_config_t panel_config;

	LCDIF_PanelGetDefaultConfig(&panel_config);
	LCDIF_SetPanelConfig(config->base, 0, &panel_config);
#endif

	LCDIF_EnableInterrupts(config->base, kLCDIF_Display0FrameDoneInterrupt);
	config->irq_config_func(dev);

	k_sem_init(&data->sem, 1, 1);

	return 0;
}

static DEVICE_API(display, mcux_dcnano_lcdif_api) = {
	.blanking_on = mcux_dcnano_lcdif_display_blanking_on,
	.blanking_off = mcux_dcnano_lcdif_display_blanking_off,
	.set_pixel_format = mcux_dcnano_lcdif_set_pixel_format,
	.write = mcux_dcnano_lcdif_write,
	.get_capabilities = mcux_dcnano_lcdif_get_capabilities,
	.get_framebuffer = mcux_dcnano_lcdif_get_framebuffer,
};

/*
 * The initial bytes-per-pixel, pitch and frame buffer size. They can be changed
 * if pixel format is changed at runtime.
 */
#define MCUX_DCNANO_LCDIF_PIXEL_BYTES(n)					\
	(DISPLAY_BITS_PER_PIXEL(DT_INST_PROP(n, pixel_format)) / BITS_PER_BYTE)
#define MCUX_DCNANO_LCDIF_PITCH_BYTES(n)					\
	ROUND_UP((DT_INST_PROP(n, width) * MCUX_DCNANO_LCDIF_PIXEL_BYTES(n)),	\
	MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN)
#define MCUX_DCNANO_LCDIF_FB_SIZE(n) MCUX_DCNANO_LCDIF_PITCH_BYTES(n) *		\
	DT_INST_PROP(n, height)

/* Place the frame buffer in secondary RAM if specified, otherwise use default RAM */
#define MCUX_DCNANO_LCDIF_FB_PLACEMENT(n)						\
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, ext_ram),					\
	(Z_GENERIC_SECTION(LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(n, ext_ram)))),	\
	())

/* Use 4 Bpp to calculate the largest possible framebuffer size. */
#define MCUX_DCNANO_LCDIF_FRAMEBUFFER_DECL(n)					\
	MCUX_DCNANO_LCDIF_FB_PLACEMENT(n) static uint8_t			\
	__aligned(LCDIF_FB_ALIGN) mcux_dcnano_lcdif_frame_buffer_##n		\
	[CONFIG_MCUX_DCNANO_LCDIF_FB_NUM * DT_INST_PROP(n, height) *		\
	ROUND_UP((DT_INST_PROP(n, width) * 4U), MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN)]

#define MCUX_DCNANO_LCDIF_FRAMEBUFFER(n) mcux_dcnano_lcdif_frame_buffer_##n

#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
#define MCUX_DCNANO_LCDIF_FB_CONFIG(n)						\
		.fb_config = {							\
			.enable = true,						\
			.inOrder = kLCDIF_PixelInputOrderARGB,			\
			.rotateFlipMode = kLCDIF_Rotate0,			\
			.alpha.enable = false,					\
			.colorkey.enable = false,				\
			.topLeftX = 0U,						\
			.topLeftY = 0U,						\
			.width = DT_INST_PROP(n, width),			\
			.height = DT_INST_PROP(n, height),			\
		},
#else
#define MCUX_DCNANO_LCDIF_FB_CONFIG(n)						\
		.fb_config = {							\
			.enable = true,						\
			.enableGamma = false,					\
		},
#endif

#define MCUX_DCNANO_LCDIF_DEVICE_INIT(n)					\
	static void mcux_dcnano_lcdif_config_func_##n(const struct device *dev)	\
	{									\
		IRQ_CONNECT(DT_INST_IRQN(n),					\
			   DT_INST_IRQ(n, priority),				\
			   mcux_dcnano_lcdif_isr,				\
			   DEVICE_DT_INST_GET(n),				\
			   0);							\
		irq_enable(DT_INST_IRQN(n));					\
	}									\
	MCUX_DCNANO_LCDIF_FRAMEBUFFER_DECL(n);					\
	struct mcux_dcnano_lcdif_data mcux_dcnano_lcdif_data_##n = {		\
		MCUX_DCNANO_LCDIF_FB_CONFIG(n)					\
		.format = DT_INST_PROP(n, pixel_format),			\
		.next_idx = 0,							\
		.pixel_bytes = MCUX_DCNANO_LCDIF_PIXEL_BYTES(n),		\
		.pitch_bytes = MCUX_DCNANO_LCDIF_PITCH_BYTES(n),\
		.fb_bytes = MCUX_DCNANO_LCDIF_FB_SIZE(n),			\
	};									\
	struct mcux_dcnano_lcdif_config mcux_dcnano_lcdif_config_##n = {	\
		.base = (LCDIF_Type *) DT_INST_REG_ADDR(n),			\
		.irq_config_func = mcux_dcnano_lcdif_config_func_##n,		\
		.clock_dev = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, clocks),	\
			(DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n))), (NULL)),	\
		.clock_subsys = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, clocks),	\
			((clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, name)),	\
			((clock_control_subsys_t)0U)),				\
		.backlight_gpio = GPIO_DT_SPEC_INST_GET(n, backlight_gpios),	\
		.reset = RESET_DT_SPEC_INST_GET_OR(n, {0}),			\
		.dpi_config = {							\
			.panelWidth = DT_INST_PROP(n, width),			\
			.panelHeight = DT_INST_PROP(n, height),			\
			.hsw = DT_PROP(DT_INST_CHILD(n, display_timings),	\
					hsync_len),				\
			.hfp = DT_PROP(DT_INST_CHILD(n, display_timings),	\
					hfront_porch),				\
			.hbp = DT_PROP(DT_INST_CHILD(n, display_timings),	\
					hback_porch),				\
			.vsw = DT_PROP(DT_INST_CHILD(n, display_timings),	\
					vsync_len),				\
			.vfp = DT_PROP(DT_INST_CHILD(n, display_timings),	\
					vfront_porch),				\
			.vbp = DT_PROP(DT_INST_CHILD(n, display_timings),	\
					vback_porch),				\
			.polarityFlags = (DT_PROP(DT_INST_CHILD(n,		\
					display_timings), de_active) ?		\
					kLCDIF_DataEnableActiveHigh :		\
					kLCDIF_DataEnableActiveLow) |		\
					(DT_PROP(DT_INST_CHILD(n,		\
					display_timings), pixelclk_active) ?	\
					kLCDIF_DriveDataOnRisingClkEdge :	\
					kLCDIF_DriveDataOnFallingClkEdge) |	\
					(DT_PROP(DT_INST_CHILD(n,		\
					display_timings), hsync_active) ?	\
					kLCDIF_HsyncActiveHigh :		\
					kLCDIF_HsyncActiveLow) |		\
					(DT_PROP(DT_INST_CHILD(n,		\
					display_timings), vsync_active) ?	\
					kLCDIF_VsyncActiveHigh :		\
					kLCDIF_VsyncActiveLow),			\
			.format = DT_INST_ENUM_IDX(n, data_bus_width),		\
		},								\
		.fb_ptr = MCUX_DCNANO_LCDIF_FRAMEBUFFER(n),			\
	};									\
	DEVICE_DT_INST_DEFINE(n,						\
		&mcux_dcnano_lcdif_init,					\
		NULL,								\
		&mcux_dcnano_lcdif_data_##n,					\
		&mcux_dcnano_lcdif_config_##n,					\
		POST_KERNEL,							\
		CONFIG_DISPLAY_INIT_PRIORITY,					\
		&mcux_dcnano_lcdif_api);

DT_INST_FOREACH_STATUS_OKAY(MCUX_DCNANO_LCDIF_DEVICE_INIT)
