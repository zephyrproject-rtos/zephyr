/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <math.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/ztest.h>

#define PA_PER_KPA 1000.0

#define PRESSURE_MIN_KPA     20.0
#define PRESSURE_MAX_KPA     110.0
#define TEMPERATURE_MIN_C    -40.0
#define TEMPERATURE_MAX_C    85.0
#define ALTITUDE_MIN_M       -698.0
#define ALTITUDE_MAX_M       11775.0
#define ALTITUDE_TOLERANCE_M 2.0

/* Barometric formula and power-on reset sea level pressure from the datasheet */
#define SEA_LEVEL_PRESSURE_PA 101326.0
#define ALTITUDE_SCALE_M      44330.77
#define ALTITUDE_EXPONENT     0.1902632

#define PRESSURE_TOLERANCE_KPA  0.02
#define TEMPERATURE_TOLERANCE_C 0.5
#define READ_BUFFER_SIZE        64
#define QUEUED_READ_COUNT       2

#define OVERSAMPLING_LOWEST      1
#define OVERSAMPLING_HIGHEST     128
#define NOISE_SAMPLE_COUNT       16
#define MIN_NOISE_VARIANCE_RATIO 4.0

static const struct device *const mpl3115a2 = DEVICE_DT_GET_ONE(nxp_mpl3115a2);

SENSOR_DT_READ_IODEV(mpl3115a2_iodev, DT_COMPAT_GET_ANY_STATUS_OKAY(nxp_mpl3115a2),
		     {SENSOR_CHAN_PRESS, 0}, {SENSOR_CHAN_ALTITUDE, 0},
		     {SENSOR_CHAN_AMBIENT_TEMP, 0});
RTIO_DEFINE(mpl3115a2_rtio, QUEUED_READ_COUNT, QUEUED_READ_COUNT);

static int set_oversampling(int32_t ratio)
{
	const struct sensor_value value = {.val1 = ratio};

	return sensor_attr_set(mpl3115a2, SENSOR_CHAN_ALL, SENSOR_ATTR_OVERSAMPLING, &value);
}

static double get_channel(enum sensor_channel chan)
{
	struct sensor_value value;

	zassert_ok(sensor_channel_get(mpl3115a2, chan, &value));

	return sensor_value_to_double(&value);
}

static double fetch_and_get_channel(enum sensor_channel chan)
{
	zassert_ok(sensor_sample_fetch_chan(mpl3115a2, chan));

	return get_channel(chan);
}

static double decode_channel(const struct sensor_decoder_api *decoder, const uint8_t *buf,
			     enum sensor_channel chan)
{
	struct sensor_decode_context ctx = SENSOR_DECODE_CONTEXT_INIT(decoder, buf, chan, 0);
	struct sensor_q31_data data;

	zassert_equal(sensor_decode(&ctx, &data, 1), 1, "channel %d", chan);

	return ldexp(data.readings[0].value, data.shift - 31);
}

static double pressure_variance_pa2(int32_t oversampling)
{
	double samples_pa[NOISE_SAMPLE_COUNT];
	double mean_pa = 0.0;
	double variance_pa2 = 0.0;

	zassert_ok(set_oversampling(oversampling));

	for (size_t i = 0; i < NOISE_SAMPLE_COUNT; i++) {
		samples_pa[i] = fetch_and_get_channel(SENSOR_CHAN_PRESS) * PA_PER_KPA;
		mean_pa += samples_pa[i] / NOISE_SAMPLE_COUNT;
	}

	for (size_t i = 0; i < NOISE_SAMPLE_COUNT; i++) {
		variance_pa2 += pow(samples_pa[i] - mean_pa, 2) / NOISE_SAMPLE_COUNT;
	}

	return variance_pa2;
}

static void *mpl3115a2_setup(void)
{
	zassert_true(device_is_ready(mpl3115a2), "MPL3115A2 not ready");

	return NULL;
}

static void mpl3115a2_before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(set_oversampling(OVERSAMPLING_HIGHEST));
}

ZTEST_SUITE(mpl3115a2, NULL, mpl3115a2_setup, mpl3115a2_before, NULL, NULL);

ZTEST(mpl3115a2, test_all_channels_within_operating_range)
{
	double pressure_kpa;
	double temperature_c;
	double altitude_m;

	zassert_ok(sensor_sample_fetch(mpl3115a2));

	pressure_kpa = get_channel(SENSOR_CHAN_PRESS);
	temperature_c = get_channel(SENSOR_CHAN_AMBIENT_TEMP);
	altitude_m = get_channel(SENSOR_CHAN_ALTITUDE);

	zassert_between_inclusive(pressure_kpa, PRESSURE_MIN_KPA, PRESSURE_MAX_KPA, "%.3f kPa",
				  pressure_kpa);
	zassert_between_inclusive(temperature_c, TEMPERATURE_MIN_C, TEMPERATURE_MAX_C, "%.4f C",
				  temperature_c);
	zassert_between_inclusive(altitude_m, ALTITUDE_MIN_M, ALTITUDE_MAX_M, "%.4f m", altitude_m);
}

ZTEST(mpl3115a2, test_altitude_matches_pressure)
{
	double pressure_pa = fetch_and_get_channel(SENSOR_CHAN_PRESS) * PA_PER_KPA;
	double altitude_m = fetch_and_get_channel(SENSOR_CHAN_ALTITUDE);
	double expected_altitude_m =
		ALTITUDE_SCALE_M *
		(1.0 - pow(pressure_pa / SEA_LEVEL_PRESSURE_PA, ALTITUDE_EXPONENT));

	zassert_within(altitude_m, expected_altitude_m, ALTITUDE_TOLERANCE_M,
		       "altitude %.4f m, expected %.4f m from %.2f Pa", altitude_m,
		       expected_altitude_m, pressure_pa);
}

ZTEST(mpl3115a2, test_single_channel_fetch)
{
	double temperature_c = fetch_and_get_channel(SENSOR_CHAN_AMBIENT_TEMP);

	zassert_between_inclusive(temperature_c, TEMPERATURE_MIN_C, TEMPERATURE_MAX_C, "%.4f C",
				  temperature_c);
}

ZTEST(mpl3115a2, test_unsupported_channel)
{
	struct sensor_value value;

	zassert_equal(sensor_sample_fetch_chan(mpl3115a2, SENSOR_CHAN_HUMIDITY), -ENOTSUP);
	zassert_equal(sensor_channel_get(mpl3115a2, SENSOR_CHAN_HUMIDITY, &value), -ENOTSUP);
}

ZTEST(mpl3115a2, test_oversampling_attribute)
{
	const struct sensor_value fractional = {.val1 = 2, .val2 = 500000};

	for (int32_t ratio = OVERSAMPLING_LOWEST; ratio <= OVERSAMPLING_HIGHEST; ratio *= 2) {
		zassert_ok(set_oversampling(ratio), "ratio %d", ratio);
		zassert_ok(sensor_sample_fetch(mpl3115a2), "ratio %d", ratio);
	}

	zassert_equal(set_oversampling(0), -EINVAL);
	zassert_equal(set_oversampling(3), -EINVAL);
	zassert_equal(set_oversampling(OVERSAMPLING_HIGHEST * 2), -EINVAL);
	zassert_equal(
		sensor_attr_set(mpl3115a2, SENSOR_CHAN_ALL, SENSOR_ATTR_OVERSAMPLING, &fractional),
		-EINVAL);
	zassert_equal(sensor_attr_set(mpl3115a2, SENSOR_CHAN_PRESS, SENSOR_ATTR_OVERSAMPLING,
				      &fractional),
		      -ENOTSUP);
	zassert_equal(sensor_attr_set(mpl3115a2, SENSOR_CHAN_ALL, SENSOR_ATTR_SAMPLING_FREQUENCY,
				      &fractional),
		      -ENOTSUP);
}

ZTEST(mpl3115a2, test_oversampling_reduces_noise)
{
	double lowest_variance_pa2 = pressure_variance_pa2(OVERSAMPLING_LOWEST);
	double highest_variance_pa2 = pressure_variance_pa2(OVERSAMPLING_HIGHEST);

	zassert_true(lowest_variance_pa2 > MIN_NOISE_VARIANCE_RATIO * highest_variance_pa2,
		     "variance %.3f Pa^2 at ratio %d, %.3f Pa^2 at ratio %d", lowest_variance_pa2,
		     OVERSAMPLING_LOWEST, highest_variance_pa2, OVERSAMPLING_HIGHEST);
}

ZTEST(mpl3115a2, test_read_decode_matches_fetch)
{
	static const struct {
		enum sensor_channel chan;
		double tolerance;
	} channels[] = {
		{SENSOR_CHAN_PRESS, PRESSURE_TOLERANCE_KPA},
		{SENSOR_CHAN_ALTITUDE, ALTITUDE_TOLERANCE_M},
		{SENSOR_CHAN_AMBIENT_TEMP, TEMPERATURE_TOLERANCE_C},
	};
	const struct sensor_decoder_api *decoder;
	uint8_t buf[READ_BUFFER_SIZE];

	zassert_ok(sensor_read(&mpl3115a2_iodev, &mpl3115a2_rtio, buf, sizeof(buf)));
	zassert_ok(sensor_get_decoder(mpl3115a2, &decoder));
	zassert_ok(sensor_sample_fetch(mpl3115a2));

	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		double decoded = decode_channel(decoder, buf, channels[i].chan);
		double fetched = get_channel(channels[i].chan);

		zassert_within(decoded, fetched, channels[i].tolerance,
			       "channel %d: read %.4f, fetch %.4f", channels[i].chan, decoded,
			       fetched);
	}
}

ZTEST(mpl3115a2, test_queued_reads_complete)
{
	uint8_t bufs[QUEUED_READ_COUNT][READ_BUFFER_SIZE];
	int results[QUEUED_READ_COUNT];

	for (size_t i = 0; i < QUEUED_READ_COUNT; i++) {
		struct rtio_sqe *sqe = rtio_sqe_acquire(&mpl3115a2_rtio);

		zassert_not_null(sqe);
		rtio_sqe_prep_read(sqe, &mpl3115a2_iodev, RTIO_PRIO_NORM, bufs[i], sizeof(bufs[i]),
				   NULL);
	}

	zassert_ok(rtio_submit(&mpl3115a2_rtio, QUEUED_READ_COUNT));

	for (size_t i = 0; i < QUEUED_READ_COUNT; i++) {
		struct rtio_cqe *cqe = rtio_cqe_consume_block(&mpl3115a2_rtio);

		results[i] = cqe->result;
		rtio_cqe_release(&mpl3115a2_rtio, cqe);
	}

	for (size_t i = 0; i < QUEUED_READ_COUNT; i++) {
		zassert_ok(results[i], "read %zu: %d", i, results[i]);
	}
}
