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

#define MCUX_DCNANO_LCDIF_FORMATS                                                                  \
	(PIXEL_FORMAT_RGB_565 | PIXEL_FORMAT_ARGB_8888 | PIXEL_FORMAT_RGB_888 |                    \
	 PIXEL_FORMAT_BGR_888 | PIXEL_FORMAT_ABGR_8888 | PIXEL_FORMAT_RGBA_8888 |                  \
	 PIXEL_FORMAT_BGRA_8888)

#define MCUX_DCNANO_LCDIF_BLEND_MODES                                                              \
	(DISPLAY_BLEND_NONE | DISPLAY_BLEND_COVERAGE | DISPLAY_BLEND_PREMULTIPLIED)
#else
#define MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN (1)

#define MCUX_DCNANO_LCDIF_FORMATS (PIXEL_FORMAT_RGB_565 | PIXEL_FORMAT_ARGB_8888)

#define MCUX_DCNANO_LCDIF_BLEND_MODES 0U
#endif

/* The video layer, plane 0, then the overlays stacked in this order over the background */
#define MCUX_DCNANO_LCDIF_NUM_PLANES (1U + CONFIG_MCUX_DCNANO_LCDIF_PLANE_NUM)

/* Layer size and position fields are 12-bit, the stride 17-bit */
#define MCUX_DCNANO_LCDIF_MAX_DIM    0xFFFU
#define MCUX_DCNANO_LCDIF_MAX_STRIDE 0x1FFFFU

/*
 * Pixels per line that make a line of @p bytes per pixel a multiple of
 * MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN bytes, the stride the layers read
 */
#define MCUX_DCNANO_LCDIF_WIDTH_ALIGN(bytes)                                                       \
	MAX(1U, (uint32_t)MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN / ((bytes) & (0U - (bytes))))

/* Line pitch in bytes of @p w pixels of @p bytes each: a whole number of aligned pixels */
#define MCUX_DCNANO_LCDIF_PITCH(w, bytes)                                                          \
	(ROUND_UP((w), MCUX_DCNANO_LCDIF_WIDTH_ALIGN(bytes)) * (bytes))

/*
 * Bytes of a driver framebuffer or plane buffer of @p w x @p h pixels: the
 * largest line pitch of the supported formats. 3 bytes per pixel needs a
 * coarser pixel alignment, so its pitch can exceed the 4 bytes per pixel one.
 */
#define MCUX_DCNANO_LCDIF_BUF_BYTES(w, h)                                                          \
	((h) * MAX(MCUX_DCNANO_LCDIF_PITCH((w), 4U), MCUX_DCNANO_LCDIF_PITCH((w), 3U)))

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
	/*
	 * Plane 0: held covers the panel in the driver format and line pitch, so
	 * a partial write can start from a copy of it
	 */
	bool held_drv_layout;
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
	/* Pixel format of the driver framebuffers and of display_write() */
	pixel_format_t format;
	uint8_t *fb[CONFIG_MCUX_DCNANO_LCDIF_FB_NUM];
	uint8_t pixel_bytes;
	uint16_t pitch_bytes;
	struct k_sem sem;
	/* Number of bytes used for each framebuffer, changed when pixel format is changed. */
	uint32_t fb_bytes;
	/* Tracks index of next active driver framebuffer */
	uint8_t next_idx;
	/* The next framebuffer contains an unfinished partial update. */
	bool draw_pending;
	struct mcux_dcnano_lcdif_plane planes[MCUX_DCNANO_LCDIF_NUM_PLANES];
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

#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
/*
 * Map the blend mode and plane alpha of an overlay onto the layer blend,
 * C = Fs x Cs + Fd x Cd, where the upper layer is the source:
 * - opaque: Fs = Ag, Fd = 1 - Ag, or no blend at all when Ag is 255;
 * - straight alpha: As'' = As x Ag, Fs = As'', Fd = 1 - As'';
 * - premultiplied: Fs = 1, Fd = 1 - As. The layer has one modified alpha for
 *   both factors, so a plane alpha below 255 cannot scale it.
 */
static int mcux_dcnano_lcdif_blend_config(const struct display_plane_config *cfg,
					  lcdif_layer_alpha_blend_config_t *blend)
{
	*blend = (lcdif_layer_alpha_blend_config_t){0};

	switch (cfg->blend_mode) {
	case DISPLAY_BLEND_NONE:
		if (cfg->alpha == 255U) {
			return 0;
		}
		blend->srcGlobalAlphaMode = kLCDIF_AlphaGlobal;
		break;
	case DISPLAY_BLEND_COVERAGE:
		blend->srcGlobalAlphaMode = kLCDIF_AlphaScaled;
		break;
	case DISPLAY_BLEND_PREMULTIPLIED:
		if (cfg->alpha != 255U) {
			return -ENOTSUP;
		}
		blend->enable = 1U;
		blend->srcGlobalAlphaMode = kLCDIF_AlphaLocal;
		blend->srcFactorMode = kLCDIF_AlphaFactorOne;
		blend->dstFactorMode = kLCDIF_AlphaFactorInversed;
		blend->useSrcAlpha = 1U;
		blend->srcGlobalAlpha = 255U;
		return 0;
	default:
		return -ENOTSUP;
	}

	blend->enable = 1U;
	blend->srcAlphaMode = kLCDIF_AlphaStraight;
	blend->srcFactorMode = kLCDIF_AlphaFactorStraight;
	blend->useSrcAlpha = 1U;
	blend->dstFactorMode = kLCDIF_AlphaFactorInversed;
	blend->useDstAlpha = 0U;
	blend->srcGlobalAlpha = cfg->alpha;

	return 0;
}
#endif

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
		if (plane != 0U) {
			(void)mcux_dcnano_lcdif_blend_config(cfg, &fb_config.alpha);
		}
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
	}

	if (plane == 0U) {
		if (cfg->buf != NULL) {
			LCDIF_SetFrameBufferStride(config->base, 0, stride);
			LCDIF_SetFrameBufferAddr(config->base, 0, (uint32_t)cfg->buf);
		}
		LCDIF_SetFrameBufferConfig(config->base, 0, &fb_config);
	} else {
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
		if (cfg->buf != NULL) {
			LCDIF_SetOverlayLayerStride(config->base, 0, stride, plane - 1U);
			LCDIF_SetOverlayLayerAddr(config->base, 0, (uint32_t)cfg->buf, plane - 1U);
		}
		LCDIF_SetOverlayLayerConfig(config->base, 0, &fb_config, plane - 1U);
#endif
	}
}

/*
 * Whether @p cfg covers the panel in the format and line pitch of the driver
 * framebuffers, the layout display_write() copies a frame from
 */
static bool mcux_dcnano_lcdif_drv_layout(const struct device *dev,
					 const struct display_plane_config *cfg)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	const struct mcux_dcnano_lcdif_data *data = dev->data;

	return cfg->buf != NULL && cfg->pixel_format == data->format && cfg->x == 0U &&
	       cfg->y == 0U && cfg->desc.width == config->dpi_config.panelWidth &&
	       cfg->desc.height == config->dpi_config.panelHeight &&
	       ((uint32_t)cfg->desc.pitch * data->pixel_bytes) == data->pitch_bytes;
}

/*
 * Program every dirty layer, then wait for the first frame done after that:
 * the frame it ends is the last one that reads the previous buffers, which
 * are then free, and the next frame reads the new ones. On the DC8000 the
 * layer registers are shadowed and marked valid, so all layers load at the
 * same vertical blank. Without a frame done nothing counts as applied: the
 * layers stay dirty, so the next commit programs them again and shows the
 * staged buffers, and the previous buffers stay held. The registers keep the
 * staged buffers, so a display that starts late can still load them: after
 * a failure the hardware may read either the held or the staged buffers.
 */
static int mcux_dcnano_lcdif_commit_locked(const struct device *dev)
{
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
	const struct mcux_dcnano_lcdif_config *config = dev->config;
#endif
	struct mcux_dcnano_lcdif_data *data = dev->data;
	bool any = false;

	for (uint8_t i = 0; i < MCUX_DCNANO_LCDIF_NUM_PLANES; i++) {
		if (data->planes[i].dirty) {
			mcux_dcnano_lcdif_program_layer(dev, i);
			any = true;
		}
	}
	if (!any) {
		return 0;
	}

#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
	LCDIF_Start(config->base);
	LCDIF_SetUpdateReady(config->base);
#endif
	/* Drop the frame dones given so far: a frame that ended before this did not load them */
	k_sem_reset(&data->sem);

	if (k_sem_take(&data->sem, MCUX_DCNANO_LCDIF_FRAME_TIMEOUT) != 0) {
		LOG_ERR("No frame done: display not running");
		return -EIO;
	}

	for (uint8_t i = 0; i < MCUX_DCNANO_LCDIF_NUM_PLANES; i++) {
		struct mcux_dcnano_lcdif_plane *plane = &data->planes[i];

		if (plane->dirty) {
			plane->held = plane->staged.buf;
			plane->held_drv_layout =
				(i == 0U) && mcux_dcnano_lcdif_drv_layout(dev, &plane->staged);
			plane->dirty = false;
		}
	}

	return 0;
}

/* MCUX_DCNANO_LCDIF_WIDTH_ALIGN() for @p fmt */
static uint8_t mcux_dcnano_lcdif_width_align(pixel_format_t fmt)
{
	return (uint8_t)MCUX_DCNANO_LCDIF_WIDTH_ALIGN(DISPLAY_BITS_PER_PIXEL(fmt) / BITS_PER_BYTE);
}

/* Bytes of each driver buffer, the size MCUX_DCNANO_LCDIF_FRAMEBUFFER_DECL() gives them */
static uint32_t mcux_dcnano_lcdif_plane_buf_bytes(const struct mcux_dcnano_lcdif_config *config)
{
	return MCUX_DCNANO_LCDIF_BUF_BYTES(config->dpi_config.panelWidth,
					   config->dpi_config.panelHeight);
}

/*
 * Driver buffer @p idx of @p plane, below CONFIG_MCUX_DCNANO_LCDIF_FB_NUM: a
 * driver framebuffer for plane 0, else one of the plane buffers of the overlay
 */
static uint8_t *mcux_dcnano_lcdif_drv_buf(const struct device *dev, uint8_t plane, uint32_t idx)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;

	return config->fb_ptr + ((((uint32_t)plane * CONFIG_MCUX_DCNANO_LCDIF_FB_NUM) + idx) *
				 mcux_dcnano_lcdif_plane_buf_bytes(config));
}

/*
 * Copy the pixels of @p cfg to @p dst with a line stride the layers can read,
 * and point @p staged at the copy
 */
static void mcux_dcnano_lcdif_copy_plane(uint8_t *dst, uint16_t dst_pitch,
					 const struct display_plane_config *cfg,
					 struct display_plane_config *staged)
{
	const uint8_t bytes = DISPLAY_BITS_PER_PIXEL(cfg->pixel_format) / BITS_PER_BYTE;
	const uint8_t *src = cfg->buf;
	const size_t src_stride = (size_t)cfg->desc.pitch * bytes;
	const size_t dst_stride = (size_t)dst_pitch * bytes;
	const size_t line_bytes = (size_t)cfg->desc.width * bytes;

	for (uint16_t h = 0U; h < cfg->desc.height; h++) {
		memcpy(dst + (h * dst_stride), src + (h * src_stride), line_bytes);
	}

	*staged = *cfg;
	staged->buf = dst;
	staged->desc.pitch = dst_pitch;
	staged->desc.buf_size = dst_stride * cfg->desc.height;
}

static int mcux_dcnano_lcdif_get_plane_capabilities(const struct device *dev, uint8_t plane,
						    struct display_plane_capabilities *caps)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;

	if (plane >= MCUX_DCNANO_LCDIF_NUM_PLANES) {
		return -EINVAL;
	}

	caps->supported_pixel_formats = MCUX_DCNANO_LCDIF_FORMATS;
	caps->supported_blend_modes = (plane == 0U) ? 0U : MCUX_DCNANO_LCDIF_BLEND_MODES;
	caps->max_width = config->dpi_config.panelWidth;
	caps->max_height = config->dpi_config.panelHeight;
	/*
	 * A plane whose lines the layer cannot read is copied to a driver buffer.
	 * Without one, the worst case over the formats: a 3-byte pixel needs the
	 * most pixels per line.
	 */
	caps->width_align = (CONFIG_MCUX_DCNANO_LCDIF_FB_NUM > 0)
				    ? 1U
				    : mcux_dcnano_lcdif_width_align(PIXEL_FORMAT_RGB_888);

	return 0;
}

static int mcux_dcnano_lcdif_set_plane(const struct device *dev, uint8_t plane,
				       const struct display_plane_config *cfg)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	struct mcux_dcnano_lcdif_data *data = dev->data;
	const struct display_buffer_descriptor *desc = &cfg->desc;
	const bool has_layers = DT_INST_ENUM_HAS_VALUE(0, version, dc8000);
	lcdif_fb_config_t fb_config;
	bool in_place = true;
	uint16_t copy_pitch = 0U;
	uint32_t copy_bytes = 0U;
	uint32_t idx = 0U;
	uint32_t stride;
	int ret = 0;

	if (plane >= MCUX_DCNANO_LCDIF_NUM_PLANES) {
		LOG_WRN("Plane %u not supported (%u planes)", plane,
			MCUX_DCNANO_LCDIF_NUM_PLANES);
		return -EINVAL;
	}

	if (cfg->buf != NULL) {
		if (mcux_dcnano_lcdif_hal_format(cfg->pixel_format, &fb_config) != 0) {
			return -ENOTSUP;
		}
#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
		if (plane != 0U && mcux_dcnano_lcdif_blend_config(cfg, &fb_config.alpha) != 0) {
			return -ENOTSUP;
		}
#endif

		stride = (uint32_t)desc->pitch * DISPLAY_BITS_PER_PIXEL(cfg->pixel_format) /
			 BITS_PER_BYTE;
		if (desc->width == 0U || desc->height == 0U || desc->pitch < desc->width ||
		    desc->width > MCUX_DCNANO_LCDIF_MAX_DIM ||
		    desc->height > MCUX_DCNANO_LCDIF_MAX_DIM ||
		    cfg->x + desc->width > config->dpi_config.panelWidth ||
		    cfg->y + desc->height > config->dpi_config.panelHeight ||
		    desc->buf_size < stride * desc->height) {
			return -EINVAL;
		}

		/* The layer reads lines of a multiple of 64 bytes from an aligned address */
		in_place = stride <= MCUX_DCNANO_LCDIF_MAX_STRIDE &&
			   (stride % MCUX_DCNANO_LCDIF_FB_PITCH_ALIGN) == 0U &&
			   ((uintptr_t)cfg->buf % LCDIF_FB_ALIGN) == 0U;
		if (!in_place) {
			if (CONFIG_MCUX_DCNANO_LCDIF_FB_NUM == 0) {
				return -EINVAL;
			}
			copy_pitch = ROUND_UP(desc->width,
					      mcux_dcnano_lcdif_width_align(cfg->pixel_format));
			copy_bytes = (uint32_t)copy_pitch *
				     DISPLAY_BITS_PER_PIXEL(cfg->pixel_format) / BITS_PER_BYTE *
				     desc->height;
		}

		/* The legacy layer has no position or size: it covers the panel */
		if (!has_layers &&
		    (cfg->x != 0U || cfg->y != 0U || desc->width != config->dpi_config.panelWidth ||
		     desc->height != config->dpi_config.panelHeight)) {
			return -EINVAL;
		}
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (plane == 0U) {
		/* A partial frame in progress is replaced: the next write starts over */
		data->draw_pending = false;
	}
	if (in_place) {
		data->planes[plane].staged = *cfg;
		data->planes[plane].dirty = true;
	} else if (copy_bytes > mcux_dcnano_lcdif_plane_buf_bytes(config)) {
		ret = -EINVAL;
	} else {
		/* A buffer the layer does not read, else the one it reads: the copy can tear */
		for (uint32_t i = 0U; i < CONFIG_MCUX_DCNANO_LCDIF_FB_NUM; i++) {
			if (mcux_dcnano_lcdif_drv_buf(dev, plane, i) != data->planes[plane].held) {
				idx = i;
				break;
			}
		}
		mcux_dcnano_lcdif_copy_plane(mcux_dcnano_lcdif_drv_buf(dev, plane, idx), copy_pitch,
					     cfg, &data->planes[plane].staged);
		data->planes[plane].dirty = true;
		if (plane == 0U && CONFIG_MCUX_DCNANO_LCDIF_FB_NUM == 2) {
			/* The next partial write goes to the other framebuffer */
			data->next_idx = (idx == 0U) ? 1U : 0U;
		}
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static int mcux_dcnano_lcdif_commit(const struct device *dev)
{
	struct mcux_dcnano_lcdif_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = mcux_dcnano_lcdif_commit_locked(dev);
	k_mutex_unlock(&data->lock);

	return ret;
}

/* A write stages plane 0 over the whole panel and commits it with the other staged planes */
static int mcux_dcnano_lcdif_write(const struct device *dev, const uint16_t x,
			     const uint16_t y,
			     const struct display_buffer_descriptor *desc,
			     const void *buf)
{
	const struct mcux_dcnano_lcdif_config *config = dev->config;
	struct mcux_dcnano_lcdif_data *data = dev->data;
	uint32_t h_idx;
	struct mcux_dcnano_lcdif_plane *plane0 = &data->planes[0];
	/* Copied to plane 0 only once the write is accepted, so a rejected one stages nothing */
	struct display_plane_config staged;
	const uint8_t *base;
	bool base_drv_layout;
	const uint8_t *src;
	uint8_t *dst;
	uint8_t *row;
	int ret;

	__ASSERT((data->pixel_bytes * desc->pitch * desc->height) <= desc->buf_size,
		 "Input buffer too small");

	LOG_DBG("W=%d, H=%d @%d,%d", desc->width, desc->height, x, y);

	k_mutex_lock(&data->lock, K_FOREVER);

	staged = (struct display_plane_config){
		.desc = {.buf_size = data->fb_bytes,
			 .width = config->dpi_config.panelWidth,
			 .height = config->dpi_config.panelHeight,
			 .pitch = data->pitch_bytes / data->pixel_bytes},
		.pixel_format = data->format,
		.alpha = 255,
		.blend_mode = DISPLAY_BLEND_NONE,
	};

	if ((x == 0) && (y == 0) && (desc->width == config->dpi_config.panelWidth) &&
	    (desc->height == config->dpi_config.panelHeight) && (desc->pitch == desc->width) &&
	    ((data->pixel_bytes * desc->pitch) == data->pitch_bytes) &&
	    (((uintptr_t)buf % LCDIF_FB_ALIGN) == 0U)) {
		/* We can use the display buffer directly, without copying */
		LOG_DBG("Setting FB from %p->%p", (void *)plane0->held, (void *)buf);
		staged.buf = buf;
		staged.desc.buf_size = desc->buf_size;
		data->draw_pending = false;
	} else {
		/* We must use partial framebuffer copy */
		if (CONFIG_MCUX_DCNANO_LCDIF_FB_NUM == 0) {
			LOG_ERR("Partial or unaligned refresh requires driver framebuffers");
			k_mutex_unlock(&data->lock);
			return -ENOTSUP;
		}
		/*
		 * The first write of a frame starts from the frame the next
		 * commit shows: the staged one if plane 0 is dirty, for example
		 * after a failed commit, else the held one. The next writes of
		 * the frame add to it.
		 */
		dst = data->fb[data->next_idx];
		if (!data->draw_pending) {
			if (plane0->dirty) {
				base = plane0->staged.buf;
				base_drv_layout =
					mcux_dcnano_lcdif_drv_layout(dev, &plane0->staged);
			} else {
				base = plane0->held;
				base_drv_layout = plane0->held_drv_layout;
			}
			if (!base_drv_layout) {
				/*
				 * Plane 0 is disabled or reads a buffer of another
				 * size, format or pitch: start from a cleared frame
				 */
				memset(dst, 0, data->fb_bytes);
			} else if (base != dst) {
				/*
				 * Copy the entirety of the current framebuffer to new
				 * buffer, since we are changing the active buffer address
				 */
				memcpy(dst, base, data->fb_bytes);
			}
#if defined(CONFIG_HAS_MCUX_CACHE) && defined(CONFIG_MCUX_DCNANO_LCDIF_MAINTAIN_CACHE)
			CACHE64_CleanCacheByRange((uint32_t)dst, data->fb_bytes);
#endif
		}
		/* Write the display update to the active framebuffer */
		src = buf;
		row = dst + data->pixel_bytes * x + (y * data->pitch_bytes);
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
			/* Not the last write of the frame: plane 0 stays as it is */
			k_mutex_unlock(&data->lock);
			return 0;
		}

		LOG_DBG("Setting FB from %p->%p", (void *)plane0->held,
			(void *)data->fb[data->next_idx]);
		/* Set new active framebuffer */
		staged.buf = data->fb[data->next_idx];
	}
	plane0->staged = staged;
	plane0->dirty = true;

#if CONFIG_MCUX_DCNANO_LCDIF_FB_NUM != 0
	/*
	 * Update index of active framebuffer. It moves on even if the commit
	 * fails: the registers point at the staged framebuffer, which the
	 * hardware may still load, so the next write must not fill it in place.
	 */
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
	capabilities->current_pixel_format = data->format;
	capabilities->current_orientation = DISPLAY_ORIENTATION_NORMAL;
	capabilities->num_planes = MCUX_DCNANO_LCDIF_NUM_PLANES;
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
	lcdif_fb_config_t fb_config;

	if (mcux_dcnano_lcdif_hal_format(pixel_format, &fb_config) != 0) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	data->format = pixel_format;
	data->pixel_bytes = DISPLAY_BITS_PER_PIXEL(pixel_format) / BITS_PER_BYTE;

	/*
	 * Update the pitch bytes and framebuffer size based on new pixel format,
	 * they will be used in pixel write.
	 */
	/* A whole number of pixels per line, as plane 0 takes its pitch in pixels */
	data->pitch_bytes =
		MCUX_DCNANO_LCDIF_PITCH(config->dpi_config.panelWidth, data->pixel_bytes);
	data->fb_bytes = data->pitch_bytes * config->dpi_config.panelHeight;

	/*
	 * Each framebuffer starts at its own slot of the largest size over the
	 * formats, so display_set_plane() can copy plane 0 in any format
	 */
	for (int i = 0; i < CONFIG_MCUX_DCNANO_LCDIF_FB_NUM; i++) {
		data->fb[i] = mcux_dcnano_lcdif_drv_buf(dev, 0U, i);
	}
	data->planes[0].held = (CONFIG_MCUX_DCNANO_LCDIF_FB_NUM != 0) ? data->fb[0] : NULL;
	data->planes[0].held_drv_layout = (CONFIG_MCUX_DCNANO_LCDIF_FB_NUM != 0);
	data->draw_pending = false;

	/* Clear the framebuffers since the frame size may be larger. */
	memset(config->fb_ptr, 0,
	       mcux_dcnano_lcdif_plane_buf_bytes(config) * CONFIG_MCUX_DCNANO_LCDIF_FB_NUM);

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

#if CONFIG_MCUX_DCNANO_LCDIF_FB_NUM != 0
	/*
	 * Show the first driver framebuffer from the start. Otherwise the layer
	 * registers stay untouched until the first write or commit. Without a
	 * driver framebuffer the layer has no address yet: the first write
	 * enables it.
	 */
	if (IS_ENABLED(CONFIG_MCUX_DCNANO_LCDIF_START_ON_INIT)) {
		data->planes[0].staged = (struct display_plane_config){
			.buf = data->fb[0],
			.desc = {.buf_size = data->fb_bytes,
				 .width = config->dpi_config.panelWidth,
				 .height = config->dpi_config.panelHeight,
				 .pitch = data->pitch_bytes / data->pixel_bytes},
			.pixel_format = data->format,
			.alpha = 255,
			.blend_mode = DISPLAY_BLEND_NONE,
		};
		mcux_dcnano_lcdif_program_layer(dev, 0);
		data->planes[0].held = data->fb[0];
	}
#endif

#if DT_INST_ENUM_HAS_VALUE(0, version, dc8000)
	/* With no layer enabled the display scans out its background color */
	if (IS_ENABLED(CONFIG_MCUX_DCNANO_LCDIF_START_ON_INIT)) {
		LCDIF_Start(config->base);
		if (CONFIG_MCUX_DCNANO_LCDIF_FB_NUM != 0) {
			LCDIF_SetUpdateReady(config->base);
		}
	}
#endif

	return 0;
}

static DEVICE_API(display, mcux_dcnano_lcdif_api) = {
	.blanking_on = mcux_dcnano_lcdif_display_blanking_on,
	.blanking_off = mcux_dcnano_lcdif_display_blanking_off,
	.set_pixel_format = mcux_dcnano_lcdif_set_pixel_format,
	.write = mcux_dcnano_lcdif_write,
	.get_capabilities = mcux_dcnano_lcdif_get_capabilities,
	.get_framebuffer = mcux_dcnano_lcdif_get_framebuffer,
	.get_plane_capabilities = mcux_dcnano_lcdif_get_plane_capabilities,
	.set_plane = mcux_dcnano_lcdif_set_plane,
	.commit = mcux_dcnano_lcdif_commit,
};

/*
 * The initial bytes-per-pixel, pitch and frame buffer size. They can be changed
 * if pixel format is changed at runtime.
 */
#define MCUX_DCNANO_LCDIF_PIXEL_BYTES(n)					\
	(DISPLAY_BITS_PER_PIXEL(DT_INST_PROP(n, pixel_format)) / BITS_PER_BYTE)
#define MCUX_DCNANO_LCDIF_PITCH_BYTES(n)					\
	MCUX_DCNANO_LCDIF_PITCH(DT_INST_PROP(n, width), MCUX_DCNANO_LCDIF_PIXEL_BYTES(n))
#define MCUX_DCNANO_LCDIF_FB_SIZE(n) MCUX_DCNANO_LCDIF_PITCH_BYTES(n) *		\
	DT_INST_PROP(n, height)

/* Place the frame buffer in secondary RAM if specified, otherwise use default RAM */
#define MCUX_DCNANO_LCDIF_FB_PLACEMENT(n)						\
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, ext_ram),					\
	(Z_GENERIC_SECTION(LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(n, ext_ram)))),	\
	())

/* The largest framebuffer size over the supported formats */
#define MCUX_DCNANO_LCDIF_BUF_MAX_BYTES(n)				\
	MCUX_DCNANO_LCDIF_BUF_BYTES(DT_INST_PROP(n, width), DT_INST_PROP(n, height))

/*
 * CONFIG_MCUX_DCNANO_LCDIF_FB_NUM driver buffers per plane, back to back.
 */
#define MCUX_DCNANO_LCDIF_FRAMEBUFFER_DECL(n)					\
	MCUX_DCNANO_LCDIF_FB_PLACEMENT(n) static uint8_t			\
	__aligned(LCDIF_FB_ALIGN) mcux_dcnano_lcdif_frame_buffer_##n		\
	[MCUX_DCNANO_LCDIF_NUM_PLANES * CONFIG_MCUX_DCNANO_LCDIF_FB_NUM *	\
	 MCUX_DCNANO_LCDIF_BUF_MAX_BYTES(n)]

#define MCUX_DCNANO_LCDIF_FRAMEBUFFER(n) mcux_dcnano_lcdif_frame_buffer_##n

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
