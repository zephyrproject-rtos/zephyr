/*
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 * Copyright (c) 2026 Parin Baudhanwala <parin.baudhanwala@dnkmail.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief RTIO submit implementation of the STHS34PF80 driver.
 *
 * The output registers are read with asynchronous bus (I2C or SPI) transfers
 * queued on the bus iodev by rtio_read_regs_async(). No thread or work queue
 * is involved: the raw bytes are read straight into the frame handed to the
 * decoder, and the request is completed from a completion callback.
 */

#include "sths34pf80_rtio.h"
#include "sths34pf80.h"
#include "sths34pf80_decoder.h"
#include <errno.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/sths34pf80.h>
#include <zephyr/drivers/sensor_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/rtio/regmap.h>
#include <zephyr/rtio/rtio.h>

LOG_MODULE_DECLARE(STHS34PF80, CONFIG_SENSOR_LOG_LEVEL);

static void sths34pf80_complete(struct rtio *r, const struct rtio_sqe *sqe, int result, void *arg0)
{
	struct rtio_iodev_sqe *iodev_sqe = sqe->userdata;
	const struct device *dev = arg0;
	struct sths34pf80_data *data = dev->data;
	struct rtio_cqe *cqe;
	int err = 0;

	ARG_UNUSED(result);

	do {
		cqe = rtio_cqe_consume(r);
		if (cqe != NULL) {
			if (err == 0) {
				err = cqe->result;
			}
			rtio_cqe_release(r, cqe);
		}
	} while (cqe != NULL);

#ifdef CONFIG_SENSOR_STHS34PF80_TRIGGER
	if (iodev_sqe == data->streaming_sqe) {
		const struct sths34pf80_config *cfg = dev->config;

		if (err != 0) {
			LOG_ERR("Streaming bus transfer failed (%d)", err);
			(void)gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_DISABLE);
			data->streaming_sqe = NULL;
			data->armed_sqe = NULL;
			atomic_clear(&data->busy);
			rtio_iodev_sqe_err(iodev_sqe, err);
			return;
		}

		/* Detach first; "busy" stays set until stream_submit() re-attaches */
		data->streaming_sqe = NULL;

		if (rtio_iodev_sqe_is_canceled(iodev_sqe)) {
			/* Not going to be resubmitted: release the stream */
			(void)gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_DISABLE);
			data->armed_sqe = NULL;
			atomic_clear(&data->busy);
		}

		rtio_iodev_sqe_ok(iodev_sqe, 0);
		return;
	}
#else
	ARG_UNUSED(data);
#endif

	if (err != 0) {
		LOG_ERR("Bus transfer failed (%d)", err);
		rtio_iodev_sqe_err(iodev_sqe, err);
		return;
	}

	rtio_iodev_sqe_ok(iodev_sqe, 0);
}

int sths34pf80_async_read(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe, uint16_t want,
			  bool is_drdy)
{
	const struct sths34pf80_config *dev_cfg = dev->config;
	struct sths34pf80_data *data = dev->data;
	const uint32_t min_buf_len = sizeof(struct sths34pf80_rtio_data);
	struct sths34pf80_rtio_data *edata;
	uint64_t cycles;
	uint8_t *buf;
	uint32_t buf_len;
	int rc;

	rc = rtio_sqe_rx_buf(iodev_sqe, min_buf_len, min_buf_len, &buf, &buf_len);
	if (rc != 0) {
		LOG_ERR("Failed to get a read buffer of size %u bytes (%d)", min_buf_len, rc);
		return rc;
	}

	edata = (struct sths34pf80_rtio_data *)buf;
	edata->valid = want;
	edata->is_drdy = is_drdy ? 1U : 0U;

	rc = sensor_clock_get_cycles(&cycles);
	if (rc != 0) {
		LOG_ERR("Failed to get sensor clock cycles (%d)", rc);
		return rc;
	}

	edata->timestamp = sensor_clock_cycles_to_ns(cycles);

	struct rtio_regs_list regs_list[] = {
		{
			.reg_addr = STHS34PF80_RTIO_REG_BLOCK1 | dev_cfg->read_mask,
			.bufp = edata->block1,
			.len = STHS34PF80_RTIO_LEN_BLOCK1,
		},
		{
			.reg_addr = STHS34PF80_RTIO_REG_BLOCK2 | dev_cfg->read_mask,
			.bufp = edata->block2,
			.len = STHS34PF80_RTIO_LEN_BLOCK2,
		},
	};
	struct rtio_regs regs = {
		.rtio_regs_num = ARRAY_SIZE(regs_list),
		.rtio_regs_list = regs_list,
	};

	/* Queues write+read per block, then the callback. */
	rtio_read_regs_async(data->rtio_ctx, data->iodev, dev_cfg->bus_type, &regs, iodev_sqe,
			     (void *)dev, sths34pf80_complete);

	return 0;
}

void sths34pf80_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *cfg;
	const struct sensor_chan_spec *channels;
	uint16_t want = 0;
	int rc;

	if (iodev_sqe->sqe.op != RTIO_OP_RX) {
		rtio_iodev_sqe_err(iodev_sqe, -EINVAL);
		return;
	}

	cfg = iodev_sqe->sqe.iodev->data;

	if (cfg->is_streaming) {
#ifdef CONFIG_SENSOR_STHS34PF80_TRIGGER
		sths34pf80_stream_submit(dev, iodev_sqe);
#else
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
#endif
		return;
	}

	channels = cfg->channels;

	for (size_t i = 0; i < cfg->count; i++) {
		int idx;

		if (channels[i].chan_type == SENSOR_CHAN_ALL) {
			want = STHS34PF80_ALL_VALUES;
			break;
		}

		idx = sths34pf80_chan_to_idx(channels[i].chan_type);
		if (idx >= 0) {
			want |= BIT(idx);
		}
	}

	if (want == 0) {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	rc = sths34pf80_async_read(dev, iodev_sqe, want, false);
	if (rc != 0) {
		rtio_iodev_sqe_err(iodev_sqe, rc);
	}
}
