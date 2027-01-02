/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Espressif ESP32 MSPI controller specific definitions
 * @ingroup mspi_esp32_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MSPI_ESP32_H_
#define ZEPHYR_INCLUDE_DRIVERS_MSPI_ESP32_H_

#include <stdint.h>

#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Configuration interfaces for the Espressif ESP32 MSPI controller
 * @defgroup mspi_esp32_interface ESP32 MSPI interface
 * @ingroup mspi_configure_api
 * @{
 */

/** @brief Timing settings of the ESP32 MSPI controller, passed to mspi_timing_config() */
struct mspi_esp32_timing_cfg {
	/** Maximum data valid time of the device in nanoseconds, for read compensation */
	uint32_t input_delay_ns;
};

/** @brief Apply mspi_esp32_timing_cfg.input_delay_ns */
#define MSPI_ESP32_TIMING_PARAM_INPUT_DELAY BIT(0)

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MSPI_ESP32_H_ */
