/* ST Microelectronics LSM6DSV16X 6-axis IMU sensor driver
 *
 * Copyright (c) 2023 Google LLC
 * Copyright (c) 2024 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_LSM6DSV16X_DECODER_H_
#define ZEPHYR_DRIVERS_SENSOR_LSM6DSV16X_DECODER_H_

#include <stdint.h>
#include <zephyr/drivers/sensor.h>

/*
 * This macro converts the Accelerometer full-scale range value (which should be a power of 2) to
 * an index value used by the decoder. Note: this index is not the same as the RAW register value.
 */
#define LSM6DSV16X_ACCEL_FS_VAL_TO_FS_IDX(x) (__builtin_ctz(x) - 1)

struct lsm6dsv16x_decoder_header {
	uint64_t timestamp;
	uint8_t is_fifo: 1;
	uint8_t gyro_fs: 4;
	uint8_t accel_fs_idx: 3;
} __attribute__((__packed__));

struct lsm6dsv16x_fifo_data {
	struct lsm6dsv16x_decoder_header header;
	uint8_t int_status;
	uint16_t gyro_odr: 4;
	uint16_t accel_odr: 4;
	uint16_t fifo_count: 11;
	uint16_t reserved_1: 5;
	uint16_t gyro_batch_odr: 4;
	uint16_t accel_batch_odr: 4;
	uint16_t temp_batch_odr: 4;
	uint16_t sflp_batch_odr: 3;
	uint16_t reserved_2: 1;
#if defined(CONFIG_LSM6DSV16X_SENSORHUB)
	uint8_t num_ext_dev;
	uint8_t shub_ext[LSM6DSV16X_SHUB_MAX_NUM_TARGETS];
#endif
} __attribute__((__packed__));

#define LSM6DSV16X_CHANNEL_ACCEL_X BIT(0)
#define LSM6DSV16X_CHANNEL_ACCEL_Y BIT(1)
#define LSM6DSV16X_CHANNEL_ACCEL_Z BIT(2)
#define LSM6DSV16X_CHANNEL_ACCEL_XYZ                                                               \
	(LSM6DSV16X_CHANNEL_ACCEL_X | LSM6DSV16X_CHANNEL_ACCEL_Y | LSM6DSV16X_CHANNEL_ACCEL_Z)
#define LSM6DSV16X_CHANNEL_GYRO_X BIT(3)
#define LSM6DSV16X_CHANNEL_GYRO_Y BIT(4)
#define LSM6DSV16X_CHANNEL_GYRO_Z BIT(5)
#define LSM6DSV16X_CHANNEL_GYRO_XYZ                                                                \
	(LSM6DSV16X_CHANNEL_GYRO_X | LSM6DSV16X_CHANNEL_GYRO_Y | LSM6DSV16X_CHANNEL_GYRO_Z)
#define LSM6DSV16X_CHANNEL_TEMP BIT(6)
#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
#define LSM6DSV16X_CHANNEL_ALL                                                                     \
	(LSM6DSV16X_CHANNEL_ACCEL_XYZ | LSM6DSV16X_CHANNEL_GYRO_XYZ | LSM6DSV16X_CHANNEL_TEMP)
#else
#define LSM6DSV16X_CHANNEL_ALL (LSM6DSV16X_CHANNEL_ACCEL_XYZ | LSM6DSV16X_CHANNEL_GYRO_XYZ)
#endif

static inline uint8_t lsm6dsv16x_encode_channel(enum sensor_channel chan)
{
	switch (chan) {
	case SENSOR_CHAN_ACCEL_X:
		return LSM6DSV16X_CHANNEL_ACCEL_X;
	case SENSOR_CHAN_ACCEL_Y:
		return LSM6DSV16X_CHANNEL_ACCEL_Y;
	case SENSOR_CHAN_ACCEL_Z:
		return LSM6DSV16X_CHANNEL_ACCEL_Z;
	case SENSOR_CHAN_ACCEL_XYZ:
		return LSM6DSV16X_CHANNEL_ACCEL_XYZ;
	case SENSOR_CHAN_GYRO_X:
		return LSM6DSV16X_CHANNEL_GYRO_X;
	case SENSOR_CHAN_GYRO_Y:
		return LSM6DSV16X_CHANNEL_GYRO_Y;
	case SENSOR_CHAN_GYRO_Z:
		return LSM6DSV16X_CHANNEL_GYRO_Z;
	case SENSOR_CHAN_GYRO_XYZ:
		return LSM6DSV16X_CHANNEL_GYRO_XYZ;
#if defined(CONFIG_LSM6DSV16X_ENABLE_TEMP)
	case SENSOR_CHAN_DIE_TEMP:
		return LSM6DSV16X_CHANNEL_TEMP;
#endif
	case SENSOR_CHAN_ALL:
		return LSM6DSV16X_CHANNEL_ALL;
	default:
		return 0;
	}
}

struct lsm6dsv16x_rtio_data {
	struct lsm6dsv16x_decoder_header header;
	struct {
		uint8_t has_accel: 1; /* set if accel channel has data */
		uint8_t has_gyro: 1;  /* set if gyro channel has data */
		uint8_t has_temp: 1;  /* set if temp channel has data */
		uint8_t reserved: 5;
	}  __attribute__((__packed__));
	uint8_t channels;
	int16_t acc[3];
	int16_t gyro[3];
	int16_t temp;
};

int lsm6dsv16x_encode(const struct device *dev, const struct sensor_chan_spec *const channels,
		      const size_t num_channels, uint8_t *buf);

int lsm6dsv16x_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder);

#endif /* ZEPHYR_DRIVERS_SENSOR_LSM6DSV16X_DECODER_H_ */
