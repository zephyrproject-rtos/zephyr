/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_FUEL_GAUGE_BQ27220_EMUL_BQ27220_H_
#define ZEPHYR_DRIVERS_FUEL_GAUGE_BQ27220_EMUL_BQ27220_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/emul.h>

/**
 * @brief Set the value of an emulated standard command, including the read-only ones.
 *
 * @param target Emulator of the BQ27220
 * @param cmd Command code of the low byte
 * @param val 16-bit value
 */
void bq27220_emul_set_reg16(const struct emul *target, uint8_t cmd, uint16_t val);

/**
 * @brief Get the value of an emulated standard command.
 *
 * @param target Emulator of the BQ27220
 * @param cmd Command code of the low byte
 *
 * @return 16-bit value
 */
uint16_t bq27220_emul_get_reg16(const struct emul *target, uint8_t cmd);

/**
 * @brief Set the value returned by the DEVICE_NUMBER subcommand.
 *
 * @param target Emulator of the BQ27220
 * @param device_number Device number
 */
void bq27220_emul_set_device_number(const struct emul *target, uint16_t device_number);

/**
 * @brief Delay the execution of the next subcommands.
 *
 * A subcommand runs after the given number of further transfers to the gauge, which return the
 * response of the previous one until then. This includes the block read started by a data
 * memory address.
 *
 * @param target Emulator of the BQ27220
 * @param transfers Number of transfers before a subcommand runs, 0 to run it immediately
 */
void bq27220_emul_set_subcmd_delay(const struct emul *target, unsigned int transfers);

/**
 * @brief Seal or unseal the emulated gauge.
 *
 * A sealed gauge does not enter CONFIG UPDATE mode.
 *
 * @param target Emulator of the BQ27220
 * @param sealed true to seal the gauge
 */
void bq27220_emul_set_sealed(const struct emul *target, bool sealed);

/**
 * @brief Get the number of accepted data memory writes since the last reset of the emulator.
 *
 * @param target Emulator of the BQ27220
 *
 * @return Number of data memory blocks stored
 */
unsigned int bq27220_emul_get_dm_writes(const struct emul *target);

#endif /* ZEPHYR_DRIVERS_FUEL_GAUGE_BQ27220_EMUL_BQ27220_H_ */
