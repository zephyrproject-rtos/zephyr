/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "ens210.h"
#include "ens210_emul.h"

#define ENS210_NODE DT_NODELABEL(ens210)

/* 50 %RH in units of 1/512 %RH */
#define RAW_HUMIDITY_50_PERCENT   25600U
/* 298.15625 K (25.00625 degrees Celsius) in units of 1/64 K */
#define RAW_TEMP_25_DEGREES       19082U
/* 233.15625 K (-39.99375 degrees Celsius) in units of 1/64 K */
#define RAW_TEMP_MINUS_40_DEGREES 14922U

/* Resolution of a decoded value in micro units, rounded up */
#define Q31_LSB_MICRO(shift) ((int64_t)DIV_ROUND_UP(1000000, BIT64(31 - (shift))))

static const struct device *const dev = DEVICE_DT_GET(ENS210_NODE);
static const struct emul *const ens210_emul = EMUL_DT_GET(ENS210_NODE);

static const struct sensor_chan_spec temp_chan = {SENSOR_CHAN_AMBIENT_TEMP, 0};
static const struct sensor_chan_spec humidity_chan = {SENSOR_CHAN_HUMIDITY, 0};

SENSOR_DT_READ_IODEV(ens210_iodev, ENS210_NODE, {SENSOR_CHAN_AMBIENT_TEMP, 0},
		     {SENSOR_CHAN_HUMIDITY, 0});
RTIO_DEFINE(ens210_ctx, 1, 1);

static uint8_t buf[64];

/* Read the sensor and return the decoded value of a channel in micro units */
static int64_t read_and_decode_micro(struct sensor_chan_spec chan, int8_t *shift)
{
	const struct sensor_decoder_api *decoder;
	struct sensor_q31_data data;
	uint32_t fit = 0;

	zassert_ok(sensor_get_decoder(dev, &decoder));
	zassert_ok(sensor_read(&ens210_iodev, &ens210_ctx, buf, sizeof(buf)));
	zassert_equal(decoder->decode(buf, chan, &fit, 1, &data), 1);
	zassert_equal(fit, 1);
	zassert_equal(data.header.reading_count, 1);

	*shift = data.shift;

	/* Both channels share the layout of a Q31 sample */
	return ((int64_t)data.readings[0].value * 1000000) / (int64_t)BIT64(31 - data.shift);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_true(device_is_ready(dev));

	ens210_emul_set_value(ens210_emul, ENS210_REG_T_VAL, RAW_TEMP_25_DEGREES, true);
	ens210_emul_set_value(ens210_emul, ENS210_REG_H_VAL, RAW_HUMIDITY_50_PERCENT, true);
}

ZTEST(ens210, test_fetch_and_get)
{
	struct sensor_value val;

	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_TEMP, &val));
	zassert_equal(val.val1, 25);
	zassert_equal(val.val2, 6250);
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_HUMIDITY, &val));
	zassert_equal(val.val1, 50);
	zassert_equal(val.val2, 0);
}

ZTEST(ens210, test_fetch_and_get_negative_temperature)
{
	struct sensor_value val;

	ens210_emul_set_value(ens210_emul, ENS210_REG_T_VAL, RAW_TEMP_MINUS_40_DEGREES, true);

	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_TEMP, &val));
	zassert_equal(sensor_value_to_micro(&val), -39993750);
}

ZTEST(ens210, test_read_and_decode)
{
	int64_t micro;
	int8_t shift;

	micro = read_and_decode_micro(temp_chan, &shift);
	zassert_within(micro, 25006250, Q31_LSB_MICRO(shift), "decoded %lld udegC", micro);

	micro = read_and_decode_micro(humidity_chan, &shift);
	zassert_within(micro, 50000000, Q31_LSB_MICRO(shift), "decoded %lld u%%RH", micro);
}

ZTEST(ens210, test_read_and_decode_negative_temperature)
{
	int64_t micro;
	int8_t shift;

	ens210_emul_set_value(ens210_emul, ENS210_REG_T_VAL, RAW_TEMP_MINUS_40_DEGREES, true);

	micro = read_and_decode_micro(temp_chan, &shift);
	zassert_within(micro, -39993750, Q31_LSB_MICRO(shift), "decoded %lld udegC", micro);
}

ZTEST(ens210, test_read_and_decode_matches_fetch_and_get)
{
	static const uint16_t raw_temps[] = {
		/* -40, 0, 25, 85 and 100 degrees Celsius, rounded to 1/64 K */
		14922U, 17482U, RAW_TEMP_25_DEGREES, 22922U, 23882U,
	};
	struct sensor_value val;
	int64_t micro;
	int8_t shift;

	ARRAY_FOR_EACH(raw_temps, i) {
		ens210_emul_set_value(ens210_emul, ENS210_REG_T_VAL, raw_temps[i], true);

		zassert_ok(sensor_sample_fetch(dev));
		zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_TEMP, &val));

		micro = read_and_decode_micro(temp_chan, &shift);
		zassert_within(micro, sensor_value_to_micro(&val), Q31_LSB_MICRO(shift),
			       "raw %u: decoded %lld udegC, fetch and get %lld udegC", raw_temps[i],
			       micro, sensor_value_to_micro(&val));
	}
}

ZTEST(ens210, test_crc_error_fails_the_read)
{
	ens210_emul_corrupt_crc(ens210_emul, ENS210_REG_H_VAL);

	zassert_equal(sensor_read(&ens210_iodev, &ens210_ctx, buf, sizeof(buf)), -EIO);
}

ZTEST(ens210, test_crc_error_fails_the_fetch)
{
	ens210_emul_corrupt_crc(ens210_emul, ENS210_REG_T_VAL);

	zassert_equal(sensor_sample_fetch(dev), -EIO);
}

ZTEST_SUITE(ens210, NULL, NULL, before, NULL, NULL);
