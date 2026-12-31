/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/mfd/m5pm1.h>
#include <zephyr/fff.h>
#include <zephyr/ztest.h>

DEFINE_FFF_GLOBALS;

FAKE_VALUE_FUNC(int, mfd_m5pm1_read_reg, const struct device *, uint8_t, uint8_t *);
FAKE_VALUE_FUNC(int, mfd_m5pm1_write_reg, const struct device *, uint8_t, uint8_t);
FAKE_VALUE_FUNC(int, mfd_m5pm1_burst_read, const struct device *, uint8_t, uint8_t *, size_t);
FAKE_VALUE_FUNC(int, mfd_m5pm1_pin_request, const struct device *, const struct device *, uint8_t,
		enum m5pm1_pin_func);

/* There is no M5PM1 node here. The test defines the device itself, on a fake MFD. */
#include "../../../../../drivers/adc/adc_m5pm1.c"

DEVICE_DEFINE(mfd_test, "m5pm1-mfd-test", NULL, NULL, NULL, NULL, POST_KERNEL, 0, NULL);

static const struct adc_m5pm1_config config = {
	.mfd = DEVICE_GET(mfd_test),
};
static struct adc_m5pm1_data data;

DEVICE_DEFINE(adc_test, "m5pm1-adc-test", adc_m5pm1_init, NULL, &data, &config, POST_KERNEL, 1,
	      &adc_m5pm1_api);

static const struct device *const adc = DEVICE_GET(adc_test);

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	RESET_FAKE(mfd_m5pm1_read_reg);
	RESET_FAKE(mfd_m5pm1_write_reg);
	RESET_FAKE(mfd_m5pm1_burst_read);
	RESET_FAKE(mfd_m5pm1_pin_request);
	FFF_RESET_HISTORY();

	zassert_true(device_is_ready(adc));
}

ZTEST(adc_m5pm1, test_differential_channels_rejected)
{
	struct adc_channel_cfg cfg = {
		.gain = ADC_GAIN_1,
		.reference = ADC_REF_INTERNAL,
		.acquisition_time = ADC_ACQ_TIME_DEFAULT,
		.differential = true,
	};

	for (uint8_t channel = 0; channel <= 6; channel++) {
		cfg.channel_id = channel;
		zassert_equal(adc_channel_setup(adc, &cfg), -ENOTSUP, "channel %u", channel);
	}

	zassert_equal(mfd_m5pm1_pin_request_fake.call_count, 0);
	zassert_equal(mfd_m5pm1_read_reg_fake.call_count, 0);
	zassert_equal(mfd_m5pm1_write_reg_fake.call_count, 0);
	zassert_equal(mfd_m5pm1_burst_read_fake.call_count, 0);
}

ZTEST(adc_m5pm1, test_single_ended_channels_accepted)
{
	struct adc_channel_cfg cfg = {
		.gain = ADC_GAIN_1,
		.reference = ADC_REF_INTERNAL,
		.acquisition_time = ADC_ACQ_TIME_DEFAULT,
	};

	for (uint8_t channel = 0; channel <= 6; channel++) {
		RESET_FAKE(mfd_m5pm1_pin_request);
		cfg.channel_id = channel;
		zassert_ok(adc_channel_setup(adc, &cfg), "channel %u", channel);
		if (channel == 4 || channel == 5) {
			zassert_equal(mfd_m5pm1_pin_request_fake.call_count, 1);
			zassert_equal(mfd_m5pm1_pin_request_fake.arg0_val, DEVICE_GET(mfd_test));
			zassert_equal(mfd_m5pm1_pin_request_fake.arg1_val, adc);
			zassert_equal(mfd_m5pm1_pin_request_fake.arg2_val, channel - 3);
			zassert_equal(mfd_m5pm1_pin_request_fake.arg3_val, M5PM1_PIN_FUNC_ADC);
		} else {
			zassert_equal(mfd_m5pm1_pin_request_fake.call_count, 0);
		}
	}
}

ZTEST_SUITE(adc_m5pm1, NULL, NULL, before, NULL, NULL);
