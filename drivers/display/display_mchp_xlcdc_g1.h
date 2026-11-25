/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * XLCDC parent device types and helpers.
 *
 * The parent device manages shared hardware resources (clocks, timing engine,
 * LVDSPLL, start/stop, backlight). Each layer child device registers as its
 * own display device implementing display_driver_api.
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_DISPLAY_MCHP_XLCDC_G1_H_
#define ZEPHYR_DRIVERS_DISPLAY_DISPLAY_MCHP_XLCDC_G1_H_

#include <stdbool.h>
#include <stdint.h>

#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control/mchp_sam_pmc.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/display/panel.h>
#include <zephyr/kernel.h>

/* Public vendor-extension API; also defines struct mchp_xlcdc_g1_error_counters. */
#include <zephyr/drivers/display/mchp_xlcdc_g1.h>

#define XLCDC_MAX_VSYNC_CBS 4U

/* The OVR2 layer: SAM9X7, not SAMA7D6. */
#if defined(LCDC_ATTRE_OVR2_Msk)
#define XLCDC_HAS_OVR2 1
#else
#define XLCDC_HAS_OVR2 0
#endif

/* ========================================================================= */
/*                       Enumerations                                        */
/* ========================================================================= */

/* Layer types */
enum xlcdc_layer_type {
	XLCDC_LAYER_BASE = 0,
	XLCDC_LAYER_OVR1,
	XLCDC_LAYER_HEO,
	XLCDC_LAYER_OVR2,
	XLCDC_LAYER_COUNT,
};

/*
 * Devicetree pixel-format (PANEL_PIXEL_FORMAT_*, limited by the binding's
 * enum) to RGBMODE. RGB_888 is the packed 3-byte mode, XRGB_8888 the
 * unpacked one, as get_capabilities() reports them.
 */
#define XLCDC_PANEL_TO_RGBMODE(f)                                                                  \
	((f) == PANEL_PIXEL_FORMAT_RGB_565     ? MCHP_XLCDC_G1_RGBMODE_RGB_565                     \
	 : (f) == PANEL_PIXEL_FORMAT_RGB_888   ? MCHP_XLCDC_G1_RGBMODE_RGB_888_PACKED              \
	 : (f) == PANEL_PIXEL_FORMAT_XRGB_8888 ? MCHP_XLCDC_G1_RGBMODE_RGB_888                     \
	 : (f) == PANEL_PIXEL_FORMAT_ARGB_8888 ? MCHP_XLCDC_G1_RGBMODE_ARGB_8888                   \
					       : MCHP_XLCDC_G1_RGBMODE_RGBA_8888)

/* Output interface mode */
enum xlcdc_output_mode {
	XLCDC_OUTPUT_DPI_24 = 0,
	XLCDC_OUTPUT_DPI_18 = 1,
	XLCDC_OUTPUT_DPI_16 = 2,
	XLCDC_OUTPUT_LEGACY_24 = 3,
	XLCDC_OUTPUT_LEGACY_18 = 4,
	XLCDC_OUTPUT_LEGACY_16 = 5,
	XLCDC_OUTPUT_LEGACY_12 = 6,
};

/* ========================================================================= */
/*                       Parent structures                                   */
/* ========================================================================= */

struct xlcdc_parent_config {
	lcdc_registers_t *regs;
	const struct device *pmc;
	struct sam_clk_cfg periph_clk;
	struct sam_clk_cfg lvdspll_clk;
	uint16_t width;
	uint16_t height;
	uint32_t pclk;
	/* One frame, blanking included, in microseconds */
	uint32_t frame_us;
	/* Panel backlight enable, port NULL if the devicetree has none */
	struct gpio_dt_spec backlight_gpio;
	/* Parallel RGB and LCDC_PWM pins, NULL if the devicetree has none */
	const struct pinctrl_dev_config *pincfg;

	/* Timing */
	uint16_t hspw;
	uint16_t hfpw;
	uint16_t hbpw;
	uint16_t vspw;
	uint16_t vfpw;
	uint16_t vbpw;

	/* Polarity, as the display-timings node gives it */
	bool hsync_active; /* HSYNC active high */
	bool vsync_active; /* VSYNC active high */
	bool de_active;    /* DE active high */
	bool clk_active;   /* data driven on the rising pixel clock edge */

	/* Output */
	enum xlcdc_output_mode output_mode;
	uint8_t guard_time;

	/* Backlight */
	uint8_t pwm_source;
	uint8_t pwm_prescaler;
	uint8_t pwm_brightness;

	/* Default pixel format for layers */
	uint8_t pixel_format;

	/* Layers with a devicetree node, one bit per enum xlcdc_layer_type */
	uint8_t layers;

	/* Bridge device (optional) */
	const struct device *bridge;

	/* IRQ configuration function (NULL if no interrupts) */
	void (*irq_config)(void);
};

struct xlcdc_vsync_cb {
	display_event_cb_t cb;
	void *user_data;
	const struct device *dev; /* layer device that registered */
};

struct xlcdc_parent_data {
	struct k_mutex attre_lock;
	/*
	 * Timing engine writes after the run-time SIPSTS wait (LCDCFG6, LCDCFG7,
	 * LCDEN/LCDDIS for the PWM): one at a time, DS60001851E 48.6.1.
	 */
	struct k_mutex cfg_lock;
	/* Guards what the ISR shares: vsync_cbs, errors and the row state. */
	struct k_spinlock lock;
	struct xlcdc_vsync_cb vsync_cbs[XLCDC_MAX_VSYNC_CBS];

	/* Row wait: one waiter (row_busy); the ISR wakes it while row_armed. */
	bool row_busy;
	bool row_armed;
	/* LCDIER.ROWIE stays on once a row wait has used it. */
	bool row_irq_on;

	/*
	 * Batched attribute commit. While txn_owner is non-NULL, that thread
	 * holds attre_lock for the whole transaction and layer commits
	 * accumulate into pending_attre instead of writing LCDC_ATTRE.
	 */
	uint32_t pending_attre;
	k_tid_t txn_owner;

	/* Row interrupt: given once per armed row, then disarmed. */
	struct k_sem row_sem;

	/* Counted under lock, from the ISR and from the commit path. */
	struct mchp_xlcdc_g1_error_counters errors;

	/* Boot handover (CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER), else unused. */
	/* ATTRE bits of layers still showing the boot screen; not committed. */
	uint32_t boot_held;
	/* Layers on the boot screen with no driver: switched off at release. */
	uint8_t boot_orphans;
	bool boot_release;
	bool boot_free;
	/* Boot screen pixels moved out of RAM Zephyr reuses; freed at release. */
	void *boot_copy[XLCDC_LAYER_COUNT];
};

/* ========================================================================= */
/*                       Parent helper API (used by layer driver)            */
/* ========================================================================= */

/**
 * @brief Commit attribute changes for a layer.
 *
 * Takes the commit lock, writes the ATTRE mask and waits for its
 * synchronization (LCDC_ATTRS.SIP), then releases the lock. The update latches
 * at the next start of frame (xlcdc_parent_wait_latch()).
 *
 * If the calling thread has a transaction open (xlcdc_parent_commit_begin()),
 * the mask is accumulated and no register write happens until
 * xlcdc_parent_commit_end().
 *
 * @retval 0 Written, or staged in this thread's transaction.
 * @retval -ETIMEDOUT The write did not synchronize.
 */
int xlcdc_parent_commit_attrs(const struct device *parent, uint32_t attre_mask);

/**
 * @brief Wait, sleeping, until the update of the layers in @p attre_mask has
 *        latched (their LCDC_ATTRS bits clear at that start of frame).
 *
 * Thread context only.
 *
 * @param parent Controller device.
 * @param attre_mask LCDC_ATTRE bits of the layers.
 *
 * @retval 0 Latched, or nothing pending.
 * @retval -EAGAIN Still pending after two frames.
 */
int xlcdc_parent_wait_latch(const struct device *parent, uint32_t attre_mask);

/**
 * @brief True if this thread's open transaction holds an uncommitted update
 *        of a layer in @p attre_mask: xlcdc_parent_wait_latch() cannot see it.
 */
bool xlcdc_parent_staged(const struct device *parent, uint32_t attre_mask);

/**
 * @brief Hold the commit lock across a setter's register writes and commit,
 *        so another thread's transaction cannot latch them half-written.
 *
 * Returns with no update pending for the layers in @p attre_mask (their
 * LCDC_ATTRS bits), as the data sheet asks before layer registers change.
 * Outside a transaction the wait (up to two frames) happens without the lock,
 * so other layers are not held up. A @p attre_mask of 0 takes the lock only.
 * Recursive.
 *
 * @retval 0 Locked; release with xlcdc_parent_unlock().
 * @retval -EWOULDBLOCK Called from an ISR; not locked.
 */
int xlcdc_parent_lock(const struct device *parent, uint32_t attre_mask);
void xlcdc_parent_unlock(const struct device *parent);

/**
 * @brief Open a batched ATTRE transaction for the calling thread.
 *
 * @param parent Controller device.
 *
 * @retval 0 Opened.
 * @retval -EALREADY This thread has one open.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int xlcdc_parent_commit_begin(const struct device *parent);

/**
 * @brief Close the calling thread's transaction with one ATTRE write.
 *
 * The update latches at the next start of frame; this does not wait for it.
 *
 * @param parent Controller device.
 *
 * @retval 0 Written, or nothing was staged.
 * @retval -EPERM This thread has no transaction open.
 * @retval -ETIMEDOUT The write did not synchronize.
 */
int xlcdc_parent_commit_end(const struct device *parent);

/** Snapshot the controller's error counters. */
void xlcdc_parent_get_errors(const struct device *parent, struct mchp_xlcdc_g1_error_counters *out);

/** Zero the controller's error counters. */
void xlcdc_parent_reset_errors(const struct device *parent);

/**
 * @brief Sleep until the row interrupt fires for LCDC_LCDCFG7.ROW = @p field.
 *
 * One waiter at a time.
 *
 * @param parent Controller device.
 * @param field LCDC_LCDCFG7.ROW value (counts from the bottom row).
 * @param timeout How long to wait for the row.
 *
 * @retval 0 The row was reached.
 * @retval -EINVAL @p field exceeds the ROW field.
 * @retval -ENOTSUP The controller has no interrupt in the devicetree.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -EBUSY Another thread is waiting for a row.
 * @retval -ETIMEDOUT Writing LCDC_LCDCFG7 did not synchronize.
 * @retval -EAGAIN @p timeout expired.
 */
int xlcdc_parent_wait_row_field(const struct device *parent, uint16_t field, k_timeout_t timeout);

/**
 * @brief Sleep until scanout reaches active row @p row (0 = top).
 *
 * @param parent Controller device.
 * @param row Active row, below the panel height.
 * @param timeout How long to wait for the row.
 *
 * @retval -EINVAL @p row is not below the panel height.
 * @return Otherwise as xlcdc_parent_wait_row_field().
 */
int xlcdc_parent_wait_row(const struct device *parent, uint16_t row, k_timeout_t timeout);

/**
 * @brief Backlight on: PWM, then the enable GPIO (base layer blanking off).
 *
 * @param parent Controller device.
 *
 * @retval 0 On.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT A register write did not synchronize or the PWM did not start.
 * @retval <0 The enable GPIO could not be set.
 */
int xlcdc_parent_backlight_enable(const struct device *parent);

/**
 * @brief Backlight off: the enable GPIO, then PWM (base layer blanking on).
 *
 * @param parent Controller device.
 *
 * @retval 0 Off.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT A register write did not synchronize or the PWM did not stop.
 * @retval <0 The enable GPIO could not be cleared.
 */
int xlcdc_parent_backlight_disable(const struct device *parent);

/**
 * @brief Set the PWM compare value (LCDC_LCDCFG6.PWMCVAL).
 *
 * @param parent Controller device.
 * @param brightness Compare value, 0 to 255.
 *
 * @retval 0 Written.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The write did not synchronize.
 */
int xlcdc_parent_set_brightness(const struct device *parent, uint8_t brightness);

/**
 * Bytes per pixel of an RGBMODE value (enum mchp_xlcdc_g1_rgbmode), as a constant
 * expression so that it can size static framebuffers.
 */
#define XLCDC_RGBMODE_BPP(m)                                                                       \
	((m) <= MCHP_XLCDC_G1_RGBMODE_ARGB_1555 ? 2U                                               \
	 : ((m) == MCHP_XLCDC_G1_RGBMODE_RGB_666_PACKED ||                                         \
	    (m) == MCHP_XLCDC_G1_RGBMODE_ARGB_1666_PACKED ||                                       \
	    (m) == MCHP_XLCDC_G1_RGBMODE_RGB_888_PACKED)                                           \
		 ? 3U                                                                              \
		 : 4U)

/** Return bytes per pixel for a given RGBMODE value. */
uint8_t xlcdc_bpp(uint8_t rgbmode);

/** Frame buffer address alignment for a given RGBMODE value (DS60001851E Table 48.4). */
uint8_t xlcdc_align(uint8_t rgbmode);

/** Return ATTRE mask bit for a given layer type. */
uint32_t xlcdc_layer_attre_mask(enum xlcdc_layer_type type);

/**
 * @brief End the boot screen: the next commit also latches every layer still
 *        showing it, so the application's layers replace it in one frame.
 *        Nothing without CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER.
 */
void xlcdc_parent_boot_release(const struct device *parent);

/**
 * @brief Register a VSYNC callback on the parent device.
 *
 * @param parent     Parent XLCDC device.
 * @param layer_dev  Layer device the callback belongs to and gets passed.
 * @param cb         Callback function.
 * @param user_data  User data passed to callback.
 * @param out_handle Returned handle for unregistration (1-indexed).
 * @retval 0 Registered.
 * @retval -EBUSY @p layer_dev has a callback already.
 * @retval -ENOSPC All slots are taken.
 */
int xlcdc_parent_register_vsync(const struct device *parent, const struct device *layer_dev,
				display_event_cb_t cb, void *user_data, uint32_t *out_handle);

/**
 * @brief Unregister a VSYNC callback.
 *
 * @param parent     Parent XLCDC device.
 * @param layer_dev  Layer device that registered it.
 * @param handle     Handle returned from registration.
 * @retval 0 Unregistered.
 * @retval -EPERM @p handle is not a callback of @p layer_dev, or already
 *         unregistered.
 */
int xlcdc_parent_unregister_vsync(const struct device *parent, const struct device *layer_dev,
				  uint32_t handle);

#endif /* ZEPHYR_DRIVERS_DISPLAY_DISPLAY_MCHP_XLCDC_G1_H_ */
