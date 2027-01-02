/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 * @brief Utility functions to be used by the Wi-Fi subsystem.
 */
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_wifi_utils, CONFIG_NET_L2_WIFI_MGMT_LOG_LEVEL);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/wifi.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_utils.h>

/* Ensure 'strtok_r' is available even with -std=c99. */
char *strtok_r(char *str, const char *delim, char **saveptr);

static const uint8_t valid_5g_chans_20mhz[] = {32, 36, 40, 44, 48, 52, 56, 60, 64, 68, 96, 100,
	104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 159, 161,
	163, 165, 167, 169, 171, 173, 175, 177};

static enum wifi_frequency_bands wifi_utils_map_band_str_to_idx(char *band_str)
{
	enum wifi_frequency_bands band = WIFI_FREQ_BAND_UNKNOWN;

	if (!strcmp(band_str, "2")) {
		band = WIFI_FREQ_BAND_2_4_GHZ;
	} else if (!strcmp(band_str, "5")) {
		band = WIFI_FREQ_BAND_5_GHZ;
	} else if (!strcmp(band_str, "6")) {
		band = WIFI_FREQ_BAND_6_GHZ;
	}

	return band;
}


bool wifi_utils_validate_chan_2g(uint16_t chan)
{
	if ((chan >= 1) && (chan <= 14)) {
		return true;
	}

	return false;
}


bool wifi_utils_validate_chan_5g(uint16_t chan)
{
	uint16_t i;

	for (i = 0; i < ARRAY_SIZE(valid_5g_chans_20mhz); i++) {
		if (chan == valid_5g_chans_20mhz[i]) {
			return true;
		}
	}

	return false;
}


bool wifi_utils_validate_chan_6g(uint16_t chan)
{
	if (((chan >= 1) && (chan <= 233) && (!((chan - 1) % 4))) ||
	    (chan == 2)) {
		return true;
	}

	return false;
}


bool wifi_utils_validate_chan(uint8_t band,
			      uint16_t chan)
{
	bool result = false;

	switch (band) {
	case WIFI_FREQ_BAND_2_4_GHZ:
		result = wifi_utils_validate_chan_2g(chan);
		break;
	case WIFI_FREQ_BAND_5_GHZ:
		result = wifi_utils_validate_chan_5g(chan);
		break;
	case WIFI_FREQ_BAND_6_GHZ:
		result = wifi_utils_validate_chan_6g(chan);
		break;
	default:
		NET_ERR("Unknown band: %d", band);
		break;
	}

	return result;
}


enum wifi_frequency_bands wifi_utils_chan_to_band(uint16_t chan)
{
	/* The 2.4 GHz (1-14) and 6 GHz (1, 2, 5, 9, ...) channel numbers overlap, as
	 * do the 5 GHz and 6 GHz ones above 14. A channel number on its own cannot
	 * resolve that, so return the lowest band it is valid in. Every open coded
	 * conversion this replaces made the same assumption.
	 */
	if (wifi_utils_validate_chan_2g(chan)) {
		return WIFI_FREQ_BAND_2_4_GHZ;
	}

	if (wifi_utils_validate_chan_5g(chan)) {
		return WIFI_FREQ_BAND_5_GHZ;
	}

	if (wifi_utils_validate_chan_6g(chan)) {
		return WIFI_FREQ_BAND_6_GHZ;
	}

	return WIFI_FREQ_BAND_UNKNOWN;
}

uint16_t wifi_utils_chan_to_freq(enum wifi_frequency_bands band, uint16_t chan)
{
	switch (band) {
	case WIFI_FREQ_BAND_2_4_GHZ:
		if (!wifi_utils_validate_chan_2g(chan)) {
			return 0;
		}

		/* Channel 14 is the exception to the 5 MHz spacing, it sits
		 * 12 MHz above channel 13.
		 */
		return (chan == 14) ? 2484 : (2407 + chan * 5);
	case WIFI_FREQ_BAND_5_GHZ:
		if (!wifi_utils_validate_chan_5g(chan)) {
			return 0;
		}

		return 5000 + chan * 5;
	case WIFI_FREQ_BAND_6_GHZ:
		if (!wifi_utils_validate_chan_6g(chan)) {
			return 0;
		}

		/* Channel 2 does not follow the 5950 MHz base, it sits at
		 * 5935 MHz on its own operating class.
		 */
		return (chan == 2) ? 5935 : (5950 + chan * 5);
	default:
		return 0;
	}
}

uint16_t wifi_utils_freq_to_chan(uint16_t freq)
{
	static const struct {
		enum wifi_frequency_bands band;
		uint16_t base;
	} bands[] = {
		{WIFI_FREQ_BAND_2_4_GHZ, 2407},
		{WIFI_FREQ_BAND_5_GHZ, 5000},
		{WIFI_FREQ_BAND_6_GHZ, 5950},
	};

	if (freq == 2484) {
		return 14;
	}

	if (freq == 5935) {
		return 2;
	}

	for (unsigned int i = 0; i < ARRAY_SIZE(bands); i++) {
		uint16_t chan;

		if (freq <= bands[i].base) {
			continue;
		}

		chan = (freq - bands[i].base) / 5;
		if (wifi_utils_chan_to_freq(bands[i].band, chan) == freq) {
			return chan;
		}
	}

	return 0;
}

/**
 * @brief Get the next Wi-Fi 6GHz channel based on the given (valid) channel.
 * The function handles the initial edge cases (1 -> 2, 2 -> 5) and then increments by 4.
 *
 * @param chan Current channel number.
 * @return Next valid channel number.
 */
uint16_t wifi_utils_get_next_chan_6g(uint16_t chan)
{
	if (chan == 1) {
		return 2;
	} else if (chan == 2) {
		return 5;
	} else {
		return chan + 4;
	}
}

static int wifi_utils_add_chan(struct wifi_band_channel *band_chan, uint8_t max_channels,
			       uint8_t *chan_idx, uint8_t band_idx, uint8_t chan)
{
	if (*chan_idx >= max_channels) {
		NET_ERR("Too many channels specified (%d)", max_channels);
		return -EINVAL;
	}

	band_chan[*chan_idx].band = band_idx;
	band_chan[*chan_idx].channel = chan;
	(*chan_idx)++;

	return 0;
}

static int wifi_utils_get_all_chans_in_range(uint8_t chan_start, uint8_t chan_end,
					     struct wifi_band_channel *band_chan,
					     uint8_t max_channels, uint8_t band_idx,
					     uint8_t *chan_idx)
{
	uint8_t i;
	bool start = false;
	int ret;

	if (!wifi_utils_validate_chan(band_idx, chan_start)) {
		NET_ERR("Invalid channel value %d in band %d", chan_start, band_idx);
		return -EINVAL;
	}

	if (!wifi_utils_validate_chan(band_idx, chan_end)) {
		NET_ERR("Invalid channel value %d in band %d", chan_end, band_idx);
		return -EINVAL;
	}

	if (chan_end < chan_start) {
		NET_ERR("Channel range end (%d) cannot be less than start (%d)",
			chan_end,
			chan_start);
		return -EINVAL;
	}

	if (chan_end == chan_start) {
		/* The start channel has already been added */
		return 0;
	}

	switch (band_idx) {
	case WIFI_FREQ_BAND_2_4_GHZ:
		for (i = chan_start + 1; i <= chan_end; i++) {
			ret = wifi_utils_add_chan(band_chan, max_channels, chan_idx, band_idx, i);
			if (ret < 0) {
				return ret;
			}
		}

		break;
	case WIFI_FREQ_BAND_5_GHZ:
		for (i = 0; i < ARRAY_SIZE(valid_5g_chans_20mhz); i++) {
			if (valid_5g_chans_20mhz[i] == chan_start) {
				start = true;
				continue;
			}

			if (!start) {
				continue;
			}

			ret = wifi_utils_add_chan(band_chan, max_channels, chan_idx, band_idx,
						  valid_5g_chans_20mhz[i]);
			if (ret < 0) {
				return ret;
			}

			if (valid_5g_chans_20mhz[i] == chan_end) {
				break;
			}
		}

		break;
	case WIFI_FREQ_BAND_6_GHZ:
		i = wifi_utils_get_next_chan_6g(chan_start);

		while (i <= chan_end) {
			ret = wifi_utils_add_chan(band_chan, max_channels, chan_idx, band_idx, i);
			if (ret < 0) {
				return ret;
			}

			i = wifi_utils_get_next_chan_6g(i);
		}

		break;
	default:
		NET_ERR("Unknown band value: %d", band_idx);
		return -EINVAL;
	}

	return 0;
}


static int wifi_utils_validate_chan_str(const char *chan_str)
{
	size_t i;
	size_t len;

	len = strlen(chan_str);
	if (len == 0) {
		NET_ERR("Empty channel string\n");
		return -EINVAL;
	}

	for (i = 0; i < len; i++) {
		if (!isdigit((int)chan_str[i])) {
			NET_ERR("Invalid character in channel string %c\n", chan_str[i]);
			return -EINVAL;
		}
	}

	return 0;
}


int wifi_utils_parse_scan_bands(char *scan_bands_str, uint8_t *band_map)
{
	char parse_str[WIFI_MGMT_BAND_STR_SIZE_MAX + 1];
	char *band_str = NULL;
	char *ctx = NULL;
	enum wifi_frequency_bands band = WIFI_FREQ_BAND_UNKNOWN;
	int len;

	if (!scan_bands_str) {
		return -EINVAL;
	}

	len = strlen(scan_bands_str);

	if (len > WIFI_MGMT_BAND_STR_SIZE_MAX) {
		NET_ERR("Band string (%s) size (%d) exceeds maximum allowed value (%d)",
			scan_bands_str,
			len,
			WIFI_MGMT_BAND_STR_SIZE_MAX);
		return -EINVAL;
	}

	strncpy(parse_str, scan_bands_str, sizeof(parse_str) - 1);
	parse_str[sizeof(parse_str) - 1] = '\0';

	band_str = strtok_r(parse_str, ",", &ctx);

	while (band_str) {
		band = wifi_utils_map_band_str_to_idx(band_str);

		if (band == WIFI_FREQ_BAND_UNKNOWN) {
			NET_ERR("Invalid band value: %s", band_str);
			return -EINVAL;
		}

		*band_map |= (1 << band);

		band_str = strtok_r(NULL, ",", &ctx);
	}

	return 0;
}

int wifi_utils_parse_scan_ssids(char *scan_ssids_str,
				const char *ssids[],
				uint8_t num_ssids)
{
	int len;

	if (!scan_ssids_str) {
		return -EINVAL;
	}

	len = strlen(scan_ssids_str);
	if (len > WIFI_SSID_MAX_LEN) {
		NET_ERR("SSID string (%s) size (%d) exceeds maximum allowed value (%d)",
			scan_ssids_str,
			len,
			WIFI_SSID_MAX_LEN);
		return -EINVAL;
	}

	for (int i = 0; i < num_ssids; i++) {
		if (ssids[i] != NULL) {
			continue;
		}
		ssids[i] = scan_ssids_str;
		return 0;
	}

	NET_WARN("Exceeded maximum allowed SSIDs (%d)", num_ssids);
	return 0;
}


int wifi_utils_parse_scan_chan(char *scan_chan_str,
			       struct wifi_band_channel *band_chan,
			       uint8_t max_channels)
{
	char band_str[WIFI_UTILS_MAX_BAND_STR_LEN] = {0};
	char chan_str[WIFI_UTILS_MAX_CHAN_STR_LEN] = {0};
	enum wifi_frequency_bands band = WIFI_FREQ_BAND_UNKNOWN;
	uint16_t band_str_start_idx = 0;
	uint16_t chan_str_start_idx = 0;
	uint8_t chan_idx = 0;
	uint8_t chan_start = 0;
	uint8_t chan_val = 0;
	uint16_t i = 0;
	bool valid_band = false;
	bool valid_chan = false;

	while (scan_chan_str[i] != '\0') {
		if (scan_chan_str[i] != ':') {
			i++;
			continue;
		}

		if (((i - band_str_start_idx) <= 0) ||
		    ((i - band_str_start_idx) > WIFI_UTILS_MAX_BAND_STR_LEN)) {
			NET_ERR("Invalid band value %s",
				&scan_chan_str[band_str_start_idx]);
			return -EINVAL;
		}

		strncpy(band_str,
			&scan_chan_str[band_str_start_idx],
			(i - band_str_start_idx));

		band = wifi_utils_map_band_str_to_idx(band_str);

		if (band == WIFI_FREQ_BAND_UNKNOWN) {
			NET_ERR("Unsupported band value: %s", band_str);
			return -EINVAL;
		}

		i++;
		chan_str_start_idx = i;
		valid_band = true;

		while (1) {
			if ((scan_chan_str[i] != ',') &&
			    (scan_chan_str[i] != '_') &&
			    (scan_chan_str[i] != '-') &&
			    (scan_chan_str[i] != '\0')) {
				i++;
				continue;
			}

			if ((i - chan_str_start_idx) >
			    WIFI_UTILS_MAX_CHAN_STR_LEN) {
				NET_ERR("Invalid chan value %s",
					&scan_chan_str[chan_str_start_idx]);
				return -EINVAL;
			}

			strncpy(chan_str,
				&scan_chan_str[chan_str_start_idx],
				(i - chan_str_start_idx));

			if (wifi_utils_validate_chan_str(chan_str)) {
				NET_ERR("Channel string validation failed");
				return -EINVAL;
			}

			chan_val = atoi(chan_str);

			memset(chan_str, 0, sizeof(chan_str));

			if (chan_start) {
				if (wifi_utils_get_all_chans_in_range(chan_start, chan_val,
								      band_chan, max_channels, band,
								      &chan_idx)) {
					NET_ERR("Channel range invalid");
					return -EINVAL;
				}

				chan_start = 0;
			} else {
				if (!wifi_utils_validate_chan(band,
							      chan_val)) {
					NET_ERR("Invalid channel %d", chan_val);
					return -EINVAL;
				}
				if (chan_idx == max_channels) {
					NET_ERR("Too many channels specified (%d)", max_channels);
					return -EINVAL;
				}

				band_chan[chan_idx].band = band;
				band_chan[chan_idx].channel = chan_val;
				chan_idx++;
			}

			valid_chan = true;

			if (scan_chan_str[i] == '_') {
				band_str_start_idx = ++i;
				break;
			} else if (scan_chan_str[i] == ',') {
				chan_str_start_idx = ++i;
			} else if (scan_chan_str[i] == '-') {
				chan_start = chan_val;
				chan_str_start_idx = ++i;
			} else if (scan_chan_str[i] == '\0') {
				break;
			}
		}
	}

	if (!valid_band) {
		NET_ERR("No valid band found");
		return -EINVAL;
	}

	if (!valid_chan) {
		NET_ERR("No valid channel found");
		return -EINVAL;
	}

	return 0;
}
