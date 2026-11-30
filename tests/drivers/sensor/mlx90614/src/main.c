/*
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/mlx90614.h>
#include <zephyr/ztest.h>

#include "mlx90614_emul.h"

#define RAM_TA    0x06
#define RAM_TOBJ1 0x07
#define RAM_TOBJ2 0x08

static const struct device *const single = DEVICE_DT_GET(DT_NODELABEL(mlx_single));
static const struct device *const dual = DEVICE_DT_GET(DT_NODELABEL(mlx_dual));
static const struct emul *const single_emul = EMUL_DT_GET(DT_NODELABEL(mlx_single));
static const struct emul *const dual_emul = EMUL_DT_GET(DT_NODELABEL(mlx_dual));

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	mlx90614_emul_corrupt_pec(single_emul, false);
	mlx90614_emul_corrupt_pec(dual_emul, false);
	mlx90614_emul_set_ram(single_emul, RAM_TA, 0x3a00);
	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x3a00);
	mlx90614_emul_set_ram(dual_emul, RAM_TA, 0x3a00);
	mlx90614_emul_set_ram(dual_emul, RAM_TOBJ1, 0x3a00);
	mlx90614_emul_set_ram(dual_emul, RAM_TOBJ2, 0x3a00);
}

static void expect(const struct device *dev, int chan, int32_t val1, int32_t val2)
{
	struct sensor_value val;

	zassert_ok(sensor_channel_get(dev, (enum sensor_channel)chan, &val));
	zassert_equal(val.val1, val1, "val1 %d != %d", val.val1, val1);
	zassert_equal(val.val2, val2, "val2 %d != %d", val.val2, val2);
}

ZTEST(mlx90614, test_ready)
{
	zassert_true(device_is_ready(single));
	zassert_true(device_is_ready(dual));
}

/* Figure 6 of the datasheet: SA 0x5A, RAM 0x07, data 0x3AD2 -> PEC 0x30 */
ZTEST(mlx90614, test_pec_reference)
{
	static const uint8_t frame[] = {0xb4, 0x07, 0xb5, 0xd2, 0x3a};

	zassert_equal(mlx90614_emul_pec(frame, sizeof(frame)), 0x30);
}

/* Conversion examples from datasheet section 4.1.8 */
ZTEST(mlx90614, test_conversion)
{
	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x3af7);
	mlx90614_emul_set_ram(single_emul, RAM_TA, 0x4dc4);
	zassert_ok(sensor_sample_fetch(single));
	expect(single, SENSOR_CHAN_AMBIENT_TEMP, 28, 750000);
	expect(single, SENSOR_CHAN_DIE_TEMP, 125, 10000);

	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x7fff);
	mlx90614_emul_set_ram(single_emul, RAM_TA, 0x2de4);
	zassert_ok(sensor_sample_fetch(single));
	expect(single, SENSOR_CHAN_AMBIENT_TEMP, 382, 190000);
	expect(single, SENSOR_CHAN_DIE_TEMP, -38, -190000);

	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x27ad);
	zassert_ok(sensor_sample_fetch_chan(single, SENSOR_CHAN_AMBIENT_TEMP));
	expect(single, SENSOR_CHAN_AMBIENT_TEMP, -70, -10000);
}

ZTEST(mlx90614, test_dual_zone)
{
	struct sensor_value val;

	mlx90614_emul_set_ram(dual_emul, RAM_TOBJ1, 0x3af7);
	mlx90614_emul_set_ram(dual_emul, RAM_TOBJ2, 0x3af8);
	zassert_ok(sensor_sample_fetch(dual));
	expect(dual, SENSOR_CHAN_AMBIENT_TEMP, 28, 750000);
	expect(dual, SENSOR_CHAN_MLX90614_OBJECT_TEMP_2, 28, 770000);

	zassert_equal(sensor_sample_fetch_chan(
			      single, (enum sensor_channel)SENSOR_CHAN_MLX90614_OBJECT_TEMP_2),
		      -ENOTSUP);
	zassert_equal(sensor_channel_get(single,
					 (enum sensor_channel)SENSOR_CHAN_MLX90614_OBJECT_TEMP_2,
					 &val),
		      -ENOTSUP);
	zassert_equal(sensor_sample_fetch_chan(single, SENSOR_CHAN_PRESS), -ENOTSUP);
}

ZTEST(mlx90614, test_error_flag)
{
	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x8000 | 0x3af7);
	zassert_equal(sensor_sample_fetch(single), -EIO);
	/* The die temperature is still readable on its own */
	zassert_ok(sensor_sample_fetch_chan(single, SENSOR_CHAN_DIE_TEMP));
}

ZTEST(mlx90614, test_bad_pec)
{
	mlx90614_emul_corrupt_pec(single_emul, true);
	zassert_equal(sensor_sample_fetch(single), -EIO);
	mlx90614_emul_corrupt_pec(single_emul, false);
	zassert_ok(sensor_sample_fetch(single));
}

ZTEST_SUITE(mlx90614, NULL, NULL, before, NULL, NULL);
