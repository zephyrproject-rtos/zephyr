/*
 * Copyright (c) 2026 Enbo Fan
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_MAGNTEK_MT6835_MT6835_H_
#define ZEPHYR_DRIVERS_SENSOR_MAGNTEK_MT6835_MT6835_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/spi.h>
#include <zephyr/sys/util.h>

/* 4-bit SPI operation commands (C3..C0 in MSB nibble of 16-bit header) */
#define MT6835_CMD_READ        0x3U
#define MT6835_CMD_AUTO_ZERO   0x5U
#define MT6835_CMD_WRITE       0x6U
#define MT6835_CMD_BURST_READ  0xAU
#define MT6835_CMD_PROG_EEPROM 0xCU

#define MT6835_CMD_MASK  GENMASK(15, 12)
#define MT6835_ADDR_MASK GENMASK(11, 0)

/* 12-bit register map addresses */
#define MT6835_REG_USER_ID          0x001U
#define MT6835_REG_ANGLE_MSB        0x003U
#define MT6835_REG_ANGLE_MID        0x004U
#define MT6835_REG_ANGLE_LSB_STATUS 0x005U
#define MT6835_REG_CRC              0x006U
#define MT6835_REG_ABZ_RES_MSB      0x007U
#define MT6835_REG_ABZ_RES_LSB      0x008U
#define MT6835_REG_ZERO_POS_MSB     0x009U
#define MT6835_REG_ZERO_POS_LSB     0x00AU
#define MT6835_REG_UVW              0x00BU
#define MT6835_REG_PWM              0x00CU
#define MT6835_REG_ROT_HYST         0x00DU
#define MT6835_REG_AUTOCAL          0x00EU
#define MT6835_REG_BW               0x011U

/* STATUS[2:0] warning flags in register 0x005[2:0] */
#define MT6835_STATUS_OVERSPEED    BIT(0)
#define MT6835_STATUS_WEAK_MAG     BIT(1)
#define MT6835_STATUS_UNDERVOLTAGE BIT(2)
#define MT6835_STATUS_MASK         GENMASK(2, 0)

/* Register 0x00A bitfields (ZERO_POS[3:0] is common across MT6826S and MT6835) */
#define MT6835_ZERO_POS_LSB_MASK GENMASK(7, 4)
#define MT6835_ZERO_POS_BITS     12U
#define MT6835_ZERO_POS_STEPS    BIT(MT6835_ZERO_POS_BITS)

/* Register 0x00D bitfields */
#define MT6835_ROT_DIR_MASK BIT(3)
#define MT6835_HYST_MASK    GENMASK(2, 0)

/* Register 0x011 bitfields */
#define MT6835_BW_MASK GENMASK(2, 0)

/* CRC-8 polynomial: X^8 + X^2 + X + 1 (0x07), MSB first */
#define MT6835_CRC8_POLY 0x07U
#define MT6835_CRC8_INIT 0x00U

/* Angle scaling constants (degrees in sensor_value micro-degrees) */
#define MT6835_FULL_CIRCLE_DEG  360U
#define MT6835_UDEG_PER_DEG     1000000U
#define MT6835_FULL_CIRCLE_UDEG 360000000ULL

/* SPI frame lengths */
#define MT6835_REG_FRAME_LEN   3U
#define MT6835_BURST_FRAME_LEN 6U
#define MT6835_BURST_DATA_LEN  3U

struct mt6835_chip_info {
	uint8_t res_bits;
	uint8_t angle_shift;
	uint16_t power_up_ms;
};

struct mt6835_config {
	struct spi_dt_spec spi;
	const struct mt6835_chip_info *chip;
	bool has_rot_dir;
	uint8_t rot_dir;
	bool has_hyst;
	uint8_t hyst;
	bool has_bw;
	uint8_t bw;
};

struct mt6835_data {
	uint32_t angle_raw;
	uint8_t status;
};

#endif /* ZEPHYR_DRIVERS_SENSOR_MAGNTEK_MT6835_MT6835_H_ */
