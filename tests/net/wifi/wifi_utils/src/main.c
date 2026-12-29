/* main.c - Wi-Fi utility function tests */

/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/ztest.h>

#include <zephyr/net/wifi.h>
#include <zephyr/net/wifi_utils.h>

struct chan_to_band_test {
	uint16_t chan;
	enum wifi_frequency_bands band;
};

static const struct chan_to_band_test chan_to_band_tests[] = {
	/* Not valid in any band. An interface that is not associated
	 * reports channel 0 and must not be claimed to be on 2.4 GHz.
	 */
	{0, WIFI_FREQ_BAND_UNKNOWN},
	{15, WIFI_FREQ_BAND_UNKNOWN},
	{234, WIFI_FREQ_BAND_UNKNOWN},

	/* 2.4 GHz. These are also valid 6 GHz channel numbers, the
	 * lower band wins.
	 */
	{1, WIFI_FREQ_BAND_2_4_GHZ},
	{6, WIFI_FREQ_BAND_2_4_GHZ},
	{14, WIFI_FREQ_BAND_2_4_GHZ},

	/* 5 GHz. Channel 108 is the one from the original bug report. */
	{36, WIFI_FREQ_BAND_5_GHZ},
	{108, WIFI_FREQ_BAND_5_GHZ},
	{165, WIFI_FREQ_BAND_5_GHZ},

	/* 6 GHz, i.e. above 14 and not a valid 5 GHz channel. */
	{17, WIFI_FREQ_BAND_6_GHZ},
	{33, WIFI_FREQ_BAND_6_GHZ},
	{233, WIFI_FREQ_BAND_6_GHZ},
};

ZTEST(net_wifi_utils, test_chan_to_band)
{
	for (int i = 0; i < ARRAY_SIZE(chan_to_band_tests); i++) {
		const struct chan_to_band_test *test = &chan_to_band_tests[i];

		zexpect_equal(wifi_utils_chan_to_band(test->chan), test->band,
			      "Channel %u mapped to band %d, expected %d", test->chan,
			      wifi_utils_chan_to_band(test->chan), test->band);
	}
}

ZTEST(net_wifi_utils, test_chan_to_band_agrees_with_validators)
{
	/* Whatever band is returned, the channel must be valid in it, and
	 * an unknown band must mean no band accepts the channel.
	 */
	for (uint16_t chan = 0; chan <= 300; chan++) {
		enum wifi_frequency_bands band = wifi_utils_chan_to_band(chan);

		if (band == WIFI_FREQ_BAND_UNKNOWN) {
			zexpect_false(wifi_utils_validate_chan_2g(chan),
				      "Channel %u is valid in 2.4 GHz", chan);
			zexpect_false(wifi_utils_validate_chan_5g(chan),
				      "Channel %u is valid in 5 GHz", chan);
			zexpect_false(wifi_utils_validate_chan_6g(chan),
				      "Channel %u is valid in 6 GHz", chan);
		} else {
			zexpect_true(wifi_utils_validate_chan(band, chan),
				     "Channel %u is not valid in band %d", chan, band);
		}
	}
}

struct chan_to_freq_test {
	enum wifi_frequency_bands band;
	uint16_t chan;
	uint16_t freq;
};

static const struct chan_to_freq_test chan_to_freq_tests[] = {
	/* 2.4 GHz, including channel 14 which breaks the 5 MHz spacing. */
	{WIFI_FREQ_BAND_2_4_GHZ, 1, 2412},
	{WIFI_FREQ_BAND_2_4_GHZ, 13, 2472},
	{WIFI_FREQ_BAND_2_4_GHZ, 14, 2484},

	/* 5 GHz, spanning the low and high parts of the band. */
	{WIFI_FREQ_BAND_5_GHZ, 36, 5180},
	{WIFI_FREQ_BAND_5_GHZ, 108, 5540},
	{WIFI_FREQ_BAND_5_GHZ, 165, 5825},

	/* 6 GHz, where channel 2 is the odd one out and 233 is the top. */
	{WIFI_FREQ_BAND_6_GHZ, 1, 5955},
	{WIFI_FREQ_BAND_6_GHZ, 2, 5935},
	{WIFI_FREQ_BAND_6_GHZ, 233, 7115},

	/* Channels that are not valid in the band asked for. */
	{WIFI_FREQ_BAND_2_4_GHZ, 0, 0},
	{WIFI_FREQ_BAND_2_4_GHZ, 15, 0},
	{WIFI_FREQ_BAND_5_GHZ, 14, 0},
	{WIFI_FREQ_BAND_5_GHZ, 37, 0},
	{WIFI_FREQ_BAND_6_GHZ, 234, 0},
	{WIFI_FREQ_BAND_UNKNOWN, 1, 0},
	{WIFI_FREQ_BAND_SUB_1_GHZ, 1, 0},
};

ZTEST(net_wifi_utils, test_chan_to_freq)
{
	for (int i = 0; i < ARRAY_SIZE(chan_to_freq_tests); i++) {
		const struct chan_to_freq_test *t = &chan_to_freq_tests[i];

		zexpect_equal(wifi_utils_chan_to_freq(t->band, t->chan), t->freq,
			      "Channel %u in band %d is not %u MHz", t->chan, t->band, t->freq);
	}
}

ZTEST(net_wifi_utils, test_chan_to_freq_agrees_with_validators)
{
	/* A channel that is valid in a band must produce a frequency, and one
	 * that is not must produce none.
	 */
	static const enum wifi_frequency_bands bands[] = {
		WIFI_FREQ_BAND_2_4_GHZ,
		WIFI_FREQ_BAND_5_GHZ,
		WIFI_FREQ_BAND_6_GHZ,
	};

	for (int i = 0; i < ARRAY_SIZE(bands); i++) {
		for (uint16_t chan = 0; chan <= 300; chan++) {
			uint16_t freq = wifi_utils_chan_to_freq(bands[i], chan);

			if (wifi_utils_validate_chan(bands[i], chan)) {
				zexpect_not_equal(freq, 0, "Channel %u in band %d has no frequency",
						  chan, bands[i]);
			} else {
				zexpect_equal(freq, 0, "Channel %u in band %d has a frequency",
					      chan, bands[i]);
			}
		}
	}
}

ZTEST(net_wifi_utils, test_freq_to_chan)
{
	/* Channel 14 and 6 GHz channel 2 are the two frequencies that do
	 * not follow the spacing of their band.
	 */
	zexpect_equal(wifi_utils_freq_to_chan(2484), 14);
	zexpect_equal(wifi_utils_freq_to_chan(5935), 2);

	zexpect_equal(wifi_utils_freq_to_chan(2412), 1);
	zexpect_equal(wifi_utils_freq_to_chan(2472), 13);
	zexpect_equal(wifi_utils_freq_to_chan(5180), 36);
	zexpect_equal(wifi_utils_freq_to_chan(5955), 1);
	zexpect_equal(wifi_utils_freq_to_chan(7115), 233);

	/* Frequencies that are not a channel center, including ones that
	 * fall between two centers of the same band.
	 */
	zexpect_equal(wifi_utils_freq_to_chan(0), 0);
	zexpect_equal(wifi_utils_freq_to_chan(2413), 0);
	zexpect_equal(wifi_utils_freq_to_chan(2477), 0);
	zexpect_equal(wifi_utils_freq_to_chan(2500), 0);
	zexpect_equal(wifi_utils_freq_to_chan(5182), 0);
	zexpect_equal(wifi_utils_freq_to_chan(5185), 0);
	zexpect_equal(wifi_utils_freq_to_chan(5900), 0);
	zexpect_equal(wifi_utils_freq_to_chan(5957), 0);
}

ZTEST(net_wifi_utils, test_freq_to_chan_rejects_non_centers)
{
	/* Only a center frequency may produce a channel, so every
	 * frequency that no channel maps to has to return 0.
	 */
	static const enum wifi_frequency_bands bands[] = {
		WIFI_FREQ_BAND_2_4_GHZ,
		WIFI_FREQ_BAND_5_GHZ,
		WIFI_FREQ_BAND_6_GHZ,
	};

	for (uint16_t freq = 2400; freq <= 7200; freq++) {
		uint16_t chan = wifi_utils_freq_to_chan(freq);
		bool is_center = false;

		if (chan == 0) {
			continue;
		}

		for (int i = 0; i < ARRAY_SIZE(bands); i++) {
			if (wifi_utils_chan_to_freq(bands[i], chan) == freq) {
				is_center = true;
				break;
			}
		}

		zexpect_true(is_center, "%u MHz is not a center frequency but maps to channel %u",
			     freq, chan);
	}
}

ZTEST(net_wifi_utils, test_chan_to_freq_round_trip)
{
	/* Every channel that has a frequency must come back unchanged, so
	 * the two directions cannot drift apart.
	 */
	static const enum wifi_frequency_bands bands[] = {
		WIFI_FREQ_BAND_2_4_GHZ,
		WIFI_FREQ_BAND_5_GHZ,
		WIFI_FREQ_BAND_6_GHZ,
	};

	for (int i = 0; i < ARRAY_SIZE(bands); i++) {
		for (uint16_t chan = 0; chan <= 300; chan++) {
			uint16_t freq = wifi_utils_chan_to_freq(bands[i], chan);

			if (freq == 0) {
				continue;
			}

			zexpect_equal(wifi_utils_freq_to_chan(freq), chan,
				      "Channel %u in band %d is %u MHz, which maps back to %u",
				      chan, bands[i], freq, wifi_utils_freq_to_chan(freq));
		}
	}
}

ZTEST(net_wifi_utils, test_scan_chan_capacity)
{
	struct {
		char spec[sizeof("5:64-96")];
		enum wifi_frequency_bands band;
		uint8_t channels[3];
	} cases[] = {
		{"2:1-3", WIFI_FREQ_BAND_2_4_GHZ, {1U, 2U, 3U}},
		{"5:64-96", WIFI_FREQ_BAND_5_GHZ, {64U, 68U, 96U}},
		{"6:1-5", WIFI_FREQ_BAND_6_GHZ, {1U, 2U, 5U}},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		struct wifi_band_channel out[ARRAY_SIZE(cases[i].channels)] = {0};
		const uint8_t short_capacity = ARRAY_SIZE(out) - 1U;

		zassert_ok(wifi_utils_parse_scan_chan(cases[i].spec, out, ARRAY_SIZE(out)),
			   "%s should fit exactly", cases[i].spec);
		for (size_t j = 0U; j < ARRAY_SIZE(out); j++) {
			zexpect_equal(out[j].band, cases[i].band, "%s: band at index %zu",
				      cases[i].spec, j);
			zexpect_equal(out[j].channel, cases[i].channels[j],
				      "%s: channel at index %zu", cases[i].spec, j);
		}

		/* Keep one backing slot beyond the reported capacity to detect a write. */
		out[short_capacity] = (struct wifi_band_channel){.band = WIFI_FREQ_BAND_UNKNOWN};
		zexpect_equal(wifi_utils_parse_scan_chan(cases[i].spec, out, short_capacity),
			      -EINVAL, "%s should exceed capacity", cases[i].spec);
		zexpect_equal(out[short_capacity].band, WIFI_FREQ_BAND_UNKNOWN,
			      "%s: band in spare slot was overwritten", cases[i].spec);
		zexpect_equal(out[short_capacity].channel, 0U,
			      "%s: channel in spare slot was overwritten", cases[i].spec);
	}
}

ZTEST(net_wifi_utils, test_scan_chan_equal_range)
{
	/* Only channel 177 follows 175, so the spare slot can catch an incorrect expansion. */
	char spec[] = "5:175-175";
	struct wifi_band_channel out[2] = {{0}, {.band = WIFI_FREQ_BAND_UNKNOWN}};

	zassert_ok(wifi_utils_parse_scan_chan(spec, out, 1U));
	zexpect_equal(out[0].band, WIFI_FREQ_BAND_5_GHZ);
	zexpect_equal(out[0].channel, 175U);
	zexpect_equal(out[1].band, WIFI_FREQ_BAND_UNKNOWN);
	zexpect_equal(out[1].channel, 0U);
}

ZTEST_SUITE(net_wifi_utils, NULL, NULL, NULL, NULL, NULL);
