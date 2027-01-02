/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/adc_emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/rtd.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define RTD_ABSOLUTE     DT_NODELABEL(rtd_absolute)
#define RTD_RATIOMETRIC  DT_NODELABEL(rtd_ratiometric)
#define RTD_DIFFERENTIAL DT_NODELABEL(rtd_differential)

static const struct device *const absolute_dev = DEVICE_DT_GET(RTD_ABSOLUTE);
static const struct device *const ratiometric_dev = DEVICE_DT_GET(RTD_RATIOMETRIC);
static const struct device *const differential_dev = DEVICE_DT_GET(RTD_DIFFERENTIAL);

static const struct adc_dt_spec absolute_adc = ADC_DT_SPEC_GET(RTD_ABSOLUTE);
static const struct adc_dt_spec ratiometric_adc = ADC_DT_SPEC_GET(RTD_RATIOMETRIC);
static const struct adc_dt_spec differential_adc = ADC_DT_SPEC_GET(RTD_DIFFERENTIAL);

/* Tolerance of the fixed point values converted to micro units */
#define RESISTANCE_TOLERANCE_MICRO_OHMS 4
#define LINEAR_TOLERANCE_MICRO_CELSIUS  2
/* Tolerance of the floating point Callendar-Van Dusen conversion */
#define CVD_TOLERANCE_MICRO_CELSIUS     1000

struct rtd_vector {
	/* Raw ADC code */
	uint32_t raw;
	/* Expected resistance in micro ohms */
	int64_t micro_ohms;
	/* Expected temperature in micro degrees Celsius */
	int64_t micro_celsius;
};

static int read_micro(const struct device *dev, const struct adc_dt_spec *adc, uint32_t raw,
		      enum sensor_channel chan, int64_t *micro)
{
	struct sensor_value val;
	int ret;

	zassert_ok(adc_emul_const_raw_value_set(adc->dev, adc->channel_id, raw));

	ret = sensor_sample_fetch(dev);
	if (ret != 0) {
		return ret;
	}

	ret = sensor_channel_get(dev, chan, &val);
	if (ret != 0) {
		return ret;
	}

	*micro = sensor_value_to_micro(&val);

	return 0;
}

static void check_vectors(const struct device *dev, const struct adc_dt_spec *adc,
			  const struct rtd_vector *vectors, size_t count, int64_t tolerance)
{
	int64_t micro;

	for (size_t i = 0; i < count; i++) {
		const struct rtd_vector *v = &vectors[i];

		zassert_ok(read_micro(dev, adc, v->raw, SENSOR_CHAN_RESISTANCE, &micro));
		zassert_within(micro, v->micro_ohms, RESISTANCE_TOLERANCE_MICRO_OHMS,
			       "raw %u: R %lld uOhm, expected %lld", v->raw, micro, v->micro_ohms);

		zassert_ok(read_micro(dev, adc, v->raw, SENSOR_CHAN_AMBIENT_TEMP, &micro));
		zassert_within(micro, v->micro_celsius, tolerance,
			       "raw %u: T %lld udegC, expected %lld", v->raw, micro,
			       v->micro_celsius);
	}
}

ZTEST(temperature_sense_rtd, test_ready)
{
	zassert_true(device_is_ready(absolute_dev));
	zassert_true(device_is_ready(ratiometric_dev));
	zassert_true(device_is_ready(differential_dev));
}

/*
 * 16 bit, 2048 mV reference: 31.25 uV per code. With 1 mA excitation one
 * microvolt is one milliohm. The linear model gives exactly 100 degC at
 * 138.5 ohm.
 */
ZTEST(temperature_sense_rtd, test_absolute_linear)
{
	static const struct rtd_vector vectors[] = {
		{3200, 100000000, 0},
		{4432, 138500000, 100000000},
		{1920, 60000000, -103896103},
	};

	check_vectors(absolute_dev, &absolute_adc, vectors, ARRAY_SIZE(vectors),
		      LINEAR_TOLERANCE_MICRO_CELSIUS);
}

/*
 * 16 bit, 4096 ohm reference resistor, gain 1: 62.5 milliohm per code.
 * Expected temperatures are the exact inverse of the IEC 60751
 * Callendar-Van Dusen equation.
 */
ZTEST(temperature_sense_rtd, test_ratiometric_callendar_van_dusen)
{
	static const struct rtd_vector vectors[] = {
		{1600, 100000000, 0},
		{2216, 138500000, 99985499},
		{964, 60250000, -100014409},
		{296, 18500000, -200046445},
		{4496, 281000000, 500067552},
		{6248, 390500000, 850064497},
	};

	check_vectors(ratiometric_dev, &ratiometric_adc, vectors, ARRAY_SIZE(vectors),
		      CVD_TOLERANCE_MICRO_CELSIUS);
}

/*
 * Differential 16 bit (15 bit magnitude), 4096 ohm reference resistor,
 * gain 2: 62.5 milliohm per code, Pt1000.
 */
ZTEST(temperature_sense_rtd, test_differential_gain)
{
	static const struct rtd_vector vectors[] = {
		{16000, 1000000000, 0},
		{22160, 1385000000, 100000000},
	};

	check_vectors(differential_dev, &differential_adc, vectors, ARRAY_SIZE(vectors),
		      LINEAR_TOLERANCE_MICRO_CELSIUS);
}

ZTEST(temperature_sense_rtd, test_out_of_range)
{
	int64_t micro;

	/* Shorted RTD */
	zassert_equal(read_micro(absolute_dev, &absolute_adc, 0, SENSOR_CHAN_AMBIENT_TEMP, &micro),
		      -ERANGE);

	/* Open RTD: unipolar full scale */
	zassert_equal(read_micro(ratiometric_dev, &ratiometric_adc, BIT_MASK(16),
				 SENSOR_CHAN_AMBIENT_TEMP, &micro),
		      -ERANGE);

	/* Open RTD: differential full scale */
	zassert_equal(read_micro(differential_dev, &differential_adc, BIT_MASK(15),
				 SENSOR_CHAN_RESISTANCE, &micro),
		      -ERANGE);

	/* 450 ohm is above the highest ratio to R0 of a Pt100 */
	zassert_equal(
		read_micro(ratiometric_dev, &ratiometric_adc, 7200, SENSOR_CHAN_RESISTANCE, &micro),
		-ERANGE);

	/* Negative differential sample */
	zassert_equal(read_micro(differential_dev, &differential_adc, 0xC000,
				 SENSOR_CHAN_AMBIENT_TEMP, &micro),
		      -ERANGE);
}

ZTEST(temperature_sense_rtd, test_unsupported_channel)
{
	struct sensor_value val;

	zassert_ok(adc_emul_const_raw_value_set(absolute_adc.dev, absolute_adc.channel_id, 3200));
	zassert_equal(sensor_sample_fetch_chan(absolute_dev, SENSOR_CHAN_VOLTAGE), -ENOTSUP);
	zassert_ok(sensor_sample_fetch(absolute_dev));
	zassert_equal(sensor_channel_get(absolute_dev, SENSOR_CHAN_VOLTAGE, &val), -ENOTSUP);
}

#ifdef CONFIG_SENSOR_ASYNC_API

SENSOR_DT_READ_IODEV(ratiometric_iodev, RTD_RATIOMETRIC, {SENSOR_CHAN_AMBIENT_TEMP, 0},
		     {SENSOR_CHAN_RESISTANCE, 0});
SENSOR_DT_READ_IODEV(absolute_iodev, RTD_ABSOLUTE, {SENSOR_CHAN_ALL, 0});
SENSOR_DT_READ_IODEV(unsupported_iodev, RTD_ABSOLUTE, {SENSOR_CHAN_VOLTAGE, 0});

/*
 * The completion of a read can arrive before the work queue releases the
 * submission entry, so back-to-back reads need a second entry.
 */
RTIO_DEFINE(rtd_rtio, 2, 2);

static int decode_micro(const struct device *dev, const uint8_t *buf, enum sensor_channel chan,
			int64_t *micro)
{
	const struct sensor_decoder_api *decoder;
	struct sensor_chan_spec chan_spec = {chan, 0};
	struct sensor_q31_data data;
	uint32_t fit = 0;
	int ret;

	zassert_ok(sensor_get_decoder(dev, &decoder));

	ret = decoder->decode(buf, chan_spec, &fit, 1, &data);
	if (ret < 0) {
		return ret;
	}

	zassert_equal(ret, 1);
	zassert_equal(fit, 1);
	zassert_equal(data.header.reading_count, 1);

	/* A buffer holds a single frame */
	zassert_equal(decoder->decode(buf, chan_spec, &fit, 1, &data), 0);

	*micro = (int64_t)data.readings[0].value * 1000000 / (int64_t)BIT64(31 - data.shift);

	return 0;
}

ZTEST(temperature_sense_rtd, test_read_decode_ratiometric)
{
	static const struct rtd_vector vectors[] = {
		{1600, 100000000, 0},
		{2216, 138500000, 99985499},
		{964, 60250000, -100014409},
		{6248, 390500000, 850064497},
	};
	uint8_t buf[64];
	int64_t micro;

	for (size_t i = 0; i < ARRAY_SIZE(vectors); i++) {
		const struct rtd_vector *v = &vectors[i];

		zassert_ok(adc_emul_const_raw_value_set(ratiometric_adc.dev,
							ratiometric_adc.channel_id, v->raw));
		zassert_ok(sensor_read(&ratiometric_iodev, &rtd_rtio, buf, sizeof(buf)));

		zassert_ok(decode_micro(ratiometric_dev, buf, SENSOR_CHAN_RESISTANCE, &micro));
		zassert_within(micro, v->micro_ohms, RESISTANCE_TOLERANCE_MICRO_OHMS,
			       "raw %u: R %lld uOhm, expected %lld", v->raw, micro, v->micro_ohms);

		zassert_ok(decode_micro(ratiometric_dev, buf, SENSOR_CHAN_AMBIENT_TEMP, &micro));
		zassert_within(micro, v->micro_celsius, CVD_TOLERANCE_MICRO_CELSIUS,
			       "raw %u: T %lld udegC, expected %lld", v->raw, micro,
			       v->micro_celsius);
	}
}

ZTEST(temperature_sense_rtd, test_read_decode_matches_fetch_get)
{
	uint8_t buf[64];
	int64_t fetched;
	int64_t decoded;

	zassert_ok(
		read_micro(absolute_dev, &absolute_adc, 1920, SENSOR_CHAN_AMBIENT_TEMP, &fetched));
	zassert_ok(sensor_read(&absolute_iodev, &rtd_rtio, buf, sizeof(buf)));
	zassert_ok(decode_micro(absolute_dev, buf, SENSOR_CHAN_AMBIENT_TEMP, &decoded));

	zassert_within(decoded, fetched, 1, "decoded %lld, fetched %lld", decoded, fetched);
}

ZTEST(temperature_sense_rtd, test_read_decode_shift)
{
	const struct sensor_decoder_api *decoder;
	struct sensor_q31_data data;
	uint8_t buf[64];
	uint32_t fit = 0;

	zassert_ok(adc_emul_const_raw_value_set(ratiometric_adc.dev, ratiometric_adc.channel_id,
						1600));
	zassert_ok(sensor_read(&ratiometric_iodev, &rtd_rtio, buf, sizeof(buf)));
	zassert_ok(sensor_get_decoder(ratiometric_dev, &decoder));

	zassert_equal(decoder->decode(buf, (struct sensor_chan_spec){SENSOR_CHAN_AMBIENT_TEMP, 0},
				      &fit, 1, &data),
		      1);
	zassert_equal(data.shift, RTD_TEMPERATURE_SHIFT);
	zassert_equal(data.readings[0].temperature, 0);

	/* 100 ohm in the range of 512 ohm, which holds four times R0 */
	fit = 0;
	zassert_equal(decoder->decode(buf, (struct sensor_chan_spec){SENSOR_CHAN_RESISTANCE, 0},
				      &fit, 1, &data),
		      1);
	zassert_equal(data.shift, 9);
	zassert_equal(data.readings[0].resistance, 100 * BIT(31 - 9));
}

ZTEST(temperature_sense_rtd, test_read_decode_out_of_range)
{
	uint8_t buf[64];
	int64_t micro;

	/* The read succeeds, decoding reports the open RTD */
	zassert_ok(adc_emul_const_raw_value_set(ratiometric_adc.dev, ratiometric_adc.channel_id,
						BIT_MASK(16)));
	zassert_ok(sensor_read(&ratiometric_iodev, &rtd_rtio, buf, sizeof(buf)));
	zassert_equal(decode_micro(ratiometric_dev, buf, SENSOR_CHAN_AMBIENT_TEMP, &micro),
		      -ERANGE);
	zassert_equal(decode_micro(ratiometric_dev, buf, SENSOR_CHAN_RESISTANCE, &micro), -ERANGE);
}

ZTEST(temperature_sense_rtd, test_read_unsupported_channel)
{
	uint8_t buf[64];

	zassert_equal(sensor_read(&unsupported_iodev, &rtd_rtio, buf, sizeof(buf)), -ENOTSUP);
}

ZTEST(temperature_sense_rtd, test_decoder_channels)
{
	const struct sensor_decoder_api *decoder;
	struct sensor_chan_spec temp = {SENSOR_CHAN_AMBIENT_TEMP, 0};
	struct sensor_chan_spec resistance = {SENSOR_CHAN_RESISTANCE, 0};
	struct sensor_chan_spec voltage = {SENSOR_CHAN_VOLTAGE, 0};
	uint8_t buf[64] = {0};
	uint16_t frame_count;
	size_t base_size;
	size_t frame_size;

	zassert_ok(sensor_get_decoder(absolute_dev, &decoder));

	zassert_ok(decoder->get_frame_count(buf, temp, &frame_count));
	zassert_equal(frame_count, 1);
	zassert_ok(decoder->get_frame_count(buf, resistance, &frame_count));
	zassert_equal(frame_count, 1);
	zassert_equal(decoder->get_frame_count(buf, voltage, &frame_count), -ENOTSUP);

	zassert_ok(decoder->get_size_info(temp, &base_size, &frame_size));
	zassert_equal(base_size, sizeof(struct sensor_q31_data));
	zassert_equal(frame_size, sizeof(struct sensor_q31_sample_data));
	zassert_equal(decoder->get_size_info(voltage, &base_size, &frame_size), -ENOTSUP);
}

#endif /* CONFIG_SENSOR_ASYNC_API */

ZTEST_SUITE(temperature_sense_rtd, NULL, NULL, NULL, NULL, NULL);
