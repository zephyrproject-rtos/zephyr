/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_AMS_AS5048_AMS_AS5048_EMUL_H_
#define ZEPHYR_DRIVERS_SENSOR_AMS_AS5048_AMS_AS5048_EMUL_H_

#include <stdint.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/sys/util.h>

/** Framing error bit of the error register */
#define AS5048_EMUL_ERROR_FRAMING BIT(0)
/** Command invalid bit of the error register */
#define AS5048_EMUL_ERROR_COMMAND BIT(1)
/** Parity error bit of the error register */
#define AS5048_EMUL_ERROR_PARITY  BIT(2)

/**
 * @brief Set the 14-bit angle returned by the emulated sensor.
 *
 * @param target Pointer to the emulator instance.
 * @param angle Raw angle, 0 to 16383 for a full turn.
 */
void as5048_emul_set_angle(const struct emul *target, uint16_t angle);

/**
 * @brief Set the error register of the emulated sensor.
 *
 * A non-zero value sets the error flag in every reply until the host reads
 * the Clear Error Flag register.
 *
 * @param target Pointer to the emulator instance.
 * @param errors AS5048_EMUL_ERROR_* bits.
 */
void as5048_emul_set_errors(const struct emul *target, uint16_t errors);

/**
 * @brief Get the error register of the emulated sensor.
 *
 * @param target Pointer to the emulator instance.
 *
 * @return AS5048_EMUL_ERROR_* bits currently set.
 */
uint16_t as5048_emul_get_errors(const struct emul *target);

#endif /* ZEPHYR_DRIVERS_SENSOR_AMS_AS5048_AMS_AS5048_EMUL_H_ */
