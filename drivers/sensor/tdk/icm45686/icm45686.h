/*
 * Copyright (c) 2022 Intel Corporation
 * Copyright (c) 2025 Croxel Inc.
 * Copyright (c) 2025 CogniPilot Foundation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_ICM45686_H_
#define ZEPHYR_DRIVERS_SENSOR_ICM45686_H_

#include <stdint.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dt-bindings/sensor/icm45686.h>
#include <zephyr/rtio/rtio.h>
#if DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(invensense_icm45686, i3c)
#include <zephyr/drivers/i3c.h>
#endif

#include "icm45686_bus.h"

#include "icm456xx_h/imu/inv_imu.h"
#include "imu/inv_imu_driver.h"
#ifdef CONFIG_TDK_APEX
#include "imu/inv_imu_edmp.h"
#endif

struct icm45686_encoded_payload {
	union {
		uint8_t buf[14];
		int16_t readings[7];
		struct {
			struct {
				int16_t x;
				int16_t y;
				int16_t z;
			} accel;
			struct {
				int16_t x;
				int16_t y;
				int16_t z;
			} gyro;
			int16_t temp;
		} __attribute__((__packed__));
	};
};

struct icm45686_encoded_fifo_payload {
	union {
		uint8_t buf[20];
		struct {
			uint8_t header;
			struct {
				int16_t x;
				int16_t y;
				int16_t z;
			} accel;
			struct {
				int16_t x;
				int16_t y;
				int16_t z;
			} gyro;
			int16_t temp;
			uint16_t timestamp;
			struct {
				uint8_t gyro_x: 4;
				uint8_t accel_x: 4;
				uint8_t gyro_y: 4;
				uint8_t accel_y: 4;
				uint8_t gyro_z: 4;
				uint8_t accel_z: 4;
			} lsb;
		} __attribute__((__packed__));
	};
};

struct icm45686_encoded_header {
	uint64_t timestamp;
	uint8_t accel_fs: 4;
	uint8_t gyro_fs: 4;
	uint8_t events: 3;
	uint8_t channels: 7;
	uint16_t fifo_count;
	uint8_t accel_odr;
	uint8_t gyro_odr;
};

/** Encoded buffer of a single sample: one-shot reads and data-ready events */
struct icm45686_encoded_data {
	struct icm45686_encoded_header header;
	struct icm45686_encoded_payload payload;
};

/** Encoded buffer of a FIFO read: the header is followed by header.fifo_count frames */
struct icm45686_encoded_fifo_data {
	struct icm45686_encoded_header header;
	struct icm45686_encoded_fifo_payload fifo_payload[];
};

/* The stream code sizes its buffers as the header plus the data that follows it */
BUILD_ASSERT(offsetof(struct icm45686_encoded_data, payload) ==
		     sizeof(struct icm45686_encoded_header),
	     "The sample must follow the header without padding");
BUILD_ASSERT(offsetof(struct icm45686_encoded_fifo_data, fifo_payload) ==
		     sizeof(struct icm45686_encoded_header),
	     "The FIFO frames must follow the header without padding");

struct icm45686_triggers {
	struct gpio_callback cb;
	const struct device *dev;
	struct k_mutex lock;
	struct {
		const struct sensor_trigger *trigger;
		sensor_trigger_handler_t handler;
	} entry;
#if defined(CONFIG_ICM45686_TRIGGER_OWN_THREAD)
	K_KERNEL_STACK_MEMBER(thread_stack, CONFIG_ICM45686_THREAD_STACK_SIZE);
	struct k_thread thread;
	struct k_sem sem;
#elif defined(CONFIG_ICM45686_TRIGGER_GLOBAL_THREAD)
	struct k_work work;
#endif
};

struct icm45686_stream {
	struct gpio_callback cb;
	const struct device *dev;
	struct rtio_iodev_sqe *iodev_sqe;
	atomic_t state;
	struct {
		struct {
			bool drdy: 1;
			bool fifo_ths: 1;
			bool fifo_full: 1;
		} enabled;
		struct {
			enum sensor_stream_data_opt drdy;
			enum sensor_stream_data_opt fifo_ths;
			enum sensor_stream_data_opt fifo_full;
		} opt;
		bool drdy: 1;
		bool fifo_ths: 1;
		bool fifo_full: 1;
	} settings;
	struct {
		uint64_t timestamp;
		uint8_t int_status;
		struct {
			bool drdy: 1;
			bool fifo_ths: 1;
			bool fifo_full: 1;
		} events;
	} data;
	/* Counts of interrupts dropped by each ignore path, summarized at
	 * most once per report interval. Per-instance so a multi-device
	 * system attributes and rate-limits each sensor independently.
	 */
	struct {
		atomic_t busy_ignored;
		atomic_t no_submission_ignored;
		int64_t report_deadline;
	} ignore_stats;
};

struct icm45686_data {
	struct icm45686_bus bus;
	/** Single-shot encoded data instance to support fetch/get API */
	struct icm45686_encoded_data edata;
#if defined(CONFIG_ICM45686_TRIGGER)
	struct icm45686_triggers triggers;
#elif defined(CONFIG_ICM45686_STREAM)
	struct icm45686_stream stream;
#endif /* CONFIG_ICM45686_TRIGGER */
	inv_imu_device_t driver;
	uint8_t dmp_odr_hz;
	uint64_t pedometer_cnt;
	uint8_t pedometer_activity;
	uint8_t pedometer_cadence;
	uint8_t apex_status;
};

struct icm45686_config {
	struct {
		struct {
			uint8_t pwr_mode: 2;
			uint8_t fs: 4;
			uint8_t odr: 4;
			uint8_t lpf: 3;
			bool aaf: 1;
		} accel;
		struct {
			uint8_t pwr_mode: 2;
			uint8_t fs: 4;
			uint8_t odr: 4;
			uint8_t lpf: 3;
			bool aaf: 1;
		} gyro;
		uint16_t fifo_watermark;
		bool fifo_watermark_equals: 1;
	} settings;
	struct gpio_dt_spec int_gpio;
	uint8_t apex;
	uint8_t whoami;
};

static inline void icm45686_accel_ms(uint8_t fs, int32_t in, bool high_res, int32_t *out_ms,
				     int32_t *out_ums)
{
	int64_t sensitivity;
	uint64_t full_scale_range_lsb = high_res ? 524288 : 32768;

	switch (fs) {
	case ICM45686_DT_ACCEL_FS_32:
		sensitivity = full_scale_range_lsb / 32;
		break;
	case ICM45686_DT_ACCEL_FS_16:
		sensitivity = full_scale_range_lsb / 16;
		break;
	case ICM45686_DT_ACCEL_FS_8:
		sensitivity = full_scale_range_lsb / 8;
		break;
	case ICM45686_DT_ACCEL_FS_4:
		sensitivity = full_scale_range_lsb / 4;
		break;
	case ICM45686_DT_ACCEL_FS_2:
		sensitivity = full_scale_range_lsb / 2;
		break;
	default:
		CODE_UNREACHABLE;
	}

	/* Convert to micrometers/s^2 */
	int64_t in_ms = in * SENSOR_G;

	/* meters/s^2 whole values */
	*out_ms = in_ms / (sensitivity * 1000000LL);

	/* micrometers/s^2 */
	*out_ums = (in_ms - (*out_ms * sensitivity * 1000000LL)) / sensitivity;
}

static inline void icm45686_gyro_rads(uint8_t fs, int32_t in, bool high_res, int32_t *out_rads,
				      int32_t *out_urads)
{
	int64_t full_scale_mdps;
	int64_t full_scale_range_lsb = high_res ? 524288 : 32768;

	switch (fs) {
	case ICM45686_DT_GYRO_FS_4000:
		full_scale_mdps = 4000000;
		break;
	case ICM45686_DT_GYRO_FS_2000:
		full_scale_mdps = 2000000;
		break;
	case ICM45686_DT_GYRO_FS_1000:
		full_scale_mdps = 1000000;
		break;
	case ICM45686_DT_GYRO_FS_500:
		full_scale_mdps = 500000;
		break;
	case ICM45686_DT_GYRO_FS_250:
		full_scale_mdps = 250000;
		break;
	case ICM45686_DT_GYRO_FS_125:
		full_scale_mdps = 125000;
		break;
	case ICM45686_DT_GYRO_FS_62_5:
		full_scale_mdps = 62500;
		break;
	case ICM45686_DT_GYRO_FS_31_25:
		full_scale_mdps = 31250;
		break;
	case ICM45686_DT_GYRO_FS_15_625:
		full_scale_mdps = 15625;
		break;
	default:
		CODE_UNREACHABLE;
	}

	/* in * full scale / LSB range, in microrad/s (SENSOR_PI is pi * 10^6) */
	int64_t in_urads =
		(int64_t)in * full_scale_mdps * SENSOR_PI / (180LL * 1000LL * full_scale_range_lsb);

	*out_rads = in_urads / 1000000LL;
	*out_urads = in_urads % 1000000LL;
}

/* The configured measuring range: a full-scale count, converted like the samples */
static inline void icm45686_accel_reg_to_fs(uint8_t fs, struct sensor_value *out)
{
	icm45686_accel_ms(fs, INT16_MAX + 1, false, &out->val1, &out->val2);
}

static inline void icm45686_gyro_reg_to_fs(uint8_t fs, struct sensor_value *out)
{
	icm45686_gyro_rads(fs, INT16_MAX + 1, false, &out->val1, &out->val2);
}

static inline void icm45686_temp_c(int32_t in, int32_t *out_c, uint32_t *out_uc)
{
	int64_t sensitivity = 13248; /* value equivalent for x100 1c */

	/* Offset by 25 degrees Celsius */
	int64_t in100 = (in * 100) + (25 * sensitivity);

	/* Whole celsius */
	*out_c = in100 / sensitivity;

	/* Micro celsius */
	*out_uc = ((in100 - (*out_c) * sensitivity) * INT64_C(1000000)) / sensitivity;
}

#ifdef CONFIG_TDK_APEX

#define ICM45686_APEX_STATUS_MASK_TILT       BIT(0)
#define ICM45686_APEX_STATUS_MASK_SMD        BIT(1)
#define ICM45686_APEX_STATUS_MASK_WOM_X      BIT(2)
#define ICM45686_APEX_STATUS_MASK_WOM_Y      BIT(3)
#define ICM45686_APEX_STATUS_MASK_WOM_Z      BIT(4)
#define ICM45686_APEX_STATUS_MASK_TAP        BIT(5)
#define ICM45686_APEX_STATUS_MASK_DOUBLE_TAP BIT(6)

#define DEFAULT_WOM_THS_MG 52 >> 2

int icm45686_apex_enable(inv_imu_device_t *s);
int icm45686_apex_fetch_from_dmp(const struct device *dev);
void icm45686_apex_pedometer_cadence_convert(struct sensor_value *val, uint8_t raw_val,
					     uint8_t dmp_odr_hz);
int icm45686_apex_enable_pedometer(const struct device *dev, inv_imu_device_t *s);
int icm45686_apex_enable_tilt(inv_imu_device_t *s);
int icm45686_apex_enable_smd(inv_imu_device_t *s);
int icm45686_apex_enable_wom(inv_imu_device_t *s);
#endif

#endif /* ZEPHYR_DRIVERS_SENSOR_ICM45686_H_ */
