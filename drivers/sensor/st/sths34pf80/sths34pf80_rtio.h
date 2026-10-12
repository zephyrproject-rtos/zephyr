/*
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 * Copyright (c) 2026 Parin Baudhanwala <parin.baudhanwala@dnkmail.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief RTIO submit function of the STHS34PF80 sensor driver.
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_STHS34PF80_STHS34PF80_RTIO_H_
#define ZEPHYR_DRIVERS_SENSOR_STHS34PF80_STHS34PF80_RTIO_H_

#include "sths34pf80_decoder.h"
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/util.h>

#define STHS34PF80_ALL_VALUES BIT_MASK(STHS34PF80_IDX_COUNT)

/**
 * @brief Queue an asynchronous register read into the RTIO frame buffer.
 *
 * @param dev       Sensor device instance.
 * @param iodev_sqe RTIO submission queue entry to populate.
 * @param want      Bitmask of enum sths34pf80_idx values to mark valid.
 * @param is_drdy   True if triggered by a DRDY interrupt during streaming.
 *
 * @retval 0   Bus read successfully queued.
 * @retval <0  Error acquiring buffer or sensor clock (caller handles SQE
 * error).
 */
int sths34pf80_async_read(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe, uint16_t want,
			  bool is_drdy);

/**
 * @brief Submit a read or stream request for the sensor.
 *
 * One-shot reads are queued as asynchronous bus transfers on the bus iodev of
 * the device and completed from a callback. Streaming requests arm the DRDY
 * interrupt and perform asynchronous reads on each data-ready event.
 *
 * @param dev        Sensor device instance.
 * @param iodev_sqe  RTIO submission queue entry holding the sensor read
 * configuration.
 */
void sths34pf80_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);

#endif /* ZEPHYR_DRIVERS_SENSOR_STHS34PF80_STHS34PF80_RTIO_H_ */
