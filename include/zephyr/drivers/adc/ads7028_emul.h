/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Backend API of the TI ADS7028 emulator.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ADC_ADS7028_EMUL_H_
#define ZEPHYR_INCLUDE_DRIVERS_ADC_ADS7028_EMUL_H_

#include <stdint.h>

#include <zephyr/drivers/emul.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Number of analog inputs of the ADS7028 */
#define ADS7028_EMUL_NUM_CHANNELS 8

/**
 * @brief Set the range of the random input voltage of a channel.
 *
 * Every conversion returns a uniformly distributed random voltage between @p min_uv and
 * @p max_uv. After init the range is 0 V up to the reference voltage (zephyr,vref-mv of
 * the channel node, 3300 mV if not given). Voltages above the reference are clipped to
 * full scale. Use the same value for @p min_uv and @p max_uv for a constant voltage.
 *
 * @param target  ADS7028 emulator, e.g. EMUL_DT_GET(DT_NODELABEL(adc0)).
 * @param channel Channel number (0 to 7).
 * @param min_uv  Lower limit in uV.
 * @param max_uv  Upper limit in uV.
 *
 * @retval 0 on success.
 * @retval -EINVAL on invalid channel or @p min_uv > @p max_uv.
 */
int ads7028_emul_set_range(const struct emul *target, uint8_t channel, uint32_t min_uv,
			   uint32_t max_uv);

/**
 * @brief Get the range of the random input voltage of a channel.
 *
 * @param target  ADS7028 emulator.
 * @param channel Channel number (0 to 7).
 * @param min_uv  Lower limit in uV.
 * @param max_uv  Upper limit in uV.
 *
 * @retval 0 on success.
 * @retval -EINVAL on invalid channel.
 */
int ads7028_emul_get_range(const struct emul *target, uint8_t channel, uint32_t *min_uv,
			   uint32_t *max_uv);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_ADC_ADS7028_EMUL_H_ */
