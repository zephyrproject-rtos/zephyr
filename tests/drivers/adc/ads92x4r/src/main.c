/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests of the ADS92x4R driver with simulated chips on the emulated SPI bus. */

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/ztest.h>

#include "ads92x4r_emul.h"

#define ADS9224R_NODE DT_NODELABEL(ads9224r)
#define ADS9234R_NODE DT_NODELABEL(ads9234r)

#define REG_PROTOCOL_CFG  0x2U
#define REG_REFBY2_OFFSET 0x7U

static const struct adc_dt_spec adc_9224r = ADC_DT_SPEC_GET_BY_IDX(DT_PATH(zephyr_user), 0);
static const struct adc_dt_spec adc_9234r = ADC_DT_SPEC_GET_BY_IDX(DT_PATH(zephyr_user), 1);
static const struct emul *const emul_9224r = EMUL_DT_GET(ADS9224R_NODE);
static const struct emul *const emul_9234r = EMUL_DT_GET(ADS9234R_NODE);
static const struct gpio_dt_spec reset_9224r = GPIO_DT_SPEC_GET(ADS9224R_NODE, reset_gpios);
static const struct gpio_dt_spec ready_9224r = GPIO_DT_SPEC_GET(ADS9224R_NODE, ready_gpios);

static void *setup(void)
{
	zassert_true(adc_is_ready_dt(&adc_9224r));
	zassert_true(adc_is_ready_dt(&adc_9234r));
	zassert_ok(adc_channel_setup_dt(&adc_9224r));
	zassert_ok(adc_channel_setup_dt(&adc_9234r));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* READY rises at the end of every conversion */
	zassert_ok(gpio_emul_input_set_dt(&ready_9224r, 1));
}

ZTEST_SUITE(ads92x4r, NULL, setup, before, NULL, NULL);

static int read_once(const struct adc_dt_spec *spec, int16_t *sample)
{
	struct adc_sequence sequence = {
		.buffer = sample,
		.buffer_size = sizeof(*sample),
	};

	zassert_ok(adc_sequence_init_dt(spec, &sequence));

	return adc_read_dt(spec, &sequence);
}

/* The driver leaves the registers in their reset state but for REFby2, PROTOCOL_CFG last */
ZTEST(ads92x4r, test_init_registers)
{
	const struct ads92x4r_emul_data *data = emul_9224r->data;

	zassert_equal(gpio_emul_output_get_dt(&reset_9224r), 1, "PD/RST left low");
	zassert_equal(data->writes, 7U);
	zassert_equal(data->written[data->writes - 1U], REG_PROTOCOL_CFG << 8);
	zassert_equal(data->reg[REG_REFBY2_OFFSET], 1U);
	zassert_equal(data->bad_frames, 0U);

	data = emul_9234r->data;
	zassert_equal(data->writes, 7U);
	zassert_equal(data->reg[REG_REFBY2_OFFSET], 0U);
	zassert_equal(data->bad_frames, 0U);
}

ZTEST(ads92x4r, test_read_16_bits)
{
	const uint16_t words[] = {0x0000U, 0x1234U, 0x7FFFU, 0x8000U, 0xFFFFU};
	const int16_t expected[] = {0, 0x1234, 32767, -32768, -1};
	struct ads92x4r_emul_data *data = emul_9224r->data;
	size_t reads = data->reads;
	int16_t sample;

	for (size_t i = 0; i < ARRAY_SIZE(words); i++) {
		data->word = words[i];
		zassert_ok(read_once(&adc_9224r, &sample));
		zassert_equal(sample, expected[i], "word 0x%04x read as %d", words[i], sample);
	}

	zassert_equal(data->reads, reads + ARRAY_SIZE(words));
	zassert_equal(data->bad_frames, 0U);
}

/* The ADS9234R's 14-bit result is left-aligned in the output data word */
ZTEST(ads92x4r, test_read_14_bits)
{
	const uint16_t words[] = {0x0004U, 0x7FFCU, 0x8000U, 0xFFFCU};
	const int16_t expected[] = {1, 8191, -8192, -1};
	struct ads92x4r_emul_data *data = emul_9234r->data;
	int16_t sample;

	for (size_t i = 0; i < ARRAY_SIZE(words); i++) {
		data->word = words[i];
		zassert_ok(read_once(&adc_9234r, &sample));
		zassert_equal(sample, expected[i], "word 0x%04x read as %d", words[i], sample);
	}

	zassert_equal(data->bad_frames, 0U);
}

ZTEST(ads92x4r, test_millivolts)
{
	struct ads92x4r_emul_data *data = emul_9224r->data;
	int16_t sample;
	int32_t mv;

	/* A quarter of the full scale: 2048 mV of +/-4096 mV */
	data->word = 0x4000U;
	zassert_ok(read_once(&adc_9224r, &sample));
	mv = sample;
	zassert_ok(adc_raw_to_millivolts_dt(&adc_9224r, &mv));
	zassert_equal(mv, 2048);
}

ZTEST(ads92x4r, test_repeated_samplings)
{
	struct ads92x4r_emul_data *data = emul_9224r->data;
	const struct adc_sequence_options options = {
		.interval_us = 1000U,
		.extra_samplings = 3U,
	};
	int16_t samples[4] = {0};
	struct adc_sequence sequence = {
		.options = &options,
		.buffer = samples,
		.buffer_size = sizeof(samples),
	};
	size_t reads = data->reads;

	data->word = 0xFFF0U;
	zassert_ok(adc_sequence_init_dt(&adc_9224r, &sequence));
	zassert_ok(adc_read_dt(&adc_9224r, &sequence));

	for (size_t i = 0; i < ARRAY_SIZE(samples); i++) {
		zassert_equal(samples[i], -16);
	}
	zassert_equal(data->reads, reads + ARRAY_SIZE(samples));
}

ZTEST(ads92x4r, test_ready_timeout)
{
	struct ads92x4r_emul_data *data = emul_9224r->data;
	size_t reads = data->reads;
	int16_t sample;

	zassert_ok(gpio_emul_input_set_dt(&ready_9224r, 0));
	zassert_equal(read_once(&adc_9224r, &sample), -EIO);
	zassert_equal(data->reads, reads, "result read before READY rose");
}

ZTEST(ads92x4r, test_unsupported)
{
	struct adc_channel_cfg cfg = adc_9224r.channel_cfg;
	int16_t samples[2];
	struct adc_sequence sequence = {
		.channels = BIT(1),
		.buffer = samples,
		.buffer_size = sizeof(samples),
		.resolution = 16U,
	};

	/* ADC_B outputs on SDO-0B only */
	cfg.channel_id = 1U;
	zassert_equal(adc_channel_setup(adc_9224r.dev, &cfg), -EINVAL);

	cfg = adc_9224r.channel_cfg;
	cfg.differential = 0U;
	zassert_equal(adc_channel_setup(adc_9224r.dev, &cfg), -EINVAL);

	cfg = adc_9224r.channel_cfg;
	cfg.gain = ADC_GAIN_2;
	zassert_equal(adc_channel_setup(adc_9224r.dev, &cfg), -EINVAL);

	zassert_equal(adc_read(adc_9224r.dev, &sequence), -EINVAL);

	sequence.channels = BIT(0);
	sequence.resolution = 14U;
	zassert_equal(adc_read(adc_9224r.dev, &sequence), -EINVAL);

	sequence.resolution = 16U;
	sequence.buffer_size = 1U;
	zassert_equal(adc_read(adc_9224r.dev, &sequence), -ENOMEM);
}
