/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/sensor/tmp11x.h>
#include <zephyr/ztest.h>
#include <zephyr/dt-bindings/sensor/tmp11x.h>

#include "tmp11x_emul.h"

struct tmp11x_fixture {
	const struct device *dev;
	const struct emul *target;
	uint16_t cfgr_after_init;
};

static void tmp11x_after(void *data)
{
	const struct tmp11x_fixture *fixture = data;

	tmp11x_emul_reset(fixture->target);
}

static void *tmp11x_setup(void)
{
	static struct tmp11x_fixture fixture = {
		.dev = DEVICE_DT_GET(DT_ALIAS(tmp11x)),
		.target = EMUL_DT_GET(DT_ALIAS(tmp11x)),
	};

	zassert_not_null(fixture.dev);
	zassert_not_null(fixture.target);
	zassert_true(device_is_ready(fixture.dev), "driver init failed");

	fixture.cfgr_after_init = tmp11x_emul_get_reg(fixture.target, TMP11X_REG_CFGR);
	return &fixture;
}

/* Set the emulated ambient temperature, in millidegrees Celsius */
static void tmp11x_test_set_temp(const struct emul *target, int32_t millicelsius)
{
	struct sensor_chan_spec ch = {.chan_type = SENSOR_CHAN_AMBIENT_TEMP, .chan_idx = 0};
	q31_t lower, upper, epsilon, value;
	int8_t shift;

	zassert_ok(
		emul_sensor_backend_get_sample_range(target, ch, &lower, &upper, &epsilon, &shift));

	value = ((int64_t)millicelsius * BIT(31) / 1000) >> shift;
	zassert_ok(emul_sensor_backend_set_channel(target, ch, &value, shift));
}

ZTEST_SUITE(tmp11x, NULL, tmp11x_setup, NULL, tmp11x_after, NULL);

ZTEST_F(tmp11x, test_init_config)
{
	uint16_t cfgr = fixture->cfgr_after_init;

	zassert_equal(cfgr & TMP11X_CFGR_CONV, TMP11X_DT_ODR_125_MS);
	zassert_equal(cfgr & TMP11X_CFGR_AVG, TMP11X_DT_OVERSAMPLING_64);
}

ZTEST_F(tmp11x, test_fetch_no_data_ready)
{
	tmp11x_emul_set_reg(fixture->target, TMP11X_REG_TEMP, 25 * 128);
	tmp11x_emul_set_reg(fixture->target, TMP11X_REG_CFGR, 0);

	int ret = sensor_sample_fetch(fixture->dev);

	zassert_equal(ret, -EBUSY, "Returned value: %d", ret);
}

ZTEST_F(tmp11x, test_chan_not_supported)
{
	struct sensor_value dummy;

	int ret = sensor_channel_get(fixture->dev, SENSOR_CHAN_ACCEL_X, &dummy);

	zassert_equal(ret, -ENOTSUP, "Expected -ENOTSUP, returned value: %d", ret);
}

ZTEST_F(tmp11x, test_sampling_frequency)
{
	struct sensor_value val = {.val1 = 1, .val2 = 0};

	int ret = sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP,
				  SENSOR_ATTR_SAMPLING_FREQUENCY, &val);

	zassert_ok(ret);

	uint16_t cfgr_val = tmp11x_emul_get_reg(fixture->target, TMP11X_REG_CFGR);

	zassert_equal(cfgr_val & TMP11X_CFGR_CONV, TMP11X_DT_ODR_1000_MS,
		      "Expected 1 Hz, returned value: %d", cfgr_val);
}

ZTEST_F(tmp11x, test_invalid_sampling_frequency)
{
	struct sensor_value val = {.val1 = 3, .val2 = 0};

	tmp11x_emul_set_reg(fixture->target, TMP11X_REG_CFGR, TMP11X_DT_ODR_125_MS);

	int ret = sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP,
				  SENSOR_ATTR_SAMPLING_FREQUENCY, &val);

	zassert_equal(ret, -EINVAL, "Expected -EINVAL, returned value: %d", ret);

	uint16_t cfgr_val = tmp11x_emul_get_reg(fixture->target, TMP11X_REG_CFGR);

	zassert_equal(cfgr_val & TMP11X_CFGR_CONV, TMP11X_DT_ODR_125_MS,
		      "CONV changed, returned value: 0x%04x", cfgr_val);
}

ZTEST_F(tmp11x, test_oversampling)
{
	struct sensor_value val = {.val1 = 8, .val2 = 0};

	int ret = sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP, SENSOR_ATTR_OVERSAMPLING,
				  &val);

	zassert_ok(ret);

	uint16_t cfgr_val = tmp11x_emul_get_reg(fixture->target, TMP11X_REG_CFGR);

	zassert_equal(cfgr_val & TMP11X_CFGR_AVG, TMP11X_AVG_8_SAMPLES,
		      "Failed oversampling test: 0x%04x", cfgr_val);
}

ZTEST_F(tmp11x, test_invalid_oversampling)
{
	struct sensor_value val = {.val1 = 3, .val2 = 0};

	tmp11x_emul_set_reg(fixture->target, TMP11X_REG_CFGR, TMP11X_AVG_32_SAMPLES);

	int ret = sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP, SENSOR_ATTR_OVERSAMPLING,
				  &val);

	zassert_equal(ret, -EINVAL, "Expected -EINVAL, returned value: %d", ret);

	uint16_t cfgr_val = tmp11x_emul_get_reg(fixture->target, TMP11X_REG_CFGR);

	zassert_equal(cfgr_val & TMP11X_CFGR_AVG, TMP11X_AVG_32_SAMPLES,
		      "AVG changed, returned value: 0x%04x", cfgr_val);
}

ZTEST_F(tmp11x, test_offset)
{
	struct sensor_value val = {.val1 = 8, .val2 = 0};

	int ret = sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP, SENSOR_ATTR_OFFSET, &val);

	zassert_ok(ret);

	uint16_t reg_val = tmp11x_emul_get_reg(fixture->target, TMP117_REG_TEMP_OFFSET);

	/* 1 LSB = 1/128 degree celsius */
	zassert_equal(reg_val, 8 * 128, "Expected 0x0400, returned 0x%04x", reg_val);
}

ZTEST_F(tmp11x, test_continuous_mode)
{
	struct sensor_value dummy = {0};

	tmp11x_emul_set_reg(fixture->target, TMP11X_REG_CFGR, TMP11X_MODE_SHUTDOWN);

	int ret = sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP,
				  SENSOR_ATTR_TMP11X_CONTINUOUS_CONVERSION_MODE, &dummy);

	zassert_ok(ret);

	uint16_t cfgr_val = tmp11x_emul_get_reg(fixture->target, TMP11X_REG_CFGR);

	zassert_equal(cfgr_val & TMP11X_CFGR_MODE, TMP11X_MODE_CONTINUOUS,
		      "MODE not set, returned value: 0x%04x", cfgr_val);
}

ZTEST_F(tmp11x, test_shutdown_mode)
{
	struct sensor_value dummy = {0};

	int ret = sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP,
				  SENSOR_ATTR_TMP11X_SHUTDOWN_MODE, &dummy);

	zassert_ok(ret);

	uint16_t cfgr_val = tmp11x_emul_get_reg(fixture->target, TMP11X_REG_CFGR);

	zassert_equal(cfgr_val & TMP11X_CFGR_MODE, TMP11X_MODE_SHUTDOWN,
		      "MODE not set, returned value: 0x%04x", cfgr_val);
}

ZTEST_F(tmp11x, test_one_shot_mode)
{
	struct sensor_value dummy = {0};
	uint16_t cfgr_val;

	/* Start in shutdown, to not have the temp measured yet */
	zassert_ok(sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP,
				   SENSOR_ATTR_TMP11X_SHUTDOWN_MODE, &dummy));
	tmp11x_test_set_temp(fixture->target, 25000);

	zassert_ok(sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP,
				   SENSOR_ATTR_TMP11X_ONE_SHOT_MODE, &dummy));

	cfgr_val = tmp11x_emul_get_reg(fixture->target, TMP11X_REG_CFGR);

	zassert_equal(cfgr_val & TMP11X_CFGR_MODE, TMP11X_MODE_SHUTDOWN,
		      "MODE not back to shutdown, returned value: 0x%04x", cfgr_val);

	zassert_ok(sensor_sample_fetch(fixture->dev));
	zassert_ok(sensor_channel_get(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP, &dummy));
	zassert_equal(dummy.val1, 25, "Expected 25 C, got %d", dummy.val1);
}

ZTEST_F(tmp11x, test_fetch_in_shutdown_mode)
{
	struct sensor_value dummy = {0};

	tmp11x_test_set_temp(fixture->target, 20000);

	int ret = sensor_sample_fetch(fixture->dev);

	zassert_ok(ret);

	/* set the shutdown mode */
	ret = sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP,
			      SENSOR_ATTR_TMP11X_SHUTDOWN_MODE, &dummy);

	zassert_ok(ret);

	tmp11x_test_set_temp(fixture->target, 30000);
	ret = sensor_sample_fetch(fixture->dev);

	zassert_equal(ret, -EBUSY,
		      "Fetching should not work in shutdown mode. Expected -EBUSY, returned %d",
		      ret);
}

ZTEST_F(tmp11x, test_unsupported_attr)
{
	struct sensor_value sensor_val = {0};

	zassert_equal(-ENOTSUP,
		      sensor_attr_set(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP, SENSOR_ATTR_SLOPE_DUR,
				      &sensor_val),
		      "Expected -ENOTSUP for unsupported attr set");

	zassert_equal(-ENOTSUP,
		      sensor_attr_get(fixture->dev, SENSOR_CHAN_AMBIENT_TEMP, SENSOR_ATTR_SLOPE_DUR,
				      &sensor_val),
		      "Expected -ENOTSUP for unsupported attr get");
}
