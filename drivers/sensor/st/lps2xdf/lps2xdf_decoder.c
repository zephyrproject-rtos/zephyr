/*
 * Copyright (c) 2026 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "lps2xdf_rtio.h"

#include <string.h>
#include <zephyr/sys/byteorder.h>

#define LPS2XDF_PRESS_Q31_SHIFT 10
#define LPS2XDF_TEMP_Q31_SHIFT  9

/*
 * Convert signed, right-aligned pressure LSB into Q31 kPa.
 *
 * Pressure sensitivity:
 *   fs == 0: 4096 LSB/hPa, or 40960 LSB/kPa.
 *   fs == 1: 2048 LSB/hPa, or 20480 LSB/kPa.
 *
 * Sign-extend the 24-bit register value before using this macro.
 */
#define LPS2XDF_PRESS_TO_Q31(p_lsb, fs)                                      \
	((q31_t)(((int64_t)(p_lsb) *                                        \
		  (INT64_C(1) << (31 - LPS2XDF_PRESS_Q31_SHIFT))) /          \
		 ((fs) ? 20480 : 40960)))

/*
 * Convert signed temperature LSB into Q31 degrees Celsius.
 * Temperature sensitivity is 100 LSB per degree Celsius.
 */
#define LPS2XDF_TEMP_TO_Q31(t_lsb)                                          \
	((q31_t)(((int64_t)(t_lsb) *                                        \
		  (INT64_C(1) << (31 - LPS2XDF_TEMP_Q31_SHIFT))) / 100))

static int lps2xdf_decoder_frame_count(const uint8_t *buffer,
				      struct sensor_chan_spec chan,
				      uint16_t *count)
{
	struct lps2xdf_encoded_sample sample;
	uint8_t channel;

	if (buffer == NULL || count == NULL) {
		return -EINVAL;
	}

	*count = 0;
	if (chan.chan_idx != 0) {
		return -ENOTSUP;
	}

	switch (chan.chan_type) {
	case SENSOR_CHAN_PRESS:
		channel = LPS2XDF_SAMPLE_PRESS;
		break;
	case SENSOR_CHAN_AMBIENT_TEMP:
		channel = LPS2XDF_SAMPLE_TEMP;
		break;
	default:
		return -ENOTSUP;
	}

	memcpy(&sample, buffer, sizeof(sample));
#ifdef CONFIG_LPS2XDF_STREAM
	if ((sample.channels & LPS2XDF_SAMPLE_FIFO) != 0) {
		struct lps2xdf_encoded_fifo fifo;

		memcpy(&fifo, buffer, sizeof(fifo));
		if (fifo.count > LPS2XDF_FIFO_CAPACITY || sample.fs > 1) {
			return -EINVAL;
		}
		*count = chan.chan_type == SENSOR_CHAN_PRESS ? fifo.count : 0;
		return 0;
	}
#endif
	if (sample.fs > 1 ||
	    (sample.channels & ~(LPS2XDF_SAMPLE_PRESS | LPS2XDF_SAMPLE_TEMP |
				 LPS2XDF_SAMPLE_DRDY)) != 0) {
		return -EINVAL;
	}

	*count = (sample.channels & channel) != 0 ? 1 : 0;
	return 0;
}

static int lps2xdf_decoder_size_info(struct sensor_chan_spec chan,
				    size_t *base_size, size_t *frame_size)
{
	if (base_size == NULL || frame_size == NULL) {
		return -EINVAL;
	}
	if (chan.chan_idx != 0 ||
	    (chan.chan_type != SENSOR_CHAN_PRESS &&
	     chan.chan_type != SENSOR_CHAN_AMBIENT_TEMP)) {
		return -ENOTSUP;
	}

	*base_size = sizeof(struct sensor_q31_data);
	*frame_size = sizeof(struct sensor_q31_sample_data);
	return 0;
}

#ifdef CONFIG_LPS2XDF_STREAM
static int lps2xdf_decode_fifo(const uint8_t *buffer,
			       struct sensor_chan_spec chan, uint32_t *fit,
			       uint16_t max_count, void *data_out)
{
	struct lps2xdf_encoded_fifo fifo;
	struct sensor_q31_data *out = data_out;
	uint16_t decoded = 0;
	uint64_t history;

	memcpy(&fifo, buffer, sizeof(fifo));
	if (chan.chan_type != SENSOR_CHAN_PRESS || fifo.count == 0) {
		return -ENODATA;
	}
	if (*fit >= fifo.count) {
		return 0;
	}
	if (fifo.period_ns == 0 || fifo.period_ns > UINT32_MAX) {
		return -EINVAL;
	}

	history = (uint64_t)(fifo.count - 1 - *fit) * fifo.period_ns;
	if (history > fifo.sample.timestamp_ns) {
		return -EINVAL;
	}
	out->header.base_timestamp_ns = fifo.sample.timestamp_ns - history;
	out->shift = LPS2XDF_PRESS_Q31_SHIFT;

	while (*fit < fifo.count && decoded < max_count) {
		const uint8_t *raw_bytes = buffer + sizeof(fifo) + 3U * *fit;
		uint64_t delta = (uint64_t)decoded * fifo.period_ns;
		int32_t raw = (int32_t)sys_get_le24(raw_bytes);

		if (delta > UINT32_MAX) {
			break;
		}
		if ((raw & BIT(23)) != 0) {
			raw -= INT32_C(16777216);
		}
		out->readings[decoded].pressure =
			LPS2XDF_PRESS_TO_Q31(raw, fifo.sample.fs);
		out->readings[decoded].timestamp_delta = (uint32_t)delta;
		++decoded;
		++*fit;
	}
	out->header.reading_count = decoded;
	return decoded;
}
#endif

static int lps2xdf_decoder_decode(const uint8_t *buffer,
				 struct sensor_chan_spec chan,
				 uint32_t *fit, uint16_t max_count, void *data_out)
{
	struct lps2xdf_encoded_sample sample;
	struct sensor_q31_data *out = data_out;
	uint16_t count;
	int ret;

	if (fit == NULL || data_out == NULL || max_count == 0) {
		return -EINVAL;
	}

	ret = lps2xdf_decoder_frame_count(buffer, chan, &count);
	if (ret != 0) {
		return ret;
	}
#ifdef CONFIG_LPS2XDF_STREAM
	if ((buffer[offsetof(struct lps2xdf_encoded_sample, channels)] &
	     LPS2XDF_SAMPLE_FIFO) != 0) {
		return lps2xdf_decode_fifo(buffer, chan, fit, max_count, data_out);
	}
#endif
	if (count == 0) {
		return -ENODATA;
	}
	if (*fit != 0) {
		return 0;
	}

	memcpy(&sample, buffer, sizeof(sample));
	out->header.base_timestamp_ns = sample.timestamp_ns;
	out->header.reading_count = 1;
	out->readings[0].timestamp_delta = 0;

	if (chan.chan_type == SENSOR_CHAN_PRESS) {
		int32_t raw = (int32_t)sys_get_le24(sample.raw);

		/* Sign-extend the sensor's signed 24-bit pressure output. */
		if ((raw & BIT(23)) != 0) {
			raw -= INT32_C(16777216);
		}

		out->shift = LPS2XDF_PRESS_Q31_SHIFT;
		out->readings[0].pressure =
			LPS2XDF_PRESS_TO_Q31(raw, sample.fs);
	} else {
		int16_t raw = (int16_t)sys_get_le16(sample.raw + 3);

		out->shift = LPS2XDF_TEMP_Q31_SHIFT;
		out->readings[0].temperature = LPS2XDF_TEMP_TO_Q31(raw);
	}

	*fit = 1;
	return 1;
}

static bool lps2xdf_decoder_has_trigger(const uint8_t *buffer,
				       enum sensor_trigger_type trigger)
{
#ifdef CONFIG_LPS2XDF_STREAM
	uint8_t flags;

	if (buffer == NULL) {
		return false;
	}
	flags = buffer[offsetof(struct lps2xdf_encoded_sample, channels)];

	switch (trigger) {
	case SENSOR_TRIG_DATA_READY:
		return (flags & LPS2XDF_SAMPLE_DRDY) != 0;
	case SENSOR_TRIG_FIFO_WATERMARK:
		return (flags & LPS2XDF_SAMPLE_FIFO) != 0;
	default:
		return false;
	}
#else
	ARG_UNUSED(buffer);
	ARG_UNUSED(trigger);

	return false;
#endif
}

#define LPS2XDF_DECODER_INITIALIZER                                          \
	{                                                                  \
		.get_frame_count = lps2xdf_decoder_frame_count,              \
		.get_size_info = lps2xdf_decoder_size_info,                  \
		.decode = lps2xdf_decoder_decode,                           \
		.has_trigger = lps2xdf_decoder_has_trigger,                 \
	}

#define DT_DRV_COMPAT st_lps22df
SENSOR_DECODER_API_DT_DEFINE() = LPS2XDF_DECODER_INITIALIZER;
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_lps28dfw
SENSOR_DECODER_API_DT_DEFINE() = LPS2XDF_DECODER_INITIALIZER;
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_ilps22qs
SENSOR_DECODER_API_DT_DEFINE() = LPS2XDF_DECODER_INITIALIZER;
#undef DT_DRV_COMPAT

int lps2xdf_get_decoder(const struct device *dev,
			const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);

	if (decoder == NULL) {
		return -EINVAL;
	}

#if DT_HAS_COMPAT_STATUS_OKAY(st_lps22df)
	*decoder = &st_lps22df__decoder_api;
#elif DT_HAS_COMPAT_STATUS_OKAY(st_lps28dfw)
	*decoder = &st_lps28dfw__decoder_api;
#else
	*decoder = &st_ilps22qs__decoder_api;
#endif

	return 0;
}
