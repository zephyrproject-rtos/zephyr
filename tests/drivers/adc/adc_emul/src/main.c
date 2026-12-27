/*
 * Copyright 2021 Google LLC
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/adc_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define ADC_DEVICE_NODE		DT_INST(0, zephyr_adc_emul)
#define ADC_REF_INTERNAL_MV	DT_PROP(DT_INST(0, zephyr_adc_emul), ref_internal_mv)
#define ADC_REF_EXTERNAL1_MV	DT_PROP(DT_INST(0, zephyr_adc_emul), ref_external1_mv)
#define ADC_RESOLUTION		14
#define ADC_ACQUISITION_TIME	ADC_ACQ_TIME_DEFAULT
#define ADC_1ST_CHANNEL_ID	0
#define ADC_2ND_CHANNEL_ID	1

#define INVALID_ADC_VALUE	SHRT_MIN
/* Raw to millivolt conversion doesn't handle rounding */
#define MV_OUTPUT_EPS		2
#define SEQUENCE_STEP		100

#define BUFFER_SIZE  6
static ZTEST_BMEM int16_t m_sample_buffer[BUFFER_SIZE];

/**
 * @brief Get ADC emulated device
 *
 * @return pointer to ADC device
 */
const struct device *get_adc_device(void)
{
	const struct device *const adc_dev = DEVICE_DT_GET(ADC_DEVICE_NODE);

	zassert_true(device_is_ready(adc_dev), "ADC device is not ready");

	return adc_dev;
}

/**
 * @brief Setup channel with specific reference and gain
 *
 * @param adc_dev Pointer to ADC device
 * @param ref ADC reference voltage source
 * @param gain Gain applied to ADC @p channel
 * @param channel ADC channel which is being setup
 *
 * @return none
 */
static void channel_setup(const struct device *adc_dev, enum adc_reference ref,
			  enum adc_gain gain, int channel)
{
	int ret;
	struct adc_channel_cfg channel_cfg = {
		.gain             = gain,
		.reference        = ref,
		.acquisition_time = ADC_ACQUISITION_TIME,
		.channel_id       = channel,
	};

	ret = adc_channel_setup(adc_dev, &channel_cfg);
	zassert_ok(ret, "Setting up of the %d channel failed with code %d",
		   channel, ret);
}

/**
 * @brief Check if samples for specific channel are correct. It can check
 *        samples with arithmetic sequence with common difference.
 *
 * @param expected_count Number of samples that are expected to be set
 * @param start_mv_value Voltage in mV that was set on input at the beginning
 *                       of sampling
 * @param step Common difference in arithmetic sequence which describes how
 *             samples were generated
 * @param num_channels Number of channels that were sampled
 * @param channel_id ADC channel from which samples are checked
 * @param ref_mv Reference voltage in mV
 * @param gain Gain applied to ADC @p channel_id
 *
 * @return none
 */
static void check_samples(int expected_count, int32_t start_mv_value, int step,
			  int num_channels, int channel_id, int32_t ref_mv,
			  enum adc_gain gain)
{
	int32_t output, expected;
	int i, ret;

	for (i = channel_id; i < expected_count; i += num_channels) {
		expected = start_mv_value + i / num_channels * step;
		output = m_sample_buffer[i];
		ret = adc_raw_to_millivolts(ref_mv, gain, ADC_RESOLUTION,
					    &output);
		zassert_ok(ret, "adc_raw_to_millivolts() failed with code %d",
			   ret);
		zassert_within(expected, output, MV_OUTPUT_EPS,
			       "%u != %u [%u] should has set value",
			       expected, output, i);
	}

}

/**
 * @brief Check if any values in buffer were set after expected samples.
 *
 * @param expected_count Number of samples that are expected to be set
 *
 * @return none
 */
static void check_empty_samples(int expected_count)
{
	int i;

	for (i = expected_count; i < BUFFER_SIZE; i++) {
		zassert_equal(INVALID_ADC_VALUE, m_sample_buffer[i],
			      "[%u] should be empty", i);
	}
}

/**
 * @brief Run adc_read for given channels and collect specified number of
 *        samples.
 *
 * @param adc_dev Pointer to ADC device
 * @param channel_mask Mask of channels that will be sampled
 * @param samples Number of requested samples for each channel
 *
 * @return none
 */
static void start_adc_read(const struct device *adc_dev, uint32_t channel_mask,
			   int samples)
{
	int ret;
	const struct adc_sequence_options *options_ptr;

	const struct adc_sequence_options options = {
		.extra_samplings = samples - 1,
	};

	if (samples > 1) {
		options_ptr = &options;
	} else {
		options_ptr = NULL;
	}

	const struct adc_sequence sequence = {
		.options     = options_ptr,
		.channels    = channel_mask,
		.buffer      = m_sample_buffer,
		.buffer_size = sizeof(m_sample_buffer),
		.resolution  = ADC_RESOLUTION,
	};

	ret = adc_read(adc_dev, &sequence);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
}

/** @brief Data for handle_seq function */
struct handle_seq_params {
	/** Current input value in mV */
	unsigned int value;
};

/**
 * @brief Simple custom function to set as value input function for emulated
 *        ADC channel. It returns arithmetic sequence with SEQUENCE_STEP
 *        as common difference, starting from param value.
 *
 * @param dev Pointer to ADC device
 * @param channel ADC channel for which input value is requested
 * @param data Pointer to function parameters. It has to be
 *             struct handle_seq_params type
 * @param result Pointer where input value should be stored
 *
 * @return 0 on success
 * @return -EINVAL when current input value equals 0
 */
static int handle_seq(const struct device *dev, unsigned int channel,
		      void *data, uint32_t *result)
{
	struct handle_seq_params *param = data;

	if (param->value == 0) {
		return -EINVAL;
	}

	*result = param->value;
	param->value += SEQUENCE_STEP;

	return 0;
}

/** @brief Test setting one channel with constant output. */
ZTEST_USER(adc_emul, test_adc_emul_single_value)
{
	const uint16_t input_mv = 1500;
	const int samples = 4;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples, input_mv, 0 /* step */, 1 /* channels */, 0 /* first channel data */,
		      ADC_REF_INTERNAL_MV, ADC_GAIN_1);

	check_empty_samples(samples);
}

/** @brief Test setting one channel with constant raw output. */
ZTEST_USER(adc_emul, test_adc_emul_single_raw_value_half_reference)
{
	const uint16_t input_raw_value = (1 << ADC_RESOLUTION) / 2;
	const uint16_t input_mv = ADC_REF_INTERNAL_MV / 2;
	const int samples = 4;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_const_raw_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input_raw_value);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples, input_mv, 0 /* step */, 1 /* channels */, 0 /* first channel data */,
		      ADC_REF_INTERNAL_MV, ADC_GAIN_1);

	check_empty_samples(samples);
}

/** @brief Test converting a raw output with the 15/32 gain. */
ZTEST_USER(adc_emul, test_adc_emul_single_raw_value_gain_15_32)
{
	const uint16_t input_raw_value = (1 << ADC_RESOLUTION) / 2;
	const uint16_t input_mv = ADC_REF_INTERNAL_MV * 32 / 15 / 2;
	const int samples = 4;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_15_32, ADC_1ST_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_const_raw_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input_raw_value);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples, input_mv, 0 /* step */, 1 /* channels */, 0 /* first channel data */,
		      ADC_REF_INTERNAL_MV, ADC_GAIN_15_32);

	check_empty_samples(samples);
}

/** @brief Test setting one channel with constant raw output. */
ZTEST_USER(adc_emul, test_adc_emul_single_raw_value_quarter_reference)
{
	const uint16_t input_raw_value = (1 << ADC_RESOLUTION) / 4;
	const uint16_t input_mv = ADC_REF_INTERNAL_MV / 4;
	const int samples = 4;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_const_raw_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input_raw_value);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples, input_mv, 0 /* step */, 1 /* channels */,
		      0 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1);

	check_empty_samples(samples);
}

/** @brief Test setting two channels with different constant output */
ZTEST_USER(adc_emul, test_adc_emul_single_value_2ch)
{
	const uint16_t input1_mv = 3000;
	const uint16_t input2_mv = 2000;
	const int samples = 3;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);
	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_2ND_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input1_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	ret = adc_emul_const_value_set(adc_dev, ADC_2ND_CHANNEL_ID, input2_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID) |
			BIT(ADC_2ND_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples * 2, input1_mv, 0 /* step */, 2 /* channels */,
		      0 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1);
	check_samples(samples * 2, input2_mv, 0 /* step */, 2 /* channels */,
		      1 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1);

	check_empty_samples(samples * 2);
}

/** @brief Test setting one channel with custom function. */
ZTEST_USER(adc_emul, test_adc_emul_custom_function)
{
	struct handle_seq_params channel1_param;
	const uint16_t input_mv = 1500;
	const int samples = 4;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);

	/* ADC emulator-specific setup */
	channel1_param.value = input_mv;

	ret = adc_emul_value_func_set(adc_dev, ADC_1ST_CHANNEL_ID,
				      handle_seq, &channel1_param);
	zassert_ok(ret, "adc_emul_value_func_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples, input_mv, SEQUENCE_STEP, 1 /* channels */,
		      0 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1);

	check_empty_samples(samples);
}

/** @brief Test setting one channel with custom function raw value. */
ZTEST_USER(adc_emul, test_adc_emul_custom_function_raw_value)
{
	struct handle_seq_params channel1_param;
	const uint16_t raw_value = 1000;
	const uint16_t input_mV = (raw_value * ADC_REF_INTERNAL_MV / BIT(ADC_RESOLUTION));
	const int samples = 4;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);

	/* ADC emulator-specific setup */
	channel1_param.value = raw_value;

	ret = adc_emul_raw_value_func_set(adc_dev, ADC_1ST_CHANNEL_ID, handle_seq, &channel1_param);
	zassert_ok(ret, "adc_emul_value_func_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples, input_mV,
		      (SEQUENCE_STEP * ADC_REF_INTERNAL_MV / BIT(ADC_RESOLUTION)), 1 /* channels */,
		      0 /* first channel data */, ADC_REF_INTERNAL_MV, ADC_GAIN_1);

	check_empty_samples(samples);
}

/**
 * @brief Test setting two channels with custom function and different
 *        params.
 */
ZTEST_USER(adc_emul, test_adc_emul_custom_function_2ch)
{
	struct handle_seq_params channel1_param;
	struct handle_seq_params channel2_param;
	const uint16_t input1_mv = 1500;
	const uint16_t input2_mv = 1000;
	const int samples = 3;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);
	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_2ND_CHANNEL_ID);

	/* ADC emulator-specific setup */
	channel1_param.value = input1_mv;
	channel2_param.value = input2_mv;

	ret = adc_emul_value_func_set(adc_dev, ADC_1ST_CHANNEL_ID,
				      handle_seq, &channel1_param);
	zassert_ok(ret, "adc_emul_value_func_set() failed with code %d", ret);

	ret = adc_emul_value_func_set(adc_dev, ADC_2ND_CHANNEL_ID,
				      handle_seq, &channel2_param);
	zassert_ok(ret, "adc_emul_value_func_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID) |
			BIT(ADC_2ND_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples * 2, input1_mv, SEQUENCE_STEP,
		      2 /* channels */, 0 /* first channel data */,
		      ADC_REF_INTERNAL_MV, ADC_GAIN_1);
	check_samples(samples * 2, input2_mv, SEQUENCE_STEP,
		      2 /* channels */, 1 /* first channel data */,
		      ADC_REF_INTERNAL_MV, ADC_GAIN_1);

	check_empty_samples(samples * 2);
}

/**
 * @brief Test setting two channels, one with custom function and
 *        one with constant value.
 */
ZTEST_USER(adc_emul, test_adc_emul_custom_function_and_value)
{
	struct handle_seq_params channel1_param;
	const uint16_t input1_mv = 1500;
	const uint16_t input2_mv = 1000;
	const int samples = 3;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);
	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_2ND_CHANNEL_ID);

	/* ADC emulator-specific setup */
	channel1_param.value = input1_mv;

	ret = adc_emul_value_func_set(adc_dev, ADC_1ST_CHANNEL_ID,
				      handle_seq, &channel1_param);
	zassert_ok(ret, "adc_emul_value_func_set() failed with code %d", ret);

	ret = adc_emul_const_value_set(adc_dev, ADC_2ND_CHANNEL_ID, input2_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID) |
			BIT(ADC_2ND_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples * 2, input1_mv, SEQUENCE_STEP,
		      2 /* channels */, 0 /* first channel data */,
		      ADC_REF_INTERNAL_MV, ADC_GAIN_1);
	check_samples(samples * 2, input2_mv, 0 /* step */, 2 /* channels */,
		      1 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1);

	check_empty_samples(samples * 2);
}

/**
 * @brief Custom input function that fails on its second call. Later calls
 *        sleep to let time pass, so the timer still running from the failed
 *        sequence can expire.
 *
 * @param dev Pointer to ADC device
 * @param channel ADC channel for which input value is requested
 * @param data Pointer to an uint8_t counting the calls
 * @param result Pointer where input value should be stored
 *
 * @return 0 on success
 * @return -EIO on the second call
 */
static int handle_fail_second(const struct device *dev, unsigned int channel,
			      void *data, uint32_t *result)
{
	uint8_t *calls = data;

	(*calls)++;

	if (*calls == 2U) {
		return -EIO;
	}

	if (*calls > 2U) {
		/* Timer interval in the test is 1 ms, so sleep a little longer */
		k_msleep(5);
	}

	*result = 1000U;
	return 0;
}

/**
 * @brief Test that a sequence with an interval that fails does not leave its
 *        timer running and make the next read return -EBUSY.
 */
ZTEST_USER(adc_emul, test_adc_emul_interval_error_stops_timer)
{
	int ret;
	uint8_t calls = 0U;

	const struct adc_sequence_options options = {
		.interval_us = 1000U,
		.extra_samplings = 2U,
	};

	struct adc_sequence sequence = {
		.options     = &options,
		.channels    = BIT(ADC_1ST_CHANNEL_ID),
		.buffer      = m_sample_buffer,
		.buffer_size = sizeof(m_sample_buffer),
		.resolution  = ADC_RESOLUTION,
	};

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_value_func_set(adc_dev, ADC_1ST_CHANNEL_ID,
				      handle_fail_second, &calls);
	zassert_ok(ret, "adc_emul_value_func_set() failed with code %d", ret);

	/* 2nd sampling should fail */
	ret = adc_read(adc_dev, &sequence);
	zassert_equal(ret, -EIO, "adc_read() returned %d instead of -EIO", ret);

	/* next sampling without interval should succeed */
	sequence.options = NULL;
	ret = adc_read(adc_dev, &sequence);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
}

/** @brief Test few different settings of gain argument. */
ZTEST_USER(adc_emul, test_adc_emul_gain)
{
	const uint16_t input_mv = 1000;
	uint32_t channel_mask;
	const int samples = 3;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1_6,
		      ADC_1ST_CHANNEL_ID);
	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_3,
		      ADC_2ND_CHANNEL_ID);

	/* ADC emulator-specific setup */
	channel_mask = BIT(ADC_1ST_CHANNEL_ID) | BIT(ADC_2ND_CHANNEL_ID);

	ret = adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	ret = adc_emul_const_value_set(adc_dev, ADC_2ND_CHANNEL_ID, input_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, channel_mask, samples);

	/* Check samples */
	check_samples(samples * 2, input_mv, 0 /* step */, 2 /* channels */,
		      0 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1_6);
	check_samples(samples * 2, input_mv, 0 /* step */, 2 /* channels */,
		      1 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_3);

	check_empty_samples(samples * 2);

	/* Change gain and re-run test */
	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1_4,
		      ADC_1ST_CHANNEL_ID);
	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_2_3,
		      ADC_2ND_CHANNEL_ID);

	/* Test sampling */
	start_adc_read(adc_dev, channel_mask, samples);

	/* Check samples */
	check_samples(samples * 2, input_mv, 0 /* step */, 2 /* channels */,
		      0 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1_4);
	check_samples(samples * 2, input_mv, 0 /* step */, 2 /* channels */,
		      1 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_2_3);

	check_empty_samples(samples * 2);
}

/**
 * @brief Test behaviour on input higher than reference. Return value should be
 *        cropped to reference value and cannot exceed resolution requested in
 *        adc_read().
 */
ZTEST_USER(adc_emul, test_adc_emul_input_higher_than_ref)
{
	const uint16_t input_mv = ADC_REF_INTERNAL_MV + 100;
	const int samples = 4;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), samples);

	/*
	 * Check samples - returned value should max out on reference value.
	 * Raw value shouldn't exceed resolution.
	 */
	check_samples(samples, ADC_REF_INTERNAL_MV, 0 /* step */,
		      1 /* channels */, 0 /* first channel data */,
		      ADC_REF_INTERNAL_MV, ADC_GAIN_1);

	check_empty_samples(samples);

	for (i = 0; i < samples; i++) {
		zassert_equal(BIT_MASK(ADC_RESOLUTION), m_sample_buffer[i],
			      "[%u] raw value isn't max value", i);
	}
}

/**
 * @brief Test different reference sources and if error is reported when
 *        unconfigured reference source is requested.
 */
ZTEST_USER(adc_emul, test_adc_emul_reference)
{
	const uint16_t input1_mv = 4000;
	const uint16_t input2_mv = 2000;
	const int samples = 3;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_EXTERNAL1, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);

	struct adc_channel_cfg channel_cfg = {
		.gain             = ADC_GAIN_1,
		/* Reference value not setup in DTS */
		.reference        = ADC_REF_EXTERNAL0,
		.acquisition_time = ADC_ACQUISITION_TIME,
		.channel_id       = ADC_2ND_CHANNEL_ID,
	};

	ret = adc_channel_setup(adc_dev, &channel_cfg);
	zassert_not_equal(ret, 0,
			  "Setting up of the %d channel shouldn't succeeded",
			  ADC_2ND_CHANNEL_ID);

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_2ND_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input1_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	ret = adc_emul_const_value_set(adc_dev, ADC_2ND_CHANNEL_ID, input2_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID) |
			BIT(ADC_2ND_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples * 2, input1_mv, 0 /* step */, 2 /* channels */,
		      0 /* first channel data */, ADC_REF_EXTERNAL1_MV,
		      ADC_GAIN_1);
	check_samples(samples * 2, input2_mv, 0 /* step */, 2 /* channels */,
		      1 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1);

	check_empty_samples(samples * 2);
}

/** @brief Test setting reference value. */
ZTEST_USER(adc_emul, test_adc_emul_ref_voltage_set)
{
	const uint16_t input1_mv = 4000;
	const uint16_t input2_mv = 2000;
	const uint16_t ref1_mv = 6000;
	const uint16_t ref2_mv = 9000;
	const int samples = 3;
	int ret, i;

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	/* Generic ADC setup */
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_EXTERNAL1, ADC_GAIN_1,
		      ADC_1ST_CHANNEL_ID);
	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1,
		      ADC_2ND_CHANNEL_ID);

	/* ADC emulator-specific setup */
	ret = adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input1_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	ret = adc_emul_const_value_set(adc_dev, ADC_2ND_CHANNEL_ID, input2_mv);
	zassert_ok(ret, "adc_emul_const_value_set() failed with code %d", ret);

	/* Change reference voltage */
	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_EXTERNAL1, ref1_mv);
	zassert_ok(ret, "adc_emul_ref_voltage_set() failed with code %d", ret);

	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_INTERNAL, ref2_mv);
	zassert_ok(ret, "adc_emul_ref_voltage_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID) |
			BIT(ADC_2ND_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples * 2, input1_mv, 0 /* step */, 2 /* channels */,
		      0 /* first channel data */, ref1_mv, ADC_GAIN_1);
	check_samples(samples * 2, input2_mv, 0 /* step */, 2 /* channels */,
		      1 /* first channel data */, ref2_mv, ADC_GAIN_1);

	check_empty_samples(samples * 2);

	/* Set previous reference voltage value */
	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_EXTERNAL1,
				       ADC_REF_EXTERNAL1_MV);
	zassert_ok(ret, "adc_emul_ref_voltage_set() failed with code %d", ret);

	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_INTERNAL,
				       ADC_REF_INTERNAL_MV);
	zassert_ok(ret, "adc_emul_ref_voltage_set() failed with code %d", ret);

	/* Test sampling */
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID) |
			BIT(ADC_2ND_CHANNEL_ID), samples);

	/* Check samples */
	check_samples(samples * 2, input1_mv, 0 /* step */, 2 /* channels */,
		      0 /* first channel data */, ADC_REF_EXTERNAL1_MV,
		      ADC_GAIN_1);
	check_samples(samples * 2, input2_mv, 0 /* step */, 2 /* channels */,
		      1 /* first channel data */, ADC_REF_INTERNAL_MV,
		      ADC_GAIN_1);

	check_empty_samples(samples * 2);
}

ZTEST_USER(adc_emul, test_adc_ref_internal_tracks_emul_ref_voltage_set)
{
	const struct device *adc_dev = DEVICE_DT_GET(ADC_DEVICE_NODE);
	uint16_t before = adc_ref_internal(adc_dev);
	int ret;

	zassert_true(before > 0, "expected non-zero DT internal ref");

	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_INTERNAL, 2500);
	zassert_ok(ret, "adc_emul_ref_voltage_set failed: %d", ret);
	zassert_equal(adc_ref_internal(adc_dev), 2500,
		      "adc_ref_internal did not observe emul set");

	zassert_ok(adc_emul_ref_voltage_set(adc_dev, ADC_REF_INTERNAL, before));
}

ZTEST_USER(adc_emul, test_adc_raw_to_millivolts_dt_tracks_emul_ref_internal)
{
	const struct device *adc_dev = DEVICE_DT_GET(ADC_DEVICE_NODE);
	const uint16_t runtime_ref_mv = 2500;
	const int32_t raw_value = BIT(ADC_RESOLUTION) / 2;
	const int32_t expected_mv = runtime_ref_mv / 2;
	int32_t output = raw_value;
	int ret;

	/* clang-format off */
	static const struct adc_dt_spec adc_internal_spec = {
		.dev = DEVICE_DT_GET(ADC_DEVICE_NODE),
		.channel_id = ADC_1ST_CHANNEL_ID,
		.channel_cfg_dt_node_exists = true,
		.channel_cfg = {
			.gain = ADC_GAIN_1,
			.reference = ADC_REF_INTERNAL,
			.acquisition_time = ADC_ACQUISITION_TIME,
			.channel_id = ADC_1ST_CHANNEL_ID,
		},
		.resolution = ADC_RESOLUTION,
	};
	/* clang-format on */

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);

	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_INTERNAL, runtime_ref_mv);
	zassert_ok(ret, "adc_emul_ref_voltage_set failed: %d", ret);

	ret = adc_raw_to_millivolts_dt(&adc_internal_spec, &output);
	zassert_ok(ret, "adc_raw_to_millivolts_dt() failed with code %d", ret);
	zassert_within(expected_mv, output, MV_OUTPUT_EPS,
		       "conversion did not track runtime internal ref");

	zassert_ok(adc_emul_ref_voltage_set(adc_dev, ADC_REF_INTERNAL,
					    ADC_REF_INTERNAL_MV));
}

ZTEST_USER(adc_emul, test_adc_ref_get_tracks_emul_refs)
{
	const struct device *adc_dev = DEVICE_DT_GET(ADC_DEVICE_NODE);
	uint16_t mv = 0;
	int ret;

	ret = adc_ref_get(adc_dev, ADC_REF_INTERNAL, &mv);
	zassert_ok(ret, "adc_ref_get(INTERNAL) failed: %d", ret);
	zassert_equal(mv, ADC_REF_INTERNAL_MV,
		      "unexpected default INTERNAL ref");

	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_VDD_1, 3000);
	zassert_ok(ret, "adc_emul_ref_voltage_set(VDD) failed: %d", ret);

	ret = adc_ref_get(adc_dev, ADC_REF_VDD_1, &mv);
	zassert_ok(ret, "adc_ref_get(VDD_1) failed: %d", ret);
	zassert_equal(mv, 3000, "unexpected VDD_1 ref");

	ret = adc_ref_get(adc_dev, ADC_REF_VDD_1_2, &mv);
	zassert_ok(ret, "adc_ref_get(VDD_1_2) failed: %d", ret);
	zassert_equal(mv, 1500, "unexpected VDD_1_2 scaled ref");

	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_EXTERNAL0, 1800);
	zassert_ok(ret, "adc_emul_ref_voltage_set(EXTERNAL0) failed: %d", ret);

	ret = adc_ref_get(adc_dev, ADC_REF_EXTERNAL0, &mv);
	zassert_ok(ret, "adc_ref_get(EXTERNAL0) failed: %d", ret);
	zassert_equal(mv, 1800, "unexpected EXTERNAL0 ref");

	ret = adc_ref_get(adc_dev, ADC_REF_INTERNAL, NULL);
	zassert_equal(ret, -EINVAL, "NULL vref_mv should be -EINVAL");

	zassert_ok(adc_emul_ref_voltage_set(adc_dev, ADC_REF_EXTERNAL0, 0));
	ret = adc_ref_get(adc_dev, ADC_REF_EXTERNAL0, &mv);
	zassert_equal(ret, -ENODATA,
		      "unset EXTERNAL0 should return -ENODATA, got %d", ret);

	zassert_ok(adc_emul_ref_voltage_set(adc_dev, ADC_REF_VDD_1, 0));
	zassert_ok(adc_emul_ref_voltage_set(adc_dev, ADC_REF_INTERNAL,
					    ADC_REF_INTERNAL_MV));
}

ZTEST_USER(adc_emul, test_adc_raw_to_millivolts_dt_tracks_emul_ref_vdd)
{
	const struct device *adc_dev = DEVICE_DT_GET(ADC_DEVICE_NODE);
	const uint16_t runtime_ref_mv = 2400;
	const int32_t raw_value = BIT(ADC_RESOLUTION) / 2;
	const int32_t expected_mv = runtime_ref_mv / 2;
	int32_t output = raw_value;
	int ret;

	/* clang-format off */
	static const struct adc_dt_spec adc_vdd_spec = {
		.dev = DEVICE_DT_GET(ADC_DEVICE_NODE),
		.channel_id = ADC_1ST_CHANNEL_ID,
		.channel_cfg_dt_node_exists = true,
		.channel_cfg = {
			.gain = ADC_GAIN_1,
			.reference = ADC_REF_VDD_1,
			.acquisition_time = ADC_ACQUISITION_TIME,
			.channel_id = ADC_1ST_CHANNEL_ID,
		},
		/* Intentionally stale DT value: runtime ref_get must win. */
		.vref_mv = 1000,
		.resolution = ADC_RESOLUTION,
	};
	/* clang-format on */

	ret = adc_emul_ref_voltage_set(adc_dev, ADC_REF_VDD_1, runtime_ref_mv);
	zassert_ok(ret, "adc_emul_ref_voltage_set failed: %d", ret);

	channel_setup(adc_dev, ADC_REF_VDD_1, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);

	ret = adc_raw_to_millivolts_dt(&adc_vdd_spec, &output);
	zassert_ok(ret, "adc_raw_to_millivolts_dt() failed with code %d", ret);
	zassert_within(expected_mv, output, MV_OUTPUT_EPS,
		       "conversion did not track runtime VDD ref");

	zassert_ok(adc_emul_ref_voltage_set(adc_dev, ADC_REF_VDD_1, 0));
}

#define WIDE_RESOLUTION    24
#define WIDE_BUFFER_SIZE   6
#define INVALID_WIDE_VALUE 0x5a5a5a5a

static ZTEST_BMEM int32_t m_wide_buffer[WIDE_BUFFER_SIZE];

/**
 * @brief Run adc_read with the 32-bit sample buffer
 *
 * @param adc_dev Pointer to ADC device
 * @param channel_mask Mask of channels that will be sampled
 * @param resolution Requested resolution
 * @param buffer_size Buffer size passed in the sequence
 * @param samples Number of requested samples for each channel
 *
 * @return Value returned by adc_read()
 */
static int wide_read(const struct device *adc_dev, uint32_t channel_mask, uint8_t resolution,
		     size_t buffer_size, int samples)
{
	const struct adc_sequence_options options = {
		.extra_samplings = samples - 1,
	};
	const struct adc_sequence sequence = {
		.options = samples > 1 ? &options : NULL,
		.channels = channel_mask,
		.buffer = m_wide_buffer,
		.buffer_size = buffer_size,
		.resolution = resolution,
	};

	for (int i = 0; i < WIDE_BUFFER_SIZE; i++) {
		m_wide_buffer[i] = INVALID_WIDE_VALUE;
	}

	return adc_read(adc_dev, &sequence);
}

/**
 * @brief Setup a differential channel with internal reference and gain 1
 *
 * @param adc_dev Pointer to ADC device
 * @param channel ADC channel which is being setup
 */
static void differential_channel_setup(const struct device *adc_dev, int channel)
{
	struct adc_channel_cfg channel_cfg = {
		.gain = ADC_GAIN_1,
		.reference = ADC_REF_INTERNAL,
		.acquisition_time = ADC_ACQUISITION_TIME,
		.channel_id = channel,
		.differential = 1,
	};

	zassert_ok(adc_channel_setup(adc_dev, &channel_cfg));
}

/** @brief Test mV inputs at 24 bit with different references and gains. */
ZTEST_USER(adc_emul, test_adc_emul_24bit_value)
{
	const struct device *adc_dev = get_adc_device();
	const uint32_t input1_mv = 1500;
	const uint32_t input2_mv = 4000;
	const int32_t expected1 =
		(uint64_t)input1_mv * BIT_MASK(WIDE_RESOLUTION) / ADC_REF_INTERNAL_MV;
	/* Gain 1/2 doubles the reference */
	const int32_t expected2 =
		(uint64_t)input2_mv * BIT_MASK(WIDE_RESOLUTION) / (2 * ADC_REF_EXTERNAL1_MV);
	const int samples = 2;
	int32_t output;
	int ret;

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);
	channel_setup(adc_dev, ADC_REF_EXTERNAL1, ADC_GAIN_1_2, ADC_2ND_CHANNEL_ID);
	zassert_ok(adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, input1_mv));
	zassert_ok(adc_emul_const_value_set(adc_dev, ADC_2ND_CHANNEL_ID, input2_mv));

	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID) | BIT(ADC_2ND_CHANNEL_ID), WIDE_RESOLUTION,
			sizeof(m_wide_buffer), samples);
	zassert_ok(ret, "adc_read() failed with code %d", ret);

	/* One 32-bit sample per channel and sampling */
	for (int i = 0; i < 2 * samples; i += 2) {
		zassert_equal(m_wide_buffer[i], expected1, "[%d] 0x%x", i, m_wide_buffer[i]);
		zassert_equal(m_wide_buffer[i + 1], expected2, "[%d] 0x%x", i + 1,
			      m_wide_buffer[i + 1]);

		output = m_wide_buffer[i];
		zassert_ok(adc_raw_to_millivolts(ADC_REF_INTERNAL_MV, ADC_GAIN_1, WIDE_RESOLUTION,
						 &output));
		zassert_within(input1_mv, output, MV_OUTPUT_EPS);

		output = m_wide_buffer[i + 1];
		zassert_ok(adc_raw_to_millivolts(ADC_REF_EXTERNAL1_MV, ADC_GAIN_1_2,
						 WIDE_RESOLUTION, &output));
		zassert_within(input2_mv, output, MV_OUTPUT_EPS);
	}

	for (int i = 2 * samples; i < WIDE_BUFFER_SIZE; i++) {
		zassert_equal(m_wide_buffer[i], INVALID_WIDE_VALUE, "[%d] should be empty", i);
	}
}

/** @brief Test raw inputs at 24 bit and clamping at full scale. */
ZTEST_USER(adc_emul, test_adc_emul_24bit_raw_value)
{
	const struct device *adc_dev = get_adc_device();
	int ret;

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);

	zassert_ok(adc_emul_const_raw_value_set(adc_dev, ADC_1ST_CHANNEL_ID, 0x123456));
	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), WIDE_RESOLUTION, sizeof(int32_t), 1);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
	zassert_equal(m_wide_buffer[0], 0x123456);
	zassert_equal(m_wide_buffer[1], INVALID_WIDE_VALUE);

	/* Raw input wider than the resolution */
	zassert_ok(adc_emul_const_raw_value_set(adc_dev, ADC_1ST_CHANNEL_ID, 0x1234567));
	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), WIDE_RESOLUTION, sizeof(int32_t), 1);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
	zassert_equal(m_wide_buffer[0], BIT_MASK(WIDE_RESOLUTION));

	/* mV input above the reference */
	zassert_ok(
		adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, ADC_REF_INTERNAL_MV + 100));
	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), WIDE_RESOLUTION, sizeof(int32_t), 1);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
	zassert_equal(m_wide_buffer[0], BIT_MASK(WIDE_RESOLUTION));
}

/**
 * @brief Test that differential samples above 16 bit are sign-extended, while
 *        single-ended samples and samples up to 16 bit stay raw codes.
 */
ZTEST_USER(adc_emul, test_adc_emul_24bit_differential)
{
	const struct device *adc_dev = get_adc_device();
	const struct {
		uint32_t raw;
		int32_t expected;
	} codes[] = {
		{0xffffff, -1},
		{0x800000, -8388608},
		{0x7fffff, 8388607},
		{0x000001, 1},
	};
	int ret;

	differential_channel_setup(adc_dev, ADC_1ST_CHANNEL_ID);
	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_2ND_CHANNEL_ID);

	for (size_t i = 0; i < ARRAY_SIZE(codes); i++) {
		zassert_ok(adc_emul_const_raw_value_set(adc_dev, ADC_1ST_CHANNEL_ID, codes[i].raw));
		zassert_ok(adc_emul_const_raw_value_set(adc_dev, ADC_2ND_CHANNEL_ID, codes[i].raw));

		ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID) | BIT(ADC_2ND_CHANNEL_ID),
				WIDE_RESOLUTION, 2 * sizeof(int32_t), 1);
		zassert_ok(ret, "adc_read() failed with code %d", ret);
		zassert_equal(m_wide_buffer[0], codes[i].expected, "differential 0x%x: %d",
			      codes[i].raw, m_wide_buffer[0]);
		zassert_equal(m_wide_buffer[1], (int32_t)codes[i].raw, "single-ended 0x%x: %d",
			      codes[i].raw, m_wide_buffer[1]);
	}

	/* Up to 16 bit, differential samples are not sign-extended */
	zassert_ok(adc_emul_const_raw_value_set(adc_dev, ADC_1ST_CHANNEL_ID,
						BIT_MASK(ADC_RESOLUTION)));
	start_adc_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), 1);
	zassert_equal(m_sample_buffer[0], BIT_MASK(ADC_RESOLUTION));

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);
}

/**
 * @brief Test that mV inputs of differential channels above 16 bit are scaled
 *        to the positive range of the signed samples.
 */
ZTEST_USER(adc_emul, test_adc_emul_24bit_differential_value)
{
	const struct device *adc_dev = get_adc_device();
	const int32_t positive_max = BIT_MASK(WIDE_RESOLUTION - 1);
	const uint32_t inputs_mv[] = {
		ADC_REF_INTERNAL_MV / 4,
		ADC_REF_INTERNAL_MV * 3 / 4,
		ADC_REF_INTERNAL_MV,
	};
	int32_t output;
	int ret;

	differential_channel_setup(adc_dev, ADC_1ST_CHANNEL_ID);

	for (size_t i = 0; i < ARRAY_SIZE(inputs_mv); i++) {
		zassert_ok(adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, inputs_mv[i]));
		ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), WIDE_RESOLUTION, sizeof(int32_t),
				1);
		zassert_ok(ret, "adc_read() failed with code %d", ret);
		zassert_equal(
			m_wide_buffer[0],
			(int32_t)((uint64_t)inputs_mv[i] * positive_max / ADC_REF_INTERNAL_MV),
			"%u mV: %d", inputs_mv[i], m_wide_buffer[0]);

		/* Differential samples are converted with one bit less */
		output = m_wide_buffer[0];
		zassert_ok(adc_raw_to_millivolts(ADC_REF_INTERNAL_MV, ADC_GAIN_1,
						 WIDE_RESOLUTION - 1, &output));
		zassert_within(output, inputs_mv[i], MV_OUTPUT_EPS, "%u mV: %d", inputs_mv[i],
			       output);
	}

	/* mV input above the reference saturates instead of turning negative */
	zassert_ok(
		adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, ADC_REF_INTERNAL_MV + 100));
	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), WIDE_RESOLUTION, sizeof(int32_t), 1);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
	zassert_equal(m_wide_buffer[0], positive_max);

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);
}

/** @brief Test that the buffer size check uses 32-bit samples above 16 bit. */
ZTEST_USER(adc_emul, test_adc_emul_wide_buffer_size)
{
	const struct device *adc_dev = get_adc_device();

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);
	zassert_ok(adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, 1000));

	zassert_ok(wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), 16, sizeof(uint16_t), 1));
	zassert_equal(wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), 17, sizeof(uint16_t), 1),
		      -ENOMEM);
	zassert_ok(wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), 17, sizeof(int32_t), 1));
	zassert_equal(
		wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), WIDE_RESOLUTION, sizeof(int32_t), 2),
		-ENOMEM);
	zassert_ok(wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), WIDE_RESOLUTION, 2 * sizeof(int32_t),
			     2));
}

/** @brief Test 32 bit, the highest resolution, and that 33 bit is rejected. */
ZTEST_USER(adc_emul, test_adc_emul_32bit)
{
	const struct device *adc_dev = get_adc_device();
	int ret;

	channel_setup(adc_dev, ADC_REF_INTERNAL, ADC_GAIN_1, ADC_1ST_CHANNEL_ID);

	zassert_ok(adc_emul_const_raw_value_set(adc_dev, ADC_1ST_CHANNEL_ID, UINT32_MAX));
	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), 32, sizeof(int32_t), 1);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
	zassert_equal((uint32_t)m_wide_buffer[0], UINT32_MAX);

	zassert_ok(adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, ADC_REF_INTERNAL_MV));
	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), 32, sizeof(int32_t), 1);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
	zassert_equal((uint32_t)m_wide_buffer[0], UINT32_MAX);

	zassert_ok(adc_emul_const_value_set(adc_dev, ADC_1ST_CHANNEL_ID, ADC_REF_INTERNAL_MV / 2));
	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), 32, sizeof(int32_t), 1);
	zassert_ok(ret, "adc_read() failed with code %d", ret);
	zassert_equal((uint32_t)m_wide_buffer[0], UINT32_MAX / 2);

	ret = wide_read(adc_dev, BIT(ADC_1ST_CHANNEL_ID), 33, sizeof(m_wide_buffer), 1);
	zassert_equal(ret, -ENOTSUP, "adc_read() returned %d instead of -ENOTSUP", ret);
}

void *adc_emul_setup(void)
{
	k_object_access_grant(get_adc_device(), k_current_get());

	return NULL;
}

ZTEST_SUITE(adc_emul, NULL, adc_emul_setup, NULL, NULL, NULL);
