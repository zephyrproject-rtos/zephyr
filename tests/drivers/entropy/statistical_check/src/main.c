/*
 * Copyright (c) 2026 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Basic statistical sanity checks of the data returned by the default entropy
 * driver. They detect stuck, biased or otherwise broken generators, but are
 * not a replacement for the test suites used for certification (NIST SP
 * 800-90B or SP 800-22 for example).
 *
 * The acceptance limits are wide, between 3 and 7 standard deviations
 * depending on the test, so that a working generator practically never fails.
 *
 * Each check is a separate test case, with its own verdict, working on the
 * same sample collected once by the suite setup.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/entropy.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define SAMPLE_SIZE	32768U
#define BLOCK_SIZE	16U

/* Expected number of occurrences of each byte value */
#define EXPECTED_COUNT	(SAMPLE_SIZE / 256U)

static uint8_t sample[SAMPLE_SIZE];

static void *statistical_check_setup(void)
{
	const struct device *const dev = entropy_get_default_device();
	int ret;

	zassert_true(device_is_ready(dev), "entropy device not ready");

	ret = entropy_get_entropy(dev, sample, sizeof(sample));
	zassert_equal(ret, 0, "entropy_get_entropy failed: %d", ret);

	return NULL;
}

/*
 * Chi-square test of the byte distribution, with 255 degrees of freedom: the
 * mean is 255 and the standard deviation about 23. Accept 150 to 400.
 * Too low a value means a too regular output, too high a biased one.
 */
ZTEST(entropy_statistical_check, test_chi_square)
{
	/* Static: it would take the whole default test thread stack */
	static uint32_t histogram[256];
	uint64_t chi_square_x100 = 0;

	memset(histogram, 0, sizeof(histogram));

	for (size_t i = 0; i < SAMPLE_SIZE; i++) {
		histogram[sample[i]]++;
	}

	for (size_t i = 0; i < ARRAY_SIZE(histogram); i++) {
		int64_t diff = (int64_t)histogram[i] - (int64_t)EXPECTED_COUNT;

		chi_square_x100 += (uint64_t)(diff * diff) * 100U / EXPECTED_COUNT;
	}

	TC_PRINT("chi-square: %u.%02u (expected about 255)\n", (uint32_t)(chi_square_x100 / 100U),
		 (uint32_t)(chi_square_x100 % 100U));

	zassert_between_inclusive(chi_square_x100, 150U * 100U, 400U * 100U,
				  "byte distribution is not uniform");
}

/* The ratio of one bits must be 1/2: accept up to 0.5 %, about 5 standard deviations */
ZTEST(entropy_statistical_check, test_ones_ratio)
{
	const uint64_t total_bits = SAMPLE_SIZE * 8U;
	uint64_t ones = 0;
	uint64_t deviation;

	for (size_t i = 0; i < SAMPLE_SIZE; i++) {
		ones += POPCOUNT(sample[i]);
	}

	deviation = (ones > total_bits / 2U) ? ones - total_bits / 2U : total_bits / 2U - ones;

	TC_PRINT("ones: %llu of %llu bits, deviation %llu\n", ones, total_bits, deviation);

	zassert_true(deviation * 1000U <= total_bits * 5U, "ones and zeros are not balanced");
}

/* The mean byte value must be 127.5, with a standard deviation of 0.4: accept 3 more or less */
ZTEST(entropy_statistical_check, test_mean)
{
	uint64_t sum = 0;
	uint32_t mean_x1000;

	for (size_t i = 0; i < SAMPLE_SIZE; i++) {
		sum += sample[i];
	}

	mean_x1000 = (uint32_t)(sum * 1000U / SAMPLE_SIZE);

	TC_PRINT("mean: %u.%03u (expected 127.500)\n", mean_x1000 / 1000U, mean_x1000 % 1000U);

	zassert_between_inclusive(mean_x1000, 124500U, 130500U, "mean value is out of range");
}

/*
 * Correlation coefficient between successive bytes, 0 for independent bytes,
 * with a standard deviation of about 0.0055: accept 0.03 more or less.
 */
ZTEST(entropy_statistical_check, test_serial_correlation)
{
	int64_t sum = 0;
	int64_t sum_squares = 0;
	int64_t sum_products = 0;
	int64_t numerator;
	int64_t denominator;
	int64_t correlation_x1000;

	for (size_t i = 0; i < SAMPLE_SIZE; i++) {
		int64_t current = sample[i];
		int64_t next = sample[(i + 1U) % SAMPLE_SIZE];

		sum += current;
		sum_squares += current * current;
		sum_products += current * next;
	}

	numerator = (int64_t)SAMPLE_SIZE * sum_products - sum * sum;
	denominator = (int64_t)SAMPLE_SIZE * sum_squares - sum * sum;

	zassert_not_equal(denominator, 0, "all bytes are equal");

	correlation_x1000 = numerator * 1000 / denominator;

	TC_PRINT("serial correlation x1000: %lld (expected about 0)\n", correlation_x1000);

	zassert_between_inclusive(correlation_x1000, -30, 30, "successive bytes are correlated");
}

/* A block of 128 bits repeated in 32 KiB reveals a short cycle: probability 2^-107 */
ZTEST(entropy_statistical_check, test_no_repeated_block)
{
	size_t repeated = 0;

	for (size_t i = 0; i < SAMPLE_SIZE; i += BLOCK_SIZE) {
		for (size_t j = i + BLOCK_SIZE; j < SAMPLE_SIZE; j += BLOCK_SIZE) {
			if (memcmp(&sample[i], &sample[j], BLOCK_SIZE) == 0) {
				repeated++;
			}
		}
	}

	TC_PRINT("repeated %u byte blocks: %zu\n", BLOCK_SIZE, repeated);

	zassert_equal(repeated, 0U, "random data repeats");
}

ZTEST_SUITE(entropy_statistical_check, NULL, statistical_check_setup, NULL, NULL, NULL);
