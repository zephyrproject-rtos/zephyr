/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Aditya Raj
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/haptics.h>
#include <zephyr/drivers/haptics/haptics_fake.h>
#include <zephyr/fff.h>
#include <zephyr/ztest.h>

DEFINE_FFF_GLOBALS;

static const struct device *const dev = DEVICE_DT_GET(DT_NODELABEL(fake_haptics));

ZTEST(haptics_fake, test_start_output)
{
	zassert_ok(haptics_start_output(dev));
	zassert_equal(fake_haptics_start_output_fake.call_count, 1);
	zassert_equal_ptr(fake_haptics_start_output_fake.arg0_val, dev);
}

ZTEST(haptics_fake, test_stop_output)
{
	zassert_ok(haptics_stop_output(dev));
	zassert_equal(fake_haptics_stop_output_fake.call_count, 1);
	zassert_equal_ptr(fake_haptics_stop_output_fake.arg0_val, dev);
}

ZTEST(haptics_fake, test_select_source)
{
	zassert_ok(haptics_select_source(dev, HAPTICS_SOURCE_ROM, NULL));
	zassert_equal(fake_haptics_select_source_fake.call_count, 1);
	zassert_equal_ptr(fake_haptics_select_source_fake.arg0_val, dev);
	zassert_equal(fake_haptics_select_source_fake.arg1_val, HAPTICS_SOURCE_ROM);
	zassert_is_null(fake_haptics_select_source_fake.arg2_val);
}

ZTEST(haptics_fake, test_return_value)
{
	fake_haptics_start_output_fake.return_val = -EIO;

	zassert_equal(haptics_start_output(dev), -EIO);
}

ZTEST(haptics_fake, test_reset_between_tests)
{
	zassert_equal(fake_haptics_start_output_fake.call_count, 0);
	zassert_equal(fake_haptics_start_output_fake.return_val, 0);
	zassert_equal(fake_haptics_stop_output_fake.call_count, 0);
	zassert_equal(fake_haptics_select_source_fake.call_count, 0);
}

static void *haptics_fake_setup(void)
{
	zassert_true(device_is_ready(dev));

	return NULL;
}

ZTEST_SUITE(haptics_fake, NULL, haptics_fake_setup, NULL, NULL, NULL);
