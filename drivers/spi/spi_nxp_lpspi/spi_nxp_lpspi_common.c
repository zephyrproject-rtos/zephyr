/*
 * Copyright 2018, 2024-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * This is a collection of functions that would be useful for any driver for LPSPI.
 * This function/file has no knowledge of lpspi usage model by the driver
 * beyond basic configuration and should avoid making any assumptions about how
 * the driver is going to achieve the zephyr API.
 */

 /*
  * The other spi_nxp_lpspi driver source files also use DT_DRV_COMPAT and it is used by the
  * spi_context.h file to determine if the gpio cs code can be removed.
  * If DT_DRV_COMPAT is not defined in this file, the gpio cs code may not be removed for this file
  * but in the other spi_nxp_lpspi driver source files it may be removed and result in breakage of
  * this driver. Do not remove DT_DRV_COMPAT from this file.
  */
#define DT_DRV_COMPAT nxp_lpspi

#include <zephyr/drivers/dma.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/policy.h>
LOG_MODULE_REGISTER(spi_lpspi, CONFIG_SPI_LOG_LEVEL);

#include "spi_nxp_lpspi_priv.h"

/* simple macro for readability of the equations used in the clock configuring */
#define TWO_EXP(power) BIT(power)

#if defined(LPSPI_RSTS) || defined(LPSPI_CLOCKS)
static LPSPI_Type *const lpspi_bases[] = LPSPI_BASE_PTRS;
#endif

#ifdef LPSPI_RSTS
static const reset_ip_name_t lpspi_resets[] = LPSPI_RSTS;

static inline reset_ip_name_t lpspi_get_reset(LPSPI_Type *const base)
{
	reset_ip_name_t rst = -1; /* invalid initial value */

	ARRAY_FOR_EACH(lpspi_bases, idx) {
		if (lpspi_bases[idx] == base) {
			rst = lpspi_resets[idx];
			break;
		}
	}

	__ASSERT_NO_MSG(rst != -1);
	return rst;

}
#endif

#ifdef LPSPI_CLOCKS
static const clock_ip_name_t lpspi_clocks[] = LPSPI_CLOCKS;

static inline clock_ip_name_t lpspi_get_clock(LPSPI_Type *const base)
{
	clock_ip_name_t clk = -1; /* invalid initial value */

	ARRAY_FOR_EACH(lpspi_bases, idx) {
		if (lpspi_bases[idx] == base) {
			clk = lpspi_clocks[idx];
			break;
		}
	}

	__ASSERT_NO_MSG(clk != -1);
	return clk;
}
#endif

int lpspi_wait_tx_fifo_empty(const struct device *dev)
{
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);
	int arbitrary_cycle_limit = CONFIG_SPI_NXP_LPSPI_TXFIFO_WAIT_CYCLES;
	bool limit_wait = arbitrary_cycle_limit > 0;

	while (FIELD_GET(LPSPI_FSR_TXCOUNT_MASK, base->FSR) != 0) {
		if (!limit_wait) {
			continue;
		}

		if (arbitrary_cycle_limit-- < 0) {
			LOG_WRN("Failed waiting for TX fifo empty");
			return -EIO;
		}
	}

	return 0;
}

static void lpspi_reset_hw(LPSPI_Type *base)
{
	base->CR |= LPSPI_CR_RST_MASK;
	base->CR |= LPSPI_CR_RRF_MASK | LPSPI_CR_RTF_MASK;
	base->CR = 0;
}

static int lpspi_init_hw(const struct device *dev);

#ifdef CONFIG_PM_DEVICE_RUNTIME
int lpspi_runtime_get(const struct device *dev)
{
	int ret = pm_device_runtime_get(dev);

	if (ret < 0) {
		LOG_ERR_PM_DEVICE_RUNTIME_GET(dev, ret);
	}
	return ret;
}

void lpspi_runtime_put(const struct device *dev)
{
	int ret = k_is_in_isr() ? pm_device_runtime_put_async(dev, K_NO_WAIT)
				: pm_device_runtime_put(dev);

	if (ret < 0) {
		LOG_ERR_PM_DEVICE_RUNTIME_PUT(dev, ret);
	}
}
#endif

#ifdef CONFIG_PM_DEVICE
#define LPSPI_PM_MAX_WAIT_CYCLES 10000

int lpspi_pm_start(const struct device *dev)
{
	struct lpspi_data *data = dev->data;
	int ret = 0;

	K_SPINLOCK(&data->pm.lock) {
		if (data->pm.suspended) {
			ret = -EACCES;
		} else if (data->pm.active) {
			ret = -EBUSY;
		} else {
			if (data->pm.held_config == NULL) {
				pm_policy_device_power_lock_get(dev);
				pm_device_busy_set(dev);
			}
			data->pm.active = true;
		}
	}
	if (ret != 0) {
		LOG_DBG("%s cannot start a transfer (%d)", dev->name, ret);
	}
	return ret;
}

bool lpspi_pm_active(const struct device *dev)
{
	struct lpspi_data *data = dev->data;
	bool active;

	K_SPINLOCK(&data->pm.lock) {
		active = data->pm.active;
	}
	return active;
}

void lpspi_pm_finish(const struct device *dev)
{
	struct lpspi_data *data = dev->data;
	bool put = false;

	K_SPINLOCK(&data->pm.lock) {
		if (data->pm.active) {
			data->pm.finishing = false;
			data->pm.active = false;
			if (data->pm.held_config == NULL) {
				put = data->pm.hold_ref;
				data->pm.hold_ref = false;
				pm_device_busy_clear(dev);
				pm_policy_device_power_lock_put(dev);
			}
		}
	}
	if (put) {
		lpspi_runtime_put(dev);
	}
}

#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
static int lpspi_deassert_held_gpio(const struct spi_cs_control *cs)
{
	int ret;

	k_busy_wait(cs->delay);
	ret = gpio_pin_set_dt(&cs->gpio, 0);
	if (ret != 0) {
		LOG_ERR("Failed to deassert held GPIO chip select (%d)", ret);
	}
	return ret;
}
#endif

int lpspi_assert_cs(const struct device *dev, const struct spi_config *owner)
{
	struct lpspi_data *data = dev->data;
	const struct spi_config *cfg = data->ctx.config;
	bool hold = (cfg->operation & SPI_HOLD_ON_CS) &&
		    (spi_cs_is_gpio(cfg) ||
		     SPI_OP_MODE_GET(cfg->operation) == SPI_OP_MODE_CONTROLLER);

#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
	const struct spi_cs_control *held = &data->pm.held_gpio;

	if (data->pm.held_config != NULL && held->cs_is_gpio &&
	    (!spi_cs_is_gpio(cfg) || held->gpio.port != cfg->cs.gpio.port ||
	     held->gpio.pin != cfg->cs.gpio.pin || held->gpio.dt_flags != cfg->cs.gpio.dt_flags)) {
		int ret = lpspi_deassert_held_gpio(held);

		if (ret != 0) {
			return ret;
		}
	}
#endif
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME) && hold && !data->pm.hold_ref) {
		/* Keep a separate reference after the transfer completes. */
		int ret = lpspi_runtime_get(dev);

		if (ret != 0) {
			return ret;
		}
		data->pm.hold_ref = true;
	}

	spi_context_cs_control(&data->ctx, true);
	data->pm.held_config = hold ? owner : NULL;
#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
	if (hold) {
		data->pm.held_gpio = cfg->cs;
	}
#endif
	return 0;
}

void lpspi_pm_abort(const struct device *dev)
{
	struct lpspi_data *data = dev->data;
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);

	base->IER = 0;
	base->DER = 0;
	lpspi_reset_hw(base);
	data->pm.configured = false;
#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
	if (data->pm.held_config != NULL && data->pm.held_gpio.cs_is_gpio) {
		if (lpspi_deassert_held_gpio(&data->pm.held_gpio) != 0) {
			return;
		}
	} else {
		_spi_context_cs_control(&data->ctx, false, true);
	}
#endif
	data->pm.held_config = NULL;
}

int lpspi_pm_action(const struct device *dev, enum pm_device_action action)
{
	struct lpspi_data *data = dev->data;
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);
	k_spinlock_key_t key;
	unsigned int cycles = LPSPI_PM_MAX_WAIT_CYCLES;
	int ret = 0;

	if (action == PM_DEVICE_ACTION_TURN_ON && !data->pm.initialized) {
		ret = lpspi_init_hw(dev);
		if (ret == 0) {
			data->pm.cfgr1 = base->CFGR1;
			data->pm.initialized = true;
			data->pm.power_lost = false;
		}
		return ret;
	}

	key = k_spin_lock(&data->pm.lock);
	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		if (data->pm.active || data->pm.held_config != NULL || !lpspi_is_idle(base)) {
			ret = -EBUSY;
			break;
		}
		base->CR &= ~LPSPI_CR_MEN_MASK;
		while (base->CR & LPSPI_CR_MEN_MASK) {
			if (cycles-- == 0) {
				base->CR |= LPSPI_CR_MEN_MASK;
				ret = -ETIMEDOUT;
				break;
			}
		}
		if (ret == 0) {
			base->IER = 0;
			base->DER = 0;
			data->pm.cfgr1 = base->CFGR1;
			data->pm.suspended = true;
		}
		break;
	case PM_DEVICE_ACTION_TURN_OFF:
		data->pm.suspended = true;
		data->pm.power_lost = true;
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		data->pm.restore_tcr = false;
		lpspi_reset_hw(base);
		base->CFGR1 = data->pm.cfgr1;
		if (base->CFGR1 != data->pm.cfgr1) {
			ret = -EIO;
			break;
		}
		if (data->pm.configured) {
			base->CCR = data->pm.ccr;
			base->CR = IS_ENABLED(CONFIG_DEBUG) ? LPSPI_CR_DBGEN_MASK : 0;
			data->pm.restore_tcr = true;
		}
		data->pm.power_lost = false;
		break;
	case PM_DEVICE_ACTION_RESUME:
		if (!data->pm.initialized || data->pm.power_lost) {
			ret = -EIO;
			break;
		}
		if (data->pm.configured) {
			lpspi_enable(base, true);
			if (!(base->CR & LPSPI_CR_MEN_MASK)) {
				ret = -EIO;
				break;
			}
			if (data->pm.restore_tcr) {
				/* TCR is a FIFO command and is only consumed with MEN set. */
				base->TCR = data->pm.tcr;
				while (tx_fifo_cur_len(base) != 0 && cycles != 0) {
					cycles--;
				}
				if (cycles == 0) {
					base->CR &= ~LPSPI_CR_MEN_MASK;
					base->CR |= LPSPI_CR_RTF_MASK;
					ret = -ETIMEDOUT;
					break;
				}
				data->pm.restore_tcr = false;
			}
		}
		data->pm.suspended = false;
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	k_spin_unlock(&data->pm.lock, key);
	if (ret == -EIO || ret == -ETIMEDOUT) {
		LOG_ERR("%s PM action %d failed (%d)", dev->name, action, ret);
	}
	return ret;
}

static int lpspi_pm_release(const struct device *dev, const struct spi_config *spi_cfg)
{
	struct lpspi_data *data = dev->data;
#ifdef CONFIG_MULTITHREADING
	struct spi_context *ctx = &data->ctx;
#endif
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);
	k_spinlock_key_t key = k_spin_lock(&data->pm.lock);
	const struct spi_config *held;
	bool unlock = false;
	int ret = 0;

	if (data->pm.active) {
		k_spin_unlock(&data->pm.lock, key);
		return -EBUSY;
	}

	held = data->pm.held_config;
#ifdef CONFIG_MULTITHREADING
	unlock = (spi_cfg->operation & SPI_LOCK_ON) && ctx->owner == spi_cfg &&
		 spi_context_configured(ctx, spi_cfg);
#endif
	if (held != NULL ? held != spi_cfg : !unlock) {
		k_spin_unlock(&data->pm.lock, key);
		LOG_DBG("%s release by a different SPI configuration", dev->name);
		return -EPERM;
	}
	data->pm.active = held != NULL;
	k_spin_unlock(&data->pm.lock, key);

	if (held != NULL) {
		unsigned int cycles = LPSPI_PM_MAX_WAIT_CYCLES;

		if (data->pm.configured && (base->CFGR1 & LPSPI_CFGR1_MASTER_MASK)) {
			base->TCR = data->pm.tcr;
			while (!lpspi_is_idle(base) && cycles != 0) {
				cycles--;
			}
			if (cycles == 0) {
				LOG_ERR("Timed out releasing LPSPI chip select");
				lpspi_pm_abort(dev);
				ret = -ETIMEDOUT;
			}
		}
#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
		if (ret == 0 && data->pm.held_gpio.cs_is_gpio) {
			ret = lpspi_deassert_held_gpio(&data->pm.held_gpio);
		}
#endif
		if (ret == 0) {
			data->pm.held_config = NULL;
		}
		lpspi_pm_finish(dev);
		if (ret != 0) {
			return ret;
		}
	}

	/* CS is already inactive; do not touch GPIO again after dropping the PM lock. */
#ifdef CONFIG_MULTITHREADING
	if (unlock) {
		ctx->owner = NULL;
		k_sem_give(&ctx->lock);
	}
#endif
	return ret;
}
#else
static int lpspi_pm_action(const struct device *dev, enum pm_device_action action)
{
	if (action == PM_DEVICE_ACTION_TURN_ON) {
		return lpspi_init_hw(dev);
	}

	return action == PM_DEVICE_ACTION_RESUME ? 0 : -ENOTSUP;
}
#endif

#if defined(CONFIG_SPI_NXP_LPSPI_DMA) || defined(CONFIG_SPI_NXP_LPSPI_RTIO_DMA)
void lpspi_pm_stop_dma(const struct device *dev, const struct device *tx_dev, uint32_t tx_channel,
		       const struct device *rx_dev, uint32_t rx_channel)
{
	if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);
		int tx_ret;
		int rx_ret;

		base->DER = 0;
		tx_ret = dma_stop(tx_dev, tx_channel);
		rx_ret = dma_stop(rx_dev, rx_channel);
		if (tx_ret != 0 || rx_ret != 0) {
			LOG_ERR("Failed to stop LPSPI DMA (TX %d, RX %d)", tx_ret, rx_ret);
		}
	}
}
#endif

int spi_lpspi_release(const struct device *dev, const struct spi_config *spi_cfg)
{
#ifdef CONFIG_PM_DEVICE
	if (dev->pm_base != NULL) {
		return lpspi_pm_release(dev, spi_cfg);
	}
#endif
	struct lpspi_data *data = dev->data;
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);

	/*
	 * lpspi_end_xfer() only clears TCR CONT/CONTC when SPI_HOLD_ON_CS is
	 * absent from the transfer's config, so that transfers within a
	 * HOLD_ON_CS transaction keep native (non-GPIO) CS asserted between
	 * spi_transceive() calls. But once the caller is done with the whole
	 * transaction and explicitly calls spi_release(), CS must actually be
	 * released - clear them here so native CS doesn't stay asserted
	 * indefinitely after a HOLD_ON_CS transaction.
	 */
	base->TCR = lpspi_read_tcr(base) & ~(LPSPI_TCR_CONT_MASK | LPSPI_TCR_CONTC_MASK);

	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static inline int lpspi_validate_xfer_args(const struct spi_config *spi_cfg)
{
	uint32_t word_size = SPI_WORD_SIZE_GET(spi_cfg->operation);
	uint32_t pcs = spi_cfg->peripheral;

	if (spi_cfg->operation & SPI_HALF_DUPLEX) {
		/* the IP DOES support half duplex, need to implement driver support */
		LOG_WRN("Half-duplex not supported");
		return -ENOTSUP;
	}

	if (word_size < 2 || (word_size % 32 == 1)) {
		/* Zephyr word size == hardware FRAME size (not word size)
		 * Max frame size: 4096 bits
		 *   (zephyr field is 6 bit wide for max 64 bit size, no need to check)
		 * Min frame size: 8 bits.
		 * Minimum hardware word size is 2. Since this driver is intended to work
		 * for 32 bit platforms, and 64 bits is max size, then only 33 and 1 are invalid.
		 */
		LOG_WRN("Word size %d not allowed", word_size);
		return -EINVAL;
	}

	if (pcs > LPSPI_CHIP_SELECT_COUNT - 1) {
		LOG_WRN("Peripheral %d select exceeds max %d", pcs, LPSPI_CHIP_SELECT_COUNT - 1);
		return -EINVAL;
	}

	return 0;
}

static uint8_t lpspi_calc_delay_scaler(uint32_t desired_delay_ns,
				       uint32_t prescaled_clock,
				       uint32_t min_cycles)
{
	uint64_t delay_cycles;

	/* calculates the number of functional clock cycles needed to achieve delay */
	delay_cycles = (uint64_t)prescaled_clock * desired_delay_ns;
	delay_cycles = DIV_ROUND_UP(delay_cycles, NSEC_PER_SEC);

	/* clamp to minimally possible cycles to avoid underflow */
	delay_cycles = MAX(delay_cycles, min_cycles);

	/* what the min_cycles parameter is about is that
	* PCSSCK and SCKPSC are +1 cycles of the programmed value,
	* while DBT is +2 cycles of the programmed value.
	* So this calculates the value to program to the register.
	*/
	delay_cycles -= min_cycles;

	/* Don't overflow */
	delay_cycles = MIN(delay_cycles, UINT8_MAX);

	return (uint8_t)delay_cycles;
}

/* returns CCR mask of the bits 8-31 */
static inline uint32_t lpspi_set_delays(const struct device *dev,
					const struct spi_config *spi_cfg,
					uint32_t prescaled_clock)
{
	const struct lpspi_config *config = dev->config;
	uint32_t val = 0;

	if (!spi_cs_is_gpio(spi_cfg)) {
		uint32_t lead_time_ns = config->pcs_sck_delay > 0 ?
					config->pcs_sck_delay : spi_cfg->cs.setup_ns;
		uint32_t lag_time_ns = config->sck_pcs_delay > 0 ?
					config->sck_pcs_delay : spi_cfg->cs.hold_ns;

		val |= LPSPI_CCR_PCSSCK(lpspi_calc_delay_scaler(lead_time_ns,
								prescaled_clock, 1)) |
		       LPSPI_CCR_SCKPCS(lpspi_calc_delay_scaler(lag_time_ns,
								prescaled_clock, 1));
	}

	uint16_t word_delay = config->transfer_delay > 0 ?
				(uint16_t)(config->transfer_delay & 0xFFFF) :
				spi_get_word_delay(spi_cfg);

	val |= LPSPI_CCR_DBT(lpspi_calc_delay_scaler(word_delay, prescaled_clock, 2));

	return val;
}

/* This is the equation for the sck frequency given a div and prescaler. */
static uint32_t lpspi_calc_sck_freq(uint32_t src_clk_hz, uint16_t sckdiv, uint8_t prescaler)
{
	return (uint32_t)(src_clk_hz / (TWO_EXP(prescaler) * (sckdiv + 2)));
}

static inline uint8_t lpspi_calc_best_div_for_prescaler(uint32_t src_clk_hz,
							uint8_t prescaler,
							uint32_t req_freq)
{
	uint64_t prescaled_req_freq = TWO_EXP(prescaler) * req_freq;
	uint64_t ratio;

	if (prescaled_req_freq == 0) {
		ratio = UINT8_MAX + 2;
	} else {
		ratio = DIV_ROUND_UP(src_clk_hz, prescaled_req_freq);
	}

	ratio = MAX(ratio, 2);
	ratio -= 2;
	ratio = MIN(ratio, UINT8_MAX);

	return (uint8_t)ratio;
}

/* This function configures the clock control register (CCR) for the desired frequency
 * It does a binary search for the optimal CCR divider and TCR prescaler.
 * The prescale_value parameter is changed to the best value of the prescaler,
 * for use in setting the TCR outside this function.
 * The return value is the mask of the CCR (bits 0-7) required to set SCKDIV for best result.
 */
static inline uint32_t lpspi_set_sckdiv(uint32_t desired_freq,
					uint32_t clock_freq, uint8_t *prescale_value)
{
	uint8_t best_prescaler = 0, best_div = 0;
	uint32_t best_freq = 0;

	for (int8_t prescaler = 7U; prescaler >= 0; prescaler--) {
		/* if maximum freq (div = 0) won't get better than what we got with
		 * previous prescaler, then we can fast path exit this loop.
		 */
		if (lpspi_calc_sck_freq(clock_freq, 0, prescaler) < best_freq) {
			break;
		}

		/* the algorithm approaches the desired freq from below intentionally,
		 * therefore the min is our previous best and the max is the desired.
		 */
		uint8_t new_div = lpspi_calc_best_div_for_prescaler(clock_freq, prescaler,
								    desired_freq);
		uint32_t new_freq = lpspi_calc_sck_freq(clock_freq, new_div, prescaler);

		if (new_freq >= best_freq && new_freq <= desired_freq) {
			best_div = new_div;
			best_freq = new_freq;
			best_prescaler = prescaler;
		}
	}

	*prescale_value = best_prescaler;

	return LPSPI_CCR_SCKDIV(best_div);
}

/* This function configures everything except the TCR and the clock scaler */
static void lpspi_basic_config(const struct device *dev, const struct spi_config *spi_cfg)
{
	const struct lpspi_config *config = dev->config;
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);
	uint32_t pcs_control_bit = 1 << (LPSPI_CFGR1_PCSPOL_SHIFT + spi_cfg->peripheral);
	uint32_t cfgr1_val = 0;

	if (spi_cfg->operation & SPI_CS_ACTIVE_HIGH) {
		cfgr1_val |= pcs_control_bit;
	} else {
		cfgr1_val &= ~pcs_control_bit;
	}

	if (SPI_OP_MODE_GET(spi_cfg->operation) == SPI_OP_MODE_CONTROLLER) {
		cfgr1_val |= LPSPI_CFGR1_MASTER_MASK;
	}

	if (config->tristate_output) {
		cfgr1_val |= LPSPI_CFGR1_OUTCFG_MASK;
	}

	cfgr1_val |= config->data_pin_config << LPSPI_CFGR1_PINCFG_SHIFT;

	base->CFGR1 = cfgr1_val;

	if (IS_ENABLED(CONFIG_DEBUG)) {
		/* DEBUG mode makes it so the lpspi does not keep
		 * running while debugger has halted the chip.
		 * This makes debugging spi transfers easier.
		 */
		base->CR |= LPSPI_CR_DBGEN_MASK;
	}
}

int lpspi_configure(const struct device *dev, const struct spi_config *spi_cfg)
{
	struct lpspi_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	bool already_configured = spi_context_configured(ctx, spi_cfg);
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);
	uint32_t word_size = SPI_WORD_SIZE_GET(spi_cfg->operation);
	uint32_t clock_freq = 0;
	uint32_t ccr = 0;
	uint32_t tcr;
	uint8_t prescaler = 0;
	int ret = 0;

#ifdef CONFIG_PM_DEVICE
	already_configured = already_configured && data->pm.configured;
#endif
	/* fast path to avoid reconfigure */
	/* TODO: Investigate alternative workaround for Erratum ERR050456 to avoid
	 * module reset before each transfer and reduce latency.
	 */
	if (already_configured && !IS_ENABLED(CONFIG_SPI_NXP_LPSPI_ERR050456)) {
		return 0;
	}

	ret = lpspi_validate_xfer_args(spi_cfg);
	if (ret) {
		return ret;
	}

	/* For the purpose of configuring the LPSPI, 8 is the minimum frame size for the hardware */
	word_size = MAX(word_size, 8);

	/* specific driver implementation should set up watermarks and interrupts.
	 * we reset them here to avoid any unexpected events during configuring.
	 */
	base->FCR = 0;
	base->IER = 0;

	/* this is workaround for ERR050456 */
	lpspi_reset_hw(base);

	/* Setting the baud rate requires module to be disabled. */
	lpspi_enable(base, false);

	data->ctx.config = spi_cfg;

	lpspi_basic_config(dev, spi_cfg);

	clock_freq = data->clock_freq;

	if (SPI_OP_MODE_GET(spi_cfg->operation) == SPI_OP_MODE_CONTROLLER) {
		uint32_t desired_sck_freq =
			MIN(spi_cfg->frequency, CONFIG_SPI_NXP_LPSPI_MAX_SCK_FREQUENCY);

		if (spi_cfg->frequency > CONFIG_SPI_NXP_LPSPI_MAX_SCK_FREQUENCY) {
			LOG_WRN("Requested frequency %d is higher than maximum %d, capping to max",
				spi_cfg->frequency, CONFIG_SPI_NXP_LPSPI_MAX_SCK_FREQUENCY);
		}

		/* sckdiv algorithm must run *before* delays are set in order to know prescaler */
		ccr |= lpspi_set_sckdiv(desired_sck_freq, clock_freq, &prescaler);
		ccr |= lpspi_set_delays(dev, spi_cfg, clock_freq / TWO_EXP(prescaler));

		/* note that not all bits of the register are readable on some platform,
		 * that's why we update it on one write
		 */
		base->CCR = ccr;
	}

	lpspi_enable(base, true);

	tcr = LPSPI_TCR_CPOL(!!(spi_cfg->operation & SPI_MODE_CPOL)) |
	      LPSPI_TCR_CPHA(!!(spi_cfg->operation & SPI_MODE_CPHA)) |
	      LPSPI_TCR_LSBF(!!(spi_cfg->operation & SPI_TRANSFER_LSB)) |
	      LPSPI_TCR_FRAMESZ(word_size - 1) |
	      LPSPI_TCR_PRESCALE(prescaler) | LPSPI_TCR_PCS(spi_cfg->peripheral);
	base->TCR = tcr;

	ret = lpspi_wait_tx_fifo_empty(dev);
#ifdef CONFIG_PM_DEVICE
	if (ret == 0) {
		data->pm.ccr = ccr;
		data->pm.tcr = tcr;
		data->pm.configured = true;
	} else if (dev->pm_base != NULL) {
		lpspi_pm_abort(dev);
	} else {
		data->pm.configured = false;
	}
#endif
	return ret;
}

static int lpspi_module_system_init(const struct device *dev)
{
	const struct lpspi_config *config = dev->config;

#if defined(LPSPI_CLOCKS) || defined(LPSPI_RSTS)
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);
#endif

#ifdef LPSPI_CLOCKS
	CLOCK_EnableClock(lpspi_get_clock(base));
#endif

	if (config->reset.dev != NULL) {
		int ret;

		if (!device_is_ready(config->reset.dev)) {
			LOG_ERR("reset controller not ready");
			return -ENODEV;
		}

		ret = reset_line_deassert_dt(&config->reset);
		if (ret != 0) {
			LOG_ERR("Failed to deassert reset line (%d)", ret);
			return ret;
		}
	} else {
#ifdef LPSPI_RSTS
		RESET_ReleasePeripheralReset(lpspi_get_reset(base));
#endif
	}

	return 0;
}

static int lpspi_init_hw(const struct device *dev)
{
	LPSPI_Type *base = (LPSPI_Type *)DEVICE_MMIO_NAMED_GET(dev, reg_base);
	const struct lpspi_config *config = dev->config;
	struct lpspi_data *data = dev->data;
	int err = 0;

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	if (config->clock_cfg != NULL) {
		err = clock_control_configure(config->clock_dev, config->clock_cfg,
					      NULL);
		if (err != 0) {
			LOG_ERR("Failed to configure clock source: %d", err);
			return err;
		}
	}

	err = clock_control_configure(config->clock_dev, config->clock_subsys, NULL);
	if (err != 0) {
		/* Check if error is due to lack of support */
		if (err != -ENOSYS) {
			/* Real error occurred */
			LOG_ERR("Failed to configure clock: %d", err);
			return err;
		}
	}

	err = lpspi_module_system_init(dev);
	if (err != 0) {
		return err;
	}

	data->major_version = (base->VERID & LPSPI_VERID_MAJOR_MASK) >> LPSPI_VERID_MAJOR_SHIFT;

	err = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (err) {
		LOG_ERR("Failed to apply default pinctrl state: %d", err);
		return err;
	}

	err = clock_control_get_rate(config->clock_dev, config->clock_subsys, &data->clock_freq);
	if (err) {
		LOG_ERR("Failed to get clock rate: %d", err);
		return err;
	}

	lpspi_reset_hw(base);
	if (config->init_controller) {
		/* Start with active-low native CS on the IRQ backend. */
		base->CFGR1 = (base->CFGR1 | LPSPI_CFGR1_MASTER_MASK) & ~LPSPI_CFGR1_PCSPOL_MASK;
	}

	return 0;
}

int spi_nxp_init_common(const struct device *dev)
{
	const struct lpspi_config *config = dev->config;
	struct lpspi_data *data = dev->data;
	int ret;

	DEVICE_MMIO_NAMED_MAP(dev, reg_base, K_MEM_CACHE_NONE | K_MEM_DIRECT_MAP);
	ret = spi_context_cs_configure_all(&data->ctx);
	if (ret < 0) {
		return ret;
	}

#ifdef CONFIG_PM_DEVICE
	data->pm.suspended = true;
#endif
	ret = pm_device_driver_init(dev, lpspi_pm_action);
	if (ret < 0) {
		return ret;
	}

	config->irq_config_func(dev);
	return 0;
}
