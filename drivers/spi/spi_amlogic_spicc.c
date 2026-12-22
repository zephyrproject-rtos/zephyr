/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_spicc

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(spi_aml_spicc, CONFIG_SPI_LOG_LEVEL);

#include "spi_context.h"
#include "spi_amlogic_spicc.h"

#define DEV_DATA(dev) ((struct spi_aml_spicc_data *)(dev)->data)
#define DEV_CFG(dev)  ((const struct spi_aml_spicc_config *)(dev)->config)

static int spi_aml_spicc_enable_clocks(const struct device *dev)
{
	const struct spi_aml_spicc_config *cfg = dev->config;
	int ret;

	ret = clock_control_on(cfg->clock_dev, cfg->bus_clock);
	if (ret != 0) {
		LOG_ERR("Failed to enable SPICC bus clock (%d)", ret);
		return ret;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->kernel_clock);
	if (ret != 0) {
		LOG_ERR("Failed to enable SPICC clock (%d)", ret);
		(void)clock_control_off(cfg->clock_dev, cfg->bus_clock);
		return ret;
	}

	return 0;
}

static int spi_aml_spicc_set_frequency(const struct spi_aml_spicc_config *cfg, uint32_t frequency,
				       uint32_t *enh_div)
{
	uint64_t target_rate;
	uint32_t module_rate;
	uint32_t sclk_hz;
	uint32_t divisor;
	uint32_t enh;
	int ret;

	if (frequency == 0U) {
		return -EINVAL;
	}

	/* Limit the requested functional clock to the divider's range. */
	target_rate = (uint64_t)frequency * SPICC_SCLK_FIXED_DIV * (SPICC_ENH_CLK_DIV_MAX + 1U);
	target_rate = MIN(target_rate, (uint64_t)UINT32_MAX);

	ret = clock_control_set_rate(
		cfg->clock_dev, cfg->kernel_clock,
		(clock_control_subsys_rate_t)UINT_TO_POINTER((uint32_t)target_rate));
	if (ret != 0) {
		LOG_ERR("Failed to set SPICC clock rate (%d)", ret);
		return ret;
	}

	ret = clock_control_get_rate(cfg->clock_dev, cfg->kernel_clock, &module_rate);
	if ((ret != 0) || (module_rate == 0U)) {
		LOG_ERR("Failed to read SPICC clock rate (%d)", ret);
		return (ret != 0) ? ret : -EIO;
	}

	/* Round up using the actual clock rate so SCLK does not exceed the request. */
	divisor = (uint32_t)DIV_ROUND_UP((uint64_t)module_rate,
					 (uint64_t)frequency * SPICC_SCLK_FIXED_DIV);
	enh = MAX(divisor, 1U) - 1U;
	if (enh > SPICC_ENH_CLK_DIV_MAX) {
		LOG_ERR("Functional clock %u Hz cannot reach %u Hz", module_rate, frequency);
		return -ERANGE;
	}

	*enh_div = enh;
	sclk_hz = module_rate / (SPICC_SCLK_FIXED_DIV * divisor);
	if (sclk_hz == 0U) {
		return -ERANGE;
	}

	LOG_DBG("clock %u Hz, requested %u Hz, enh div %u (%u Hz)", module_rate, frequency, enh,
		sclk_hz);

	return 0;
}

static bool spi_aml_spicc_config_matches(const struct spi_aml_spicc_data *data,
					 const struct spi_config *config)
{
	/* Clearing HOLD ends the selection after this transfer, not before it. */
	spi_operation_t changed = data->config.operation ^ config->operation;

	return data->ctx.config && data->caller == config &&
	       data->config.frequency == config->frequency &&
		   (changed & ~SPI_HOLD_ON_CS) == 0U &&
	       data->config.peripheral == config->peripheral
		   && !config->word_delay;
}

static int spi_aml_spicc_configure(const struct device *dev, const struct spi_config *spi_cfg,
				   uint32_t bits)
{
	const struct spi_aml_spicc_config *cfg = dev->config;
	struct spi_aml_spicc_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t enh_ctl0;

	if (SPI_OP_MODE_GET(spi_cfg->operation) != SPI_OP_MODE_CONTROLLER) {
		LOG_ERR("Only controller mode supported");
		return -ENOTSUP;
	}

	if ((spi_cfg->operation & (SPI_MODE_LOOP | SPI_TRANSFER_LSB | SPI_HALF_DUPLEX |
				   SPI_FRAME_FORMAT_TI | SPI_LINES_MASK)) || spi_cfg->word_delay) {
		return -ENOTSUP;
	}

	enh_ctl0 = sys_read32((mm_reg_t)&cfg->regs->enh_ctl0);
	if (!ctx->config || data->config.frequency != spi_cfg->frequency) {
		uint32_t enh_div;
		int ret;

		/* Invalidate the cached configuration before changing the clock rate. */
		ctx->config = NULL;
		ret = spi_aml_spicc_set_frequency(cfg, spi_cfg->frequency, &enh_div);
		if (ret != 0) {
			return ret;
		}

		enh_ctl0 &= ~SPICC_ENH_DATARATE_MASK;
		enh_ctl0 |= FIELD_PREP(SPICC_ENH_DATARATE_MASK, enh_div);
	}

	/* Disabling the controller here would disturb idle native CS lines. */
	sys_write32(0U, (mm_reg_t)&cfg->regs->periodreg);

	enh_ctl0 |= SPICC_ENH_DATARATE_EN;
	enh_ctl0 |=
		SPICC_ENH_MOSI_OEN | SPICC_ENH_CLK_OEN | SPICC_ENH_CS_OEN | SPICC_ENH_MAIN_CLK_AO;
	sys_write32(enh_ctl0, (mm_reg_t)&cfg->regs->enh_ctl0);

	sys_write32(SPICC_ENABLE | SPICC_MODE_MASTER |
			    ((spi_cfg->operation & SPI_MODE_CPOL) ? SPICC_POL : 0U) |
			    ((spi_cfg->operation & SPI_MODE_CPHA) ? SPICC_PHA : 0U) |
			    ((spi_cfg->peripheral << SPICC_CS_SHIFT) & SPICC_CS_MASK) |
			    ((bits - 1U) << SPICC_BIT_LENGTH_SHIFT),
		    (mm_reg_t)&cfg->regs->conreg);

	sys_write32(0U, (mm_reg_t)&cfg->regs->intreg);
	sys_write32(SPICC_STATREG_TC, (mm_reg_t)&cfg->regs->statreg);

	return 0;
}

static int spi_aml_spicc_validate_buffers(const struct spi_buf_set *set, uint8_t dfs, size_t budget)
{
	if (!set) {
		return 0;
	}
	if (set->count && !set->buffers) {
		return -EINVAL;
	}

	for (size_t i = 0; i < set->count; i++) {
		size_t len = set->buffers[i].len;

		if (len % dfs != 0U) {
			return -EINVAL;
		}
		if (len > budget) {
			return -ENOTSUP;
		}
		budget -= len;
	}

	return 0;
}

static inline void spi_aml_spicc_write_word(const struct spi_aml_spicc_config *cfg,
					    struct spi_context *ctx, uint8_t dfs)
{
	uint32_t word = 0U;

	if (spi_context_tx_buf_on(ctx)) {
		if (dfs == 1U) {
			word = *ctx->tx_buf;
		} else if (dfs == 2U) {
			word = UNALIGNED_GET((const uint16_t *)ctx->tx_buf);
		} else {
			word = UNALIGNED_GET((const uint32_t *)ctx->tx_buf);
		}
	}
	sys_write32(word, (mm_reg_t)&cfg->regs->txdata);
	spi_context_update_tx(ctx, dfs, 1U);
}

static inline void spi_aml_spicc_read_word(const struct spi_aml_spicc_config *cfg,
					   struct spi_context *ctx, uint8_t dfs)
{
	uint32_t word = sys_read32((mm_reg_t)&cfg->regs->rxdata);

	if (spi_context_rx_buf_on(ctx)) {
		if (dfs == 1U) {
			*ctx->rx_buf = (uint8_t)word;
		} else if (dfs == 2U) {
			UNALIGNED_PUT((uint16_t)word, (uint16_t *)ctx->rx_buf);
		} else {
			UNALIGNED_PUT(word, (uint32_t *)ctx->rx_buf);
		}
	}
	spi_context_update_rx(ctx, dfs, 1U);
}

/* Discard residual RX words and reject stale TX data before starting a new transfer. */
static int spi_aml_spicc_prepare_fifos(const struct spi_aml_spicc_config *cfg)
{
	const uint32_t timeout = k_us_to_cyc_ceil32(SPICC_RX_TIMEOUT_US);
	uint32_t start = k_cycle_get_32();
	uint32_t last_count = UINT32_MAX;
	uint32_t testreg;
	uint32_t statreg;

	for (;;) {
		uint32_t count;
		bool ready;

		testreg = sys_read32((mm_reg_t)&cfg->regs->testreg);
		statreg = sys_read32((mm_reg_t)&cfg->regs->statreg);
		count = FIELD_GET(SPICC_TEST_RXCNT_MASK, testreg);
		ready = (statreg & SPICC_STATREG_RX_READY) != 0U;

		if (!ready && count == 0U && !(testreg & SPICC_TEST_TXCNT_MASK)) {
			return 0;
		}

		/* With XCH idle, RXCNT must decrease before we discard another word. */
		if (ready && count != 0U && count < last_count) {
			(void)sys_read32((mm_reg_t)&cfg->regs->rxdata);
			last_count = count;
			continue;
		}

		if (k_cycle_get_32() - start >= timeout) {
			LOG_ERR("FIFO not empty: STATREG=0x%08x TESTREG=0x%08x", statreg, testreg);
			return -EIO;
		}
		k_busy_wait(1U);
	}
}

/* TC can precede RX readiness. Share one timeout across the burst. */
static int spi_aml_spicc_rx_fifo_drain(const struct spi_aml_spicc_config *cfg,
				       struct spi_context *ctx, uint32_t words, uint8_t dfs)
{
	const uint32_t timeout = k_us_to_cyc_ceil32(SPICC_RX_TIMEOUT_US);
	uint32_t start = k_cycle_get_32();

	for (uint32_t i = 0U; i < words; i++) {
		while (!(sys_read32((mm_reg_t)&cfg->regs->statreg) & SPICC_STATREG_RX_READY)) {
			if (k_cycle_get_32() - start >= timeout) {
				return -ETIMEDOUT;
			}
			k_busy_wait(1U);
		}

		spi_aml_spicc_read_word(cfg, ctx, dfs);
	}

	return 0;
}

static int spi_aml_spicc_cs_control(struct spi_aml_spicc_data *data, bool on)
{
	const struct spi_config *config = &data->config;
	int ret;

	if (data->cs_active == on || !spi_cs_is_gpio(config)) {
		return 0;
	}

	/* Propagate GPIO failures before starting XCH or marking CS inactive. */
	if (!on) {
		k_busy_wait(config->cs.delay);
	}
	ret = gpio_pin_set_dt(&config->cs.gpio, on);
	if (ret == 0) {
		data->cs_active = on;
		if (on) {
			k_busy_wait(config->cs.delay);
		}
	}

	return ret;
}

static void spi_aml_spicc_isr(const struct device *dev)
{
#ifdef DEVICE_DT_INST_ASSUME_ANY
	DEVICE_DT_INST_ASSUME_ANY(dev);
#endif

	const struct spi_aml_spicc_config *cfg = dev->config;
	struct spi_aml_spicc_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t intreg;
	uint32_t statreg;

	key = k_spin_lock(&data->irq_lock);

	intreg = sys_read32((mm_reg_t)&cfg->regs->intreg);
	statreg = sys_read32((mm_reg_t)&cfg->regs->statreg);

	if (!(intreg & SPICC_INTREG_TC_EN) || !(statreg & SPICC_STATREG_TC)) {
		goto out;
	}

	sys_write32(SPICC_STATREG_TC, (mm_reg_t)&cfg->regs->statreg);
	sys_write32(0U, (mm_reg_t)&cfg->regs->intreg);

	/* Each TC completes one burst of this synchronous transfer. */
	spi_context_complete(&data->ctx, dev, 0);

out:
	k_spin_unlock(&data->irq_lock, key);
}

static int spi_aml_spicc_resolve_cs(const struct device *dev, struct spi_config *config)
{
	const struct spi_aml_spicc_config *cfg = dev->config;
#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
	const struct spi_aml_spicc_data *data = dev->data;
	const struct spi_context *ctx = &data->ctx;
#endif

	if (config->peripheral > 3U) {
		return -EINVAL;
	}

#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
	/* Bus-only callers such as the shell omit the target's GPIO descriptor. */
	if (!spi_cs_is_gpio(config) && config->peripheral < ctx->num_cs_gpios) {
		uint32_t delay_ns = MAX(config->cs.setup_ns, config->cs.hold_ns);

		config->cs.gpio = ctx->cs_gpios[config->peripheral];
		config->cs.delay = DIV_ROUND_UP((uint64_t)delay_ns, NSEC_PER_USEC);
		config->cs.cs_is_gpio = true;
	}
#endif

	if (!spi_cs_is_gpio(config)) {
		return 0;
	}

	/* XCH also drives the selected hardware CS when using a GPIO. */
	if (!config->cs.gpio.port || (cfg->native_cs_mask & BIT(config->peripheral))) {
		return -ENOTSUP;
	}

	return gpio_is_ready_dt(&config->cs.gpio) ? 0 : -ENODEV;
}

static void spi_aml_spicc_abort(const struct spi_aml_spicc_config *cfg,
				struct spi_aml_spicc_data *data)
{
	k_spinlock_key_t key = k_spin_lock(&data->irq_lock);
	uint32_t conreg = sys_read32((mm_reg_t)&cfg->regs->conreg);

	sys_write32(0U, (mm_reg_t)&cfg->regs->intreg);
	sys_write32(0U, (mm_reg_t)&cfg->regs->conreg);
	sys_write32(SPICC_STATREG_TC, (mm_reg_t)&cfg->regs->statreg);

	/* Restore idle SCLK and native CS even after a GPIO transfer on a mixed bus. */
	conreg &= ~(SPICC_XCH | SPICC_SMC);
	sys_write32(conreg, (mm_reg_t)&cfg->regs->conreg);
	k_spin_unlock(&data->irq_lock, key);

	/* Discard a TC that raced the timeout before the interrupt was masked. */
	spi_context_clear_completion(&data->ctx);
	(void)spi_aml_spicc_prepare_fifos(cfg);
}

struct spi_aml_spicc_transfer {
	struct spi_config config;
	uint8_t dfs;
};

static int spi_aml_spicc_validate_transfer(const struct device *dev,
					   const struct spi_buf_set *tx_bufs,
					   const struct spi_buf_set *rx_bufs,
					   struct spi_aml_spicc_transfer *xfer)
{
	struct spi_config *spi_cfg = &xfer->config;
	uint32_t bits = SPI_WORD_SIZE_GET(spi_cfg->operation);
	size_t budget = SIZE_MAX;
	int rc;

	if (bits == 0U) {
		bits = 8U;
	}

	/* The controller supports 64-bit words, but the Zephyr SPI API cannot encode
	 * this word size.
	 */
	if (bits != 8U && bits != 16U && bits != 32U) {
		return -ENOTSUP;
	}

	xfer->dfs = bits / 8U;
	rc = spi_aml_spicc_resolve_cs(dev, spi_cfg);
	if (rc < 0) {
		return rc;
	}

	if (!spi_cs_is_gpio(spi_cfg)) {
		if ((spi_cfg->operation & (SPI_HOLD_ON_CS | SPI_CS_ACTIVE_HIGH)) ||
		    spi_cfg->cs.setup_ns || spi_cfg->cs.hold_ns) {
			return -ENOTSUP;
		}
		/* Native CS deasserts after XCH. Each direction must fit one burst. */
		budget = SPICC_TX_FIFO_CAPACITY * xfer->dfs;
	}

	rc = spi_aml_spicc_validate_buffers(tx_bufs, xfer->dfs, budget);
	if (rc < 0) {
		return rc;
	}

	return spi_aml_spicc_validate_buffers(rx_bufs, xfer->dfs, budget);
}

static bool spi_aml_spicc_gpio_cs_changed(const struct spi_config *prev,
					  const struct spi_config *next)
{
	const struct gpio_dt_spec *old_cs = &prev->cs.gpio;
	const struct gpio_dt_spec *new_cs = &next->cs.gpio;

	if (spi_cs_is_gpio(prev) != spi_cs_is_gpio(next)) {
		return true;
	}

	if (!spi_cs_is_gpio(next)) {
		return false;
	}

	return old_cs->port != new_cs->port || old_cs->pin != new_cs->pin ||
	       old_cs->dt_flags != new_cs->dt_flags;
}

static int spi_aml_spicc_configure_transfer(const struct device *dev,
					    const struct spi_config *spi_cfg,
					    const struct spi_aml_spicc_transfer *xfer)
{
	struct spi_aml_spicc_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	const struct spi_config *config = &xfer->config;
	const struct spi_cs_control *prev = &data->config.cs;
	bool gpio = spi_cs_is_gpio(config);
	bool cs_changed = spi_aml_spicc_gpio_cs_changed(&data->config, config);
	bool delay_changed =
		gpio && data->cs_active && !cs_changed && prev->delay != config->cs.delay;
	int rc;

	/* Release a held CS before changing the bus settings, CS line or timing. */
	if (!spi_aml_spicc_config_matches(data, spi_cfg) || cs_changed || delay_changed) {
		rc = spi_aml_spicc_cs_control(data, false);
		if (rc < 0) {
			return rc;
		}

		rc = spi_aml_spicc_configure(dev, config, xfer->dfs * 8U);
		if (rc < 0) {
			return rc;
		}
	}

	/* Explicit CS pins may be absent from the controller's cs-gpios list. */
	if (gpio && (cs_changed || !ctx->config)) {
		rc = gpio_pin_configure_dt(&config->cs.gpio, GPIO_OUTPUT_INACTIVE);
		if (rc < 0) {
			return rc;
		}
	}

	/* SPI_LOCK_ON identifies the caller by the original configuration pointer. */
	data->caller = spi_cfg;
	data->config = *config;
	ctx->config = &data->config;

	return 0;
}

static int spi_aml_spicc_transceive_one(const struct device *dev, uint32_t words, uint8_t dfs)
{
	const struct spi_aml_spicc_config *cfg = dev->config;
	struct spi_aml_spicc_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t conreg = sys_read32((mm_reg_t)&cfg->regs->conreg);
	int rc;

	conreg &= ~(SPICC_BURST_LENGTH_MASK | SPICC_XCH);
	conreg |= FIELD_PREP(SPICC_BURST_LENGTH_MASK, words - 1U);
	sys_write32(conreg, (mm_reg_t)&cfg->regs->conreg);

	for (uint32_t i = 0U; i < words; i++) {
		spi_aml_spicc_write_word(cfg, ctx, dfs);
	}

	sys_write32(SPICC_STATREG_TC, (mm_reg_t)&cfg->regs->statreg);
	sys_write32(SPICC_INTREG_TC_EN, (mm_reg_t)&cfg->regs->intreg);
	sys_write32(conreg | SPICC_XCH, (mm_reg_t)&cfg->regs->conreg);

	rc = spi_context_wait_for_completion(ctx);
	if (rc >= 0) {
		rc = spi_aml_spicc_rx_fifo_drain(cfg, ctx, words, dfs);
	}
	if (rc < 0) {
		spi_aml_spicc_abort(cfg, data);
	}

	return rc;
}

static int spi_aml_spicc_transceive(const struct device *dev, const struct spi_config *spi_cfg,
				    const struct spi_buf_set *tx_bufs,
				    const struct spi_buf_set *rx_bufs)
{
#ifdef DEVICE_DT_INST_ASSUME_ANY
	DEVICE_DT_INST_ASSUME_ANY(dev);
#endif

	struct spi_aml_spicc_data *data = DEV_DATA(dev);
	struct spi_context *ctx = &data->ctx;
	struct spi_aml_spicc_transfer xfer = {.config = *spi_cfg};
	size_t remaining;
	int rc;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	rc = spi_aml_spicc_validate_transfer(dev, tx_bufs, rx_bufs, &xfer);
	if (rc < 0) {
		return rc;
	}

	spi_context_lock(ctx, false, NULL, NULL, spi_cfg);

	rc = spi_aml_spicc_configure_transfer(dev, spi_cfg, &xfer);
	if (rc < 0) {
		goto out;
	}

	spi_context_buffers_setup(ctx, tx_bufs, rx_bufs, xfer.dfs);
	remaining = ctx->max_count / xfer.dfs;
	if (remaining == 0U) {
		goto out;
	}

	rc = spi_aml_spicc_prepare_fifos(dev->config);
	if (rc < 0) {
		goto out;
	}

	rc = spi_aml_spicc_cs_control(data, true);
	if (rc < 0) {
		goto out;
	}

	while (remaining != 0U) {
		uint32_t words = MIN(remaining, SPICC_TX_FIFO_CAPACITY);

		rc = spi_aml_spicc_transceive_one(dev, words, xfer.dfs);
		if (rc < 0) {
			break;
		}
		remaining -= words;
	}

out:
	if (rc < 0 || !(spi_cfg->operation & SPI_HOLD_ON_CS)) {
		int ret = spi_aml_spicc_cs_control(data, false);

		if (rc == 0) {
			rc = ret;
		}
	}

	if (rc < 0) {
		ctx->config = NULL;
		data->caller = NULL;
	}

	if (rc < 0 || !(spi_cfg->operation & SPI_LOCK_ON)) {
		spi_context_release(ctx, rc);
	}

	return rc;
}

static int spi_aml_spicc_release(const struct device *dev, const struct spi_config *spi_cfg)
{
#ifdef DEVICE_DT_INST_ASSUME_ANY
	DEVICE_DT_INST_ASSUME_ANY(dev);
#endif

	struct spi_aml_spicc_data *data = dev->data;
	int ret;

	/* The context stores a resolved copy, but the caller owns the original config. */
	if (!spi_cfg || !data->ctx.config || data->caller != spi_cfg ||
	    !(data->config.operation & (SPI_LOCK_ON | SPI_HOLD_ON_CS))) {
		return -EINVAL;
	}

	ret = spi_aml_spicc_cs_control(data, false);
	if (ret < 0) {
		return ret;
	}

	data->ctx.config = NULL;
	data->caller = NULL;
	if (data->config.operation & SPI_LOCK_ON) {
		spi_context_unlock_unconditionally(&data->ctx);
	}

	return 0;
}

static DEVICE_API(spi, spi_aml_spicc_api) = {
	.transceive = spi_aml_spicc_transceive,
	.release = spi_aml_spicc_release,
};

static void spi_aml_spicc_hw_init(const struct spi_aml_spicc_config *cfg)
{
	uint32_t enh_ctl0;

	/* Mask interrupts and acknowledge any pending TC before enabling the IRQ. */
	sys_write32(0U, (mm_reg_t)&cfg->regs->intreg);
	sys_write32(SPICC_STATREG_TC, (mm_reg_t)&cfg->regs->statreg);

	/* Drive native CS idle before pinctrl connects the pins, including on mixed buses. */
	sys_write32(SPICC_ENABLE | SPICC_MODE_MASTER, (mm_reg_t)&cfg->regs->conreg);
	enh_ctl0 = sys_read32((mm_reg_t)&cfg->regs->enh_ctl0);
	enh_ctl0 |= SPICC_ENH_CS_OEN | SPICC_ENH_MAIN_CLK_AO;
	sys_write32(enh_ctl0, (mm_reg_t)&cfg->regs->enh_ctl0);
}

static int spi_aml_spicc_init(const struct device *dev)
{
#ifdef DEVICE_DT_INST_ASSUME_ANY
	DEVICE_DT_INST_ASSUME_ANY(dev);
#endif

	const struct spi_aml_spicc_config *cfg = DEV_CFG(dev);
	struct spi_aml_spicc_data *data = DEV_DATA(dev);
	int ret;

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("SPICC clock controller not ready");
		return -ENODEV;
	}

	ret = spi_aml_spicc_enable_clocks(dev);
	if (ret != 0) {
		return ret;
	}

	spi_aml_spicc_hw_init(cfg);

	ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Failed to apply pinctrl default state (%d)", ret);
		goto disable_clocks;
	}

	ret = spi_context_cs_configure_all(&data->ctx);
	if (ret != 0) {
		LOG_ERR("Failed to configure chip select GPIO (%d)", ret);
		goto disable_clocks;
	}

	spi_context_unlock_unconditionally(&data->ctx);

	cfg->irq_config_func(dev);

	LOG_INF("SPICC initialized");

	return 0;

disable_clocks:
	(void)clock_control_off(cfg->clock_dev, cfg->kernel_clock);
	(void)clock_control_off(cfg->clock_dev, cfg->bus_clock);
	return ret;
}

#define SPI_AML_SPICC_IRQ_CONFIG_DEFINE(n)                                                         \
	static void spi_aml_spicc_irq_config_##n(const struct device *dev)                         \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), spi_aml_spicc_isr,          \
			    DEVICE_DT_INST_GET(n), DT_INST_IRQ(n, flags));                         \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}

/* Reserve only native lines assigned to enabled SPI targets. */
#define SPICC_NATIVE_CS_BIT(node)                                                                  \
	| (COND_CODE_1(DT_NODE_HAS_PROP(node, reg), \
		      (DT_SPI_DEV_HAS_CS_GPIOS(node) ? 0U : BIT(DT_REG_ADDR_RAW(node))), (0U)))

#define SPI_AML_SPICC_INIT(n)                                                                      \
	BUILD_ASSERT(                                                                              \
		DT_SAME_NODE(DT_INST_CLOCKS_CTLR_BY_IDX(n, 0), DT_INST_CLOCKS_CTLR_BY_IDX(n, 1)),  \
		"SPICC clocks must share a clock controller");                                     \
	SPI_AML_SPICC_IRQ_CONFIG_DEFINE(n)                                                         \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static struct spi_aml_spicc_data spicc_data_##n = {                                        \
		IF_ENABLED(CONFIG_MULTITHREADING, ( \
			SPI_CONTEXT_INIT_LOCK(spicc_data_##n, ctx), \
			SPI_CONTEXT_INIT_SYNC(spicc_data_##n, ctx), \
		))                                              \
				    SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(n), ctx)};         \
	static const struct spi_aml_spicc_config spicc_config_##n = {                              \
		.regs = (volatile spicc_regs_t *)DT_INST_REG_ADDR(n),                              \
		.irq_config_func = spi_aml_spicc_irq_config_##n,                                   \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                       \
		.native_cs_mask = 0U DT_INST_FOREACH_CHILD_STATUS_OKAY(n, SPICC_NATIVE_CS_BIT),    \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.bus_clock = UINT_TO_POINTER(DT_INST_CLOCKS_CELL_BY_IDX(n, 0, id)),                \
		.kernel_clock = UINT_TO_POINTER(DT_INST_CLOCKS_CELL_BY_IDX(n, 1, id)),             \
	};                                                                                         \
	SPI_DEVICE_DT_INST_DEFINE(n, spi_aml_spicc_init, NULL, &spicc_data_##n, &spicc_config_##n, \
				  POST_KERNEL, CONFIG_SPI_INIT_PRIORITY, &spi_aml_spicc_api)

DT_INST_FOREACH_STATUS_OKAY(SPI_AML_SPICC_INIT)
