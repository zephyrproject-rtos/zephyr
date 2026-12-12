/*
 * Copyright (c) 2017 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/ztest.h>

/*
 * @addtogroup t_entropy_api
 * @{
 * @defgroup t_entropy_get_entropy test_entropy_get_entropy
 * @brief TestPurpose: verify Get entropy works
 * @details
 * - Test Steps
 *   -# Read random numbers from Entropy driver.
 *   -# Verify whether buffer overflow occurred or not.
 *   -# Verify whether buffer completely filled or not.
 * - Expected Results
 *   -# Random number should be generated.
 * @}
 */

#define BUFFER_LENGTH           10
#define RECHECK_RANDOM_ENTROPY  0x10

#ifdef CONFIG_RANDOM_BUFFER_NOCACHED
__attribute__((__section__(".nocache")))
static uint8_t entropy_buffer[BUFFER_LENGTH] = {0};
#else
static uint8_t entropy_buffer[BUFFER_LENGTH] = {0};
#endif

static int random_entropy(const struct device *dev, uint8_t *buffer, char num)
{
	int ret, i;
	int count = 0;

	(void)memset(buffer, num, BUFFER_LENGTH);

	/* The BUFFER_LENGTH-1 is used so the driver will not
	 * write the last byte of the buffer. If that last
	 * byte is not 0 on return it means the driver wrote
	 * outside the passed buffer, and that should never
	 * happen.
	 */
	ret = entropy_get_entropy(dev, buffer, BUFFER_LENGTH - 1);
	if (ret) {
		TC_PRINT("Error: entropy_get_entropy failed: %d\n", ret);
		return TC_FAIL;
	}
	if (buffer[BUFFER_LENGTH - 1] != num) {
		TC_PRINT("Error: entropy_get_entropy buffer overflow\n");
		return TC_FAIL;
	}

	for (i = 0; i < BUFFER_LENGTH - 1; i++) {
		TC_PRINT("  0x%02" PRIx8 "\n", buffer[i]);
		if (buffer[i] == num) {
			count++;
		}
	}

	if (count >= 2) {
		return RECHECK_RANDOM_ENTROPY;
	} else {
		return TC_PASS;
	}
}

/*
 * Function invokes the get_entropy callback in driver
 * to get the random data and fill to passed buffer
 */
static int get_entropy(void)
{
	const struct device *const dev = entropy_get_default_device();
	int ret;

	if (!device_is_ready(dev)) {
		TC_PRINT("error: random device not ready\n");
		return TC_FAIL;
	}

	TC_PRINT("random device is %p, name is %s\n",
		 dev, dev->name);

	ret = random_entropy(dev, entropy_buffer, 0);

	/* Check whether 20% or more of buffer still filled with default
	 * value(0), if yes then recheck again by filling nonzero value(0xa5)
	 * to buffer. Recheck random_entropy and verify whether 20% or more
	 * of buffer filled with value(0xa5) or not.
	 */
	if (ret == RECHECK_RANDOM_ENTROPY) {
		ret = random_entropy(dev, entropy_buffer, 0xa5);
		if (ret == RECHECK_RANDOM_ENTROPY) {
			return TC_FAIL;
		} else {
			return ret;
		}
	}
	return ret;
}

ZTEST(entropy_api, test_entropy_get_entropy)
{
	zassert_true(get_entropy() == TC_PASS);
}

#define GUARD_LENGTH	4
#define GUARD_PATTERN	0xa5

static uint8_t sized_buffer[1024 + GUARD_LENGTH];

/* Read len bytes and check that the driver stays inside the buffer */
static void check_read_size(const struct device *dev, size_t len)
{
	uint8_t first;
	bool all_equal = true;
	int ret;

	zassert_true(len + GUARD_LENGTH <= sizeof(sized_buffer));

	memset(sized_buffer, GUARD_PATTERN, sizeof(sized_buffer));

	ret = entropy_get_entropy(dev, sized_buffer, len);
	zassert_equal(ret, 0, "len %zu: entropy_get_entropy failed: %d", len, ret);

	for (size_t i = 0; i < GUARD_LENGTH; i++) {
		zassert_equal(sized_buffer[len + i], GUARD_PATTERN,
			      "len %zu: guard byte %zu overwritten", len, i);
	}

	/* A buffer of 16 random bytes has all bytes equal with probability 2^-120 */
	first = sized_buffer[0];
	for (size_t i = 1; i < len; i++) {
		if (sized_buffer[i] != first) {
			all_equal = false;
			break;
		}
	}
	zassert_false(len >= 16 && all_equal, "len %zu: all bytes are equal (0x%02x)", len, first);
}

ZTEST(entropy_api, test_entropy_get_entropy_small_sizes)
{
	const struct device *const dev = entropy_get_default_device();
	static const size_t sizes[] = {1, 2, 3, 4, 5, 7, 8, 9};

	zassert_true(device_is_ready(dev), "entropy device not ready");

	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
		check_read_size(dev, sizes[i]);
	}
}

ZTEST(entropy_api, test_entropy_get_entropy_odd_sizes)
{
	const struct device *const dev = entropy_get_default_device();
	static const size_t sizes[] = {15, 16, 17, 31, 33, 63, 65, 255, 257};

	zassert_true(device_is_ready(dev), "entropy device not ready");

	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
		check_read_size(dev, sizes[i]);
	}
}

/* Much larger than the buffers drivers use internally to refill their pool */
ZTEST(entropy_api, test_entropy_get_entropy_large)
{
	const struct device *const dev = entropy_get_default_device();

	zassert_true(device_is_ready(dev), "entropy device not ready");

	check_read_size(dev, 1024);
}

static const struct device *isr_dev;
static uint8_t isr_buffer[16];
static volatile int isr_ret;

static void isr_timer_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	isr_ret = entropy_get_entropy_isr(isr_dev, isr_buffer, sizeof(isr_buffer), 0);
}

K_TIMER_DEFINE(isr_timer, isr_timer_handler, NULL);

ZTEST(entropy_api, test_entropy_get_entropy_isr)
{
	isr_dev = entropy_get_default_device();

	zassert_true(device_is_ready(isr_dev), "entropy device not ready");

	/* Let the driver fill the pool used by the ISR path */
	check_read_size(isr_dev, 64);

	isr_ret = INT_MIN;
	k_timer_start(&isr_timer, K_MSEC(1), K_NO_WAIT);
	k_msleep(10);
	k_timer_stop(&isr_timer);

	zassert_not_equal(isr_ret, INT_MIN, "timer handler did not run");

	/* The ISR API is optional: the entropy API returns -ENOSYS if the driver lacks it */
	if (isr_ret == -ENOSYS || isr_ret == -ENOTSUP) {
		ztest_test_skip();
	}

	/* Without data available, drivers legitimately return no data or a transient error */
	zassert_true(isr_ret >= 0 || isr_ret == -ENODATA || isr_ret == -EAGAIN ||
		     isr_ret == -EBUSY, "entropy_get_entropy_isr failed: %d", isr_ret);
	zassert_true(isr_ret <= (int)sizeof(isr_buffer), "returned more than requested: %d",
		     isr_ret);
}

void *entropy_api_setup(void)
{
#ifdef CONFIG_BT
	bt_enable(NULL);
#endif /* CONFIG_BT */

	return NULL;
}

ZTEST_SUITE(entropy_api, NULL, entropy_api_setup, NULL, NULL, NULL);
