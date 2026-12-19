/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/ztest.h>

#include "ams_as5048_emul.h"

static const struct device *const dev = DEVICE_DT_GET(DT_NODELABEL(as5048));
static const struct emul *const target = EMUL_DT_GET(DT_NODELABEL(as5048));

static void as5048_before(void *fixture)
{
	ARG_UNUSED(fixture);

	as5048_emul_set_angle(target, 0U);
	as5048_emul_set_errors(target, 0U);
}

ZTEST_SUITE(as5048, NULL, NULL, as5048_before, NULL, NULL);

static void check_angle(uint16_t raw, int32_t val1, int32_t val2)
{
	struct sensor_value val;

	as5048_emul_set_angle(target, raw);
	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_ROTATION, &val));
	zassert_equal(val.val1, val1, "raw 0x%04x: got %d.%06d", raw, val.val1, val.val2);
	zassert_equal(val.val2, val2, "raw 0x%04x: got %d.%06d", raw, val.val1, val.val2);
	zassert_equal(as5048_emul_get_errors(target), 0U, "sensor flagged an error");
}

ZTEST(as5048, test_fetch_angle)
{
	check_angle(0x0000U, 0, 0);
	check_angle(0x0001U, 0, 21972);
	check_angle(0x1000U, 90, 0);
	check_angle(0x2000U, 180, 0);
	check_angle(0x3FFFU, 359, 978027);
}

ZTEST(as5048, test_error_flag_cleared)
{
	as5048_emul_set_errors(target, AS5048_EMUL_ERROR_PARITY);
	as5048_emul_set_angle(target, 0x1000U);
	zassert_equal(sensor_sample_fetch(dev), -EIO);
	zassert_equal(as5048_emul_get_errors(target), 0U, "error flag not cleared");

	check_angle(0x2000U, 180, 0);
}

ZTEST(as5048, test_unsupported_channel)
{
	zassert_equal(sensor_sample_fetch_chan(dev, SENSOR_CHAN_ACCEL_XYZ), -ENOTSUP);
}
