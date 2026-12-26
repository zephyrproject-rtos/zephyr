/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_gxbb_spifc

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(spi_meson_spifc, CONFIG_SPI_LOG_LEVEL);

#include "spi_context.h"
#include "spi_rtio.h"

#define SPIFC_COMMAND     0x00U
#define SPIFC_CONTROL     0x08U
#define SPIFC_CLK         0x18U
#define SPIFC_TRANSFER    0x1cU
#define SPIFC_LENGTH      0x20U
#define SPIFC_PINS        0x2cU
#define SPIFC_STATE       0x30U
#define SPIFC_CACHE       0x40U
#define SPIFC_CACHE_BYTES 64U
#define SPIFC_REG_SIZE    (SPIFC_CACHE + SPIFC_CACHE_BYTES)

#define SPIFC_EXECUTE       ((uint32_t)BIT(18))
#define SPIFC_AHB_ACCESS    ((uint32_t)BIT(17))
#define SPIFC_WP_INACTIVE   ((uint32_t)BIT(21))
#define SPIFC_SAMPLE_OUTPUT ((uint32_t)BIT(0))
#define SPIFC_DATA_OUTPUT   ((uint32_t)BIT(27))
#define SPIFC_OUTPUT_BITS   ((uint32_t)GENMASK(25, 17))
#define SPIFC_KEEP_SELECTED ((uint32_t)BIT(30))
#define SPIFC_DISABLE_CS0   ((uint32_t)BIT(0))
#define SPIFC_UNUSED_CS     ((uint32_t)GENMASK(4, 1))
#define SPIFC_RESET         ((uint32_t)BIT(31))
#define SPIFC_FINISHED      ((uint32_t)BIT(4))

#define SPIFC_CLK_PRESCALE ((uint32_t)GENMASK(30, 18))
#define SPIFC_CLK_PERIOD   ((uint32_t)GENMASK(17, 12))
#define SPIFC_CLK_HIGH     ((uint32_t)GENMASK(11, 6))
#define SPIFC_CLK_LOW      ((uint32_t)GENMASK(5, 0))
#define SPIFC_PERIOD_MAX   64U
#define SPIFC_PRESCALE_MAX 8192U

#define SPIFC_TIMEOUT_MARGIN_US 1000U
#define SPIFC_BUSY_WAIT_US      100U

struct meson_spifc_config {
	DEVICE_MMIO_ROM;
	const struct device *clk_dev;
	clock_control_subsys_t clock_id;
	const struct pinctrl_dev_config *pinctrl;
	uint8_t overrun;
};

struct meson_spifc_data {
	DEVICE_MMIO_RAM;
	struct spi_context ctx;
};

static void meson_spifc_reset(mm_reg_t base)
{
	sys_write32(sys_read32(base + SPIFC_CONTROL) & ~SPIFC_AHB_ACCESS, base + SPIFC_CONTROL);
	sys_write32(SPIFC_UNUSED_CS | SPIFC_DISABLE_CS0, base + SPIFC_PINS);
	sys_write32(SPIFC_RESET, base + SPIFC_STATE);
	(void)sys_read32(base + SPIFC_STATE);
	sys_write32(0U, base + SPIFC_STATE);
	/* Only APB transfers, with native CS0 and inactive WP. */
	sys_write32(SPIFC_WP_INACTIVE, base + SPIFC_CONTROL);
	sys_write32(SPIFC_UNUSED_CS, base + SPIFC_PINS);
	sys_write32(SPIFC_DATA_OUTPUT | SPIFC_SAMPLE_OUTPUT, base + SPIFC_TRANSFER);
	(void)sys_read32(base + SPIFC_TRANSFER);
}

static int meson_spifc_configure(const struct device *dev, const struct spi_config *config,
				 uint32_t *frequency)
{
	const struct meson_spifc_config *cfg = dev->config;
	uint32_t input_rate, total_div, prescale, period;
	uint64_t divider;
	int ret;

	ret = clock_control_get_rate(cfg->clk_dev, cfg->clock_id, &input_rate);
	if (ret != 0) {
		return ret;
	}

	/* Round up each divider to not exceed the peripheral's maximum rate. */
	divider = DIV_ROUND_UP((uint64_t)input_rate, (uint64_t)config->frequency);
	if (divider > SPIFC_PERIOD_MAX * SPIFC_PRESCALE_MAX) {
		return -EINVAL;
	}

	total_div = (uint32_t)divider;
	prescale = max(1U, DIV_ROUND_UP(total_div, SPIFC_PERIOD_MAX));
	period = max(2U, DIV_ROUND_UP(total_div, prescale));
	*frequency = input_rate / (prescale * period);
	if (*frequency == 0U) {
		return -EINVAL;
	}

	sys_write32(FIELD_PREP(SPIFC_CLK_PRESCALE, prescale - 1U) |
			    FIELD_PREP(SPIFC_CLK_PERIOD, period - 1U) |
			    FIELD_PREP(SPIFC_CLK_HIGH, period / 2U - 1U) |
			    FIELD_PREP(SPIFC_CLK_LOW, period - 1U),
		    DEVICE_MMIO_GET(dev) + SPIFC_CLK);

	return 0;
}

static int meson_spifc_chunk(const struct device *dev, const uint8_t *tx, uint8_t *rx, uint32_t len,
			     bool keep_cs, uint32_t timeout_us)
{
	const struct meson_spifc_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint8_t buffer[SPIFC_CACHE_BYTES];
	uint32_t pins = SPIFC_UNUSED_CS;
#ifdef CONFIG_SYS_CLOCK_EXISTS
	k_timepoint_t end;
	uint32_t spins = 0U;
#endif /* CONFIG_SYS_CLOCK_EXISTS */

	/* The cache accepts 32-bit accesses only, including a partial final word. */
	memset(buffer, cfg->overrun, sizeof(buffer));
	if (tx != NULL) {
		memcpy(buffer, tx, len);
	}
	for (uint32_t i = 0U; i < len; i += 4U) {
		sys_write32(sys_get_le32(&buffer[i]), base + SPIFC_CACHE + i);
	}

	if (keep_cs) {
		pins |= SPIFC_KEEP_SELECTED;
	}
	sys_write32(pins, base + SPIFC_PINS);
	sys_write32(FIELD_PREP(SPIFC_OUTPUT_BITS, len * 8U - 1U), base + SPIFC_LENGTH);
	sys_write32(0U, base + SPIFC_STATE);
	sys_write32(SPIFC_EXECUTE, base + SPIFC_COMMAND);

#ifdef CONFIG_SYS_CLOCK_EXISTS
	end = sys_timepoint_calc(K_USEC(timeout_us));
#endif /* CONFIG_SYS_CLOCK_EXISTS */
	while ((sys_read32(base + SPIFC_STATE) & SPIFC_FINISHED) == 0U) {
#ifdef CONFIG_SYS_CLOCK_EXISTS
		if (sys_timepoint_expired(end)) {
			break;
		}
		if (IS_ENABLED(CONFIG_MULTITHREADING) && spins >= SPIFC_BUSY_WAIT_US &&
		    k_can_yield()) {
			k_usleep(10);
			continue;
		}
		spins++;
#else
		/* Without a system clock, bound the number of polling iterations. */
		if (timeout_us == 0U) {
			break;
		}
		timeout_us--;
#endif /* CONFIG_SYS_CLOCK_EXISTS */
		k_busy_wait(1U);
	}

	if ((sys_read32(base + SPIFC_STATE) & SPIFC_FINISHED) == 0U) {
		/* Abort the transaction and release CS after a partial transfer. */
		meson_spifc_reset(base);
		LOG_ERR("Transfer timed out");
		return -ETIMEDOUT;
	}

	if (rx != NULL) {
		for (uint32_t i = 0U; i < len; i += 4U) {
			sys_put_le32(sys_read32(base + SPIFC_CACHE + i), &buffer[i]);
		}
		memcpy(rx, buffer, len);
	}

	return 0;
}

static bool meson_spifc_valid_buffers(const struct spi_buf_set *bufs)
{
	size_t total = 0U;

	if (bufs == NULL) {
		return true;
	}
	if (bufs->count != 0U && bufs->buffers == NULL) {
		return false;
	}
	for (size_t i = 0U; i < bufs->count; i++) {
		if (bufs->buffers[i].len > SIZE_MAX - total) {
			return false;
		}
		total += bufs->buffers[i].len;
	}

	return true;
}

static int meson_spifc_transceive(const struct device *dev, const struct spi_config *config,
				  const struct spi_buf_set *tx_bufs,
				  const struct spi_buf_set *rx_bufs)
{
	struct meson_spifc_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t frequency, timeout_us;
	int ret;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (config == NULL || config->frequency == 0U || !meson_spifc_valid_buffers(tx_bufs) ||
	    !meson_spifc_valid_buffers(rx_bufs)) {
		return -EINVAL;
	}

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	if (config->operation != SPI_WORD_SET(8U) || config->peripheral != 0U ||
	    spi_cs_is_gpio(config) || config->cs.setup_ns != 0U || config->cs.hold_ns != 0U ||
	    config->word_delay != 0U) {
		return -ENOTSUP;
	}

	spi_context_lock(ctx, false, NULL, NULL, config);
	ctx->config = config;
	ret = meson_spifc_configure(dev, config, &frequency);
	if (ret != 0) {
		goto out;
	}
	/* A full cache transfer plus allowance for controller state transitions. */
	timeout_us = DIV_ROUND_UP(SPIFC_CACHE_BYTES * 8U * USEC_PER_SEC, frequency) +
		     SPIFC_TIMEOUT_MARGIN_US;
	spi_context_buffers_setup(ctx, tx_bufs, rx_bufs, 1U);

	while (spi_context_tx_on(ctx) || spi_context_rx_on(ctx)) {
		size_t chunk =
			min(spi_context_max_continuous_chunk(ctx), (size_t)SPIFC_CACHE_BYTES);
		uint32_t len = (uint32_t)chunk;
		const uint8_t *tx = ctx->tx_buf;
		uint8_t *rx = ctx->rx_buf;

		spi_context_update_tx(ctx, 1U, len);
		spi_context_update_rx(ctx, 1U, len);
		ret = meson_spifc_chunk(dev, tx, rx, len,
					spi_context_tx_on(ctx) || spi_context_rx_on(ctx),
					timeout_us);
		if (ret != 0) {
			break;
		}
	}

out:
	spi_context_release(ctx, ret);
	return ret;
}

static int meson_spifc_release(const struct device *dev, const struct spi_config *config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);
	ARG_UNUSED(config);

	return -ENOTSUP;
}

static int meson_spifc_init(const struct device *dev)
{
	const struct meson_spifc_config *cfg = dev->config;
	struct meson_spifc_data *data = dev->data;
	bool clk_enabled = false;
	int ret;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!device_is_ready(cfg->clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clk_dev);
		return -ENODEV;
	}

	if (clock_control_get_status(cfg->clk_dev, cfg->clock_id) != CLOCK_CONTROL_STATUS_ON) {
		ret = clock_control_on(cfg->clk_dev, cfg->clock_id);
		if (ret != 0 && ret != -EALREADY) {
			LOG_ERR("Failed to enable input clock: %d", ret);
			return ret;
		}
		clk_enabled = (ret == 0);
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	meson_spifc_reset(DEVICE_MMIO_GET(dev));
	ret = pinctrl_apply_state(cfg->pinctrl, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("Failed to configure pins: %d", ret);
		if (clk_enabled) {
			int clk_ret = clock_control_off(cfg->clk_dev, cfg->clock_id);

			if (clk_ret != 0 && clk_ret != -EALREADY) {
				LOG_ERR("Failed to disable input clock: %d", clk_ret);
			}
		}
		return ret;
	}

	spi_context_unlock_unconditionally(&data->ctx);
	return 0;
}

static DEVICE_API(spi, meson_spifc_api) = {
	.transceive = meson_spifc_transceive,
	.release = meson_spifc_release,
#ifdef CONFIG_SPI_RTIO
	.iodev_submit = spi_rtio_iodev_default_submit,
#endif /* CONFIG_SPI_RTIO */
};

#define MESON_SPIFC_DEFAULT_FIRST(inst)                                                            \
	COND_CODE_1(DT_INST_PINCTRL_HAS_NAME(inst, default),                                       \
		    (IS_EQ(DT_INST_PINCTRL_NAME_TO_IDX(inst, default), 0)), (0))

#define MESON_SPIFC_DEVICE_DEFINE(inst)                                                            \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
	static const struct meson_spifc_config meson_spifc_config_##inst = {                       \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(inst)),                                           \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                               \
		.clock_id = UINT_TO_POINTER(DT_INST_CLOCKS_CELL(inst, id)),                        \
		.pinctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                   \
		.overrun = (uint8_t)DT_INST_PROP_OR(inst, overrun_character, 0),                   \
	};                                                                                         \
	static struct meson_spifc_data meson_spifc_data_##inst =                                   \
		COND_CODE_1(CONFIG_MULTITHREADING,                                                 \
			    ({SPI_CONTEXT_INIT_LOCK(meson_spifc_data_##inst, ctx)}), ({0}));       \
	SPI_DEVICE_DT_INST_DEFINE(inst, meson_spifc_init, NULL, &meson_spifc_data_##inst,          \
				  &meson_spifc_config_##inst, POST_KERNEL,                         \
				  CONFIG_SPI_INIT_PRIORITY, &meson_spifc_api);

#define MESON_SPIFC_DEFINE(inst)                                                                   \
	BUILD_ASSERT(DT_INST_REG_SIZE(inst) >= SPIFC_REG_SIZE,                                     \
		     "SPIFC register window is too small");                                        \
	BUILD_ASSERT(DT_INST_PHA_HAS_CELL_AT_IDX(inst, clocks, 0, id),                             \
		     "SPIFC input clock requires an id specifier");                                \
	BUILD_ASSERT(MESON_SPIFC_DEFAULT_FIRST(inst),                                              \
		     "SPIFC requires default as the first pinctrl state");                         \
	IF_ENABLED(MESON_SPIFC_DEFAULT_FIRST(inst), (MESON_SPIFC_DEVICE_DEFINE(inst)))

DT_INST_FOREACH_STATUS_OKAY(MESON_SPIFC_DEFINE)
