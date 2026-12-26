/* ST Microelectronics LIS2DU12 sensor decoder
 *
 * Copyright (c) 2026 Dotcom IoT LLP
 * Copyright (c) 2026 Milan Pipaliya <milan.pipaliya@dnkmail.in>
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "lis2du12.h"
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(LIS2DU12, CONFIG_SENSOR_LOG_LEVEL);

static const int8_t lis2du12_accel_shift[] = {
	5, /* FS_2G */
	6, /* FS_4G */
	7, /* FS_8G */
	8, /* FS_16G */
};

static int lis2du12_fs_to_idx(uint8_t accel_fs)
{
	switch (accel_fs) {
	case 2:
		return 0;
	case 4:
		return 1;
	case 8:
		return 2;
	case 16:
		return 3;
	default:
		return 0;
	}
}

static int lis2du12_decoder_get_frame_count(const uint8_t *buffer,
					    struct sensor_chan_spec chan_spec,
					    uint16_t *frame_count)
{
	ARG_UNUSED(buffer);

	if (chan_spec.chan_idx != 0) {
		return -ENOTSUP;
	}

	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_ACCEL_X:
	case SENSOR_CHAN_ACCEL_Y:
	case SENSOR_CHAN_ACCEL_Z:
	case SENSOR_CHAN_ACCEL_XYZ:
		*frame_count = 1;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int lis2du12_decoder_get_size_info(struct sensor_chan_spec chan_spec, size_t *base_size,
					  size_t *frame_size)
{
	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_ACCEL_X:
	case SENSOR_CHAN_ACCEL_Y:
	case SENSOR_CHAN_ACCEL_Z:
	case SENSOR_CHAN_ACCEL_XYZ:
		*base_size = sizeof(struct sensor_three_axis_data);
		*frame_size = sizeof(struct sensor_three_axis_sample_data);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static void lis2du12_convert_raw_to_q31(int16_t raw_val, uint8_t accel_fs, q31_t *out)
{
	int64_t sensitivity = (int64_t)accel_fs * GAIN_UNIT_XL / 2;
	int8_t shift = lis2du12_accel_shift[lis2du12_fs_to_idx(accel_fs)];
	int64_t micro_ms2 = (int64_t)raw_val * sensitivity * SENSOR_G / 1000000LL;

	*out = (q31_t)((micro_ms2 * (1LL << (31 - shift))) / 1000000LL);
}

static int lis2du12_decoder_decode(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
				   uint32_t *fit, uint16_t max_count, void *data_out)
{
	const struct lis2du12_encoded_data *edata = (const struct lis2du12_encoded_data *)buffer;
	struct sensor_three_axis_data *out = (struct sensor_three_axis_data *)data_out;

	if (*fit != 0) {
		return 0;
	}

	if (max_count == 0 || chan_spec.chan_idx != 0) {
		return -EINVAL;
	}

	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_ACCEL_X:
	case SENSOR_CHAN_ACCEL_Y:
	case SENSOR_CHAN_ACCEL_Z:
	case SENSOR_CHAN_ACCEL_XYZ:
		out->header.base_timestamp_ns = edata->header.timestamp;
		out->header.reading_count = 1;
		out->readings[0].timestamp_delta = 0;
		out->shift = lis2du12_accel_shift[lis2du12_fs_to_idx(edata->header.accel_fs)];

		lis2du12_convert_raw_to_q31((int16_t)sys_le16_to_cpu(edata->acc[0]),
					    edata->header.accel_fs, &out->readings[0].x);
		lis2du12_convert_raw_to_q31((int16_t)sys_le16_to_cpu(edata->acc[1]),
					    edata->header.accel_fs, &out->readings[0].y);
		lis2du12_convert_raw_to_q31((int16_t)sys_le16_to_cpu(edata->acc[2]),
					    edata->header.accel_fs, &out->readings[0].z);

		*fit = 1;
		return 1;
	default:
		return -EINVAL;
	}
}

#define LIS2DU12_DECODER_API                                                                       \
	{                                                                                          \
		.get_frame_count = lis2du12_decoder_get_frame_count,                               \
		.get_size_info = lis2du12_decoder_get_size_info,                                   \
		.decode = lis2du12_decoder_decode,                                                 \
	}

SENSOR_DECODER_API_DT_DEFINE() = LIS2DU12_DECODER_API;

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT st_mis2du12
SENSOR_DECODER_API_DT_DEFINE() = LIS2DU12_DECODER_API;
#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT st_lis2du12

int lis2du12_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);
	*decoder = &SENSOR_DECODER_NAME();

	return 0;
}
