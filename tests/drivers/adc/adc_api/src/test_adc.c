/*
 * Copyright (c) 2018 Nordic Semiconductor ASA
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */


#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#if CONFIG_ADC_32_BITS_DATA
typedef int32_t adc_data_size_t;
#define INVALID_ADC_VALUE INT_MIN
#else
typedef int16_t adc_data_size_t;
#endif

/* Invalid value that is not supposed to be written by the driver. It is used
 * to mark the sample buffer entries as empty. If needed, it can be overridden
 * for a particular board by providing a specific definition above.
 */
#if !defined(INVALID_ADC_VALUE)
#define INVALID_ADC_VALUE SHRT_MIN
#endif

#if CONFIG_NOCACHE_MEMORY
#define __NOCACHE	__attribute__((__section__(".nocache")))
#else /* CONFIG_NOCACHE_MEMORY */
#define __NOCACHE
#endif /* CONFIG_NOCACHE_MEMORY */

#define BUFFER_SIZE  15
#ifdef CONFIG_TEST_USERSPACE
static ZTEST_BMEM adc_data_size_t m_sample_buffer[BUFFER_SIZE];
#else
static __aligned(32) adc_data_size_t m_sample_buffer[BUFFER_SIZE] __NOCACHE;
#endif

#define DT_SPEC_AND_COMMA(node_id, prop, idx) \
	ADC_DT_SPEC_STRUCT(DT_PHANDLE_BY_IDX(node_id, prop, idx), \
			   DT_PHA_BY_IDX(node_id, prop, idx, input)),

#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), io_channels)
/* Data of ADC io-channels specified in devicetree. */
static const struct adc_dt_spec adc_channels[] = {
	DT_FOREACH_PROP_ELEM(DT_PATH(zephyr_user), io_channels, DT_SPEC_AND_COMMA)
};
static const int adc_channels_count = ARRAY_SIZE(adc_channels);
#else
#error "Unsupported board."
#endif

#ifdef CONFIG_ADC_SEQUENCE_PRIORITY
static const struct adc_dt_spec adc_channels_prio0[] = {
	DT_FOREACH_PROP_ELEM(DT_PATH(zephyr_user), prio0_io_channels, DT_SPEC_AND_COMMA)
};
static const struct adc_dt_spec adc_channels_prio1[] = {
	DT_FOREACH_PROP_ELEM(DT_PATH(zephyr_user), prio1_io_channels, DT_SPEC_AND_COMMA)
};
static const int adc_channels_prio0_count = ARRAY_SIZE(adc_channels_prio0);
static const int adc_channels_prio1_count = ARRAY_SIZE(adc_channels_prio1);

#define PRIO0_BUFFER_SIZE	60
#define PRIO1_BUFFER_SIZE	3

#ifdef CONFIG_TEST_USERSPACE
static ZTEST_BMEM adc_data_size_t m_prio0_sample_buffer[PRIO0_BUFFER_SIZE];
static ZTEST_BMEM adc_data_size_t m_prio1_sample_buffer[PRIO1_BUFFER_SIZE];
#else /* CONFIG_TEST_USERSPACE */
static __aligned(32) adc_data_size_t m_prio0_sample_buffer[PRIO0_BUFFER_SIZE] __NOCACHE;
static __aligned(32) adc_data_size_t m_prio1_sample_buffer[PRIO1_BUFFER_SIZE] __NOCACHE;
#endif /* CONFIG_TEST_USERSPACE */
#endif /* CONFIG_ADC_SEQUENCE_PRIORITY */

const struct device *get_adc_device(void)
{
	if (!adc_is_ready_dt(&adc_channels[0])) {
		printk("ADC device is not ready\n");
		return NULL;
	}

	return adc_channels[0].dev;
}

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(test_counter)) && \
	defined(CONFIG_COUNTER)
static void init_counter(void)
{
	int err;
	const struct device *const dev = DEVICE_DT_GET(DT_NODELABEL(test_counter));
	struct counter_top_cfg top_cfg = { .callback = NULL,
					   .user_data = NULL,
					   .flags = 0 };

	zassert_true(device_is_ready(dev), "Counter device is not ready");

	counter_start(dev);
	top_cfg.ticks = counter_us_to_ticks(dev, CONFIG_ADC_API_SAMPLE_INTERVAL_US);
	err = counter_set_top_value(dev, &top_cfg);
	zassert_equal(0, err, "%s: Counter failed to set top value (err: %d)",
		      dev->name, err);
}
#endif

static void init_adc(void)
{
	int i, ret;

	zassert_true(adc_is_ready_dt(&adc_channels[0]), "ADC device is not ready");

	for (i = 0; i < adc_channels_count; i++) {
		ret = adc_channel_setup_dt(&adc_channels[i]);
		zassert_equal(ret, 0, "Setting up of channel %d failed with code %d", i, ret);
	}

	for (i = 0; i < BUFFER_SIZE; ++i) {
		m_sample_buffer[i] = INVALID_ADC_VALUE;
	}

#ifdef CONFIG_ADC_SEQUENCE_PRIORITY
	for (i = 0; i < PRIO1_BUFFER_SIZE; ++i) {
		m_prio1_sample_buffer[i] = INVALID_ADC_VALUE;
	}

	for (i = 0; i < PRIO0_BUFFER_SIZE; ++i) {
		m_prio0_sample_buffer[i] = INVALID_ADC_VALUE;
	}
#endif /* CONFIG_ADC_SEQUENCE_PRIORITY */

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(test_counter)) && \
	defined(CONFIG_COUNTER)
	init_counter();
#endif
}

static void check_samples(int expected_count, adc_data_size_t *sample_buffer, size_t buffer_size)
{
	int i;

	TC_PRINT("Samples read: ");
	for (i = 0; i < buffer_size; i++) {
		adc_data_size_t sample_value = sample_buffer[i];

#if CONFIG_ADC_32_BITS_DATA
		TC_PRINT("0x%08x ", sample_value);
#else
		TC_PRINT("0x%04hx ", sample_value);
#endif
		if (i < expected_count) {
			zassert_not_equal(INVALID_ADC_VALUE, sample_value,
				"[%u] should be filled", i);
		} else {
			zassert_equal(INVALID_ADC_VALUE, sample_value,
				"[%u] should be empty", i);
		}
	}
	TC_PRINT("\n");
}

/*
 * test_adc_sample_one_channel
 */
static int test_task_one_channel(void)
{
	int ret;
	struct adc_sequence sequence = {
		.buffer = m_sample_buffer,
		.buffer_size = sizeof(m_sample_buffer),
#if CONFIG_TEST_ADC_CALIBRATE_REQUIRED
		.calibrate = true,
#endif
	};

	init_adc();
	(void)adc_sequence_init_dt(&adc_channels[0], &sequence);

	ret = adc_read_dt(&adc_channels[0], &sequence);
	zassert_equal(ret, 0, "adc_read() failed with code %d", ret);

	check_samples(1, m_sample_buffer, BUFFER_SIZE);

	return TC_PASS;
}

ZTEST_USER(adc_basic, test_adc_sample_one_channel)
{
	zassert_true(test_task_one_channel() == TC_PASS);
}

/*
 * test_adc_sample_invalid_buffer
 */
static int test_task_invalid_buffer(void)
{
	int ret;
	uint8_t small_buffer[2];

	struct adc_sequence sequence = {
		.buffer = small_buffer,
		.buffer_size = sizeof(small_buffer) - 1,
#if CONFIG_TEST_ADC_CALIBRATE_REQUIRED
		.calibrate = true,
#endif
	};

	small_buffer[1] = UINT8_MAX;

	init_adc();
	(void)adc_sequence_init_dt(&adc_channels[0], &sequence);

	ret = adc_read_dt(&adc_channels[0], &sequence);
	zassert_equal(ret, -ENOMEM, "adc_read() incorrectly returned with code %d", ret);
	zassert_equal(small_buffer[1], UINT8_MAX, "adc_read() overwrote beyond the buffer size");

	return TC_PASS;
}

ZTEST_USER(adc_basic, test_adc_sample_invalid_buffer)
{
	zassert_true(test_task_invalid_buffer() == TC_PASS);
}

/* Twice the samples test_task_short_buffer() reads, so an overrun lands in its
 * buffer.  The 8 is 2 * (1 + extra_samplings); change them together.
 */
#define SHORT_BUFFER_SIZE (8U * ARRAY_SIZE(adc_channels))

/*
 * Read every channel in adc_channels with three extra samplings into a
 * buffer whose buffer_size is one sample short of the sequence.  Fails if any
 * sample past buffer_size changes or adc_read() returns anything but -ENOMEM.
 * Skips on -ENOTSUP, as test_task_multiple_channels() does.
 */
static int test_task_short_buffer(void)
{
#ifdef CONFIG_TEST_USERSPACE
	static ZTEST_BMEM adc_data_size_t buffer[SHORT_BUFFER_SIZE];
#else
	static __aligned(32) adc_data_size_t buffer[SHORT_BUFFER_SIZE] __NOCACHE;
#endif
	const struct adc_sequence_options options = {
		.extra_samplings = 3,
	};
	/* Short by one sample, the smallest shortfall a driver must reject, so a
	 * size check that undercounts by a sample or more lets the read through.
	 */
	const size_t short_samples = ARRAY_SIZE(adc_channels) * (1U + options.extra_samplings) - 1U;
	struct adc_sequence sequence = {
		.options = &options,
		.buffer = buffer,
		.buffer_size = short_samples * sizeof(adc_data_size_t),
		.calibrate = IS_ENABLED(CONFIG_TEST_ADC_CALIBRATE_REQUIRED),
	};
	int ret;

	init_adc();
	for (size_t i = 0U; i < ARRAY_SIZE(buffer); i++) {
		buffer[i] = INVALID_ADC_VALUE;
	}

	(void)adc_sequence_init_dt(&adc_channels[0], &sequence);
	for (size_t i = 1U; i < ARRAY_SIZE(adc_channels); i++) {
		sequence.channels |= BIT(adc_channels[i].channel_id);
	}

	ret = adc_read_dt(&adc_channels[0], &sequence);

	/* Checked before the return value: an overrun is a defect even when the
	 * read then fails with -ENOMEM.
	 */
	for (size_t i = short_samples; i < ARRAY_SIZE(buffer); i++) {
		zassert_equal(buffer[i], INVALID_ADC_VALUE,
			      "adc_read() wrote sample %zu, beyond buffer_size", i);
	}

	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_equal(ret, -ENOMEM, "adc_read() incorrectly returned with code %d", ret);

	return TC_PASS;
}

/*
 * Test a read of every channel in adc_channels with three extra samplings into
 * a buffer one sample too small for the sequence.  The driver should fail with
 * -ENOMEM and write nothing past buffer_size, as adc_read() and struct
 * adc_sequence document.  Catches a driver whose size check leaves out the
 * channel count or the extra samplings, or counts a narrower sample than it
 * writes, and so writes past the end of the caller's buffer.
 */
ZTEST_USER(adc_basic, test_adc_sample_short_buffer)
{
	zassert_true(test_task_short_buffer() == TC_PASS);
}

/*
 * test_adc_sample_multiple_channels
 */
static int test_task_multiple_channels(void)
{
	int ret;
	struct adc_sequence sequence = {
		.buffer      = m_sample_buffer,
		.buffer_size = sizeof(m_sample_buffer),
#if CONFIG_TEST_ADC_CALIBRATE_REQUIRED
		.calibrate = true,
#endif
	};

	init_adc();
	(void)adc_sequence_init_dt(&adc_channels[0], &sequence);

	for (int i = 1; i < adc_channels_count; i++) {
		sequence.channels |= BIT(adc_channels[i].channel_id);
	}

	ret = adc_read_dt(&adc_channels[0], &sequence);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_equal(ret, 0, "adc_read() failed with code %d", ret);

	check_samples(adc_channels_count, m_sample_buffer, BUFFER_SIZE);

	return TC_PASS;
}

ZTEST_USER(adc_basic, test_adc_sample_two_channels)
{
	if (adc_channels_count > 1) {
		zassert_true(test_task_multiple_channels() == TC_PASS);
	} else {
		ztest_test_skip();
	}
}

/*
 * test_adc_asynchronous_call
 */
#if defined(CONFIG_ADC_ASYNC)
struct k_poll_signal async_sig;

static int test_task_asynchronous_call(void)
{
	int ret;
	const struct adc_sequence_options options = {
		.extra_samplings = 4,
		/* Start consecutive samplings as fast as possible. */
		.interval_us     = CONFIG_ADC_API_SAMPLE_INTERVAL_US,
	};
	struct adc_sequence sequence = {
		.options     = &options,
		.buffer      = m_sample_buffer,
		.buffer_size = sizeof(m_sample_buffer),
#if CONFIG_TEST_ADC_CALIBRATE_REQUIRED
		.calibrate = true,
#endif
	};
	struct k_poll_event  async_evt =
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SIGNAL,
					 K_POLL_MODE_NOTIFY_ONLY,
					 &async_sig);
	init_adc();

	(void)adc_sequence_init_dt(&adc_channels[0], &sequence);

	ret = adc_read_async(adc_channels[0].dev, &sequence, &async_sig);
	zassert_equal(ret, 0, "adc_read_async() failed with code %d", ret);

	ret = k_poll(&async_evt, 1, K_MSEC(1000));
	zassert_equal(ret, 0, "k_poll failed with error %d", ret);

	check_samples(1 + options.extra_samplings, m_sample_buffer, BUFFER_SIZE);

	return TC_PASS;
}

#if defined(CONFIG_ADC_SEQUENCE_PRIORITY)
static int test_task_different_priorities_sequences(void)
{
	int ret;
	const struct adc_sequence_options options = {
		.extra_samplings = 4,
		/* Start consecutive samplings as fast as possible. */
		.interval_us     = CONFIG_ADC_API_SAMPLE_INTERVAL_US,
	};
	struct adc_sequence prio0_sequence = {
		.options     = &options,
		.buffer      = m_prio0_sample_buffer,
		.buffer_size = PRIO0_BUFFER_SIZE * sizeof(adc_data_size_t),
		.priority    = 0U,
	};
	struct adc_sequence prio1_sequence = {
		.buffer      = m_prio1_sample_buffer,
		.buffer_size = PRIO1_BUFFER_SIZE * sizeof(adc_data_size_t),
		.priority    = 1U,
	};
	struct k_poll_event async_evt = K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SIGNAL,
								 K_POLL_MODE_NOTIFY_ONLY,
								 &async_sig);

	init_adc();

	(void)adc_sequence_init_dt(&adc_channels_prio0[0], &prio0_sequence);

	for (int i = 1; i < adc_channels_prio0_count; i++) {
		prio0_sequence.channels |= BIT(adc_channels_prio0[i].channel_id);
	}

	(void)adc_sequence_init_dt(&adc_channels_prio1[0], &prio1_sequence);

	for (int i = 1; i < adc_channels_prio1_count; i++) {
		prio1_sequence.channels |= BIT(adc_channels_prio1[i].channel_id);
	}

	ret = adc_read_async_dt(&adc_channels_prio0[0], &prio0_sequence, &async_sig);
	zassert_equal(ret, 0, "adc_read_async() failed with code %d", ret);

	ret = adc_read_dt(&adc_channels_prio1[0], &prio1_sequence);
	zassert_equal(ret, 0, "adc_read_dt() failed with code %d", ret);

	check_samples(adc_channels_prio1_count, m_prio1_sample_buffer, PRIO1_BUFFER_SIZE);

	ret = k_poll(&async_evt, 1, K_MSEC(1000));
	zassert_equal(ret, 0, "k_poll failed with error %d", ret);

	check_samples(adc_channels_prio0_count * (options.extra_samplings + 1),
		      m_prio0_sample_buffer, PRIO0_BUFFER_SIZE);

	return TC_PASS;
}
#endif /* defined(CONFIG_ADC_SEQUENCE_PRIORITY) */
#endif /* defined(CONFIG_ADC_ASYNC) */

ZTEST_USER(adc_basic, test_adc_asynchronous_call)
{
#if defined(CONFIG_ADC_ASYNC)
	zassert_true(test_task_asynchronous_call() == TC_PASS);
#else
	ztest_test_skip();
#endif /* defined(CONFIG_ADC_ASYNC) */
}

ZTEST_USER(adc_basic, test_task_different_priorities_sequences)
{
#if defined(CONFIG_ADC_ASYNC) && defined(CONFIG_ADC_SEQUENCE_PRIORITY)
	zassert_true(test_task_different_priorities_sequences() == TC_PASS);
#else
	ztest_test_skip();
#endif /* defined(CONFIG_ADC_ASYNC) && defined(CONFIG_ADC_SEQUENCE_PRIORITY) */
}

/*
 * test_adc_sample_with_interval
 */
static uint32_t my_sequence_identifier = 0x12345678;
static void *user_data = &my_sequence_identifier;

static enum adc_action sample_with_interval_callback(const struct device *dev,
						     const struct adc_sequence *sequence,
						     uint16_t sampling_index)
{
	if (sequence->options->user_data != &my_sequence_identifier) {
		user_data = sequence->options->user_data;
		return ADC_ACTION_FINISH;
	}

	TC_PRINT("%s: sampling %d\n", __func__, sampling_index);
	return ADC_ACTION_CONTINUE;
}

static int test_task_with_interval(void)
{
	int ret;
	const struct adc_sequence_options options = {
		.interval_us     = 100 * 1000UL,
		.callback        = sample_with_interval_callback,
		.user_data       = user_data,
		.extra_samplings = 4,
	};
	struct adc_sequence sequence = {
		.options     = &options,
		.buffer      = m_sample_buffer,
		.buffer_size = sizeof(m_sample_buffer),
#if CONFIG_TEST_ADC_CALIBRATE_REQUIRED
		.calibrate = true,
#endif
	};

	init_adc();

	(void)adc_sequence_init_dt(&adc_channels[0], &sequence);

	ret = adc_read_dt(&adc_channels[0], &sequence);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_equal(ret, 0, "adc_read() failed with code %d", ret);

	zassert_equal(user_data, sequence.options->user_data,
		"Invalid user data: %p, expected: %p",
		user_data, sequence.options->user_data);

	check_samples(1 + options.extra_samplings, m_sample_buffer, BUFFER_SIZE);

	return TC_PASS;
}

ZTEST(adc_basic, test_adc_sample_with_interval)
{
	zassert_true(test_task_with_interval() == TC_PASS);
}

/*
 * test_adc_repeated_samplings
 */
static uint8_t m_samplings_done;
static enum adc_action repeated_samplings_callback(const struct device *dev,
						   const struct adc_sequence *sequence,
						   uint16_t sampling_index)
{
	const int channel_count = MIN(adc_channels_count, 2);

	++m_samplings_done;
	TC_PRINT("%s: done %d\n", __func__, m_samplings_done);
	if (m_samplings_done == 1U) {
		check_samples(channel_count, m_sample_buffer, BUFFER_SIZE);

		/* After first sampling continue normally. */
		return ADC_ACTION_CONTINUE;
	} else {
		check_samples(2 * channel_count, m_sample_buffer, BUFFER_SIZE);

		/*
		 * The second sampling is repeated 9 times (the samples are
		 * written in the same place), then the sequence is finished
		 * prematurely.
		 */
		if (m_samplings_done < 10) {
			/* Each repeat must refill the second sampling's slots. */
			for (int i = channel_count; i < 2 * channel_count; i++) {
				m_sample_buffer[i] = INVALID_ADC_VALUE;
			}
			return ADC_ACTION_REPEAT;
		} else {
			return ADC_ACTION_FINISH;
		}
	}
}

static int test_task_repeated_samplings(void)
{
	int ret;
	const struct adc_sequence_options options = {
		.callback        = repeated_samplings_callback,
		/*
		 * This specifies that 3 samplings are planned. However,
		 * the callback function above is constructed in such way
		 * that the first sampling is done normally, the second one
		 * is repeated 9 times, and then the sequence is finished.
		 * Hence, the third sampling will not take place.
		 */
		.extra_samplings = 2,
		/* Start consecutive samplings as fast as possible. */
		.interval_us     = CONFIG_ADC_API_SAMPLE_INTERVAL_US,
	};
	struct adc_sequence sequence = {
		.options     = &options,
		.buffer      = m_sample_buffer,
		.buffer_size = sizeof(m_sample_buffer),
#if CONFIG_TEST_ADC_CALIBRATE_REQUIRED
		.calibrate = true,
#endif
	};

	init_adc();
	(void)adc_sequence_init_dt(&adc_channels[0], &sequence);

	if (adc_channels_count > 1) {
		sequence.channels |=  BIT(adc_channels[1].channel_id);
	}

	ret = adc_read_dt(&adc_channels[0], &sequence);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_equal(ret, 0, "adc_read() failed with code %d", ret);

	return TC_PASS;
}

ZTEST(adc_basic, test_adc_repeated_samplings)
{
	zassert_true(test_task_repeated_samplings() == TC_PASS);
}

/*
 * test_adc_invalid_request
 */
static int test_task_invalid_request(void)
{
	int ret;
	struct adc_sequence sequence = {
		.channels    = BIT(adc_channels[0].channel_id),
		.buffer      = m_sample_buffer,
		.buffer_size = sizeof(m_sample_buffer),
		.resolution  = 0, /* intentionally invalid value */
#if CONFIG_TEST_ADC_CALIBRATE_REQUIRED
		.calibrate = true,
#endif
	};

	init_adc();

	ret = adc_read_dt(&adc_channels[0], &sequence);
	zassert_not_equal(ret, 0, "adc_read() unexpectedly succeeded");

#if defined(CONFIG_ADC_ASYNC)
	ret = adc_read_async(adc_channels[0].dev, &sequence, &async_sig);
	zassert_not_equal(ret, 0, "adc_read_async() unexpectedly succeeded");
#endif

	/*
	 * Make the sequence parameters valid, now the request should succeed.
	 */
	sequence.resolution = adc_channels[0].resolution;

	ret = adc_read_dt(&adc_channels[0], &sequence);
	zassert_equal(ret, 0, "adc_read() failed with code %d", ret);

	check_samples(1, m_sample_buffer, BUFFER_SIZE);

	return TC_PASS;
}

ZTEST_USER(adc_basic, test_adc_invalid_request)
{
	zassert_true(test_task_invalid_request() == TC_PASS);
}
