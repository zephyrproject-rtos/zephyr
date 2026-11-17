/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ADC driver for the Analog Devices AD7091R 12-bit SAR ADC.
 *
 * Conversions are started on the falling edge of CONVST and the result is
 * read without the BUSY indicator as a 16-bit SPI frame: DB11 to DB0 followed
 * by four don't care bits.
 *
 * The device is operated in power-down mode: CONVST is held low past the end
 * of each conversion, as normal mode needs CONVST back high before the end of
 * the conversion, which a GPIO cannot guarantee. The result is read in
 * power-down mode and the rising edge of CONVST powers the device up again.
 * The next conversion waits for the power-up time of the selected reference.
 */

#define DT_DRV_COMPAT adi_ad7091r

#include <errno.h>

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

LOG_MODULE_REGISTER(ad7091r, CONFIG_ADC_LOG_LEVEL);

#define AD7091R_RESOLUTION       12U
#define AD7091R_REF_INTERNAL_MV  2500U
#define AD7091R_FRAME_SIZE       2U
#define AD7091R_DATA_SHIFT       4U
/* A read ended by the eighth SCLK cycle requests a software reset */
#define AD7091R_RESET_FRAME_SIZE 1U
/* Conversion time is 650 ns maximum */
#define AD7091R_CONV_TIME_US     1U
/* Power-up time from power-down mode with an external reference */
#define AD7091R_POWER_UP_US      100U
/* Power-up time with the internal reference and a 2.2 uF capacitor, typical */
#define AD7091R_REF_CHARGE_US    50000U

struct ad7091r_config {
	struct spi_dt_spec bus;
	struct gpio_dt_spec convst_gpio;
};

struct ad7091r_data {
	const struct device *dev;
	/* Earliest start of the next conversion */
	k_timepoint_t ready;
	/* Power-up time from power-down mode for the selected reference */
	uint32_t power_up_us;
	struct adc_context ctx;
	struct k_sem acq_sem;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	struct k_thread thread;

	K_KERNEL_STACK_MEMBER(stack, CONFIG_ADC_AD7091R_ACQUISITION_THREAD_STACK_SIZE);
};

static void ad7091r_set_ready(struct ad7091r_data *data, uint32_t delay_us)
{
	/* One more tick, as the current tick has partly elapsed */
	data->ready = sys_timepoint_calc(K_TICKS(k_us_to_ticks_ceil32(delay_us) + 1));
}

static int ad7091r_start_conversion(const struct device *dev)
{
	const struct ad7091r_config *config = dev->config;
	struct ad7091r_data *data = dev->data;
	int ret;

	if (!sys_timepoint_expired(data->ready)) {
		k_sleep(sys_timepoint_timeout(data->ready));
	}

	/* The falling edge starts the conversion */
	ret = gpio_pin_set_dt(&config->convst_gpio, 1);
	if (ret != 0) {
		return ret;
	}

	/* CONVST low at the end of the conversion selects power-down mode */
	k_busy_wait(AD7091R_CONV_TIME_US);

	return 0;
}

static int ad7091r_end_conversion(const struct device *dev)
{
	const struct ad7091r_config *config = dev->config;
	struct ad7091r_data *data = dev->data;
	int ret;

	/* The rising edge powers the device up */
	ret = gpio_pin_set_dt(&config->convst_gpio, 0);
	if (ret != 0) {
		return ret;
	}

	ad7091r_set_ready(data, data->power_up_us);

	return 0;
}

static int ad7091r_read_frame(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct ad7091r_config *config = dev->config;
	struct spi_buf rx_buf = {.buf = buf, .len = len};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1U};

	return spi_read_dt(&config->bus, &rx_set);
}

static int ad7091r_conversion(const struct device *dev, uint8_t *buf, size_t len)
{
	int ret;
	int end_ret;

	ret = ad7091r_start_conversion(dev);
	if (ret != 0) {
		return ret;
	}

	if (len > 0U) {
		ret = ad7091r_read_frame(dev, buf, len);
	}

	end_ret = ad7091r_end_conversion(dev);

	return (ret != 0) ? ret : end_ret;
}

static int ad7091r_channel_setup(const struct device *dev,
				 const struct adc_channel_cfg *channel_cfg)
{
	struct ad7091r_data *data = dev->data;

	if (channel_cfg->channel_id != 0U) {
		LOG_ERR("unsupported channel id %u", channel_cfg->channel_id);
		return -EINVAL;
	}

	if (channel_cfg->gain != ADC_GAIN_1) {
		LOG_ERR("unsupported gain %d", channel_cfg->gain);
		return -EINVAL;
	}

	if ((channel_cfg->reference != ADC_REF_INTERNAL) &&
	    (channel_cfg->reference != ADC_REF_EXTERNAL0)) {
		LOG_ERR("unsupported reference %d", channel_cfg->reference);
		return -EINVAL;
	}

	if (channel_cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		LOG_ERR("unsupported acquisition time %u", channel_cfg->acquisition_time);
		return -EINVAL;
	}

	if (channel_cfg->differential) {
		LOG_ERR("differential input is not supported");
		return -EINVAL;
	}

	if (channel_cfg->reference == ADC_REF_INTERNAL) {
		data->power_up_us = AD7091R_REF_CHARGE_US;
	} else {
		data->power_up_us = AD7091R_POWER_UP_US;
	}

	return 0;
}

static int ad7091r_convert(const struct device *dev, uint16_t *result)
{
	uint8_t rx[AD7091R_FRAME_SIZE];
	int ret;

	ret = ad7091r_conversion(dev, rx, sizeof(rx));
	if (ret != 0) {
		return ret;
	}

	*result = sys_get_be16(rx) >> AD7091R_DATA_SHIFT;

	LOG_DBG("result 0x%03x", *result);

	return 0;
}

static int ad7091r_validate_sequence(const struct adc_sequence *sequence)
{
	size_t needed = sizeof(uint16_t);

	if (sequence->channels != BIT(0)) {
		LOG_ERR("unsupported channels mask 0x%08x", sequence->channels);
		return -EINVAL;
	}

	if (sequence->resolution != AD7091R_RESOLUTION) {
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
	struct ad7091r_data *data = CONTAINER_OF(ctx, struct ad7091r_data, ctx);

	data->repeat_buffer = data->buffer;
	k_sem_give(&data->acq_sem);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct ad7091r_data *data = CONTAINER_OF(ctx, struct ad7091r_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

static int ad7091r_start_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct ad7091r_data *data = dev->data;
	int ret;

	ret = ad7091r_validate_sequence(sequence);
	if (ret != 0) {
		return ret;
	}

	data->buffer = sequence->buffer;
	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int ad7091r_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct ad7091r_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = ad7091r_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int ad7091r_read_async(const struct device *dev, const struct adc_sequence *sequence,
			      struct k_poll_signal *async)
{
	struct ad7091r_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = ad7091r_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif /* CONFIG_ADC_ASYNC */

static void ad7091r_acquisition_thread(void *p1, void *p2, void *p3)
{
	struct ad7091r_data *data = p1;
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&data->acq_sem, K_FOREVER);

		ret = ad7091r_convert(data->dev, data->buffer);
		if (ret != 0) {
			LOG_ERR("conversion failed (%d)", ret);
			adc_context_complete(&data->ctx, ret);
			continue;
		}

		data->buffer++;
		adc_context_on_sampling_done(&data->ctx, data->dev);
	}
}

static int ad7091r_reset(const struct device *dev)
{
	uint8_t rx[AD7091R_RESET_FRAME_SIZE];
	int ret;

	ret = ad7091r_conversion(dev, rx, sizeof(rx));
	if (ret != 0) {
		return ret;
	}

	/* The software reset is executed at the end of the next conversion */
	return ad7091r_conversion(dev, NULL, 0U);
}

static int ad7091r_init(const struct device *dev)
{
	const struct ad7091r_config *config = dev->config;
	struct ad7091r_data *data = dev->data;
	k_tid_t tid;
	int ret;

	data->dev = dev;
	/* The internal reference is used until a channel selects another one */
	data->power_up_us = AD7091R_REF_CHARGE_US;
	k_sem_init(&data->acq_sem, 0, 1);
	adc_context_init(&data->ctx);

	if (!spi_is_ready_dt(&config->bus)) {
		LOG_ERR("SPI bus %s not ready", config->bus.bus->name);
		return -ENODEV;
	}

	if (!gpio_is_ready_dt(&config->convst_gpio)) {
		LOG_ERR("CONVST GPIO not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->convst_gpio, GPIO_OUTPUT_INACTIVE);
	if (ret != 0) {
		return ret;
	}

	ad7091r_set_ready(data, AD7091R_POWER_UP_US);

	ret = ad7091r_reset(dev);
	if (ret != 0) {
		LOG_ERR("software reset failed (%d)", ret);
		return ret;
	}

	tid = k_thread_create(&data->thread, data->stack, K_KERNEL_STACK_SIZEOF(data->stack),
			      ad7091r_acquisition_thread, data, NULL, NULL,
			      CONFIG_ADC_AD7091R_ACQUISITION_THREAD_PRIO, 0, K_NO_WAIT);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		ret = k_thread_name_set(tid, dev->name);
		if (ret != 0) {
			return ret;
		}
	}

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(adc, ad7091r_api) = {
	.channel_setup = ad7091r_channel_setup,
	.read = ad7091r_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = ad7091r_read_async,
#endif
	.ref_internal = AD7091R_REF_INTERNAL_MV,
};

#define AD7091R_INIT(inst)                                                                         \
	static const struct ad7091r_config ad7091r_config_##inst = {                               \
		.bus = SPI_DT_SPEC_INST_GET(inst, SPI_WORD_SET(8) | SPI_TRANSFER_MSB),             \
		.convst_gpio = GPIO_DT_SPEC_INST_GET(inst, convst_gpios),                          \
	};                                                                                         \
                                                                                                   \
	static struct ad7091r_data ad7091r_data_##inst;                                            \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, ad7091r_init, NULL, &ad7091r_data_##inst,                      \
			      &ad7091r_config_##inst, POST_KERNEL, CONFIG_ADC_INIT_PRIORITY,       \
			      &ad7091r_api);

DT_INST_FOREACH_STATUS_OKAY(AD7091R_INIT)
