/*
 * Copyright (c) 2026 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_LPS2XDF_RTIO_H_
#define ZEPHYR_DRIVERS_SENSOR_LPS2XDF_RTIO_H_

#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/rtio/regmap.h>

static inline uint8_t lps2xdf_bus_reg(rtio_bus_type bus, uint8_t addr)
{
	return rtio_is_spi(bus) ? addr | BIT(7) : addr;
}

#define LPS2XDF_SAMPLE_PRESS BIT(0)
#define LPS2XDF_SAMPLE_TEMP BIT(1)

/*
 * Raw output bytes retain the sensor's little-endian representation.
 * The decoder copies the packed frame before accessing its timestamp.
 */
struct lps2xdf_encoded_sample {
	uint64_t timestamp_ns;
	uint8_t channels;
	uint8_t fs;
	uint8_t raw[5];
} __packed;

enum lps2xdf_request_state {
	LPS2XDF_REQUEST_IDLE,
	LPS2XDF_REQUEST_POLLING,
};

/*
 * Per-device RTIO acquisition state shared by submission and completion paths.
 */
struct lps2xdf_async {
	/*
	 * Guard the polling submission call until the helper returns.
	 * A synchronous completion may release request_state before then,
	 * so this separate guard prevents reentrant polling submission.
	 */
	atomic_t submit_busy;

	/*
	 * Reserve the device from request acceptance until completion.
	 * Unlike submit_busy, this remains set while an asynchronous
	 * transfer is pending after the submission helper has returned.
	 */
	atomic_t request_state;
};

int lps2xdf_async_init(const struct device *dev);
void lps2xdf_submit(const struct device *dev, struct rtio_iodev_sqe *request);
int lps2xdf_get_decoder(const struct device *dev,
			const struct sensor_decoder_api **decoder);

#endif /* ZEPHYR_DRIVERS_SENSOR_LPS2XDF_RTIO_H_ */
