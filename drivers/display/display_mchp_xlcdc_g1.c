/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Microchip SAM LCD controller parent driver. Initializes clocks,
 * PLL, display timing, and output sequencing. Individual display
 * layers are managed by the companion layer driver.
 */

#define DT_DRV_COMPAT microchip_xlcdc_g1_display

#include <string.h>

#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/cache.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "display_mchp_xlcdc_g1.h"

LOG_MODULE_REGISTER(display_mchp_xlcdc_g1, CONFIG_DISPLAY_LOG_LEVEL);

/* SIP (synchronization in progress) timeout in microseconds */
#define XLCDC_SIP_TIMEOUT_US    1000U
/*
 * Controller status bits without a guard time (clock, sync, PWM) and attribute
 * updates of the boot path. DISPSTS waits out the guard time instead.
 */
#define XLCDC_STATUS_TIMEOUT_US 100000U

/* ========================================================================= */
/*                       Shared helpers (exported)                           */
/* ========================================================================= */

uint8_t xlcdc_bpp(uint8_t rgbmode)
{
	return (uint8_t)XLCDC_RGBMODE_BPP(rgbmode);
}

uint8_t xlcdc_align(uint8_t rgbmode)
{
	uint8_t align;

	switch (rgbmode) {
	case MCHP_XLCDC_G1_RGBMODE_RGB_666_PACKED:
	case MCHP_XLCDC_G1_RGBMODE_ARGB_1666_PACKED:
	case MCHP_XLCDC_G1_RGBMODE_RGB_888_PACKED:
		/* Packed: byte aligned (DS60001851E Table 48.4). */
		align = 1U;
		break;
	default:
		align = xlcdc_bpp(rgbmode);
		break;
	}

	return align;
}

/*
 * Wait until (*reg & mask) == want, at most @p us microseconds. Busy-waits, so
 * it also works where the caller cannot sleep.
 */
static int xlcdc_poll(volatile const uint32_t *reg, uint32_t mask, uint32_t want, uint32_t us,
		      const char *what)
{
	if (!WAIT_FOR((*reg & mask) == want, us, k_busy_wait(1))) {
		LOG_ERR("%s: timeout after %u us", what, us);

		return -ETIMEDOUT;
	}

	return 0;
}

static void xlcdc_count_sip_timeout(const struct device *dev)
{
	struct xlcdc_parent_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->errors.sip_timeouts++;
	k_spin_unlock(&data->lock, key);
}

/* LCDC_LCDSR.SIPSTS clear: the timing engine registers may be written. */
static int xlcdc_wait_sipsts(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;

	if (!WAIT_FOR((cfg->regs->LCDC_LCDSR & LCDC_LCDSR_SIPSTS_Msk) == 0U, XLCDC_SIP_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_WRN("SIP status timeout");
		xlcdc_count_sip_timeout(dev);

		return -ETIMEDOUT;
	}

	return 0;
}

static int xlcdc_wait_attrs_sip(lcdc_registers_t *regs)
{
	if (!WAIT_FOR((regs->LCDC_ATTRS & LCDC_ATTRS_SIP_Msk) == 0U, XLCDC_SIP_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_WRN("ATTRS SIP timeout");

		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * DISPSTS follows DISPEN/DISPDIS after the guard time (DS60001851E
 * LCDC_LCDCFG5.GUARDTIME: frames inserted before LCDC_DISP is enabled and after
 * it is disabled); allow two frames more.
 */
static uint32_t xlcdc_disp_timeout_us(const struct xlcdc_parent_config *cfg, uint32_t guard)
{
	return (guard + 2U) * cfg->frame_us;
}

uint32_t xlcdc_layer_attre_mask(enum xlcdc_layer_type type)
{
	uint32_t mask;

	switch (type) {
	case XLCDC_LAYER_BASE:
		mask = LCDC_ATTRE_BASE_Msk;
		break;
	case XLCDC_LAYER_OVR1:
		mask = LCDC_ATTRE_OVR1_Msk;
		break;
	case XLCDC_LAYER_HEO:
		mask = LCDC_ATTRE_HEO_Msk;
		break;
#if XLCDC_HAS_OVR2
	case XLCDC_LAYER_OVR2:
		mask = LCDC_ATTRE_OVR2_Msk;
		break;
#endif
	default:
		mask = 0U;
		break;
	}

	return mask;
}

/* Boot screen copies, once no layer reads them. */
static void xlcdc_boot_free_copies(struct xlcdc_parent_data *data)
{
	for (size_t i = 0U; i < ARRAY_SIZE(data->boot_copy); i++) {
		k_free(data->boot_copy[i]);
		data->boot_copy[i] = NULL;
	}
}

/*
 * Emit one LCDC_ATTRE write and wait for its clock-domain synchronization
 * (SIP); the update itself latches at the next start of frame.
 * Caller must hold attre_lock.
 */
static int xlcdc_attre_write(const struct device *parent, uint32_t attre_mask)
{
	const struct xlcdc_parent_config *cfg = parent->config;
	struct xlcdc_parent_data *data = parent->data;
	lcdc_registers_t *regs = cfg->regs;
	k_spinlock_key_t key;
	int ret;

	if (IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER)) {
		if (data->boot_release) {
			volatile uint32_t *en[] = {
				&regs->LCDC_BASEEN,
				&regs->LCDC_OVR1EN,
				&regs->LCDC_HEOEN,
#if XLCDC_HAS_OVR2
				&regs->LCDC_OVR2EN,
#endif
			};

			for (size_t i = 0U; i < ARRAY_SIZE(en); i++) {
				if ((data->boot_orphans & BIT(i)) != 0U) {
					*en[i] = 0U;
				}
			}
			attre_mask |= data->boot_held;
			data->boot_held = 0U;
			data->boot_orphans = 0U;
			data->boot_release = false;
			data->boot_free = true;
		}
		attre_mask &= ~data->boot_held;
		if (attre_mask == 0U) {
			return 0;
		}
	}

	regs->LCDC_ATTRE = attre_mask;
	ret = xlcdc_wait_attrs_sip(regs);

	key = k_spin_lock(&data->lock);
	data->errors.attre_writes++;
	if (ret != 0) {
		data->errors.sip_timeouts++;
	}
	k_spin_unlock(&data->lock, key);

	if (IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER) && data->boot_free) {
		/* ATTRS clears at the start of frame that latches the update. */
		if (xlcdc_poll(&regs->LCDC_ATTRS, attre_mask, 0U, XLCDC_STATUS_TIMEOUT_US,
			       "boot screen release") == 0) {
			xlcdc_boot_free_copies(data);
		}
		data->boot_free = false;
	}

	return ret;
}

int xlcdc_parent_commit_attrs(const struct device *parent, uint32_t attre_mask)
{
	struct xlcdc_parent_data *data = parent->data;
	int ret = 0;

	/*
	 * k_mutex is recursive for the owning thread, so a setter called from
	 * inside a transaction re-locks harmlessly here.
	 */
	(void)k_mutex_lock(&data->attre_lock, K_FOREVER);

	if (data->txn_owner == k_current_get()) {
		/* Inside our own transaction: defer the write to commit_end(). */
		data->pending_attre |= attre_mask;
	} else {
		ret = xlcdc_attre_write(parent, attre_mask);
	}

	(void)k_mutex_unlock(&data->attre_lock);

	return ret;
}

void xlcdc_parent_boot_release(const struct device *parent)
{
	struct xlcdc_parent_data *data = parent->data;

	if (!IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER)) {
		return;
	}

	(void)k_mutex_lock(&data->attre_lock, K_FOREVER);
	data->boot_release = data->boot_held != 0U;
	(void)k_mutex_unlock(&data->attre_lock);
}

/* Sleep between LCDC_ATTRS polls, us */
#define XLCDC_ATTRS_POLL_US 100U

/*
 * Wait, sleeping, until (LCDC_ATTRS & mask) == 0. A pending update clears at
 * the start of the frame that latches it, so two frames bound the wait.
 */
int xlcdc_parent_wait_latch(const struct device *parent, uint32_t attre_mask)
{
	const struct xlcdc_parent_config *cfg = parent->config;

	if (!WAIT_FOR((cfg->regs->LCDC_ATTRS & attre_mask) == 0U, 2U * cfg->frame_us,
		      k_usleep(XLCDC_ATTRS_POLL_US))) {
		LOG_WRN("Layer update not latched after two frames (ATTRS 0x%08x)",
			cfg->regs->LCDC_ATTRS);

		return -EAGAIN;
	}

	return 0;
}

bool xlcdc_parent_staged(const struct device *parent, uint32_t attre_mask)
{
	struct xlcdc_parent_data *data = parent->data;

	/* Only the owner reads its own transaction's mask; it holds the lock. */
	return (data->txn_owner == k_current_get()) && ((data->pending_attre & attre_mask) != 0U);
}

int xlcdc_parent_lock(const struct device *parent, uint32_t attre_mask)
{
	const struct xlcdc_parent_config *cfg = parent->config;
	struct xlcdc_parent_data *data = parent->data;

	/* The lock is a mutex and the wait sleeps. */
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	/*
	 * DS60001851E 48.6.3.3: the layer's LCDC_ATTRS bit clear before its
	 * registers change. In this thread's own transaction the lock is held
	 * already: wait holding it, as the transaction holds off other threads.
	 */
	if (data->txn_owner == k_current_get()) {
		(void)k_mutex_lock(&data->attre_lock, K_FOREVER);
		(void)xlcdc_parent_wait_latch(parent, attre_mask);

		return 0;
	}

	/*
	 * Otherwise wait without the lock, so setters of other layers go on,
	 * and check again once it is held: another thread may have committed
	 * the same layer in between. After a timeout, go on regardless: the
	 * setter's own commit then reports a controller that does not latch.
	 */
	for (;;) {
		int ret = xlcdc_parent_wait_latch(parent, attre_mask);

		(void)k_mutex_lock(&data->attre_lock, K_FOREVER);
		if ((ret != 0) || ((cfg->regs->LCDC_ATTRS & attre_mask) == 0U)) {
			return 0;
		}
		(void)k_mutex_unlock(&data->attre_lock);
	}
}

void xlcdc_parent_unlock(const struct device *parent)
{
	struct xlcdc_parent_data *data = parent->data;

	(void)k_mutex_unlock(&data->attre_lock);
}

int xlcdc_parent_commit_begin(const struct device *parent)
{
	struct xlcdc_parent_data *data = parent->data;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	/* Held for the whole transaction; released by commit_end(). */
	(void)k_mutex_lock(&data->attre_lock, K_FOREVER);

	if (data->txn_owner != NULL) {
		/*
		 * Only reachable as a nested begin by the owning thread: another
		 * thread would have blocked on the lock above. Undo our extra
		 * lock so the outer transaction stays intact.
		 */
		(void)k_mutex_unlock(&data->attre_lock);

		return -EALREADY;
	}

	data->txn_owner = k_current_get();
	data->pending_attre = 0U;

	return 0;
}

int xlcdc_parent_commit_end(const struct device *parent)
{
	struct xlcdc_parent_data *data = parent->data;
	uint32_t mask;
	int ret = 0;

	/*
	 * Checked without the lock on purpose: if another thread owns the
	 * transaction it holds attre_lock, so locking here would deadlock. A
	 * mismatch means this thread has nothing to commit and must not unlock.
	 * An ISR never owns one (commit_begin() refuses it).
	 */
	if (data->txn_owner != k_current_get()) {
		return -EPERM;
	}

	mask = data->pending_attre;
	data->pending_attre = 0U;
	data->txn_owner = NULL;

	if (mask != 0U) {
		ret = xlcdc_attre_write(parent, mask);
	}

	(void)k_mutex_unlock(&data->attre_lock);

	return ret;
}

void xlcdc_parent_get_errors(const struct device *parent, struct mchp_xlcdc_g1_error_counters *out)
{
	struct xlcdc_parent_data *data = parent->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	*out = data->errors;
	k_spin_unlock(&data->lock, key);
}

int xlcdc_parent_wait_row_field(const struct device *parent, uint16_t field, k_timeout_t timeout)
{
	const struct xlcdc_parent_config *cfg = parent->config;
	struct xlcdc_parent_data *data = parent->data;
	k_spinlock_key_t key;
	int ret;

	if (field > (LCDC_LCDCFG7_ROW_Msk >> LCDC_LCDCFG7_ROW_Pos)) {
		return -EINVAL;
	}
	/* Only the interrupt reports the row. */
	if (cfg->irq_config == NULL) {
		return -ENOTSUP;
	}
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	key = k_spin_lock(&data->lock);
	if (data->row_busy) {
		k_spin_unlock(&data->lock, key);

		return -EBUSY;
	}
	data->row_busy = true;
	k_spin_unlock(&data->lock, key);

	/*
	 * LCDISR clears on read, so a ROW flag latched while ROWIE was off can
	 * only be cleared by taking its interrupt: the first wait turns ROWIE on
	 * for good, and the ISR drops ROW events while no wait is armed. The
	 * stale one is taken here, before the new row is set.
	 */
	if (!data->row_irq_on) {
		cfg->regs->LCDC_LCDIER = LCDC_LCDIER_ROWIE_Msk;
		data->row_irq_on = true;
	}

	(void)k_mutex_lock(&data->cfg_lock, K_FOREVER);
	ret = xlcdc_wait_sipsts(parent);
	if (ret == 0) {
		cfg->regs->LCDC_LCDCFG7 = LCDC_LCDCFG7_ROW(field);
		/* Armed once the new row is in effect. */
		ret = xlcdc_wait_sipsts(parent);
	}
	(void)k_mutex_unlock(&data->cfg_lock);

	if (ret == 0) {
		k_sem_reset(&data->row_sem);
		key = k_spin_lock(&data->lock);
		data->row_armed = true;
		k_spin_unlock(&data->lock, key);

		ret = (k_sem_take(&data->row_sem, timeout) == 0) ? 0 : -EAGAIN;
	}

	key = k_spin_lock(&data->lock);
	data->row_armed = false;
	data->row_busy = false;
	k_spin_unlock(&data->lock, key);

	return ret;
}

int xlcdc_parent_wait_row(const struct device *parent, uint16_t row, k_timeout_t timeout)
{
	const struct xlcdc_parent_config *cfg = parent->config;

	if (row >= cfg->height) {
		return -EINVAL;
	}
	/* ROW counts from the bottom: ROW = height - 1 is the first line shown. */
	return xlcdc_parent_wait_row_field(parent, (uint16_t)(cfg->height - 1U - row), timeout);
}

void xlcdc_parent_reset_errors(const struct device *parent)
{
	struct xlcdc_parent_data *data = parent->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	(void)memset(&data->errors, 0, sizeof(data->errors));
	k_spin_unlock(&data->lock, key);
}

/* Write LCDEN or LCDDIS and wait for LCDSR.PWMSTS to follow. Lock held. */
static int xlcdc_pwm_switch(const struct device *parent, bool on)
{
	const struct xlcdc_parent_config *cfg = parent->config;
	lcdc_registers_t *regs = cfg->regs;
	int ret;

	ret = xlcdc_wait_sipsts(parent);
	if (ret != 0) {
		return ret;
	}
	if (on) {
		regs->LCDC_LCDEN = LCDC_LCDEN_PWMEN_Msk;
	} else {
		regs->LCDC_LCDDIS = LCDC_LCDDIS_PWMDIS_Msk;
	}
	ret = xlcdc_wait_sipsts(parent);
	if (ret != 0) {
		return ret;
	}

	return xlcdc_poll(&regs->LCDC_LCDSR, LCDC_LCDSR_PWMSTS_Msk, on ? LCDC_LCDSR_PWMSTS_Msk : 0U,
			  XLCDC_STATUS_TIMEOUT_US, on ? "backlight on" : "backlight off");
}

/* The backlight enable GPIO, if the devicetree has one. */
static int xlcdc_backlight_gpio(const struct xlcdc_parent_config *cfg, int value)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(backlight_gpios)
	if (cfg->backlight_gpio.port != NULL) {
		return gpio_pin_set_dt(&cfg->backlight_gpio, value);
	}
#else
	ARG_UNUSED(cfg);
	ARG_UNUSED(value);
#endif

	return 0;
}

int xlcdc_parent_backlight_enable(const struct device *parent)
{
	const struct xlcdc_parent_config *cfg = parent->config;
	struct xlcdc_parent_data *data = parent->data;
	int ret;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	(void)k_mutex_lock(&data->cfg_lock, K_FOREVER);
	ret = xlcdc_pwm_switch(parent, true);
	if (ret == 0) {
		ret = xlcdc_backlight_gpio(cfg, 1);
	}
	(void)k_mutex_unlock(&data->cfg_lock);

	return ret;
}

int xlcdc_parent_backlight_disable(const struct device *parent)
{
	const struct xlcdc_parent_config *cfg = parent->config;
	struct xlcdc_parent_data *data = parent->data;
	int ret;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	(void)k_mutex_lock(&data->cfg_lock, K_FOREVER);
	ret = xlcdc_backlight_gpio(cfg, 0);
	if (ret == 0) {
		ret = xlcdc_pwm_switch(parent, false);
	}
	(void)k_mutex_unlock(&data->cfg_lock);

	return ret;
}

int xlcdc_parent_set_brightness(const struct device *parent, uint8_t brightness)
{
	const struct xlcdc_parent_config *cfg = parent->config;
	struct xlcdc_parent_data *data = parent->data;
	lcdc_registers_t *regs = cfg->regs;
	int ret;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	/* LCDCFG6 is read, modified and written: one writer at a time. */
	(void)k_mutex_lock(&data->cfg_lock, K_FOREVER);
	ret = xlcdc_wait_sipsts(parent);
	if (ret == 0) {
		regs->LCDC_LCDCFG6 = (regs->LCDC_LCDCFG6 & ~LCDC_LCDCFG6_PWMCVAL_Msk) |
				     LCDC_LCDCFG6_PWMCVAL(brightness);
		ret = xlcdc_wait_sipsts(parent);
	}
	(void)k_mutex_unlock(&data->cfg_lock);

	LOG_DBG("Brightness %u: %d", brightness, ret);

	return ret;
}

/* ========================================================================= */
/*                       VSYNC interrupt support                             */
/* ========================================================================= */

/*
 * Per-layer DMA status. The layer's ISR bits are cleared by reading its own
 * status register, and doing so is also what clears the corresponding summary
 * bit in LCDC_LCDISR -- so a pending layer interrupt must be drained here or the
 * interrupt re-asserts forever.
 */
static void xlcdc_isr_drain_layer(lcdc_registers_t *regs, enum xlcdc_layer_type type,
				  uint32_t *overflow, uint32_t *dma_error)
{
	uint32_t status;
	uint32_t ovf_msk;
	uint32_t err_msk;

	/*
	 * Masks are named per layer rather than reusing the base layer's. They
	 * happen to share bit positions on this SoC, but relying on that would
	 * break silently if a variant moved one.
	 */
	switch (type) {
	case XLCDC_LAYER_BASE:
		status = regs->LCDC_BASEISR;
		ovf_msk = LCDC_BASEISR_OVF_Msk;
		err_msk = LCDC_BASEISR_ERROR_Msk;
		break;
	case XLCDC_LAYER_OVR1:
		status = regs->LCDC_OVR1ISR;
		ovf_msk = LCDC_OVR1ISR_OVF_Msk;
		err_msk = LCDC_OVR1ISR_ERROR_Msk;
		break;
	case XLCDC_LAYER_HEO:
		status = regs->LCDC_HEOISR;
		/* HEO also reports the Cb/Cr planes used in YCbCr mode. */
		ovf_msk = LCDC_HEOISR_OVF_Msk | LCDC_HEOISR_CBOVF_Msk | LCDC_HEOISR_CROVF_Msk;
		err_msk = LCDC_HEOISR_ERROR_Msk | LCDC_HEOISR_CBERROR_Msk | LCDC_HEOISR_CRERROR_Msk;
		break;
#if XLCDC_HAS_OVR2
	case XLCDC_LAYER_OVR2:
		status = regs->LCDC_OVR2ISR;
		ovf_msk = LCDC_OVR2ISR_OVF_Msk;
		err_msk = LCDC_OVR2ISR_ERROR_Msk;
		break;
#endif
	default:
		return;
	}

	/* END/CBEND/CREND are normal completions; only errors are counted. */
	if ((status & ovf_msk) != 0U) {
		(*overflow)++;
	}
	if ((status & err_msk) != 0U) {
		(*dma_error)++;
	}
}

static void xlcdc_isr(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	struct xlcdc_parent_data *data = dev->data;
	/* Reading LCDISR clears every flag in it. */
	uint32_t isr = cfg->regs->LCDC_LCDISR;
	struct xlcdc_vsync_cb cbs[XLCDC_MAX_VSYNC_CBS];
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/*
	 * Output FIFO underflow: the memory system did not keep up with the
	 * pixel clock, which shows as corruption on the panel.
	 */
	if ((isr & LCDC_LCDISR_FIFOERR_Msk) != 0U) {
		data->errors.fifo_underflow++;
	}

	/* ROW stays enabled after the first wait; only an armed wait wakes. */
	if (((isr & LCDC_LCDISR_ROW_Msk) != 0U) && data->row_armed) {
		data->row_armed = false;
		k_sem_give(&data->row_sem);
	}

	if ((isr & LCDC_LCDISR_BASE_Msk) != 0U) {
		xlcdc_isr_drain_layer(cfg->regs, XLCDC_LAYER_BASE, &data->errors.base_overflow,
				      &data->errors.base_dma_error);
	}
	if ((isr & LCDC_LCDISR_OVR1_Msk) != 0U) {
		xlcdc_isr_drain_layer(cfg->regs, XLCDC_LAYER_OVR1, &data->errors.ovr1_overflow,
				      &data->errors.ovr1_dma_error);
	}
	if ((isr & LCDC_LCDISR_HEO_Msk) != 0U) {
		xlcdc_isr_drain_layer(cfg->regs, XLCDC_LAYER_HEO, &data->errors.heo_overflow,
				      &data->errors.heo_dma_error);
	}
#if XLCDC_HAS_OVR2
	if ((isr & LCDC_LCDISR_OVR2_Msk) != 0U) {
		xlcdc_isr_drain_layer(cfg->regs, XLCDC_LAYER_OVR2, &data->errors.ovr2_overflow,
				      &data->errors.ovr2_dma_error);
	}
#endif

	/* Called outside the lock, so a callback may (un)register callbacks. */
	(void)memcpy(cbs, data->vsync_cbs, sizeof(cbs));
	k_spin_unlock(&data->lock, key);

	if ((isr & LCDC_LCDISR_SOF_Msk) != 0U) {
		struct display_event_data evt = {
			.timestamp = IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)
					     ? k_cycle_get_64()
					     : k_cycle_get_32(),
		};

		for (size_t i = 0U; i < ARRAY_SIZE(cbs); i++) {
			if (cbs[i].cb != NULL) {
				/* No default VSYNC handling here: nothing to skip. */
				(void)cbs[i].cb(cbs[i].dev, DISPLAY_EVENT_VSYNC, &evt,
						cbs[i].user_data);
			}
		}
	}
}

int xlcdc_parent_register_vsync(const struct device *parent, const struct device *layer_dev,
				display_event_cb_t cb, void *user_data, uint32_t *out_handle)
{
	struct xlcdc_parent_data *data = parent->data;
	k_spinlock_key_t key;
	size_t idx = ARRAY_SIZE(data->vsync_cbs);

	if ((cb == NULL) || (out_handle == NULL)) {
		return -EINVAL;
	}

	/* Fixed slots: a handle stays valid whatever else is unregistered. */
	key = k_spin_lock(&data->lock);
	for (size_t i = 0U; i < ARRAY_SIZE(data->vsync_cbs); i++) {
		if ((data->vsync_cbs[i].cb != NULL) && (data->vsync_cbs[i].dev == layer_dev)) {
			/* One callback per device (display.h). */
			k_spin_unlock(&data->lock, key);

			return -EBUSY;
		}
		if ((data->vsync_cbs[i].cb == NULL) && (idx == ARRAY_SIZE(data->vsync_cbs))) {
			idx = i;
		}
	}
	if (idx == ARRAY_SIZE(data->vsync_cbs)) {
		k_spin_unlock(&data->lock, key);

		return -ENOSPC;
	}
	data->vsync_cbs[idx].user_data = user_data;
	data->vsync_cbs[idx].dev = layer_dev;
	data->vsync_cbs[idx].cb = cb;
	*out_handle = (uint32_t)idx + 1U; /* 1-indexed */
	k_spin_unlock(&data->lock, key);

	LOG_DBG("VSYNC callback registered (handle=%u)", *out_handle);

	return 0;
}

int xlcdc_parent_unregister_vsync(const struct device *parent, const struct device *layer_dev,
				  uint32_t handle)
{
	struct xlcdc_parent_data *data = parent->data;
	k_spinlock_key_t key;
	uint32_t idx;

	if ((handle == 0U) || (handle > ARRAY_SIZE(data->vsync_cbs))) {
		return -EPERM;
	}
	idx = handle - 1U;

	key = k_spin_lock(&data->lock);
	if ((data->vsync_cbs[idx].cb == NULL) || (data->vsync_cbs[idx].dev != layer_dev)) {
		k_spin_unlock(&data->lock, key);

		return -EPERM;
	}
	(void)memset(&data->vsync_cbs[idx], 0, sizeof(data->vsync_cbs[idx]));
	k_spin_unlock(&data->lock, key);

	LOG_DBG("VSYNC callback unregistered (handle=%u)", handle);

	return 0;
}

/* ========================================================================= */
/*                       Output mode decode                                  */
/* ========================================================================= */

/*
 * LCDCFG5.MODE output modes (bits 10:8): DPI_MODE / LEGACY_MODE in the SAMA7D6 pack,
 * MODE in the SAM9X7 pack, with the same values.
 */
#define XLCDC_MODE_LEGACY_12BPP  0U
#define XLCDC_MODE_LEGACY_16BPP  1U
#define XLCDC_MODE_LEGACY_18BPP  2U
#define XLCDC_MODE_LEGACY_24BPP  3U
#define XLCDC_MODE_DPI_16BPPCFG1 0U
#define XLCDC_MODE_DPI_18BPPCFG1 3U
#define XLCDC_MODE_DPI_24BPP     5U

#if defined(LCDC_LCDCFG5_DPI_MODE_Msk)
#define XLCDC_LCDCFG5_MODE(value) LCDC_LCDCFG5_DPI_MODE(value)
BUILD_ASSERT(LCDC_LCDCFG5_DPI_MODE_Msk == LCDC_LCDCFG5_LEGACY_MODE_Msk);
BUILD_ASSERT(XLCDC_MODE_LEGACY_12BPP == LCDC_LCDCFG5_LEGACY_MODE_OUTPUT_12BPP_Val &&
	     XLCDC_MODE_LEGACY_16BPP == LCDC_LCDCFG5_LEGACY_MODE_OUTPUT_16BPP_Val &&
	     XLCDC_MODE_LEGACY_18BPP == LCDC_LCDCFG5_LEGACY_MODE_OUTPUT_18BPP_Val &&
	     XLCDC_MODE_LEGACY_24BPP == LCDC_LCDCFG5_LEGACY_MODE_OUTPUT_24BPP_Val &&
	     XLCDC_MODE_DPI_16BPPCFG1 == LCDC_LCDCFG5_DPI_MODE_OUTPUT_DPI_16BPPCFG1_Val &&
	     XLCDC_MODE_DPI_18BPPCFG1 == LCDC_LCDCFG5_DPI_MODE_OUTPUT_DPI_18BPPCFG1_Val &&
	     XLCDC_MODE_DPI_24BPP == LCDC_LCDCFG5_DPI_MODE_OUTPUT_DPI_24BPP_Val);
#else
#define XLCDC_LCDCFG5_MODE(value) LCDC_LCDCFG5_MODE(value)
BUILD_ASSERT(XLCDC_MODE_LEGACY_12BPP == LCDC_LCDCFG5_MODE_OUTPUT_12BPP_Val &&
	     XLCDC_MODE_LEGACY_16BPP == LCDC_LCDCFG5_MODE_OUTPUT_16BPP_Val &&
	     XLCDC_MODE_LEGACY_18BPP == LCDC_LCDCFG5_MODE_OUTPUT_18BPP_Val &&
	     XLCDC_MODE_LEGACY_24BPP == LCDC_LCDCFG5_MODE_OUTPUT_24BPP_Val &&
	     XLCDC_MODE_DPI_16BPPCFG1 == LCDC_LCDCFG5_MODE_OUTPUT_DPI_16BPPCFG1_Val &&
	     XLCDC_MODE_DPI_18BPPCFG1 == LCDC_LCDCFG5_MODE_OUTPUT_DPI_18BPPCFG1_Val &&
	     XLCDC_MODE_DPI_24BPP == LCDC_LCDCFG5_MODE_OUTPUT_DPI_24BPP_Val);
#endif

struct output_mode_desc {
	uint8_t dpi;
	uint8_t mode;
};

static struct output_mode_desc xlcdc_decode_output_mode(uint8_t output_mode)
{
	struct output_mode_desc d;

	switch (output_mode) {
	case XLCDC_OUTPUT_DPI_24:
		d.dpi = 1U;
		d.mode = XLCDC_MODE_DPI_24BPP;
		break;
	case XLCDC_OUTPUT_DPI_18:
		d.dpi = 1U;
		d.mode = XLCDC_MODE_DPI_18BPPCFG1;
		break;
	case XLCDC_OUTPUT_DPI_16:
		d.dpi = 1U;
		d.mode = XLCDC_MODE_DPI_16BPPCFG1;
		break;
	case XLCDC_OUTPUT_LEGACY_24:
		d.dpi = 0U;
		d.mode = XLCDC_MODE_LEGACY_24BPP;
		break;
	case XLCDC_OUTPUT_LEGACY_18:
		d.dpi = 0U;
		d.mode = XLCDC_MODE_LEGACY_18BPP;
		break;
	case XLCDC_OUTPUT_LEGACY_16:
		d.dpi = 0U;
		d.mode = XLCDC_MODE_LEGACY_16BPP;
		break;
	case XLCDC_OUTPUT_LEGACY_12:
		d.dpi = 0U;
		d.mode = XLCDC_MODE_LEGACY_12BPP;
		break;
	default:
		d.dpi = 1U;
		d.mode = XLCDC_MODE_DPI_24BPP;
		break;
	}

	return d;
}

/* ========================================================================= */
/*                       Clock Setup                                         */
/* ========================================================================= */

/*
 * Once the LVDS PLL runs, the LCDC pixel clock is its output divided by seven
 * (SAMA7D6 and SAM9X7 data sheets, image subsystem pixel clock), so the PLL runs
 * at seven times it and the timing engine bypasses its divider. This driver
 * takes the pixel clock that way for every output interface; the data sheets
 * describe the path for LVDS only (DS60001851E 48.5.2), and the GCLK is not used.
 */
#define XLCDC_LVDSPLL_MULT 7U

/* PMC clock of an XLCDC instance, by its clock-names entry. */
#define XLCDC_DT_CLK(inst, name)                                                                   \
	{.clock_type = DT_INST_CLOCKS_CELL_BY_NAME(inst, name, clock_type),                        \
	 .clock_id = DT_INST_CLOCKS_CELL_BY_NAME(inst, name, peripheral_id)}

/* LCDC_LCDCFG0..5 as init programs them. */
#define XLCDC_TIMING_REGS 6U

static void xlcdc_timing_regs(const struct xlcdc_parent_config *cfg, uint32_t v[XLCDC_TIMING_REGS])
{
	struct output_mode_desc om = xlcdc_decode_output_mode(cfg->output_mode);

	/*
	 * The binding counts polarity the other way from the registers
	 * (DS60001851E LCDC_LCDCFG0/5), so each value is written inverted:
	 *   hsync/vsync/de-active:  binding 1 = active high,  HSPOL/VSPOL/DISPPOL 1 = active low
	 *   pixelclk-active:        binding 1 = rising edge,  CLKPOL 1 = falling edge
	 */
	v[0] = LCDC_LCDCFG0_CLKPOL(cfg->clk_active ? 0U : 1U) | LCDC_LCDCFG0_CLKBYP_1 |
	       LCDC_LCDCFG0_CLKPWMSEL(cfg->pwm_source) | LCDC_LCDCFG0_CLKDIV(0);
	v[1] = LCDC_LCDCFG1_VSPW(cfg->vspw - 1U) | LCDC_LCDCFG1_HSPW(cfg->hspw - 1U);
	v[2] = LCDC_LCDCFG2_VBPW(cfg->vbpw - 1U) | LCDC_LCDCFG2_VFPW(cfg->vfpw - 1U);
	v[3] = LCDC_LCDCFG3_HBPW(cfg->hbpw - 1U) | LCDC_LCDCFG3_HFPW(cfg->hfpw - 1U);
	v[4] = LCDC_LCDCFG4_RPF(cfg->height - 1U) | LCDC_LCDCFG4_PPL(cfg->width - 1U);
	v[5] = LCDC_LCDCFG5_HSPOL(cfg->hsync_active ? 0U : 1U) |
	       LCDC_LCDCFG5_VSPOL(cfg->vsync_active ? 0U : 1U) | LCDC_LCDCFG5_VSPDLYS_1 |
	       LCDC_LCDCFG5_VSPDLYE(0) | LCDC_LCDCFG5_DISPPOL(cfg->de_active ? 0U : 1U) |
	       LCDC_LCDCFG5_DITHER(0) | LCDC_LCDCFG5_DISPDLY_1 | LCDC_LCDCFG5_DPI(om.dpi) |
	       LCDC_LCDCFG5_GUARDTIME(cfg->guard_time);

	v[5] |= XLCDC_LCDCFG5_MODE(om.mode);
}

/*
 * Write a timing engine register (LCDC_LCDCFGx): DS60001851E 48.6.1 asks for
 * LCDC_LCDSR.SIPSTS clear before each write.
 */
static int xlcdc_write_cfg(const struct device *dev, volatile uint32_t *reg, uint32_t value)
{
	int ret = xlcdc_wait_sipsts(dev);

	if (ret == 0) {
		*reg = value;
	}

	return ret;
}

static int xlcdc_set_pwm(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	int ret;

	ret = xlcdc_write_cfg(dev, &cfg->regs->LCDC_LCDCFG6,
			      LCDC_LCDCFG6_PWMCVAL(cfg->pwm_brightness) | LCDC_LCDCFG6_PWMPOL_1 |
				      LCDC_LCDCFG6_PWMPS(cfg->pwm_prescaler));
	if (ret != 0) {
		return ret;
	}

	return xlcdc_wait_sipsts(dev);
}

static int xlcdc_enable_clocks(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	uint32_t lvdspll_hz = cfg->pclk * XLCDC_LVDSPLL_MULT;
	uint32_t v[XLCDC_TIMING_REGS];
	int ret;

	LOG_DBG("Configuring XLCDC clocks (pixel clock: %u Hz)", cfg->pclk);

	ret = clock_control_set_rate(cfg->pmc, (clock_control_subsys_t)&cfg->lvdspll_clk,
				     (clock_control_subsys_rate_t)(uintptr_t)lvdspll_hz);
	if (ret != 0) {
		LOG_ERR("LVDS PLL rate %u Hz: %d", lvdspll_hz, ret);

		return ret;
	}
	ret = clock_control_on(cfg->pmc, (clock_control_subsys_t)&cfg->lvdspll_clk);
	if (ret != 0) {
		LOG_ERR("LVDS PLL on: %d", ret);

		return ret;
	}
	ret = clock_control_on(cfg->pmc, (clock_control_subsys_t)&cfg->periph_clk);
	if (ret != 0) {
		LOG_ERR("LCDC clock on: %d", ret);

		return ret;
	}

	xlcdc_timing_regs(cfg, v);
	ret = xlcdc_write_cfg(dev, &cfg->regs->LCDC_LCDCFG0, v[0]);
	if (ret != 0) {
		return ret;
	}

	return xlcdc_set_pwm(dev);
}

/* ========================================================================= */
/*                       Timing Engine Setup                                 */
/* ========================================================================= */

static int xlcdc_setup_timing_engine(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	lcdc_registers_t *regs = cfg->regs;
	volatile uint32_t *cfgr[] = {
		&regs->LCDC_LCDCFG1, &regs->LCDC_LCDCFG2, &regs->LCDC_LCDCFG3,
		&regs->LCDC_LCDCFG4, &regs->LCDC_LCDCFG5,
	};
	uint32_t v[XLCDC_TIMING_REGS];
	int ret;

	LOG_DBG("Timing: %ux%u, HSPW=%u HFP=%u HBP=%u, VSPW=%u VFP=%u VBP=%u", cfg->width,
		cfg->height, cfg->hspw, cfg->hfpw, cfg->hbpw, cfg->vspw, cfg->vfpw, cfg->vbpw);

	xlcdc_timing_regs(cfg, v);
	for (size_t i = 0U; i < ARRAY_SIZE(cfgr); i++) {
		ret = xlcdc_write_cfg(dev, cfgr[i], v[i + 1]);
		if (ret != 0) {
			return ret;
		}
	}

	LOG_DBG("Output mode: LCDCFG0=0x%08x LCDCFG5=0x%08x, Guard=%u", v[0], v[5],
		cfg->guard_time);

	return xlcdc_wait_sipsts(dev);
}

/* ========================================================================= */
/*                       Start                                               */
/* ========================================================================= */

/*
 * Enable every layer with its DMA off (black default color), each update
 * committed, before the controller starts; the layer devices configure their
 * registers and enable DMA afterwards. The order is not a hardware
 * requirement: after a boot handover HEO is first enabled with the controller
 * already running.
 */
/* Global alpha (A0) of an opaque overlay. */
#define XLCDC_ALPHA_OPAQUE 255U

static int xlcdc_pre_enable_layers(lcdc_registers_t *regs)
{
	/* BASE: minimal config, enable, commit */
	regs->LCDC_BASECFG0 = LCDC_BASECFG0_BLEN_INCR32;
	regs->LCDC_BASECFG4 = LCDC_BASECFG4_DMA(0) | LCDC_BASECFG4_REP_1;
	regs->LCDC_BASEEN = LCDC_BASEEN_ENABLE_Msk;
	regs->LCDC_ATTRE = LCDC_ATTRE_BASE_Msk;
	if (xlcdc_wait_attrs_sip(regs) != 0) {
		return -ETIMEDOUT;
	}

	/* OVR1: minimal config, enable, commit */
	regs->LCDC_OVR1CFG0 = LCDC_OVR1CFG0_BLEN_INCR32;
	regs->LCDC_OVR1CFG9 = LCDC_OVR1CFG9_DMA(0) | LCDC_OVR1CFG9_REP_1 |
			      LCDC_OVR1CFG9_SFACTC_A0_MUL_AS | LCDC_OVR1CFG9_SFACTA_ONE |
			      LCDC_OVR1CFG9_DFACTC_M_A0_MUL_AS | LCDC_OVR1CFG9_DFACTA_M_A0_MUL_AS |
			      LCDC_OVR1CFG9_A0(XLCDC_ALPHA_OPAQUE);
	regs->LCDC_OVR1EN = LCDC_OVR1EN_ENABLE_Msk;
	regs->LCDC_ATTRE = LCDC_ATTRE_OVR1_Msk;
	if (xlcdc_wait_attrs_sip(regs) != 0) {
		return -ETIMEDOUT;
	}

	/* HEO: minimal config, enable, commit */
	regs->LCDC_HEOCFG0 = LCDC_HEOCFG0_BLEN_INCR32 | LCDC_HEOCFG0_BLENCC_INCR32;
	regs->LCDC_HEOCFG12 = LCDC_HEOCFG12_DMA(0) | LCDC_HEOCFG12_REP_1 |
			      LCDC_HEOCFG12_SFACTC_A0_MUL_AS | LCDC_HEOCFG12_SFACTA_ONE |
			      LCDC_HEOCFG12_DFACTC_M_A0_MUL_AS | LCDC_HEOCFG12_DFACTA_M_A0_MUL_AS |
			      LCDC_HEOCFG12_A0(XLCDC_ALPHA_OPAQUE);
	regs->LCDC_HEO[0].LCDC_HEOYFBA = 0U;
	regs->LCDC_HEO[0].LCDC_HEOCBFBA = 0U;
	regs->LCDC_HEO[0].LCDC_HEOCRFBA = 0U;
	regs->LCDC_HEO[1].LCDC_HEOYFBA = 0U;
	regs->LCDC_HEO[1].LCDC_HEOCBFBA = 0U;
	regs->LCDC_HEO[1].LCDC_HEOCRFBA = 0U;
	regs->LCDC_HEOEN = LCDC_HEOEN_ENABLE_Msk;
	regs->LCDC_ATTRE = LCDC_ATTRE_HEO_Msk;
	if (xlcdc_wait_attrs_sip(regs) != 0) {
		return -ETIMEDOUT;
	}

#if XLCDC_HAS_OVR2
	/* OVR2: only where the register map has it (SAM9X7, not SAMA7D6) */
	regs->LCDC_OVR2CFG0 = LCDC_OVR2CFG0_BLEN_INCR32;
	regs->LCDC_OVR2CFG9 = LCDC_OVR2CFG9_DMA(0) | LCDC_OVR2CFG9_REP_1 |
			      LCDC_OVR2CFG9_SFACTC_A0_MUL_AS | LCDC_OVR2CFG9_SFACTA_ONE |
			      LCDC_OVR2CFG9_DFACTC_M_A0_MUL_AS | LCDC_OVR2CFG9_DFACTA_M_A0_MUL_AS |
			      LCDC_OVR2CFG9_A0(XLCDC_ALPHA_OPAQUE);
	regs->LCDC_OVR2EN = LCDC_OVR2EN_ENABLE_Msk;
	regs->LCDC_ATTRE = LCDC_ATTRE_OVR2_Msk;
	if (xlcdc_wait_attrs_sip(regs) != 0) {
		return -ETIMEDOUT;
	}
#endif

	LOG_DBG("All layers pre-enabled (DMA off)");

	return 0;
}

/* Timing engine power-up (DS60001851E 48.6.1.3). */
static int xlcdc_start(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	lcdc_registers_t *regs = cfg->regs;
	const struct {
		uint32_t en;
		uint32_t sts;
		uint32_t want;
		uint32_t us;
		const char *what;
	} steps[] = {
		{LCDC_LCDEN_CLKEN_Msk, LCDC_LCDSR_CLKSTS_Msk, LCDC_LCDSR_CLKSTS_Msk,
		 XLCDC_STATUS_TIMEOUT_US, "clock"},
		{LCDC_LCDEN_SYNCEN_Msk, LCDC_LCDSR_LCDSTS_Msk, LCDC_LCDSR_LCDSTS_Msk,
		 XLCDC_STATUS_TIMEOUT_US, "sync"},
		{LCDC_LCDEN_DISPEN_Msk, LCDC_LCDSR_DISPSTS_Msk, LCDC_LCDSR_DISPSTS_Msk,
		 xlcdc_disp_timeout_us(cfg, cfg->guard_time), "display"},
		{LCDC_LCDEN_SDEN_Msk, LCDC_LCDSR_SDSTS_Msk, 0U, XLCDC_STATUS_TIMEOUT_US,
		 "system bus"},
	};
	int ret;

	LOG_DBG("Starting XLCDC...");

	for (size_t i = 0U; i < ARRAY_SIZE(steps); i++) {
		regs->LCDC_LCDEN = steps[i].en;
		ret = xlcdc_wait_sipsts(dev);
		if (ret != 0) {
			return ret;
		}
		ret = xlcdc_poll(&regs->LCDC_LCDSR, steps[i].sts, steps[i].want, steps[i].us,
				 steps[i].what);
		if (ret != 0) {
			return ret;
		}
	}

	LOG_DBG("XLCDC started");

	return 0;
}

/* LCDC peripheral clock enabled. */
static bool xlcdc_periph_clock_on(const struct xlcdc_parent_config *cfg)
{
	return clock_control_get_status(cfg->pmc, (clock_control_subsys_t)&cfg->periph_clk) ==
	       CLOCK_CONTROL_STATUS_ON;
}

/*
 * Timing engine power-down (DS60001851E 48.6.1.4), before reprogramming a
 * running controller. The guard time is the one it runs with; its frame time
 * is taken as the devicetree panel's.
 */
static int xlcdc_stop(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	lcdc_registers_t *regs = cfg->regs;
	uint32_t guard = FIELD_GET(LCDC_LCDCFG5_GUARDTIME_Msk, regs->LCDC_LCDCFG5);
	const struct {
		uint32_t dis;
		uint32_t sts;
		uint32_t us;
		const char *what;
	} steps[] = {
		{LCDC_LCDDIS_DISPDIS_Msk, LCDC_LCDSR_DISPSTS_Msk, xlcdc_disp_timeout_us(cfg, guard),
		 "display off"},
		{LCDC_LCDDIS_SYNCDIS_Msk, LCDC_LCDSR_LCDSTS_Msk, XLCDC_STATUS_TIMEOUT_US,
		 "sync off"},
		{LCDC_LCDDIS_CLKDIS_Msk, LCDC_LCDSR_CLKSTS_Msk, XLCDC_STATUS_TIMEOUT_US,
		 "clock off"},
	};
	int ret;

	LOG_DBG("Controller already running: stopping it first");
	for (size_t i = 0U; i < ARRAY_SIZE(steps); i++) {
		ret = xlcdc_wait_sipsts(dev);
		if (ret != 0) {
			return ret;
		}
		regs->LCDC_LCDDIS = steps[i].dis;
		ret = xlcdc_wait_sipsts(dev);
		if (ret != 0) {
			return ret;
		}
		ret = xlcdc_poll(&regs->LCDC_LCDSR, steps[i].sts, 0U, steps[i].us, steps[i].what);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

/*
 * Boot handover (CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER).
 */

#define XLCDC_RAM_LO     ((uint64_t)DT_REG_ADDR(DT_CHOSEN(zephyr_sram)))
#define XLCDC_RAM_HI     (XLCDC_RAM_LO + DT_REG_SIZE(DT_CHOSEN(zephyr_sram)))
#define XLCDC_COPY_ALIGN 64U

/* The layer fields read below sit at the same place in every layer. */
BUILD_ASSERT(LCDC_OVR1EN_ENABLE_Msk == LCDC_BASEEN_ENABLE_Msk &&
	     LCDC_HEOEN_ENABLE_Msk == LCDC_BASEEN_ENABLE_Msk);
BUILD_ASSERT(LCDC_OVR1CFG9_DMA_Msk == LCDC_BASECFG4_DMA_Msk &&
	     LCDC_HEOCFG12_DMA_Msk == LCDC_BASECFG4_DMA_Msk);
BUILD_ASSERT(LCDC_OVR1CFG1_CLUTEN_Msk == LCDC_BASECFG1_CLUTEN_Msk &&
	     LCDC_HEOCFG1_CLUTEN_Msk == LCDC_BASECFG1_CLUTEN_Msk &&
	     LCDC_OVR1CFG1_RGBMODE_Msk == LCDC_BASECFG1_RGBMODE_Msk &&
	     LCDC_HEOCFG1_RGBMODE_Msk == LCDC_BASECFG1_RGBMODE_Msk &&
	     LCDC_OVR1CFG1_CLUTMODE_Msk == LCDC_BASECFG1_CLUTMODE_Msk &&
	     LCDC_HEOCFG1_CLUTMODE_Msk == LCDC_BASECFG1_CLUTMODE_Msk);
BUILD_ASSERT(LCDC_HEOCFG4_XMEMSIZE_Msk == LCDC_OVR1CFG3_XSIZE_Msk &&
	     LCDC_HEOCFG4_YMEMSIZE_Msk == LCDC_OVR1CFG3_YSIZE_Msk);

struct xlcdc_boot_layer {
	volatile uint32_t *en;
	volatile uint32_t *dma; /* register holding the DMA enable */
	volatile uint32_t *fba;
	volatile uint32_t *cfg1; /* CLUT and RGB mode */
	volatile uint32_t *xstride;
	volatile uint32_t *pstride; /* NULL: none */
	volatile uint32_t *size;    /* image size in memory; NULL: the screen */
	uint32_t yccen;             /* YCbCr enable in cfg1; 0: none */
	uint32_t attre;
	bool base;
};

/* A boot pixel clock within 1/XLCDC_PCLK_TOL_DIV (0.1 %) of the devicetree one is kept. */
#define XLCDC_PCLK_TOL_DIV 1000U

/* Pixel clock the LVDS PLL gives, or 0 if it is off. */
static uint32_t xlcdc_lvdspll_hz(const struct xlcdc_parent_config *cfg)
{
	uint32_t rate = 0U;

	if (clock_control_get_status(cfg->pmc, (clock_control_subsys_t)&cfg->lvdspll_clk) !=
		    CLOCK_CONTROL_STATUS_ON ||
	    clock_control_get_rate(cfg->pmc, (clock_control_subsys_t)&cfg->lvdspll_clk, &rate) !=
		    0) {
		return 0;
	}

	return rate / XLCDC_LVDSPLL_MULT;
}

enum xlcdc_boot_fetch {
	XLCDC_BOOT_KEEP, /* fetches nothing, or memory Zephyr does not use */
	XLCDC_BOOT_COPY, /* fetches free RAM Zephyr will reuse: move it */
	XLCDC_BOOT_OFF,  /* fetches the Zephyr image, or cannot be sized */
};

/* What the layer reads, as the physical range [*lo, *hi). */
static enum xlcdc_boot_fetch xlcdc_boot_fetch(const struct xlcdc_boot_layer *l,
					      const struct xlcdc_parent_config *cfg, uint64_t *lo,
					      uint64_t *hi)
{
	uint32_t cfg1 = *l->cfg1;
	int32_t xstride = (int32_t)*l->xstride;
	uint64_t w = cfg->width;
	uint64_t h = cfg->height;
	uint64_t bits;
	uint64_t img_lo = K_MEM_PHYS_ADDR((uintptr_t)_image_ram_start);
	uint64_t img_hi = K_MEM_PHYS_ADDR((uintptr_t)_image_ram_end);

	if ((*l->dma & LCDC_BASECFG4_DMA_Msk) == 0U) {
		return XLCDC_BOOT_KEEP;
	}
	/* YCbCr planes, pixel stride or rows going backwards: not sized here. */
	if (((cfg1 & l->yccen) != 0U) || (xstride < 0) ||
	    ((l->pstride != NULL) && (*l->pstride != 0U))) {
		return XLCDC_BOOT_OFF;
	}
	if (l->size != NULL) {
		w = FIELD_GET(LCDC_OVR1CFG3_XSIZE_Msk, *l->size) + 1U;
		h = FIELD_GET(LCDC_OVR1CFG3_YSIZE_Msk, *l->size) + 1U;
	}
	bits = (cfg1 & LCDC_BASECFG1_CLUTEN_Msk) != 0U
		       ? 1U << FIELD_GET(LCDC_BASECFG1_CLUTMODE_Msk, cfg1)
		       : 8U * xlcdc_bpp(FIELD_GET(LCDC_BASECFG1_RGBMODE_Msk, cfg1));
	*lo = *l->fba;
	*hi = *lo + h * ((w * bits + 7U) / 8U + (uint64_t)xstride);

	if (*hi <= XLCDC_RAM_LO || *lo >= XLCDC_RAM_HI) {
		return XLCDC_BOOT_KEEP;
	}
	if (*lo < XLCDC_RAM_LO || *hi > XLCDC_RAM_HI || (*hi > img_lo && *lo < img_hi)) {
		return XLCDC_BOOT_OFF;
	}

	return XLCDC_BOOT_COPY;
}

/*
 * Copy a boot screen out of RAM that Zephyr will reuse and point the layer at
 * the copy. The pixels are the same, so the switch does not show.
 */
static void *xlcdc_boot_copy(const struct xlcdc_boot_layer *l, uint64_t lo, uint64_t hi)
{
	size_t n = (size_t)(hi - lo);
#if (K_HEAP_MEM_POOL_SIZE > 0)
	uint8_t *dst = k_aligned_alloc(XLCDC_COPY_ALIGN, ROUND_UP(n, XLCDC_COPY_ALIGN));
#else
	/* No system heap: no copy, and the layer gets the full init. */
	uint8_t *dst = NULL;
#endif
	uint8_t *src;

	if (dst == NULL) {
		return NULL;
	}
	/*
	 * Free RAM is not mapped; read it uncached, as the controller does. An
	 * #ifdef, not IS_ENABLED(): K_MEM_ARM_NORMAL_NC exists only with the MMU.
	 */
#ifdef CONFIG_MMU
	k_mem_map_phys_bare(&src, (uintptr_t)lo, n, K_MEM_ARM_NORMAL_NC);
	(void)memcpy(dst, src, n);
	k_mem_unmap_phys_bare(src, n);
#else
	src = (uint8_t *)(uintptr_t)lo;
	(void)memcpy(dst, src, n);
#endif
	(void)sys_cache_data_flush_range(dst, n);
	*l->fba = (uint32_t)K_MEM_PHYS_ADDR((uintptr_t)dst);
	return dst;
}

/* One overlay's boot registers: PFX OVR1 or OVR2 (same layout). */
#define XLCDC_BOOT_OVR(regs, n)                                                                    \
	{                                                                                          \
		.en = &(regs)->LCDC_OVR##n##EN,                                                    \
		.dma = &(regs)->LCDC_OVR##n##CFG9,                                                 \
		.fba = &(regs)->LCDC_OVR##n##FBA,                                                  \
		.cfg1 = &(regs)->LCDC_OVR##n##CFG1,                                                \
		.xstride = &(regs)->LCDC_OVR##n##CFG4,                                             \
		.pstride = &(regs)->LCDC_OVR##n##CFG5,                                             \
		.size = &(regs)->LCDC_OVR##n##CFG3,                                                \
		.yccen = 0U,                                                                       \
		.attre = LCDC_ATTRE_OVR##n##_Msk,                                                  \
		.base = false,                                                                     \
	}

#define XLCDC_BOOT_LAYERS(regs)                                                                    \
	{                                                                                          \
		{                                                                                  \
			.en = &(regs)->LCDC_BASEEN,                                                \
			.dma = &(regs)->LCDC_BASECFG4,                                             \
			.fba = &(regs)->LCDC_BASEFBA,                                              \
			.cfg1 = &(regs)->LCDC_BASECFG1,                                            \
			.xstride = &(regs)->LCDC_BASECFG2,                                         \
			.pstride = NULL,                                                           \
			.size = NULL,                                                              \
			.yccen = 0U,                                                               \
			.attre = LCDC_ATTRE_BASE_Msk,                                              \
			.base = true,                                                              \
		},                                                                                 \
		XLCDC_BOOT_OVR(regs, 1),                                                           \
		{                                                                                  \
			.en = &(regs)->LCDC_HEOEN,                                                 \
			.dma = &(regs)->LCDC_HEOCFG12,                                             \
			.fba = &(regs)->LCDC_HEO[0].LCDC_HEOYFBA,                                  \
			.cfg1 = &(regs)->LCDC_HEOCFG1,                                             \
			.xstride = &(regs)->LCDC_HEOCFG5,                                          \
			.pstride = &(regs)->LCDC_HEOCFG6,                                          \
			.size = &(regs)->LCDC_HEOCFG4,                                             \
			.yccen = LCDC_HEOCFG1_YCCEN_Msk,                                           \
			.attre = LCDC_ATTRE_HEO_Msk,                                               \
			.base = false,                                                             \
		},                                                                                 \
		XLCDC_BOOT_LAYER_OVR2(regs)                                                        \
	}

#if XLCDC_HAS_OVR2
#define XLCDC_BOOT_LAYER_OVR2(regs) XLCDC_BOOT_OVR(regs, 2),
#else
#define XLCDC_BOOT_LAYER_OVR2(regs)
#endif

/* Switch a boot layer off; the base layer falls back to its default color. */
static void xlcdc_boot_layer_off(const struct xlcdc_boot_layer *l)
{
	if (l->base) {
		*l->dma &= ~LCDC_BASECFG4_DMA_Msk;
	} else {
		*l->en = 0U;
	}
}

/* One attribute update, latched at the next start of frame; none for an empty @p mask. */
static int xlcdc_boot_latch(lcdc_registers_t *regs, uint32_t mask)
{
	if (mask == 0U) {
		return 0;
	}
	if (xlcdc_wait_attrs_sip(regs) != 0) {
		return -ETIMEDOUT;
	}
	regs->LCDC_ATTRE = mask;
	if (xlcdc_wait_attrs_sip(regs) != 0) {
		return -ETIMEDOUT;
	}

	return xlcdc_poll(&regs->LCDC_ATTRS, mask, 0U, XLCDC_STATUS_TIMEOUT_US,
			  "boot layer update");
}

/*
 * Before the kernel hands out free RAM (which may zero it): move each boot
 * layer reading free RAM into a heap copy; switch off one that cannot be kept.
 */
static int xlcdc_boot_rescue(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	struct xlcdc_parent_data *data = dev->data;
	lcdc_registers_t *regs = cfg->regs;
	const struct xlcdc_boot_layer layers[] = XLCDC_BOOT_LAYERS(regs);
	uint32_t moved = 0U;

	if (!IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER)) {
		return 0;
	}
	if (!xlcdc_periph_clock_on(cfg) || ((regs->LCDC_LCDSR & LCDC_LCDSR_CLKSTS_Msk) == 0U)) {
		return 0;
	}
	for (size_t i = 0U; i < ARRAY_SIZE(layers); i++) {
		const struct xlcdc_boot_layer *l = &layers[i];
		uint64_t lo = 0U;
		uint64_t hi = 0U;

		enum xlcdc_boot_fetch f;

		if ((*l->en & LCDC_BASEEN_ENABLE_Msk) == 0U) {
			continue;
		}
		f = xlcdc_boot_fetch(l, cfg, &lo, &hi);
		if (f == XLCDC_BOOT_KEEP) {
			continue;
		}
		if (f == XLCDC_BOOT_COPY) {
			data->boot_copy[i] = xlcdc_boot_copy(l, lo, hi);
		}
		if (data->boot_copy[i] == NULL) {
			xlcdc_boot_layer_off(l);
		}
		moved |= l->attre;
	}
	if (xlcdc_boot_latch(regs, moved) != 0) {
		/* Not latched: the layers may still read the old memory. */
		for (size_t i = 0U; i < ARRAY_SIZE(layers); i++) {
			if ((moved & layers[i].attre) != 0U) {
				*layers[i].en = 0U;
			}
		}
		regs->LCDC_ATTRE = moved;
		(void)xlcdc_wait_attrs_sip(regs);
	}

	return 0;
}

/*
 * Keep a controller the bootloader started if it runs as this init would leave
 * it. Every layer keeps the boot screen until xlcdc_parent_boot_release(); one
 * that cannot be kept is switched off now.
 */
static bool xlcdc_boot_handover(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	struct xlcdc_parent_data *data = dev->data;
	lcdc_registers_t *regs = cfg->regs;
	const uint32_t up = LCDC_LCDSR_CLKSTS_Msk | LCDC_LCDSR_LCDSTS_Msk | LCDC_LCDSR_DISPSTS_Msk;
	const uint32_t clk =
		LCDC_LCDCFG0_CLKPOL_Msk | LCDC_LCDCFG0_CLKBYP_Msk | LCDC_LCDCFG0_CLKDIV_Msk;
	volatile uint32_t *cfgr[] = {
		&regs->LCDC_LCDCFG1, &regs->LCDC_LCDCFG2, &regs->LCDC_LCDCFG3,
		&regs->LCDC_LCDCFG4, &regs->LCDC_LCDCFG5,
	};
	const struct xlcdc_boot_layer layers[] = XLCDC_BOOT_LAYERS(regs);
	uint32_t v[XLCDC_TIMING_REGS];
	uint32_t hz;
	uint32_t held = 0U;
	uint32_t off = 0U;
	uint8_t orphans = 0U;
	int ret;

	if ((regs->LCDC_LCDSR & (up | LCDC_LCDSR_SIPSTS_Msk)) != up) {
		LOG_DBG("Boot display: controller state 0x%x, restarting", regs->LCDC_LCDSR);

		return false;
	}
	hz = xlcdc_lvdspll_hz(cfg);
	if ((uint64_t)((hz > cfg->pclk) ? (hz - cfg->pclk) : (cfg->pclk - hz)) *
		    XLCDC_PCLK_TOL_DIV >
	    cfg->pclk) {
		LOG_DBG("Boot display: pixel clock %u Hz, want %u, restarting", hz, cfg->pclk);

		return false;
	}
	xlcdc_timing_regs(cfg, v);
	if (((regs->LCDC_LCDCFG0 ^ v[0]) & clk) != 0U) {
		LOG_DBG("Boot display: LCDCFG0 0x%08x, want 0x%08x, restarting", regs->LCDC_LCDCFG0,
			v[0]);

		return false;
	}
	for (size_t i = 0U; i < ARRAY_SIZE(cfgr); i++) {
		if (*cfgr[i] != v[i + 1]) {
			LOG_DBG("Boot display: LCDCFG%u 0x%08x, want 0x%08x, restarting",
				(unsigned int)i + 1U, *cfgr[i], v[i + 1]);

			return false;
		}
	}

	for (size_t i = 0U; i < ARRAY_SIZE(layers); i++) {
		const struct xlcdc_boot_layer *l = &layers[i];

		held |= l->attre;
		if ((*l->en & LCDC_BASEEN_ENABLE_Msk) != 0 && (cfg->layers & BIT(i)) == 0) {
			orphans |= (uint8_t)BIT(i);
		}
		uint64_t lo = 0U;
		uint64_t hi = 0U;

		if ((*l->en & LCDC_BASEEN_ENABLE_Msk) == 0 || data->boot_copy[i] != NULL ||
		    xlcdc_boot_fetch(l, cfg, &lo, &hi) == XLCDC_BOOT_KEEP) {
			continue;
		}
		LOG_DBG("Boot display: layer %u reads 0x%08x in RAM, turned off", (unsigned int)i,
			(uint32_t)*l->fba);
		xlcdc_boot_layer_off(l);
		off |= l->attre;
	}
	for (size_t i = 0U; i < ARRAY_SIZE(data->boot_copy); i++) {
		if (data->boot_copy[i] != NULL) {
			LOG_DBG("Boot display: layer %u shown from a copy at %p", (unsigned int)i,
				data->boot_copy[i]);
		}
	}
	if (xlcdc_boot_latch(regs, off) != 0) {
		return false;
	}

	/*
	 * Remaining start step, and the backlight PWM as the devicetree gives it.
	 * A controller that does not take them is restarted instead.
	 */
	if ((regs->LCDC_LCDSR & LCDC_LCDSR_SDSTS_Msk) != 0U) {
		regs->LCDC_LCDEN = LCDC_LCDEN_SDEN_Msk;
		ret = xlcdc_wait_sipsts(dev);
		if (ret == 0) {
			ret = xlcdc_poll(&regs->LCDC_LCDSR, LCDC_LCDSR_SDSTS_Msk, 0U,
					 XLCDC_STATUS_TIMEOUT_US, "system bus");
		}
		if (ret != 0) {
			return false;
		}
	}
	if (regs->LCDC_LCDCFG0 != v[0]) {
		ret = xlcdc_write_cfg(dev, &regs->LCDC_LCDCFG0, v[0]);
		if (ret != 0) {
			return false;
		}
	}
	ret = xlcdc_set_pwm(dev);
	if (ret != 0) {
		return false;
	}

	data->boot_held = held;
	data->boot_orphans = orphans;
	LOG_DBG("Boot display kept at %u Hz; its screen stays until unblank", hz);

	return true;
}

/* ========================================================================= */
/*                       Parent Initialization                               */
/* ========================================================================= */

static int mchp_xlcdc_g1_init(const struct device *dev)
{
	const struct xlcdc_parent_config *cfg = dev->config;
	struct xlcdc_parent_data *data = dev->data;
	bool kept = false;
	int ret;

	(void)k_mutex_init(&data->attre_lock);
	(void)k_mutex_init(&data->cfg_lock);
	(void)k_sem_init(&data->row_sem, 0, 1);

	if ((cfg->bridge != NULL) && !device_is_ready(cfg->bridge)) {
		LOG_ERR("LVDSC %s not ready", cfg->bridge->name);

		return -ENODEV;
	}

	if (xlcdc_periph_clock_on(cfg) && ((cfg->regs->LCDC_LCDSR & LCDC_LCDSR_CLKSTS_Msk) != 0U)) {
		/* Interrupts a previous owner left enabled stay off until set up below. */
		cfg->regs->LCDC_LCDIDR = UINT32_MAX;
		cfg->regs->LCDC_BASEIDR = UINT32_MAX;
		cfg->regs->LCDC_OVR1IDR = UINT32_MAX;
		cfg->regs->LCDC_HEOIDR = UINT32_MAX;
#if XLCDC_HAS_OVR2
		cfg->regs->LCDC_OVR2IDR = UINT32_MAX;
#endif
		if (IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER)) {
			kept = xlcdc_boot_handover(dev);
		}
		if (!kept) {
			if (IS_ENABLED(CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER)) {
				xlcdc_boot_free_copies(data);
			}
			ret = xlcdc_stop(dev);
			if (ret != 0) {
				LOG_ERR("Running controller did not stop: %d", ret);

				return ret;
			}
		}
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)
	/* Parallel RGB output and the PWM pin; LVDS pins need none. */
	if (cfg->pincfg != NULL) {
		ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
		if (ret != 0) {
			LOG_ERR("Pins: %d", ret);

			return ret;
		}
	}
#endif

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(backlight_gpios)
	/* Off until the base layer is unblanked, on if the boot screen stays. */
	if (cfg->backlight_gpio.port != NULL) {
		ret = gpio_pin_configure_dt(&cfg->backlight_gpio,
					    kept ? GPIO_OUTPUT_ACTIVE : GPIO_OUTPUT_INACTIVE);
		if (ret != 0) {
			LOG_ERR("Backlight GPIO setup failed: %d", ret);

			return ret;
		}
	}
#endif

	if (!kept) {
		ret = xlcdc_enable_clocks(dev);
		if (ret == 0) {
			ret = xlcdc_setup_timing_engine(dev);
		}
		if (ret == 0) {
			ret = xlcdc_pre_enable_layers(cfg->regs);
		}
		if (ret == 0) {
			ret = xlcdc_start(dev);
		}
		if (ret != 0) {
			LOG_ERR("Controller start failed: %d", ret);

			return ret;
		}
	}

	/* Interrupts, if the devicetree gives one */
	if (cfg->irq_config != NULL) {
		cfg->irq_config();

		/*
		 * Per-layer DMA overflow / transfer error, HEO's chroma planes
		 * included. Enable before the summary bits so the first event is
		 * already drainable.
		 */
		cfg->regs->LCDC_BASEIER = LCDC_BASEIER_OVF_Msk | LCDC_BASEIER_ERROR_Msk;
		cfg->regs->LCDC_OVR1IER = LCDC_OVR1IER_OVF_Msk | LCDC_OVR1IER_ERROR_Msk;
		cfg->regs->LCDC_HEOIER = LCDC_HEOIER_OVF_Msk | LCDC_HEOIER_ERROR_Msk |
					 LCDC_HEOIER_CBOVF_Msk | LCDC_HEOIER_CBERROR_Msk |
					 LCDC_HEOIER_CROVF_Msk | LCDC_HEOIER_CRERROR_Msk;
#if XLCDC_HAS_OVR2
		cfg->regs->LCDC_OVR2IER = LCDC_OVR2IER_OVF_Msk | LCDC_OVR2IER_ERROR_Msk;
#define XLCDC_LCDIER_OVR2 LCDC_LCDIER_OVR2IE_Msk
#else
#define XLCDC_LCDIER_OVR2 0U
#endif

		/*
		 * SOF drives the VSYNC callbacks; FIFOERR (output FIFO underflow)
		 * is counted as an error.
		 */
		cfg->regs->LCDC_LCDIER = LCDC_LCDIER_SOFIE_Msk | LCDC_LCDIER_FIFOERRIE_Msk |
					 LCDC_LCDIER_BASEIE_Msk | LCDC_LCDIER_OVR1IE_Msk |
					 LCDC_LCDIER_HEOIE_Msk | XLCDC_LCDIER_OVR2;

		LOG_DBG("Interrupts enabled: SOF, FIFOERR, per-layer OVF/ERROR");
	}

	LOG_DBG("%ux%u, pixel clock %u Hz, RGBMODE %u%s%s", cfg->width, cfg->height, cfg->pclk,
		cfg->pixel_format, (cfg->bridge != NULL) ? ", LVDS" : "",
		kept ? ", boot screen kept" : "");

	return 0;
}

/* ========================================================================= */
/*                       Device Instantiation                                */
/* ========================================================================= */

/* Generate per-instance IRQ config function when interrupts are defined */
#define XLCDC_IRQ_CONFIG_FUNC(inst)                                                                \
	static void xlcdc_irq_config_##inst(void)                                                  \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), xlcdc_isr,            \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQN(inst));                                                    \
	}

#define XLCDC_IRQ_CONFIG_INIT(inst)                                                                \
	IF_ENABLED(DT_INST_IRQ_HAS_IDX(inst, 0), (XLCDC_IRQ_CONFIG_FUNC(inst)))

#define XLCDC_IRQ_CONFIG_PTR(inst)                                                                 \
	COND_CODE_1(DT_INST_IRQ_HAS_IDX(inst, 0), (xlcdc_irq_config_##inst), (NULL))

#define XLCDC_LAYER_BIT(node)                                                                      \
	COND_CODE_1(DT_NODE_HAS_COMPAT(node, microchip_xlcdc_g1_layer),                            \
		    (BIT(DT_REG_ADDR(node)) |), ())

#define XLCDC_DT_TIMING(inst, prop) DT_PROP(DT_INST_CHILD(inst, display_timings), prop)

/* One frame in us: (sync + porches + active) lines x pixels per line / pixel clock */
#define XLCDC_FRAME_US(inst)                                                                       \
	((uint32_t)DIV_ROUND_UP(                                                                   \
		(uint64_t)(XLCDC_DT_TIMING(inst, hsync_len) + XLCDC_DT_TIMING(inst, hback_porch) + \
			   DT_INST_PROP(inst, width) + XLCDC_DT_TIMING(inst, hfront_porch)) *      \
			(XLCDC_DT_TIMING(inst, vsync_len) + XLCDC_DT_TIMING(inst, vback_porch) +   \
			 DT_INST_PROP(inst, height) + XLCDC_DT_TIMING(inst, vfront_porch)) *       \
			USEC_PER_SEC,                                                              \
		XLCDC_DT_TIMING(inst, clock_frequency)))

#define XLCDC_DEFINE_CONFIG(inst)                                                                  \
	XLCDC_IRQ_CONFIG_INIT(inst)                                                                \
	IF_ENABLED(DT_INST_PINCTRL_HAS_IDX(inst, 0), (PINCTRL_DT_INST_DEFINE(inst);))              \
	static const struct xlcdc_parent_config xlcdc_config_##inst = {                            \
		.regs = (lcdc_registers_t *)DT_INST_REG_ADDR(inst),                                \
		.pmc = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                                   \
		.periph_clk = XLCDC_DT_CLK(inst, pclk),                                            \
		.lvdspll_clk = XLCDC_DT_CLK(inst, lvdspll),                                        \
		.width = DT_INST_PROP(inst, width),                                                \
		.height = DT_INST_PROP(inst, height),                                              \
		.frame_us = XLCDC_FRAME_US(inst),                                                  \
		.pclk = XLCDC_DT_TIMING(inst, clock_frequency),                                    \
		.hspw = XLCDC_DT_TIMING(inst, hsync_len),                                          \
		.hfpw = XLCDC_DT_TIMING(inst, hfront_porch),                                       \
		.hbpw = XLCDC_DT_TIMING(inst, hback_porch),                                        \
		.vspw = XLCDC_DT_TIMING(inst, vsync_len),                                          \
		.vfpw = XLCDC_DT_TIMING(inst, vfront_porch),                                       \
		.vbpw = XLCDC_DT_TIMING(inst, vback_porch),                                        \
		.hsync_active = XLCDC_DT_TIMING(inst, hsync_active) != 0,                          \
		.vsync_active = XLCDC_DT_TIMING(inst, vsync_active) != 0,                          \
		.de_active = XLCDC_DT_TIMING(inst, de_active) != 0,                                \
		.clk_active = XLCDC_DT_TIMING(inst, pixelclk_active) != 0,                         \
		.output_mode = (enum xlcdc_output_mode)DT_INST_ENUM_IDX(inst, output_mode),        \
		.guard_time = DT_INST_PROP(inst, guard_time),                                      \
		.pwm_source = DT_INST_ENUM_IDX(inst, backlight_pwm_source),                        \
		.pwm_prescaler = DT_INST_PROP(inst, backlight_pwm_prescaler),                      \
		.pwm_brightness = DT_INST_PROP(inst, backlight_brightness),                        \
		.pixel_format = XLCDC_PANEL_TO_RGBMODE(DT_INST_PROP(inst, pixel_format)),          \
		.backlight_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, backlight_gpios, {0}),            \
		.pincfg = COND_CODE_1(DT_INST_PINCTRL_HAS_IDX(inst, 0),                            \
				(PINCTRL_DT_INST_DEV_CONFIG_GET(inst)), (NULL)),                   \
		.layers = DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, XLCDC_LAYER_BIT) 0,              \
		.bridge = COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, microchip_lvdsc),                \
				(DEVICE_DT_GET(DT_INST_PHANDLE(inst, microchip_lvdsc))), (NULL)),  \
		.irq_config = XLCDC_IRQ_CONFIG_PTR(inst),                                          \
	};                                                                                         \
	static struct xlcdc_parent_data xlcdc_data_##inst;                                         \
	DEVICE_DT_INST_DEFINE(inst, mchp_xlcdc_g1_init, NULL, &xlcdc_data_##inst,                  \
			      &xlcdc_config_##inst, POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY,     \
			      NULL);

/* Returns at once without CONFIG_DISPLAY_MCHP_XLCDC_G1_BOOT_HANDOVER. */
#define XLCDC_BOOT_RESCUE(inst)                                                                    \
	static int xlcdc_boot_rescue_##inst(void)                                                  \
	{                                                                                          \
		return xlcdc_boot_rescue(DEVICE_DT_INST_GET(inst));                                \
	}                                                                                          \
	SYS_INIT(xlcdc_boot_rescue_##inst, PRE_KERNEL_2, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

#define MICROCHIP_XLCDC_INIT(inst) XLCDC_DEFINE_CONFIG(inst) XLCDC_BOOT_RESCUE(inst)

DT_INST_FOREACH_STATUS_OKAY(MICROCHIP_XLCDC_INIT)
