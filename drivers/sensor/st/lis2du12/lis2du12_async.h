/* ST Microelectronics LIS2DU12 3-axis accelerometer async RTIO support
 *
 * Copyright (c) 2026 Dotcom IoT LLP
 * Copyright (c) 2026 Milan Pipaliya <milan.pipaliya@dnkmail.in>
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_LIS2DU12_LIS2DU12_ASYNC_H_
#define ZEPHYR_DRIVERS_SENSOR_LIS2DU12_LIS2DU12_ASYNC_H_

#include <zephyr/device.h>
#include <zephyr/rtio/rtio.h>

void lis2du12_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);

#endif /* ZEPHYR_DRIVERS_SENSOR_LIS2DU12_LIS2DU12_ASYNC_H_ */
