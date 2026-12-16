/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/ads7028_emul.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define TEST_NUM_CHANNELS 8

#define TEST_ADC(node) {DEVICE_DT_GET(node), EMUL_DT_GET(node)}

struct test_adc {
	const struct device *dev;
	const struct emul *target;
};

static const struct test_adc test_adcs[] = {
	TEST_ADC(DT_NODELABEL(adc_plain)),
	TEST_ADC(DT_NODELABEL(adc_crc)),
	TEST_ADC(DT_NODELABEL(adc_status)),
};

/* Reference voltage of channel 7 in the overlay, the other channels use 3300 mV */
static uint32_t test_vref_uv(uint8_t channel)
{
	if (channel == 7) {
		return 2500000U;
	}

	return 3300000U;
}

/**
 * @brief Expected code of a voltage.
 *
 * @param channel Channel, selects the reference voltage.
 * @param uv      Input voltage in uV.
 * @param bits    Resolution of the code.
 */
static uint16_t test_code(uint8_t channel, uint32_t uv, uint8_t bits)
{
	uint64_t code = ((uint64_t)uv << bits) / test_vref_uv(channel);

	return (uint16_t)MIN(code, BIT(bits) - 1U);
}

static void test_set_voltage(const struct test_adc *adc, uint8_t channel, uint32_t uv)
{
	zassert_ok(ads7028_emul_set_range(adc->target, channel, uv, uv));
}

static void *ads7028_setup(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(test_adcs); i++) {
		zassert_true(device_is_ready(test_adcs[i].dev), "%s not ready",
			     test_adcs[i].dev->name);

		for (uint8_t ch = 0; ch < TEST_NUM_CHANNELS; ch++) {
			struct adc_channel_cfg cfg = {
				.gain = ADC_GAIN_1,
				.reference = ADC_REF_VDD_1,
				.acquisition_time = ADC_ACQ_TIME_DEFAULT,
				.channel_id = ch,
			};

			zassert_ok(adc_channel_setup(test_adcs[i].dev, &cfg));
		}
	}

	return NULL;
}

static void ads7028_before(void *fixture)
{
	ARG_UNUSED(fixture);

	for (size_t i = 0; i < ARRAY_SIZE(test_adcs); i++) {
		for (uint8_t ch = 0; ch < TEST_NUM_CHANNELS; ch++) {
			test_set_voltage(&test_adcs[i], ch, 0);
		}
	}
}

ZTEST(ads7028, test_channel_setup_invalid)
{
	const struct device *dev = test_adcs[0].dev;
	struct adc_channel_cfg cfg = {
		.gain = ADC_GAIN_1,
		.reference = ADC_REF_VDD_1,
		.acquisition_time = ADC_ACQ_TIME_DEFAULT,
		.channel_id = 0,
	};

	cfg.channel_id = TEST_NUM_CHANNELS;
	zassert_equal(adc_channel_setup(dev, &cfg), -EINVAL);
	cfg.channel_id = 0;

	cfg.gain = ADC_GAIN_2;
	zassert_equal(adc_channel_setup(dev, &cfg), -ENOTSUP);
	cfg.gain = ADC_GAIN_1;

	cfg.reference = ADC_REF_INTERNAL;
	zassert_equal(adc_channel_setup(dev, &cfg), -ENOTSUP);
	cfg.reference = ADC_REF_VDD_1;

	cfg.acquisition_time = ADC_ACQ_TIME(ADC_ACQ_TIME_MICROSECONDS, 10);
	zassert_equal(adc_channel_setup(dev, &cfg), -ENOTSUP);
	cfg.acquisition_time = ADC_ACQ_TIME_DEFAULT;

	cfg.differential = 1;
	zassert_equal(adc_channel_setup(dev, &cfg), -ENOTSUP);
}

ZTEST(ads7028, test_read_invalid)
{
	const struct device *dev = test_adcs[0].dev;
	uint16_t buf[2];
	struct adc_sequence seq = {
		.channels = BIT(0),
		.buffer = buf,
		.buffer_size = sizeof(buf),
		.resolution = 12,
	};

	seq.channels = BIT(TEST_NUM_CHANNELS);
	zassert_equal(adc_read(dev, &seq), -ENOTSUP);
	seq.channels = BIT(0);

	seq.resolution = 16;
	zassert_equal(adc_read(dev, &seq), -ENOTSUP, "16 bit need averaging");
	seq.resolution = 12;

	seq.oversampling = 8;
	zassert_equal(adc_read(dev, &seq), -ENOTSUP);
	seq.oversampling = 0;

	seq.channels = BIT(0) | BIT(1) | BIT(2);
	zassert_equal(adc_read(dev, &seq), -ENOMEM);
}

ZTEST(ads7028, test_read_single)
{
	for (size_t i = 0; i < ARRAY_SIZE(test_adcs); i++) {
		const struct test_adc *adc = &test_adcs[i];

		for (uint8_t ch = 0; ch < TEST_NUM_CHANNELS; ch++) {
			uint32_t uv = 100000U + (ch * 300000U);
			uint16_t value = 0;
			struct adc_sequence seq = {
				.channels = BIT(ch),
				.buffer = &value,
				.buffer_size = sizeof(value),
				.resolution = 12,
			};

			test_set_voltage(adc, ch, uv);
			zassert_ok(adc_read(adc->dev, &seq), "%s channel %u", adc->dev->name, ch);
			zassert_equal(value, test_code(ch, uv, 12), "%s channel %u: %u",
				      adc->dev->name, ch, value);
		}
	}
}

ZTEST(ads7028, test_read_multiple)
{
	const uint8_t channels[] = {0, 3, 4, 7};

	for (size_t i = 0; i < ARRAY_SIZE(test_adcs); i++) {
		const struct test_adc *adc = &test_adcs[i];
		uint16_t values[ARRAY_SIZE(channels)] = {0};
		struct adc_sequence seq = {
			.buffer = values,
			.buffer_size = sizeof(values),
			.resolution = 12,
		};

		for (size_t j = 0; j < ARRAY_SIZE(channels); j++) {
			test_set_voltage(adc, channels[j], 200000U * (j + 1));
			seq.channels |= BIT(channels[j]);
		}

		zassert_ok(adc_read(adc->dev, &seq), "%s", adc->dev->name);

		for (size_t j = 0; j < ARRAY_SIZE(channels); j++) {
			zassert_equal(values[j], test_code(channels[j], 200000U * (j + 1), 12),
				      "%s channel %u: %u", adc->dev->name, channels[j], values[j]);
		}
	}
}

ZTEST(ads7028, test_full_scale)
{
	const struct test_adc *adc = &test_adcs[0];
	uint16_t value = 0;
	struct adc_sequence seq = {
		.channels = BIT(7),
		.buffer = &value,
		.buffer_size = sizeof(value),
		.resolution = 12,
	};

	test_set_voltage(adc, 7, 3300000U);
	zassert_ok(adc_read(adc->dev, &seq));
	zassert_equal(value, 4095, "clipped to full scale, got %u", value);
}

ZTEST(ads7028, test_oversampling)
{
	for (size_t i = 0; i < ARRAY_SIZE(test_adcs); i++) {
		const struct test_adc *adc = &test_adcs[i];
		uint16_t values[2] = {0};
		struct adc_sequence seq = {
			.channels = BIT(1) | BIT(5),
			.buffer = values,
			.buffer_size = sizeof(values),
			.oversampling = 3,
		};

		test_set_voltage(adc, 1, 1234567U);
		test_set_voltage(adc, 5, 2345678U);

		seq.resolution = 16;
		zassert_ok(adc_read(adc->dev, &seq), "%s", adc->dev->name);
		zassert_equal(values[0], test_code(1, 1234567U, 16), "%s: %u", adc->dev->name,
			      values[0]);
		zassert_equal(values[1], test_code(5, 2345678U, 16), "%s: %u", adc->dev->name,
			      values[1]);

		seq.resolution = 12;
		zassert_ok(adc_read(adc->dev, &seq), "%s", adc->dev->name);
		zassert_equal(values[0], test_code(1, 1234567U, 16) >> 4, "%s: %u", adc->dev->name,
			      values[0]);
		zassert_equal(values[1], test_code(5, 2345678U, 16) >> 4, "%s: %u", adc->dev->name,
			      values[1]);
	}
}

ZTEST(ads7028, test_random_range)
{
	const struct test_adc *adc = &test_adcs[1];
	uint16_t lo = test_code(2, 1000000U, 12);
	uint16_t hi = test_code(2, 2000000U, 12);
	uint16_t values[16];
	struct adc_sequence_options options = {
		.extra_samplings = ARRAY_SIZE(values) - 1,
	};
	struct adc_sequence seq = {
		.options = &options,
		.channels = BIT(2),
		.buffer = values,
		.buffer_size = sizeof(values),
		.resolution = 12,
	};
	bool differs = false;

	zassert_ok(ads7028_emul_set_range(adc->target, 2, 1000000U, 2000000U));
	zassert_ok(adc_read(adc->dev, &seq));

	for (size_t i = 0; i < ARRAY_SIZE(values); i++) {
		zassert_between_inclusive(values[i], lo, hi, "sample %zu: %u", i, values[i]);

		if (values[i] != values[0]) {
			differs = true;
		}
	}

	zassert_true(differs, "the samples are random");
}

ZTEST(ads7028, test_calibrate)
{
	for (size_t i = 0; i < ARRAY_SIZE(test_adcs); i++) {
		const struct test_adc *adc = &test_adcs[i];
		uint16_t value = 0;
		struct adc_sequence seq = {
			.channels = BIT(6),
			.buffer = &value,
			.buffer_size = sizeof(value),
			.resolution = 12,
			.calibrate = true,
		};

		test_set_voltage(adc, 6, 1500000U);
		zassert_ok(adc_read(adc->dev, &seq), "%s", adc->dev->name);
		zassert_equal(value, test_code(6, 1500000U, 12), "%s: %u", adc->dev->name, value);
	}
}

ZTEST(ads7028, test_read_async)
{
	const struct test_adc *adc = &test_adcs[2];
	struct k_poll_signal async_sig = K_POLL_SIGNAL_INITIALIZER(async_sig);
	struct k_poll_event event =
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY, &async_sig);
	uint16_t values[4] = {0};
	struct adc_sequence_options options = {
		.interval_us = 1000,
		.extra_samplings = 1,
	};
	struct adc_sequence seq = {
		.options = &options,
		.channels = BIT(0) | BIT(7),
		.buffer = values,
		.buffer_size = sizeof(values),
		.resolution = 12,
	};
	unsigned int signaled;
	int result;

	test_set_voltage(adc, 0, 500000U);
	test_set_voltage(adc, 7, 2000000U);

	zassert_ok(adc_read_async(adc->dev, &seq, &async_sig));
	zassert_ok(k_poll(&event, 1, K_MSEC(100)));

	k_poll_signal_check(&async_sig, &signaled, &result);
	zassert_true(signaled != 0);
	zassert_ok(result);

	for (size_t i = 0; i < ARRAY_SIZE(values); i += 2) {
		zassert_equal(values[i], test_code(0, 500000U, 12), "sample %zu: %u", i, values[i]);
		zassert_equal(values[i + 1], test_code(7, 2000000U, 12), "sample %zu: %u", i + 1,
			      values[i + 1]);
	}
}

ZTEST_SUITE(ads7028, NULL, ads7028_setup, ads7028_before, NULL, NULL);
