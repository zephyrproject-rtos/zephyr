/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am26x_adc

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/mux.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/irq.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#define LOG_LEVEL CONFIG_ADC_LOG_LEVEL
LOG_MODULE_REGISTER(adc_ti_am26x);

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

#include <top_ctrl.h>
#include <controlss_ctrl.h>

#define AM26X_ADC_RESOLUTION       12
#define AM26X_ADC_MAX_SOCS         16
#define AM26X_ADC_NUM_CHANNELS     8
#define AM26X_ADC_MIN_ACQ_CYCLES   3U
#define AM26X_ADC_MAX_ACQ_CYCLES   512U
#define AM26X_ADC_DEFAULT_ACQ_NS   1000U
#define AM26X_ADC_NS_PER_SEC       1000000000ULL
#define AM26X_ADC_POWERUP_DELAY_US 500

/* ADCCTL1 */
#define AM26X_ADC_ADCCTL1_INTPULSEPOS BIT(2)
#define AM26X_ADC_ADCCTL1_ADCPWDNZ    BIT(7)

/* ADCCTL2 */
#define AM26X_ADC_ADCCTL2_PRESCALE   GENMASK(3, 0)
#define AM26X_ADC_ADCCTL2_SIGNALMODE BIT(7)
#define AM26X_ADC_ADCCTL2_RESOLUTION BIT(6)

/* ADCINTSEL1N2 */
#define AM26X_ADC_ADCINTSEL_INT1SEL GENMASK(3, 0)
#define AM26X_ADC_ADCINTSEL_INT1E   BIT(5)

/* ADCINTFLG, ADCINTFLGCLR and ADCINTOVFCLR */
#define AM26X_ADC_ADCINT1 BIT(0)
#define AM26X_ADC_ADCINT2 BIT(1)

/* ADCSOCPRICTL: all SOCs have a fixed priority given by their number */
#define AM26X_ADC_ADCSOCPRICTL_SOCPRIORITY GENMASK(4, 0)
#define AM26X_ADC_SOCPRIORITY_ALL_HIGH     0x10U

/* ADCSOCxCTL */
#define AM26X_ADC_ADCSOCCTL_ACQPS   GENMASK(8, 0)
#define AM26X_ADC_ADCSOCCTL_CHSEL   GENMASK(19, 15)
#define AM26X_ADC_ADCSOCCTL_TRIGSEL GENMASK(26, 20)

/* TRIGSEL value for software-only triggering */
#define AM26X_ADC_TRIGSEL_SOFTWARE 0U

/* Register offsets from the control block base */
#define AM26X_ADC_ADCCTL1      0x00
#define AM26X_ADC_ADCCTL2      0x02
#define AM26X_ADC_ADCINTFLG    0x06
#define AM26X_ADC_ADCINTFLGCLR 0x08
#define AM26X_ADC_ADCINTOVFCLR 0x0C
#define AM26X_ADC_ADCINTSEL1N2 0x0E
#define AM26X_ADC_ADCSOCPRICTL 0x12
#define AM26X_ADC_ADCSOCFRC1   0x1A
#define AM26X_ADC_ADCSOCCTL(n) (0x20 + 0x4 * (n))

/* Offset of a result register from the result block base */
#define AM26X_ADC_RESULT(n) (0x2 * (n))

struct am26x_adc_channel_cfg {
	uint16_t acqps;
	bool configured;
};

struct am26x_adc_data {
	struct adc_context ctx;
	const struct device *dev;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	struct am26x_adc_channel_cfg channel_cfg[AM26X_ADC_NUM_CHANNELS];
	uint32_t clock_freq;
	uint16_t soc_mask;
	uint8_t num_socs;
};

static const struct device *const am26x_top_ctrl = DEVICE_DT_GET(DT_NODELABEL(top_ctrl));
static const struct device *const am26x_controlss_ctrl =
	DEVICE_DT_GET(DT_NODELABEL(controlss_ctrl));

struct am26x_adc_config {
	mem_addr_t base;
	mem_addr_t result;
	void (*irq_cfg_func)(void);
	const struct device *xbar_dev;
	const struct mux_state *xbar_state;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	uint8_t prescale;
	uint8_t instance;
};

static inline void am26x_adc_clear_interrupt_status(mem_addr_t base, uint8_t int_num)
{
	if (int_num == 1) {
		sys_write16(AM26X_ADC_ADCINT1, base + AM26X_ADC_ADCINTFLGCLR);
		sys_write16(AM26X_ADC_ADCINT1, base + AM26X_ADC_ADCINTOVFCLR);
	}
}

/* SYSCLK cycles per ADCCLK cycle, doubled (PRESCALE encoding: 0=/1, 2=/2, 3=/2.5, ...) */
static uint32_t am26x_adc_clk_div_x2(uint8_t prescale)
{
	return (prescale == 0U) ? 2U : (uint32_t)prescale;
}

static int am26x_adc_acq_time_to_cycles(const struct device *dev, uint16_t acq_time,
					uint32_t *cycles)
{
	const struct am26x_adc_config *config = dev->config;
	const struct am26x_adc_data *data = dev->data;
	uint32_t value;
	uint32_t min_cycles;

	if (acq_time == ADC_ACQ_TIME_DEFAULT) {
		acq_time = ADC_ACQ_TIME(ADC_ACQ_TIME_NANOSECONDS, AM26X_ADC_DEFAULT_ACQ_NS);
	}

	value = ADC_ACQ_TIME_VALUE(acq_time);

	switch (ADC_ACQ_TIME_UNIT(acq_time)) {
	case ADC_ACQ_TIME_TICKS:
		*cycles = value;
		break;
	case ADC_ACQ_TIME_MICROSECONDS:
		value *= 1000U;
		__fallthrough;
	case ADC_ACQ_TIME_NANOSECONDS:
		*cycles = DIV_ROUND_UP((uint64_t)value * data->clock_freq, AM26X_ADC_NS_PER_SEC);
		break;
	default:
		return -EINVAL;
	}

	/* the window must last at least one ADC clock cycle */
	min_cycles = DIV_ROUND_UP(am26x_adc_clk_div_x2(config->prescale), 2U);
	*cycles = MAX(*cycles, MAX(min_cycles, AM26X_ADC_MIN_ACQ_CYCLES));

	if (*cycles > AM26X_ADC_MAX_ACQ_CYCLES) {
		return -EINVAL;
	}

	return 0;
}

static int am26x_adc_reset_and_ungate(uint8_t instance)
{
	uint32_t clk_gate =
		AM26X_CONTROLSS_CTRL_ADC0_CLK_GATE + AM26X_CONTROLSS_CTRL_ADC_STEP * instance;
	uint32_t rst = AM26X_CONTROLSS_CTRL_ADC0_RST + AM26X_CONTROLSS_CTRL_ADC_STEP * instance;
	int ret;

	/* pulse reset: assert all bits, then release */
	ret = syscon_write_reg(am26x_controlss_ctrl, rst, AM26X_CONTROLSS_CTRL_RST_ASSERT);
	if (ret != 0) {
		return ret;
	}
	ret = syscon_write_reg(am26x_controlss_ctrl, rst, AM26X_CONTROLSS_CTRL_RST_RELEASE);
	if (ret != 0) {
		return ret;
	}

	/* ungate the ADC clock */
	return syscon_write_reg(am26x_controlss_ctrl, clk_gate,
				AM26X_CONTROLSS_CTRL_CLK_GATE_RUNNING);
}

static void am26x_adc_isr(const struct device *dev)
{
	struct am26x_adc_data *data = dev->data;
	const struct am26x_adc_config *config = dev->config;
	uint8_t i;

	if ((sys_read16(config->base + AM26X_ADC_ADCINTFLG) & AM26X_ADC_ADCINT1) == 0U) {
		LOG_ERR("unexpected interrupt");
		return;
	}

	for (i = 0; i < data->num_socs; i++) {
		data->buffer[i] = sys_read16(config->result + AM26X_ADC_RESULT(i));
	}

	am26x_adc_clear_interrupt_status(config->base, 1);

	adc_context_on_sampling_done(&data->ctx, dev);
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct am26x_adc_data *data = CONTAINER_OF(ctx, struct am26x_adc_data, ctx);
	const struct am26x_adc_config *config = data->dev->config;

	am26x_adc_clear_interrupt_status(config->base, 1);

	/* The SOCs convert in the order of their number */
	sys_write16(data->soc_mask, config->base + AM26X_ADC_ADCSOCFRC1);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat)
{
	struct am26x_adc_data *data = CONTAINER_OF(ctx, struct am26x_adc_data, ctx);

	if (repeat) {
		/* ADC_ACTION_REPEAT rewrites the slots of the current sampling */
		data->buffer = data->repeat_buffer;
	} else {
		data->buffer += data->num_socs;
		data->repeat_buffer = data->buffer;
	}
}

static int am26x_adc_channel_setup(const struct device *dev,
				   const struct adc_channel_cfg *channel_cfg)
{
	struct am26x_adc_data *data = dev->data;
	const uint8_t ch = channel_cfg->channel_id;
	uint32_t cycles;
	int ret;

	if ((ch >= AM26X_ADC_NUM_CHANNELS) || channel_cfg->differential ||
	    (channel_cfg->gain != ADC_GAIN_1) ||
	    ((channel_cfg->reference != ADC_REF_EXTERNAL0) &&
	     (channel_cfg->reference != ADC_REF_INTERNAL))) {
		return -EINVAL;
	}

	ret = am26x_adc_acq_time_to_cycles(dev, channel_cfg->acquisition_time, &cycles);
	if (ret < 0) {
		return ret;
	}

	adc_context_lock(&data->ctx, false, NULL);

	/* ACQPS = cycles - 1 */
	data->channel_cfg[ch].acqps = cycles - 1U;
	data->channel_cfg[ch].configured = true;

	adc_context_release(&data->ctx, 0);

	return 0;
}

static int am26x_adc_config_sequence(const struct device *dev, const struct adc_sequence *seq)
{
	struct am26x_adc_data *data = dev->data;
	const struct am26x_adc_config *config = dev->config;
	uint32_t channels = seq->channels;
	uint8_t soc = 0U;
	uint8_t ch;

	while (channels != 0U) {
		ch = find_lsb_set(channels) - 1;
		channels &= ~BIT(ch);

		if ((ch >= AM26X_ADC_NUM_CHANNELS) || !data->channel_cfg[ch].configured) {
			return -EINVAL;
		}

		sys_write32(FIELD_PREP(AM26X_ADC_ADCSOCCTL_CHSEL, ch) |
				    FIELD_PREP(AM26X_ADC_ADCSOCCTL_TRIGSEL,
					       AM26X_ADC_TRIGSEL_SOFTWARE) |
				    (data->channel_cfg[ch].acqps & AM26X_ADC_ADCSOCCTL_ACQPS),
			    config->base + AM26X_ADC_ADCSOCCTL(soc));
		soc++;
	}

	/* enable interrupt and configure last SOC for interrupt */
	sys_write16(AM26X_ADC_ADCINTSEL_INT1E | ((soc - 1U) & AM26X_ADC_ADCINTSEL_INT1SEL),
		    config->base + AM26X_ADC_ADCINTSEL1N2);

	data->num_socs = soc;
	data->soc_mask = BIT_MASK(soc);

	return 0;
}

/* 1 if any okay ADC instance has a channel using the internal reference */
#define AM26X_ADC_CHAN_HAS_INTERNAL_REF_OR(chan)                                                   \
	DT_ENUM_HAS_VALUE(chan, zephyr_reference, adc_ref_internal) ||

#define AM26X_ADC_INST_HAS_INTERNAL_REF_OR(inst)                                                   \
	DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, AM26X_ADC_CHAN_HAS_INTERNAL_REF_OR)

#define AM26X_ADC_ANY_INTERNAL_REF                                                                 \
	(DT_INST_FOREACH_STATUS_OKAY(AM26X_ADC_INST_HAS_INTERNAL_REF_OR) 0)

#if AM26X_ADC_ANY_INTERNAL_REF
/* enable the internal 1.8V reference buffer once */
static int am26x_adc_enable_internal_ref(void)
{
	int ret;

	ret = syscon_write_reg(am26x_top_ctrl, AM26X_TOP_CTRL_MASK_ANA_ISO,
			       AM26X_TOP_CTRL_MASK_ANA_ISO_MASK_ALL);
	if (ret != 0) {
		return ret;
	}

	/* enable REFBUF0 */
	ret = syscon_write_reg(am26x_top_ctrl, AM26X_TOP_CTRL_ADC_REFBUF0_CTRL,
			       AM26X_TOP_CTRL_ADC_REF_ENABLE);
	if (ret != 0) {
		return ret;
	}

	/* re-enable the voltage monitors */
	ret = syscon_write_reg(am26x_top_ctrl, AM26X_TOP_CTRL_MASK_ANA_ISO, 0U);
	if (ret != 0) {
		return ret;
	}

	/* enable the reference comparators */
	return syscon_write_reg(am26x_top_ctrl, AM26X_TOP_CTRL_ADC_REF_COMP_CTRL,
				AM26X_TOP_CTRL_ADC_REF_ENABLE);
}

static int am26x_adc_ref_init(void)
{
	if (!device_is_ready(am26x_top_ctrl)) {
		LOG_ERR_DEVICE_NOT_READY(am26x_top_ctrl);
		return -ENODEV;
	}

	return am26x_adc_enable_internal_ref();
}

SYS_INIT(am26x_adc_ref_init, POST_KERNEL, CONFIG_ADC_INIT_PRIORITY);
#endif

static int am26x_adc_read_internal(const struct device *dev, const struct adc_sequence *sequence)
{
	struct am26x_adc_data *data = dev->data;
	uint8_t ch_count = POPCOUNT(sequence->channels);
	size_t exp_size;
	int ret;

	if (sequence->resolution != AM26X_ADC_RESOLUTION) {
		return -EINVAL;
	}

	if ((ch_count == 0U) || (ch_count > AM26X_ADC_MAX_SOCS)) {
		return -EINVAL;
	}

	if ((sequence->oversampling != 0U) || sequence->calibrate) {
		return -ENOTSUP;
	}

	exp_size = ch_count * sizeof(uint16_t);
	if (sequence->options != NULL) {
		exp_size *= (1 + sequence->options->extra_samplings);
	}

	if (sequence->buffer_size < exp_size) {
		return -ENOMEM;
	}

	ret = am26x_adc_config_sequence(dev, sequence);
	if (ret < 0) {
		return ret;
	}

	data->buffer = sequence->buffer;
	data->repeat_buffer = sequence->buffer;

	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int am26x_adc_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct am26x_adc_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = am26x_adc_read_internal(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int am26x_adc_read_async(const struct device *dev, const struct adc_sequence *sequence,
				struct k_poll_signal *async)
{
	struct am26x_adc_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = am26x_adc_read_internal(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif

static int am26x_adc_init(const struct device *dev)
{
	struct am26x_adc_data *data = dev->data;
	const struct am26x_adc_config *config = dev->config;
	int ret;

	data->dev = dev;

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clock_dev);
		return -ENODEV;
	}
	if (!device_is_ready(config->xbar_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->xbar_dev);
		return -ENODEV;
	}
	/* route ADCINT1 to the interrupt controller via INTXBAR */
	ret = mux_state_apply(config->xbar_dev, config->xbar_state);
	if (ret != 0) {
		LOG_ERR("failed to configure INTXBAR (%d)", ret);
		return ret;
	}
	/* release the ADC from reset and ungate its clock */
	ret = am26x_adc_reset_and_ungate(config->instance);
	if (ret != 0) {
		LOG_ERR("failed to reset/ungate the ADC (%d)", ret);
		return ret;
	}
	/* enable clock */
	ret = clock_control_on(config->clock_dev, config->clock_subsys);
	if (ret != 0 && ret != -ENOTSUP) {
		LOG_ERR("failed to enable the clock (%d)", ret);
		return ret;
	}
	ret = clock_control_get_rate(config->clock_dev, config->clock_subsys, &data->clock_freq);
	if ((ret != 0) || (data->clock_freq == 0U)) {
		LOG_ERR("failed to get the clock rate (%d)", ret);
		return (ret != 0) ? ret : -EINVAL;
	}
	data->clock_freq /= 2U;
	/* set ADC clock prescaler (ADCCTL2) */
	sys_write16((sys_read16(config->base + AM26X_ADC_ADCCTL2) & ~AM26X_ADC_ADCCTL2_PRESCALE) |
			    FIELD_PREP(AM26X_ADC_ADCCTL2_PRESCALE, config->prescale),
		    config->base + AM26X_ADC_ADCCTL2);
	/* set ADC mode: 12-bit, single-ended (ADCCTL2) */
	sys_write16((sys_read16(config->base + AM26X_ADC_ADCCTL2) &
		     ~(AM26X_ADC_ADCCTL2_RESOLUTION | AM26X_ADC_ADCCTL2_SIGNALMODE)),
		    config->base + AM26X_ADC_ADCCTL2);
	/* interrupt pulse at end of conversion (ADCCTL1.INTPULSEPOS) */
	sys_write16(
		(sys_read16(config->base + AM26X_ADC_ADCCTL1) & ~AM26X_ADC_ADCCTL1_INTPULSEPOS) |
			FIELD_PREP(AM26X_ADC_ADCCTL1_INTPULSEPOS, 1),
		config->base + AM26X_ADC_ADCCTL1);
	/* power on the converter (ADCCTL1.ADCPWDNZ) */
	sys_write16(sys_read16(config->base + AM26X_ADC_ADCCTL1) | AM26X_ADC_ADCCTL1_ADCPWDNZ,
		    config->base + AM26X_ADC_ADCCTL1);
	k_busy_wait(AM26X_ADC_POWERUP_DELAY_US);

	/* fixed SOC priority makes the SOCs convert in the order of their number */
	sys_write16((sys_read16(config->base + AM26X_ADC_ADCSOCPRICTL) &
		     ~AM26X_ADC_ADCSOCPRICTL_SOCPRIORITY) |
			    FIELD_PREP(AM26X_ADC_ADCSOCPRICTL_SOCPRIORITY,
				       AM26X_ADC_SOCPRIORITY_ALL_HIGH),
		    config->base + AM26X_ADC_ADCSOCPRICTL);
	config->irq_cfg_func();
	adc_context_unlock_unconditionally(&data->ctx);
	return 0;
}

static DEVICE_API(adc, am26x_adc_driver_api) = {
	.channel_setup = am26x_adc_channel_setup,
	.read = am26x_adc_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = am26x_adc_read_async,
#endif
};

#define AM26X_ADC_INIT(inst)                                                                       \
	MUX_STATE_DT_SPEC_DEFINE(DT_DRV_INST(inst));                                               \
	static void am26x_adc_irq_cfg_##inst(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), am26x_adc_isr,        \
			    DEVICE_DT_INST_GET(inst), DT_INST_IRQ(inst, flags));                   \
		irq_enable(DT_INST_IRQN(inst));                                                    \
	}                                                                                          \
	static const struct am26x_adc_config am26x_adc_config_##inst = {                           \
		.base = DT_INST_REG_ADDR_BY_NAME(inst, ctrl),                                      \
		.result = DT_INST_REG_ADDR_BY_NAME(inst, result),                                  \
		.irq_cfg_func = am26x_adc_irq_cfg_##inst,                                          \
		.xbar_dev = MUX_STATE_DT_DEV_GET(DT_DRV_INST(inst)),                               \
		.xbar_state = MUX_STATE_DT_GET(DT_DRV_INST(inst)),                                 \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                             \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(inst, clkid),          \
		.prescale = DT_INST_PROP(inst, ti_clk_prescale),                                   \
		.instance = DT_INST_PROP(inst, ti_instance),                                       \
	};                                                                                         \
	static struct am26x_adc_data am26x_adc_data_##inst = {                                     \
		ADC_CONTEXT_INIT_TIMER(am26x_adc_data_##inst, ctx),                                \
		ADC_CONTEXT_INIT_LOCK(am26x_adc_data_##inst, ctx),                                 \
		ADC_CONTEXT_INIT_SYNC(am26x_adc_data_##inst, ctx),                                 \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, am26x_adc_init, NULL, &am26x_adc_data_##inst,                  \
			      &am26x_adc_config_##inst, POST_KERNEL, CONFIG_ADC_INIT_PRIORITY,     \
			      &am26x_adc_driver_api);

DT_INST_FOREACH_STATUS_OKAY(AM26X_ADC_INIT)
