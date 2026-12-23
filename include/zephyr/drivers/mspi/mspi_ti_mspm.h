/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_TI_MSPM_H_
#define ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_TI_MSPM_H_

/**
 * @file mspi_ti_mspm.h
 * @brief TI MSPM QSPI controller specific definitions
 * @ingroup mspi_ti_mspm_interface
 */

#include <stdint.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Configuration interfaces for the TI MSPM QSPI controller
 * @defgroup mspi_ti_mspm_interface TI MSPM QSPI interface
 * @ingroup mspi_configure_api
 * @{
 */

/**
 * @brief Timing configuration passed to mspi_timing_config().
 */
struct mspi_ti_mspm_timing_cfg {
	/**
	 * Delay, in QSPI functional clock cycles (0 to 15), applied before
	 * sampling input data (CLKCTL.DSAMPLE).
	 */
	uint8_t rx_sample_delay;
};

/**
 * @brief Timing parameters selected by the mspi_timing_config() param_mask.
 */
enum mspi_ti_mspm_timing_param {
	/** Apply mspi_ti_mspm_timing_cfg::rx_sample_delay */
	MSPI_TI_MSPM_TIMING_PARAM_RX_SAMPLE_DELAY = BIT(0),
};

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MSPI_MSPI_TI_MSPM_H_ */
