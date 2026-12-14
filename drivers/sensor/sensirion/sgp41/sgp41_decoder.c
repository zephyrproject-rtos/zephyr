/*
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 * Copyright (c) 2026 Parin Baudhanwala <parin.baudhanwala@dnkmail.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT sensirion_sgp41

#include "sgp41.h"
#include <errno.h>
#include <zephyr/drivers/sensor.h>

/* Number of frames: 0 while the NOx signal is not valid (conditioning) */
static int sgp41_dec_frame_count(const uint8_t *buf, struct sensor_chan_spec chan, uint16_t *count)
{
	const struct sgp41_encoded_data *e = (const void *)buf;

	if (chan.chan_idx != 0) {
		return -EINVAL;
	}
	switch (chan.chan_type) {
	case SENSOR_CHAN_SGP41_VOC_RAW:
		*count = e->has_voc;
		return 0;
	case SENSOR_CHAN_SGP41_NOX_RAW:
		*count = e->has_nox;
		return 0;
	default:
		return -EINVAL;
	}
}

/* A single frame needs base_size, every further one adds frame_size */
static int sgp41_dec_size_info(struct sensor_chan_spec chan, size_t *base_size, size_t *frame_size)
{
	switch (chan.chan_type) {
	case SENSOR_CHAN_SGP41_VOC_RAW:
	case SENSOR_CHAN_SGP41_NOX_RAW:
		*base_size = sizeof(struct sensor_q31_data);
		*frame_size = sizeof(struct sensor_q31_sample_data);
		return 0;
	default:
		return -ENOTSUP;
	}
}

/* The SGP41 delivers one frame per measurement, so fit is 0 or 1 */
static int sgp41_dec_decode(const uint8_t *buf, struct sensor_chan_spec chan, uint32_t *fit,
			    uint16_t max_count, void *data_out)
{
	const struct sgp41_encoded_data *e = (const void *)buf;
	struct sensor_q31_data *out = data_out;
	uint16_t raw;

	ARG_UNUSED(max_count);

	if (*fit != 0) {
		return 0;
	}
	if (chan.chan_idx != 0) {
		return -EINVAL;
	}
	switch (chan.chan_type) {
	case SENSOR_CHAN_SGP41_VOC_RAW:
		if (!e->has_voc) {
			return -ENODATA;
		}
		raw = e->sraw_voc;
		break;
	case SENSOR_CHAN_SGP41_NOX_RAW:
		if (!e->has_nox) {
			return -ENODATA;
		}
		raw = e->sraw_nox;
		break;
	default:
		return -EINVAL;
	}

	out->header.base_timestamp_ns = e->timestamp;
	out->header.reading_count = 1;
	out->shift = SGP41_RAW_SHIFT;
	out->readings[0].timestamp_delta = 0;
	out->readings[0].value = (q31_t)((int32_t)raw << (31 - SGP41_RAW_SHIFT));

	*fit = 1;
	return 1;
}

SENSOR_DECODER_API_DT_DEFINE() = {
	.get_frame_count = sgp41_dec_frame_count,
	.get_size_info = sgp41_dec_size_info,
	.decode = sgp41_dec_decode,
	.has_trigger = NULL, /* SGP41 does not support triggers */
};

int sgp41_get_decoder(const struct device *dev, const struct sensor_decoder_api **api)
{
	ARG_UNUSED(dev);
	*api = &SENSOR_DECODER_NAME();
	return 0;
}
