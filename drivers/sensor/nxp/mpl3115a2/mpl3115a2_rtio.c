/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_mpl3115a2

#include <zephyr/drivers/sensor_clock.h>
#include <zephyr/logging/log.h>

#include "mpl3115a2.h"

LOG_MODULE_DECLARE(mpl3115a2, CONFIG_SENSOR_LOG_LEVEL);

static void mpl3115a2_start_next(const struct device *dev);

static void mpl3115a2_complete(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe,
			       int result)
{
	struct mpl3115a2_data *data = dev->data;
	k_spinlock_key_t key;

	if (result < 0) {
		rtio_iodev_sqe_err(iodev_sqe, result);
	} else {
		rtio_iodev_sqe_ok(iodev_sqe, 0);
	}

	key = k_spin_lock(&data->lock);
	data->pending_sqe = NULL;
	k_spin_unlock(&data->lock, key);

	mpl3115a2_start_next(dev);
}

static int mpl3115a2_get_conversions(const struct sensor_read_config *read_config, bool *barometer,
				     bool *altimeter)
{
	bool temperature = false;

	if (read_config->is_streaming) {
		return -ENOTSUP;
	}

	*barometer = false;
	*altimeter = false;

	for (size_t i = 0; i < read_config->count; i++) {
		const struct sensor_chan_spec *chan_spec = &read_config->channels[i];

		if (chan_spec->chan_idx != 0) {
			return -ENOTSUP;
		}

		switch (chan_spec->chan_type) {
		case SENSOR_CHAN_ALL:
			*barometer = true;
			*altimeter = true;
			break;
		case SENSOR_CHAN_PRESS:
			*barometer = true;
			break;
		case SENSOR_CHAN_ALTITUDE:
			*altimeter = true;
			break;
		case SENSOR_CHAN_AMBIENT_TEMP:
			temperature = true;
			break;
		default:
			return -ENOTSUP;
		}
	}

	if (temperature && !*altimeter) {
		*barometer = true;
	}

	return 0;
}

static int mpl3115a2_prep_conversion(const struct device *dev, bool altimeter_mode,
				     uint8_t block[MPL3115A2_BLOCK_LEN])
{
	const struct mpl3115a2_config *config = dev->config;
	const struct mpl3115a2_data *data = dev->data;
	struct rtio_sqe *start;
	struct rtio_sqe *delay;
	struct rtio_sqe *read;

	start = i2c_rtio_copy_reg_write_byte(
		config->rtio_ctx, config->iodev, MPL3115A2_REG_CTRL_REG1,
		mpl3115a2_one_shot_ctrl_reg1(data->oversampling_exponent, altimeter_mode));
	if (start == NULL) {
		return -ENOMEM;
	}
	start->flags |= RTIO_SQE_CHAINED;

	delay = rtio_sqe_acquire(config->rtio_ctx);
	if (delay == NULL) {
		rtio_sqe_drop_all(config->rtio_ctx);
		return -ENOMEM;
	}
	rtio_sqe_prep_delay(delay, mpl3115a2_conversion_time(data->oversampling_exponent), NULL);
	delay->flags |= RTIO_SQE_CHAINED;

	read = i2c_rtio_copy_reg_burst_read(config->rtio_ctx, config->iodev, MPL3115A2_REG_STATUS,
					    block, MPL3115A2_BLOCK_LEN);
	if (read == NULL) {
		return -ENOMEM;
	}
	read->flags |= RTIO_SQE_CHAINED;

	return 0;
}

static int mpl3115a2_finish_encoding(struct rtio *r, struct rtio_iodev_sqe *iodev_sqe, int result)
{
	struct mpl3115a2_encoded_data *edata;
	struct rtio_cqe *cqe;
	uint32_t buf_len;
	uint8_t *buf;
	uint64_t cycles;
	int ret;

	while ((cqe = rtio_cqe_consume(r)) != NULL) {
		if ((result >= 0) && (cqe->result < 0)) {
			result = cqe->result;
		}
		rtio_cqe_release(r, cqe);
	}

	if (result < 0) {
		return result;
	}

	ret = rtio_sqe_rx_buf(iodev_sqe, sizeof(*edata), sizeof(*edata), &buf, &buf_len);
	if (ret != 0) {
		return ret;
	}

	edata = (struct mpl3115a2_encoded_data *)buf;
	if ((edata->has_barometer && !mpl3115a2_block_is_ready(edata->barometer)) ||
	    (edata->has_altimeter && !mpl3115a2_block_is_ready(edata->altimeter))) {
		LOG_ERR("Measurement data not ready");
		return -EIO;
	}

	ret = sensor_clock_get_cycles(&cycles);
	if (ret != 0) {
		return ret;
	}

	edata->header.base_timestamp_ns = sensor_clock_cycles_to_ns(cycles);
	edata->header.reading_count = 1U;

	return 0;
}

static void mpl3115a2_read_done(struct rtio *r, const struct rtio_sqe *sqe, int result, void *arg)
{
	const struct device *dev = arg;
	struct rtio_iodev_sqe *iodev_sqe = sqe->userdata;

	mpl3115a2_complete(dev, iodev_sqe, mpl3115a2_finish_encoding(r, iodev_sqe, result));
}

static int mpl3115a2_start_read(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct mpl3115a2_config *config = dev->config;
	const struct sensor_read_config *read_config = iodev_sqe->sqe.iodev->data;
	struct mpl3115a2_encoded_data *edata;
	struct rtio_sqe *done;
	uint32_t buf_len;
	uint8_t *buf;
	bool barometer;
	bool altimeter;
	int ret;

	ret = mpl3115a2_get_conversions(read_config, &barometer, &altimeter);
	if (ret != 0) {
		return ret;
	}

	ret = rtio_sqe_rx_buf(iodev_sqe, sizeof(*edata), sizeof(*edata), &buf, &buf_len);
	if (ret != 0) {
		return ret;
	}

	edata = (struct mpl3115a2_encoded_data *)buf;
	edata->has_barometer = barometer;
	edata->has_altimeter = altimeter;

	if (barometer) {
		ret = mpl3115a2_prep_conversion(dev, false, edata->barometer);
		if (ret != 0) {
			return ret;
		}
	}

	if (altimeter) {
		ret = mpl3115a2_prep_conversion(dev, true, edata->altimeter);
		if (ret != 0) {
			return ret;
		}
	}

	done = rtio_sqe_acquire(config->rtio_ctx);
	if (done == NULL) {
		rtio_sqe_drop_all(config->rtio_ctx);
		return -ENOMEM;
	}
	rtio_sqe_prep_callback_no_cqe(done, mpl3115a2_read_done, (void *)dev, iodev_sqe);

	return rtio_submit(config->rtio_ctx, 0);
}

static void mpl3115a2_start_next(const struct device *dev)
{
	struct mpl3115a2_data *data = dev->data;
	struct rtio_iodev_sqe *iodev_sqe;
	struct mpsc_node *node;
	k_spinlock_key_t key;
	int ret;

	key = k_spin_lock(&data->lock);
	if (data->pending_sqe != NULL) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	node = mpsc_pop(&data->io_q);
	if (node == NULL) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	iodev_sqe = CONTAINER_OF(node, struct rtio_iodev_sqe, q);
	data->pending_sqe = iodev_sqe;
	k_spin_unlock(&data->lock, key);

	ret = mpl3115a2_start_read(dev, iodev_sqe);
	if (ret < 0) {
		mpl3115a2_complete(dev, iodev_sqe, ret);
	}
}

void mpl3115a2_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	struct mpl3115a2_data *data = dev->data;

	mpsc_push(&data->io_q, &iodev_sqe->q);
	mpl3115a2_start_next(dev);
}

static int mpl3115a2_decoder_get_block(const struct mpl3115a2_encoded_data *edata,
				       struct sensor_chan_spec chan_spec, const uint8_t **block)
{
	bool present;

	if (chan_spec.chan_idx != 0) {
		return -EINVAL;
	}

	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_PRESS:
		present = edata->has_barometer;
		*block = edata->barometer;
		break;
	case SENSOR_CHAN_ALTITUDE:
		present = edata->has_altimeter;
		*block = edata->altimeter;
		break;
	case SENSOR_CHAN_AMBIENT_TEMP:
		present = edata->has_barometer || edata->has_altimeter;
		*block = edata->has_barometer ? edata->barometer : edata->altimeter;
		break;
	default:
		return -EINVAL;
	}

	return present ? 0 : -ENODATA;
}

static int mpl3115a2_decoder_get_frame_count(const uint8_t *buffer,
					     struct sensor_chan_spec chan_spec,
					     uint16_t *frame_count)
{
	const uint8_t *block;
	int ret;

	ret = mpl3115a2_decoder_get_block((const struct mpl3115a2_encoded_data *)buffer, chan_spec,
					  &block);
	if (ret != 0) {
		return ret;
	}

	*frame_count = 1U;

	return 0;
}

static int mpl3115a2_decoder_get_size_info(struct sensor_chan_spec chan_spec, size_t *base_size,
					   size_t *frame_size)
{
	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_PRESS:
	case SENSOR_CHAN_ALTITUDE:
	case SENSOR_CHAN_AMBIENT_TEMP:
		*base_size = sizeof(struct sensor_q31_data);
		*frame_size = sizeof(struct sensor_q31_sample_data);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static q31_t mpl3115a2_raw_to_q31(int32_t raw, int32_t lsb_per_unit, int8_t shift)
{
	return (q31_t)((int64_t)raw * BIT64(31 - shift) / lsb_per_unit);
}

static int mpl3115a2_decoder_decode(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
				    uint32_t *fit, uint16_t max_count, void *data_out)
{
	const struct mpl3115a2_encoded_data *edata = (const struct mpl3115a2_encoded_data *)buffer;
	struct sensor_q31_data *out = data_out;
	const uint8_t *block;
	int ret;

	if ((*fit != 0U) || (max_count == 0U)) {
		return 0;
	}

	ret = mpl3115a2_decoder_get_block(edata, chan_spec, &block);
	if (ret != 0) {
		return ret;
	}

	out->header.base_timestamp_ns = edata->header.base_timestamp_ns;
	out->header.reading_count = 1U;
	out->readings[0].timestamp_delta = 0U;

	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_PRESS:
		out->shift = MPL3115A2_PRESSURE_SHIFT;
		out->readings[0].pressure = mpl3115a2_raw_to_q31(
			mpl3115a2_block_out_p(block), MPL3115A2_PRESSURE_LSB_PER_KPA, out->shift);
		break;
	case SENSOR_CHAN_ALTITUDE:
		out->shift = MPL3115A2_ALTITUDE_SHIFT;
		out->readings[0].value = mpl3115a2_raw_to_q31(
			mpl3115a2_block_altitude(block), MPL3115A2_ALTITUDE_LSB_PER_M, out->shift);
		break;
	case SENSOR_CHAN_AMBIENT_TEMP:
		out->shift = MPL3115A2_TEMP_SHIFT;
		out->readings[0].temperature =
			mpl3115a2_raw_to_q31(mpl3115a2_block_temperature(block),
					     MPL3115A2_TEMP_LSB_PER_CELSIUS, out->shift);
		break;
	default:
		return -EINVAL;
	}

	*fit = 1U;

	return 1;
}

SENSOR_DECODER_API_DT_DEFINE() = {
	.get_frame_count = mpl3115a2_decoder_get_frame_count,
	.get_size_info = mpl3115a2_decoder_get_size_info,
	.decode = mpl3115a2_decoder_decode,
};

int mpl3115a2_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);

	*decoder = &SENSOR_DECODER_NAME();

	return 0;
}
