/*
 * Copyright (c) 2025 Baumer Group
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/dt-bindings/adc/ads1x20-adc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <string.h>

#define ADC_CONTEXT_USES_KERNEL_TIMER 1

#include "adc_context.h"

LOG_MODULE_REGISTER(ads1220, CONFIG_ADC_LOG_LEVEL);

/** Number of configuration registers */
#define ADS1220_REG_COUNT 4

/** Number of channel ids, each with its own configuration */
#define ADS1220_CHANNELS 8

/** Internal reference voltage in mV */
#define ADS1220_REF_INTERNAL 2048

/** Nominal frequency of the internal oscillator in Hz */
#define ADS1220_OSCILLATOR_HZ 4096000U

/** Supported frequency range of an external clock in Hz */
#define ADS1220_OSCILLATOR_MIN_HZ 500000U
#define ADS1220_OSCILLATOR_MAX_HZ 4500000U

/* Commands */
#define ADS1220_CMD_RESET          0x06U
#define ADS1220_CMD_START_SYNC     0x08U
#define ADS1220_CMD_RDATA          0x10U
#define ADS1220_CMD_RREG(reg, num) (0x20U | ((reg) << 2) | ((num) - 1U))
#define ADS1220_CMD_WREG(reg, num) (0x40U | ((reg) << 2) | ((num) - 1U))

/* Configuration register 0 */
#define ADS1220_REG0_MUX            GENMASK(7, 4)
#define ADS1220_REG0_GAIN           GENMASK(3, 1)
#define ADS1220_REG0_PGA_BYPASS     BIT(0)
#define ADS1220_MUX_AIN0_AVSS       0x8U
#define ADS1220_MUX_REF_MONITOR     0xCU
#define ADS1220_MUX_SUPPLY_MONITOR  0xDU
#define ADS1220_MUX_SHORTED         0xEU
/** Highest gain setting (2^2 = 4) at which the PGA can be bypassed */
#define ADS1220_PGA_BYPASS_MAX_GAIN 2U

/* Configuration register 1 */
#define ADS1220_REG1_DR   GENMASK(7, 5)
#define ADS1220_REG1_MODE GENMASK(4, 3)
#define ADS1220_REG1_CM   BIT(2)

/* Configuration register 2 */
#define ADS1220_REG2_VREF      GENMASK(7, 6)
#define ADS1220_REG2_50_60     GENMASK(5, 4)
#define ADS1220_REG2_IDAC      GENMASK(2, 0)
#define ADS1220_VREF_INTERNAL  0x0U
#define ADS1220_VREF_EXTERNAL0 0x1U
#define ADS1220_VREF_EXTERNAL1 0x2U
#define ADS1220_VREF_SUPPLY    0x3U
#define ADS1220_50_60_NONE     0x0U

/* Configuration register 3 */
#define ADS1220_REG3_I1MUX GENMASK(7, 5)
#define ADS1220_REG3_I2MUX GENMASK(4, 2)

/** Delay after power-up before the first command */
#define ADS1220_STARTUP_DELAY_US 50U

/** Margin on the conversion time for the start of the conversion */
#define ADS1220_CONVERSION_MARGIN_US 100U

/** Configuration transfer: WREG, 4 registers, RREG, 4 registers read back */
#define ADS1220_CONFIG_LEN (1 + ADS1220_REG_COUNT + 1 + ADS1220_REG_COUNT)

/** Offset of the read back registers in the configuration transfer */
#define ADS1220_CONFIG_RREG_OFFSET (1 + ADS1220_REG_COUNT + 1)

/** Maximum length of a result read: RDATA and 3 bytes */
#define ADS1220_READ_LEN_MAX 4

/** Number of results of a majority read */
#define ADS1220_MAJORITY_COUNT 3

/** Value of an unknown register, bit 0 of register 3 is reserved and always 0 */
#define ADS1220_REG_UNKNOWN 0xFFU

/** Data rates in SPS in normal mode, index is the DR value */
static const uint16_t ads1220_sps[] = {20, 45, 90, 175, 330, 600, 1000};

struct ads1220_config {
	/** SPI bus configuration */
	struct spi_dt_spec bus;
	/** Data ready GPIO specification (optional) */
	struct gpio_dt_spec gpio_data_ready;
	/** IDAC1 and IDAC2 routing of channels without zephyr,current-source-pin */
	uint8_t idac1_routing;
	uint8_t idac2_routing;
	/** IDAC current, value of the IDAC bits */
	uint8_t idac_magnitude;
	/** Data rate of channels with ADC_ACQ_TIME_DEFAULT */
	uint8_t data_rate;
	/** Operating mode of channels with ADC_ACQ_TIME_DEFAULT */
	uint8_t operating_mode;
	/** 50/60 Hz rejection filter, value of the 50/60 bits */
	uint8_t rejection_filter;
	bool pga_bypass;
	bool continuous_convert;
	/** Read every result three times */
	bool majority_read;
	/** Resolution of the results in bits */
	uint8_t resolution;
	/** Oscillator frequency in Hz (internal: 4.096 MHz, external: 0.5-4.5 MHz) */
	uint32_t oscillator_frequency_hz;
	/** Uptime in ms from which the device is supplied */
	uint32_t power_up_time_ms;
	/** Time from a configuration change to the start of the conversion */
	uint32_t settling_time_us;
	/** Configuration of channel_0 from the devicetree, if the node has one */
	const struct adc_channel_cfg *dts_channel_cfg;
	/** Stack of the acquisition work queue */
	k_thread_stack_t *stack;
	size_t stack_size;
};

/** Configuration of a channel id */
struct ads1220_channel {
	/** Configuration registers 0 to 3 */
	uint8_t regs[ADS1220_REG_COUNT];
	/** Time from START/SYNC to the result */
	uint32_t conversion_us;
};

struct ads1220_data {
	/** ADC context for timing and synchronization */
	struct adc_context ctx;
	/** Own device, for the work handler */
	const struct device *dev;
	/** Acquisition work, runs one sampling */
	struct k_work work;
	/** Work queue of the instance, conversions of different instances run in parallel */
	struct k_work_q workq;
	/** Configuration per channel id */
	struct ads1220_channel channels[ADS1220_CHANNELS];
	/** Channel ids with a configuration */
	uint32_t configured;
	/** Registers in the device, ADS1220_REG_UNKNOWN if unknown */
	uint8_t config_regs[ADS1220_REG_COUNT];
	/** The device was reset since boot or the last error */
	bool ready;
	/** Channels of the current sampling that are left */
	uint32_t pending;
	/** Current buffer pointer for conversions */
	uint8_t *buffer;
	/** Start of the results of the current sampling */
	uint8_t *repeat_buffer;
	struct k_sem data_ready_signal;
	/** GPIO callback for data ready interrupt */
	struct gpio_callback callback_data_ready;
};

static int ads1220_transceive(const struct device *dev, const uint8_t *tx, uint8_t *rx, size_t len)
{
	const struct ads1220_config *config = dev->config;
	const struct spi_buf tx_buf = {.buf = (void *)tx, .len = len};
	const struct spi_buf rx_buf = {.buf = rx, .len = len};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};

	return spi_transceive_dt(&config->bus, &tx_set, &rx_set);
}

static int ads1220_send_command(const struct device *dev, uint8_t cmd)
{
	uint8_t rx;

	return ads1220_transceive(dev, &cmd, &rx, sizeof(cmd));
}

/*
 * Pause before a repetition, after every second failed attempt. Two short disturbances in a
 * row are unlikely, a longer one is waited out.
 */
static void ads1220_retry_pause(int attempt)
{
	if ((attempt > 0) && ((attempt % 2) == 0)) {
		k_usleep(CONFIG_ADC_ADS1220_RETRY_PAUSE_US);
	}
}

static int ads1220_reset(const struct device *dev)
{
	const struct ads1220_config *config = dev->config;
	struct ads1220_data *data = dev->data;
	int64_t wait_ms;
	int ret;

	wait_ms = (int64_t)config->power_up_time_ms - k_uptime_get();
	if (wait_ms > 0) {
		k_msleep((int32_t)wait_ms);
	}

	ret = ads1220_send_command(dev, ADS1220_CMD_RESET);
	if (ret < 0) {
		LOG_ERR("%s: reset failed: %d", dev->name, ret);
		return ret;
	}

	/* 50 us + 32 clock periods until the device accepts commands */
	k_usleep(50U + DIV_ROUND_UP(32U * USEC_PER_SEC, config->oscillator_frequency_hz));

	memset(data->config_regs, ADS1220_REG_UNKNOWN, sizeof(data->config_regs));
	data->ready = true;

	return 0;
}

/* Write all configuration registers and read them back in the same transfer */
static int ads1220_write_config(const struct device *dev, const uint8_t regs[ADS1220_REG_COUNT])
{
	struct ads1220_data *data = dev->data;
	uint8_t tx[ADS1220_CONFIG_LEN] = {0};
	uint8_t rx[ADS1220_CONFIG_LEN];
	const uint8_t *readback = &rx[ADS1220_CONFIG_RREG_OFFSET];
	int ret;

	tx[0] = ADS1220_CMD_WREG(0U, ADS1220_REG_COUNT);
	memcpy(&tx[1], regs, ADS1220_REG_COUNT);
	tx[1 + ADS1220_REG_COUNT] = ADS1220_CMD_RREG(0U, ADS1220_REG_COUNT);

	memset(data->config_regs, ADS1220_REG_UNKNOWN, sizeof(data->config_regs));

	for (int attempt = 0; attempt < CONFIG_ADC_ADS1220_ATTEMPTS; attempt++) {
		ads1220_retry_pause(attempt);

		ret = ads1220_transceive(dev, tx, rx, sizeof(tx));
		if (ret < 0) {
			return ret;
		}

		if (memcmp(readback, regs, ADS1220_REG_COUNT) == 0) {
			memcpy(data->config_regs, regs, ADS1220_REG_COUNT);
			return 0;
		}

		LOG_DBG("%s: read back %02x %02x %02x %02x, written %02x %02x %02x %02x", dev->name,
			readback[0], readback[1], readback[2], readback[3], regs[0], regs[1],
			regs[2], regs[3]);
	}

	LOG_ERR("%s: configuration does not read back", dev->name);

	return -EIO;
}

static void ads1220_data_ready_handler(const struct device *port, struct gpio_callback *gpio_cb,
				       gpio_port_pins_t pins)
{
	struct ads1220_data *data = CONTAINER_OF(gpio_cb, struct ads1220_data, callback_data_ready);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	k_sem_give(&data->data_ready_signal);
}

static int ads1220_convert(const struct device *dev, const struct ads1220_channel *channel)
{
	const struct ads1220_config *config = dev->config;
	struct ads1220_data *data = dev->data;
	int ret;

	k_sem_reset(&data->data_ready_signal);

	ret = ads1220_send_command(dev, ADS1220_CMD_START_SYNC);
	if (ret < 0) {
		LOG_ERR("%s: unable to send START/SYNC command", dev->name);
		return ret;
	}

	/*
	 * In the continuous conversion mode the device signals the conversions that run before
	 * START/SYNC restarts them. Drop such an edge, it does not belong to this conversion.
	 */
	if (config->continuous_convert) {
		k_sem_reset(&data->data_ready_signal);
	}

	if (config->gpio_data_ready.port == NULL) {
		k_usleep(channel->conversion_us);
		return 0;
	}

	ret = k_sem_take(
		&data->data_ready_signal,
		K_USEC(channel->conversion_us +
		       (CONFIG_ADC_ADS1220_WAIT_FOR_COMPLETION_TIMEOUT_MS * USEC_PER_MSEC)));
	if (ret < 0) {
		LOG_ERR("%s: waiting for data to be ready failed", dev->name);
		return -ETIMEDOUT;
	}

	return 0;
}

static int32_t ads1220_decode(const struct device *dev, const uint8_t *buf)
{
	const struct ads1220_config *config = dev->config;

	if (config->resolution == 16) {
		return (int16_t)sys_get_be16(buf);
	}

	return sign_extend(sys_get_be24(buf), 23);
}

/*
 * Read the result. With ti,majority-read the result is read three times in one transfer, the
 * device does not decode commands while it shifts out a result, so the next RDATA follows
 * directly.
 */
static int ads1220_read_sample(const struct device *dev, int32_t *result)
{
	const struct ads1220_config *config = dev->config;
	const size_t len = 1 + (config->resolution / 8);
	uint8_t tx[ADS1220_MAJORITY_COUNT * ADS1220_READ_LEN_MAX] = {0};
	uint8_t rx[ADS1220_MAJORITY_COUNT * ADS1220_READ_LEN_MAX];
	int32_t val[ADS1220_MAJORITY_COUNT];
	int ret;

	for (int i = 0; i < ADS1220_MAJORITY_COUNT; i++) {
		tx[i * len] = ADS1220_CMD_RDATA;
	}

	if (!config->majority_read) {
		ret = ads1220_transceive(dev, tx, rx, len);
		if (ret < 0) {
			return ret;
		}

		*result = ads1220_decode(dev, &rx[1]);
		return 0;
	}

	for (int attempt = 0; attempt < CONFIG_ADC_ADS1220_ATTEMPTS; attempt++) {
		ads1220_retry_pause(attempt);

		ret = ads1220_transceive(dev, tx, rx, ADS1220_MAJORITY_COUNT * len);
		if (ret < 0) {
			return ret;
		}

		for (int i = 0; i < ADS1220_MAJORITY_COUNT; i++) {
			val[i] = ads1220_decode(dev, &rx[(i * len) + 1]);
		}

		if ((val[0] == val[1]) || (val[0] == val[2])) {
			*result = val[0];
			return 0;
		}

		if (val[1] == val[2]) {
			*result = val[1];
			return 0;
		}

		LOG_DBG("%s: results %d %d %d differ", dev->name, val[0], val[1], val[2]);
	}

	LOG_ERR("%s: no two equal results", dev->name);

	return -EIO;
}

static int ads1220_measure(const struct device *dev, uint8_t channel_id, int32_t *result)
{
	const struct ads1220_config *config = dev->config;
	struct ads1220_data *data = dev->data;
	const struct ads1220_channel *channel = &data->channels[channel_id];
	int ret;

	if (!data->ready) {
		ret = ads1220_reset(dev);
		if (ret < 0) {
			return ret;
		}
	}

	if (memcmp(data->config_regs, channel->regs, ADS1220_REG_COUNT) != 0) {
		ret = ads1220_write_config(dev, channel->regs);
		if (ret < 0) {
			return ret;
		}

		if (config->settling_time_us > 0) {
			k_usleep(config->settling_time_us);
		}
	}

	ret = ads1220_convert(dev, channel);
	if (ret < 0) {
		return ret;
	}

	return ads1220_read_sample(dev, result);
}

/* Measure all channels of a sampling in ascending order */
static int ads1220_acquire(const struct device *dev)
{
	const struct ads1220_config *config = dev->config;
	struct ads1220_data *data = dev->data;
	int32_t result;
	uint8_t channel_id;
	int ret;

	while (data->pending != 0) {
		channel_id = find_lsb_set(data->pending) - 1;

		ret = ads1220_measure(dev, channel_id, &result);
		if (ret < 0) {
			/* Reset and configure the device again on the next read */
			data->ready = false;
			return ret;
		}

		if (config->resolution == 16) {
			*(int16_t *)data->buffer = (int16_t)result;
			data->buffer += sizeof(int16_t);
		} else {
			*(int32_t *)data->buffer = result;
			data->buffer += sizeof(int32_t);
		}

		data->pending &= ~BIT(channel_id);
	}

	return 0;
}

static void ads1220_acquisition_work(struct k_work *work)
{
	struct ads1220_data *data = CONTAINER_OF(work, struct ads1220_data, work);
	const struct device *dev = data->dev;
	int ret;

	ret = ads1220_acquire(dev);
	if (ret < 0) {
		if ((data->ctx.sequence.options != NULL) &&
		    (data->ctx.sequence.options->interval_us != 0U)) {
			adc_context_disable_timer(&data->ctx);
		}

		adc_context_complete(&data->ctx, ret);
		return;
	}

	adc_context_on_sampling_done(&data->ctx, dev);
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct ads1220_data *data = CONTAINER_OF(ctx, struct ads1220_data, ctx);

	data->pending = ctx->sequence.channels;
	data->repeat_buffer = data->buffer;

	(void)k_work_submit_to_queue(&data->workq, &data->work);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct ads1220_data *data = CONTAINER_OF(ctx, struct ads1220_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

static int ads1220_config_mux(const struct adc_channel_cfg *channel_cfg, uint8_t *mux)
{
	static const uint8_t pairs[][2] = {
		{ADS1X20_AIN0, ADS1X20_AIN1}, {ADS1X20_AIN0, ADS1X20_AIN2},
		{ADS1X20_AIN0, ADS1X20_AIN3}, {ADS1X20_AIN1, ADS1X20_AIN2},
		{ADS1X20_AIN1, ADS1X20_AIN3}, {ADS1X20_AIN2, ADS1X20_AIN3},
		{ADS1X20_AIN1, ADS1X20_AIN0}, {ADS1X20_AIN3, ADS1X20_AIN2},
	};
	uint8_t pos = channel_cfg->input_positive;

	if (channel_cfg->differential) {
		/* The MUX value is the index of the pair */
		for (size_t i = 0; i < ARRAY_SIZE(pairs); i++) {
			if ((pairs[i][0] == pos) && (pairs[i][1] == channel_cfg->input_negative)) {
				*mux = i;
				return 0;
			}
		}

		LOG_ERR("Invalid differential input pair: %u-%u", pos, channel_cfg->input_negative);
		return -EINVAL;
	}

	switch (pos) {
	case ADS1X20_AIN0:
	case ADS1X20_AIN1:
	case ADS1X20_AIN2:
	case ADS1X20_AIN3:
		*mux = ADS1220_MUX_AIN0_AVSS + pos;
		break;
	case ADS1X20_REF_MONITOR:
		*mux = ADS1220_MUX_REF_MONITOR;
		break;
	case ADS1X20_SUPPLY_MONITOR:
		*mux = ADS1220_MUX_SUPPLY_MONITOR;
		break;
	case ADS1X20_INPUTS_SHORTED:
		*mux = ADS1220_MUX_SHORTED;
		break;
	default:
		LOG_ERR("Invalid input: %u", pos);
		return -EINVAL;
	}

	return 0;
}

static int ads1220_config_gain(enum adc_gain gain, uint8_t *gain_config)
{
	switch (gain) {
	case ADC_GAIN_1:
		*gain_config = 0;
		break;
	case ADC_GAIN_2:
		*gain_config = 1;
		break;
	case ADC_GAIN_4:
		*gain_config = 2;
		break;
	case ADC_GAIN_8:
		*gain_config = 3;
		break;
	case ADC_GAIN_16:
		*gain_config = 4;
		break;
	case ADC_GAIN_32:
		*gain_config = 5;
		break;
	case ADC_GAIN_64:
		*gain_config = 6;
		break;
	case ADC_GAIN_128:
		*gain_config = 7;
		break;
	default:
		LOG_ERR("Invalid gain: %d", gain);
		return -EINVAL;
	}

	return 0;
}

static int ads1220_config_reference(enum adc_reference reference, uint8_t *vref)
{
	switch (reference) {
	case ADC_REF_INTERNAL:
		*vref = ADS1220_VREF_INTERNAL;
		break;
	case ADC_REF_EXTERNAL0:
		*vref = ADS1220_VREF_EXTERNAL0;
		break;
	case ADC_REF_EXTERNAL1:
		*vref = ADS1220_VREF_EXTERNAL1;
		break;
	case ADC_REF_VDD_1:
		*vref = ADS1220_VREF_SUPPLY;
		break;
	default:
		LOG_ERR("Invalid reference: %d", reference);
		return -EINVAL;
	}

	return 0;
}

static int ads1220_config_data_rate(const struct device *dev, uint16_t acquisition_time,
				    uint8_t *data_rate, uint8_t *mode)
{
	const struct ads1220_config *config = dev->config;
	uint16_t value = ADC_ACQ_TIME_VALUE(acquisition_time);
	uint16_t rate;
	uint16_t op_mode;

	if (acquisition_time == ADC_ACQ_TIME_DEFAULT) {
		*data_rate = config->data_rate;
		*mode = config->operating_mode;
		return 0;
	}

	if (ADC_ACQ_TIME_UNIT(acquisition_time) != ADC_ACQ_TIME_TICKS) {
		LOG_ERR("Invalid acquisition time 0x%04x, use ADS1X20_ACQ_TIME()",
			acquisition_time);
		return -EINVAL;
	}

	rate = value & 0x7U;
	op_mode = value >> 3;

	if ((rate >= ARRAY_SIZE(ads1220_sps)) || (op_mode > ADS1X20_MODE_TURBO)) {
		LOG_ERR("Invalid data rate %u or operating mode %u", rate, op_mode);
		return -EINVAL;
	}

	*data_rate = (uint8_t)rate;
	*mode = (uint8_t)op_mode;

	return 0;
}

/* Time from START/SYNC to the result, with 25 % margin for the tolerance of the oscillator */
static uint32_t ads1220_conversion_us(const struct device *dev, uint8_t data_rate, uint8_t mode)
{
	const struct ads1220_config *config = dev->config;
	uint64_t period_us = USEC_PER_SEC / ads1220_sps[data_rate];

	if (mode == ADS1X20_MODE_DUTY_CYCLE) {
		period_us *= 4U;
	} else if (mode == ADS1X20_MODE_TURBO) {
		period_us /= 2U;
	} else {
		/* The normal mode uses the nominal period */
	}

	/* The data rates scale with the frequency of an external clock */
	period_us =
		DIV_ROUND_UP(period_us * ADS1220_OSCILLATOR_HZ, config->oscillator_frequency_hz);

	return (uint32_t)(period_us + (period_us / 4U) + ADS1220_CONVERSION_MARGIN_US);
}

/*
 * Store the registers of a channel. The device is configured when a read switches to the
 * channel.
 */
static int ads1220_channel_setup(const struct device *dev,
				 const struct adc_channel_cfg *channel_cfg)
{
	const struct ads1220_config *config = dev->config;
	struct ads1220_data *data = dev->data;
	struct ads1220_channel *channel;
	uint8_t mux, gain, vref, data_rate, mode;
	uint8_t i1mux = config->idac1_routing;
	uint8_t i2mux = config->idac2_routing;
	uint8_t idac = 0;
	uint8_t filter = ADS1220_50_60_NONE;
	int ret;

	if (channel_cfg->channel_id >= ADS1220_CHANNELS) {
		LOG_ERR("Invalid channel id %u", channel_cfg->channel_id);
		return -EINVAL;
	}

	ret = ads1220_config_mux(channel_cfg, &mux);
	if (ret < 0) {
		return ret;
	}

	ret = ads1220_config_gain(channel_cfg->gain, &gain);
	if (ret < 0) {
		return ret;
	}

	ret = ads1220_config_reference(channel_cfg->reference, &vref);
	if (ret < 0) {
		return ret;
	}

	ret = ads1220_config_data_rate(dev, channel_cfg->acquisition_time, &data_rate, &mode);
	if (ret < 0) {
		return ret;
	}

	if (channel_cfg->current_source_pin_set) {
		i1mux = channel_cfg->current_source_pin[0];
		i2mux = channel_cfg->current_source_pin[1];

		if ((i1mux > ADS1X20_IDAC_REFN0) || (i2mux > ADS1X20_IDAC_REFN0)) {
			LOG_ERR("Invalid IDAC routing %u/%u", i1mux, i2mux);
			return -EINVAL;
		}
	}

	if ((i1mux != ADS1X20_IDAC_OFF) || (i2mux != ADS1X20_IDAC_OFF)) {
		idac = config->idac_magnitude;
	}

	/* The 50/60 Hz rejection is only specified for 20 SPS in normal mode */
	if ((data_rate == ADS1X20_DR_20) && (mode == ADS1X20_MODE_NORMAL)) {
		filter = config->rejection_filter;
	}

	channel = &data->channels[channel_cfg->channel_id];

	channel->regs[0] = FIELD_PREP(ADS1220_REG0_MUX, mux) | FIELD_PREP(ADS1220_REG0_GAIN, gain);
	if (config->pga_bypass && (gain <= ADS1220_PGA_BYPASS_MAX_GAIN)) {
		channel->regs[0] |= ADS1220_REG0_PGA_BYPASS;
	}

	channel->regs[1] =
		FIELD_PREP(ADS1220_REG1_DR, data_rate) | FIELD_PREP(ADS1220_REG1_MODE, mode);
	if (config->continuous_convert) {
		channel->regs[1] |= ADS1220_REG1_CM;
	}

	channel->regs[2] = FIELD_PREP(ADS1220_REG2_VREF, vref) |
			   FIELD_PREP(ADS1220_REG2_50_60, filter) |
			   FIELD_PREP(ADS1220_REG2_IDAC, idac);
	channel->regs[3] =
		FIELD_PREP(ADS1220_REG3_I1MUX, i1mux) | FIELD_PREP(ADS1220_REG3_I2MUX, i2mux);
	channel->conversion_us = ads1220_conversion_us(dev, data_rate, mode);

	data->configured |= BIT(channel_cfg->channel_id);

	return 0;
}

static int ads1220_validate_sequence(const struct device *dev, const struct adc_sequence *sequence)
{
	const struct ads1220_config *config = dev->config;
	struct ads1220_data *data = dev->data;
	size_t sample_size;
	size_t needed;

	if (sequence->resolution != config->resolution) {
		LOG_ERR("Invalid resolution %d, must be %d", sequence->resolution,
			config->resolution);
		return -EINVAL;
	}

	if ((sequence->channels == 0) || ((sequence->channels & ~data->configured) != 0)) {
		LOG_ERR("Invalid channels 0x%08x, not set up", sequence->channels);
		return -EINVAL;
	}

	if (sequence->oversampling != 0) {
		LOG_ERR("Oversampling not supported");
		return -ENOTSUP;
	}

	if (config->resolution == 16) {
		sample_size = sizeof(int16_t);
	} else {
		sample_size = sizeof(int32_t);
	}

	needed = POPCOUNT(sequence->channels) * sample_size;
	if (sequence->options != NULL) {
		needed *= (1 + sequence->options->extra_samplings);
	}

	if (sequence->buffer_size < needed) {
		LOG_ERR("Buffer size %zu too small, need %zu", sequence->buffer_size, needed);
		return -ENOMEM;
	}

	return 0;
}

static int ads1220_start_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct ads1220_data *data = dev->data;
	int ret;

	ret = ads1220_validate_sequence(dev, sequence);
	if (ret < 0) {
		return ret;
	}

	data->buffer = sequence->buffer;

	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int ads1220_read_async(const struct device *dev, const struct adc_sequence *sequence,
			      struct k_poll_signal *async)
{
	struct ads1220_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, async != NULL, async);
	ret = ads1220_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

static int ads1220_read(const struct device *dev, const struct adc_sequence *sequence)
{
	return ads1220_read_async(dev, sequence, NULL);
}

static int ads1220_init_data_ready(const struct device *dev)
{
	const struct ads1220_config *config = dev->config;
	struct ads1220_data *data = dev->data;
	int ret;

	if (config->gpio_data_ready.port == NULL) {
		return 0;
	}

	if (!gpio_is_ready_dt(&config->gpio_data_ready)) {
		LOG_ERR("DRDY GPIO port not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->gpio_data_ready, GPIO_INPUT);
	if (ret < 0) {
		LOG_ERR("Failed to configure DRDY GPIO: %d", ret);
		return ret;
	}

	gpio_init_callback(&data->callback_data_ready, ads1220_data_ready_handler,
			   BIT(config->gpio_data_ready.pin));

	ret = gpio_add_callback_dt(&config->gpio_data_ready, &data->callback_data_ready);
	if (ret < 0) {
		LOG_ERR("Failed to add DRDY callback: %d", ret);
		return ret;
	}

	ret = gpio_pin_interrupt_configure_dt(&config->gpio_data_ready, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret < 0) {
		LOG_ERR("Failed to configure DRDY interrupt: %d", ret);
		return ret;
	}

	return 0;
}

static int ads1220_init(const struct device *dev)
{
	const struct ads1220_config *config = dev->config;
	struct ads1220_data *data = dev->data;
	const struct k_work_queue_config workq_config = {.name = dev->name};
	int ret;

	data->dev = dev;
	data->ready = false;
	memset(data->config_regs, ADS1220_REG_UNKNOWN, sizeof(data->config_regs));

	adc_context_init(&data->ctx);
	k_work_init(&data->work, ads1220_acquisition_work);
	k_sem_init(&data->data_ready_signal, 0, 1);

	if (!spi_is_ready_dt(&config->bus)) {
		LOG_ERR("%s: SPI device is not ready", dev->name);
		return -ENODEV;
	}

	ret = ads1220_init_data_ready(dev);
	if (ret < 0) {
		return ret;
	}

	/* A device that is supplied later is reset on its first use */
	if (config->power_up_time_ms == 0) {
		k_usleep(ADS1220_STARTUP_DELAY_US);

		ret = ads1220_reset(dev);
		if (ret < 0) {
			return ret;
		}
	}

	if (config->dts_channel_cfg != NULL) {
		ret = ads1220_channel_setup(dev, config->dts_channel_cfg);
		if (ret < 0) {
			LOG_ERR("Failed to setup default channel: %d", ret);
			return ret;
		}
	}

	k_work_queue_init(&data->workq);
	k_work_queue_start(&data->workq, config->stack, config->stack_size,
			   CONFIG_ADC_ADS1220_ACQUISITION_THREAD_PRIO, &workq_config);

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(adc, ads1220_driver_api) = {
	.channel_setup = ads1220_channel_setup,
	.read = ads1220_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = ads1220_read_async,
#endif
	.ref_internal = ADS1220_REF_INTERNAL,
};

#define ADS1220_CH0(inst) DT_CHILD(DT_DRV_INST(inst), channel_0)

#define ADS1220_DTS_CHANNEL(t, inst)                                                               \
	COND_CODE_1(DT_NODE_EXISTS(ADS1220_CH0(inst)),                                             \
		    (static const struct adc_channel_cfg t##_dts_channel_cfg_##inst =              \
			     ADC_CHANNEL_CFG_DT(ADS1220_CH0(inst));),                              \
		    ())

#define ADS1220_DTS_CHANNEL_CFG(t, inst)                                                           \
	COND_CODE_1(DT_NODE_EXISTS(ADS1220_CH0(inst)), (&t##_dts_channel_cfg_##inst), (NULL))

#define ADS1220_INIT(inst, t, res)                                                                 \
	BUILD_ASSERT(IN_RANGE(DT_INST_PROP(inst, oscillator_frequency), ADS1220_OSCILLATOR_MIN_HZ, \
			      ADS1220_OSCILLATOR_MAX_HZ),                                          \
		     "oscillator-frequency must be between 500 kHz and 4.5 MHz");                  \
	static K_KERNEL_STACK_DEFINE(t##_stack_##inst,                                             \
				     CONFIG_ADC_ADS1220_ACQUISITION_THREAD_STACK_SIZE);            \
	ADS1220_DTS_CHANNEL(t, inst)                                                               \
	static const struct ads1220_config t##_config_##inst = {                                   \
		.bus = SPI_DT_SPEC_INST_GET(inst, SPI_OP_MODE_CONTROLLER | SPI_MODE_CPHA |         \
							  SPI_WORD_SET(8)),                        \
		.gpio_data_ready = GPIO_DT_SPEC_INST_GET_OR(inst, drdy_gpios, {0}),                \
		.idac1_routing = DT_INST_PROP(inst, idac1_routing),                                \
		.idac2_routing = DT_INST_PROP(inst, idac2_routing),                                \
		.idac_magnitude = DT_INST_ENUM_IDX(inst, idac_magnitude_microamp),                 \
		.data_rate = DT_INST_PROP(inst, data_rate),                                        \
		.operating_mode = DT_INST_PROP(inst, operating_mode),                              \
		.rejection_filter = DT_INST_ENUM_IDX(inst, rejection_filter),                      \
		.pga_bypass = DT_INST_PROP(inst, pga_bypass),                                      \
		.continuous_convert = DT_INST_PROP(inst, continuous_convert),                      \
		.majority_read = DT_INST_PROP(inst, ti_majority_read),                             \
		.resolution = res,                                                                 \
		.oscillator_frequency_hz = DT_INST_PROP(inst, oscillator_frequency),               \
		.power_up_time_ms = DT_INST_PROP(inst, power_up_time_ms),                          \
		.settling_time_us = DT_INST_PROP(inst, settling_time_us),                          \
		.dts_channel_cfg = ADS1220_DTS_CHANNEL_CFG(t, inst),                               \
		.stack = t##_stack_##inst,                                                         \
		.stack_size = K_KERNEL_STACK_SIZEOF(t##_stack_##inst),                             \
	};                                                                                         \
	static struct ads1220_data t##_data_##inst;                                                \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, ads1220_init, NULL, &t##_data_##inst, &t##_config_##inst,      \
			      POST_KERNEL, CONFIG_ADC_INIT_PRIORITY, &ads1220_driver_api);

#define DT_DRV_COMPAT ti_ads1220
DT_INST_FOREACH_STATUS_OKAY_VARGS(ADS1220_INIT, ads1220, 24)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT ti_ads1120
DT_INST_FOREACH_STATUS_OKAY_VARGS(ADS1220_INIT, ads1120, 16)
