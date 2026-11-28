/* ST Microelectronics LIS2DU12 / MIS2DU12 3-axis accelerometer sensor driver
 *
 * Copyright (c) 2023 STMicroelectronics
 * Copyright (c) 2025 8tronix GmbH
 * Copyright (c) 2026 Dotcom IoT LLP
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Datasheets:
 * https://www.st.com/resource/en/datasheet/lis2du12.pdf
 * https://www.st.com/resource/en/datasheet/mis2du12.pdf
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_LIS2DU12_LIS2DU12_H_
#define ZEPHYR_DRIVERS_SENSOR_LIS2DU12_LIS2DU12_H_

#define DT_DRV_COMPAT st_lis2du12

#include <zephyr/drivers/sensor.h>
#include <zephyr/types.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/util.h>
#include <stmemsc.h>
#include "lis2du12_reg.h"

#define LIS2DU12_ANY_INST_ON_BUS_STATUS_OKAY(bus)                                                  \
	(DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lis2du12, bus) ||                                     \
	 DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_mis2du12, bus))

#if LIS2DU12_ANY_INST_ON_BUS_STATUS_OKAY(spi)
#include <zephyr/drivers/spi.h>
#endif /* LIS2DU12_ANY_INST_ON_BUS_STATUS_OKAY(spi) */

#if LIS2DU12_ANY_INST_ON_BUS_STATUS_OKAY(i2c)
#include <zephyr/drivers/i2c.h>
#endif /* LIS2DU12_ANY_INST_ON_BUS_STATUS_OKAY(i2c) */

#ifdef CONFIG_SENSOR_ASYNC_API
#include <zephyr/rtio/rtio.h>
#include <zephyr/rtio/regmap.h>
#endif /* CONFIG_SENSOR_ASYNC_API */

#define LIS2DU12_EN_BIT  0x01
#define LIS2DU12_DIS_BIT 0x00

/* Accel sensor sensitivity grain is 61 ug/LSB */
#define GAIN_UNIT_XL (61LL)

/* Wake-up duration raw grain is ODR_times (sample periods) */
#define LIS2DU12_WAKUP_DUR_SAMPLES_MAX 15

#define SENSOR_G_DOUBLE (SENSOR_G / 1000000.0)

struct lis2du12_chip_api {
	int (*set_fs_raw)(const struct device *dev, uint8_t fs);
	int (*set_odr_raw)(const struct device *dev, uint8_t odr);
	int (*reboot)(const struct device *dev);
	int (*check_id)(const struct device *dev);
};

struct lis2du12_config {
	stmdev_ctx_t ctx;
	union {
#if LIS2DU12_ANY_INST_ON_BUS_STATUS_OKAY(i2c)
		const struct i2c_dt_spec i2c;
#endif
#if LIS2DU12_ANY_INST_ON_BUS_STATUS_OKAY(spi)
		const struct spi_dt_spec spi;
#endif
	} stmemsc_cfg;
	const struct lis2du12_chip_api *chip_api;
	uint8_t accel_pm;
	uint8_t accel_odr;
	uint8_t accel_range;
	uint8_t drdy_pulsed;
#ifdef CONFIG_LIS2DU12_TRIGGER
	const struct gpio_dt_spec int1_gpio;
	const struct gpio_dt_spec int2_gpio;
	uint8_t drdy_pin;
	uint8_t delta_pin;
	bool trig_enabled;
#endif /* CONFIG_LIS2DU12_TRIGGER */
};

union samples {
	uint8_t raw[6];
	struct {
		int16_t axis[3];
	};
} __aligned(2);

#include <zephyr/kernel.h>
#include <zephyr/sys/mpsc_lockfree.h>

struct lis2du12_data {
	const struct device *dev;
	int16_t acc[3];
	uint32_t acc_gain; /* in ug/LSB */
	uint8_t accel_fs;  /* in g */

#ifdef CONFIG_SENSOR_ASYNC_API
	struct rtio *rtio_ctx;
	struct rtio_iodev *iodev;
	rtio_bus_type bus_type;
	struct k_spinlock mpsc_lock;
	struct mpsc io_q;
	struct rtio_iodev_sqe *pending_sqe;
#endif /* CONFIG_SENSOR_ASYNC_API */

#ifdef CONFIG_LIS2DU12_TRIGGER
	atomic_t trig_flags;

	struct gpio_callback gpio_cb[2];
	sensor_trigger_handler_t handler_drdy_acc;
	const struct sensor_trigger *trig_drdy_acc;
	sensor_trigger_handler_t handler_delta_xyz_acc;
	const struct sensor_trigger *trig_delta_xyz_acc;

#if defined(CONFIG_LIS2DU12_TRIGGER_OWN_THREAD)
	K_KERNEL_STACK_MEMBER(thread_stack, CONFIG_LIS2DU12_THREAD_STACK_SIZE);
	struct k_thread thread;
	struct k_sem gpio_sem;
#elif defined(CONFIG_LIS2DU12_TRIGGER_GLOBAL_THREAD)
	struct k_work work;
#endif
#endif /* CONFIG_LIS2DU12_TRIGGER */
};

struct lis2du12_encoded_data {
	struct {
		uint64_t timestamp;
		uint8_t accel_fs;
	} __attribute__((__packed__)) header;
	int16_t acc[3];
};

extern const struct lis2du12_chip_api lis2du12_api;
extern const struct lis2du12_chip_api mis2du12_api;

#include "lis2du12_async.h"
int lis2du12_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder);

#ifdef CONFIG_LIS2DU12_TRIGGER
int lis2du12_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			 sensor_trigger_handler_t handler);

int lis2du12_init_interrupt(const struct device *dev);

int lis2du12_accel_set_wake_th(const struct device *dev, const struct sensor_value *val);

int lis2du12_accel_set_wake_dur(const struct device *dev, const struct sensor_value *val);
#endif

#endif /* ZEPHYR_DRIVERS_SENSOR_LIS2DU12_LIS2DU12_H_ */
