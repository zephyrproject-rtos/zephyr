/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_adc

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

LOG_MODULE_REGISTER(adc_bao1x, CONFIG_ADC_LOG_LEVEL);

/* Receive channel of the uDMA: buffer address, size in bytes and configuration */
#define ADC_RX_SADDR 0x00
#define ADC_RX_SIZE  0x04
#define ADC_RX_CFG   0x08

/*
 * The channel runs from the write of EN until it has moved all bytes. While it runs, the
 * ADC converts, and the uDMA stores each result as a word.
 */
#define ADC_RX_CFG_EN  BIT(4)
#define ADC_RX_CFG_CLR BIT(5)

#define ADC_CR            0x10
/* Chopper of the bandgap */
#define ADC_CR_BGCHOP_EN  BIT(0)
/* Buffer of the voltage of the temperature sensor */
#define ADC_CR_TEMPBUF_EN BIT(1)
/* Buffer of the bandgap voltage, which makes it the reference in place of AVDD */
#define ADC_CR_BGBUF_EN   BIT(2)
/* Buffer of the external voltage */
#define ADC_CR_EXTBUF_EN  BIT(3)
/* Cycles of the ADC clock from one conversion to the next, 14 or more */
#define ADC_CR_DATA_COUNT GENMASK(12, 8)
/* Bandgap and temperature sensor */
#define ADC_CR_TSEN_EN    BIT(13)
#define ADC_CR_EN         BIT(14)
/* The ADC is in reset while this is zero */
#define ADC_CR_RSTN       BIT(15)
/* The ADC clock is the clock of the peripheral divided by 2 * (CLKFD + 1) */
#define ADC_CR_CLKFD      GENMASK(23, 16)
/* What the ADC converts: the voltage of the temperature sensor or the external one */
#define ADC_CR_SEL        GENMASK(25, 24)
#define ADC_CR_SEL_TEMP   0U
#define ADC_CR_SEL_EXT    1U
/* The pin that gives the external voltage: PA4 to PA7 */
#define ADC_CR_VIN_SEL    GENMASK(27, 26)

/* The ADC clock must be between 0.2 MHz and 1.6 MHz */
#define ADC_CLOCK_MIN_HZ    200000U
#define ADC_CLOCK_TARGET_HZ 1000000U
#define ADC_CLKFD_MAX       255U

#define ADC_DATA_COUNT 16U

/* The bandgap needs 10 us before its buffers are enabled, and the ADC 90 us after that */
#define ADC_BANDGAP_DELAY_US 10U
#define ADC_ENABLE_DELAY_US  90U

#define ADC_RESOLUTION  10U
#define ADC_SAMPLE_MASK BIT_MASK(ADC_RESOLUTION)

/* Channels 0 to 3 are pins PA4 to PA7, channel 4 is the temperature sensor */
#define ADC_CHANNEL_TEMP  4U
#define ADC_CHANNEL_COUNT 5U

struct adc_bao1x_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	const struct pinctrl_dev_config *pcfg;
	/* The word that the uDMA writes, which must be in the IFRAM */
	uint32_t *buf;
	void (*irq_config)(void);
};

struct adc_bao1x_data {
	DEVICE_MMIO_RAM;
	struct adc_context ctx;
	const struct device *dev;
	/* The buffer as the CPU reaches it */
	mm_reg_t buf;
	/* CR without the choice of what to convert */
	uint32_t cr;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	/* The channels of the sampling that are still to convert */
	uint32_t channels;
};

static void adc_bao1x_convert(const struct device *dev)
{
	const struct adc_bao1x_config *cfg = dev->config;
	struct adc_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t channel = find_lsb_set(data->channels) - 1U;
	uint32_t cr = data->cr;

	if (channel == ADC_CHANNEL_TEMP) {
		cr |= ADC_CR_TEMPBUF_EN | FIELD_PREP(ADC_CR_SEL, ADC_CR_SEL_TEMP);
	} else {
		cr |= ADC_CR_EXTBUF_EN | FIELD_PREP(ADC_CR_SEL, ADC_CR_SEL_EXT) |
		      FIELD_PREP(ADC_CR_VIN_SEL, channel);
	}

	sys_write32(cr, base + ADC_CR);
	sys_write32((uint32_t)(uintptr_t)cfg->buf, base + ADC_RX_SADDR);
	sys_write32(sizeof(uint32_t), base + ADC_RX_SIZE);
	sys_write32(ADC_RX_CFG_EN, base + ADC_RX_CFG);
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct adc_bao1x_data *data = CONTAINER_OF(ctx, struct adc_bao1x_data, ctx);

	data->channels = ctx->sequence.channels;
	data->repeat_buffer = data->buffer;

	adc_bao1x_convert(data->dev);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct adc_bao1x_data *data = CONTAINER_OF(ctx, struct adc_bao1x_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

static void adc_bao1x_isr(const struct device *dev)
{
	struct adc_bao1x_data *data = dev->data;

	if (data->channels == 0U) {
		return;
	}

	barrier_dmem_fence_full();
	*data->buffer = (uint16_t)(sys_read32(data->buf) & ADC_SAMPLE_MASK);
	data->buffer++;

	data->channels &= data->channels - 1U;
	if (data->channels != 0U) {
		adc_bao1x_convert(dev);
	} else {
		adc_context_on_sampling_done(&data->ctx, dev);
	}
}

static int adc_bao1x_channel_setup(const struct device *dev,
				   const struct adc_channel_cfg *channel_cfg)
{
	ARG_UNUSED(dev);

	if (channel_cfg->channel_id >= ADC_CHANNEL_COUNT) {
		LOG_ERR("Channel %u does not exist", channel_cfg->channel_id);
		return -EINVAL;
	}

	if (channel_cfg->gain != ADC_GAIN_1) {
		LOG_ERR("The gain is fixed to 1");
		return -ENOTSUP;
	}

	if (channel_cfg->reference != ADC_REF_INTERNAL) {
		LOG_ERR("The reference is the internal bandgap");
		return -ENOTSUP;
	}

	if (channel_cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		LOG_ERR("The acquisition time is fixed");
		return -ENOTSUP;
	}

	if (channel_cfg->differential != 0U) {
		LOG_ERR("The inputs are single ended");
		return -ENOTSUP;
	}

	return 0;
}

static int adc_bao1x_start_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct adc_bao1x_data *data = dev->data;
	size_t samples;

	if (sequence->resolution != ADC_RESOLUTION) {
		LOG_ERR("The resolution is %u bits", ADC_RESOLUTION);
		return -ENOTSUP;
	}

	if (sequence->oversampling != 0U) {
		LOG_ERR("No oversampling");
		return -ENOTSUP;
	}

	if ((sequence->channels == 0U) ||
	    ((sequence->channels & ~BIT_MASK(ADC_CHANNEL_COUNT)) != 0U)) {
		LOG_ERR("Invalid channels 0x%x", sequence->channels);
		return -EINVAL;
	}

	samples = POPCOUNT(sequence->channels);
	if (sequence->options != NULL) {
		samples *= 1U + sequence->options->extra_samplings;
	}

	if (sequence->buffer_size < (samples * sizeof(uint16_t))) {
		LOG_ERR("The buffer is too small for %zu samples", samples);
		return -ENOMEM;
	}

	data->buffer = sequence->buffer;
	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int adc_bao1x_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct adc_bao1x_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = adc_bao1x_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int adc_bao1x_read_async(const struct device *dev, const struct adc_sequence *sequence,
				struct k_poll_signal *async)
{
	struct adc_bao1x_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = adc_bao1x_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif /* CONFIG_ADC_ASYNC */

static DEVICE_API(adc, adc_bao1x_api) = {
	.channel_setup = adc_bao1x_channel_setup,
	.read = adc_bao1x_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = adc_bao1x_read_async,
#endif
	.ref_internal = DT_INST_PROP(0, vref_mv),
};

static int adc_bao1x_init(const struct device *dev)
{
	const struct adc_bao1x_config *cfg = dev->config;
	struct adc_bao1x_data *data = dev->data;
	mm_reg_t base;
	uint32_t rate;
	uint32_t clkfd;
	int ret;

	data->dev = dev;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	device_map(&data->buf, (uintptr_t)cfg->buf, sizeof(uint32_t), K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clock_dev);
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (ret == 0) {
		ret = clock_control_get_rate(cfg->clock_dev, cfg->clock_subsys, &rate);
	}
	if ((ret == 0) && (cfg->pcfg != NULL)) {
		ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	}
	if (ret != 0) {
		return ret;
	}

	/* The fastest ADC clock that is not above the target */
	clkfd = DIV_ROUND_UP(rate, 2U * ADC_CLOCK_TARGET_HZ);
	clkfd = (clkfd == 0U) ? 0U : (clkfd - 1U);
	if ((clkfd > ADC_CLKFD_MAX) || ((rate / (2U * (clkfd + 1U))) < ADC_CLOCK_MIN_HZ)) {
		LOG_ERR("No ADC clock from %u Hz", rate);
		return -EINVAL;
	}

	/* Stop a transfer that a previous user of the ADC left, and reset the ADC */
	sys_write32(ADC_RX_CFG_CLR, base + ADC_RX_CFG);
	sys_write32(0U, base + ADC_CR);

	data->cr = ADC_CR_RSTN | FIELD_PREP(ADC_CR_CLKFD, clkfd) |
		   FIELD_PREP(ADC_CR_DATA_COUNT, ADC_DATA_COUNT);
	sys_write32(data->cr, base + ADC_CR);

	data->cr |= ADC_CR_TSEN_EN;
	sys_write32(data->cr, base + ADC_CR);
	k_busy_wait(ADC_BANDGAP_DELAY_US);

	data->cr |= ADC_CR_BGCHOP_EN | ADC_CR_BGBUF_EN;
	sys_write32(data->cr, base + ADC_CR);

	data->cr |= ADC_CR_EN;
	sys_write32(data->cr, base + ADC_CR);
	k_busy_wait(ADC_ENABLE_DELAY_US);

	cfg->irq_config();

	adc_context_init(&data->ctx);
	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

#define ADC_BAO1X_PINCTRL_DEFINE(n)                                                                \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, pinctrl_0), (PINCTRL_DT_INST_DEFINE(n)), ())

#define ADC_BAO1X_PINCTRL_GET(n)                                                                   \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, pinctrl_0),                                           \
		    (PINCTRL_DT_INST_DEV_CONFIG_GET(n)), (NULL))

#define ADC_BAO1X_INIT(n)                                                                          \
	ADC_BAO1X_PINCTRL_DEFINE(n);                                                               \
	static uint32_t adc_bao1x_buf_##n Z_GENERIC_SECTION(                                       \
		LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(n, memory_regions)));                   \
	static void adc_bao1x_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, adc_bao1x_isr, DEVICE_DT_INST_GET(n), 0);          \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static const struct adc_bao1x_config adc_bao1x_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, bit),               \
		.pcfg = ADC_BAO1X_PINCTRL_GET(n),                                                  \
		.buf = &adc_bao1x_buf_##n,                                                         \
		.irq_config = adc_bao1x_irq_config_##n,                                            \
	};                                                                                         \
	static struct adc_bao1x_data adc_bao1x_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, adc_bao1x_init, NULL, &adc_bao1x_data_##n, &adc_bao1x_config_##n, \
			      POST_KERNEL, CONFIG_ADC_INIT_PRIORITY, &adc_bao1x_api);

DT_INST_FOREACH_STATUS_OKAY(ADC_BAO1X_INIT)
