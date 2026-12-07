/*
 * Copyright (c) 2026 Innoseis Sensor Technologies B.V.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/util.h>

#include "ntc_thermistor.h"

/*
 * Include the driver source to get access to its static compensation tables.
 * No devicetree instances exist in this test, so the device/API code is unused.
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-const-variable"
#include "ntc_thermistor.c"
#pragma GCC diagnostic pop

/* 47k NTC with 47k pull-up to 1.8 V, as used for the clock and mems temperature */
static const struct ntc_config cfg_ncp15wb473 = {
	.connected_positive = false,
	.pullup_uv = 1800000,
	.pullup_ohm = 47000,
	.pulldown_ohm = 0,
	.type = {
		.comp = comp_murata_ncp15wb473,
		.n_comp = ARRAY_SIZE(comp_murata_ncp15wb473),
	},
};

static int32_t mv_to_temp_mc(int mv)
{
	uint32_t ohm = ntc_get_ohm_of_thermistor(&cfg_ncp15wb473, mv);

	return ntc_get_temp_mc(&cfg_ncp15wb473.type, ohm);
}

/*
 * ADC readings (mV) seen in the field around -15 .. -18 degC. The -25 .. -15 degC
 * table segment spans 294952 ohm; with 32-bit math (y1 - y0) * (x - x0) overflowed
 * for ohm < 441054, making readings jump ~14.56 degC too low.
 */
ZTEST(ntc_thermistor, test_ncp15wb473_measured_mv)
{
	static const struct {
		int mv;
		int32_t expected_mc;
		int32_t overflow_mc; /* value reported by the broken implementation */
	} cases[] = {
		{ 1592, -14928, -14928 }, /* -5 .. -15 segment, never affected */
		{ 1593, -15029, -29590 }, /* first reading in the -15 .. -25 segment */
		{ 1594, -15096, -29657 },
		{ 1598, -15372, -29933 },
		{ 1615, -16677, -31238 },
		{ 1624, -17470, -32030 },
		{ 1626, -17657, -32218 }, /* last overflowing reading */
		{ 1627, -17752, -17752 }, /* ohm > 441054: no overflow */
		{ 1659, -21515, -21515 },
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		int32_t temp = mv_to_temp_mc(cases[i].mv);

		zassert_equal(temp, cases[i].expected_mc,
			      "%d mV: got %d m°C, expected %d m°C (overflow gave %d m°C)",
			      cases[i].mv, temp, cases[i].expected_mc, cases[i].overflow_mc);
	}
}

/* Resistances right at the overflow threshold of the -25 .. -15 degC segment */
ZTEST(ntc_thermistor, test_ncp15wb473_overflow_threshold)
{
	static const struct {
		unsigned int ohm;
		int32_t expected_mc;
	} cases[] = {
		{ 441055, -17720 },
		{ 441054, -17720 }, /* largest |product| that still fits in int32 */
		{ 441053, -17720 }, /* overflowed to -32280 */
		{ 441000, -17718 }, /* overflowed to -32278 */
		{ 360851, -15001 }, /* overflowed to -29561 */
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		int32_t temp = ntc_get_temp_mc(&cfg_ncp15wb473.type, cases[i].ohm);

		zassert_equal(temp, cases[i].expected_mc, "%u ohm: got %d m°C, expected %d m°C",
			      cases[i].ohm, temp, cases[i].expected_mc);
	}
}

/* Table points must map exactly; outside the table the result is clamped */
ZTEST(ntc_thermistor, test_ncp15wb473_table_points)
{
	for (size_t i = 0; i < ARRAY_SIZE(comp_murata_ncp15wb473); i++) {
		int32_t temp = ntc_get_temp_mc(&cfg_ncp15wb473.type, comp_murata_ncp15wb473[i].ohm);

		zassert_equal(temp, comp_murata_ncp15wb473[i].temp_c * 1000, "%u ohm: got %d m°C",
			      comp_murata_ncp15wb473[i].ohm, temp);
	}

	zassert_equal(ntc_get_temp_mc(&cfg_ncp15wb473.type, 700000), -25000);
	zassert_equal(ntc_get_temp_mc(&cfg_ncp15wb473.type, 1000), 125000);
}

/* Temperature must decrease monotonically with resistance over the whole table */
ZTEST(ntc_thermistor, test_ncp15wb473_monotonic)
{
	const size_t array_sz = ARRAY_SIZE(comp_murata_ncp15wb473);
	const unsigned int ohm_min = comp_murata_ncp15wb473[array_sz - 1].ohm;
	const unsigned int ohm_max = comp_murata_ncp15wb473[0].ohm;
	int32_t prev = ntc_get_temp_mc(&cfg_ncp15wb473.type, ohm_min);

	for (unsigned int ohm = ohm_min + 1; ohm <= ohm_max; ohm += 7) {
		int32_t temp = ntc_get_temp_mc(&cfg_ncp15wb473.type, ohm);

		zassert_true(temp <= prev, "%u ohm: %d m°C > previous %d m°C", ohm, temp, prev);
		zassert_true(temp >= -25000 && temp <= 125000, "%u ohm: %d m°C out of range",
			     ohm, temp);
		prev = temp;
	}
}

ZTEST_SUITE(ntc_thermistor, NULL, NULL, NULL, NULL, NULL);
