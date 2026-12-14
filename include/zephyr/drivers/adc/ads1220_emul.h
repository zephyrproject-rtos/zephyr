/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Backend API of the TI ADS1120 and ADS1220 emulator.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ADC_ADS1220_EMUL_H_
#define ZEPHYR_INCLUDE_DRIVERS_ADC_ADS1220_EMUL_H_

#include <stdint.h>

#include <zephyr/drivers/emul.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Voltages of the emulated device, against AVSS */
enum ads1220_emul_input {
	ADS1220_EMUL_AIN0,        /**< AIN0/REFP1 */
	ADS1220_EMUL_AIN1,        /**< AIN1 */
	ADS1220_EMUL_AIN2,        /**< AIN2 */
	ADS1220_EMUL_AIN3,        /**< AIN3/REFN1 */
	ADS1220_EMUL_REFP0,       /**< REFP0 */
	ADS1220_EMUL_REFN0,       /**< REFN0 */
	ADS1220_EMUL_AVDD,        /**< Analog supply, 3.3 V after init */
	ADS1220_EMUL_INPUT_COUNT, /**< Number of inputs */
};

/**
 * @brief Set the voltage of an input. START/SYNC converts with the voltages of that moment.
 *
 * @param target    Emulator of the device.
 * @param input     Input.
 * @param microvolt Voltage against AVSS in uV.
 */
void ads1220_emul_set_input(const struct emul *target, enum ads1220_emul_input input,
			    int32_t microvolt);

/**
 * @brief Get a configuration register.
 *
 * @param target Emulator of the device.
 * @param reg    Register 0 to 3.
 *
 * @return Register value.
 */
uint8_t ads1220_emul_get_reg(const struct emul *target, uint8_t reg);

/**
 * @brief Get the number of RESET commands since init.
 *
 * @param target Emulator of the device.
 *
 * @return Number of RESET commands.
 */
uint32_t ads1220_emul_get_resets(const struct emul *target);

/**
 * @brief Get the number of START/SYNC commands since init.
 *
 * @param target Emulator of the device.
 *
 * @return Number of START/SYNC commands.
 */
uint32_t ads1220_emul_get_starts(const struct emul *target);

/**
 * @brief Corrupt the read back of the next RREG commands, like a disturbance on DOUT.
 *
 * @param target Emulator of the device.
 * @param count  Number of RREG commands to corrupt.
 */
void ads1220_emul_corrupt_readback(const struct emul *target, uint8_t count);

/**
 * @brief Corrupt results of the next transfers with RDATA, each copy with a different bit.
 *
 * @param target Emulator of the device.
 * @param count  Number of transfers to corrupt.
 * @param copies Number of RDATA results per transfer to corrupt, starting with the first.
 */
void ads1220_emul_corrupt_read(const struct emul *target, uint8_t count, uint8_t copies);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_ADC_ADS1220_EMUL_H_ */
