/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup regulator_parent_max20356
 * @brief Public API for the MAX20356/MAX20358 PMIC regulator driver.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_REGULATOR_MAX20356_H_
#define ZEPHYR_INCLUDE_DRIVERS_REGULATOR_MAX20356_H_

#include <stdint.h>

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup regulator_parent_max20356 MAX20356 API
 * @ingroup regulator_parent_interface
 * @brief Public API for the MAX20356/MAX20358 regulator driver.
 * @{
 */

/**
 * @name DVS states
 *
 * States for regulator_parent_dvs_state_set() on the regulators node. Setting a
 * state copies the preset it names into Buck<n>VSet of every buck in I2C DVS
 * mode (adi,dvs-mode = "i2c"); bucks in GPIO or SPI DVS mode are left unchanged.
 * Each preset is checked against the rail's regulator-min-microvolt and
 * regulator-max-microvolt before any buck is written; a preset outside that
 * window fails the call with -EINVAL and leaves every buck unchanged. With no
 * buck in I2C DVS mode the call returns -EPERM.
 * @{
 */
/** Buck<n>DvsVlt0, the preset GPIO DVS selects with MPC select state 00. */
#define MAX20356_DVS_STATE_GPIO0 0U
/** Buck<n>DvsVlt1, the preset GPIO DVS selects with MPC select state 01. */
#define MAX20356_DVS_STATE_GPIO1 1U
/** Buck<n>DvsVlt2, the preset GPIO DVS selects with MPC select state 10. */
#define MAX20356_DVS_STATE_GPIO2 2U
/** Buck<n>DvsVlt3, the preset GPIO DVS selects with MPC select state 11. */
#define MAX20356_DVS_STATE_GPIO3 3U
/**
 * Buck<n>DvsSpi, the voltage of the last SPI DVS command. Reads 0.50 V until
 * an SPI DVS command has been received since power-on.
 */
#define MAX20356_DVS_STATE_SPI   4U
/** @} */

/**
 * @brief Set a buck's output voltage over the SPI DVS interface.
 *
 * @param dev Regulator rail device (a buck in SPI DVS mode).
 * @param min_uv Minimum acceptable voltage in microvolts.
 * @param max_uv Maximum acceptable voltage in microvolts.
 *
 * @retval 0 On success.
 * @retval -ENOTSUP Rail is not a buck in SPI DVS mode.
 * @retval -EINVAL No voltage code falls within [min_uv, max_uv].
 * @retval -ENODEV SPI device not present or not ready.
 * @retval -errno Negative errno propagated from the SPI bus.
 */
int regulator_max20356_spi_set_voltage(const struct device *dev, int min_uv, int max_uv);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_REGULATOR_MAX20356_H_ */
