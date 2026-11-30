/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_mspm33_hsadc

#include <errno.h>

#define LOG_LEVEL CONFIG_ADC_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(adc_mspm33_hsadc);

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/mspm0_clock.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <soc.h>

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

#define HSADC_RESOLUTION       12
#define HSADC_MAX_SOCS         16
#define HSADC_MAX_SEQS         4
#define HSADC_MAX_OVERSAMPLING 3
#define HSADC_CHANNEL_MAX      32
#define HSADC_MIN_ACQ_CYCLES   1U
#define HSADC_MAX_ACQ_CYCLES   1472U
#define HSADC_DEFAULT_ACQ_NS   1000U
#define HSADC_NS_PER_SEC       1000000000ULL
#define HSADC_POWERUP_DELAY_US 500

/* Reference voltage selection owned by the instance */
#define HSADC_REF_NONE     0
#define HSADC_REF_INTERNAL 1
#define HSADC_REF_EXTERNAL 2

/* gprcm.pwren bits */
#define HSADC_PWREN_ENABLE         BIT(0)
#define HSADC_PWREN_KEY            GENMASK(31, 24)
#define HSADC_PWREN_KEY_VAL_UNLOCK 0x26U

/* gprcm.rstctl bits */
#define HSADC_RSTCTL_RESETASSERT    BIT(0)
#define HSADC_RSTCTL_RESETSTKYCLR   BIT(1)
#define HSADC_RSTCTL_KEY            GENMASK(31, 24)
#define HSADC_RSTCTL_KEY_VAL_UNLOCK 0xB1U

/* adcctl1 bits */
#define HSADC_ADCCTL1_INTPULSEPOS BIT(2)
#define HSADC_ADCCTL1_ADCPWDNZ    BIT(7)

/* adcctl2 bits */
#define HSADC_ADCCTL2_PRESCALE GENMASK(3, 0)

/* adcintsel bits (INT1) */
#define HSADC_ADCINTSEL_INT1SEL GENMASK(3, 0)
#define HSADC_ADCINTSEL_INT1E   BIT(7)

/* adcintflg, adcintflgclr and adcintovfclr bits */
#define HSADC_ADCINT1 BIT(0)

/* adcsocNctl bits */
#define HSADC_ADCSOCCTL_CHSEL GENMASK(19, 15)

/* adcppbNlimit bits */
#define HSADC_PPBLIMIT_LIMIT GENMASK(2, 0)

/* adcppbNconfig2 bits */
#define HSADC_PPBCONFIG2_SHIFT GENMASK(2, 0)

/* adcseqctl bits */
#define HSADC_ADCSEQCTL_SEQEND GENMASK(3, 0)

/* adcseqNconfig bits */
#define HSADC_SEQCONFIG_ACQPS     GENMASK(7, 0)
#define HSADC_SEQCONFIG_SEQSTART  GENMASK(18, 15)
#define HSADC_SEQCONFIG_SEQSWFRC  BIT(30)
#define HSADC_SEQCONFIG_SEQENABLE BIT(31)

#if defined(CONFIG_SOC_SERIES_MSPM33C)
#define HSADC_SEQCONFIG_TRIGSEL GENMASK(22, 20)
#else
#define HSADC_SEQCONFIG_TRIGSEL GENMASK(24, 20)
#endif

/* ACQPS field: [7:6] selects the window step and base, [5:0] the step count */
#define HSADC_ACQPS_RANGE GENMASK(7, 6)
#define HSADC_ACQPS_COUNT GENMASK(5, 0)

/* TRIGSEL value for software-only triggering */
#define HSADC_TRIGSEL_SOFTWARE 0U

/* Register offsets from the control register block base */
#define HSADC_PWREN           0x800
#define HSADC_RSTCTL          0x804
#define HSADC_ADCCTL1         0x1000
#define HSADC_ADCCTL2         0x1004
#define HSADC_ADCINTSEL       0x1010
#define HSADC_ADCINTFLG       0x101C
#define HSADC_ADCINTFLGCLR    0x1024
#define HSADC_ADCINTOVFCLR    0x102C
#define HSADC_ADCSOCCTL(n)    (0x104C + 0x4 * (n))
#define HSADC_PPBLIMIT(n)     (0x1200 + 0x40 * (n))
#define HSADC_PPBCONFIG2(n)   (0x1208 + 0x40 * (n))
#define HSADC_ADCSEQCTL       0x1320
#define HSADC_ADCSEQCONFIG(n) (0x1324 + 0x4 * (n))

/* Offset of conversion result n from the result register block base */
#define HSADC_RESULT(n) (0x2 * (n))

struct hsadc_channel_cfg {
	uint8_t acqps;
	bool configured;
};

struct hsadc_data {
	struct adc_context ctx;
	const struct device *dev;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	struct hsadc_channel_cfg channel_cfg[HSADC_CHANNEL_MAX];
	uint32_t seq_cfg[HSADC_MAX_SEQS];
	uint8_t num_seqs;
	uint8_t num_socs;
	uint8_t ref_mode;
};

struct hsadc_config {
	mem_addr_t base;
	mem_addr_t result;
	const struct pinctrl_dev_config *pinctrl;
	void (*irq_cfg_func)(void);
	const struct mspm0_sys_clock *clock_subsys;
	const struct device *vref;
	uint8_t prescale;
	uint8_t num_channels;
};

/* Encode an acquisition window, in clock cycles, into the ACQPS field */
static uint8_t hsadc_acqps_encode(uint32_t cycles)
{
	uint32_t range;
	uint32_t base;
	uint32_t step;

	if (cycles > 448U) {
		range = 3U;
		base = 448U;
		step = 16U;
	} else if (cycles > 192U) {
		range = 2U;
		base = 192U;
		step = 4U;
	} else if (cycles > 64U) {
		range = 1U;
		base = 64U;
		step = 2U;
	} else {
		return FIELD_PREP(HSADC_ACQPS_COUNT, cycles - 1U);
	}

	return FIELD_PREP(HSADC_ACQPS_RANGE, range) |
	       FIELD_PREP(HSADC_ACQPS_COUNT, DIV_ROUND_UP(cycles - base, step) - 1U);
}

static int hsadc_acq_time_to_cycles(const struct hsadc_config *config, uint16_t acq_time,
				    uint32_t *cycles)
{
	uint32_t clock_rate;
	uint32_t value;
	uint32_t min_cycles;
	int ret;

	if (acq_time == ADC_ACQ_TIME_DEFAULT) {
		acq_time = ADC_ACQ_TIME(ADC_ACQ_TIME_NANOSECONDS, HSADC_DEFAULT_ACQ_NS);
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
		ret = clock_control_get_rate(DEVICE_DT_GET(DT_NODELABEL(ckm)),
					     (struct mspm0_sys_clock *)config->clock_subsys,
					     &clock_rate);
		if (ret < 0) {
			return ret;
		}

		*cycles = DIV_ROUND_UP((uint64_t)value * clock_rate, HSADC_NS_PER_SEC);
		break;
	default:
		return -EINVAL;
	}

	/* The window must last at least one ADC clock cycle */
	min_cycles = config->prescale;
	*cycles = MAX(*cycles, MAX(min_cycles, HSADC_MIN_ACQ_CYCLES));

	if (*cycles > HSADC_MAX_ACQ_CYCLES) {
		return -EINVAL;
	}

	return 0;
}

static void hsadc_isr(const struct device *dev)
{
	struct hsadc_data *data = dev->data;
	const struct hsadc_config *config = dev->config;
	uint8_t i;

	if ((sys_read32(config->base + HSADC_ADCINTFLG) & HSADC_ADCINT1) == 0U) {
		LOG_ERR("unexpected interrupt");
		return;
	}

	for (i = 0; i < data->num_socs; i++) {
		data->buffer[i] = sys_read16(config->result + HSADC_RESULT(i));
	}

	sys_write32(HSADC_ADCINT1, config->base + HSADC_ADCINTOVFCLR);
	sys_write32(HSADC_ADCINT1, config->base + HSADC_ADCINTFLGCLR);

	adc_context_on_sampling_done(&data->ctx, dev);
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct hsadc_data *data = CONTAINER_OF(ctx, struct hsadc_data, ctx);
	const struct hsadc_config *config = data->dev->config;
	uint8_t i;

	data->repeat_buffer = data->buffer;

	sys_write32(HSADC_ADCINT1, config->base + HSADC_ADCINTOVFCLR);
	sys_write32(HSADC_ADCINT1, config->base + HSADC_ADCINTFLGCLR);

	/* All sequencers are forced together and run in priority order */
	for (i = 0; i < data->num_seqs; i++) {
		sys_write32(data->seq_cfg[i] | HSADC_SEQCONFIG_SEQSWFRC,
			    config->base + HSADC_ADCSEQCONFIG(i));
	}
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat)
{
	struct hsadc_data *data = CONTAINER_OF(ctx, struct hsadc_data, ctx);

	if (repeat) {
		data->buffer = data->repeat_buffer;
	} else {
		data->buffer += data->num_socs;
	}
}

/* global reference for all ADC instances */
static K_MUTEX_DEFINE(hsadc_ref_lock);
static uint8_t hsadc_ref_mode;

static int hsadc_set_reference(const struct device *dev, bool internal)
{
	struct hsadc_data *data = dev->data;
	const struct hsadc_config *config = dev->config;
	uint8_t mode = internal ? HSADC_REF_INTERNAL : HSADC_REF_EXTERNAL;
	int ret = 0;

	if (data->ref_mode == mode) {
		return 0;
	}

	/* The reference is shared by all channels of the instance */
	if (data->ref_mode != HSADC_REF_NONE) {
		return -EINVAL;
	}

	k_mutex_lock(&hsadc_ref_lock, K_FOREVER);

	if ((hsadc_ref_mode != HSADC_REF_NONE) && (hsadc_ref_mode != mode)) {
		LOG_ERR("reference already selected by another instance");
		ret = -EBUSY;
		goto unlock;
	}

	if (IS_ENABLED(CONFIG_REGULATOR) && (config->vref != NULL)) {
		if (internal) {
			ret = regulator_enable(config->vref);
			if (ret < 0) {
				goto unlock;
			}
		} else if (regulator_is_enabled(config->vref)) {
			LOG_ERR("external reference requested, internal VREF is in use");
			ret = -EBUSY;
			goto unlock;
		}
	} else if (internal) {
		ret = -EINVAL;
		goto unlock;
	}

	hsadc_ref_mode = mode;
	data->ref_mode = mode;

unlock:
	k_mutex_unlock(&hsadc_ref_lock);

	return ret;
}

static int hsadc_channel_setup(const struct device *dev, const struct adc_channel_cfg *channel_cfg)
{
	struct hsadc_data *data = dev->data;
	const struct hsadc_config *config = dev->config;
	const uint8_t ch = channel_cfg->channel_id;
	uint32_t cycles;
	int ret;

	if ((ch >= config->num_channels) || channel_cfg->differential ||
	    (channel_cfg->gain != ADC_GAIN_1)) {
		return -EINVAL;
	}

	ret = hsadc_acq_time_to_cycles(config, channel_cfg->acquisition_time, &cycles);
	if (ret < 0) {
		return ret;
	}

	adc_context_lock(&data->ctx, false, NULL);

	switch (channel_cfg->reference) {
	case ADC_REF_INTERNAL:
		ret = hsadc_set_reference(dev, true);
		break;
	case ADC_REF_EXTERNAL0:
		ret = hsadc_set_reference(dev, false);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	if (ret == 0) {
		data->channel_cfg[ch].acqps = hsadc_acqps_encode(cycles);
		data->channel_cfg[ch].configured = true;
	}

	adc_context_release(&data->ctx, 0);

	return ret;
}

static int hsadc_config_sequence(const struct device *dev, const struct adc_sequence *seq)
{
	struct hsadc_data *data = dev->data;
	const struct hsadc_config *config = dev->config;
	uint32_t channels = seq->channels;
	uint32_t seqs[HSADC_MAX_SEQS];
	uint8_t acqps = 0U;
	uint8_t num_seqs = 0U;
	uint8_t soc = 0U;
	uint8_t ch;
	uint8_t i;

	while (channels != 0U) {
		ch = find_lsb_set(channels) - 1;
		channels &= ~BIT(ch);

		if ((ch >= config->num_channels) || !data->channel_cfg[ch].configured) {
			return -EINVAL;
		}

		/* The acquisition window is a per-sequencer setting */
		if ((soc == 0U) || (data->channel_cfg[ch].acqps != acqps)) {
			if (num_seqs == HSADC_MAX_SEQS) {
				return -EINVAL;
			}

			acqps = data->channel_cfg[ch].acqps;
			seqs[num_seqs] =
				FIELD_PREP(HSADC_SEQCONFIG_ACQPS, acqps) |
				FIELD_PREP(HSADC_SEQCONFIG_SEQSTART, soc) |
				FIELD_PREP(HSADC_SEQCONFIG_TRIGSEL, HSADC_TRIGSEL_SOFTWARE);
			num_seqs++;
		}

		sys_write32(FIELD_PREP(HSADC_ADCSOCCTL_CHSEL, ch),
			    config->base + HSADC_ADCSOCCTL(soc));
		soc++;
	}

	for (i = 0; i < num_seqs; i++) {
		data->seq_cfg[i] = seqs[i] | HSADC_SEQCONFIG_SEQENABLE;
		sys_write32(data->seq_cfg[i], config->base + HSADC_ADCSEQCONFIG(i));

		sys_write32(FIELD_PREP(HSADC_PPBLIMIT_LIMIT, seq->oversampling),
			    config->base + HSADC_PPBLIMIT(i));
		sys_write32(FIELD_PREP(HSADC_PPBCONFIG2_SHIFT, seq->oversampling),
			    config->base + HSADC_PPBCONFIG2(i));
	}

	for (; i < HSADC_MAX_SEQS; i++) {
		sys_write32(FIELD_PREP(HSADC_SEQCONFIG_SEQSTART, soc - 1U),
			    config->base + HSADC_ADCSEQCONFIG(i));
	}

	sys_write32(FIELD_PREP(HSADC_ADCSEQCTL_SEQEND, soc - 1U), config->base + HSADC_ADCSEQCTL);

	/* ADCINT1 is raised once the last SOC of the sequence has converted */
	sys_write32(HSADC_ADCINTSEL_INT1E | FIELD_PREP(HSADC_ADCINTSEL_INT1SEL, soc - 1U),
		    config->base + HSADC_ADCINTSEL);

	data->num_seqs = num_seqs;
	data->num_socs = soc;

	return 0;
}

static int hsadc_read_internal(const struct device *dev, const struct adc_sequence *sequence)
{
	struct hsadc_data *data = dev->data;
	uint8_t ch_count = POPCOUNT(sequence->channels);
	size_t exp_size;
	int ret;

	if (sequence->resolution != HSADC_RESOLUTION) {
		return -EINVAL;
	}

	if ((ch_count == 0U) || (ch_count > HSADC_MAX_SOCS) ||
	    (sequence->oversampling > HSADC_MAX_OVERSAMPLING)) {
		return -EINVAL;
	}

	if (sequence->calibrate) {
		return -ENOTSUP;
	}

	exp_size = ch_count * sizeof(uint16_t);
	if (sequence->options != NULL) {
		exp_size *= (1 + sequence->options->extra_samplings);
	}

	if (sequence->buffer_size < exp_size) {
		return -ENOMEM;
	}

	ret = hsadc_config_sequence(dev, sequence);
	if (ret < 0) {
		return ret;
	}

	data->buffer = sequence->buffer;

	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int hsadc_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct hsadc_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = hsadc_read_internal(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int hsadc_read_async(const struct device *dev, const struct adc_sequence *sequence,
			    struct k_poll_signal *async)
{
	struct hsadc_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = hsadc_read_internal(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif

static int hsadc_init(const struct device *dev)
{
	struct hsadc_data *data = dev->data;
	const struct hsadc_config *config = dev->config;
	int ret;

	data->dev = dev;

	ret = pinctrl_apply_state(config->pinctrl, PINCTRL_STATE_DEFAULT);
	if ((ret < 0) && (ret != -ENOENT)) {
		return ret;
	}

	sys_write32(FIELD_PREP(HSADC_RSTCTL_KEY, HSADC_RSTCTL_KEY_VAL_UNLOCK) |
			    HSADC_RSTCTL_RESETASSERT | HSADC_RSTCTL_RESETSTKYCLR,
		    config->base + HSADC_RSTCTL);
	sys_write32(FIELD_PREP(HSADC_PWREN_KEY, HSADC_PWREN_KEY_VAL_UNLOCK) | HSADC_PWREN_ENABLE,
		    config->base + HSADC_PWREN);
	msp_delay_peripheral_startup();

	sys_write32(FIELD_PREP(HSADC_ADCCTL2_PRESCALE, 2U * (config->prescale - 1U)),
		    config->base + HSADC_ADCCTL2);

	/* Interrupt at the end of the conversion, once the result is latched */
	sys_write32(HSADC_ADCCTL1_INTPULSEPOS | HSADC_ADCCTL1_ADCPWDNZ,
		    config->base + HSADC_ADCCTL1);
	k_busy_wait(HSADC_POWERUP_DELAY_US);

	config->irq_cfg_func();

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

#define HSADC_VREF_MV(inst)                                                                        \
	COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(DT_INST_PHANDLE(inst, vref)),                          \
		    (DT_PROP(DT_INST_PHANDLE(inst, vref), regulator_uv) / 1000), (0))

#define HSADC_VREF_MV_OR(inst) | HSADC_VREF_MV(inst)

static DEVICE_API(adc, hsadc_driver_api) = {
	.channel_setup = hsadc_channel_setup,
	.read = hsadc_read,
	.ref_internal = (0 DT_INST_FOREACH_STATUS_OKAY(HSADC_VREF_MV_OR)),
	IF_ENABLED(CONFIG_ADC_ASYNC, (.read_async = hsadc_read_async,)) };

#define HSADC_VREF_DEV(inst)                                                                       \
	COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(DT_INST_PHANDLE(inst, vref)),                          \
		    (DEVICE_DT_GET(DT_INST_PHANDLE(inst, vref))), (NULL))

#define HSADC_INIT(inst)                                                                           \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
                                                                                                   \
	BUILD_ASSERT(DT_INST_PROP(inst, ti_num_channels) <= HSADC_CHANNEL_MAX,                     \
		     "ti,num-channels exceeds the 32 channels of the ADC");                        \
                                                                                                   \
	static void hsadc_irq_cfg_##inst(void)                                                     \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), hsadc_isr,            \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQN(inst));                                                    \
	}                                                                                          \
                                                                                                   \
	static const struct mspm0_sys_clock hsadc_clock_##inst = MSPM0_CLOCK_SUBSYS_FN(inst);      \
                                                                                                   \
	static const struct hsadc_config hsadc_config_##inst = {                                   \
		.base = DT_INST_REG_ADDR_BY_NAME(inst, ctrl),                                      \
		.result = DT_INST_REG_ADDR_BY_NAME(inst, result),                                  \
		.pinctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                   \
		.irq_cfg_func = hsadc_irq_cfg_##inst,                                              \
		.clock_subsys = &hsadc_clock_##inst,                                               \
		.vref = COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, vref),                             \
			  (HSADC_VREF_DEV(inst)), (NULL)),                                         \
			 .prescale = DT_INST_PROP(inst, ti_clk_prescale),                          \
			 .num_channels = DT_INST_PROP(inst, ti_num_channels),                      \
	};                                                                                         \
                                                                                                   \
	static struct hsadc_data hsadc_data_##inst = {                                             \
		ADC_CONTEXT_INIT_TIMER(hsadc_data_##inst, ctx),                                    \
		ADC_CONTEXT_INIT_LOCK(hsadc_data_##inst, ctx),                                     \
		ADC_CONTEXT_INIT_SYNC(hsadc_data_##inst, ctx),                                     \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, hsadc_init, NULL, &hsadc_data_##inst, &hsadc_config_##inst,    \
			      POST_KERNEL, CONFIG_ADC_INIT_PRIORITY, &hsadc_driver_api);

DT_INST_FOREACH_STATUS_OKAY(HSADC_INIT)
