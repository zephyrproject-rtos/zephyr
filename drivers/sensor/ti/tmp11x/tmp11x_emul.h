/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_TI_TMP11X_EMUL_H
#define ZEPHYR_DRIVERS_SENSOR_TI_TMP11X_EMUL_H

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/util.h>

#include "tmp11x.h"

void tmp11x_emul_set_reg(const struct emul *target, uint8_t reg_addr, const uint16_t val);

uint16_t tmp11x_emul_get_reg(const struct emul *target, uint8_t reg_addr);

void tmp11x_emul_reset(const struct emul *target);

#endif /* ZEPHYR_DRIVERS_SENSOR_TI_TMP11X_EMUL_H */
