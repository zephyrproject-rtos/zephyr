/*
 * Copyright (c) 2026 Google LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/dt-bindings/sensor/lsm6dsv16x.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "lsm6dsv16x.h"
#include "lsm6dsv16x_decoder.h"

#define CANARY_BYTE 0xA5U
#define CANARY_SIZE 32U

static const struct sensor_decoder_api *decoder;

static void *lsm6dsv16x_decoder_setup(void)
{
	int rc = lsm6dsv16x_get_decoder(NULL, &decoder);

	zassert_ok(rc);
	zassert_not_null(decoder);
	return NULL;
}

struct guarded_q31_single {
	struct sensor_q31_data data;
	uint8_t canary[CANARY_SIZE];
};

struct guarded_q31_two {
	uint8_t raw[sizeof(struct sensor_q31_data) + sizeof(struct sensor_q31_sample_data)];
	uint8_t canary[CANARY_SIZE];
};

struct three_axis_two {
	uint8_t raw[sizeof(struct sensor_three_axis_data) +
		    sizeof(struct sensor_three_axis_sample_data)];
};

static void assert_canary_intact(const uint8_t *canary, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		zassert_equal(canary[i], CANARY_BYTE,
			      "Canary overwritten at offset %zu (got 0x%02x)", i, canary[i]);
	}
}

ZTEST(lsm6dsv16x_decoder, test_get_size_info)
{
	static const enum sensor_channel scalar_chans[] = {
		SENSOR_CHAN_ACCEL_X, SENSOR_CHAN_ACCEL_Y, SENSOR_CHAN_ACCEL_Z,
		SENSOR_CHAN_GYRO_X,  SENSOR_CHAN_GYRO_Y,  SENSOR_CHAN_GYRO_Z,
	};
	static const enum sensor_channel xyz_chans[] = {
		SENSOR_CHAN_ACCEL_XYZ,
		SENSOR_CHAN_GYRO_XYZ,
	};
	size_t base_size = 0;
	size_t frame_size = 0;
	int rc;

	for (size_t i = 0; i < ARRAY_SIZE(scalar_chans); i++) {
		struct sensor_chan_spec spec = {.chan_type = scalar_chans[i], .chan_idx = 0};

		rc = decoder->get_size_info(spec, &base_size, &frame_size);
		zassert_ok(rc);
		zassert_equal(base_size, sizeof(struct sensor_q31_data));
		zassert_equal(frame_size, sizeof(struct sensor_q31_sample_data));
	}

	for (size_t i = 0; i < ARRAY_SIZE(xyz_chans); i++) {
		struct sensor_chan_spec spec = {.chan_type = xyz_chans[i], .chan_idx = 0};

		rc = decoder->get_size_info(spec, &base_size, &frame_size);
		zassert_ok(rc);
		zassert_equal(base_size, sizeof(struct sensor_three_axis_data));
		zassert_equal(frame_size, sizeof(struct sensor_three_axis_sample_data));
	}

	rc = decoder->get_size_info(
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_DIE_TEMP, .chan_idx = 0},
		&base_size, &frame_size);
	if (IS_ENABLED(CONFIG_LSM6DSV16X_ENABLE_TEMP)) {
		zassert_ok(rc);
		zassert_equal(base_size, sizeof(struct sensor_q31_data));
		zassert_equal(frame_size, sizeof(struct sensor_q31_sample_data));
	} else {
		zassert_equal(rc, -ENOTSUP);
	}

	rc = decoder->get_size_info(
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ALL, .chan_idx = 0}, &base_size,
		&frame_size);
	zassert_equal(rc, -ENOTSUP);
}

ZTEST(lsm6dsv16x_decoder, test_sample_get_frame_count)
{
	struct lsm6dsv16x_rtio_data rdata = {
		.header = {.is_fifo = false},
		.has_accel = 1,
		.has_gyro = 1,
		.channels = LSM6DSV16X_CHANNEL_ACCEL_Y | LSM6DSV16X_CHANNEL_GYRO_Z,
	};
	uint16_t count;
	int rc;

	count = 0xbeef;
	rc = decoder->get_frame_count(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_Y, .chan_idx = 0}, &count);
	zassert_ok(rc);
	zassert_equal(count, 1);

	count = 0xbeef;
	rc = decoder->get_frame_count(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_X, .chan_idx = 0}, &count);
	zassert_equal(rc, -ENODATA);
	zassert_equal(count, 0);

	count = 0xbeef;
	rc = decoder->get_frame_count(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_XYZ, .chan_idx = 0},
		&count);
	zassert_equal(rc, -ENODATA);
	zassert_equal(count, 0);

	count = 0xbeef;
	rc = decoder->get_frame_count(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_GYRO_Z, .chan_idx = 0}, &count);
	zassert_ok(rc);
	zassert_equal(count, 1);

	/* SENSOR_CHAN_ALL must always return -ENOTSUP with *frame_count = 0 */
	rdata.channels = LSM6DSV16X_CHANNEL_ALL;
	count = 0xbeef;
	rc = decoder->get_frame_count(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ALL, .chan_idx = 0}, &count);
	zassert_equal(rc, -ENOTSUP);
	zassert_equal(count, 0);

	/* Unsupported channel and non-zero chan_idx must return -ENOTSUP with *frame_count = 0 */
	count = 0xbeef;
	rc = decoder->get_frame_count(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_PRESS, .chan_idx = 0}, &count);
	zassert_equal(rc, -ENOTSUP);
	zassert_equal(count, 0);

	count = 0xbeef;
	rc = decoder->get_frame_count(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_X, .chan_idx = 1}, &count);
	zassert_equal(rc, -ENOTSUP);
	zassert_equal(count, 0);

	/* DIE_TEMP depends on CONFIG_LSM6DSV16X_ENABLE_TEMP */
	count = 0xbeef;
	rc = decoder->get_frame_count(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_DIE_TEMP, .chan_idx = 0},
		&count);
	if (IS_ENABLED(CONFIG_LSM6DSV16X_ENABLE_TEMP)) {
		zassert_ok(rc);
		zassert_equal(count, 1);
	} else {
		zassert_equal(rc, -ENOTSUP);
		zassert_equal(count, 0);
	}
}

ZTEST(lsm6dsv16x_decoder, test_sample_decode_single_axis_and_xyz)
{
	struct lsm6dsv16x_rtio_data rdata = {
		.header.timestamp = 123456789ULL,
		.header.is_fifo = false,
		.header.accel_fs_idx = LSM6DSV16X_ACCEL_FS_VAL_TO_FS_IDX(4),
		.header.gyro_fs = LSM6DSV16X_DT_FS_500DPS,
		.has_accel = 1,
		.has_gyro = 1,
		.channels = LSM6DSV16X_CHANNEL_ALL,
		.acc = {1000, -2000, 3000},
		.gyro = {-400, 500, -600},
	};
	struct sensor_three_axis_data xyz = {0};
	struct guarded_q31_single scalar;
	uint32_t fit;
	int rc;

	fit = 0;
	rc = decoder->decode(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_XYZ, .chan_idx = 0}, &fit,
		1, &xyz);
	zassert_equal(rc, 1);

	for (int axis = 0; axis < 3; axis++) {
		memset(&scalar, 0, sizeof(scalar));
		memset(scalar.canary, CANARY_BYTE, sizeof(scalar.canary));
		fit = 0;
		rc = decoder->decode((const uint8_t *)&rdata,
				     (struct sensor_chan_spec){
					     .chan_type = SENSOR_CHAN_ACCEL_X + axis,
					     .chan_idx = 0,
				     },
				     &fit, 1, &scalar.data);
		zassert_equal(rc, 1);
		zassert_equal(scalar.data.header.base_timestamp_ns, rdata.header.timestamp);
		zassert_equal(scalar.data.header.reading_count, 1);
		zassert_equal(scalar.data.shift, xyz.shift);
		zassert_equal(scalar.data.readings[0].value, xyz.readings[0].values[axis]);
		assert_canary_intact(scalar.canary, sizeof(scalar.canary));
	}

	memset(&xyz, 0, sizeof(xyz));
	fit = 0;
	rc = decoder->decode(
		(const uint8_t *)&rdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_GYRO_XYZ, .chan_idx = 0}, &fit,
		1, &xyz);
	zassert_equal(rc, 1);

	for (int axis = 0; axis < 3; axis++) {
		memset(&scalar, 0, sizeof(scalar));
		memset(scalar.canary, CANARY_BYTE, sizeof(scalar.canary));
		fit = 0;
		rc = decoder->decode((const uint8_t *)&rdata,
				     (struct sensor_chan_spec){
					     .chan_type = SENSOR_CHAN_GYRO_X + axis,
					     .chan_idx = 0,
				     },
				     &fit, 1, &scalar.data);
		zassert_equal(rc, 1);
		zassert_equal(scalar.data.header.base_timestamp_ns, rdata.header.timestamp);
		zassert_equal(scalar.data.header.reading_count, 1);
		zassert_equal(scalar.data.shift, xyz.shift);
		zassert_equal(scalar.data.readings[0].value, xyz.readings[0].values[axis]);
		assert_canary_intact(scalar.canary, sizeof(scalar.canary));
	}
}

#ifdef CONFIG_LSM6DSV16X_STREAM
static void append_fifo_entry(uint8_t *dst, uint8_t tag, int16_t x, int16_t y, int16_t z)
{
	dst[0] = tag << 3;
	sys_put_le16((uint16_t)x, &dst[1]);
	sys_put_le16((uint16_t)y, &dst[3]);
	sys_put_le16((uint16_t)z, &dst[5]);
}

ZTEST(lsm6dsv16x_decoder, test_fifo_decode_single_axis_no_oob)
{
	uint8_t fifo_buf[sizeof(struct lsm6dsv16x_fifo_data) + 4 * LSM6DSV16X_FIFO_ITEM_LEN];
	struct lsm6dsv16x_fifo_data *fdata = (struct lsm6dsv16x_fifo_data *)fifo_buf;
	uint8_t *payload = fifo_buf + sizeof(struct lsm6dsv16x_fifo_data);
	struct three_axis_two xyz_buf;
	struct sensor_three_axis_data *xyz = (struct sensor_three_axis_data *)xyz_buf.raw;
	struct guarded_q31_two scalar_buf;
	struct sensor_q31_data *scalar = (struct sensor_q31_data *)scalar_buf.raw;
	uint16_t frame_count;
	uint32_t fit;
	int rc;

	memset(fifo_buf, 0, sizeof(fifo_buf));
	fdata->header.timestamp = 500000000ULL;
	fdata->header.is_fifo = true;
	fdata->header.accel_fs_idx = LSM6DSV16X_ACCEL_FS_VAL_TO_FS_IDX(4);
	fdata->header.gyro_fs = LSM6DSV16X_DT_FS_500DPS;
	fdata->fifo_count = 4;
	fdata->accel_batch_odr = LSM6DSVXXX_DT_XL_BATCHED_AT_60Hz;
	fdata->gyro_batch_odr = LSM6DSVXXX_DT_GY_BATCHED_AT_60Hz;

	append_fifo_entry(&payload[0 * LSM6DSV16X_FIFO_ITEM_LEN], LSM6DSV16X_XL_NC_TAG, 111, -222,
			  333);
	append_fifo_entry(&payload[1 * LSM6DSV16X_FIFO_ITEM_LEN], LSM6DSV16X_GY_NC_TAG, -444, 555,
			  -666);
	append_fifo_entry(&payload[2 * LSM6DSV16X_FIFO_ITEM_LEN], LSM6DSV16X_XL_NC_TAG, 777, -888,
			  999);
	append_fifo_entry(&payload[3 * LSM6DSV16X_FIFO_ITEM_LEN], LSM6DSV16X_GY_NC_TAG, -123, 456,
			  -789);

	/* Verify FIFO frame counts and SENSOR_CHAN_ALL rejection */
	frame_count = 0xbeef;
	rc = decoder->get_frame_count(
		fifo_buf, (struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ALL, .chan_idx = 0},
		&frame_count);
	zassert_equal(rc, -ENOTSUP);
	zassert_equal(frame_count, 0);

	frame_count = 0;
	rc = decoder->get_frame_count(
		fifo_buf,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_Y, .chan_idx = 0},
		&frame_count);
	zassert_ok(rc);
	zassert_equal(frame_count, 2);

	/* Decode ACCEL_XYZ reference, then each single axis into exact scalar buffer + canary */
	memset(&xyz_buf, 0, sizeof(xyz_buf));
	fit = 0;
	rc = decoder->decode(
		fifo_buf,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_XYZ, .chan_idx = 0}, &fit,
		2, xyz);
	zassert_equal(rc, 2);

	for (int axis = 0; axis < 3; axis++) {
		memset(&scalar_buf, 0, sizeof(scalar_buf));
		memset(scalar_buf.canary, CANARY_BYTE, sizeof(scalar_buf.canary));
		fit = 0;
		rc = decoder->decode(fifo_buf,
				     (struct sensor_chan_spec){
					     .chan_type = SENSOR_CHAN_ACCEL_X + axis,
					     .chan_idx = 0,
				     },
				     &fit, 2, scalar);
		zassert_equal(rc, 2);
		zassert_equal(scalar->shift, xyz->shift);
		zassert_equal(scalar->header.base_timestamp_ns, xyz->header.base_timestamp_ns);
		for (int s = 0; s < 2; s++) {
			zassert_equal(scalar->readings[s].timestamp_delta,
				      xyz->readings[s].timestamp_delta);
			zassert_equal(scalar->readings[s].value, xyz->readings[s].values[axis]);
		}
		assert_canary_intact(scalar_buf.canary, sizeof(scalar_buf.canary));
	}

	/* Decode GYRO_XYZ reference, then each single axis into exact scalar buffer + canary */
	memset(&xyz_buf, 0, sizeof(xyz_buf));
	fit = 0;
	rc = decoder->decode(
		fifo_buf,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_GYRO_XYZ, .chan_idx = 0}, &fit,
		2, xyz);
	zassert_equal(rc, 2);

	for (int axis = 0; axis < 3; axis++) {
		memset(&scalar_buf, 0, sizeof(scalar_buf));
		memset(scalar_buf.canary, CANARY_BYTE, sizeof(scalar_buf.canary));
		fit = 0;
		rc = decoder->decode(fifo_buf,
				     (struct sensor_chan_spec){
					     .chan_type = SENSOR_CHAN_GYRO_X + axis,
					     .chan_idx = 0,
				     },
				     &fit, 2, scalar);
		zassert_equal(rc, 2);
		zassert_equal(scalar->shift, xyz->shift);
		zassert_equal(scalar->header.base_timestamp_ns, xyz->header.base_timestamp_ns);
		for (int s = 0; s < 2; s++) {
			zassert_equal(scalar->readings[s].timestamp_delta,
				      xyz->readings[s].timestamp_delta);
			zassert_equal(scalar->readings[s].value, xyz->readings[s].values[axis]);
		}
		assert_canary_intact(scalar_buf.canary, sizeof(scalar_buf.canary));
	}
}

ZTEST(lsm6dsv16x_decoder, test_fifo_get_frame_count_empty_channel)
{
	uint8_t fifo_buf[sizeof(struct lsm6dsv16x_fifo_data) + 2 * LSM6DSV16X_FIFO_ITEM_LEN];
	struct lsm6dsv16x_fifo_data *fdata = (struct lsm6dsv16x_fifo_data *)fifo_buf;
	uint8_t *payload = fifo_buf + sizeof(struct lsm6dsv16x_fifo_data);
	struct sensor_three_axis_data xyz = {0};
	uint16_t frame_count;
	uint32_t fit;
	int rc;

	/* Accel-only FIFO batch: gyro, temp, and SFLP channels have 0 frames */
	memset(fifo_buf, 0, sizeof(fifo_buf));
	fdata->header.timestamp = 500000000ULL;
	fdata->header.is_fifo = true;
	fdata->header.accel_fs_idx = LSM6DSV16X_ACCEL_FS_VAL_TO_FS_IDX(4);
	fdata->header.gyro_fs = LSM6DSV16X_DT_FS_500DPS;
	fdata->fifo_count = 2;
	fdata->accel_batch_odr = LSM6DSVXXX_DT_XL_BATCHED_AT_60Hz;
	fdata->gyro_batch_odr = LSM6DSVXXX_DT_GY_BATCHED_AT_60Hz;

	append_fifo_entry(&payload[0 * LSM6DSV16X_FIFO_ITEM_LEN], LSM6DSV16X_XL_NC_TAG, 10, 20, 30);
	append_fifo_entry(&payload[1 * LSM6DSV16X_FIFO_ITEM_LEN], LSM6DSV16X_XL_NC_TAG, 40, 50, 60);

	frame_count = 0xbeef;
	rc = decoder->get_frame_count(
		fifo_buf,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_XYZ, .chan_idx = 0},
		&frame_count);
	zassert_ok(rc);
	zassert_equal(frame_count, 2);

	/* Supported channels absent from the batch must return 0 with *frame_count = 0 */
	static const enum sensor_channel empty_chans[] = {
		SENSOR_CHAN_GYRO_X,         SENSOR_CHAN_GYRO_XYZ,  SENSOR_CHAN_GAME_ROTATION_VECTOR,
		SENSOR_CHAN_GRAVITY_VECTOR, SENSOR_CHAN_GBIAS_XYZ,
	};

	for (size_t i = 0; i < ARRAY_SIZE(empty_chans); i++) {
		frame_count = 0xbeef;
		rc = decoder->get_frame_count(
			fifo_buf,
			(struct sensor_chan_spec){.chan_type = empty_chans[i], .chan_idx = 0},
			&frame_count);
		zassert_ok(rc);
		zassert_equal(frame_count, 0);
	}

	/* Decoding an empty supported channel returns 0 without mutating base_timestamp_ns */
	fit = 0;
	xyz.header.base_timestamp_ns = 0x11223344ULL;
	rc = decoder->decode(
		fifo_buf,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_GYRO_XYZ, .chan_idx = 0}, &fit,
		1, &xyz);
	zassert_equal(rc, 0);
	zassert_equal(xyz.header.base_timestamp_ns, 0x11223344ULL);

	/* DIE_TEMP returns 0 (count 0) when enabled, or -ENOTSUP (count 0) when disabled */
	frame_count = 0xbeef;
	rc = decoder->get_frame_count(
		fifo_buf,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_DIE_TEMP, .chan_idx = 0},
		&frame_count);
	if (IS_ENABLED(CONFIG_LSM6DSV16X_ENABLE_TEMP)) {
		struct sensor_q31_data scalar = {0};

		zassert_ok(rc);
		zassert_equal(frame_count, 0);

		fit = 0;
		rc = decoder->decode(
			fifo_buf,
			(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_DIE_TEMP, .chan_idx = 0},
			&fit, 1, &scalar);
		zassert_equal(rc, 0);
	} else {
		zassert_equal(rc, -ENOTSUP);
		zassert_equal(frame_count, 0);
	}

	/* Completely empty FIFO batch returns 0 with *frame_count = 0 for supported channels */
	fdata->fifo_count = 0;
	frame_count = 0xbeef;
	rc = decoder->get_frame_count(
		fifo_buf,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_XYZ, .chan_idx = 0},
		&frame_count);
	zassert_ok(rc);
	zassert_equal(frame_count, 0);

	/* Unsupported channel still returns -ENOTSUP with *frame_count = 0 */
	frame_count = 0xbeef;
	rc = decoder->get_frame_count(
		fifo_buf, (struct sensor_chan_spec){.chan_type = SENSOR_CHAN_LIGHT, .chan_idx = 0},
		&frame_count);
	zassert_equal(rc, -ENOTSUP);
	zassert_equal(frame_count, 0);
}
#else
ZTEST(lsm6dsv16x_decoder, test_fifo_get_frame_count_no_stream)
{
	struct lsm6dsv16x_fifo_data fdata = {
		.header = {.is_fifo = true},
	};
	uint16_t frame_count = 0xbeef;
	int rc;

	rc = decoder->get_frame_count(
		(const uint8_t *)&fdata,
		(struct sensor_chan_spec){.chan_type = SENSOR_CHAN_ACCEL_XYZ, .chan_idx = 0},
		&frame_count);
	zassert_equal(rc, -ENOTSUP);
	zassert_equal(frame_count, 0);
}
#endif /* CONFIG_LSM6DSV16X_STREAM */

ZTEST_SUITE(lsm6dsv16x_decoder, NULL, lsm6dsv16x_decoder_setup, NULL, NULL, NULL);
