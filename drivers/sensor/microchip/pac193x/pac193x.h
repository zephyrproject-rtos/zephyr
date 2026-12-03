/*
 * Copyright (c) 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_MICROCHIP_PAC193X_PAC193X_H_
#define ZEPHYR_DRIVERS_SENSOR_MICROCHIP_PAC193X_PAC193X_H_

#include <zephyr/sys/util.h>

#define PAC193X_MAX_CHANNELS		4U
#define PAC193X_VBUS_FSR_UV		32000000LL
#define PAC193X_VSENSE_FSR_UV		100000LL
#define PAC193X_REFRESH_DELAY_MS	2

/* I2C General Call address for REFRESH_G */
#define PAC193X_I2C_GENERAL_CALL_ADDR	0x00U

/* Special commands (register addresses with no data byte) */
#define PAC193X_REG_REFRESH		0x00U
#define PAC193X_REG_REFRESH_G		0x1EU
#define PAC193X_REG_REFRESH_V		0x1FU

/* Control register (1 byte) */
#define PAC193X_REG_CTRL		0x01U
#define PAC193X_CTRL_DEFAULT		0x00U
#define PAC193X_CTRL_SAMPLE_RATE_POS	6U
#define PAC193X_CTRL_SAMPLE_RATE_MASK	(0x3U << PAC193X_CTRL_SAMPLE_RATE_POS)
#define PAC193X_CTRL_SAMPLE_1024	0x0U
#define PAC193X_CTRL_SAMPLE_256		0x1U
#define PAC193X_CTRL_SAMPLE_64		0x2U
#define PAC193X_CTRL_SAMPLE_8		0x3U

/* Accumulator count register (3 bytes, 24-bit unsigned) */
#define PAC193X_REG_ACC_COUNT		0x02U

/* Power accumulator registers (6 bytes each, 48-bit) */
#define PAC193X_REG_VPOWER1_ACC		0x03U
#define PAC193X_REG_VPOWER2_ACC		0x04U
#define PAC193X_REG_VPOWER3_ACC		0x05U
#define PAC193X_REG_VPOWER4_ACC		0x06U

/* Bus voltage registers (2 bytes each, 16-bit) */
#define PAC193X_REG_VBUS1		0x07U
#define PAC193X_REG_VBUS2		0x08U
#define PAC193X_REG_VBUS3		0x09U
#define PAC193X_REG_VBUS4		0x0AU

/* Sense resistor voltage registers (2 bytes each, 16-bit) */
#define PAC193X_REG_VSENSE1		0x0BU
#define PAC193X_REG_VSENSE2		0x0CU
#define PAC193X_REG_VSENSE3		0x0DU
#define PAC193X_REG_VSENSE4		0x0EU

/* Rolling average voltage and sense registers (2 bytes each) */
#define PAC193X_REG_VBUS1_AVG		0x0FU
#define PAC193X_REG_VSENSE1_AVG		0x13U

/* Instantaneous power registers (4 bytes each, 28-bit in [31:4]) */
#define PAC193X_REG_VPOWER1		0x17U

/* Channel disable and SMBus settings register (1 byte) */
#define PAC193X_REG_CHANNEL_DIS		0x1CU
#define PAC193X_CHANNEL_DIS_CH_OFF_MASK	0xF0U
#define PAC193X_CHANNEL_DIS_CH_OFF(n)	(BIT(7U - (n)) & PAC193X_CHANNEL_DIS_CH_OFF_MASK)

/* Bidirectional measurement configuration register (1 byte) */
#define PAC193X_REG_NEG_PWR		0x1DU
#define PAC193X_NEG_PWR_CH_BIDI(n)	BIT(7U - (n))
#define PAC193X_NEG_PWR_CH_BIDV(n)	BIT(3U - (n))

/* SLOW pin status and control register (1 byte) */
#define PAC193X_REG_SLOW		0x20U

/* Device identification registers */
#define PAC193X_REG_PRODUCT_ID		0xFDU
#define PAC193X_REG_MANUF_ID		0xFEU
#define PAC193X_REG_REVISION_ID		0xFFU

#define PAC193X_PRODUCT_ID_1931		0x58U
#define PAC193X_PRODUCT_ID_1932		0x59U
#define PAC193X_PRODUCT_ID_1933		0x5AU
#define PAC193X_PRODUCT_ID_1934		0x5BU
#define PAC193X_MANUF_ID_MICROCHIP	0x5DU

/* Silicon revisions affected by DS80000836A refresh erratum */
#define PAC193X_ERRATA_REV_2		0x02U
#define PAC193X_ERRATA_REV_3		0x03U

#endif /* ZEPHYR_DRIVERS_SENSOR_MICROCHIP_PAC193X_PAC193X_H_ */
