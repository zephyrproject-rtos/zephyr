/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tle493d_w2b6.h"

#include <zephyr/drivers/sensor_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/rtio/rtio.h>

LOG_MODULE_DECLARE(tle493d_w2b6, CONFIG_SENSOR_LOG_LEVEL);

static void tle493d_w2b6_finish(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe, int err)
{
	struct tle493d_w2b6_data *data = dev->data;

	/* Release before completing, as the completion can already submit the next read */
	k_sem_give(&data->lock);

	if (err < 0) {
		rtio_iodev_sqe_err(iodev_sqe, err);
	} else {
		rtio_iodev_sqe_ok(iodev_sqe, 0);
	}
}

static void tle493d_w2b6_complete(struct rtio *ctx, const struct rtio_sqe *sqe, int result,
				  void *arg)
{
	struct rtio_iodev_sqe *iodev_sqe = sqe->userdata;
	const struct sensor_read_config *read_config = iodev_sqe->sqe.iodev->data;
	struct tle493d_w2b6_encoded_data *edata = arg;
	int err;

	ARG_UNUSED(result);

	err = rtio_flush_completion_queue(ctx);
	if (err < 0) {
		LOG_ERR("reading measurement failed: %d", err);
	} else {
		err = tle493d_w2b6_check_frame(edata->frame);
	}

	tle493d_w2b6_finish(read_config->sensor, iodev_sqe, err);
}

void tle493d_w2b6_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *read_config = iodev_sqe->sqe.iodev->data;
	const struct tle493d_w2b6_config *config = dev->config;
	struct tle493d_w2b6_data *data = dev->data;
	const uint32_t min_buf_len = sizeof(struct tle493d_w2b6_encoded_data);
	const uint8_t trigger = TLE493D_W2B6_CMD_TRIGGER_WRITE;
	struct tle493d_w2b6_encoded_data *edata;
	uint8_t channels = 0U;
	uint8_t *buf;
	uint32_t buf_len;
	uint64_t cycles;
	int err;

	if (read_config->is_streaming) {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	for (size_t i = 0; i < read_config->count; i++) {
		const struct sensor_chan_spec *spec = &read_config->channels[i];

		if (spec->chan_idx != 0U || tle493d_w2b6_channel_mask(spec->chan_type) == 0U) {
			LOG_ERR("unsupported channel %u:%u", spec->chan_type, spec->chan_idx);
			rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
			return;
		}

		channels |= tle493d_w2b6_channel_mask(spec->chan_type);
	}

	/* Fail instead of waiting, submit must not block */
	if (k_sem_take(&data->lock, K_NO_WAIT) != 0) {
		LOG_ERR("a measurement is already in progress");
		rtio_iodev_sqe_err(iodev_sqe, -EBUSY);
		return;
	}

	err = rtio_sqe_rx_buf(iodev_sqe, min_buf_len, min_buf_len, &buf, &buf_len);
	if (err < 0) {
		LOG_ERR("failed to get a read buffer of %u bytes", min_buf_len);
		tle493d_w2b6_finish(dev, iodev_sqe, err);
		return;
	}

	err = sensor_clock_get_cycles(&cycles);
	if (err < 0) {
		tle493d_w2b6_finish(dev, iodev_sqe, err);
		return;
	}

	edata = (struct tle493d_w2b6_encoded_data *)buf;
	edata->timestamp_ns = sensor_clock_cycles_to_ns(cycles);
	edata->sensitivity_mult = config->sensitivity_mult;
	edata->channels = channels;

	struct rtio_sqe *trigger_sqe = rtio_sqe_acquire(config->rtio_ctx);
	struct rtio_sqe *read_sqe = rtio_sqe_acquire(config->rtio_ctx);
	struct rtio_sqe *complete_sqe = rtio_sqe_acquire(config->rtio_ctx);

	if (trigger_sqe == NULL || read_sqe == NULL || complete_sqe == NULL) {
		LOG_ERR("failed to acquire RTIO submissions");
		rtio_sqe_drop_all(config->rtio_ctx);
		tle493d_w2b6_finish(dev, iodev_sqe, -ENOMEM);
		return;
	}

	/* Same bus sequence as sample_fetch: trigger write, then a 1-byte protocol frame read */
	rtio_sqe_prep_tiny_write(trigger_sqe, config->rtio_iodev, RTIO_PRIO_NORM, &trigger,
				 sizeof(trigger), NULL);
	trigger_sqe->iodev_flags |= RTIO_IODEV_I2C_STOP;
	trigger_sqe->flags |= RTIO_SQE_CHAINED;

	rtio_sqe_prep_read(read_sqe, config->rtio_iodev, RTIO_PRIO_NORM, edata->frame,
			   sizeof(edata->frame), NULL);
	read_sqe->iodev_flags |= RTIO_IODEV_I2C_STOP;
	read_sqe->flags |= RTIO_SQE_CHAINED;

	rtio_sqe_prep_callback_no_cqe(complete_sqe, tle493d_w2b6_complete, edata, iodev_sqe);

	rtio_submit(config->rtio_ctx, 0);
}
