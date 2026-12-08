/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/sensor_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/rtio/work.h>
#include <zephyr/sys/util.h>

#include "temperature_sense_rtd.h"

LOG_MODULE_DECLARE(temperature_sense_rtd, CONFIG_SENSOR_LOG_LEVEL);

static bool rtd_chan_supported(struct sensor_chan_spec chan_spec)
{
	return (chan_spec.chan_idx == 0) && ((chan_spec.chan_type == SENSOR_CHAN_AMBIENT_TEMP) ||
					     (chan_spec.chan_type == SENSOR_CHAN_RESISTANCE));
}

static void rtd_submit_sync(struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *read_cfg = iodev_sqe->sqe.iodev->data;
	const struct device *dev = read_cfg->sensor;
	const struct rtd_config *config = dev->config;
	const struct temperature_sense_rtd_dt_spec *rtd = &config->rtd;
	struct rtd_encoded_data *edata;
	uint8_t *buf;
	uint32_t buf_len;
	uint64_t cycles;
	int32_t raw;
	int ret;

	ret = rtio_sqe_rx_buf(iodev_sqe, sizeof(*edata), sizeof(*edata), &buf, &buf_len);
	if (ret != 0) {
		rtio_iodev_sqe_err(iodev_sqe, ret);
		return;
	}

	/* Blocks for the ADC conversion, which is why this runs on the RTIO work queue */
	ret = rtd_read_raw(dev, &raw);
	if (ret != 0) {
		rtio_iodev_sqe_err(iodev_sqe, ret);
		return;
	}

	ret = sensor_clock_get_cycles(&cycles);
	if (ret != 0) {
		rtio_iodev_sqe_err(iodev_sqe, ret);
		return;
	}

	edata = (struct rtd_encoded_data *)buf;
	edata->timestamp = sensor_clock_cycles_to_ns(cycles);
	edata->status = (int16_t)temperature_sense_rtd_milli_ohms(rtd, raw, &edata->milli_ohms);
	edata->r_naught_ohms = rtd->r_naught_ohms;
	edata->alpha_ppm_per_celsius = rtd->alpha_ppm_per_celsius;
	edata->conversion = (uint8_t)rtd->conversion;

	rtio_iodev_sqe_ok(iodev_sqe, 0);
}

void rtd_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *read_cfg = iodev_sqe->sqe.iodev->data;
	struct rtio_work_req *req;

	ARG_UNUSED(dev);

	if (read_cfg->is_streaming) {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	for (size_t i = 0; i < read_cfg->count; i++) {
		struct sensor_chan_spec chan_spec = read_cfg->channels[i];

		if (!rtd_chan_supported(chan_spec) &&
		    !((chan_spec.chan_type == SENSOR_CHAN_ALL) && (chan_spec.chan_idx == 0))) {
			rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
			return;
		}
	}

	req = rtio_work_req_alloc();
	if (req == NULL) {
		LOG_ERR("RTIO work item allocation failed, consider increasing "
			"CONFIG_RTIO_WORKQ_POOL_ITEMS");
		rtio_iodev_sqe_err(iodev_sqe, -ENOMEM);
		return;
	}

	rtio_work_req_submit(req, iodev_sqe, rtd_submit_sync);
}

static int rtd_decoder_get_frame_count(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
				       uint16_t *frame_count)
{
	ARG_UNUSED(buffer);

	if (!rtd_chan_supported(chan_spec)) {
		return -ENOTSUP;
	}

	*frame_count = 1;

	return 0;
}

static int rtd_decoder_get_size_info(struct sensor_chan_spec chan_spec, size_t *base_size,
				     size_t *frame_size)
{
	if (!rtd_chan_supported(chan_spec)) {
		return -ENOTSUP;
	}

	*base_size = sizeof(struct sensor_q31_data);
	*frame_size = sizeof(struct sensor_q31_sample_data);

	return 0;
}

/* Express a value in micro units as q31 with the smallest shift that fits */
static void rtd_micro_to_q31(int64_t micro, int8_t *shift, q31_t *q)
{
	int64_t magnitude = (micro < 0) ? -micro : micro;
	int8_t s = 0;

	while ((s < 31) && (magnitude >= (1000000LL << s))) {
		s++;
	}

	/* |micro| < 1e6 * 2^s, so the product stays below 1e6 * 2^31 */
	*shift = s;
	*q = (q31_t)CLAMP(micro * (int64_t)BIT64(31 - s) / 1000000, INT32_MIN, INT32_MAX);
}

static int rtd_decoder_decode(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
			      uint32_t *fit, uint16_t max_count, void *data_out)
{
	const struct rtd_encoded_data *edata = (const struct rtd_encoded_data *)buffer;
	struct sensor_q31_data *out = data_out;
	int64_t micro;
	int ret;

	/* A buffer holds a single frame */
	if (*fit != 0) {
		return 0;
	}

	if ((max_count == 0) || !rtd_chan_supported(chan_spec)) {
		return -EINVAL;
	}

	if (edata->status != 0) {
		return edata->status;
	}

	if (chan_spec.chan_type == SENSOR_CHAN_RESISTANCE) {
		micro = edata->milli_ohms * 1000;
	} else {
		ret = rtd_temperature((enum temperature_sense_rtd_conversion)edata->conversion,
				      edata->r_naught_ohms, edata->alpha_ppm_per_celsius,
				      edata->milli_ohms, &micro);
		if (ret != 0) {
			return ret;
		}
	}

	out->header.base_timestamp_ns = edata->timestamp;
	out->header.reading_count = 1;
	out->readings[0].timestamp_delta = 0;
	rtd_micro_to_q31(micro, &out->shift, &out->readings[0].value);

	*fit = 1;

	return 1;
}

SENSOR_DECODER_API_DT_DEFINE() = {
	.get_frame_count = rtd_decoder_get_frame_count,
	.get_size_info = rtd_decoder_get_size_info,
	.decode = rtd_decoder_decode,
};

int rtd_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);

	*decoder = &SENSOR_DECODER_NAME();

	return 0;
}
