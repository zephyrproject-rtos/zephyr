/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Extended display API of the Microchip XLCDC G1 LCD controller
 * @ingroup mchp_xlcdc_g1_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_DISPLAY_MCHP_XLCDC_G1_H_
#define ZEPHYR_INCLUDE_DRIVERS_DISPLAY_MCHP_XLCDC_G1_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/sys/clock.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Layer control of the Microchip XLCDC beyond the display API
 * @defgroup mchp_xlcdc_g1_interface Microchip XLCDC G1
 * @ingroup display_interface_ext
 * @since 4.6
 * @version 0.1.0
 *
 * Each XLCDC layer (@dtcompatible{microchip,xlcdc-g1-layer}) is a display device of its own.
 * These functions move, size, blend and feed the layers, batch their updates and report the
 * controller's health. The base layer covers the panel; OVR1, the high-end overlay (HEO, with
 * scaler and YCbCr input) and, on SAM9X7, OVR2 are overlays.
 *
 * Every @p dev below is a layer device. A setter writes the layer's registers and commits them
 * through LCDC_ATTRE; the hardware takes the update at the next start of frame. Setters hold
 * the controller's commit lock, which first waits (sleeping, up to two frames) until the
 * layer's previous update has been taken, so they run in thread context only and return
 * -EWOULDBLOCK from an ISR. A setter returns -ETIMEDOUT when its LCDC_ATTRE write does not
 * synchronize (LCDC_ATTRS.SIP stays set for 1 ms); its registers are then written but the
 * update may not be taken.
 *
 * With @kconfig{CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER}, a layer still showing the
 * bootloader's screen keeps it: commits for that layer are dropped until the first
 * display_blanking_on() or display_blanking_off() call on any layer of the controller.
 *
 * @{
 */

/**
 * @brief Layer pixel formats: the values of the layers' RGBMODE field.
 *
 * Bytes per pixel and bit layouts as in DS60001851E 48.6.5 (little endian; bits of a pixel
 * are given most significant first). Pixels and lines are aligned to the pixel size, the
 * 3-byte packed formats to a byte (DS60001851E Table 48.4).
 */
enum mchp_xlcdc_g1_rgbmode {
	/** 2 bytes: bits 11:0 R4 G4 B4, bits 15:12 unused. */
	MCHP_XLCDC_G1_RGBMODE_RGB_444 = 0,
	/** 2 bytes: A4 R4 G4 B4. */
	MCHP_XLCDC_G1_RGBMODE_ARGB_4444 = 1,
	/** 2 bytes: R4 G4 B4 A4. */
	MCHP_XLCDC_G1_RGBMODE_RGBA_4444 = 2,
	/** 2 bytes: R5 G6 B5. */
	MCHP_XLCDC_G1_RGBMODE_RGB_565 = 3,
	/** 2 bytes: A1 R5 G5 B5. */
	MCHP_XLCDC_G1_RGBMODE_ARGB_1555 = 4,
	/** 4 bytes: bits 17:0 R6 G6 B6, bits 31:18 unused. */
	MCHP_XLCDC_G1_RGBMODE_RGB_666 = 5,
	/** 3 bytes: R6 G6 B6, packed. */
	MCHP_XLCDC_G1_RGBMODE_RGB_666_PACKED = 6,
	/** 4 bytes: bits 18:0 A1 R6 G6 B6, bits 31:19 unused. */
	MCHP_XLCDC_G1_RGBMODE_ARGB_1666 = 7,
	/** 3 bytes: A1 R6 G6 B6, packed. */
	MCHP_XLCDC_G1_RGBMODE_ARGB_1666_PACKED = 8,
	/** 4 bytes: bits 23:0 R8 G8 B8, bits 31:24 unused (Zephyr's XRGB 8888). */
	MCHP_XLCDC_G1_RGBMODE_RGB_888 = 9,
	/** 3 bytes: R8 G8 B8, packed (Zephyr's RGB 888). */
	MCHP_XLCDC_G1_RGBMODE_RGB_888_PACKED = 10,
	/** 4 bytes: bits 24:0 A1 R8 G8 B8, bits 31:25 unused. */
	MCHP_XLCDC_G1_RGBMODE_ARGB_1888 = 11,
	/** 4 bytes: A8 R8 G8 B8. */
	MCHP_XLCDC_G1_RGBMODE_ARGB_8888 = 12,
	/** 4 bytes: R8 G8 B8 A8. */
	MCHP_XLCDC_G1_RGBMODE_RGBA_8888 = 13,
};

/**
 * @name Window, blending and scanout
 * @{
 */

/**
 * @brief Move an overlay.
 *
 * The position is that of the window's top-left pixel on the panel. The caller keeps the
 * window inside the panel (position plus window size at most the panel size,
 * DS60001851E LCDC_OVR1CFG3); the driver checks each value on its own.
 *
 * @sleep
 *
 * @param dev OVR1, HEO or OVR2 layer device.
 * @param x Left edge in pixels, below the panel width.
 * @param y Top edge in pixels, below the panel height.
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is the base layer.
 * @retval -EINVAL @p x or @p y is outside the panel.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_set_position(const struct device *dev, uint16_t x, uint16_t y);

/**
 * @brief Resize an overlay window.
 *
 * An overlay scanning its own framebuffer shows the first @p w x @p h pixels of it, so the
 * window must fit in that buffer. On HEO showing a scaled or YCbCr surface the image is
 * scaled into the new window, as mchp_xlcdc_g1_heo_set_window() does.
 *
 * @sleep
 *
 * @param dev OVR1, HEO or OVR2 layer device.
 * @param w Window width in pixels, 1 to the panel width (at most 2048).
 * @param h Window height in pixels, 1 to the panel height (at most 2048).
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is the base layer.
 * @retval -EINVAL A size of 0 or beyond the panel, a window larger than the layer's own
 *         framebuffer it scans, or (HEO) a downscale of 16 or more.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_set_window_size(const struct device *dev, uint16_t w, uint16_t h);

/**
 * @brief Set the global alpha of an overlay.
 *
 * The overlay blends with weight @p alpha times its per-pixel alpha (A0 x source alpha;
 * A0 alone with mchp_xlcdc_g1_set_premultiplied()). Kept across enable and blanking.
 * Initially the layer's @c global-alpha property.
 *
 * @sleep
 *
 * @param dev OVR1, HEO or OVR2 layer device.
 * @param alpha 0 transparent to 255 opaque.
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is the base layer.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_set_alpha(const struct device *dev, uint8_t alpha);

/**
 * @brief Select premultiplied-alpha blending for an overlay.
 *
 * With @p on the overlay's color is taken as already multiplied by its per-pixel alpha, so
 * the source weight is A0 instead of A0 x source alpha. Kept across enable, alpha and
 * blanking changes. Off at init.
 *
 * @sleep
 *
 * @param dev OVR1, HEO or OVR2 layer device.
 * @param on true for premultiplied color, false for straight alpha.
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is the base layer.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_set_premultiplied(const struct device *dev, bool on);

/**
 * @brief Put HEO above or below OVR1 (LCDC_HEOCFG12.VIDPRI).
 *
 * Kept across enable, alpha and blanking changes. Initially the layer's
 * @c heo-video-priority property.
 *
 * @sleep
 *
 * @param dev HEO layer device.
 * @param above true: HEO above OVR1; false: HEO below OVR1 (both above the base layer).
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is not the HEO layer.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_heo_set_above(const struct device *dev, bool above);

/**
 * @brief Read whether HEO is above OVR1, as last set.
 *
 * The value set last, which the hardware takes at the next start of frame.
 *
 * @isr_ok
 *
 * @param dev HEO layer device.
 *
 * @retval 1 HEO is above OVR1.
 * @retval 0 HEO is below OVR1.
 * @retval -ENOTSUP @p dev is not the HEO layer.
 */
int mchp_xlcdc_g1_heo_get_above(const struct device *dev);

/**
 * @brief Start or stop a layer's DMA, keeping the backlight.
 *
 * Shows or hides a layer without display_blanking_on() / display_blanking_off(), which on the
 * base layer also switch the backlight. Unlike blanking it does not end the boot-screen hold
 * (see the group description). The layer scans its scanout override if one is set, otherwise
 * its own framebuffer.
 *
 * @sleep
 *
 * @param dev Layer device.
 * @param enable true to fetch and show the layer, false to stop it.
 *
 * @retval 0 Committed.
 * @retval -EINVAL @p enable with no buffer to scan.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_enable(const struct device *dev, bool enable);

/**
 * @brief Scan a layer out of an arbitrary buffer region (scanout override).
 *
 * Points the layer's DMA at @p addr with a line stride, so the layer shows a window of a
 * larger buffer. For a buffer @c buf_w pixels wide, a layer window @c win_w pixels wide and
 * a pixel size of @c ps bytes, the window at (x, y) is @c addr = buf + (y * buf_w + x) * ps
 * and @p xstride = (buf_w - win_w) * ps. Changing @p addr each frame scrolls or pans the
 * layer without copying pixels.
 *
 * The override stays across mchp_xlcdc_g1_enable() and blanking until a call that sets
 * another buffer (this one, mchp_xlcdc_g1_set_scanout_fmt(), mchp_xlcdc_g1_swap_buffers(),
 * the HEO display and crop calls). The caller owns the buffer and its cache maintenance
 * (flush before the call). Part of an open mchp_xlcdc_g1_commit_begin() transaction.
 *
 * @sleep
 *
 * @param dev Layer device.
 * @param addr First pixel to scan out, aligned to the pixel size; NULL to return to the
 *        layer's own framebuffer in its devicetree format, with the devicetree window
 *        if the current one no longer fits (@p xstride ignored).
 * @param xstride Bytes from the end of one line to the start of the next, a multiple of the
 *        pixel size; negative values go back.
 *
 * @retval 0 Committed.
 * @retval -EINVAL @p addr or @p xstride not aligned to the pixel size.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_set_scanout(const struct device *dev, const void *addr, int32_t xstride);

/**
 * @brief Give a layer a framebuffer owned by the caller.
 *
 * For a layer with the @c zephyr,no-alloc-framebuffer property: @p buf becomes the layer's own
 * framebuffer, used by display_get_framebuffer(), partial display_write() and
 * mchp_xlcdc_g1_set_scanout(dev, NULL, 0). It must hold the layer's devicetree window in its
 * devicetree format (width x height x pixel size bytes) and stay valid while the layer may
 * scan it; the caller owns its cache maintenance except for what display_write() writes,
 * which the driver flushes. Unless a scanout override is set, the layer scans it at once.
 * Part of an open mchp_xlcdc_g1_commit_begin() transaction.
 *
 * Both @p buf and @p back NULL give the framebuffers back, after which the caller may free
 * them: allowed while the layer is stopped or scans another buffer, once that change has
 * been taken (it waits for that, up to two frames), and not inside a transaction that still
 * holds it. Attach a framebuffer again before the layer scans its own.
 *
 * @sleep
 *
 * @param dev Layer device.
 * @param buf Framebuffer, aligned to the pixel size; NULL with @p back NULL to give back.
 * @param back Second framebuffer, aligned as @p buf, with
 *        @kconfig{CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER}; ignored without it.
 *
 * @retval 0 Attached (and committed when the layer scans it) or given back.
 * @retval -EBUSY The driver allocated the layer's framebuffer; or, giving back, the layer
 *         still scans it, the change that stops it is uncommitted in this thread's
 *         transaction, or that change was not taken within two frames.
 * @retval -EINVAL @p buf NULL with @p back set, a misaligned buffer, or no @p back with
 *         double buffering.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_set_framebuffer(const struct device *dev, void *buf, void *back);

/**
 * @brief Scan a layer out of a buffer in another pixel format.
 *
 * As mchp_xlcdc_g1_set_scanout(), with the buffer's format set in the same commit, so one
 * layer can show buffers of different formats: a base layer that is RGB565 for one screen
 * and 24-bit for another, an overlay that drops its alpha channel while it shows opaque
 * content. The packed formats accept any byte address and stride (the controller's DMA
 * alignment; whatever renders the buffer may need more). @p addr NULL returns to the layer's
 * own framebuffer in its devicetree format, as mchp_xlcdc_g1_set_scanout(dev, NULL, 0) does.
 *
 * @sleep
 *
 * @param dev Layer device; a format other than the current one on the base and OVR1 layers
 *        only (HEO changes format with mchp_xlcdc_g1_heo_display_rgb()).
 * @param addr First pixel to scan out, aligned to the size of a @p rgbmode pixel; NULL for
 *        the layer's own framebuffer (@p xstride and @p rgbmode ignored).
 * @param xstride Bytes from the end of one line to the start of the next, a multiple of the
 *        pixel size.
 * @param rgbmode Format of the buffer.
 *
 * @retval 0 Committed.
 * @retval -EINVAL @p rgbmode is not a format, or @p addr or @p xstride is misaligned.
 * @retval -ENOTSUP A format change on HEO or OVR2.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_set_scanout_fmt(const struct device *dev, const void *addr, int32_t xstride,
				  enum mchp_xlcdc_g1_rgbmode rgbmode);

/**
 * @brief Get a layer's current pixel format.
 *
 * In thread context it waits while another thread's transaction holds the commit lock.
 *
 * @isr_ok
 *
 * @param dev Layer device.
 *
 * @return The current enum mchp_xlcdc_g1_rgbmode value.
 * @retval -ENOTSUP The HEO layer shows a YCbCr surface, which has no RGB format.
 */
int mchp_xlcdc_g1_get_format(const struct device *dev);

/**
 * @brief Show the back framebuffer and make the shown one the back one.
 *
 * Flushes the new front buffer from the data cache, points the layer at it and commits.
 * Returns once the controller scans the new front buffer, so the old one can be drawn into;
 * inside a transaction that is after mchp_xlcdc_g1_commit_end() instead. A VSYNC callback
 * runs in the ISR: signal a thread from it to swap.
 *
 * @kconfig_dep{CONFIG_DISPLAY_MCHP_XLCDC_G1_DOUBLE_BUFFER}
 *
 * @sleep
 *
 * @param dev Layer device.
 *
 * @retval 0 Swapped; outside a transaction, the new front buffer is being scanned.
 * @retval -ENOTSUP No double buffering, no framebuffers attached, or HEO shows a YCbCr
 *         surface.
 * @retval -EINVAL The current window is larger than the framebuffers.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 * @retval -EAGAIN The swap was not taken within two frames.
 */
int mchp_xlcdc_g1_swap_buffers(const struct device *dev);

/**
 * @brief Set the base layer's discard area.
 *
 * When an opaque overlay covers part of the base layer, the controller still fetches the
 * hidden base pixels by default. The discard area makes the base layer's DMA skip a rectangle
 * in panel coordinates, saving that read bandwidth (a full-screen WVGA RGB565 base layer at
 * 60 Hz reads about 46 MB/s).
 *
 * @warning The rectangle must only cover base pixels hidden by a fully opaque region of a
 * layer above. Whenever that layer moves, resizes, changes format or alpha, the caller must
 * recompute or disable the rectangle; otherwise the base layer shows its default color where
 * content should be. The driver provides the mechanism only.
 *
 * @sleep
 *
 * @param dev Base layer device.
 * @param x Left edge in panel pixels.
 * @param y Top edge in panel pixels.
 * @param w Width in pixels, at least 1.
 * @param h Height in pixels, at least 1.
 * @param enable true to skip the rectangle, false to fetch the whole frame (@p x, @p y,
 *        @p w and @p h ignored).
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is not the base layer.
 * @retval -EINVAL With @p enable, an empty rectangle or one not inside the panel.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_set_discard_area(const struct device *dev, uint16_t x, uint16_t y, uint16_t w,
				   uint16_t h, bool enable);

/** @} */

/**
 * @name Batched commit
 * @{
 */

/**
 * @brief Begin a batched commit on a layer's controller.
 *
 * Between mchp_xlcdc_g1_commit_begin() and mchp_xlcdc_g1_commit_end(), every commit made by
 * the calling thread through any layer of the same controller is collected instead of
 * written; mchp_xlcdc_g1_commit_end() writes them as one LCDC_ATTRE update. All the changes
 * are then taken at the same start of frame, which makes a multi-layer update atomic for
 * scanout, and the controller synchronizes once instead of once per setter.
 *
 * The transaction holds the controller's commit lock, so other threads' setters wait until
 * it ends. Each setter inside it still waits, holding the lock, until its layer's previous
 * update has been taken (up to two frames). Keep transactions short and always end them.
 *
 * @sleep
 *
 * @param dev Any layer device of the controller.
 *
 * @retval 0 Transaction open.
 * @retval -EALREADY This thread already has one open.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int mchp_xlcdc_g1_commit_begin(const struct device *dev);

/**
 * @brief End a batched commit and write it.
 *
 * Writes one LCDC_ATTRE update for every layer staged since mchp_xlcdc_g1_commit_begin(),
 * waits for it to synchronize (at most 1 ms) and releases the commit lock. The hardware takes
 * the update at the next start of frame; this call does not wait for that. Nothing is
 * written when nothing was staged.
 *
 * @sleep
 *
 * @param dev Any layer device of the controller.
 *
 * @retval 0 Written, or nothing staged.
 * @retval -EPERM The calling thread has no transaction open.
 * @retval -ETIMEDOUT The write did not synchronize.
 */
int mchp_xlcdc_g1_commit_end(const struct device *dev);

/** @} */

/**
 * @name Health and timing
 * @{
 */

/**
 * @brief Controller-wide error and activity counters.
 *
 * Scanout is hard real-time: starving the controller's output FIFO gives visible artifacts,
 * not a slow frame, so @ref mchp_xlcdc_g1_error_counters::fifo_underflow is the main health
 * signal and should stay 0. A rising count means the memory system does not keep up with the
 * pixel clock; reduce the fetch bandwidth (fewer or narrower layers, a smaller format, a
 * discard area) rather than render faster.
 *
 * The per-layer counters tell a layer's DMA falling behind (@c *_overflow) from a failed bus
 * transfer (@c *_dma_error, typically a bad framebuffer address). The interrupt counters
 * stay 0 without an interrupt in the controller's devicetree node.
 *
 * @c attre_writes shows whether batching works: it should advance once per committed frame,
 * not once per setter. Every counter counts events and wraps at UINT32_MAX.
 */
struct mchp_xlcdc_g1_error_counters {
	/** Output FIFO underflows (LCDC_LCDISR.FIFOERR). */
	uint32_t fifo_underflow;
	/** Base layer FIFO overflows (LCDC_BASEISR.OVF). */
	uint32_t base_overflow;
	/** Base layer DMA transfer errors (LCDC_BASEISR.ERROR). */
	uint32_t base_dma_error;
	/** OVR1 FIFO overflows (LCDC_OVR1ISR.OVF). */
	uint32_t ovr1_overflow;
	/** OVR1 DMA transfer errors (LCDC_OVR1ISR.ERROR). */
	uint32_t ovr1_dma_error;
	/** HEO FIFO overflows, any channel (LCDC_HEOISR.OVF, CBOVF, CROVF). */
	uint32_t heo_overflow;
	/** HEO DMA transfer errors, any channel (LCDC_HEOISR.ERROR, CBERROR, CRERROR). */
	uint32_t heo_dma_error;
	/** OVR2 FIFO overflows (LCDC_OVR2ISR.OVF; SAM9X7 only, else 0). */
	uint32_t ovr2_overflow;
	/** OVR2 DMA transfer errors (LCDC_OVR2ISR.ERROR; SAM9X7 only, else 0). */
	uint32_t ovr2_dma_error;
	/** LCDC_ATTRE writes made. */
	uint32_t attre_writes;
	/** LCDC_ATTRE writes that did not synchronize within 1 ms. */
	uint32_t sip_timeouts;
};

/**
 * @brief Read the controller's error counters.
 *
 * The counters are controller-wide: every layer device of the controller reads the same.
 *
 * @isr_ok
 *
 * @param dev Any layer device of the controller.
 * @param[out] out Snapshot of the counters.
 *
 * @retval 0 Read.
 * @retval -EINVAL @p out is NULL.
 */
int mchp_xlcdc_g1_get_error_counters(const struct device *dev,
				     struct mchp_xlcdc_g1_error_counters *out);

/**
 * @brief Zero the controller's error counters.
 *
 * @isr_ok
 *
 * @param dev Any layer device of the controller.
 *
 * @retval 0 Zeroed.
 */
int mchp_xlcdc_g1_reset_error_counters(const struct device *dev);

/**
 * @brief Sleep until scanout reaches an active row (LCDC row interrupt).
 *
 * The thread sleeps on the row interrupt instead of polling. One waiter at a time per
 * controller.
 *
 * @sleep
 *
 * @param dev Any layer device of the controller.
 * @param row Active row, 0 (top) to the panel height - 1.
 * @param timeout How long to wait, or K_NO_WAIT / K_FOREVER.
 *
 * @retval 0 The row was reached.
 * @retval -EINVAL @p row is not inside the panel.
 * @retval -ENOTSUP The controller's devicetree node has no interrupt.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -EBUSY Another thread is waiting for a row.
 * @retval -ETIMEDOUT Writing the row (LCDC_LCDCFG7) did not synchronize.
 * @retval -EAGAIN @p timeout expired.
 */
int mchp_xlcdc_g1_wait_row(const struct device *dev, uint16_t row, k_timeout_t timeout);

/**
 * @brief Sleep until the row interrupt fires for a raw LCDC_LCDCFG7.ROW value.
 *
 * ROW counts the shown lines from the bottom: the panel height - 1 is the first line shown.
 * The data sheet does not define values of the height and above.
 *
 * @sleep
 *
 * @param dev Any layer device of the controller.
 * @param field LCDC_LCDCFG7.ROW value, 0 to 2047.
 * @param timeout How long to wait, or K_NO_WAIT / K_FOREVER.
 *
 * @retval 0 The interrupt fired.
 * @retval -EINVAL @p field exceeds the 11-bit field.
 * @retval -ENOTSUP The controller's devicetree node has no interrupt.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -EBUSY Another thread is waiting for a row.
 * @retval -ETIMEDOUT Writing the row (LCDC_LCDCFG7) did not synchronize.
 * @retval -EAGAIN @p timeout expired.
 */
int mchp_xlcdc_g1_wait_row_field(const struct device *dev, uint16_t field, k_timeout_t timeout);

/** @} */

/**
 * @name High-end overlay (HEO): scaler and YCbCr
 * @{
 */

/** @brief HEO scaler interpolation, with the controller's predefined coefficients. */
enum mchp_xlcdc_g1_heo_filter {
	/** 2-tap bilinear. */
	MCHP_XLCDC_G1_HEO_FILTER_BILINEAR = 0,
	/** 4-tap bicubic. */
	MCHP_XLCDC_G1_HEO_FILTER_BICUBIC = 1,
};

/**
 * @brief An RGB image for HEO, scaled to its window.
 *
 * The scaler interpolates when the image and window sizes differ, upscaling or downscaling
 * by less than 16 in each direction.
 */
struct mchp_xlcdc_g1_heo_rgb_surface {
	/**
	 * First pixel of the image, aligned to the pixel size; flushed from the data cache by
	 * mchp_xlcdc_g1_heo_display_rgb(). Must stay valid while HEO shows it.
	 */
	void *buf;
	/** Format of the image. */
	enum mchp_xlcdc_g1_rgbmode pixel_format;
	/** Scaler interpolation. */
	enum mchp_xlcdc_g1_heo_filter filter;
	/** Image width in pixels, 1 to 2048. */
	uint16_t img_w;
	/** Image height in pixels, 1 to 2048. */
	uint16_t img_h;
	/** Window (scaler output) width in pixels, 1 to the panel width. */
	uint16_t win_w;
	/** Window (scaler output) height in pixels, 1 to the panel height. */
	uint16_t win_h;
	/**
	 * Bytes from the end of one image row to the start of the next, a multiple of the
	 * pixel size (0: rows contiguous). The image may be a part of a larger one.
	 */
	int32_t xstride;
};

/**
 * @brief Show an RGB image on HEO, scaled to the window.
 *
 * Sets HEO's format, image, window size and scaler, flushes the image rows from the data
 * cache, starts the DMA and commits. The window position is set apart with
 * mchp_xlcdc_g1_set_position().
 *
 * @sleep
 *
 * @param dev HEO layer device.
 * @param s The image; not NULL.
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is not the HEO layer.
 * @retval -EINVAL @p s or its buffer NULL, a bad format or filter, a size out of range,
 *         a downscale of 16 or more, or a misaligned buffer or stride.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_heo_display_rgb(const struct device *dev,
				  const struct mchp_xlcdc_g1_heo_rgb_surface *s);

/**
 * @brief Move and rescale the HEO window, keeping its image.
 *
 * Writes the position, the window size and the scale factors for the image last shown;
 * format, filter and address stay. Cheap enough to call every frame to animate a zoom.
 *
 * @sleep
 *
 * @param dev HEO layer device.
 * @param x Left edge in panel pixels, below the panel width.
 * @param y Top edge in panel pixels, below the panel height.
 * @param win_w Window (scaler output) width in pixels, 1 to the panel width.
 * @param win_h Window (scaler output) height in pixels, 1 to the panel height.
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is not the HEO layer.
 * @retval -EINVAL A position or size out of range, or a downscale of 16 or more.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_heo_set_window(const struct device *dev, uint16_t x, uint16_t y, uint16_t win_w,
				 uint16_t win_h);

/**
 * @brief Show another part of HEO's image and fit it to the window.
 *
 * A crop that pans and zooms, per frame: the part keeps the format of the image last shown
 * (RGB, or packed YCbCr). The caller flushes the part from the data cache.
 *
 * @sleep
 *
 * @param dev HEO layer device.
 * @param buf First pixel of the part, aligned to the pixel size (4 bytes for YCbCr).
 * @param img_w Width of the part in pixels, 1 to 2048.
 * @param img_h Height of the part in pixels, 1 to 2048.
 * @param xstride Bytes from the end of one row of the part to the start of the next,
 *        aligned as @p buf.
 * @param x Window left edge in panel pixels, below the panel width.
 * @param y Window top edge in panel pixels, below the panel height.
 * @param win_w Window width in pixels, 1 to the panel width.
 * @param win_h Window height in pixels, 1 to the panel height.
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is not the HEO layer, or HEO shows a semi-planar or planar YCbCr
 *         image.
 * @retval -EINVAL @p buf NULL, a position or size out of range, a downscale of 16 or more,
 *         or a misaligned @p buf or @p xstride.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_heo_set_crop(const struct device *dev, const void *buf, uint16_t img_w,
			       uint16_t img_h, int32_t xstride, uint16_t x, uint16_t y,
			       uint16_t win_w, uint16_t win_h);

/**
 * @brief HEO YCbCr input modes: the values of the YCCMODE field.
 *
 * Byte orders from the lowest address (DS60001851E 48.6.6). Packed modes are 32-bit
 * aligned; semi-planar and planar Y and chroma planes byte aligned, the semi-planar
 * interleaved chroma plane 16-bit aligned (DS60001851E Table 48.5).
 */
enum mchp_xlcdc_g1_heo_ycc_mode {
	/** 4:4:4 packed, 4 bytes a pixel: Cr Cb Y A. */
	MCHP_XLCDC_G1_HEO_YCC_AYCBCR_444 = 0,
	/** 4:2:2 packed, 4 bytes per 2 pixels: Y0 Cb Y1 Cr. */
	MCHP_XLCDC_G1_HEO_YCC_YUYV_422 = 1,
	/** 4:2:2 packed, 4 bytes per 2 pixels: Cb Y0 Cr Y1. */
	MCHP_XLCDC_G1_HEO_YCC_UYVY_422 = 2,
	/** 4:2:2 packed, 4 bytes per 2 pixels: Y0 Cr Y1 Cb. */
	MCHP_XLCDC_G1_HEO_YCC_YVYU_422 = 3,
	/** 4:2:2 packed (mode 3), 4 bytes per 2 pixels: Cr Y0 Cb Y1. */
	MCHP_XLCDC_G1_HEO_YCC_422_M3 = 4,
	/** 4:2:2 semi-planar: a Y plane and a half-width chroma plane of Cr Cb pairs. */
	MCHP_XLCDC_G1_HEO_YCC_422_SP = 5,
	/** 4:2:2 planar: a Y plane and half-width Cb and Cr planes. */
	MCHP_XLCDC_G1_HEO_YCC_422_PL = 6,
	/** 4:2:0 semi-planar: a Y plane and a half-size chroma plane of Cr Cb pairs. */
	MCHP_XLCDC_G1_HEO_YCC_420_SP = 7,
	/** 4:2:0 planar: a Y plane and half-size Cb and Cr planes. */
	MCHP_XLCDC_G1_HEO_YCC_420_PL = 8,
};

/**
 * @brief A YCbCr image for HEO (packed, semi-planar or planar), scaled to its window.
 *
 * Every plane's rows are contiguous (no stride). The planes are flushed from the data cache
 * by mchp_xlcdc_g1_heo_display_yuv() and must stay valid while HEO shows them.
 */
struct mchp_xlcdc_g1_heo_yuv_surface {
	/** Input mode. */
	enum mchp_xlcdc_g1_heo_ycc_mode mode;
	/** Packed image, or the Y plane. */
	void *buf;
	/** Semi-planar interleaved chroma plane or planar Cb plane; ignored for packed modes. */
	void *cb_buf;
	/** Planar Cr plane; ignored for packed and semi-planar modes. */
	void *cr_buf;
	/** Image width in pixels, 1 to 2048. */
	uint16_t img_w;
	/** Image height in pixels, 1 to 2048. */
	uint16_t img_h;
	/** Window (scaler output) width in pixels, 1 to the panel width. */
	uint16_t win_w;
	/** Window (scaler output) height in pixels, 1 to the panel height. */
	uint16_t win_h;
};

/**
 * @brief Show a YCbCr image on HEO, converted to RGB and scaled to the window.
 *
 * Converts BT.709 limited-range YCbCr (Y 16-235, Cb and Cr 16-240) to RGB, scales with the
 * bilinear filter, sets the plane addresses, flushes the planes from the data cache, starts
 * the DMA and commits. The window position is set apart with mchp_xlcdc_g1_set_position().
 *
 * @sleep
 *
 * @param dev HEO layer device.
 * @param s The image; not NULL.
 *
 * @retval 0 Committed.
 * @retval -ENOTSUP @p dev is not the HEO layer.
 * @retval -EINVAL @p s or a plane the mode needs NULL, a bad mode, a size out of range,
 *         a downscale of 16 or more, or a misaligned plane.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT The commit did not synchronize.
 */
int mchp_xlcdc_g1_heo_display_yuv(const struct device *dev,
				  const struct mchp_xlcdc_g1_heo_yuv_surface *s);

/** @} */

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_DISPLAY_MCHP_XLCDC_G1_H_ */
