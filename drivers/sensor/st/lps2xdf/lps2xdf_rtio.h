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
#define LPS2XDF_SAMPLE_DRDY BIT(6)
#define LPS2XDF_SAMPLE_FIFO BIT(7)
#define LPS2XDF_FIFO_CAPACITY 128
#define LPS2XDF_FIFO_READ_BATCH 8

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
	LPS2XDF_REQUEST_STREAMING,
	LPS2XDF_REQUEST_CONFIG,
};

#ifdef CONFIG_LPS2XDF_STREAM
/* Preserve the polling prefix so the decoder can identify either format. */
struct lps2xdf_encoded_fifo {
	struct lps2xdf_encoded_sample sample;
	uint64_t period_ns;
	uint16_t count;
} __packed;

/*
 * Pending operations for data-ready or FIFO watermark acquisition.
 * IDLE means no operation is scheduled, not that the stream has stopped.
 */
enum lps2xdf_stream_action {
	LPS2XDF_STREAM_IDLE,
	LPS2XDF_STREAM_STATUS,
	LPS2XDF_STREAM_DATA,
	LPS2XDF_STREAM_COMPLETE,
};

struct lps2xdf_stream {
	const struct device *dev;
	struct rtio_iodev_sqe *request;

	/* Current multishot iteration, including waiting for its interrupt. */
	bool request_pending;

	uint8_t watermark;

	atomic_t active;
	bool driving;
	/* Consume stale DRDY output before enabling its GPIO interrupt. */
	bool starting;
	bool nop_hold;
	enum lps2xdf_stream_action action;
	enum sensor_stream_data_opt opt;
	/* Exactly one acquisition trigger is selected for each stream. */
	enum sensor_trigger_type trigger;
	/* Receive storage used to consume DRDY data without returning it. */
	uint8_t discard[5];
	uint8_t status[2];
	/* Separate receive storage for each read in a FIFO DROP batch. */
	uint8_t fifo_discard[LPS2XDF_FIFO_READ_BATCH][3];
	uint16_t count;
	uint16_t read_count;
	uint8_t *buffer;
	int result;
};
#endif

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

#ifdef CONFIG_LPS2XDF_STREAM
	/* Protect streaming runner and request state, not polling request reservation. */
	struct k_spinlock lock;

	/* FIFO streaming configuration and asynchronous acquisition state. */
	struct lps2xdf_stream stream;
#endif
};

int lps2xdf_async_init(const struct device *dev);
void lps2xdf_submit(const struct device *dev, struct rtio_iodev_sqe *request);
int lps2xdf_get_decoder(const struct device *dev,
			const struct sensor_decoder_api **decoder);

#ifdef CONFIG_LPS2XDF_STREAM
void lps2xdf_submit_stream(const struct device *dev,
			   struct rtio_iodev_sqe *request);
void lps2xdf_stream_irq(const struct device *dev);
#endif

#endif /* ZEPHYR_DRIVERS_SENSOR_LPS2XDF_RTIO_H_ */
