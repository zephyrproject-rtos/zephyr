/*
 * Copyright (C) 2024 Alif Semiconductor.
 * SPDX-License-Identifier: Apache-2.0
 */
#define DT_DRV_COMPAT tes_cdc_2_1

#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>

#include <string.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/device_mmio.h>
#include "display_cdc200.h"
#include <zephyr/cache.h>
#include <zephyr/linker/devicetree_regions.h>

LOG_MODULE_REGISTER(CDC200, CONFIG_DISPLAY_LOG_LEVEL);

/* Helper functions */
/* Global configuration setup functions. */
static void cdc200_shadow_reload_control(uintptr_t regs)
{
	sys_write32(CDC_SRCTRL_IMR, regs + CDC_SRCTRL);
}

static void cdc200_set_irq_mask(uintptr_t regs, uint32_t irqs)
{
	sys_write32(irqs, regs + CDC_IRQ_MASK0);
}

static uint32_t cdc200_get_irq_status(uintptr_t regs)
{
	return sys_read32(regs + CDC_IRQ_STATUS0);
}

static void cdc200_set_irq_clear(uintptr_t regs, uint32_t irqs)
{
	sys_write32(irqs, regs + CDC_IRQ_CLEAR0);
}

static void cdc200_global_enable(uintptr_t regs)
{
	uint32_t temp = sys_read32(regs + CDC_GLB_CTRL);

	temp |= CDC_GLB_CTRL_CDC_EN;
	sys_write32(temp, regs + CDC_GLB_CTRL);
}

static void cdc200_global_disable(uintptr_t regs)
{
	uint32_t temp = sys_read32(regs + CDC_GLB_CTRL);

	temp &= ~CDC_GLB_CTRL_CDC_EN;
	sys_write32(temp, regs + CDC_GLB_CTRL);
}

static void cdc200_irq_setup(const struct device *dev)
{
	uintptr_t regs = DEVICE_MMIO_GET(dev);

	/* Only the register reload IRQ is used, to complete framebuffer swaps */
	cdc200_set_irq_mask(regs, CDC_IRQ_REG_RELOAD);
}

static void cdc200_global_timings_set(const struct device *dev)
{
	uintptr_t regs = DEVICE_MMIO_GET(dev);
	const struct cdc200_config *config = dev->config;
	const struct cdc200_panel_config *panel_cfg = &config->panel_cfg;

	uint32_t sync_size = (((panel_cfg->hsync_len - 1) & 0xffff) << 16) +
			     ((panel_cfg->vsync_len - 1) & 0xffff);
	uint32_t back_porch =
		(((panel_cfg->hbp) & 0xffff) << 16) + ((panel_cfg->vbp) & 0xffff) + sync_size;
	uint32_t active_width = ((panel_cfg->active_width & 0xffff) << 16) +
				(panel_cfg->active_height & 0xffff) + back_porch;
	uint32_t total_width =
		((panel_cfg->hfp & 0xffff) << 16) + (panel_cfg->vfp & 0xffff) + active_width;

	/* Setup global signal polarity. */
	sys_write32(panel_cfg->polarity, regs + CDC_GLB_CTRL);

	/* Setup Global Timing registers. */
	sys_write32(sync_size, regs + CDC_SYNC_SIZE_CFG);
	sys_write32(back_porch, regs + CDC_BP_CFG);
	sys_write32(active_width, regs + CDC_ACTW_CFG);
	sys_write32(total_width, regs + CDC_TOTALW_CFG);
}

static void cdc200_global_set_bg_color(const struct device *dev)
{
	uintptr_t regs = DEVICE_MMIO_GET(dev);
	const struct cdc200_config *config = dev->config;

	sys_write32(config->bg_color, regs + CDC_BACKGND_COLOR);
}

/* Layer setup functions. */
static void cdc200_layer_enable(uintptr_t regs, enum cdc_layer idx)
{
	uint32_t temp = 0;

	switch (idx) {
	case CDC_LAYER_1:
		temp = sys_read32(regs + CDC_L1_CTRL);
		temp |= CDC_LN_CTRL_LAYER_EN;
		sys_write32(temp, regs + CDC_L1_CTRL);
		break;
	case CDC_LAYER_2:
		temp = sys_read32(regs + CDC_L2_CTRL);
		temp |= CDC_LN_CTRL_LAYER_EN;
		sys_write32(temp, regs + CDC_L2_CTRL);
		break;
	default:
		LOG_ERR("Incorrect Layer ID.");
	}
}

#if defined(CONFIG_PM_DEVICE)

static void cdc200_layer_disable(uintptr_t regs, enum cdc_layer idx)
{
	uint32_t temp = 0;

	switch (idx) {
	case CDC_LAYER_1:
		temp = sys_read32(regs + CDC_L1_CTRL);
		temp &= ~CDC_LN_CTRL_LAYER_EN;
		sys_write32(temp, regs + CDC_L1_CTRL);
		break;
	case CDC_LAYER_2:
		temp = sys_read32(regs + CDC_L2_CTRL);
		temp &= ~CDC_LN_CTRL_LAYER_EN;
		sys_write32(temp, regs + CDC_L2_CTRL);
		break;
	default:
		LOG_ERR("Incorrect Layer ID.");
	}
}

#endif /* CONFIG_PM_DEVICE */

static void cdc200_layer_blend_cfg_set(uintptr_t regs, enum cdc_layer idx, int f1, int f2)
{
	switch (idx) {
	case CDC_LAYER_1:
		sys_write32((f1 & CDC_LN_BLEND_CFG_F1_SEL_MASK) << CDC_LN_BLEND_CFG_F1_SEL_SHIFT |
				    (f2 & CDC_LN_BLEND_CFG_F2_SEL_MASK),
			    regs + CDC_L1_BLEND_CFG);
		break;
	case CDC_LAYER_2:
		sys_write32((f1 & CDC_LN_BLEND_CFG_F1_SEL_MASK) << CDC_LN_BLEND_CFG_F1_SEL_SHIFT |
				    (f2 & CDC_LN_BLEND_CFG_F2_SEL_MASK),
			    regs + CDC_L2_BLEND_CFG);
		break;
	default:
		LOG_ERR("Incorrect Layer ID.");
	}
}

static void cdc200_layer_const_alpha_set(uintptr_t regs, enum cdc_layer idx, int alpha)
{
	switch (idx) {
	case CDC_LAYER_1:
		sys_write32(alpha & CDC_LN_CONST_ALPHA_CONSTA_MASK, regs + CDC_L1_CONST_ALPHA);
		break;
	case CDC_LAYER_2:
		sys_write32(alpha & CDC_LN_CONST_ALPHA_CONSTA_MASK, regs + CDC_L2_CONST_ALPHA);
		break;
	default:
		LOG_ERR("Incorrect Layer ID.");
	}
}

static int cdc200_layer_fb_setup(const struct device *dev, enum cdc_layer idx)
{
	const struct cdc200_config *config = dev->config;
	const struct cdc200_layer_config *layer = config->layer + idx;
	struct cdc200_data *data = dev->data;
	uintptr_t regs = DEVICE_MMIO_GET(dev);
	/* Scan out the buffer currently owned by the display, which may be app-provided */
	uint8_t *fb = data->curr_fb[idx];
	/* No buffer yet: layer stays disabled, so the address is unused */
	const uint32_t fb_addr = (fb != NULL) ? (uint32_t)k_mem_phys_addr(fb) : 0U;

	const uint32_t fb_len = (layer->x_end - layer->x_start) * layer->pixel_size;
	const uint32_t fb_llen = fb_len + BUS_WIDTH;

	switch (idx) {
	case CDC_LAYER_1:
		sys_write32(fb_addr, regs + CDC_L1_CFB_ADDR);
		sys_write32(layer->fmt, regs + CDC_L1_PIX_FORMAT);
		sys_write32(
			((fb_len & CDC_LN_CFB_LENGTH_PITCH_MASK) << CDC_LN_CFB_LENGTH_PITCH_SHIFT) |
				(fb_llen & CDC_LN_CFB_LENGTH_LLENGTH_MASK),
			regs + CDC_L1_CFB_LENGTH);
		sys_write32(layer->y_end - layer->y_start, regs + CDC_L1_CFB_LINES);
		break;
	case CDC_LAYER_2:
		sys_write32(fb_addr, regs + CDC_L2_CFB_ADDR);
		sys_write32(layer->fmt, regs + CDC_L2_PIX_FORMAT);
		sys_write32(
			((fb_len & CDC_LN_CFB_LENGTH_PITCH_MASK) << CDC_LN_CFB_LENGTH_PITCH_SHIFT) |
				(fb_llen & CDC_LN_CFB_LENGTH_LLENGTH_MASK),
			regs + CDC_L2_CFB_LENGTH);
		sys_write32(layer->y_end - layer->y_start, regs + CDC_L2_CFB_LINES);
		break;
	default:
		LOG_ERR("Incorrect Layer ID.");
	}
	return 0;
}

static int cdc200_layer_dflt_color_set(const struct device *dev, enum cdc_layer idx)
{
	const struct cdc200_config *config = dev->config;
	const struct cdc200_layer_config *layer = config->layer + idx;
	const struct cdc200_panel_config *panel_cfg = &config->panel_cfg;
	uintptr_t regs = DEVICE_MMIO_GET(dev);
	uint32_t temp = 0;

	const uint32_t lw = layer->x_end - layer->x_start;
	const uint32_t lh = layer->y_end - layer->y_start;

	/*
	 * If the default color is not enabled or
	 * layer is enabled with no windowing - skip default layer color.
	 * Else, setup default layer color & enable blending with it.
	 */
	if (!layer->def_color_en || (layer->layer_en && (!(lw - panel_cfg->active_width) &&
							 !(lh - panel_cfg->active_height)))) {
		return 0;
	}

	switch (idx) {
	case CDC_LAYER_1:
		temp = sys_read32(regs + CDC_L1_CTRL);
		temp |= CDC_LN_CTRL_DFLT_CBLEND_EN;
		sys_write32(temp, regs + CDC_L1_CTRL);
		sys_write32(layer->def_color, regs + CDC_L1_DFLT_COLOR);
		break;
	case CDC_LAYER_2:
		temp = sys_read32(regs + CDC_L2_CTRL);
		temp |= CDC_LN_CTRL_DFLT_CBLEND_EN;
		sys_write32(temp, regs + CDC_L2_CTRL);
		sys_write32(layer->def_color, regs + CDC_L2_DFLT_COLOR);
		break;
	default:
		LOG_ERR("Incorrect Layer ID.");
	}
	return 0;
}

static void cdc200_layer_blending_setup(const struct device *dev, enum cdc_layer idx)
{
	const struct cdc200_config *config = dev->config;
	const struct cdc200_layer_config *layer = config->layer + idx;
	uintptr_t regs = DEVICE_MMIO_GET(dev);

	switch (layer->fmt) {
	case CDC_PIXEL_FORMAT_RGB888:
	case CDC_PIXEL_FORMAT_RGB565:
		cdc200_layer_blend_cfg_set(regs, idx, CDC_BLEND_CONST_ALPHA,
					   CDC_BLEND_CONST_ALPHA_INV);
		break;
	default:
		cdc200_layer_blend_cfg_set(regs, idx, layer->curr_layer_bf_f1,
					   layer->subj_layer_bf_f2);
	}
	cdc200_layer_const_alpha_set(regs, idx, layer->const_alpha);
}

static int cdc200_layer_window_set(const struct device *dev, enum cdc_layer idx)
{
	const struct cdc200_config *config = dev->config;
	const struct cdc200_layer_config *layer = config->layer + idx;
	const struct cdc200_panel_config *panel_cfg = &config->panel_cfg;
	uintptr_t regs = DEVICE_MMIO_GET(dev);

	uint32_t layer_hstart = panel_cfg->hsync_len + panel_cfg->hbp + layer->x_start;
	uint32_t layer_hend = panel_cfg->hsync_len + panel_cfg->hbp + layer->x_end - 1;
	uint32_t layer_vstart = panel_cfg->vsync_len + panel_cfg->vbp + layer->y_start;
	uint32_t layer_vend = panel_cfg->vsync_len + panel_cfg->vbp + layer->y_end - 1;

	if ((layer->x_end > panel_cfg->active_width) || (layer->y_end > panel_cfg->active_height)) {
		LOG_ERR("Incorrect window parameters for layer %d", idx + 1);
		return -EINVAL;
	}

	switch (idx) {
	case CDC_LAYER_1:
		sys_write32((layer_hstart & CDC_LN_WIN_HPOS_START_POS_MASK) |
				    ((layer_hend & CDC_LN_WIN_HPOS_STOP_POS_MASK)
				     << CDC_LN_WIN_HPOS_STOP_POS_SHIFT),
			    regs + CDC_L1_WIN_HPOS);
		sys_write32((layer_vstart & CDC_LN_WIN_VPOS_START_POS_MASK) |
				    ((layer_vend & CDC_LN_WIN_VPOS_STOP_POS_MASK)
				     << CDC_LN_WIN_VPOS_STOP_POS_SHIFT),
			    regs + CDC_L1_WIN_VPOS);
		break;
	case CDC_LAYER_2:
		sys_write32((layer_hstart & CDC_LN_WIN_HPOS_START_POS_MASK) |
				    ((layer_hend & CDC_LN_WIN_HPOS_STOP_POS_MASK)
				     << CDC_LN_WIN_HPOS_STOP_POS_SHIFT),
			    regs + CDC_L2_WIN_HPOS);
		sys_write32((layer_vstart & CDC_LN_WIN_VPOS_START_POS_MASK) |
				    ((layer_vend & CDC_LN_WIN_VPOS_STOP_POS_MASK)
				     << CDC_LN_WIN_VPOS_STOP_POS_SHIFT),
			    regs + CDC_L2_WIN_VPOS);
		break;
	default:
		LOG_ERR("Incorrect Layer ID.");
	}
	return 0;
}

static int cdc200_setup_registers(const struct device *dev)
{
	uintptr_t regs = DEVICE_MMIO_GET(dev);
	const struct cdc200_config *config = dev->config;
	const struct cdc200_layer_config *layer = config->layer;
	struct cdc200_data *data = dev->data;
	int ret = 0;

	/* Layer(s) setup */
	for (int i = CDC_LAYER_1; i <= CDC_LAYER_2; i++) {
		cdc200_layer_dflt_color_set(dev, i);
		cdc200_shadow_reload_control(regs);
		cdc200_layer_blending_setup(dev, i);
		if (layer[i].layer_en) {
			ret = cdc200_layer_window_set(dev, i);
			if (ret) {
				LOG_ERR("Failed setting window on layer - %d", (i + 1));
				return ret;
			}
			cdc200_layer_fb_setup(dev, i);
			/*
			 * Without a driver framebuffer there is nothing to fetch
			 * until the first write; cdc200_queue_swap() enables it then.
			 */
			if (data->curr_fb[i] != NULL) {
				cdc200_layer_enable(regs, i);
			}
		}
		cdc200_shadow_reload_control(regs);
	}

	/* Global registers setup */
	cdc200_global_timings_set(dev);
	cdc200_global_set_bg_color(dev);
	cdc200_irq_setup(dev);
	return 0;
}

/* API functions */
/* Generic APIs */
static int cdc200_blanking_on(const struct device *dev)
{
	const struct cdc200_config *config = dev->config;

	return display_blanking_on(config->panel_dev);
}

static int cdc200_blanking_off(const struct device *dev)
{
	const struct cdc200_config *config = dev->config;

	return display_blanking_off(config->panel_dev);
}

/*
 * Program data->next_fb[CDC_LAYER_1] into the layer shadow registers and
 * request a reload at the start of the next vertical blanking period. The
 * register reload IRQ then completes the swap. Called with data->lock held.
 */
static void cdc200_queue_swap(const struct device *dev)
{
	uintptr_t regs = DEVICE_MMIO_GET(dev);
	struct cdc200_data *data = dev->data;

	sys_write32((uint32_t)k_mem_phys_addr(data->next_fb[CDC_LAYER_1]), regs + CDC_L1_CFB_ADDR);
	if (data->curr_fb[CDC_LAYER_1] == NULL) {
		/* First buffer for this layer, see cdc200_setup_registers() */
		cdc200_layer_enable(regs, CDC_LAYER_1);
	}
	sys_write32(CDC_SRCTRL_VBR, regs + CDC_SRCTRL);
}

/* Allow two frame periods for a pending framebuffer swap to be latched */
static k_timeout_t cdc200_vsync_timeout(const struct device *dev)
{
	const struct cdc200_config *config = dev->config;
	const struct cdc200_panel_config *pcfg = &config->panel_cfg;
	const struct cdc200_data *data = dev->data;
	uint64_t htotal = pcfg->hsync_len + pcfg->hbp + pcfg->active_width + pcfg->hfp;
	uint64_t vtotal = pcfg->vsync_len + pcfg->vbp + pcfg->active_height + pcfg->vfp;

	return K_USEC(DIV_ROUND_UP(2U * htotal * vtotal * USEC_PER_SEC, data->clk_freq));
}

/* Check that a buffer descriptor and rectangle fit within the layer framebuffer */
static int cdc200_check_rect(const struct cdc200_layer_config *layer, const uint16_t x,
			     const uint16_t y, const struct display_buffer_descriptor *desc,
			     const void *buf)
{
	const uint32_t width = layer->x_end - layer->x_start;
	const uint32_t height = layer->y_end - layer->y_start;

	if (buf == NULL || desc->width == 0U || desc->height == 0U ||
	    desc->pitch < desc->width) {
		LOG_ERR("Invalid buffer descriptor");
		return -EINVAL;
	}

	if (((uint32_t)x + desc->width > width) || ((uint32_t)y + desc->height > height)) {
		LOG_ERR("Rectangle (%u, %u) %ux%u exceeds %ux%u", x, y, desc->width, desc->height,
			width, height);
		return -EINVAL;
	}

	return 0;
}

static int cdc200_generic_write(const struct device *dev, const uint16_t x, const uint16_t y,
			 const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct cdc200_config *config = dev->config;
	/* Always get config for Layer 0 by default. */
	const struct cdc200_layer_config *layer = config->layer;
	struct cdc200_data *data = dev->data;
	const uint8_t *src = buf;
	uint32_t width;
	uint8_t *dst, *fb;
	uint8_t *dst_start;
	const uint8_t *shown;
	uint16_t row;
	size_t pix_size;
	bool wait_vsync = false;
	bool seeded;
	bool swap_pending;
	k_spinlock_key_t key;
	int ret;

	ret = cdc200_check_rect(layer, x, y, desc, buf);
	if (ret != 0) {
		return ret;
	}

	width = layer->x_end - layer->x_start;
	pix_size = layer->pixel_size;

	if (desc->height == (layer->y_end - layer->y_start) && desc->width == width &&
	    desc->pitch == desc->width) {
		/* Full frame matching the layer 1 window layout- use buffer directly */
		dst_start = fb = (uint8_t *)buf;
		dst = ((uint8_t *)(buf)) + desc->buf_size;
		wait_vsync = true;
	} else {
		/* NULL without CONFIG_CDC200_DRIVER_FRAMEBUFFER or with layer 1 disabled */
		if (layer->fb == NULL) {
			LOG_ERR("Partial frame update requires driver framebuffer support");
			return -ENOTSUP;
		}
		/* Partial frame- use driver buffer with partial copy */
		fb = layer->fb;
		/* next_fb is only written by this function, no lock needed to read it */
		shown = data->next_fb[CDC_LAYER_1];
		seeded = (shown != NULL) && (shown != fb);
		if (seeded) {
			/*
			 * The latest frame is an application buffer from a full
			 * frame write. Copy it so the area outside this update is
			 * kept instead of showing stale driver framebuffer content.
			 */
			memcpy(fb, shown, layer->fb_size);
		}
		dst = fb + (y * width + x) * pix_size;
		dst_start = dst;
		for (row = 0; row < desc->height; row++) {
			memcpy(dst, src, desc->width * layer->pixel_size);
			dst += (width * layer->pixel_size);
			src += (desc->pitch * layer->pixel_size);
		}
		if (seeded) {
			dst_start = fb;
			dst = fb + layer->fb_size;
		}
	}

	/* Flush before publishing the buffer, the next reload may latch it */
	sys_cache_data_flush_range(dst_start, (size_t)(dst - dst_start));

	key = k_spin_lock(&data->lock);
	if (fb != data->next_fb[CDC_LAYER_1]) {
		/* Also cancels a pending swap when fb is the buffer on screen */
		data->next_fb[CDC_LAYER_1] = fb;
		cdc200_queue_swap(dev);
	}
	swap_pending = (fb != data->curr_fb[CDC_LAYER_1]);
	if (swap_pending) {
		/* Discard completions from swaps nobody waited for */
		k_sem_reset(&data->vsync_sem);
	}
	k_spin_unlock(&data->lock, key);

	/* Wait for the register reload that latches the new buffer address */
	if (wait_vsync && swap_pending) {
		if (k_sem_take(&data->vsync_sem, cdc200_vsync_timeout(dev)) != 0) {
			LOG_ERR("Timed out waiting for framebuffer swap");
			return -EIO;
		}
	}

	return 0;
}

static int cdc200_generic_read(const struct device *dev, const uint16_t x, const uint16_t y,
			const struct display_buffer_descriptor *desc, void *buf)
{
	const struct cdc200_config *config = dev->config;
	/* Always get config for Layer 0 by default. */
	const struct cdc200_layer_config *layer = config->layer;
	struct cdc200_data *data = dev->data;
	const uint8_t *src;
	uint8_t *dst = buf;
	uint32_t width;
	uint16_t row;
	size_t pix_size;
	int ret;

	ret = cdc200_check_rect(layer, x, y, desc, buf);
	if (ret != 0) {
		return ret;
	}

	src = data->curr_fb[CDC_LAYER_1];
	if (src == NULL) {
		/* Nothing has been written yet without a driver framebuffer */
		return -EAGAIN;
	}

	width = layer->x_end - layer->x_start;
	pix_size = layer->pixel_size;
	src += (y * width + x) * pix_size;

	for (row = 0; row < desc->height; row++) {
		memcpy(dst, src, desc->width * layer->pixel_size);
		src += (width * layer->pixel_size);
		dst += (desc->pitch * layer->pixel_size);
	}

	return 0;
}

static void *cdc200_generic_get_fb(const struct device *dev)
{
	struct cdc200_data *data = dev->data;
	void *ret = NULL;

	ret = (void *)data->curr_fb[CDC_LAYER_1];

	return ret;
}

static void cdc200_generic_get_caps(const struct device *dev,
				    struct display_capabilities *capabilities)
{
	const struct cdc200_config *config = dev->config;
	const struct cdc200_layer_config *layer = config->layer;

	memset(capabilities, 0, sizeof(*capabilities));
	/* Applications draw into layer 1, which may be a window within the panel */
	capabilities->x_resolution = layer->x_end - layer->x_start;
	capabilities->y_resolution = layer->y_end - layer->y_start;
	capabilities->supported_pixel_formats = config->supported_formats;
	capabilities->current_pixel_format = config->pixel_format;
	capabilities->current_orientation = DISPLAY_ORIENTATION_NORMAL;
}

static int cdc200_set_pixel_format(const struct device *dev, const pixel_format_t format)
{
	const struct cdc200_config *config = dev->config;

	/* The layer format and framebuffer size are fixed by devicetree */
	if (config->pixel_format != 0U && format == config->pixel_format) {
		return 0;
	}
	LOG_INF("Pixel Format change not supported.");
	return -ENOTSUP;
}

/* ISR function */
static void cdc200_isr(const struct device *dev)
{
	uintptr_t regs = DEVICE_MMIO_GET(dev);
	uint32_t irq_st = cdc200_get_irq_status(regs);
	struct cdc200_data *data = dev->data;

	if ((irq_st & CDC_IRQ_REG_RELOAD) != 0U) {
		cdc200_set_irq_clear(regs, CDC_IRQ_REG_RELOAD);

		k_spinlock_key_t key = k_spin_lock(&data->lock);
		uint8_t *next = data->next_fb[CDC_LAYER_1];

		/*
		 * Shadowed registers read back their working value. Only complete
		 * the swap once the queued address is live, as this reload may
		 * have happened just before cdc200_queue_swap() updated it.
		 */
		if (next != data->curr_fb[CDC_LAYER_1] &&
		    sys_read32(regs + CDC_L1_CFB_ADDR) == (uint32_t)k_mem_phys_addr(next)) {
			data->curr_fb[CDC_LAYER_1] = next;
			k_sem_give(&data->vsync_sem);
		}
		k_spin_unlock(&data->lock, key);
	}
}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
static int cdc200_setup_pixel_clock(const struct device *dev)
{
	const struct cdc200_config *config = dev->config;
	struct cdc200_data *data = dev->data;
	int ret;

	ret = clock_control_on(config->clk_dev, config->pix_cid);
	if (ret) {
		LOG_ERR("Pixel-CLK source configuration failed! ret - %d", ret);
		return ret;
	}

	ret = clock_control_set_rate(config->clk_dev, config->pix_cid,
			(clock_control_subsys_rate_t)data->clk_freq);
	if (ret) {
		LOG_ERR("Pixel-CLK set frequency failed! ret - %d", ret);
		return ret;
	}

	return 0;

}

static int cdc200_setup_clocks(const struct device *dev)
{
	const struct cdc200_config *config = dev->config;
	int ret;

	if (config->clk_dev == NULL) {
		/* This instance has no clocks property */
		return 0;
	}

	/* Enable DPI clock. */
	ret = clock_control_on(config->clk_dev, config->dpi_cid);
	if (ret) {
		LOG_ERR("Enable DPI clock source for APB & AXI interface failed! ret - %d", ret);
		return ret;
	}

	/* Setup and Enable Pixel clock. */
	ret = cdc200_setup_pixel_clock(dev);
	if (ret) {
		return ret;
	}

	return 0;
}

#if defined(CONFIG_PM_DEVICE)
static int cdc200_stop_clocks(const struct device *dev)
{
	const struct cdc200_config *config = dev->config;
	int ret;

	if (config->clk_dev == NULL) {
		/* This instance has no clocks property */
		return 0;
	}

	/* Stop pixel clock */
	ret = clock_control_off(config->clk_dev, config->pix_cid);
	if (ret) {
		LOG_ERR("Failed to disable pixel clock (%d)", ret);
		return ret;
	}

	/* Stop DPI/APB clock */
	ret = clock_control_off(config->clk_dev, config->dpi_cid);
	if (ret) {
		LOG_ERR("Failed to disable DPI clock (%d)", ret);
		return ret;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

static uint32_t cdc200_pixel_clock_valid(const struct device *dev)
{
	const struct cdc200_config *config = dev->config;
	const struct cdc200_panel_config *pcfg = &config->panel_cfg;
	struct cdc200_data *data = dev->data;
	uint32_t htotal = 0;
	uint32_t vtotal = 0;

	htotal = (pcfg->hsync_len + pcfg->hbp + pcfg->hfp + pcfg->active_width);
	vtotal = (pcfg->vsync_len + pcfg->vbp + pcfg->vfp + pcfg->active_height);

	LOG_DBG("Min pixel clock for 1 FPS required: %d", htotal * vtotal);
	LOG_DBG("Expected FPS: %f", (double)data->clk_freq / (htotal * vtotal));
	return ((htotal * vtotal) <= data->clk_freq);
}

/*
 * Enable the CDC clocks before panels initialize: the MIPI DSI host reads the
 * pixel clock rate when a panel attaches. This cannot be done in cdc200_init(),
 * which runs after the panel because the CDC forwards blanking to it.
 */
static int cdc200_clock_init(const struct device *dev)
{
	int ret;

	if (!cdc200_pixel_clock_valid(dev)) {
		LOG_ERR("Incorrect Pixel Clock value supplied in DTS.");
		return -EINVAL;
	}

	ret = cdc200_setup_clocks(dev);
	if (ret) {
		LOG_ERR("CDC200 Clock enable failed! Exiting!");
		return ret;
	}

	return 0;
}

BUILD_ASSERT(CONFIG_CDC200_CLOCK_INIT_PRIORITY < CONFIG_DISPLAY_INIT_PRIORITY,
	     "CDC200 clocks must be enabled before display panels initialize");
#if defined(CONFIG_MIPI_DSI)
BUILD_ASSERT(CONFIG_CDC200_CLOCK_INIT_PRIORITY < CONFIG_MIPI_DSI_INIT_PRIORITY,
	     "CDC200 clocks must be enabled before MIPI DSI hosts initialize");
#endif /* CONFIG_MIPI_DSI */
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks) */

static void cdc200_set_enable(const struct device *dev, bool enable)
{
	uintptr_t regs = DEVICE_MMIO_GET(dev);

	if (enable) {
		cdc200_global_enable(regs);
	} else {
		cdc200_global_disable(regs);
	}
}

/*
 * Apply a pinctrl state. Instances that only feed an on-chip encoder such as
 * the MIPI DSI host have no pinctrl configuration, and the sleep state is
 * optional.
 */
static int cdc200_apply_pinctrl(const struct device *dev, uint8_t state)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)
	const struct cdc200_config *config = dev->config;
	int ret;

	if (config->pcfg == NULL) {
		return 0;
	}

	ret = pinctrl_apply_state(config->pcfg, state);
	if (ret == -ENOENT && state == PINCTRL_STATE_SLEEP) {
		return 0;
	}

	return ret;
#else
	ARG_UNUSED(dev);
	ARG_UNUSED(state);

	return 0;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0) */
}

/* Init function */
static int cdc200_init(const struct device *dev)
{
	const struct cdc200_config *config = dev->config;
	const struct cdc200_panel_config *pcfg = &config->panel_cfg;
	const struct cdc200_layer_config *layer = NULL;
	struct cdc200_data *data = dev->data;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	LOG_DBG("MMIO address - 0x%x", (uint32_t)DEVICE_MMIO_GET(dev));

	data->dev = dev;
	k_sem_init(&data->vsync_sem, 0, 1);

	ret = cdc200_apply_pinctrl(dev, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Failed to apply default pinctrl state (%d)", ret);
		return ret;
	}

	/* Setup the CDC200 controller... */
	ret = cdc200_setup_registers(dev);
	if (ret) {
		return ret;
	}

	/* Enable controller */
	cdc200_set_enable(dev, true);

	config->irq_config_func(dev);

	LOG_DBG("Device setup parameters.");
	LOG_DBG("\tIRQ number for register reload interrupt - %d", config->irq);
	LOG_DBG("\tEnabled Layers - %d", data->layer_count);
	LOG_DBG("\tBackground color - 0x%06x", config->bg_color);
	LOG_DBG("\thtimings(%d, %d, %d, %d)\tvtimings(%d, %d, %d, %d)",
			pcfg->hsync_len, pcfg->hbp, pcfg->active_width, pcfg->hfp,
			pcfg->vsync_len, pcfg->vbp, pcfg->active_height, pcfg->vfp);

	LOG_DBG("Layer Parameters.");
	for (uint32_t i = CDC_LAYER_1; i < CDC_LAYER_MAX; i++) {
		layer = config->layer + i;
		LOG_DBG("\tLayer %d FB-Addr - 0x%x", (i + 1), (uint32_t)layer->fb);
		LOG_DBG("\tLayer %d FB size - %d", (i + 1), layer->fb_size);
		LOG_DBG("\tLayer %d FB Format - %d", (i + 1), layer->fmt);

		LOG_DBG("\tLayer %d windowing (x0, y0) - (%d, %d)", (i + 1),
			layer->x_start, layer->y_start);
		LOG_DBG("\tLayer %d windowing (x1, y1) - (%d, %d)", (i + 1),
			layer->x_end, layer->y_end);
	}
	return 0;
}

static DEVICE_API(display, cdc200_display_api) = {
	.blanking_on = cdc200_blanking_on,
	.blanking_off = cdc200_blanking_off,
	.write = cdc200_generic_write,
	.read = cdc200_generic_read,
	.get_framebuffer = cdc200_generic_get_fb,
	.get_capabilities = cdc200_generic_get_caps,
	.set_pixel_format = cdc200_set_pixel_format,
};

#if defined(CONFIG_PM_DEVICE)

/**
 * @brief CDC200 suspend handler.
 *
 * Stops CDC200 display output, disables all active layers, and gates
 * the pixel and DPI clocks. Does not currently save layer/enable state;
 * resume unconditionally reprograms all registers from devicetree config.
 *
 * @param dev CDC200 device struct.
 * @return 0 on success, negative errno otherwise.
 */
static int cdc200_suspend(const struct device *dev)
{
	uintptr_t regs = DEVICE_MMIO_GET(dev);
	int ret;

	/* Stop display fetch/output */
	cdc200_set_enable(dev, false);

	/* Disable all enabled layers */
	for (int i = CDC_LAYER_1; i < CDC_LAYER_MAX; i++) {
		cdc200_layer_disable(regs, i);
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
	ret = cdc200_stop_clocks(dev);
	if (ret) {
		return ret;
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks) */

	ret = cdc200_apply_pinctrl(dev, PINCTRL_STATE_SLEEP);
	if (ret < 0) {
		LOG_ERR("Failed to apply sleep pinctrl state");
		return ret;
	}

	LOG_DBG("PM: Suspended %s", dev->name);

	return 0;
}

/**
 * @brief CDC200 resume handler.
 *
 * Restores pinctrl, clocks, and register state.
 * All layers and outputs are reprogrammed unconditionally from config;
 * this does not currently track or restore the pre-suspend enable state.
 *
 * @param dev CDC200 device struct.
 * @return 0 on success, negative errno otherwise.
 */
static int cdc200_resume(const struct device *dev)
{
	struct cdc200_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	ret = cdc200_apply_pinctrl(dev, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Failed to apply default pinctrl state");
		return ret;
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
	/* Re-enable clocks */
	ret = cdc200_setup_clocks(dev);
	if (ret) {
		LOG_ERR("Failed to restore clocks");
		return ret;
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks) */

	/* Reprogram all CDC200 registers */
	ret = cdc200_setup_registers(dev);
	if (ret) {
		LOG_ERR("Failed to restore registers");
		return ret;
	}

	/* Register setup rewrites CDC_GLB_CTRL with CDC_EN cleared */
	cdc200_set_enable(dev, true);

	/* Register setup restored curr_fb, queue a swap pending at suspend again */
	key = k_spin_lock(&data->lock);
	if (data->next_fb[CDC_LAYER_1] != data->curr_fb[CDC_LAYER_1]) {
		cdc200_queue_swap(dev);
	}
	k_spin_unlock(&data->lock, key);

	LOG_DBG("PM: Resumed %s", dev->name);

	return 0;
}

/**
 * @brief CDC200 PM device action handler
 *
 * Handles power management state transitions for the CDC200 device.
 *
 * @param dev CDC200 device struct
 * @param action PM device action
 * @return 0 if successful, negative errno otherwise
 */
static int cdc200_pm_action(const struct device *dev, enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		return cdc200_resume(dev);

	case PM_DEVICE_ACTION_SUSPEND:
		return cdc200_suspend(dev);

	case PM_DEVICE_ACTION_TURN_OFF:
	case PM_DEVICE_ACTION_TURN_ON:
		/* Power domain handling is automatic via the PM framework */
		return 0;

	default:
		return -ENOTSUP;
	}
}
#endif /* CONFIG_PM_DEVICE */

/***************** Per-layer Pixel size calculation Macros. ******************/
#define CDC200_PIXEL_SIZE_IDX_0         4 /* ARGB-8888 */
#define CDC200_PIXEL_SIZE_IDX_1         3 /* RGB-888 */
#define CDC200_PIXEL_SIZE_IDX_2         2 /* RGB-565 */
#define CDC200_PIXEL_SIZE_IDX_3         4 /* RGBA-8888 */
#define CDC200_PIXEL_SIZE_IDX_4         1 /* AL-44 */
#define CDC200_PIXEL_SIZE_IDX_5         1 /* L-8 */
#define CDC200_PIXEL_SIZE_IDX_6         2 /* ARGB-1555 */
#define CDC200_PIXEL_SIZE_IDX_7         2 /* ARGB-4444 */
#define CDC200_PIXEL_SIZE_IDX_8         0 /* Undefined */
#define CDC200_PIXEL_SIZE_IDX_UNDEFINED CDC200_PIXEL_SIZE_IDX_8

/*
 * Zephyr pixel format per pixel-fmt-l1 enum index. Formats without an exact
 * Zephyr equivalent map to 0. The CDC reads pixels as little-endian words, so
 * e.g. CDC ARGB8888 is stored as B, G, R, A bytes like PIXEL_FORMAT_ARGB_8888.
 */
#define CDC200_ZEPHYR_FMT_IDX_0         PIXEL_FORMAT_ARGB_8888
#define CDC200_ZEPHYR_FMT_IDX_1         PIXEL_FORMAT_RGB_888
#define CDC200_ZEPHYR_FMT_IDX_2         PIXEL_FORMAT_RGB_565
#define CDC200_ZEPHYR_FMT_IDX_3         PIXEL_FORMAT_RGBA_8888
#define CDC200_ZEPHYR_FMT_IDX_4         0 /* AL-44 */
#define CDC200_ZEPHYR_FMT_IDX_5         0 /* L-8, value also used as alpha */
#define CDC200_ZEPHYR_FMT_IDX_6         0 /* ARGB-1555 */
#define CDC200_ZEPHYR_FMT_IDX_7         0 /* ARGB-4444 */
#define CDC200_ZEPHYR_FMT_IDX_8         0 /* Undefined */
#define CDC200_ZEPHYR_FMT_IDX_UNDEFINED CDC200_ZEPHYR_FMT_IDX_8

#define CDC200_ZEPHYR_FMT(i)                                                                       \
	UTIL_CAT(CDC200_ZEPHYR_FMT_IDX_, DT_INST_ENUM_IDX_OR(i, pixel_fmt_l1, UNDEFINED))

#define LAYER_PROPERTY(prop, i) UTIL_CAT(prop, i)

#define CDC200_PIXEL_SIZE_LAYER(i, n)                                                              \
	UTIL_CAT(CDC200_PIXEL_SIZE_IDX_,                                                           \
		 DT_INST_ENUM_IDX_OR(i, LAYER_PROPERTY(pixel_fmt_l, n), UNDEFINED))

/*
 * Place framebuffers in the memory-region node if one is set and it is not
 * already the default RAM, which needs no custom section.
 */
#define CDC200_FB_REGION(i) DT_INST_PHANDLE(i, memory_region)

/*
 * Align framebuffers to at least the 8 byte CDC AXI bus word, and to the data
 * cache line so they do not share cache lines with unrelated data.
 */
#if defined(CONFIG_DCACHE_LINE_SIZE) && (CONFIG_DCACHE_LINE_SIZE > 8)
#define CDC200_FB_ALIGN CONFIG_DCACHE_LINE_SIZE
#else
#define CDC200_FB_ALIGN 8
#endif

#define FRAME_BUFFER_SECTION(i)                                                                    \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(i, memory_region),                                       \
		    (COND_CODE_0(DT_SAME_NODE(CDC200_FB_REGION(i), DT_CHOSEN(zephyr_sram)),        \
				 (Z_GENERIC_SECTION(                                               \
					 LINKER_DT_NODE_REGION_NAME(CDC200_FB_REGION(i)))),        \
				 ())),                                                             \
		    ())

#define CDC200_PROP(i, name, fallback) \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(i, name), (DT_INST_PROP(i, name)), (fallback))

#define CDC200_WIN_X0(i, n) CDC200_PROP(i, win_x0_l##n, 0)
#define CDC200_WIN_Y0(i, n) CDC200_PROP(i, win_y0_l##n, 0)
#define CDC200_WIN_X1(i, n) CDC200_PROP(i, win_x1_l##n, DT_INST_PROP(i, width))
#define CDC200_WIN_Y1(i, n) CDC200_PROP(i, win_y1_l##n, DT_INST_PROP(i, height))

/* An enabled layer needs a pixel format and a non-empty window inside the panel */
#define CDC200_LAYER_CHECK(i, n)                                                                   \
	BUILD_ASSERT(!DT_INST_PROP(i, enable_l##n) ||                                              \
		     (CDC200_PIXEL_SIZE_LAYER(i, n) != 0 &&                                        \
		      CDC200_WIN_X0(i, n) < CDC200_WIN_X1(i, n) &&                                 \
		      CDC200_WIN_X1(i, n) <= DT_INST_PROP(i, width) &&                             \
		      CDC200_WIN_Y0(i, n) < CDC200_WIN_Y1(i, n) &&                                 \
		      CDC200_WIN_Y1(i, n) <= DT_INST_PROP(i, height)),                             \
		     "CDC200 layer " #n " needs a pixel format and a window within the panel")

#define FB_SIZE(i, layer) \
	(CDC200_PIXEL_SIZE_LAYER(i, layer) * \
	 ((CDC200_PROP(i, win_x1_l##layer, DT_INST_PROP(i, width)) - \
	   CDC200_PROP(i, win_x0_l##layer, 0)) * \
	  (CDC200_PROP(i, win_y1_l##layer, DT_INST_PROP(i, height)) - \
	   CDC200_PROP(i, win_y0_l##layer, 0))))

#ifdef CONFIG_CDC200_DRIVER_FRAMEBUFFER

#define ALLOCATE_FB1(i)                                                                            \
	IF_ENABLED(                                                                                \
		DT_INST_PROP(i, enable_l1),                                                        \
		(static uint8_t FRAME_BUFFER_SECTION(i) __aligned(CDC200_FB_ALIGN)                 \
			fb1_##i[FB_SIZE(i, 1)]))                                                   \

#define ALLOCATE_FB2(i)                                                                            \
	IF_ENABLED(                                                                                \
		DT_INST_PROP(i, enable_l2),                                                        \
		(static uint8_t FRAME_BUFFER_SECTION(i) __aligned(CDC200_FB_ALIGN)                 \
			fb2_##i[FB_SIZE(i, 2)]))

#define FB1(i) COND_CODE_1(DT_INST_PROP(i, enable_l1), (fb1_##i), (NULL))

#define FB2(i) COND_CODE_1(DT_INST_PROP(i, enable_l2), (fb2_##i), (NULL))

#else

#define ALLOCATE_FB1(i)
#define ALLOCATE_FB2(i)
#define FB1(i) (NULL)
#define FB2(i) (NULL)
#endif

/********************** PinCtrl define. **********************/
/* Only instances driving the parallel DPI pins have a pinctrl configuration */
#define CDC200_PINCTRL_INIT(n)                                                                     \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, pinctrl_0), (PINCTRL_DT_INST_DEFINE(n)))
#define CDC200_PINCTRL_GET(n)                                                                      \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, pinctrl_0),                                         \
		    (PINCTRL_DT_INST_DEV_CONFIG_GET(n)), (NULL))

#define CDC200_GET_CLK(i)                                                                         \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(i, clocks),                                              \
		(.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(i)),                                \
		 .dpi_cid = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(i,                \
			 dpi_clk_en, clkid),                                                      \
		 .pix_cid = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(i,                \
			 pixel_clk, clkid),))

/* Clock setup ahead of panel initialization, see cdc200_clock_init() */
#define CDC200_CLOCK_INIT(i)                                                                       \
	static int cdc200_clocks_##i(void)                                                         \
	{                                                                                          \
		return cdc200_clock_init(DEVICE_DT_INST_GET(i));                                   \
	}                                                                                          \
	SYS_INIT(cdc200_clocks_##i, POST_KERNEL, CONFIG_CDC200_CLOCK_INIT_PRIORITY);

/********************** Device Definition per instance Macros. ***********************/
#define CDC200_DEFINE(i)                                                                           \
	CDC200_LAYER_CHECK(i, 1);                                                                  \
	CDC200_LAYER_CHECK(i, 2);                                                                  \
	CDC200_PINCTRL_INIT(i);                                                                    \
	static void cdc200_config_func_##i(const struct device *dev);                              \
                                                                                                   \
	ALLOCATE_FB1(i);                                                                           \
	ALLOCATE_FB2(i);                                                                           \
	static const pixel_format_t cdc200_formats_##i[] = {CDC200_ZEPHYR_FMT(i), 0};              \
	static const struct cdc200_config config##i = {                                            \
		.pixel_format = CDC200_ZEPHYR_FMT(i),                                              \
		.supported_formats = cdc200_formats_##i,                                           \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(i)),                                              \
                                                                                                   \
		.irq = DT_INST_IRQ_BY_NAME(i, reg_reload_0, irq),                                  \
		.irq_config_func = cdc200_config_func_##i,                                         \
		.pcfg = CDC200_PINCTRL_GET(i),                                                     \
		.bg_color = DT_INST_PROP(i, bg_color),                                             \
		.panel_dev = DEVICE_DT_GET(DT_INST_PHANDLE(i, panel_dev)),                         \
                                                                                                   \
		CDC200_GET_CLK(i)                                                                  \
                                                                                                   \
		.panel_cfg =                                                                       \
			{                                                                          \
				.polarity = COND_CODE_1(DT_PROP(DT_INST_CHILD(i, display_timings), \
							hsync_active),                             \
							CDC_GLB_CTRL_HSPOL, (0)) |                 \
					    COND_CODE_1(DT_PROP(DT_INST_CHILD(i, display_timings), \
							vsync_active),                             \
							CDC_GLB_CTRL_VSPOL, (0)) |                 \
					    COND_CODE_0(DT_PROP(DT_INST_CHILD(i, display_timings), \
							de_active),                                \
							CDC_GLB_CTRL_BLPOL, (0)) |                 \
					    COND_CODE_1(DT_PROP(DT_INST_CHILD(i, display_timings), \
							pixelclk_active),                          \
							CDC_GLB_CTRL_PCLKPOL, (0)),                \
                                                                                                   \
				.hsync_len = DT_PROP(DT_INST_CHILD(i, display_timings), hsync_len),\
				.vsync_len = DT_PROP(DT_INST_CHILD(i, display_timings), vsync_len),\
				                                                                   \
				.hbp = DT_PROP(DT_INST_CHILD(i, display_timings), hback_porch),    \
				.vbp = DT_PROP(DT_INST_CHILD(i, display_timings), vback_porch),    \
				                                                                   \
				.active_width = DT_INST_PROP(i, width),                            \
				.active_height = DT_INST_PROP(i, height),                          \
				                                                                   \
				.hfp = DT_PROP(DT_INST_CHILD(i, display_timings), hfront_porch),   \
				.vfp = DT_PROP(DT_INST_CHILD(i, display_timings), vfront_porch),   \
			},                                                                         \
		.layer[0] =                                                                        \
			{                                                                          \
				.layer_en = DT_INST_PROP(i, enable_l1),                            \
				.fb = FB1(i),                                                      \
				.fb_size = FB_SIZE(i, 1),                                          \
				.fmt = DT_INST_ENUM_IDX_OR(i, pixel_fmt_l1,                        \
							   CDC_PIXEL_FORMAT_UNDEFINED),            \
				.pixel_size = CDC200_PIXEL_SIZE_LAYER(i, 1),                       \
				.def_color_en = DT_INST_NODE_HAS_PROP(i, def_back_color_l1),       \
				.def_color =                                                       \
					COND_CODE_1(DT_INST_NODE_HAS_PROP(i, def_back_color_l1),   \
						    (DT_INST_PROP(i, def_back_color_l1)), (0)),    \
				.x_start = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, win_x0_l1),        \
						  (DT_INST_PROP(i, win_x0_l1)),                    \
						  (0)),                                            \
				.y_start = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, win_y0_l1),        \
						  (DT_INST_PROP(i, win_y0_l1)),                    \
						  (0)),                                            \
				.x_end = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, win_x1_l1),          \
						  (DT_INST_PROP(i, win_x1_l1)),                    \
						  (DT_INST_PROP(i, width))),                       \
				.y_end = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, win_y1_l1),          \
						  (DT_INST_PROP(i, win_y1_l1)),                    \
						  (DT_INST_PROP(i, height))),                      \
				.const_alpha = (uint8_t)DT_INST_PROP(i, const_alpha_l1),           \
				.curr_layer_bf_f1 = DT_INST_PROP(i, blend_factor1_l1),             \
				.subj_layer_bf_f2 = DT_INST_PROP(i, blend_factor2_l1),             \
			},                                                                         \
		.layer[1] =                                                                        \
			{                                                                          \
				.layer_en = DT_INST_PROP(i, enable_l2),                            \
				.fb = FB2(i),                                                      \
				.fb_size = FB_SIZE(i, 2),                                          \
				.fmt = DT_INST_ENUM_IDX_OR(i, pixel_fmt_l2,                        \
							   CDC_PIXEL_FORMAT_UNDEFINED),            \
				.pixel_size = CDC200_PIXEL_SIZE_LAYER(i, 2),                       \
				.def_color_en = DT_INST_NODE_HAS_PROP(i, def_back_color_l2),       \
				.def_color =                                                       \
					COND_CODE_1(DT_INST_NODE_HAS_PROP(i, def_back_color_l2),   \
						    (DT_INST_PROP(i, def_back_color_l2)), (0)),    \
				.x_start = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, win_x0_l2),        \
						  (DT_INST_PROP(i, win_x0_l2)),                    \
						  (0)),                                            \
				.y_start = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, win_y0_l2),        \
						  (DT_INST_PROP(i, win_y0_l2)),                    \
						  (0)),                                            \
				.x_end = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, win_x1_l2),          \
						  (DT_INST_PROP(i, win_x1_l2)),                    \
						  (DT_INST_PROP(i, width))),                       \
				.y_end = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, win_y1_l2),          \
						  (DT_INST_PROP(i, win_y1_l2)),                    \
						  (DT_INST_PROP(i, height))),                      \
				.const_alpha = (uint8_t)DT_INST_PROP(i, const_alpha_l2),           \
				.curr_layer_bf_f1 = DT_INST_PROP(i, blend_factor1_l2),             \
				.subj_layer_bf_f2 = DT_INST_PROP(i, blend_factor2_l2),             \
			},                                                                         \
	};                                                                                         \
                                                                                                   \
	static struct cdc200_data data##i = {                                                      \
		.layer_count = DT_INST_PROP(i, enable_l1) + DT_INST_PROP(i, enable_l2),            \
		.curr_fb[0] = FB1(i),                                                              \
		.next_fb[0] = FB1(i),                                                              \
		.curr_fb[1] = FB2(i),                                                              \
		.next_fb[1] = FB2(i),                                                              \
		.clk_freq = DT_PROP(DT_INST_CHILD(i, display_timings), clock_frequency)            \
	};                                                                                         \
                                                                                                   \
	IF_ENABLED(CONFIG_PM_DEVICE, (PM_DEVICE_DT_INST_DEFINE(i, cdc200_pm_action);))             \
	DEVICE_DT_INST_DEFINE(i, cdc200_init, PM_DEVICE_DT_INST_GET(i), &data##i, &config##i,      \
			      POST_KERNEL, CONFIG_CDC200_INIT_PRIORITY, &cdc200_display_api);      \
												   \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(i, clocks), (CDC200_CLOCK_INIT(i)))                       \
                                                                                                   \
	static void cdc200_config_func_##i(const struct device *dev)                               \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(i, reg_reload_0, irq),                             \
			    DT_INST_IRQ_BY_NAME(i, reg_reload_0, priority), cdc200_isr,            \
			    DEVICE_DT_INST_GET(i), 0);                                             \
		irq_enable(DT_INST_IRQ_BY_NAME(i, reg_reload_0, irq));                             \
	}

DT_INST_FOREACH_STATUS_OKAY(CDC200_DEFINE);
