/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT infineon_tle493d_w2b6

#include "tle493d_w2b6.h"

#include <zephyr/drivers/sensor_data_types.h>
#include <zephyr/dsp/types.h>

/* Range of the signed 12-bit raw values */
#define TLE493D_W2B6_RAW_MAX ((int32_t)BIT(11) - 1)
#define TLE493D_W2B6_RAW_MIN (-TLE493D_W2B6_RAW_MAX - 1)

/*
 * Temperature in Q31 with a shift of 10, i.e. 21 fraction bits.
 */
#define TLE493D_W2B6_TEMP_SHIFT 10
#define TLE493D_W2B6_TEMP_GAIN_Q                                                                   \
	(TLE493D_W2B6_TEMP_MILLI_C_PER_LSB * (int32_t)BIT(31 - TLE493D_W2B6_TEMP_SHIFT) / 1000)
#define TLE493D_W2B6_TEMP_OFFSET_Q                                                                 \
	(TLE493D_W2B6_TEMP_25C * (int32_t)BIT(31 - TLE493D_W2B6_TEMP_SHIFT))

#define TLE493D_W2B6_TEMP_Q_64(raw)                                                                \
	((int64_t)((raw) - TLE493D_W2B6_TEMP_RAW_AT_25C) * TLE493D_W2B6_TEMP_GAIN_Q +              \
	 TLE493D_W2B6_TEMP_OFFSET_Q)

BUILD_ASSERT(TLE493D_W2B6_TEMP_Q_64(TLE493D_W2B6_RAW_MAX) <= INT32_MAX);
BUILD_ASSERT(TLE493D_W2B6_TEMP_Q_64(TLE493D_W2B6_RAW_MIN) >= INT32_MIN);

static q31_t tle493d_w2b6_decode_temp(const struct tle493d_w2b6_encoded_data *edata)
{
	int32_t raw = tle493d_w2b6_raw_from_frame(edata->frame, SENSOR_CHAN_DIE_TEMP);

	return (raw - TLE493D_W2B6_TEMP_RAW_AT_25C) * TLE493D_W2B6_TEMP_GAIN_Q +
	       TLE493D_W2B6_TEMP_OFFSET_Q;
}

/*
 * Magnetic field in Q31 with a shift of 12, i.e. 19 fraction bits.
 */
#define TLE493D_W2B6_MAGN_SHIFT 12
#define TLE493D_W2B6_MAGN_Q_PER_LSB                                                                \
	(TLE493D_W2B6_MAGN_MILLI_GAUSS_PER_LSB * (int32_t)BIT(31 - TLE493D_W2B6_MAGN_SHIFT) / 1000)

#define TLE493D_W2B6_MAGN_Q_64(raw) ((int64_t)(raw) * TLE493D_W2B6_MAGN_Q_PER_LSB)

BUILD_ASSERT(TLE493D_W2B6_MAGN_Q_64(TLE493D_W2B6_RAW_MAX) <= INT32_MAX);
BUILD_ASSERT(TLE493D_W2B6_MAGN_Q_64(TLE493D_W2B6_RAW_MIN) >= INT32_MIN);

static q31_t tle493d_w2b6_decode_magn(const struct tle493d_w2b6_encoded_data *edata,
				      enum sensor_channel chan)
{
	int32_t scale = (edata->sensitivity_mult == 2U) ? (TLE493D_W2B6_MAGN_Q_PER_LSB / 2)
							: TLE493D_W2B6_MAGN_Q_PER_LSB;

	return tle493d_w2b6_raw_from_frame(edata->frame, chan) * scale;
}

static int tle493d_w2b6_decoder_has_channel(const struct tle493d_w2b6_encoded_data *edata,
					    struct sensor_chan_spec chan_spec)
{
	if (chan_spec.chan_idx != 0U) {
		return -ENOTSUP;
	}

	return tle493d_w2b6_has_channel(edata->channels, chan_spec.chan_type);
}

static int tle493d_w2b6_decoder_get_frame_count(const uint8_t *buffer,
						struct sensor_chan_spec chan_spec,
						uint16_t *frame_count)
{
	const struct tle493d_w2b6_encoded_data *edata =
		(const struct tle493d_w2b6_encoded_data *)buffer;
	int ret = tle493d_w2b6_decoder_has_channel(edata, chan_spec);

	if (ret < 0) {
		return ret;
	}

	*frame_count = 1U;

	return 0;
}

static int tle493d_w2b6_decoder_get_size_info(struct sensor_chan_spec chan_spec, size_t *base_size,
					      size_t *frame_size)
{
	if (chan_spec.chan_type == SENSOR_CHAN_ALL ||
	    tle493d_w2b6_channel_mask(chan_spec.chan_type) == 0U) {
		return -ENOTSUP;
	}

	return sensor_natively_supported_channel_size_info(chan_spec, base_size, frame_size);
}

static int tle493d_w2b6_decoder_decode(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
				       uint32_t *fit, uint16_t max_count, void *data_out)
{
	const struct tle493d_w2b6_encoded_data *edata =
		(const struct tle493d_w2b6_encoded_data *)buffer;

	int ret = tle493d_w2b6_decoder_has_channel(edata, chan_spec);

	if (ret < 0) {
		return ret;
	}

	if (*fit != 0U || max_count == 0U) {
		return 0;
	}

	switch (chan_spec.chan_type) {
	case SENSOR_CHAN_MAGN_X:
	case SENSOR_CHAN_MAGN_Y:
	case SENSOR_CHAN_MAGN_Z: {
		struct sensor_q31_data *out = data_out;

		out->header.base_timestamp_ns = edata->timestamp_ns;
		out->header.reading_count = 1U;
		out->shift = TLE493D_W2B6_MAGN_SHIFT;
		out->readings[0].timestamp_delta = 0U;
		out->readings[0].value = tle493d_w2b6_decode_magn(edata, chan_spec.chan_type);
		break;
	}
	case SENSOR_CHAN_MAGN_XYZ: {
		struct sensor_three_axis_data *out = data_out;

		out->header.base_timestamp_ns = edata->timestamp_ns;
		out->header.reading_count = 1U;
		out->shift = TLE493D_W2B6_MAGN_SHIFT;
		out->readings[0].timestamp_delta = 0U;
		out->readings[0].x = tle493d_w2b6_decode_magn(edata, SENSOR_CHAN_MAGN_X);
		out->readings[0].y = tle493d_w2b6_decode_magn(edata, SENSOR_CHAN_MAGN_Y);
		out->readings[0].z = tle493d_w2b6_decode_magn(edata, SENSOR_CHAN_MAGN_Z);
		break;
	}
	case SENSOR_CHAN_DIE_TEMP: {
		struct sensor_q31_data *out = data_out;

		out->header.base_timestamp_ns = edata->timestamp_ns;
		out->header.reading_count = 1U;
		out->shift = TLE493D_W2B6_TEMP_SHIFT;
		out->readings[0].timestamp_delta = 0U;
		out->readings[0].temperature = tle493d_w2b6_decode_temp(edata);
		break;
	}
	default:
		return -ENOTSUP;
	}

	*fit = 1U;

	return 1;
}

SENSOR_DECODER_API_DT_DEFINE() = {
	.get_frame_count = tle493d_w2b6_decoder_get_frame_count,
	.get_size_info = tle493d_w2b6_decoder_get_size_info,
	.decode = tle493d_w2b6_decoder_decode,
};

int tle493d_w2b6_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);

	*decoder = &SENSOR_DECODER_NAME();

	return 0;
}
