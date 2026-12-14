/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/ads1220_emul.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/dt-bindings/adc/ads1x20-adc.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define PLAIN_NODE     DT_NODELABEL(adc_plain)
#define ROBUST_NODE    DT_NODELABEL(adc_robust)
#define NODE_IDAC_NODE DT_NODELABEL(adc_node_idac)

static const struct device *const plain = DEVICE_DT_GET(PLAIN_NODE);
static const struct device *const robust = DEVICE_DT_GET(ROBUST_NODE);
static const struct device *const node_idac = DEVICE_DT_GET(NODE_IDAC_NODE);
static const struct emul *const plain_emul = EMUL_DT_GET(PLAIN_NODE);
static const struct emul *const robust_emul = EMUL_DT_GET(ROBUST_NODE);
static const struct emul *const node_idac_emul = EMUL_DT_GET(NODE_IDAC_NODE);
static const struct adc_dt_spec rtd = ADC_DT_SPEC_GET_BY_IDX(DT_PATH(zephyr_user), 0);

/* Channel ids set up by the tests on adc_robust, 0 is the RTD channel of the devicetree */
#define ROBUST_CH_REF   1
#define ROBUST_CH_TURBO 2

#define INT24_MIN (-8388608)

static int read_plain(uint8_t channel, int32_t *result)
{
	struct adc_sequence seq = {
		.channels = BIT(channel),
		.buffer = result,
		.buffer_size = sizeof(*result),
		.resolution = 24,
	};

	return adc_read(plain, &seq);
}

static int read_robust(uint8_t channel, int16_t *result)
{
	struct adc_sequence seq = {
		.channels = BIT(channel),
		.buffer = result,
		.buffer_size = sizeof(*result),
		.resolution = 16,
	};

	return adc_read(robust, &seq);
}

static struct adc_channel_cfg single_ended(uint8_t id, uint8_t input, enum adc_reference ref)
{
	struct adc_channel_cfg cfg = {
		.gain = ADC_GAIN_1,
		.reference = ref,
		.acquisition_time = ADC_ACQ_TIME_DEFAULT,
		.channel_id = id,
		.input_positive = input,
	};

	return cfg;
}

static void *ads1220_setup(void)
{
	zassert_true(device_is_ready(plain));
	zassert_true(device_is_ready(robust));
	zassert_true(device_is_ready(node_idac));
	zassert_ok(adc_channel_setup_dt(&rtd));

	return NULL;
}

static void ads1220_before(void *fixture)
{
	ARG_UNUSED(fixture);

	ads1220_emul_corrupt_read(robust_emul, 0, 0);
	ads1220_emul_corrupt_readback(robust_emul, 0);
	ads1220_emul_corrupt_readback(plain_emul, 0);
	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_REFP0, 2000000);
	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_REFN0, 0);
}

ZTEST_SUITE(ads1220, NULL, ads1220_setup, ads1220_before, NULL, NULL);

/* Single ended input with the internal reference, registers with the defaults of the node */
ZTEST(ads1220, test_single_ended)
{
	struct adc_channel_cfg cfg = single_ended(0, ADS1X20_AIN2, ADC_REF_INTERNAL);
	int32_t result;

	zassert_ok(adc_channel_setup(plain, &cfg));

	ads1220_emul_set_input(plain_emul, ADS1220_EMUL_AIN2, 1024000);
	zassert_ok(read_plain(0, &result));
	zassert_equal(result, 4194304);

	zassert_equal(ads1220_emul_get_reg(plain_emul, 0), 0xA0);
	zassert_equal(ads1220_emul_get_reg(plain_emul, 1), 0x00);
	zassert_equal(ads1220_emul_get_reg(plain_emul, 2), 0x00);
	zassert_equal(ads1220_emul_get_reg(plain_emul, 3), 0x00);

	ads1220_emul_set_input(plain_emul, ADS1220_EMUL_AIN2, -3000000);
	zassert_ok(read_plain(0, &result));
	zassert_equal(result, INT24_MIN, "result is sign extended");
}

/* Channel 0 of the devicetree is set up during the init, the IDACs come from the node */
ZTEST(ads1220, test_node_idac)
{
	int32_t result;
	struct adc_sequence seq = {
		.channels = BIT(0),
		.buffer = &result,
		.buffer_size = sizeof(result),
		.resolution = 24,
	};

	ads1220_emul_set_input(node_idac_emul, ADS1220_EMUL_AIN1, 512000);
	zassert_ok(adc_read(node_idac, &seq));
	zassert_equal(result, 2097152);

	/* AIN1, 330 SPS turbo, 100 uA to REFP0 and AIN3 */
	zassert_equal(ads1220_emul_get_reg(node_idac_emul, 0), 0x90);
	zassert_equal(ads1220_emul_get_reg(node_idac_emul, 1), 0x90);
	zassert_equal(ads1220_emul_get_reg(node_idac_emul, 2), 0x03);
	zassert_equal(ads1220_emul_get_reg(node_idac_emul, 3), 0xB0);
}

/* Ratiometric RTD channel of the devicetree: gain 8, REFP0, IDACs, 50/60 Hz filter */
ZTEST(ads1220, test_rtd_channel)
{
	int16_t result;
	int32_t mv;

	/* 0.5 mA through 100 ohm, both IDACs through 2 kohm */
	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_AIN0, 75000);
	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_AIN1, 25000);
	zassert_ok(read_robust(0, &result));
	zassert_equal(result, 6553);

	zassert_equal(ads1220_emul_get_reg(robust_emul, 0), 0x06);
	zassert_equal(ads1220_emul_get_reg(robust_emul, 1), 0x04);
	zassert_equal(ads1220_emul_get_reg(robust_emul, 2), 0x55);
	zassert_equal(ads1220_emul_get_reg(robust_emul, 3), 0x70);

	/* Differential: 15 bit magnitude */
	mv = result;
	zassert_ok(adc_raw_to_millivolts(2000, ADC_GAIN_8, 15, &mv));
	zassert_equal(mv, 49);

	zassert_true(k_uptime_get() >= 500, "first access waits for power-up-time-ms");
}

/* Reference monitor bypasses the gain, (REFP0 - REFN0) / 4 against the internal reference */
ZTEST(ads1220, test_ref_monitor)
{
	struct adc_channel_cfg cfg =
		single_ended(ROBUST_CH_REF, ADS1X20_REF_MONITOR, ADC_REF_EXTERNAL0);
	int16_t result;

	cfg.current_source_pin_set = 1;
	cfg.current_source_pin[0] = ADS1X20_IDAC_AIN2;
	cfg.current_source_pin[1] = ADS1X20_IDAC_AIN3;
	zassert_ok(adc_channel_setup(robust, &cfg));

	zassert_ok(read_robust(ROBUST_CH_REF, &result));
	zassert_equal(result, 8000, "0.5 V of 2.048 V");
	zassert_equal(ads1220_emul_get_reg(robust_emul, 0), 0xC1, "monitor, gain 1, PGA bypass");
	zassert_equal(ads1220_emul_get_reg(robust_emul, 2), 0x55);
}

/* Own data rate of a channel: 45 SPS turbo has no 50/60 Hz filter */
ZTEST(ads1220, test_acquisition_time)
{
	struct adc_channel_cfg cfg = single_ended(ROBUST_CH_TURBO, ADS1X20_AIN2, ADC_REF_INTERNAL);
	int16_t result;

	cfg.differential = 1;
	cfg.input_negative = ADS1X20_AIN3;
	cfg.acquisition_time = ADS1X20_ACQ_TIME(ADS1X20_DR_45, ADS1X20_MODE_TURBO);
	zassert_ok(adc_channel_setup(robust, &cfg));

	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_AIN2, 2500000);
	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_AIN3, 2000000);
	zassert_ok(read_robust(ROBUST_CH_TURBO, &result));
	zassert_equal(result, 8000);

	/* Differential input AIN2 - AIN3, PGA bypassed, 90 SPS continuous, no IDACs */
	zassert_equal(ads1220_emul_get_reg(robust_emul, 0), 0x51);
	zassert_equal(ads1220_emul_get_reg(robust_emul, 1), 0x34);
	zassert_equal(ads1220_emul_get_reg(robust_emul, 2), 0x00);
	zassert_equal(ads1220_emul_get_reg(robust_emul, 3), 0x00);
}

/* A sequence of two channels switches the configuration between them */
ZTEST(ads1220, test_sequence)
{
	struct adc_channel_cfg cfg =
		single_ended(ROBUST_CH_REF, ADS1X20_REF_MONITOR, ADC_REF_EXTERNAL0);
	int16_t result[2];
	struct adc_sequence seq = {
		.channels = BIT(0) | BIT(ROBUST_CH_REF),
		.buffer = result,
		.buffer_size = sizeof(result),
		.resolution = 16,
	};

	zassert_ok(adc_channel_setup(robust, &cfg));

	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_AIN0, 75000);
	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_AIN1, 25000);
	zassert_ok(adc_read(robust, &seq));
	zassert_equal(result[0], 6553);
	zassert_equal(result[1], 8000);

	seq.buffer_size = sizeof(result[0]);
	zassert_equal(adc_read(robust, &seq), -ENOMEM);
}

/* Repeated samplings with an interval, asynchronous */
ZTEST(ads1220, test_read_async)
{
	struct adc_channel_cfg cfg = single_ended(1, ADS1X20_AIN3, ADC_REF_VDD_1);
	struct k_poll_signal async_sig = K_POLL_SIGNAL_INITIALIZER(async_sig);
	struct k_poll_event event =
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY, &async_sig);
	int32_t result[3] = {0};
	struct adc_sequence_options options = {
		.interval_us = 100000,
		.extra_samplings = ARRAY_SIZE(result) - 1,
	};
	struct adc_sequence seq = {
		.options = &options,
		.channels = BIT(1),
		.buffer = result,
		.buffer_size = sizeof(result),
		.resolution = 24,
	};
	unsigned int signaled;
	int ret;

	cfg.acquisition_time = ADS1X20_ACQ_TIME(ADS1X20_DR_1000, ADS1X20_MODE_TURBO);
	zassert_ok(adc_channel_setup(plain, &cfg));

	ads1220_emul_set_input(plain_emul, ADS1220_EMUL_AIN3, 825000);
	zassert_ok(adc_read_async(plain, &seq, &async_sig));
	zassert_ok(k_poll(&event, 1, K_SECONDS(1)));

	k_poll_signal_check(&async_sig, &signaled, &ret);
	zassert_true(signaled != 0);
	zassert_ok(ret);

	for (size_t i = 0; i < ARRAY_SIZE(result); i++) {
		zassert_equal(result[i], 2097152, "sampling %zu: %d", i, result[i]);
	}
}

/* Invalid channel configurations and sequences */
ZTEST(ads1220, test_invalid)
{
	struct adc_channel_cfg cfg = single_ended(3, ADS1X20_AIN0, ADC_REF_INTERNAL);
	int32_t result;
	struct adc_sequence seq = {
		.channels = BIT(0),
		.buffer = &result,
		.buffer_size = sizeof(result),
		.resolution = 24,
	};

	cfg.differential = 1;
	cfg.input_negative = ADS1X20_AIN0;
	zassert_equal(adc_channel_setup(plain, &cfg), -EINVAL, "pair 0 - 0");
	cfg.input_positive = ADS1X20_AIN2;
	zassert_equal(adc_channel_setup(plain, &cfg), -EINVAL, "pair 2 - 0");

	cfg = single_ended(3, ADS1X20_INPUTS_SHORTED + 1, ADC_REF_INTERNAL);
	zassert_equal(adc_channel_setup(plain, &cfg), -EINVAL, "input");

	cfg = single_ended(3, ADS1X20_AIN0, ADC_REF_INTERNAL);
	cfg.gain = ADC_GAIN_3;
	zassert_equal(adc_channel_setup(plain, &cfg), -EINVAL, "gain");

	cfg = single_ended(3, ADS1X20_AIN0, ADC_REF_INTERNAL);
	cfg.acquisition_time = ADC_ACQ_TIME(ADC_ACQ_TIME_MICROSECONDS, 100);
	zassert_equal(adc_channel_setup(plain, &cfg), -EINVAL, "acquisition time unit");
	cfg.acquisition_time = ADS1X20_ACQ_TIME(7, ADS1X20_MODE_NORMAL);
	zassert_equal(adc_channel_setup(plain, &cfg), -EINVAL, "data rate");

	cfg = single_ended(3, ADS1X20_AIN0, ADC_REF_INTERNAL);
	cfg.current_source_pin_set = 1;
	cfg.current_source_pin[0] = ADS1X20_IDAC_REFN0 + 1;
	zassert_equal(adc_channel_setup(plain, &cfg), -EINVAL, "IDAC routing");

	cfg = single_ended(8, ADS1X20_AIN0, ADC_REF_INTERNAL);
	zassert_equal(adc_channel_setup(plain, &cfg), -EINVAL, "channel id");

	zassert_equal(read_plain(5, &result), -EINVAL, "channel not set up");

	seq.resolution = 16;
	zassert_equal(adc_read(plain, &seq), -EINVAL, "resolution");
}

/* Majority read: one corrupted result is outvoted, three different ones are read again */
ZTEST(ads1220, test_majority_read)
{
	int16_t result;
	uint32_t resets;

	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_AIN0, 75000);
	ads1220_emul_set_input(robust_emul, ADS1220_EMUL_AIN1, 25000);

	ads1220_emul_corrupt_read(robust_emul, 1, 1);
	zassert_ok(read_robust(0, &result));
	zassert_equal(result, 6553);

	ads1220_emul_corrupt_read(robust_emul, CONFIG_ADC_ADS1220_ATTEMPTS - 1, 2);
	zassert_ok(read_robust(0, &result));
	zassert_equal(result, 6553);

	ads1220_emul_corrupt_read(robust_emul, CONFIG_ADC_ADS1220_ATTEMPTS, 2);
	zassert_equal(read_robust(0, &result), -EIO);

	/* The next read resets and configures the device again */
	resets = ads1220_emul_get_resets(robust_emul);
	zassert_ok(read_robust(0, &result));
	zassert_equal(result, 6553);
	zassert_equal(ads1220_emul_get_resets(robust_emul), resets + 1);
	zassert_equal(ads1220_emul_get_reg(robust_emul, 2), 0x55);
}

/* Configuration read back: retried until it matches */
ZTEST(ads1220, test_readback)
{
	struct adc_channel_cfg cfg4 = single_ended(4, ADS1X20_AIN1, ADC_REF_VDD_1);
	struct adc_channel_cfg cfg5 = single_ended(5, ADS1X20_AIN3, ADC_REF_VDD_1);
	int32_t result;

	zassert_ok(adc_channel_setup(plain, &cfg4));
	zassert_ok(adc_channel_setup(plain, &cfg5));

	ads1220_emul_set_input(plain_emul, ADS1220_EMUL_AIN1, 1650000);
	ads1220_emul_corrupt_readback(plain_emul, CONFIG_ADC_ADS1220_ATTEMPTS - 1);
	zassert_ok(read_plain(4, &result));
	zassert_equal(result, 4194304);

	ads1220_emul_corrupt_readback(plain_emul, CONFIG_ADC_ADS1220_ATTEMPTS);
	zassert_equal(read_plain(5, &result), -EIO);

	zassert_ok(read_plain(4, &result));
	zassert_equal(result, 4194304);
	zassert_equal(ads1220_emul_get_reg(plain_emul, 2), 0xC0, "AVDD reference");
}
