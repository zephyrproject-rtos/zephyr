/* ST Microelectronics LIS2DU12 3-axis accelerometer async RTIO read
 *
 * Copyright (c) 2026 Dotcom IoT LLP
 * Copyright (c) 2026 Milan Pipaliya <milan.pipaliya@dnkmail.in>
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "lis2du12.h"
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_DECLARE(LIS2DU12, CONFIG_SENSOR_LOG_LEVEL);

static void lis2du12_start_next(const struct device *dev);

static struct rtio_iodev_sqe *lis2du12_finish_slot(struct lis2du12_data *data)
{
	struct rtio_iodev_sqe *sqe;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->mpsc_lock);
	sqe = data->pending_sqe;
	data->pending_sqe = NULL;
	k_spin_unlock(&data->mpsc_lock, key);

	return sqe;
}

static void lis2du12_complete_op_cb(struct rtio *r, const struct rtio_sqe *sqe, int result,
				    void *arg)
{
	ARG_UNUSED(sqe);
	ARG_UNUSED(result);

	const struct device *dev = arg;
	struct lis2du12_data *data = dev->data;
	struct rtio_iodev_sqe *iodev_sqe;
	int err;

	err = rtio_flush_completion_queue(r);
	iodev_sqe = lis2du12_finish_slot(data);
	if (iodev_sqe != NULL) {
		if (err != 0) {
			rtio_iodev_sqe_err(iodev_sqe, err);
		} else {
			rtio_iodev_sqe_ok(iodev_sqe, 0);
		}
	}

	lis2du12_start_next(dev);
}

static void lis2du12_start_transfer(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	struct lis2du12_data *data = dev->data;
	uint32_t min_buf_len = sizeof(struct lis2du12_encoded_data);
	struct lis2du12_encoded_data *edata;
	struct rtio_regs regs;
	struct rtio_regs_list regs_list[1];
	uint8_t reg_addr;
	uint8_t *buf;
	uint32_t buf_len;
	uint64_t cycles;
	int rc;

	rc = rtio_sqe_rx_buf(iodev_sqe, min_buf_len, min_buf_len, &buf, &buf_len);
	if (rc != 0) {
		LOG_ERR("Failed to get a read buffer of size %u bytes", min_buf_len);
		lis2du12_finish_slot(data);
		rtio_iodev_sqe_err(iodev_sqe, rc);
		lis2du12_start_next(dev);
		return;
	}

	edata = (struct lis2du12_encoded_data *)buf;

	rc = sensor_clock_get_cycles(&cycles);
	if (rc != 0) {
		LOG_ERR("Failed to get sensor clock cycles");
		lis2du12_finish_slot(data);
		rtio_iodev_sqe_err(iodev_sqe, rc);
		lis2du12_start_next(dev);
		return;
	}

	edata->header.timestamp = sensor_clock_cycles_to_ns(cycles);
	edata->header.accel_fs = data->accel_fs;

	reg_addr = LIS2DU12_OUTX_L;
	if (data->bus_type == RTIO_BUS_SPI) {
		reg_addr |= 0x80U;
	}

	regs_list[0].reg_addr = reg_addr;
	regs_list[0].bufp = (uint8_t *)edata->acc;
	regs_list[0].len = sizeof(edata->acc);

	regs.rtio_regs_list = regs_list;
	regs.rtio_regs_num = ARRAY_SIZE(regs_list);

	rtio_read_regs_async(data->rtio_ctx, data->iodev, data->bus_type, &regs, iodev_sqe, dev,
			     lis2du12_complete_op_cb);
}

static void lis2du12_start_next(const struct device *dev)
{
	struct lis2du12_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->mpsc_lock);
	struct mpsc_node *node;
	struct rtio_iodev_sqe *next_sqe;

	if (data->pending_sqe != NULL) {
		k_spin_unlock(&data->mpsc_lock, key);
		return;
	}

	node = mpsc_pop(&data->io_q);
	if (node == NULL) {
		k_spin_unlock(&data->mpsc_lock, key);
		return;
	}

	next_sqe = CONTAINER_OF(node, struct rtio_iodev_sqe, q);
	data->pending_sqe = next_sqe;
	k_spin_unlock(&data->mpsc_lock, key);

	lis2du12_start_transfer(dev, next_sqe);
}

void lis2du12_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *read_cfg = iodev_sqe->sqe.iodev->data;
	struct lis2du12_data *data = dev->data;

	if (read_cfg->is_streaming || data->rtio_ctx == NULL || data->iodev == NULL) {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	mpsc_push(&data->io_q, &iodev_sqe->q);
	lis2du12_start_next(dev);
}
