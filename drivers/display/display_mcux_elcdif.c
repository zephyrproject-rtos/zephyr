/*
 * Copyright 2019-24, NXP
 * Copyright (c) 2022, Basalte bv
 * Copyright (c) 2026, Psicontrol N.V
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_imx_elcdif

#include <zephyr/drivers/display.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <fsl_elcdif.h>

#ifdef CONFIG_HAS_MCUX_CACHE
#include <fsl_cache.h>
#endif

#ifdef CONFIG_MCUX_ELCDIF_PXP
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_mcux_pxp.h>
#endif

#include <zephyr/logging/log.h>
#include <zephyr/irq.h>

LOG_MODULE_REGISTER(display_mcux_elcdif, CONFIG_DISPLAY_LOG_LEVEL);

/* Define the heap size. 512 bytes of padding are included for kernel heap structures */
K_HEAP_DEFINE(display_heap, CONFIG_MCUX_ELCDIF_FB_NUM * CONFIG_MCUX_ELCDIF_FB_SIZE + 512);

static const uint32_t supported_fmts =
	PIXEL_FORMAT_RGB_565 | PIXEL_FORMAT_XRGB_8888 | PIXEL_FORMAT_RGB_888;
static const pixel_format_t mcux_elcdif_supported_pixel_formats[] = {
	PIXEL_FORMAT_RGB_565,
	PIXEL_FORMAT_XRGB_8888,
	PIXEL_FORMAT_RGB_888,
	0,
};

struct mcux_elcdif_config {
	LCDIF_Type *base;
	void (*irq_config_func)(const struct device *dev);
	elcdif_rgb_mode_config_t rgb_mode;
	const struct pinctrl_dev_config *pincfg;
	const struct gpio_dt_spec backlight_gpio;
	const struct device *pxp;
};

struct mcux_elcdif_cb_data {
	const struct device *dev;
	display_event_cb_t cb_fn;
	void *user_data;
	uint32_t event_mask;
	bool in_isr;
	uint32_t out_reg_handle;
};

struct mcux_elcdif_data {
	/* Pointer to active framebuffer (could belong to the app) */
	const uint8_t *active_fb;
	/* Pointers to driver allocated framebuffers */
	uint8_t *fb[CONFIG_MCUX_ELCDIF_FB_NUM];
	pixel_format_t pixel_format;
	size_t pixel_bytes;
	size_t fb_bytes;
	elcdif_rgb_mode_config_t rgb_mode;
	struct k_sem sem;
	struct k_sem cb_sem;
	struct mcux_elcdif_cb_data cb;
	/* Tracks index of next active driver framebuffer */
	uint8_t next_idx;
	/* Last partial update written into a driver framebuffer */
	struct {
		uint16_t x;
		uint16_t y;
		uint16_t w;
		uint16_t h;
	} last_update;
	/* The other driver framebuffer misses exactly last_update */
	bool last_update_valid;
#ifndef CONFIG_MCUX_ELCDIF_START_ON_INIT
	bool running;
#endif
#ifdef CONFIG_MCUX_ELCDIF_PXP
	/* Given to when PXP completes operation */
	struct k_sem pxp_done;
#endif
};

#ifdef CONFIG_MCUX_ELCDIF_PXP
static void mcux_elcdif_pxp_callback(const struct device *dma_dev, void *user_data,
				     uint32_t channel, int ret)
{
	struct mcux_elcdif_data *data = user_data;

	k_sem_give(&data->pxp_done);
}
#endif /* CONFIG_MCUX_ELCDIF_PXP */

static int mcux_elcdif_write(const struct device *dev, const uint16_t x, const uint16_t y,
			     const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct mcux_elcdif_config *config = dev->config;
	struct mcux_elcdif_data *dev_data = dev->data;
	int h_idx;
	const uint8_t *src;
	uint8_t *dst;
	int ret = 0;
	bool full_fb = false;

	__ASSERT((dev_data->pixel_bytes * desc->pitch * desc->height) <= desc->buf_size,
		 "Input buffer too small");

	LOG_DBG("W=%d, H=%d, @%d,%d", desc->width, desc->height, x, y);

	if ((x == 0) && (y == 0) && (desc->width == config->rgb_mode.panelWidth) &&
	    (desc->height == config->rgb_mode.panelHeight) && (desc->pitch == desc->width)) {
		/* We can use the display buffer directly, no need to copy it */
		LOG_DBG("Setting FB from %p->%p", (void *)dev_data->active_fb, (void *)buf);
		dev_data->active_fb = buf;
		dev_data->last_update_valid = false;
		full_fb = true;
	} else if ((x == 0) && (y == 0) && (desc->width == config->rgb_mode.panelHeight) &&
		   (desc->height == config->rgb_mode.panelWidth) && (desc->pitch == desc->width) &&
		   IS_ENABLED(CONFIG_MCUX_ELCDIF_PXP)) {
		/* With the PXP, we can rotate this display buffer to align
		 * with output dimensions
		 */
		LOG_DBG("Setting FB from %p->%p", (void *)dev_data->active_fb, (void *)buf);
		dev_data->active_fb = buf;
		dev_data->last_update_valid = false;
		full_fb = true;
	} else {
		/* We must use partial framebuffer copy */
		const size_t stride = dev_data->pixel_bytes * config->rgb_mode.panelWidth;
		/* Rows of the next framebuffer touched below, to clean from the cache */
		uint16_t rows_y = y;
		uint16_t rows_end = y + desc->height;

		if (CONFIG_MCUX_ELCDIF_FB_NUM == 0) {
			LOG_ERR("Partial display refresh requires driver framebuffers");
			return -ENOTSUP;
		} else if (dev_data->active_fb != dev_data->fb[dev_data->next_idx]) {
			/*
			 * The next buffer must first catch up with the active one,
			 * since we will change the active buffer address. When the
			 * active one is a driver buffer, the next one only misses
			 * the last update written into it: copy that rectangle.
			 */
			src = dev_data->active_fb;
			dst = dev_data->fb[dev_data->next_idx];
			if (dev_data->last_update_valid) {
				const size_t off =
					dev_data->pixel_bytes *
					(dev_data->last_update.y * config->rgb_mode.panelWidth +
					 dev_data->last_update.x);
				const size_t len = dev_data->pixel_bytes * dev_data->last_update.w;

				src += off;
				dst += off;
				for (h_idx = 0; h_idx < dev_data->last_update.h; h_idx++) {
					memcpy(dst, src, len);
					src += stride;
					dst += stride;
				}
				rows_y = MIN(rows_y, dev_data->last_update.y);
				rows_end = MAX(rows_end,
					       dev_data->last_update.y + dev_data->last_update.h);
			} else {
				memcpy(dst, src, dev_data->fb_bytes);
				rows_y = 0;
				rows_end = config->rgb_mode.panelHeight;
			}
		}
		/* Now, write the display update into active framebuffer */
		src = buf;
		dst = dev_data->fb[dev_data->next_idx];
		dst += dev_data->pixel_bytes * (y * config->rgb_mode.panelWidth + x);

		for (h_idx = 0; h_idx < desc->height; h_idx++) {
			memcpy(dst, src, dev_data->pixel_bytes * desc->width);
			src += dev_data->pixel_bytes * desc->pitch;
			dst += stride;
		}

		dev_data->last_update.x = x;
		dev_data->last_update.y = y;
		dev_data->last_update.w = desc->width;
		dev_data->last_update.h = desc->height;
		dev_data->last_update_valid = true;

		LOG_DBG("Setting FB from %p->%p", (void *)dev_data->active_fb,
			(void *)dev_data->fb[dev_data->next_idx]);
		/* Set new active framebuffer */
		dev_data->active_fb = dev_data->fb[dev_data->next_idx];

#ifdef CONFIG_HAS_MCUX_CACHE
		/* Only the rows written above are dirty in the cache */
		DCACHE_CleanByRange((uint32_t)dev_data->active_fb + rows_y * stride,
				    (rows_end - rows_y) * stride);
#endif
	}

#ifdef CONFIG_HAS_MCUX_CACHE
	if (full_fb) {
		DCACHE_CleanByRange((uint32_t)dev_data->active_fb, dev_data->fb_bytes);
	}
#endif

#ifdef CONFIG_MCUX_ELCDIF_PXP
	if (full_fb) {
		/* Configure PXP using DMA API, and rotate/flip frame */
		struct dma_config pxp_dma = {0};
		struct dma_block_config pxp_block = {0};

		/* Source buffer is input to display_write, we will
		 * place modified output into a driver framebuffer.
		 */
		dev_data->active_fb = dev_data->fb[dev_data->next_idx];
		pxp_block.source_address = (uint32_t)buf;
		pxp_block.dest_address = (uint32_t)dev_data->active_fb;
		pxp_block.block_size = desc->buf_size;

		/* DMA slot sets pixel format and rotation angle */
		if (dev_data->pixel_format == PIXEL_FORMAT_RGB_565) {
			pxp_dma.dma_slot = DMA_MCUX_PXP_FMT(DMA_MCUX_PXP_FMT_RGB565);
		} else if (dev_data->pixel_format == PIXEL_FORMAT_RGB_888) {
			pxp_dma.dma_slot = DMA_MCUX_PXP_FMT(DMA_MCUX_PXP_FMT_RGB888);
		} else if (dev_data->pixel_format == PIXEL_FORMAT_XRGB_8888) {
			pxp_dma.dma_slot = DMA_MCUX_PXP_FMT(DMA_MCUX_PXP_FMT_ARGB8888);
		} else {
			/* Cannot rotate */
			return -ENOTSUP;
		}
		if (IS_ENABLED(CONFIG_MCUX_ELCDIF_PXP_ROTATE_90)) {
			pxp_dma.dma_slot |= DMA_MCUX_PXP_CMD(DMA_MCUX_PXP_CMD_ROTATE_90);
		} else if (IS_ENABLED(CONFIG_MCUX_ELCDIF_PXP_ROTATE_180)) {
			pxp_dma.dma_slot |= DMA_MCUX_PXP_CMD(DMA_MCUX_PXP_CMD_ROTATE_180);
		} else if (IS_ENABLED(CONFIG_MCUX_ELCDIF_PXP_ROTATE_270)) {
			pxp_dma.dma_slot |= DMA_MCUX_PXP_CMD(DMA_MCUX_PXP_CMD_ROTATE_270);
		} else {
			pxp_dma.dma_slot |= DMA_MCUX_PXP_CMD(DMA_MCUX_PXP_CMD_ROTATE_0);
		}

		/* DMA linked_channel sets the flip direction */
		if (IS_ENABLED(CONFIG_MCUX_ELCDIF_PXP_FLIP_HORIZONTAL)) {
			pxp_dma.linked_channel |= DMA_MCUX_PXP_FLIP(DMA_MCUX_PXP_FLIP_HORIZONTAL);
		} else if (IS_ENABLED(CONFIG_MCUX_ELCDIF_PXP_FLIP_VERTICAL)) {
			pxp_dma.linked_channel |= DMA_MCUX_PXP_FLIP(DMA_MCUX_PXP_FLIP_VERTICAL);
		} else if (IS_ENABLED(CONFIG_MCUX_ELCDIF_PXP_FLIP_BOTH)) {
			pxp_dma.linked_channel |= DMA_MCUX_PXP_FLIP(DMA_MCUX_PXP_FLIP_BOTH);
		} else {
			pxp_dma.linked_channel |= DMA_MCUX_PXP_FLIP(DMA_MCUX_PXP_FLIP_DISABLE);
		}

		pxp_dma.channel_direction = MEMORY_TO_MEMORY;
		pxp_dma.source_data_size = desc->width * dev_data->pixel_bytes;
		pxp_dma.dest_data_size = config->rgb_mode.panelWidth * dev_data->pixel_bytes;
		/* Burst lengths are heights of source/dest buffer in pixels */
		pxp_dma.source_burst_length = desc->height;
		pxp_dma.dest_burst_length = config->rgb_mode.panelHeight;
		pxp_dma.head_block = &pxp_block;
		pxp_dma.dma_callback = mcux_elcdif_pxp_callback;
		pxp_dma.user_data = dev_data;

		ret = dma_config(config->pxp, 0, &pxp_dma);
		if (ret < 0) {
			return ret;
		}
		ret = dma_start(config->pxp, 0);
		if (ret < 0) {
			return ret;
		}
		k_sem_take(&dev_data->pxp_done, K_FOREVER);
	} else {
		LOG_WRN("PXP rotation/flip will not work correctly unless a full sized "
			"framebuffer is provided");
	}
#endif /* CONFIG_MCUX_ELCDIF_PXP */

	/* Queue next framebuffer */
	ELCDIF_SetNextBufferAddr(config->base, (uint32_t)dev_data->active_fb);

#if CONFIG_MCUX_ELCDIF_FB_NUM != 0
	/* Update index of active framebuffer */
	dev_data->next_idx = (dev_data->next_idx + 1) % CONFIG_MCUX_ELCDIF_FB_NUM;
#endif

#ifndef CONFIG_MCUX_ELCDIF_START_ON_INIT
	if (unlikely(!dev_data->running)) {
		ELCDIF_RgbModeStart(config->base);
		dev_data->running = true;
	}
#endif

	/* Enable frame buffer completion interrupt, as well as VSync edge and Tx FIFO underflow */
	ELCDIF_EnableInterrupts(config->base, kELCDIF_CurFrameDoneInterruptEnable |
						      kELCDIF_VsyncEdgeInterruptEnable |
						      kELCDIF_TxFifoUnderflowInterruptEnable);
	/* Wait for frame send to complete */
	k_sem_take(&dev_data->sem, K_FOREVER);
	return ret;
}

static void *mcux_elcdif_get_framebuffer(const struct device *dev)
{
	const struct mcux_elcdif_data *dev_data = dev->data;

	/* Double cast to get around the const qualifier
	 * In the case that active_fb has been assigned from the app's buffer
	 * in mcux_elcdif_write, the pointer already belongs to the app.
	 */
	return ((void *)((uint32_t)dev_data->active_fb));
}

static int mcux_elcdif_display_blanking_off(const struct device *dev)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(backlight_gpios)
	const struct mcux_elcdif_config *config = dev->config;
	if (config->backlight_gpio.port) {
		return gpio_pin_set_dt(&config->backlight_gpio, 1);
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(backlight_gpios) */

	return -ENOSYS;
}

static int mcux_elcdif_display_blanking_on(const struct device *dev)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(backlight_gpios)
	const struct mcux_elcdif_config *config = dev->config;
	if (config->backlight_gpio.port) {
		return gpio_pin_set_dt(&config->backlight_gpio, 0);
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(backlight_gpios) */

	return -ENOSYS;
}

static int mcux_elcdif_set_pixel_format(const struct device *dev,
					const pixel_format_t pixel_format)
{
	struct mcux_elcdif_data *dev_data = dev->data;
	const struct mcux_elcdif_config *config = dev->config;

	if (!(pixel_format & supported_fmts)) {
		LOG_ERR("Unsupported pixel format");
		return -ENOTSUP;
	}

	dev_data->pixel_format = pixel_format;
	dev_data->pixel_bytes = DISPLAY_BITS_PER_PIXEL(pixel_format) / BITS_PER_BYTE;
	dev_data->fb_bytes =
		config->rgb_mode.panelWidth * config->rgb_mode.panelHeight * dev_data->pixel_bytes;

	for (int i = 0; i < CONFIG_MCUX_ELCDIF_FB_NUM; i++) {
		k_heap_free(&display_heap, dev_data->fb[i]);
		dev_data->fb[i] =
			k_heap_aligned_alloc(&display_heap, 64, dev_data->fb_bytes, K_FOREVER);
		if (dev_data->fb[i] == NULL) {
			LOG_ERR("Could not allocate memory for framebuffers");
			return -ENOMEM;
		}
		memset(dev_data->fb[i], 0, dev_data->fb_bytes);
	}

	dev_data->rgb_mode = config->rgb_mode;
	if (pixel_format == PIXEL_FORMAT_RGB_565) {
		dev_data->rgb_mode.pixelFormat = kELCDIF_PixelFormatRGB565;
	} else if (pixel_format == PIXEL_FORMAT_RGB_888) {
		dev_data->rgb_mode.pixelFormat = kELCDIF_PixelFormatRGB888;
	} else if (pixel_format == PIXEL_FORMAT_XRGB_8888) {
		dev_data->rgb_mode.pixelFormat = kELCDIF_PixelFormatXRGB8888;
	}

	ELCDIF_RgbModeSetPixelFormat(config->base, dev_data->rgb_mode.pixelFormat);

	return 0;
}

static int mcux_elcdif_set_orientation(const struct device *dev,
				       const enum display_orientation orientation)
{
	if (orientation == DISPLAY_ORIENTATION_NORMAL) {
		return 0;
	}
	LOG_ERR("Changing display orientation not implemented");
	return -ENOTSUP;
}

static void mcux_elcdif_get_capabilities(const struct device *dev,
					 struct display_capabilities *capabilities)
{
	const struct mcux_elcdif_config *config = dev->config;

	capabilities->x_resolution = config->rgb_mode.panelWidth;
	capabilities->y_resolution = config->rgb_mode.panelHeight;
	capabilities->supported_pixel_formats = mcux_elcdif_supported_pixel_formats;
	capabilities->current_pixel_format = ((struct mcux_elcdif_data *)dev->data)->pixel_format;
	capabilities->current_orientation = DISPLAY_ORIENTATION_NORMAL;
	capabilities->supported_events =
		DISPLAY_EVENT_FRAME_DONE | DISPLAY_EVENT_VSYNC | DISPLAY_EVENT_FIFO_UNDERFLOW;
}

static int mcux_elcdif_register_event_cb(const struct device *dev, display_event_cb_t cb,
					 void *user_data, uint32_t event_mask, bool in_isr,
					 uint32_t *out_reg_handle)
{
	struct mcux_elcdif_data *dev_data = dev->data;

	k_sem_take(&dev_data->cb_sem, K_FOREVER);

	if (out_reg_handle == NULL) {
		LOG_ERR("Registration failed: output handle pointer is NULL");
		k_sem_give(&dev_data->cb_sem);
		return -EINVAL;
	}
	if (dev_data->cb.dev != NULL) {
		LOG_ERR("Registration failed: a callback is already registered");
		k_sem_give(&dev_data->cb_sem);
		return -EBUSY;
	}
	if (!in_isr) {
		LOG_ERR("Registration failed: only ISR context is supported for this driver");
		k_sem_give(&dev_data->cb_sem);
		return -ENOTSUP;
	}

	*out_reg_handle = 1U;

	dev_data->cb.dev = dev;
	dev_data->cb.cb_fn = cb;
	dev_data->cb.user_data = user_data;
	dev_data->cb.event_mask = event_mask;
	dev_data->cb.in_isr = in_isr;
	dev_data->cb.out_reg_handle = *out_reg_handle;

	k_sem_give(&dev_data->cb_sem);

	return 0;
}

static int mcux_elcdif_unregister_event_cb(const struct device *dev, uint32_t reg_handle)
{
	struct mcux_elcdif_data *dev_data = dev->data;

	k_sem_take(&dev_data->cb_sem, K_FOREVER);

	if (reg_handle != 1U) {
		LOG_ERR("Unregistration failed: invalid registration handle");
		k_sem_give(&dev_data->cb_sem);
		return -EINVAL;
	}
	if ((dev_data->cb.dev != dev) || (reg_handle != dev_data->cb.out_reg_handle)) {
		LOG_ERR("Unregistration failed: device does not match");
		k_sem_give(&dev_data->cb_sem);
		return -EPERM;
	}

	memset(&dev_data->cb, 0, sizeof(dev_data->cb));

	k_sem_give(&dev_data->cb_sem);

	return 0;
}

static void mcux_elcdif_isr(const struct device *dev)
{
	const struct mcux_elcdif_config *config = dev->config;
	struct mcux_elcdif_data *dev_data = dev->data;
	uint32_t status;

	status = ELCDIF_GetInterruptStatus(config->base);
	ELCDIF_ClearInterruptStatus(config->base, status);
	if ((status & kELCDIF_CurFrameDone) &&
	    (config->base->CUR_BUF == ((uint32_t)dev_data->active_fb))) {
		/* Disable frame completion interrupt, post to
		 * sem to notify that frame send is complete.
		 */
		ELCDIF_DisableInterrupts(config->base, kELCDIF_CurFrameDoneInterruptEnable);
		k_sem_give(&dev_data->sem);
	}
	if (status & kELCDIF_TxFifoUnderflow) {
		ELCDIF_DisableInterrupts(config->base, kELCDIF_TxFifoUnderflowInterruptEnable);
	}
	if (status & kELCDIF_VsyncEdge) {
		ELCDIF_DisableInterrupts(config->base, kELCDIF_VsyncEdgeInterruptEnable);
	}

	if (k_sem_take(&dev_data->cb_sem, K_NO_WAIT) == 0) {
		if (dev_data->cb.dev != NULL) {
			if ((dev_data->cb.event_mask & DISPLAY_EVENT_FRAME_DONE) &&
			    (status & kELCDIF_CurFrameDone)) {
				dev_data->cb.cb_fn(dev_data->cb.dev, DISPLAY_EVENT_FRAME_DONE, NULL,
						   dev_data->cb.user_data);
			}

			if ((dev_data->cb.event_mask & DISPLAY_EVENT_VSYNC) &&
			    (status & kELCDIF_VsyncEdge)) {
				dev_data->cb.cb_fn(dev_data->cb.dev, DISPLAY_EVENT_VSYNC, NULL,
						   dev_data->cb.user_data);
			}

			if ((dev_data->cb.event_mask & DISPLAY_EVENT_FIFO_UNDERFLOW) &&
			    (status & kELCDIF_TxFifoUnderflow)) {
				dev_data->cb.cb_fn(dev_data->cb.dev, DISPLAY_EVENT_FIFO_UNDERFLOW,
						   NULL, dev_data->cb.user_data);
			}
		}

		k_sem_give(&dev_data->cb_sem);
	}
}

static int mcux_elcdif_init(const struct device *dev)
{
	const struct mcux_elcdif_config *config = dev->config;
	struct mcux_elcdif_data *dev_data = dev->data;
	int err;

	err = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (err) {
		return err;
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(backlight_gpios)
	if (config->backlight_gpio.port) {
		err = gpio_pin_configure_dt(&config->backlight_gpio, GPIO_OUTPUT_ACTIVE);
		if (err) {
			return err;
		}
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(backlight_gpios) */

	k_sem_init(&dev_data->sem, 0, 1);
	k_sem_init(&dev_data->cb_sem, 1, 1);
#ifdef CONFIG_MCUX_ELCDIF_PXP
	k_sem_init(&dev_data->pxp_done, 0, 1);
	if (!device_is_ready(config->pxp)) {
		LOG_ERR("PXP device is not ready");
		return -ENODEV;
	}
#endif

	config->irq_config_func(dev);

	/* Set default pixel format obtained from device tree */
	mcux_elcdif_set_pixel_format(dev, dev_data->pixel_format);

#if CONFIG_MCUX_ELCDIF_FB_NUM != 0
	dev_data->active_fb = dev_data->fb[0];
	dev_data->rgb_mode.bufferAddr = (uint32_t)dev_data->active_fb;
#endif

	ELCDIF_RgbModeInit(config->base, &dev_data->rgb_mode);
#ifdef CONFIG_MCUX_ELCDIF_START_ON_INIT
	ELCDIF_RgbModeStart(config->base);
#endif

	return 0;
}

static DEVICE_API(display, mcux_elcdif_api) = {
	.blanking_on = mcux_elcdif_display_blanking_on,
	.blanking_off = mcux_elcdif_display_blanking_off,
	.write = mcux_elcdif_write,
	.get_framebuffer = mcux_elcdif_get_framebuffer,
	.get_capabilities = mcux_elcdif_get_capabilities,
	.set_pixel_format = mcux_elcdif_set_pixel_format,
	.set_orientation = mcux_elcdif_set_orientation,
	.register_event_cb = mcux_elcdif_register_event_cb,
	.unregister_event_cb = mcux_elcdif_unregister_event_cb,
};

#define MCUX_ELCDIF_DEVICE_INIT(id)                                                                \
	PINCTRL_DT_INST_DEFINE(id);                                                                \
	static void mcux_elcdif_config_func_##id(const struct device *dev);                        \
	static const struct mcux_elcdif_config mcux_elcdif_config_##id = {                         \
		.base = (LCDIF_Type *)DT_INST_REG_ADDR(id),                                        \
		.irq_config_func = mcux_elcdif_config_func_##id,                                   \
		.rgb_mode =                                                                        \
			{                                                                          \
				.panelWidth = DT_INST_PROP(id, width),                             \
				.panelHeight = DT_INST_PROP(id, height),                           \
				.hsw = DT_PROP(DT_INST_CHILD(id, display_timings), hsync_len),     \
				.hfp = DT_PROP(DT_INST_CHILD(id, display_timings), hfront_porch),  \
				.hbp = DT_PROP(DT_INST_CHILD(id, display_timings), hback_porch),   \
				.vsw = DT_PROP(DT_INST_CHILD(id, display_timings), vsync_len),     \
				.vfp = DT_PROP(DT_INST_CHILD(id, display_timings), vfront_porch),  \
				.vbp = DT_PROP(DT_INST_CHILD(id, display_timings), vback_porch),   \
				.polarityFlags =                                                   \
					(DT_PROP(DT_INST_CHILD(id, display_timings), hsync_active) \
						 ? kELCDIF_HsyncActiveHigh                         \
						 : kELCDIF_HsyncActiveLow) |                       \
					(DT_PROP(DT_INST_CHILD(id, display_timings), vsync_active) \
						 ? kELCDIF_VsyncActiveHigh                         \
						 : kELCDIF_VsyncActiveLow) |                       \
					(DT_PROP(DT_INST_CHILD(id, display_timings), de_active)    \
						 ? kELCDIF_DataEnableActiveHigh                    \
						 : kELCDIF_DataEnableActiveLow) |                  \
					(DT_PROP(DT_INST_CHILD(id, display_timings),               \
						 pixelclk_active)                                  \
						 ? kELCDIF_DriveDataOnRisingClkEdge                \
						 : kELCDIF_DriveDataOnFallingClkEdge),             \
				.dataBus = LCDIF_CTRL_LCD_DATABUS_WIDTH(                           \
					DT_INST_ENUM_IDX(id, data_bus_width)),                     \
			},                                                                         \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(id),                                      \
		.backlight_gpio = GPIO_DT_SPEC_INST_GET_OR(id, backlight_gpios, {0}),              \
		IF_ENABLED(CONFIG_MCUX_ELCDIF_PXP,                                                 \
			   (.pxp = DEVICE_DT_GET(DT_INST_PHANDLE(id, nxp_pxp)),))};                \
	static struct mcux_elcdif_data mcux_elcdif_data_##id = {                                   \
		.next_idx = 0,                                                                     \
		.pixel_format = DT_INST_PROP(id, pixel_format),                                    \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(id, &mcux_elcdif_init, NULL, &mcux_elcdif_data_##id,                 \
			      &mcux_elcdif_config_##id, POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY, \
			      &mcux_elcdif_api);                                                   \
	static void mcux_elcdif_config_func_##id(const struct device *dev)                         \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(id), DT_INST_IRQ(id, priority), mcux_elcdif_isr,          \
			    DEVICE_DT_INST_GET(id), 0);                                            \
		irq_enable(DT_INST_IRQN(id));                                                      \
	}

DT_INST_FOREACH_STATUS_OKAY(MCUX_ELCDIF_DEVICE_INIT)
