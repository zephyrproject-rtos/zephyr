/*
 * Copyright (c) 2026 Nainaiu Rakhaine
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT maxim_max30003

#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor_data_types.h>

#include "max30003.h"

/*
 * Input-referred voltage: V = counts * VREF / (2^17 * gain), VREF = 1 V.
 * |V| stays below 1 / 20 V (gain 20), under 2^-4 V, so the q31 value uses
 * shift -4: value = V * 2^35 = counts * 2^18 / gain.
 */
#define MAX30003_Q31_SHIFT (-4)

static bool voltage_channel(struct sensor_chan_spec ch)
{
	return ch.chan_type == SENSOR_CHAN_VOLTAGE && ch.chan_idx == 0;
}

static int max30003_decoder_get_frame_count(const uint8_t *buffer, struct sensor_chan_spec ch,
					    uint16_t *frame_count)
{
	const struct max30003_encoded_data *enc = (const struct max30003_encoded_data *)buffer;

	if (!voltage_channel(ch)) {
		return -ENOTSUP;
	}
	*frame_count = enc->count;
	return 0;
}

static int max30003_decoder_get_size_info(struct sensor_chan_spec ch, size_t *base_size,
					  size_t *frame_size)
{
	if (!voltage_channel(ch)) {
		return -ENOTSUP;
	}
	*base_size = sizeof(struct sensor_q31_data);
	*frame_size = sizeof(struct sensor_q31_sample_data);
	return 0;
}

static int max30003_decoder_decode(const uint8_t *buffer, struct sensor_chan_spec ch,
				   uint32_t *fit, uint16_t max_count, void *data_out)
{
	const struct max30003_encoded_data *enc = (const struct max30003_encoded_data *)buffer;
	struct sensor_q31_data *out = data_out;
	uint32_t first = *fit;
	uint16_t n = 0;

	if (!voltage_channel(ch)) {
		return -ENOTSUP;
	}
	if (first >= enc->count || max_count == 0) {
		return 0;
	}

	/* timestamp_ns is the newest sample: back-date the first decoded one. */
	out->header.base_timestamp_ns =
		enc->timestamp_ns - (uint64_t)(enc->count - 1U - first) * enc->period_ns;
	out->shift = MAX30003_Q31_SHIFT;

	while (first + n < enc->count && n < max_count) {
		int64_t counts = enc->samples[first + n];

		out->readings[n].timestamp_delta = n * enc->period_ns;
		out->readings[n].voltage = (q31_t)((counts * (1LL << 18)) / enc->gain);
		n++;
	}
	out->header.reading_count = n;
	*fit = first + n;
	return n;
}

static bool max30003_decoder_has_trigger(const uint8_t *buffer, enum sensor_trigger_type trigger)
{
	const struct max30003_encoded_data *enc = (const struct max30003_encoded_data *)buffer;

	switch (trigger) {
	case SENSOR_TRIG_FIFO_WATERMARK:
		return (enc->events & MAX30003_EVT_WATERMARK) != 0;
	case SENSOR_TRIG_FIFO_FULL:
		return (enc->events & MAX30003_EVT_OVERFLOW) != 0;
	default:
		return false;
	}
}

SENSOR_DECODER_API_DT_DEFINE() = {
	.get_frame_count = max30003_decoder_get_frame_count,
	.get_size_info = max30003_decoder_get_size_info,
	.decode = max30003_decoder_decode,
	.has_trigger = max30003_decoder_has_trigger,
};

int max30003_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);
	*decoder = &SENSOR_DECODER_NAME();
	return 0;
}
