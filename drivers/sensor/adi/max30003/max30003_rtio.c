/*
 * Copyright (c) 2026 Nainaiu Rakhaine
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT maxim_max30003

#include <string.h>

#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>
#include <zephyr/rtio/work.h>

#include "max30003.h"

LOG_MODULE_DECLARE(MAX30003, CONFIG_SENSOR_LOG_LEVEL);

static uint64_t now_ns(void)
{
	return k_ticks_to_ns_floor64(k_uptime_ticks());
}

static void encode_header(const struct device *dev, struct max30003_encoded_data *enc)
{
	struct max30003_data *data = dev->data;

	memset(enc, 0, offsetof(struct max30003_encoded_data, samples));
	enc->period_ns = max30003_sample_period_ns(dev);
	enc->gain = data->cur.gain;
}

/* One-shot read (RTIO work queue thread): the newest sample. */
static void max30003_submit_one_shot(struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *cfg = iodev_sqe->sqe.iodev->data;
	const struct device *dev = cfg->sensor;
	struct max30003_data *data = dev->data;
	struct max30003_encoded_data *enc;
	uint32_t buf_len;
	uint8_t *buf;
	int ret;

	for (size_t i = 0; i < cfg->count; i++) {
		struct sensor_chan_spec ch = cfg->channels[i];

		if (ch.chan_type != SENSOR_CHAN_VOLTAGE || ch.chan_idx != 0) {
			LOG_ERR("%s: channel %d not supported", dev->name, ch.chan_type);
			rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
			return;
		}
	}

	/* One sample: the header and a single entry of samples[] are enough. */
	ret = rtio_sqe_rx_buf(iodev_sqe, MAX30003_ENCODED_SIZE(1), MAX30003_ENCODED_SIZE(1), &buf,
			      &buf_len);
	if (ret < 0) {
		rtio_iodev_sqe_err(iodev_sqe, ret);
		return;
	}
	enc = (struct max30003_encoded_data *)buf;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = max30003_fetch_locked(dev);
	if (ret == 0 && !data->have_sample) {
		ret = -ENODATA;
	}
	if (ret == 0) {
		encode_header(dev, enc);
		enc->timestamp_ns = now_ns();
		enc->count = 1;
		enc->samples[0] = data->raw;
	}
	k_mutex_unlock(&data->lock);

	if (ret < 0) {
		rtio_iodev_sqe_err(iodev_sqe, ret);
	} else {
		rtio_iodev_sqe_ok(iodev_sqe, 0);
	}
}

void max30003_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *cfg = iodev_sqe->sqe.iodev->data;

	if (!cfg->is_streaming) {
		struct rtio_work_req *req = rtio_work_req_alloc();

		if (req == NULL) {
			rtio_iodev_sqe_err(iodev_sqe, -ENOMEM);
			return;
		}
		rtio_work_req_submit(req, iodev_sqe, max30003_submit_one_shot);
	} else {
#ifdef CONFIG_SENSOR_MAX30003_STREAM
		max30003_submit_stream(dev, iodev_sqe);
#else
		ARG_UNUSED(dev);
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
#endif
	}
}

#ifdef CONFIG_SENSOR_MAX30003_STREAM

void max30003_submit_stream(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *cfg = iodev_sqe->sqe.iodev->data;
	const struct max30003_config *dcfg = dev->config;
	struct max30003_data *data = dev->data;
	enum sensor_stream_data_opt wm_opt = SENSOR_STREAM_DATA_INCLUDE;
	struct rtio_iodev_sqe *canceled;
	uint32_t enable = 0, old_enable;
	int ret = 0;

	if (dcfg->int_gpio.port == NULL) {
		LOG_ERR("%s: streaming needs int-gpios", dev->name);
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	for (size_t i = 0; i < cfg->count; i++) {
		switch (cfg->triggers[i].trigger) {
		case SENSOR_TRIG_FIFO_WATERMARK:
			enable |= MAX30003_INT_EINT;
			wm_opt = cfg->triggers[i].opt;
			break;
		case SENSOR_TRIG_FIFO_FULL:
			enable |= MAX30003_INT_EOVF;
			break;
		default:
			LOG_ERR("%s: stream trigger %d not supported", dev->name,
				cfg->triggers[i].trigger);
			rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
			return;
		}
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->stream_sqe != NULL && !rtio_iodev_sqe_is_canceled(data->stream_sqe)) {
		k_mutex_unlock(&data->lock);
		LOG_ERR("%s: a stream is already active", dev->name);
		rtio_iodev_sqe_err(iodev_sqe, -EBUSY);
		return;
	}
	/* A canceled request the driver still holds: complete it below. */
	canceled = data->stream_sqe;
	old_enable = data->stream_enable;
	data->stream_sqe = iodev_sqe;
	data->wm_opt = wm_opt;
	if (enable != data->stream_enable) {
		data->stream_enable = enable;
		ret = max30003_write_int_enable_locked(dev);
	}
	if (ret < 0) {
		data->stream_sqe = NULL;
		data->stream_enable = old_enable;
	}
	k_mutex_unlock(&data->lock);

	if (canceled != NULL) {
		rtio_iodev_sqe_err(canceled, -ECANCELED);
	}
	if (ret < 0) {
		rtio_iodev_sqe_err(iodev_sqe, ret);
		return;
	}
	/* A watermark reached before this request still has to be reported. */
	max30003_trigger_kick(dev);
}

void max30003_stream_irq(const struct device *dev, uint32_t events)
{
	struct max30003_data *data = dev->data;
	struct rtio_iodev_sqe *sqe;
	struct max30003_encoded_data *enc;
	uint32_t buf_len;
	uint8_t *buf;
	bool overflow = false;
	unsigned int key;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);
	sqe = data->stream_sqe;
	if (sqe == NULL) {
		/* The stream was not renewed: stop interrupting for it. */
		data->stream_enable = 0;
		(void)max30003_write_int_enable_locked(dev);
		k_mutex_unlock(&data->lock);
		return;
	}
	data->stream_sqe = NULL;

	ret = rtio_sqe_rx_buf(sqe, sizeof(*enc), sizeof(*enc), &buf, &buf_len);
	if (ret < 0) {
		k_mutex_unlock(&data->lock);
		rtio_iodev_sqe_err(sqe, ret);
		return;
	}
	enc = (struct max30003_encoded_data *)buf;
	encode_header(dev, enc);
	/* 64-bit value written by the GPIO callback: read it in one piece. */
	key = irq_lock();
	enc->timestamp_ns = data->int_timestamp_ns;
	irq_unlock(key);

	if (events & MAX30003_INT_EINT) {
		enc->events |= MAX30003_EVT_WATERMARK;
		switch (data->wm_opt) {
		case SENSOR_STREAM_DATA_INCLUDE:
			ret = max30003_fifo_read_locked(dev, enc->samples, NULL,
							MAX30003_FIFO_DEPTH, &overflow);
			if (ret >= 0) {
				enc->count = (uint8_t)ret;
				enc->timestamp_ns = now_ns();
				ret = 0;
			}
			break;
		case SENSOR_STREAM_DATA_DROP:
			ret = max30003_fifo_flush_locked(dev);
			break;
		default: /* NOP: the samples stay in the FIFO */
			break;
		}
	}
	/* The overflow already reset the FIFO (max30003_handle_overflow). */
	if ((events & MAX30003_INT_EOVF) || overflow) {
		enc->events |= MAX30003_EVT_OVERFLOW;
	}
	k_mutex_unlock(&data->lock);

	if (ret < 0) {
		rtio_iodev_sqe_err(sqe, ret);
	} else {
		rtio_iodev_sqe_ok(sqe, 0);
	}
}

#endif /* CONFIG_SENSOR_MAX30003_STREAM */
