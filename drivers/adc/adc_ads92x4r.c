/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * TI ADS9224R (16-bit) / ADS9234R (14-bit): dual, simultaneous-sampling
 * SAR ADC.
 *
 * A rising edge on CONVST starts a conversion of both ADCs. Once READY
 * rises, the result of ADC_A is read on SDO-0A in a 16-bit frame (zone 1
 * transfer, SPI-00-S-SDR, the protocol after reset), while SDI sends a
 * NOP0 command. Registers are written in 16-bit command frames on SDI,
 * with CONVST high.
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(adc_ads92x4r, CONFIG_ADC_LOG_LEVEL);

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

/* The 2.5 V reference buffered by 1.6388: +/-4.096 V full scale */
#define ADS92X4R_REF_INTERNAL_MV 4096U

/* Command frame: OPCODE[3:0], ADDRESS[3:0], DATA[7:0] */
#define ADS92X4R_OP_NOP0           0x0U
#define ADS92X4R_OP_WRITE          0x1U
#define ADS92X4R_CMD(op, reg, val) (((op) << 12) | ((reg) << 8) | (val))

#define ADS92X4R_REG_POWER_DOWN_CFG       0x1U
#define ADS92X4R_REG_PROTOCOL_CFG         0x2U
#define ADS92X4R_REG_BUS_WIDTH            0x3U
#define ADS92X4R_REG_CRT_CFG              0x4U
#define ADS92X4R_REG_OUTPUT_DATA_WORD_CFG 0x5U
#define ADS92X4R_REG_DATA_AVG_CFG         0x6U
#define ADS92X4R_REG_REFBY2_OFFSET        0x7U

#define ADS92X4R_EN_REFBY2_OFFSET BIT(0)

/*
 * READY falls 0.9 ms after PD/RST rises, when the registers can be written.
 * The datasheet gives no maximum: without ready-gpios, wait twice as long.
 */
#define ADS92X4R_INIT_TIME_US    900U
#define ADS92X4R_INIT_WAIT_US    1800U
#define ADS92X4R_INIT_TIMEOUT_US 10000U
#define ADS92X4R_INIT_POLL_US    100U

/* Conversions reach their accuracy once the reference has settled */
#define ADS92X4R_WAKEUP_TIME_MS 150U

/* CONVST rising to READY rising: 315 ns (ADS9224R), 280 ns (ADS9234R) */
#define ADS92X4R_CONV_TIME_US    1U
#define ADS92X4R_CONV_TIMEOUT_US 10U

struct ads92x4r_config {
	struct spi_dt_spec spi;
	struct gpio_dt_spec convst_gpio;
	struct gpio_dt_spec reset_gpio;
	struct gpio_dt_spec ready_gpio;
	uint8_t resolution;
	bool refby2_offset;
};

struct ads92x4r_data {
	const struct device *dev;
	struct adc_context ctx;
	/* Earliest start of a conversion */
	k_timepoint_t ready;
	int16_t *buffer;
	int16_t *repeat_buffer;
	struct k_sem acq_sem;
	struct k_thread thread;

	K_KERNEL_STACK_MEMBER(stack, CONFIG_ADC_ADS92X4R_ACQUISITION_THREAD_STACK_SIZE);
};

/* One 16-bit frame: a command on SDI, the output data word from SDO-0A */
static int ads92x4r_frame(const struct device *dev, uint16_t cmd, uint16_t *word)
{
	const struct ads92x4r_config *config = dev->config;
	uint8_t tx[2];
	uint8_t rx[2];
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf rx_buf = {.buf = rx, .len = sizeof(rx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1U};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1U};
	int ret;

	sys_put_be16(cmd, tx);

	ret = spi_transceive_dt(&config->spi, &tx_set, &rx_set);
	if ((ret == 0) && (word != NULL)) {
		*word = sys_get_be16(rx);
	}

	return ret;
}

static int ads92x4r_reg_write(const struct device *dev, uint8_t reg, uint8_t val)
{
	int ret;

	ret = ads92x4r_frame(dev, ADS92X4R_CMD(ADS92X4R_OP_WRITE, reg, val), NULL);
	if (ret != 0) {
		LOG_ERR("register 0x%x write failed (%d)", reg, ret);
	}

	return ret;
}

static int ads92x4r_reset(const struct device *dev)
{
	const struct ads92x4r_config *config = dev->config;
	int ret;

	/*
	 * A PD/RST low pulse of 50 ns to 500 ns resets the device. A pulse of
	 * 1 us or more powers it down, which resets the registers too, and
	 * conversions are accurate again after the wake-up time.
	 */
	ret = gpio_pin_set_dt(&config->reset_gpio, 1);
	if (ret != 0) {
		return ret;
	}

	return gpio_pin_set_dt(&config->reset_gpio, 0);
}

static int ads92x4r_wait_init(const struct device *dev)
{
	const struct ads92x4r_config *config = dev->config;
	k_timepoint_t timeout;
	int ret;

	if (config->ready_gpio.port == NULL) {
		k_sleep(K_USEC(ADS92X4R_INIT_WAIT_US));
		return 0;
	}

	k_sleep(K_USEC(ADS92X4R_INIT_TIME_US));

	timeout = sys_timepoint_calc(K_USEC(ADS92X4R_INIT_TIMEOUT_US));
	while (true) {
		ret = gpio_pin_get_dt(&config->ready_gpio);
		if (ret <= 0) {
			return ret;
		}

		if (sys_timepoint_expired(timeout)) {
			LOG_ERR("READY still high after reset");
			return -ETIMEDOUT;
		}

		k_sleep(K_USEC(ADS92X4R_INIT_POLL_US));
	}
}

static int ads92x4r_configure(const struct device *dev)
{
	const struct ads92x4r_config *config = dev->config;
	/*
	 * Without reset-gpios, the registers keep the values written before
	 * the host restarted: write every one the driver depends on.
	 * PROTOCOL_CFG also sets the SPI mode of register writes, so it goes
	 * last.
	 */
	const uint8_t regs[][2] = {
		{ADS92X4R_REG_POWER_DOWN_CFG, 0U},
		{ADS92X4R_REG_BUS_WIDTH, 0U},
		{ADS92X4R_REG_CRT_CFG, 0U},
		{ADS92X4R_REG_OUTPUT_DATA_WORD_CFG, 0U},
		{ADS92X4R_REG_DATA_AVG_CFG, 0U},
		{ADS92X4R_REG_REFBY2_OFFSET,
		 config->refby2_offset ? ADS92X4R_EN_REFBY2_OFFSET : 0U},
		{ADS92X4R_REG_PROTOCOL_CFG, 0U},
	};
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = ads92x4r_reg_write(dev, regs[i][0], regs[i][1]);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int ads92x4r_wait_conversion(const struct device *dev)
{
	const struct ads92x4r_config *config = dev->config;

	if (config->ready_gpio.port == NULL) {
		k_busy_wait(ADS92X4R_CONV_TIME_US);
		return 0;
	}

	if (!WAIT_FOR(gpio_pin_get_dt(&config->ready_gpio) > 0, ADS92X4R_CONV_TIMEOUT_US, NULL)) {
		LOG_ERR("READY did not rise");
		return -EIO;
	}

	return 0;
}

static int ads92x4r_convert(const struct device *dev, int16_t *result)
{
	const struct ads92x4r_config *config = dev->config;
	struct ads92x4r_data *data = dev->data;
	uint16_t word;
	int ret;

	if (!sys_timepoint_expired(data->ready)) {
		k_sleep(sys_timepoint_timeout(data->ready));
	}

	/* CONVST idles high: a low pulse makes the rising edge */
	ret = gpio_pin_set_dt(&config->convst_gpio, 0);
	if (ret != 0) {
		return ret;
	}

	ret = gpio_pin_set_dt(&config->convst_gpio, 1);
	if (ret != 0) {
		return ret;
	}

	ret = ads92x4r_wait_conversion(dev);
	if (ret != 0) {
		return ret;
	}

	ret = ads92x4r_frame(dev, ADS92X4R_CMD(ADS92X4R_OP_NOP0, 0U, 0U), &word);
	if (ret != 0) {
		return ret;
	}

	/* Two's complement, left-aligned: the ADS9234R appends two zeros */
	*result = (int16_t)sign_extend(word >> (16U - config->resolution),
				       (uint8_t)(config->resolution - 1U));

	return 0;
}

static int ads92x4r_channel_setup(const struct device *dev,
				  const struct adc_channel_cfg *channel_cfg)
{
	ARG_UNUSED(dev);

	if (channel_cfg->channel_id != 0U) {
		LOG_ERR("unsupported channel id %u", channel_cfg->channel_id);
		return -EINVAL;
	}

	if (channel_cfg->gain != ADC_GAIN_1) {
		LOG_ERR("unsupported gain %d", channel_cfg->gain);
		return -EINVAL;
	}

	if (channel_cfg->reference != ADC_REF_INTERNAL) {
		LOG_ERR("unsupported reference %d", channel_cfg->reference);
		return -EINVAL;
	}

	if (channel_cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		LOG_ERR("unsupported acquisition time %u", channel_cfg->acquisition_time);
		return -EINVAL;
	}

	if (!channel_cfg->differential) {
		LOG_ERR("the inputs are differential");
		return -EINVAL;
	}

	return 0;
}

static int ads92x4r_validate_sequence(const struct device *dev, const struct adc_sequence *sequence)
{
	const struct ads92x4r_config *config = dev->config;
	size_t needed = sizeof(int16_t);

	if (sequence->channels != BIT(0)) {
		LOG_ERR("unsupported channels mask 0x%08x", sequence->channels);
		return -EINVAL;
	}

	if (sequence->resolution != config->resolution) {
		LOG_ERR("unsupported resolution %u", sequence->resolution);
		return -EINVAL;
	}

	if (sequence->oversampling != 0U) {
		LOG_ERR("oversampling is not supported");
		return -EINVAL;
	}

	if (sequence->options != NULL) {
		needed *= 1U + sequence->options->extra_samplings;
	}

	if (sequence->buffer_size < needed) {
		LOG_ERR("buffer size %zu is too small, %zu needed", sequence->buffer_size, needed);
		return -ENOMEM;
	}

	return 0;
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct ads92x4r_data *data = CONTAINER_OF(ctx, struct ads92x4r_data, ctx);

	data->repeat_buffer = data->buffer;
	k_sem_give(&data->acq_sem);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct ads92x4r_data *data = CONTAINER_OF(ctx, struct ads92x4r_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

static int ads92x4r_start_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct ads92x4r_data *data = dev->data;
	int ret;

	ret = ads92x4r_validate_sequence(dev, sequence);
	if (ret != 0) {
		return ret;
	}

	data->buffer = sequence->buffer;
	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int ads92x4r_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct ads92x4r_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = ads92x4r_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int ads92x4r_read_async(const struct device *dev, const struct adc_sequence *sequence,
			       struct k_poll_signal *async)
{
	struct ads92x4r_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = ads92x4r_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif /* CONFIG_ADC_ASYNC */

static void ads92x4r_acquisition_thread(void *p1, void *p2, void *p3)
{
	struct ads92x4r_data *data = p1;
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&data->acq_sem, K_FOREVER);

		ret = ads92x4r_convert(data->dev, data->buffer);
		if (ret != 0) {
			LOG_ERR("conversion failed (%d)", ret);
			adc_context_complete(&data->ctx, ret);
			continue;
		}

		data->buffer++;
		adc_context_on_sampling_done(&data->ctx, data->dev);
	}
}

static int ads92x4r_init(const struct device *dev)
{
	const struct ads92x4r_config *config = dev->config;
	struct ads92x4r_data *data = dev->data;
	k_tid_t tid;
	int ret;

	data->dev = dev;
	k_sem_init(&data->acq_sem, 0, 1);
	adc_context_init(&data->ctx);

	if (!spi_is_ready_dt(&config->spi)) {
		LOG_ERR("SPI bus %s not ready", config->spi.bus->name);
		return -ENODEV;
	}

	if (!gpio_is_ready_dt(&config->convst_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(config->convst_gpio.port);
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->convst_gpio, GPIO_OUTPUT_ACTIVE);
	if (ret != 0) {
		return ret;
	}

	if (config->ready_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->ready_gpio)) {
			LOG_ERR_DEVICE_NOT_READY(config->ready_gpio.port);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&config->ready_gpio, GPIO_INPUT);
		if (ret != 0) {
			return ret;
		}
	}

	if (config->reset_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->reset_gpio)) {
			LOG_ERR_DEVICE_NOT_READY(config->reset_gpio.port);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&config->reset_gpio, GPIO_OUTPUT_INACTIVE);
		if (ret != 0) {
			return ret;
		}

		ret = ads92x4r_reset(dev);
		if (ret != 0) {
			return ret;
		}
	}

	ret = ads92x4r_wait_init(dev);
	if (ret != 0) {
		return ret;
	}

	ret = ads92x4r_configure(dev);
	if (ret != 0) {
		return ret;
	}

	data->ready = sys_timepoint_calc(K_MSEC(ADS92X4R_WAKEUP_TIME_MS));

	tid = k_thread_create(&data->thread, data->stack, K_KERNEL_STACK_SIZEOF(data->stack),
			      ads92x4r_acquisition_thread, data, NULL, NULL,
			      CONFIG_ADC_ADS92X4R_ACQUISITION_THREAD_PRIO, 0, K_NO_WAIT);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		ret = k_thread_name_set(tid, dev->name);
		if (ret != 0) {
			return ret;
		}
	}

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(adc, ads92x4r_api) = {
	.channel_setup = ads92x4r_channel_setup,
	.read = ads92x4r_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = ads92x4r_read_async,
#endif
	.ref_internal = ADS92X4R_REF_INTERNAL_MV,
};

#define ADS92X4R_SPI_OP (SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB)

#define ADS92X4R_INIT(n, res)                                                                      \
	static const struct ads92x4r_config ads92x4r_config_##n = {                                \
		.spi = SPI_DT_SPEC_GET(n, ADS92X4R_SPI_OP),                                        \
		.convst_gpio = GPIO_DT_SPEC_GET(n, convst_gpios),                                  \
		.reset_gpio = GPIO_DT_SPEC_GET_OR(n, reset_gpios, {0}),                            \
		.ready_gpio = GPIO_DT_SPEC_GET_OR(n, ready_gpios, {0}),                            \
		.resolution = (res),                                                               \
		.refby2_offset = DT_PROP(n, ti_refby2_offset),                                     \
	};                                                                                         \
                                                                                                   \
	static struct ads92x4r_data ads92x4r_data_##n;                                             \
                                                                                                   \
	DEVICE_DT_DEFINE(n, ads92x4r_init, NULL, &ads92x4r_data_##n, &ads92x4r_config_##n,         \
			 POST_KERNEL, CONFIG_ADC_INIT_PRIORITY, &ads92x4r_api);

#define ADS9224R_INIT(n) ADS92X4R_INIT(n, 16)
#define ADS9234R_INIT(n) ADS92X4R_INIT(n, 14)

DT_FOREACH_STATUS_OKAY(ti_ads9224r, ADS9224R_INIT)
DT_FOREACH_STATUS_OKAY(ti_ads9234r, ADS9234R_INIT)
