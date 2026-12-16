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
#include <zephyr/sys/mpsc_lockfree.h>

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
 * Pending Sensor SQEs use their intrusive queue node. Bus SQEs are created
 * only for the active request, so queued requests need no private buffers.
 */
struct lps2xdf_polling {
	struct k_spinlock lock;
	struct mpsc queue;
	struct rtio_iodev_sqe *active_request;
	bool driving;
	bool done;
	int result;
};

/*
 * Per-device RTIO acquisition state shared by submission and completion paths.
 */
struct lps2xdf_async {
	/*
	 * Remain set while the polling runner owns the submission path.
	 * Inline callbacks only publish completion; the outer runner advances
	 * after the register-read helper has returned.
	 */
	atomic_t submit_busy;

	/*
	 * Reserve polling ownership while a request is active or queued,
	 * including completion notification and transitions between requests.
	 */
	atomic_t request_state;

	struct lps2xdf_polling polling;
};

int lps2xdf_async_init(const struct device *dev);
void lps2xdf_submit(const struct device *dev, struct rtio_iodev_sqe *request);
int lps2xdf_get_decoder(const struct device *dev,
			const struct sensor_decoder_api **decoder);

#endif /* ZEPHYR_DRIVERS_SENSOR_LPS2XDF_RTIO_H_ */
