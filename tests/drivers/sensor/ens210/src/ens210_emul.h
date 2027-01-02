/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_DRIVERS_SENSOR_ENS210_EMUL_H_
#define ZEPHYR_TESTS_DRIVERS_SENSOR_ENS210_EMUL_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/emul.h>

/**
 * @brief Set a value register of the emulated sensor
 *
 * @param target Emulator of the sensor
 * @param reg    ENS210_REG_T_VAL or ENS210_REG_H_VAL
 * @param val    Raw 16 bit conversion result
 * @param valid  State of the valid bit
 */
void ens210_emul_set_value(const struct emul *target, uint8_t reg, uint16_t val, bool valid);

/**
 * @brief Corrupt the CRC of a value register of the emulated sensor
 *
 * @param target Emulator of the sensor
 * @param reg    ENS210_REG_T_VAL or ENS210_REG_H_VAL
 */
void ens210_emul_corrupt_crc(const struct emul *target, uint8_t reg);

#endif /* ZEPHYR_TESTS_DRIVERS_SENSOR_ENS210_EMUL_H_ */
