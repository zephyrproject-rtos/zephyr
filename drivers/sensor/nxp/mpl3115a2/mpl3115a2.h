/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_NXP_MPL3115A2_MPL3115A2_H_
#define ZEPHYR_DRIVERS_SENSOR_NXP_MPL3115A2_MPL3115A2_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_SENSOR_ASYNC_API
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/mpsc_lockfree.h>
#endif

#define MPL3115A2_REG_STATUS      0x00U
#define MPL3115A2_REG_WHO_AM_I    0x0CU
#define MPL3115A2_REG_PT_DATA_CFG 0x13U
#define MPL3115A2_REG_CTRL_REG1   0x26U
#define MPL3115A2_REG_COUNT       0x2EU

#define MPL3115A2_WHO_AM_I_VALUE 0xC4U

#define MPL3115A2_STATUS_PDR BIT(2)
#define MPL3115A2_STATUS_TDR BIT(1)

#define MPL3115A2_PT_DATA_CFG_PDEFE BIT(1)
#define MPL3115A2_PT_DATA_CFG_TDEFE BIT(0)

#define MPL3115A2_CTRL_REG1_ALT BIT(7)
#define MPL3115A2_CTRL_REG1_OS  GENMASK(5, 3)
#define MPL3115A2_CTRL_REG1_RST BIT(2)
#define MPL3115A2_CTRL_REG1_OST BIT(1)

#define MPL3115A2_OVERSAMPLING_MAX 128

/* STATUS, OUT_P_MSB to OUT_P_LSB and OUT_T_MSB to OUT_T_LSB read in one burst */
#define MPL3115A2_BLOCK_STATUS 0U
#define MPL3115A2_BLOCK_OUT_P  1U
#define MPL3115A2_BLOCK_OUT_T  4U
#define MPL3115A2_BLOCK_LEN    6U

#define MPL3115A2_ALTITUDE_SIGN_BIT 19U
#define MPL3115A2_TEMP_SIGN_BIT     11U

#define MPL3115A2_PRESSURE_LSB_PER_KPA 4000
#define MPL3115A2_ALTITUDE_LSB_PER_M   16
#define MPL3115A2_TEMP_LSB_PER_CELSIUS 16

#define MPL3115A2_PRESSURE_SHIFT 9
#define MPL3115A2_ALTITUDE_SHIFT 16
#define MPL3115A2_TEMP_SHIFT     8

struct mpl3115a2_config {
	struct i2c_dt_spec bus;
#ifdef CONFIG_SENSOR_ASYNC_API
	struct rtio *rtio_ctx;
	struct rtio_iodev *iodev;
#endif
};

struct mpl3115a2_data {
	uint32_t pressure_q18_2;
	int32_t altitude_q16_4;
	int32_t temperature_q8_4;
	uint8_t oversampling_exponent;
#ifdef CONFIG_SENSOR_ASYNC_API
	struct k_spinlock lock;
	struct mpsc io_q;
	struct rtio_iodev_sqe *pending_sqe;
#endif
};

static inline uint8_t mpl3115a2_one_shot_ctrl_reg1(uint8_t oversampling_exponent,
						   bool altimeter_mode)
{
	return FIELD_PREP(MPL3115A2_CTRL_REG1_OS, oversampling_exponent) | MPL3115A2_CTRL_REG1_OST |
	       (altimeter_mode ? MPL3115A2_CTRL_REG1_ALT : 0U);
}

static inline k_timeout_t mpl3115a2_conversion_time(uint8_t oversampling_exponent)
{
	static const uint16_t conversion_time_ms[] = {6, 10, 18, 34, 66, 130, 258, 512};

	return K_MSEC(conversion_time_ms[oversampling_exponent]);
}

static inline bool mpl3115a2_block_is_ready(const uint8_t *block)
{
	const uint8_t ready = MPL3115A2_STATUS_PDR | MPL3115A2_STATUS_TDR;

	return (block[MPL3115A2_BLOCK_STATUS] & ready) == ready;
}

static inline uint32_t mpl3115a2_block_out_p(const uint8_t *block)
{
	return sys_get_be24(&block[MPL3115A2_BLOCK_OUT_P]) >> 4;
}

static inline int32_t mpl3115a2_block_altitude(const uint8_t *block)
{
	return sign_extend(mpl3115a2_block_out_p(block), MPL3115A2_ALTITUDE_SIGN_BIT);
}

static inline int32_t mpl3115a2_block_temperature(const uint8_t *block)
{
	return sign_extend(sys_get_be16(&block[MPL3115A2_BLOCK_OUT_T]) >> 4,
			   MPL3115A2_TEMP_SIGN_BIT);
}

#ifdef CONFIG_SENSOR_ASYNC_API

struct mpl3115a2_encoded_data {
	struct sensor_data_header header;
	bool has_barometer;
	bool has_altimeter;
	uint8_t barometer[MPL3115A2_BLOCK_LEN];
	uint8_t altimeter[MPL3115A2_BLOCK_LEN];
};

void mpl3115a2_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);
int mpl3115a2_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder);

#endif /* CONFIG_SENSOR_ASYNC_API */

#endif /* ZEPHYR_DRIVERS_SENSOR_NXP_MPL3115A2_MPL3115A2_H_ */
