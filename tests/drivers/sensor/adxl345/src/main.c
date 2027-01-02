/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/ztest.h>

#include "adxl345.h"
#include "adxl345_emul.h"

#define ADXL345_NODE DT_NODELABEL(adxl345)

static const struct device *const dev = DEVICE_DT_GET(ADXL345_NODE);
static const struct emul *const emul = EMUL_DT_GET(ADXL345_NODE);

static void expect_valid_sample(void)
{
	struct sensor_value accel[3];

	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_ACCEL_XYZ, accel));
	zassert_within(sensor_value_to_milli(&accel[0]), 0, 1);
	zassert_within(sensor_value_to_milli(&accel[1]), 0, 1);
	zassert_within(sensor_value_to_milli(&accel[2]), 9807, 1);
}

static void expect_fetch_timeout(void)
{
	int64_t start = k_uptime_get();

	zassert_equal(sensor_sample_fetch(dev), -ETIMEDOUT);
	zassert_between_inclusive(k_uptime_get() - start, ADXL345_DATA_RDY_TIMEOUT_MS,
				  2 * ADXL345_DATA_RDY_TIMEOUT_MS);
}

static void adxl345_before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_true(device_is_ready(dev));
	adxl345_emul_set_status_error(emul, false);
	adxl345_emul_power_on_reset(emul);
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME));
}

ZTEST(adxl345, test_fetch)
{
	expect_valid_sample();
}

/* After losing power, the sensor restarts in standby and never has new data */
ZTEST(adxl345, test_fetch_after_sensor_reset)
{
	expect_valid_sample();
	adxl345_emul_power_on_reset(emul);
	expect_fetch_timeout();
}

ZTEST(adxl345, test_fetch_while_suspended)
{
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND));
	expect_fetch_timeout();

	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME));
	expect_valid_sample();
}

ZTEST(adxl345, test_fetch_status_read_error)
{
	adxl345_emul_set_status_error(emul, true);
	zassert_equal(sensor_sample_fetch(dev), -EIO);

	adxl345_emul_set_status_error(emul, false);
	expect_valid_sample();
}

ZTEST_SUITE(adxl345, NULL, NULL, adxl345_before, NULL, NULL);
