/*
 * Copyright (c) 2022 Byte-Lab d.o.o. <dev@byte-lab.com>
 * Copyright 2023 NXP
 * Copyright (c) 2024 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stm32_ltdc

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <stm32_ll_rcc.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/cache.h>
#if defined(CONFIG_STM32_LTDC_FB_USE_SHARED_MULTI_HEAP)
#include <zephyr/multi_heap/shared_multi_heap.h>
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(display_stm32_ltdc, CONFIG_DISPLAY_LOG_LEVEL);

#if CONFIG_STM32_LTDC_ARGB8888
#define STM32_LTDC_INIT_PIXEL_FORMAT	LTDC_PIXEL_FORMAT_ARGB8888
#define DISPLAY_INIT_PIXEL_FORMAT	PIXEL_FORMAT_ARGB_8888
#elif CONFIG_STM32_LTDC_RGB888
#define STM32_LTDC_INIT_PIXEL_FORMAT	LTDC_PIXEL_FORMAT_RGB888
#define DISPLAY_INIT_PIXEL_FORMAT	PIXEL_FORMAT_RGB_888
#elif CONFIG_STM32_LTDC_RGB565
#define STM32_LTDC_INIT_PIXEL_FORMAT	LTDC_PIXEL_FORMAT_RGB565
#define DISPLAY_INIT_PIXEL_FORMAT	PIXEL_FORMAT_RGB_565
#elif CONFIG_STM32_LTDC_L8
#define STM32_LTDC_INIT_PIXEL_FORMAT	LTDC_PIXEL_FORMAT_L8
#define DISPLAY_INIT_PIXEL_FORMAT	PIXEL_FORMAT_L_8
#else
#error "Invalid LTDC pixel format chosen"
#endif

/* The YUV to RGB converter is described by the HAL of the series that carry it */
#if defined(LTDC_YUV2RGBCONVERTOR_BT601_REDUCED_RANGE)
#define STM32_LTDC_HAS_YUV 1
#endif

static const pixel_format_t stm32_ltdc_supported_pixel_formats[] = {
	PIXEL_FORMAT_ARGB_8888,
	PIXEL_FORMAT_RGB_888,
	PIXEL_FORMAT_RGB_565,
	PIXEL_FORMAT_L_8,
#if defined(STM32_LTDC_HAS_YUV)
	PIXEL_FORMAT_YUYV,
#endif
	0,
};

#define STM32_LTDC_INIT_PIXEL_SIZE	DISPLAY_BITS_PER_PIXEL(DISPLAY_INIT_PIXEL_FORMAT) \
					/ BITS_PER_BYTE

struct stm32_ltdc_cb_data {
	const struct device *dev;
	display_event_cb_t cb_fn;
	void *user_data;
	uint32_t event_mask;
	bool in_isr;
	uint32_t out_reg_handle;
	uint32_t user_line_number;
};

struct display_stm32_ltdc_data {
	LTDC_HandleTypeDef hltdc;
	struct display_timing timing;
	bool started;
	bool blanked;
	pixel_format_t current_pixel_format;
	uint8_t current_pixel_size;
	uint8_t *frame_buffer;
	uint32_t frame_buffer_len;
	const uint8_t *pend_buf;
	const uint8_t *front_buf;
	struct k_sem sem;
	struct k_sem cb_sem;
	struct stm32_ltdc_cb_data cb;
};

struct display_stm32_ltdc_config {
	uint32_t width;
	uint32_t height;
	bool has_timings;
	struct display_timing timing;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(disp_on_gpios)
	struct gpio_dt_spec disp_on_gpio;
#endif
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
	struct gpio_dt_spec bl_ctrl_gpio;
#endif
	const struct stm32_pclken *pclken;
	size_t pclk_len;
	const struct reset_dt_spec reset;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)
	const struct pinctrl_dev_config *pctrl;
#endif
	void (*irq_config_func)(const struct device *dev);
	const struct device *display_controller;
};

static void stm32_ltdc_global_isr(const struct device *dev)
{
	struct display_stm32_ltdc_data *data = dev->data;
	uint32_t current_line_number = data->hltdc.Instance->CPSR & 0xFFFF;
	bool event_handled = false;

	struct display_event_data event_data = {
		.timestamp = k_cycle_get_64(),
		.info.line = current_line_number,
	};

	if (!__HAL_LTDC_GET_FLAG(&data->hltdc, LTDC_FLAG_LI) &&
	    __HAL_LTDC_GET_IT_SOURCE(&data->hltdc, LTDC_IT_LI)) {
		return;
	}

	if (current_line_number == 0) {
		/* VSync event occurs at the beginning of the frame, line number = 0 */

		/* Set next interrupt in case the user has programmed a line event */
		HAL_LTDC_ProgramLineEvent(&data->hltdc, data->cb.user_line_number);

		/* Skip the callback if it is being (un)registered */
		if (k_sem_take(&data->cb_sem, K_NO_WAIT) == 0) {
			if ((data->cb.dev != NULL) &&
			    (data->cb.event_mask & DISPLAY_EVENT_VSYNC)) {
				event_handled = data->cb.cb_fn(data->cb.dev, DISPLAY_EVENT_VSYNC,
							       &event_data, data->cb.user_data);
			}

			k_sem_give(&data->cb_sem);
		}

		if (!event_handled) {
			if (data->front_buf != data->pend_buf) {
				data->front_buf = data->pend_buf;

				LTDC_LAYER(&data->hltdc, LTDC_LAYER_1)->CFBAR =
					(uint32_t)data->front_buf;
				/* The HAL programs this address again when it sets up the layer */
				data->hltdc.LayerCfg[0].FBStartAdress = (uint32_t)data->front_buf;

				__HAL_LTDC_RELOAD_IMMEDIATE_CONFIG(&data->hltdc);

				k_sem_give(&data->sem);
			}
		}

		__HAL_LTDC_CLEAR_FLAG(&data->hltdc, LTDC_FLAG_LI);
		return;
	}

	/* Skip the callback if it is being (un)registered */
	if (k_sem_take(&data->cb_sem, K_NO_WAIT) != 0) {
		__HAL_LTDC_CLEAR_FLAG(&data->hltdc, LTDC_FLAG_LI);
		return;
	}

	if ((data->cb.dev != NULL) &&
		(data->cb.event_mask & DISPLAY_EVENT_LINE_INT)) {
		/*
		 * There is no need to check event_handled return value
		 * It is only intended for VSYNC
		 */
		data->cb.cb_fn(data->cb.dev, DISPLAY_EVENT_LINE_INT, &event_data,
			data->cb.user_data);

		/* Check if the user configured a new line event in the cb: */
		uint32_t current_int_line = data->hltdc.Instance->LIPCR;

		if (current_int_line != current_line_number) {
			data->cb.user_line_number = current_int_line;
			/*
			 * Check if the new line number has been passed or not.
			 * If it has been passed, it should be called after VSYNC
			 */
			if (current_int_line > current_line_number) {
				HAL_LTDC_ProgramLineEvent(&data->hltdc, current_int_line);
			} else {
				HAL_LTDC_ProgramLineEvent(&data->hltdc, 0);
			}
		}
	}

	k_sem_give(&data->cb_sem);

	__HAL_LTDC_CLEAR_FLAG(&data->hltdc, LTDC_FLAG_LI);
}

/*
 * The controller converts to RGB during scanout, which costs the processor
 * nothing. Only the packed 4:2:2 order is offered: erratum ES0620, section
 * 2.7.1, says the planar YUV420 modes do not work.
 */
static int stm32_ltdc_set_yuv(const struct device *dev)
{
#if defined(STM32_LTDC_HAS_YUV)
	struct display_stm32_ltdc_data *data = dev->data;
	LTDC_LayerFlexYUVCoPlanarTypeDef cfg = {0};

	/* An odd width would split a pair of pixels across two lines */
	if ((data->timing.hactive % 2U) != 0U) {
		return -EINVAL;
	}

	cfg.Layer.WindowX0 = data->hltdc.LayerCfg[0].WindowX0;
	cfg.Layer.WindowX1 = data->hltdc.LayerCfg[0].WindowX1;
	cfg.Layer.WindowY0 = data->hltdc.LayerCfg[0].WindowY0;
	cfg.Layer.WindowY1 = data->hltdc.LayerCfg[0].WindowY1;
	cfg.Layer.Alpha = data->hltdc.LayerCfg[0].Alpha;
	cfg.Layer.Alpha0 = data->hltdc.LayerCfg[0].Alpha0;
	cfg.Layer.BlendingFactor1 = data->hltdc.LayerCfg[0].BlendingFactor1;
	cfg.Layer.BlendingFactor2 = data->hltdc.LayerCfg[0].BlendingFactor2;
	cfg.Layer.ImageWidth = data->timing.hactive;
	cfg.Layer.ImageHeight = data->timing.vactive;
	cfg.FlexYUV.YUVOrder = LTDC_YUV_ORDER_LUMINANCE_FIRST;
	cfg.FlexYUV.LuminanceOrder = LTDC_YUV_LUMINANCE_ORDER_EVEN_FIRST;
	cfg.FlexYUV.ChrominanceOrder = LTDC_YUV_CHROMIANCE_ORDER_U_FIRST;
	cfg.FlexYUV.LuminanceRescale = LTDC_YUV_LUMINANCE_RESCALE_ENABLE;
	cfg.YUVAddress = (uint32_t)data->front_buf;
	cfg.ColorConverter = LTDC_YUV2RGBCONVERTOR_BT601_REDUCED_RANGE;

	/* The layer cannot be reconfigured while the controller is scanning */
	__HAL_LTDC_DISABLE(&data->hltdc);
	if (HAL_LTDC_ConfigLayerFlexYUVCoPlanar(&data->hltdc, &cfg, LTDC_LAYER_1) != HAL_OK) {
		__HAL_LTDC_ENABLE(&data->hltdc);
		return -EIO;
	}
	__HAL_LTDC_ENABLE(&data->hltdc);

	return 0;
#else
	ARG_UNUSED(dev);

	return -ENOTSUP;
#endif /* STM32_LTDC_HAS_YUV */
}

static int stm32_ltdc_set_pixel_format(const struct device *dev,
				const pixel_format_t format)
{
	struct display_stm32_ltdc_data *data = dev->data;
	HAL_StatusTypeDef hal_ret;
	uint32_t ltdc_pix_fmt;

	if (IS_ENABLED(STM32_LTDC_HAS_YUV) && format == PIXEL_FORMAT_YUYV) {
		int ret = stm32_ltdc_set_yuv(dev);

		if (ret != 0) {
			return ret;
		}

		data->current_pixel_format = format;
		data->current_pixel_size =
			DISPLAY_BITS_PER_PIXEL(format) / BITS_PER_BYTE;

		return 0;
	}

	if (format == PIXEL_FORMAT_L_8) {
		ltdc_pix_fmt = LTDC_PIXEL_FORMAT_L8;
	} else if (format == PIXEL_FORMAT_RGB_565) {
		ltdc_pix_fmt = LTDC_PIXEL_FORMAT_RGB565;
	} else if (format == PIXEL_FORMAT_RGB_888) {
		ltdc_pix_fmt = LTDC_PIXEL_FORMAT_RGB888;
	} else if (format == PIXEL_FORMAT_ARGB_8888) {
		ltdc_pix_fmt = LTDC_PIXEL_FORMAT_ARGB8888;
	} else {
		return -ENOTSUP;
	}

#if defined(STM32_LTDC_HAS_YUV)
	/*
	 * HAL_LTDC_SetPixelFormat never clears the YCEN bit, which leaves
	 * the YUV conversion on (if YUV was enabled before). Clear YCEN
	 * bit here before switching to RGB formats.
	 */
	if (data->current_pixel_format == PIXEL_FORMAT_YUYV) {
		CLEAR_BIT(LTDC_LAYER(&data->hltdc, LTDC_LAYER_1)->PCR, LTDC_LxPCR_YCEN);
	}
#endif

	hal_ret = HAL_LTDC_SetPixelFormat(&data->hltdc, ltdc_pix_fmt, 0);
	if (hal_ret != HAL_OK) {
		return -EIO;
	}

	data->current_pixel_format = format;
	data->current_pixel_size =
		DISPLAY_BITS_PER_PIXEL(data->current_pixel_format) / BITS_PER_BYTE;

	return 0;
}

static int stm32_ltdc_set_orientation(const struct device *dev,
				const enum display_orientation orientation)
{
	ARG_UNUSED(dev);

	if (orientation == DISPLAY_ORIENTATION_NORMAL) {
		return 0;
	}

	return -ENOTSUP;
}

static void stm32_ltdc_get_capabilities(const struct device *dev,
				struct display_capabilities *capabilities)
{
	struct display_stm32_ltdc_data *data = dev->data;

	capabilities->x_resolution = data->hltdc.LayerCfg[0].WindowX1 -
				     data->hltdc.LayerCfg[0].WindowX0;
	capabilities->y_resolution = data->hltdc.LayerCfg[0].WindowY1 -
				     data->hltdc.LayerCfg[0].WindowY0;
	capabilities->supported_pixel_formats = stm32_ltdc_supported_pixel_formats;
	capabilities->screen_info = 0;

	capabilities->current_pixel_format = data->current_pixel_format;
	capabilities->current_orientation = DISPLAY_ORIENTATION_NORMAL;
	capabilities->supported_events = DISPLAY_EVENT_VSYNC | DISPLAY_EVENT_LINE_INT;
}

static void stm32_ltdc_partial_write(const struct device *dev,
				     const uint16_t x, const uint16_t y,
				     const struct display_buffer_descriptor *desc,
				     uint8_t *dst, const uint8_t *src)
{
	struct display_stm32_ltdc_data *data = dev->data;

	dst += x * data->current_pixel_size;
	dst += y * data->timing.hactive * data->current_pixel_size;

	for (uint16_t row = 0; row < desc->height; row++) {
		(void)memcpy(dst, src, desc->width * data->current_pixel_size);
		sys_cache_data_flush_range(dst, desc->width * data->current_pixel_size);
		dst += data->timing.hactive * data->current_pixel_size;
		src += desc->pitch * data->current_pixel_size;
	}
}

/*
 * Set pend_buf as the next buffer to be used by the LTDC then enable
 * LINE interrupt so that the irq handler can swap the buffer.
 * Wait for the end of the swap by waiting for the semaphore given by
 * the irq handler upon LTDC register update
 *
 * NOTE: MUST only be called when switching between two different buffers,
 * front_buf and pend_buf, where front_buf != pend_buf. Otherwise, it
 * will lead to a deadlock.
 */
static void stm32_ltdc_sync_frame(struct display_stm32_ltdc_data *data, const uint8_t *pend_buf)
{
	__ASSERT(data->front_buf != pend_buf, "Buffers must be different");

	k_sem_reset(&data->sem);

	data->pend_buf = pend_buf;

	__HAL_LTDC_CLEAR_FLAG(&data->hltdc, LTDC_FLAG_LI);
	__HAL_LTDC_ENABLE_IT(&data->hltdc, LTDC_IT_LI);

	k_sem_take(&data->sem, K_FOREVER);

	if (data->cb.dev == NULL) {
		__HAL_LTDC_DISABLE_IT(&data->hltdc, LTDC_IT_LI);
	}
}

static int stm32_ltdc_write(const struct device *dev, const uint16_t x,
				const uint16_t y,
				const struct display_buffer_descriptor *desc,
				const void *buf)
{
	struct display_stm32_ltdc_data *data = dev->data;
	uint8_t *dst = NULL;

	if (!data->started) {
		LOG_ERR("Display timings not set");
		return -EBUSY;
	}

	/* Validate the given parameters */
	if (x + desc->width > data->timing.hactive || y + desc->height > data->timing.vactive) {
		LOG_ERR("Rectangle does not fit into the display");
		return -EINVAL;
	}

	/*
	 * A pair of pixels shares its chrominance, so a rectangle that starts
	 * or ends inside one would pair every luminance with the wrong half.
	 */
	if (IS_ENABLED(STM32_LTDC_HAS_YUV) &&
	    data->current_pixel_format == PIXEL_FORMAT_YUYV &&
	    ((x | desc->width) & 1U) != 0U) {
		LOG_ERR("Packed YUV rectangles start and end on even columns");
		return -EINVAL;
	}

	/* Use buf as ltdc frame buffer directly if it has length same as ltdc frame buffer. */
	if ((x == 0) && (y == 0) &&
	    (desc->width == data->timing.hactive) &&
	    (desc->height == data->timing.vactive) &&
	    (desc->pitch == desc->width)) {
		sys_cache_data_flush_range((void *)buf, data->timing.vactive *
					   data->timing.hactive * data->current_pixel_size);

		/* Avoid waiting for a frame sync when the active buffer is unchanged. */
		if (buf != data->front_buf) {
			stm32_ltdc_sync_frame(data, buf);
		}

		return 0;
	}

	/* Partial write is only possible if LTDC has its own framebuffer */
	if (CONFIG_STM32_LTDC_FB_NUM == 0) {
		LOG_ERR("Partial write requires internal frame buffer");
		return -ENOTSUP;
	}

	dst = data->frame_buffer;

	if (CONFIG_STM32_LTDC_FB_NUM == 2) {
		/*
		 * In case of having more than 1 framebuffer, copy is done on the one at the back
		 * (not being displayed). At the end, buffers are swapped
		 */
		if (data->front_buf == data->frame_buffer) {
			dst = data->frame_buffer + data->frame_buffer_len;
		}

		/* Copy front buffer content to back then overwrite it */
		memcpy(dst, data->front_buf, data->frame_buffer_len);

		stm32_ltdc_partial_write(dev, x, y, desc, dst, buf);

		sys_cache_data_flush_range(dst, data->timing.vactive * data->timing.hactive *
						data->current_pixel_size);

		stm32_ltdc_sync_frame(data, dst);
	} else {
		stm32_ltdc_partial_write(dev, x, y, desc, dst, buf);
	}

	return 0;
}

static int stm32_ltdc_read(const struct device *dev, const uint16_t x,
				const uint16_t y,
				const struct display_buffer_descriptor *desc,
				void *buf)
{
	struct display_stm32_ltdc_data *data = dev->data;
	uint8_t *dst = buf;
	const uint8_t *src = data->front_buf;
	uint16_t row;

	/* Validate the given parameters */
	if (x + desc->width > data->timing.hactive || y + desc->height > data->timing.vactive) {
		LOG_ERR("Rectangle does not fit into the display");
		return -EINVAL;
	}

	/* src = pointer to upper left pixel of the rectangle to be read from frame buffer */
	src += (x * data->current_pixel_size);
	src += (y * data->timing.hactive * data->current_pixel_size);

	for (row = 0; row < desc->height; row++) {
		(void)memcpy(dst, src, desc->width * data->current_pixel_size);
		sys_cache_data_flush_range(dst, desc->width * data->current_pixel_size);
		src += (data->timing.hactive * data->current_pixel_size);
		dst += (desc->pitch * data->current_pixel_size);
	}

	return 0;
}

static void *stm32_ltdc_get_framebuffer(const struct device *dev)
{
	struct display_stm32_ltdc_data *data = dev->data;

	return ((void *)data->front_buf);
}

static int stm32_ltdc_display_blanking_off(const struct device *dev)
{
	struct display_stm32_ltdc_data *data = dev->data;
	const struct display_stm32_ltdc_config *config = dev->config;
	const struct device *display_dev = config->display_controller;
	int err;

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
	if (!display_dev && !config->bl_ctrl_gpio.port) {
		return -ENOSYS;
	}
#else
	if (!display_dev) {
		return -ENOSYS;
	}
#endif

	/* Turn on backlight (if its GPIO is defined in device tree) */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
	if (config->bl_ctrl_gpio.port) {
		err = gpio_pin_set_dt(&config->bl_ctrl_gpio, 1);
		if (err < 0) {
			return err;
		}
	}

	/* Panel controller's phandle is not passed to LTDC in devicetree */
	if (!display_dev) {
		data->blanked = false;
		return 0;
	}
#endif

	if (!device_is_ready(display_dev)) {
		LOG_ERR("Display device %s not ready", display_dev->name);
		return -ENODEV;
	}

	err = display_blanking_off(display_dev);
	if (err == 0) {
		data->blanked = false;
	}

	return err;
}

static int stm32_ltdc_display_blanking_on(const struct device *dev)
{
	struct display_stm32_ltdc_data *data = dev->data;
	const struct display_stm32_ltdc_config *config = dev->config;
	const struct device *display_dev = config->display_controller;
	int err;

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
	if (!display_dev && !config->bl_ctrl_gpio.port) {
		return -ENOSYS;
	}
#else
	if (!display_dev) {
		return -ENOSYS;
	}
#endif

	/* Turn off backlight (if its GPIO is defined in device tree) */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
	if (config->bl_ctrl_gpio.port) {
		err = gpio_pin_set_dt(&config->bl_ctrl_gpio, 0);
		if (err < 0) {
			return err;
		}
	}

	/* Panel controller's phandle is not passed to LTDC in devicetree */
	if (!display_dev) {
		data->blanked = true;
		return 0;
	}
#endif

	if (!device_is_ready(display_dev)) {
		LOG_ERR("Display device %s not ready", display_dev->name);
		return -ENODEV;
	}

	err = display_blanking_on(display_dev);
	if (err == 0) {
		data->blanked = true;
	}

	return err;
}

static int stm32_ltdc_display_register_event_cb(const struct device *dev, display_event_cb_t cb,
	void *user_data, uint32_t event_mask, bool in_isr, uint32_t *out_reg_handle)
{
	struct display_stm32_ltdc_data *data = dev->data;

	if (out_reg_handle == NULL) {
		LOG_ERR("Registration failed: output handle pointer is NULL");
		return -EINVAL;
	}
	if (!in_isr) {
		LOG_ERR("Registration failed: only ISR context is supported for this driver");
		return -ENOTSUP;
	}

	k_sem_take(&data->cb_sem, K_FOREVER);

	if (data->cb.dev != NULL) {
		LOG_ERR("Registration failed: a callback is already registered");
		k_sem_give(&data->cb_sem);
		return -EBUSY;
	}

	/* VSync can only be detected by LTDC line interrupt,
	 * so the line event is programmed accordingly
	 */
	if (event_mask & DISPLAY_EVENT_VSYNC) {
		HAL_LTDC_ProgramLineEvent(&data->hltdc, 0);
	}

	*out_reg_handle = 1U;

	data->cb.dev = dev;
	data->cb.cb_fn = cb;
	data->cb.user_data = user_data;
	data->cb.event_mask = event_mask;
	data->cb.in_isr = in_isr;
	data->cb.out_reg_handle = *out_reg_handle;

	/*
	 * Set user_line_number if a line interrupt has already been set up,
	 * and program it if it is before VSYNC
	 */
	if (data->hltdc.Instance->LIPCR != 0 &&
	    data->hltdc.Instance->LIPCR < data->hltdc.Init.TotalHeigh) {
		data->cb.user_line_number = data->hltdc.Instance->LIPCR;
	} else {
		data->cb.user_line_number = 0;
	}

	if (data->cb.user_line_number > (data->hltdc.Instance->CPSR & 0xFFFF)) {
		HAL_LTDC_ProgramLineEvent(&data->hltdc, data->cb.user_line_number);
	}

	k_sem_give(&data->cb_sem);

	return 0;
}

static int stm32_ltdc_display_unregister_event_cb(const struct device *dev, uint32_t reg_handle)
{
	struct display_stm32_ltdc_data *data = dev->data;

	k_sem_take(&data->cb_sem, K_FOREVER);

	if ((data->cb.dev != dev) || (reg_handle != data->cb.out_reg_handle)) {
		LOG_ERR("Unregistration failed: not the owner, or already unregistered");
		k_sem_give(&data->cb_sem);
		return -EPERM;
	}

	memset(&data->cb, 0, sizeof(data->cb));

	k_sem_give(&data->cb_sem);

	return 0;
}

/* This symbol takes the value 1 if one of the device instances */
/* is configured in dts with a domain clock */
#if STM32_DT_INST_DEV_DOMAIN_CLOCK_SUPPORT
#define STM32_LTDC_DOMAIN_CLOCK_SUPPORT 1
#else
#define STM32_LTDC_DOMAIN_CLOCK_SUPPORT 0
#endif

static void stm32_ltdc_update_timing(struct display_stm32_ltdc_data *data,
				     const struct display_timing *timing)
{
	LTDC_InitTypeDef *init = &data->hltdc.Init;

	data->timing = *timing;

	init->HSPolarity = timing->hsync_active ? LTDC_HSPOLARITY_AH : LTDC_HSPOLARITY_AL;
	init->VSPolarity = timing->vsync_active ? LTDC_VSPOLARITY_AH : LTDC_VSPOLARITY_AL;
	init->DEPolarity = timing->de_active ? LTDC_DEPOLARITY_AH : LTDC_DEPOLARITY_AL;
	init->PCPolarity = timing->pixelclk_active ? LTDC_PCPOLARITY_IIPC : LTDC_PCPOLARITY_IPC;
	init->HorizontalSync = timing->hsync_len - 1;
	init->VerticalSync = timing->vsync_len - 1;
	init->AccumulatedHBP = timing->hback_porch + timing->hsync_len - 1;
	init->AccumulatedVBP = timing->vback_porch + timing->vsync_len - 1;
	init->AccumulatedActiveW = timing->hback_porch + timing->hsync_len + timing->hactive - 1;
	init->AccumulatedActiveH = timing->vback_porch + timing->vsync_len + timing->vactive - 1;
	init->TotalWidth = timing->hback_porch + timing->hsync_len + timing->hactive +
			   timing->hfront_porch - 1;
	init->TotalHeigh = timing->vback_porch + timing->vsync_len + timing->vactive +
			   timing->vfront_porch - 1;
}

static int stm32_ltdc_panel_enable(const struct device *dev, bool on)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(disp_on_gpios) || \
	DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
	const struct display_stm32_ltdc_config *config = dev->config;
	int err;
#endif

	/* Turn on/off disp_en (if its GPIO is defined in device tree) */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(disp_on_gpios)
	if (config->disp_on_gpio.port) {
		err = gpio_pin_set_dt(&config->disp_on_gpio, on);
		if (err < 0) {
			return err;
		}
	}
#endif

	/* Turn on/off backlight (if its GPIO is defined in device tree) */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
	if (config->bl_ctrl_gpio.port) {
		struct display_stm32_ltdc_data *data = dev->data;
		err = gpio_pin_set_dt(&config->bl_ctrl_gpio, on && !data->blanked);
		if (err < 0) {
			return err;
		}
	}
#endif

	return 0;
}

static int stm32_ltdc_start(const struct device *dev)
{
	int err = 0;
	struct display_stm32_ltdc_data *data = dev->data;

	/* Initialise the LTDC peripheral */
	if (HAL_LTDC_Init(&data->hltdc) != HAL_OK) {
		return -EIO;
	}

	/* Configure layer 1 (only one layer is used) */
	/* LTDC starts fetching pixels and sending them to display after this call */
	if (IS_ENABLED(STM32_LTDC_HAS_YUV) &&
	    data->current_pixel_format == PIXEL_FORMAT_YUYV) {
		err = stm32_ltdc_set_yuv(dev);
	} else {
		if (HAL_LTDC_ConfigLayer(&data->hltdc, &data->hltdc.LayerCfg[0],
					 LTDC_LAYER_1) != HAL_OK) {
			err = -EIO;
		}
	}
	if (err != 0) {
		return err;
	}

	/* Disable layer 2, since it not used */
	__HAL_LTDC_LAYER_DISABLE(&data->hltdc, LTDC_LAYER_2);

	/* Set the line interrupt position */
	LTDC->LIPCR = 0U;

	data->started = true;

	return stm32_ltdc_panel_enable(dev, true);
}

static int stm32_ltdc_init(const struct device *dev)
{
	int err;
	const struct display_stm32_ltdc_config *config = dev->config;
	struct display_stm32_ltdc_data *data = dev->data;

	/* Configure and set display on/off GPIO */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(disp_on_gpios)
	if (config->disp_on_gpio.port) {
		err = gpio_pin_configure_dt(&config->disp_on_gpio, GPIO_OUTPUT_INACTIVE);
		if (err < 0) {
			LOG_ERR("Configuration of display on/off control GPIO failed");
			return err;
		}
	}
#endif

	/* Configure and set display backlight control GPIO */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
	if (config->bl_ctrl_gpio.port) {
		err = gpio_pin_configure_dt(&config->bl_ctrl_gpio, GPIO_OUTPUT_INACTIVE);
		if (err < 0) {
			LOG_ERR("Configuration of display backlight control GPIO failed");
			return err;
		}
	}
#endif

	/* Configure DT provided pins */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)
	if (config->pctrl) {
		err = pinctrl_apply_state(config->pctrl, PINCTRL_STATE_DEFAULT);
		if (err < 0) {
			LOG_ERR("LTDC pinctrl setup failed");
			return err;
		}
	}
#endif

	/* Turn on LTDC peripheral clock */
	err = clock_control_on(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
				(clock_control_subsys_t) &config->pclken[0]);
	if (err < 0) {
		LOG_ERR("Could not enable LTDC peripheral clock");
		return err;
	}

	if (IS_ENABLED(STM32_LTDC_DOMAIN_CLOCK_SUPPORT) && (config->pclk_len > 1)) {
		/* Enable LTDC clock source */
		err = clock_control_configure(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
					      (clock_control_subsys_t) &config->pclken[1],
					      NULL);
		if (err < 0) {
			LOG_ERR("Could not configure LTDC peripheral clock");
			return err;
		}
	}

	/* Reset LTDC peripheral */
	(void)reset_line_toggle_dt(&config->reset);

	data->current_pixel_format = DISPLAY_INIT_PIXEL_FORMAT;
	data->current_pixel_size = STM32_LTDC_INIT_PIXEL_SIZE;

	k_sem_init(&data->sem, 0, 1);
	k_sem_init(&data->cb_sem, 1, 1);

	config->irq_config_func(dev);

#ifdef CONFIG_STM32_LTDC_DISABLE_FMC_BANK1
	/* Clear MBKEN and MTYP[1:0] bits. */
#ifdef CONFIG_SOC_SERIES_STM32F7X
	FMC_Bank1->BTCR[0] &= ~(0x0000000D);
#else /* CONFIG_SOC_SERIES_STM32H7X */
	FMC_Bank1_R->BTCR[0] &= ~(0x0000000D);
#endif
#endif /* CONFIG_STM32_LTDC_DISABLE_FMC_BANK1 */

#if defined(CONFIG_STM32_LTDC_FB_USE_SHARED_MULTI_HEAP)
	data->frame_buffer = shared_multi_heap_aligned_alloc(
			CONFIG_STM32_LTDC_FB_SMH_ATTRIBUTE,
			CONFIG_STM32_LTDC_FB_SMH_ALIGN,
			CONFIG_STM32_LTDC_FB_NUM * data->frame_buffer_len);

	if (data->frame_buffer == NULL) {
		return -ENOMEM;
	}

	data->pend_buf = data->frame_buffer;
	data->front_buf = data->frame_buffer;
	data->hltdc.LayerCfg[0].FBStartAdress = (uint32_t) data->frame_buffer;
#endif

	/* Without timings, the LTDC is started by display_set_timing() */
	if (!config->has_timings) {
		return 0;
	}

	stm32_ltdc_update_timing(data, &config->timing);

	return stm32_ltdc_start(dev);
}

#ifdef CONFIG_PM_DEVICE
static int stm32_ltdc_resume(const struct device *dev)
{
	const struct display_stm32_ltdc_config *config = dev->config;
	struct display_stm32_ltdc_data *data = dev->data;
	int err;

	/* Turn on LTDC peripheral clock */
	err = clock_control_on(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
				(clock_control_subsys_t) &config->pclken[0]);
	if (err < 0) {
		LOG_ERR("Could not enable LTDC peripheral clock");
		return err;
	}

	/* Not started yet, display_set_timing() will start it */
	if (!data->started) {
		return 0;
	}

	__HAL_LTDC_ENABLE(&data->hltdc);

	return stm32_ltdc_panel_enable(dev, true);
}

static int stm32_ltdc_suspend(const struct device *dev)
{
	const struct display_stm32_ltdc_config *config = dev->config;
	struct display_stm32_ltdc_data *data = dev->data;
	int err;

	err = stm32_ltdc_panel_enable(dev, false);
	if (err < 0) {
		return err;
	}

	__HAL_LTDC_DISABLE(&data->hltdc);

	/* Turn off LTDC peripheral clock */
	err = clock_control_off(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
				(clock_control_subsys_t) &config->pclken[0]);

	return err;
}

static int stm32_ltdc_pm_action(const struct device *dev,
				enum pm_device_action action)
{
	int err;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		err = stm32_ltdc_resume(dev);
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		err = stm32_ltdc_suspend(dev);
		break;
	default:
		return -ENOTSUP;
	}

	if (err < 0) {
		LOG_ERR("%s: failed to set power mode", dev->name);
	}

	return err;
}
#endif /* CONFIG_PM_DEVICE */

static int stm32_ltdc_set_timing(const struct device *dev,
				 const struct display_timing *timing)
{
	const struct display_stm32_ltdc_config *config = dev->config;
	struct display_stm32_ltdc_data *data = dev->data;
	LTDC_LayerCfgTypeDef *layer = &data->hltdc.LayerCfg[0];

	if ((timing->hactive == 0U) || (timing->vactive == 0U)) {
		return -EINVAL;
	}

	/* The frame buffer is sized for the devicetree width and height */
	if (timing->hactive * timing->vactive > config->width * config->height) {
		return -ENOMEM;
	}

	if (data->started) {
		__HAL_LTDC_DISABLE(&data->hltdc);
		data->started = false;
	}

	stm32_ltdc_update_timing(data, timing);

	layer->WindowX0 = 0;
	layer->WindowX1 = timing->hactive;
	layer->WindowY0 = 0;
	layer->WindowY1 = timing->vactive;
	layer->ImageWidth = timing->hactive;
	layer->ImageHeight = timing->vactive;
	layer->FBStartAdress = (uint32_t)data->frame_buffer;

	data->frame_buffer_len = STM32_LTDC_INIT_PIXEL_SIZE * timing->hactive * timing->vactive;
	data->front_buf = data->frame_buffer;
	data->pend_buf = data->frame_buffer;

	return stm32_ltdc_start(dev);
}

static int stm32_ltdc_get_timing(const struct device *dev, struct display_timing *timing)
{
	struct display_stm32_ltdc_data *data = dev->data;

	if (!data->started) {
		return -ENODATA;
	}

	*timing = data->timing;

	return 0;
}

static DEVICE_API(display, stm32_ltdc_display_api) = {
	.write = stm32_ltdc_write,
	.read = stm32_ltdc_read,
	.get_framebuffer = stm32_ltdc_get_framebuffer,
	.get_capabilities = stm32_ltdc_get_capabilities,
	.set_pixel_format = stm32_ltdc_set_pixel_format,
	.set_orientation = stm32_ltdc_set_orientation,
	.set_timing = stm32_ltdc_set_timing,
	.get_timing = stm32_ltdc_get_timing,
	.blanking_off = stm32_ltdc_display_blanking_off,
	.blanking_on = stm32_ltdc_display_blanking_on,
	.register_event_cb = stm32_ltdc_display_register_event_cb,
	.unregister_event_cb = stm32_ltdc_display_unregister_event_cb,
};

#if DT_INST_NODE_HAS_PROP(0, ext_sdram)
#define FRAME_BUFFER_SECTION	\
	Z_GENERIC_SECTION(LINKER_DT_NODE_REGION_NAME_TOKEN(DT_INST_PHANDLE(0, ext_sdram)))
#else
#define FRAME_BUFFER_SECTION
#endif /* DT_INST_NODE_HAS_PROP(0, ext_sdram) */

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)
#define STM32_LTDC_DEVICE_PINCTRL_INIT(n) PINCTRL_DT_INST_DEFINE(n)
#define STM32_LTDC_DEVICE_PINCTRL_GET(n) .pctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(n),
#else
#define STM32_LTDC_DEVICE_PINCTRL_INIT(n)
#define STM32_LTDC_DEVICE_PINCTRL_GET(n)
#endif

#define STM32_LTDC_FRAME_BUFFER_LEN(inst)							\
	(STM32_LTDC_INIT_PIXEL_SIZE * DT_INST_PROP(inst, height) * DT_INST_PROP(inst, width))	\

#if defined(CONFIG_STM32_LTDC_FB_USE_SHARED_MULTI_HEAP)
#define STM32_LTDC_FRAME_BUFFER_ADDR(inst)  (NULL)
#define STM32_LTDC_FRAME_BUFFER_DEFINE(inst)
#else
#define STM32_LTDC_FRAME_BUFFER_ADDR(inst)  frame_buffer_##inst
#define STM32_LTDC_FRAME_BUFFER_DEFINE(inst)    \
	/* frame buffer aligned to cache line width for optimal cache flushing */                  \
	FRAME_BUFFER_SECTION static uint8_t __aligned(32)                                          \
		frame_buffer_##inst[CONFIG_STM32_LTDC_FB_NUM * STM32_LTDC_FRAME_BUFFER_LEN(inst)];
#endif

/* LTDC supports RGB888 and RGB666 for output however only RGB_888 is supported for now */
#if DT_INST_PROP(0, pixel_format) != PANEL_PIXEL_FORMAT_RGB_888
#error "Only RGB_888 is supported as a LTDC output (aka panel or mipi-dsi input format)"
#endif

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(disp_on_gpios)
#define STM32_LTDC_GET_DISP_ON_GPIO(n)								\
		.disp_on_gpio = GPIO_DT_SPEC_INST_GET_OR(n, disp_on_gpios, {0}),
#else
#define STM32_LTDC_GET_DISP_ON_GPIO(n)
#endif

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(bl_ctrl_gpios)
#define STM32_LTDC_GET_BL_CTRL_GPIO(n)								\
		.bl_ctrl_gpio = GPIO_DT_SPEC_INST_GET_OR(n, bl_ctrl_gpios, {0}),
#else
#define STM32_LTDC_GET_BL_CTRL_GPIO(n)
#endif

#define STM32_LTDC_DEVICE(inst)									\
	STM32_LTDC_FRAME_BUFFER_DEFINE(inst);                       \
	STM32_LTDC_DEVICE_PINCTRL_INIT(inst);							\
	PM_DEVICE_DT_INST_DEFINE(inst, stm32_ltdc_pm_action);					\
	static void stm32_ltdc_irq_config_func_##inst(const struct device *dev)			\
	{											\
		IRQ_CONNECT(DT_INST_IRQN(inst),							\
			    DT_INST_IRQ(inst, priority),					\
			    stm32_ltdc_global_isr,						\
			    DEVICE_DT_INST_GET(inst),						\
			    0);									\
		irq_enable(DT_INST_IRQN(inst));							\
	}											\
	static struct display_stm32_ltdc_data stm32_ltdc_data_##inst = {			\
		.blanked = true,								\
		.frame_buffer = STM32_LTDC_FRAME_BUFFER_ADDR(inst),				\
		.frame_buffer_len = STM32_LTDC_FRAME_BUFFER_LEN(inst),				\
		.front_buf = STM32_LTDC_FRAME_BUFFER_ADDR(inst),				\
		.pend_buf = STM32_LTDC_FRAME_BUFFER_ADDR(inst),					\
		.hltdc = {									\
			.Instance = (LTDC_TypeDef *) DT_INST_REG_ADDR(inst),			\
			.Init = {								\
				.Backcolor.Red =						\
					DT_INST_PROP_OR(inst, def_back_color_red, 0xFF),	\
				.Backcolor.Green =						\
					DT_INST_PROP_OR(inst, def_back_color_green, 0xFF),	\
				.Backcolor.Blue =						\
					DT_INST_PROP_OR(inst, def_back_color_blue, 0xFF),	\
			},									\
			.LayerCfg[0] = {							\
				.WindowX0 = DT_INST_PROP_OR(inst, window0_x0, 0),		\
				.WindowX1 = DT_INST_PROP_OR(inst, window0_x1,			\
								DT_INST_PROP(inst, width)),	\
				.WindowY0 = DT_INST_PROP_OR(inst, window0_y0, 0),		\
				.WindowY1 = DT_INST_PROP_OR(inst, window0_y1,			\
								DT_INST_PROP(inst, height)),	\
				.PixelFormat = STM32_LTDC_INIT_PIXEL_FORMAT,			\
				.Alpha = 255,							\
				.Alpha0 = 0,							\
				.BlendingFactor1 = LTDC_BLENDING_FACTOR1_PAxCA,			\
				.BlendingFactor2 = LTDC_BLENDING_FACTOR2_PAxCA,			\
				.FBStartAdress = (uint32_t) STM32_LTDC_FRAME_BUFFER_ADDR(inst), \
				.ImageWidth = DT_INST_PROP(inst, width),			\
				.ImageHeight = DT_INST_PROP(inst, height),			\
				.Backcolor.Red =						\
					DT_INST_PROP_OR(inst, def_back_color_red, 0xFF),	\
				.Backcolor.Green =						\
					DT_INST_PROP_OR(inst, def_back_color_green, 0xFF),	\
				.Backcolor.Blue =						\
					DT_INST_PROP_OR(inst, def_back_color_blue, 0xFF),	\
			},									\
		},										\
	};											\
	static const struct stm32_pclken pclken_##inst[] =			\
					 STM32_DT_INST_CLOCKS(inst);		\
										\
	static const struct display_stm32_ltdc_config stm32_ltdc_config_##inst = {		\
		.width = DT_INST_PROP(inst, width),						\
		.height = DT_INST_PROP(inst, height),						\
		.has_timings = DT_NODE_EXISTS(DT_INST_CHILD(inst, display_timings)),		\
		.timing = {									\
			IF_ENABLED(DT_NODE_EXISTS(DT_INST_CHILD(inst, display_timings)), (	\
			.hactive = DT_INST_PROP(inst, width),					\
			.vactive = DT_INST_PROP(inst, height),					\
			.hsync_len = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					hsync_len),						\
			.hfront_porch = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					hfront_porch),						\
			.hback_porch = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					hback_porch),						\
			.vsync_len = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					vsync_len),						\
			.vfront_porch = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					vfront_porch),						\
			.vback_porch = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					vback_porch),						\
			.hsync_active = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					hsync_active),						\
			.vsync_active = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					vsync_active),						\
			.de_active = DT_PROP(DT_INST_CHILD(inst, display_timings),		\
					de_active),						\
			.pixelclk_active = DT_PROP(DT_INST_CHILD(inst, display_timings),	\
					pixelclk_active),					\
			))									\
		},										\
		STM32_LTDC_GET_DISP_ON_GPIO(inst)						\
		STM32_LTDC_GET_BL_CTRL_GPIO(inst)						\
		.reset = RESET_DT_SPEC_INST_GET(0),						\
		.pclken = pclken_##inst,					\
		.pclk_len = DT_INST_NUM_CLOCKS(inst),				\
		STM32_LTDC_DEVICE_PINCTRL_GET(inst)						\
		.irq_config_func = stm32_ltdc_irq_config_func_##inst,				\
		.display_controller = DEVICE_DT_GET_OR_NULL(					\
			DT_INST_PHANDLE(inst, display_controller)),				\
	};											\
	DEVICE_DT_INST_DEFINE(inst,								\
			&stm32_ltdc_init,							\
			PM_DEVICE_DT_INST_GET(inst),						\
			&stm32_ltdc_data_##inst,						\
			&stm32_ltdc_config_##inst,						\
			POST_KERNEL,								\
			CONFIG_DISPLAY_INIT_PRIORITY,						\
			&stm32_ltdc_display_api);

DT_INST_FOREACH_STATUS_OKAY(STM32_LTDC_DEVICE)
