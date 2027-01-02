/*
 * Bosch BMA400 3-axis accelerometer driver
 * SPDX-FileCopyrightText: Copyright 2026 Luca Gessi lucagessi90@gmail.com
 * SPDX-FileCopyrightText: Copyright 2026 The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright 2026 RASNA
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT bosch_bma400

#include <zephyr/drivers/sensor.h>
#include <zephyr/rtio/work.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/sensor_clock.h>

#include "bma400.h"
#include "bma400_decoder.h"
#include "bma400_defs.h"
#include "bma400_rtio.h"

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(bma400, CONFIG_SENSOR_LOG_LEVEL);

void bma400_prep_read(const struct device *dev, struct rtio_sqe *write_sqe,
		      struct rtio_sqe *read_sqe, uint8_t reg, uint8_t *buf, size_t len)
{
	const struct bma400_config *cfg = dev->config;
	const struct bma400_data *data = dev->data;

	/*
	 * Skip the SPI dummy byte slot on I2C to keep the same data offset
	 * without reading an extra byte from the FIFO.
	 */
	if (cfg->bus_type == BMA400_BUS_SPI) {
		reg |= BIT(7);
	} else {
		buf[0] = 0U;
		buf++;
		len--;
	}

	rtio_sqe_prep_tiny_write(write_sqe, data->iodev, RTIO_PRIO_NORM, &reg, 1, NULL);
	write_sqe->flags |= RTIO_SQE_TRANSACTION;
	rtio_sqe_prep_read(read_sqe, data->iodev, RTIO_PRIO_NORM, buf, len, NULL);
	read_sqe->flags |= RTIO_SQE_CHAINED;

	if (cfg->bus_type == BMA400_BUS_I2C) {
		read_sqe->iodev_flags |= RTIO_IODEV_I2C_RESTART | RTIO_IODEV_I2C_STOP;
	}
}

static void bma400_complete_result(struct rtio *ctx, const struct rtio_sqe *sqe, int result,
				   void *arg)
{
	ARG_UNUSED(result);

	struct rtio_iodev_sqe *iodev_sqe = (struct rtio_iodev_sqe *)sqe->userdata;
	struct rtio_cqe *cqe;
	int err = 0;

	/* Drain every CQE of the chain, reporting the first failure */
	do {
		cqe = rtio_cqe_consume(ctx);
		if (cqe != NULL) {
			if (err == 0) {
				err = cqe->result;
			}
			rtio_cqe_release(ctx, cqe);
		}
	} while (cqe != NULL);

	if (err != 0) {
		rtio_iodev_sqe_err(iodev_sqe, err);
	} else {
		rtio_iodev_sqe_ok(iodev_sqe, 0);
	}
	LOG_DBG("bma400_submit_fetch completed");
}

/*
 * RTIO submit and encoding
 */

static void bma400_submit_one_shot(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct bma400_data *bma400 = dev->data;
	struct bma400_encoded_data *edata;
	uint8_t *buf;
	uint32_t buf_len;
	uint32_t min_buf_len = sizeof(struct bma400_encoded_data);
	uint64_t cycles;
	int rc;

	/* Get the buffer for the frame, it may be allocated dynamically by the rtio context */
	rc = rtio_sqe_rx_buf(iodev_sqe, min_buf_len, min_buf_len, &buf, &buf_len);
	if (rc != 0) {
		LOG_ERR("Failed to get a read buffer of size %u bytes", min_buf_len);
		rtio_iodev_sqe_err(iodev_sqe, rc);
		return;
	}

	/* Prepare response */
	edata = (struct bma400_encoded_data *)buf;

	if (IS_ENABLED(CONFIG_BMA400_STREAM)) {
		edata->header.is_fifo = false;
	}

	edata->header.accel_fs = bma400->cfg.accel_fs_range;

	rc = sensor_clock_get_cycles(&cycles);
	if (rc != 0) {
		LOG_ERR("Failed to get sensor clock cycles");
		rtio_iodev_sqe_err(iodev_sqe, rc);
		return;
	}

	edata->header.timestamp = sensor_clock_cycles_to_ns(cycles);

	struct rtio_sqe *write_accel_sqe = rtio_sqe_acquire(bma400->r);
	struct rtio_sqe *read_accel_sqe = rtio_sqe_acquire(bma400->r);
	struct rtio_sqe *complete_sqe = rtio_sqe_acquire(bma400->r);

	if (write_accel_sqe == NULL || read_accel_sqe == NULL || complete_sqe == NULL) {
		LOG_ERR("Failed to acquire RTIO SQEs");
		rtio_sqe_drop_all(bma400->r);
		rtio_iodev_sqe_err(iodev_sqe, -ENOMEM);
		return;
	}

	bma400_prep_read(dev, write_accel_sqe, read_accel_sqe, BMA400_REG_ACC_X_LSB,
			 edata->accel_xyz_raw_data, sizeof(edata->accel_xyz_raw_data));

	rtio_sqe_prep_callback_no_cqe(complete_sqe, bma400_complete_result, NULL, iodev_sqe);
	rtio_submit(bma400->r, 0);
}

void bma400_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *cfg = iodev_sqe->sqe.iodev->data;

	if (!cfg->is_streaming) {
		bma400_submit_one_shot(dev, iodev_sqe);
	} else if (IS_ENABLED(CONFIG_BMA400_STREAM)) {
		bma400_submit_stream(dev, iodev_sqe);
	} else {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
	}
}
