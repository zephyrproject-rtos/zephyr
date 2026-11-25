/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Microchip SAM LCD controller per-layer display driver. Each hardware
 * layer registers as an independent Zephyr display device. The parent
 * driver handles shared controller resources.
 */

/*
 * Each layer child node ("microchip,xlcdc-g1-layer") is its own devicetree
 * instance of the layer compatible, whatever controller it belongs to.
 */
#define DT_DRV_COMPAT microchip_xlcdc_g1_layer

#include <string.h>

#include <soc.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "display_mchp_xlcdc_g1.h"

LOG_MODULE_REGISTER(display_mchp_xlcdc_g1_layer, CONFIG_DISPLAY_LOG_LEVEL);

/* HEO scaling factors: 4 integer + 20 fractional bits (DS60001851E 48.6.13) */
#define XLCDC_SCALE_FRAC_BITS 20U
#define XLCDC_SCALE_UNITY     (1U << XLCDC_SCALE_FRAC_BITS)

/* ========================================================================= */
/*                       Overlay blend factors                               */
/* ========================================================================= */

/*
 * Blending factors written to LCDC_OVR1CFG9 / LCDC_OVR2CFG9 / LCDC_HEOCFG12.
 * Field encodings per the SAMA7D6 series data sheet (DS60001851E, Image
 * Subsystem, "Overlay Blender Attributes" and the per-layer CFG registers):
 *
 *   SFACTC = 4  A0_MUL_AS    src color x (A0/255 * src alpha)
 *   SFACTA = 1  ONE          src alpha  x 1
 *   DFACTC = 6  M_A0_MUL_AS  dst color x (1 - A0/255 * src alpha)
 *   DFACTA = 2  M_A0_MUL_AS  dst alpha  x (1 - A0/255 * src alpha)
 *
 * That is Porter-Duff SRC_OVER, with the layer's global alpha (A0) scaling the
 * per-pixel source alpha. The same encodings hold in the SAM9X7 series data
 * sheet (DS60001813).
 */
#define XLCDC_BLEND_SFACTC        LCDC_OVR1CFG9_SFACTC_A0_MUL_AS_Val
/*
 * A source whose color is already multiplied by its alpha
 * (mchp_xlcdc_g1_set_premultiplied()): SFACTC = 2, A0 (src color x A0/255,
 * DS60001851E LCDC_OVR1CFG9 / LCDC_HEOCFG12 SFACTC table). With DFACTC = 6
 * that is premultiplied SRC_OVER, scaled by A0.
 */
#define XLCDC_BLEND_SFACTC_PREMUL LCDC_OVR1CFG9_SFACTC_A0_Val
#define XLCDC_BLEND_SFACTA        LCDC_OVR1CFG9_SFACTA_ONE_Val
#define XLCDC_BLEND_DFACTC        LCDC_OVR1CFG9_DFACTC_M_A0_MUL_AS_Val
#define XLCDC_BLEND_DFACTA        LCDC_OVR1CFG9_DFACTA_M_A0_MUL_AS_Val

/* The overlays share the OVR1 encodings, as the comment above says. */
BUILD_ASSERT(LCDC_HEOCFG12_SFACTC_A0_MUL_AS_Val == XLCDC_BLEND_SFACTC &&
	     LCDC_HEOCFG12_SFACTC_A0_Val == XLCDC_BLEND_SFACTC_PREMUL &&
	     LCDC_HEOCFG12_SFACTA_ONE_Val == XLCDC_BLEND_SFACTA &&
	     LCDC_HEOCFG12_DFACTC_M_A0_MUL_AS_Val == XLCDC_BLEND_DFACTC &&
	     LCDC_HEOCFG12_DFACTA_M_A0_MUL_AS_Val == XLCDC_BLEND_DFACTA);
#if XLCDC_HAS_OVR2
BUILD_ASSERT(LCDC_OVR2CFG9_SFACTC_A0_MUL_AS_Val == XLCDC_BLEND_SFACTC &&
	     LCDC_OVR2CFG9_SFACTC_A0_Val == XLCDC_BLEND_SFACTC_PREMUL &&
	     LCDC_OVR2CFG9_SFACTA_ONE_Val == XLCDC_BLEND_SFACTA &&
	     LCDC_OVR2CFG9_DFACTC_M_A0_MUL_AS_Val == XLCDC_BLEND_DFACTC &&
	     LCDC_OVR2CFG9_DFACTA_M_A0_MUL_AS_Val == XLCDC_BLEND_DFACTA);
#endif

/*
 * Filter taps shift of the scaler channels (LCDC_HEOCFG30/31 xxCFG), 1 in the
 * data sheet's scaler use cases (DS60001851E Tables 48.59 to 48.61).
 */
#define XLCDC_HEO_TAPS_SHIFT 1U

/* ========================================================================= */
/*                       Layer config / data structures                      */
/* ========================================================================= */

/* Chroma subsampling of an HEO source, for the scaler's chroma channel. */
enum xlcdc_chroma {
	XLCDC_CHROMA_444, /* RGB or YCbCr 4:4:4: chroma as luma */
	XLCDC_CHROMA_422, /* half horizontal chroma resolution */
	XLCDC_CHROMA_420, /* half horizontal and vertical chroma resolution */
};

struct xlcdc_layer_config {
	const struct device *parent;
	enum xlcdc_layer_type type;
	uint8_t pixel_format;
	uint8_t default_r;
	uint8_t default_g;
	uint8_t default_b;
	uint8_t global_alpha;
	bool heo_video_priority;
	uint16_t width;  /* window at init: the devicetree width or the panel's */
	uint16_t height; /* window at init: the devicetree height or the panel's */
	uint16_t x_origin;
	uint16_t y_origin;
	bool no_alloc_fb;
	uint8_t *fb_mem; /* static framebuffer(s), NULL if no_alloc_fb */
};

struct xlcdc_layer_data {
	void *fb[2];       /* fb[0] = primary, fb[1] = secondary (double-buf) */
	uint32_t fb_size;  /* size of a single framebuffer */
	uint8_t front_idx; /* which fb[] is currently displayed */
	uint16_t win_w;
	uint16_t win_h;
	uint8_t pixel_format;
	uint8_t alpha;
	bool dma_enabled;
	const void *active_buf; /* buffer address currently in DMA registers */
	const void *scan_addr;  /* scanout override (NULL = own framebuffer) */
	int32_t xstride;        /* line stride for scan_addr, in bytes */
	/*
	 * The buffer partial writes draw into holds the screen's other pixels
	 * already (cleared when a different buffer is shown).
	 */
	bool draw_synced;

	/*
	 * Base layer only: discard-area (no-fetch) state. DISCEN shares
	 * LCDC_BASECFG4 with the DMA enable bit, so it has to be tracked here
	 * and rewritten whenever DMA is toggled.
	 */
	bool disc_enabled;

	/* HEO only: source image size the scaler maps onto the window. */
	uint16_t heo_img_w;
	uint16_t heo_img_h;
	enum xlcdc_chroma heo_chroma; /* chroma subsampling of the source */
	bool heo_yuv;                 /* shows a YCbCr surface (heo_yuv_mode) */
	enum mchp_xlcdc_g1_heo_ycc_mode heo_yuv_mode;
	bool heo_above; /* VIDPRI: HEO above OVR1 */
	bool premul;    /* source color already multiplied by its alpha */
};

/* Largest window or image side: the 11-bit size fields hold size - 1. */
#define XLCDC_SIZE_MAX ((LCDC_OVR1CFG3_XSIZE_Msk >> LCDC_OVR1CFG3_XSIZE_Pos) + 1U)
/* Largest position: the 11-bit position fields. */
#define XLCDC_POS_MAX  (LCDC_OVR1CFG2_XPOS_Msk >> LCDC_OVR1CFG2_XPOS_Pos)

/*
 * Framebuffer address alignment: covers the pixel alignment (at most 4 B, see
 * xlcdc_align()), the data cache line (64 B Cortex-A7, 32 B ARM926EJ-S) and one
 * DMA burst (BLEN INCR32: 32 beats of 4 B), so bursts start aligned.
 */
#define XLCDC_FB_ALIGN 128U

/* ========================================================================= */
/*                       Layer DMA and address helpers                       */
/* ========================================================================= */

static void xlcdc_layer_set_fb_addr(lcdc_registers_t *regs, enum xlcdc_layer_type type,
				    uint32_t addr)
{
	switch (type) {
	case XLCDC_LAYER_BASE:
		regs->LCDC_BASEFBA = addr;
		break;
	case XLCDC_LAYER_OVR1:
		regs->LCDC_OVR1FBA = addr;
		break;
	case XLCDC_LAYER_HEO:
		regs->LCDC_HEO[0].LCDC_HEOYFBA = addr;
		break;
#if XLCDC_HAS_OVR2
	case XLCDC_LAYER_OVR2:
		regs->LCDC_OVR2FBA = addr;
		break;
#endif
	default:
		break;
	}
}

static void xlcdc_layer_set_xstride(lcdc_registers_t *regs, enum xlcdc_layer_type type,
				    int32_t xstride)
{
	switch (type) {
	case XLCDC_LAYER_BASE:
		regs->LCDC_BASECFG2 = LCDC_BASECFG2_XSTRIDE((uint32_t)xstride);
		break;
	case XLCDC_LAYER_OVR1:
		regs->LCDC_OVR1CFG4 = LCDC_OVR1CFG4_XSTRIDE((uint32_t)xstride);
		break;
	case XLCDC_LAYER_HEO:
		regs->LCDC_HEOCFG5 = LCDC_HEOCFG5_XSTRIDE((uint32_t)xstride);
		break;
#if XLCDC_HAS_OVR2
	case XLCDC_LAYER_OVR2:
		regs->LCDC_OVR2CFG4 = LCDC_OVR2CFG4_XSTRIDE((uint32_t)xstride);
		break;
#endif
	default:
		break;
	}
}

/* The layer's CFG1: an RGB image in @p rgbmode (HEO YCbCr: mchp_xlcdc_g1_heo_display_yuv()). */
static void xlcdc_layer_write_rgbmode(lcdc_registers_t *regs, enum xlcdc_layer_type type,
				      uint8_t rgbmode)
{
	switch (type) {
	case XLCDC_LAYER_BASE:
		regs->LCDC_BASECFG1 = LCDC_BASECFG1_CLUTEN(0) | LCDC_BASECFG1_GAM(0) |
				      LCDC_BASECFG1_RGBMODE(rgbmode) |
				      LCDC_BASECFG1_CLUTMODE_CLUT_8BPP;
		break;
	case XLCDC_LAYER_OVR1:
		regs->LCDC_OVR1CFG1 = LCDC_OVR1CFG1_CLUTEN(0) | LCDC_OVR1CFG1_GAM(0) |
				      LCDC_OVR1CFG1_RGBMODE(rgbmode) |
				      LCDC_OVR1CFG1_CLUTMODE_CLUT_8BPP;
		break;
	case XLCDC_LAYER_HEO:
		regs->LCDC_HEOCFG1 = LCDC_HEOCFG1_CLUTEN(0) | LCDC_HEOCFG1_YCCEN(0) |
				     LCDC_HEOCFG1_GAM(0) | LCDC_HEOCFG1_RGBMODE(rgbmode) |
				     LCDC_HEOCFG1_CLUTMODE_CLUT_8BPP | LCDC_HEOCFG1_YCCMODE(0) |
				     LCDC_HEOCFG1_YCC422ROT(0) | LCDC_HEOCFG1_ILD(0);
		break;
#if XLCDC_HAS_OVR2
	case XLCDC_LAYER_OVR2:
		regs->LCDC_OVR2CFG1 = LCDC_OVR2CFG1_CLUTEN(0) | LCDC_OVR2CFG1_GAM(0) |
				      LCDC_OVR2CFG1_RGBMODE(rgbmode) |
				      LCDC_OVR2CFG1_CLUTMODE_CLUT_8BPP;
		break;
#endif
	default:
		break;
	}
}

/*
 * Record @p buf as the buffer the layer scans: one of its own framebuffers
 * becomes the front one (no override), anything else the scanout override.
 */
static void xlcdc_layer_track_buf(struct xlcdc_layer_data *data, const void *buf)
{
	for (uint8_t i = 0U; i < ARRAY_SIZE(data->fb); i++) {
		if ((buf != NULL) && (buf == data->fb[i])) {
			data->front_idx = i;
			data->scan_addr = NULL;
			data->active_buf = buf;

			return;
		}
	}
	data->scan_addr = buf;
	data->active_buf = buf;
}

/* xlcdc_parent_lock() with this layer's LCDC_ATTRE bit. */
static int xlcdc_layer_lock(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_lock(cfg->parent, xlcdc_layer_attre_mask(cfg->type));
}

/* xlcdc_parent_commit_attrs() with this layer's LCDC_ATTRE bit. */
static int xlcdc_layer_commit(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_commit_attrs(cfg->parent, xlcdc_layer_attre_mask(cfg->type));
}

/* Address the layer should scan out: the override if set, else its own FB. */
static const void *xlcdc_layer_scan_buf(const struct xlcdc_layer_data *data)
{
	return data->scan_addr != NULL ? data->scan_addr : data->fb[data->front_idx];
}

/*
 * Toggle a layer's DMA fetch.
 *
 * The DMA enable bit shares its register with other live state -- the blending
 * factors and global alpha on the overlays, the discard-area enable on the base
 * layer -- so the whole register has to be rewritten. That state is read from
 * `data`, never from `cfg`: using the devicetree defaults here would silently
 * undo any prior mchp_xlcdc_g1_set_alpha() or mchp_xlcdc_g1_set_discard_area() every
 * time the layer was enabled or blanked.
 */
static void xlcdc_layer_set_dma(const struct device *dev, bool enable)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;
	uint8_t alpha = data->alpha;
	uint32_t sfactc = data->premul ? XLCDC_BLEND_SFACTC_PREMUL : XLCDC_BLEND_SFACTC;

	switch (cfg->type) {
	case XLCDC_LAYER_BASE:
		regs->LCDC_BASECFG4 = LCDC_BASECFG4_DMA(enable ? 1U : 0U) | LCDC_BASECFG4_REP_1 |
				      LCDC_BASECFG4_DISCEN(data->disc_enabled ? 1U : 0U);
		break;
	case XLCDC_LAYER_OVR1:
		regs->LCDC_OVR1CFG9 = LCDC_OVR1CFG9_DMA(enable ? 1U : 0U) | LCDC_OVR1CFG9_REP_1 |
				      LCDC_OVR1CFG9_CRKEY(0) | LCDC_OVR1CFG9_DSTKEY(0) |
				      LCDC_OVR1CFG9_SFACTC(sfactc) |
				      LCDC_OVR1CFG9_SFACTA(XLCDC_BLEND_SFACTA) |
				      LCDC_OVR1CFG9_DFACTC(XLCDC_BLEND_DFACTC) |
				      LCDC_OVR1CFG9_DFACTA(XLCDC_BLEND_DFACTA) |
				      LCDC_OVR1CFG9_A0(alpha) | LCDC_OVR1CFG9_A1(0);
		break;
	case XLCDC_LAYER_HEO:
		regs->LCDC_HEOCFG12 = LCDC_HEOCFG12_DMA(enable ? 1U : 0U) | LCDC_HEOCFG12_REP_1 |
				      LCDC_HEOCFG12_CRKEY(0) | LCDC_HEOCFG12_DSTKEY(0) |
				      LCDC_HEOCFG12_VIDPRI(data->heo_above ? 1U : 0U) |
				      LCDC_HEOCFG12_SFACTC(sfactc) |
				      LCDC_HEOCFG12_SFACTA(XLCDC_BLEND_SFACTA) |
				      LCDC_HEOCFG12_DFACTC(XLCDC_BLEND_DFACTC) |
				      LCDC_HEOCFG12_DFACTA(XLCDC_BLEND_DFACTA) |
				      LCDC_HEOCFG12_A0(alpha) | LCDC_HEOCFG12_A1(0);
		break;
#if XLCDC_HAS_OVR2
	case XLCDC_LAYER_OVR2:
		regs->LCDC_OVR2CFG9 = LCDC_OVR2CFG9_DMA(enable ? 1U : 0U) | LCDC_OVR2CFG9_REP_1 |
				      LCDC_OVR2CFG9_CRKEY(0) | LCDC_OVR2CFG9_DSTKEY(0) |
				      LCDC_OVR2CFG9_SFACTC(sfactc) |
				      LCDC_OVR2CFG9_SFACTA(XLCDC_BLEND_SFACTA) |
				      LCDC_OVR2CFG9_DFACTC(XLCDC_BLEND_DFACTC) |
				      LCDC_OVR2CFG9_DFACTA(XLCDC_BLEND_DFACTA) |
				      LCDC_OVR2CFG9_A0(alpha) | LCDC_OVR2CFG9_A1(0);
		break;
#endif
	default:
		break;
	}
}

/* ========================================================================= */
/*                       Per-type register helpers                           */
/* ========================================================================= */

/* Zero the programmable filter taps (HEOCFG30/31 select predefined ones). */
static void xlcdc_heo_clear_taps(lcdc_registers_t *regs)
{
	for (size_t i = 0U; i < ARRAY_SIZE(regs->LCDC_HEOVTAP); i++) {
		regs->LCDC_HEOVTAP[i].LCDC_HEOVTAP10P = 0U;
		regs->LCDC_HEOVTAP[i].LCDC_HEOVTAP32P = 0U;
	}
	for (size_t i = 0U; i < ARRAY_SIZE(regs->LCDC_HEOHTAP); i++) {
		regs->LCDC_HEOHTAP[i].LCDC_HEOHTAP10P = 0U;
		regs->LCDC_HEOHTAP[i].LCDC_HEOHTAP32P = 0U;
	}
}

static void xlcdc_layer_setup_base(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;

	LOG_DBG("Setting up BASE layer (RGBMODE=%u)", cfg->pixel_format);

	regs->LCDC_BASECFG0 = LCDC_BASECFG0_BLEN_INCR32;

	xlcdc_layer_write_rgbmode(regs, cfg->type, cfg->pixel_format);

	regs->LCDC_BASECFG2 = LCDC_BASECFG2_XSTRIDE(0);

	regs->LCDC_BASECFG3 = LCDC_BASECFG3_RDEF(cfg->default_r) |
			      LCDC_BASECFG3_GDEF(cfg->default_g) |
			      LCDC_BASECFG3_BDEF(cfg->default_b);

	/* The DMA word, off (xlcdc_layer_set_dma()). */
	xlcdc_layer_set_dma(dev, false);

	regs->LCDC_BASECFG5 = 0U;
	regs->LCDC_BASECFG6 = 0U;
	regs->LCDC_BASECLA = 0U;
	regs->LCDC_BASEFBA = 0U;
	regs->LCDC_BASEEN = LCDC_BASEEN_ENABLE_Msk;
}

static void xlcdc_layer_setup_ovr1(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	const struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;
	uint16_t width = data->win_w;
	uint16_t height = data->win_h;

	LOG_DBG("Setting up OVR1 layer (RGBMODE=%u, alpha=%u)", cfg->pixel_format,
		cfg->global_alpha);

	regs->LCDC_OVR1CFG0 = LCDC_OVR1CFG0_BLEN_INCR32;

	xlcdc_layer_write_rgbmode(regs, cfg->type, cfg->pixel_format);

	regs->LCDC_OVR1CFG2 = LCDC_OVR1CFG2_XPOS(cfg->x_origin) | LCDC_OVR1CFG2_YPOS(cfg->y_origin);

	regs->LCDC_OVR1CFG3 = LCDC_OVR1CFG3_XSIZE(width - 1U) | LCDC_OVR1CFG3_YSIZE(height - 1U);

	regs->LCDC_OVR1CFG4 = LCDC_OVR1CFG4_XSTRIDE(0);
	regs->LCDC_OVR1CFG5 = LCDC_OVR1CFG5_PSTRIDE(0);

	regs->LCDC_OVR1CFG6 = LCDC_OVR1CFG6_RDEF(cfg->default_r) |
			      LCDC_OVR1CFG6_GDEF(cfg->default_g) |
			      LCDC_OVR1CFG6_BDEF(cfg->default_b);

	regs->LCDC_OVR1CFG7 = 0U;
	regs->LCDC_OVR1CFG8 = 0U;

	/* The DMA word, off (xlcdc_layer_set_dma()). */
	xlcdc_layer_set_dma(dev, false);

	regs->LCDC_OVR1CLA = 0U;
	regs->LCDC_OVR1FBA = 0U;
	regs->LCDC_OVR1EN = LCDC_OVR1EN_ENABLE_Msk;
}

static void xlcdc_layer_setup_heo(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	const struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;
	uint16_t width = data->win_w;
	uint16_t height = data->win_h;

	LOG_DBG("Setting up HEO layer (RGBMODE=%u, alpha=%u, vidpri=%u)", cfg->pixel_format,
		cfg->global_alpha, cfg->heo_video_priority ? 1 : 0);

	regs->LCDC_HEOCFG0 = LCDC_HEOCFG0_BLEN_INCR32 | LCDC_HEOCFG0_BLENCC_INCR32;

	xlcdc_layer_write_rgbmode(regs, cfg->type, cfg->pixel_format);

	regs->LCDC_HEOCFG2 = LCDC_HEOCFG2_XPOS(cfg->x_origin) | LCDC_HEOCFG2_YPOS(cfg->y_origin);

	regs->LCDC_HEOCFG3 = LCDC_HEOCFG3_XSIZE(width - 1U) | LCDC_HEOCFG3_YSIZE(height - 1U);

	regs->LCDC_HEOCFG4 = LCDC_HEOCFG4_XMEMSIZE(width - 1U) | LCDC_HEOCFG4_YMEMSIZE(height - 1U);

	regs->LCDC_HEOCFG5 = 0U;
	regs->LCDC_HEOCFG6 = 0U;
	regs->LCDC_HEOCFG7 = 0U;
	regs->LCDC_HEOCFG8 = 0U;

	regs->LCDC_HEOCFG9 = LCDC_HEOCFG9_RDEF(cfg->default_r) | LCDC_HEOCFG9_GDEF(cfg->default_g) |
			     LCDC_HEOCFG9_BDEF(cfg->default_b);

	regs->LCDC_HEOCFG10 = 0U;
	regs->LCDC_HEOCFG11 = 0U;

	/* The DMA word, off (xlcdc_layer_set_dma()). */
	xlcdc_layer_set_dma(dev, false);

	regs->LCDC_HEOCFG13 = 0U;
	regs->LCDC_HEOCFG14 = 0U;
	regs->LCDC_HEOCFG15 = 0U;
	regs->LCDC_HEOCFG16 = 0U;
	regs->LCDC_HEOCFG17 = 0U;
	regs->LCDC_HEOCFG18 = 0U;
	regs->LCDC_HEOCFG19 = 0U;
	regs->LCDC_HEOCFG20 = 0U;
	regs->LCDC_HEOCFG21 = 0U;
	regs->LCDC_HEOCFG22 = 0U;

	/* Scaler disabled (1:1) */
	regs->LCDC_HEOCFG23 = 0U;
	regs->LCDC_HEOCFG24 = XLCDC_SCALE_UNITY;
	regs->LCDC_HEOCFG25 = XLCDC_SCALE_UNITY;
	regs->LCDC_HEOCFG26 = XLCDC_SCALE_UNITY;
	regs->LCDC_HEOCFG27 = XLCDC_SCALE_UNITY;
	regs->LCDC_HEOCFG28 = 0U;
	regs->LCDC_HEOCFG29 = 0U;
	regs->LCDC_HEOCFG30 = LCDC_HEOCFG30_VXSYCFG(XLCDC_HEO_TAPS_SHIFT) |
			      LCDC_HEOCFG30_VXSCCFG(XLCDC_HEO_TAPS_SHIFT);
	regs->LCDC_HEOCFG31 = LCDC_HEOCFG31_HXSYCFG(XLCDC_HEO_TAPS_SHIFT) |
			      LCDC_HEOCFG31_HXSCCFG(XLCDC_HEO_TAPS_SHIFT);

	/* Zero all filter tap coefficients */
	xlcdc_heo_clear_taps(regs);

	regs->LCDC_HEOCLA = 0U;
	regs->LCDC_HEO[0].LCDC_HEOYFBA = 0U;
	regs->LCDC_HEO[0].LCDC_HEOCBFBA = 0U;
	regs->LCDC_HEO[0].LCDC_HEOCRFBA = 0U;

	regs->LCDC_HEOEN = LCDC_HEOEN_ENABLE_Msk;
}

#if XLCDC_HAS_OVR2
static void xlcdc_layer_setup_ovr2(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	const struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;
	uint16_t width = data->win_w;
	uint16_t height = data->win_h;

	LOG_DBG("Setting up OVR2 layer (RGBMODE=%u, alpha=%u)", cfg->pixel_format,
		cfg->global_alpha);

	regs->LCDC_OVR2CFG0 = LCDC_OVR2CFG0_BLEN_INCR32;

	xlcdc_layer_write_rgbmode(regs, cfg->type, cfg->pixel_format);

	regs->LCDC_OVR2CFG2 = LCDC_OVR2CFG2_XPOS(cfg->x_origin) | LCDC_OVR2CFG2_YPOS(cfg->y_origin);

	regs->LCDC_OVR2CFG3 = LCDC_OVR2CFG3_XSIZE(width - 1U) | LCDC_OVR2CFG3_YSIZE(height - 1U);

	regs->LCDC_OVR2CFG4 = LCDC_OVR2CFG4_XSTRIDE(0);
	regs->LCDC_OVR2CFG5 = LCDC_OVR2CFG5_PSTRIDE(0);

	regs->LCDC_OVR2CFG6 = LCDC_OVR2CFG6_RDEF(cfg->default_r) |
			      LCDC_OVR2CFG6_GDEF(cfg->default_g) |
			      LCDC_OVR2CFG6_BDEF(cfg->default_b) | LCDC_OVR2CFG6_ADEF(0);

	regs->LCDC_OVR2CFG7 = 0U;
	regs->LCDC_OVR2CFG8 = 0U;

	/* The DMA word, off (xlcdc_layer_set_dma()). */
	xlcdc_layer_set_dma(dev, false);

	regs->LCDC_OVR2CLA = 0U;
	regs->LCDC_OVR2FBA = 0U;
	regs->LCDC_OVR2EN = LCDC_OVR2EN_ENABLE_Msk;
}
#endif /* XLCDC_HAS_OVR2 */

/* ========================================================================= */
/*                       Scanout state helpers                               */
/* ========================================================================= */

static void xlcdc_heo_set_factors(lcdc_registers_t *regs, uint16_t img_w, uint16_t img_h,
				  uint16_t win_w, uint16_t win_h, enum xlcdc_chroma chroma);
static bool xlcdc_heo_scale_ok(uint16_t img_w, uint16_t img_h, uint16_t win_w, uint16_t win_h);

/* HEO shows an unscaled RGB image of the window's size (no YCbCr, no planes). */
static bool xlcdc_heo_is_plain(const struct xlcdc_layer_data *data)
{
	return !data->heo_yuv && (data->heo_img_w == data->win_w) &&
	       (data->heo_img_h == data->win_h);
}

/* Put HEO back to an unscaled RGB image of the window's size, in @p rgbmode. */
static void xlcdc_heo_make_plain(const struct device *dev, uint8_t rgbmode)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;

	xlcdc_layer_write_rgbmode(regs, XLCDC_LAYER_HEO, rgbmode);
	regs->LCDC_HEOCFG4 =
		LCDC_HEOCFG4_XMEMSIZE(data->win_w - 1U) | LCDC_HEOCFG4_YMEMSIZE(data->win_h - 1U);
	regs->LCDC_HEOCFG6 = 0U;
	regs->LCDC_HEOCFG7 = 0U;
	regs->LCDC_HEOCFG8 = 0U;
	regs->LCDC_HEO[0].LCDC_HEOCBFBA = 0U;
	regs->LCDC_HEO[0].LCDC_HEOCRFBA = 0U;
	xlcdc_heo_set_factors(regs, data->win_w, data->win_h, data->win_w, data->win_h,
			      XLCDC_CHROMA_444);

	data->heo_img_w = data->win_w;
	data->heo_img_h = data->win_h;
	data->heo_chroma = XLCDC_CHROMA_444;
	data->heo_yuv = false;
	data->pixel_format = rgbmode;
}

/*
 * Write an overlay's window size; HEO's image in memory is the window
 * (unscaled). Lock held; the caller commits.
 */
static void xlcdc_layer_write_window(const struct device *dev, uint16_t w, uint16_t h)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;

	switch (cfg->type) {
	case XLCDC_LAYER_OVR1:
		regs->LCDC_OVR1CFG3 = LCDC_OVR1CFG3_XSIZE(w - 1U) | LCDC_OVR1CFG3_YSIZE(h - 1U);
		break;
	case XLCDC_LAYER_HEO:
		regs->LCDC_HEOCFG4 = LCDC_HEOCFG4_XMEMSIZE(w - 1U) | LCDC_HEOCFG4_YMEMSIZE(h - 1U);
		xlcdc_heo_set_factors(regs, w, h, w, h, data->heo_chroma);
		data->heo_img_w = w;
		data->heo_img_h = h;
		break;
#if XLCDC_HAS_OVR2
	case XLCDC_LAYER_OVR2:
		regs->LCDC_OVR2CFG3 = LCDC_OVR2CFG3_XSIZE(w - 1U) | LCDC_OVR2CFG3_YSIZE(h - 1U);
		break;
#endif
	default:
		/* The base layer covers the panel. */
		return;
	}

	data->win_w = w;
	data->win_h = h;
}

/*
 * Show the layer's own framebuffer fb[front_idx], contiguous rows (xstride 0),
 * in the current RGB format, or in the devicetree format if @p dt_format (or
 * if HEO showed a YCbCr surface). A window larger than the framebuffer holds
 * (set while another buffer was shown) goes back to the devicetree window.
 * Lock held; the caller commits.
 */
static void xlcdc_layer_show_own(const struct device *dev, bool dt_format)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	bool heo = cfg->type == XLCDC_LAYER_HEO;
	uint8_t rgbmode = data->pixel_format;

	if (dt_format || (heo && data->heo_yuv)) {
		rgbmode = cfg->pixel_format;
	}
	if ((data->fb[0] != NULL) && (cfg->type != XLCDC_LAYER_BASE) &&
	    ((uint64_t)data->win_w * data->win_h * xlcdc_bpp(rgbmode) > data->fb_size)) {
		xlcdc_layer_write_window(dev, cfg->width, cfg->height);
	}
	/* The devicetree window in the devicetree format always fits. */
	if ((uint64_t)data->win_w * data->win_h * xlcdc_bpp(rgbmode) > data->fb_size) {
		rgbmode = cfg->pixel_format;
	}
	if (heo) {
		if (!xlcdc_heo_is_plain(data) || (rgbmode != data->pixel_format)) {
			xlcdc_heo_make_plain(dev, rgbmode);
		}
	} else if (rgbmode != data->pixel_format) {
		xlcdc_layer_write_rgbmode(pcfg->regs, cfg->type, rgbmode);
		data->pixel_format = rgbmode;
	} else {
		/* Format unchanged. */
	}

	data->scan_addr = NULL;
	data->xstride = 0;
	xlcdc_layer_set_xstride(pcfg->regs, cfg->type, 0);
	if (data->fb[data->front_idx] != NULL) {
		xlcdc_layer_set_fb_addr(pcfg->regs, cfg->type,
					(uint32_t)(uintptr_t)data->fb[data->front_idx]);
		data->active_buf = data->fb[data->front_idx];
	}
}

/*
 * Memory a source of @p rows rows of @p row_bytes bytes each spans when the
 * next row starts @p xstride bytes after the end of the previous one (negative
 * goes back): its lowest address, relative to the first pixel, and size.
 */
static void xlcdc_span(uint32_t row_bytes, int32_t xstride, uint32_t rows, int64_t *lo, size_t *len)
{
	int64_t step = (int64_t)row_bytes + xstride;
	int64_t last = step * (int64_t)(rows - 1U);

	*lo = MIN(0, last);
	*len = (size_t)(MAX(0, last) - *lo + (int64_t)row_bytes);
}

/*
 * Commit lock for a read of the layer state. From an ISR (only allowed for
 * the read-only callbacks) the state is read without it.
 */
static bool xlcdc_layer_lock_state(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_lock(cfg->parent, 0U) == 0;
}

/* ========================================================================= */
/*                       Display API implementation                          */
/* ========================================================================= */

static int xlcdc_layer_blanking_on(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	uint32_t mask = xlcdc_layer_attre_mask(cfg->type);
	int ret;

	LOG_DBG("%s: Blanking ON (DMA off)", dev->name);

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	xlcdc_parent_boot_release(cfg->parent);
	ret = xlcdc_parent_lock(cfg->parent, mask);
	if (ret != 0) {
		return ret;
	}
	xlcdc_layer_set_dma(dev, false);
	data->dma_enabled = false;
	ret = xlcdc_parent_commit_attrs(cfg->parent, mask);
	if ((ret == 0) && (cfg->type == XLCDC_LAYER_BASE)) {
		ret = xlcdc_parent_backlight_disable(cfg->parent);
	}
	xlcdc_parent_unlock(cfg->parent);

	return ret;
}

static int xlcdc_layer_blanking_off(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	uint32_t mask = xlcdc_layer_attre_mask(cfg->type);
	const void *buf;
	int ret;

	LOG_DBG("%s: Blanking OFF (DMA on)", dev->name);

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	/* The commit below also replaces a boot screen still showing. */
	xlcdc_parent_boot_release(cfg->parent);
	ret = xlcdc_parent_lock(cfg->parent, mask);
	if (ret != 0) {
		return ret;
	}
	/* Without a buffer the layer shows its default color: DMA stays off. */
	buf = xlcdc_layer_scan_buf(data);
	if (buf != NULL) {
		xlcdc_layer_set_fb_addr(pcfg->regs, cfg->type, (uint32_t)(uintptr_t)buf);
		data->active_buf = buf;
	}
	xlcdc_layer_set_dma(dev, buf != NULL);
	data->dma_enabled = buf != NULL;
	ret = xlcdc_parent_commit_attrs(cfg->parent, mask);
	if ((ret == 0) && (cfg->type == XLCDC_LAYER_BASE)) {
		ret = xlcdc_parent_backlight_enable(cfg->parent);
	}
	xlcdc_parent_unlock(cfg->parent);

	return ret;
}

static void *xlcdc_layer_get_framebuffer(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	bool locked = xlcdc_layer_lock_state(dev);
	void *fb;

	if ((data->fb[0] == NULL) && (data->active_buf != NULL)) {
		/* Zero-copy mode: the buffer shown, owned by the caller. */
		fb = (void *)(uintptr_t)data->active_buf;
	} else if (IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER)) {
		/* The back buffer, the one partial writes draw into. */
		fb = data->fb[1U - data->front_idx];
	} else {
		fb = data->fb[0];
	}

	if (locked) {
		xlcdc_parent_unlock(cfg->parent);
	}

	return fb;
}

static int xlcdc_layer_set_brightness_ctrl(const struct device *dev, const uint8_t brightness)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_set_brightness(cfg->parent, brightness);
}

/*
 * Full-screen write: the layer scans @p buf itself (zero copy). Returns once
 * the controller scans it, so the caller may reuse the previous buffer.
 * Called with the commit lock held; releases it.
 */
static int xlcdc_layer_write_zero_copy(const struct device *dev,
				       const struct display_buffer_descriptor *desc,
				       const void *buf)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	uint32_t mask = xlcdc_layer_attre_mask(cfg->type);
	size_t size = (size_t)data->win_w * data->win_h * xlcdc_bpp(data->pixel_format);
	bool plain = (data->xstride == 0) &&
		     ((cfg->type != XLCDC_LAYER_HEO) || xlcdc_heo_is_plain(data));
	bool staged;
	int ret;

	if ((desc->buf_size < size) || (((uintptr_t)buf % xlcdc_align(data->pixel_format)) != 0U)) {
		xlcdc_parent_unlock(cfg->parent);

		return -EINVAL;
	}

	/* Flushed every time: the same buffer may hold new pixels. */
	(void)sys_cache_data_flush_range((void *)(uintptr_t)buf, size);
	if ((buf == data->active_buf) && plain) {
		xlcdc_parent_unlock(cfg->parent);

		return 0;
	}

	if ((cfg->type == XLCDC_LAYER_HEO) && !xlcdc_heo_is_plain(data)) {
		xlcdc_heo_make_plain(dev, data->pixel_format);
	}
	xlcdc_layer_set_xstride(pcfg->regs, cfg->type, 0);
	xlcdc_layer_set_fb_addr(pcfg->regs, cfg->type, (uint32_t)(uintptr_t)buf);
	data->xstride = 0;
	xlcdc_layer_track_buf(data, buf);
	data->draw_synced = false;
	ret = xlcdc_parent_commit_attrs(cfg->parent, mask);
	staged = xlcdc_parent_staged(cfg->parent, mask);
	xlcdc_parent_unlock(cfg->parent);

	/* In a transaction the change latches after mchp_xlcdc_g1_commit_end(). */
	if ((ret == 0) && !staged) {
		ret = xlcdc_parent_wait_latch(cfg->parent, mask);
	}

	return ret;
}

static int xlcdc_layer_write(const struct device *dev, const uint16_t x, const uint16_t y,
			     const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	uint32_t mask = xlcdc_layer_attre_mask(cfg->type);
	uint32_t bpp;
	uint32_t row_stride;
	size_t win_bytes;
	uint8_t *dst;
	const uint8_t *src = buf;
	bool committed = false;
	bool staged;
	int ret;

	ret = xlcdc_parent_lock(cfg->parent, mask);
	if (ret != 0) {
		return ret;
	}

	bpp = xlcdc_bpp(data->pixel_format);
	row_stride = (uint32_t)data->win_w * bpp;
	win_bytes = (size_t)row_stride * data->win_h;

	if ((cfg->type == XLCDC_LAYER_HEO) && data->heo_yuv) {
		/* A YCbCr surface has no display_pixel_format. */
		ret = -ENOTSUP;
	} else if ((desc->width == 0U) || (desc->height == 0U) ||
		   ((uint32_t)x + desc->width > data->win_w) ||
		   ((uint32_t)y + desc->height > data->win_h) || (desc->pitch < desc->width) ||
		   (desc->buf_size <
		    (size_t)desc->pitch * bpp * (desc->height - 1U) + (size_t)desc->width * bpp)) {
		LOG_ERR("Write out of bounds: (%u,%u)+(%u,%u) > %ux%u", x, y, desc->width,
			desc->height, data->win_w, data->win_h);
		ret = -EINVAL;
	} else if ((x == 0U) && (y == 0U) && (desc->width == data->win_w) &&
		   (desc->height == data->win_h) && (desc->pitch == desc->width)) {
		/* Unlocks. */
		return xlcdc_layer_write_zero_copy(dev, desc, buf);
	} else if (data->fb[0] == NULL) {
		LOG_ERR("%s: partial write without a framebuffer", dev->name);
		ret = -ENOTSUP;
	} else if (win_bytes > data->fb_size) {
		LOG_ERR("%s: window larger than its framebuffer (%u B)", dev->name, data->fb_size);
		ret = -EINVAL;
	} else {
		/* Double buffering draws into the back buffer, else into the shown one. */
		uint8_t draw = IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER)
				       ? (1U - data->front_idx)
				       : data->front_idx;
		bool contiguous = (data->xstride == 0) &&
				  ((cfg->type != XLCDC_LAYER_HEO) || xlcdc_heo_is_plain(data));

		dst = data->fb[draw];
		/*
		 * Start once per frame from what the screen shows, so the rest of
		 * it stays: needed when another buffer is shown (the other
		 * framebuffer, or a zero-copy buffer of the same window).
		 */
		if (!data->draw_synced && (data->active_buf != NULL) && (data->active_buf != dst) &&
		    contiguous) {
			(void)memcpy(dst, data->active_buf, win_bytes);
			(void)sys_cache_data_flush_range(dst, win_bytes);
		}
		data->draw_synced = true;

		for (uint16_t row = 0U; row < desc->height; row++) {
			(void)memcpy(dst + ((size_t)(y + row) * row_stride) + ((size_t)x * bpp),
				     src + ((size_t)row * desc->pitch * bpp),
				     (size_t)desc->width * bpp);
		}
		(void)sys_cache_data_flush_range(dst + ((size_t)y * row_stride),
						 (size_t)desc->height * row_stride);

		/* At the frame's last write, show the buffer drawn into. */
		if (!desc->frame_incomplete && ((dst != data->active_buf) || !contiguous)) {
			data->front_idx = draw;
			xlcdc_layer_show_own(dev, false);
			data->draw_synced = false;
			ret = xlcdc_parent_commit_attrs(cfg->parent, mask);
			committed = ret == 0;
		}
	}

	/* In a transaction the change latches after mchp_xlcdc_g1_commit_end(). */
	staged = committed && xlcdc_parent_staged(cfg->parent, mask);
	xlcdc_parent_unlock(cfg->parent);

	/* Another buffer is shown: return once the controller scans it. */
	if (committed && !staged) {
		ret = xlcdc_parent_wait_latch(cfg->parent, mask);
	}

	return ret;
}

static int xlcdc_layer_read(const struct device *dev, const uint16_t x, const uint16_t y,
			    const struct display_buffer_descriptor *desc, void *buf)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	uint8_t *dst = buf;
	const uint8_t *src;
	uint32_t bpp;
	int64_t src_stride;
	int ret;

	ret = xlcdc_parent_lock(cfg->parent, 0U);
	if (ret != 0) {
		return ret;
	}

	bpp = xlcdc_bpp(data->pixel_format);
	/* Rows as the controller fetches them: window width plus the stride. */
	src_stride = (int64_t)data->win_w * bpp + data->xstride;
	src = data->active_buf;

	if ((src == NULL) || ((cfg->type == XLCDC_LAYER_HEO) && !xlcdc_heo_is_plain(data))) {
		/* Nothing shown, or not the window's pixels one to one. */
		ret = -ENOTSUP;
	} else if ((desc->width == 0U) || (desc->height == 0U) ||
		   ((uint32_t)x + desc->width > data->win_w) ||
		   ((uint32_t)y + desc->height > data->win_h) || (desc->pitch < desc->width) ||
		   (desc->buf_size <
		    (size_t)desc->pitch * bpp * (desc->height - 1U) + (size_t)desc->width * bpp)) {
		LOG_ERR("Read out of bounds: (%u,%u)+(%u,%u) > %ux%u", x, y, desc->width,
			desc->height, data->win_w, data->win_h);
		ret = -EINVAL;
	} else {
		/* From the buffer being scanned, as the controller shows it. */
		for (uint16_t row = 0U; row < desc->height; row++) {
			const uint8_t *s =
				src + ((int64_t)(y + row) * src_stride) + ((size_t)x * bpp);

			(void)memcpy(dst, s, (size_t)desc->width * bpp);
			dst += (size_t)desc->pitch * bpp;
		}
	}
	xlcdc_parent_unlock(cfg->parent);

	return ret;
}

static void xlcdc_layer_get_capabilities(const struct device *dev,
					 struct display_capabilities *caps)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	bool locked = xlcdc_layer_lock_state(dev);
	uint8_t rgbmode = data->pixel_format;
	bool yuv = (cfg->type == XLCDC_LAYER_HEO) && data->heo_yuv;

	(void)memset(caps, 0, sizeof(*caps));
	caps->x_resolution = data->win_w;
	caps->y_resolution = data->win_h;
	/* VSYNC comes from the interrupt. */
	caps->supported_events =
		(((const struct xlcdc_parent_config *)cfg->parent->config)->irq_config != NULL)
			? DISPLAY_EVENT_VSYNC
			: 0U;
	if (locked) {
		xlcdc_parent_unlock(cfg->parent);
	}

	switch (yuv ? UINT8_MAX : rgbmode) {
	case MCHP_XLCDC_G1_RGBMODE_RGB_565:
		caps->current_pixel_format = PIXEL_FORMAT_RGB_565;
		caps->supported_pixel_formats = PIXEL_FORMAT_RGB_565;
		break;
	case MCHP_XLCDC_G1_RGBMODE_RGB_888:
		/* Unpacked: four bytes a pixel, the top one unused. */
		caps->current_pixel_format = PIXEL_FORMAT_XRGB_8888;
		caps->supported_pixel_formats = PIXEL_FORMAT_XRGB_8888;
		break;
	case MCHP_XLCDC_G1_RGBMODE_RGB_888_PACKED:
		caps->current_pixel_format = PIXEL_FORMAT_RGB_888;
		caps->supported_pixel_formats = PIXEL_FORMAT_RGB_888;
		break;
	case MCHP_XLCDC_G1_RGBMODE_ARGB_8888:
		caps->current_pixel_format = PIXEL_FORMAT_ARGB_8888;
		caps->supported_pixel_formats = PIXEL_FORMAT_ARGB_8888;
		break;
	case MCHP_XLCDC_G1_RGBMODE_RGBA_8888:
		caps->current_pixel_format = PIXEL_FORMAT_RGBA_8888;
		caps->supported_pixel_formats = PIXEL_FORMAT_RGBA_8888;
		break;
	default:
		/*
		 * The remaining RGBMODEs (RGB444, ARGB4444, RGBA4444, ARGB1555,
		 * RGB666*, ARGB1666*, ARGB1888) and HEO's YCbCr surfaces have no
		 * enum display_pixel_format equivalent: report none, so that no
		 * caller sizes a buffer from a wrong DISPLAY_BITS_PER_PIXEL().
		 * Such a layer is driven through the xlcdc_layer_* API;
		 * xlcdc_layer_init() warns about an RGBMODE once.
		 */
		/* Both left 0 by the memset above. */
		break;
	}

	caps->current_orientation = DISPLAY_ORIENTATION_NORMAL;
}

/* ========================================================================= */
/*                       Event callback API                                  */
/* ========================================================================= */

static int xlcdc_layer_register_event_cb(const struct device *dev, display_event_cb_t cb,
					 void *user_data, uint32_t event_mask, bool in_isr,
					 uint32_t *out_reg_handle)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	if ((event_mask & DISPLAY_EVENT_VSYNC) == 0U) {
		return -ENOTSUP;
	}

	if (!in_isr) {
		/* Callbacks run in the interrupt handler only. */
		return -ENOTSUP;
	}
	if (((const struct xlcdc_parent_config *)cfg->parent->config)->irq_config == NULL) {
		/* No interrupt in the devicetree: no VSYNC. */
		return -ENOTSUP;
	}

	return xlcdc_parent_register_vsync(cfg->parent, dev, cb, user_data, out_reg_handle);
}

static int xlcdc_layer_unregister_event_cb(const struct device *dev, uint32_t reg_handle)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_unregister_vsync(cfg->parent, dev, reg_handle);
}

static DEVICE_API(display, xlcdc_layer_display_api) = {
	.blanking_on = xlcdc_layer_blanking_on,
	.blanking_off = xlcdc_layer_blanking_off,
	.write = xlcdc_layer_write,
	.read = xlcdc_layer_read,
	.get_framebuffer = xlcdc_layer_get_framebuffer,
	.set_brightness = xlcdc_layer_set_brightness_ctrl,
	.get_capabilities = xlcdc_layer_get_capabilities,
	.register_event_cb = xlcdc_layer_register_event_cb,
	.unregister_event_cb = xlcdc_layer_unregister_event_cb,
};

/* ========================================================================= */
/*                       Vendor Extension API                                */
/* ========================================================================= */

/* Window size check: the 11-bit fields and the panel. */
static bool xlcdc_layer_size_ok(const struct xlcdc_parent_config *pcfg, uint32_t w, uint32_t h)
{
	return (w != 0U) && (h != 0U) && (w <= MIN(XLCDC_SIZE_MAX, pcfg->width)) &&
	       (h <= MIN(XLCDC_SIZE_MAX, pcfg->height));
}

/* Position check: inside the panel (so within the 11-bit fields). */
static bool xlcdc_layer_pos_ok(const struct xlcdc_parent_config *pcfg, uint32_t x, uint32_t y)
{
	return (x < pcfg->width) && (y < pcfg->height);
}

static int xlcdc_layer_set_position_locked(const struct device *dev, uint16_t x, uint16_t y)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;

	if (!xlcdc_layer_pos_ok(pcfg, x, y)) {
		return -EINVAL;
	}

	switch (cfg->type) {
	case XLCDC_LAYER_OVR1:
		regs->LCDC_OVR1CFG2 = LCDC_OVR1CFG2_XPOS(x) | LCDC_OVR1CFG2_YPOS(y);
		break;
	case XLCDC_LAYER_HEO:
		regs->LCDC_HEOCFG2 = LCDC_HEOCFG2_XPOS(x) | LCDC_HEOCFG2_YPOS(y);
		break;
#if XLCDC_HAS_OVR2
	case XLCDC_LAYER_OVR2:
		regs->LCDC_OVR2CFG2 = LCDC_OVR2CFG2_XPOS(x) | LCDC_OVR2CFG2_YPOS(y);
		break;
#endif
	default:
		/* The base layer covers the panel. */
		return -ENOTSUP;
	}

	return xlcdc_layer_commit(dev);
}

int mchp_xlcdc_g1_set_position(const struct device *dev, uint16_t x, uint16_t y)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_set_position_locked(dev, x, y);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

static int xlcdc_layer_set_window_size_locked(const struct device *dev, uint16_t w, uint16_t h)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;

	if (cfg->type == XLCDC_LAYER_BASE) {
		return -ENOTSUP;
	}
	if (!xlcdc_layer_size_ok(pcfg, w, h)) {
		return -EINVAL;
	}
	/* Scanning out its own framebuffer: the window must fit in it. */
	if ((data->scan_addr == NULL) && (data->fb[0] != NULL) &&
	    ((uint64_t)w * h * xlcdc_bpp(data->pixel_format) > data->fb_size)) {
		LOG_ERR("%s: window %ux%u larger than its framebuffer (%u B)", dev->name, w, h,
			data->fb_size);

		return -EINVAL;
	}

	if ((cfg->type == XLCDC_LAYER_HEO) && !xlcdc_heo_is_plain(data)) {
		/* A surface is shown: scale it into the new window, as heo_set_window(). */
		if (!xlcdc_heo_scale_ok(data->heo_img_w, data->heo_img_h, w, h)) {
			return -EINVAL;
		}
		xlcdc_heo_set_factors(pcfg->regs, data->heo_img_w, data->heo_img_h, w, h,
				      data->heo_chroma);
		data->win_w = w;
		data->win_h = h;
	} else {
		/* Unscaled: HEO's image in memory is the window. */
		xlcdc_layer_write_window(dev, w, h);
	}
	data->draw_synced = false;

	return xlcdc_layer_commit(dev);
}

int mchp_xlcdc_g1_set_window_size(const struct device *dev, uint16_t w, uint16_t h)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_set_window_size_locked(dev, w, h);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

/*
 * Rewrite the register holding the DMA enable (and the blend state that shares
 * it) for an overlay, keeping the DMA state, and commit.
 */
static int xlcdc_layer_update_blend_locked(const struct device *dev)
{
	struct xlcdc_layer_data *data = dev->data;

	xlcdc_layer_set_dma(dev, data->dma_enabled);

	return xlcdc_layer_commit(dev);
}

int mchp_xlcdc_g1_set_alpha(const struct device *dev, uint8_t alpha)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	int ret;

	if (lcfg->type == XLCDC_LAYER_BASE) {
		return -ENOTSUP;
	}
	ret = xlcdc_layer_lock(dev);
	if (ret == 0) {
		/* A0 shares its register with the DMA enable bit. */
		data->alpha = alpha;
		ret = xlcdc_layer_update_blend_locked(dev);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

int mchp_xlcdc_g1_set_premultiplied(const struct device *dev, bool on)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	int ret;

	if (lcfg->type == XLCDC_LAYER_BASE) {
		return -ENOTSUP;
	}
	ret = xlcdc_layer_lock(dev);
	if (ret == 0) {
		/* The blend factors share their register with the DMA enable bit. */
		data->premul = on;
		ret = xlcdc_layer_update_blend_locked(dev);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

int mchp_xlcdc_g1_heo_set_above(const struct device *dev, bool above)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	int ret;

	if (lcfg->type != XLCDC_LAYER_HEO) {
		return -ENOTSUP;
	}
	ret = xlcdc_layer_lock(dev);
	if (ret == 0) {
		/* VIDPRI shares LCDC_HEOCFG12 with the DMA enable bit. */
		data->heo_above = above;
		ret = xlcdc_layer_update_blend_locked(dev);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

int mchp_xlcdc_g1_heo_get_above(const struct device *dev)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	const struct xlcdc_layer_data *data = dev->data;

	if (lcfg->type != XLCDC_LAYER_HEO) {
		return -ENOTSUP;
	}

	return data->heo_above ? 1 : 0;
}

static int xlcdc_layer_enable_locked(const struct device *dev, bool enable)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	const void *buf = xlcdc_layer_scan_buf(data);

	if (enable) {
		/* Nothing to fetch: the DMA would read address 0. */
		if (buf == NULL) {
			return -EINVAL;
		}
		xlcdc_layer_set_fb_addr(pcfg->regs, cfg->type, (uint32_t)(uintptr_t)buf);
		data->active_buf = buf;
	}
	xlcdc_layer_set_dma(dev, enable);
	data->dma_enabled = enable;

	return xlcdc_layer_commit(dev);
}

int mchp_xlcdc_g1_enable(const struct device *dev, bool enable)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_enable_locked(dev, enable);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

/* @p rgbmode UINT8_MAX: the layer's current format. */
static int xlcdc_layer_set_scanout_fmt_locked(const struct device *dev, const void *addr,
					      int32_t xstride, uint8_t rgbmode)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	uint32_t mask = xlcdc_layer_attre_mask(cfg->type);
	uint8_t align;

	if (addr == NULL) {
		/* The own framebuffer, in the devicetree format; xstride unused. */
		xlcdc_layer_show_own(dev, true);
		data->draw_synced = false;

		return xlcdc_parent_commit_attrs(cfg->parent, mask);
	}

	if (rgbmode == UINT8_MAX) {
		rgbmode = data->pixel_format;
	}
	if (rgbmode > MCHP_XLCDC_G1_RGBMODE_RGBA_8888) {
		return -EINVAL;
	}
	/* HEO changes format with mchp_xlcdc_g1_heo_display_rgb(). */
	if ((rgbmode != data->pixel_format) && (cfg->type != XLCDC_LAYER_BASE) &&
	    (cfg->type != XLCDC_LAYER_OVR1)) {
		return -ENOTSUP;
	}
	align = xlcdc_align(rgbmode);
	if ((((uintptr_t)addr % align) != 0U) || ((xstride % (int32_t)align) != 0)) {
		return -EINVAL;
	}

	if (cfg->type == XLCDC_LAYER_HEO) {
		if (!xlcdc_heo_is_plain(data)) {
			xlcdc_heo_make_plain(dev, rgbmode);
		}
	} else if (rgbmode != data->pixel_format) {
		xlcdc_layer_write_rgbmode(pcfg->regs, cfg->type, rgbmode);
		data->pixel_format = rgbmode;
	} else {
		/* Format unchanged. */
	}
	data->scan_addr = addr;
	data->xstride = xstride;
	data->active_buf = addr;
	data->draw_synced = false;
	xlcdc_layer_set_xstride(pcfg->regs, cfg->type, xstride);
	xlcdc_layer_set_fb_addr(pcfg->regs, cfg->type, (uint32_t)(uintptr_t)addr);

	return xlcdc_parent_commit_attrs(cfg->parent, mask);
}

int mchp_xlcdc_g1_set_scanout_fmt(const struct device *dev, const void *addr, int32_t xstride,
				  enum mchp_xlcdc_g1_rgbmode rgbmode)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret;

	/* Not a format (the helper takes UINT8_MAX as "the current one"); ignored for NULL. */
	if ((addr != NULL) && ((uint32_t)rgbmode > (uint32_t)MCHP_XLCDC_G1_RGBMODE_RGBA_8888)) {
		return -EINVAL;
	}
	ret = xlcdc_layer_lock(dev);
	if (ret == 0) {
		ret = xlcdc_layer_set_scanout_fmt_locked(dev, addr, xstride, (uint8_t)rgbmode);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

int mchp_xlcdc_g1_set_scanout(const struct device *dev, const void *addr, int32_t xstride)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_set_scanout_fmt_locked(dev, addr, xstride, UINT8_MAX);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

static int xlcdc_layer_set_framebuffer_locked(const struct device *dev, void *buf, void *back)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	uint32_t mask = xlcdc_layer_attre_mask(cfg->type);
	uint8_t align = xlcdc_align(data->pixel_format);

	if (!cfg->no_alloc_fb) {
		return -EBUSY;
	}
	if ((buf == NULL) && (back == NULL)) {
		/*
		 * Given back: only while nothing fetches it (the layer off, or
		 * scanning another buffer), once the change that made it so has
		 * latched: its ATTRS bit clears at that start of frame. A change
		 * still staged in this thread's transaction has not latched.
		 */
		if ((data->dma_enabled &&
		     ((data->scan_addr == NULL) || (data->active_buf == data->fb[0]) ||
		      (data->active_buf == data->fb[1]))) ||
		    xlcdc_parent_staged(cfg->parent, mask)) {
			return -EBUSY;
		}
		if (xlcdc_parent_wait_latch(cfg->parent, mask) != 0) {
			return -EBUSY;
		}
		if ((data->active_buf == data->fb[0]) || (data->active_buf == data->fb[1])) {
			data->active_buf = NULL;
		}
		data->fb[0] = NULL;
		data->fb[1] = NULL;
		data->front_idx = 0U;
		data->draw_synced = false;

		return 0;
	}
	if ((buf == NULL) || (((uintptr_t)buf % align) != 0U) ||
	    (IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER) &&
	     ((back == NULL) || (((uintptr_t)back % align) != 0U)))) {
		return -EINVAL;
	}

	data->fb[0] = buf;
	data->fb[1] = IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER) ? back : NULL;
	data->front_idx = 0U;
	data->draw_synced = false;

	if (data->scan_addr != NULL) {
		return 0;
	}
	xlcdc_layer_show_own(dev, false);

	return xlcdc_parent_commit_attrs(cfg->parent, mask);
}

int mchp_xlcdc_g1_set_framebuffer(const struct device *dev, void *buf, void *back)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_set_framebuffer_locked(dev, buf, back);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

int mchp_xlcdc_g1_get_format(const struct device *dev)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	const struct xlcdc_layer_data *data = dev->data;
	bool locked = xlcdc_layer_lock_state(dev);
	int ret = data->pixel_format;

	if ((lcfg->type == XLCDC_LAYER_HEO) && data->heo_yuv) {
		/* A YCbCr surface has no RGBMODE. */
		ret = -ENOTSUP;
	}
	if (locked) {
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

int mchp_xlcdc_g1_swap_buffers(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	uint32_t mask = xlcdc_layer_attre_mask(cfg->type);
	size_t size;
	bool staged;
	int ret;

	if (!IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER)) {
		return -ENOTSUP;
	}
	/* The commit takes a mutex and the flush walks the whole buffer. */
	ret = xlcdc_parent_lock(cfg->parent, mask);
	if (ret != 0) {
		return ret;
	}

	size = (size_t)data->win_w * data->win_h * xlcdc_bpp(data->pixel_format);
	if ((data->fb[0] == NULL) || (data->fb[1] == NULL) ||
	    ((cfg->type == XLCDC_LAYER_HEO) && data->heo_yuv)) {
		/* No framebuffers attached, or HEO shows a YCbCr surface. */
		ret = -ENOTSUP;
	} else if (size > data->fb_size) {
		ret = -EINVAL;
	} else {
		data->front_idx = 1U - data->front_idx;
		/* Flush new front buffer before giving its address to the controller. */
		(void)sys_cache_data_flush_range(data->fb[data->front_idx], size);
		xlcdc_layer_show_own(dev, false);
		data->draw_synced = false;
		ret = xlcdc_parent_commit_attrs(cfg->parent, mask);
	}
	staged = xlcdc_parent_staged(cfg->parent, mask);
	xlcdc_parent_unlock(cfg->parent);

	/*
	 * The old front buffer is drawn into next: return once the controller
	 * scans the new one. In a transaction that is after mchp_xlcdc_g1_commit_end().
	 */
	if ((ret == 0) && !staged) {
		ret = xlcdc_parent_wait_latch(cfg->parent, mask);
	}

	return ret;
}

static int xlcdc_layer_set_discard_area_locked(const struct device *dev, uint16_t x, uint16_t y,
					       uint16_t w, uint16_t h, bool enable)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;
	int ret;

	if (cfg->type != XLCDC_LAYER_BASE) {
		/* Only the base layer has DISCEN/DISCxPOS/DISCxSIZE. */
		return -ENOTSUP;
	}

	if (enable) {
		/* Inside the panel, so within the 11-bit fields. */
		if (!xlcdc_layer_size_ok(pcfg, w, h) || ((uint32_t)x + w > pcfg->width) ||
		    ((uint32_t)y + h > pcfg->height)) {
			LOG_ERR("%s: discard area (%u,%u)+%ux%u exceeds %ux%u", dev->name, x, y, w,
				h, pcfg->width, pcfg->height);

			return -EINVAL;
		}

		regs->LCDC_BASECFG5 = LCDC_BASECFG5_DISCXPOS(x) | LCDC_BASECFG5_DISCYPOS(y);
		/* Hardware discards (DISCxSIZE + 1) pixels. */
		regs->LCDC_BASECFG6 =
			LCDC_BASECFG6_DISCXSIZE(w - 1U) | LCDC_BASECFG6_DISCYSIZE(h - 1U);
	}

	data->disc_enabled = enable;

	/* DISCEN lives in BASECFG4 alongside the DMA bit; rewrite via set_dma. */
	xlcdc_layer_set_dma(dev, data->dma_enabled);
	ret = xlcdc_layer_commit(dev);

	LOG_DBG("%s: discard area (%u,%u) %ux%u %s: %d", dev->name, x, y, w, h,
		enable ? "on" : "off", ret);

	return ret;
}

int mchp_xlcdc_g1_set_discard_area(const struct device *dev, uint16_t x, uint16_t y, uint16_t w,
				   uint16_t h, bool enable)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_set_discard_area_locked(dev, x, y, w, h, enable);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

/* ========================================================================= */
/*        Controller-scoped pass-throughs (any layer of that controller)     */
/* ========================================================================= */

int mchp_xlcdc_g1_commit_begin(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_commit_begin(cfg->parent);
}

int mchp_xlcdc_g1_commit_end(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_commit_end(cfg->parent);
}

int mchp_xlcdc_g1_get_error_counters(const struct device *dev,
				     struct mchp_xlcdc_g1_error_counters *out)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	if (out == NULL) {
		return -EINVAL;
	}

	xlcdc_parent_get_errors(cfg->parent, out);

	return 0;
}

int mchp_xlcdc_g1_wait_row(const struct device *dev, uint16_t row, k_timeout_t timeout)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_wait_row(cfg->parent, row, timeout);
}

int mchp_xlcdc_g1_wait_row_field(const struct device *dev, uint16_t field, k_timeout_t timeout)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	return xlcdc_parent_wait_row_field(cfg->parent, field, timeout);
}

int mchp_xlcdc_g1_reset_error_counters(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;

	xlcdc_parent_reset_errors(cfg->parent);

	return 0;
}

/* ========================================================================= */
/*                       HEO Scaler + Surface API                            */
/* ========================================================================= */

/*
 * HEO scaling factor, 4.20 fixed point (DS60001851E 48.6.13.2/3):
 *   factor = round(2^20 * (src - 1U) / (dst - 1U))
 * that is 2^20 * XMEMSIZE / XSIZE, the fields holding size - 1, so the first
 * and last output pixels land on the first and last source pixels. Below 1.0
 * upscales, above 1.0 downscales.
 */
static uint32_t xlcdc_heo_scale_factor(uint16_t src, uint16_t dst)
{
	if ((src == dst) || (src < 2U) || (dst < 2U)) {
		return XLCDC_SCALE_UNITY;
	}

	return (((uint32_t)(src - 1U) << XLCDC_SCALE_FRAC_BITS) + ((dst - 1U) / 2U)) / (dst - 1U);
}

/*
 * Window size, scaler enables and factors for an img -> win mapping, per
 * DS60001851E 48.6.13.5 (Tables 48.59 to 48.61). Resampling the window: RGB
 * and YCbCr 4:4:4 enable both channels of each scaled direction with one
 * factor; 4:2:2 also enables the horizontal chroma channel, at half the
 * horizontal factor; 4:2:0 enables all four, chroma at half both factors.
 * Without resampling every enable stays 0: the engine upsamples 4:2:x chroma
 * by itself (48.6.13.2/3).
 */
static void xlcdc_heo_set_factors(lcdc_registers_t *regs, uint16_t img_w, uint16_t img_h,
				  uint16_t win_w, uint16_t win_h, enum xlcdc_chroma chroma)
{
	bool scale_h = img_w != win_w;
	bool scale_v = img_h != win_h;
	uint32_t hfact = xlcdc_heo_scale_factor(img_w, win_w);
	uint32_t vfact = xlcdc_heo_scale_factor(img_h, win_h);
	uint32_t hcfact = hfact;
	uint32_t vcfact = vfact;
	const uint32_t ven = LCDC_HEOCFG23_VXSYEN_Msk | LCDC_HEOCFG23_VXSCEN_Msk;
	uint32_t en = 0U;

	regs->LCDC_HEOCFG3 = LCDC_HEOCFG3_XSIZE(win_w - 1U) | LCDC_HEOCFG3_YSIZE(win_h - 1U);

	if (scale_h || scale_v) {
		switch (chroma) {
		case XLCDC_CHROMA_422:
			en = (scale_v ? ven : 0U) | (scale_h ? LCDC_HEOCFG23_HXSYEN_Msk : 0U) |
			     LCDC_HEOCFG23_HXSCEN_Msk;
			hcfact = (hfact + 1U) / 2U;
			break;
		case XLCDC_CHROMA_420:
			en = LCDC_HEOCFG23_VXSYEN_Msk | LCDC_HEOCFG23_VXSCEN_Msk |
			     LCDC_HEOCFG23_HXSYEN_Msk | LCDC_HEOCFG23_HXSCEN_Msk;
			hcfact = (hfact + 1U) / 2U;
			vcfact = (vfact + 1U) / 2U;
			break;
		default:
			en = (scale_v ? ven : 0U) |
			     (scale_h ? (LCDC_HEOCFG23_HXSYEN_Msk | LCDC_HEOCFG23_HXSCEN_Msk) : 0U);
			break;
		}
	}

	regs->LCDC_HEOCFG23 = en;
	regs->LCDC_HEOCFG24 = LCDC_HEOCFG24_VXSYFACT(vfact);
	regs->LCDC_HEOCFG25 = LCDC_HEOCFG25_VXSCFACT(vcfact);
	regs->LCDC_HEOCFG26 = LCDC_HEOCFG26_HXSYFACT(hfact);
	regs->LCDC_HEOCFG27 = LCDC_HEOCFG27_HXSCFACT(hcfact);
}

static void xlcdc_heo_configure_scaler(lcdc_registers_t *regs, uint16_t img_w, uint16_t img_h,
				       uint16_t win_w, uint16_t win_h,
				       enum mchp_xlcdc_g1_heo_filter filter,
				       enum xlcdc_chroma chroma)
{
	bool bicubic = filter == MCHP_XLCDC_G1_HEO_FILTER_BICUBIC;
	uint32_t tap2 = bicubic ? 0U : 1U;
	uint32_t bicu = bicubic ? 1U : 0U;

	LOG_DBG("HEO scaler: %ux%u -> %ux%u", img_w, img_h, win_w, win_h);

	xlcdc_heo_set_factors(regs, img_w, img_h, win_w, win_h, chroma);

	/* HEOCFG28-29: Phase offsets (0 for bilinear) */
	regs->LCDC_HEOCFG28 = 0U;
	regs->LCDC_HEOCFG29 = 0U;

	/*
	 * HEOCFG30-31: predefined coefficients, same for both channels
	 * (DS60001851E LCDC_HEOCFG30/31): bilinear = TAP2, bicubic = BICU, and
	 * the taps shift of the use-case tables.
	 */
	regs->LCDC_HEOCFG30 = LCDC_HEOCFG30_VXSYCFG(XLCDC_HEO_TAPS_SHIFT) |
			      LCDC_HEOCFG30_VXSYTAP2(tap2) | LCDC_HEOCFG30_VXSYBICU(bicu) |
			      LCDC_HEOCFG30_VXSCCFG(XLCDC_HEO_TAPS_SHIFT) |
			      LCDC_HEOCFG30_VXSCTAP2(tap2) | LCDC_HEOCFG30_VXSCBICU(bicu);

	regs->LCDC_HEOCFG31 = LCDC_HEOCFG31_HXSYCFG(XLCDC_HEO_TAPS_SHIFT) |
			      LCDC_HEOCFG31_HXSYTAP2(tap2) | LCDC_HEOCFG31_HXSYBICU(bicu) |
			      LCDC_HEOCFG31_HXSCCFG(XLCDC_HEO_TAPS_SHIFT) |
			      LCDC_HEOCFG31_HXSCTAP2(tap2) | LCDC_HEOCFG31_HXSCBICU(bicu);

	/* Zero the programmable taps: HEOCFG30/31 select predefined ones */
	xlcdc_heo_clear_taps(regs);
}

/*
 * The scaling factors are 4.20 fixed point, so downscaling stays below 16.0
 * (DS60001851E 48.6.13.2/3).
 */
static bool xlcdc_heo_scale_ok(uint16_t img_w, uint16_t img_h, uint16_t win_w, uint16_t win_h)
{
	return (xlcdc_heo_scale_factor(img_w, win_w) < (16U << XLCDC_SCALE_FRAC_BITS)) &&
	       (xlcdc_heo_scale_factor(img_h, win_h) < (16U << XLCDC_SCALE_FRAC_BITS));
}

/* Source image side check: the 11-bit HEOCFG4 fields. */
static bool xlcdc_heo_img_ok(uint32_t w, uint32_t h)
{
	return (w != 0U) && (h != 0U) && (w <= XLCDC_SIZE_MAX) && (h <= XLCDC_SIZE_MAX);
}

static int xlcdc_layer_heo_display_rgb_locked(const struct device *dev,
					      const struct mchp_xlcdc_g1_heo_rgb_surface *s)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;
	uint8_t align;
	int64_t lo;
	size_t len;

	if (cfg->type != XLCDC_LAYER_HEO) {
		return -ENOTSUP;
	}
	if ((s == NULL) || (s->buf == NULL) ||
	    ((uint32_t)s->pixel_format > (uint32_t)MCHP_XLCDC_G1_RGBMODE_RGBA_8888) ||
	    ((uint32_t)s->filter > (uint32_t)MCHP_XLCDC_G1_HEO_FILTER_BICUBIC) ||
	    !xlcdc_heo_img_ok(s->img_w, s->img_h) ||
	    !xlcdc_layer_size_ok(pcfg, s->win_w, s->win_h) ||
	    !xlcdc_heo_scale_ok(s->img_w, s->img_h, s->win_w, s->win_h)) {
		return -EINVAL;
	}
	/* Start address and stride aligned to the pixel (DS60001851E Table 48.4). */
	align = xlcdc_align((uint8_t)s->pixel_format);
	if ((((uintptr_t)s->buf % align) != 0U) || ((s->xstride % (int32_t)align) != 0)) {
		return -EINVAL;
	}

	/* Update pixel format in HEOCFG1 (RGB mode, no YCC) */
	xlcdc_layer_write_rgbmode(regs, XLCDC_LAYER_HEO, (uint8_t)s->pixel_format);

	/* HEOCFG4: Source image size in memory */
	regs->LCDC_HEOCFG4 =
		LCDC_HEOCFG4_XMEMSIZE(s->img_w - 1U) | LCDC_HEOCFG4_YMEMSIZE(s->img_h - 1U);

	/* HEOCFG5: bytes between source rows (0 = contiguous) */
	regs->LCDC_HEOCFG5 = LCDC_HEOCFG5_XSTRIDE((uint32_t)s->xstride);
	/* HEOCFG6: Pixel stride = 0; no chroma planes */
	regs->LCDC_HEOCFG6 = 0U;
	regs->LCDC_HEOCFG7 = 0U;
	regs->LCDC_HEOCFG8 = 0U;

	xlcdc_heo_configure_scaler(regs, s->img_w, s->img_h, s->win_w, s->win_h, s->filter,
				   XLCDC_CHROMA_444);

	/* The rows the controller reads, whichever way the stride goes. */
	xlcdc_span((uint32_t)s->img_w * xlcdc_bpp((uint8_t)s->pixel_format), s->xstride, s->img_h,
		   &lo, &len);
	(void)sys_cache_data_flush_range((uint8_t *)s->buf + lo, len);

	regs->LCDC_HEO[0].LCDC_HEOYFBA = (uint32_t)(uintptr_t)s->buf;
	regs->LCDC_HEO[0].LCDC_HEOCBFBA = 0U;
	regs->LCDC_HEO[0].LCDC_HEOCRFBA = 0U;

	data->win_w = s->win_w;
	data->win_h = s->win_h;
	data->heo_img_w = s->img_w;
	data->heo_img_h = s->img_h;
	data->heo_chroma = XLCDC_CHROMA_444;
	data->heo_yuv = false;
	data->pixel_format = (uint8_t)s->pixel_format;

	/*
	 * Record the address, or a later enable or blanking toggle would restore
	 * the layer's own framebuffer.
	 */
	xlcdc_layer_track_buf(data, s->buf);
	data->xstride = s->xstride;
	data->draw_synced = false;

	/* Enable DMA with per-pixel alpha blending */
	xlcdc_layer_set_dma(dev, true);
	data->dma_enabled = true;

	LOG_DBG("HEO: displaying %ux%u RGB (fmt=%u) scaled to %ux%u", s->img_w, s->img_h,
		(unsigned int)s->pixel_format, s->win_w, s->win_h);

	return xlcdc_layer_commit(dev);
}

int mchp_xlcdc_g1_heo_display_rgb(const struct device *dev,
				  const struct mchp_xlcdc_g1_heo_rgb_surface *s)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_heo_display_rgb_locked(dev, s);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

static int xlcdc_layer_heo_set_window_locked(const struct device *dev, uint16_t x, uint16_t y,
					     uint16_t win_w, uint16_t win_h)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;

	if (cfg->type != XLCDC_LAYER_HEO) {
		return -ENOTSUP;
	}
	if (!xlcdc_layer_pos_ok(pcfg, x, y) || !xlcdc_layer_size_ok(pcfg, win_w, win_h) ||
	    !xlcdc_heo_scale_ok(data->heo_img_w, data->heo_img_h, win_w, win_h)) {
		return -EINVAL;
	}

	regs->LCDC_HEOCFG2 = LCDC_HEOCFG2_XPOS(x) | LCDC_HEOCFG2_YPOS(y);
	xlcdc_heo_set_factors(regs, data->heo_img_w, data->heo_img_h, win_w, win_h,
			      data->heo_chroma);
	data->win_w = win_w;
	data->win_h = win_h;

	return xlcdc_layer_commit(dev);
}

int mchp_xlcdc_g1_heo_set_window(const struct device *dev, uint16_t x, uint16_t y, uint16_t win_w,
				 uint16_t win_h)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_heo_set_window_locked(dev, x, y, win_w, win_h);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

static int xlcdc_layer_heo_set_crop_locked(const struct device *dev, const void *buf,
					   uint16_t img_w, uint16_t img_h, int32_t xstride,
					   uint16_t x, uint16_t y, uint16_t win_w, uint16_t win_h)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;
	uint8_t align;

	if (cfg->type != XLCDC_LAYER_HEO) {
		return -ENOTSUP;
	}
	if ((buf == NULL) || !xlcdc_heo_img_ok(img_w, img_h) || !xlcdc_layer_pos_ok(pcfg, x, y) ||
	    !xlcdc_layer_size_ok(pcfg, win_w, win_h) ||
	    !xlcdc_heo_scale_ok(img_w, img_h, win_w, win_h)) {
		return -EINVAL;
	}
	if (data->heo_yuv) {
		/* Separate chroma planes have their own addresses and strides. */
		if (data->heo_yuv_mode >= MCHP_XLCDC_G1_HEO_YCC_422_SP) {
			return -ENOTSUP;
		}
		/* Packed YCbCr: 32-bit aligned (DS60001851E Table 48.5). */
		align = 4U;
	} else {
		/* RGB: aligned to the pixel (Table 48.4, 48.6.9.1). */
		align = xlcdc_align(data->pixel_format);
	}
	if ((((uintptr_t)buf % align) != 0U) || ((xstride % (int32_t)align) != 0)) {
		return -EINVAL;
	}

	regs->LCDC_HEOCFG4 = LCDC_HEOCFG4_XMEMSIZE(img_w - 1U) | LCDC_HEOCFG4_YMEMSIZE(img_h - 1U);
	regs->LCDC_HEOCFG5 = LCDC_HEOCFG5_XSTRIDE((uint32_t)xstride);
	regs->LCDC_HEO[0].LCDC_HEOYFBA = (uint32_t)(uintptr_t)buf;
	regs->LCDC_HEOCFG2 = LCDC_HEOCFG2_XPOS(x) | LCDC_HEOCFG2_YPOS(y);
	xlcdc_heo_set_factors(regs, img_w, img_h, win_w, win_h, data->heo_chroma);

	xlcdc_layer_track_buf(data, buf);
	data->xstride = xstride;
	data->heo_img_w = img_w;
	data->heo_img_h = img_h;
	data->win_w = win_w;
	data->win_h = win_h;
	data->draw_synced = false;

	return xlcdc_layer_commit(dev);
}

int mchp_xlcdc_g1_heo_set_crop(const struct device *dev, const void *buf, uint16_t img_w,
			       uint16_t img_h, int32_t xstride, uint16_t x, uint16_t y,
			       uint16_t win_w, uint16_t win_h)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_heo_set_crop_locked(dev, buf, img_w, img_h, xstride, x, y, win_w,
						      win_h);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

/* ========================================================================= */
/*                       HEO YUV Display                                     */
/* ========================================================================= */

/*
 * BT.709 limited-range YCbCr to RGB (Y 16-235, Cb and Cr 16-240), as video
 * decoders produce it. LCDC_HEOCFG22 subtracts Y 16, Cb 128 and Cr 128
 * before the matrix (DS60001851E 48.6.12):
 *
 * R = 1.164384*Y'               + 1.792741*Cr'
 * G = 1.164384*Y' - 0.213249*Cb' - 0.532909*Cr'
 * B = 1.164384*Y' + 2.112402*Cb'
 *
 * Gains are 1:2:10 fixed point (x1024), 13-bit two's complement.
 */
#define XLCDC_CSC_GAIN(x) ((uint32_t)(int32_t)(x) & 0x1FFFU)

#define XLCDC_CSC_RYGAIN  XLCDC_CSC_GAIN(1192)
#define XLCDC_CSC_RCBGAIN XLCDC_CSC_GAIN(0)
#define XLCDC_CSC_RCRGAIN XLCDC_CSC_GAIN(1836)
#define XLCDC_CSC_GYGAIN  XLCDC_CSC_GAIN(1192)
#define XLCDC_CSC_GCBGAIN XLCDC_CSC_GAIN(-218)
#define XLCDC_CSC_GCRGAIN XLCDC_CSC_GAIN(-546)
#define XLCDC_CSC_BYGAIN  XLCDC_CSC_GAIN(1192)
#define XLCDC_CSC_BCBGAIN XLCDC_CSC_GAIN(2163)
#define XLCDC_CSC_BCRGAIN XLCDC_CSC_GAIN(0)

static void xlcdc_heo_load_bt709_csc(lcdc_registers_t *regs)
{
	regs->LCDC_HEOCFG16 =
		LCDC_HEOCFG16_RYGAIN(XLCDC_CSC_RYGAIN) | LCDC_HEOCFG16_RCBGAIN(XLCDC_CSC_RCBGAIN);
	regs->LCDC_HEOCFG17 = LCDC_HEOCFG17_RCRGAIN(XLCDC_CSC_RCRGAIN);

	regs->LCDC_HEOCFG18 =
		LCDC_HEOCFG18_GYGAIN(XLCDC_CSC_GYGAIN) | LCDC_HEOCFG18_GCBGAIN(XLCDC_CSC_GCBGAIN);
	regs->LCDC_HEOCFG19 = LCDC_HEOCFG19_GCRGAIN(XLCDC_CSC_GCRGAIN);

	regs->LCDC_HEOCFG20 =
		LCDC_HEOCFG20_BYGAIN(XLCDC_CSC_BYGAIN) | LCDC_HEOCFG20_BCBGAIN(XLCDC_CSC_BCBGAIN);
	regs->LCDC_HEOCFG21 = LCDC_HEOCFG21_BCRGAIN(XLCDC_CSC_BCRGAIN);

	regs->LCDC_HEOCFG22 =
		LCDC_HEOCFG22_YOFF_Msk | LCDC_HEOCFG22_CBOFF_Msk | LCDC_HEOCFG22_CROFF_Msk;
}

/* Bytes of each plane of a YCbCr surface, flushed before the controller reads them. */
struct xlcdc_yuv_planes {
	size_t y;
	size_t cb;
	size_t cr;
};

static struct xlcdc_yuv_planes xlcdc_yuv_plane_sizes(enum mchp_xlcdc_g1_heo_ycc_mode mode,
						     uint32_t w, uint32_t h)
{
	struct xlcdc_yuv_planes p = {.y = (size_t)w * h, .cb = 0U, .cr = 0U};
	size_t cw = (w + 1U) / 2U; /* chroma samples per row, 4:2:x */
	size_t ch = (h + 1U) / 2U; /* chroma rows, 4:2:0 */

	switch (mode) {
	case MCHP_XLCDC_G1_HEO_YCC_AYCBCR_444:
		p.y = (size_t)w * h * 4U;
		break;
	case MCHP_XLCDC_G1_HEO_YCC_422_SP:
		p.cb = cw * 2U * h;
		break;
	case MCHP_XLCDC_G1_HEO_YCC_422_PL:
		p.cb = cw * h;
		p.cr = cw * h;
		break;
	case MCHP_XLCDC_G1_HEO_YCC_420_SP:
		p.cb = cw * 2U * ch;
		break;
	case MCHP_XLCDC_G1_HEO_YCC_420_PL:
		p.cb = cw * ch;
		p.cr = cw * ch;
		break;
	default:
		/* Packed 4:2:2: two bytes a pixel. */
		p.y = (size_t)w * h * 2U;
		break;
	}

	return p;
}

static int xlcdc_layer_heo_display_yuv_locked(const struct device *dev,
					      const struct mchp_xlcdc_g1_heo_yuv_surface *s)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	const struct xlcdc_parent_config *pcfg = cfg->parent->config;
	lcdc_registers_t *regs = pcfg->regs;
	struct xlcdc_yuv_planes planes;
	enum xlcdc_chroma chroma;
	bool need_cb;
	bool need_cr;
	uintptr_t y_align;

	if (cfg->type != XLCDC_LAYER_HEO) {
		return -ENOTSUP;
	}
	if ((s == NULL) || (s->buf == NULL) || ((uint32_t)s->mode > MCHP_XLCDC_G1_HEO_YCC_420_PL) ||
	    !xlcdc_heo_img_ok(s->img_w, s->img_h) ||
	    !xlcdc_layer_size_ok(pcfg, s->win_w, s->win_h) ||
	    !xlcdc_heo_scale_ok(s->img_w, s->img_h, s->win_w, s->win_h)) {
		return -EINVAL;
	}

	/* Semi-planar has a CbCr plane, planar a Cb and a Cr plane. */
	need_cb = s->mode >= MCHP_XLCDC_G1_HEO_YCC_422_SP;
	need_cr = (s->mode == MCHP_XLCDC_G1_HEO_YCC_422_PL) ||
		  (s->mode == MCHP_XLCDC_G1_HEO_YCC_420_PL);
	/*
	 * DS60001851E Table 48.5: packed modes 32-bit aligned; a Y, Cb or Cr
	 * plane byte aligned; a semi-planar CbCr plane 16-bit aligned.
	 */
	y_align = need_cb ? 1U : 4U;
	if ((need_cb && (s->cb_buf == NULL)) || (need_cr && (s->cr_buf == NULL)) ||
	    (((uintptr_t)s->buf % y_align) != 0U) ||
	    (need_cb && !need_cr && (((uintptr_t)s->cb_buf % 2U) != 0U))) {
		return -EINVAL;
	}

	if (s->mode == MCHP_XLCDC_G1_HEO_YCC_AYCBCR_444) {
		chroma = XLCDC_CHROMA_444;
	} else if (s->mode >= MCHP_XLCDC_G1_HEO_YCC_420_SP) {
		chroma = XLCDC_CHROMA_420;
	} else {
		chroma = XLCDC_CHROMA_422;
	}

	/* Enable YCbCr mode in HEOCFG1 */
	regs->LCDC_HEOCFG1 = LCDC_HEOCFG1_CLUTEN(0) | LCDC_HEOCFG1_YCCEN_1 | LCDC_HEOCFG1_GAM(0) |
			     LCDC_HEOCFG1_RGBMODE(0) | LCDC_HEOCFG1_CLUTMODE_CLUT_8BPP |
			     LCDC_HEOCFG1_YCCMODE(s->mode) | LCDC_HEOCFG1_YCC422ROT(0) |
			     LCDC_HEOCFG1_ILD(0);

	/* BT.709 limited-range YCbCr to RGB */
	xlcdc_heo_load_bt709_csc(regs);

	/* Source size in memory */
	regs->LCDC_HEOCFG4 =
		LCDC_HEOCFG4_XMEMSIZE(s->img_w - 1U) | LCDC_HEOCFG4_YMEMSIZE(s->img_h - 1U);

	/* Strides: 0 for contiguous */
	regs->LCDC_HEOCFG5 = 0U;
	regs->LCDC_HEOCFG6 = 0U;
	regs->LCDC_HEOCFG7 = 0U;
	regs->LCDC_HEOCFG8 = 0U;

	/* The filter of this surface is bilinear (it has no filter field). */
	xlcdc_heo_configure_scaler(regs, s->img_w, s->img_h, s->win_w, s->win_h,
				   MCHP_XLCDC_G1_HEO_FILTER_BILINEAR, chroma);

	planes = xlcdc_yuv_plane_sizes(s->mode, s->img_w, s->img_h);
	(void)sys_cache_data_flush_range(s->buf, planes.y);
	if (need_cb) {
		(void)sys_cache_data_flush_range(s->cb_buf, planes.cb);
	}
	if (need_cr) {
		(void)sys_cache_data_flush_range(s->cr_buf, planes.cr);
	}

	/* Set plane addresses */
	regs->LCDC_HEO[0].LCDC_HEOYFBA = (uint32_t)(uintptr_t)s->buf;
	regs->LCDC_HEO[0].LCDC_HEOCBFBA = need_cb ? (uint32_t)(uintptr_t)s->cb_buf : 0U;
	regs->LCDC_HEO[0].LCDC_HEOCRFBA = need_cr ? (uint32_t)(uintptr_t)s->cr_buf : 0U;

	xlcdc_layer_track_buf(data, s->buf);
	data->xstride = 0;
	data->draw_synced = false;
	data->win_w = s->win_w;
	data->win_h = s->win_h;
	data->heo_img_w = s->img_w;
	data->heo_img_h = s->img_h;
	data->heo_chroma = chroma;
	data->heo_yuv = true;
	data->heo_yuv_mode = s->mode;

	/* Enable DMA */
	xlcdc_layer_set_dma(dev, true);
	data->dma_enabled = true;

	LOG_DBG("HEO: displaying %ux%u YUV (mode=%u) scaled to %ux%u", s->img_w, s->img_h, s->mode,
		s->win_w, s->win_h);

	return xlcdc_layer_commit(dev);
}

int mchp_xlcdc_g1_heo_display_yuv(const struct device *dev,
				  const struct mchp_xlcdc_g1_heo_yuv_surface *s)
{
	const struct xlcdc_layer_config *lcfg = dev->config;
	int ret = xlcdc_layer_lock(dev);

	if (ret == 0) {
		ret = xlcdc_layer_heo_display_yuv_locked(dev, s);
		xlcdc_parent_unlock(lcfg->parent);
	}

	return ret;
}

/* ========================================================================= */
/*                       Layer Initialization                                */
/* ========================================================================= */

static int xlcdc_layer_init(const struct device *dev)
{
	const struct xlcdc_layer_config *cfg = dev->config;
	struct xlcdc_layer_data *data = dev->data;
	struct display_capabilities probe;
	uint32_t fb_needed;
	int ret;

	if (!device_is_ready(cfg->parent)) {
		LOG_ERR("Parent XLCDC device not ready");

		return -ENODEV;
	}

	data->pixel_format = cfg->pixel_format;
	data->win_w = cfg->width;
	data->win_h = cfg->height;
	data->alpha = cfg->global_alpha;
	data->dma_enabled = false;
	data->front_idx = 0U;
	data->active_buf = NULL;
	data->draw_synced = false;
	data->disc_enabled = false;
	data->heo_img_w = data->win_w;
	data->heo_img_h = data->win_h;
	data->heo_chroma = XLCDC_CHROMA_444;
	data->heo_yuv = false;
	data->heo_above = cfg->heo_video_priority;
	data->premul = false;

	/* One framebuffer; XLCDC_LAYER_FB_BYTES() sizes the static ones the same way. */
	fb_needed = (uint32_t)data->win_w * data->win_h * xlcdc_bpp(data->pixel_format);
	data->fb_size = fb_needed;

	if (cfg->no_alloc_fb) {
		data->fb[0] = NULL;
		data->fb[1] = NULL;
		LOG_DBG("%s: No-alloc FB mode (zero-copy), expected buffer size %u", dev->name,
			data->fb_size);
	} else {
		data->fb[0] = cfg->fb_mem;
		/* The second one starts at the next XLCDC_FB_ALIGN boundary, as fb[0]. */
		data->fb[1] = IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER)
				      ? (cfg->fb_mem + ROUND_UP(fb_needed, XLCDC_FB_ALIGN))
				      : NULL;
		for (size_t i = 0U; i < ARRAY_SIZE(data->fb); i++) {
			if (data->fb[i] != NULL) {
				(void)memset(data->fb[i], 0, data->fb_size);
				(void)sys_cache_data_flush_range(data->fb[i], data->fb_size);
			}
		}
		LOG_DBG("%s: framebuffers of %u bytes at %p, %p", dev->name, fb_needed, data->fb[0],
			data->fb[1]);
	}

	/* Layer registers, written with no update of this layer pending */
	ret = xlcdc_layer_lock(dev);
	if (ret != 0) {
		return ret;
	}
	switch (cfg->type) {
	case XLCDC_LAYER_BASE:
		xlcdc_layer_setup_base(dev);
		break;
	case XLCDC_LAYER_OVR1:
		xlcdc_layer_setup_ovr1(dev);
		break;
	case XLCDC_LAYER_HEO:
		xlcdc_layer_setup_heo(dev);
		break;
	case XLCDC_LAYER_OVR2:
#if XLCDC_HAS_OVR2
		xlcdc_layer_setup_ovr2(dev);
#else
		LOG_ERR("%s: this SoC has no OVR2 layer", dev->name);
		ret = -ENOTSUP;
#endif
		break;
	default:
		LOG_ERR("Unknown layer type %d", cfg->type);
		ret = -EINVAL;
		break;
	}

	/* The setup wrote size and position: one commit for all of it. */
	if (ret == 0) {
		ret = xlcdc_layer_commit(dev);
	}
	xlcdc_parent_unlock(cfg->parent);
	if (ret != 0) {
		return ret;
	}

	xlcdc_layer_get_capabilities(dev, &probe);
	if (probe.supported_pixel_formats == 0U) {
		LOG_WRN("%s: RGBMODE %u has no display_pixel_format; use the xlcdc_layer_* API",
			dev->name, data->pixel_format);
	}

	LOG_DBG("%s: %ux%u at (%u,%u), RGBMODE %u, alpha %u, framebuffer %p", dev->name,
		data->win_w, data->win_h, cfg->x_origin, cfg->y_origin, data->pixel_format,
		data->alpha, data->fb[0]);

	return 0;
}

/* ========================================================================= */
/*                       Device Instantiation                                */
/* ========================================================================= */

/* Layer size and format at init, as xlcdc_layer_init() takes them. */
#define XLCDC_LAYER_DT_RGBMODE(inst)                                                               \
	XLCDC_PANEL_TO_RGBMODE(                                                                    \
		DT_INST_PROP_OR(inst, pixel_format, DT_PROP(DT_INST_PARENT(inst), pixel_format)))
#define XLCDC_LAYER_FB_W(inst) DT_INST_PROP_OR(inst, width, DT_PROP(DT_INST_PARENT(inst), width))
#define XLCDC_LAYER_FB_H(inst) DT_INST_PROP_OR(inst, height, DT_PROP(DT_INST_PARENT(inst), height))
#define XLCDC_LAYER_FB_BYTES(inst)                                                                 \
	((size_t)XLCDC_LAYER_FB_W(inst) * XLCDC_LAYER_FB_H(inst) *                                 \
	 XLCDC_RGBMODE_BPP(XLCDC_LAYER_DT_RGBMODE(inst)))
#define XLCDC_LAYER_FB_NUM (IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER) ? 2U : 1U)

/* Default color component @p i (0 red, 1 green, 2 blue), 0 without default-color */
#define XLCDC_LAYER_DT_COLOR(inst, i)                                                              \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, default_color),                                  \
		    (DT_INST_PROP_BY_IDX(inst, default_color, i)), (0))

/*
 * No-init: the driver clears the buffer itself, so the boot-time zeroing of
 * .bss would only repeat it.
 */
#define XLCDC_LAYER_FB_DEFINE(inst)                                                                \
	static uint8_t __aligned(XLCDC_FB_ALIGN) __noinit xlcdc_layer_fb_##inst                 \
		[XLCDC_LAYER_FB_NUM * ROUND_UP(XLCDC_LAYER_FB_BYTES(inst), XLCDC_FB_ALIGN)];

#define XLCDC_LAYER_DEFINE(inst)                                                                   \
	COND_CODE_1(DT_INST_PROP(inst, zephyr_no_alloc_framebuffer), (),                           \
			(XLCDC_LAYER_FB_DEFINE(inst)))                                             \
	BUILD_ASSERT(DT_INST_REG_ADDR(inst) <= (XLCDC_HAS_OVR2 ? 3U : 2U),                         \
		     "XLCDC layer " #inst ": reg is not a layer of this controller");              \
	BUILD_ASSERT(DT_INST_PROP(inst, x_origin) <= XLCDC_POS_MAX,                                \
		     "XLCDC layer " #inst ": x-origin exceeds the 11-bit field");                  \
	BUILD_ASSERT(DT_INST_PROP(inst, y_origin) <= XLCDC_POS_MAX,                                \
		     "XLCDC layer " #inst ": y-origin exceeds the 11-bit field");                  \
	BUILD_ASSERT((XLCDC_LAYER_FB_W(inst) > 0) && (XLCDC_LAYER_FB_W(inst) <= XLCDC_SIZE_MAX),   \
		     "XLCDC layer " #inst ": width is 0 or exceeds the 11-bit field");             \
	BUILD_ASSERT((XLCDC_LAYER_FB_H(inst) > 0) && (XLCDC_LAYER_FB_H(inst) <= XLCDC_SIZE_MAX),   \
		     "XLCDC layer " #inst ": height is 0 or exceeds the 11-bit field");            \
	BUILD_ASSERT(DT_INST_PROP(inst, x_origin) + XLCDC_LAYER_FB_W(inst) <=                      \
			     DT_PROP(DT_INST_PARENT(inst), width),                                 \
		     "XLCDC layer " #inst ": x-origin + width exceeds the panel");                 \
	BUILD_ASSERT(DT_INST_PROP(inst, y_origin) + XLCDC_LAYER_FB_H(inst) <=                      \
			     DT_PROP(DT_INST_PARENT(inst), height),                                \
		     "XLCDC layer " #inst ": y-origin + height exceeds the panel");                \
	static struct xlcdc_layer_data xlcdc_layer_data_##inst;                                    \
	static const struct xlcdc_layer_config xlcdc_layer_cfg_##inst = {                          \
		.parent = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
		.type = (enum xlcdc_layer_type)DT_INST_REG_ADDR(inst),                            \
		.pixel_format = XLCDC_LAYER_DT_RGBMODE(inst),                                      \
		.default_r = XLCDC_LAYER_DT_COLOR(inst, 0),                                        \
		.default_g = XLCDC_LAYER_DT_COLOR(inst, 1),                                        \
		.default_b = XLCDC_LAYER_DT_COLOR(inst, 2),                                        \
		.global_alpha = DT_INST_PROP(inst, global_alpha),                                  \
		.heo_video_priority = DT_INST_PROP(inst, heo_video_priority),                      \
		.width = XLCDC_LAYER_FB_W(inst),                                                   \
		.height = XLCDC_LAYER_FB_H(inst),                                                  \
		.x_origin = DT_INST_PROP(inst, x_origin),                                          \
		.y_origin = DT_INST_PROP(inst, y_origin),                                          \
		.no_alloc_fb = DT_INST_PROP(inst, zephyr_no_alloc_framebuffer),                    \
		.fb_mem = COND_CODE_1(DT_INST_PROP(inst, zephyr_no_alloc_framebuffer), (NULL),     \
					(xlcdc_layer_fb_##inst)),                                  \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, xlcdc_layer_init, NULL, &xlcdc_layer_data_##inst,              \
			      &xlcdc_layer_cfg_##inst, POST_KERNEL,                                \
			      CONFIG_DISPLAY_INIT_PRIORITY,                                        \
			      &xlcdc_layer_display_api);

DT_INST_FOREACH_STATUS_OKAY(XLCDC_LAYER_DEFINE)
