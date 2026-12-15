/*
 * Copyright (c) 2024 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcm_adc

/**
 * @file
 * @brief Nuvoton NPCM delta-sigma ADC (DSADC) driver
 *
 * The DSADC converts one input per software-triggered conversion. The driver
 * converts the channels of a sequence one at a time, starting the next
 * conversion from the end-of-conversion interrupt.
 *
 * The converter returns 10 bits with a 2.048 V reference. Inputs above the
 * reference are measured at half scale, giving a 0 to 4.096 V range. The
 * driver reports 11-bit values against a 4.096 V reference: results of inputs
 * above the reference are doubled, results of inputs below it are returned
 * as read.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define ADC_CONTEXT_USES_KERNEL_TIMER

/*
 * adc_context defaults this wait to K_FOREVER, so a DSADC that never raises
 * its conversion-done interrupt hangs the caller forever. The default timeout
 * is far more than a sequence needs, so expiry means the hardware isn't
 * answering.
 */
#define ADC_CONTEXT_WAIT_FOR_COMPLETION_TIMEOUT                                                    \
	K_MSEC(CONFIG_ADC_NPCM_WAIT_FOR_COMPLETION_TIMEOUT_MS)

#include "adc_context.h"

LOG_MODULE_REGISTER(adc_npcm, CONFIG_ADC_LOG_LEVEL);

/* DSADC registers, offsets from the module base */
#define NPCM_DSADCCTRL0 0x02U /* Channel select */
#define NPCM_ADCTM      0x0EU /* Temperature diode operation mode */
#define NPCM_ADCACTRL1  0x20U /* Analog control 1 */
#define NPCM_DSADCCTRL6 0x26U /* Voltage or thermistor mode of shared inputs */
#define NPCM_DSADCCFG   0x78U /* Configuration */
#define NPCM_DSADCSTS   0x7CU /* Status, write 1 to clear */
#define NPCM_TCHDAT     0x80U /* Conversion result */

/* DSADCCTRL0 fields */
#define NPCM_DSADCCTRL0_VNT    BIT(5) /* 1: voltage channel, 0: temperature channel */
#define NPCM_DSADCCTRL0_CH_SEL GENMASK(4, 0)

/* ADCTM: 2-bit operation mode field per temperature diode input */
#define NPCM_ADCTM_T_MODE_MASK 0x3U
#define NPCM_ADCTM_T_MODE1     0U /* TD2P */
#define NPCM_ADCTM_T_MODE2     2U /* TD1P */
#define NPCM_ADCTM_T_MODE3     4U /* TD0P */
#define NPCM_ADCTM_T_MODE4     6U /* TD3P */
#define NPCM_ADCTM_T_MODE5     8U /* TD4P */

/* ADCACTRL1 fields */
#define NPCM_ADCACTRL1_PWCTRL BIT(1) /* 1: input below VREF, 0: input above VREF */

/* DSADCCFG fields */
#define NPCM_DSADCCFG_ICEN  BIT(5) /* End-of-conversion interrupt enable */
#define NPCM_DSADCCFG_START BIT(4) /* Start a conversion */

/* TCHDAT fields */
#define NPCM_TCHDAT_NEW BIT(15) /* New result, cleared on read */

/* Resolution of the reported values, against the 4.096 V reference */
#define NPCM_ADC_RESOLUTION 11U

/*
 * ADC channel numbers. VINn, THRn and the temperature diode TDxP that share a
 * pin are separate channels; only one of them can be used.
 */
enum adc_channel_en {
	CHEN0_AVSB = 0,
	CHEN1_VSB,
	CHEN2_VCC,
	CHEN3_VHIF,
	CHEN4_VIN7,
	CHEN5_VIN5,
	CHEN6_VIN16,
	CHEN7_THR16,
	CHEN8_VIN15,
	CHEN9_THR15,
	CHEN10_VIN14,
	CHEN11_THR14,
	CHEN12_VIN1,
	CHEN13_THR1,
	CHEN14_VIN2,
	CHEN15_THR2,
	CHEN16_VIN3,
	CHEN17_VTT,
	CHEN18_VBAT,
	CHEN19_TD2P,
	CHEN20_TD1P,
	CHEN21_TD0P,
	CHEN22_TD3P,
	CHEN23_TD4P,
};

/* Number of channels the driver can select */
#define NPCM_ADC_CHANNEL_NUM (CHEN23_TD4P + 1)

struct adc_npcm_config {
	mm_reg_t base;
	/* Number of ADC channels */
	uint8_t channel_count;
	const struct device *clk_dev;
	uint32_t clk_id;
	void (*irq_config_func)(void);
	const struct pinctrl_dev_config *pcfg;
};

struct adc_npcm_data {
	struct adc_context ctx;
	const struct device *dev;
	/* Channel being converted */
	uint8_t cur_channel;
	/* Channels of the current sampling still to be converted */
	uint32_t channels;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	/* End of the sequence buffer */
	uint16_t *buf_end;
};

static void adc_npcm_set8(mm_reg_t addr, uint8_t bits)
{
	sys_write8(sys_read8(addr) | bits, addr);
}

static void adc_npcm_clear8(mm_reg_t addr, uint8_t bits)
{
	sys_write8(sys_read8(addr) & ~bits, addr);
}

static void adc_npcm_clear16(mm_reg_t addr, uint16_t bits)
{
	sys_write16(sys_read16(addr) & ~bits, addr);
}

static void adc_npcm_start_convert(const struct device *dev)
{
	const struct adc_npcm_config *config = dev->config;
	struct adc_npcm_data *data = dev->data;
	const mm_reg_t ctrl0 = config->base + NPCM_DSADCCTRL0;
	const mm_reg_t ctrl6 = config->base + NPCM_DSADCCTRL6;
	const mm_reg_t actrl1 = config->base + NPCM_ADCACTRL1;
	const mm_reg_t tm = config->base + NPCM_ADCTM;
	bool is_diode = false;

	data->cur_channel = find_lsb_set(data->channels) - 1;

	/* Set voltage larger than 2.048 V */
	adc_npcm_clear8(actrl1, NPCM_ADCACTRL1_PWCTRL);

	adc_npcm_clear8(ctrl0, NPCM_DSADCCTRL0_CH_SEL);

	if (data->cur_channel >= CHEN19_TD2P && data->cur_channel <= CHEN23_TD4P) {
		is_diode = true;
		/* Set voltage smaller than 2.048 V */
		adc_npcm_set8(actrl1, NPCM_ADCACTRL1_PWCTRL);
	}

	if (is_diode) {
		adc_npcm_clear8(ctrl0, NPCM_DSADCCTRL0_VNT);
		switch (data->cur_channel) {
		case CHEN19_TD2P:
			adc_npcm_set8(ctrl0, 0x00U);
			adc_npcm_clear16(tm, NPCM_ADCTM_T_MODE_MASK << NPCM_ADCTM_T_MODE1);
			break;
		case CHEN20_TD1P:
			adc_npcm_set8(ctrl0, 0x01U);
			adc_npcm_clear16(tm, NPCM_ADCTM_T_MODE_MASK << NPCM_ADCTM_T_MODE2);
			break;
		case CHEN21_TD0P:
			adc_npcm_set8(ctrl0, 0x02U);
			adc_npcm_clear16(tm, NPCM_ADCTM_T_MODE_MASK << NPCM_ADCTM_T_MODE3);
			break;
		case CHEN22_TD3P:
			adc_npcm_set8(ctrl0, 0x03U);
			adc_npcm_clear16(tm, NPCM_ADCTM_T_MODE_MASK << NPCM_ADCTM_T_MODE4);
			break;
		case CHEN23_TD4P:
			adc_npcm_set8(ctrl0, 0x04U);
			adc_npcm_clear16(tm, NPCM_ADCTM_T_MODE_MASK << NPCM_ADCTM_T_MODE5);
			break;
		default:
			break;
		}
	} else {
		adc_npcm_set8(ctrl0, NPCM_DSADCCTRL0_VNT);
		if (data->cur_channel >= CHEN4_VIN7 && data->cur_channel <= CHEN18_VBAT) {
			switch (data->cur_channel) {
			case CHEN4_VIN7:
				adc_npcm_set8(ctrl0, 0x06U);
				break;
			case CHEN5_VIN5:
				adc_npcm_set8(ctrl0, 0x07U);
				break;
			case CHEN6_VIN16:
				adc_npcm_set8(ctrl0, 0x08U);
				adc_npcm_set8(ctrl6, BIT(0));
				break;
			case CHEN7_THR16:
				adc_npcm_set8(ctrl0, 0x08U);
				adc_npcm_clear8(ctrl6, BIT(0));
				/* Set voltage smaller than 2.048 V */
				adc_npcm_set8(actrl1, NPCM_ADCACTRL1_PWCTRL);
				break;
			case CHEN8_VIN15:
				adc_npcm_set8(ctrl0, 0x09U);
				adc_npcm_set8(ctrl6, BIT(1));
				break;
			case CHEN9_THR15:
				adc_npcm_set8(ctrl0, 0x09U);
				adc_npcm_clear8(ctrl6, BIT(1));
				/* Set voltage smaller than 2.048 V */
				adc_npcm_set8(actrl1, NPCM_ADCACTRL1_PWCTRL);
				break;
			case CHEN10_VIN14:
				adc_npcm_set8(ctrl0, 0x0AU);
				adc_npcm_set8(ctrl6, BIT(2));
				break;
			case CHEN11_THR14:
				adc_npcm_set8(ctrl0, 0x0AU);
				adc_npcm_clear8(ctrl6, BIT(2));
				/* Set voltage smaller than 2.048 V */
				adc_npcm_set8(actrl1, NPCM_ADCACTRL1_PWCTRL);
				break;
			case CHEN12_VIN1:
				adc_npcm_set8(ctrl0, 0x0BU);
				adc_npcm_set8(ctrl6, BIT(3));
				break;
			case CHEN13_THR1:
				adc_npcm_set8(ctrl0, 0x0BU);
				adc_npcm_clear8(ctrl6, BIT(3));
				/* Set voltage smaller than 2.048 V */
				adc_npcm_set8(actrl1, NPCM_ADCACTRL1_PWCTRL);
				break;
			case CHEN14_VIN2:
				adc_npcm_set8(ctrl0, 0x0CU);
				adc_npcm_set8(ctrl6, BIT(4));
				break;
			case CHEN15_THR2:
				adc_npcm_set8(ctrl0, 0x0CU);
				adc_npcm_clear8(ctrl6, BIT(4));
				/* Set voltage smaller than 2.048 V */
				adc_npcm_set8(actrl1, NPCM_ADCACTRL1_PWCTRL);
				break;
			case CHEN16_VIN3:
				adc_npcm_set8(ctrl0, 0x0DU);
				break;
			case CHEN17_VTT:
				adc_npcm_set8(ctrl0, 0x0EU);
				break;
			case CHEN18_VBAT:
				adc_npcm_set8(ctrl0, 0x0FU);
				break;
			default:
				break;
			}
		} else {
			adc_npcm_set8(ctrl0, data->cur_channel);
		}
	}

	/* Clear the status, then start the conversion with its interrupt enabled */
	sys_write16(sys_read16(config->base + NPCM_DSADCSTS), config->base + NPCM_DSADCSTS);
	sys_write16(sys_read16(config->base + NPCM_DSADCCFG) | NPCM_DSADCCFG_ICEN |
			    NPCM_DSADCCFG_START,
		    config->base + NPCM_DSADCCFG);
}

static void adc_npcm_isr(const struct device *dev)
{
	const struct adc_npcm_config *config = dev->config;
	struct adc_npcm_data *data = dev->data;
	uint16_t result;

	sys_write16(sys_read16(config->base + NPCM_DSADCSTS), config->base + NPCM_DSADCSTS);

	result = sys_read16(config->base + NPCM_TCHDAT) & ~NPCM_TCHDAT_NEW;
	/*
	 * Inputs above VREF are measured at half scale. Thermistor and
	 * temperature diode inputs are below VREF and returned as read.
	 */
	if (data->cur_channel <= CHEN18_VBAT && data->cur_channel != CHEN7_THR16 &&
	    data->cur_channel != CHEN9_THR15 && data->cur_channel != CHEN11_THR14 &&
	    data->cur_channel != CHEN13_THR1 && data->cur_channel != CHEN15_THR2) {
		result <<= 1;
	}

	if (data->buffer < data->buf_end) {
		*data->buffer++ = result;
	}
	data->channels &= ~BIT(data->cur_channel);

	if (data->channels != 0U) {
		adc_npcm_start_convert(dev);
	} else {
		adc_context_on_sampling_done(&data->ctx, dev);
	}
}

static int adc_npcm_validate_buffer_size(const struct adc_sequence *sequence)
{
	size_t needed = 0;
	uint32_t mask;

	for (mask = sequence->channels; mask != 0U; mask &= mask - 1U) {
		needed++;
	}

	needed *= sizeof(uint16_t);
	if (sequence->options != NULL) {
		needed *= 1U + sequence->options->extra_samplings;
	}

	if (sequence->buffer_size < needed) {
		return -ENOMEM;
	}

	return 0;
}

static int adc_npcm_start_read(const struct device *dev, const struct adc_sequence *sequence)
{
	const struct adc_npcm_config *config = dev->config;
	struct adc_npcm_data *data = dev->data;
	int ret;

	if (sequence->channels == 0U ||
	    (sequence->channels & ~BIT_MASK(config->channel_count)) != 0U) {
		LOG_ERR("Invalid ADC channels");
		return -EINVAL;
	}

	if (sequence->resolution != NPCM_ADC_RESOLUTION) {
		LOG_ERR("Unsupported resolution %d", sequence->resolution);
		return -ENOTSUP;
	}

	if (sequence->oversampling != 0U) {
		LOG_ERR("Oversampling is not supported");
		return -ENOTSUP;
	}

	ret = adc_npcm_validate_buffer_size(sequence);
	if (ret != 0) {
		LOG_ERR("ADC buffer size too small");
		return ret;
	}

	data->buffer = sequence->buffer;
	data->buf_end = data->buffer + sequence->buffer_size / sizeof(uint16_t);

	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct adc_npcm_data *data = CONTAINER_OF(ctx, struct adc_npcm_data, ctx);

	data->repeat_buffer = data->buffer;
	data->channels = ctx->sequence.channels;

	adc_npcm_start_convert(data->dev);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct adc_npcm_data *data = CONTAINER_OF(ctx, struct adc_npcm_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

static int adc_npcm_channel_setup(const struct device *dev,
				  const struct adc_channel_cfg *channel_cfg)
{
	const struct adc_npcm_config *config = dev->config;
	uint8_t channel_id = channel_cfg->channel_id;

	if (channel_id >= config->channel_count) {
		LOG_ERR("Invalid channel %d", channel_id);
		return -EINVAL;
	}

	if (channel_cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		LOG_ERR("Unsupported channel acquisition time");
		return -ENOTSUP;
	}

	if (channel_cfg->differential) {
		LOG_ERR("Differential channels are not supported");
		return -ENOTSUP;
	}

	if (channel_cfg->gain != ADC_GAIN_1) {
		LOG_ERR("Unsupported channel gain %d", channel_cfg->gain);
		return -ENOTSUP;
	}

	if (channel_cfg->reference != ADC_REF_INTERNAL) {
		LOG_ERR("Unsupported channel reference");
		return -ENOTSUP;
	}

	return 0;
}

static int adc_npcm_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct adc_npcm_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = adc_npcm_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int adc_npcm_read_async(const struct device *dev, const struct adc_sequence *sequence,
			       struct k_poll_signal *async)
{
	struct adc_npcm_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = adc_npcm_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif /* CONFIG_ADC_ASYNC */

static int adc_npcm_init(const struct device *dev)
{
	const struct adc_npcm_config *config = dev->config;
	struct adc_npcm_data *data = dev->data;
	int ret;

	if (config->channel_count > NPCM_ADC_CHANNEL_NUM) {
		LOG_ERR("Too many channels %d", config->channel_count);
		return -EINVAL;
	}

	if (!device_is_ready(config->clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clk_dev);
		return -ENODEV;
	}

	ret = clock_control_on(config->clk_dev, (clock_control_subsys_t)config->clk_id);
	if (ret < 0) {
		LOG_ERR("Turn on ADC clock failed (%d)", ret);
		return ret;
	}

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("ADC pinctrl setup failed (%d)", ret);
		return ret;
	}

	data->dev = dev;

	config->irq_config_func();

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

#define NPCM_ADC_INIT(n)                                                                           \
	static void adc_npcm_irq_config_##n(void)                                                  \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), adc_npcm_isr,               \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static DEVICE_API(adc, adc_npcm_driver_api_##n) = {                                        \
		.channel_setup = adc_npcm_channel_setup,                                           \
		.read = adc_npcm_read,                                                             \
		.ref_internal = DT_INST_PROP(n, vref_mv),                                          \
		IF_ENABLED(CONFIG_ADC_ASYNC, (.read_async = adc_npcm_read_async,))                 \
	};                                                                                         \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static const struct adc_npcm_config adc_npcm_config_##n = {                                \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.channel_count = DT_INST_PROP(n, channel_count),                                   \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                  \
		.clk_id = DT_INST_PHA(n, clocks, clk_id),                                          \
		.irq_config_func = adc_npcm_irq_config_##n,                                        \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
	};                                                                                         \
                                                                                                   \
	static struct adc_npcm_data adc_npcm_data_##n = {                                          \
		ADC_CONTEXT_INIT_TIMER(adc_npcm_data_##n, ctx),                                    \
		ADC_CONTEXT_INIT_LOCK(adc_npcm_data_##n, ctx),                                     \
		ADC_CONTEXT_INIT_SYNC(adc_npcm_data_##n, ctx),                                     \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, adc_npcm_init, NULL, &adc_npcm_data_##n, &adc_npcm_config_##n,    \
			      PRE_KERNEL_1, CONFIG_ADC_INIT_PRIORITY, &adc_npcm_driver_api_##n);

DT_INST_FOREACH_STATUS_OKAY(NPCM_ADC_INIT)
