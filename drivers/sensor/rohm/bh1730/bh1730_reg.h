/*
 * Copyright (C) 2026 Swarovski Optik AG & Co KG
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_ROHM_BH1730_BH1730_REG_H
#define ZEPHYR_DRIVERS_SENSOR_ROHM_BH1730_BH1730_REG_H

#include <zephyr/sys/util.h>

#define BH1730_REG_CONTROL   0x00
#define BH1730_REG_TIMING    0x01
#define BH1730_REG_GAIN      0x07
#define BH1730_REG_ID        0x12
#define BH1730_REG_DATA0LOW  0x14
#define BH1730_REG_DATA0HIGH 0x15
#define BH1730_REG_DATA1LOW  0x16
#define BH1730_REG_DATA1HIGH 0x17

#define BH1730_PART_ID                                0x71
#define BH1730_CONTROL_ADC_EN_POWER_ON_SINGLE_READING 0x0B
#define BH1730_CONTROL_ADC_EN_POWER_ON                0x03
#define BH1730_CONTROL_ADC_DATA_UPDATED               BIT(4)
#define BH1730_CONTROL_ADC_EN                         BIT(1)

#define BH1730_CMD           0x80 /* Command register CMD bit */
#define BH1730_CMD_ADDR_MASK 0x1F

#endif /* ZEPHYR_DRIVERS_SENSOR_ROHM_BH1730_BH1730_REG_H */
