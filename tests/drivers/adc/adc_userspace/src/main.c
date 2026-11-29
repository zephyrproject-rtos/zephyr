/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define SAMPLE_VALUE 0xA5A5U
#define CANARY       0x5A5AU
#define NUM_SAMPLES  8U

/* Written by the test driver in supervisor mode, read by the user thread. */
static ZTEST_BMEM uint32_t read_calls;
static ZTEST_BMEM uint16_t samples[NUM_SAMPLES];

static int test_adc_channel_setup(const struct device *dev, const struct adc_channel_cfg *cfg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cfg);

	return 0;
}

/*
 * Writes one 16-bit sample per selected channel and sampling without looking
 * at buffer_size, and one sample when no channel is selected, the way some
 * in-tree drivers behave.
 */
static int test_adc_read(const struct device *dev, const struct adc_sequence *sequence)
{
	uint16_t *buf = sequence->buffer;
	uint32_t count = MAX(POPCOUNT(sequence->channels), 1U);

	ARG_UNUSED(dev);

	if (sequence->options != NULL) {
		count *= 1U + sequence->options->extra_samplings;
	}

	read_calls++;

	for (uint32_t i = 0U; i < count; i++) {
		buf[i] = SAMPLE_VALUE;
	}

	return 0;
}

static DEVICE_API(adc, test_adc_api) = {
	.channel_setup = test_adc_channel_setup,
	.read = test_adc_read,
};

DEVICE_DEFINE(test_adc, "test_adc", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &test_adc_api);

static const struct device *test_dev = DEVICE_GET(test_adc);

static void reset_state(void)
{
	read_calls = 0U;
	for (size_t i = 0U; i < ARRAY_SIZE(samples); i++) {
		samples[i] = CANARY;
	}
}

static void check_untouched(void)
{
	zassert_equal(read_calls, 0U, "driver was called");
	for (size_t i = 0U; i < ARRAY_SIZE(samples); i++) {
		zassert_equal(samples[i], CANARY, "sample %zu overwritten", i);
	}
}

ZTEST_USER(adc_userspace, test_zero_size_buffer)
{
	struct adc_sequence sequence = {
		.channels = BIT(0),
		.buffer = samples,
		.buffer_size = 0U,
		.resolution = 12U,
	};

	reset_state();
	zassert_equal(adc_read(test_dev, &sequence), -ENOMEM);
	check_untouched();
}

ZTEST_USER(adc_userspace, test_undersized_buffer)
{
	struct adc_sequence sequence = {
		.channels = BIT(0) | BIT(1) | BIT(2),
		.buffer = samples,
		.buffer_size = 2U * sizeof(uint16_t),
		.resolution = 12U,
	};

	reset_state();
	zassert_equal(adc_read(test_dev, &sequence), -ENOMEM);
	check_untouched();
}

ZTEST_USER(adc_userspace, test_undersized_buffer_extra_samplings)
{
	const struct adc_sequence_options options = {
		.extra_samplings = 3U,
	};
	struct adc_sequence sequence = {
		.options = &options,
		.channels = BIT(0) | BIT(1),
		.buffer = samples,
		.buffer_size = 7U * sizeof(uint16_t),
		.resolution = 12U,
	};

	reset_state();
	zassert_equal(adc_read(test_dev, &sequence), -ENOMEM);
	check_untouched();
}

ZTEST_USER(adc_userspace, test_no_channels)
{
	struct adc_sequence sequence = {
		.channels = 0U,
		.buffer = samples,
		.buffer_size = 0U,
		.resolution = 12U,
	};

	reset_state();
	zassert_equal(adc_read(test_dev, &sequence), -EINVAL);
	check_untouched();
}

ZTEST_USER(adc_userspace, test_valid_buffer)
{
	const struct adc_sequence_options options = {
		.extra_samplings = 3U,
	};
	struct adc_sequence sequence = {
		.options = &options,
		.channels = BIT(0) | BIT(5),
		.buffer = samples,
		.buffer_size = sizeof(samples),
		.resolution = 12U,
	};

	reset_state();
	zassert_equal(adc_read(test_dev, &sequence), 0);
	zassert_equal(read_calls, 1U);
	for (size_t i = 0U; i < ARRAY_SIZE(samples); i++) {
		zassert_equal(samples[i], SAMPLE_VALUE, "sample %zu not written", i);
	}
}

static void *adc_userspace_setup(void)
{
	k_object_access_grant(test_dev, k_current_get());

	return NULL;
}

ZTEST_SUITE(adc_userspace, NULL, adc_userspace_setup, NULL, NULL, NULL);
