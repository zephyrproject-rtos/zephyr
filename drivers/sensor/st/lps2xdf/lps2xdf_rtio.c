/*
 * Copyright (c) 2026 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "lps2xdf.h"

#include <string.h>
#include <zephyr/drivers/sensor_clock.h>
#include <zephyr/dt-bindings/sensor/lps2xdf.h>

static void lps2xdf_polling_drive(const struct device *dev);

static void lps2xdf_complete(const struct device *dev,
			     struct rtio_iodev_sqe *request, int result)
{
	struct lps2xdf_data *data = dev->data;
	struct lps2xdf_polling *p = &data->async.polling;
	k_spinlock_key_t key;

	if (result == 0 && rtio_iodev_sqe_is_canceled(request)) {
		result = -ECANCELED;
	}

	/*
	 * Publish completion without releasing the active request. The runner
	 * owns notification and queue advancement, including inline failures.
	 */
	key = k_spin_lock(&p->lock);
	p->result = result;
	p->done = true;
	k_spin_unlock(&p->lock, key);

	lps2xdf_polling_drive(dev);
}

static void lps2xdf_transfer_done(struct rtio *r, const struct rtio_sqe *sqe,
				 int result, void *arg)
{
	const struct device *dev = arg;
	struct rtio_iodev_sqe *request = sqe->userdata;
	struct lps2xdf_encoded_sample *sample;
	uint8_t *buffer;
	uint32_t buffer_len;
	uint64_t cycles;
	int queued_result = rtio_flush_completion_queue(r);
	int ret = result < 0 ? result : queued_result;

	if (ret != 0) {
		lps2xdf_complete(dev, request, ret);
		return;
	}

	if (rtio_iodev_sqe_is_canceled(request)) {
		lps2xdf_complete(dev, request, -ECANCELED);
		return;
	}

	/* The receive buffer was bound before submitting the bus operation. */
	ret = rtio_sqe_rx_buf(request, sizeof(*sample), sizeof(*sample),
			      &buffer, &buffer_len);
	if (ret == 0) {
		ret = sensor_clock_get_cycles(&cycles);
	}
	if (ret != 0) {
		lps2xdf_complete(dev, request, ret);
		return;
	}

	sample = (struct lps2xdf_encoded_sample *)buffer;
	sample->timestamp_ns = sensor_clock_cycles_to_ns(cycles);
	lps2xdf_complete(dev, request, 0);
}

static void lps2xdf_submit_one_shot(const struct device *dev,
				   struct rtio_iodev_sqe *request)
{
	const struct sensor_read_config *read_cfg = request->sqe.iodev->data;
	const struct lps2xdf_config *cfg = dev->config;
	struct lps2xdf_encoded_sample *edata;
	struct rtio_regs_list regs_list[2];
	struct rtio_regs regs = {
		.rtio_regs_num = 0,
		.rtio_regs_list = regs_list,
	};
	uint8_t channels = 0;
	uint8_t *buffer;
	uint32_t buffer_len;
	int ret;

	if (rtio_iodev_sqe_is_canceled(request)) {
		lps2xdf_complete(dev, request, -ECANCELED);
		return;
	}

	for (size_t i = 0; i < read_cfg->count; ++i) {
		if (read_cfg->channels[i].chan_idx != 0) {
			lps2xdf_complete(dev, request, -ENOTSUP);
			return;
		}

		switch (read_cfg->channels[i].chan_type) {
		case SENSOR_CHAN_PRESS:
			channels |= LPS2XDF_SAMPLE_PRESS;
			break;
		case SENSOR_CHAN_AMBIENT_TEMP:
			channels |= LPS2XDF_SAMPLE_TEMP;
			break;
		case SENSOR_CHAN_ALL:
			channels |= LPS2XDF_SAMPLE_PRESS | LPS2XDF_SAMPLE_TEMP;
			break;
		default:
			lps2xdf_complete(dev, request, -ENOTSUP);
			return;
		}
	}

	if (channels == 0) {
		lps2xdf_complete(dev, request, -EINVAL);
		return;
	}

	ret = rtio_sqe_rx_buf(request, sizeof(*edata), sizeof(*edata),
			      &buffer, &buffer_len);
	if (ret != 0) {
		lps2xdf_complete(dev, request, ret);
		return;
	}

	edata = (struct lps2xdf_encoded_sample *)buffer;
	memset(edata, 0, sizeof(*edata));
	edata->channels = channels;
	edata->fs = cfg->fs;

	if ((channels & LPS2XDF_SAMPLE_PRESS) != 0) {
		/*
		 * Read LPS2XDF_PRESS_OUT_XL register where pressure
		 * data is available.
		 *
		 * STMEMSC API equivalent code for LPS22DF:
		 *
		 *   uint32_t pressure_raw;
		 *
		 *   lps22df_pressure_raw_get(&dev_ctx, &pressure_raw);
		 *
		 * Unlike STMEMSC's left-aligned result, the RTIO buffer
		 * retains the three raw register bytes.
		 */
		regs_list[regs.rtio_regs_num].reg_addr =
			lps2xdf_bus_reg(cfg->bus_type, LPS2XDF_PRESS_OUT_XL);
		regs_list[regs.rtio_regs_num].bufp = edata->raw;
		regs_list[regs.rtio_regs_num].len = 3;
		regs.rtio_regs_num++;
	}

	if ((channels & LPS2XDF_SAMPLE_TEMP) != 0) {
		/*
		 * Read LPS2XDF_TEMP_OUT_L register where temperature
		 * data is available.
		 *
		 * STMEMSC API equivalent code for LPS22DF:
		 *
		 *   int16_t temperature_raw;
		 *
		 *   lps22df_temperature_raw_get(&dev_ctx, &temperature_raw);
		 */
		regs_list[regs.rtio_regs_num].reg_addr =
			lps2xdf_bus_reg(cfg->bus_type, LPS2XDF_TEMP_OUT_L);
		regs_list[regs.rtio_regs_num].bufp = edata->raw + 3;
		regs_list[regs.rtio_regs_num].len = 2;
		regs.rtio_regs_num++;
	}

	/*
	 * Each register chunk needs two bus SQEs and one final callback.
	 * Only the polling runner submits to the private context, with one
	 * active acquisition. Preflight avoids the helper's
	 * direct request-completion path on SQE allocation failure.
	 */
	if (rtio_sqe_acquirable(cfg->rtio_ctx) < 2 * regs.rtio_regs_num + 1) {
		lps2xdf_complete(dev, request, -ENOMEM);
		return;
	}

	/*
	 * Read all requested registers in one RTIO chain. The receive buffer
	 * belongs to request and remains valid until the final callback.
	 * Register addresses are copied by the helper's tiny-write SQEs.
	 */
	rtio_read_regs_async(cfg->rtio_ctx, cfg->iodev, cfg->bus_type, &regs,
			     request, dev, lps2xdf_transfer_done);
}

/*
 * Drive accepted polling requests without recursive queue advancement.
 * No spinlock is held during bus submission or Sensor SQE completion.
 */
static void lps2xdf_polling_drive(const struct device *dev)
{
	struct lps2xdf_data *data = dev->data;
	struct lps2xdf_async *a = &data->async;
	struct lps2xdf_polling *p = &a->polling;
	struct rtio_iodev_sqe *request;
	struct mpsc_node *node;
	k_spinlock_key_t key;
	int result;

	key = k_spin_lock(&p->lock);
	if (p->driving) {
		k_spin_unlock(&p->lock, key);
		return;
	}

	p->driving = true;
	atomic_set(&a->submit_busy, 1);

	for (;;) {
		if (p->active_request != NULL) {
			if (!p->done) {
				/*
				 * An asynchronous transfer is still pending.
				 * Its callback will acquire runner ownership.
				 */
				atomic_clear(&a->submit_busy);
				p->driving = false;
				k_spin_unlock(&p->lock, key);
				return;
			}

			request = p->active_request;
			result = p->result;
			p->active_request = NULL;
			p->done = false;
			k_spin_unlock(&p->lock, key);

			/*
			 * Keep runner and POLLING ownership during notification.
			 * Reentrant submits enqueue work instead of starting it.
			 * Never access request after completing its Sensor SQE.
			 */
			if (result == 0) {
				rtio_iodev_sqe_ok(request, 0);
			} else {
				rtio_iodev_sqe_err(request, result);
			}

			key = k_spin_lock(&p->lock);
			continue;
		}

		node = mpsc_pop(&p->queue);
		if (node == NULL) {
			/*
			 * Enqueue uses the same lock: observing an empty queue
			 * and releasing polling ownership cannot lose a wakeup.
			 */
			atomic_clear(&a->submit_busy);
			p->driving = false;
			atomic_set(&a->request_state, LPS2XDF_REQUEST_IDLE);
			k_spin_unlock(&p->lock, key);
			return;
		}

		request = CONTAINER_OF(node, struct rtio_iodev_sqe, q);
		p->active_request = request;
		p->done = false;
		p->result = 0;
		k_spin_unlock(&p->lock, key);

		/*
		 * This may complete inline. The completion path only publishes
		 * its result while driving is true; iterate after helper return.
		 */
		lps2xdf_submit_one_shot(dev, request);

		/* request may already be complete; inspect only device state. */
		key = k_spin_lock(&p->lock);
	}
}

void lps2xdf_submit(const struct device *dev, struct rtio_iodev_sqe *request)
{
	const struct lps2xdf_config *cfg = dev->config;
	const struct sensor_read_config *read_cfg = request->sqe.iodev->data;
	struct lps2xdf_data *data = dev->data;
	struct lps2xdf_async *a = &data->async;
	struct lps2xdf_polling *p = &a->polling;
	k_spinlock_key_t key;

#ifdef CONFIG_LPS2XDF_STREAM
	if (read_cfg->is_streaming) {
		lps2xdf_submit_stream(dev, request);
		return;
	}
	if (atomic_get(&a->stream.active)) {
		rtio_iodev_sqe_err(request, -EBUSY);
		return;
	}
#endif

	if (read_cfg->is_streaming ||
	    (request->sqe.flags & RTIO_SQE_MULTISHOT) != 0 ||
	    cfg->rtio_ctx == NULL || cfg->iodev == NULL) {
		rtio_iodev_sqe_err(request, -ENOTSUP);
		return;
	}

	key = k_spin_lock(&p->lock);

	/*
	 * Additional polling requests share the existing reservation.
	 * Other owners, introduced by subsequent changes, remain exclusive.
	 */
	if (atomic_get(&a->request_state) != LPS2XDF_REQUEST_POLLING &&
	    !atomic_cas(&a->request_state, LPS2XDF_REQUEST_IDLE,
			LPS2XDF_REQUEST_POLLING)) {
		k_spin_unlock(&p->lock, key);
		rtio_iodev_sqe_err(request, -EBUSY);
		return;
	}

	/*
	 * Serialize enqueue with dequeue and the final transition to IDLE.
	 * The Sensor SQE stays owned by the driver until completion.
	 */
	mpsc_push(&p->queue, &request->q);
	k_spin_unlock(&p->lock, key);

	lps2xdf_polling_drive(dev);
}

int lps2xdf_async_init(const struct device *dev)
{
	struct lps2xdf_data *data = dev->data;
	struct lps2xdf_async *a = &data->async;

	mpsc_init(&a->polling.queue);
	a->polling.active_request = NULL;
	a->polling.driving = false;
	a->polling.done = false;
	a->polling.result = 0;
	atomic_set(&a->request_state, LPS2XDF_REQUEST_IDLE);
	atomic_clear(&a->submit_busy);
#ifdef CONFIG_LPS2XDF_STREAM
	a->stream.dev = dev;
	a->stream.watermark =
		((const struct lps2xdf_config *)dev->config)->fifo_watermark;
#endif

	return 0;
}
