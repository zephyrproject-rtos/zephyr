/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor_clock.h>

#include "maxm86161.h"

LOG_MODULE_DECLARE(MAXM86161, CONFIG_SENSOR_LOG_LEVEL);

/* stream_mode bit set while a read chain services the current INT assertion */
#define MAXM86161_STREAM_IRQ_BUSY 1

static void maxm86161_stream_start_read(const struct device *dev);

/*
 * Claim the current INT assertion for a read chain. Both the GPIO callback and
 * the level check in maxm86161_stream_arm_irq() can see the same assertion;
 * only the first one starts a chain.
 */
static bool maxm86161_stream_claim_irq(struct maxm86161_data *data)
{
	return atomic_test_and_set_bit(&data->stream_mode, MAXM86161_STREAM_IRQ_BUSY);
}

/*
 * Arm the INT edge interrupt. INT stays low until STATUS1 is read and, with
 * AFULL_RPT, A_FULL is set again for each sample written while the FIFO is
 * above the watermark, so INT can already be low here.
 *
 * While a stream request is pending, check the INT level after arming
 * and start the next read chain directly if INT is already asserted.
 */
static int maxm86161_stream_arm_irq(const struct device *dev)
{
	const struct maxm86161_config *config = dev->config;
	struct maxm86161_data *data = dev->data;
	int ret;

	atomic_clear_bit(&data->stream_mode, MAXM86161_STREAM_IRQ_BUSY);

	ret = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_EDGE_FALLING);
	if (ret != 0) {
		return ret;
	}

	if (!atomic_test_bit(&data->stream_mode, 0) || data->iodev_sqe == NULL) {
		return 0;
	}

	ret = gpio_pin_get_dt(&config->interrupt_gpio);
	if (ret < 0) {
		return ret;
	}

	/* An edge that follows the configuration above is claimed by the GPIO callback */
	if (ret == 1 && !maxm86161_stream_claim_irq(data)) {
		(void)gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_DISABLE);
		maxm86161_stream_start_read(dev);
	}

	return 0;
}

/* Re-arm the INT interrupt. */
static void maxm86161_stream_reenable_irq(const struct device *dev)
{
	int ret;

	ret = maxm86161_stream_arm_irq(dev);
	if (ret != 0) {
		LOG_ERR("Failed to re-enable INT interrupt: %d", ret);
	}
}

/*
 * Terminal-error handler for the streaming chain: end the stream, fail
 * iodev_sqe (if any) and re-arm the interrupt. The stream state is cleared
 * before the SQE completes so that a resubmission from the completion is kept.
 */
static void maxm86161_stream_abort(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe,
				   int err)
{
	struct maxm86161_data *data = dev->data;

	data->iodev_sqe = NULL;
	data->status1_cache_ready = false;
	atomic_clear_bit(&data->stream_mode, 0);

	if (iodev_sqe != NULL) {
		rtio_iodev_sqe_err(iodev_sqe, err);
	}

	maxm86161_stream_reenable_irq(dev);
}

/* Hand the INT line to the stream and wait for its next interrupt. */
static int maxm86161_stream_arm(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	struct maxm86161_data *data = dev->data;
	int ret;

	data->iodev_sqe = iodev_sqe;

	ret = maxm86161_stream_arm_irq(dev);
	if (ret) {
		LOG_ERR("Failed to enable INT GPIO");
	}

	return ret;
}

void maxm86161_submit_stream(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *sensor_cfg = iodev_sqe->sqe.iodev->data;
	const struct maxm86161_config *config = dev->config;
	struct maxm86161_data *data = dev->data;
	uint8_t fifo_watermark_irq = 0U;
	int ret = 0;

	for (size_t i = 0; i < sensor_cfg->count; i++) {
		if (sensor_cfg->triggers[i].trigger == SENSOR_TRIG_FIFO_WATERMARK) {
			fifo_watermark_irq = 1U;
			break;
		}
	}

	/* Only the FIFO watermark interrupt completes a stream request */
	if (fifo_watermark_irq == 0U) {
		LOG_ERR("Streaming requires a FIFO watermark trigger");
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	if (data->watermark_samples == 0U) {
		LOG_ERR("Streaming requires a nonzero FIFO watermark");
		rtio_iodev_sqe_err(iodev_sqe, -EINVAL);
		return;
	}

	/*
	 * Claim the stream. Every completion clears the flag before completing its
	 * request, so only a second stream finds it set.
	 */
	if (atomic_test_and_set_bit(&data->stream_mode, 0)) {
		LOG_ERR("A stream is already active");
		rtio_iodev_sqe_err(iodev_sqe, -EBUSY);
		return;
	}

	/*
	 * A multishot request is resubmitted from its own completion, which runs
	 * in the bus interrupt with an interrupt-driven I2C controller.
	 */
	if (fifo_watermark_irq == data->fifo_watermark) {
		ret = maxm86161_stream_arm(dev, iodev_sqe);
		if (ret) {
			maxm86161_stream_abort(dev, iodev_sqe, ret);
		}
		return;
	}

	k_mutex_lock(&data->trigger_mutex, K_FOREVER);

	ret = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_DISABLE);
	if (ret) {
		LOG_ERR("Failed to disable INT GPIO");
		goto err_unlock;
	}

	ret = i2c_reg_update_byte_dt(&config->i2c, MAXM86161_REG_INT_ENABLE1,
				     MAXM86161_MSK_INT_ENABLE1_A_FULL_EN,
				     FIELD_PREP(MAXM86161_MSK_INT_ENABLE1_A_FULL_EN,
						fifo_watermark_irq));
	if (ret) {
		LOG_ERR("Failed to set A_FULL INT");
		goto err_unlock;
	}

	/* Flush FIFO */
	ret = i2c_reg_update_byte_dt(&config->i2c, MAXM86161_REG_FIFO_CONFIG2,
				     MAXM86161_MSK_FIFO_FLUSH,
				     FIELD_PREP(MAXM86161_MSK_FIFO_FLUSH, 1U));
	if (ret) {
		LOG_ERR("Failed to flush FIFO");
		goto err_unlock;
	}

	/* Clear STATUS flags by reading STATUS1/STATUS2 */
	uint8_t status[2];

	ret = i2c_burst_read_dt(&config->i2c, MAXM86161_REG_INT_STATUS1, status, sizeof(status));
	if (ret) {
		LOG_ERR("Failed to flush STATUS registers");
		goto err_unlock;
	}

	data->fifo_watermark = fifo_watermark_irq;

	ret = maxm86161_stream_arm(dev, iodev_sqe);
	if (ret) {
		goto err_unlock;
	}

	k_mutex_unlock(&data->trigger_mutex);
	return;

err_unlock:
	k_mutex_unlock(&data->trigger_mutex);
	maxm86161_stream_abort(dev, iodev_sqe, ret);
}

/* Last step of the FIFO flush chain: complete the SQE carried in userdata. */
static void maxm86161_int_en_cb(struct rtio *r, const struct rtio_sqe *sqe, int res, void *arg)
{
	const struct device *dev = (const struct device *)arg;
	struct maxm86161_data *data = dev->data;
	struct rtio_iodev_sqe *iodev_sqe = (struct rtio_iodev_sqe *)sqe->userdata;

	ARG_UNUSED(r);

	data->status1_cache_ready = false;

	if (res < 0) {
		LOG_ERR("I2C operation failed: %d", res);
		maxm86161_stream_abort(dev, iodev_sqe, res);
		return;
	}

	atomic_clear_bit(&data->stream_mode, 0);
	rtio_iodev_sqe_ok(iodev_sqe, 0);

	if (!atomic_test_bit(&data->stream_mode, 0)) {
		maxm86161_stream_reenable_irq(dev);
	}

	LOG_DBG("Complete FIFO flush callback chain");
}

static void maxm86161_flush_fifo_write_cb(struct rtio *r, const struct rtio_sqe *sqe, int res,
					  void *arg)
{
	const struct device *dev = (const struct device *)arg;
	struct maxm86161_data *data = dev->data;
	struct rtio_iodev_sqe *iodev_sqe = (struct rtio_iodev_sqe *)sqe->userdata;
	uint8_t fifo_config = data->fifo_config_cache | MAXM86161_MSK_FIFO_FLUSH;

	ARG_UNUSED(r);

	if (res < 0) {
		LOG_ERR("I2C operation failed: %d", res);
		maxm86161_stream_abort(dev, iodev_sqe, res);
		return;
	}

	struct rtio_sqe *write_sqe = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *complete_sqe = rtio_sqe_acquire(data->rtio_ctx);

	if (!write_sqe || !complete_sqe) {
		LOG_ERR("RTIO SQE pool exhausted");
		rtio_sqe_drop_all(data->rtio_ctx);
		maxm86161_stream_abort(dev, iodev_sqe, -ENOMEM);
		return;
	}

	uint8_t write_data[] = {MAXM86161_REG_FIFO_CONFIG2, fifo_config};

	rtio_sqe_prep_tiny_write(write_sqe, data->iodev, RTIO_PRIO_NORM, write_data,
				 sizeof(write_data), NULL);
	write_sqe->flags |= RTIO_SQE_CHAINED | RTIO_SQE_NO_RESPONSE;

	rtio_sqe_prep_callback_no_cqe(complete_sqe, maxm86161_int_en_cb, (void *)dev, iodev_sqe);
	rtio_submit(data->rtio_ctx, 0);
}

/*
 * Flush the FIFO, then complete iodev_sqe. The SQE is completed only at the end
 * of the chain so that a multishot resubmission cannot race with the flush.
 */
static void maxm86161_stream_flush_fifo(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	struct maxm86161_data *data = dev->data;

	struct rtio_sqe *reg_sqe = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *read_sqe = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *wr_sqe = rtio_sqe_acquire(data->rtio_ctx);

	if (!reg_sqe || !read_sqe || !wr_sqe) {
		LOG_ERR("RTIO SQE pool exhausted");
		rtio_sqe_drop_all(data->rtio_ctx);
		maxm86161_stream_abort(dev, iodev_sqe, -ENOMEM);
		return;
	}

	uint8_t reg[] = {MAXM86161_REG_FIFO_CONFIG2};

	rtio_sqe_prep_tiny_write(reg_sqe, data->iodev, RTIO_PRIO_NORM, reg, sizeof(reg), NULL);
	reg_sqe->flags |= RTIO_SQE_TRANSACTION | RTIO_SQE_NO_RESPONSE;
	rtio_sqe_prep_read(read_sqe, data->iodev, RTIO_PRIO_NORM, &data->fifo_config_cache, 1,
			   NULL);
	read_sqe->flags |= RTIO_SQE_CHAINED | RTIO_SQE_NO_RESPONSE;
	read_sqe->iodev_flags |= RTIO_IODEV_I2C_STOP | RTIO_IODEV_I2C_RESTART;

	rtio_sqe_prep_callback_no_cqe(wr_sqe, maxm86161_flush_fifo_write_cb, (void *)dev,
				      iodev_sqe);
	rtio_submit(data->rtio_ctx, 0);
}

static void maxm86161_complete_op_cb(struct rtio *r, const struct rtio_sqe *sqe, int res, void *arg)
{
	const struct device *dev = (const struct device *)arg;
	struct maxm86161_data *data = dev->data;
	struct rtio_iodev_sqe *current_sqe = (struct rtio_iodev_sqe *)sqe->userdata;

	data->status1_cache_ready = false;

	if (res < 0) {
		LOG_ERR("I2C operation failed: %d", res);
		maxm86161_stream_abort(dev, current_sqe, res);
		return;
	}

	atomic_clear_bit(&data->stream_mode, 0);
	rtio_iodev_sqe_ok(current_sqe, 0);

	if (!atomic_test_bit(&data->stream_mode, 0)) {
		maxm86161_stream_reenable_irq(dev);
	}

	LOG_DBG("Complete stream callback chain");
}

static void maxm86161_process_fifo_samples_cb(struct rtio *r, const struct rtio_sqe *sqr, int res,
					      void *arg)
{
	const struct device *dev = (const struct device *)arg;
	struct maxm86161_data *data = dev->data;
	struct rtio_iodev_sqe *current_sqe = data->iodev_sqe;
	uint8_t fifo_ovf_count =
		FIELD_GET(MAXM86161_MSK_FIFO_OVF_COUNTER, data->fifo_count_regs[0]);
	uint8_t fifo_sample_count = data->fifo_count_regs[1];
	uint16_t fifo_bytes = (uint16_t)fifo_sample_count * MAXM86161_FIFO_SAMPLE_SIZE;

	if (res < 0) {
		LOG_ERR("I2C operation failed: %d", res);
		maxm86161_stream_abort(dev, current_sqe, res);
		return;
	}

	/*
	 * Edge cases where A_FULL set again while the previous batch was drained.
	 * The STATUS1 read of this chain released INT and the FIFO holds less than a batch:
	 * keep the request pending and wait for the next watermark.
	 */
	if (current_sqe != NULL && fifo_sample_count < data->watermark_samples) {
		LOG_DBG("Stale A_FULL: %u samples in FIFO", fifo_sample_count);
		data->status1_cache_ready = false;
		maxm86161_stream_reenable_irq(dev);
		return;
	}

	data->iodev_sqe = NULL;

	if (current_sqe == NULL) {
		LOG_ERR("No pending SQE");
		rtio_sqe_drop_all(data->rtio_ctx);
		maxm86161_stream_abort(dev, NULL, -EINVAL);
		return;
	}

	if (fifo_ovf_count > 0) {
		LOG_WRN("FIFO overflow: %u samples lost", fifo_ovf_count);
	}

	const size_t min_read_size = sizeof(struct maxm86161_fifo_hdr) + MAXM86161_FIFO_SAMPLE_SIZE;
	const size_t ideal_read_size = sizeof(struct maxm86161_fifo_hdr) + fifo_bytes;
	uint8_t *buf;
	uint32_t buf_len;

	if (rtio_sqe_rx_buf(current_sqe, min_read_size, ideal_read_size, &buf, &buf_len) != 0) {
		LOG_ERR("Failed to get SQE RX buffer");
		maxm86161_stream_abort(dev, current_sqe, -ENOMEM);
		return;
	}

	struct maxm86161_fifo_hdr *hdr = (struct maxm86161_fifo_hdr *)buf;

	hdr->is_fifo = 1;
	hdr->timestamp = data->timestamp;
	hdr->int_status = data->status1_cache;
	hdr->odr = data->odr;
	hdr->fifo_ovf_count = fifo_ovf_count;

	uint32_t buf_avail = buf_len - sizeof(*hdr);
	uint32_t read_len = ROUND_DOWN(MIN(fifo_bytes, buf_avail), MAXM86161_FIFO_SAMPLE_SIZE);
	uint8_t *read_buf = buf + sizeof(*hdr);

	__ASSERT_NO_MSG(read_len % MAXM86161_FIFO_SAMPLE_SIZE == 0);

	if (read_len < fifo_bytes) {
		LOG_WRN("RX buffer truncates FIFO: %u of %u bytes", read_len, fifo_bytes);
	}

	LOG_INF("Retrieving %d samples in this stream batch.", read_len / 3);

	hdr->fifo_byte_count = read_len;
	hdr->fifo_samples = read_len / MAXM86161_FIFO_SAMPLE_SIZE;

	uint8_t reg[] = {MAXM86161_REG_FIFO_DATA_REGISTER};

	struct rtio_sqe *write_reg_addr = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *read_data_addr = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *complete_op = rtio_sqe_acquire(data->rtio_ctx);

	if (!write_reg_addr || !read_data_addr || !complete_op) {
		LOG_ERR("RTIO SQE pool exhausted");
		rtio_sqe_drop_all(data->rtio_ctx);
		maxm86161_stream_abort(dev, current_sqe, -ENOMEM);
		return;
	}

	rtio_sqe_prep_tiny_write(write_reg_addr, data->iodev, RTIO_PRIO_NORM, reg,
				 sizeof(reg), NULL);
	write_reg_addr->flags |= RTIO_SQE_TRANSACTION | RTIO_SQE_NO_RESPONSE;
	rtio_sqe_prep_read(read_data_addr, data->iodev, RTIO_PRIO_NORM, read_buf, read_len, NULL);
	read_data_addr->flags |= RTIO_SQE_CHAINED | RTIO_SQE_NO_RESPONSE;
	read_data_addr->iodev_flags |= RTIO_IODEV_I2C_STOP | RTIO_IODEV_I2C_RESTART;
	rtio_sqe_prep_callback_no_cqe(complete_op, maxm86161_complete_op_cb, (void *)dev,
				      (void *)current_sqe);
	complete_op->flags |= RTIO_SQE_NO_RESPONSE;
	rtio_submit(data->rtio_ctx, 0);
}

static void maxm86161_process_status_cb(struct rtio *r, const struct rtio_sqe *sqr, int res,
					void *arg)
{
	const struct device *dev = (const struct device *)arg;
	const struct maxm86161_config *config = dev->config;
	struct maxm86161_data *data = dev->data;
	struct rtio_iodev_sqe *current_sqe = data->iodev_sqe;
	uint8_t status1 = data->status1_cache;
	int ret = 0;

	if (res < 0) {
		LOG_ERR("I2C operation failed: %d", res);
		maxm86161_stream_abort(dev, current_sqe, res);
		return;
	}

	data->status1_cache_ready = true;

	if (!current_sqe) {
		LOG_ERR("No pending SQE");
		maxm86161_stream_abort(dev, NULL, -EINVAL);
		return;
	}

	struct sensor_read_config *read_config =
	    (struct sensor_read_config *)current_sqe->sqe.iodev->data;

	if (read_config == NULL || !read_config->is_streaming) {
		LOG_ERR("Invalid streaming config");
		maxm86161_stream_abort(dev, current_sqe, -EINVAL);
		return;
	}

	ret = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_DISABLE);
	if (ret) {
		maxm86161_stream_abort(dev, current_sqe, ret);
		return;
	}

	struct sensor_stream_trigger *fifo_watermark_cfg = NULL;

	for (int i = 0; i < read_config->count; ++i) {
		if (read_config->triggers[i].trigger == SENSOR_TRIG_FIFO_WATERMARK) {
			fifo_watermark_cfg = &read_config->triggers[i];
			continue;
		}
	}

	/* Track object detection and note the rising (object-present) transition. */
	if (FIELD_GET(MAXM86161_MSK_INT_STATUS1_PROX_INT, status1)) {
		bool was_detected = data->prox_attr.object_detected;

		data->prox_attr.object_detected = !data->prox_attr.object_detected;
		if (!was_detected && data->prox_attr.object_detected) {
			data->prox_attr.prox_transition_time = k_uptime_get();
		}
	}

	bool fifo_watermark_irq =
	    (fifo_watermark_cfg != NULL) && FIELD_GET(MAXM86161_MSK_INT_STATUS1_A_FULL, status1);

	if (!fifo_watermark_irq) {
		LOG_DBG("Not a FIFO watermark interrupt");
		maxm86161_stream_reenable_irq(dev);
		return;
	}

	enum sensor_stream_data_opt data_opt = fifo_watermark_cfg->opt;
	bool settle_suppress = false;

	/*
	 * Picket-fence settling: while proximity mode is active, suppress the
	 * FIFO burst that immediately follows a proximity transition, since those
	 * PROX samples are not yet stable.
	 */
	settle_suppress =
	    data->prox_attr.enabled &&
	    (k_uptime_get() - data->prox_attr.prox_transition_time) < MAXM86161_PROX_SETTLE_MS;

	if (data_opt == SENSOR_STREAM_DATA_NOP || data_opt == SENSOR_STREAM_DATA_DROP ||
	    settle_suppress) {
		uint8_t *buf;
		uint32_t buf_len;

		data->iodev_sqe = NULL;
		if (rtio_sqe_rx_buf(current_sqe, sizeof(struct maxm86161_fifo_hdr),
				    sizeof(struct maxm86161_fifo_hdr), &buf, &buf_len) != 0) {
			LOG_ERR("Failed to get SQE RX buffer");
			maxm86161_stream_abort(dev, current_sqe, -ENOMEM);
			return;
		}

		/* empty header data for decoder during drop sequence */
		struct maxm86161_fifo_hdr *hdr = (struct maxm86161_fifo_hdr *)buf;

		memset(buf, 0, buf_len);
		hdr->is_fifo = 1;
		hdr->timestamp = data->timestamp;
		hdr->int_status = status1;
		hdr->odr = data->odr;

		/*
		 * DROP and settle-suppression both discard the pending FIFO contents;
		 * the flush chain completes the SQE when it finishes.
		 */
		if (data_opt == SENSOR_STREAM_DATA_DROP || settle_suppress) {
			maxm86161_stream_flush_fifo(dev, current_sqe);
			return;
		}

		/* Clear before completing: completion may resubmit a multishot SQE */
		data->status1_cache_ready = false;
		atomic_clear_bit(&data->stream_mode, 0);
		rtio_iodev_sqe_ok(current_sqe, 0);

		if (!atomic_test_bit(&data->stream_mode, 0)) {
			maxm86161_stream_reenable_irq(dev);
		}

		return;
	}

	struct rtio_sqe *write_reg_addr = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *read_fifo_addr = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *check_fifo = rtio_sqe_acquire(data->rtio_ctx);

	if (!write_reg_addr || !read_fifo_addr || !check_fifo) {
		LOG_ERR("RTIO SQE pool exhausted");
		rtio_sqe_drop_all(data->rtio_ctx);
		maxm86161_stream_abort(dev, current_sqe, -ENOMEM);
		return;
	}

	/*
	 * Read OVF_COUNTER (0x06) and FIFO_DATA_COUNTER (0x07) in one burst so
	 * overflow can be detected before draining the FIFO.
	 */
	uint8_t reg[] = {MAXM86161_REG_FIFO_OVF_COUNTER};

	rtio_sqe_prep_tiny_write(write_reg_addr, data->iodev, RTIO_PRIO_NORM, reg, sizeof(reg),
				 NULL);
	write_reg_addr->flags |= RTIO_SQE_TRANSACTION | RTIO_SQE_NO_RESPONSE;
	rtio_sqe_prep_read(read_fifo_addr, data->iodev, RTIO_PRIO_NORM, data->fifo_count_regs,
			   sizeof(data->fifo_count_regs), NULL);
	read_fifo_addr->flags |= RTIO_SQE_CHAINED | RTIO_SQE_NO_RESPONSE;
	read_fifo_addr->iodev_flags |= RTIO_IODEV_I2C_STOP | RTIO_IODEV_I2C_RESTART;

	rtio_sqe_prep_callback_no_cqe(check_fifo, maxm86161_process_fifo_samples_cb, (void *)dev,
				      NULL);
	check_fifo->flags |= RTIO_SQE_NO_RESPONSE;
	rtio_submit(data->rtio_ctx, 0);
	LOG_DBG("RTIO submitted for FIFO count read");
}

/* Start the read chain */
static void maxm86161_stream_start_read(const struct device *dev)
{
	struct maxm86161_data *data = dev->data;
	struct rtio_iodev_sqe *current_sqe = data->iodev_sqe;
	int ret = 0;
	uint64_t cycles = 0U;

	if (!current_sqe) {
		LOG_ERR("No pending SQE");
		maxm86161_stream_reenable_irq(dev);
		return;
	}

	ret = sensor_clock_get_cycles(&cycles);
	if (ret) {
		LOG_ERR("Failed to get sensor clock cycles");
		maxm86161_stream_abort(dev, current_sqe, ret);
		return;
	}

	data->timestamp = sensor_clock_cycles_to_ns(cycles);

	struct rtio_sqe *write_reg_addr = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *read_status_addr = rtio_sqe_acquire(data->rtio_ctx);
	struct rtio_sqe *check_status = rtio_sqe_acquire(data->rtio_ctx);

	if (!write_reg_addr || !read_status_addr || !check_status) {
		LOG_ERR("RTIO SQE pool exhausted");
		rtio_sqe_drop_all(data->rtio_ctx);
		maxm86161_stream_abort(dev, current_sqe, -ENOMEM);
		return;
	}

	uint8_t reg[] = {MAXM86161_REG_INT_STATUS1};

	rtio_sqe_prep_tiny_write(write_reg_addr, data->iodev, RTIO_PRIO_NORM, reg, sizeof(reg),
				 NULL);
	write_reg_addr->flags |= RTIO_SQE_TRANSACTION | RTIO_SQE_NO_RESPONSE;
	rtio_sqe_prep_read(read_status_addr, data->iodev, RTIO_PRIO_NORM,
			   &data->status1_cache, 1, NULL);
	read_status_addr->flags |= RTIO_SQE_CHAINED | RTIO_SQE_NO_RESPONSE;
	read_status_addr->iodev_flags |= RTIO_IODEV_I2C_STOP | RTIO_IODEV_I2C_RESTART;

	rtio_sqe_prep_callback_no_cqe(check_status, maxm86161_process_status_cb, (void *)dev, NULL);
	check_status->flags |= RTIO_SQE_NO_RESPONSE;
	rtio_submit(data->rtio_ctx, 0);
	LOG_DBG("RTIO submitted for STATUS1 read");
}

void maxm86161_stream_irq_handler(const struct device *dev)
{
	struct maxm86161_data *data = dev->data;

	/*
	 * The level check right after re-arming INT and checking if INT was already low
	 * may have claimed this assertion already and started a read prior to this callback.
	 */
	if (maxm86161_stream_claim_irq(data)) {
		return;
	}

	maxm86161_stream_start_read(dev);
}
