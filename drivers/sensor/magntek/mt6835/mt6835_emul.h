/*
 * Copyright (c) 2026 Enbo Fan
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_MAGNTEK_MT6835_MT6835_EMUL_H_
#define ZEPHYR_DRIVERS_SENSOR_MAGNTEK_MT6835_MT6835_EMUL_H_

#include <stdint.h>

#include <zephyr/drivers/emul.h>

void mt6835_emul_reset(const struct emul *target);
void mt6835_emul_set_angle(const struct emul *target, uint32_t raw_angle);
void mt6835_emul_set_status(const struct emul *target, uint8_t status);
void mt6835_emul_set_crc_corrupt(const struct emul *target, uint8_t xor_mask);
uint8_t mt6835_emul_get_reg(const struct emul *target, uint16_t addr);

#endif /* ZEPHYR_DRIVERS_SENSOR_MAGNTEK_MT6835_MT6835_EMUL_H_ */
