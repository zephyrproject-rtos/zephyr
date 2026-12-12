/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT infineon_sar_v2

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/clock_control_ifx.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(sar_infineon_cat1, CONFIG_ADC_LOG_LEVEL);

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

#define IFX_SAR_RESOLUTION      12
#define IFX_SAR_MIN_FREQ_HZ     2000000
#define IFX_SAR_MAX_FREQ_HZ     26670000
#define IFX_SAR_MAX_SAMP_CLK    4095
#define IFX_SAR_MIN_SETTLING_NS 824

#define IFX_SAR_CTL             0x000U
#define IFX_SAR_PRECOND_CTL     0x010U
#define IFX_SAR_CH(ch)          (0x800U + ((ch) * 0x40U))

#define IFX_SAR_CH_TR_CTL       0x00U
#define IFX_SAR_CH_SAMPLE_CTL   0x04U
#define IFX_SAR_CH_POST_CTL     0x08U
#define IFX_SAR_CH_RANGE_CTL    0x0CU
#define IFX_SAR_CH_INTR         0x10U
#define IFX_SAR_CH_INTR_MASK    0x18U
#define IFX_SAR_CH_RESULT       0x24U
#define IFX_SAR_CH_ENABLE       0x38U
#define IFX_SAR_CH_TR_CMD       0x3CU

#define IFX_SAR_CTL_INIT        (BIT(31) | BIT(30) | BIT(29) | BIT(10) | BIT(9))
#define IFX_SAR_TR_CTL_DEFAULT  (3U << 8)
#define IFX_SAR_TR_CTL_GRP_END  (IFX_SAR_TR_CTL_DEFAULT | BIT(11))
#define IFX_SAR_PIN_ADDR_MSK    0x3FU
#define IFX_SAR_SAMPLE_TIME_POS 16U
#define IFX_SAR_RANGE_DEFAULT   (0xFFFU << 16)
#define IFX_SAR_INTR_GRP_DONE   BIT(0)
#define IFX_SAR_INTR_ALL        0x707U
#define IFX_SAR_RESULT_VALID    BIT(31)

struct ifx_cat1_sar_config {
	mm_reg_t base;
	const struct device *clk_dev;
	struct ifx_clk_peri clk_info;
	uint32_t frequency;
	void (*irq_configure)(void);
	uint8_t num_channels;
};

struct ifx_cat1_sar_data {
	struct adc_context ctx;
	const struct device *dev;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	uint32_t configured_channels;
};

static void ifx_cat1_sar_isr(const struct device *dev)
{
	const struct ifx_cat1_sar_config *config = dev->config;
	struct ifx_cat1_sar_data *data = dev->data;
	mm_reg_t base = config->base;
	uint32_t channels = data->ctx.sequence.channels;
	uint16_t *buffer = data->buffer;
	mm_reg_t last;
	uint32_t ch;
	uint32_t result;
	bool valid = true;

	if (channels == 0U) {
		return;
	}

	last = base + IFX_SAR_CH(find_msb_set(channels) - 1);

	if ((sys_read32(last + IFX_SAR_CH_INTR) & IFX_SAR_INTR_GRP_DONE) == 0U) {
		return;
	}

	while (channels != 0U) {
		ch = find_lsb_set(channels) - 1;
		result = sys_read32(base + IFX_SAR_CH(ch) + IFX_SAR_CH_RESULT);
		*buffer++ = (uint16_t)result;
		if ((result & IFX_SAR_RESULT_VALID) == 0U) {
			LOG_WRN("Channel %u conversion result not valid", ch);
			valid = false;
		}
		channels &= ~BIT(ch);
	}

	data->buffer = buffer;

	sys_write32(IFX_SAR_INTR_GRP_DONE, last + IFX_SAR_CH_INTR);
	(void)sys_read32(last + IFX_SAR_CH_INTR);

	sys_write32(IFX_SAR_TR_CTL_DEFAULT, last + IFX_SAR_CH_TR_CTL);

	if (!valid) {
		adc_context_complete(&data->ctx, -EIO);
	} else {
		adc_context_on_sampling_done(&data->ctx, dev);
	}
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat)
{
	struct ifx_cat1_sar_data *data = CONTAINER_OF(ctx, struct ifx_cat1_sar_data, ctx);

	if (repeat) {
		data->buffer = data->repeat_buffer;
	}
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct ifx_cat1_sar_data *data = CONTAINER_OF(ctx, struct ifx_cat1_sar_data, ctx);
	const struct ifx_cat1_sar_config *config = data->dev->config;
	mm_reg_t base = config->base;
	uint32_t last_ch;
	uint32_t first_ch;
	mm_reg_t ch;

	__ASSERT_NO_MSG(ctx->sequence.channels != 0U);

	last_ch = find_msb_set(ctx->sequence.channels) - 1;
	first_ch = find_lsb_set(ctx->sequence.channels) - 1;

	data->repeat_buffer = data->buffer;

	ch = base + IFX_SAR_CH(last_ch);
	sys_write32(IFX_SAR_TR_CTL_GRP_END, ch + IFX_SAR_CH_TR_CTL);
	sys_write32(IFX_SAR_INTR_GRP_DONE, ch + IFX_SAR_CH_INTR);
	sys_write32(IFX_SAR_INTR_GRP_DONE, ch + IFX_SAR_CH_INTR_MASK);

	sys_write32(1U, base + IFX_SAR_CH(first_ch) + IFX_SAR_CH_TR_CMD);
}

static int ifx_cat1_sar_sample_time(const struct device *dev,
				    const struct adc_channel_cfg *channel_cfg,
				    uint16_t *sample_time)
{
	const struct ifx_cat1_sar_config *config = dev->config;
	uint32_t val = ADC_ACQ_TIME_VALUE(channel_cfg->acquisition_time);
	uint32_t freq;
	uint32_t min_clocks;
	uint64_t ticks;
	int ret;

	ret = clock_control_get_rate(config->clk_dev,
				     (clock_control_subsys_t)&config->clk_info, &freq);
	if (ret < 0) {
		return ret;
	}

	min_clocks = DIV_ROUND_UP((uint64_t)IFX_SAR_MIN_SETTLING_NS * freq, NSEC_PER_SEC);

	if (channel_cfg->acquisition_time == ADC_ACQ_TIME_DEFAULT) {
		ticks = min_clocks;
	} else {
		switch (ADC_ACQ_TIME_UNIT(channel_cfg->acquisition_time)) {
		case ADC_ACQ_TIME_TICKS:
			ticks = val;
			break;
		case ADC_ACQ_TIME_MICROSECONDS:
			ticks = DIV_ROUND_UP((uint64_t)val * freq, USEC_PER_SEC);
			break;
		case ADC_ACQ_TIME_NANOSECONDS:
			ticks = DIV_ROUND_UP((uint64_t)val * freq, NSEC_PER_SEC);
			break;
		default:
			LOG_ERR("Invalid acquisition time unit");
			return -EINVAL;
		}
	}

	if (ticks < min_clocks || ticks > IFX_SAR_MAX_SAMP_CLK) {
		LOG_ERR("Sample time %llu out of range [%u, %u] ADC clocks",
			ticks, min_clocks, IFX_SAR_MAX_SAMP_CLK);
		return -EINVAL;
	}

	*sample_time = (uint16_t)ticks;

	return 0;
}

static int ifx_cat1_sar_channel_setup(const struct device *dev,
				      const struct adc_channel_cfg *channel_cfg)
{
	const struct ifx_cat1_sar_config *config = dev->config;
	struct ifx_cat1_sar_data *data = dev->data;
	uint16_t sample_time = 0;
	uint8_t channel_id = channel_cfg->channel_id;
	mm_reg_t ch;
	int ret;

	if (channel_id >= config->num_channels) {
		return -EINVAL;
	}

	if (channel_cfg->gain != ADC_GAIN_1) {
		return -ENOTSUP;
	}

	if (channel_cfg->differential) {
		return -ENOTSUP;
	}

	if (channel_cfg->reference != ADC_REF_VDD_1) {
		return -ENOTSUP;
	}

	ret = ifx_cat1_sar_sample_time(dev, channel_cfg, &sample_time);
	if (ret < 0) {
		return ret;
	}

	ch = config->base + IFX_SAR_CH(channel_id);

	adc_context_lock(&data->ctx, false, NULL);

	sys_write32(0U, ch + IFX_SAR_CH_ENABLE);
	sys_write32(0U, ch + IFX_SAR_CH_INTR_MASK);
	sys_write32(IFX_SAR_INTR_ALL, ch + IFX_SAR_CH_INTR);
	sys_write32(IFX_SAR_TR_CTL_DEFAULT, ch + IFX_SAR_CH_TR_CTL);
	sys_write32((channel_cfg->input_positive & IFX_SAR_PIN_ADDR_MSK) |
			    ((uint32_t)sample_time << IFX_SAR_SAMPLE_TIME_POS),
		    ch + IFX_SAR_CH_SAMPLE_CTL);
	sys_write32(0U, ch + IFX_SAR_CH_POST_CTL);
	sys_write32(IFX_SAR_RANGE_DEFAULT, ch + IFX_SAR_CH_RANGE_CTL);
	sys_write32(1U, ch + IFX_SAR_CH_ENABLE);

	data->configured_channels |= BIT(channel_id);

	adc_context_release(&data->ctx, 0);

	return 0;
}

static int ifx_cat1_sar_validate_sequence(const struct device *dev,
					  const struct adc_sequence *sequence)
{
	struct ifx_cat1_sar_data *data = dev->data;
	size_t exp_size;
	uint8_t count = POPCOUNT(sequence->channels);

	if (sequence->resolution != IFX_SAR_RESOLUTION) {
		LOG_ERR("Unsupported resolution %u", sequence->resolution);
		return -EINVAL;
	}

	if (sequence->oversampling != 0) {
		LOG_ERR("Oversampling not supported");
		return -ENOTSUP;
	}

	if (count == 0) {
		LOG_ERR("No channels selected");
		return -EINVAL;
	}

	if ((sequence->channels & ~data->configured_channels) != 0U) {
		LOG_ERR("Configured channels are not matched with requested channels");
		return -EINVAL;
	}

	exp_size = count * sizeof(uint16_t);
	if (sequence->options) {
		exp_size *= (1 + sequence->options->extra_samplings);
	}

	if (sequence->buffer_size < exp_size) {
		LOG_ERR("Buffer too small: need %zu, have %zu",
			exp_size, sequence->buffer_size);
		return -ENOMEM;
	}

	return 0;
}

static int ifx_cat1_sar_read_internal(const struct device *dev,
				      const struct adc_sequence *sequence)
{
	struct ifx_cat1_sar_data *data = dev->data;
	int ret;

	ret = ifx_cat1_sar_validate_sequence(dev, sequence);
	if (ret < 0) {
		return ret;
	}

	data->buffer = sequence->buffer;
	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int ifx_cat1_sar_read(const struct device *dev,
			     const struct adc_sequence *sequence)
{
	struct ifx_cat1_sar_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = ifx_cat1_sar_read_internal(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int ifx_cat1_sar_read_async(const struct device *dev,
				   const struct adc_sequence *sequence,
				   struct k_poll_signal *async)
{
	struct ifx_cat1_sar_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = ifx_cat1_sar_read_internal(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif

static int ifx_cat1_sar_init(const struct device *dev)
{
	const struct ifx_cat1_sar_config *config = dev->config;
	struct ifx_cat1_sar_data *data = dev->data;
	mm_reg_t base = config->base;
	uint32_t freq;
	int ret;

	data->dev = dev;

	if (config->frequency < IFX_SAR_MIN_FREQ_HZ ||
	    config->frequency > IFX_SAR_MAX_FREQ_HZ) {
		LOG_ERR("Requested SAR frequency %u out of range", config->frequency);
		return -EINVAL;
	}

	ret = clock_control_set_rate(config->clk_dev,
				     (clock_control_subsys_t)&config->clk_info,
				     (clock_control_subsys_rate_t)&config->frequency);
	if (ret < 0) {
		return ret;
	}

	ret = clock_control_get_rate(config->clk_dev,
				     (clock_control_subsys_t)&config->clk_info, &freq);
	if (ret < 0) {
		return ret;
	}

	if (freq < IFX_SAR_MIN_FREQ_HZ || freq > IFX_SAR_MAX_FREQ_HZ) {
		LOG_ERR("Configured SAR frequency %u out of range", freq);
		return -EINVAL;
	}

	sys_write32(0U, base + IFX_SAR_PRECOND_CTL);
	sys_write32(IFX_SAR_CTL_INIT, base + IFX_SAR_CTL);

	config->irq_configure();

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(adc, ifx_cat1_driver_api) = {
	.channel_setup = ifx_cat1_sar_channel_setup,
	.read = ifx_cat1_sar_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = ifx_cat1_sar_read_async,
#endif
};

#define IRQ_CONFIGURE(n, inst)								\
	IRQ_CONNECT(DT_INST_IRQN_BY_IDX(inst, n),					\
		    DT_INST_IRQ_BY_IDX(inst, n, priority),				\
		    ifx_cat1_sar_isr, DEVICE_DT_INST_GET(inst), 0);			\
	irq_enable(DT_INST_IRQN_BY_IDX(inst, n));

#define IFX_SAR_ADC_INIT(n)								\
											\
	static void ifx_cat1_adc_irq_configure##n(void);				\
											\
	static struct ifx_cat1_sar_data ifx_cat1_sar_data_##n = {			\
		ADC_CONTEXT_INIT_TIMER(ifx_cat1_sar_data_##n, ctx),			\
		ADC_CONTEXT_INIT_LOCK(ifx_cat1_sar_data_##n, ctx),			\
		ADC_CONTEXT_INIT_SYNC(ifx_cat1_sar_data_##n, ctx),			\
	};										\
											\
	static const struct ifx_cat1_sar_config						\
		ifx_cat1_sar_cfg_##n = {						\
		.base = DT_INST_REG_ADDR(n),						\
		.irq_configure = ifx_cat1_adc_irq_configure##n,				\
		.frequency = DT_INST_PROP_OR(n, clock_frequency, IFX_SAR_MAX_FREQ_HZ),	\
		.num_channels = DT_INST_PROP(n, total_channels),			\
		.clk_dev = DEVICE_DT_GET(DT_PARENT(DT_INST_CLOCKS_CTLR(n))),		\
		.clk_info = IFX_CLK_PERI_DT_INST_SPEC_GET(n),				\
	};										\
											\
	static void ifx_cat1_adc_irq_configure##n(void)					\
	{										\
		LISTIFY(DT_NUM_IRQS(DT_DRV_INST(n)), IRQ_CONFIGURE, (), n)		\
	}										\
											\
	DEVICE_DT_INST_DEFINE(n, &ifx_cat1_sar_init, NULL,				\
			      &ifx_cat1_sar_data_##n,					\
			      &ifx_cat1_sar_cfg_##n,					\
			      POST_KERNEL,						\
			      CONFIG_ADC_INIT_PRIORITY,					\
			      &ifx_cat1_driver_api);

DT_INST_FOREACH_STATUS_OKAY(IFX_SAR_ADC_INIT)
