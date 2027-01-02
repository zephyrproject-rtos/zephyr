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

SENSOR_DT_READ_IODEV(single_all_iodev, DT_NODELABEL(mlx_single), {SENSOR_CHAN_ALL, 0});
SENSOR_DT_READ_IODEV(single_obj2_iodev, DT_NODELABEL(mlx_single),
		     {SENSOR_CHAN_MLX90614_OBJECT_TEMP_2, 0});
SENSOR_DT_READ_IODEV(single_press_iodev, DT_NODELABEL(mlx_single), {SENSOR_CHAN_PRESS, 0});
SENSOR_DT_READ_IODEV(single_idx1_iodev, DT_NODELABEL(mlx_single), {SENSOR_CHAN_AMBIENT_TEMP, 1});
SENSOR_DT_READ_IODEV(dual_obj_iodev, DT_NODELABEL(mlx_dual), {SENSOR_CHAN_AMBIENT_TEMP, 0},
		     {SENSOR_CHAN_MLX90614_OBJECT_TEMP_2, 0});

/*
 * The completion is posted before the work queue thread frees its SQE, so
 * back-to-back reads need a second SQE while the previous one is released.
 */
RTIO_DEFINE(mlx_rtio, 2, 2);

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

static struct sensor_chan_spec spec(uint16_t chan_type, uint16_t chan_idx)
{
	return (struct sensor_chan_spec){chan_type, chan_idx};
}

/* Decode one channel of a read buffer, in micro degrees Celsius */
static int32_t decode_micro_c(const uint8_t *buf, uint16_t chan_type)
{
	const struct sensor_decoder_api *decoder;
	struct sensor_q31_data out;
	uint32_t fit = 0;

	zassert_ok(sensor_get_decoder(single, &decoder));
	zassert_equal(decoder->decode(buf, spec(chan_type, 0), &fit, 1, &out), 1);
	zassert_equal(out.header.reading_count, 1);

	/* A buffer holds a single frame */
	zassert_equal(decoder->decode(buf, spec(chan_type, 0), &fit, 1, &out), 0);

	return (int32_t)((int64_t)out.readings[0].temperature * 1000000 /
			 (int64_t)BIT64(31 - out.shift));
}

/* Same datasheet examples as test_conversion, through read and decode */
ZTEST(mlx90614, test_read_decode)
{
	uint8_t buf[32] __aligned(8);

	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x3af7);
	mlx90614_emul_set_ram(single_emul, RAM_TA, 0x4dc4);
	zassert_ok(sensor_read(&single_all_iodev, &mlx_rtio, buf, sizeof(buf)));
	zassert_within(decode_micro_c(buf, SENSOR_CHAN_AMBIENT_TEMP), 28750000, 1);
	zassert_within(decode_micro_c(buf, SENSOR_CHAN_DIE_TEMP), 125010000, 1);

	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x7fff);
	mlx90614_emul_set_ram(single_emul, RAM_TA, 0x2de4);
	zassert_ok(sensor_read(&single_all_iodev, &mlx_rtio, buf, sizeof(buf)));
	zassert_within(decode_micro_c(buf, SENSOR_CHAN_AMBIENT_TEMP), 382190000, 1);
	zassert_within(decode_micro_c(buf, SENSOR_CHAN_DIE_TEMP), -38190000, 1);

	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x0000);
	zassert_ok(sensor_read(&single_all_iodev, &mlx_rtio, buf, sizeof(buf)));
	zassert_within(decode_micro_c(buf, SENSOR_CHAN_AMBIENT_TEMP), -273150000, 1);
}

ZTEST(mlx90614, test_read_decode_dual_zone)
{
	const struct sensor_decoder_api *decoder;
	struct sensor_q31_data out;
	uint8_t buf[32] __aligned(8);
	uint16_t frame_count;
	uint32_t fit = 0;

	mlx90614_emul_set_ram(dual_emul, RAM_TOBJ1, 0x3af7);
	mlx90614_emul_set_ram(dual_emul, RAM_TOBJ2, 0x3af8);
	zassert_ok(sensor_read(&dual_obj_iodev, &mlx_rtio, buf, sizeof(buf)));
	zassert_within(decode_micro_c(buf, SENSOR_CHAN_AMBIENT_TEMP), 28750000, 1);
	zassert_within(decode_micro_c(buf, SENSOR_CHAN_MLX90614_OBJECT_TEMP_2), 28770000, 1);

	/* The die temperature was not requested, so it is not in the buffer */
	zassert_ok(sensor_get_decoder(dual, &decoder));
	zassert_ok(decoder->get_frame_count(buf, spec(SENSOR_CHAN_DIE_TEMP, 0), &frame_count));
	zassert_equal(frame_count, 0);
	zassert_equal(decoder->decode(buf, spec(SENSOR_CHAN_DIE_TEMP, 0), &fit, 1, &out), -ENODATA);

	/* Single zone parts have no second object temperature */
	zassert_ok(sensor_read(&single_all_iodev, &mlx_rtio, buf, sizeof(buf)));
	zassert_ok(decoder->get_frame_count(buf, spec(SENSOR_CHAN_MLX90614_OBJECT_TEMP_2, 0),
					    &frame_count));
	zassert_equal(frame_count, 0);
	zassert_equal(sensor_read(&single_obj2_iodev, &mlx_rtio, buf, sizeof(buf)), -ENOTSUP);
}

ZTEST(mlx90614, test_read_errors)
{
	uint8_t buf[32] __aligned(8);

	zassert_equal(sensor_read(&single_press_iodev, &mlx_rtio, buf, sizeof(buf)), -ENOTSUP);
	zassert_equal(sensor_read(&single_idx1_iodev, &mlx_rtio, buf, sizeof(buf)), -ENOTSUP);

	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x8000 | 0x3af7);
	zassert_equal(sensor_read(&single_all_iodev, &mlx_rtio, buf, sizeof(buf)), -EIO);

	mlx90614_emul_set_ram(single_emul, RAM_TOBJ1, 0x3af7);
	mlx90614_emul_corrupt_pec(single_emul, true);
	zassert_equal(sensor_read(&single_all_iodev, &mlx_rtio, buf, sizeof(buf)), -EIO);
}

ZTEST(mlx90614, test_decoder_channels)
{
	const struct sensor_decoder_api *decoder;
	struct sensor_q31_data out;
	uint8_t buf[32] __aligned(8);
	size_t base_size;
	size_t frame_size;
	uint16_t frame_count;
	uint32_t fit = 0;

	zassert_ok(sensor_get_decoder(single, &decoder));
	zassert_equal_ptr(decoder, SENSOR_DECODER_DT_GET(DT_NODELABEL(mlx_single)));
	zassert_ok(sensor_read(&single_all_iodev, &mlx_rtio, buf, sizeof(buf)));

	zassert_ok(decoder->get_frame_count(buf, spec(SENSOR_CHAN_DIE_TEMP, 0), &frame_count));
	zassert_equal(frame_count, 1);
	zassert_equal(decoder->get_frame_count(buf, spec(SENSOR_CHAN_PRESS, 0), &frame_count),
		      -ENOTSUP);
	zassert_equal(
		decoder->get_frame_count(buf, spec(SENSOR_CHAN_AMBIENT_TEMP, 1), &frame_count),
		-ENOTSUP);

	zassert_ok(decoder->get_size_info(spec(SENSOR_CHAN_MLX90614_OBJECT_TEMP_2, 0), &base_size,
					  &frame_size));
	zassert_equal(base_size, sizeof(struct sensor_q31_data));
	zassert_equal(frame_size, sizeof(struct sensor_q31_sample_data));
	zassert_equal(decoder->get_size_info(spec(SENSOR_CHAN_PRESS, 0), &base_size, &frame_size),
		      -ENOTSUP);

	zassert_equal(decoder->decode(buf, spec(SENSOR_CHAN_PRESS, 0), &fit, 1, &out), -EINVAL);
	zassert_equal(decoder->decode(buf, spec(SENSOR_CHAN_AMBIENT_TEMP, 0), &fit, 0, &out),
		      -EINVAL);
}

ZTEST_SUITE(mlx90614, NULL, NULL, before, NULL, NULL);
