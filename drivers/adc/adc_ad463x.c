/*
 * Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * AD4630 / AD4631 / AD4632 dual-channel SAR ADC (16, 20 and 24-bit grades), captured through an AXI
 * SPI Engine offload (PWMGEN CNV/trigger -> SPI Engine -> AXI DMAC -> memory).
 */

#define DT_DRV_COMPAT adi_ad463x

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/ad463x.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi/spi_adi_axi_spi_engine.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(adc_ad463x, CONFIG_ADC_LOG_LEVEL);

/* Register configuration mode entry: a read of this address. */
#define AD463X_REG_ACCESS        0x2000
#define AD463X_REG_SCRATCH_PAD   0x0A
#define AD463X_REG_EXIT_CFG_MODE 0x14
#define AD463X_REG_MODES         0x20

#define AD463X_LANE_MODE_MSK     GENMASK(7, 6)
#define AD463X_OUT_DATA_MODE_MSK GENMASK(2, 0)
#define AD463X_EXIT_CFG_MODE     BIT(0)

#define AD463X_REG_READ        BIT(7)
#define AD463X_REG_ADDR_HI_MSK GENMASK(6, 0)

#define AD463X_SCRATCH_TEST 0xAA

/* tCNVH minimum */
#define AD463X_CNV_HIGH_NS 10

/* Frames per ADC API capture; the buffer is a whole number of cache lines. */
#define AD463X_ADC_CHUNK_FRAMES 64

/* Per-channel sample word layout of the configured output mode. */
struct ad463x_out_mode {
	uint8_t reg;
	uint8_t word_bits;
	uint8_t shift;
	uint8_t real_bits;
};

struct ad463x_config {
	struct spi_dt_spec bus;
	const struct device *dmac;
	const struct device *clkgen;
	struct pwm_dt_spec trigger;
	struct pwm_dt_spec cnv;
	struct gpio_dt_spec reset_gpio;
	uint32_t dma_channel;
	uint32_t clkgen_rate_hz;
	uint8_t lanes;
	uint8_t lane_mode;
	struct ad463x_out_mode mode;
	uint8_t cs;
};

struct ad463x_data {
	struct k_mutex lock;
	struct k_sem dma_done;
	int dma_status;
	uint32_t chunk[AD463X_ADC_CHUNK_FRAMES * 2] __aligned(64);
};

#ifdef CONFIG_DCACHE_LINE_SIZE
BUILD_ASSERT(CONFIG_DCACHE_LINE_SIZE <= 64,
	     "chunk buffer alignment assumes a cache line of at most 64 bytes");
#endif

static const struct ad463x_out_mode *ad463x_mode(const struct device *dev)
{
	const struct ad463x_config *cfg = dev->config;

	return &cfg->mode;
}

static void ad463x_dma_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
			  int status)
{
	struct ad463x_data *data = user_data;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if (status != DMA_STATUS_BLOCK) {
		data->dma_status = status;
		k_sem_give(&data->dma_done);
	}
}

static int ad463x_reg_read(const struct device *dev, uint16_t reg, uint8_t *val)
{
	const struct ad463x_config *cfg = dev->config;
	uint8_t tx[3] = {AD463X_REG_READ | ((reg >> 8) & AD463X_REG_ADDR_HI_MSK), (uint8_t)reg, 0};
	uint8_t rx[3];
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf rx_buf = {.buf = rx, .len = sizeof(rx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
	int ret;

	ret = spi_transceive_dt(&cfg->bus, &tx_set, &rx_set);
	if (ret == 0) {
		*val = rx[2];
	}
	return ret;
}

static int ad463x_reg_write(const struct device *dev, uint16_t reg, uint8_t val)
{
	const struct ad463x_config *cfg = dev->config;
	uint8_t tx[3] = {(reg >> 8) & AD463X_REG_ADDR_HI_MSK, (uint8_t)reg, val};
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};

	return spi_transceive_dt(&cfg->bus, &tx_set, NULL);
}

static int ad463x_setup_chip(const struct device *dev)
{
	const struct ad463x_config *cfg = dev->config;
	uint8_t val;
	int ret;

	if (cfg->reset_gpio.port != NULL) {
		ret = gpio_pin_configure_dt(&cfg->reset_gpio, GPIO_OUTPUT_ACTIVE);
		if (ret) {
			return ret;
		}
		k_msleep(10);
		ret = gpio_pin_set_dt(&cfg->reset_gpio, 0);
		if (ret) {
			return ret;
		}
		k_msleep(10);
	}

	ret = ad463x_reg_read(dev, AD463X_REG_ACCESS, &val);
	if (ret) {
		return ret;
	}

	ret = ad463x_reg_write(dev, AD463X_REG_SCRATCH_PAD, AD463X_SCRATCH_TEST);
	if (ret) {
		return ret;
	}
	ret = ad463x_reg_read(dev, AD463X_REG_SCRATCH_PAD, &val);
	if (ret) {
		return ret;
	}
	if (val != AD463X_SCRATCH_TEST) {
		LOG_ERR("scratchpad read 0x%02x, expected 0x%02x", val, AD463X_SCRATCH_TEST);
		return -ENODEV;
	}

	val = FIELD_PREP(AD463X_LANE_MODE_MSK, cfg->lane_mode) |
	      FIELD_PREP(AD463X_OUT_DATA_MODE_MSK, ad463x_mode(dev)->reg);
	ret = ad463x_reg_write(dev, AD463X_REG_MODES, val);
	if (ret) {
		return ret;
	}

	return ad463x_reg_write(dev, AD463X_REG_EXIT_CFG_MODE, AD463X_EXIT_CFG_MODE);
}

static int ad463x_pwm_start(const struct pwm_dt_spec *spec)
{
	uint64_t cps;
	uint32_t period;
	uint32_t pulse;
	int ret;

	ret = pwm_get_cycles_per_sec(spec->dev, spec->channel, &cps);
	if (ret) {
		return ret;
	}
	period = (uint32_t)DIV_ROUND_UP((uint64_t)spec->period * cps, NSEC_PER_SEC);
	pulse = (uint32_t)DIV_ROUND_UP((uint64_t)AD463X_CNV_HIGH_NS * cps, NSEC_PER_SEC);
	if (pulse >= period) {
		return -EINVAL;
	}

	return pwm_set_cycles(spec->dev, spec->channel, period, pulse, spec->flags);
}

static void ad463x_pwm_stop(const struct ad463x_config *cfg)
{
	(void)pwm_set_cycles(cfg->trigger.dev, cfg->trigger.channel, 0, 0, cfg->trigger.flags);
	(void)pwm_set_cycles(cfg->cnv.dev, cfg->cnv.channel, 0, 0, cfg->cnv.flags);
}

/* Capture @p frames frames into @p buf; caller holds the lock. */
static int ad463x_capture(const struct device *dev, uint32_t *buf, uint32_t frames)
{
	const struct ad463x_config *cfg = dev->config;
	struct ad463x_data *data = dev->data;
	const struct ad463x_out_mode *mode = ad463x_mode(dev);
	uint32_t bytes = frames * AD463X_FRAME_BYTES;
	uint32_t commands[] = {
		SPI_ENGINE_CMD_BUILD_CONFIG_CLK_DIV(0),
		SPI_ENGINE_CMD_BUILD_CONFIG_XFER_BITS(mode->word_bits / cfg->lanes),
		SPI_ENGINE_CMD_BUILD_ASSERT((uint8_t)~BIT(cfg->cs)),
		SPI_ENGINE_CMD_BUILD_READ_N_WORDS(1),
		SPI_ENGINE_CMD_BUILD_CS_HIGH,
	};
	struct spi_engine_offload_msg msg = {
		.commands = commands,
		.num_commands = ARRAY_SIZE(commands),
	};
	struct dma_block_config block = {
		.dest_address = (uint32_t)(uintptr_t)buf,
		.block_size = bytes,
	};
	struct dma_config dma_cfg = {
		.channel_direction = PERIPHERAL_TO_MEMORY,
		.block_count = 1,
		.head_block = &block,
		.dma_callback = ad463x_dma_cb,
		.user_data = data,
	};
	uint32_t timeout_ms;
	int ret;
	int ret2;

	timeout_ms = (uint32_t)DIV_ROUND_UP((uint64_t)frames * cfg->cnv.period, NSEC_PER_MSEC);
	timeout_ms = timeout_ms * 4 + 10;

	sys_cache_data_flush_and_invd_range(buf, bytes);
	k_sem_reset(&data->dma_done);

	ret = spi_engine_offload_load(cfg->bus.bus, &msg);
	if (ret) {
		return ret;
	}
	ret = dma_config(cfg->dmac, cfg->dma_channel, &dma_cfg);
	if (ret) {
		return ret;
	}
	ret = dma_start(cfg->dmac, cfg->dma_channel);
	if (ret) {
		goto out_dma;
	}

	/*
	 * Let CNV and trigger settle before the offload starts reading, so that
	 * frame 0 is on the conversion grid like every other frame.
	 */
	ret = ad463x_pwm_start(&cfg->cnv);
	if (ret == 0) {
		ret = ad463x_pwm_start(&cfg->trigger);
	}
	if (ret) {
		ad463x_pwm_stop(cfg);
		goto out_dma;
	}
	k_busy_wait(DIV_ROUND_UP(2 * cfg->cnv.period, NSEC_PER_USEC));

	ret = spi_engine_offload_enable(cfg->bus.bus, true);
	if (ret) {
		ad463x_pwm_stop(cfg);
		goto out_dma;
	}

	if (k_sem_take(&data->dma_done, K_MSEC(timeout_ms)) != 0) {
		LOG_ERR("capture of %u frames timed out", frames);
		ret = -ETIMEDOUT;
	} else if (data->dma_status < 0) {
		ret = data->dma_status;
	}

	ad463x_pwm_stop(cfg);
	ret2 = spi_engine_offload_enable(cfg->bus.bus, false);
	if (ret == 0) {
		ret = ret2;
	}
out_dma:
	dma_stop(cfg->dmac, cfg->dma_channel);
	if (ret == 0) {
		sys_cache_data_invd_range(buf, bytes);
	}
	return ret;
}

ssize_t ad463x_read_buffer(const struct device *dev, void *buf, size_t len)
{
	struct ad463x_data *data = dev->data;
	size_t line = sys_cache_data_line_size_get();
	size_t frames = MIN(len / AD463X_FRAME_BYTES, UINT16_MAX);
	int ret;

	if (frames == 0) {
		return -EINVAL;
	}
	if (line != 0 && (((uintptr_t)buf % line) != 0 || (len % line) != 0)) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = ad463x_capture(dev, buf, frames);
	k_mutex_unlock(&data->lock);

	return ret ? ret : (ssize_t)(frames * AD463X_FRAME_BYTES);
}

int32_t ad463x_raw_to_code(const struct device *dev, uint32_t word)
{
	const struct ad463x_out_mode *mode = ad463x_mode(dev);

	return sign_extend(word >> mode->shift, mode->real_bits - 1);
}

uint8_t ad463x_get_real_bits(const struct device *dev)
{
	return ad463x_mode(dev)->real_bits;
}

static int ad463x_channel_setup(const struct device *dev, const struct adc_channel_cfg *ch)
{
	ARG_UNUSED(dev);

	if (ch->channel_id > 1 || !ch->differential) {
		return -EINVAL;
	}
	if (ch->gain != ADC_GAIN_1 || ch->reference != ADC_REF_EXTERNAL0 ||
	    ch->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		return -ENOTSUP;
	}
	return 0;
}

static int ad463x_read(const struct device *dev, const struct adc_sequence *seq)
{
	struct ad463x_data *data = dev->data;
	uint32_t total;
	uint32_t done = 0;
	int32_t *out = seq->buffer;
	int n_ch = POPCOUNT(seq->channels);
	int ret = 0;

	if (seq->channels == 0 || (seq->channels & ~BIT_MASK(2)) != 0) {
		return -EINVAL;
	}
	if (seq->resolution != ad463x_get_real_bits(dev)) {
		return -EINVAL;
	}
	if (seq->oversampling != 0 || seq->calibrate) {
		return -ENOTSUP;
	}
	if (seq->options != NULL &&
	    (seq->options->callback != NULL || seq->options->interval_us != 0)) {
		return -ENOTSUP;
	}

	total = 1U + (seq->options != NULL ? seq->options->extra_samplings : 0U);
	if (seq->buffer_size < (size_t)total * n_ch * sizeof(int32_t)) {
		return -ENOMEM;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	while (done < total) {
		uint32_t n = MIN(total - done, AD463X_ADC_CHUNK_FRAMES);

		ret = ad463x_capture(dev, data->chunk, AD463X_ADC_CHUNK_FRAMES);
		if (ret) {
			break;
		}
		for (uint32_t i = 0; i < n; i++) {
			for (int c = 0; c < 2; c++) {
				if (seq->channels & BIT(c)) {
					*out++ = ad463x_raw_to_code(dev, data->chunk[2 * i + c]);
				}
			}
		}
		done += n;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int ad463x_read_async(const struct device *dev, const struct adc_sequence *seq,
			     struct k_poll_signal *async)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(seq);
	ARG_UNUSED(async);

	return -ENOTSUP;
}
#endif

static DEVICE_API(adc, ad463x_api) = {
	.channel_setup = ad463x_channel_setup,
	.read = ad463x_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = ad463x_read_async,
#endif
};

static int ad463x_init(const struct device *dev)
{
	const struct ad463x_config *cfg = dev->config;
	struct ad463x_data *data = dev->data;
	int ret;

	k_mutex_init(&data->lock);
	k_sem_init(&data->dma_done, 0, 1);

	if (!spi_is_ready_dt(&cfg->bus) || !device_is_ready(cfg->dmac) ||
	    !device_is_ready(cfg->clkgen) || !pwm_is_ready_dt(&cfg->trigger) ||
	    !pwm_is_ready_dt(&cfg->cnv) ||
	    (cfg->reset_gpio.port != NULL && !gpio_is_ready_dt(&cfg->reset_gpio))) {
		return -ENODEV;
	}

	ret = clock_control_set_rate(cfg->clkgen, CLOCK_CONTROL_SUBSYS_ALL,
				     (clock_control_subsys_rate_t)(uintptr_t)cfg->clkgen_rate_hz);
	if (ret) {
		LOG_ERR("clkgen set_rate failed (%d)", ret);
		return ret;
	}

	ret = ad463x_setup_chip(dev);
	if (ret) {
		LOG_ERR("chip setup failed (%d)", ret);
	}
	return ret;
}

#define AD463X_LANES(n) BIT(DT_INST_ENUM_IDX(n, adi_lane_mode))

/*
 * adi,part index: ad4630, ad4631, ad4632 in groups of three, each as -16, -20, -24.
 * The ad4632 parts convert at up to 500 kSPS, the others at up to 2 MSPS.
 */
#define AD463X_PART(n)             DT_INST_ENUM_IDX(n, adi_part)
#define AD463X_RES(part)           (16 + 4 * ((part) % 3))
#define AD463X_MIN_PERIOD_NS(part) ((part) / 3 == 2 ? 2000 : 500)

/* SCLK = ref / 2 (CLK_DIV 0) must respect tSCK >= 12.3 ns (SPI compatible mode, VIO > 1.14 V). */
#define AD463X_MAX_REF_CLOCK_HZ 162000000
/* tQUIET_CNV_ADV (19.6 ns) + tQUIET_CNV_DELAY (9.8 ns), rounded up */
#define AD463X_QUIET_NS         30

/*
 * adi,output-mode index: 0 diff, 1 16-diff-8-cm, 2 diff-8-cm, 3 32-pattern.
 * Each channel's sample word is right-aligned in a 32-bit slot; the
 * differential code sits at the top of the word.
 */
#define AD463X_MODE(n)           DT_INST_ENUM_IDX(n, adi_output_mode)
#define AD463X_MODE_REG(m)       ((m) == 3 ? 4 : (m))
#define AD463X_WORD_BITS(m, res) ((m) == 0 ? (res) : (m) == 1 ? 24 : 32)
#define AD463X_SHIFT(m, res)     ((m) == 1 ? 8 : (m) == 2 ? 32 - (res) : 0)
#define AD463X_REAL_BITS(m, res) ((m) == 1 ? 16 : (m) == 3 ? 32 : (res))

#define AD463X_INIT(n)                                                                             \
	BUILD_ASSERT(DT_INST_PWMS_PERIOD_BY_NAME(n, trigger) ==                                    \
			     DT_INST_PWMS_PERIOD_BY_NAME(n, cnv),                                  \
		     "trigger and cnv pwms need the same period");                                 \
	BUILD_ASSERT(DT_INST_PWMS_PERIOD_BY_NAME(n, cnv) >= AD463X_MIN_PERIOD_NS(AD463X_PART(n)),  \
		     "cnv pwms period is below the part's minimum conversion period");             \
	BUILD_ASSERT(!(AD463X_RES(AD463X_PART(n)) == 16 && AD463X_MODE(n) == 2),                   \
		     "the -16 grades have no diff-8-cm output mode");                              \
	BUILD_ASSERT(DT_INST_PWMS_FLAGS_BY_NAME(n, cnv) == 0 &&                                    \
			     DT_INST_PWMS_FLAGS_BY_NAME(n, trigger) == 0,                          \
		     "pwms flags must be 0");                                                      \
	BUILD_ASSERT(DT_PROP(DT_INST_BUS(n), adi_ref_clock_hz) <= AD463X_MAX_REF_CLOCK_HZ,         \
		     "SCLK (adi,ref-clock-hz / 2) exceeds the tSCK minimum");                      \
	BUILD_ASSERT(                                                                              \
		DIV_ROUND_UP(                                                                      \
			(uint64_t)AD463X_WORD_BITS(AD463X_MODE(n), AD463X_RES(AD463X_PART(n))) *   \
				2 * NSEC_PER_SEC,                                                  \
			(uint64_t)AD463X_LANES(n) * DT_PROP(DT_INST_BUS(n), adi_ref_clock_hz)) <=  \
			DT_INST_PWMS_PERIOD_BY_NAME(n, cnv) - AD463X_QUIET_NS,                     \
		"one readout does not fit in the conversion period");                              \
	static struct ad463x_data ad463x_data_##n;                                                 \
	static const struct ad463x_config ad463x_config_##n = {                                    \
		.bus = SPI_DT_SPEC_INST_GET(n, SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8)),          \
		.dmac = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(n, rx)),                           \
		.dma_channel = DT_INST_DMAS_CELL_BY_NAME(n, rx, channel),                          \
		.clkgen = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                   \
		.clkgen_rate_hz = DT_PROP(DT_INST_BUS(n), adi_ref_clock_hz),                       \
		.trigger = PWM_DT_SPEC_INST_GET_BY_NAME(n, trigger),                               \
		.cnv = PWM_DT_SPEC_INST_GET_BY_NAME(n, cnv),                                       \
		.reset_gpio = GPIO_DT_SPEC_INST_GET_OR(n, reset_gpios, {0}),                       \
		.lanes = AD463X_LANES(n),                                                          \
		.lane_mode = DT_INST_ENUM_IDX(n, adi_lane_mode),                                   \
		.mode =                                                                            \
			{                                                                          \
				.reg = AD463X_MODE_REG(AD463X_MODE(n)),                            \
				.word_bits = AD463X_WORD_BITS(AD463X_MODE(n),                      \
							      AD463X_RES(AD463X_PART(n))),         \
				.shift = AD463X_SHIFT(AD463X_MODE(n), AD463X_RES(AD463X_PART(n))), \
				.real_bits = AD463X_REAL_BITS(AD463X_MODE(n),                      \
							      AD463X_RES(AD463X_PART(n))),         \
			},                                                                         \
		.cs = DT_INST_REG_ADDR(n),                                                         \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, ad463x_init, NULL, &ad463x_data_##n, &ad463x_config_##n,          \
			      POST_KERNEL, CONFIG_ADC_INIT_PRIORITY, &ad463x_api);

DT_INST_FOREACH_STATUS_OKAY(AD463X_INIT)
