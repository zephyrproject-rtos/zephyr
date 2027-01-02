/*
 * Copyright (c) 2026 Swarovski Optik AG & Co KG
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/bh1730.h>
#include <zephyr/sys/byteorder.h>

#include "bh1730_reg.h"
#include "bh1730_emul.h"

#define BH1730_NODE DT_NODELABEL(bh1730)

static const struct device *const dev = DEVICE_DT_GET(BH1730_NODE);
static const struct emul *const target = EMUL_DT_GET(BH1730_NODE);

/* Helpers */
/* Load raw ADC counts into the emulated DATA0/DATA1 registers */
static void set_data(uint16_t d0, uint16_t d1)
{
	uint8_t buf[4];

	sys_put_le16(d0, &buf[0]);
	sys_put_le16(d1, &buf[2]);
	bh1730_emul_set_reg(target, BH1730_REG_DATA0LOW, buf, sizeof(buf));
}

/* Read one emulated register */
static uint8_t get_reg(uint8_t reg)
{
	uint8_t val;

	bh1730_emul_get_reg(target, reg, &val, 1);
	return val;
}

/* Datasheet formula, floating point */
static double ref_lux(uint16_t d0, uint16_t d1, int gain, uint8_t itime_reg)
{
	double r = (double)d1 / d0, k0, k1;

	if (r < 0.26) {
		k0 = 1.290;
		k1 = 2.733;
	} else if (r < 0.55) {
		k0 = 0.795;
		k1 = 0.859;
	} else if (r < 1.09) {
		k0 = 0.510;
		k1 = 0.345;
	} else if (r < 2.13) {
		k0 = 0.276;
		k1 = 0.130;
	} else {
		return 0;
	}
	double itime_ms = 2.8e-3 * 964 * (256 - itime_reg);
	double lux = (1.0 / gain) * (102.6 / itime_ms) * (k0 * d0 - k1 * d1);

	return lux > 0 ? lux : 0;
}

static int set_gain(int g)
{
	struct sensor_value v = {.val1 = g};

	return sensor_attr_set(dev, SENSOR_CHAN_LIGHT, SENSOR_ATTR_GAIN, &v);
}

static int set_itime(int ms)
{
	struct sensor_value v = {.val1 = ms};

	return sensor_attr_set(dev, SENSOR_CHAN_LIGHT, SENSOR_ATTR_BH1730_SENSOR_INTEGRATION_TIME,
			       &v);
}

static void before(void *f)
{
	ARG_UNUSED(f);
	bh1730_emul_reset(target);
	/* 103 ms -> ITIME 0xDA (reset value) */
	zassert_ok(set_itime(103));
	zassert_ok(set_gain(1));
}

BUILD_ASSERT(DT_PROP(BH1730_NODE, gain) != 0x00, "gain must differ from the reset value");
BUILD_ASSERT(DT_PROP(BH1730_NODE, itime) != 0xDA, "itime must differ from the reset value");

/* Runs once before before() resets the emulator, so the registers still hold what
 * bh1730_init() wrote. The devicetree values differ from the reset values, so this
 * fails if init does not write them.
 */
static void *setup(void)
{
	struct sensor_value v;

	zassert_true(device_is_ready(dev));
	zassert_equal(get_reg(BH1730_REG_GAIN), DT_PROP(BH1730_NODE, gain));
	zassert_equal(get_reg(BH1730_REG_TIMING), DT_PROP(BH1730_NODE, itime));
	zassert_ok(sensor_attr_get(dev, SENSOR_CHAN_LIGHT, SENSOR_ATTR_GAIN, &v));
	zassert_equal(v.val1, 64);

	return NULL;
}

ZTEST_SUITE(bh1730, NULL, setup, before, NULL, NULL);

ZTEST(bh1730, test_raw_channels)
{
	struct sensor_value v;

	set_data(1234, 567);
	zassert_ok(sensor_sample_fetch(dev));
	zassert_true(get_reg(BH1730_REG_CONTROL) & BH1730_CONTROL_ADC_EN);
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_LIGHT, &v));
	zassert_equal(v.val1, 1234);
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_IR, &v));
	zassert_equal(v.val1, 567);
}

ZTEST(bh1730, test_unsupported_channel)
{
	struct sensor_value v;

	zassert_equal(sensor_sample_fetch_chan(dev, SENSOR_CHAN_PRESS), -ENOTSUP);
	zassert_equal(sensor_channel_get(dev, SENSOR_CHAN_PRESS, &v), -ENOTSUP);
}

ZTEST(bh1730, test_lux_matches_datasheet_default)
{
	static const uint16_t cases[][2] = {
		{20000, 2000}, {20000, 8000}, {20000, 15000}, {20000, 30000}, {5000, 100}};
	struct sensor_value v;

	for (int i = 0; i < ARRAY_SIZE(cases); i++) {
		uint16_t d0 = cases[i][0];
		uint16_t d1 = cases[i][1];

		set_data(d0, d1);
		zassert_ok(sensor_sample_fetch(dev));
		zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_LIGHT, &v));
		double expected = ref_lux(d0, d1, 1, 0xDA);

		zassert_within(v.val1, expected, expected * 0.02 + 1, "case %d: got %d expected %f",
			       i, v.val1, expected);
	}
}

ZTEST(bh1730, test_lux_zero_cases)
{
	struct sensor_value v;

	set_data(0, 100);

	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_LIGHT, &v));
	zassert_equal(v.val1, 0);

	set_data(1000, 3000); /* ratio >= 2.13 */
	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_LIGHT, &v));
	zassert_equal(v.val1, 0);
}

ZTEST(bh1730, test_gain_set_get_roundtrip)
{
	static const struct {
		int gain;
		uint8_t reg;
	} g[] = {{1, 0}, {2, 1}, {64, 2}, {128, 3}};
	struct sensor_value v;

	for (int i = 0; i < ARRAY_SIZE(g); i++) {
		zassert_ok(set_gain(g[i].gain), "gain %d", g[i].gain);
		zassert_equal(get_reg(BH1730_REG_GAIN), g[i].reg);
		zassert_ok(sensor_attr_get(dev, SENSOR_CHAN_LIGHT, SENSOR_ATTR_GAIN, &v));
		zassert_equal(v.val1, g[i].gain);
		zassert_equal(v.val2, 0);
	}
}

ZTEST(bh1730, test_gain_invalid)
{
	zassert_equal(set_gain(3), -EINVAL);
	zassert_equal(set_gain(0), -EINVAL);
	zassert_equal(set_gain(-65535), -EINVAL); /* would alias to 1 through uint16_t */
	zassert_equal(set_gain(129), -EINVAL);
	/* register untouched */
	zassert_equal(get_reg(BH1730_REG_GAIN), 0);
}

ZTEST(bh1730, test_lux_scales_with_gain)
{
	static const int gains[] = {1, 2, 64, 128};
	struct sensor_value v;
	uint16_t d0 = 60000;
	uint16_t d1 = 6000;

	set_data(d0, d1);

	for (int i = 0; i < ARRAY_SIZE(gains); i++) {
		zassert_ok(set_gain(gains[i]));
		zassert_ok(sensor_sample_fetch(dev));
		zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_LIGHT, &v));
		double expected = ref_lux(d0, d1, gains[i], 0xDA);

		zassert_within(v.val1, expected, expected * 0.02 + 1, "gain %d: got %d expected %f",
			       gains[i], v.val1, expected);
	}
}

ZTEST(bh1730, test_itime_set_get)
{
	struct sensor_value v;

	zassert_ok(set_itime(200));
	zassert_equal(get_reg(BH1730_REG_TIMING), 182);
	zassert_ok(sensor_attr_get(dev, SENSOR_CHAN_LIGHT,
				   SENSOR_ATTR_BH1730_SENSOR_INTEGRATION_TIME, &v));
	zassert_within(v.val1, 200, 1, "got %d", v.val1);

	zassert_ok(set_itime(3));
	zassert_equal(get_reg(BH1730_REG_TIMING), 255);
	zassert_ok(set_itime(688));
	zassert_equal(get_reg(BH1730_REG_TIMING), 1);
	/* 0x00 is manual integration mode and must never be programmed */
	zassert_equal(set_itime(690), -EINVAL);
	zassert_equal(get_reg(BH1730_REG_TIMING), 1);
}

ZTEST(bh1730, test_itime_out_of_range)
{
	uint8_t before_reg = get_reg(BH1730_REG_TIMING);

	zassert_equal(set_itime(2), -EINVAL);
	zassert_equal(set_itime(689), -EINVAL);
	zassert_equal(set_itime(691), -EINVAL);
	zassert_equal(set_itime(0), -EINVAL);
	zassert_equal(set_itime(-5), -EINVAL);
	zassert_equal(get_reg(BH1730_REG_TIMING), before_reg);
}

ZTEST(bh1730, test_lux_scales_with_itime)
{
	struct sensor_value v;
	uint16_t d0 = 20000;
	uint16_t d1 = 2000;

	set_data(d0, d1);
	zassert_ok(set_itime(200));
	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_LIGHT, &v));
	double expected = ref_lux(d0, d1, 1, get_reg(BH1730_REG_TIMING));

	zassert_within(v.val1, expected, expected * 0.02 + 1, "got %d expected %f", v.val1,
		       expected);
}

ZTEST(bh1730, test_unknown_attr)
{
	struct sensor_value v = {.val1 = 1};

	zassert_equal(sensor_attr_set(dev, SENSOR_CHAN_LIGHT, SENSOR_ATTR_SAMPLING_FREQUENCY, &v),
		      -ENOTSUP);
	zassert_equal(sensor_attr_get(dev, SENSOR_CHAN_LIGHT, SENSOR_ATTR_SAMPLING_FREQUENCY, &v),
		      -ENOTSUP);
	zassert_equal(sensor_attr_set(dev, SENSOR_CHAN_PRESS, SENSOR_ATTR_GAIN, &v), -ENOTSUP);
}

/* Settings change between fetch and get must not rescale already-captured data */
ZTEST(bh1730, test_attr_change_after_fetch_keeps_lux)
{
	struct sensor_value a, b;

	set_data(20000, 2000);
	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_LIGHT, &a));
	zassert_ok(set_gain(64));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_LIGHT, &b));
	zassert_equal(a.val1, b.val1, "lux changed %d -> %d without a new fetch", a.val1, b.val1);
}

/* Every value attr_get reports must be accepted by attr_set and map to the same register */
ZTEST(bh1730, test_itime_get_set_roundtrip_all_regs)
{
	struct sensor_value v;

	for (int ms = 3; ms <= 688; ms++) {
		zassert_ok(set_itime(ms), "set %d", ms);
		uint8_t reg = get_reg(BH1730_REG_TIMING);

		zassert_not_equal(reg, 0, "set %d ms programmed ITIME 0x00", ms);

		zassert_ok(sensor_attr_get(dev, SENSOR_CHAN_LIGHT,
					   SENSOR_ATTR_BH1730_SENSOR_INTEGRATION_TIME, &v));
		zassert_ok(set_itime(v.val1), "set %d ms -> reg %u -> get %d ms rejected", ms, reg,
			   v.val1);
		zassert_equal(get_reg(BH1730_REG_TIMING), reg,
			      "set %d -> reg %u -> get %d -> reg %u", ms, reg, v.val1,
			      get_reg(BH1730_REG_TIMING));
	}
}

ZTEST(bh1730, test_itime_readback_exact)
{
	struct sensor_value v;

	zassert_ok(set_itime(3));
	zassert_ok(sensor_attr_get(dev, SENSOR_CHAN_LIGHT,
				   SENSOR_ATTR_BH1730_SENSOR_INTEGRATION_TIME, &v));
	zassert_equal(v.val1, 3, "got %d", v.val1);
	zassert_ok(set_itime(200));
	zassert_ok(sensor_attr_get(dev, SENSOR_CHAN_LIGHT,
				   SENSOR_ATTR_BH1730_SENSOR_INTEGRATION_TIME, &v));
	zassert_equal(v.val1, 200, "got %d", v.val1);
}

/* Datasheet: Tmt = Tint * (964 * (256 - ITIME) + 714), with the maximum Tint of 4 us */
static uint64_t tmt_max_us(uint8_t itime_reg)
{
	return 4U * (964U * (256U - itime_reg) + 714U);
}

ZTEST(bh1730, test_fetch_waits_measurement_time)
{
	static const int itime_ms[] = {3, 103, 200, 688};

	set_data(1000, 100);
	for (size_t i = 0; i < ARRAY_SIZE(itime_ms); i++) {
		zassert_ok(set_itime(itime_ms[i]));
		uint8_t itime_reg = get_reg(BH1730_REG_TIMING);
		int64_t start = k_uptime_ticks();

		zassert_ok(sensor_sample_fetch(dev));
		uint64_t elapsed_time_us = k_ticks_to_us_floor64(k_uptime_ticks() - start);

		zassert_true(elapsed_time_us >= tmt_max_us(itime_reg),
			     "ITIME 0x%02x: waited %llu us, Tmt %llu us", itime_reg,
			     elapsed_time_us, tmt_max_us(itime_reg));
	}
}
