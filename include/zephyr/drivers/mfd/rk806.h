/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Rockchip RK806 PMIC register access.
 * @ingroup mfd_interface_rk806
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MFD_RK806_H_
#define ZEPHYR_INCLUDE_DRIVERS_MFD_RK806_H_

#include <stdint.h>
#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup mfd_interface_rk806 Rockchip RK806
 * @ingroup mfd_interfaces
 * @{
 */

/**
 * @brief Read one RK806 register from thread context.
 *
 * @param dev RK806 parent device.
 * @param reg Register address.
 * @param[out] value Register contents, unchanged on failure.
 *
 * @retval 0 on success.
 * @retval -EINVAL if @p value is NULL.
 * @retval -EWOULDBLOCK if called from interrupt context.
 * @return Other negative errno on bus or locking failure.
 */
int mfd_rk806_read(const struct device *dev, uint8_t reg, uint8_t *value);

/**
 * @brief Write one RK806 register from thread context.
 *
 * @param dev RK806 parent device.
 * @param reg Register address.
 * @param value Byte to write, including any register-specific write mask.
 *
 * @retval 0 on success.
 * @retval -EWOULDBLOCK if called from interrupt context.
 * @return Other negative errno on bus or locking failure.
 */
int mfd_rk806_write(const struct device *dev, uint8_t reg, uint8_t value);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MFD_RK806_H_ */
