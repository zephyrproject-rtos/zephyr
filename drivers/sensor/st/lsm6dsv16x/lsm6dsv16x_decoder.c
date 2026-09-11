/* ST Microelectronics LSM6DSV16X 6-axis IMU sensor driver
 *
 * Copyright (c) 2023 Google LLC
 * Copyright (c) 2024 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "lsm6dsv16x.h"
#include "lsm6dsv16x_decoder.h"
#include <zephyr/dt-bindings/sensor/lsm6dsv16x.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LSM6DSV16X_DECODER, CONFIG_SENSOR_LOG_LEVEL);

#ifdef CONFIG_LSM6DSV16X_STREAM
static const uint32_t accel_period_ns[] = {
	[LSM6DSVXXX_DT_XL_BATCHED_AT_1Hz875] = UINT32_C(1000000000000) / 1875,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_7Hz5] = UINT32_C(1000000000000) / 7500,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_15Hz] = UINT32_C(1000000000) / 15,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_30Hz] = UINT32_C(1000000000) / 30,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_60Hz] = UINT32_C(1000000000) / 60,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_120Hz] = UINT32_C(1000000000) / 120,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_240Hz] = UINT32_C(1000000000) / 240,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_480Hz] = UINT32_C(1000000000) / 480,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_960Hz] = UINT32_C(1000000000) / 960,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_1920Hz] = UINT32_C(1000000000) / 1920,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_3840Hz] = UINT32_C(1000000000) / 3840,
	[LSM6DSVXXX_DT_XL_BATCHED_AT_7680Hz] = UINT32_C(1000000000) / 7680,
};

static const uint32_t gyro_period_ns[] = {
	[LSM6DSVXXX_DT_GY_BATCHED_AT_1Hz875] = UINT32_C(1000000000000) / 1875,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_7Hz5] = UINT32_C(1000000000000) / 7500,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_15Hz] = UINT32_C(1000000000) / 15,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_30Hz] = UINT32_C(1000000000) / 30,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_60Hz] = UINT32_C(1000000000) / 60,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_120Hz] = UINT32_C(1000000000) / 120,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_240Hz] = UINT32_C(1000000000) / 240,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_480Hz] = UINT32_C(1000000000) / 480,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_960Hz] = UINT32_C(1000000000) / 960,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_1920Hz] = UINT32_C(1000000000) / 1920,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_3840Hz] = UINT32_C(1000000000) / 3840,
	[LSM6DSVXXX_DT_GY_BATCHED_AT_7680Hz] = UINT32_C(1000000000) / 7680,
};

#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
static const uint32_t temp_period_ns[] = {
	[LSM6DSVXXX_DT_TEMP_BATCHED_AT_1Hz875] = UINT32_C(1000000000000) / 1875,
	[LSM6DSVXXX_DT_TEMP_BATCHED_AT_15Hz] = UINT32_C(1000000000) / 15,
	[LSM6DSVXXX_DT_TEMP_BATCHED_AT_60Hz] = UINT32_C(1000000000) / 60,
};
#endif

static const uint32_t sflp_period_ns[] = {
	[LSM6DSVXXX_DT_SFLP_ODR_AT_15Hz] = UINT32_C(1000000000) / 15,
	[LSM6DSVXXX_DT_SFLP_ODR_AT_30Hz] = UINT32_C(1000000000) / 30,
	[LSM6DSVXXX_DT_SFLP_ODR_AT_60Hz] = UINT32_C(1000000000) / 60,
	[LSM6DSVXXX_DT_SFLP_ODR_AT_120Hz] = UINT32_C(1000000000) / 120,
	[LSM6DSVXXX_DT_SFLP_ODR_AT_240Hz] = UINT32_C(1000000000) / 240,
	[LSM6DSVXXX_DT_SFLP_ODR_AT_480Hz] = UINT32_C(1000000000) / 480,
};
#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
static const uint32_t magn_period_ns = UINT32_C(1000000000) / 10;
static const uint32_t baro_period_ns = UINT32_C(1000000000) / 10;
#endif
#endif /* CONFIG_LSM6DSV16X_STREAM */

/*
 * Expand val to q31_t according to its range; this is achieved multiplying by 2^31/2^range.
 */
#define Q31_SHIFT_VAL(val, range) \
	(q31_t) (roundf((val) * ((int64_t)1 << (31 - (range)))))

/*
 * Expand micro_val (a generic micro unit) to q31_t according to its range; this is achieved
 * multiplying by 2^31/2^range. Then transform it to val.
 */
#define Q31_SHIFT_MICROVAL(micro_val, range) \
	(q31_t) ((int64_t)(micro_val) * ((int64_t)1 << (31 - (range))) / 1000000LL)

/*
 * Expand milli_Pa to q31_t according to its range; this is achieved
 * multiplying by 2^31/2^range. Then transform it to kPa.
 */
#define Q31_SHIFT_KPA_VAL(milli_pa, range) \
	(q31_t) ((int64_t)(milli_pa) * ((int64_t)1 << (31 - (range))) / 1000000LL)

/* bit range for Accelerometer for a given accel_fs_idx value */
static const int8_t accel_range[] = {
	/* LSM6DSV16X_DT_FS_2G */
	5,
	/* LSM6DSV16X_DT_FS_4G / LSM6DSV32X_DT_FS_4G*/
	6,
	/* LSM6DSV16X_DT_FS_8G / LSM6DSV32X_DT_FS_8G */
	7,
	/* LSM6DSV16X_DT_FS_16G / LSM6DSV32X_DT_FS_16G */
	8,
	/* LSM6DSV32X_DT_FS_32G */
	9,
};

/* bit range for Gyroscope for a given fs */
static const int8_t gyro_range[] = {
	[LSM6DSV16X_DT_FS_125DPS] = 2,
	[LSM6DSV16X_DT_FS_250DPS] = 3,
	[LSM6DSV16X_DT_FS_500DPS] = 4,
	[LSM6DSV16X_DT_FS_1000DPS] = 5,
	[LSM6DSV16X_DT_FS_2000DPS] = 6,
	[LSM6DSV16X_DT_FS_4000DPS] = 7,
};

#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
/* bit range for Temperature sensor */
static const int8_t temp_range = 9;

/* transform temperature LSB into micro-Celsius */
#define SENSOR_TEMP_UCELSIUS(t_lsb) \
	(int64_t) (25000000LL + (((int64_t)(t_lsb) * 1000000LL) / 256LL))

#endif

#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
/* transform barometer LSB into milli-Pascal */
#define SENSOR_PRESS_MPA(p_lsb) \
	((int64_t)p_lsb * 100000 / 4096.0f)

#endif

/* Calculate scaling factor to transform micro-g/LSB unit into micro-ms2/LSB */
#define SENSOR_SCALE_UG_TO_UMS2(ug_lsb)	\
	(int32_t)((ug_lsb) * SENSOR_G / 1000000LL)

/*
 * Accelerometer scaling factors table for a given accel_fs_idx value
 * GAIN_UNIT_XL is expressed in ug/LSB.
 */
static const int32_t accel_scaler[] = {
	/* LSM6DSV16X_DT_FS_2G */
	SENSOR_SCALE_UG_TO_UMS2(GAIN_UNIT_XL),
	/* LSM6DSV16X_DT_FS_4G / LSM6DSV32X_DT_FS_4G */
	SENSOR_SCALE_UG_TO_UMS2(2 * GAIN_UNIT_XL),
	/* LSM6DSV16X_DT_FS_8G / LSM6DSV32X_DT_FS_8G*/
	SENSOR_SCALE_UG_TO_UMS2(4 * GAIN_UNIT_XL),
	/* LSM6DSV16X_DT_FS_16G / LSM6DSV32X_DT_FS_16G */
	SENSOR_SCALE_UG_TO_UMS2(8 * GAIN_UNIT_XL),
	/* LSM6DSV32X_DT_FS_32G */
	SENSOR_SCALE_UG_TO_UMS2(16 * GAIN_UNIT_XL),
};

/* Calculate scaling factor to transform micro-dps/LSB unit into micro-rads/LSB */
#define SENSOR_SCALE_UDPS_TO_URADS(udps_lsb) \
	(int32_t)(((udps_lsb) * SENSOR_PI / 180LL) / 1000000LL)

/*
 * Accelerometer scaling factors table (indexed by full scale)
 * GAIN_UNIT_G is expressed in udps/LSB.
 */
static const int32_t gyro_scaler[] = {
	[LSM6DSV16X_DT_FS_125DPS] = SENSOR_SCALE_UDPS_TO_URADS(GAIN_UNIT_G),
	[LSM6DSV16X_DT_FS_250DPS] = SENSOR_SCALE_UDPS_TO_URADS(2 * GAIN_UNIT_G),
	[LSM6DSV16X_DT_FS_500DPS] = SENSOR_SCALE_UDPS_TO_URADS(4 * GAIN_UNIT_G),
	[LSM6DSV16X_DT_FS_1000DPS] = SENSOR_SCALE_UDPS_TO_URADS(8 * GAIN_UNIT_G),
	[LSM6DSV16X_DT_FS_2000DPS] = SENSOR_SCALE_UDPS_TO_URADS(16 * GAIN_UNIT_G),
	[LSM6DSV16X_DT_FS_4000DPS] = SENSOR_SCALE_UDPS_TO_URADS(32 * GAIN_UNIT_G),
};

#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
static const int32_t magn_scaler = 1500; /* uGauss/LSB */
#endif

static int lsm6dsv16x_decoder_get_frame_count(const uint8_t *buffer,
					      struct sensor_chan_spec chan_spec,
					      uint16_t *frame_count)
{
	struct lsm6dsv16x_fifo_data *data = (struct lsm6dsv16x_fifo_data *)buffer;
	struct lsm6dsv16x_rtio_data *rdata = (struct lsm6dsv16x_rtio_data *)buffer;
	const struct lsm6dsv16x_decoder_header *header = &data->header;

	if (chan_spec.chan_idx != 0) {
		return -ENOTSUP;
	}

	if (!header->is_fifo) {
		switch (chan_spec.chan_type) {
		case SENSOR_CHAN_ACCEL_X:
		case SENSOR_CHAN_ACCEL_Y:
		case SENSOR_CHAN_ACCEL_Z:
		case SENSOR_CHAN_ACCEL_XYZ:
			*frame_count = rdata->has_accel ? 1 : 0;
			return 0;

		case SENSOR_CHAN_GYRO_X:
		case SENSOR_CHAN_GYRO_Y:
		case SENSOR_CHAN_GYRO_Z:
		case SENSOR_CHAN_GYRO_XYZ:
			*frame_count = rdata->has_gyro ? 1 : 0;
			return 0;

		case SENSOR_CHAN_DIE_TEMP:
			*frame_count = rdata->has_temp ? 1 : 0;
			return 0;

		default:
			*frame_count = 0;
			return -ENOTSUP;
		}

		return 0;
	}

#ifdef CONFIG_LSM6DSV16X_STREAM
	const struct lsm6dsv16x_fifo_data *edata = (const struct lsm6dsv16x_fifo_data *)buffer;
	const uint8_t *buffer_end;
	uint8_t fifo_tag;
	uint16_t tot_accel_fifo_words = 0, tot_gyro_fifo_words = 0;
	uint16_t tot_sflp_gbias = 0, tot_sflp_gravity = 0, tot_sflp_game_rotation = 0;
#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
	uint16_t tot_magn_fifo_words = 0;
	uint16_t tot_baro_fifo_words = 0;
#endif /* CONFIG_LSM6DSV16X_SENSORHUB */

#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
	uint16_t tot_temp_fifo_words = 0;
#endif

	buffer += sizeof(struct lsm6dsv16x_fifo_data);
	buffer_end = buffer + LSM6DSV16X_FIFO_SIZE(edata->fifo_count);

	/* count total FIFO word for each tag */
	while (buffer < buffer_end) {
		fifo_tag = (buffer[0] >> 3);

		switch (fifo_tag) {
		case LSM6DSV16X_XL_NC_TAG:
			tot_accel_fifo_words++;
			break;
		case LSM6DSV16X_GY_NC_TAG:
			tot_gyro_fifo_words++;
			break;
#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
		case LSM6DSV16X_TEMPERATURE_TAG:
			tot_temp_fifo_words++;
			break;
#endif
		case LSM6DSV16X_SFLP_GYROSCOPE_BIAS_TAG:
			tot_sflp_gbias++;
			break;
		case LSM6DSV16X_SFLP_GRAVITY_VECTOR_TAG:
			tot_sflp_gravity++;
			break;
		case LSM6DSV16X_SFLP_GAME_ROTATION_VECTOR_TAG:
			tot_sflp_game_rotation++;
			break;
#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
		case LSM6DSV16X_SENSORHUB_SLAVE1_TAG:
		case LSM6DSV16X_SENSORHUB_SLAVE2_TAG:
		case LSM6DSV16X_SENSORHUB_SLAVE3_TAG: {
			uint8_t k = fifo_tag - LSM6DSV16X_SENSORHUB_SLAVE1_TAG;
			enum sensor_channel ctype = SENSOR_CHAN_COMMON_COUNT;

			if (k < edata->num_ext_dev) {
				ctype = lsm6dsv16x_shub_type(edata->shub_ext[k]);
			}

			switch (ctype) {
			case SENSOR_CHAN_MAGN_XYZ:
				tot_magn_fifo_words++;
				break;
			case SENSOR_CHAN_PRESS:
				tot_baro_fifo_words++;
				break;
			default:
				break;
			}
			break;
		}
#endif /* CONFIG_LSM6DSV16X_SENSORHUB */
		default:
			break;
		}

		buffer += LSM6DSV16X_FIFO_ITEM_LEN;
	}

	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_ACCEL_X:
	case SENSOR_CHAN_ACCEL_Y:
	case SENSOR_CHAN_ACCEL_Z:
	case SENSOR_CHAN_ACCEL_XYZ:
		*frame_count = tot_accel_fifo_words;
		break;

	case SENSOR_CHAN_GYRO_X:
	case SENSOR_CHAN_GYRO_Y:
	case SENSOR_CHAN_GYRO_Z:
	case SENSOR_CHAN_GYRO_XYZ:
		*frame_count = tot_gyro_fifo_words;
		break;

#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
	case SENSOR_CHAN_DIE_TEMP:
		*frame_count = tot_temp_fifo_words;
		break;
#endif
	case SENSOR_CHAN_GAME_ROTATION_VECTOR:
		*frame_count = tot_sflp_game_rotation;
		break;
	case SENSOR_CHAN_GRAVITY_VECTOR:
		*frame_count = tot_sflp_gravity;
		break;
	case SENSOR_CHAN_GBIAS_XYZ:
		*frame_count = tot_sflp_gbias;
		break;
#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
	case SENSOR_CHAN_MAGN_XYZ:
		*frame_count = tot_magn_fifo_words;
		break;
	case SENSOR_CHAN_PRESS:
		*frame_count = tot_baro_fifo_words;
		break;
#endif /* CONFIG_LSM6DSV16X_SENSORHUB */
	default:
		*frame_count = 0;
		break;
	}
#endif

	return 0;
}

#ifdef CONFIG_LSM6DSV16X_STREAM
static int lsm6dsv16x_decode_fifo(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
				  uint32_t *fit, uint16_t max_count, void *data_out)
{
	const struct lsm6dsv16x_fifo_data *edata = (const struct lsm6dsv16x_fifo_data *)buffer;
	const uint8_t *buffer_end;
	const struct lsm6dsv16x_decoder_header *header = &edata->header;
	int count = 0;
	uint8_t fifo_tag;
	uint16_t xl_count = 0, gy_count = 0;
	uint16_t tot_chan_fifo_words = 0;

#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
	uint16_t temp_count = 0;
#endif
#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
	uint16_t magn_count = 0;
	uint16_t baro_count = 0;
#endif
	uint16_t game_rot_count = 0, gravity_count = 0, gbias_count = 0;
	int ret;

	/* count total FIFO word for each tag */
	ret = lsm6dsv16x_decoder_get_frame_count(buffer, chan_spec, &tot_chan_fifo_words);
	if (ret < 0) {
		return 0;
	}

	buffer += sizeof(struct lsm6dsv16x_fifo_data);
	buffer_end = buffer + LSM6DSV16X_FIFO_SIZE(edata->fifo_count);

	/*
	 * Timestamp in header is set when FIFO threshold is reached, so
	 * set time baseline going back in past according to total number
	 * of FIFO word for each type.
	 */
	if (SENSOR_CHANNEL_IS_ACCEL(chan_spec.chan_type)) {
		((struct sensor_data_header *)data_out)->base_timestamp_ns =
			edata->header.timestamp -
			(tot_chan_fifo_words - 1) * accel_period_ns[edata->accel_batch_odr];
	} else if (SENSOR_CHANNEL_IS_GYRO(chan_spec.chan_type)) {
		((struct sensor_data_header *)data_out)->base_timestamp_ns =
			edata->header.timestamp -
			(tot_chan_fifo_words - 1) * gyro_period_ns[edata->gyro_batch_odr];
#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
	} else if (chan_spec.chan_type == SENSOR_CHAN_DIE_TEMP) {
		((struct sensor_data_header *)data_out)->base_timestamp_ns =
			edata->header.timestamp -
			(tot_chan_fifo_words - 1) * temp_period_ns[edata->temp_batch_odr];
#endif
#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
	} else if (chan_spec.chan_type == SENSOR_CHAN_MAGN_XYZ) {
		((struct sensor_data_header *)data_out)->base_timestamp_ns =
			edata->header.timestamp - (tot_chan_fifo_words - 1) * magn_period_ns;
	} else if (chan_spec.chan_type == SENSOR_CHAN_PRESS) {
		((struct sensor_data_header *)data_out)->base_timestamp_ns =
			edata->header.timestamp - (tot_chan_fifo_words - 1) * baro_period_ns;
#endif
	} else if (chan_spec.chan_type == SENSOR_CHAN_GRAVITY_VECTOR ||
		   chan_spec.chan_type == SENSOR_CHAN_GAME_ROTATION_VECTOR ||
		   chan_spec.chan_type == SENSOR_CHAN_GBIAS_XYZ) {
		((struct sensor_data_header *)data_out)->base_timestamp_ns =
			edata->header.timestamp -
			(tot_chan_fifo_words - 1) * sflp_period_ns[edata->sflp_batch_odr];
	}

	while (count < max_count && buffer < buffer_end) {
		const uint8_t *frame_end = buffer;
		uint8_t skip_frame;

		skip_frame = 0;
		frame_end += LSM6DSV16X_FIFO_ITEM_LEN;

		fifo_tag = (buffer[0] >> 3);

		switch (fifo_tag) {
		case LSM6DSV16X_XL_NC_TAG: {
			const int32_t scale = accel_scaler[header->accel_fs_idx];
			uint32_t ts_delta;
			int16_t raw[3];

			xl_count++;
			if ((uintptr_t)buffer < *fit) {
				/* This frame was already decoded, move on to the next frame */
				buffer = frame_end;
				continue;
			}

			if (!SENSOR_CHANNEL_IS_ACCEL(chan_spec.chan_type)) {
				buffer = frame_end;
				continue;
			}

			ts_delta = (xl_count - 1) * accel_period_ns[edata->accel_batch_odr];
			raw[0] = *(const int16_t *)&buffer[1];
			raw[1] = *(const int16_t *)&buffer[3];
			raw[2] = *(const int16_t *)&buffer[5];

			if (chan_spec.chan_type == SENSOR_CHAN_ACCEL_XYZ) {
				struct sensor_three_axis_data *out = data_out;

				out->readings[count].timestamp_delta = ts_delta;
				out->shift = accel_range[header->accel_fs_idx];
				out->readings[count].x =
					Q31_SHIFT_MICROVAL(scale * raw[0], out->shift);
				out->readings[count].y =
					Q31_SHIFT_MICROVAL(scale * raw[1], out->shift);
				out->readings[count].z =
					Q31_SHIFT_MICROVAL(scale * raw[2], out->shift);
			} else {
				struct sensor_q31_data *out = data_out;
				int axis = chan_spec.chan_type - SENSOR_CHAN_ACCEL_X;

				out->readings[count].timestamp_delta = ts_delta;
				out->shift = accel_range[header->accel_fs_idx];
				out->readings[count].value =
					Q31_SHIFT_MICROVAL(scale * raw[axis], out->shift);
			}
			break;
		}
		case LSM6DSV16X_GY_NC_TAG: {
			const int32_t scale = gyro_scaler[header->gyro_fs];
			uint32_t ts_delta;
			int16_t raw[3];

			gy_count++;
			if ((uintptr_t)buffer < *fit) {
				/* This frame was already decoded, move on to the next frame */
				buffer = frame_end;
				continue;
			}

			if (!SENSOR_CHANNEL_IS_GYRO(chan_spec.chan_type)) {
				buffer = frame_end;
				continue;
			}

			ts_delta = (gy_count - 1) * gyro_period_ns[edata->gyro_batch_odr];
			raw[0] = *(const int16_t *)&buffer[1];
			raw[1] = *(const int16_t *)&buffer[3];
			raw[2] = *(const int16_t *)&buffer[5];

			if (chan_spec.chan_type == SENSOR_CHAN_GYRO_XYZ) {
				struct sensor_three_axis_data *out = data_out;

				out->readings[count].timestamp_delta = ts_delta;
				out->shift = gyro_range[header->gyro_fs];
				out->readings[count].x =
					Q31_SHIFT_MICROVAL(scale * raw[0], out->shift);
				out->readings[count].y =
					Q31_SHIFT_MICROVAL(scale * raw[1], out->shift);
				out->readings[count].z =
					Q31_SHIFT_MICROVAL(scale * raw[2], out->shift);
			} else {
				struct sensor_q31_data *out = data_out;
				int axis = chan_spec.chan_type - SENSOR_CHAN_GYRO_X;

				out->readings[count].timestamp_delta = ts_delta;
				out->shift = gyro_range[header->gyro_fs];
				out->readings[count].value =
					Q31_SHIFT_MICROVAL(scale * raw[axis], out->shift);
			}
			break;
		}
#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
		case LSM6DSV16X_TEMPERATURE_TAG: {
			struct sensor_q31_data *out = data_out;
			int16_t t;
			int64_t t_uC;

			temp_count++;
			if ((uintptr_t)buffer < *fit) {
				/* This frame was already decoded, move on to the next frame */
				buffer = frame_end;
				continue;
			}

			if (chan_spec.chan_type != SENSOR_CHAN_DIE_TEMP) {
				buffer = frame_end;
				continue;
			}

			out->readings[count].timestamp_delta =
				(temp_count - 1) * temp_period_ns[edata->temp_batch_odr];

			t = *(int16_t *)&buffer[1];
			t_uC = SENSOR_TEMP_UCELSIUS(t);

			out->shift = temp_range;

			out->readings[count].temperature = Q31_SHIFT_MICROVAL(t_uC, out->shift);
			break;
		}
#endif
		case LSM6DSV16X_SFLP_GAME_ROTATION_VECTOR_TAG: {
			struct sensor_game_rotation_vector_data *out = data_out;
			union { float32_t f; uint32_t i; } x, y, z;
			float32_t w, sumsq;

			game_rot_count++;
			if ((uintptr_t)buffer < *fit) {
				/* This frame was already decoded, move on to the next frame */
				buffer = frame_end;
				continue;
			}

			if (chan_spec.chan_type != SENSOR_CHAN_GAME_ROTATION_VECTOR) {
				buffer = frame_end;
				continue;
			}

			out->readings[count].timestamp_delta =
				(game_rot_count - 1) * sflp_period_ns[edata->sflp_batch_odr];

			x.i = lsm6dsv16x_from_f16_to_f32(buffer[1] | (buffer[2] << 8));
			y.i = lsm6dsv16x_from_f16_to_f32(buffer[3] | (buffer[4] << 8));
			z.i = lsm6dsv16x_from_f16_to_f32(buffer[5] | (buffer[6] << 8));

			sumsq = powf(x.f, 2) + powf(y.f, 2) + powf(z.f, 2);

			/*
			 * Theoretically sumsq should never be greater than 1, but due to
			 * lack of precision it might happen. So, add a software correction
			 * which consists in normalizing the (x, y, z) vector.
			 */
			if (sumsq > 1.0f) {
				float n = sqrtf(sumsq);

				x.f /= n;
				y.f /= n;
				z.f /= n;
				sumsq = 1.0f;
			}

			/* unity vector quaternions */
			w = sqrtf(1.0f - sumsq);

			/*
			 * Quaternions are numbers between -1 and 1. So let's select the signed
			 * Q0.31 format (m = 0, n (fractional bits) == 31)
			 */
			out->shift = 0;

			out->readings[count].x = Q31_SHIFT_VAL(x.f, out->shift);
			out->readings[count].y = Q31_SHIFT_VAL(y.f, out->shift);
			out->readings[count].z = Q31_SHIFT_VAL(z.f, out->shift);
			out->readings[count].w = Q31_SHIFT_VAL(w, out->shift);

			break;
		}

		case LSM6DSV16X_SFLP_GYROSCOPE_BIAS_TAG: {
			struct sensor_three_axis_data *out = data_out;
			int16_t x, y, z;
			const int32_t scale = gyro_scaler[LSM6DSV16X_DT_FS_125DPS];

			gbias_count++;
			if ((uintptr_t)buffer < *fit) {
				/* This frame was already decoded, move on to the next frame */
				buffer = frame_end;
				continue;
			}

			if (chan_spec.chan_type != SENSOR_CHAN_GBIAS_XYZ) {
				buffer = frame_end;
				continue;
			}

			out->readings[count].timestamp_delta =
				(gbias_count - 1) * sflp_period_ns[edata->sflp_batch_odr];

			x = buffer[1] | (buffer[2] << 8);
			y = buffer[3] | (buffer[4] << 8);
			z = buffer[5] | (buffer[6] << 8);

			out->shift = gyro_range[LSM6DSV16X_DT_FS_125DPS];

			out->readings[count].x = Q31_SHIFT_MICROVAL(scale * x, out->shift);
			out->readings[count].y = Q31_SHIFT_MICROVAL(scale * y, out->shift);
			out->readings[count].z = Q31_SHIFT_MICROVAL(scale * z, out->shift);
			break;
		}

		case LSM6DSV16X_SFLP_GRAVITY_VECTOR_TAG: {
			struct sensor_three_axis_data *out = data_out;
			float32_t x, y, z;

			gravity_count++;
			if ((uintptr_t)buffer < *fit) {
				/* This frame was already decoded, move on to the next frame */
				buffer = frame_end;
				continue;
			}

			if (chan_spec.chan_type != SENSOR_CHAN_GRAVITY_VECTOR) {
				buffer = frame_end;
				continue;
			}

			out->readings[count].timestamp_delta =
				(gravity_count - 1) * sflp_period_ns[edata->sflp_batch_odr];

			x = lsm6dsv16x_from_sflp_to_mg(buffer[1] | (buffer[2] << 8));
			y = lsm6dsv16x_from_sflp_to_mg(buffer[3] | (buffer[4] << 8));
			z = lsm6dsv16x_from_sflp_to_mg(buffer[5] | (buffer[6] << 8));

			out->shift = 12;

			out->readings[count].x = Q31_SHIFT_VAL(x, out->shift);
			out->readings[count].y = Q31_SHIFT_VAL(y, out->shift);
			out->readings[count].z = Q31_SHIFT_VAL(z, out->shift);
			break;
		}

#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
		case LSM6DSV16X_SENSORHUB_SLAVE1_TAG:
		case LSM6DSV16X_SENSORHUB_SLAVE2_TAG:
		case LSM6DSV16X_SENSORHUB_SLAVE3_TAG: {
			uint8_t k = fifo_tag - LSM6DSV16X_SENSORHUB_SLAVE1_TAG;
			enum sensor_channel ctype = SENSOR_CHAN_COMMON_COUNT;

			if (k < edata->num_ext_dev) {
				ctype = lsm6dsv16x_shub_type(edata->shub_ext[k]);
			}

			if ((uintptr_t)buffer < *fit) {
				/* This frame was already decoded, move on to the next frame */
				buffer = frame_end;
				continue;
			}

			if (chan_spec.chan_type != ctype) {
				buffer = frame_end;
				continue;
			}

			switch (ctype) {
			case SENSOR_CHAN_MAGN_XYZ: {
				struct sensor_three_axis_data *out = data_out;
				int16_t x, y, z;
				const int32_t scale = magn_scaler;

				magn_count++;
				out->readings[count].timestamp_delta =
					(magn_count - 1) * magn_period_ns;

				x = *(const int16_t *)&buffer[1];
				y = *(const int16_t *)&buffer[3];
				z = *(const int16_t *)&buffer[5];

				out->shift = 9;

				out->readings[count].x = Q31_SHIFT_MICROVAL(scale * x, out->shift);
				out->readings[count].y = Q31_SHIFT_MICROVAL(scale * y, out->shift);
				out->readings[count].z = Q31_SHIFT_MICROVAL(scale * z, out->shift);
				break;
			}
			case SENSOR_CHAN_PRESS: {
				struct sensor_q31_data *out = data_out;
				int32_t baro;
				int64_t p_mPa;

				baro_count++;
				out->readings[count].timestamp_delta =
					(baro_count - 1) * baro_period_ns;

				baro = (int32_t)(buffer[3] << 16) | (buffer[2] << 8) | buffer[1];

				p_mPa = SENSOR_PRESS_MPA(baro);

				out->shift = 8;
				out->readings[count].pressure =
					Q31_SHIFT_KPA_VAL(p_mPa, out->shift);
				break;
			}
			default:
				return -EINVAL;
			}
			break;
		}
#endif /* CONFIG_LSM6DSV16X_SENSORHUB */

		default:
			/* skip unhandled FIFO tag */
			buffer = frame_end;
			LOG_DBG("unknown FIFO tag %02x", fifo_tag);
			continue;
		}

		buffer = frame_end;
		*fit = (uintptr_t)frame_end;
		count++;
	}

	return count;
}
#endif /* CONFIG_LSM6DSV16X_STREAM */

static int lsm6dsv16x_decode_sample(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
				    uint32_t *fit, uint16_t max_count, void *data_out)
{
	const struct lsm6dsv16x_rtio_data *edata = (const struct lsm6dsv16x_rtio_data *)buffer;
	const struct lsm6dsv16x_decoder_header *header = &edata->header;

	if (*fit != 0) {
		return 0;
	}
	if (max_count == 0 || chan_spec.chan_idx != 0) {
		return -EINVAL;
	}

	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_ACCEL_X:
	case SENSOR_CHAN_ACCEL_Y:
	case SENSOR_CHAN_ACCEL_Z: {
		const int32_t scale = accel_scaler[header->accel_fs_idx];
		int axis = chan_spec.chan_type - SENSOR_CHAN_ACCEL_X;

		if (edata->has_accel == 0) {
			return -ENODATA;
		}

		struct sensor_q31_data *out = data_out;

		out->header.base_timestamp_ns = edata->header.timestamp;
		out->header.reading_count = 1;
		out->shift = accel_range[header->accel_fs_idx];
		out->readings[0].value = Q31_SHIFT_MICROVAL(scale * edata->acc[axis], out->shift);
		*fit = 1;
		return 1;
	}
	case SENSOR_CHAN_ACCEL_XYZ: {
		const int32_t scale = accel_scaler[header->accel_fs_idx];

		if (edata->has_accel == 0) {
			return -ENODATA;
		}

		struct sensor_three_axis_data *out = data_out;

		out->header.base_timestamp_ns = edata->header.timestamp;
		out->header.reading_count = 1;

		out->shift = accel_range[header->accel_fs_idx];

		out->readings[0].x = Q31_SHIFT_MICROVAL(scale * edata->acc[0], out->shift);
		out->readings[0].y = Q31_SHIFT_MICROVAL(scale * edata->acc[1], out->shift);
		out->readings[0].z = Q31_SHIFT_MICROVAL(scale * edata->acc[2], out->shift);
		*fit = 1;
		return 1;
	}
	case SENSOR_CHAN_GYRO_X:
	case SENSOR_CHAN_GYRO_Y:
	case SENSOR_CHAN_GYRO_Z: {
		const int32_t scale = gyro_scaler[header->gyro_fs];
		int axis = chan_spec.chan_type - SENSOR_CHAN_GYRO_X;

		if (edata->has_gyro == 0) {
			return -ENODATA;
		}

		struct sensor_q31_data *out = data_out;

		out->header.base_timestamp_ns = edata->header.timestamp;
		out->header.reading_count = 1;
		out->shift = gyro_range[header->gyro_fs];
		out->readings[0].value = Q31_SHIFT_MICROVAL(scale * edata->gyro[axis], out->shift);
		*fit = 1;
		return 1;
	}
	case SENSOR_CHAN_GYRO_XYZ: {
		const int32_t scale = gyro_scaler[header->gyro_fs];

		if (edata->has_gyro == 0) {
			return -ENODATA;
		}

		struct sensor_three_axis_data *out = data_out;

		out->header.base_timestamp_ns = edata->header.timestamp;
		out->header.reading_count = 1;

		out->shift = gyro_range[header->gyro_fs];

		out->readings[0].x = Q31_SHIFT_MICROVAL(scale * edata->gyro[0], out->shift);
		out->readings[0].y = Q31_SHIFT_MICROVAL(scale * edata->gyro[1], out->shift);
		out->readings[0].z = Q31_SHIFT_MICROVAL(scale * edata->gyro[2], out->shift);
		*fit = 1;
		return 1;
	}
#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
	case SENSOR_CHAN_DIE_TEMP: {
		int64_t t_uC;

		if (edata->has_temp == 0) {
			return -ENODATA;
		}

		struct sensor_q31_data *out = data_out;

		out->header.base_timestamp_ns = edata->header.timestamp;
		out->header.reading_count = 1;

		out->shift = temp_range;

		/* transform temperature LSB into micro-Celsius */
		t_uC = SENSOR_TEMP_UCELSIUS(edata->temp);

		out->readings[0].temperature = Q31_SHIFT_MICROVAL(t_uC, out->shift);
		*fit = 1;
		return 1;
	}
#endif
	default:
		return -EINVAL;
	}
}

static int lsm6dsv16x_decoder_decode(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
				     uint32_t *fit, uint16_t max_count, void *data_out)
{
#ifdef CONFIG_LSM6DSV16X_STREAM
	const struct lsm6dsv16x_decoder_header *header =
		(const struct lsm6dsv16x_decoder_header *)buffer;

	if (header->is_fifo) {
		return lsm6dsv16x_decode_fifo(buffer, chan_spec, fit, max_count, data_out);
	}
#endif

	return lsm6dsv16x_decode_sample(buffer, chan_spec, fit, max_count, data_out);
}

static int lsm6dsv16x_decoder_get_size_info(struct sensor_chan_spec chan_spec, size_t *base_size,
					    size_t *frame_size)
{
	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_ACCEL_X:
	case SENSOR_CHAN_ACCEL_Y:
	case SENSOR_CHAN_ACCEL_Z:
	case SENSOR_CHAN_GYRO_X:
	case SENSOR_CHAN_GYRO_Y:
	case SENSOR_CHAN_GYRO_Z:
#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
	case SENSOR_CHAN_DIE_TEMP:
#endif
		*base_size = sizeof(struct sensor_q31_data);
		*frame_size = sizeof(struct sensor_q31_sample_data);
		return 0;
	case SENSOR_CHAN_ACCEL_XYZ:
	case SENSOR_CHAN_GYRO_XYZ:
		*base_size = sizeof(struct sensor_three_axis_data);
		*frame_size = sizeof(struct sensor_three_axis_sample_data);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static bool lsm6dsv16x_decoder_has_trigger(const uint8_t *buffer, enum sensor_trigger_type trigger)
{
	return false;
}

SENSOR_DECODER_API_DT_DEFINE() = {
	.get_frame_count = lsm6dsv16x_decoder_get_frame_count,
	.get_size_info = lsm6dsv16x_decoder_get_size_info,
	.decode = lsm6dsv16x_decoder_decode,
	.has_trigger = lsm6dsv16x_decoder_has_trigger,
};

int lsm6dsv16x_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);
	*decoder = &SENSOR_DECODER_NAME();

	return 0;
}
