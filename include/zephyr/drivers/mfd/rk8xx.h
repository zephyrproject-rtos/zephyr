/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Rockchip RK8xx PMIC register access.
 * @ingroup mfd_interface_rk8xx
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MFD_RK8XX_H_
#define ZEPHYR_INCLUDE_DRIVERS_MFD_RK8XX_H_

#include <stdint.h>
#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup mfd_interface_rk8xx Rockchip RK8xx
 * @ingroup mfd_interfaces
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief Read one RK8xx register from thread context.
 *
 * @param dev RK8xx parent device.
 * @param reg Register address.
 * @param[out] value Register contents, unchanged on failure.
 *
 * @retval 0 on success.
 * @retval -EINVAL if @p value is NULL.
 * @retval -EWOULDBLOCK if called from interrupt context.
 * @return Other negative errno on bus or locking failure.
 */
int mfd_rk8xx_reg_read(const struct device *dev, uint8_t reg, uint8_t *value);

/**
 * @brief Write one RK8xx register from thread context.
 *
 * @param dev RK8xx parent device.
 * @param reg Register address.
 * @param value Byte to write, including any register-specific write mask.
 *
 * @retval 0 on success.
 * @retval -EWOULDBLOCK if called from interrupt context.
 * @return Other negative errno on bus or locking failure.
 */
int mfd_rk8xx_reg_write(const struct device *dev, uint8_t reg, uint8_t value);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MFD_RK8XX_H_ */
